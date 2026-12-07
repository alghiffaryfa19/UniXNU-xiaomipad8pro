#!/usr/bin/env python3
"""Host-only rehearsal of install-pad2.sh (LAYOUT.md M9) on a fake tablet: the orchestrator's stages run end-to-end over a
sparse 1 TB LUN 0 image holding this unit's STOCK tables (PIANO_PAD2_STOCK_GPT or the pad2 NAS backup, copied — the NAS is
never written), a fake adb (stage backup over a small /dev/block tree whose sda GPT-bin reads serve the stock bins), a fake
fastboot (getvar state, boot/reboot logged), the fake maintenance shell of test-persist/test-pad2-session, and the REAL
maintenance RAM image (PIANO_V110, sha-pinned as maint-session requires). Nothing touches a device; no NAS. Hermetic: the
shim directory is the ONLY fastboot/adb on PATH (no /opt/homebrew/bin) and PIANO_TEST_NO_REAL_DEVICE=1 makes install-pad2.sh,
backup-partitions.sh and maint-session.py refuse any binary that is not one of the shims; test_hermetic proves a
real-looking fastboot/adb first on PATH is never executed.

Flow:
  detect -> backup -> build (gpt bins + store header + the write plan) -> gpt (maintenance session: the new tables written
  and read back) -> [refusal: store-fresh over a foreign store] -> android -> system (store-fresh with pool pages +
  shared-format + boot-a selector + esp; slot-success-crc when ABL says slot a is not successful) -> verify -> [refusals: a
  wrong shared image and a pair-rule-breaking ESP record refuse the build; a corrupted live GPT refuses stage gpt] ->
  the rollback ladder (boot-a, esp, store-fresh, shared-format, gpt), each state asserted back.

  test-install-pad2.py
"""
import contextlib
import hashlib
import importlib.util
import io
import json
import os
import random
import shutil
import socket
import plistlib
import struct
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import common  # noqa: E402
import unit_profile  # noqa: E402
sys.path.insert(0, str(common.DEVICE / 'tooling/kc/tests'))
from kc_fixture import kc_bytes, prelink_plist  # noqa: E402

spec = importlib.util.spec_from_file_location('tp', HERE / 'test-persist.py')
tp = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tp)
spec = importlib.util.spec_from_file_location('tps2', HERE / 'test-pad2-session.py')
tps2 = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tps2)
spec = importlib.util.spec_from_file_location('layout_pad2', HERE / 'layout_pad2.py')
layout_mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(layout_mod)
spec = importlib.util.spec_from_file_location('slot_fixture', HERE / 'test-slot-success-crc.py')
slot_fixture = importlib.util.module_from_spec(spec)
with contextlib.redirect_stdout(io.StringIO()):   # that file runs its own self-test at import: keep it out of this run's output
    spec.loader.exec_module(slot_fixture)

B = common.LBA
MiB = 1 << 20
SERIAL = 'pad2inst'
BLOCKS = 257933312
POOL_LINE = ('native-ufs-root=1 native-ufs-pool-only=1 native-ufs-shared-part=shared_data data-store-part=macos_data '
             'data-store-lba={lba} data-persist=2 data-store-concurrent=2 piano-boot-guard=180 union-hide-lower=1 '
             'piano-boot-args=macos')
failures = []


def check(ok, what):
    print(('  ok    ' if ok else '  FAIL  ') + what, flush=True)
    if not ok:
        failures.append(what)


def stock_dir():
    return tps2.stock_dir()


def write_at(path, start, data):
    tp.write_at(path, start, data)


def sha_region(path, start, length):
    return tp.sha_region(path, start, length)


# ---------------------------------------------------------------------------------------------------------------------------
# The fake tablet's maintenance map (pad2 names, shared_data included), fake shell, fake adb, fake fastboot

def pad2_map_v3(root):
    lun0 = root / 'lun0.img'
    with open(lun0, 'rb') as f:
        f.seek(2 * B)
        entries = f.read(64 * 128)
    geom = {}
    for i in range(64):
        e = entries[i * 128:(i + 1) * 128]
        if any(e[:16]):
            first, last = struct.unpack_from('<QQ', e, 32)
            name = e[56:128].decode('utf-16le').rstrip('\0')
            geom[name] = f'sda{i + 1} {first * 8} {(last - first + 1) * 8}'
    lines = ['lun0=sda', 'lun0_block_size=4096', f'lun0_bytes={BLOCKS * B}', 'mounted=0']
    for name, (node, off, size) in tp.LUN4.items():
        lines.append(f'{name}={node} {off // 512} {size // 512}')
    for name in ('userdata', 'esp', 'macos_data', 'linux_rootfs', 'shared_data'):
        lines.append(f'{name}={geom.get(name, "none")}')
    return '\n'.join(lines)


_ORIG_FAKE_NODES = tp.fake_nodes


def fake_nodes_pad2(root):
    nodes = _ORIG_FAKE_NODES(root)
    nodes['sda'] = (root / 'lun0.img', 0, BLOCKS * B)
    return nodes


tp.fake_nodes = fake_nodes_pad2


def fake_shell_v3(command):
    for part in [c.strip() for c in command.split(';')]:
        argv = part.split()
        if len(argv) >= 3 and argv[0] == 'sh' and argv[1] == '/run/pp/tablet.sh' and argv[2] == 'map':
            return pad2_map_v3(Path(os.environ['FAKE_ROOT'])) + '\n'
        if len(argv) >= 4 and argv[0] == 'sh' and argv[1] == '/run/pp/tablet.sh' and argv[2] == 'file-sha':
            target = Path(os.environ['FAKE_ROOT']) / 'pp' / argv[3]
            if target.is_file():
                return f'sha256={hashlib.sha256(target.read_bytes()).hexdigest()}\n'
        if 'host_ip=' in part and 'echo' in part:
            return 'host_ip=127.0.0.1\n'
        if 'wget -q -O' in part and 'http://' in part:   # maint_bootstrap's and esp-write's tablet.sh install
            url = part.split('http://', 1)[1].split(' ', 1)[0]
            host_port, name = url.split('/', 1)
            data = tp.http_get(host_port.split(':')[1], name)
            target = part.split('-O ', 1)[1].split(' ', 1)[0]
            (Path(os.environ['FAKE_ROOT']) / 'pp' / Path(target).name).write_bytes(data)
            if 'sha256sum' in part:
                return f'{hashlib.sha256(data).hexdigest()}  /run/pp/{Path(target).name}\n'
            return ''
        if part.startswith('mv -f /run/pp/tablet.sh.new'):
            src, _, dst = part.partition('mv -f ')
            a, _, b = dst.partition(' ')
            Path(os.environ['FAKE_ROOT'], 'pp', Path(b).name).write_bytes(
                Path(os.environ['FAKE_ROOT'], 'pp', Path(a).name).read_bytes())
            Path(os.environ['FAKE_ROOT'], 'pp', Path(a).name).unlink(missing_ok=True)
            return ''
        if part == 'cat /sys/class/block/sde13/partition':
            return '13\n'
        if part == 'blockdev --getsize64 /dev/sde':
            return f'{1 << 30}\n'
    return tps2.fake_shell(command)


