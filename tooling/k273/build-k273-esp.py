#!/usr/bin/env python3
"""The installed ESP with macOS 27.3 only (docs/persistent-boot.md section 13, docs/k273-line.md section 7).

  build-k273-esp.py [--base ESP.json] [--entry macos-27.3] [--name esp-k273-only] [--out out/persistent]
                    [--expect-seed HEX] [--expect-store-lba N] [--expect-store-part NAME] [--diag-reset-after SECS]
                    [--firmware-dir DIR]

The base is an ESP build record (default: the installed one, OUT/installed.json's image; normally esp-dual33d-k273d.json of
tooling/k273/build-dual-esp.py) and its image beside it. Its 27.3 entry (--entry) is carried over byte for byte: the entry's four
payload files (its path, path.adt, path.trustcache and its initrd, the 27.3 collection, ADT, trust cache and store seed), the entry's
table (id, title, type, path, initrd, args: the line) and the firmware files its collection pins. Nothing of the 27.0.1 line: no
other payload file, no other OS entry. The new menu:
  macos-27.3        the base's entry, the default (the base's timeout)
  macos-27.3-diag   only when the line + piano-reset-after/-to fits the loader-line budget
  fastboot          the same payload, reset into ABL fastboot after 1 s: no UFS root, no Data store (data-persist=0), no piano-* driver
                    and no pstore console (the last run's log stays)
  reset, shutdown, tools
The base files are read twice, by the independent FAT reader (common.fat32_read) and by mtools, and must agree with each other and
with the base's record. The Data store facts are read from the inputs, never fixed here: the partition and the window's first LBA
from the line (native-ufs-root-part, data-store-lba), its size from the seed; common.check_store_size checks the window is the one
NativeUfs puts there for that seed. --expect-* only assert them. The image is read back by the FAT reader and by mtools; every 27.3
payload file and the line must be the base's, byte for byte, and no entry may use linux_rootfs (an entry that mounts a UFS root or
opens a store without native-ufs-root-part names linux_rootfs by default). The record (OUT/NAME.json) is a build-esp.py-style
record whose seed and store are the 27.3 store's: maint-session.py checks the store on that partition at that LBA (bound to it,
of that seed) before it writes the ESP, and rootfs-clear accepts only an ESP of such a record on the tablet.

A firmware file the collection pins and the base lacks is refused, unless --firmware-dir DIR (out/firmware's layout: DIR/<pin path>,
e.g. out/firmware/PianoAudio/spk-prot.bin) holds it: then it is added from there, its size and SHA-256 checked against the pin. A
private pin's file (this unit's own data) is checked against the pin's hash all the same, which is never printed or recorded: the
record marks it 'private' as it marks a private base file. Only missing files are added; a base file that is not the pin's stays a
refusal, and without --firmware-dir nothing changes.

A base entry whose line is already split (piano-boot-args=SET, k27 0066: its piano-* arguments live in the base ADT's
/chosen/piano-boot-args-SET) is reassembled before anything else: the whole arguments are the base's line without the selector plus
the tail from the base image's ADT. The builder requires that tail and checks it against boot_args_split when the record has one.
The reassembled line takes the edits and is split again, including when given a fresh --adt. Each argument name is
given at most once over --arg/--seed/--root-part (twice is refused, not silently duplicated).
--arg piano-long-boot-args=1 opts into the layout in docs/boot-args-length.md.

--root-part macos_root selects the Phase A macos_root/macos_data pair. For an existing unified pool, pass
--arg native-ufs-pool-only=1 --drop-arg native-ufs-root-part and explicitly bind the Data store.
--ubuntu-from adds the Ubuntu EFI-stub payload, or the build carries forward a verified Ubuntu entry.
"""
import argparse
import gzip
import time
import hashlib
import importlib.util
import json
import shutil
import struct
import sys
import tempfile
import zlib
from pathlib import Path

D = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(D / 'tooling/persist'))
import common  # noqa: E402
import firmware  # noqa: E402

spec = importlib.util.spec_from_file_location('boot_args', D / 'tooling/adt/boot_args.py')
boot_args = importlib.util.module_from_spec(spec)
spec.loader.exec_module(boot_args)
spec = importlib.util.spec_from_file_location('adt_extra_ram', D / 'tooling/adt/adt_extra_ram.py')
adt_extra_ram = importlib.util.module_from_spec(spec)
spec.loader.exec_module(adt_extra_ram)
spec = importlib.util.spec_from_file_location('build_esp', D / 'tooling/persist/build-esp.py')
build_esp = importlib.util.module_from_spec(spec)
spec.loader.exec_module(build_esp)

ROOT = 'EFI/UniXNU/'
TOML = ROOT + 'unixnu.toml'
PAYLOADS = ROOT + 'Payloads/'
MAINT_REL_DIR = 'Payloads/maint/'
MAINT_ESP_DIR = ROOT + MAINT_REL_DIR
SHELL_ESP_PATH = ROOT + 'Tools/Shell.efi'
DEFAULT_MAINT_CMDLINE = 'rdinit=/init console=ttyMSM0,115200n8 log_buf_len=2M panic=15 piano.diag=maintenance piano.maint_idle=600'
# The fastboot entry: the line without the root, the store, the console mirror and every piano-* driver, then a reset after 1 s.
FASTBOOT_DROP = ('native-ufs-root', 'native-ufs-root-part', 'native-ufs-probe', 'native-ufs-diagnostics', 'pstore-console', 'pstore-console-size',
                 'native-ufs-pool-only', 'native-ufs-shared-part', 'data-persist', 'data-store-part', 'data-store-lba', 'data-store-replace',
                 'data-store-flatten', 'sheng-smp')
FASTBOOT_TAIL = ['data-persist=0', 'piano-reset-after=1', 'piano-reset-to=bootloader', 'sheng-smp=1']
ACTIONS = ('[[entry]]\nid = "reset"\ntitle = "Restart"\ntype = "action"\naction = "reset"\n'
           '[[entry]]\nid = "shutdown"\ntitle = "Power off"\ntype = "action"\naction = "shutdown"\n'
           '[[entry]]\nid = "tools"\ntitle = "Tools"\ntype = "action"\naction = "tools"\n')
ANDROID_ACTION = '[[entry]]\nid = "android"\ntitle = "HyperOS"\ntype = "action"\naction = "android"\n'


def h(data):
    return hashlib.sha256(data).hexdigest()


def name_of(arg):
    return arg.split('=', 1)[0]


def entry_text(entry):
    return '[[entry]]\n' + ''.join(f'{k} = "{v}"\n' for k, v in entry.items())


def check_arm64_pe(data, what):
    if len(data) < 0x44 or data[:2] != b'MZ':
        raise SystemExit(f'{what}: not a PE/COFF EFI binary (missing MZ header)')
    pe_off = struct.unpack_from('<I', data, 0x3c)[0]
    if pe_off + 6 > len(data) or data[pe_off:pe_off + 4] != b'PE\x00\x00':
        raise SystemExit(f'{what}: malformed PE header')
    machine = struct.unpack_from('<H', data, pe_off + 4)[0]
    if machine != 0xAA64:
        raise SystemExit(f'{what}: PE machine 0x{machine:04x} is not AArch64 (0xAA64)')


