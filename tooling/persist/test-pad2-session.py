#!/usr/bin/env python3
"""Host-only pad2 session test of tooling/persist/maint-session.py under a pad2 unit profile (LAYOUT.md R6/M3, M4): the
real maint-session.py on test-persist.py's fake tablet, with a 1 TB LUN 0 holding the unit's STOCK tables (the NAS
backup's gpt bins, copied to a temp dir — the NAS is never written), a detect-unit.py-shaped profile JSON, and the new
GPT built by build-gpt-pad2.py. Without the stock bins the session tests skip; the unit-profile and per-serial env tests
always run. No tablet, no fastboot, no adb, no backup disk.

1. map + backup on the stock table: gpt_state old (the profile's stock_gpt pins), the profile extents checked against
   the stock state (userdata whole, the new partitions absent), the ESP region backed up under its profile key;
2. linux-data-root --root-part macos_root_a: the pad2 root partition takes the root image (read back);
3. gpt: the pad2 tables validated against build-gpt-pad2's rebuild from the verified backups, written tail first, the
   mapped extents re-checked against the profile table (all six partitions, disjoint), userdata's last block untouched;
4. the Data store header (the stage-5 fresh store, as the store step of M6 will write it) at data-store-lba, then
   map/esp/check with a 2 GiB ESP of the right geometry (-H 37187584): bound_store finds the bound store on
   macos_store, the ESP is written and read back through the partition and LUN 0, installed.json published;
5. pad1-only steps refuse on the pad2 profile (store, rootfs-backup);
6. rollback gpt restores the stock tables;
7. unit_profile: the pad1 default (identical part keys/ESP numbers), profile loading and its refusals (no marker, a
   stale layout, a bad guid override), --serial resolution; common.piano_env per-serial merging; the maint-session
   --serial/--profile run picks the profile and the per-serial paths.

  test-pad2-session.py
"""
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
import unit_profile  # noqa: E402
sys.path.insert(0, str(common.DEVICE / 'tooling/kc/tests'))
from kc_fixture import kc_bytes, prelink_plist  # noqa: E402

spec = importlib.util.spec_from_file_location('tp', HERE / 'test-persist.py')
tp = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tp)
spec = importlib.util.spec_from_file_location('layout_pad2', HERE / 'layout_pad2.py')
layout = importlib.util.module_from_spec(spec)
spec.loader.exec_module(layout)
spec = importlib.util.spec_from_file_location('builder', HERE / 'build-gpt-pad2.py')
builder = importlib.util.module_from_spec(spec)
spec.loader.exec_module(builder)

B = common.LBA
MiB = 1 << 20
SERIAL = 'pad2test'
BLOCKS = 257933312                  # the 1 TB instance
failures = []


def check(ok, what):
    print(('  ok    ' if ok else '  FAIL  ') + what, flush=True)
    if not ok:
        failures.append(what)


def stock_dir():
    env = os.environ.get('PIANO_PAD2_STOCK_GPT')
    if env and (Path(env) / builder.STOCK_HEAD).exists():
        return Path(env)
    hits = sorted(Path(__import__('os').environ.get('PIANO_BACKUP_ROOT', '/nonexistent')).glob('pad2-*/backup-*/gpt'))
    return hits[-1] if hits and (hits[-1] / builder.STOCK_HEAD).exists() else None


HAVE_STOCK = stock_dir() is not None


# ---------------------------------------------------------------------------------------------------------------------------
# The fake tablet's map for the pad2 names (everything else comes from test-persist.py's fake tablet)

def pad2_map(root):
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
    for name in ('linux_rootfs', 'linux_data', 'macos_root', 'macos_data', 'esp',
                 'macos_root_a', 'macos_root_b', 'macos_store', 'linux_area', 'userdata'):
        lines.append(f'{name}={geom.get(name, "none")}')
    return '\n'.join(lines)


_ORIG_FAKE_NODES = tp.fake_nodes


def fake_nodes_pad2(root):
    nodes = _ORIG_FAKE_NODES(root)
    nodes['sda'] = (root / 'lun0.img', 0, BLOCKS * B)   # test-persist's fake LUN 0 is pad1-sized; this one is 1 TB
    return nodes


tp.fake_nodes = fake_nodes_pad2


def fake_shell(command):
    for part in [c.strip() for c in command.split(';')]:
        argv = part.split()
        if len(argv) >= 3 and argv[0] == 'sh' and argv[1] == '/run/pp/tablet.sh' and argv[2] == 'map':
            return pad2_map(Path(os.environ['FAKE_ROOT'])) + '\n'
    return tp.fake_shell(command)