ADB_NAMES = ['boot_a', 'boot_b', 'vendor_boot_a', 'vendor_boot_b', 'init_boot_a', 'init_boot_b', 'xbl_a', 'xbl_b',
             'abl_a', 'abl_b', 'tz_a', 'hyp_a', 'vbmeta_a', 'vbmeta_b', 'dtbo_a', 'dtbo_b', 'persist', 'modem_a',
             'modemst1', 'modemst2', 'metadata', 'super', 'misc', 'keystore', 'frp', 'rescue', 'rawdump', 'userdata']
RANDOM = random.Random(20261201)


def build_adb_fake(root, stock):
    """A small /dev/block + /sys tree for stage backup's adb shim; sda's GPT-bin reads serve the real stock bins."""
    dev = root / 'adb/dev/block'
    sysfs = root / 'adb/sys'
    (dev / 'by-name').mkdir(parents=True)
    (root / 'adb/dev/null').touch()
    sizes = {}
    node_n = 0
    for name in ADB_NAMES:
        node_n += 1
        node = f'sda{node_n}'
        kib = 4 * 1024 if name in ('super', 'userdata') else 256
        data = bytes(RANDOM.getrandbits(8) for _ in range(kib * 1024))
        (dev / node).write_bytes(data)
        (dev / 'by-name' / name).symlink_to(f'/dev/block/{node}')
        sizes[node] = kib * 2   # 512-byte sectors
        d = sysfs / 'class/block' / node
        d.mkdir(parents=True)
        (d / 'partition').write_text(f'{node_n}\n')
        (d / 'size').write_text(f'{sizes[node]}\n')
        (d / 'uevent').write_text(f'DEVNAME={node}\nPARTNAME={name}\n')
    for disk, blocks in (('sda', BLOCKS), ('sdb', 1024), ('sdc', 1024), ('sdd', 1024), ('sde', 262144), ('sdf', 8192)):
        q = sysfs / 'block' / disk / 'queue'
        q.mkdir(parents=True)
        (q / 'logical_block_size').write_text('4096\n')
        (sysfs / 'block' / disk / 'size').write_text(f'{blocks * 8}\n')
    return dev, sysfs


ADB_SHIM = r'''#!/usr/bin/env python3
import hashlib, os, re, socketserver, struct, sys, threading
from pathlib import Path
ROOT = Path(os.environ['FAKE_ADB'])
DEV, SYS = ROOT / 'adb/dev/block', ROOT / 'adb/sys'
SERIAL = os.environ['FAKE_ADB_SERIAL']
HEAD = Path(os.environ['FAKE_SDA_HEAD'])
TAIL = Path(os.environ['FAKE_SDA_TAIL'])
BLOCKS = 257933312
args = sys.argv[1:]
out = sys.stdout
def fail(msg):
    print(f'adb: {msg}', file=sys.stderr); sys.exit(1)
if args[:1] == ['-s']:
    if args[1] != SERIAL: fail(f'wrong serial {args[1]}')
    args = args[2:]
if args[:1] == ['devices']:
    print('List of devices attached'); print(f'{SERIAL}\tdevice'); sys.exit(0)
if args[:1] == ['root']:
    print('adbd is already running as root'); sys.exit(0)
if not args or args[0] not in ('shell', 'exec-out'):
    fail(f'unsupported {args[:1]}')
cmd = ' '.join(args[1:])
if cmd == 'id -u':
    print('0'); sys.exit(0)
if cmd == 'ls /dev/block/by-name':
    for p in sorted((DEV / 'by-name').iterdir()): print(p.name)
    sys.exit(0)
if cmd == 'ls /sys/block':
    for p in sorted((SYS / 'block').iterdir()): print(p.name)
    sys.exit(0)
m = re.fullmatch(r'readlink /dev/block/by-name/([a-z_0-9]+)', cmd)
if m:
    link = DEV / 'by-name' / m.group(1)
    print(link.resolve() if link.is_symlink() else ''); sys.exit(0)
m = re.fullmatch(r'cat /sys/class/block/([a-z0-9]+)/size', cmd)
if m:
    print((SYS / 'class/block' / m.group(1) / 'size').read_text().strip()); sys.exit(0)
m = re.fullmatch(r'cat /sys/block/([a-z0-9]+)/size', cmd)
if m:
    print((SYS / 'block' / m.group(1) / 'size').read_text().strip()); sys.exit(0)
m = re.fullmatch(r'cat /sys/block/([a-z0-9]+)/queue/logical_block_size', cmd)
if m:
    print((SYS / 'block' / m.group(1) / 'queue' / 'logical_block_size').read_text().strip()); sys.exit(0)
m = re.fullmatch(r'dd if=/dev/block/([a-z0-9]+) bs=(\d+)(?: skip=(\d+))?(?: count=(\d+))? 2>/dev/null(\s*\|\s*sha256sum)?', cmd)
if not m:
    fail(f'unsupported command {cmd!r}')
node, bs, skip, count, want_sha = m.group(1), int(m.group(2)), int(m.group(3) or 0), int(m.group(4) or 0), bool(m.group(5))
if node == 'sda':   # the 1 TB LUN 0: only its GPT bins are read here, served from the stock bins
    if (bs, skip, count) == (4096, 0, 6):
        data = HEAD.read_bytes()
    elif (bs, skip, count) == (4096, BLOCKS - 6, 6):
        data = TAIL.read_bytes()
    else:
        fail(f'fake sda: only the GPT bins are readable (bs={bs} skip={skip} count={count})')
elif node in ('sdb', 'sdc', 'sdd', 'sde', 'sdf'):   # the other LUNs: their GPT bins read as zeros (their tables are stubs)
    data = bytes(count * bs)
else:
    data = (DEV / node).read_bytes()
    if skip or count:
        data = data[skip * bs:(skip + count) * bs]
if want_sha:
    print(hashlib.sha256(data).hexdigest())
else:
    sys.stdout.buffer.write(data)
    sys.stdout.buffer.flush()
'''

