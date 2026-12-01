#!/usr/bin/env python3
"""Host-only tests of the 27.3-only ESP and the retirement of linux_rootfs (docs/persistent-boot.md section 13). No tablet, no
fastboot, no backup disk, and no file of out/ or CRITICAL-BACKUP: every fixture is made here, in a temporary directory.

1. common.entry_uses_rootfs.
2. tooling/k273/build-k273-esp.py on a made-up dual ESP (mtools; a stand-in 27.3 collection with its markers and a firmware pin, an
   ADT asking for the 13 GiB window, a 24 GiB DBRDISK1 seed): the 27.3 payload and line byte for byte, the fastboot entry, no 27.0.1
   payload, the record's store facts, the same image twice, the -diag entry only under 1000 bytes; refusals (--expect-*, a base
   that is not its record's, a line without a bound store, a store LBA that is not NativeUfs's place for the seed).
2b. --firmware-dir: a collection pinning two private files and a public one the base lacks; without the option the old refusal; with
   it the three added byte for byte, the record marking the private ones 'private' (no hash anywhere in the record or the output),
   the option inert when nothing is missing (the same image and record); refusals (a file missing from DIR, a wrong size, a wrong
   private hash shown nowhere, a base file that is not the pin's even when DIR has the right one, DIR not a directory).
2c. --sensor-pack: a real SSCPACK1 pack is accepted and a wrong magic, a wrong size field, a short file, one above 4 MiB and a
   missing file are refused (check_sensor_pack); the builder stages it at EFI/UniXNU/piano-sensors.pack byte for byte, marks it
   private, replaces the base's stale pack and refuses an invalid pack without leaving a build.
3. tablet.sh discard-info / discard / zero on a fake sysfs: the partition guard (never the disk, never another partition).
4. maint-session.py against test-persist.py's fake tablet, on a made-up GPT (linux_rootfs small, holding the 27.0.1 store header
   place LBA 68119455; linux_data and the ESP where they are), the 27.3 store bound at the end of linux_data, a boot_a v5 stand-in:
   the 27.3-only gate (map's "IS the one this ESP resumes" line; esp-final refuses a store bound elsewhere, of another seed,
   unbound, blank, a record whose window is not NativeUfs's place, and an 8 GiB FD under the 13 GiB ESP), the install and its
   rollback (installed.json follows), rootfs-backup (pieces, a broken stream retried, a stopped run resumed, gzip with the exact
   checks), rootfs-clear's refusals (no backup, a damaged piece, a changed partition, another geometry, an ESP of no record or of a
   record whose menu is not the image's, the dual ESP) and its success (discard, and a device that keeps data after a discard:
   zeros), check and map after it, rollback esp-final refused while linux_rootfs is cleared under a 27.0.1 default, rollback
   rootfs-clear (and resumed), and at the end every region as it was.
  test-k273-only.py [--keep DIR]
"""
import argparse
import gzip
import hashlib
import importlib.util
import json
import os
import plistlib
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import common  # noqa: E402

D = HERE.parents[1]
sys.path.insert(0, str(D / 'tooling/kc/tests'))
sys.path.insert(0, str(D / 'tooling/adt'))
from kc_fixture import kc_bytes, prelink_plist  # noqa: E402
import boot_args  # noqa: E402

spec = importlib.util.spec_from_file_location('test_persist', HERE / 'test-persist.py')
tp = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tp)

B, MiB = common.LBA, 1 << 20
PY = sys.executable
BUILDER = D / 'tooling/k273/build-k273-esp.py'
MAINT = HERE / 'maint-session.py'
WINDOW13 = 0x33fe00000
STORE_LBA = 117998394                                  # NativeUfs's place for a 24 GiB seed at the end of linux_data
ROOTFS_FIRST, ROOTFS_BLOCKS = 68110000, 40960         # a small linux_rootfs around the 27.0.1 store header place (68119455)
ROOT_IMAGE_BYTES = 20936916992
failures = []


def check(ok, what):
    print(('  ok    ' if ok else '  FAIL  ') + what, flush=True)
    if not ok:
        failures.append(what)


def sha(data):
    return hashlib.sha256(data).hexdigest()


# ---------------------------------------------------------------------------------------------------------------------------
# fixtures

def adt_node(props, children=()):
    out = struct.pack('<II', len(props), len(children))
    for name, value in props:
        out += name.encode().ljust(32, b'\0') + struct.pack('<I', len(value)) + value + bytes(-len(value) % 4)
    return out + b''.join(children)


def make_adt(window):
    chosen = adt_node([('name', b'chosen\0'), ('darwinboot-memory-size', struct.pack('<Q', window))], [adt_node([('name', b'memory-map\0')])])
    return adt_node([('name', b'device-tree\0')], [chosen])


def pin(path, data, private=False):
    return struct.pack('<8s88sII32s', b'PianoFw1', path.encode(), len(data), int(private), hashlib.sha256(data).digest())


def make_kc(markers, pins, *, fmt=plistlib.FMT_XML):
    return kc_bytes(prelink_plist(fmt=fmt), b'\0'.join(markers) + b'\0' * 8 + b''.join(pins) + os.urandom(4096))


def make_seed(logical, pages=1):
    """A DBRDISK1 packed seed of LOGICAL bytes with PAGES non-zero pages at its start."""
    data = os.urandom(pages * 4096)
    return b'DBRDISK1' + struct.pack('<II', 1, 4096) + struct.pack('<QQ', logical, 1) + struct.pack('<QQ', 0, len(data)) + data


def mtools(*command):
    env = dict(os.environ, MTOOLS_SKIP_CHECK='1', TZ='UTC', SOURCE_DATE_EPOCH='1262304000')
    subprocess.run(list(command), check=True, env=env, capture_output=True, text=True)


def make_esp(image, files):
    """A 1 GiB FAT32 ESP as build-esp.py makes one, holding FILES {path: bytes} (sparse: a few MiB on disk)."""
    with tempfile.TemporaryDirectory(prefix='piano-k273-test-esp-') as scratch:
        stage = Path(scratch)
        for path, data in files.items():
            (stage / path).parent.mkdir(parents=True, exist_ok=True)
            (stage / path).write_bytes(data)
        for path in [stage, *stage.rglob('*')]:
            os.utime(path, (1262304000, 1262304000))
        image.unlink(missing_ok=True)
        mtools('mformat', '-C', '-F', '-S', '5', '-M', '4096', '-T', str(common.ESP_BLOCKS), '-h', '1', '-s', '1', '-c', '1',
               '-H', str(common.ESP_FIRST), '-v', 'PIANOESP', '-N', '50494e4f', '-i', str(image), '::')
        mtools('mcopy', '-i', str(image), '-s', '-Q', '-m', str(stage / 'EFI'), '::/')


GENERIC = ('debug=0x14e kt_fixed_zones=120 -no_slto_panic tlto_us=0 -apfs_shared_datavolume offline-apfs-load=1 owner-staged-apps=1 '
           'mac-amfi-launch-permissive=1 union-hide-lower=1 malloc-ranges-off=1 arm64_maxoffset=0x7FFE000000 '
           'droidvm-timebase-hz=24000000 rootauth=0 vm_compression_limit=1572864 droidvm-tz=UTC pstore-console=0x9cb00000 '
           'pstore-console-size=0x700000 native-ufs-root=1')
DRIVERS = ('piano-gpu=2 piano-gpu-delay=20 panic_on_crash_disabled=1 piano-usb=2 piano-usb-hid=1 piano-gpu-hang-ms=10000 '
           'piano-keyboard=2 piano-keyboard-gestures=1 piano-backlight=2 piano-backlight-keys=1 piano-touch=2 piano-power=2 '
           'piano-power-policy=1 piano-power-rp=1 piano-thermal=1 piano-thermal-adc=1 piano-usb-net=1 piano-usb-shell=1 piano-wifi=6 '
           'piano-wifi-iova=1 piano-power-delay=0 piano-rtc=1 piano-rtc-offset=1000000 piano-boot-guard=180')


def line_273(store=f'native-ufs-root-part=linux_data data-store-lba={STORE_LBA} ', long=True):
    """A 27.3 line: LONG as the installed one (960-999 bytes: no room for a -diag entry), else a short one."""
    line, pad = '', 0
    while not line or (long and len(line) < 960):
        extra = ''.join(f'p{i}=0 ' for i in range(pad))
        line = f'{GENERIC} {DRIVERS if long else "piano-usb=2"} {extra}{store}data-persist=2 droidvm-utc=1700000000 sheng-smp=1'
        pad += 1
    assert len(line) < 1000, len(line)
    return line


def entry(id_, title, path, initrd, args):
    return f'[[entry]]\nid = "{id_}"\ntitle = "{title}"\ntype = "xnu"\npath = "{path}"\ninitrd = "{initrd}"\nargs = "{args}"\n'


ACTIONS = ('[[entry]]\nid = "reset"\ntitle = "Restart"\ntype = "action"\naction = "reset"\n'
           '[[entry]]\nid = "shutdown"\ntitle = "Power off"\ntype = "action"\naction = "shutdown"\n'
           '[[entry]]\nid = "tools"\ntitle = "Tools"\ntype = "action"\naction = "tools"\n')


def make_dual(out, name, line, inputs=None):
    """A made-up dual ESP (build-dual-esp.py's shape) and its record in OUT. Returns (record, the payload inputs)."""
    if inputs is None:
        fsm = os.urandom(4348)
        old_fw = os.urandom(1000)
        inputs = {
            'fsm': fsm, 'old_fw': old_fw,
            'kc273': make_kc([b'com.unixnu.driver.NativeUfs', b'com.unixnu.driver.NativeRamBlock', b'data-store-lba=%llu',
                              b'piano-boot-guard: healthy after %u s', b'root-part=%s', b'piano-power-rp-max', b'data-store-replace',
                              b'piano-rtc: count %u + offset %u'], [pin('PianoAudio/fs19xx.fsm', fsm)]),
            'adt273': make_adt(WINDOW13), 'trust273': os.urandom(3000), 'seed273': make_seed(24 << 30, 3),
            'kc': make_kc([b'com.unixnu.driver.NativeUfs', b'data-store-replace'],
                          [pin('PianoAudio/fs19xx.fsm', fsm), pin('Old/old.bin', old_fw)]),
            'adt': make_adt(WINDOW13), 'trust': os.urandom(2000), 'seed': make_seed(12 << 30, 2)}
    old_line = f'{GENERIC} piano-usb=2 data-persist=2 droidvm-utc=1700000000 sheng-smp=1'
    toml = ('# made-up dual ESP (test-k273-only.py)\nversion = 1\n[boot]\ntimeout = 3\ndefault = "macos-27.3"\n[kits]\nautoload = false\n' +
            entry('macos', 'macOS (native)', 'Payloads/kernel.macho', 'Payloads/scratch-data.img', old_line) +
            entry('macos-27.3', 'macOS 27.3 (Mac17,11)', 'Payloads/k273/kernel.macho', 'Payloads/k273/scratch-data.img', line) +
            entry('fastboot', 'Reset into fastboot (ABL)', 'Payloads/kernel.macho', 'Payloads/scratch-data.img',
                  f'{GENERIC.replace(" native-ufs-root=1", "")} data-persist=0 piano-reset-after=1 piano-reset-to=bootloader sheng-smp=1') +
            ACTIONS)
    files = {'EFI/UniXNU/unixnu.toml': toml.encode(),
             'EFI/UniXNU/Payloads/kernel.macho': inputs['kc'], 'EFI/UniXNU/Payloads/kernel.macho.adt': inputs['adt'],
             'EFI/UniXNU/Payloads/kernel.macho.trustcache': inputs['trust'], 'EFI/UniXNU/Payloads/scratch-data.img': inputs['seed'],
             'EFI/UniXNU/Payloads/k273/kernel.macho': inputs['kc273'], 'EFI/UniXNU/Payloads/k273/kernel.macho.adt': inputs['adt273'],
             'EFI/UniXNU/Payloads/k273/kernel.macho.trustcache': inputs['trust273'],
             'EFI/UniXNU/Payloads/k273/scratch-data.img': inputs['seed273'],
             'EFI/UniXNU/firmware/PianoAudio/fs19xx.fsm': inputs['fsm'], 'EFI/UniXNU/firmware/Old/old.bin': inputs['old_fw']}
    image = out / f'{name}.img'
    make_esp(image, files)
    with tempfile.TemporaryDirectory() as scratch:
        (Path(scratch) / 's.img').write_bytes(inputs['seed273'])
        seed273 = common.seed_info(Path(scratch) / 's.img')
        (Path(scratch) / 's.img').write_bytes(inputs['seed'])
        seed = common.seed_info(Path(scratch) / 's.img')
    record = {'status': 'TEST', 'image': image.name, 'bytes': image.stat().st_size, 'sha256': common.sha(image), 'profile': 'daily',
              'default': 'macos-27.3', 'cmdlines': {'macos': old_line, 'macos-27.3': line}, 'ram_window': WINDOW13, 'seed': seed,
              'store': {'window_blocks': seed['store_blocks']}, 'files': {n: sha(b) for n, b in files.items()}, 'unixnu_toml': toml,
              'k273': {'id': 'macos-27.3', 'cmdline': line, 'ram_window': WINDOW13, 'seed': seed273,
                       'store': {'partition': 'linux_data', 'first_lba': STORE_LBA, 'blocks': seed273['store_blocks']}}}
    common.write_json(out / f'{name}.json', record)
    return record, inputs, seed273