def load_maint_payload(src):
    """Load (kernel, initrd, dtb, cmdline, source_kind) from an Android bootimg v2 or a directory."""
    def align_up(n, p):
        return (n + p - 1) // p * p

    if src.is_dir():
        for req in ('Image', 'initrd.gz', 'piano.dtb'):
            if not (src / req).is_file():
                raise SystemExit(f'--maint-from {src}: missing {req}')
        kernel = (src / 'Image').read_bytes()
        initrd = (src / 'initrd.gz').read_bytes()
        dtb = (src / 'piano.dtb').read_bytes()
        cmd_file = src / 'cmdline.txt'
        cmdline = cmd_file.read_text().strip() if cmd_file.is_file() else DEFAULT_MAINT_CMDLINE
        kind = 'dir'
    elif src.is_file():
        raw = src.read_bytes()
        if len(raw) < 1660 or raw[:8] != b'ANDROID!':
            raise SystemExit(f'--maint-from {src}: not an Android boot image (missing ANDROID! magic)')
        (kernel_sz, _kaddr, ramdisk_sz, _raddr, second_sz, _saddr, _taddr, page_sz,
         hdr_ver, _os_ver) = struct.unpack_from('<10I', raw, 8)
        if hdr_ver != 2:
            raise SystemExit(f'--maint-from {src}: expected Android bootimg header v2, got v{hdr_ver}')
        if page_sz < 2048 or page_sz > 16384 or (page_sz & (page_sz - 1)):
            raise SystemExit(f'--maint-from {src}: invalid page size {page_sz}')
        cmd_main = raw[64:64 + 512].split(b'\x00', 1)[0].decode('ascii', errors='strict')
        cmd_extra = raw[608:608 + 1024].split(b'\x00', 1)[0].decode('ascii', errors='strict')
        cmdline = ' '.join(p for p in (cmd_main.strip(), cmd_extra.strip()) if p)
        dtbo_sz, _dtbo_off, _hdr_sz, dtb_sz, _dtb_addr = struct.unpack_from('<IQIIQ', raw, 1632)
        if kernel_sz == 0 or ramdisk_sz == 0 or dtb_sz == 0:
            raise SystemExit(f'--maint-from {src}: boot image must contain kernel, ramdisk, and DTB')
        k_off = page_sz
        r_off = k_off + align_up(kernel_sz, page_sz)
        s_off = r_off + align_up(ramdisk_sz, page_sz)
        dtbo_off = s_off + align_up(second_sz, page_sz)
        dtb_off = dtbo_off + align_up(dtbo_sz, page_sz)
        if dtb_off + dtb_sz > len(raw):
            raise SystemExit(f'--maint-from {src}: truncated boot image ({len(raw)} bytes)')
        kernel = raw[k_off:k_off + kernel_sz]
        initrd = raw[r_off:r_off + ramdisk_sz]
        dtb = raw[dtb_off:dtb_off + dtb_sz]
        kind = 'bootimg-v2'
    else:
        raise SystemExit(f'--maint-from {src}: not a file or directory')

    check_arm64_pe(kernel, f'--maint-from {src.name} kernel')
    if initrd[:2] != b'\x1f\x8b':
        raise SystemExit(f'--maint-from {src.name}: initrd is not gzip-compressed')
    try:
        dec = gzip.decompress(initrd)
    except (OSError, EOFError, zlib.error) as exc:
        raise SystemExit(f'--maint-from {src.name}: invalid gzip initrd ({exc})') from None
    if not dec.startswith(b'070701'):
        raise SystemExit(f'--maint-from {src.name}: initrd payload is not a newc cpio archive')
    if len(dtb) < 40 or dtb[:4] != b'\xd0\x0d\xfe\xed':
        raise SystemExit(f'--maint-from {src.name}: DTB lacks FDT magic 0xd00dfeed')
    dtb_total = struct.unpack_from('>I', dtb, 4)[0]
    if dtb_total < 40 or dtb_total > len(dtb):
        raise SystemExit(f'--maint-from {src.name}: malformed FDT totalsize {dtb_total}')
    if 'piano.diag=maintenance' not in cmdline.split() or any(c in cmdline for c in ('"', '\\', '\0')):
        raise SystemExit(f'--maint-from {src.name}: invalid maintenance cmdline (must carry piano.diag=maintenance)')
    return kernel, initrd, dtb, cmdline, kind


def fastboot_line(line):
    args = [x for x in line.split() if name_of(x) not in FASTBOOT_DROP and not x.startswith('piano-')]
    return ' '.join(args + FASTBOOT_TAIL + boot_args.diagnostic_driver_args(args))


def diag_line(line, secs):
    args = [x for x in line.split() if name_of(x) not in ('piano-reset-after', 'piano-reset-to', 'sheng-smp')]
    return ' '.join(args + [f'piano-reset-after={secs}', 'piano-reset-to=bootloader', 'sheng-smp=1'])


def diag_budget(line, tail_bytes):
    size = len(line.encode())
    limit = boot_args.line_max(line.split())
    if size > limit:
        return {'bytes': size, 'included': False,
                'why': f'{size} bytes with piano-reset-after/-to: the builder allows {limit}'}
    if tail_bytes and size + 1 + tail_bytes > boot_args.MERGED_MAX:
        return {'bytes': size, 'included': False,
                'why': f'the diagnostic reset and the ADT tail exceed {boot_args.MERGED_MAX} merged bytes'}
    return {'bytes': size, 'included': True}


# claude/ufs-slots switches (read by the NativeUfs and NativeRamBlock kexts through the merged PE arguments, like data-store-write-back):
# in the ADT tail, so the loader line keeps its size.
UFS_SLOTS_KEYS = ('native-ufs-irq-spin', 'native-ufs-qd', 'data-store-depth', 'data-store-split-streams', 'data-store-async-large')


def split_line(line, *, force=False):
    """Loader line and ADT tail. None means the line needs no ADT edit."""
    words = line.split()
    limit = boot_args.line_max(words)
    long_layout = limit == boot_args.LONG_LINE_MAX
    if not (long_layout or force or len(line.encode()) > limit):
        return line, None
    # Both keys are read by kexts through the merged PE boot arguments. Keep
    # the y12q USB helpers' existing words inside the legacy sysctl clip.
    kept, tail = boot_args.fit(words, 'macos', force=force or not long_layout,
                               extra_tail_keys=('native-gop-display-night-shift', 'data-store-write-back', *UFS_SLOTS_KEYS))
    return ' '.join(kept), tail or None