FASTBOOT_SHIM = r'''#!/usr/bin/env python3
import os, sys
args = sys.argv[1:]
if os.environ.get('FAKE_FB_LOG'):
    open(os.environ['FAKE_FB_LOG'], 'a').write(' '.join(args) + '\n')
if args[:1] == ['devices']:
    print(os.environ.get('FAKE_FB_DEVICES', f'{os.environ["FAKE_ADB_SERIAL"]}\tfastboot'))
    sys.exit(0)
if args[:1] == ['-s']:
    args = args[2:]
if args[:1] == ['getvar']:
    var = args[1].rstrip(':')
    state = {}
    for line in open(os.environ['FAKE_FB_STATE']):
        k, _, v = line.partition(': ')
        state[k.strip()] = v.strip()
    v = state.get(var)
    if v in (None, '', 'FAIL'):
        print(f'(bootloader) {var}: FAILED', file=sys.stderr)
        sys.exit(1)
    print(f'(bootloader) {var}: {v}')
    sys.exit(0)
if args[:1] in (['boot'], ['reboot'], ['continue']):
    sys.exit(0)
sys.exit(1)
'''


class PortHolder:
    """Accept (and ignore) connections on a port: maint-session's wait_shell probes PIANO_MAINT_HOST:2323."""
    def __init__(self, port):
        self.ls = socket.create_server(('127.0.0.1', port))
        self.ls.settimeout(0.5)
        self.run = True
        threading.Thread(target=self.loop, daemon=True).start()

    def loop(self):
        while self.run:
            try:
                c, _ = self.ls.accept()
                threading.Thread(target=self.hold, args=(c,), daemon=True).start()
            except socket.timeout:
                continue

    @staticmethod
    def hold(c):
        try:
            while c.recv(4096):
                pass
        except OSError:
            pass
        finally:
            c.close()

    def close(self):
        self.run = False
        self.ls.close()


# ---------------------------------------------------------------------------------------------------------------------------
# Fixtures

def test_hermetic(tmp):
    """PIANO_TEST_NO_REAL_DEVICE=1 (2026-12-01, after a rehearsal executed the real fastboot while two tablets were
    attached): with a real-looking fastboot/adb FIRST on PATH and none of the seams set, install-pad2.sh (stage android's
    fastboot, stage backup's adb) and maint-session.py (step abl-check) must stop at the guard, and the binaries on PATH must
    never execute. The stand-ins for the real binaries just append their argv to a log and exit 0 — if the guard ever fails,
    the log shows it and no device is touched. Runs without the stock bins: this is about the guard, not the tablet."""
    print('== the guard: a real-looking fastboot/adb on PATH is never executed')
    real, log = tmp / 'real', tmp / 'real-binaries.log'
    real.mkdir(parents=True)
    for name in ('fastboot', 'adb'):
        (real / name).write_text(f"#!/bin/sh\nprintf '%s\\n' \"$*\" >> '{log}'\nexit 0\n")
        (real / name).chmod(0o755)
    base = dict(os.environ, PATH=os.pathsep.join([str(real), '/usr/bin', '/bin', '/usr/sbin', '/sbin']),
                PIANO_TEST_NO_REAL_DEVICE='1', PIANO_SERIAL=SERIAL, PIANO_LOCALNET_PREFLIGHT='off',
                PIANO_PERSIST_OUT=str(tmp / 'guard-out'), PIANO_BACKUP_DIR=str(tmp / 'guard-nas'),
                PIANO_INSTALL_ASSUME_YES='1', PYTHONDONTWRITEBYTECODE='1')
    for seam in ('PIANO_INSTALL_FASTBOOT', 'PIANO_INSTALL_ADB', 'PIANO_INSTALL_SHIM_PATH', 'PIANO_MAINT_SHELL', 'PIANO_V110'):
        base.pop(seam, None)   # no seams: the PATH lookup is exactly what must be refused

    def run(argv):
        return subprocess.run(argv, capture_output=True, text=True, env=base, timeout=600)

    r = run(['bash', str(HERE / 'install-pad2.sh'), 'android'])
    out = r.stdout + r.stderr
    # fb_out's die runs inside $(... | sed | head): the guard line lands in the stage's run.log, the stage dies with the
    # empty-getvar refusal either way - what matters is rc 1 and the binary never running
    run_logs = list((tmp / 'guard-out/runs').glob('*-android/run.log')) if (tmp / 'guard-out/runs').is_dir() else []
    check(r.returncode == 1 and any('PIANO_TEST_NO_REAL_DEVICE=1' in p.read_text() and 'not a fake shim' in p.read_text()
                                    for p in run_logs),
          f'install-pad2.sh android stops at the guard before fastboot runs (rc {r.returncode}, run.log {bool(run_logs)})')
    r = run(['bash', str(HERE / 'install-pad2.sh'), 'backup'])
    out = r.stdout + r.stderr
    check(r.returncode == 1 and 'PIANO_TEST_NO_REAL_DEVICE=1' in out and 'backup-partitions.sh failed' not in out,
          f'install-pad2.sh backup stops at the adb guard before backup-partitions.sh runs (rc {r.returncode})')
    # --legacy-pad1: since 2026-12-07 (storage-SKU design D4) a serial without a unit profile is refused before any step
    # runs; the guard itself is what this test is about, so the fixed pad1 layout is taken explicitly to reach it
    r = run([sys.executable, str(HERE / 'maint-session.py'), '--session', str(tmp / 'guard-out/session'),
             '--serial', SERIAL, '--legacy-pad1', 'abl-check'])
    out = r.stdout + r.stderr
    check(r.returncode == 3 and 'PIANO_TEST_NO_REAL_DEVICE=1' in out and 'not a fake shim' in out,
          f'maint-session.py abl-check stops at the guard before fastboot runs (rc {r.returncode})')
    if r.returncode not in (0, 3):
        print(out[-1500:])
    check(not log.exists() or log.read_text() == '', 'the real-looking binaries on PATH were never executed')