def build(out, base, *extra, expect=0):
    r = subprocess.run([PY, str(BUILDER), '--base', str(out / f'{base}.json'), '--out', str(out), *extra], capture_output=True, text=True)
    if (r.returncode == 0) != (expect == 0):
        print((r.stdout + r.stderr)[-2000:])
    return r.returncode, r.stdout + r.stderr


# ---------------------------------------------------------------------------------------------------------------------------

def test_entry_uses_rootfs():
    print('== common.entry_uses_rootfs')
    x = lambda args: common.entry_uses_rootfs({'type': 'xnu', 'args': args})  # noqa: E731
    check(common.entry_uses_rootfs({'type': 'action', 'action': 'reset'}) is None, 'an action: no')
    check(x('native-ufs-root=1 data-persist=2') is not None, 'a UFS root without native-ufs-root-part: linux_rootfs')
    check(x('data-persist=2') is not None, 'a store without native-ufs-root-part: on linux_rootfs')
    check(x(f'native-ufs-root=1 native-ufs-root-part=linux_data data-store-lba={STORE_LBA} data-persist=2') is None, 'the 27.3 line: no')
    check(x('data-persist=0 piano-reset-after=1') is None, 'no root, no store: no')
    check(x('native-ufs-root=1 native-ufs-root-part=linux_rootfs') is not None, 'native-ufs-root-part=linux_rootfs: yes')


def test_builder(tmp):
    print('== build-k273-esp.py')
    out = tmp / 'out'
    out.mkdir()
    base, inputs, seed273 = make_dual(out, 'esp-dual', line_273())
    rc, log = build(out, 'esp-dual', '--expect-seed', seed273['identity_sha256'][:8], '--expect-store-lba', str(STORE_LBA),
                    '--expect-store-part', 'linux_data')
    check(rc == 0, f'builds from the dual ESP ({log.strip().splitlines()[-1][:100] if log.strip() else ""})')
    rec = json.loads((out / 'esp-k273-only.json').read_text())
    img = out / 'esp-k273-only.img'
    fat = common.fat32_read(img)
    files = fat['files']
    check(not fat['problems'] and common.sha(img) == rec['sha256'] and img.stat().st_size == common.ESP_BLOCKS * B,
          'the image: 1 GiB FAT32 that the independent reader reads, its record\'s sha256')
    # args governance 2026-12-01: the staged ADT is the input plus the clock floor (the line's droidvm-utc, 1700000000 here)
    want = {'EFI/UniXNU/Payloads/k273/kernel.macho': inputs['kc273'], 'EFI/UniXNU/Payloads/k273/kernel.macho.adt': boot_args.with_clock_floor(inputs['adt273'], 1700000000),
            'EFI/UniXNU/Payloads/k273/kernel.macho.trustcache': inputs['trust273'],
            'EFI/UniXNU/Payloads/k273/scratch-data.img': inputs['seed273'], 'EFI/UniXNU/firmware/PianoAudio/fs19xx.fsm': inputs['fsm']}
    check(all(files.get(p) == b for p, b in want.items()), 'the 27.3 payload and its pinned firmware byte for byte (the ADT with the clock floor)')
    check(rec.get('clock_floor') == 1700000000, 'the record names the clock floor')
    check(set(files) == set(want) | {'EFI/UniXNU/unixnu.toml'}, f'nothing else: no 27.0.1 payload, no unpinned firmware ({sorted(files)})')
    check(sorted(rec['dropped']) == sorted(p for p in base['files'] if p not in want and p != 'EFI/UniXNU/unixnu.toml'),
          'the record lists the dropped files')
    menu = common.toml_loads(files['EFI/UniXNU/unixnu.toml'].decode())
    ids = [e['id'] for e in menu['entry']]
    k = next(e for e in menu['entry'] if e['id'] == 'macos-27.3')
    fb = next(e for e in menu['entry'] if e['id'] == 'fastboot')
    check(menu['boot']['default'] == 'macos-27.3' and ids == ['macos-27.3', 'fastboot', 'reset', 'shutdown', 'tools'],
          f'the menu: default macos-27.3, {ids} (no -diag: the line is {len(k["args"])} bytes)')
    check(k['args'] == base['k273']['cmdline'] and k['path'] == 'Payloads/k273/kernel.macho', 'the 27.3 entry\'s line and path byte for byte')
    fbargs = fb['args'].split()
    check(fb['path'] == k['path'] and fb['initrd'] == k['initrd'] and 'data-persist=0' in fbargs and 'piano-reset-after=1' in fbargs and
          'piano-reset-to=bootloader' in fbargs and not any(a.split('=')[0] in ('native-ufs-root', 'native-ufs-root-part', 'data-store-lba',
                                                                               'pstore-console') for a in fbargs) and
          [a for a in fbargs if a.startswith('piano-')] ==
          ['piano-reset-after=1', 'piano-reset-to=bootloader'] + boot_args.diagnostic_driver_args([]),
          'fastboot: the 27.3 payload, reset after 1 s, no UFS root, no store, no console mirror, no piano-* driver')
    check(not any(common.entry_uses_rootfs(e) for e in menu['entry']), 'no entry uses linux_rootfs')
    check(rec['kind'] == 'k273-only' and rec['seed'] == seed273 and rec['store']['partition'] == 'linux_data' and
          rec['store']['first_lba'] == STORE_LBA and rec['store']['blocks'] == seed273['store_blocks'] and rec['ram_window'] == WINDOW13
          and rec['default'] == 'macos-27.3' and 'window_blocks' not in rec['store'],
          'the record: the 27.3 seed, the store on linux_data at its LBA from the line, the 13 GiB window')
    first = rec['sha256']
    rc, _ = build(out, 'esp-dual')
    check(rc == 0 and json.loads((out / 'esp-k273-only.json').read_text())['sha256'] == first, 'the same inputs: the same image')
    # refusals
    rc, log = build(out, 'esp-dual', '--expect-seed', '00000000', '--name', 'x', expect=1)
    check(rc != 0 and 'not 00000000' in log, '--expect-seed of another seed: refused')
    rc, log = build(out, 'esp-dual', '--expect-store-lba', '1', '--name', 'x', expect=1)
    check(rc != 0 and 'not 1' in log, '--expect-store-lba of another LBA: refused')
    bad = dict(base, sha256='0' * 64)
    common.write_json(out / 'esp-bad.json', dict(bad, image='esp-dual.img'))
    rc, log = build(out, 'esp-bad', '--name', 'x', expect=1)
    check(rc != 0 and 'not the image its record' in log, 'a base image that is not its record\'s: refused')
    files_bad = dict(base['files'], **{'EFI/UniXNU/Payloads/k273/kernel.macho': '1' * 64})
    common.write_json(out / 'esp-bad.json', dict(base, files=files_bad))
    rc, log = build(out, 'esp-bad', '--name', 'x', expect=1)
    check(rc != 0 and 'differ from its record' in log, 'a base whose files are not its record\'s: refused')
    make_dual(out, 'esp-nolba', line_273(store='native-ufs-root-part=linux_data '), inputs)
    rc, log = build(out, 'esp-nolba', '--name', 'x', expect=1)
    check(rc != 0 and 'no bound read-write store' in log, 'a 27.3 line without data-store-lba: refused')
    make_dual(out, 'esp-otherlba', line_273(store=f'native-ufs-root-part=linux_data data-store-lba={STORE_LBA + 8} '), inputs)
    rc, log = build(out, 'esp-otherlba', '--name', 'x', expect=1)
    check(rc != 0 and f'needs data-store-lba={STORE_LBA}' in log, 'a store LBA that is not NativeUfs\'s place for the seed: refused')
    make_dual(out, 'esp-short', line_273(long=False), inputs)
    rc, _ = build(out, 'esp-short', '--name', 'esp-short-only')
    short = json.loads((out / 'esp-short-only.json').read_text()) if rc == 0 else {}
    check(rc == 0 and 'macos-27.3-diag' in short.get('cmdlines', {}) and 'piano-reset-after=240' in short['cmdlines']['macos-27.3-diag'],
          'a short line: the -diag entry is there (reset after 240 s)')
    for n in ('esp-bad', 'esp-nolba', 'esp-otherlba', 'esp-short', 'esp-short-only'):
        for suffix in ('.img', '.json'):
            (out / (n + suffix)).unlink(missing_ok=True)
    return out, base, inputs, seed273