def make_test_esp2(image, *, esp_first, esp_sectors, window=0x200000000, default='macos-diag'):
    """test-persist.py's synthetic ESP at the pad2 geometry: 4 KiB sectors, hidden sectors = the pad2 ESP first LBA."""
    def node(properties, children=()):
        header = struct.pack('<II', len(properties), len(children))
        return header + b''.join(struct.pack('<32sI', key, len(value)) + value + bytes(-len(value) % 4)
                                 for key, value in properties) + b''.join(children)

    chosen = node([(b'name', b'chosen\0'), (b'darwinboot-memory-size', struct.pack('<Q', window))])
    adt = node([(b'name', b'device-tree\0')], [chosen])
    menu = (f'[boot]\ndefault = "{default}"\n[[entry]]\nid = "{default}"\ntype = "xnu"\n'
            'path = "Payloads/kernel.macho"\nargs = "piano-reset-after=240"\n')
    with tempfile.TemporaryDirectory() as temp:
        efi = Path(temp) / 'EFI'
        payload = efi / 'UniXNU/Payloads'
        payload.mkdir(parents=True)
        (payload.parent / 'unixnu.toml').write_text(menu)
        (payload / 'kernel.macho').write_bytes(kc_bytes(prelink_plist(fmt=plistlib.FMT_XML)))
        (payload / 'kernel.macho.adt').write_bytes(adt)
        for path in (efi, *efi.rglob('*')):
            os.utime(path, (1262304000, 1262304000))
        env = dict(os.environ, MTOOLS_SKIP_CHECK='1', TZ='UTC', SOURCE_DATE_EPOCH='1262304000')
        subprocess.run(['mformat', '-C', '-F', '-S', '5', '-M', '4096', '-T', str(esp_sectors), '-h', '1', '-s', '1', '-c', '1',
                        '-H', str(esp_first), '-v', 'PIANOESP', '-N', '50494e4f', '-i', str(image), '::'], env=env, check=True)
        subprocess.run(['mcopy', '-i', str(image), '-s', '-Q', '-m', str(efi), '::/'], env=env, check=True)


# ---------------------------------------------------------------------------------------------------------------------------
# Fixtures

def write_at(path, start, data):
    tp.write_at(path, start, data)


def read_at(path, start, length):
    with open(path, 'rb') as f:
        f.seek(start)
        return f.read(length)


def sha_region(path, start, length):
    return tp.sha_region(path, start, length)


def build_fixtures(tmp, stock):
    """The profile JSON, OUT's gpt.json + bins, the ESP and boot images, the fake tablet with the stock tables."""
    blocks = BLOCKS
    head0 = (stock / builder.STOCK_HEAD).read_bytes()
    tail0 = (stock / builder.STOCK_TAIL).read_bytes()
    h1, entries_blob, disk_blocks, first_usable, last_usable = builder.parse_tables(head0, tail0)
    assert disk_blocks == blocks
    # the phase-a rehearsal keeps its A/B table explicitly (the builder's default is the installable policy since
    # 2026-12-07): a size-rule table is still verified here on the fake tablet, never built by default
    head, tail, old, new, new_parts, table, ecrc, lines = builder.build_tables(head0, tail0, h1, entries_blob, disk_blocks,
                                                                               first_usable, last_usable, {}, layout.table(blocks))
    esp_guid = next(p['guid'] for p in new_parts if p['name'] == 'esp')
    out = tmp / 'out'
    out.mkdir(parents=True)
    (out / 'gpt-head.bin').write_bytes(head)
    (out / 'gpt-tail.bin').write_bytes(tail[B:])          # the update tail file: userdata's last block excluded
    common.write_json(out / 'gpt.json', {'gpt-head.bin': {'sha256': hashlib.sha256(head).hexdigest()},
                                         'gpt-tail.bin': {'sha256': hashlib.sha256(tail[B:]).hexdigest()},
                                         'esp_guid': esp_guid, 'guid_overrides': {}})
    profiles = tmp / 'profiles'
    profiles.mkdir()
    profile = {'layout_kind': unit_profile.MARKER, 'serial': SERIAL, 'capacity': table['capacity'],
               'lun0_blocks': blocks, 'set_selector': 'os4.0.5',
               'layout': json.loads(json.dumps(table)),
               'stock_gpt': {'head_sha256': hashlib.sha256(head0).hexdigest(),
                             'tail_sha256': hashlib.sha256(tail0[B:]).hexdigest()},   # the last 5 LBAs, the backed-up region
               'guid_overrides': {}}
    common.write_json(profiles / f'{SERIAL}.json', profile)
    # the fake tablet: sparse LUN 0 with the STOCK tables, LUN 4 with the boot triplet
    root = tmp / 'tablet'
    root.mkdir()
    lun0 = root / 'lun0.img'
    with open(lun0, 'wb') as f:
        f.truncate(blocks * B)
    write_at(lun0, 0, head0)
    write_at(lun0, (blocks - 6) * B, tail0)
    lun4 = root / 'lun4.img'
    with open(lun4, 'wb') as f:
        f.truncate(1 << 30)
    pins = {}
    vb = out / 'vb.img'
    with open(vb, 'wb') as f:
        f.write(b'ANDROID! synthetic vendor_boot')
        f.truncate(common.BOOT_PARTITION_BYTES)
    ib = out / 'ib.img'
    with open(ib, 'wb') as f:
        f.write(b'ANDROID! synthetic init_boot')
        f.truncate(8 << 20)   # maint-session's INIT_BOOT_PARTITION_BYTES
    write_at(lun4, tp.LUN4['vendor_boot_a'][1], vb.read_bytes())
    write_at(lun4, tp.LUN4['init_boot_a'][1], ib.read_bytes())
    boot_a_img = os.urandom(1024).ljust(common.BOOT_PARTITION_BYTES, b'\0')
    write_at(lun4, tp.LUN4['boot_a'][1], boot_a_img)
    pins['ANDROID_VENDOR_BOOT_SHA256'] = common.sha(vb)
    pins['ANDROID_INIT_BOOT_SHA256'] = common.sha(ib)
    pins['ANDROID_BOOT_A_SHA256'] = hashlib.sha256(boot_a_img).hexdigest()   # pad2 ships stock Android in boot_a
    # the ESP (2 GiB, -H the pad2 ESP first LBA) and its record with the macos_store store
    identity = hashlib.sha256(b'pad2 test seed').digest()
    pages = table['seed_gib'] * 262144
    window = table['window_blocks']
    make_test_esp2(out / 'esp-pad2.img', esp_first=table['esp_first'], esp_sectors=table['esp_blocks'])
    rec = {'image': 'esp-pad2.img', 'sha256': common.sha(out / 'esp-pad2.img'), 'default': 'macos-diag', 'profile': 'test',
           'cmdlines': {'macos-diag': 'piano-reset-after=240'},
           'seed': {'identity_sha256': identity.hex(), 'pages': pages, 'store_blocks': window},
           'store': {'partition': 'macos_store', 'first_lba': table['data_store_lba'], 'blocks': window}}
    common.write_json(out / 'esp-pad2.json', rec)
    boot = out / 'boot-pad2-signed.img'
    boot.write_bytes(b'ANDROID!' + os.urandom(common.BOOT_PARTITION_BYTES - 8))
    common.write_json(out / 'boot.json', {'signed': {boot.name: {'sha256': common.sha(boot)}}})
    return root, out, profiles, pins, table, head0, tail0, identity