def config_text(base_name, timeout, entries, store, seed, *, android_entry=False):
    text = ('# piano persistent boot (docs/persistent-boot.md): the ESP on UFS LUN 0, partition 37. boot_a holds only BootShim + FD; a\n'
            '# "fastboot boot" image with its own payload still wins (firmware/patches/unixnu/0001).\n'
            f'# Built by tooling/k273/build-k273-esp.py from {base_name}. The {entries[0]["id"]} Data store is\n'
            f'# on {store["partition"]} at LBA {store["first_lba"]} (bound), seed {seed["identity_sha256"][:16]}\n'
            'version = 1\n[boot]\ntimeout = ' + str(timeout) + '\ndefault = "' + entries[0]['id'] + '"\n[kits]\nautoload = false\n')
    extra = ANDROID_ACTION if android_entry else ''
    return text + ''.join(entry_text(e) for e in entries) + extra + ACTIONS


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--base', type=Path, help='the base ESP\'s build record, its image beside it (default: OUT/installed.json\'s)')
    p.add_argument('--entry', default='macos-27.3', help='the base entry carried over (the 27.3 line)')
    p.add_argument('--name', default='esp-k273-only')
    p.add_argument('--out', type=Path, default=common.DEVICE / 'out/persistent')
    p.add_argument('--expect-seed', metavar='HEX', help='refuse unless the entry\'s seed identity starts with HEX (8+ hex digits)')
    p.add_argument('--expect-store-lba', type=int, metavar='N', help='refuse unless the line binds the store to LBA N')
    p.add_argument('--expect-store-part', metavar='NAME', help='refuse unless the line puts the Data store on partition NAME')
    p.add_argument('--kc', type=Path, help='a new kernel collection for the entry (a 27.3 build: tooling/k273/build-k273-image.sh)')
    p.add_argument('--adt', type=Path, help='its ADT (the same build)')
    p.add_argument('--trust', type=Path, help='a new trust cache (it must cover the seed\'s and the system\'s code)')
    p.add_argument('--seed', type=Path, help='a new Data seed: a new store (its window from the seed\'s size, data-store-lba set)')
    p.add_argument('--clock-floor', type=int,
                   help='the RTC-invalid clock floor stamped into the ADT as /chosen/piano-clock-floor (k27 0060; args governance '
                        '2026-12-01). Default: the base line\'s droidvm-utc, else this build\'s time')
    p.add_argument('--arg', action='append', default=[], type=common.boot_arg_edit, metavar='NAME=VALUE',
                   help='one more argument for the entry (replaces NAME); piano-long-boot-args=1 opts into the 1008-byte layout')
    p.add_argument('--drop-arg', action='append', default=[], metavar='NAME', help='an argument of the base line left out')
    p.add_argument('--drop-args-file', type=Path, metavar='FILE',
                   help='bare names to drop, or governance rows that match the installed value '
                        '(tooling/k27/args-governed-defaults.txt, checked by tooling/k27/check-args-defaults.py)')
    p.add_argument('--root-part', choices=common.XNU_ROOT_PARTS,
                   help='the XNU root partition. macos_root selects the separate macos_data store')
    p.add_argument('--ubuntu-from', '--ubuntu-dir', type=Path, metavar='DIR',
                   help='Ubuntu EFI-stub Image, initrd and DTB, with optional cmdline.txt')
    p.add_argument('--esp-hiddsec', type=common.esp_hiddsec, metavar='LBA', help='start LBA of the ESP in both FAT32 BPBs')
    p.add_argument('--esp-blocks', type=int, metavar='BLOCKS',
                   help='the ESP size in 4096-byte blocks (pad1: %d = 1 GiB; pad2\'s triple-os ESP: 524288 = 2 GiB, layout_pad2)'
                        % common.ESP_BLOCKS)
    p.add_argument('--store-bounds', type=int, nargs=2, metavar=('FIRST', 'LAST'), help='inclusive LBAs of the pool Data partition')
    p.add_argument('--split', action='store_true', help='move the piano-* arguments into the ADT (k27 0066) even when the line fits')
    p.add_argument('--diag-reset-after', type=int, default=240, metavar='SECS',
                   help='the -diag entry\'s reset (included when its loader line fits the selected layout)')
    p.add_argument('--extra-ram', action='store_true',
                   help='the entry\'s ADT must carry the zeroed 384-byte /chosen/piano-extra-ram placeholder '
                        '(tooling/adt/make-piano-adt.py --extra-ram); refused otherwise; recorded as extra_ram. Without it nothing changes.')
    p.add_argument('--firmware-dir', type=Path, metavar='DIR',
                   help='pinned firmware the base lacks, added from DIR/<pin path> (out/firmware\'s layout), size and SHA-256 '
                        'checked against the pin (a private pin\'s hash checked, never shown or recorded)')
    p.add_argument('--android-entry', action='store_true',
                   help='include the HyperOS/Android boot-flag switch action (id=android, action=android) in unixnu.toml')
    p.add_argument('--timeout', type=int, metavar='SECS',
                   help='override [boot] timeout in unixnu.toml (default: keep base timeout)')
    p.add_argument('--rollback-from', type=Path, metavar='PREV_ESP.json',
                   help='copy the previous verified ESP\'s kernel.macho, .adt and .trustcache (XML-validated) into '
                        'EFI/UniXNU/Payloads/k273/rollback/ and add the fallback id="macos-rollback" entry in unixnu.toml')
    p.add_argument('--pogo-fw', type=Path, metavar='FILE',
                   help='stage WN8030 Pogo keyboard firmware (MCU_Upgrade.bin) at EFI/UniXNU/firmware/PianoKeyboard/MCU_Upgrade.bin '
                        'for UEFI picker cover input (marked private in the build record; hash never recorded)')
    p.add_argument('--maint-from', type=Path, metavar='BOOTIMG_OR_DIR',
                   help='stage self-contained Maintenance Linux (boot-ram-maintenance.img v2 or dir with Image/initrd.gz/piano.dtb) '
                        'at EFI/UniXNU/Payloads/maint/ and add id="maint-linux" in unixnu.toml (launched from Tools; main picker stays 3-tile)')
    p.add_argument('--shell-efi', type=Path, metavar='FILE',
                   help='optional AArch64 UEFI Shell.efi staged at EFI/UniXNU/Tools/Shell.efi (overrides built-in FV Shell when launched from Tools)')
    p.add_argument('--sensor-pack', type=Path, metavar='PACK',
                   help="this tablet's sensor pack (make-sensor-pack.py) -> EFI/UniXNU/piano-sensors.pack (replaces the base ESP's; marked private)")
    a = p.parse_args()
    a.governed_drop = {}
    if a.drop_args_file is not None:
        for n, raw in enumerate(a.drop_args_file.read_text().splitlines(), 1):
            fields = raw.split('#', 1)[0].split('|')
            name = fields[0].strip()
            if not name:
                continue
            if len(name.split()) != 1 or '=' in name:
                raise SystemExit(f'{a.drop_args_file}:{n}: {name!r}: one bare name (the row\'s first field) per line')
            if len(fields) == 1:
                a.drop_arg.append(name)
            elif len(fields) < 5 or fields[1].strip() not in {'A', 'B', 'C', 'D', 'E', 'P', 'V', 'X'}:
                raise SystemExit(f'{a.drop_args_file}:{n}: invalid governance row')
            else:
                a.governed_drop.setdefault(name, []).append((fields[1].strip(), fields[2].strip()))
        a.drop_arg = sorted(set(a.drop_arg))
    if a.firmware_dir is not None and not a.firmware_dir.is_dir():
        raise SystemExit(f'--firmware-dir {a.firmware_dir}: not a directory')
    if a.rollback_from is not None and not a.rollback_from.is_file():
        raise SystemExit(f'--rollback-from {a.rollback_from}: not a file')
    if a.pogo_fw is not None and not a.pogo_fw.is_file():
        raise SystemExit(f'--pogo-fw {a.pogo_fw}: not a file')
    if a.maint_from is not None and not a.maint_from.exists():
        raise SystemExit(f'--maint-from {a.maint_from}: path does not exist')
    if a.shell_efi is not None and not a.shell_efi.is_file():
        raise SystemExit(f'--shell-efi {a.shell_efi}: not a file')

    out = a.out
    if a.base:
        base_json = a.base
    else:
        installed = json.loads((out / 'installed.json').read_text())
        base_json = out / (Path(installed['image']).stem + '.json')
    base = json.loads(base_json.read_text())
    base_img = common.checked_esp_base(base_json, base)
    with common.stage_esp_output(out, a.name, base_img, base_json) as image:
        build(a, base_json, base, base_img, image)