def test_builder_firmware_dir(tmp):
    """--firmware-dir: pinned files the base lacks, added from DIR/<pin path>; private pins checked against their hash, which is
    never shown or recorded (the v13.1n case: PianoAudio's speaker-protection pair over a base ESP without it)."""
    print('== build-k273-esp.py --firmware-dir')
    out = tmp / 'fw-out'
    out.mkdir()
    fw = 'EFI/UniXNU/firmware/'
    markers = [b'com.unixnu.driver.NativeUfs', b'com.unixnu.driver.NativeRamBlock', b'data-store-lba=%llu',
               b'piano-boot-guard: healthy after %u s', b'root-part=%s', b'piano-power-rp-max', b'data-store-replace',
               b'piano-rtc: count %u + offset %u']
    fsm, old_fw, prot, re25, pub = (os.urandom(n) for n in (4348, 1000, 6780, 64, 500))
    secrets = [sha(prot), sha(re25)]
    pins = [pin('PianoAudio/fs19xx.fsm', fsm), pin('PianoAudio/spk-prot.bin', prot, private=True),
            pin('PianoAudio/spk-re25.bin', re25, private=True), pin('PianoTest/public.bin', pub)]
    inputs = {'fsm': fsm, 'old_fw': old_fw, 'kc273': make_kc(markers, pins), 'adt273': make_adt(WINDOW13),
              'trust273': os.urandom(3000), 'seed273': make_seed(24 << 30, 3),
              'kc': make_kc(markers[:1] + [b'data-store-replace'], [pin('PianoAudio/fs19xx.fsm', fsm), pin('Old/old.bin', old_fw)]),
              'adt': make_adt(WINDOW13), 'trust': os.urandom(2000), 'seed': make_seed(12 << 30, 2)}
    make_dual(out, 'esp-dualfw', line_273(), inputs)

    def fwdir(name, **files):
        d = tmp / name
        for rel, data in files.items():
            (d / rel).parent.mkdir(parents=True, exist_ok=True)
            (d / rel).write_bytes(data)
        d.mkdir(exist_ok=True)
        return d

    def no_secret(text):
        return not any(s in text or s[:16] in text for s in secrets)

    good = fwdir('fw-good', **{'PianoAudio/spk-prot.bin': prot, 'PianoAudio/spk-re25.bin': re25, 'PianoTest/public.bin': pub})
    rc, log = build(out, 'esp-dualfw', '--name', 'x', expect=1)
    check(rc != 0 and 'which esp-dualfw.img lacks' in log, f'without --firmware-dir: the old refusal ({log.strip()[-80:]})')
    rc, log = build(out, 'esp-dualfw', '--firmware-dir', str(good), '--name', 'esp-fw')
    check(rc == 0 and 'added 3 pinned firmware file(s)' in log and '(2 private)' in log,
          f'with --firmware-dir: builds, three files added ({log.strip().splitlines()[-1][-90:] if log.strip() else ""})')
    rec = json.loads((out / 'esp-fw.json').read_text()) if rc == 0 else {}
    files = common.fat32_read(out / 'esp-fw.img')['files'] if rc == 0 else {}
    check(files.get(fw + 'PianoAudio/spk-prot.bin') == prot and files.get(fw + 'PianoAudio/spk-re25.bin') == re25 and
          files.get(fw + 'PianoTest/public.bin') == pub and files.get(fw + 'PianoAudio/fs19xx.fsm') == fsm and
          fw + 'Old/old.bin' not in files, 'the image: the three added byte for byte, the base\'s pinned file carried, the unpinned dropped')
    recf = rec.get('files', {})
    check(recf.get(fw + 'PianoAudio/spk-prot.bin') == 'private' and recf.get(fw + 'PianoAudio/spk-re25.bin') == 'private' and
          recf.get(fw + 'PianoTest/public.bin') == sha(pub), 'the record\'s files: the private two \'private\', the public one its hash')
    fwrec = {f['path']: f for f in rec.get('firmware', {}).get('files', [])}
    check(len(fwrec) == 4 and all(fwrec[fw + n]['private'] and fwrec[fw + n]['sha256'] is None
                                  for n in ('PianoAudio/spk-prot.bin', 'PianoAudio/spk-re25.bin')) and
          fwrec[fw + 'PianoTest/public.bin']['sha256'] == sha(pub) and
          rec.get('firmware', {}).get('added_from_firmware_dir') == sorted(fw + n for n in (
              'PianoAudio/spk-prot.bin', 'PianoAudio/spk-re25.bin', 'PianoTest/public.bin')),
          'the record\'s firmware: private pins without a hash, the added paths listed')
    check(no_secret(log) and no_secret((out / 'esp-fw.json').read_text()), 'no private hash in the output or the record')
    rc, _ = build(out, 'esp-dualfw', '--firmware-dir', str(good), '--name', 'esp-fw2')
    check(rc == 0 and json.loads((out / 'esp-fw2.json').read_text())['sha256'] == rec.get('sha256'), 'the same inputs: the same image')
    # the option is inert when the base lacks nothing: an ESP built from esp-fw (which holds all four) is the same with and without
    rc1, _ = build(out, 'esp-fw', '--name', 'esp-fw-a')
    rc2, _ = build(out, 'esp-fw', '--firmware-dir', str(fwdir('fw-other', **{'PianoAudio/spk-prot.bin': os.urandom(6780)})),
                   '--name', 'esp-fw-b')
    def comparable(name):   # the record but for the names that carry --name
        r = json.loads((out / f'{name}.json').read_text())
        r.pop('image')
        for e in r['inputs'].values():
            e['path'] = e['path'].split(':', 1)[1]
        return r
    a_, b_ = (comparable('esp-fw-a'), comparable('esp-fw-b')) if rc1 == rc2 == 0 else ({}, {'differ': 1})
    check(rc1 == rc2 == 0 and a_ == b_ and 'added_from_firmware_dir' not in a_.get('firmware', {}),
          'nothing missing: the same image and record with and without --firmware-dir (its files never replace the base\'s)')
    check(recf and json.loads((out / 'esp-fw-a.json').read_text())['files'].get(fw + 'PianoAudio/spk-prot.bin') == 'private',
          'a base holding a private file: still \'private\' in the next record')
    # refusals
    rc, log = build(out, 'esp-dualfw', '--firmware-dir', str(fwdir('fw-miss', **{'PianoAudio/spk-prot.bin': prot,
                                                                                    'PianoAudio/spk-re25.bin': re25})), '--name', 'x', expect=1)
    check(rc != 0 and 'PianoTest/public.bin' in log and 'missing' in log, 'a pinned file in neither the base nor DIR: refused')
    rc, log = build(out, 'esp-dualfw', '--firmware-dir', str(fwdir('fw-size', **{'PianoAudio/spk-prot.bin': prot[:-1],
                    'PianoAudio/spk-re25.bin': re25, 'PianoTest/public.bin': pub})), '--name', 'x', expect=1)
    check(rc != 0 and 'spk-prot.bin' in log and '6779 bytes, the pin says 6780' in log and no_secret(log),
          'a private file of another size: refused, no hash shown')
    bad = bytes([re25[0] ^ 1]) + re25[1:]
    rc, log = build(out, 'esp-dualfw', '--firmware-dir', str(fwdir('fw-hash', **{'PianoAudio/spk-prot.bin': prot,
                    'PianoAudio/spk-re25.bin': bad, 'PianoTest/public.bin': pub})), '--name', 'x', expect=1)
    check(rc != 0 and 'spk-re25.bin' in log and 'another SHA-256' in log and 'no hash shown' in log and no_secret(log) and
          sha(bad) not in log and sha(bad)[:16] not in log, 'a private file of another content: refused, no hash shown (neither)')
    fsm2 = os.urandom(4348)
    make_dual(out, 'esp-dualfw2', line_273(), dict(inputs, kc273=make_kc(markers, [pin('PianoAudio/fs19xx.fsm', fsm2)])))
    rc, log = build(out, 'esp-dualfw2', '--firmware-dir', str(fwdir('fw-fsm', **{'PianoAudio/fs19xx.fsm': fsm2})), '--name', 'x',
                    expect=1)
    check(rc != 0 and 'the base\'s file is not the one' in log, 'a base file that is not the pin\'s: refused even when DIR has the pin\'s')
    rc, log = build(out, 'esp-dualfw', '--firmware-dir', str(tmp / 'no-such-dir'), '--name', 'x', expect=1)
    check(rc != 0 and 'not a directory' in log, '--firmware-dir that is not a directory: refused')
    check(not (out / 'x.img').exists() and not (out / 'x.json').exists(), 'no refused build left an image or a record')
    shutil.rmtree(out, ignore_errors=True)


def test_builder_sensor_pack(tmp):
    """--sensor-pack PACK: check_sensor_pack accepts a real SSCPACK1 pack (its own size at 16, at most 4 MiB) and refuses
    a wrong magic, a size field that is not the file's, a short file and one above 4 MiB; the builder stages the pack at
    EFI/UniXNU/piano-sensors.pack byte for byte, marks it private (no hash in the record), REPLACES the base ESP's stale
    pack (the pad2 bug: pad1's pack silently carried over) and refuses an invalid pack without leaving a build."""
    print('== build-k273-esp.py --sensor-pack')
    spec = importlib.util.spec_from_file_location('build_esp', HERE / 'build-esp.py')
    build_esp = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(build_esp)

    def pack_bytes(magic=b'SSCPACK1', payload=b'\x22' * 64, size=None):
        return magic + b'\0' * 8 + struct.pack('<Q', (24 + len(payload)) if size is None else size) + payload

    def refused(data, what, path=None):
        f = path or (tmp / 'pack.bin')
        if data is not None:
            f.write_bytes(data)
        try:
            build_esp.check_sensor_pack(f)
            check(False, f'{what}: accepted')
        except SystemExit as exc:
            check('not a sensor pack' in str(exc) or 'at most 4 MiB' in str(exc) or 'is missing' in str(exc),
                  f'{what}: refused ({str(exc).strip()[-70:]})')

    good = pack_bytes(payload=b'\x11' * 96)
    good_path = tmp / 'good.pack'
    good_path.write_bytes(good)
    check(build_esp.check_sensor_pack(good_path) == good_path.resolve(), 'a real SSCPACK1 pack: accepted')
    refused(pack_bytes(magic=b'SSCPACK2'), 'a wrong magic')
    refused(pack_bytes(size=999), "a size field that is not the file's")
    refused(b'SSCPACK1', 'an 8-byte file')
    refused(pack_bytes(payload=os.urandom(5 << 20)), 'a 5 MiB pack')
    refused(None, 'a missing pack', path=tmp / 'no-such.pack')

    out = tmp / 'sp-out'
    out.mkdir()
    make_dual(out, 'esp-dual', line_273())
    stale = pack_bytes(payload=b'\x33' * 48)   # pad1's pack, as the pad2 base ESP silently carried it
    stale_path = tmp / 'stale.pack'
    stale_path.write_bytes(stale)
    os.utime(stale_path, (1262304000, 1262304000))
    mtools('mcopy', '-i', str(out / 'esp-dual.img'), '-n', '-m', str(stale_path),
           '::/EFI/UniXNU/piano-sensors.pack')
    base = json.loads((out / 'esp-dual.json').read_text())
    base['files']['EFI/UniXNU/piano-sensors.pack'] = hashlib.sha256(stale).hexdigest()
    base['sha256'] = common.sha(out / 'esp-dual.img')
    common.write_json(out / 'esp-dualpk.json', base)
    rc, log = build(out, 'esp-dualpk', '--name', 'esp-sp', '--sensor-pack', str(good_path))
    check(rc == 0, f'a build with --sensor-pack: builds ({log.strip().splitlines()[-1][-80:] if log.strip() else ""})')
    if rc == 0:
        new_files = common.fat32_read(out / 'esp-sp.img')['files']
        record = json.loads((out / 'esp-sp.json').read_text())
        record_txt = (out / 'esp-sp.json').read_text()
        check(new_files.get('EFI/UniXNU/piano-sensors.pack') == good,
              'the image holds the given pack byte for byte')
        check(new_files.get('EFI/UniXNU/piano-sensors.pack') != stale, "the base's stale pack is replaced")
        check(record.get('files', {}).get('EFI/UniXNU/piano-sensors.pack') == 'private',
              "the record marks the staged pack 'private'")
        check(hashlib.sha256(good).hexdigest() not in record_txt and hashlib.sha256(stale).hexdigest() not in record_txt,
              'no pack hash anywhere in the record')
    bad = tmp / 'bad.pack'
    bad.write_bytes(pack_bytes(magic=b'NOTAPACK'))
    rc, log = build(out, 'esp-dualpk', '--name', 'esp-bad', '--sensor-pack', str(bad), expect=1)
    check(rc != 0 and 'not a sensor pack' in log, 'an invalid pack: the builder refuses')
    check(not (out / 'esp-bad.img').exists() and not (out / 'esp-bad.json').exists(),
          'no refused build left an image or a record')
    shutil.rmtree(out, ignore_errors=True)