def fake_session(tmp, root, out, pins, serial=None):
    nas = tmp / 'nas'
    nas.mkdir(exist_ok=True)
    env = dict(os.environ, FAKE_ROOT=str(root), PIANO_PERSIST_OUT=str(out), PIANO_MAINT_HOST='127.0.0.1',
               PIANO_BACKUP_DIR=str(nas), PIANO_MAINT_SHELL=str(tmp / 'fake-shell.py'),
               PIANO_LOCALNET_PREFLIGHT='off', PIANO_JOB_POLL='0.2', PIANO_TEST_NO_REAL_DEVICE='1',
               PYTHONDONTWRITEBYTECODE='1')
    if serial:
        env['PIANO_SERIAL'] = serial
    else:
        env.pop('PIANO_SERIAL', None)
    (tmp / 'fake-shell.py').write_text(f'import sys; sys.path.insert(0, {str(HERE)!r}); import importlib.util\n'
                                       f'spec = importlib.util.spec_from_file_location("tps2", {str(Path(__file__).resolve())!r})\n'
                                       'm = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)\n'
                                       'sys.stdout.write(m.fake_shell(sys.argv[1]))\n')
    maint = HERE / 'maint-session.py'
    wrapper = tmp / 'maint-wrap.py'
    wrapper.write_text(f'import runpy, sys\nsys.path.insert(0, {str(HERE)!r})\nimport common\n'
                       f'for name, digest in {pins!r}.items():\n    setattr(common, name, digest)\n'
                       f'sys.argv[0] = {str(maint)!r}\nrunpy.run_path({str(maint)!r}, run_name="__main__")\n')
    return env, [sys.executable, str(wrapper), '--session', str(tmp / 'session'),
                 '--http-port', '18100', '--nc-port', '19100']


def store_header_bytes(table, identity):
    return common.store_header_block(table['seed_gib'] * 262144, identity.hex(), 1, flags=common.BOUND,
                                     bound_lba=table['data_store_lba'])


# ---------------------------------------------------------------------------------------------------------------------------

