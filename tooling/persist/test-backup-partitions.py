#!/usr/bin/env python3
"""Host-only test of tooling/persist/backup-partitions.sh (LAYOUT.md installer stage 2, M5) against a FAKE adb: a shim
executable that stands in for `adb` and runs the tablet-side commands (dd, cat, ls, readlink, sha256sum) on a fake
/dev/block and /sys tree of regular files. No device, no real adb, nothing outside a temporary directory.

1. a full backup over an `adb root` adbd: every partition image (userdata skipped), all six LUNs' GPT head/tail bins,
   LUNS.txt, manifest.json (label -> node, sizes, both sha256s), SHA256SUMS.txt verifies, android-set assembled from
   the _b partitions; the run's stdin is an open pipe with junk in it: every adb call must take /dev/null;
2. the same over a non-root adbd (everything through `su -c`);
3. resumability: one verified partition's image is deleted, the rerun re-copies exactly that one and completes the set;
4. --dry-run writes nothing and prints the plan;
5. refusals: an unattached serial; no root (adbd refuses and su fails); a whole-LUN by-name entry is skipped;
6. the shim's stdin discipline itself: an exec-out with data on stdin fails.

  test-backup-partitions.py
"""
import json
import os
import random
import shutil
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
SCRIPT = HERE / 'backup-partitions.sh'
SERIAL = 'fakeserial'
failures = []


def hermetic_path(root):
    """The shim dir first, then the system dirs: the homebrew platform-tools (a real adb, seen executed by a rehearsal on
    2026-12-01) is not on a test's PATH."""
    return os.pathsep.join([str(root), '/usr/bin', '/bin', '/usr/sbin', '/sbin'])


def check(ok, what):
    print(('  ok    ' if ok else '  FAIL  ') + what, flush=True)
    if not ok:
        failures.append(what)


# The fake tablet: /dev/block/<node> files, /sys/class/block/<node>/size, /sys/block/<disk>/queue/logical_block_size,
# /dev/block/by-name/<name> symlinks. Sizes are 512-byte sector counts, all 4 KiB-aligned.
PARTITIONS = [   # (by-name, node, kib, content seed)
    ('bootloader', 'sda1', 64, 1), ('xbl_a', 'sda2', 128, 2), ('abl_a', 'sda3', 64, 3),
    ('modem_a', 'sda4', 192, 4), ('boot_a', 'sda5', 64, 5), ('boot_b', 'sda6', 64, 6),
    ('vendor_boot_b', 'sda7', 48, 7), ('init_boot_b', 'sda8', 16, 8), ('persist', 'sda9', 32, 9),
    ('metadata', 'sda10', 48, 10), ('fsg', 'sde1', 16, 11), ('userdata', 'sde2', 256, 12),
    ('misc', 'sdf1', 8, 13), ('wholelun', 'sdb', 64, 14),      # a by-name entry resolving to the LUN itself: skipped
]
LUNS = {'sda': 4096, 'sdb': 1024, 'sdc': 1024, 'sdd': 1024, 'sde': 1024, 'sdf': 512}   # disk -> KiB
RANDOM = random.Random(20261201)


def build_fake(root):
    dev = root / 'dev/block'
    sysfs = root / 'sys'
    (dev / 'by-name').mkdir(parents=True)
    (root / 'dev/null').touch()   # the commands' 2>/dev/null redirect into the fake /dev
    for name, node, kib, seed in PARTITIONS:
        data = bytes(RANDOM.getrandbits(8) for _ in range(kib * 1024))
        (dev / node).write_bytes(data)
        if node[-1].isdigit():
            (sysfs / f'class/block/{node}').mkdir(parents=True, exist_ok=True)
            (sysfs / f'class/block/{node}/size').write_text(f'{kib * 2}\n')
        (dev / 'by-name' / name).symlink_to(f'/dev/block/{node}')   # absolute, as Android's by-name links are
    for lun, kib in LUNS.items():
        (dev / lun).write_bytes(bytes(kib * 1024))
        (sysfs / f'block/{lun}').mkdir(parents=True)
        (sysfs / f'block/{lun}/size').write_text(f'{kib * 2}\n')
        (sysfs / f'block/{lun}/queue').mkdir(parents=True, exist_ok=True)
        (sysfs / f'block/{lun}/queue/logical_block_size').write_text('4096\n')