def test_builder_rollback_from(tmp):
    """--rollback-from PREV_ESP.json: copies previous verified 27.3 kernel.macho, .adt, .trustcache into
    EFI/UniXNU/Payloads/k273/rollback/ and adds id='macos-rollback' in unixnu.toml; refuses binary-plist KC,
    seed mismatch, and corrupted records; leaves default builds unchanged."""
    print('== build-k273-esp.py --rollback-from')
    out = tmp / 'rb-out'
    out.mkdir()
    markers = [b'com.unixnu.driver.NativeUfs', b'com.unixnu.driver.NativeRamBlock', b'data-store-lba=%llu',
               b'piano-boot-guard: healthy after %u s', b'root-part=%s', b'piano-power-rp-max', b'data-store-replace',
               b'piano-rtc: count %u + offset %u']
    fsm, old_fw = os.urandom(4348), os.urandom(1000)
    rollback_fw_path = 'PianoTest/rollback.bin'
    rollback_fw = b'private rollback firmware fixture'
    fw_dir = tmp / 'rollback-fw'
    (fw_dir / rollback_fw_path).parent.mkdir(parents=True)
    (fw_dir / rollback_fw_path).write_bytes(rollback_fw)
    seed_common = make_seed(24 << 30, 3)
    prev_inputs = {
        'fsm': fsm, 'old_fw': old_fw,
        'kc273': make_kc(markers, [pin('PianoAudio/fs19xx.fsm', fsm), pin(rollback_fw_path, rollback_fw, private=True)]),
        'adt273': make_adt(WINDOW13), 'trust273': os.urandom(3000), 'seed273': seed_common,
        'kc': make_kc(markers[:1] + [b'data-store-replace'], [pin('PianoAudio/fs19xx.fsm', fsm), pin('Old/old.bin', old_fw)]),
        'adt': make_adt(WINDOW13), 'trust': os.urandom(2000), 'seed': make_seed(12 << 30, 2),
    }
    new_inputs = dict(prev_inputs,
                      kc273=make_kc(markers, [pin('PianoAudio/fs19xx.fsm', fsm)]),
                      adt273=make_adt(WINDOW13), trust273=os.urandom(3000))
    make_dual(out, 'esp-prev-dual', line_273(), prev_inputs)
    rc, log = build(out, 'esp-prev-dual', '--name', 'esp-prev', '--firmware-dir', str(fw_dir))
    check(rc == 0, f'previous verified ESP builds ({log.strip()[-80:]})')
    make_dual(out, 'esp-new-dual', line_273(), new_inputs)

    # Default build without --rollback-from has no rollback entry or files.
    rc, _ = build(out, 'esp-new-dual', '--name', 'esp-default')
    def_rec = json.loads((out / 'esp-default.json').read_text()) if rc == 0 else {}
    def_files = common.fat32_read(out / 'esp-default.img')['files'] if rc == 0 else {}
    check(rc == 0 and 'rollback' not in def_rec and 'macos-rollback' not in def_rec.get('cmdlines', {}) and
          not any('rollback/' in p for p in def_files),
          'default build without --rollback-from has zero rollback artifacts')

    # Build with --rollback-from stages previous kernel.macho, .adt, .trustcache and adds macos-rollback.
    rc, log = build(out, 'esp-new-dual', '--name', 'esp-with-rb', '--rollback-from', str(out / 'esp-prev.json'))
    check(rc == 0 and 'rollback payload from esp-prev.img (macos-rollback)' in log,
          f'with --rollback-from: builds ({log.strip().splitlines()[-1][-90:] if log.strip() else ""})')
    rec = json.loads((out / 'esp-with-rb.json').read_text()) if rc == 0 else {}
    fat = common.fat32_read(out / 'esp-with-rb.img') if rc == 0 else {'files': {}, 'problems': ['failed']}
    files = fat['files']
    rb_prefix = 'EFI/UniXNU/Payloads/k273/rollback/'
    check(not fat['problems'] and
          files.get(rb_prefix + 'kernel.macho') == prev_inputs['kc273'] and
          files.get(rb_prefix + 'kernel.macho.adt') == boot_args.with_clock_floor(prev_inputs['adt273'], 1700000000) and
          files.get(rb_prefix + 'kernel.macho.trustcache') == prev_inputs['trust273'],
          'rollback files staged byte for byte under EFI/UniXNU/Payloads/k273/rollback/ (the ADT with its clock floor)')
    check(files.get('EFI/UniXNU/Payloads/k273/kernel.macho') == new_inputs['kc273'] and
          files.get(rb_prefix + 'kernel.macho') != new_inputs['kc273'],
          'primary and rollback KCs are distinct and both intact')
    menu = common.toml_loads(files['EFI/UniXNU/unixnu.toml'].decode())
    ids = [e['id'] for e in menu['entry']]
    rb = next((e for e in menu['entry'] if e['id'] == 'macos-rollback'), {})
    check(menu['boot']['default'] == 'macos-27.3' and 'macos-rollback' in ids and
          rb.get('path') == 'Payloads/k273/rollback/kernel.macho' and
          rb.get('initrd') == 'Payloads/k273/scratch-data.img' and
          rb.get('type') == 'xnu',
          f'unixnu.toml default stays macos-27.3 and adds macos-rollback ({ids})')
    check(common.check_esp_payloads(files, rec) == WINDOW13,
          'common.check_esp_payloads validates both primary and rollback KCs')
    check(rec.get('rollback', {}).get('from_esp') == 'esp-prev.img' and
          rec['rollback']['files']['kc']['sha256'] == sha(prev_inputs['kc273']),
          'record records rollback provenance and file hashes')
    staged_fw = 'EFI/UniXNU/firmware/' + rollback_fw_path
    check(files.get(staged_fw) == rollback_fw and rec['files'].get(staged_fw) == 'private' and
          sha(rollback_fw) not in (out / 'esp-with-rb.json').read_text() + log,
          'rollback-only private firmware is staged and its digest stays private')

    # Give the changed image a fresh outer receipt. Only the KC pin authenticates the private file.
    bad_fw = bytes([rollback_fw[0] ^ 1]) + rollback_fw[1:]
    prev_files = common.fat32_read(out / 'esp-prev.img')['files']
    prev_files[staged_fw] = bad_fw
    bad_image = out / 'esp-prev-bad-fw.img'
    make_esp(bad_image, prev_files)
    prev_record = json.loads((out / 'esp-prev.json').read_text())
    bad_record = bad_image.with_suffix('.json')
    common.write_json(bad_record, dict(prev_record, image=bad_image.name, sha256=common.sha(bad_image)))
    for name, base, extra, reason in (
        ('x-primary-fw', bad_image.stem, (), 'the base\'s file is not the one'),
        ('x-rollback-fw', 'esp-new-dual', ('--rollback-from', str(bad_record)), 'does not match rollback KC pin'),
    ):
        rc, log = build(out, base, '--name', name, *extra, expect=1)
        check(rc != 0 and reason in log and not any(sha(data)[:16] in log for data in (rollback_fw, bad_fw))
              and not list(out.glob(f'{name}.*')), f'{name}: changed private firmware is refused without publishing either digest')

    # Refusal 1: rollback ESP containing binary plist (bplist00) KC is refused.
    bplist_kc = make_kc(markers, [pin('PianoAudio/fs19xx.fsm', fsm)], fmt=plistlib.FMT_BINARY)
    bplist_files = dict(files)
    bplist_files['EFI/UniXNU/Payloads/k273/kernel.macho'] = bplist_kc
    # Make a minimal previous ESP holding the bad bplist00 KC
    bad_toml = files['EFI/UniXNU/unixnu.toml'].decode()
    bad_prev_files = {
        'EFI/UniXNU/unixnu.toml': bad_toml.encode(),
        'EFI/UniXNU/Payloads/k273/kernel.macho': bplist_kc,
        'EFI/UniXNU/Payloads/k273/kernel.macho.adt': prev_inputs['adt273'],
        'EFI/UniXNU/Payloads/k273/kernel.macho.trustcache': prev_inputs['trust273'],
        'EFI/UniXNU/Payloads/k273/scratch-data.img': seed_common,
        'EFI/UniXNU/firmware/PianoAudio/fs19xx.fsm': fsm,
    }
    make_esp(out / 'esp-prev-bplist.img', bad_prev_files)
    common.write_json(out / 'esp-prev-bplist.json', {
        'status': 'TEST', 'image': 'esp-prev-bplist.img', 'bytes': (out / 'esp-prev-bplist.img').stat().st_size,
        'sha256': common.sha(out / 'esp-prev-bplist.img'), 'files': {n: sha(b) for n, b in bad_prev_files.items()},
        'unixnu_toml': bad_toml,
    })
    rc, log = build(out, 'esp-new-dual', '--name', 'x-bplist', '--rollback-from', str(out / 'esp-prev-bplist.json'), expect=1)
    check(rc != 0 and 'bplist00' in log, 'rollback ESP with bplist00 KC: refused')

    # Refusal 2: rollback ESP with different Data seed is refused.
    other_seed_inputs = dict(prev_inputs, seed273=make_seed(24 << 30, 3))
    make_dual(out, 'esp-other-seed-dual', line_273(), other_seed_inputs)
    rc_s, _ = build(out, 'esp-other-seed-dual', '--name', 'esp-other-seed', '--firmware-dir', str(fw_dir))
    check(rc_s == 0, 'other-seed ESP fixture built')
    rc, log = build(out, 'esp-new-dual', '--name', 'x-seed', '--rollback-from', str(out / 'esp-other-seed.json'), expect=1)
    check(rc != 0 and 'differs from current seed' in log, 'rollback ESP with another seed: refused')

    # Refusal 3: nonexistent --rollback-from file is refused.
    rc, log = build(out, 'esp-new-dual', '--name', 'x-miss', '--rollback-from', str(out / 'no-such.json'), expect=1)
    check(rc != 0 and 'not a file' in log, 'missing --rollback-from file: refused')
    shutil.rmtree(out, ignore_errors=True)


def make_arm64_pe_fixture(size=4096):
    buf = bytearray(size)
    buf[0:2] = b'MZ'
    struct.pack_into('<I', buf, 0x3c, 0x80)
    buf[0x80:0x84] = b'PE\x00\x00'
    struct.pack_into('<H', buf, 0x84, 0xAA64)
    return bytes(buf)


def make_fdt_fixture(size=256):
    buf = bytearray(size)
    struct.pack_into('>II', buf, 0, 0xD00DFEED, size)
    return bytes(buf)


def make_cpio_gz_fixture():
    # Minimal valid newc cpio trailer archive, gzipped.
    trailer = b'070701' + b'0' * 88 + b'0000000B' + b'0' * 8 + b'TRAILER!!!\x00\x00\x00\x00'
    return gzip.compress(trailer, mtime=0)