def test_session(tmp, stock):
    print('== maint-session.py under the pad2 profile (a fake tablet with the stock 1 TB tables)')
    root, out, profiles, pins, table, head0, tail0, identity = build_fixtures(tmp, stock)
    env, base = fake_session(tmp, root, out, pins)
    profile = ['--profile', str(profiles / f'{SERIAL}.json'), '--serial', SERIAL]
    esp_args = ['--esp', 'esp-pad2.img', '--esp-final', 'esp-pad2.img']
    lun0 = root / 'lun0.img'

    def run(*steps, expect=0, extra=()):
        r = subprocess.run(base + list(steps) + list(extra), capture_output=True, text=True, env=env, timeout=3600)
        log = r.stdout + r.stderr
        (tmp / 'session-out.txt').open('a').write(log)
        if r.returncode != expect:
            print(log[-3000:])
        check(r.returncode == expect, f'maint-session.py {" ".join(steps)} -> {r.returncode}')
        return log

    print('   1. map + backup on the stock table')
    log = run('map', 'backup', *profile)
    state = json.loads((tmp / 'session/state.json').read_text())
    check(state.get('gpt_state') == 'old', 'map: the stock tables are the old state (the profile stock_gpt pins)')
    check(state.get('nodes', {}).get('userdata') == 'sda34' and state.get('nodes', {}).get('macos_root_a') is None,
          'map: the pad2 partition nodes are kept under their names (stock state: userdata only)')
    names = sorted(state.get('backups', {}))
    check(names == sorted(['lun0-gpt-primary', 'lun0-gpt-backup', 'boot_a', 'boot_b', 'vendor_boot_a', 'init_boot_a',
                           'esp-region']), f'backups {names}')
    check(state['backups']['lun0-gpt-backup']['sha256'] == hashlib.sha256(tail0[B:]).hexdigest(),
          'the GPT backup is the last 5 LBAs of the stock tables')
    check(state['backups']['esp-region']['bytes'] == table['esp_blocks'] * B, 'the ESP region backup is 2 GiB')
    check('layout pad2' in log and SERIAL in log, 'the session log names the profile and the serial')
    check('holds stock Android' not in log, 'map: stock-Android boot_a does not stop the pad2 profile (pad2 ships Android)')

    print('   2. gpt: the size rule\'s tables, validated and written')
    log = run('gpt', *profile)
    gpt = json.loads((out / 'gpt.json').read_text())
    check(sha_region(lun0, 0, 6 * B) == gpt['gpt-head.bin']['sha256'], 'the new primary is on the fake disk')
    check(sha_region(lun0, (BLOCKS - 5) * B, 5 * B) == gpt['gpt-tail.bin']['sha256'], 'the new backup copy is on the fake disk')
    check(sha_region(lun0, (BLOCKS - 6) * B, B) == hashlib.sha256(tail0[:B]).hexdigest(),
          "userdata's last block is untouched")
    state = json.loads((tmp / 'session/state.json').read_text())
    check(state.get('gpt_state') == 'new' and 'disjoint GPT extents' in log, 'the profile table checks pass on the new state')

    print('   3. linux-data-root --root-part macos_root_a')
    img = tmp / 'root.img'
    payload = bytearray(b'SHNGROOT' + struct.pack('<IIQ', 1, 2, 8 * B))
    payload += bytes(8 * B - len(payload))
    img.write_bytes(bytes(payload))
    run('linux-data-root', '--root-part', 'macos_root_a', '--root-image', str(img), '--root-sha256', common.sha(img), *profile)
    state = json.loads((tmp / 'session/state.json').read_text())
    check((state.get('root_written') or {}).get('partition') == 'macos_root_a', 'the root image is recorded on macos_root_a')
    first_a = next(e['first'] for e in table['entries'] if e['name'] == 'macos_root_a')
    check(sha_region(lun0, first_a * B, 8 * B) == common.sha(img), 'macos_root_a holds the image (read back)')

    print('   4. the fresh store header at data-store-lba, then map/esp/check with the 2 GiB ESP')
    write_at(lun0, table['data_store_lba'] * B, store_header_bytes(table, identity))
    log = run('map', 'esp', 'check', *profile, *esp_args)
    check('IS the one this ESP resumes' in log, 'bound_store: the store at data-store-lba on macos_store is the ESP\'s')
    check('holds stock Android' not in log, 'check: stock-Android boot_a does not stop the pad2 profile either')
    state = json.loads((tmp / 'session/state.json').read_text())
    check(bool((state.get('companion_pair') or {}).get('vendor_boot_a')),
          'the unit\'s slot-A pair was recorded as the baseline (no pad1 pin demanded) and the later map matched it')
    check(sha_region(lun0, table['esp_first'] * B, table['esp_blocks'] * B) == common.sha(out / 'esp-pad2.img'),
          'the ESP region holds the image')
    ledger = json.loads((out / 'installed.json').read_text())
    check(ledger.get('image') == 'esp-pad2.img', 'installed.json published for the verified write')

    print('   4b. store-fresh: the presence bitmap carries the runs\' bits (the firstboot present-0 fix)')
    pages_count = table['seed_gib'] * 262144
    bitmap_blocks = common.bitmap_blocks(pages_count)
    page_first = table['data_store_lba'] + 1 + bitmap_blocks
    runs = [(page_first + 5, 3), (page_first + 40, 1)]
    pages_img = tmp / 'store-pages.img'
    pages_img.write_bytes(b''.join(bytes([0x40 + k]) * (c * B) for k, (_, c) in enumerate(runs)))
    runs_txt = tmp / 'store-runs.txt'
    runs_txt.write_text(''.join(f'{d} {d} {c}\n' for d, c in runs))
    header_bin = tmp / 'store-header.bin'
    header_bin.write_bytes(store_header_bytes(table, identity))
    write_at(lun0, table['data_store_lba'] * B, bytes(B))     # blank the section-4 header: store-fresh needs a blank window
    fresh = ['--store-header', str(header_bin), '--store-runs', str(runs_txt), '--store-pages', str(pages_img)]
    log = run('store-fresh', *profile, *esp_args, *fresh)
    want_bits = 0
    for dst, count in runs:
        want_bits |= ((1 << count) - 1) << (dst - page_first)
    got_bits = int.from_bytes(read_at(lun0, (table['data_store_lba'] + 1) * B, bitmap_blocks * B), 'little')
    check(got_bits == want_bits and want_bits.bit_count() == 4,
          f'the written bitmap has exactly the runs\' 4 bits (LSB-first, got {got_bits.bit_count()})')
    check(read_at(lun0, table['data_store_lba'] * B, B) == header_bin.read_bytes(), 'the header block is the given one')
    state = json.loads((tmp / 'session/state.json').read_text())
    check((state.get('store_fresh') or {}).get('present_pages') == 4 and not (state.get('store_fresh') or {}).get('bitmap_only'),
          'store_fresh recorded present_pages 4')
    log = run('store-fresh', *profile, *esp_args, *fresh)
    check('nothing written' in log, 'a second store-fresh over its own store writes nothing')
    write_at(lun0, (table['data_store_lba'] + 1) * B, bytes(bitmap_blocks * B))   # 0c0d0093's incident: a zero bitmap
    log = run('store-fresh', *profile, *esp_args, *fresh, '--store-bitmap-only')
    got_bits = int.from_bytes(read_at(lun0, (table['data_store_lba'] + 1) * B, bitmap_blocks * B), 'little')
    check(got_bits == want_bits, '--store-bitmap-only rewrites the header + bitmap (the runs\' bits) without the pages')
    check('restore-list' not in log and 'rewriting the header + presence bitmap' in log,
          'the exact broken present-0 state with matching pages succeeds; the pages are never served again')
    state = json.loads((tmp / 'session/state.json').read_text())
    check((state.get('store_fresh') or {}).get('bitmap_only') and (state.get('store_fresh') or {}).get('present_pages') == 4,
          'store_fresh recorded the bitmap-only repair lane')
    run('rollback', 'store-fresh', *profile)
    check(read_at(lun0, table['data_store_lba'] * B, (1 + bitmap_blocks) * B) == bytes((1 + bitmap_blocks) * B),
          'rollback store-fresh blanks the header + bitmap again')
    runs0 = tmp / 'store-runs-zero.txt'
    runs0.write_text(f'{page_first} {page_first} 0\n')
    (tmp / 'store-pages-zero.img').write_bytes(b'')
    log = run('store-fresh', *profile, *esp_args, '--store-header', str(header_bin), '--store-runs', str(runs0),
              '--store-pages', str(tmp / 'store-pages-zero.img'), expect=3)
    check('composed presence bitmap sets 0 bits' in log, 'store-fresh refuses runs with a 0-bit composed bitmap')
    log = run('store-fresh', *profile, *esp_args, '--store-header', str(header_bin), '--store-bitmap-only', expect=3)
    check('--store-bitmap-only needs --store-runs' in log, '--store-bitmap-only without runs is refused')

    print('   4c. store-fresh --store-head: the packer\'s bitmap verbatim (the real pool\'s f9a328ec lane)')
    packer_bm = bytearray(bitmap_blocks * B)
    for p in (5, 6, 7):                       # present pages: run 1 only — run 2's page 40 the packer "left absent"
        packer_bm[p >> 3] |= 1 << (p & 7)
    packer_head = tmp / 'store-head.img'
    packer_head.write_bytes(header_bin.read_bytes() + bytes(packer_bm))
    # --store-bitmap-only refuses a blank window: it repairs the metadata of an already bound store only
    log = run('store-fresh', *profile, *esp_args, *fresh, '--store-head', str(packer_head), '--store-bitmap-only', expect=3)
    check('holds no store header' in log, '--store-bitmap-only refuses a blank window (a fresh store writes pages first)')
    log = run('store-fresh', *profile, *esp_args, *fresh, '--store-head', str(packer_head))
    got = read_at(lun0, (table['data_store_lba'] + 1) * B, bitmap_blocks * B)
    check(got == bytes(packer_bm), "--store-head: the packer's bitmap is served byte for byte (page 40 stays absent)")
    check("the packer head's bytes" in log, 'the info line names the packer head as the bitmap source')
    state = json.loads((tmp / 'session/state.json').read_text())
    check((state.get('store_fresh') or {}).get('present_pages') == 3 and
          (state.get('store_fresh') or {}).get('bitmap') == "the packer head's bytes", 'the packer-head lane is recorded')
    # --store-bitmap-only refuses a store in use: its bitmap already marks pages present (live mutations)
    log = run('store-fresh', *profile, *esp_args, *fresh, '--store-head', str(packer_head), '--store-bitmap-only', expect=3)
    check('not the broken all-absent one' in log and 'already marks pages present' in log,
          '--store-bitmap-only refuses a used store (its bitmap already marks pages present)')
    # --store-bitmap-only re-proves the on-disk runs against the pages file: a mutated page is refused first
    write_at(lun0, (page_first + 6) * B, b'\xff' * B)                             # mutate run 1's middle page on flash
    write_at(lun0, (table['data_store_lba'] + 1) * B, bytes(bitmap_blocks * B))   # the broken all-absent bitmap
    log = run('store-fresh', *profile, *esp_args, *fresh, '--store-head', str(packer_head), '--store-bitmap-only', expect=3)
    check('read back through the runs' in log and 'store-pages' in log,
          '--store-bitmap-only refuses when the on-disk pages no longer match --store-pages')
    write_at(lun0, (page_first + 6) * B, bytes([0x40]) * B)                       # the pages file's byte again
    log = run('store-fresh', *profile, *esp_args, *fresh, '--store-head', str(packer_head), '--store-bitmap-only')
    got = read_at(lun0, (table['data_store_lba'] + 1) * B, bitmap_blocks * B)
    check(got == bytes(packer_bm), '--store-bitmap-only rewrote the packer bitmap over the exact broken present-0 state')
    check('restore-list' not in log and 'rewriting the header + presence bitmap' in log, 'the pages are never served again')
    state = json.loads((tmp / 'session/state.json').read_text())
    check((state.get('store_fresh') or {}).get('bitmap_only') and
          (state.get('store_fresh') or {}).get('present_pages') == 3, 'the bitmap-only repair lane is recorded')
    stray = bytearray(packer_bm)
    stray[9 >> 3] |= 1 << (9 & 7)             # page 9: inside no run
    stray_head = tmp / 'store-head-stray.img'
    stray_head.write_bytes(header_bin.read_bytes() + bytes(stray))
    write_at(lun0, (table['data_store_lba'] + 1) * B, bytes(bitmap_blocks * B))   # break the bitmap again
    log = run('store-fresh', *profile, *esp_args, *fresh, '--store-head', str(stray_head), '--store-bitmap-only', expect=3)
    check('the runs never wrote it' in log, 'a packer head with a bit outside the runs is refused')
    run('rollback', 'store-fresh', *profile)
    log = run('store-fresh', *profile, *esp_args, '--store-header', str(header_bin), '--store-head', str(packer_head),
              expect=3)
    check('--store-head goes with --store-runs' in log, '--store-head without runs is refused (over a blank window)')

    print('   5. the pad1-only steps refuse on the pad2 profile')
    log = run('store', *profile, expect=3)
    check('pinned to the legacy (pad1) layout' in log, 'store refuses')
    log = run('rootfs-backup', *profile, expect=3)
    check('pinned to the legacy (pad1) layout' in log, 'rootfs-backup refuses')

    print('   6. rollback gpt restores the stock tables')
    run('rollback', 'gpt', *profile)
    check(sha_region(lun0, 0, 6 * B) == hashlib.sha256(head0).hexdigest() and
          sha_region(lun0, (BLOCKS - 5) * B, 5 * B) == hashlib.sha256(tail0[B:]).hexdigest(),
          'the stock tables are back')