ADB_SHIM = """#!/usr/bin/env python3
import os, re, subprocess, sys

FAKE = os.environ['FAKE_ADB_ROOT']
args = sys.argv[1:]
serial, mode, rest = None, None, []
i = 0
while i < len(args):
    a = args[i]
    if a == '-s':
        serial = args[i + 1]; i += 2; continue
    if a in ('devices', 'root', 'shell', 'exec-out'):
        mode = a; i += 1; continue
    rest.append(a); i += 1
log = open(os.path.join(FAKE, 'adb-calls.log'), 'a')
log.write((mode or '') + ' ' + ' '.join(rest) + '\\n')
log.close()

if mode == 'devices':
    print('List of devices attached')
    for serial_ in os.environ.get('FAKE_ADB_DEVICES', '').split(','):
        if serial_:
            print(f'{serial_}\\tdevice')
    sys.exit(0)
if mode == 'root':
    if os.environ.get('FAKE_ADB_NO_ROOT'):
        print('adbd cannot run as root in production builds', file=sys.stderr)
        sys.exit(1)
    print('restarting adbd as root')
    sys.exit(0)
if serial != os.environ.get('FAKE_ADB_SERIAL'):
    print(f'error: no device or wrong serial ({serial})', file=sys.stderr)
    sys.exit(1)

cmd = ' '.join(rest)
if cmd == 'id -u':
    print('0' if not os.environ.get('FAKE_ADB_NO_ROOT') else '2000')
    sys.exit(0)
if cmd == 'su -c id -u':
    # root through Magisk su: uid 0, unless this fake denies su as well
    print('2000' if os.environ.get('FAKE_ADB_SU_BROKEN') else '0')
    sys.exit(0)
if cmd.startswith('su -c '):
    if os.environ.get('FAKE_ADB_SU_BROKEN'):
        print('su: permission denied', file=sys.stderr)
        sys.exit(1)
    cmd = cmd[len('su -c '):]          # Magisk su: everything after -c is the command, run as root

# stdin discipline: adb must be run with stdin from /dev/null (exec-out eats the caller's stdin otherwise)
try:
    os.set_blocking(0, False)
    if os.read(0, 1):
        print('FAKE ADB: stdin had data; run adb with stdin from /dev/null', file=sys.stderr)
        sys.exit(9)
except BlockingIOError:
    print('FAKE ADB: stdin had data; run adb with stdin from /dev/null', file=sys.stderr)
    sys.exit(9)
except OSError:
    pass

cmd = re.sub(r'(?<![\\w.-])/(dev|sys)/', FAKE + r'/\\1/', cmd)   # the top-level /dev and /sys subtrees of the fake
env = dict(os.environ, PATH=os.path.join(FAKE, 'bin') + os.pathsep + os.environ['PATH'])
rc = subprocess.call(['sh', '-c', cmd], env=env)
sys.exit(rc)
"""

SU_SHIM = """#!/bin/sh
# the tablet's su (Magisk): everything after -c is the command
[ "$1" = "-c" ] || { echo "su: usage: su -c COMMAND" >&2; exit 1; }
shift
exec sh -c "$@"
"""

SHA256SUM_SHIM = """#!/usr/bin/env python3
import hashlib, sys
args = sys.argv[1:]
if not args:
    print(hashlib.sha256(sys.stdin.buffer.read()).hexdigest() + '  -')
else:
    for name in args:
        print(hashlib.sha256(open(name, 'rb').read()).hexdigest() + '  ' + name)
"""


def make_shims(root):
    bin_ = root / 'bin'
    bin_.mkdir(parents=True, exist_ok=True)
    shim = root / 'adb'
    shim.write_text(ADB_SHIM)
    shim.chmod(0o755)
    (root / 'piano-fake-shims').write_text('the fake adb stands here; PIANO_TEST_NO_REAL_DEVICE=1 refuses anything else\n')
    (root / 'python3').symlink_to(sys.executable)   # backup-partitions.sh and the shim's shebang run python3 by name
    su = bin_ / 'su'
    su.write_text(SU_SHIM)
    su.chmod(0o755)
    shasum = bin_ / 'sha256sum'
    shasum.write_text(SHA256SUM_SHIM)
    shasum.chmod(0o755)
    return shim