def make_maint_bootimg_v2(kernel, initrd, dtb, cmdline):
    page = 4096
    align = lambda n: (n + page - 1) // page * page  # noqa: E731
    hdr = bytearray(page)
    hdr[0:8] = b'ANDROID!'
    struct.pack_into('<10I', hdr, 8, len(kernel), 0x8000, len(initrd), 0x01000000, 0, 0, 0x100, page, 2, 0)
    cmd_bytes = cmdline.encode('ascii')
    hdr[64:64 + len(cmd_bytes)] = cmd_bytes
    hdr[576:608] = bytes([0xB3]) * 32  # id[8] digest sits at 576..608, extra_cmdline at 608..1632
    struct.pack_into('<IQIIQ', hdr, 1632, 0, 0, 1660, len(dtb), 0x01f00000)
    return (bytes(hdr) + kernel.ljust(align(len(kernel)), b'\0') +
            initrd.ljust(align(len(initrd)), b'\0') + dtb.ljust(align(len(dtb)), b'\0'))


def test_builder_maint_and_shell(tmp):
    """--maint-from (bootimg v2 and dir) + --shell-efi: stages EFI/UniXNU/Payloads/maint/{Image,initrd.gz,piano.dtb}
    and EFI/UniXNU/Tools/Shell.efi, adds id='maint-linux' in unixnu.toml (default stays macos-27.3), validates
    byte-for-byte read-back and refusals."""
    print('== build-k273-esp.py --maint-from / --shell-efi')
    out = tmp / 'maint-out'
    out.mkdir()
    base, inputs, _ = make_dual(out, 'esp-base-m', line_273())
    m_kernel = make_arm64_pe_fixture(8192)
    m_initrd = make_cpio_gz_fixture()
    m_dtb = make_fdt_fixture(512)
    m_cmd = 'rdinit=/init console=ttyMSM0,115200n8 log_buf_len=2M panic=15 piano.diag=maintenance piano.maint_idle=600'
    bootimg = tmp / 'boot-ram-maintenance.img'
    bootimg.write_bytes(make_maint_bootimg_v2(m_kernel, m_initrd, m_dtb, m_cmd))
    shell_efi = tmp / 'Shell.efi'
    shell_bytes = make_arm64_pe_fixture(4096)
    shell_efi.write_bytes(shell_bytes)

    # 1. Build from Android bootimg v2 + --shell-efi.
    rc, log = build(out, 'esp-base-m', '--name', 'esp-maint-img', '--maint-from', str(bootimg),
                    '--shell-efi', str(shell_efi), '--timeout', '7')
    check(rc == 0 and 'maintenance Linux from boot-ram-maintenance.img (maint-linux)' in log and
          'UEFI Shell staged at EFI/UniXNU/Tools/Shell.efi' in log,
          f'--maint-from bootimg v2 + --shell-efi builds ({log.strip().splitlines()[-1][-90:] if log.strip() else ""})')
    rec = json.loads((out / 'esp-maint-img.json').read_text()) if rc == 0 else {}
    fat = common.fat32_read(out / 'esp-maint-img.img') if rc == 0 else {'files': {}, 'problems': ['failed']}
    files = fat['files']
    check(not fat['problems'] and
          files.get('EFI/UniXNU/Payloads/maint/Image') == m_kernel and
          files.get('EFI/UniXNU/Payloads/maint/initrd.gz') == m_initrd and
          files.get('EFI/UniXNU/Payloads/maint/piano.dtb') == m_dtb and
          files.get('EFI/UniXNU/Tools/Shell.efi') == shell_bytes,
          'maint kernel, initrd, dtb and Shell.efi staged byte for byte')
    menu = common.toml_loads(files['EFI/UniXNU/unixnu.toml'].decode()) if files else {}
    m_entry = next((e for e in menu.get('entry', []) if e['id'] == 'maint-linux'), {})
    check(menu.get('boot', {}).get('default') == 'macos-27.3' and
          m_entry.get('type') == 'linux' and
          m_entry.get('path') == 'Payloads/maint/Image' and
          m_entry.get('initrd') == 'Payloads/maint/initrd.gz' and
          m_entry.get('dtb') == 'Payloads/maint/piano.dtb' and
          m_entry.get('args') == m_cmd,
          'unixnu.toml default stays macos-27.3 and adds type=linux maint-linux entry')
    check(rec.get('timeout') == menu['boot']['timeout'] == 7, 'the ESP menu and record agree on the timeout override')
    check(common.check_esp_payloads(files, rec) == WINDOW13,
          'common.check_esp_payloads accepts ESP with maint-linux + Shell.efi')
    check(rec.get('maintenance', {}).get('source_kind') == 'bootimg-v2' and
          rec['maintenance']['files']['kernel']['sha256'] == sha(m_kernel) and
          rec.get('shell_efi', {}).get('sha256') == sha(shell_bytes),
          'build record carries maintenance and shell_efi provenance + hashes')

    # 2. Build from directory produces identical maintenance files.
    mdir = tmp / 'maint-dir'
    mdir.mkdir()
    (mdir / 'Image').write_bytes(m_kernel)
    (mdir / 'initrd.gz').write_bytes(m_initrd)
    (mdir / 'piano.dtb').write_bytes(m_dtb)
    (mdir / 'cmdline.txt').write_text(m_cmd + '\n')
    rc, log = build(out, 'esp-base-m', '--name', 'esp-maint-dir', '--maint-from', str(mdir))
    rec_d = json.loads((out / 'esp-maint-dir.json').read_text()) if rc == 0 else {}
    check(rc == 0 and rec_d.get('maintenance', {}).get('source_kind') == 'dir' and
          rec_d['maintenance']['files'] == rec['maintenance']['files'],
          '--maint-from directory stages identical files')

    # 3. Refusals: non-PE kernel, non-gzip initrd, non-FDT dtb, missing piano.diag=maintenance, non-PE shell.
    bad_dir = tmp / 'maint-bad'
    bad_dir.mkdir()
    (bad_dir / 'Image').write_bytes(b'NOT_PE' * 200)
    (bad_dir / 'initrd.gz').write_bytes(m_initrd)
    (bad_dir / 'piano.dtb').write_bytes(m_dtb)
    rc, log = build(out, 'esp-base-m', '--name', 'x-badk', '--maint-from', str(bad_dir), expect=1)
    check(rc != 0 and 'missing MZ header' in log, 'non-PE maint kernel refused')

    (bad_dir / 'Image').write_bytes(m_kernel)
    (bad_dir / 'initrd.gz').write_bytes(b'not gzip')
    rc, log = build(out, 'esp-base-m', '--name', 'x-badinitrd', '--maint-from', str(bad_dir), expect=1)
    check(rc != 0 and 'not gzip-compressed' in log, 'non-gzip maint initrd refused')

    (bad_dir / 'initrd.gz').write_bytes(m_initrd[:-1])
    rc, log = build(out, 'esp-base-m', '--name', 'x-truncated', '--maint-from', str(bad_dir), expect=1)
    check(rc != 0 and 'invalid gzip initrd' in log and 'Traceback' not in log and
          not (out / 'x-truncated.img').exists() and not (out / 'x-truncated.json').exists(),
          'truncated gzip maint initrd refused before publishing')

    (bad_dir / 'initrd.gz').write_bytes(m_initrd)
    (bad_dir / 'piano.dtb').write_bytes(b'NOT_FDT' * 20)
    rc, log = build(out, 'esp-base-m', '--name', 'x-baddtb', '--maint-from', str(bad_dir), expect=1)
    check(rc != 0 and 'FDT magic' in log, 'non-FDT maint dtb refused')

    (bad_dir / 'piano.dtb').write_bytes(m_dtb)
    (bad_dir / 'cmdline.txt').write_text('rdinit=/init console=ttyMSM0,115200n8\n')
    rc, log = build(out, 'esp-base-m', '--name', 'x-badcmd', '--maint-from', str(bad_dir), expect=1)
    check(rc != 0 and 'piano.diag=maintenance' in log, 'maint cmdline without piano.diag=maintenance refused')

    bad_shell = tmp / 'bad-shell.efi'
    bad_shell.write_bytes(b'not pe')
    rc, log = build(out, 'esp-base-m', '--name', 'x-badshell', '--shell-efi', str(bad_shell), expect=1)
    check(rc != 0 and 'missing MZ header' in log, 'non-PE --shell-efi refused')

    shutil.rmtree(out, ignore_errors=True)


def test_tablet_sh(tmp):
    print('== tablet.sh discard-info / discard / zero (a fake sysfs)')
    fs, dev = tmp / 'fs', tmp / 'dev'
    dev.mkdir()
    ufs = fs / 'sys/devices/platform/soc@0/1d84000.ufshc/host0'
    for disk, lun in (('sda', 0), ('sde', 4)):
        target = ufs / f'target0:0:0/0:0:0:{lun}'
        target.mkdir(parents=True)
        (fs / f'sys/block/{disk}/queue').mkdir(parents=True)
        (fs / f'sys/block/{disk}/queue/logical_block_size').write_text('4096\n')
        (fs / f'sys/block/{disk}/queue/discard_max_bytes').write_text('2147483648\n')
        (fs / f'sys/block/{disk}/queue/discard_granularity').write_text('4096\n')
        os.symlink(target, fs / f'sys/block/{disk}/device')
    (fs / 'sys/class/block').mkdir(parents=True)
    for node, name, start, size in (('sda35', 'linux_rootfs', 448487424, 4096), ('sda36', 'linux_data', 574316544, 4096),
                                    ('sde13', 'boot_a', 618800, 4096)):
        d = fs / 'sys/class/block' / node
        d.mkdir()
        (d / 'partition').write_text(node.lstrip('sdae') + '\n')
        (d / 'uevent').write_text(f'MAJOR=8\nDEVTYPE=partition\nPARTNAME={name}\n')
        (d / 'start').write_text(f'{start}\n')
        (d / 'size').write_text(f'{size}\n')
        (dev / node).write_bytes(os.urandom(size * 512 + 4096))
    (fs / 'sys/class/block/sda').mkdir()
    (fs / 'sys/class/block/sda/uevent').write_text('DEVTYPE=disk\n')
    (dev / 'sda').write_bytes(os.urandom(8192))
    script = tmp / 'tablet-fakesys.sh'
    script.write_text((HERE / 'tablet.sh').read_text().replace('/sys/', f'{fs}/sys/'))
    env = dict(os.environ, PIANO_PP_DIR=str(tmp / 'pp'), PIANO_DEV_DIR=str(dev), PIANO_HOST_IP='127.0.0.1')

    def run(*argv):
        r = subprocess.run(['sh', str(script), *map(str, argv)], capture_output=True, text=True, env=env)
        return dict(line.split('=', 1) for line in r.stdout.splitlines() if '=' in line)

    tail = (dev / 'sda35').read_bytes()[4096 * 512:]
    got = run('zero', 'sda35', 'linux_rootfs', 448487424, 4096)
    data = (dev / 'sda35').read_bytes()
    check(got.get('zeroed') == 'sda35 bytes=2097152' and data[:2097152] == bytes(2097152) and data[2097152:] == tail,
          f'zero: exactly the partition\'s bytes ({got})')
    before = {n: (dev / n).read_bytes() for n in ('sda', 'sda36', 'sde13')}
    for argv, why in ((('sda36', 'linux_rootfs', 574316544, 4096), 'named \'linux_data\''),
                      (('sda', 'linux_rootfs', 0, 16), 'not a partition'),
                      (('sde13', 'boot_a', 618800, 4096), 'not a partition of LUN 0'),
                      (('sda35', 'linux_rootfs', 448487432, 4096), 'starts at'),
                      (('sda35', 'linux_rootfs', 448487424, 4104), 'sectors, not'),
                      (('../sda35', 'linux_rootfs', 448487424, 4096), 'node')):
        for cmd in ('zero', 'discard'):
            got = run(cmd, *argv)
            check(why in got.get('error', ''), f'{cmd} {argv[0]} {argv[1]} {argv[2]}+{argv[3]}: refused ({got.get("error")})')
    check(all((dev / n).read_bytes() == b for n, b in before.items()), 'the refused ones wrote nothing')
    got = run('discard-info', 'sda35')
    check(got.get('discard_max_bytes') == '2147483648' and got.get('discard') in ('0', '1') and 'tool' in got, f'discard-info: {got}')


