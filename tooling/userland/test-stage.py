#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Host tests of the userland pipeline (docs/userland.md section 8); no tablet, nothing outside a temporary directory is written
(the repository's out/ gets the build outputs of the real units in part 7):

1. manifest   configs/userland.toml loads and checks; every refusal of load_manifest / check_jobs on a broken manifest
2. installer  install.sh (under /bin/sh and /bin/dash) on a scratch root with launchctl and logger stand-ins: the first install,
              a second run that changes nothing, --check and tampering, a torn staged file, a changed program (kickstart) and job
              file (bootout + bootstrap), the owner's launchctl disable, an off job (Disabled), nobody logged in, the receipt's removals;
              the system layer: a Metal plugin bundle already in place (the base's) taken over with a copy kept, given back when its
              unit goes, never taken over when that copy cannot be made
3. pmset      piano-pmset-defaults.sh with a pmset stand-in: both sources, keys this model lacks, a battery that appears later,
              the owner's timers first, the owner's change after a partial run, once and only once;
              piano-keyboard-type.sh with the real defaults(1): the four keys into an absent file, nothing on the second run, the
              owner's other keyboards and an owner's own type for one of ours kept, a non-dictionary refused and left as it was
4. trust      add_trust: one module first with the missing CDHashes only; none when all are there (byte for byte the input)
5. cdhash     stage-soft-metal.py's cdhash against codesign's CDHash for a fresh ad hoc (linker-signed) binary
5b. fat       a fat Mach-O: every slice's CDHash derived from the staged bytes (macho_cdhash per slice); the emitted trust
              cache follows a re-sign of either slice and never ships a carried (stale) pin
6. seed       stage.py on a 64 MiB APFS image made here with hdiutil (packed as a DBRDISK1 seed): the staged files, modes and
              sha256s on the volume, the boot job's command inserted once after settime.sh and before an endless loop, a stale
              file removed, the Disabled plist, the trust cache and the record; the second run up to date (outputs byte for byte the
              same), --force restages with the command still once, the input seed never changed, --out over the input refused;
              install.sh run from the staged directory of the output seed (end to end)
7. live       stage.py --live on the test manifest (the trust check against an installed trust cache that lacks a CDHash, the
              archive's determinism and its SHA256SUMS) and on configs/userland.toml itself (every real unit builds and checks)
7b. carry    stage.py --live --carry: the installed addon units carried byte for byte (--carry-file: one replaced), the refusals (no --carry, a unit it
              would prune, a torn staging, seed mode), idempotence, and install.sh --live on a scratch root leaving them untouched

  python3 tooling/userland/test-stage.py [--quick]      (--quick: parts 1-3 only)
"""
import contextlib
import hashlib
import io
import json
import os
import plistlib
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
D = HERE.parents[1]
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(D / 'tooling/k27'))
import importlib.util  # noqa: E402

spec = importlib.util.spec_from_file_location('stage', HERE / 'stage.py')
stage = importlib.util.module_from_spec(spec)
spec.loader.exec_module(stage)

failures = []
SHELLS = [s for s in ('/bin/sh', '/bin/dash') if Path(s).exists()]


def check(ok, what):
    print(('  ok    ' if ok else '  FAIL  ') + what, flush=True)
    if not ok:
        failures.append(what)


def refused(fn, *args, match=''):
    try:
        with contextlib.redirect_stdout(io.StringIO()):
            fn(*args)
    except SystemExit as e:
        return match in str(e)
    return False


def sha(data):
    return hashlib.sha256(data).hexdigest()


def sh(command, *, timeout=120, **kw):
    """subprocess.run for every external command this test starts, always bounded: a command that stops answering (this Mac's
    diskutil hung over ten minutes on a mount on 2026-11-14) fails the run with a clear message instead of hanging the test."""
    try:
        return subprocess.run(command, timeout=timeout, **kw)
    except subprocess.TimeoutExpired:
        raise SystemExit(f'{command[0]}: no answer within {timeout} s ({" ".join(map(str, command))}); the test stops here') from None


def write(path, text, mode=0o644):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text) if isinstance(text, str) else path.write_bytes(text)
    os.chmod(path, mode)
    return path


def job_plist(label, argv, **extra):
    return plistlib.dumps({'Label': label, 'ProgramArguments': argv, 'RunAtLoad': True, **extra}, fmt=plistlib.FMT_XML)


# ---- 1. the manifest ---------------------------------------------------------------------------------------------------------

BASE = '''format = 1
staging = "/private/var/piano/userland"
'''


def unit_toml(name, files, default_on=True, extra=''):
    out = f'[[unit]]\nname = "{name}"\nabout = "test"\ndefault_on = {"true" if default_on else "false"}\n{extra}'
    for f in files:
        out += '\n[[unit.file]]\n' + ''.join(f'{k} = {json.dumps(v)}\n' for k, v in f.items())
    return out + '\n'


def manifest_tests(tmp):
    print('1. manifest')
    plan = stage.load_manifest(D / 'configs/userland.toml')
    names = {u['name']: u for u in plan['units']}
    check(set(names) >= {'pianousb-shell', 'piano-policy-agent', 'piano-rotated', 'piano-torch', 'piano-ir', 'piano-pmset-defaults',
                         'piano-still-wallpaper', 'piano-wifi', 'piano-boot-quiet', 'piano-keepawake'}, 'configs/userland.toml: the expected units')
    scoped = dict(plan, units=[names['piano-spotlight-scope']])
    tree = stage.staging_tree(scoped, stage.build_all(scoped, tmp))
    staged = 'files/piano-spotlight-scope/'
    helper = 'piano-spotlight-scope'
    job = 'com.unixnu.piano-spotlight-scope.plist'
    check(tree[staged + helper] == ((HERE / 'spotlight-scope/live-apply-item.sh').read_bytes(), 0o755)
          and scoped['units'][0]['on'], 'Spotlight scope: staging carries the live apply script byte for byte')
    editor = 'piano-spotlight-plist.pl'
    check(tree[staged + editor] == ((HERE / 'spotlight-scope' / editor).read_bytes(), 0o644),
          'Spotlight scope: the plist editor is staged beside the transaction script')
    check(plistlib.loads(tree[staged + job][0])['ProgramArguments'] ==
          ['/usr/local/libexec/' + helper, '--first-boot'] and tree[staged + job][1] == 0o644,
          'Spotlight scope: the installed job invokes the one-time entry point')
    osk = names['piano-osk']
    setup = '/usr/local/libexec/piano-osk-setup'
    watcher = '/Library/LaunchAgents/com.unixnu.piano-osk-watch-loginwindow.plist'
    ofiles = {f['dest']: f for f in osk['files']}
    wjob = plistlib.loads((D / ofiles[watcher]['sources'][0]).read_bytes())
    check(osk['on'] and wjob['LimitLoadToSessionType'] == 'LoginWindow' and
          wjob['ProgramArguments'] == [setup, '--watch-session'] and
          ofiles['/usr/local/libexec/piano-osk-pinyin']['frameworks'] == ['Carbon'],
          'OSK stages the ordered session setup and Simplified Pinyin helper')
    loose = {f['dest'] for u in plan['units'] for f in u['files'] if f['kind'] == 'agent'}
    check(loose == {watcher, '/Library/LaunchAgents/com.unixnu.piano-rotated-loginwindow.plist'},
          'only the pre-login keyboard and rotation plists remain loose')
    first = names['piano-osk-first-boot']
    scoped = dict(plan, units=[first])
    tree = stage.staging_tree(scoped, stage.build_all(scoped, tmp))
    first_job = tree['files/piano-osk-first-boot/com.unixnu.piano-osk-first-boot.plist'][0]
    check(first['on'] and plistlib.loads(first_job)['ProgramArguments'] ==
          ['/usr/local/libexec/piano-osk-first-boot'], 'OSK stages the root login-window feature job')
    rig = Rig(tmp / 'osk-loginwindow', '/bin/sh')
    rig.files([('piano-osk', True, [(watcher, '0644', plistlib.dumps(wjob))])])
    rig.root('/dev/console').unlink()
    write(rig.tmp / 'launchd/loaded', 'gui/0\n')
    code, log = rig.run()
    check(code == 0 and 'gui/0/com.unixnu.piano-osk-watch-loginwindow' in rig.loaded(),
          'first install bootstraps the watcher into an already running login window')
    wall = {f['dest']: f for f in names['piano-still-wallpaper']['files']}
    check(sorted(wall) == ['/Library/LaunchDaemons/com.unixnu.piano-still-wallpaper.plist', '/usr/local/libexec/piano-still-wallpaper',
                           '/usr/local/share/piano/wallpaper/Index.plist', '/usr/local/share/piano/wallpaper/Metadata.plist',
                           '/usr/local/share/piano/wallpaper/still.png'] and
          all(not f['trust'] and f['mode'] == '0644' for d, f in wall.items() if d.startswith('/usr/local/share/')),
          'piano-still-wallpaper: the script, its job and its three data files (0644, no CDHash)')
    idle = names['piano-aerial-idle-still']
    helper = '/usr/local/libexec/piano-aerial-idle-still'
    agent = stage.AGENT_DIR + 'com.unixnu.piano-aerial-idle-still.plist'
    files = {f['dest']: f for f in idle['files']}
    job = plistlib.loads((D / files[agent]['sources'][0]).read_bytes())
    check(idle['on'] and set(files) == {helper, agent} and files[helper]['mode'] == '0755' and files[agent]['mode'] == '0644'
          and job['RunAtLoad'] and job['LimitLoadToSessionType'] == 'Aqua'
          and job['ProgramArguments'] == ['PianoMonitor', '--run-agent', helper, 'first-login'], 'idle still: per-user first-login default')
    check(names['piano-wifi']['planned'] and {n for n, u in names.items() if u['planned']} == {'piano-wifi'},
          'piano-wifi is the planned unit (the settings app, the pane\'s fallback, is staged since combined13)')
    # cikl1 (2026-11-22): the legacy CIKL policy is retired (off; its binary stays for piano-coreimage-restore's --remove)
    check(all(u['on'] for u in plan['units'] if u['name'] != 'piano-coreimage-compat') and not names['piano-coreimage-compat']['on']
          and names['piano-coreimage-restore']['on'], 'every unit is on in the installed profile but the retired piano-coreimage-compat')
    dests = [f['dest'] for u in plan['units'] for f in u['files']]
    check(len(dests) == len(set(dests)) and all(d.rsplit('/', 1)[0] in stage.DIRS or stage.dest_kind(d) for d in dests),
          'destinations unique, in the allowed directories')
    out = io.StringIO()
    with contextlib.redirect_stdout(out):
        stage.show_plan(plan)
    check('/Library/LaunchAgents/com.unixnu.piano-rotated-loginwindow.plist  root:wheel 0644  agent' in out.getvalue(), '--plan lists the agent')

    src = write(tmp / 'm/tool.c', 'int main(void) { return 0; }\n')
    plist = write(tmp / 'm/com.test.a.plist', job_plist('com.test.a', ['/usr/local/libexec/tool']).decode())
    good_tool = {'source': str(src), 'build': 'cc', 'dest': '/usr/local/libexec/tool', 'mode': '0755'}
    good_job = {'source': str(plist), 'dest': '/Library/LaunchDaemons/com.test.a.plist', 'mode': '0644'}

    def load(text, *, on=(), off=()):
        path = write(tmp / 'm/userland.toml', BASE + text)
        return stage.load_manifest(path, on, off)

    check(load(unit_toml('a', [good_tool, good_job]))['units'][0]['files'][1]['kind'] == 'daemon', 'a good manifest loads')
    first = dict(good_tool, staged='files/a/shared')
    for path in ('files/a/shared', 'files/a/shared/nested', 'files/a/SHARED'):
        second = dict(good_tool, dest='/usr/local/bin/other', staged=path)
        check(refused(load, unit_toml('a', [first, second]), match='staging path conflicts'),
              f'manifest refuses conflicting staged files at files/a/shared and {path}')
    bad = {
        'a dest outside the allowed directories': (unit_toml('a', [{**good_tool, 'dest': '/usr/bin/tool'}]), 'dest must be'),
        'a group-writable mode': (unit_toml('a', [{**good_tool, 'mode': '0775'}]), 'not writable'),
        'a job file not 0644': (unit_toml('a', [good_tool, {**good_job, 'mode': '0755'}]), 'launchd refuses'),
        'a job file not root\'s': (unit_toml('a', [good_tool, {**good_job, 'owner': 'nobody:wheel'}]), 'launchd refuses'),
        'a duplicate destination': (unit_toml('a', [good_tool]) + unit_toml('b', [good_tool]), 'is also unit a'),
        'two jobs in a unit': (unit_toml('a', [good_job, {**good_job, 'dest': '/Library/LaunchDaemons/com.test.b.plist'}]),
                               'at most one'),
        'off without a job': (unit_toml('a', [good_tool], default_on=False), 'needs a launchd job'),
        'an unknown key': (unit_toml('a', [{**good_tool, 'owners': 'x'}]), 'unknown keys'),
        'a missing source': (unit_toml('a', [{**good_tool, 'source': str(tmp / 'm/none.c')}]), 'no source'),
        'an unknown build': (unit_toml('a', [{**good_tool, 'build': 'make'}]), "build 'make'"),
        'an unknown arch': (unit_toml('a', [{**good_tool, 'arch': 'x86_64'}]), 'arch'),
        'a bad unit name': (unit_toml('A_b', [good_tool]), 'the name must be'),
        'an absolute staged path': (unit_toml('a', [{**good_tool, 'staged': '/tmp/tool'}]), 'a relative path under files/a/'),
        'a staged path outside the unit': (unit_toml('a', [{**good_tool, 'staged': 'files/a/../tool'}]),
                                           'a relative path under files/a/'),
        'a staged path reserved for the installer': (unit_toml('a', [{**good_tool, 'staged': 'manifest.tsv'}]),
                                                    'a relative path under files/a/'),
        'a script without inputs': (unit_toml('a', [{'build': 'script', 'command': ['true'], 'output': 'x',
                                                      'dest': '/usr/local/bin/x', 'mode': '0755'}]), 'needs command'),
        'a staging outside /private/var': ('', 'staging'),
    }
    for what, (text, match) in bad.items():
        if what == 'a staging outside /private/var':
            path = write(tmp / 'm/userland.toml', BASE.replace('/private/var/piano/userland', '/usr/local/stage') + unit_toml('a', [good_tool]))
            check(refused(stage.load_manifest, path, match=match), f'refused: {what}')
        else:
            check(refused(load, text, match=match), f'refused: {what}')
    check(refused(lambda: load(unit_toml('a', [good_tool]), off=['a']), match='no job to turn off'), 'refused: --off of a tool')
    check(refused(lambda: load(unit_toml('a', [good_tool]), on=['zz']), match='no such unit'), 'refused: --on of no unit')
    planned = load(unit_toml('a', [{**good_tool, 'source': str(tmp / 'm/later.c')}], extra='status = "planned"\n'))
    check(planned['units'][0]['planned'], 'a planned unit may name a source that is not written yet')

    def jobs(data, dest='/Library/LaunchDaemons/com.test.a.plist'):
        plan = load(unit_toml('a', [good_tool, good_job]))
        f = {**plan['units'][0]['files'][1], 'dest': dest, 'name': dest.rsplit('/', 1)[1]}
        return stage.check_jobs(plan, [(f, data)])
    check(jobs(job_plist('com.test.a', ['/usr/local/libexec/tool'])) is None, 'check_jobs: a good job')
    check(refused(jobs, job_plist('com.test.b', ['/usr/local/libexec/tool']), match='is not the file name'), 'refused: a Label that is not the file name')
    check(refused(jobs, job_plist('com.test.a', ['/opt/x/tool']), match='neither installed'), 'refused: a program nobody installs')
    check(refused(jobs, job_plist('com.test.a', ['/bin/sh', '/usr/local/libexec/other']), match='does not install'),
          'refused: a /usr/local path the manifest does not install')
    check(refused(jobs, job_plist('com.test.a', ['/usr/local/libexec/tool'], Disabled=True), match='has Disabled'),
          'refused: Disabled written by hand')
    check(refused(jobs, b'not a plist', match='not a property list'), 'refused: a job file that is no plist')

    # --gpu-bundle: a Metal plugin bundle as one more unit (the system layer, docs/data-store.md section 9)
    b = tmp / 'm/T_x.bundle'
    write(b / 'Contents/Info.plist', plistlib.dumps({'CFBundleExecutable': 'T'}))
    write(b / 'Contents/MacOS/T', b'\xcf\xfa\xed\xfe' + bytes(60), 0o644)       # a Mach-O, even without its x bit
    write(b / 'Contents/MacOS/libt.dylib', b'\xcf\xfa\xed\xfe' + bytes(60), 0o755)
    plan = stage.add_gpu_bundles(load(unit_toml('a', [good_tool])), [b])
    unit = plan['units'][-1]
    files = {f['dest']: f for f in unit['files']}
    root = '/Library/GPUBundles/T_x.bundle/Contents'
    check(unit['name'] == 'gpu-t-x' and unit['on'] and sorted(files) == [f'{root}/Info.plist', f'{root}/MacOS/T', f'{root}/MacOS/libt.dylib'],
          '--gpu-bundle: one unit, every file of the bundle at /Library/GPUBundles')
    check(files[f'{root}/Info.plist']['mode'] == '0644' and files[f'{root}/MacOS/T']['mode'] == '0755' and
          files[f'{root}/MacOS/T']['staged'] == 'files/gpu-t-x/Contents/MacOS/T' and all(f['trust'] and f['kind'] == 'file' for f in files.values()),
          '--gpu-bundle: modes, staged paths below the unit, trusted, no job')
    check(refused(stage.add_gpu_bundles, load(unit_toml('a', [good_tool])), [tmp / 'm'], match='not a plugin bundle'), 'refused: --gpu-bundle of no bundle')
    check(refused(stage.add_gpu_bundles, load(unit_toml('a', [good_tool])), [b, b], match='twice'), 'refused: the same bundle twice')
    os.symlink('T', b / 'Contents/MacOS/link')
    check(refused(stage.add_gpu_bundles, load(unit_toml('a', [good_tool])), [b], match='neither a file'), 'refused: a symlink in the bundle')
    (b / 'Contents/MacOS/link').unlink()
    # --hal-bundle (audio/ns4: PianoMicNS.driver, "Mic (noise reduced)"): a Core Audio HAL plug-in as one more unit, its signature seal
    # included (Contents/_CodeSignature/CodeResources)
    h = tmp / 'h/T_x.driver'
    write(h / 'Contents/Info.plist', plistlib.dumps({'CFBundleExecutable': 'T'}))
    write(h / 'Contents/MacOS/T', b'\xcf\xfa\xed\xfe' + bytes(60), 0o644)
    write(h / 'Contents/_CodeSignature/CodeResources', plistlib.dumps({'files': {}}))
    plan = stage.add_hal_bundles(load(unit_toml('a', [good_tool])), [h])
    unit = plan['units'][-1]
    files = {f['dest']: f for f in unit['files']}
    hroot = '/Library/Audio/Plug-Ins/HAL/T_x.driver/Contents'
    check(unit['name'] == 'audio-t-x' and unit['on'] and
          sorted(files) == [f'{hroot}/Info.plist', f'{hroot}/MacOS/T', f'{hroot}/_CodeSignature/CodeResources'],
          '--hal-bundle: one unit, every file of the driver at /Library/Audio/Plug-Ins/HAL, its seal included')
    check(files[f'{hroot}/Info.plist']['mode'] == '0644' and files[f'{hroot}/MacOS/T']['mode'] == '0755' and
          files[f'{hroot}/_CodeSignature/CodeResources']['mode'] == '0644' and
          files[f'{hroot}/MacOS/T']['staged'] == 'files/audio-t-x/Contents/MacOS/T' and
          all(f['trust'] and f['kind'] == 'file' and f['owner'] == 'root:wheel' for f in files.values()),
          '--hal-bundle: root:wheel, 0755 the Mach-O and 0644 the rest, staged below the unit, trusted, no job')
    plan = stage.add_hal_bundles(stage.add_gpu_bundles(load(unit_toml('a', [good_tool])), [b]), [h])
    check([u['name'] for u in plan['units']][-2:] == ['gpu-t-x', 'audio-t-x'], '--gpu-bundle and --hal-bundle together: two units')
    check(refused(stage.add_hal_bundles, load(unit_toml('a', [good_tool])), [b], match='not a plugin bundle'),
          'refused: --hal-bundle of a .bundle (a HAL plug-in is <name>.driver)')
    check(refused(stage.add_hal_bundles, load(unit_toml('a', [good_tool])), [h, h], match='twice'), 'refused: the same driver twice')
    os.symlink('T', h / 'Contents/MacOS/link')
    check(refused(stage.add_hal_bundles, load(unit_toml('a', [good_tool])), [h], match='neither a file'), 'refused: a symlink in the driver')
    (h / 'Contents/MacOS/link').unlink()
    hok = [f'{hroot}/Info.plist', f'{hroot}/MacOS/T', f'{hroot}/Resources/x.dat', f'{hroot}/_CodeSignature/CodeResources']
    hno = ['/Library/Audio/Plug-Ins/HAL/T_x.driver/Info.plist', '/Library/Audio/Plug-Ins/HAL/T_x.bundle/Contents/Info.plist',
           f'{hroot}/MacOS/sub/x', f'{hroot}/MacOS/../../x', f'{hroot}/_CodeSignature/.hidden', '/Library/Audio/Plug-Ins/HAL/x',
           '/Library/GPUBundles/A.bundle/Contents/_CodeSignature/CodeResources', f'{hroot}/Other/x']
    check(all(stage.dest_kind(d) == 'file' for d in hok) and not any(stage.dest_kind(d) for d in hno),
          'dest_kind: a HAL plug-in\'s Contents/Info.plist, MacOS/, Resources/ and _CodeSignature/ files only')
    ok = ['/Library/GPUBundles/A.bundle/Contents/Info.plist', '/Library/GPUBundles/A.bundle/Contents/MacOS/A',
          '/Library/GPUBundles/A.bundle/Contents/Resources/x.metallib', '/usr/local/bin/x', '/usr/local/share/piano/wallpaper/x.png']
    no = ['/Library/GPUBundles/A.bundle/Info.plist', '/Library/GPUBundles/A.bundle/Contents/MacOS/../../x',
          '/Library/GPUBundles/A.bundle/Contents/MacOS/.hidden', '/Library/GPUBundles/x', '/Library/GPUBundles/A.kext/Contents/Info.plist',
          '/Library/GPUBundles/A.bundle/Contents/MacOS/sub/x', '/System/Library/Extensions/A.bundle/Contents/Info.plist',
          '/usr/local/share/x', '/usr/local/share/piano/x', '/usr/local/share/piano/wallpaper/sub/x']
    check(all(stage.dest_kind(d) == 'file' for d in ok) and not any(stage.dest_kind(d) for d in no),
          'dest_kind: a bundle\'s Contents/Info.plist, MacOS/ and Resources/ files only; /usr/local/share/piano/wallpaper/ only')
    pp = '/Library/PreferencePanes/PianoTablet.prefPane/Contents'
    settings = '/Applications/PianoTabletSettings.app/Contents'
    seal = '_CodeSignature/CodeResources'
    pok = [f'{pp}/Info.plist', f'{pp}/MacOS/PianoTablet', f'{pp}/Resources/icon.icns', f'{pp}/{seal}',
           f'{settings}/Info.plist', f'{settings}/MacOS/PianoTabletSettings', f'{settings}/{seal}']
    pno = ['/Library/PreferencePanes/PianoTablet.prefPane/Info.plist', '/Library/PreferencePanes/PianoTablet.bundle/Contents/Info.plist',
           f'{pp}/MacOS/sub/x', f'{pp}/MacOS/../../x', f'{pp}/MacOS/.hidden', f'{pp}/Other/x', '/Library/PreferencePanes/x',
           '/Applications/PianoTabletSettings.app/Info.plist', '/Applications/Other.app/Contents/Info.plist',
           '/Applications/PianoTabletSettings.app/Contents/Resources/x', '/Applications/PianoTabletSettings.app/Contents/MacOS/sub/x']
    check(all(stage.dest_kind(d) == 'file' for d in pok) and not any(stage.dest_kind(d) for d in pno),
          'dest_kind: a preference pane\'s and the settings app\'s Contents files only')
    ra = '/Applications/PianoRemote.app/Contents'
    rok = [f'{ra}/Info.plist', f'{ra}/MacOS/PianoRemote', f'{ra}/Resources/irlib.bin', f'{ra}/Resources/LICENCES.txt', f'{ra}/{seal}']
    rno = ['/Applications/PianoRemote.app/Info.plist', f'{ra}/MacOS/Other', f'{ra}/MacOS/sub/x', f'{ra}/Frameworks/x',
           '/Applications/Other.app/Contents/MacOS/PianoRemote', f'{ra}/Resources/sub/x', f'{ra}/_CodeSignature/other']
    check(all(stage.dest_kind(d) == 'file' for d in rok) and not any(stage.dest_kind(d) for d in rno),
          'dest_kind: the remote app\'s Info.plist, executable, Resources files and CodeResources')
    # The real manifest carries the daemon and both signed settings bundles.
    real = stage.load_manifest(stage.D / 'configs/userland.toml')
    units = {u['name']: u for u in real['units']}
    daemon, pane, app = units['piano-power-settings'], units['piano-tablet-settings-pane'], units['piano-tablet-settings-app']
    check(daemon['on'] and not daemon['planned'] and sorted(f['dest'] for f in daemon['files']) ==
          ['/Library/LaunchDaemons/com.unixnu.piano-power-settings.plist', '/usr/local/libexec/piano-power-settings'],
          'the manifest: piano-power-settings is a default-on daemon, its program and its job')
    for unit, root, name in ((pane, pp, 'PianoTablet'), (app, settings, 'PianoTabletSettings'),
                             (units['piano-monitor-app'], '/Applications/PianoMonitor.app/Contents', 'PianoMonitor')):
        files = {f['dest']: f for f in unit['files']}
        exe, resource_seal = files[f'{root}/MacOS/{name}'], files[f'{root}/{seal}']
        check(not unit['planned'] and exe['trust'] and exe['mode'] == '0755' and f'{root}/Info.plist' in files and
              resource_seal['mode'] == '0644' and not resource_seal['trust'] and
              exe['command'] == resource_seal['command'] and exe['inputs'] == resource_seal['inputs'],
              f'the manifest: {name} stages the executable and the seal from the same bundle build')
    probs = []
    stage.check_file({'dest': f'{pp}/MacOS/PianoTablet', 'build': 'cc', 'arch': stage.FAT_ARCH, 'mode': '0755', 'source': 'configs/userland.toml'},
                     {'name': 'u', 'planned': False}, probs)
    check(not probs, 'a fat cc file that is trusted passes the manifest check (every slice\'s CDHash derived from the staged file)')
    remote = units.get('piano-remote-app')
    check(remote is not None and remote['on'] and not remote['planned'] and
          {f['dest']: (f['mode'], f['trust'], f['build']) for f in remote['files']} ==
          {'/Applications/PianoRemote.app/Contents/MacOS/PianoRemote': ('0755', True, 'script'),
           '/Applications/PianoRemote.app/Contents/Info.plist': ('0644', True, 'copy'),
           '/Applications/PianoRemote.app/Contents/Resources/irlib.bin': ('0644', False, 'script'),
           '/Applications/PianoRemote.app/Contents/Resources/LICENCES.txt': ('0644', False, 'script'),
           f'{ra}/{seal}': ('0644', False, 'script')},
          'the manifest: piano-remote-app stages the trusted executable, Info.plist, resources and resource seal')
    bundle_files = [{**good_tool, 'dest': f'{ra}/MacOS/PianoRemote'},
                    {**good_tool, 'dest': f'{ra}/Resources/irlib.bin', 'mode': '0644'}]
    check(refused(load, unit_toml('remote', bundle_files), match=f'missing {ra}/{seal}'),
          'refused: a signed app with resources and no CodeResources entry')
    check(refused(load, unit_toml('remote', bundle_files + [{**good_tool, 'dest': f'{ra}/{seal}', 'mode': '0644'}]),
                  match='mode 0644 and trust = false'), 'refused: a resource seal marked trusted')
    probs = []
    stage.check_file({'dest': f'{pp}/MacOS/PianoTablet', 'build': 'cc', 'arch': stage.FAT_ARCH, 'trust': False, 'mode': '0755',
                      'source': 'configs/userland.toml'}, {'name': 'u', 'planned': False}, probs)
    check(not probs, 'a fat cc file with trust = false passes the manifest check')


# ---- 2. the installer --------------------------------------------------------------------------------------------------------

LAUNCHCTL = r'''#!/bin/sh
# launchctl's stand-in: "domain/label" lines in $LAUNCHD/loaded, $LAUNCHD/disabled, $LAUNCHD/enabled; every call in $LAUNCHD/calls
L=$LAUNCHD
touch "$L/loaded" "$L/disabled" "$L/enabled"
echo "$*" >> "$L/calls"
case "$1" in
  print) grep -qxF "$2" "$L/loaded" || exit 113 ;;
  print-disabled) while read -r x; do case $x in "$2"/*) printf '\t"%s" => disabled\n' "${x#"$2"/}" ;; esac; done < "$L/disabled" ;;
  bootstrap) label=$(basename "$3" .plist)
    if grep -qxF "$2/$label" "$L/disabled"; then echo "Bootstrap failed: 119: Service is disabled" >&2; exit 119; fi
    if [ "$(plutil -extract Disabled raw -o - "$3" 2>/dev/null)" = true ] && ! grep -qxF "$2/$label" "$L/enabled"; then
      echo "Bootstrap failed: 119: Service is disabled" >&2; exit 119; fi
    if grep -qxF "$2/$label" "$L/loaded"; then echo "Bootstrap failed: 5: Input/output error" >&2; exit 5; fi
    echo "$2/$label" >> "$L/loaded" ;;
  bootout) grep -vxF "$2" "$L/loaded" > "$L/loaded.new"; mv "$L/loaded.new" "$L/loaded" ;;
  kickstart) grep -qxF "$3" "$L/loaded" ;;
  *) exit 64 ;;
esac
'''


class Rig:
    """A scratch root for install.sh: stage/ (the staged directory), root/ (standing for /), bin/ (stand-ins), launchd/ (state)."""

    def __init__(self, tmp, shell):
        self.tmp, self.shell = tmp, shell
        for d in ('stage', 'root', 'bin', 'launchd'):
            shutil.rmtree(tmp / d, ignore_errors=True)
            (tmp / d).mkdir(parents=True)
        write(tmp / 'bin/launchctl', LAUNCHCTL, 0o755)
        write(tmp / 'bin/logger', '#!/bin/sh\nexit 0\n', 0o755)
        write(tmp / 'root/dev/console', '')
        self.env = {**os.environ, 'PATH': f'{tmp / "bin"}:{os.environ["PATH"]}', 'LAUNCHD': str(tmp / 'launchd'),
                    'PIANO_USERLAND_ROOT': str(tmp / 'root'), 'PIANO_USERLAND_NOCHOWN': '1'}
        self.uid = os.getuid()

    def files(self, units):
        """Stage UNITS ([(name, on, [(dest, mode, bytes)])]) through stage.staging_tree, as stage.py would."""
        built = []
        for name, on, files in units:
            for dest, mode, data in files:
                kind = stage.dest_kind(dest)
                f = {'unit': name, 'dest': dest, 'name': dest.rsplit('/', 1)[1], 'kind': kind, 'owner': 'root:wheel', 'mode': mode,
                     'on': on, 'sha256': sha(data)}
                if dest.startswith(stage.GPU_BUNDLES + '/'):
                    f['staged'] = f'files/{name}/' + dest.split('.bundle/', 1)[1]
                if kind != 'file':
                    f['label'] = plistlib.loads(data)['Label']
                built.append((f, data))
        tree = stage.staging_tree({'staging': '/private/var/piano/userland'}, built)
        stage.sync_tree(self.tmp / 'stage', tree)
        return tree

    def run(self, mode='--boot'):
        (self.tmp / 'launchd/calls').write_text('')
        r = sh([self.shell, str(self.tmp / 'stage/install.sh'), mode], timeout=120, env=self.env, capture_output=True, text=True)
        self.calls = (self.tmp / 'launchd/calls').read_text().splitlines()
        return r.returncode, r.stdout + r.stderr

    def loaded(self):
        return set((self.tmp / 'launchd/loaded').read_text().split()) if (self.tmp / 'launchd/loaded').exists() else set()

    def root(self, dest):
        return self.tmp / 'root' / dest.lstrip('/')


def charge_default_tests(tmp):
    rig = Rig(tmp, '/bin/sh')
    dest = '/Library/Preferences/com.unixnu.piano.plist'
    path = rig.root(dest)
    stage.seed_charge_limit(rig.root('/'))
    check(plistlib.loads(path.read_bytes()) == {'ChargeLimit': 'off'} and path.stat().st_mode & 0o777 == 0o644,
          'charge default: fresh Data seed explicitly ships off')
    old = {'ChargeLimit': 'on', 'LidCloseOnPower': 'sleep'}
    path.write_bytes(plistlib.dumps(old, fmt=plistlib.FMT_BINARY))
    stage.seed_charge_limit(rig.root('/'))
    seed = path.read_bytes()
    check(seed.startswith(b'bplist00') and plistlib.loads(seed) == {**old, 'ChargeLimit': 'off'},
          'charge default: base seed with the old 80/75 hold keeps other keys and plist format')
    stage.seed_charge_limit(rig.root('/'))
    check(path.read_bytes() == seed, 'charge default: restaging off is byte-identical')
    # Install the power-settings unit over both possible owner choices.
    plan = stage.load_manifest(D / 'configs/userland.toml')
    power = next(u for u in plan['units'] if u['name'] == 'piano-power-settings')
    scoped = dict(plan, units=[power])
    stage.sync_tree(tmp / 'stage', stage.staging_tree(scoped, stage.build_all(scoped, tmp / 'build')))
    for choice in ('off', 'on'):
        before = plistlib.dumps({**old, 'ChargeLimit': choice})
        path.write_bytes(before)
        code, _ = rig.run('--live')
        check(code == 0 and path.read_bytes() == before, f'live install preserves existing ChargeLimit={choice}')


def en0_wifi_service_tests(tmp):
    name = 'piano-en0-wifi-service'
    label = f'com.unixnu.{name}'
    plan = stage.load_manifest(D / 'configs/userland.toml')
    unit = next(u for u in plan['units'] if u['name'] == name)
    scoped = dict(plan, units=[unit])
    built = stage.build_all(scoped, tmp / 'build')
    rig = Rig(tmp / 'install', '/bin/sh')
    stage.sync_tree(rig.tmp / 'stage', stage.staging_tree(scoped, built))
    code, out = rig.run('--boot')
    check(code == 0 and rig.loaded() == {f'system/{label}'}, 'en0: boot registers exactly the root job' + (out if code else ''))
    exe = '/usr/local/libexec/' + name
    job = plistlib.loads(rig.root(f'/Library/LaunchDaemons/{label}.plist').read_bytes())
    log = f'/private/var/log/{name}.log'
    check(job['ProgramArguments'] == [exe] and job['UserName'] == 'root' and
          job['RunAtLoad'] and not job.get('KeepAlive') and job['StandardOutPath'] == job['StandardErrorPath'] == log,
          'en0: staged job runs once at load and both streams go to its persistent log')
    check(len(built) == 2 and all(rig.root(f['dest']).read_bytes() == data and f['owner'] == 'root:wheel' and
          rig.root(f['dest']).stat().st_mode & 0o777 == int(f['mode'], 8) for f, data in built),
          'en0: installed executable and job match the staged bytes and modes')
    code, out = rig.run('--check')
    check(code == 0, 'en0: installer --check accepts both files' + (out if code else ''))


def bundle_seal_tests(tmp):
    print('2a. signed app install')
    app = tmp / 'source/PianoRemote.app'
    contents = app / 'Contents'
    exe = contents / 'MacOS/PianoRemote'
    exe.parent.mkdir(parents=True)
    shutil.copy2(build_c(tmp / 'build', 'remote', 'int main(void) { return 0; }\n'), exe)
    write(contents / 'Info.plist', plistlib.dumps({'CFBundleExecutable': 'PianoRemote',
          'CFBundleIdentifier': 'com.example.piano.remote', 'CFBundlePackageType': 'APPL'}))
    write(contents / 'Resources/irlib.bin', b'sealed resource fixture\n')
    sh(['codesign', '--force', '--sign', '-', str(app)], timeout=60, check=True)
    dest = '/Applications/PianoRemote.app'
    seal = '_CodeSignature/CodeResources'
    files = [{'source': str(contents / name), 'dest': f'{dest}/Contents/{name}',
              'mode': '0755' if name.startswith('MacOS/') else '0644', 'trust': name.startswith('MacOS/')}
             for name in ('MacOS/PianoRemote', 'Info.plist', 'Resources/irlib.bin', seal)]
    manifest = write(tmp / 'userland.toml', BASE + unit_toml('remote', files))
    plan = stage.load_manifest(manifest)
    built = stage.build_all(plan, tmp / 'build')
    rig = Rig(tmp / 'install', '/bin/sh')
    stage.sync_tree(rig.tmp / 'stage', stage.staging_tree(plan, built))
    code, output = rig.run('--boot')
    check(code == 0, 'the signed app installs through install.sh --boot' + (f'\n{output}' if code else ''))
    installed_seal = rig.root(f'{dest}/Contents/{seal}')
    check(installed_seal.is_file() and installed_seal.stat().st_mode & 0o777 == 0o644 and
          installed_seal.read_bytes() == (contents / seal).read_bytes(), 'the original CodeResources installs as 0644')
    check([f['dest'] for f, _ in built if f['cdhash']] == [f'{dest}/Contents/MacOS/PianoRemote'],
          'only the bundle executable has a trust CDHash')
    command = ['codesign', '--verify', '--deep', '--strict', str(rig.root(dest))]
    signed = sh(command, timeout=60, capture_output=True, text=True)
    check(signed.returncode == 0, 'strict codesign verification passes on the installed app' + signed.stderr)
    installed_seal.unlink(missing_ok=True)
    missing = sh(command, timeout=60, capture_output=True, text=True)
    check(missing.returncode != 0, 'strict codesign verification refuses the same app without CodeResources')


def legacy_aqua_overlay_tests(tmp):
    print('2a. legacy Aqua overlay retirement')
    name = 'com.unixnu.piano-aerial-idle-still.plist'
    dest = '/Library/LaunchAgents/' + name
    legacy = b'''<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>Label</key><string>com.unixnu.piano-aerial-idle-still</string>
    <key>ProgramArguments</key><array>
        <string>/bin/sh</string>
        <string>/usr/local/libexec/piano-aerial-idle-still</string>
        <string>first-login</string>
    </array>
    <key>LimitLoadToSessionType</key><string>Aqua</string>
    <key>RunAtLoad</key><true/>
</dict>
</plist>
'''
    app = tmp / 'source/PianoMonitor.app'
    files = {
        'Contents/Info.plist': (D / 'tooling/native/piano-monitor-app/Info-app.plist').read_bytes(),
        'Contents/PkgInfo': b'APPL????',
        'Contents/MacOS/PianoMonitor': build_c(tmp / 'build', 'monitor', 'int main(void) { return 0; }\n').read_bytes(),
        'Contents/Library/LaunchAgents/' + name: (D / 'tooling/native/piano-monitor-app/LaunchAgents' / name).read_bytes(),
    }
    for path, data in files.items():
        write(app / path, data, 0o755 if '/MacOS/' in path else 0o644)
    sh(['codesign', '--force', '--sign', '-', str(app)], timeout=60, check=True)
    sh(['codesign', '--verify', '--strict', str(app)], timeout=60, check=True)
    seal = 'Contents/_CodeSignature/CodeResources'
    files['Contents/MacOS/PianoMonitor'] = (app / 'Contents/MacOS/PianoMonitor').read_bytes()
    files[seal] = (app / seal).read_bytes()
    worker = '/usr/local/libexec/piano-first-login'
    launch_job = (HERE / 'login-items/com.unixnu.piano-first-login.plist').read_bytes()
    label = Path(name).stem
    old_service = 'gui/501/' + label
    bundled_service = 'gui/0/' + label
    for shell in SHELLS:
        tag = Path(shell).name
        rig = Rig(tmp / tag, shell)
        path = rig.root(dest)
        launchd = tmp / tag / 'launchd'
        queue = rig.root('/private/var/db/piano-userland/login-items/pending/501')
        shim = LAUNCHCTL.replace('  print) grep -qxF "$2" "$L/loaded" || exit 113 ;;', f'''  print)
    grep -qxF "$2" "$L/loaded" || exit 1
    case "$2" in
      {old_service}) printf '\\tpath = %s\\n' '{dest}' ;;
      {bundled_service}) printf '\\tpath = %s\\n' '{stage.AGENT_DIR + name}' ;;
    esac ;;''').replace('  bootout) ', '  bootout) [ ! -f "$L/block" ] || exit 1; ').replace('  print)\n', '''  asuser)
    printf '%s %s\n' "$2" "$8" >> "$L/registration"
    case "$8" in --configure-login-items) echo main-enabled ;; esac
    exit 0 ;;
  print)
''')
        write(tmp / tag / 'bin/launchctl', shim, 0o755)
        rig.files([
            ('piano-monitor-app', True, [('/Applications/PianoMonitor.app/' + p, '0755' if '/MacOS/' in p else '0644', data)
                                         for p, data in files.items()]),
            ('piano-first-login', True, [(worker, '0755', (HERE / 'login-items/piano-first-login.sh').read_bytes()),
                                        ('/Library/LaunchDaemons/com.unixnu.piano-first-login.plist', '0644', launch_job)]),
        ])
        write(path, legacy)
        write(launchd / 'loaded', f'{old_service}\n{bundled_service}\n')
        (launchd / 'block').touch()
        code, _ = rig.run('--live')
        check(code != 0 and path.read_bytes() == legacy and old_service in rig.loaded() and not queue.exists()
              and f'bootout {old_service}' in rig.calls,
              f'{tag}: failed legacy bootout leaves the wrapper available for retry')
        (launchd / 'block').unlink()
        code, output = rig.run('--boot')
        check(code == 0 and not path.exists() and old_service not in rig.loaded() and bundled_service in rig.loaded()
              and queue.is_file(), f'{tag}: installer retires the unreceipted Aqua shell wrapper and queues the bundled services'
              + (f'\n{output}' if code else ''))
        with (launchd / 'loaded').open('a') as handle:
            handle.write('gui/501\n')
        for mode in ('--boot', '--check'):
            code, output = rig.run(mode)
            check(code == 0 and not any(c.startswith('bootout ') for c in rig.calls)
                  and bundled_service in rig.loaded(), f'{tag}: {mode} leaves the app-owned service in place'
                  + (f'\n{output}' if code else ''))
        registration = launchd / 'registration'
        worker_path = rig.root(worker)
        sh([worker_path], env=rig.env, check=True)
        done = queue.parent.parent / 'done'
        check((done / '501').is_file() and '501 --configure-login-items' in registration.read_text(),
              f'{tag}: the queued profile converges at first GUI login')
        write(tmp / tag / 'bin/stat', '''#!/bin/sh
if [ "$1" = -f ] && [ "$2" = %u ]; then echo 502; else exec /usr/bin/stat "$@"; fi
''', 0o755)
        with (launchd / 'loaded').open('a') as handle:
            handle.write('gui/502\n')
        sh([worker_path], env=rig.env, check=True)
        check((done / '502').read_bytes() == (done / '501').read_bytes() and
              '502 --configure-login-items' in registration.read_text(),
              f'{tag}: the worker discovers a new console account without reinstalling')
        before = registration.read_bytes()
        sh([worker_path], env=rig.env, check=True)
        check(registration.read_bytes() == before, f'{tag}: the worker leaves a completed account alone')
        prior_manifest = tmp / tag / 'prior-manifest.tsv'
        write(prior_manifest, ''.join(
            line for line in (tmp / tag / 'stage/manifest.tsv').read_text().splitlines(keepends=True)
            if f'\t{stage.MONITOR}\t' in line))
        sh([worker_path, '--revert', prior_manifest], env=rig.env, check=True)
        check((done / '501').read_text() == (done / '502').read_text() == 'main\n' and
              '--revert-login-items' not in registration.read_text(),
              f'{tag}: rollback removes only registrations outside the prior profile')
        custom = legacy + b'\n'
        write(path, custom)
        code, output = rig.run('--live')
        check(code != 0 and 'unrecognized legacy Aqua job kept' in output and path.read_bytes() == custom
              and not any(c.startswith('bootout ') for c in rig.calls),
              f'{tag}: an edited loose job is preserved and reported')
        path.unlink()
        path.symlink_to('missing.plist')
        code, output = rig.run('--check')
        check(code != 0 and 'legacy Aqua job still present' in output and path.is_symlink(),
              f'{tag}: --check reports a dangling loose plist link')


def boot_quiet_install_tests(tmp):
    print('2a. boot quiet install and rollback')
    unit = 'piano-boot-quiet'
    label = 'com.unixnu.' + unit
    helper = '/usr/local/libexec/piano-boot-quiet.sh'
    daemon = '/Library/LaunchDaemons/' + label + '.plist'
    helper_body = b'''#!/bin/sh
state=$PIANO_USERLAND_ROOT/private/var/db/piano-userland/boot-quiet
[ "$1" = --rollback ] || exit 2
grep -qxF system/com.unixnu.piano-boot-quiet "$LAUNCHD/loaded" && exit 3
[ ! -f "$state/fail" ] || exit 4
rm -f "$state/receipt.tsv" "$state/powernap.orig"
'''
    job = plistlib.loads((HERE / Path(daemon).name).read_bytes())
    check(job['RunAtLoad'] and job['ProgramArguments'] == ['/bin/sh', helper, '--boot'] and not job.get('KeepAlive'),
          'boot quiet launches the packaged helper once at boot or install')
    for shell in SHELLS:
        tag = Path(shell).name
        rig = Rig(tmp / tag, shell)
        policy = rig.root('/private/var/db/piano-userland/boot-quiet/receipt.tsv')
        on_files = [(helper, '0755', helper_body), (daemon, '0644', plistlib.dumps(job))]
        off_files = [on_files[0], (daemon, '0644', plistlib.dumps({**job, 'Disabled': True}))]
        rig.files([(unit, True, on_files[:1])])
        code, _ = rig.run()
        check(code != 0 and not rig.root(helper).exists(), f'{tag}: incomplete policy manifest is refused before file writes')
        tree = rig.files([(unit, True, on_files)])
        staged_helper = next(key for key in tree if key.endswith('/piano-boot-quiet.sh'))
        (rig.tmp / 'stage' / staged_helper).write_text('torn copy')
        code, _ = rig.run()
        check(code != 0 and f'system/{label}' not in rig.loaded(), f'{tag}: torn boot quiet helper prevents bootstrap')
        rig.files([(unit, True, on_files)])
        code, _ = rig.run('--live')
        check(code == 0 and f'system/{label}' in rig.loaded(), f'{tag}: complete boot quiet unit installs and loads')
        write(policy, 'prior override\n')
        rig.files([(unit, False, off_files)])
        code, _ = rig.run('--live')
        check(code == 0 and not policy.exists() and f'system/{label}' not in rig.loaded() and rig.root(helper).is_file(),
              f'{tag}: off unloads the job before restoring policy and leaves both unit files')
        rig.files([(unit, True, on_files)])
        code, _ = rig.run()
        check(code == 0 and f'system/{label}' in rig.loaded() and not (policy.parent / 'retiring').exists(),
              f'{tag}: on after off clears retirement and loads the job again')
        write(policy, 'prior override\n')
        write(policy.parent / 'fail', '')
        rig.files([])
        code, _ = rig.run('--live')
        file_receipt = rig.root('/private/var/db/piano-userland/receipt.tsv')
        check(code != 0 and policy.exists() and (policy.parent / 'retiring').is_file()
              and rig.root(helper).is_file() and rig.root(daemon).is_file()
              and file_receipt.read_text().count(unit + '\t') == 2, f'{tag}: rollback failure keeps policy, both files and file receipts')
        (policy.parent / 'fail').unlink()
        code, _ = rig.run('--live')
        check(code == 0 and not policy.exists() and not rig.root(helper).exists() and not rig.root(daemon).exists(),
              f'{tag}: successful retry restores policy before removing both files')


def installer_tests(tmp):
    print('2. installer')
    tool = b'#!/bin/sh\necho tool\n'
    daemon = job_plist('com.test.d', ['/usr/local/libexec/tool'], KeepAlive=True)
    off = plistlib.dumps({**plistlib.loads(job_plist('com.test.off', ['/usr/local/libexec/tool'])), 'Disabled': True})
    agent = job_plist('com.test.ag', ['/usr/local/libexec/tool'])
    units = [('d', True, [('/usr/local/libexec/tool', '0755', tool), ('/Library/LaunchDaemons/com.test.d.plist', '0644', daemon)]),
             ('off', False, [('/Library/LaunchDaemons/com.test.off.plist', '0644', off)]),
             ('ag', True, [('/Library/LaunchAgents/com.test.ag.plist', '0644', agent)]),
             ('cli', True, [('/usr/local/bin/cli', '0755', b'#!/bin/sh\necho cli\n')])]
    for shell in SHELLS:
        tag = Path(shell).name
        rig = Rig(tmp / tag, shell)
        rig.files(units)
        code, out = rig.run()
        gui = f'gui/{rig.uid}'
        check(code == 0, f'{tag}: the first install succeeds')
        check(all(rig.root(d).is_file() for _, _, fs in units for d, _, _ in fs), f'{tag}: every file in place')
        check(oct(rig.root('/usr/local/libexec/tool').stat().st_mode & 0o7777) == '0o755' and
              oct(rig.root('/Library/LaunchDaemons/com.test.d.plist').stat().st_mode & 0o7777) == '0o644', f'{tag}: modes as the manifest says')
        check(rig.loaded() == {'system/com.test.d', f'{gui}/com.test.ag'}, f'{tag}: the on daemon and the agent loaded, the off one not')
        check((tmp / tag / 'root/private/var/db/piano-userland/receipt.tsv').read_text().count('\n') == 5, f'{tag}: the receipt has the five files')
        check('--boot done: ok' in (tmp / tag / 'root/private/var/db/piano-userland/last.txt').read_text(), f'{tag}: last.txt')
        code, out = rig.run()
        check(code == 0 and 'changed:)' in out and not [c for c in rig.calls if c.split()[0] in ('bootstrap', 'bootout', 'kickstart')],
              f'{tag}: a second run changes nothing and touches no job')
        code, out = rig.run('--check')
        check(code == 0 and 'com.test.off: off' in out, f'{tag}: --check passes, the off job reported off')
        rig.root('/usr/local/libexec/tool').write_bytes(b'#!/bin/sh\necho changed by hand\n')
        os.chmod(rig.root('/usr/local/bin/cli'), 0o700)
        code, out = rig.run('--check')
        check(code == 1 and '/usr/local/libexec/tool: sha256' in out and '/usr/local/bin/cli: 0700, the manifest\'s 0755' in out,
              f'{tag}: --check finds a changed file and a changed mode')
        code, out = rig.run('--live')
        check(code == 0 and 'kickstart -k system/com.test.d' in rig.calls and rig.root('/usr/local/libexec/tool').read_bytes() == tool and
              oct(rig.root('/usr/local/bin/cli').stat().st_mode & 0o7777) == '0o755', f'{tag}: repaired; the loaded daemon restarted (kickstart -k)')
        units2 = [('d', True, [('/usr/local/libexec/tool', '0755', tool),
                               ('/Library/LaunchDaemons/com.test.d.plist', '0644', job_plist('com.test.d', ['/usr/local/libexec/tool']))]),
                  *units[1:]]
        rig.files(units2)
        code, out = rig.run('--live')
        check(code == 0 and 'bootout system/com.test.d' in rig.calls and
              any(c.startswith('bootstrap system ') and c.endswith('com.test.d.plist') for c in rig.calls) and 'system/com.test.d' in rig.loaded(),
              f'{tag}: a changed job file: bootout and bootstrap')
        flipped = plistlib.dumps({**plistlib.loads(units2[0][2][1][2]), 'Disabled': True}, fmt=plistlib.FMT_XML)
        rig.files([('d', False, [units2[0][2][0], (units2[0][2][1][0], '0644', flipped)]), *units2[1:]])
        code, out = rig.run('--live')
        check(code == 0 and 'com.test.d: off now' in out and 'system/com.test.d' not in rig.loaded(), f'{tag}: a loaded job turned off: booted out')
        rig.files(units2)
        code, out = rig.run('--live')
        check(code == 0 and 'system/com.test.d' in rig.loaded(), f'{tag}: and on again: loaded')
        staged = tmp / tag / 'stage/files/cli/cli'
        staged.write_bytes(b'torn')
        rig.root('/usr/local/bin/cli').unlink()
        code, out = rig.run()
        check(code == 1 and 'a torn copy' in out and not rig.root('/usr/local/bin/cli').exists(), f'{tag}: a torn staged file is not installed')
        rig.files(units2)
        rig.run()
        (tmp / tag / 'launchd/loaded').write_text(f'{gui}/com.test.ag\n')
        (tmp / tag / 'launchd/disabled').write_text('system/com.test.d\n')
        code, out = rig.run()
        check(code == 0 and 'turned off by the owner' in out and 'system/com.test.d' not in rig.loaded(), f'{tag}: the owner\'s launchctl disable is kept')
        code, out = rig.run('--check')
        check(code == 0 and 'turned off by the owner' in out, f'{tag}: --check accepts a job the owner turned off')
        (tmp / tag / 'launchd/disabled').write_text('')
        (tmp / tag / 'launchd/enabled').write_text('system/com.test.off\n')
        rig.root('/Library/LaunchDaemons/com.test.off.plist').unlink()
        rig.run()
        check('system/com.test.off' not in rig.loaded(), f'{tag}: an off job is never loaded by the installer')
        (tmp / tag / 'root/dev/console').unlink()
        (tmp / tag / 'launchd/loaded').write_text('')
        code, out = rig.run()
        check('com.test.ag: an agent; nobody is logged in' in out and f'{gui}/com.test.ag' not in rig.loaded(), f'{tag}: nobody logged in: the agent waits')
        write(tmp / tag / 'root/dev/console', '')
        rig.root('/usr/local/bin/cli').write_bytes(b'#!/bin/sh\necho the owner\'s own\n')
        rig.files([u for u in units2 if u[0] not in ('d', 'cli')])
        (tmp / tag / 'launchd/loaded').write_text('system/com.test.d\n')
        code, out = rig.run()
        check(code == 0 and not rig.root('/usr/local/libexec/tool').exists() and not rig.root('/Library/LaunchDaemons/com.test.d.plist').exists()
              and 'bootout system/com.test.d' in rig.calls, f'{tag}: a unit dropped from the manifest: removed, its job booted out')
        check(rig.root('/usr/local/bin/cli').exists() and 'changed since it was installed: left' in out, f'{tag}: a dropped file changed since is left')
        check(sh([shell, str(tmp / tag / 'stage/install.sh'), '--bogus'], timeout=60, env=rig.env, capture_output=True).returncode == 2,
              f'{tag}: an unknown mode is refused')
        layer_tests(tmp, shell, tag)


def reload_tests(tmp):
    print('2a. release stage waits for launchd to finish removing a job')
    label = 'com.test.reload'
    dest = f'/Library/LaunchDaemons/{label}.plist'
    service = f'system/{label}'
    # The old service disappears only after launchd has been polled twice.
    # Even then, the first bootstrap returns a transient I/O error.
    launchctl = LAUNCHCTL.replace('  print) ', '''  print)
    if [ -f "$L/exiting" ]; then
      if [ -f "$L/polled" ]; then
        grep -vxF "$2" "$L/loaded" > "$L/loaded.new"; mv "$L/loaded.new" "$L/loaded"
        rm "$L/exiting"
        touch "$L/busy"
      else touch "$L/polled"; fi
    fi
    ''').replace('  bootout) grep -vxF "$2" "$L/loaded" > "$L/loaded.new"; mv "$L/loaded.new" "$L/loaded" ;;',
                  '  bootout) touch "$L/exiting" ;;').replace('  bootstrap) ', '''  bootstrap)
    if [ -f "$L/busy" ]; then
      rm "$L/busy"; echo 'Bootstrap failed: 5: Input/output error' >&2; exit 5
    fi
    ''')
    for shell in SHELLS:
        tag = Path(shell).name
        rig = Rig(tmp / tag, shell)
        write(rig.tmp / 'bin/launchctl', launchctl, 0o755)
        write(rig.tmp / 'bin/sleep', '#!/bin/sh\nexit 0\n', 0o755)
        for keep_alive in (True, False):
            plist = job_plist(label, ['/usr/bin/true'], KeepAlive=keep_alive)
            rig.files([('reload', True, [(dest, '0644', plist)])])
            code, out = rig.run('--live')
        bootout = f'bootout {service}'
        following = rig.calls[rig.calls.index(bootout) + 1:] if bootout in rig.calls else []
        check(code == 0 and f'{label}: reloaded in system' in out and service in rig.loaded() and
              following[:2] == [f'print {service}'] * 2 and len(following) == 4 and
              following[2] == following[3] and following[2].startswith('bootstrap system '),
              f'{tag}: fresh stage polls for the old system service and retries a transient bootstrap failure')


def layer_tests(tmp, shell, tag):
    """The system layer (docs/data-store.md section 9) on the owner's Data: the base seed's plugin is in place, not installed by
    install.sh; the layer replaces one file and adopts two; taking the layer out gives the base's files back."""
    rig = Rig(tmp / f'{tag}-layer', shell)
    c = '/Library/GPUBundles/T.bundle/Contents'
    base = {f'{c}/Info.plist': (b'<plist/>', 0o644), f'{c}/MacOS/T': (b'exe', 0o755), f'{c}/MacOS/libx.dylib': (b'old dylib', 0o755)}
    for dest, (data, mode) in base.items():
        write(rig.root(dest), data, mode)
    cli = ('cli', True, [('/usr/local/bin/cli', '0755', b'#!/bin/sh\necho cli\n')])
    layer = ('gpu-t', True, [(f'{c}/Info.plist', '0644', b'<plist/>'), (f'{c}/MacOS/T', '0755', b'exe'),
                             (f'{c}/MacOS/libx.dylib', '0755', b'new dylib')])
    prev = tmp / f'{tag}-layer/root/private/var/db/piano-userland/prev'
    rig.files([cli, layer])
    code, out = rig.run('--live')
    check(code == 0 and rig.root(f'{c}/MacOS/libx.dylib').read_bytes() == b'new dylib' and
          rig.root(f'{c}/MacOS/T').read_bytes() == b'exe', f'{tag}: layer: the changed file installed, the same ones adopted')
    check(all((prev / d.lstrip('/')).read_bytes() == data for d, (data, _) in base.items()) and out.count('was not installed by this installer') == 3
          and not (prev / 'usr/local/bin/cli').exists(), f'{tag}: layer: a copy of each base file it took over, none of a new file')
    check((tmp / f'{tag}-layer/stage/files/gpu-t/Contents/MacOS/libx.dylib').is_file(),
          f'{tag}: layer: staged below its unit with the bundle\'s paths')
    code, out = rig.run('--live')
    check(code == 0 and 'changed:)' in out and (prev / c.lstrip('/') / 'MacOS/libx.dylib').read_bytes() == b'old dylib',
          f'{tag}: layer: a second run changes nothing; the copy is still the base\'s file')
    layer2 = ('gpu-t', True, [*layer[2][:2], (f'{c}/MacOS/libx.dylib', '0755', b'newer dylib')])
    rig.files([cli, layer2])
    code, out = rig.run('--live')
    check(code == 0 and rig.root(f'{c}/MacOS/libx.dylib').read_bytes() == b'newer dylib' and
          (prev / c.lstrip('/') / 'MacOS/libx.dylib').read_bytes() == b'old dylib', f'{tag}: layer: an update; the copy stays the base\'s')
    rig.files([cli])
    code, out = rig.run('--live')
    check(code == 0 and all(rig.root(d).read_bytes() == data for d, (data, _) in base.items()) and out.count('the file it had replaced is back') == 3,
          f'{tag}: layer taken out: the base\'s files back, byte for byte')
    check(not any(p.is_file() for p in prev.rglob('*')) and oct(rig.root(f'{c}/MacOS/T').stat().st_mode & 0o777) == '0o755',
          f'{tag}: layer taken out: no copies left, the modes of before')
    rig.files([cli, layer])
    rig.run('--live')
    rig.root(f'{c}/MacOS/libx.dylib').write_bytes(b'the owner\'s own')
    rig.files([cli])
    code, out = rig.run('--live')
    check(rig.root(f'{c}/MacOS/libx.dylib').read_bytes() == b'the owner\'s own' and (prev / c.lstrip('/') / 'MacOS/libx.dylib').is_file() and
          'changed since it was installed: left' in out, f'{tag}: layer: a file changed after the take-over is left, its copy kept')
    # a HAL plug-in (--hal-bundle) as a layer unit on a root that has no such driver: the bundle's directories made, root:wheel
    # modes as staged, nothing of the base to keep; taking the unit out takes its files out again
    rig = Rig(tmp / f'{tag}-layer-hal', shell)
    hc = '/Library/Audio/Plug-Ins/HAL/T.driver/Contents'
    hal = ('audio-t', True, [(f'{hc}/Info.plist', '0644', b'<plist/>'), (f'{hc}/MacOS/T', '0755', b'exe'),
                             (f'{hc}/_CodeSignature/CodeResources', '0644', b'<plist>seal</plist>')])
    rig.files([cli, hal])
    old_umask = os.umask(0o077)   # the layer apply's umask (layer-common.sh)
    try:
        code, out = rig.run('--live')
    finally:
        os.umask(old_umask)
    check(code == 0 and rig.root(f'{hc}/MacOS/T').read_bytes() == b'exe' and
          rig.root(f'{hc}/_CodeSignature/CodeResources').read_bytes() == b'<plist>seal</plist>' and
          oct(rig.root(f'{hc}/MacOS/T').stat().st_mode & 0o777) == '0o755' and
          oct(rig.root(f'{hc}/Info.plist').stat().st_mode & 0o777) == '0o644' and 'was not installed by this installer' not in out,
          f'{tag}: HAL layer: the driver installed into new directories with its modes, nothing taken over')
    # v13.1y8 (INSTALLED-CLASSIFY.md 1): the layer apply runs install.sh under umask 077; every directory it makes is 0755 at every level
    # (v13.1y7's install -d left PianoMicNS.driver/ at 0700: the HAL plug-in unreadable for coreaudiod's driver service)
    dmode = lambda p: oct(rig.root(p).stat().st_mode & 0o777)
    hdirs = ['/Library/Audio/Plug-Ins/HAL/T.driver', '/Library/Audio/Plug-Ins/HAL/T.driver/Contents', f'{hc}/MacOS', f'{hc}/_CodeSignature']
    check(all(dmode(d) == '0o755' for d in hdirs), f'{tag}: HAL layer under umask 077: every new bundle directory 0755 ({[dmode(d) for d in hdirs]})')
    rig.root('/Library/Audio/Plug-Ins/HAL/T.driver').chmod(0o700)   # as v13.1y7's installer left it
    code, out = rig.run('--check')
    check(code == 1 and 'a plugin bundle directory is 0755' in out, f'{tag}: HAL layer: --check reports a 0700 bundle directory')
    code, out = rig.run('--live')
    check(code == 0 and dmode('/Library/Audio/Plug-Ins/HAL/T.driver') == '0o755' and 'directory 0700 -> 0755 (a plugin bundle directory)' in out and
          'changed:)' in out, f'{tag}: HAL layer: --live repairs the bundle directory with no file change, and logs it')
    code, out = rig.run('--check')
    check(code == 0, f'{tag}: HAL layer: --check passes after the repair')
    rig.files([cli])
    code, out = rig.run('--live')
    check(code == 0 and not any(rig.root(d).exists() for d, _, _ in hal[2]), f'{tag}: HAL layer taken out: its files gone')
    rig = Rig(tmp / f'{tag}-layer2', shell)
    for dest, (data, mode) in base.items():
        write(rig.root(dest), data, mode)
    write(rig.root('/private/var/db/piano-userland/prev'), 'not a directory')
    rig.files([cli, layer])
    code, out = rig.run('--live')
    check(code == 1 and rig.root(f'{c}/MacOS/libx.dylib').read_bytes() == b'old dylib' and 'not installed (gpu-t)' in out and
          rig.root('/usr/local/bin/cli').is_file(), f'{tag}: layer: no copy possible: the base\'s file is not replaced, the rest goes on')


# ---- 3. pmset defaults -------------------------------------------------------------------------------------------------------

PMSET = r'''#!/bin/sh
# pmset's stand-in: -g custom prints $PMSET_CUSTOM; -b/-c KEY VALUE writes powerd's settings file as powerd would; calls in $PMSET_CALLS
echo "$*" >> "$PMSET_CALLS"
if [ "$1" = -g ]; then cat "$PMSET_CUSTOM"; exit 0; fi
case "$1" in -b) s='Battery Power' ;; -c) s='AC Power' ;; *) exit 1 ;; esac
case "$2" in sleep) k='System Sleep Timer' ;; displaysleep) k='Display Sleep Timer' ;; *) k=$2 ;; esac
f=$PIANO_USERLAND_ROOT/Library/Preferences/com.apple.PowerManagement.plist
mkdir -p "$(dirname "$f")"
[ -f "$f" ] || plutil -create xml1 "$f"
plutil -extract "$s" xml1 -o - "$f" > /dev/null 2>&1 || plutil -insert "$s" -dictionary "$f"
plutil -replace "$s.$k" -integer "$3" "$f"
'''
CUSTOM_BATTERY = 'Battery Power:\n Sleep On Power Button 1\n standby              1\n hibernatemode        3\n powernap             1\n' \
                 ' displaysleep         10\n sleep                1\n tcpkeepalive         1\n'
CUSTOM_AC = 'AC Power:\n Sleep On Power Button 1\n hibernatemode        3\n displaysleep         10\n sleep                1\n'


def link_tests(tmp):
    """2c. install.sh kind link (LT-B3, gpu/cryptex2): the y12j -> y12k transition of the plugin rows (three real files under
    /private/var/ngpu/addons -> stage.gpu_app2_layer's app2 rows: the bundle real under app-library, the addons Mach-Os links), the
    check, the receipt, a tampered link repaired, the way back to files, a non-installer file kept and put back, under sh and dash."""
    print('2c. installer: link rows (app2 layout)')
    macho = b'\xcf\xfa\xed\xfe' + b'plugin' * 10
    vk = b'\xcf\xfa\xed\xfe' + b'vulkan' * 10
    info = b'<plist>info</plist>\n'
    files = [('Contents/Info.plist', info), ('Contents/MacOS/NativeAdrenoMetal', macho), ('Contents/MacOS/libvulkan_freedreno.dylib', vk)]
    unit = 'gpu-nativeadrenometal'
    base = f'{stage.GPU_ADDONS}/NativeAdrenoMetal.bundle'
    app = f'{stage.GPU_APP_LIBRARY}/{stage.GPU_APP_DIR}/NativeAdrenoMetal.bundle'
    view = f'{stage.GPU_APP_POINT}/{stage.GPU_APP_DIR}/NativeAdrenoMetal.bundle'
    plain = [({'unit': unit, 'name': i.rsplit('/', 1)[1], 'owner': 'root:wheel', 'on': True, 'label': '-', 'kind': 'file',
               'mode': '0755' if d[:4] == b'\xcf\xfa\xed\xfe' else '0644', 'staged': f'files/{unit}/{i}', 'sha256': sha(d),
               'dest': f'{base}/{i}'}, d) for i, d in files]
    app2 = stage.gpu_app2_layer(unit, 'NativeAdrenoMetal', files)
    check([f['kind'] for f, _ in app2] == ['file'] * 3 + ['file', 'link', 'link'] and
          [f['dest'] for f, _ in app2][:3] == [f'{app}/{i}' for i, _ in files] and
          [d for f, d in app2 if f['kind'] == 'link'] == [f'{view}/Contents/MacOS/NativeAdrenoMetal'.encode(),
                                                          f'{view}/Contents/MacOS/libvulkan_freedreno.dylib'.encode()],
          'gpu_app2_layer: the real bundle under app-library first, then the addons Info.plist real and both Mach-Os links into the App view')
    tree = stage.staging_tree({'staging': '/private/var/piano/userland'}, app2)
    check(tree[f'files/{unit}/links/Contents/MacOS/NativeAdrenoMetal'][0] == f'{view}/Contents/MacOS/NativeAdrenoMetal'.encode() and
          sum(1 for n in tree if n.startswith(f'files/{unit}/')) == 5,
          'the staging: the three bundle files once (shared by both trees) and the two link targets')
    refused(stage.gpu_app2_layer, unit, 'NativeAdrenoMetal', [('Contents/Info.plist', info)], match='no Mach-O')
    for shell in [s for s in ('/bin/sh', '/bin/dash') if Path(s).exists()]:
        tag = Path(shell).name
        rig = Rig(tmp / tag, shell)

        def stage_rows(rows):
            stage.sync_tree(rig.tmp / 'stage', stage.staging_tree({'staging': '/private/var/piano/userland'}, rows))

        receipt = rig.root('/private/var/db/piano-userland/receipt.tsv')
        stage_rows(plain)
        code, out = rig.run()
        check(code == 0 and rig.root(f'{base}/Contents/MacOS/NativeAdrenoMetal').read_bytes() == macho, f'{tag}: base: the y12j files')
        stage_rows(app2)
        code, out = rig.run('--live')
        lk = rig.root(f'{base}/Contents/MacOS/NativeAdrenoMetal')
        check(code == 0 and lk.is_symlink() and os.readlink(lk) == f'{view}/Contents/MacOS/NativeAdrenoMetal' and
              os.readlink(rig.root(f'{base}/Contents/MacOS/libvulkan_freedreno.dylib')) == f'{view}/Contents/MacOS/libvulkan_freedreno.dylib',
              f'{tag}: app2: the addons Mach-Os replaced by links into the App view\n{out}')
        check(rig.root(f'{app}/Contents/MacOS/NativeAdrenoMetal').read_bytes() == macho and
              not rig.root(f'{base}/Contents/Info.plist').is_symlink() and rig.root(f'{base}/Contents/Info.plist').read_bytes() == info,
              f'{tag}: app2: the real bundle under app-library, the addons Info.plist still a real file')
        check(not list(rig.root(base).rglob('*.piano-link')) and
              not rig.root('/private/var/db/piano-userland/prev').exists(),
              f'{tag}: app2: no temporary link left, nothing kept in prev/ (the replaced files were the installer\'s own)')
        rows = [l.split('\t') for l in receipt.read_text().splitlines()]
        check(sorted((r[1], r[8]) for r in rows) == sorted((f['kind'], f['dest']) for f, _ in app2),
              f'{tag}: app2: the receipt lists the six rows with their kinds')
        code, out = rig.run('--check')
        check(code == 0, f'{tag}: app2: --check passes\n{out}')
        code, out = rig.run('--boot')
        check(code == 0 and 'link ->' not in out and 'changed:)' in out, f'{tag}: app2: a second run changes nothing\n{out}')
        lk.unlink(); os.symlink('/elsewhere/NativeAdrenoMetal', lk)
        code, out = rig.run('--check')
        check(code == 1 and 'link target SHA-256' in out, f'{tag}: a tampered link: --check fails')
        code, out = rig.run('--boot')
        check(code == 0 and os.readlink(lk) == f'{view}/Contents/MacOS/NativeAdrenoMetal', f'{tag}: a tampered link is put right')
        lk.unlink(); lk.write_bytes(macho)
        code, out = rig.run('--check')
        check(code == 1 and 'not a symbolic link' in out, f'{tag}: a file where a link belongs: --check fails')
        rig.run('--boot')
        check(lk.is_symlink(), f'{tag}: a file where a link belongs is replaced by the link')
        stage_rows(plain)
        code, out = rig.run('--live')
        check(code == 0 and not lk.is_symlink() and lk.read_bytes() == macho and
              rig.root(f'{base}/Contents/MacOS/libvulkan_freedreno.dylib').read_bytes() == vk,
              f'{tag}: back to the y12j rows: the links replaced by the files (not adopted through the link)\n{out}')
        check(not rig.root(f'{app}/Contents/MacOS/NativeAdrenoMetal').exists() and
              not rig.root(f'{app}/Contents/Info.plist').exists(),
              f'{tag}: back to the y12j rows: the app-library files removed (no longer in the manifest)')
        code, out = rig.run('--check')
        check(code == 0, f'{tag}: back to the y12j rows: --check passes\n{out}')
        # a link row taken out of the manifest: the link is removed; a non-installer file it replaced comes back
        rig2 = Rig(tmp / (tag + '-own'), shell)
        own = rig2.root(f'{base}/Contents/MacOS/NativeAdrenoMetal')
        own.parent.mkdir(parents=True); own.write_bytes(b'owner file')
        stage.sync_tree(rig2.tmp / 'stage', stage.staging_tree({'staging': '/private/var/piano/userland'}, app2))
        code, out = rig2.run()
        check(code == 0 and own.is_symlink() and
              rig2.root(f'/private/var/db/piano-userland/prev{base}/Contents/MacOS/NativeAdrenoMetal').read_bytes() == b'owner file',
              f'{tag}: a file the installer did not place is kept in prev/ before the link replaces it\n{out}')
        stage.sync_tree(rig2.tmp / 'stage', stage.staging_tree({'staging': '/private/var/piano/userland'}, []))
        code, out = rig2.run()
        check(code == 0 and not own.is_symlink() and own.read_bytes() == b'owner file' and
              not rig2.root(f'{base}/Contents/MacOS/libvulkan_freedreno.dylib').exists() and
              not rig2.root(f'{base}/Contents/MacOS/libvulkan_freedreno.dylib').is_symlink(),
              f'{tag}: the unit taken out: the kept file is back, the other link removed\n{out}')


def pmset_tests(tmp):
    print('3. pmset defaults')
    script = HERE / 'piano-pmset-defaults.sh'
    for shell in SHELLS:
        tag = Path(shell).name

        def rig(custom):
            base = tmp / f'pm-{tag}'
            shutil.rmtree(base, ignore_errors=True)
            write(base / 'bin/pmset', PMSET, 0o755)
            write(base / 'bin/logger', '#!/bin/sh\nexit 0\n', 0o755)
            write(base / 'custom', custom)
            env = {**os.environ, 'PATH': f'{base / "bin"}:{os.environ["PATH"]}', 'PIANO_USERLAND_ROOT': str(base / 'root'),
                   'PMSET_CUSTOM': str(base / 'custom'), 'PMSET_CALLS': str(base / 'calls')}
            return base, env

        def run(base, env):
            (base / 'calls').write_text('')
            r = sh([shell, str(script)], timeout=120, env=env, capture_output=True, text=True)
            return r.returncode, r.stdout, [c for c in (base / 'calls').read_text().splitlines() if not c.startswith('-g')]

        def prefs(base, source, key):
            r = sh(['plutil', '-extract', f'{source}.{key}', 'raw', '-o', '-',
                    str(base / 'root/Library/Preferences/com.apple.PowerManagement.plist')], timeout=60, capture_output=True, text=True)
            return r.stdout.strip() if r.returncode == 0 else None

        base, env = rig(CUSTOM_BATTERY + CUSTOM_AC)
        code, out, calls = run(base, env)
        check(code == 0 and calls == ['-b sleep 5', '-b displaysleep 2', '-b hibernatemode 0', '-b standby 0', '-b powernap 0',
                                      '-b tcpkeepalive 0', '-c sleep 0', '-c displaysleep 10'], f'{tag}: both sources set, in order')
        check(prefs(base, 'Battery Power', 'System Sleep Timer') == '5' and prefs(base, 'AC Power', 'System Sleep Timer') == '0',
              f'{tag}: powerd\'s settings hold the timers')
        code, out, calls = run(base, env)
        check(code == 0 and calls == [], f'{tag}: once: a second boot calls nothing')
        base, env = rig(CUSTOM_BATTERY.replace(' standby              1\n', '') + CUSTOM_AC)
        code, out, calls = run(base, env)
        check('-b standby 0' not in calls and 'left out (not offered here): standby' in out, f'{tag}: a key this model lacks is left out and said so')
        base, env = rig(CUSTOM_AC)
        code, out, calls = run(base, env)
        check(calls == ['-c sleep 0', '-c displaysleep 10'] and 'Battery Power: not offered by pmset yet' in out,
              f'{tag}: no battery yet: AC only, battery later')
        write(base / 'custom', CUSTOM_BATTERY + CUSTOM_AC)
        code, out, calls = run(base, env)
        check(calls[:1] == ['-b sleep 5'] and not [c for c in calls if c.startswith('-c')], f'{tag}: the battery once it appears, AC not again')
        base, env = rig(CUSTOM_BATTERY + CUSTOM_AC)
        sh([str(base / 'bin/pmset'), '-b', 'sleep', '15'], timeout=60, env=env, check=True)
        code, out, calls = run(base, env)
        check(not [c for c in calls if c.startswith('-b')] and calls == ['-c sleep 0', '-c displaysleep 10'] and
              prefs(base, 'Battery Power', 'System Sleep Timer') == '15', f'{tag}: the owner\'s battery timers first: kept, AC set')
        base, env = rig(CUSTOM_AC)
        run(base, env)
        sh([str(base / 'bin/pmset'), '-b', 'displaysleep', '7'], timeout=60, env=env, check=True)
        write(base / 'custom', CUSTOM_BATTERY + CUSTOM_AC)
        code, out, calls = run(base, env)
        check(calls == [] and 'the owner\'s timers are set' in out and prefs(base, 'Battery Power', 'Display Sleep Timer') == '7',
              f'{tag}: the owner\'s change after a partial run is kept')


KEYBOARDS = ('20555-6900-0', '20564-6900-0', '20565-6900-0', '4178-6900-0')


def keyboard_tests(tmp):
    print('3b. keyboard types')
    script = HERE / 'piano-keyboard-type.sh'
    # under /tmp: this Mac's cfprefsd accepts a write to a path in the per-user temporary directory (/var/folders) and drops it
    tmp = Path(tempfile.mkdtemp(prefix='userland-kb-', dir='/tmp'))
    for shell in SHELLS:
        tag = Path(shell).name
        case = 0

        def rig(plist=None):
            nonlocal case
            case += 1   # a fresh path per case: cfprefsd caches a domain by its path
            base = tmp / f'kb-{tag}-{case}'
            write(base / 'bin/logger', '#!/bin/sh\nexit 0\n', 0o755)
            prefs = base / 'root/Library/Preferences/com.apple.keyboardtype.plist'
            prefs.parent.mkdir(parents=True)
            if plist is not None:
                prefs.write_bytes(plistlib.dumps(plist))
            env = {**os.environ, 'PATH': f'{base / "bin"}:{os.environ["PATH"]}', 'PIANO_USERLAND_ROOT': str(base / 'root')}
            return prefs, env

        def run(env):
            r = sh([shell, str(script)], timeout=120, env=env, capture_output=True, text=True)
            return r.returncode, r.stdout

        def types(prefs):
            r = sh(['defaults', 'read', str(prefs.with_suffix('')), 'keyboardtype'], timeout=60, capture_output=True, text=True)
            return dict(re.findall(r'"?([0-9-]+)"? = ([0-9]+);', r.stdout)) if r.returncode == 0 else None

        prefs, env = rig()
        code, out = run(env)
        check(code == 0 and types(prefs) == {k: '40' for k in KEYBOARDS} and 'added ' + ' '.join(KEYBOARDS) in out,
              f'{tag}: no file: the four keyboards added as 40 (ANSI)')
        before = types(prefs)
        code, out = run(env)
        check(code == 0 and 'all four keyboards known already' in out and types(prefs) == before, f'{tag}: the second run changes nothing')
        prefs, env = rig({'keyboardtype': {'1452-591-0': 41, '20555-6900-0': 43}, 'other': 'kept'})
        code, out = run(env)
        got = types(prefs)
        check(code == 0 and got == {'1452-591-0': '41', '20555-6900-0': '43', **{k: '40' for k in KEYBOARDS[1:]}} and
              'already known: 20555-6900-0' in out, f'{tag}: the owner\'s other keyboard and own type for the cover kept, three added')
        r = sh(['defaults', 'read', str(prefs.with_suffix('')), 'other'], timeout=60, capture_output=True, text=True)
        check(r.stdout.strip() == 'kept', f'{tag}: every other key of the file kept')
        prefs, env = rig({'keyboardtype': 'not a dictionary'})
        original = prefs.read_bytes()
        code, out = run(env)
        check(code == 1 and 'could not be added' in out and prefs.read_bytes() == original, f'{tag}: a non-dictionary refused, file unchanged')
        prefs, env = rig()
        shutil.rmtree(prefs.parent)
        code, out = run(env)
        check(code == 1 and 'nothing written' in out and not prefs.exists(), f'{tag}: no Library/Preferences: refused, nothing written')
    shutil.rmtree(tmp, ignore_errors=True)


# ---- 4-7: trust cache, cdhash, seed, live ------------------------------------------------------------------------------------

def btm_tests(tmp):
    script = '/usr/local/libexec/tool'
    for shebang, expected in [(b'#!/bin/sh', True), (b'#!/bin/bash', False), (b'', False)]:
        job = {'ProgramArguments': ['/bin/sh', script, '--run', 'a b']}
        check(stage.name_script(job, {script: shebang}) == expected and
              job['ProgramArguments'] == ([] if expected else ['/bin/sh']) + [script, '--run', 'a b'],
              f'name only directly executable scripts with the same interpreter: {shebang}')


def trust_cache(hash_lists):
    """A trust cache bundle of version 2 modules, one per list of 20-byte hashes."""
    modules = [struct.pack('<I16sI', 2, bytes([i + 1]) * 16, len(hs)) + b''.join(h + bytes([2, 0, 0, 0]) for h in sorted(hs))
               for i, hs in enumerate(hash_lists)]
    offsets, cursor = [], 4 + 4 * len(modules)
    for m in modules:
        offsets.append(cursor)
        cursor += len(m)
    return struct.pack(f'<{len(modules) + 1}I', len(modules), *offsets) + b''.join(modules)


def hashes_of(data, tmp):
    p = write(tmp / 'tc.bin', data)
    import common
    return common.trust_hashes(p)


def module_count(data):
    return struct.unpack_from('<I', data)[0]


def trust_tests(tmp):
    print('4. trust cache')
    a, b, c = (bytes([x]) * 20 for x in (0xaa, 0xbb, 0xcc))
    base = trust_cache([[a]])
    out, added = stage.add_trust(base, [c.hex(), b.hex()])
    check(module_count(out) == 2 and added == [b.hex(), c.hex()] and hashes_of(out, tmp) == {a, b, c}, 'the missing CDHashes as one module, sorted')
    first = struct.unpack_from('<I', out, 4)[0]
    check(out[first + 24:first + 44] == b and out.endswith(base[8:]), 'the new module first, the input\'s modules kept as they were')
    again, added = stage.add_trust(out, [b.hex(), c.hex()])
    check(again == out and added == [], 'all there: the input byte for byte, nothing added')
    d = bytes([0xdd]) * 20
    some, added = stage.add_trust(out, [a.hex(), d.hex()])
    check(added == [d.hex()] and module_count(some) == 3, 'only what is missing is added')

    base39 = trust_cache([[a]] * 39)
    full, _ = stage.add_trust(base39, [b.hex()])
    merged, added = stage.add_trust(full, [c.hex()])
    check(module_count(merged) == 40 and added == [c.hex()] and merged.endswith(base39[160:])
          and hashes_of(merged, tmp) == {a, b, c}, '40-module release merges into its own module, preserving all pinned base bytes')
    check(refused(stage.add_trust, trust_cache([[a]] * 40), [c.hex()], match='reproducible Piano'),
          'a full cache with an unfamiliar first module is refused')


def build_c(tmp, name, text):
    src = write(tmp / f'{name}.c', text)
    out = tmp / name
    sh(['xcrun', 'clang', '-arch', 'arm64', '-mmacosx-version-min=14.0', '-O2', str(src), '-o', str(out)], timeout=300, check=True)
    return out


def cdhash_tests(tmp):
    print('5. cdhash')
    exe = build_c(tmp, 'hello', '#include <stdio.h>\nint main(void) { puts("hello"); return 0; }\n')
    info = sh(['codesign', '-dvvv', str(exe)], timeout=60, capture_output=True, text=True).stderr
    want = re.search(r'^CDHash=([0-9a-f]+)', info, re.M).group(1)
    check(stage.soft_metal().cdhash(exe).hex() == want, f'cdhash = codesign\'s CDHash ({want[:16]}), linker-signed ad hoc')
    check(stage.soft_metal().cdhash(write(tmp / 'script.sh', '#!/bin/sh\n')) is None, 'a script has no CDHash')


def fat_cdhash_tests(tmp):
    """5b. a fat Mach-O: EVERY slice's CDHash derived from the staged bytes (macho_cdhash per slice), and the emitted trust cache
    follows a re-sign of either slice — a carried (stale) pin can never ship (PANE-PLATFORM-REA section 6)."""
    print('5b. fat slice cdhash')
    text = '#include <stdio.h>\nint main(void) { puts("hello"); return 0; }\n'
    src = write(tmp / 'hello.c', text)
    pane = '/Library/PreferencePanes/PianoTablet.prefPane/Contents/MacOS/PianoTablet'
    thin = {}
    for arch in ('arm64', 'arm64e'):
        out = tmp / f'hello.{arch}'
        sh(['xcrun', 'clang', '-arch', arch, '-mmacosx-version-min=14.0', '-O2', str(src), '-o', str(out)], timeout=300, check=True)
        thin[arch] = out
    fat = tmp / 'hello.fat'
    sh(['xcrun', 'lipo', '-create', *[str(p) for p in thin.values()], '-output', str(fat)], timeout=60, check=True)
    sh(['codesign', '--force', '--sign', '-', str(fat)], timeout=60, check=True)
    data = fat.read_bytes()
    slices = stage.fat_slices(data)
    check([name for name, _ in slices] == ['arm64', 'arm64e'] and all(b[:4] == b'\xcf\xfa\xed\xfe' for _, b in slices),
          'fat_slices: both slices, in the file\'s order, each a thin Mach-O')
    hashes = stage.fat_cdhashes(pane, data)
    check(sorted(hashes) == ['arm64', 'arm64e'], f'fat_cdhashes: every slice derived ({", ".join(sorted(hashes))})')
    for arch in ('arm64', 'arm64e'):
        t = tmp / f'x.{arch}'
        sh(['xcrun', 'lipo', '-thin', arch, str(fat), '-output', str(t)], timeout=60, check=True)
        check(stage.soft_metal().cdhash(t).hex() == hashes[arch],
              f'the {arch} slice\'s CDHash = that thin file\'s ({hashes[arch][:16]})')
    base = trust_cache([[bytes([0x11]) * 20]])
    out, added = stage.add_trust(base, [*hashes.values()])
    check(added == sorted(hashes.values(), key=bytes.fromhex) and
          hashes_of(out, tmp) == {bytes([0x11]) * 20, *(bytes.fromhex(h) for h in hashes.values())},
          'the emitted trust cache carries both derived slice CDHashes')
    # the drift the c17 line shipped: the arm64 slice re-signed slice-wise (a new CD identifier), arm64e kept its old seal
    fat2 = tmp / 'hello.resigned.fat'
    resign, keep = tmp / 'resign.arm64', tmp / 'keep.arm64e'
    shutil.copyfile(fat, fat2)
    sh(['xcrun', 'lipo', '-thin', 'arm64', str(fat2), '-output', str(resign)], timeout=60, check=True)
    sh(['xcrun', 'lipo', '-thin', 'arm64e', str(fat2), '-output', str(keep)], timeout=60, check=True)
    sh(['codesign', '--force', '--sign', '-', '--identifier', 'PianoTablet-resigned', str(resign)], timeout=60, check=True)
    sh(['xcrun', 'lipo', '-create', str(resign), str(keep), '-output', str(fat2)], timeout=60, check=True)
    re_signed = stage.fat_cdhashes(pane, fat2.read_bytes())
    check(re_signed['arm64'] != hashes['arm64'] and re_signed['arm64e'] == hashes['arm64e'],
          'a re-sign of the arm64 slice alone moves exactly that slice\'s CDHash')
    out2, added2 = stage.add_trust(base, [*re_signed.values()])
    check(re_signed['arm64'] in added2 and
          hashes_of(out2, tmp) == {bytes([0x11]) * 20, *(bytes.fromhex(h) for h in re_signed.values())},
          'the re-signed staged file: the emitted cache carries its new arm64 CDHash')
    check(bytes.fromhex(hashes['arm64']) not in hashes_of(out2, tmp), 'the stale arm64 pin never ships')
    out3, added3 = stage.add_trust(out, [*re_signed.values()])
    check(added3 == [re_signed['arm64']] and module_count(out3) == 3,
          'a rebuild over the old bundle adds exactly the moved slice (the arm64e pin still valid)')


@contextlib.contextmanager
def attached(raw, readonly=False):
    """RAW (a bare APFS container image) attached and its volume mounted by hdiutil alone, read-only when asked; yields the mount
    point. No diskutil: its mount hung for ten minutes plus on this Mac on 2026-11-14 while hdiutil answered; the old two-step
    (hdiutil -nomount + diskutil mount of ssm.data_volume) is one hdiutil step now."""
    mount = Path(tempfile.mkdtemp(prefix='mnt-', dir=raw.parent))
    # hdiutil answers the mount point through its realpath (/private/var/folders/... where tempfile.mkdtemp gave /var/folders/...;
    # confirmed on the host 2026-11-14: attaching /tmp/... reports mount-point /private/tmp/...). Compare that form.
    mount_real = str(mount.resolve())
    attached = plistlib.loads(sh(['hdiutil', 'attach', '-imagekey', 'diskimage-class=CRawDiskImage', '-nobrowse', '-mountpoint',
                                  str(mount), '-plist'] + (['-readonly'] if readonly else []) + [str(raw)], timeout=300, check=True,
                                 capture_output=True).stdout)['system-entities']
    whole = min((e['dev-entry'] for e in attached), key=lambda d: (len(d), d))   # the image's disk, before its synthesized container
    detached = False
    try:
        if not any(e.get('mount-point') == mount_real for e in attached):   # attached but nothing mounted here: say so, don't read air
            raise SystemExit(f'{raw.name}: hdiutil attached it but mounted no volume at {mount} '
                             f'(entities: {", ".join(e["dev-entry"] for e in attached)})')
        try:
            yield mount
        finally:
            sh(['hdiutil', 'detach', whole], timeout=120, check=True, stdout=subprocess.DEVNULL)
            detached = True
    finally:
        if not detached:   # the refusal above, or a failed detach: force the image off so nothing is left attached
            sh(['hdiutil', 'detach', '-force', whole], timeout=120, check=False, stdout=subprocess.DEVNULL)
        shutil.rmtree(mount, ignore_errors=True)


def unpack(seed, raw):
    logical, extents = stage.soft_metal().packed_ramdisk.regions(seed.read_bytes())
    with raw.open('wb') as h:
        h.truncate(logical)
        for offset, data in extents:
            h.seek(offset)
            h.write(data)
    return raw


BOOT_SCRIPT = 'sleep 0; sh /private/var/settime.sh; while :; do log show --last 25s 2>/dev/null; sleep 20; done'


def make_seed(tmp):
    """A 64 MiB APFS volume named Data (hdiutil), with a boot job like the seed's (settime.sh, then an endless loop) and a stale file
    in the staging directory, packed as DBRDISK1."""
    ssm = stage.soft_metal()
    tmp.mkdir(parents=True, exist_ok=True)
    sh(['hdiutil', 'create', '-size', '64m', '-layout', 'NONE', '-fs', 'APFS', '-volname', 'Data', str(tmp / 'data.dmg')],
       timeout=300, check=True, stdout=subprocess.DEVNULL)
    sh(['hdiutil', 'convert', str(tmp / 'data.dmg'), '-format', 'UDTO', '-o', str(tmp / 'data')], timeout=300, check=True,
       stdout=subprocess.DEVNULL)
    raw = tmp / 'data.cdr'
    with attached(raw) as mnt:
        write(mnt / ssm.BOOT_JOB, plistlib.dumps({'Label': Path(ssm.BOOT_JOB).stem, 'ProgramArguments': ['/bin/sh', '-c', BOOT_SCRIPT],
                                                  'RunAtLoad': True}, fmt=plistlib.FMT_XML))
        write(mnt / 'private/var/settime.sh', 'exit 0\n')
        write(mnt / 'private/var/piano/userland/files/old/stale', 'from an earlier userland\n')
        write(mnt / 'Library/GPUBundles/T.bundle/Contents/MacOS/T', b'the old plugin', 0o755)
        write(mnt / 'Library/GPUBundles/T.bundle/Contents/MacOS/retained.dylib', b'the unchanged backend', 0o755)
    seed = tmp / 'seed/scratch-data.img'
    seed.parent.mkdir()
    ssm.packed_ramdisk.pack(raw, seed)
    raw.unlink()
    (tmp / 'data.dmg').unlink()
    return seed


def test_manifest(tmp):
    tool = write(tmp / 'src/tool.c', '#include <stdio.h>\nint main(void) { puts("tool"); return 0; }\n')
    daemon = write(tmp / 'src/com.test.tool.plist', job_plist('com.test.tool', ['/usr/local/libexec/tool'], KeepAlive=True).decode())
    script = write(tmp / 'src/helper.sh', '#!/bin/sh\necho helper\n', 0o755)
    helper = write(tmp / 'src/com.test.helper.plist', job_plist('com.test.helper', ['/bin/sh', '/usr/local/libexec/helper']).decode())
    text = BASE + unit_toml('tool', [{'source': str(tool), 'build': 'cc', 'dest': '/usr/local/libexec/tool', 'mode': '0755'},
                                     {'source': str(daemon), 'dest': '/Library/LaunchDaemons/com.test.tool.plist', 'mode': '0644'}]) \
        + unit_toml('helper', [{'source': str(script), 'dest': '/usr/local/libexec/helper', 'mode': '0755'},
                               {'source': str(helper), 'dest': '/Library/LaunchDaemons/com.test.helper.plist', 'mode': '0644'}],
                    default_on=False) \
        + unit_toml('cli', [{'source': str(tool), 'build': 'cc', 'dest': '/usr/local/bin/tool2', 'mode': '0755'}])
    return write(tmp / 'userland.toml', text)


def stage_run(*args, env=None):
    environment = {k: v for k, v in os.environ.items() if not k.startswith('PIANO_GPU_ADDON')}
    environment.update(env or {})
    r = sh([sys.executable, str(HERE / 'stage.py'), *map(str, args)], timeout=720, capture_output=True, text=True, env=environment)
    return r.returncode, r.stdout + r.stderr


def addon_tests(tmp):
    """PIANO_GPU_ADDON (gpu/safari1): the seed's own plugin cloned to /private/var/ngpu/addons/<name>.bundle, the view's source for
    sheng-gpu-addon=1; copy keeps /Library/GPUBundles, move removes it; a Mach-O outside the trust cache, move against a staged
    --gpu-bundle, a bad mode and a live layer are refused."""
    print('6b. GPU addon (PIANO_GPU_ADDON, a 64 MiB APFS image)')
    seed = make_seed(tmp)
    manifest = test_manifest(tmp)
    trust = write(tmp / 'seed/kernel.macho.trustcache', trust_cache([[bytes([0x11]) * 20]]))
    bundle = tmp / 'T.bundle'
    write(bundle / 'Contents/Info.plist', plistlib.dumps({'CFBundleExecutable': 'T'}))
    exe = build_c(tmp, 'T', '#include <stdio.h>\nint main(void) { puts("plugin"); return 0; }\n')
    write(bundle / 'Contents/MacOS/T', exe.read_bytes(), 0o755)
    want_cd = stage.soft_metal().cdhash(bundle / 'Contents/MacOS/T').hex()
    base = tmp / 'out/base'   # a seed whose /Library/GPUBundles/T.bundle holds a trusted Mach-O, as the recipe seed holds the plugin
    code, text = stage_run('--manifest', manifest, '--seed', seed, '--trust', trust, '--out', base, '--gpu-bundle', bundle)
    check(code == 0, 'the base seed with a trusted plugin' + ('' if code == 0 else ':\n' + text[-2000:]))
    if code:
        return
    seed_a, trust_a = base / 'scratch-data.img', base / 'kernel.macho.trustcache'
    copy = tmp / 'out/copy'
    code, text = stage_run('--manifest', manifest, '--seed', seed_a, '--trust', trust_a, '--out', copy,
                           env={'PIANO_GPU_ADDON': 'copy', 'PIANO_GPU_ADDON_NAME': 'T'})
    check(code == 0 and 'seed GPU addon (copy): /private/var/ngpu/addons/T.bundle' in text,
          'copy: staged' + ('' if code == 0 else ':\n' + text[-2000:]))
    if code == 0:
        rec = json.loads((copy / 'userland.json').read_text())['seed_gpu_addon']
        with attached(unpack(copy / 'scratch-data.img', tmp / 'copy.raw'), readonly=True) as mnt:
            view, kept = mnt / 'private/var/ngpu/addons/T.bundle', mnt / 'Library/GPUBundles/T.bundle'
            same = all((view / f).read_bytes() == (kept / f).read_bytes() for f in ('Contents/Info.plist', 'Contents/MacOS/T',
                                                                                  'Contents/MacOS/retained.dylib'))
            check(same and os.access(view / 'Contents/MacOS/T', os.X_OK), 'copy: the addon holds the seed plugin\'s bytes and modes')
            names = set(sh(['xattr', str(view)], timeout=30, capture_output=True, text=True).stdout.split())
            check(names <= {'com.apple.provenance'}, f'copy: no xattrs carried but the build Mac\'s provenance tag ({sorted(names)})')
            check(oct((mnt / 'private/var/ngpu/addons').stat().st_mode & 0o777) == '0o755', 'copy: the addons directory 0755')
        check(rec['mode'] == 'copy' and rec['gpu_bundles_copy_kept'] and rec['boot_arg'] == 'sheng-gpu-addon=1' and
              {f['path']: f['cdhash'] for f in rec['files']}.get('Contents/MacOS/T') == want_cd,
              'copy: the record names the mode, the boot argument and the Mach-O\'s CDHash')
    move = tmp / 'out/move'
    code, text = stage_run('--manifest', manifest, '--seed', seed_a, '--trust', trust_a, '--out', move,
                           env={'PIANO_GPU_ADDON': 'move', 'PIANO_GPU_ADDON_NAME': 'T'})
    check(code == 0, 'move: staged' + ('' if code == 0 else ':\n' + text[-2000:]))
    if code == 0:
        with attached(unpack(move / 'scratch-data.img', tmp / 'move.raw'), readonly=True) as mnt:
            check((mnt / 'private/var/ngpu/addons/T.bundle/Contents/MacOS/T').read_bytes() == exe.read_bytes() and
                  not (mnt / 'Library/GPUBundles/T.bundle').exists(), 'move: the addon present, /Library/GPUBundles/T.bundle gone')
    app = tmp / 'out/app'   # LT-B3: PIANO_GPU_ADDON_PLACE=app (kernel 0074's App cryptex view)
    code, text = stage_run('--manifest', manifest, '--seed', seed_a, '--trust', trust_a, '--out', app,
                           env={'PIANO_GPU_ADDON': 'move', 'PIANO_GPU_ADDON_NAME': 'T', 'PIANO_GPU_ADDON_PLACE': 'app'})
    check(code == 0, 'app place: staged' + ('' if code == 0 else ':\n' + text[-2000:]))
    if code == 0:
        rec = json.loads((app / 'userland.json').read_text())['seed_gpu_addon']
        with attached(unpack(app / 'scratch-data.img', tmp / 'app.raw'), readonly=True) as mnt:
            real = mnt / 'private/var/ngpu/app-library/Frameworks/T.bundle'
            link = mnt / 'private/var/ngpu/addons/T.bundle'
            check((real / 'Contents/MacOS/T').read_bytes() == exe.read_bytes() and os.access(real / 'Contents/MacOS/T', os.X_OK),
                  'app place: the real bundle in app-library/Frameworks with the seed plugin\'s bytes')
            check(link.is_symlink() and os.readlink(link) == '/System/Volumes/Preboot/Cryptexes/App/System/Library/Frameworks/T.bundle',
                  'app place: the addons entry is the absolute symlink into the App cryptex view')
            check(all(oct(d.stat().st_mode & 0o777) == '0o755' for d in (real.parent, real.parent.parent, link.parent)),
                  'app place: app-library, Frameworks and addons are 0755')
            check(not (mnt / 'Library/GPUBundles/T.bundle').exists(), 'app place + move: /Library/GPUBundles/T.bundle gone')
        check(rec['place'] == 'app' and rec['real'] == '/private/var/ngpu/app-library/Frameworks/T.bundle' and
              {f['path']: f['cdhash'] for f in rec['files']}.get('Contents/MacOS/T') == want_cd, 'app place: the record')
    code, text = stage_run('--manifest', manifest, '--seed', seed_a, '--trust', trust_a, '--out', tmp / 'out/badplace',
                           env={'PIANO_GPU_ADDON': 'copy', 'PIANO_GPU_ADDON_NAME': 'T', 'PIANO_GPU_ADDON_PLACE': 'x'})
    check(code != 0 and 'sle, app, app2 or view3' in text, 'PIANO_GPU_ADDON_PLACE=x: refused')
    code, text = stage_run('--manifest', manifest, '--seed', seed_a, '--trust', trust_a, '--out', tmp / 'out/move2', '--gpu-bundle',
                           bundle, env={'PIANO_GPU_ADDON': 'move', 'PIANO_GPU_ADDON_NAME': 'T'})
    check(code != 0 and 'would put /Library/GPUBundles/T.bundle back' in text, 'move with a staged --gpu-bundle of that name: refused')
    code, text = stage_run('--manifest', manifest, '--seed', seed_a, '--trust', trust, '--out', tmp / 'out/untrusted',
                           env={'PIANO_GPU_ADDON': 'copy', 'PIANO_GPU_ADDON_NAME': 'T'})
    check(code != 0 and 'not in the trust cache' in text, 'a plugin Mach-O outside the trust cache: refused')
    code, text = stage_run('--manifest', manifest, '--seed', seed_a, '--trust', trust_a, '--out', tmp / 'out/bad',
                           env={'PIANO_GPU_ADDON': 'yes'})
    check(code != 0 and 'copy or move' in text, 'PIANO_GPU_ADDON=yes: refused')
    code, text = stage_run('--manifest', manifest, '--seed', seed_a, '--trust', trust_a, '--out', tmp / 'out/none',
                           env={'PIANO_GPU_ADDON': 'copy'})
    check(code != 0 and 'no /Library/GPUBundles/NativeAdrenoMetal.bundle' in text, 'the default name without that plugin: refused')
    code, text = stage_run('--manifest', manifest, '--live', tmp / 'out/live', env={'PIANO_GPU_ADDON': 'copy'})
    check(code != 0 and 'seed-only' in text, 'a live layer with PIANO_GPU_ADDON: refused')
    unset = tmp / 'out/unset'
    code, text = stage_run('--manifest', manifest, '--seed', seed_a, '--trust', trust_a, '--out', unset)
    rec = json.loads((unset / 'userland.json').read_text()) if code == 0 else {}
    check(code == 0 and 'seed_gpu_addon' not in rec and 'seed GPU addon' not in text, 'unset: no addon, no record entry')


def seed_tests(tmp):
    print('6. seed (hdiutil, a 64 MiB APFS image)')
    ssm = stage.soft_metal()
    seed = make_seed(tmp)
    manifest = test_manifest(tmp)
    trust = write(tmp / 'seed/kernel.macho.trustcache', trust_cache([[bytes([0x11]) * 20]]))
    seed_sha, trust_sha = sha(seed.read_bytes()), sha(trust.read_bytes())
    out = tmp / 'out/stage'
    code, text = stage_run('--manifest', manifest, '--seed', seed, '--trust', trust, '--out', out)
    check(code == 0, 'stage.py stages the test seed' + ('' if code == 0 else ':\n' + text[-2000:]))
    if code:
        return
    record = json.loads((out / 'userland.json').read_text())
    staged = {f['dest']: f for f in record['files']}
    check(set(staged) == {'/usr/local/libexec/tool', '/Library/LaunchDaemons/com.test.tool.plist', '/usr/local/libexec/helper',
                          '/Library/LaunchDaemons/com.test.helper.plist', '/usr/local/bin/tool2'}, 'the record lists the five files')
    cd = {staged['/usr/local/libexec/tool']['cdhash'], staged['/usr/local/bin/tool2']['cdhash']}
    check(None not in cd and len(cd) == 2 and staged['/usr/local/libexec/helper']['cdhash'] is None,
          'two Mach-Os with CDHashes (named as installed: they differ), the script none')
    check({h.hex() for h in hashes_of((out / 'kernel.macho.trustcache').read_bytes(), tmp)} == cd | {'11' * 20} and
          module_count((out / 'kernel.macho.trustcache').read_bytes()) == 2, 'the trust cache: the input module and one with both CDHashes')
    check(sha(seed.read_bytes()) == seed_sha and sha(trust.read_bytes()) == trust_sha, 'the input seed and trust cache are unchanged')
    with attached(unpack(out / 'scratch-data.img', tmp / 'check.raw'), readonly=True) as mnt:
        root = mnt / 'private/var/piano/userland'
        on_volume = {p.relative_to(root).as_posix(): p for p in root.rglob('*') if p.is_file()}
        manifest_tsv = (root / 'manifest.tsv').read_text()
        ok = all(sha(on_volume[f'files/{f["unit"]}/{Path(d).name}'].read_bytes()) == f['sha256'] for d, f in staged.items())
        check(ok, 'every staged file on the volume has the record\'s sha256')
        check(set(on_volume) == {'install.sh', 'manifest.tsv', 'SHA256SUMS', *[f'files/{f["unit"]}/{Path(d).name}' for d, f in staged.items()]},
              'the staging directory holds exactly the plan (the stale file removed)')
        check(oct(on_volume['install.sh'].stat().st_mode & 0o777) == '0o755' and
              oct(on_volume['files/tool/com.test.tool.plist'].stat().st_mode & 0o777) == '0o644', 'modes 755/644 on the volume')
        check(sh(['shasum', '-a', '256', '-c', '-s', 'SHA256SUMS'], timeout=60, cwd=root).returncode == 0, 'SHA256SUMS verifies on the volume')
        helper = plistlib.loads(on_volume['files/helper/com.test.helper.plist'].read_bytes())
        check(helper.get('Disabled') is True and '\nhelper\tdaemon\t0\t' in manifest_tsv, 'the off job: Disabled in its plist, on 0 in manifest.tsv')
        job = plistlib.loads((mnt / ssm.BOOT_JOB).read_bytes())['ProgramArguments'][2]
        check(job == BOOT_SCRIPT.replace('settime.sh;', 'settime.sh; sh /private/var/piano/userland/install.sh --boot;', 1),
              'the boot job: install.sh right after settime.sh, before the endless loop')
        with tempfile.TemporaryDirectory(dir=tmp) as e2e:
            e2e = Path(e2e)
            shutil.copytree(root, e2e / 'stage')
            rig = Rig(e2e, SHELLS[0])
            shutil.rmtree(e2e / 'stage')
            shutil.copytree(root, e2e / 'stage')
            code2, out2 = rig.run()
            check(code2 == 0 and rig.loaded() == {'system/com.test.tool'} and
                  sha(rig.root('/usr/local/libexec/tool').read_bytes()) == staged['/usr/local/libexec/tool']['sha256'],
                  'end to end: install.sh from the output seed installs it (the on job loaded, the off one not)')
    before = {n: sha((out / n).read_bytes()) for n in ('scratch-data.img', 'kernel.macho.trustcache', 'userland.json')}
    code, text = stage_run('--manifest', manifest, '--seed', seed, '--trust', trust, '--out', out)
    after = {n: sha((out / n).read_bytes()) for n in before}
    check(code == 0 and 'up to date' in text and before == after, 'the second run: up to date, the outputs byte for byte the same')
    # A first WindowServer can load Metal before the independent boot installer runs.
    # Inspect the real packed APFS output without running install.sh: the loader must already see the new plugin.
    bundle = tmp / 'T.bundle'
    write(bundle / 'Contents/Info.plist', plistlib.dumps({'CFBundleExecutable': 'T'}))
    write(bundle / 'Contents/MacOS/T', b'#!/bin/sh\necho the fixed plugin\n', 0o755)
    gpu_out = tmp / 'out/gpu'
    code_gpu, text_gpu = stage_run('--manifest', manifest, '--seed', seed, '--trust', trust, '--out', gpu_out,
                                   '--gpu-bundle', bundle)
    check(code_gpu == 0, 'GPU seed staging succeeds' + ('' if code_gpu == 0 else ':\n' + text_gpu[-2000:]))
    if code_gpu == 0:
        gpu_record = json.loads((gpu_out / 'userland.json').read_text())
        with attached(unpack(gpu_out / 'scratch-data.img', tmp / 'gpu.raw'), readonly=True) as mnt:
            dest = '/Library/GPUBundles/T.bundle/Contents/MacOS/T'
            check((mnt / dest.lstrip('/')).read_bytes() == (bundle / 'Contents/MacOS/T').read_bytes(),
                  'before any boot job: the GPU loader path already holds the fixed executable')
            check((mnt / 'Library/GPUBundles/T.bundle/Contents/MacOS/retained.dylib').read_bytes() == b'the unchanged backend',
                  'a delta bundle retains the base seed backend')
            check(not (mnt / 'usr/local/libexec/tool').exists(), 'ordinary userland still waits for the root installer')
            check(dest in gpu_record['seed_gpu_files'] and len(gpu_record['seed_gpu_files']) == 2,
                  'the build record distinguishes preinstalled GPU files')
        check(sha(seed.read_bytes()) == seed_sha, 'preinstalling GPU files leaves the recipe seed unchanged')
    code, text = stage_run('--manifest', manifest, '--seed', seed, '--trust', trust, '--out', out, '--force')
    with attached(unpack(out / 'scratch-data.img', tmp / 'check2.raw'), readonly=True) as mnt:
        job = plistlib.loads((mnt / ssm.BOOT_JOB).read_bytes())['ProgramArguments'][2]
        files = {p.relative_to(mnt).as_posix(): sha(p.read_bytes()) for p in (mnt / 'private/var/piano/userland').rglob('*') if p.is_file()}
    record2 = json.loads((out / 'userland.json').read_text())
    check(code == 0 and job.count('install.sh --boot') == 1 and record2['files'] == record['files'] and
          sha((out / 'kernel.macho.trustcache').read_bytes()) == before['kernel.macho.trustcache'],
          f'--force restages: the same files and trust cache, the command once (seed identity {record["outputs"]["seed"]["identity_sha256"][:8]}'
          f' -> {record2["outputs"]["seed"]["identity_sha256"][:8]}: a restage is a new seed)')
    check(len(files) == 8, 'the restaged directory: the same eight files')
    code, text = stage_run('--manifest', manifest, '--seed', seed, '--trust', trust, '--out', seed.parent)
    check(code != 0 and 'would overwrite the input' in text and sha(seed.read_bytes()) == seed_sha, '--out over the input seed is refused')
    code, text = stage_run('--manifest', manifest, '--seed', seed, '--trust', trust, '--out', tmp / 'out/stage-off', '--on', 'helper',
                           '--off', 'tool')
    rec = json.loads((tmp / 'out/stage-off/userland.json').read_text()) if code == 0 else {'files': []}
    onoff = {f['unit']: f['on'] for f in rec['files']}
    check(code == 0 and onoff.get('helper') is True and onoff.get('tool') is False, '--on/--off override the profile for one build')


def live_tests(tmp):
    print('7. live update bundle')
    manifest = test_manifest(tmp / 'l')
    installed = write(tmp / 'l/installed.trustcache', trust_cache([[bytes([0x22]) * 20]]))
    code, text = stage_run('--manifest', manifest, '--live', tmp / 'l/live', '--installed-trust', installed)
    check(code == 0, 'stage.py --live' + ('' if code == 0 else ':\n' + text[-1500:]))
    if code:
        return
    report = json.loads((tmp / 'l/live/live.json').read_text())
    check(sorted(report['untrusted']) == ['/usr/local/bin/tool2', '/usr/local/libexec/tool'] and 'NOT in the installed trust cache' in text,
          'the two new Mach-Os are not in the installed trust cache: said so')
    tc = (tmp / 'l/live/kernel.macho.trustcache').read_bytes()
    check(module_count(tc) == 2 and len(hashes_of(tc, tmp)) == 3, 'the ESP trust cache: the installed one plus a module of the new CDHashes')
    first = (tmp / 'l/live/userland-update.tar').read_bytes()
    stage_run('--manifest', manifest, '--live', tmp / 'l/live', '--installed-trust', installed)
    check((tmp / 'l/live/userland-update.tar').read_bytes() == first, 'the archive is the same byte for byte on a second run')
    with tarfile.open(tmp / 'l/live/userland-update.tar') as tar:
        members = tar.getmembers()
        check(all(m.uid == 0 and m.gid == 0 and m.mtime == 0 for m in members), 'archive entries: owner 0:0, time 0')
        tar.extractall(tmp / 'l/x', filter='tar')
    check(sh(['shasum', '-a', '256', '-c', '-s', 'SHA256SUMS'], timeout=60, cwd=tmp / 'l/x/userland').returncode == 0,
          'the extracted archive verifies against its SHA256SUMS')
    apply = (tmp / 'l/live/apply-update.sh').read_text()
    check(sha(first) in apply and 'install.sh --live' in apply and 'nohup' in apply, 'apply-update.sh names the archive and runs install.sh --live detached')
    check(all(sh([s, '-n', str(tmp / 'l/live/apply-update.sh')], timeout=30).returncode == 0 for s in SHELLS), 'apply-update.sh parses (sh -n)')
    trusted = write(tmp / 'l/all.trustcache', tc)
    code, text = stage_run('--manifest', manifest, '--live', tmp / 'l/live2', '--installed-trust', trusted)
    check(code == 0 and json.loads((tmp / 'l/live2/live.json').read_text())['untrusted'] == [] and
          not (tmp / 'l/live2/kernel.macho.trustcache').exists(), 'every CDHash trusted: live only, no ESP trust cache')
    print('   (configs/userland.toml: every real unit; piano-rotated\'s build runs PianoAuto\'s host tests)')
    code, text = stage_run('--live', tmp / 'real/live', '--installed-trust', installed, '--no-carry')
    check(code == 0, 'configs/userland.toml --live: every real unit builds and checks' + ('' if code == 0 else ':\n' + text[-1500:]))
    if code == 0:
        real = json.loads((tmp / 'real/live/live.json').read_text())
        machos = {f['dest']: f['cdhash'] for f in real['files'] if f['cdhash']}
        check(set(machos) == {'/usr/local/libexec/pianousb-shell', '/usr/local/libexec/piano-rotated', '/usr/local/bin/piano-torch',
                              '/usr/local/bin/piano-ir',
                              '/usr/local/libexec/piano-wifi-join', '/usr/local/libexec/piano-en0-wifi-service', '/usr/local/bin/piano-camera-grab',
                              '/usr/local/libexec/piano-wifi-supplicant', '/usr/local/bin/piano-camera-default',
                              '/usr/local/bin/piano-camera-runtime', '/usr/local/bin/vtenc-probe',
                              '/usr/local/bin/piano-coreimage-compat', '/usr/local/libexec/piano-brightness-sync',
                              '/usr/local/libexec/piano-login-readiness', '/usr/local/libexec/piano-wifi-controls',
                              '/usr/local/libexec/piano-mic-probe', '/usr/local/libexec/piano-keepawake',
                              '/usr/local/libexec/piano-power-settings',
                              '/usr/local/bin/piano-top', '/usr/local/libexec/piano-osk-watch', '/usr/local/libexec/piano-osk-pinyin',
                              stage.MONITOR, stage.MONITOR_JOB, stage.MONITOR_SNAP, stage.SNAP_TRIGGER,
                              '/Applications/PianoRemote.app/Contents/MacOS/PianoRemote',
                              '/Applications/PianoTabletSettings.app/Contents/MacOS/PianoTabletSettings'},   # the fat pane: per-slice CDHashes (slice_cdhashes)
              'staged Mach-Os with CDHashes: ' + ', '.join(f'{Path(d).name} {h[:12]}' for d, h in sorted(machos.items())))
        slices = {f['dest']: f['slice_cdhashes'] for f in real['files'] if f.get('slice_cdhashes')}
        pane_slices = slices.get('/Library/PreferencePanes/PianoTablet.prefPane/Contents/MacOS/PianoTablet') or {}
        check(sorted(pane_slices) == ['arm64', 'arm64e'] and len(set(pane_slices.values())) == 2 and
              {bytes.fromhex(h) for h in pane_slices.values()} <=
              hashes_of((tmp / 'real/live/kernel.macho.trustcache').read_bytes(), tmp),
              'the fat pane: both slice CDHashes derived from the staged file, both in the emitted ESP trust cache')
        jobs = {}
        for f in real['files']:
            if f['kind'] in ('daemon', 'agent'):
                jobs[f['dest']] = plistlib.loads((tmp / 'real/live/staging/files' / f['unit'] / Path(f['dest']).name).read_bytes())
        bad = [d for d, j in jobs.items() if (j.get('Program') or j['ProgramArguments'][0]) in ('/bin/sh', '/bin/bash', '/usr/bin/open')]
        check(jobs and not bad, f'no installed launch job has a shell or open identity: {bad}')
        archs = {d: sh(['lipo', '-archs', str(tmp / 'real/live/staging/files' / f['unit'] / Path(d).name)], timeout=60,
                       capture_output=True, text=True).stdout.strip() for d in machos for f in real['files'] if f['dest'] == d}
        check(set(archs.values()) == {'arm64'}, 'each one thin arm64')
        code, text = stage_run('--live', tmp / 'real/live', '--installed-trust', installed, '--no-carry')
        again = json.loads((tmp / 'real/live/live.json').read_text())
        check(code == 0 and again['archive_sha256'] == real['archive_sha256'], 'the real bundle is reproducible (the build stamps hold)')
        rig = Rig(tmp / 'real/rig', SHELLS[0])
        shutil.rmtree(tmp / 'real/rig/stage')
        shutil.copytree(tmp / 'real/live/staging', tmp / 'real/rig/stage')
        code, out = rig.run()
        want = {'system/com.unixnu.pianousb-shell', 'system/com.unixnu.piano-policy-agent', 'system/com.unixnu.piano-battery-saver',
                'system/com.unixnu.piano-pmset-defaults',
                'system/com.unixnu.piano-still-wallpaper', 'system/com.unixnu.piano-wifi-join', 'system/com.unixnu.piano-en0-wifi-service', 'system/com.unixnu.piano-camera-grab',
                'system/com.unixnu.piano-wifi-supplicant', 'system/com.unixnu.piano-airportd-kick', 'system/com.unixnu.piano-usbnet-address', 'system/com.unixnu.piano-data-concurrent',
                'system/com.unixnu.piano-first-login',
                'system/com.unixnu.piano-brightness-sync', 'system/com.unixnu.piano-keyboard-type', 'system/com.unixnu.piano-osk-first-boot',
                'system/com.unixnu.piano-lw-quiet', 'system/com.unixnu.piano-wifi-controls', 'system/com.unixnu.piano-boot-quiet',
                'system/com.unixnu.piano-keepawake', 'system/com.unixnu.piano-power-settings',
                'system/com.unixnu.piano-spotlight-index', 'system/com.unixnu.piano-spotlight-scope', 'system/com.unixnu.piano-desktop-ux'}
        check(code == 0 and rig.loaded() == want and rig.root('/usr/local/bin/piano-torch').is_file() and
              rig.root('/usr/local/bin/piano-ir').is_file() and
              rig.root('/Library/PreferencePanes/PianoTablet.prefPane/Contents/MacOS/PianoTablet').is_file() and
              rig.root('/Library/PreferencePanes/PianoTablet.prefPane/Contents/Info.plist').is_file() and
              rig.root('/Library/PreferencePanes/PianoTablet.prefPane').stat().st_mode & 0o777 == 0o755 and
              rig.root('/usr/local/share/piano/wallpaper/still.png').read_bytes()[:8] == b'\x89PNG\r\n\x1a\n',
              f'the real staging installed on a scratch root ({sorted(rig.loaded() ^ want) or "as wanted"}): expected jobs '
              'loaded, piano-torch and piano-ir in /usr/local/bin, '
              'the still picture in /usr/local/share/piano/wallpaper')
        code, out = rig.run('--check')
        check(code == 0, 'and --check passes on it')
        # The owner's Data: the base's Metal plugin in place; the real layer with --gpu-bundle over it, then the empty layer
        # (configs/userland-none.toml) takes it all out again (docs/persistent-boot.md section 11.6, the layer's rollback).
        b = tmp / 'real/T.bundle'
        write(b / 'Contents/Info.plist', plistlib.dumps({'CFBundleExecutable': 'T'}))
        write(b / 'Contents/MacOS/T', b'#!/bin/sh\necho the layer\'s plugin\n', 0o755)   # no Mach-O: no CDHash to compute
        code, text = stage_run('--live', tmp / 'real/live-gpu', '--installed-trust', installed, '--gpu-bundle', b, '--no-carry')
        rig = Rig(tmp / 'real/rig2', SHELLS[0])
        base = {'/Library/GPUBundles/T.bundle/Contents/Info.plist': b'<plist>the base\'s</plist>',
                '/Library/GPUBundles/T.bundle/Contents/MacOS/T': b'the base\'s plugin'}
        for dest, data in base.items():
            write(rig.root(dest), data, 0o755)
        shutil.rmtree(tmp / 'real/rig2/stage')
        shutil.copytree(tmp / 'real/live-gpu/staging', tmp / 'real/rig2/stage')
        code1, _ = rig.run('--live')
        installed_files = [f['dest'] for f in json.loads((tmp / 'real/live-gpu/live.json').read_text())['files']]
        code2, text2 = stage_run('--manifest', D / 'configs/userland-none.toml', '--live', tmp / 'real/none', '--installed-trust', installed)
        shutil.rmtree(tmp / 'real/rig2/stage')
        shutil.copytree(tmp / 'real/none/staging', tmp / 'real/rig2/stage')
        code3, out = rig.run('--live')
        left = [d for d in installed_files if d not in base and rig.root(d).exists()]
        check(code1 == 0 and code2 == 0 and code3 == 0 and not left and rig.loaded() == set() and
              all(rig.root(d).read_bytes() == data for d, data in base.items()),
              'the empty layer (configs/userland-none.toml) after the real one: every unit out, every job booted out, the base\'s '
              'plugin back byte for byte' + (f' (left: {left})' if left else ''))


def carry_tests(tmp):
    """7b. --carry (Q31, 2026-11-29): a routine live update keeps the installed addon units byte for byte (the v10-daily update
    pruned four of them); refusals for a missing --carry, a unit it would prune, a tampered staging; the dry run on a scratch root."""
    print('7b. live update: carried addons')
    exe = build_c(tmp, 'diag', '#include <stdio.h>\nint main(void) { puts("diag"); return 0; }\n')
    macho = exe.read_bytes()
    gpu = stage.gpu_app2_layer('gpu-t', 'T', [('Contents/Info.plist', b'<plist>t</plist>\n'), ('Contents/MacOS/T', macho)])
    hal = b'<plist>hal</plist>\n'

    def row(unit, dest, data, mode='0644'):
        return ({'unit': unit, 'dest': dest, 'name': dest.rsplit('/', 1)[1], 'kind': 'file',
                 'staged': f'files/{unit}/{dest.rsplit("/", 1)[1]}', 'owner': 'root:wheel', 'mode': mode,
                 'on': True, 'label': '-', 'sha256': sha(data)}, data)

    addons = [*gpu, row('audio-t', '/Library/Audio/Plug-Ins/HAL/T.driver/Contents/Info.plist', hal),
              row('diag-t', '/usr/local/libexec/piano-diag-t', macho, '0755')]
    stale = [row('stale', '/usr/local/bin/stale', b'#!/bin/sh\necho stale\n', '0755')]
    installed = tmp / 'installed'
    stage.sync_tree(installed, stage.staging_tree({'staging': '/private/var/piano/userland'}, addons + stale))
    base = test_manifest(tmp / 'm')
    manifest = write(tmp / 'm/addons.toml', base.read_text().replace(BASE, BASE + 'addons = ["gpu-t", "audio-t", "diag-t"]\n', 1))
    trust = write(tmp / 'installed.trustcache', trust_cache([[bytes([0x22]) * 20]]))
    live = ('--manifest', manifest, '--installed-trust', trust)
    code, text = stage_run(*live, '--live', tmp / 'o/a')
    check(code != 0 and 'has addons' in text and '--carry' in text, 'a manifest with addons: --live without --carry is refused')
    code, text = stage_run(*live, '--live', tmp / 'o/a', '--carry', installed)
    check(code != 0 and 'would prune: stale' in text, 'an installed unit neither planned nor carried: refused (it would be pruned)')
    code, text = stage_run(*live, '--live', tmp / 'o/a', '--carry', installed, '--drop', 'stale')
    check(code == 0, '--carry with --drop stale' + ('' if code == 0 else ':\n' + text[-1500:]))
    if code:
        return
    new = tmp / 'o/a/staging'
    want_rows = [l for l in (installed / 'manifest.tsv').read_text().splitlines()[1:] if not l.startswith('stale\t')]
    got_rows = (new / 'manifest.tsv').read_text().splitlines()
    check(all(r in got_rows for r in want_rows) and not any(r.startswith('stale\t') for r in got_rows),
          'every addon row carried as installed (unit, kind, mode, owner, sha256, staged path, dest), the dropped unit gone')
    check(all((new / f['staged']).read_bytes() == (installed / f['staged']).read_bytes() for f, _ in addons) and
          (new / 'files/gpu-t/links/Contents/MacOS/T').read_bytes() == f'{stage.GPU_APP_POINT}/Frameworks/T.bundle/Contents/MacOS/T'.encode(),
          'every carried staged file byte for byte, the link target included')
    report = json.loads((tmp / 'o/a/live.json').read_text())
    carried = {f['dest']: f for f in report['files'] if f.get('carried')}
    check(len(carried) == 6 and report['carry']['carried'] == ['gpu-t', 'audio-t', 'diag-t'] and report['carry']['dropped'] == ['stale']
          and sorted(report['carry']['new_units']) == ['cli', 'helper', 'tool'], 'live.json: the carried rows and units, the drop, the new units')
    check(sorted(report['carry']['untrusted_as_installed']) == ['/private/var/ngpu/app-library/Frameworks/T.bundle/Contents/MacOS/T',
                                                                '/usr/local/libexec/piano-diag-t'] and
          not any(d in report['untrusted'] for d in carried) and 'carried, CDHash not in the installed trust cache' in text,
          'carried Mach-Os keep their installed trust (reported, never added to the ESP trust cache)')
    first = (tmp / 'o/a/userland-update.tar').read_bytes()
    code, text = stage_run(*live, '--live', tmp / 'o/b', '--carry', new)
    check(code == 0 and (tmp / 'o/b/userland-update.tar').read_bytes() == first,
          'idempotent: carried again from the staging it made, the same archive byte for byte')
    shutil.copytree(installed, tmp / 'torn')
    (tmp / 'torn/files/diag-t/piano-diag-t').write_bytes(b'torn')
    code, text = stage_run(*live, '--live', tmp / 'o/c', '--carry', tmp / 'torn', '--drop', 'stale')
    check(code != 0 and 'SHA256SUMS says' in text, 'a carried staging whose file differs from its SHA256SUMS: refused')
    code, text = stage_run(*live, '--live', tmp / 'o/d', '--carry', installed, '--drop', 'stale', '--drop', 'diag-t')
    check(code == 0 and 'piano-diag-t' not in (tmp / 'o/d/staging/manifest.tsv').read_text(), '--drop of an addon leaves it out on purpose')
    code, text = stage_run(*live, '--live', tmp / 'o/e', '--no-carry')
    check(code == 0 and 'gpu-t' not in (tmp / 'o/e/staging/manifest.tsv').read_text(), '--no-carry: the plan alone (the old behaviour, explicit)')
    # --carry-file (S2b, 2026-11-29: Turnip 0015 into the carried Metal plugin unit at its installed app-library path, not through a
    # live copy under the App cryptex view): the row stays, its bytes, sha256 and trust are the new file's.
    plug = '/private/var/ngpu/app-library/Frameworks/T.bundle/Contents/MacOS/T'
    exe2 = build_c(tmp, 'diag2', '#include <stdio.h>\nint main(void) { puts("turnip 0015"); return 0; }\n')
    new_cd = stage.soft_metal().cdhash(exe2).hex()
    code, text = stage_run(*live, '--live', tmp / 'o/h', '--carry', installed, '--drop', 'stale', '--carry-file', f'{plug}={exe2}')
    check(code == 0, '--carry-file of the plugin Mach-O' + ('' if code == 0 else ':\n' + text[-1500:]))
    if code == 0:
        rows_h = {l.split('\t')[8]: l.split('\t') for l in (tmp / 'o/h/staging/manifest.tsv').read_text().splitlines()[1:]}
        rows_a = {l.split('\t')[8]: l.split('\t') for l in (tmp / 'o/a/staging/manifest.tsv').read_text().splitlines()[1:]}
        r_h, r_a = rows_h[plug], rows_a[plug]
        check(r_h[6] == sha(exe2.read_bytes()) and r_h[:6] == r_a[:6] and r_h[7:] == r_a[7:] and
              (tmp / 'o/h/staging' / r_h[7]).read_bytes() == exe2.read_bytes(),
              'the replaced row keeps unit, kind, mode, owner, staged path and dest; its sha256 and staged bytes are the new file\'s')
        check(all(rows_h[d] == rows_a[d] for d in rows_a if d != plug), 'every other carried row unchanged')
        rep = json.loads((tmp / 'o/h/live.json').read_text())
        check(rep['carry']['replaced_files'][0]['cdhash'] == new_cd and plug in rep['untrusted'] and
              plug not in rep['carry']['untrusted_as_installed'] and new_cd in rep['trust']['added_cdhashes'],
              'live.json: the replacement recorded, its CDHash added to the trust cache the ESP takes (no longer "as installed")')
        check(bytes.fromhex(new_cd) in hashes_of((tmp / 'o/h/kernel.macho.trustcache').read_bytes(), tmp),
              'the output trust cache holds the new CDHash')
    for bad, why, label in (
            ([f'/usr/local/bin/nosuch={exe2}'], 'no carried row', 'an unknown destination'),
            ([f'/private/var/ngpu/addons/T.bundle/Contents/MacOS/T={exe2}'], 'only a carried plugin bundle file', 'a carried link'),
            ([f'{plug}={write(tmp / "plain.txt", "text")}'], 'not both thin Mach-Os', 'text for a Mach-O'),
            ([f'{plug}={exe2}', f'{plug}={exe2}'], 'given twice', 'the same destination twice')):
        code, text = stage_run(*live, '--live', tmp / 'o/i', '--carry', installed, '--drop', 'stale',
                               *[x for b in bad for x in ('--carry-file', b)])
        check(code != 0 and why in text, f'--carry-file refused: {label}')
    code, text = stage_run(*live, '--live', tmp / 'o/j', '--no-carry', '--carry-file', f'{plug}={exe2}')
    check(code != 0 and 'need --carry' in text, '--carry-file without --carry: refused')
    code, text = stage_run('--manifest', manifest, '--carry', installed, '--seed', tmp / 'none.img', '--trust', trust, '--out', tmp / 'o/s')
    check(code != 0 and 'for a live update' in text, '--carry in seed mode: refused')
    code, text = stage_run(*live, '--live', tmp / 'o/f', '--carry', installed, '--drop', 'stale', '--exclude', 'cli')
    check(code == 0 and '/usr/local/bin/tool2' not in (tmp / 'o/f/staging/manifest.tsv').read_text(), '--exclude leaves a manifest unit out')
    code, text = stage_run(*live, '--live', tmp / 'o/g', '--no-carry', '--exclude', 'nosuch')
    check(code != 0 and 'no such manifest unit' in text, '--exclude of an unknown unit: refused')
    # the dry run: the installed staging on a scratch root, then the update's (install.sh --live): the addons untouched
    for shell in SHELLS:
        tag = Path(shell).name
        rig = Rig(tmp / f'rig-{tag}', shell)
        shutil.rmtree(rig.tmp / 'stage')
        shutil.copytree(installed, rig.tmp / 'stage')
        code1, _ = rig.run('--live')
        before = {f['dest']: (rig.root(f["dest"]).lstat().st_ino, rig.root(f["dest"]).lstat().st_mtime_ns) for f, _ in addons}
        shutil.rmtree(rig.tmp / 'stage')
        shutil.copytree(new, rig.tmp / 'stage')
        code2, out = rig.run('--live')
        after = {f['dest']: (rig.root(f["dest"]).lstat().st_ino, rig.root(f["dest"]).lstat().st_mtime_ns) for f, _ in addons}
        touched = [d for d in before if f'{d}: installed' in out or f'{d}: removed' in out or f'{d}: link' in out]
        check(code1 == 0 and code2 == 0 and before == after and not touched and not rig.root('/usr/local/bin/stale').exists() and
              rig.root('/usr/local/bin/tool2').is_file(), f'{tag}: dry run: the carried addons not rewritten (same inodes), '
              f'the plan installed, the dropped unit removed' + (f' (touched: {touched})' if touched else ''))
        code, out = rig.run('--check')
        check(code == 0, f'{tag}: and install.sh --check passes on the result')


def main():
    quick = '--quick' in sys.argv
    with tempfile.TemporaryDirectory(prefix='userland-test-') as tmp:
        tmp = Path(tmp)
        manifest_tests(tmp / 'm1')
        installer_tests(tmp / 'i')
        reload_tests(tmp / 'reload')
        charge_default_tests(tmp / 'charge')
        if sys.platform == 'darwin':
            bundle_seal_tests(tmp / 'bundle-seal')
            legacy_aqua_overlay_tests(tmp / 'legacy-aqua')
            en0_wifi_service_tests(tmp / 'en0')
        boot_quiet_install_tests(tmp / 'boot-quiet')
        pmset_tests(tmp / 'p')
        keyboard_tests(tmp / 'k')
        btm_tests(tmp / 'b')
        link_tests(tmp / 'l')
        if quick:
            print('(--quick: parts 4-7 skipped)')
        else:
            trust_tests(tmp / 't')
            cdhash_tests(tmp / 'c')
            fat_cdhash_tests(tmp / 'cf')
            seed_tests(tmp / 's')
            addon_tests(tmp / 'a')
            live_tests(tmp / 'v')
            carry_tests(tmp / 'cy')
    print(f'\n{"PASS" if not failures else "FAIL"}: {len(failures)} failure(s)')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