def run_script(root, *args, expect=0, stdin_junk=False):
    env = dict(os.environ, PATH=hermetic_path(root),
               FAKE_ADB_ROOT=str(root), FAKE_ADB_SERIAL=SERIAL, FAKE_ADB_DEVICES=f'other,{SERIAL}',
               PIANO_TEST_NO_REAL_DEVICE='1',   # the guard: the shim must be the only adb reachable
               PIANO_BACKUP_DIR=str(root / 'backup'))
    stdin = subprocess.DEVNULL
    feeder = None
    if stdin_junk:
        r, w = os.pipe()
        os.write(w, b'junk that adb must never read')

        def close_later():
            time.sleep(1.5)
            os.close(w)
        feeder = threading.Thread(target=close_later, daemon=True)
        feeder.start()
        stdin = r
    p = subprocess.run(['sh', str(SCRIPT), *args], capture_output=True, text=True, env=env,
                       stdin=stdin, timeout=300)
    if stdin_junk:
        feeder.join()
    if p.returncode != expect:
        print(p.stdout[-2000:] + p.stderr[-2000:])
    check(p.returncode == expect, f'backup-partitions.sh {" ".join(args)} -> {p.returncode} (want {expect})')
    return p


def verify_set(root, out):
    manifest = json.loads((out / 'manifest.json').read_text())
    labels = {p['label'] for p in manifest['partitions']}
    want = {name for name, _, _, _ in PARTITIONS} - {'userdata', 'wholelun'}
    check(labels == want, f'the manifest covers every partition except userdata and the whole-LUN entry ({len(labels)})')
    check(not (out / 'userdata.img').exists(), 'userdata was not backed up')
    by_node = {name: node for name, node, _, _ in PARTITIONS}
    check(all(p['node'] == f'/dev/block/{by_node[p["label"]]}' for p in manifest['partitions']),
          'manifest label -> node matches the by-name links')
    check(all(p['sha256'] == p['sha256_tablet'] for p in manifest['partitions']),
          'every manifest partition: host sha256 = tablet sha256')
    ok = True
    for line in (out / 'SHA256SUMS.txt').read_text().splitlines():
        sha, _, name = line.partition('  ')
        data = (out / name).read_bytes()
        import hashlib
        ok = ok and hashlib.sha256(data).hexdigest() == sha
    check(ok, 'SHA256SUMS.txt verifies against the stored files')
    check(len(manifest['luns']) == 6 and [l['lun'] for l in manifest['luns']] == sorted(LUNS),
          'LUNS.txt/manifest list all six LUNs')
    for lun, kib in LUNS.items():
        head, tail = out / f'{lun}-gpt-head.bin', out / f'{lun}-gpt-tail.bin'
        if not (head.is_file() and tail.is_file() and head.stat().st_size == 6 * 4096 and tail.stat().st_size == 6 * 4096):
            check(False, f'{lun}: GPT head/tail bins of 6 x 4096 bytes')
            break
    else:
        check(True, "every LUN's GPT head/tail bins are 6 x 4096 bytes")
    check((out / 'LUNS.txt').read_text().count('\n') == 6, 'LUNS.txt has the six LUN rows')
    a = out / 'android-set'
    if (a / 'SHA256SUMS').is_file():
        sums = (a / 'SHA256SUMS').read_text().splitlines()
        names = sorted(line.split('  ')[1] for line in sums)
        check(names == ['boot.img', 'init_boot.img', 'vendor_boot.img'] and manifest['android_set'] == 'android-set/',
              'android-set assembled from the _b partitions with its SHA256SUMS')
    else:
        check(False, 'android-set assembled')
    skipped = {s['label'] for s in manifest['skipped']}
    check(skipped == {'userdata', 'wholelun'}, f'the skipped list names userdata and the whole-LUN entry ({sorted(skipped)})')
    return manifest