def make_pool_esp(image, record_path, table, *, ram_window=0x340000000):
    """A synthetic pool-only ESP at the pad2 geometry: FAT32 4 KiB (-H esp_first, -T esp_blocks), the pool line as the
    default entry's arguments, a KC carrying the pool markers, a minimal DBRDISK1 seed of the profile's pool size."""
    def node(properties, children=()):
        header = struct.pack('<II', len(properties), len(children))
        return header + b''.join(struct.pack('<32sI', key, len(value)) + value + bytes(-len(value) % 4)
                                 for key, value in properties) + b''.join(children)

    chosen = node([(b'name', b'chosen\0'), (b'darwinboot-memory-size', struct.pack('<Q', ram_window)),
                   (b'piano-boot-args-macos', b'piano-usb=2\0')])
    adt = node([(b'name', b'device-tree\0')], [chosen])
    pages = table['seed_gib'] * 262144
    seed = b'DBRDISK1' + struct.pack('<IIQQ', 1, 4096, pages * 4096, 0)   # the 32-byte empty-store seed (pad1's shape)
    identity = common.seed_info(seed)['identity_sha256']
    kc = kc_bytes(prelink_plist(fmt=plistlib.FMT_XML), text_data=b'native-ufs-pool-only\0native-ufs-shared-part\0'
                  b'NativeRamBlock: pool-only refused:\0data-store-lba\0')
    line = POOL_LINE.format(lba=table['data_store_lba'])
    menu = ('[boot]\ntimeout = 5\ndefault = "macos-27.3"\n[kits]\nautoload = false\n'
            '[[entry]]\nid = "macos-27.3"\ntitle = "macOS 27.3 (Mac17,11)"\ntype = "xnu"\n'
            'path = "Payloads/kernel.macho"\ninitrd = "Payloads/scratch-data.img"\n'
            f'args = "{line}"\n')
    with tempfile.TemporaryDirectory() as temp:
        efi = Path(temp) / 'EFI'
        payload = efi / 'UniXNU/Payloads'
        payload.mkdir(parents=True)
        (payload.parent / 'unixnu.toml').write_text(menu)
        (payload / 'kernel.macho').write_bytes(kc)
        (payload / 'kernel.macho.adt').write_bytes(adt)
        (payload / 'scratch-data.img').write_bytes(seed)
        files = {str(f.relative_to(temp)): hashlib.sha256(f.read_bytes()).hexdigest()
                 for f in sorted(Path(temp).rglob('*')) if f.is_file()}
        for path in (efi, *efi.rglob('*')):
            os.utime(path, (1262304000, 1262304000))
        env = dict(os.environ, MTOOLS_SKIP_CHECK='1', TZ='UTC', SOURCE_DATE_EPOCH='1262304000')
        subprocess.run(['mformat', '-C', '-F', '-S', '5', '-M', '4096', '-T', str(table['esp_blocks']), '-h', '1', '-s', '1',
                        '-c', '1', '-H', str(table['esp_first']), '-v', 'PIANOESP', '-N', '50494e4f', '-i', str(image), '::'],
                       env=env, check=True)
        subprocess.run(['mcopy', '-i', str(image), '-s', '-Q', '-m', str(efi), '::/'], env=env, check=True)
    store = {'partition': 'macos_data', 'first_lba': table['data_store_lba'], 'blocks': table['window_blocks'],
             'last_lba': table['data_store_lba'] + table['window_blocks'] - 1, 'bound': True, 'reserve_blocks': 262144,
             'partition_first_lba': table['entries'][2]['first'],
             'partition_last_lba': table['entries'][2]['last'], 'resume_only': True}
    record = {'status': 'OFFLINE_BUILD_NOT_DEVICE_TESTED', 'image': image.name, 'bytes': image.stat().st_size,
              'sha256': common.sha(image), 'profile': 'pad2-triple-os-test', 'default': 'macos-27.3',
              'ram_window': ram_window, 'cmdlines': {'macos-27.3': line}, 'root_partition': None,
              'partition': {'lun': 0, 'index': table['entries'][1]['number'], 'first_lba': table['esp_first'],
                            'blocks': table['esp_blocks'],
                            'dd': f'bs=1M seek={table["esp_first"] // 256} count={table["esp_blocks"] // 256}'},
              'seed': {'identity_sha256': identity, 'pages': pages, 'store_blocks': table['window_blocks']},
              'store': store, 'files': files, 'timeout': 5}
    common.write_json(record_path, record)
    return record


def make_shared_image(path, table):
    """The host-made HFSX image of shared_data: the real newfs_hfs -s -v Shared recipe over a full-size sparse file when
    newfs_hfs exists (it does on macOS), else a synthetic HX volume header pair with the same checks passing."""
    blocks = table['entries'][4]['blocks']
    size = blocks * B
    with open(path, 'wb') as f:
        f.truncate(size)
    vh = bytearray(512)
    vh[0:2], vh[2:4] = b'HX', struct.pack('>H', 5)
    struct.pack_into('>III', vh, 4, 0x100, int.from_bytes(b'10.0', 'big'), 0)   # unmounted clean, last mount, no journal
    struct.pack_into('>III', vh, 40, 4096, blocks, blocks - 64)   # the HFS+ volume header is big-endian
    vh[512 - 2:512] = b'\x00\x00'
    if shutil.which('newfs_hfs'):
        r = subprocess.run(['newfs_hfs', '-s', '-v', 'Shared', str(path)], capture_output=True, text=True)
        if r.returncode == 0:
            with open(path, 'rb') as f:
                f.seek(1024)
                got = f.read(2)
            if got == b'HX':
                return 'newfs_hfs -s -v Shared'
        print(f'  note  newfs_hfs failed ({r.stderr.strip()[:120]}): a synthetic HX volume stands in')
    with open(path, 'r+b') as f:
        f.seek(1024)   # the HFS+ volume header sits 1024 bytes into the volume
        f.write(vh)
        f.seek(-1024, 2)   # the alternate volume header 1024 bytes before the end
        f.write(vh)
    return 'synthetic HX volume header (newfs_hfs unavailable)'