# ---------------------------------------------------------------------------------------------------------------------------
# the fake tablet

def store_block(identity, pages, generation, bound=None, ext=True):
    raw = bytearray(B)
    raw[:8] = b'SHNGDATA'
    struct.pack_into('<IIQ', raw, 8, 1, 64, pages)
    raw[24:56] = identity
    struct.pack_into('<I', raw, 56, generation)
    struct.pack_into('<I', raw, 60, zlib.crc32(bytes(raw[:60])))
    if ext:
        raw[64:72] = b'SHNGEXT1'
        struct.pack_into('<IIQQ', raw, 72, common.BOUND if bound is not None else 0, 0, 0, bound or 0)
        struct.pack_into('<I', raw, 124, zlib.crc32(bytes(raw[64:124]), zlib.crc32(bytes(raw[:60]))))
    return bytes(raw)


def copy_sparse(src, dst, offset):
    """SRC into the sparse file DST at OFFSET, skipping its all-zero MiB (DST holds zeros there)."""
    zeros = bytes(MiB)
    with open(src, 'rb') as f, open(dst, 'r+b') as g:
        at = 0
        while chunk := f.read(MiB):
            if chunk != zeros[:len(chunk)]:
                g.seek(offset + at)
                g.write(chunk)
            at += len(chunk)


