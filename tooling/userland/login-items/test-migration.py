#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the shipped live scripts on an isolated root using a released or fixture legacy layer."""
import argparse
import importlib.util
import os
from pathlib import Path
import plistlib
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import stage

spec = importlib.util.spec_from_file_location('fixtures', HERE.parent / 'test-stage.py')
fixtures = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fixtures)


def exercise(source, update, temp):
    rig = fixtures.Rig(temp, '/bin/sh')
    root = rig.root
    # launchctl never leaves this directory. Record the effective uid/domain and
    # simulate SM registration without starting the real GUI or contacting BTM.
    shim = fixtures.LAUNCHCTL.replace('  print)', '''  asuser) shift; uid=$1; shift
    [ "$1 $2 $3 $4" = "sudo -H -u #$uid" ] || exit 70
    shift 4
    if [ "$1" = /usr/bin/open ]; then
        [ "$2" = -g ] && [ "$3" = "$PIANO_USERLAND_ROOT/Applications/PianoMonitor.app" ] || exit 70
        echo open >> "$L/opens"
        [ ! -f "$L/open-failed" ]; exit $?
    fi
    [ "$1" = "$PIANO_USERLAND_ROOT/Applications/PianoMonitor.app/Contents/MacOS/PianoMonitor" ] || exit 70
    shift
    [ "$1" != --verify-login-items ] || exit 0
    echo "$*" >> "$L/registration"
    [ ! -f "$L/fail" ] || exit 71
    if [ "$1" = --configure-login-items ]; then echo main-enabled; fi
    exit 0 ;;
  disable) grep -qxF "$2" "$L/disabled" || echo "$2" >> "$L/disabled"; exit 0 ;;
  print-disabled) while IFS= read -r x; do case $x in "$2"/*) printf '"%s" => disabled\\n' "${x#"$2"/}";; esac; done < "$L/disabled"; exit 0 ;;
  print)''')
    fixtures.write(temp / 'bin/launchctl', shim, 0o755)
    stage_dir = root('/private/var/piano/userland')
    shutil.copytree(source, stage_dir)
    rows, files = stage.read_staging(source)
    state = root('/private/var/db/piano-userland')
    state.mkdir(parents=True)
    (state / 'receipt.tsv').write_bytes(files['manifest.tsv'])
    loose = set()
    for _, kind, _, mode, _, _, _, staged, dest, label in rows:
        path = root(dest)
        if kind == 'link':
            path.parent.mkdir(parents=True, exist_ok=True)
            path.symlink_to(files[staged].decode())
        else:
            fixtures.write(path, files[staged], int(mode, 8))
        if dest.startswith('/Library/LaunchAgents/'):
            loose.add(dest)
    # Include a prior overlay's file-typed active legacy job in the saved receipt.
    receipt = state / 'receipt.tsv'
    receipt.write_text(''.join(line for line in receipt.read_text().replace('piano-osk\tagent\t', 'piano-osk\tfile\t').splitlines(True)
                               if '\t/Library/LaunchAgents/com.unixnu.piano-monitor.plist\t' not in line))
    # An originally adopted loose job must stay in its rollback backup during the migration.
    saved = '/Library/LaunchAgents/com.unixnu.piano-camera-default.plist'
    fixtures.write(state / ('prev' + saved), root(saved).read_bytes())
    fixtures.write(state / ('prev-sha256' + saved), 'file ' + stage.sha(root(saved).read_bytes()) + '\n')
    launch = temp / 'launchd'
    (launch / 'loaded').write_text('gui/0\n' + ''.join('gui/501/' + Path(d).stem + '\n' for d in sorted(loose))
                                  + 'gui/0/com.unixnu.piano-osk-watch\ngui/0/com.unixnu.piano-rotated\n')
    worker = root('/usr/local/libexec/piano-first-login')
    calls = launch / 'registration'

    def run(command, success=True):
        proc = subprocess.run(command, env=rig.env, text=True, capture_output=True, timeout=180)
        if (proc.returncode == 0) != success:
            raise AssertionError(f'{command}: {proc.returncode}\n{proc.stdout}\n{proc.stderr}')
        return proc.stdout

    def apply(): return run(['sh', update / 'live-apply-item.sh'])
    def revert(): return run(['sh', update / 'live-revert-item.sh'])

    # Compare shipped launch behavior with the actual pre-migration bytes.
    forward_rows, forward_files = stage.read_staging(update / 'staging')
    forward = {row[8]: forward_files[row[7]] for row in forward_rows}
    old_files = {row[8]: files[row[7]] for row in rows}
    assert not loose & forward.keys()
    for row in rows:
        name = Path(row[8]).name
        if row[8] not in loose or name == 'com.unixnu.piano-monitor.plist':
            continue
        old = plistlib.loads(files[row[7]])
        argv = old['ProgramArguments']
        if argv[:3] == ['/bin/sh', '-c', 'exec "$0" "$@"']:
            argv = argv[3:]
        elif argv[0] in ('/bin/bash', '/bin/sh'):
            argv = argv[1:]
        new = plistlib.loads(forward[stage.AGENT_DIR + name])
        assert new['BundleProgram'] == 'Contents/MacOS/PianoMonitor'
        # The carried app is already the release's Aqua implementation. One
        # older loose OSK job uses the native watcher instead of its script.
        prior_bundle = old_files.get(stage.AGENT_DIR + name)
        if prior_bundle is not None:
            assert forward[stage.AGENT_DIR + name] == prior_bundle
        else:
            assert new['ProgramArguments'] == ['PianoMonitor', '--run-agent', *argv]
        assert new['LimitLoadToSessionType'] == 'Aqua'
        assert new['Label'] == old['Label']
        if prior_bundle is None:
            for key in ('RunAtLoad', 'KeepAlive', 'ProcessType', 'ThrottleInterval'):
                assert new.get(key) == old.get(key), (name, key)
        if 'LoginWindow' in old['LimitLoadToSessionType']:
            prelogin = plistlib.loads(forward[row[8].replace('.plist', '-loginwindow.plist')])
            assert prelogin['LimitLoadToSessionType'] == 'LoginWindow'
            assert prelogin['AssociatedBundleIdentifiers'] == ['com.unixnu.piano-monitor']
            assert prelogin['Program'] == stage.MONITOR_JOB
            assert prelogin['ProgramArguments'][1:] == new['ProgramArguments'][2:3] + new['ProgramArguments'][2:]
            for key in ('RunAtLoad', 'KeepAlive', 'ProcessType', 'ThrottleInterval'):
                assert prelogin.get(key) == new.get(key)
    apply()
    assert not any(root(d).exists() for d in loose) and not calls.exists()
    assert (state / 'login-items/pending/501').exists()
    assert not any(name.endswith(('/com.unixnu.piano-osk-watch', '/com.unixnu.piano-rotated')) for name in rig.loaded())
    assert {'gui/0/com.unixnu.piano-osk-watch-loginwindow', 'gui/0/com.unixnu.piano-rotated-loginwindow'} <= rig.loaded()
    with (launch / 'loaded').open('a') as f:
        f.write('gui/501\n')
    (launch / 'fail').touch()
    run([worker], False)
    assert (state / 'login-items/pending/501').exists() and not (state / 'login-items/done/501').exists()
    (launch / 'fail').unlink()
    (launch / 'open-failed').touch()
    run([worker], False)
    assert not (state / 'login-items/done/501').exists()
    (launch / 'open-failed').unlink()
    run([worker])
    desired = set(calls.read_text().splitlines()[-1].split()[1:])
    assert desired == {'main'} | {
        Path(r[8]).name for r in forward_rows if r[2] == '1' and stage.BUNDLED_AGENT.fullmatch(r[8])}
    assert (state / 'login-items/done/501').exists() and not (state / 'login-items/pending/501').exists()
    before = calls.read_bytes()
    for _ in range(2):
        run(['sh', stage_dir / 'install.sh', '--boot'])
        run([worker])
    apply()
    assert calls.read_bytes() == before and (launch / 'opens').read_text().splitlines() == ['open', 'open']
    # A damaged bundle seal blocks the live installer check and new enrollment.
    target = root(stage.AGENT_DIR + 'com.unixnu.piano-passd-policy.plist')
    original = target.read_bytes()
    target.write_bytes(original + b'\n')
    run(['sh', stage_dir / 'install.sh', '--check'], False)
    target.write_bytes(original)
    revert()
    assert all(root(d).is_file() for d in loose)
    assert not worker.exists() and calls.read_text().splitlines()[-1] == '--revert-login-items'
    assert (stage_dir / 'manifest.tsv').read_bytes() == files['manifest.tsv']
    for row in rows:
        if row[1] != 'link':
            assert root(row[8]).read_bytes() == files[row[7]], row[8]
    reverted_calls = calls.read_bytes()
    revert()
    assert calls.read_bytes() == reverted_calls
    print(f'PASS {len(rows)} baseline rows, {len(loose)} retired plists, {len(desired)} requested services, '
          'two simulated logins, failed-registration retry, seal rejection and repeatable apply/revert')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('before', type=Path)
    parser.add_argument('prepared', type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        exercise(args.before.resolve(), args.prepared.resolve(), Path(tmp))