def test_unit_profile():
    print('== unit_profile: the pad1 default, profile loading and refusals, per-serial resolution')
    pad1 = unit_profile.pad1_layout()
    check(pad1.kind == 'pad1' and pad1.legacy and pad1.part_keys == {
        'linux_rootfs': 'rootfs', 'linux_data': 'linux_data', 'macos_root': 'macos_root', 'macos_data': 'macos_data',
        'esp': 'esp'} and pad1.root_parts == ('linux_data', 'linux_rootfs') and pad1.esp_number == 37 and
        pad1.esp_first == common.ESP_FIRST and pad1.esp_blocks == common.ESP_BLOCKS and
        pad1.esp_backup_key == 'linux_rootfs-tail-esp' and pad1.gpt_old_pins == (common.GPT_PRIMARY_SHA256, common.GPT_BACKUP_SHA256),
        'the pad1 layout is today\'s fixed one')
    layout2, source = unit_profile.resolve(None, None)
    check(layout2.kind == 'pad1' and 'no --profile' in source, 'no profile and no serial: pad1')
    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        table = layout.table(BLOCKS)
        good = {'layout_kind': unit_profile.MARKER, 'serial': 'x', 'layout': json.loads(json.dumps(table)),
                'stock_gpt': {'head_sha256': 'ab' * 32, 'tail_sha256': 'cd' * 32}, 'guid_overrides': {}}
        good_path = tmp / 'good.json'
        good_path.write_text(json.dumps(good))
        lay, source = unit_profile.resolve(good_path, None)
        check(lay.kind == 'pad2' and lay.esp_number == 35 and lay.esp_first == table['esp_first'] and
              lay.esp_blocks == table['esp_blocks'] and lay.data_store_lba == table['data_store_lba'] and
              lay.part_keys.get('macos_store') == 'macos_store' and lay.root_parts == ('macos_root_a', 'macos_root_b') and
              lay.esp_backup_key == 'esp-region' and
              lay.nodes['esp'] == f"sda{next(e['number'] for e in table['entries'] if e['name'] == 'esp')}",
              'a good profile loads to the pad2 layout')
        for name, mutation in (
                ('no marker', {**good, 'layout_kind': 'other'}),
                ('stale layout', {**good, 'layout': {**json.loads(json.dumps(table)), 'data_store_lba': table['data_store_lba'] + 1}}),
                ('no layout', {k: v for k, v in good.items() if k != 'layout'}),
                ('bad pins', {**good, 'stock_gpt': {'head_sha256': 'zz', 'tail_sha256': 'cd' * 32}}),
                ('bad overrides', {**good, 'guid_overrides': {'esp': 'not-a-guid'}}),
                ('bad json', None)):
            path = tmp / f'{name.replace(" ", "-")}.json'
            if mutation is None:
                path.write_text('{oops')
            else:
                path.write_text(json.dumps(mutation))
            try:
                unit_profile.profile_of(path)
                check(False, f'{name}: refused')
            except ValueError:
                check(True, f'{name}: refused')
        # --serial resolution (2026-12-07 storage-SKU design D4): a serial without a usable profile is REFUSED naming the
        # profile path — an unknown unit never silently becomes pad1; the fixed pad1 layout needs the explicit legacy switch
        saved = unit_profile.PROFILES_DIR
        try:
            unit_profile.PROFILES_DIR = tmp / 'out/profiles'
            for serial in ('nosuch', 'x'):
                try:
                    unit_profile.resolve(None, serial)
                    check(False, f'--serial {serial} without a profile is refused')
                except ValueError as exc:
                    check(str(unit_profile.PROFILES_DIR / f'{serial}.json') in str(exc),
                          f'--serial {serial} without a profile is refused, naming the profile path')
            legacy, source = unit_profile.resolve(None, 'nosuch', True)
            check(legacy.kind == 'pad1' and '--legacy-pad1' in source,
                  'only the explicit legacy switch takes the fixed pad1 layout for an unknown serial')
            unit_profile.PROFILES_DIR.mkdir(parents=True)
            (unit_profile.PROFILES_DIR / 'x.json').write_text('{oops')
            broken, source = unit_profile.resolve(None, 'x', True)
            check(broken.kind == 'pad1' and 'fixed pad1 layout' in source,
                  'with the legacy switch a broken profile falls back to pad1 with the reason')
            try:
                unit_profile.resolve(None, 'x')
                check(False, 'a broken profile is refused without the switch')
            except ValueError:
                check(True, 'a broken profile is refused without the switch')
            (unit_profile.PROFILES_DIR / 'x.json').write_text(json.dumps(good))
            found, source = unit_profile.resolve(None, 'x')
            check(found.kind == 'pad2', '--serial picks the serial\'s size-rule profile')
        finally:
            unit_profile.PROFILES_DIR = saved