def build_fixtures(ws, stock):
    """The profile, OUT fixtures (ESP + record, boot.json + selector, pool pages, shared image, lun4 GPT) and the fake
    tablet (sparse stock-table LUN 0, LUN 4 with the boot triplet and its GPT)."""
    head0 = (stock / tps2.builder.STOCK_HEAD).read_bytes()
    tail0 = (stock / tps2.builder.STOCK_TAIL).read_bytes()
    h1, entries_blob, disk_blocks, first_usable, last_usable = tps2.builder.parse_tables(head0, tail0)
    assert disk_blocks == BLOCKS
    spec = json.loads((HERE / 'pad2-triple-os.template.json').read_text())['layout_spec']
    table = layout_mod.triple_os(spec)
    profile = {'layout_kind': layout_mod.TRIPLE_OS_MARKER, 'serial': SERIAL, 'capacity': table['capacity'],
               'layout_spec': spec, 'stock_gpt': {'head_sha256': hashlib.sha256(head0).hexdigest(),
                                                  'tail_sha256': hashlib.sha256(tail0[B:]).hexdigest(),
                                                  'source': 'rehearsal stock bins'},
               'layout': json.loads(json.dumps(table))}
    profiles = ws / 'profiles'
    profiles.mkdir(parents=True)
    profile_path = profiles / f'{SERIAL}.json'
    common.write_json(profile_path, profile)
    lay = unit_profile.profile_of(profile_path)
    assert lay.table['entries'][4]['name'] == 'shared_data'

    # the fake tablet: sparse LUN 0 with the STOCK tables; LUN 4 with boot triplet + GPT (for slot-success-crc)
    root = ws / 'tablet'
    root.mkdir()
    lun0 = root / 'lun0.img'
    with open(lun0, 'wb') as f:
        f.truncate(BLOCKS * B)
    write_at(lun0, 0, head0)
    write_at(lun0, (BLOCKS - 6) * B, tail0)
    stock_ud_last = read_at(lun0, (BLOCKS - 6) * B, B)
    lun4 = root / 'lun4.img'
    with open(lun4, 'wb') as f:
        f.truncate(1 << 30)
    vb = ws / 'vb.img'
    vb.write_bytes(b'ANDROID! synthetic vendor_boot'.ljust(common.BOOT_PARTITION_BYTES, b'\0'))
    ib = ws / 'ib.img'
    ib.write_bytes(b'ANDROID! synthetic init_boot'.ljust(8 * MiB))
    write_at(lun4, tp.LUN4['vendor_boot_a'][1], vb.read_bytes())
    write_at(lun4, tp.LUN4['init_boot_a'][1], ib.read_bytes())
    boot_a_backup = os.urandom(4096).ljust(common.BOOT_PARTITION_BYTES, b'\0')
    write_at(lun4, tp.LUN4['boot_a'][1], boot_a_backup)
    total = (1 << 30) // B
    primary, backup, _, number = slot_fixture.synthetic(total=total, number=13)
    write_at(lun4, 0, primary)
    entries_blob4 = primary[2 * B:5 * B]
    write_at(lun4, (total - 7) * B, entries_blob4)
    write_at(lun4, (total - 5) * B, backup)

    out = ws / 'out'
    out.mkdir()
    esp_record = make_pool_esp(out / 'esp-pad2.img', out / 'esp-pad2.json', table)
    selector = b'ANDROID!' + b'PIANO-SW-SEL-V1\0' + os.urandom(8 * MiB)
    selector = selector.ljust(common.BOOT_PARTITION_BYTES, b'\0')
    boot = out / 'boot-pad2-signed.img'
    boot.write_bytes(selector)
    common.write_json(out / 'boot.json', {'signed': {boot.name: {'sha256': common.sha(boot)}},
                                          'fd': {'ram_window': 0x340000000}})
    page_first = table['data_store_lba'] + 1 + common.bitmap_blocks(table['seed_gib'] * 262144)
    runs = [(page_first, 4), (page_first + 32, 2)]
    pages = b''.join(bytes([0x50 + k]) * (c * B) for k, (_, c) in enumerate(runs))
    (out / 'store-pages.img').write_bytes(pages)
    (out / 'store-runs.txt').write_text(''.join(f'{d} {d} {c}\n' for d, c in runs))   # pad1 packer form: SRC=DST
    shared_recipe = make_shared_image(out / 'shared-data.img', table)
    pins = {'ANDROID_VENDOR_BOOT_SHA256': common.sha(vb), 'ANDROID_INIT_BOOT_SHA256': common.sha(ib)}
    return dict(root=root, out=out, profile=profile_path, table=table, head0=head0, tail0=tail0, esp_record=esp_record,
                boot=boot, boot_a_backup=boot_a_backup, stock_ud_last=stock_ud_last, pins=pins,
                shared_recipe=shared_recipe, page_runs=runs)


def read_at(path, start, length):
    with open(path, 'rb') as f:
        f.seek(start)
        return f.read(length)


# ---------------------------------------------------------------------------------------------------------------------------