def build(a, base_json, base, base_img, image):
    # -- the base, read by the independent FAT reader and by mtools ----------------------------------------------------------
    fat = common.fat32_read(base_img)
    if fat['problems']:
        raise SystemExit(f'{base_img}: the FAT reader finds {fat["problems"]}')
    files = fat['files']
    esp_first = a.esp_hiddsec or (base.get('partition') or {}).get('first_lba', common.ESP_FIRST)
    esp_blocks = build_esp.esp_blocks_check(a.esp_blocks or (base.get('partition') or {}).get('blocks', common.ESP_BLOCKS))
    if set(files) != set(base['files']) or any(h(files[n]) != v for n, v in base['files'].items() if v != 'private'):
        raise SystemExit(f'{base_img}: its files differ from its record {base_json.name}')
    text = files[TOML].decode()
    if text != base['unixnu_toml']:
        raise SystemExit(f'{base_img}: unixnu.toml differs from its record')
    config = common.toml_loads(text)
    entry = next((e for e in config['entry'] if e['id'] == a.entry), None)
    if not entry or entry.get('type') != 'xnu':
        raise SystemExit(f'{base_img}: no xnu entry {a.entry} (entries: {[e["id"] for e in config["entry"]]})')
    line = entry['args']
    for where, value in (('cmdlines', (base.get('cmdlines') or {}).get(a.entry)),
                         ('k273.cmdline', (base.get('k273') or {}).get('cmdline') if (base.get('k273') or {}).get('id') == a.entry else None)):
        if value is not None and value != line:
            raise SystemExit(f'{base_json.name}: its {where} is not the line of {a.entry} in the image')
    # DarwinBoot loads PATH, PATH.adt and PATH.trustcache, and the initrd (the seed), all below EFI/UniXNU
    payload = {'kc': ROOT + entry['path'], 'adt': ROOT + entry['path'] + '.adt', 'trust': ROOT + entry['path'] + '.trustcache',
               'seed': ROOT + entry['initrd']}
    for role, path in payload.items():
        if not path.startswith(PAYLOADS) or path not in files:
            raise SystemExit(f'{base_img}: {a.entry}\'s {role} {path} is not on the ESP')
    payload_dir = str(Path(payload['kc']).parent) + '/'

    with tempfile.TemporaryDirectory(prefix='piano-k273-esp-') as scratch:
        scratch = Path(scratch)
        mt = scratch / 'base-mtools'
        mt.mkdir()
        build_esp.mtools('mcopy', '-i', str(base_img), '-s', '-n', '::/EFI', str(mt))
        mfiles = {str(f.relative_to(mt)): h(f.read_bytes()) for f in sorted(mt.rglob('*')) if f.is_file()}
        if mfiles != {n: h(b) for n, b in files.items()}:
            raise SystemExit(f'{base_img}: mtools and the FAT reader read different files')

        # -- the 27.3 payload and its store, from the inputs ---------------------------------------------------------------
        stage = scratch / 'stage'
        for path in payload.values():
            (stage / path).parent.mkdir(parents=True, exist_ok=True)
            (stage / path).write_bytes(files[path])
        kc, adt, seed_file = stage / payload['kc'], stage / payload['adt'], stage / payload['seed']
        overrides = {}
        for role in ('kc', 'adt', 'trust', 'seed'):
            given = getattr(a, role)
            if given:
                (stage / payload[role]).write_bytes(given.read_bytes())
                overrides[role] = {'from': str(given.name), 'sha256': h((stage / payload[role]).read_bytes())}
        if bool(a.kc) != bool(a.adt):
            raise SystemExit('--kc and --adt come together (one build)')
        common.require_kc(kc)
        natives, vm_era, kc_rtc, kc_guard = build_esp.kc_bundles(kc)
        store_guard = common.kc_has_store_guard(kc)
        if vm_era:
            raise SystemExit(f'{a.entry}\'s collection links {vm_era}: the native kext rule allows only this repository\'s kexts')
        window = common.adt_ram_window(adt)
        recorded_window = (base.get('k273') or {}).get('ram_window') or base.get('ram_window')
        if recorded_window and window != recorded_window:
            raise SystemExit(f'{a.entry}\'s ADT asks for {window} bytes of RAM window, its record {recorded_window}')
        # The RAM SKU is read from the ADT's WHOLE geometry (build_esp.ram_profile_of: the window's row only once the DRAM run
        # and /pram are that row's), never from the window alone: a 12g window over the 16 GB run must not draw 12g's GPU cap.
        entry_ram = build_esp.ram_profile_of(adt)
        if common.adt_addon_slot(adt):
            raise SystemExit(f'{a.entry}\'s ADT has the GpuAddon slot of a RAM test image')
        seed = common.seed_info(seed_file)

        # -- a base entry already split (k27 0066): reassemble the whole arguments before any edit --------------------------------
        # the base's line ends piano-boot-args=SET with the piano-* arguments in the base ADT: an edit of one of them (or a fresh
        # --adt that does not carry the tail) would otherwise leave a selector pointing nowhere and drop them without a word (v6)
        base_split = None
        sel = boot_args.selector(line.split())
        if sel is not None and sel != '0':
            prop = boot_args.prop_name(sel)
            recorded = base.get('boot_args_split')
            recorded = recorded if isinstance(recorded, dict) and recorded.get('set') == sel else None
            in_adt = boot_args.sets(files[payload['adt']]).get(prop)
            if recorded and recorded.get('tail') is not None and recorded['tail'] != in_adt:
                raise SystemExit(f'{base_json.name}: its boot_args_split tail is not the /chosen/{prop} of {a.entry}\'s ADT in '
                                 f'{base_img.name} (a stale record or a stale image): refused')
            tail = in_adt or ''
            tail_args = tail.split()
            if not tail_args:
                raise SystemExit(f'{base_img}: {a.entry}\'s line carries piano-boot-args={sel} but its tail is missing from '
                                 f'the base ADT\'s /chosen/{prop}: refused rather than drop '
                                 'its piano-* arguments')
            _, status = boot_args.merged(line, files[payload['adt']])
            if status != 'appended':
                raise SystemExit(f'{base_img}: kernel rejects the base ADT boot-argument tail ({status})')
            if any(name_of(x) == 'piano-boot-args' for x in tail_args):
                raise SystemExit(f'{base_img}: /chosen/{prop} itself carries piano-boot-args=: refused')
            whole = [x for x in line.split() if name_of(x) != 'piano-boot-args'] + tail_args
            names = [name_of(x) for x in whole]
            if len(set(names)) != len(names):
                dup = sorted({n for n in names if names.count(n) > 1})
                raise SystemExit(f'{base_img}: {a.entry}\'s line and its ADT\'s /chosen/{prop} both carry {dup}: refused rather '
                                 'than quietly let the later one win')
            base_split = {'set': sel, 'property': prop, 'line_bytes': len(line.encode()), 'tail_bytes': len(tail.encode()),
                          'full_bytes': len(' '.join(whole).encode()), 'from': 'the base line + the base ADT tail, reassembled'}
            line = ' '.join(whole)

        old_k = (base.get('k273') or {}).get('store') or {}
        base_args = line.split()
        # Governed defaults only replace the matching installed value. Keep explicit overrides
        # and all presence-sensitive/experimental rows. A site pin is proof of a reader location,
        # not authority to drop an arbitrary value.
        names_in_base = [name_of(word) for word in base_args]
        for word in base_args:
            name, _, value = word.partition('=')
            rows = a.governed_drop.get(name, ())
            if any(cls in {'B', 'C', 'D', 'X'} for cls, _ in rows):
                continue
            if names_in_base.count(name) == 1 and any(
                    cls in {'A', 'E', 'P', 'V'} and value == expected and expected != '-'
                    for cls, expected in rows):
                a.drop_arg.append(name)
        a.drop_arg = sorted(set(a.drop_arg))
        edits = list(a.arg)
        # A RAM SKU other than 16g (the entry ADT's whole geometry: tooling/adt/ram_profiles.py) gets its piano-gpu-mem-cap-mib unless the
        # base's line or an edit names one; a 16g ESP is what it always was.
        if entry_ram not in (None, common.ram_profiles().DEFAULT) and not any(
                name_of(x) == common.GPU_CAP_ARG for x in line.split() + edits):
            edits += common.ram_gpu_cap_args(entry_ram)
        requested_pool = common.pool_only_args(edits) or (common.pool_only_args(base_args) and
                         'native-ufs-pool-only' not in a.drop_arg and 'native-ufs-pool-only=0' not in edits)
        if a.seed and not requested_pool:
            edits.append(f'data-store-lba={common.k273_store_first(seed)}')
        if a.root_part:
            edits.append(f'native-ufs-root-part={a.root_part}')
            if a.root_part == common.MACOS_ROOT_PART:
                if not any(name_of(x) == 'data-store-part' for x in edits):
                    edits.append(f'data-store-part={common.MACOS_DATA_PART}')
            elif a.root_part == common.LEGACY_ROOT_PART:
                edits.append(f'data-store-part={common.LEGACY_DATA_PART}')
        edit_names = [name_of(x) for x in edits]
        if len(set(edit_names)) != len(edit_names):
            dup = sorted({n for n in edit_names if edit_names.count(n) > 1})
            raise SystemExit(f'{dup} given more than once over --arg/--seed/--root-part: one value per name (the base\'s '
                             'occurrence is replaced in place by name); two would put both on the line')
        if edits or a.drop_arg:
            names = {name_of(x) for x in edits} | set(a.drop_arg)
            line = ' '.join([x for x in line.split() if name_of(x) not in names] + edits)
        args = line.split()
        named = dict(x.split('=', 1) for x in args if '=' in x)
        # Carry the base values for build-time storage and clock validation when
        # the emitted line omits a derived token. The mailbox tokens stay explicit.
        derived_names = ('data-store-part', 'data-store-lba', 'native-ufs-shared-part', 'pstore-console',
                         'pstore-console-size', 'droidvm-utc')
        base_named = dict(x.split('=', 1) for x in base_args if '=' in x)
        derived = [f'{n}={base_named[n]}' for n in derived_names if n not in named and n in base_named]
        if derived:
            args = args + derived
            named = dict(x.split('=', 1) for x in args if '=' in x)
        # args governance 2026-12-01: the RTC-invalid clock floor (the ADT's /chosen piano-clock-floor). An
        # explicit --clock-floor wins; else the base line's droidvm-utc (the previous build's floor: the build
        # stays deterministic); else this build's time.
        clock_floor = a.clock_floor if a.clock_floor is not None else \
            int(named['droidvm-utc']) if named.get('droidvm-utc', '').isdigit() else int(time.time())
        part, lba = common.store_args_of(args)
        root_part = common.root_part_of(args)
        pool_only = common.pool_only_args(args)
        phase_a = root_part == common.MACOS_ROOT_PART
        if named.get('native-ufs-root', '0') in ('0', '') or part == 'linux_rootfs':
            raise SystemExit(f'{a.entry}: its line does not mount a root of its own (native-ufs-root-part={root_part}): not the 27.3 line')
        if not pool_only and root_part not in common.XNU_ROOT_PARTS:
            raise SystemExit(f'{a.entry}: unsupported native-ufs-root-part={root_part}')
        if lba is None or named.get('data-persist') != '2':
            raise SystemExit(f'{a.entry}: its line has no bound read-write store (data-store-lba, data-persist=2)')
        bounds = a.store_bounds
        prior_store = base.get('store') or {}
        if pool_only and bounds is None and prior_store.get('resume_only') and a.esp_hiddsec is None:
            bounds = (prior_store['partition_first_lba'], prior_store['partition_last_lba'])
        common.check_store_size(seed, args, bounds=bounds, esp_first=esp_first)
        shared_part = common.shared_part_of(args)
        if old_k and (old_k.get('partition'), old_k.get('first_lba')) != common.store_args_of(base_args):
            raise SystemExit(f'{base_json.name}: its k273 store ({old_k.get("partition")} LBA {old_k.get("first_lba")}) is not the line\'s')
        if a.expect_seed and not seed['identity_sha256'].startswith(a.expect_seed.lower()):
            raise SystemExit(f'{a.entry}\'s seed is {seed["identity_sha256"][:16]}, not {a.expect_seed}')
        if a.expect_store_lba is not None and lba != a.expect_store_lba:
            raise SystemExit(f'{a.entry} binds its store to LBA {lba}, not {a.expect_store_lba}')
        if a.expect_store_part and part != a.expect_store_part:
            raise SystemExit(f'{a.entry} puts its Data store on {part}, not {a.expect_store_part}')
        store = {'partition': part, 'first_lba': lba, 'blocks': seed['store_blocks'], 'last_lba': lba + seed['store_blocks'] - 1,
                 'bound': True, 'reserve_blocks': common.RESERVE_BLOCKS,
                 'from': f'the {a.entry} line (native-ufs-root-part, data-store-lba) and its seed (store_blocks)'}
        if pool_only:
            store = common.pool_store(args, seed, bounds=bounds, esp_first=esp_first)

        # -- the arguments past DarwinBoot's line: the ADT's /chosen/piano-boot-args-macos (k27 0066) -----------------------------
        split = None
        kept, tail = split_line(line, force=bool(a.split or base_split))   # a reassembled base is split again
        if tail is not None:
            if b'piano-boot-args: /chosen/' not in kc.read_bytes():
                raise SystemExit(f'{a.entry}: a {len(line.encode())}-byte line needs the ADT tail, and this collection\'s kernel lacks k27 0066')
            adt.write_bytes(boot_args.with_set(adt.read_bytes(), 'macos', tail))
            tail_text = ' '.join(tail)
            split = {'set': 'macos', 'property': boot_args.prop_name('macos'), 'tail': tail_text, 'tail_bytes': len(tail_text.encode()),
                     'line_bytes': len(kept.encode()), 'full_bytes': len(line.encode())}
        line = kept
        # args governance 2026-12-01: the build time as the ADT's RTC-invalid clock floor (/chosen/piano-clock-floor,
        # k27 0060 reads it when the PMIC RTC gives no date; no droidvm-utc on the line any more)
        adt.write_bytes(boot_args.with_clock_floor(adt.read_bytes(), clock_floor))
        if a.extra_ram:
            # the placeholder is the ADT's, not ours to add here: refuse a stale ADT instead of a boot that finds no handoff
            try:
                placeholder = adt_extra_ram.extra_ram_property(adt.read_bytes())
            except ValueError as error:
                raise SystemExit(f'--extra-ram: {a.entry}\'s ADT is malformed ({error})')
            if placeholder != bytes(adt_extra_ram.BYTES):
                raise SystemExit(f'--extra-ram: {a.entry}\'s ADT has no zeroed {adt_extra_ram.BYTES}-byte /chosen/'
                                 f'{adt_extra_ram.NAME} placeholder (generate it with make-piano-adt.py --extra-ram)')

        # -- firmware the 27.3 collection pins; other non-payload files stay; the 27.0.1 payload goes --------------------------
        # non-payload files only: the payload is staged above (with --kc/--adt/--trust/--seed and the ADT tail) and must not be
        # overwritten by the base's (2026-11-14: esp-k273-v2 573187af... was built so: the base's payload under the new line)
        carried, dropped, added = {}, [], {}
        pins = firmware.kc_pins(kc)
        pinned = {f'{firmware.ESP_DIR}/{pin["path"]}': pin for pin in pins}
        private_paths = {path for path, digest in base['files'].items() if digest == 'private'}
        private_paths.update(path for path, pin in pinned.items() if pin['private'])
        for path, pin in pinned.items():
            if path not in files and a.firmware_dir is not None:
                # --firmware-dir: the missing pinned file from DIR/<pin path>, checked as the RAM image builder checks a staged
                # copy (firmware.staged: size, then the pin's SHA-256, a private pin's too; no hash in any message)
                found, why = firmware.staged([pin], a.firmware_dir)
                if why:
                    raise SystemExit(f'{a.entry}\'s collection pins {path}, which {base_img.name} lacks; in --firmware-dir: '
                                     f'{why[0][1]}' + (' (a private pin: no hash shown)' if pin['private'] else ''))
                added[path] = found[0][1]
                continue
            if path not in files:
                raise SystemExit(f'{a.entry}\'s collection pins {path}, which {base_img.name} lacks')
            if len(files[path]) != pin['size'] or h(files[path]) != pin['sha256']:
                raise SystemExit(f'{path}: the base\'s file is not the one {a.entry}\'s collection pins')
        for path in sorted(files):
            if path in payload.values() or path == TOML:
                continue
            if path in pinned:
                carried[path] = path
            elif path.startswith(PAYLOADS) or path.startswith(firmware.ESP_DIR + '/'):
                dropped.append(path)
            else:
                carried[path] = path          # e.g. the sensor pack or the amplifier preset: unit data the 27.3 kexts read
        for path in carried.values():
            (stage / path).parent.mkdir(parents=True, exist_ok=True)
            (stage / path).write_bytes(files[path])
        for path, data in added.items():   # --firmware-dir: never over a base file (only paths the base lacks)
            (stage / path).parent.mkdir(parents=True, exist_ok=True)
            (stage / path).write_bytes(data)
        pogo_fw_path = f'{firmware.ESP_DIR}/PianoKeyboard/MCU_Upgrade.bin'
        pogo_fw_data = None
        if a.pogo_fw is not None:
            pogo_fw_data = a.pogo_fw.read_bytes()
            if not (0x8004 <= len(pogo_fw_data) <= 256 * 1024) or pogo_fw_data[0x7fc0:0x7fc7] != b'NANO IC':
                raise SystemExit(f'--pogo-fw {a.pogo_fw}: invalid WN8030 MCU firmware header or size ({len(pogo_fw_data)} bytes)')
            (stage / pogo_fw_path).parent.mkdir(parents=True, exist_ok=True)
            (stage / pogo_fw_path).write_bytes(pogo_fw_data)
            private_paths.add(pogo_fw_path)
        sensor_pack_path = 'EFI/UniXNU/piano-sensors.pack'
        sensor_pack_data = None
        if a.sensor_pack is not None:
            pack = build_esp.check_sensor_pack(a.sensor_pack)
            sensor_pack_data = pack.read_bytes()
            (stage / sensor_pack_path).parent.mkdir(parents=True, exist_ok=True)
            (stage / sensor_pack_path).write_bytes(sensor_pack_data)
            private_paths.add(sensor_pack_path)

        # -- optional rollback payload (--rollback-from PREV_ESP.json) -----------------------------------------------------
        rb_entry = None
        rb_staged = {}
        rb_meta = None
        inherited_rb = next((e for e in config['entry'] if e['id'] == 'macos-rollback'), None) if phase_a else None
        if a.rollback_from is not None or inherited_rb is not None:
            if a.rollback_from is None:
                prev, prev_img, prev_files, prev_entry = base, base_img, files, inherited_rb
                prev_record = base_json.name
            else:
                prev_record = a.rollback_from.name
                prev = json.loads(a.rollback_from.read_text())
                prev_img = common.checked_esp_base(a.rollback_from, prev)
                prev_fat = common.fat32_read(prev_img)
                if prev_fat['problems']:
                    raise SystemExit(f'--rollback-from {prev_img}: FAT reader finds {prev_fat["problems"]}')
                prev_files = prev_fat['files']
                if set(prev_files) != set(prev['files']) or any(
                        h(prev_files[n]) != v for n, v in prev['files'].items() if v != 'private'):
                    raise SystemExit(f'--rollback-from {prev_img}: its files differ from its record {prev_record}')
                prev_toml = prev_files.get(TOML, b'').decode()
                if prev_toml != prev['unixnu_toml']:
                    raise SystemExit(f'--rollback-from {prev_img}: unixnu.toml differs from its record')
                prev_cfg = common.toml_loads(prev_toml)
                prev_entry = next((e for e in prev_cfg['entry'] if e['id'] == a.entry), None)
            if not prev_entry or prev_entry.get('type') != 'xnu':
                raise SystemExit(f'--rollback-from {prev_img}: no xnu entry {a.entry}')
            prev_payload = {
                'kc': ROOT + prev_entry['path'],
                'adt': ROOT + prev_entry['path'] + '.adt',
                'trust': ROOT + prev_entry['path'] + '.trustcache',
                'seed': ROOT + prev_entry['initrd'],
            }
            for role, ppath in prev_payload.items():
                if not ppath.startswith(PAYLOADS) or ppath not in prev_files:
                    raise SystemExit(f'--rollback-from {prev_img}: {a.entry}\'s {role} {ppath} is not on the ESP')
            prev_seed_path = scratch / 'rollback-seed.img'
            prev_seed_path.write_bytes(prev_files[prev_payload['seed']])
            prev_seed = common.seed_info(prev_seed_path)
            if prev_seed['identity_sha256'] != seed['identity_sha256']:
                raise SystemExit(f'--rollback-from {prev_img}: seed {prev_seed["identity_sha256"][:16]} differs from '
                                 f'current seed {seed["identity_sha256"][:16]}')
            rb_rel_kc = 'Payloads/k273/rollback/kernel.macho'
            rb_paths = {
                'kc': ROOT + rb_rel_kc,
                'adt': ROOT + rb_rel_kc + '.adt',
                'trust': ROOT + rb_rel_kc + '.trustcache',
            }
            for role, dst_path in rb_paths.items():
                data = prev_files[prev_payload[role]]
                (stage / dst_path).parent.mkdir(parents=True, exist_ok=True)
                (stage / dst_path).write_bytes(data)
                rb_staged[role] = (dst_path, data)
            rb_kc = stage / rb_paths['kc']
            rb_adt = stage / rb_paths['adt']
            common.require_kc(rb_kc)
            _, rb_vm_era, _, _ = build_esp.kc_bundles(rb_kc)
            if rb_vm_era:
                raise SystemExit(f'--rollback-from {prev_img}: rollback KC links VM-era bundles {rb_vm_era}')
            if common.adt_addon_slot(rb_adt):
                raise SystemExit(f'--rollback-from {prev_img}: rollback ADT has a GpuAddon slot')
            # Ensure firmware files pinned by the rollback KC are present and match.
            for rb_pin in firmware.kc_pins(rb_kc):
                fw_path = f'{firmware.ESP_DIR}/{rb_pin["path"]}'
                if (stage / fw_path).is_file():
                    staged_fw = (stage / fw_path).read_bytes()
                    if len(staged_fw) != rb_pin['size'] or h(staged_fw) != rb_pin['sha256']:
                        raise SystemExit(f'--rollback-from {prev_img}: rollback KC pins {fw_path} which conflicts with primary')
                elif fw_path in prev_files:
                    prev_fw = prev_files[fw_path]
                    if len(prev_fw) != rb_pin['size'] or h(prev_fw) != rb_pin['sha256']:
                        raise SystemExit(f'--rollback-from {prev_img}: {fw_path} does not match rollback KC pin')
                    (stage / fw_path).parent.mkdir(parents=True, exist_ok=True)
                    (stage / fw_path).write_bytes(prev_fw)
                else:
                    raise SystemExit(f'--rollback-from {prev_img}: rollback KC pins {fw_path} which is missing')
                if rb_pin['private'] or prev['files'].get(fw_path) == 'private':
                    private_paths.add(fw_path)
            rb_entry = {
                'id': 'macos-rollback',
                'title': 'macOS 27.3 (Rollback)',
                'type': 'xnu',
                'path': rb_rel_kc,
                'initrd': entry['initrd'],
                'args': prev_entry['args'],
            }
            boot_args.check_userland({'macos-rollback': rb_entry['args']}, rb_adt.read_bytes(), rb_kc, seed=None, live=True)
            build_esp.ram_profile_of(rb_adt)   # the rollback ADT's whole geometry is checked like the entry's
            rb_meta = {
                'from_esp': prev['image'],
                'from_sha256': prev['sha256'],
                'from_record': prev_record,
                'entry_id': rb_entry['id'],
                'ram_window': common.adt_ram_window(rb_adt),
                'files': {role: {'path': dst_path, 'sha256': h(data)} for role, (dst_path, data) in rb_staged.items()},
            }

        # -- optional maintenance Linux (--maint-from) and UEFI Shell (--shell-efi) -----------------------------------------
        maint_entry = None
        maint_staged = {}
        maint_meta = None
        if a.maint_from is not None:
            m_kernel, m_initrd, m_dtb, m_cmdline, m_kind = load_maint_payload(a.maint_from)
            maint_files = {
                'kernel': (MAINT_ESP_DIR + 'Image', m_kernel),
                'initrd': (MAINT_ESP_DIR + 'initrd.gz', m_initrd),
                'dtb': (MAINT_ESP_DIR + 'piano.dtb', m_dtb),
            }
            for role, (dst_path, data) in maint_files.items():
                (stage / dst_path).parent.mkdir(parents=True, exist_ok=True)
                (stage / dst_path).write_bytes(data)
                maint_staged[role] = (dst_path, data)
            maint_entry = {
                'id': 'maint-linux',
                'title': 'Maintenance Linux (USB Agent 192.168.88.2)',
                'type': 'linux',
                'path': MAINT_REL_DIR + 'Image',
                'initrd': MAINT_REL_DIR + 'initrd.gz',
                'dtb': MAINT_REL_DIR + 'piano.dtb',
                'args': m_cmdline,
            }
            maint_meta = {
                'source': a.maint_from.name,
                'source_kind': m_kind,
                'entry_id': maint_entry['id'],
                'cmdline': m_cmdline,
                'files': {role: {'path': dst_path, 'bytes': len(data), 'sha256': h(data)}
                          for role, (dst_path, data) in maint_staged.items()},
            }

        shell_efi_data = None
        if a.shell_efi is not None:
            shell_efi_data = a.shell_efi.read_bytes()
            check_arm64_pe(shell_efi_data, f'--shell-efi {a.shell_efi}')
            (stage / SHELL_ESP_PATH).parent.mkdir(parents=True, exist_ok=True)
            (stage / SHELL_ESP_PATH).write_bytes(shell_efi_data)

        ubuntu = next((e for e in config['entry'] if e['id'] == 'ubuntu'), None) if phase_a or pool_only else None
        ubuntu_paths = {}
        if a.ubuntu_from is not None:
            if not (phase_a or pool_only):
                raise SystemExit('--ubuntu-from requires the macos_root/macos_data layout or pool-only')
            try:
                ubuntu, ubuntu_files = common.load_ubuntu_dir(a.ubuntu_from)
            except (OSError, ValueError) as exc:
                raise SystemExit(f'--ubuntu-from: {exc}') from None
        elif ubuntu is not None:
            ubuntu_files = files
        if ubuntu is not None:
            try:
                ubuntu_paths = common.ubuntu_esp_payloads(ubuntu, ubuntu_files, base if a.ubuntu_from is None else None)
            except ValueError as exc:
                raise SystemExit(str(exc)) from None
            for path in ubuntu_paths.values():
                (stage / path).parent.mkdir(parents=True, exist_ok=True)
                (stage / path).write_bytes(ubuntu_files[path])
                if path in dropped:
                    dropped.remove(path)

        # -- the menu ------------------------------------------------------------------------------------------------------
        k_entry = {k: entry[k] for k in ('id', 'title', 'type', 'path', 'initrd', 'args')}
        k_entry['args'] = line
        entries = [k_entry]
        diag = diag_line(line, a.diag_reset_after)
        diag_info = diag_budget(diag, split['tail_bytes'] if split else 0)
        if diag_info['included']:
            entries.append({**k_entry, 'id': f'{a.entry}-diag', 'title': f'macOS 27.3, reset to fastboot after {a.diag_reset_after} s',
                            'args': diag})
        if rb_entry is not None:
            entries.append(rb_entry)
        if maint_entry is not None:
            entries.append(maint_entry)
        if ubuntu is not None:
            entries.append(ubuntu)
        fb = fastboot_line(line)
        entries.append({**k_entry, 'id': 'fastboot', 'title': 'Reset into fastboot (ABL)', 'args': fb})
        for e in entries:
            args = e['args']
            if len(args.encode()) > boot_args.line_max(args.split()) or any(c in args for c in ('"', '\\', '\0')):
                raise SystemExit(f'{e["id"]}: invalid kernel command line ({len(args.encode())} bytes)')
        boot_args.check_userland({e['id']: e['args'] for e in entries if e['type'] == 'xnu' and e['id'] not in ('fastboot', 'macos-rollback')},
                                 adt.read_bytes(), kc, seed=a.seed, live=True)
        timeout = config['boot']['timeout'] if a.timeout is None else a.timeout
        new_text = config_text(base['image'], timeout, entries, store, seed, android_entry=a.android_entry or ubuntu is not None)
        parsed = common.toml_loads(new_text)
        if parsed['boot']['default'] != a.entry or parsed['entry'][0] != (k_entry if (overrides or edits or a.drop_arg or split) else entry):
            raise SystemExit('the 27.3 entry changed in the new unixnu.toml: refused')
        rootfs = {e['id']: why for e in parsed['entry'] if (why := common.entry_uses_rootfs(e))}
        if root_part == common.LEGACY_ROOT_PART and named.get('native-ufs-root-part') == root_part:
            rootfs = {k: v for k, v in rootfs.items() if v not in ('names linux_rootfs', 'mounts its UFS root from linux_rootfs (no native-ufs-root-part)')}
        if rootfs:
            raise SystemExit(f'entries that would use linux_rootfs: {rootfs}')
        if phase_a:
            xnu_files = {ROOT + e['path'] + suffix: (stage / (ROOT + e['path'] + suffix)).read_bytes()
                         for e in entries if e['type'] == 'xnu' for suffix in ('', '.adt')}
            try:
                common.check_phase_a_esp({e['id']: e for e in entries}, a.entry, xnu_files, {'store': store, 'seed': seed})
            except ValueError as exc:
                raise SystemExit(str(exc)) from None
        (stage / TOML).write_text(new_text)
        for path in stage.rglob('kernel.macho'):
            if path != kc:
                common.require_kc(path)
        for path in [stage, *stage.rglob('*')]:
            build_esp.os.utime(path, (build_esp.EPOCH, build_esp.EPOCH))
        want = {str(f.relative_to(stage)): h(f.read_bytes()) for f in sorted(stage.rglob('*')) if f.is_file()}
        staged = {role: (stage / path).read_bytes() for role, path in payload.items()}
        build_esp.mtools('mformat', '-C', '-F', '-S', '5', '-M', '4096', '-T', str(esp_blocks), '-h', '1', '-s', '1', '-c', '1',
                         '-H', str(esp_first), '-v', build_esp.LABEL, '-N', build_esp.SERIAL, '-i', str(image), '::')
        if esp_first != common.ESP_FIRST:
            common.set_esp_hiddsec(image, esp_first)
        build_esp.mtools('mcopy', '-i', str(image), '-s', '-Q', '-m', str(stage / 'EFI'), '::/')
        minfo = build_esp.mtools('minfo', '-i', str(image), '::').stdout
        back = scratch / 'back'
        back.mkdir()
        build_esp.mtools('mcopy', '-i', str(image), '-s', '-n', '::/EFI', str(back))
        mback = {str(f.relative_to(back)): h(f.read_bytes()) for f in sorted(back.rglob('*')) if f.is_file()}

    # -- the image read back ----------------------------------------------------------------------------------------------
    new = common.fat32_read(image)
    got = {n: h(b) for n, b in new['files'].items()}
    if new['problems']:
        raise SystemExit(f'{image}: the FAT reader finds {new["problems"]}')
    problems = []
    if image.stat().st_size != esp_blocks * common.LBA:
        problems.append('image size')
    if new['sector_bytes'] != 4096 or new['sectors_per_cluster'] != 1 or new['total_sectors'] != esp_blocks:
        problems.append('geometry')
    if new['hidden_sectors'] != esp_first or new['label'] != build_esp.LABEL or new['serial'] != build_esp.SERIAL:
        problems.append('hidden sectors, label or serial')
    if got != want or mback != want:
        problems.append('read back differs from the stage')
    if 'sector size: 4096 bytes' not in minfo:
        problems.append('minfo sector size')
    for role, path in payload.items():
        if new['files'].get(path) != staged[role]:
            problems.append(f'{path} is not the staged {role} byte for byte')
    for role, (rb_path, rb_data) in rb_staged.items():
        if new['files'].get(rb_path) != rb_data:
            problems.append(f'{rb_path} is not the staged rollback {role} byte for byte')
    for role, (m_path, m_data) in maint_staged.items():
        if new['files'].get(m_path) != m_data:
            problems.append(f'{m_path} is not the staged maintenance {role} byte for byte')
    if shell_efi_data is not None and new['files'].get(SHELL_ESP_PATH) != shell_efi_data:
        problems.append(f'{SHELL_ESP_PATH} is not the given --shell-efi byte for byte')
    for path in carried.values():
        if shell_efi_data is not None and path == SHELL_ESP_PATH:
            continue
        if sensor_pack_data is not None and path == sensor_pack_path:
            continue
        if new['files'].get(path) != files[path]:
            problems.append(f'{path} changed')
    for path, data in added.items():
        if new['files'].get(path) != data:
            problems.append(f'{path} is not the file checked in --firmware-dir byte for byte')
    if pogo_fw_data is not None and new['files'].get(pogo_fw_path) != pogo_fw_data:
        problems.append(f'{pogo_fw_path} is not the given --pogo-fw byte for byte')
    if sensor_pack_data is not None and new['files'].get(sensor_pack_path) != sensor_pack_data:
        problems.append(f'{sensor_pack_path} is not the given --sensor-pack byte for byte')
    for role, given in overrides.items():   # the image holds what was given (the ADT: plus the tail when split and the clock floor)
        if role == 'adt':
            continue   # checked below: the staged ADT is the given one plus the clock floor (and the tail when split)
        if h(new['files'].get(payload[role], b'')) != given['sha256']:
            problems.append(f'{payload[role]} is not the given {role} ({given["from"]})')
    if 'adt' in overrides:
        expected = boot_args.with_set(a.adt.read_bytes(), 'macos', split['tail']) if split else a.adt.read_bytes()
        if h(new['files'].get(payload['adt'], b'')) != h(boot_args.with_clock_floor(expected, clock_floor)):
            problems.append(f'{payload["adt"]} is not the given adt with the tail and clock floor ({overrides["adt"]["from"]})')
    if split:
        tails = boot_args.sets(new['files'].get(payload['adt'], b''))
        if tails.get(split['property']) != split['tail']:
            problems.append(f'{payload["adt"]}: /chosen/{split["property"]} is not the tail ({tails.get(split["property"])!r})')
    back_config = common.toml_loads(new['files'].get(TOML, b'').decode())
    back_entry = next((e for e in back_config.get('entry', []) if e['id'] == a.entry), {})
    if back_entry.get('args') != line or back_entry != k_entry or back_config['boot']['default'] != a.entry:
        problems.append(f'the {a.entry} entry read back is not the base\'s (line {len(back_entry.get("args", ""))} bytes)')
    if rb_entry is not None:
        back_rb = next((e for e in back_config.get('entry', []) if e['id'] == 'macos-rollback'), {})
        if back_rb != rb_entry:
            problems.append('the macos-rollback entry read back differs from staged')
    if maint_entry is not None:
        back_maint = next((e for e in back_config.get('entry', []) if e['id'] == 'maint-linux'), {})
        if back_maint != maint_entry:
            problems.append('the maint-linux entry read back differs from staged')
    allowed_payload_dirs = (payload_dir,) + ((MAINT_ESP_DIR,) if maint_entry is not None else ())
    if any(p.startswith(PAYLOADS) and p not in ubuntu_paths.values() and not any(p.startswith(d) for d in allowed_payload_dirs)
           for p in got):
        problems.append('a payload file outside the 27.3 entry\'s directory')
    if problems:
        raise SystemExit(f'{image}: ' + '; '.join(problems))

    record = {
        'status': 'OFFLINE_BUILD_NOT_DEVICE_TESTED', 'kind': 'k273-only', 'image': image.name, 'bytes': image.stat().st_size,
        'sha256': common.sha(image),
        'partition': common.esp_partition(esp_first, esp_blocks),
        'about': f'{a.entry} from {base["image"]}, fastboot and menu actions' + (', Ubuntu and HyperOS' if ubuntu is not None else ''),
        'base_esp': {'image': base['image'], 'sha256': base['sha256'], 'record': base_json.name, 'entry': a.entry},
        'profile': base.get('profile'), 'default': a.entry, 'timeout': timeout,
        'boot_guard': base.get('boot_guard'), 'charging': base.get('charging'), 'fast_boot': base.get('fast_boot'),
        'kc_has_boot_guard': kc_guard, 'kc_has_rtc_calendar': kc_rtc, 'kc_natives': natives,
        'cmdlines': {e['id']: e['args'] for e in entries},
        'line_bytes': len(line.encode()), 'diag': diag_info,
        # XNU's RAM window the ADT asks for: maint-session.py writes the ESP only onto a boot_a whose DarwinBoot takes it
        'ram_window': window, **common.ram_record(window),
        'clock_floor': clock_floor,   # the ADT's /chosen piano-clock-floor (the RTC-invalid fallback, k27 0060)
        # the payload as it is on the base ESP (IMAGE:PATH; tooling/persist/base-seed.py and common.installed_trust read real files only)
        'inputs': {role: {'path': f'{a.name}.img:{path}', 'sha256': h(staged[role])} for role, path in payload.items()},
        'overrides': overrides, 'arg_edits': {'add': edits, 'drop': list(a.drop_arg)}, 'boot_args_split': split,
        'base_split_rebuilt': base_split,
        'firmware': {'files': [{'path': path, 'bytes': pin['size'], 'private': path in private_paths,
                                'sha256': None if path in private_paths else pin['sha256'], 'placed': True, 'problem': None}
                               for path, pin in pinned.items()],
                     # only with --firmware-dir: the pinned files the base lacked, added from there (checked against their pins)
                     **({'added_from_firmware_dir': sorted(added)} if added else {})},
        'seed': seed,
        'store': store,
        'root_partition': root_part,
        'data_store': {'seed': seed['identity_sha256'], 'partition': part, 'first_lba': lba, 'bound': True, 'replace': None,
                       'kc_has_store_guard': store_guard},
        'linux_rootfs': ('Ubuntu root' if ubuntu is not None else 'XNU root' if root_part == common.LEGACY_ROOT_PART else 'unused'),
        'dropped': [path for path in dropped if path not in want],
        'fat': {k: v for k, v in new.items() if k not in ('files', 'problems')},
        'files': {n: 'private' if n in private_paths else v for n, v in want.items()},
        'unixnu_toml': new_text,
        **({'extra_ram': True} if a.extra_ram else {}),
        **({'rollback': rb_meta} if rb_meta is not None else {}),
        **({'maintenance': maint_meta} if maint_meta is not None else {}),
        **({'ubuntu': {'entry_id': 'ubuntu', 'files': ubuntu_paths}} if ubuntu is not None else {}),
        **({'shell_efi': {'path': SHELL_ESP_PATH, 'bytes': len(shell_efi_data), 'sha256': h(shell_efi_data)}}
           if shell_efi_data is not None else {}),
    }
    if phase_a or pool_only or shared_part:
        common.check_esp_payloads(new['files'], record)
    common.write_json(image.with_suffix('.json'), record)
    print(f'{image.name}: {record["bytes"]} bytes sha256 {record["sha256"]}; from {base["image"]}: {a.entry} ({len(line)} bytes, '
          f'byte for byte), payload {payload_dir.removeprefix(ROOT)}, store on {part} LBA {lba}-{store["last_lba"]} bound, seed '
          f'{seed["identity_sha256"][:16]}; entries {[e["id"] for e in entries]} + actions'
          + ('' if diag_info['included'] else f'; no -diag entry ({diag_info["why"]})')
          + ('' if not base_split else f'; the split base reassembled ({base_split["full_bytes"]} B) and split again')
          + f'; dropped {len(dropped)} files of the base (the other payloads)'
          + ('' if not added else f'; added {len(added)} pinned firmware file(s) the base lacks from --firmware-dir '
             f'({sum(1 for path in added if pinned[path]["private"])} private)')
          + ('' if rb_meta is None else f'; rollback payload from {rb_meta["from_esp"]} (macos-rollback)')
          + ('' if maint_meta is None else f'; maintenance Linux from {maint_meta["source"]} (maint-linux)')
          + ('' if shell_efi_data is None else f'; UEFI Shell staged at {SHELL_ESP_PATH}'))


if __name__ == '__main__':
    main()