def test_piano_env_serial():
    print('== common.piano_env: the per-serial env file (~/.config/piano/<serial>/env)')
    old_home = os.environ.get('HOME')
    old_bkp = os.environ.pop('PIANO_BACKUP_DIR', None)
    old_host = os.environ.pop('PIANO_MAINT_HOST', None)
    try:
        with tempfile.TemporaryDirectory() as td:
            home = Path(td)
            shared = home / '.config/piano/env'
            shared.parent.mkdir(parents=True)
            shared.write_text('PIANO_BACKUP_DIR=/tmp/shared-backups\nPIANO_MAINT_HOST=192.0.2.1\n')
            unit = home / f'.config/piano/{SERIAL}/env'
            unit.parent.mkdir(parents=True)
            unit.write_text('PIANO_BACKUP_DIR=/tmp/unit-backups\n')
            os.environ['HOME'] = td
            base = common.piano_env()
            check(base.get('PIANO_BACKUP_DIR') == '/tmp/shared-backups' and base.get('PIANO_MAINT_HOST') == '192.0.2.1',
                  'without a serial: the shared env only (today\'s behaviour)')
            got = common.piano_env(SERIAL)
            check(got.get('PIANO_BACKUP_DIR') == '/tmp/unit-backups' and got.get('PIANO_MAINT_HOST') == '192.0.2.1',
                  'with a serial: the unit\'s file wins over the shared one, the rest is inherited')
            os.environ['PIANO_BACKUP_DIR'] = '/tmp/env-wins'
            check(common.piano_env(SERIAL).get('PIANO_BACKUP_DIR') == '/tmp/env-wins', 'the environment wins over both files')
            os.environ.pop('PIANO_BACKUP_DIR', None)
    finally:
        if old_home is not None:
            os.environ['HOME'] = old_home
        if old_bkp is not None:
            os.environ['PIANO_BACKUP_DIR'] = old_bkp
        if old_host is not None:
            os.environ['PIANO_MAINT_HOST'] = old_host