def main():
    stock = stock_dir()
    tmp = Path(tempfile.mkdtemp(prefix='piano-install-pad2-'))
    ports = PortHolder(2323)
    try:
        test_hermetic(tmp)
        if not stock:
            print('== the rehearsal skips: no stock GPT bins (env PIANO_PAD2_STOCK_GPT or the pad2 NAS backup)')
            return
        ws = tmp / 'ws'
        ws.mkdir()
        cache = ws / 'stock'
        cache.mkdir()
        for name in (tps2.builder.STOCK_HEAD, tps2.builder.STOCK_TAIL):
            (cache / name).write_bytes((stock / name).read_bytes())
        fx = build_fixtures(ws, cache)
        root, out, table = fx['root'], fx['out'], fx['table']
        lun0, lun4 = root / 'lun0.img', root / 'lun4.img'
        dev, _ = build_adb_fake(ws, cache)
        shim = ws / 'shims'
        shim.mkdir()
        (shim / 'adb').write_text(ADB_SHIM)
        (shim / 'fastboot').write_text(FASTBOOT_SHIM)
        for name in ('adb', 'fastboot'):
            (shim / name).chmod(0o755)
        (shim / 'piano-fake-shims').write_text(
            'this directory holds the rehearsal\'s fake adb/fastboot (+ python3 -> this interpreter); a binary beside this\n'
            'marker is a shim, anything else is real and PIANO_TEST_NO_REAL_DEVICE=1 refuses to run it\n')
        (shim / 'python3').symlink_to(sys.executable)   # install-pad2.sh and maint-session run python3 by name
        (ws / 'fake-shell.py').write_text(
            'import sys\n'
            f'sys.path.insert(0, {str(HERE)!r})\n'
            'import importlib.util\n'
            f'spec = importlib.util.spec_from_file_location("ti", {str(Path(__file__).resolve())!r})\n'
            'm = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)\n'
            'sys.stdout.write(m.fake_shell_v3(sys.argv[1]))\n')
        fb_state = ws / 'fastboot-state.txt'
        fb_state.write_text(
            f'serialno: {SERIAL}\nproduct: piano\nunlocked: yes\ncurrent-slot: a\nslot-successful:a: yes\n'
            'slot-unbootable:a: no\nbattery-soc-ok: yes\nbattery-voltage: 4300 mV\nslot-retry-count:a: 7\n'
            'is-userspace: no\nlogical-block-size: 0x1000\npartition-size:boot_a: 0x6000000\n'
            'partition-size:userdata: 0xF2853FB000\npartition-size:super: 0x340000000\n')
        nas = ws / 'nas'
        nas.mkdir()
        env = dict(os.environ, FAKE_ROOT=str(root), FAKE_ADB=str(ws), FAKE_ADB_SERIAL=SERIAL,
                   FAKE_SDA_HEAD=str(cache / tps2.builder.STOCK_HEAD), FAKE_SDA_TAIL=str(cache / tps2.builder.STOCK_TAIL),
                   FAKE_FB_STATE=str(fb_state), FAKE_FB_LOG=str(ws / 'fastboot.log'),
                   PIANO_SERIAL=SERIAL, PIANO_PERSIST_OUT=str(out), PIANO_BACKUP_DIR=str(nas),
                   PIANO_MAINT_SHELL=str(ws / 'fake-shell.py'), PIANO_MAINT_HOST='127.0.0.1',
                   PIANO_LOCALNET_PREFLIGHT='off', PIANO_JOB_POLL='0.2', PIANO_INSTALL_ASSUME_YES='1',
                   PIANO_INSTALL_ESP='esp-pad2.img', PIANO_INSTALL_BOOT='boot-pad2-signed.img',
                   PIANO_INSTALL_HTTP_PORT='18320', PIANO_INSTALL_NC_PORT='19320',
                   PIANO_INSTALL_FASTBOOT=str(shim / 'fastboot'), PIANO_INSTALL_ADB=str(shim / 'adb'),
                   PIANO_INSTALL_SHIM_PATH=str(shim), PIANO_TEST_NO_REAL_DEVICE='1', PYTHONDONTWRITEBYTECODE='1')
        # hermetic: the shims are the ONLY fastboot/adb/python3 reachable — the homebrew platform-tools (a real fastboot,
        # seen executed by a rehearsal on 2026-12-01) is not on this PATH, and maint-session skips its PLATFORM_TOOLS
        # prepend while the guard is on
        env['PATH'] = os.pathsep.join([str(shim), '/usr/bin', '/bin', '/usr/sbin', '/sbin'])
        v110 = os.environ.get('PIANO_INSTALL_V110')
        if not v110:
            probe = common.DEVICE / 'private/v1.1.0/release/boot/boot-ram-maintenance.img'
            v110 = str(probe.parents[1]) if probe.is_file() else ''
        if v110:
            env['PIANO_V110'] = v110
        script = str(HERE / 'install-pad2.sh')

        def stage(name, *args, expect=0, extra_env=None):
            e = dict(env, **(extra_env or {}))
            r = subprocess.run(['bash', script, '--profile', str(fx['profile']), name, *args],
                               capture_output=True, text=True, env=e, timeout=3600)
            log = r.stdout + r.stderr
            (ws / f'stage-{name.replace(" ", "-")}.log').write_text(log)
            ok = r.returncode == expect
            check(ok, f'stage {name} -> rc {r.returncode}' + ('' if ok else f' (expected {expect})'))
            if not ok:
                print(log[-2500:])
            return r

        print('== detect')
        stage('detect')
        check('profile: pad2 serial=pad2inst' in (ws / 'stage-detect.log').read_text() and
              'data-store-lba=37713919' in (ws / 'stage-detect.log').read_text(), 'detect loads the triple-os profile')

        print('== backup (fake adb)')
        stage('backup')
        sets = sorted((nas / SERIAL).glob('backup-*'))
        check(len(sets) == 1 and (sets[0] / 'manifest.json').is_file(), 'one complete backup set with its manifest')
        check((sets[0] / 'sda-gpt-head.bin').read_bytes() == fx['head0'] and
              (sets[0] / 'sda-gpt-tail.bin').read_bytes() == fx['tail0'], 'the sda GPT bins are the stock tables')

        print('== build refusals (scratch OUTs)')
        def scratch_out(name, *, bad_shared=False, pair_break=False):
            o = ws / name
            o.mkdir()
            for f in ('esp-pad2.img', 'esp-pad2.json', 'boot-pad2-signed.img', 'boot.json', 'store-pages.img', 'store-runs.txt'):
                shutil.copyfile(out / f, o / f)
            if bad_shared:   # sparse: never materialize the 256 GiB image (the disk is not that big)
                src = out / 'shared-data.img'
                size = src.stat().st_size
                with open(src, 'rb') as f:
                    head4k, f2 = f.read(4 * 1024), None
                    f.seek(-2 * B, 2)
                    tail = f.read(2 * B)
                with open(o / 'shared-data.img', 'wb') as f2:
                    f2.truncate(size - MiB)   # a full-size image 1 MiB short: not the partition's size
                    f2.write(head4k)
                    f2.seek(-2 * B, 2)
                    f2.write(tail)
            if pair_break:
                make_pool_esp(o / 'esp-pad2.img', o / 'esp-pad2.json', table, ram_window=0x400000000)
            return o
        stage('build', expect=1, extra_env={'PIANO_PERSIST_OUT': str(scratch_out('out-bad-shared', bad_shared=True))})
        check('bytes, the partition is' in (ws / 'stage-build.log').read_text(),
              'the build refuses a shared image of the wrong size')
        stage('build', expect=1, extra_env={'PIANO_PERSIST_OUT': str(scratch_out('out-bad-pair', pair_break=True))})
        check('pair rule' in (ws / 'stage-build.log').read_text(),
              'the build refuses an ESP whose window the selector cannot take')

        print('== build (real)')
        stage('build')
        gpt = json.loads((out / 'gpt.json').read_text())
        check((out / 'gpt-head.bin').stat().st_size == 6 * B and (out / 'gpt-tail.bin').stat().st_size == 5 * B,
              'gpt-head.bin/gpt-tail.bin in OUT')
        plan = json.loads((out / 'pad2-write-plan.json').read_text())
        statuses = {kind: w[0]['status'] for kind, w in plan['writes'].items()}
        check(statuses == {'gpt': 'BUILT', 'store': 'READY', 'esp': 'READY', 'shared': 'READY', 'rootfs': 'EMPTY',
                           'boot_a': 'READY'}, f'plan statuses {statuses}')
        check(plan['esp_args']['data_store_lba'] == table['data_store_lba'] and
              plan['esp_args']['esp_first'] == table['esp_first'] and
              '--store-bounds' in plan['esp_args']['args'], 'the M8 ESP args are computed from the profile')
        check('fd_bound' in plan['writes']['boot_a'][0] and plan['writes']['boot_a'][0]['pair'] == 'ok',
              'the FD/ADT pins are checked in the plan')
        check(plan['writes']['rootfs'][0]['status'] == 'EMPTY', 'linux_rootfs stays empty without --rootfs-image')
        reserved = table['reserved_tail']['first']
        every = [w for items in plan['writes'].values() for w in items]
        check(all(w.get('first_lba', 0) + w.get('blocks', 0) <= reserved or 'boot_a' in str(w) for w in every),
              'no planned write reaches the reserved tail')

        # the packer's own head (packed-256g/store-head.img's shape) beside the runs: stage system serves its bitmap
        # verbatim — present pages 0-3 (run 1) and 33 (run 2's tail); the joined gap 32 stays absent
        bitmap_blocks = common.bitmap_blocks(table['seed_gib'] * 262144)
        packer_bm = bytearray(bitmap_blocks * B)
        for p in (0, 1, 2, 3, 33):
            packer_bm[p >> 3] |= 1 << (p & 7)
        (out / 'store-head.img').write_bytes((out / 'store-header.bin').read_bytes() + bytes(packer_bm))

        print('== gpt (maintenance session)')
        stage('gpt')
        check(sha_region(lun0, 0, 6 * B) == gpt['gpt-head.bin']['sha256'] and
              sha_region(lun0, (BLOCKS - 5) * B, 5 * B) == gpt['gpt-tail.bin']['sha256'], 'the new tables are on the disk')
        check(read_at(lun0, (BLOCKS - 6) * B, B) == fx['stock_ud_last'], "userdata's last block is untouched")

        print('== refusal: store-fresh over a foreign store')
        foreign = common.store_header_block(table['seed_gib'] * 262144, 'aa' * 32, 1, flags=common.BOUND,
                                            bound_lba=table['data_store_lba'])
        write_at(lun0, table['data_store_lba'] * B, foreign)
        stage('system', expect=1)
        write_at(lun0, table['data_store_lba'] * B, bytes(B))
        check(sha_region(lun0, table['data_store_lba'] * B, B) == hashlib.sha256(bytes(B)).hexdigest(),
              'the foreign header is gone again (the store window is blank)')

        print('== android sanity (SM8750 ABL prints the size WITHOUT a 0x prefix)')
        fb_state.write_text(fb_state.read_text().replace('partition-size:userdata: 0xF2853FB000',
                                                         'partition-size:userdata: 2000000000'))
        stage('android')

        print('== system (store-fresh + shared-format + boot-a + esp, then slot-success-crc)')
        fb_state.write_text(fb_state.read_text().replace('slot-successful:a: yes', 'slot-successful:a: no'))
        stage('system')
        header = out / 'store-header.bin'
        check(header.is_file() and read_at(lun0, table['data_store_lba'] * B, B) == header.read_bytes(),
              'the fresh store header is on the disk at data-store-lba')
        bitmap_blocks = common.bitmap_blocks(table['seed_gib'] * 262144)
        got = read_at(lun0, (table['data_store_lba'] + 1) * B, bitmap_blocks * B)
        got_bits = int.from_bytes(got, 'little')
        want_bits = 0
        for p in (0, 1, 2, 3, 33):       # run 1 whole + run 2's tail; the joined gap 32 stays absent
            want_bits |= 1 << p
        check(got == bytes(packer_bm) and got_bits == want_bits and got_bits.bit_count() == 5,
              "the presence bitmap is the packer head's, byte for byte (5 bits; the joined gap 32 absent)")
        page_first = fx['page_runs'][0][0]
        got = read_at(lun0, page_first * B, 4 * B) + read_at(lun0, fx['page_runs'][1][0] * B, 2 * B)
        check(got == (out / 'store-pages.img').read_bytes(), 'the pool pages are in the window (read back)')
        head_mib = 64
        with open(out / 'shared-data.img', 'rb') as f:
            want_head = f.read(head_mib * MiB)
        check(sha_region(lun0, table['entries'][4]['first'] * B, head_mib * MiB) == hashlib.sha256(want_head).hexdigest(),
              'the HFSX volume head is on the disk (read back)')
        with open(out / 'shared-data.img', 'rb') as f:
            f.seek(-2 * B, 2)
            want_alt = f.read(2 * B)
        check(read_at(lun0, (table['entries'][4]['last'] - 1) * B, 2 * B) == want_alt,
              'the alternate volume header is on the disk')
        check(sha_region(lun0, table['esp_first'] * B, table['esp_blocks'] * B) == common.sha(out / 'esp-pad2.img'),
              'the ESP region holds the image')
        check(read_at(lun4, tp.LUN4['boot_a'][1], common.BOOT_PARTITION_BYTES) == (out / 'boot-pad2-signed.img').read_bytes(),
              'boot_a holds the selector')
        ledger = json.loads((out / 'installed.json').read_text())
        check(ledger.get('image') == 'esp-pad2.img', 'installed.json published for the verified write')
        with open(lun4, 'rb') as f:
            f.seek(2 * B + 12 * 128 + 48)
            attrs = struct.unpack_from('<Q', f.read(8))[0]
        check(attrs >> 54 & 1 == 1, 'slot-success-crc set bit 54 of boot_a')

        print('== the firstboot present-0 repair: --store-bitmap-only over the bound store (the 0c0d0093 lane)')
        write_at(lun0, (table['data_store_lba'] + 1) * B, bytes(bitmap_blocks * B))   # the incident: a zero bitmap
        check(int.from_bytes(read_at(lun0, (table['data_store_lba'] + 1) * B, bitmap_blocks * B), 'little') == 0,
              'the incident reproduced: an all-zero presence bitmap under the valid bound header')
        repair = subprocess.run([sys.executable, str(HERE / 'maint-session.py'), '--serial', SERIAL,
                                 '--esp', 'esp-pad2.img', '--boot-image', 'boot-pad2-signed.img',
                                 '--profile', str(fx['profile']), '--http-port', '18320', '--nc-port', '19320',
                                 '--store-header', str(out / 'store-header.bin'),
                                 '--store-runs', str(out / 'store-runs.txt'), '--store-pages', str(out / 'store-pages.img'),
                                 '--store-head', str(out / 'store-head.img'), '--store-bitmap-only',
                                 'maint-boot', 'store-fresh'],
                                capture_output=True, text=True, env=env, timeout=1200)
        rlog = repair.stdout + repair.stderr
        (ws / 'repair-store-bitmap.log').write_text(rlog)
        check(repair.returncode == 0, f'the --store-bitmap-only repair session -> rc {repair.returncode}')
        if repair.returncode != 0:
            print(rlog[-2500:])
        check('restore-list' not in rlog and 'rewriting the header + presence bitmap' in rlog,
              'the repair never serves the pages again')
        check(read_at(lun0, (table['data_store_lba'] + 1) * B, bitmap_blocks * B) == bytes(packer_bm),
              'the packer bitmap is back, byte for byte (the pages were never re-written)')

        print('== verify (read-only session)')
        stage('verify')

        print('== esp-write-pad2 (M7): a delta ESP update over the installed one, then back')
        with open(out / 'esp-pad2.img', 'rb') as f:
            esp_bytes = bytearray(f.read(2 * MiB))
        esp_bytes[MiB + 11] ^= 0xff   # one byte inside the FAT area's second MiB: the delta
        esp3 = out / 'esp-pad3.img'
        esp3.write_bytes(bytes(esp_bytes).ljust(table['esp_blocks'] * B, b'\0'))
        rec3 = dict(fx['esp_record'], image='esp-pad3.img', sha256=common.sha(esp3), bytes=esp3.stat().st_size)
        common.write_json(out / 'esp-pad3.json', rec3)
        esp_env = dict(env, PIANO_ESP_PORT='18430', PIANO_BOOT_FD_RAM_WINDOW='1')
        r = subprocess.run([sys.executable, str(HERE / 'esp-write-pad2.py'), '--profile', str(fx['profile']),
                            '--out', str(out), '--gpt-record', str(out / 'gpt.json'), '--log', str(ws / 'esp-write.log'),
                            'install', '--new', str(esp3), '--new-sha', rec3['sha256'],
                            '--backup-dir', str(out / 'esp-backups')],
                           capture_output=True, text=True, env=esp_env, timeout=1200)
        (ws / 'esp-write-out.log').write_text(r.stdout + r.stderr)
        check(r.returncode == 0 and 'ESP_WRITE_OK' in r.stdout, f'esp-write-pad2 install -> rc {r.returncode}')
        if r.returncode != 0:
            print((r.stdout + r.stderr)[-2000:])
        check(sha_region(lun0, table['esp_first'] * B, table['esp_blocks'] * B) == rec3['sha256'],
              'the updated ESP is on the disk (delta read back)')
        bk = sorted((out / 'esp-backups').glob('esp-before-*.img'))[-1]
        bsha = (bk.with_suffix('.sha256')).read_text().split()[0]
        check(sha_region(lun0, table['esp_first'] * B, table['esp_blocks'] * B) != bsha, 'the backup names the old ESP')
        r = subprocess.run([sys.executable, str(HERE / 'esp-write-pad2.py'), '--profile', str(fx['profile']),
                            '--out', str(out), '--gpt-record', str(out / 'gpt.json'), '--log', str(ws / 'esp-rollback.log'),
                            'rollback', '--to', str(bk), '--to-sha', bsha, '--from-image', str(esp3)],
                           capture_output=True, text=True, env=esp_env, timeout=1200)
        check(r.returncode == 0 and 'ESP_ROLLBACK_OK' in r.stdout, f'esp-write-pad2 rollback -> rc {r.returncode}')
        check(sha_region(lun0, table['esp_first'] * B, table['esp_blocks'] * B) == fx['esp_record']['sha256'],
              'the installed ESP is back (rollback read back)')

        print('== refusal: a corrupted live GPT refuses stage gpt')
        saved_head = read_at(lun0, 2 * B, 64)
        corrupt = bytes([saved_head[0] ^ 0xff]) + saved_head[1:]
        write_at(lun0, 2 * B, corrupt)
        stage('gpt', expect=1)
        check('unknown' in (ws / 'stage-gpt.log').read_text(), 'the map refuses an unknown GPT state')
        write_at(lun0, 2 * B, saved_head)
        check(sha_region(lun0, 0, 6 * B) == gpt['gpt-head.bin']['sha256'], 'the live tables are restored')

        print('== the rollback ladder (the pair rule gates rollback-boot-a while the 13 GiB ESP is installed)')
        stage('rollback-boot-a', expect=1)
        check('rollback esp' in (ws / 'stage-rollback-boot-a.log').read_text() or
              'rollback-boot-a' in (ws / 'stage-rollback-boot-a.log').read_text(),
              'rollback-boot-a refuses while the ESP needs the newer FD (the pair rule)')
        stage('rollback-esp')
        check(sha_region(lun0, table['esp_first'] * B, table['esp_blocks'] * B) ==
              hashlib.sha256(bytes(table['esp_blocks'] * B)).hexdigest(), 'the ESP region is the blank backup again')
        check(not (out / 'installed.json').exists(), 'installed.json removed with the ESP rollback')
        stage('rollback-boot-a')
        check(read_at(lun4, tp.LUN4['boot_a'][1], common.BOOT_PARTITION_BYTES) == fx['boot_a_backup'],
              'boot_a is the stock backup again')
        stage('rollback-store')
        check(sha_region(lun0, table['data_store_lba'] * B, (1 + bitmap_blocks) * B) ==
              hashlib.sha256(bytes((1 + bitmap_blocks) * B)).hexdigest(), 'the store header + bitmap are blank again')
        stage('rollback-shared')
        check(sha_region(lun0, table['entries'][4]['first'] * B, head_mib * MiB) ==
              hashlib.sha256(bytes(head_mib * MiB)).hexdigest() and
              read_at(lun0, (table['entries'][4]['last'] - 1) * B, 2 * B) == bytes(2 * B),
              'the shared volume metadata ranges are blank again')
        stage('rollback-gpt')
        check(sha_region(lun0, 0, 6 * B) == hashlib.sha256(fx['head0']).hexdigest() and
              sha_region(lun0, (BLOCKS - 5) * B, 5 * B) == hashlib.sha256(fx['tail0'][B:]).hexdigest() and
              read_at(lun0, (BLOCKS - 6) * B, B) == fx['stock_ud_last'], 'the stock tables are back (rollback gpt)')
        stage('rollback')
    finally:
        ports.close()
        if failures:
            print(f'workspace kept for debugging: {tmp}')
        else:
            shutil.rmtree(tmp, ignore_errors=True)
    print(f'\n{"PASS" if not failures else "FAIL"}: {len(failures)} failure(s)')
    sys.exit(1 if failures else 0)


if __name__ == '__main__':
    main()