def build_tablet(tmp, out, dual, seed273):
    root = tmp / 'tablet'
    root.mkdir()
    lun0 = root / 'lun0.img'
    with open(lun0, 'wb') as f:
        f.truncate(common.LUN0_BLOCKS * B)
    head, tail = tp.make_gpt([(34, 'linux_rootfs', ROOTFS_FIRST, ROOTFS_FIRST + ROOTFS_BLOCKS - 1),
                           (35, 'linux_data', common.DATA_FIRST, common.DATA_LAST),
                           (36, 'esp', common.ESP_FIRST, common.ESP_FIRST + common.ESP_BLOCKS - 1)])
    tp.write_at(lun0, 0, head)
    tp.write_at(lun0, (common.LUN0_BLOCKS - 5) * B, tail)
    (out / 'gpt-head.bin').write_bytes(head)
    (out / 'gpt-tail.bin').write_bytes(tail)
    common.write_json(out / 'gpt.json', {'gpt-head.bin': {'sha256': sha(head)}, 'gpt-tail.bin': {'sha256': sha(tail)},
                                         'esp_guid': '3F8B0988-0000-0000-0000-000000000000'})
    # linux_rootfs: the 27.0.1 root's manifest, random contents, its store's header (unbound) at today's place
    tp.write_at(lun0, ROOTFS_FIRST * B, os.urandom(ROOTFS_BLOCKS * B))
    manifest = bytearray(B)
    manifest[:8] = b'SHNGROOT'
    struct.pack_into('<IIQ', manifest, 8, 1, 2, 31 * 10 ** 9 // B * B)
    tp.write_at(lun0, ROOTFS_FIRST * B, bytes(manifest))
    tp.write_at(lun0, 68119455 * B, store_block(bytes.fromhex(dual['seed']['identity_sha256']), dual['seed']['pages'], 5))
    # linux_data: the 27.3 root's manifest and the 27.3 store bound to its LBA
    manifest = bytearray(B)
    manifest[:8] = b'SHNGROOT'
    struct.pack_into('<IIQ', manifest, 8, 1, 2, ROOT_IMAGE_BYTES)
    tp.write_at(lun0, common.DATA_FIRST * B, bytes(manifest) + os.urandom(B))
    tp.write_at(lun0, STORE_LBA * B, store_block(bytes.fromhex(seed273['identity_sha256']), seed273['pages'], 3, bound=STORE_LBA) +
                os.urandom(4 * B))
    copy_sparse(out / dual['image'], lun0, common.ESP_FIRST * B)
    # LUN 4: boot_a = the v5 stand-in (13 GiB DarwinBoot), the other three their own markers; all sparse
    lun4 = root / 'lun4.img'
    with open(lun4, 'wb') as f:
        f.truncate(1 << 30)
    boot5 = out / 'boot-test5-signed.img'
    with open(boot5, 'wb') as f:
        f.truncate(common.BOOT_PARTITION_BYTES)
        f.write(b'ANDROID!' + b'v5 stand-in')
    boot4 = out / 'boot-test4-signed.img'
    with open(boot4, 'wb') as f:
        f.truncate(common.BOOT_PARTITION_BYTES)
        f.write(b'ANDROID!' + b'v4 stand-in')
    common.write_json(out / 'boot-v5.json', {'series': 5, 'fd': {'ram_window': common.DARWIN_WINDOW_MAX},
                                             'signed': {boot5.name: {'sha256': common.sha(boot5)}}})
    common.write_json(out / 'boot.json', {'signed': {boot4.name: {'sha256': common.sha(boot4)}}})
    for name, (_, off, size) in tp.LUN4.items():
        tp.write_at(lun4, off, b'ANDROID!v5 stand-in' if name == 'boot_a' else f'{name} of slot A'.encode())
    return root


def snapshot(root, out):
    lun0, lun4 = root / 'lun0.img', root / 'lun4.img'
    return {'GPT head': tp.sha_region(lun0, 0, 6 * B), 'GPT tail': tp.sha_region(lun0, (common.LUN0_BLOCKS - 5) * B, 5 * B),
            'linux_rootfs': tp.sha_region(lun0, ROOTFS_FIRST * B, ROOTFS_BLOCKS * B),
            'ESP': tp.sha_region(lun0, common.ESP_FIRST * B, common.ESP_BLOCKS * B),
            'linux_data block 0': tp.sha_region(lun0, common.DATA_FIRST * B, B),
            'the 27.3 store window head': tp.sha_region(lun0, STORE_LBA * B, 5 * B),
            'boot_a': tp.sha_region(lun4, tp.LUN4['boot_a'][1], tp.LUN4['boot_a'][2]),
            'boot_b': tp.sha_region(lun4, tp.LUN4['boot_b'][1], tp.LUN4['boot_b'][2])}


def test_session(tmp, out, dual, seed273, inputs, keep=False):
    print('== maint-session.py: the 27.3-only ESP and linux_rootfs (a fake tablet)')
    root = build_tablet(tmp, out, dual, seed273)
    lun0, lun4 = root / 'lun0.img', root / 'lun4.img'
    nas, home = tmp / 'nas', tmp / 'home'
    nas.mkdir()
    home.mkdir()
    stock = home / 'Downloads/XiaomiPad8Pro-Ubuntu/CRITICAL-BACKUP/android-set'
    stock.mkdir(parents=True)
    for name in ('boot', 'vendor_boot', 'init_boot'):
        (stock / f'{name}.img').write_text(f'fixture {name}')
    (tmp / 'fake-shell.py').write_text(f'import sys; sys.path.insert(0, {str(HERE)!r}); import importlib.util\n'
                                       f'spec = importlib.util.spec_from_file_location("t", {str(HERE / "test-persist.py")!r})\n'
                                       'm = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)\n'
                                       'sys.stdout.write(m.fake_shell(sys.argv[1]))\n')
    # maint-session.py with slot A's vendor_boot_a / init_boot_a of this fake tablet in place of Ubuntu's (common's constants)
    (tmp / 'maint-wrap.py').write_text(f'import os, runpy, sys\nsys.path.insert(0, {str(HERE)!r})\nimport common\n'
                                       'common.VENDOR_BOOT_A_SHA256 = os.environ["FAKE_VENDOR_BOOT_A_SHA256"]\n'
                                       'common.INIT_BOOT_A_SHA256 = os.environ["FAKE_INIT_BOOT_A_SHA256"]\n'
                                       'for name, pin in (("boot", "ANDROID_BOOT_A_SHA256"), ("vendor_boot", "ANDROID_VENDOR_BOOT_SHA256"),\n'
                                       '                  ("init_boot", "ANDROID_INIT_BOOT_SHA256")):\n'
                                       '    setattr(common, pin,\n'
                                       '            common.sha(common.BACKUP / "android-set" / (name + ".img")))\n'
                                       f'sys.argv[0] = {str(MAINT)!r}\nrunpy.run_path({str(MAINT)!r}, run_name="__main__")\n')
    env = dict(os.environ, FAKE_ROOT=str(root), PIANO_PERSIST_OUT=str(out), PIANO_MAINT_HOST='127.0.0.1', PIANO_BACKUP_DIR=str(nas),
               PIANO_SERIAL='test', PIANO_MAINT_SHELL=str(tmp / 'fake-shell.py'), PYTHONDONTWRITEBYTECODE='1', HOME=str(home),
               PIANO_JOB_POLL='0.2', PIANO_TEST_NO_REAL_DEVICE='1',   # the guard: a fake tablet's session never runs a real fastboot
               FAKE_VENDOR_BOOT_A_SHA256=tp.sha_region(lun4, tp.LUN4['vendor_boot_a'][1], tp.LUN4['vendor_boot_a'][2]),
               FAKE_INIT_BOOT_A_SHA256=tp.sha_region(lun4, tp.LUN4['init_boot_a'][1], tp.LUN4['init_boot_a'][2]))
    for k in [k for k in env if k.startswith('PIANO_') and k not in ('PIANO_PERSIST_OUT', 'PIANO_MAINT_HOST', 'PIANO_BACKUP_DIR',
                                                                       'PIANO_SERIAL', 'PIANO_MAINT_SHELL', 'PIANO_JOB_POLL',
                                                                       'PIANO_TEST_NO_REAL_DEVICE')]:
        env.pop(k)
    E = 'esp-k273-only.img'
    esp = ['--esp', E, '--esp-final', E]
    base = [PY, str(tmp / 'maint-wrap.py'), '--session', str(tmp / 'session'), '--http-port', '18020', '--nc-port', '19020',
            '--rootfs-piece-mib', '32']
    state_path = tmp / 'session/state.json'

    def run(*steps, expect=0, **extra):
        r = subprocess.run(base + list(steps), capture_output=True, text=True, env=dict(env, **extra), timeout=3600)
        log = r.stdout + r.stderr
        with open(tmp / 'session-out.txt', 'a') as f:
            f.write(log)
        if r.returncode != expect:
            print(log[-4000:])
        check(r.returncode == expect, f'maint-session.py {" ".join(steps)}{" " + str(extra) if extra else ""} -> {r.returncode}')
        return log

    def state():
        return json.loads(state_path.read_text())

    def retire_backup_set():
        # The next phase starts a new set. Release the old synthetic ESP backup first.
        if not keep and (name := state().get('backup_name')):
            backup = nas / name
            if backup.is_dir():
                shutil.rmtree(backup)

    def esp_region():
        return tp.sha_region(lun0, common.ESP_FIRST * B, common.ESP_BLOCKS * B)

    rec = json.loads((out / 'esp-k273-only.json').read_text())
    start = snapshot(root, out)
    rootfs0 = tp.read(lun0, ROOTFS_FIRST * B, ROOTFS_BLOCKS * B)
    line = f'the store at LBA {STORE_LBA} on linux_data (seed {seed273["identity_sha256"][:16]}'
    log = run('map', 'backup', *esp, '--new-backup')
    check(line in log and 'IS the one this ESP resumes' in log, 'map: "the store at LBA 117998394 on linux_data ... IS the one this ESP resumes"')
    check('is NOT the one' not in log and 'no entry of esp-k273-only.img uses it' in log and 'linux_data block 0 is the SHNGROOT manifest' in log,
          'map: linux_rootfs only reported, the 27.3 root\'s manifest checked')
    log = run('--dry-run', 'map', 'backup', 'esp-final', 'check', 'maint-exit', *esp)
    check('would stop a real run' not in log and 'done (dry run' in log, 'dry run of the install session: clean')
    log = run('--dry-run', 'map', 'rootfs-backup', 'rootfs-clear', 'check', *esp)
    check('would stop a real run' not in log and 'done (dry run' in log, 'dry run of the rootfs session: clean')

    # -- the gate: esp-final refuses any other store, and the pair rule holds --------------------------------------------------
    hdr = STORE_LBA * B
    good = tp.read(lun0, hdr, B)
    other = os.urandom(32)
    for what, block, why in (
            ('bound to another LBA', store_block(bytes.fromhex(seed273['identity_sha256']), seed273['pages'], 3, bound=STORE_LBA + 1),
             f'bound to {STORE_LBA + 1}'),
            ('of another seed', store_block(other, seed273['pages'], 3, bound=STORE_LBA), 'of seed'),
            ('unbound', store_block(bytes.fromhex(seed273['identity_sha256']), seed273['pages'], 3), 'unbound'),
            ('blank', bytes(B), 'header is blank')):
        tp.write_at(lun0, hdr, block)
        log = run('map', 'esp-final', *esp, expect=3)
        check('is NOT the one this ESP resumes' in log and why in log and esp_region() == start['ESP'],
              f'esp-final refuses the 27.3-only ESP over a store {what}; the ESP untouched')
    tp.write_at(lun0, hdr, good)
    os.link(out / rec['image'], out / 'esp-k273-off.img')
    common.write_json(out / 'esp-k273-off.json', dict(rec, image='esp-k273-off.img',
                                                      store=dict(rec['store'], first_lba=STORE_LBA + 8)))
    log = run('map', 'esp-final', '--esp', 'esp-k273-off.img', '--esp-final', 'esp-k273-off.img', expect=3)
    check('NativeUfs puts a' in log and esp_region() == start['ESP'], 'esp-final refuses a record whose window is not NativeUfs\'s place')
    (out / 'esp-k273-off.json').unlink()
    (out / 'esp-k273-off.img').unlink()
    tp.write_at(lun4, tp.LUN4['boot_a'][1], b'ANDROID!v4 stand-in')
    log = run('map', 'esp-final', *esp, '--boot-image', 'boot-test4-signed.img', expect=3)
    check('that pair never boots' in log and esp_region() == start['ESP'], 'esp-final refuses the 13 GiB ESP over an 8 GiB FD (the pair rule)')
    tp.write_at(lun4, tp.LUN4['boot_a'][1], b'ANDROID!v5 stand-in')

    # -- install, and the rollback ------------------------------------------------------------------------------------------
    log = run('map', 'esp-final', 'check', *esp)
    installed = json.loads((out / 'installed.json').read_text())
    check(esp_region() == rec['sha256'] and installed['seed']['identity_sha256'] == seed273['identity_sha256'] and
          'IS the one this ESP resumes' in log.split('step check')[-1],
          'esp-final writes the 27.3-only ESP; installed.json has the 27.3 seed; check reads the bound store')

    # -- rootfs-backup -------------------------------------------------------------------------------------------------------
    log = run('map', 'rootfs-clear', *esp, expect=3)
    check('no verified backup of linux_rootfs' in log and tp.read(lun0, ROOTFS_FIRST * B, ROOTFS_BLOCKS * B) == rootfs0,
          'rootfs-clear without a backup: refused, nothing written')
    log = run('rootfs-backup', *esp, expect=3, FAKE_SEND_FAIL='always:96')
    prog = state().get('rootfs_backup_progress') or {}
    check('piece 3 of linux_rootfs failed 3 times' in log and sorted(prog.get('pieces', {})) == ['0', '1', '2'],
          'a piece whose stream always breaks: stopped after 3 tries, pieces 0-2 kept as verified')
    log = run('rootfs-backup', *esp, FAKE_SEND_FAIL='once:128')
    st = state()
    entry = st['backups'].get('linux_rootfs') or {}
    check(log.count('verified in an earlier run') == 3 and 'piece 4, try 1' in log and entry.get('verified'),
          'run again: resumes at piece 3, piece 4\'s broken stream retried, the backup verified')
    folder = nas / st['backup_name']
    inflated = b''.join(gzip.decompress((folder / q['file']).read_bytes()) for q in entry.get('pieces', []))
    sums = (folder / 'SHA256SUMS').read_text()
    check(inflated == rootfs0 and entry.get('sha256') == sha(rootfs0) and len(entry.get('pieces', [])) == 5 and
          all(f'{q["stored_sha256"]}  {q["file"]}' in sums and common.sha(folder / q['file']) == q['stored_sha256'] for q in entry['pieces']),
          'the stored pieces inflate to linux_rootfs byte for byte; SHA256SUMS has each stored piece')
    log = run('rootfs-backup', *esp)
    check('already backed up and verified' in log, 'rootfs-backup again: already backed up (the partition hashed again)')

    # -- rootfs-clear's refusals ---------------------------------------------------------------------------------------------
    def refused(what, why):
        log = run('map', 'rootfs-clear', *esp, expect=3)
        check(why in log and tp.sha_region(lun0, ROOTFS_FIRST * B, ROOTFS_BLOCKS * B) == start['linux_rootfs'],
              f'rootfs-clear refuses {what}; linux_rootfs untouched')

    piece = folder / entry['pieces'][2]['file']
    keep = piece.read_bytes()
    piece.write_bytes(keep[:100] + bytes([keep[100] ^ 1]) + keep[101:])
    refused('a stored piece that does not hash to its record', 'FAIL  every stored piece')
    piece.write_bytes(keep)
    tp.write_at(lun0, (ROOTFS_FIRST + 7) * B, b'changed')
    log = run('map', 'rootfs-clear', *esp, expect=3)
    check('FAIL  linux_rootfs read now = its backup' in log, 'rootfs-clear refuses a linux_rootfs that changed since its backup')
    tp.write_at(lun0, ROOTFS_FIRST * B, rootfs0[:8 * B])
    saved = state_path.read_text()
    st = state()
    st['backups']['linux_rootfs']['first_lba'] += 1
    state_path.write_text(json.dumps(st))
    refused('a backup of another geometry', 'FAIL  the backup is of linux_rootfs as mapped')
    state_path.write_text(saved)
    rec_text = (out / 'esp-k273-only.json').read_text()
    common.write_json(out / 'esp-k273-only.json', dict(rec, unixnu_toml=rec['unixnu_toml'] + '# changed\n'))
    refused('an ESP record whose menu is not the image\'s', 'its unixnu.toml is not its record\'s')
    (out / 'esp-k273-only.json').write_text(rec_text)
    keep_esp = tp.read(lun0, (common.ESP_FIRST + 1000) * B, 16)
    tp.write_at(lun0, (common.ESP_FIRST + 1000) * B, b'not an ESP image')
    refused('an ESP of no build record', 'is the image of a build record')
    tp.write_at(lun0, (common.ESP_FIRST + 1000) * B, keep_esp)
    run('map', *esp)
    run('rollback', 'esp-final', *esp)
    installed = json.loads((out / 'installed.json').read_text())
    check(esp_region() == start['ESP'] and installed['image'] == dual['image'] and
          installed['seed']['identity_sha256'] == dual['seed']['identity_sha256'],
          'rollback esp-final: the dual ESP again, installed.json its record (its seed)')
    refused('the dual ESP on the tablet (entries on linux_rootfs)', 'FAIL  esp-dual.img is a 27.3-only ESP')
    run('map', 'esp-final', *esp)
    check(esp_region() == rec['sha256'], 'esp-final again: the 27.3-only ESP')

    # -- rootfs-clear: a device that keeps data after a discard (zeros), then check and map -----------------------------------
    before = snapshot(root, out)
    log = run('map', 'rootfs-clear', 'check', *esp, FAKE_DISCARD_KEEPS='1')
    after = snapshot(root, out)
    zero = tp.sha_region(lun0, ROOTFS_FIRST * B, ROOTFS_BLOCKS * B) == sha(bytes(ROOTFS_BLOCKS * B))
    check(zero and 'zeros instead' in log and state()['rootfs_cleared']['method'] == 'discard+zero',
          'rootfs-clear: the discard left data (this device), so zeros: linux_rootfs reads zero')
    check(all(after[k] == before[k] for k in before if k != 'linux_rootfs'),
          'the GPT, the ESP, linux_data\'s manifest, the 27.3 store, boot_a/boot_b unchanged')
    check('ok    linux_rootfs reads zero from the medium: LBA 68110000+16384, LBA 68119455+16384, LBA 68134576+16384' in log,
          'the regions read back: first and last 64 MiB, 64 MiB from the old store header place LBA 68119455')
    log = run('map', 'check', *esp)
    check('linux_rootfs block 0: zero (cleared)' in log and 'IS the one this ESP resumes' in log, 'map and check after the clear: clean')
    log = run('map', 'check')
    check('linux_rootfs block 0: zero (cleared)' in log and 'IS the one this ESP resumes' in log,
          'map and check without --esp: judged by the ESP this install wrote (the 27.3-only one), not by the 27.0.1 rules')
    dual_text = (out / 'esp-dual.json').read_text()
    common.write_json(out / 'esp-dual.json', dict(dual, default='macos'))
    log = run('rollback', 'esp-final', *esp, expect=3)
    check('ESP menu default or command lines differ from the build record' in log and esp_region() == rec['sha256'],
          'rollback esp-final refuses a saved image whose default entry differs from its build record')
    (out / 'esp-dual.json').write_text(dual_text)

    # -- rollback rootfs-clear, resumed; the plain discard; everything back -----------------------------------------------------
    log = run('rollback', 'rootfs-clear', *esp)
    check(tp.read(lun0, ROOTFS_FIRST * B, ROOTFS_BLOCKS * B) == rootfs0 and state().get('rootfs_cleared') is None,
          'rollback rootfs-clear: linux_rootfs byte for byte as backed up')
    log = run('rollback', 'rootfs-clear', *esp)
    check(log.count('already as backed up') == 5, 'rollback rootfs-clear again: every piece already as backed up (resumes)')
    log = run('map', 'rootfs-clear', *esp)
    check(tp.sha_region(lun0, ROOTFS_FIRST * B, ROOTFS_BLOCKS * B) == sha(bytes(ROOTFS_BLOCKS * B)) and
          state()['rootfs_cleared']['method'] == 'discard' and 'zeros instead' not in log, 'rootfs-clear: the discard')
    run('rollback', 'rootfs-clear', *esp)
    run('map', *esp)
    run('rollback', 'esp-final', *esp)
    end = snapshot(root, out)
    for key in start:
        check(end[key] == start[key], f'at the end: {key} as at the start')

    # -- the whole-disk layout (2026-11-14): the root on linux_rootfs, the owner's store carried into all of linux_data -----------
    print('== the whole-disk layout: linux-data-root --root-part linux_rootfs, k273-store-grow')
    run('map', 'esp-final', *esp)
    run('map', 'rootfs-clear', *esp)
    po, bo = seed273['pages'], common.bitmap_blocks(seed273['pages'])
    present = [0, 1, 2, 1000, 1001, 1002, 1003, 40000, po - 1]
    bitmap = bytearray(bo * B)
    for i in present:
        bitmap[i // 8] |= 1 << (i % 8)
    tp.write_at(lun0, (STORE_LBA + 1) * B, bytes(bitmap))
    pages = {i: os.urandom(B) for i in present}
    for i, data in pages.items():
        tp.write_at(lun0, (STORE_LBA + 1 + bo + i) * B, data)
    old_window = tp.sha_region(lun0, STORE_LBA * B, (1 + bo) * B), {i: tp.read(lun0, (STORE_LBA + 1 + bo + i) * B, B) for i in present}
    grown = bytearray(inputs['seed273'])
    struct.pack_into('<Q', grown, 16, 200 << 30)
    (tmp / 'seed-200.img').write_bytes(bytes(grown))
    make_dual(out, 'esp-dual-short', line_273(long=False), inputs)
    build(out, 'esp-dual-short', '--name', 'esp-k273-short')   # as on the tablet: v2 is built from a 27.3-only record (no --split here)
    rc, log = build(out, 'esp-k273-short', '--seed', str(tmp / 'seed-200.img'), '--root-part', 'linux_rootfs', '--name', 'esp-k273-v2')
    v2 = json.loads((out / 'esp-k273-v2.json').read_text()) if rc == 0 else {}
    nf, pn = v2.get('store', {}).get('first_lba', 0), v2.get('seed', {}).get('pages', 0)
    bn = common.bitmap_blocks(pn)
    check(rc == 0 and pn == 200 << 18 and nf + 1 + bn + po <= STORE_LBA, f'the v2 ESP: 200 GiB seed, its store at LBA {nf} below the old one')
    other = bytearray(make_seed(200 << 30, 3))
    (tmp / 'seed-other.img').write_bytes(bytes(other))
    rc, _ = build(out, 'esp-k273-short', '--seed', str(tmp / 'seed-other.img'), '--root-part', 'linux_rootfs', '--name', 'esp-k273-v2x')
    root_new = bytearray(16 * B)
    root_new[:8] = b'SHNGROOT'
    struct.pack_into('<IIQ', root_new, 8, 1, 2, len(root_new))
    root_new[B:] = os.urandom(15 * B)
    (tmp / 'root-new.img').write_bytes(bytes(root_new))
    V2 = ['--esp', 'esp-k273-v2.img', '--esp-final', 'esp-k273-v2.img', '--root-part', 'linux_rootfs',
          '--root-image', str(tmp / 'root-new.img'), '--root-sha256', sha(bytes(root_new))]
    log = run('--dry-run', 'map', 'backup', 'k273-store-backup', 'linux-data-root', 'k273-store-grow', 'esp-final', 'check',
              'maint-exit', *V2, '--new-backup')
    check('would stop a real run' not in log and 'done (dry run' in log, 'dry run of the whole-disk session: clean')
    head0 = tp.read(lun0, nf * B, B)
    log = run('k273-store-grow', *V2, expect=3)
    check('no verified NAS backup of linux_data-k273-store' in log and tp.read(lun0, nf * B, B) == head0,
          'k273-store-grow without the old store\'s backup: refused, nothing written')
    log = run('map', 'k273-store-backup', *esp)
    st = state()
    folder = nas / st['backup_name']
    kept = st['backups'].get('linux_data-k273-store') or {}
    runs_text = (folder / 'linux_data-k273-store-runs.txt').read_text() if kept else ''
    want = b''.join(pages[i] for i in present)   # the runs joined across gaps of up to 32 pages: 0-2, 1000-1003, 40000, the last
    pieces = [tp.read(lun0, (STORE_LBA + 1 + bo + a) * B, (b - a + 1) * B) for a, b in ((0, 2), (1000, 1003), (40000, 40000), (po - 1, po - 1))]
    check(kept.get('sparse', {}).get('present') == 9 and kept.get('bytes') == 9 * B and
          (folder / kept.get('file', 'x')).read_bytes() == b''.join(pieces) == want and len(runs_text.splitlines()) == 4 and
          'linux_data-k273-store-runs.txt' in (folder / 'SHA256SUMS').read_text() and
          (folder / 'linux_data-k273-store-head.img').read_bytes() == tp.read(lun0, STORE_LBA * B, (1 + bo) * B),
          'k273-store-backup: only what differs from the seed (header, bitmap, the 9 present pages in 4 runs), runs list in SHA256SUMS')
    log = run('k273-store-grow', '--esp', 'esp-k273-v2x.img', expect=3)
    check('FAIL  the new seed is the old one with zeros appended' in log and tp.read(lun0, nf * B, B) == head0,
          'k273-store-grow to a seed that is not the old one grown: refused, nothing written')
    log = run('map', 'linux-data-root', 'k273-store-grow', 'esp-final', 'check', *V2)
    hdr = common.store_header(tp.read(lun0, nf * B, 128))
    newmap = tp.read(lun0, (nf + 1) * B, bn * B)
    check(hdr.get('state') == 'valid' and hdr.get('pages') == pn and hdr.get('bound_lba') == nf and hdr.get('generation') == 3 and
          hdr.get('identity') == v2['seed']['identity_sha256'], f'the new header: valid, {pn} pages, the grown seed, bound to LBA {nf}, '
                                                              'the old generation')
    check(newmap[:bo * B] == bytes(bitmap) and not any(newmap[bo * B:]), 'the new bitmap: the old one, then zeros')
    check(all(tp.read(lun0, (nf + 1 + bn + i) * B, B) == pages[i] for i in present), 'every present page at its index in the new window')
    check(tp.sha_region(lun0, STORE_LBA * B, (1 + bo) * B) == old_window[0] and
          all(tp.read(lun0, (STORE_LBA + 1 + bo + i) * B, B) == old_window[1][i] for i in present), 'the old window untouched')
    check('the old store holds 9 pages in 4 runs' in log and 'IS the one this ESP resumes' in log.split('step check')[-1] and
          tp.read(lun0, ROOTFS_FIRST * B, len(root_new)) == bytes(root_new) and esp_region() == v2['sha256'] and
          json.loads((out / 'installed.json').read_text())['image'] == 'esp-k273-v2.img',
          'the session: 9 pages in 4 runs, the root on linux_rootfs, the v2 ESP installed, check reads the grown store as the one it resumes')
    # rollback k273-store-backup over a damaged old window: the pages, then the header and bitmap, back
    for i in (1, 40000):
        tp.write_at(lun0, (STORE_LBA + 1 + bo + i) * B, os.urandom(B))
    tp.write_at(lun0, (STORE_LBA + 1) * B, os.urandom(B))
    run('map', '--esp', 'esp-k273-v2.img')
    run('rollback', 'k273-store-backup', '--esp', 'esp-k273-v2.img')
    check(tp.sha_region(lun0, STORE_LBA * B, (1 + bo) * B) == old_window[0] and
          all(tp.read(lun0, (STORE_LBA + 1 + bo + i) * B, B) == pages[i] for i in present),
          'rollback k273-store-backup: the present pages, the bitmap and the header as backed up')
    root_old = bytearray(root_new)
    root_old[B:] = os.urandom(15 * B)
    (tmp / 'root-old.img').write_bytes(bytes(root_old))
    log = run('rollback', 'k273-store-grow', '--esp', 'esp-k273-v2.img', '--root-image', str(tmp / 'root-old.img'),
              '--root-sha256', sha(bytes(root_old)))
    check(tp.read(lun0, common.DATA_FIRST * B, len(root_old)) == bytes(root_old) and
          tp.sha_region(lun0, STORE_LBA * B, (1 + bo) * B) == old_window[0], 'rollback k273-store-grow: the old root back on linux_data')

    # -- esp-delta: only the changed MiB of a newer ESP over the installed v2; rollback esp-final puts v2 back --------------------
    retire_backup_set()
    rc, _ = build(out, 'esp-k273-short', '--seed', str(tmp / 'seed-200.img'), '--root-part', 'linux_rootfs', '--arg', 'piano-wifi=8',
                  '--name', 'esp-k273-v3')
    v3 = json.loads((out / 'esp-k273-v3.json').read_text()) if rc == 0 else {}
    log = run('map', 'esp-delta', 'check', '--esp', 'esp-k273-v3.img', '--new-backup')
    check(rc == 0 and esp_region() == v3.get('sha256') and 'differs from esp-k273-v2.img in' in log and
          json.loads((out / 'installed.json').read_text())['image'] == 'esp-k273-v3.img',
          'esp-delta: v3 over v2 by its changed MiB only, read back = v3; installed.json follows')
    run('map', '--esp', 'esp-k273-v3.img')
    run('rollback', 'esp-final', '--esp', 'esp-k273-v3.img')
    check(esp_region() == v2['sha256'], 'rollback esp-final after esp-delta: v2 again (its image was the backup)')
    retire_backup_set()

    # -- check over a stale session state (2026-11-23 18:56, the real case): an older session left esp_written/esp_sha256 of an ESP
    #    no longer on the tablet (v9, untagged), its build record still here; a --new-backup run that writes no ESP (map backup
    #    check) must expect the ESP this backup set read before any write (= installed.json's v2), never the stale v9
    common.write_json(out / 'esp-k273-v9.json', dict(v2, image='esp-k273-v9.img', sha256='99' * 32))
    st = state()
    st.update(esp_written='esp-k273-v9.img', esp_sha256='99' * 32)
    st.pop('esp_set', None)
    state_path.write_text(json.dumps(st))
    log = run('map', 'backup', 'check', '--new-backup')
    tail = log.split('step check')[-1]
    if 'ESP = esp-k273-v2.img' not in tail:
        print('\n'.join(x for x in tail.splitlines() if 'ESP' in x or 'installed.json' in x))
    check('ESP = esp-k273-v2.img' in tail and 'ESP = esp-k273-v9' not in tail and 'esp-k273-v9.img of an older session: not used' in tail
          and 'installed.json (esp-k273-v2.img' in tail and esp_region() == v2['sha256'],
          'check after an older session\'s ESP value: expects the ESP this backup set read (v2 = installed.json), not the stale v9')
    (out / 'esp-k273-v9.json').unlink()
    tp.write_at(lun0, (common.ESP_FIRST + 3) * B, b'not v2')
    log = run('map', 'esp-delta', '--esp', 'esp-k273-v3.img', '--new-backup', expect=3)
    check('the tablet\'s ESP = the installed esp-k273-v2.img' in log and 'FAIL' in log, 'esp-delta refuses an ESP region that is not the installed image')


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--keep', type=Path)
    a = p.parse_args()
    tmp = Path(tempfile.mkdtemp(prefix='piano-k273-test-')) if not a.keep else a.keep
    tmp.mkdir(parents=True, exist_ok=True)
    try:
        test_entry_uses_rootfs()
        out, dual, inputs, seed273 = test_builder(tmp)
        test_builder_firmware_dir(tmp)
        test_builder_sensor_pack(tmp)
        test_builder_rollback_from(tmp)
        test_builder_maint_and_shell(tmp)
        (tmp / 'sh').mkdir()
        test_tablet_sh(tmp / 'sh')
        test_session(tmp, out, dual, seed273, inputs, keep=bool(a.keep))
    finally:
        if not a.keep:
            shutil.rmtree(tmp, ignore_errors=True)
    print(f'\n{"PASS" if not failures else "FAIL"}: {len(failures)} failure(s)')
    sys.exit(1 if failures else 0)


if __name__ == '__main__':
    main()