def test_serial_run(tmp, stock):
    print('== maint-session --serial/--profile: the layout source, the per-serial state directory')
    ws = tmp / 'serial'
    ws.mkdir(parents=True)
    root, out, profiles, pins, table, head0, tail0, identity = build_fixtures(ws, stock)
    env, base = fake_session(ws, root, out, pins, serial=SERIAL)
    env.pop('PIANO_PERSIST_OUT', None)                    # the per-serial state path applies
    r = subprocess.run(base + ['--dry-run', 'map', '--profile', str(profiles / f'{SERIAL}.json'), '--serial', SERIAL],
                       capture_output=True, text=True, env=env, timeout=600)
    log = r.stdout + r.stderr
    check(r.returncode == 0, f'the --serial dry run -> {r.returncode}')
    if r.returncode != 0:
        print(log[-2000:])
    check('layout pad2' in log and f'serial {SERIAL}' in log, 'the dry run names the pad2 layout and the serial')
    check(f'out/persistent/{SERIAL}' in log, 'the per-serial state directory is used (PIANO_PERSIST_OUT unset)')


def test_packer_bitmap_match():
    """The real packer cross-check (packed-256g, the pad2 pool): the runs cover MORE pages than the packer's bitmap marks
    (it joined gaps <= 32 pages into the runs: stream_pages > present_pages), so only --store-head (its bitmap verbatim)
    reproduces store-head.img f9a328ec... byte-for-byte; the runs-derived form would serve the joined gaps present. Also
    cross-validates the run parsing: every packer bit sits inside the runs' coverage. Skips without the pack set."""
    packed = Path(os.environ.get('PIANO_SCRATCH_ROOT') or HERE.parents[1] / 'out/scratch') / 'pad2-pool/packed-256g'
    if not (packed / 'store-head.img').is_file():
        print('== packer bitmap match skips: no packed-256g set on this host')
        return
    print("== store_bitmap: the packer head reproduces store-head.img byte-for-byte; the runs alone can't")
    spec = importlib.util.spec_from_file_location('ms', HERE / 'maint-session.py')
    ms = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(ms)
    head = (packed / 'store-header.bin').read_bytes()
    receipt = json.loads((packed / 'receipt.json').read_text())
    runs = [tuple(int(x) for x in line.split()[1:]) for line in (packed / 'store-runs.txt').read_text().splitlines()]
    want = (packed / 'store-head.img').read_bytes()
    page_first = receipt['store_lba'] + 1 + receipt['bitmap_blocks']
    bitmap, present = ms.store_bitmap(runs, page_first, receipt['bitmap_blocks'], want, head)
    built = head + bitmap
    check(present == receipt['present_pages'] == 5004989 and len(built) == len(want) and built == want and
          hashlib.sha256(built).hexdigest() == 'f9a328ecba8aa0999aa38ad7ae139313c648c6152757866332846c24642ba04e',
          f'--store-head: header + bitmap == packed store-head.img byte for byte ({present} bits = the receipt\'s)')
    derived, derived_bits = ms.store_bitmap(runs, page_first, receipt['bitmap_blocks'])
    gaps = derived_bits - present
    check(derived_bits == receipt['stream_pages'] == sum(c for _, c in runs) and gaps == 53194 and derived != want[B:],
          f'the runs alone would mark {gaps} joined-gap pages present (stream_pages {derived_bits} vs present {present})')
    covered = int.from_bytes(derived, 'little')
    value = int.from_bytes(want[B:], 'little')
    check(value & ~covered == 0, 'every one of the packer head\'s bits sits inside the runs\' page area')
    at_page = covered.bit_length()          # just past the runs' last page: never written, inside the bitmap
    stray = bytearray(want)
    stray[4096 + (at_page >> 3)] |= 1 << (at_page & 7)
    try:
        ms.store_bitmap(runs, page_first, receipt['bitmap_blocks'], bytes(stray), head)
        check(False, 'a stray packer-head bit is refused')
    except ValueError as e:
        check('the runs never wrote it' in str(e), 'a stray packer-head bit is refused')


def main():
    tmp = Path(tempfile.mkdtemp(prefix='piano-pad2-session-test-'))
    try:
        test_packer_bitmap_match()
        test_unit_profile()
        test_piano_env_serial()
        stock = stock_dir()
        if not HAVE_STOCK:
            print('== the session tests skip: no stock GPT bins (env PIANO_PAD2_STOCK_GPT or the pad2 NAS backup)')
        else:
            cache = tmp / 'stock'
            cache.mkdir()
            for name in (builder.STOCK_HEAD, builder.STOCK_TAIL):
                (cache / name).write_bytes((stock / name).read_bytes())      # copied: the NAS is never written
            test_session(tmp, cache)
            test_serial_run(tmp, cache)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    print(f'\n{"PASS" if not failures else "FAIL"}: {len(failures)} failure(s)')
    sys.exit(1 if failures else 0)


if __name__ == '__main__':
    main()