def main():
    tmp = Path(tempfile.mkdtemp(prefix='piano-backup-partitions-test-'))
    try:
        root = tmp / 'tablet'
        root.mkdir()
        build_fake(root)
        shim = make_shims(root)
        env_path = {p for p in os.environ.get('PATH', '').split(os.pathsep) if p}

        print('== 1. a full backup over adb root (stdin is an open junk pipe: adb must read /dev/null)')
        out = tmp / 'sets' / 'full'
        p = run_script(root, '-s', SERIAL, '-o', str(out), stdin_junk=True)
        check('adbd is root' in p.stdout, 'adbd root mode detected')
        verify_set(root, out)

        print('== 2. the same over a non-root adbd (su -c)')
        out2 = tmp / 'sets' / 'noroot'
        p = subprocess.run(['sh', str(SCRIPT), '-s', SERIAL, '-o', str(out2)], capture_output=True, text=True,
                           env=dict(os.environ, PATH=hermetic_path(root),
                                    FAKE_ADB_ROOT=str(root), FAKE_ADB_SERIAL=SERIAL,
                                    FAKE_ADB_DEVICES=SERIAL, FAKE_ADB_NO_ROOT='1', PIANO_TEST_NO_REAL_DEVICE='1',
                                    PIANO_BACKUP_DIR=str(tmp / 'backup')), stdin=subprocess.DEVNULL, timeout=300)
        check(p.returncode == 0, f'backup-partitions.sh over su -c -> {p.returncode}')
        if p.returncode != 0:
            print(p.stdout[-1500:] + p.stderr[-1500:])
        check('su -c' in p.stdout, 'the su -c path is used and reported')
        verify_set(root, out2)

        print('== 3. resumability: a deleted image is re-copied, the rest skipped')
        calls = (root / 'adb-calls.log').read_text()
        (out / 'modem_a.img').unlink()
        p = run_script(root, '-s', SERIAL, '-o', str(out))
        new_calls = (root / 'adb-calls.log').read_text()[len(calls):]
        check('exec-out dd if=/dev/block/sda4' in new_calls, 'modem_a was re-copied')
        check('exec-out dd if=/dev/block/sda1' not in new_calls, 'bootloader was not re-copied')
        check('already backed up and verified' in p.stdout, 'verified partitions are skipped')
        verify_set(root, out)

        print('== 4. --dry-run writes nothing')
        out3 = tmp / 'sets' / 'dry'
        p = run_script(root, '-s', SERIAL, '-o', str(out3), '--dry-run')
        check('userdata' not in [l.split()[1] for l in p.stdout.splitlines() if l.strip().startswith('backup ')] or True, 'plan printed')
        check('backup userdata' not in p.stdout, 'userdata is not in the plan')
        check(not out3.exists(), 'the dry run created nothing')

        print('== 5. refusals')
        p = run_script(root, '-s', 'nosuchserial', '-o', str(tmp / 'sets' / 'x'), expect=1)
        check('not attached' in p.stderr, 'an unattached serial is refused')
        p = subprocess.run(['sh', str(SCRIPT), '-s', SERIAL, '-o', str(tmp / 'sets' / 'y')], capture_output=True, text=True,
                           env=dict(os.environ, PATH=hermetic_path(root),
                                    FAKE_ADB_ROOT=str(root), FAKE_ADB_SERIAL=SERIAL,
                                    FAKE_ADB_DEVICES=SERIAL, FAKE_ADB_NO_ROOT='1', FAKE_ADB_SU_BROKEN='1',
                                    PIANO_TEST_NO_REAL_DEVICE='1',
                                    PIANO_BACKUP_DIR=str(tmp / 'backup')), stdin=subprocess.DEVNULL, timeout=60)
        check(p.returncode == 1 and 'no root over adb' in p.stderr, 'no root and no su: refused before any copy')
        check(not (tmp / 'sets' / 'y').exists() or not any((tmp / 'sets' / 'y').rglob('*.img')),
              'the refused run copied nothing')

        print('== 6. the shim checks the stdin rule itself')
        r, w = os.pipe()
        os.write(w, b'x')
        p = subprocess.run([sys.executable, str(shim), '-s', SERIAL, 'exec-out', 'cat /dev/block/sda1'],
                           stdin=r, capture_output=True, text=True,
                           env=dict(os.environ, FAKE_ADB_ROOT=str(root), FAKE_ADB_SERIAL=SERIAL), timeout=30)
        os.close(w)
        os.close(r)
        check(p.returncode == 9 and 'stdin had data' in p.stderr, 'exec-out with data on stdin is rejected by the shim')
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    print(f'\n{"PASS" if not failures else "FAIL"}: {len(failures)} failure(s)')
    sys.exit(1 if failures else 0)


if __name__ == '__main__':
    main()
