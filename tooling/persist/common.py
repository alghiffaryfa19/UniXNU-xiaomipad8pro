"""Shared pieces of tooling/persist (docs/persistent-boot.md): the fixed LUN 0 layout of the A1 install, the Data store geometry
(package/NativeUfs, package/NativeRamBlock/PersistOverlay.h), the seed identity NativeRamBlock writes into the store header, a small
independent FAT32 reader for checking the ESP image, and build-ram-images.py loaded as a module (K27_ARGS, kernel_field, mkbootimg).
Nothing here touches a device."""
import argparse
import contextlib
import hashlib
import importlib.util
import io
import json
import mmap
import os
import re
import struct
import tempfile
import zlib
from pathlib import Path

DEVICE = Path(__file__).resolve().parents[2]
BACKUP = Path.home() / 'Downloads/XiaomiPad8Pro-Ubuntu/CRITICAL-BACKUP'


def toml_loads(text):
    """Parse a boot menu. Python 3.9 and 3.10 use the tomli backport."""
    try:
        import tomllib
    except ModuleNotFoundError:
        try:
            import tomli as tomllib
        except ModuleNotFoundError:
            from pip._vendor import tomli as tomllib
    return tomllib.loads(text)

# LUN 0 (4096-byte LBAs), CRITICAL-BACKUP/gpt-after.json = new-primary.bin / new-backup.bin (the tables on the tablet since
# 2026-11-08). Entry indexes are 0-based (index 34 is partition 35).
LBA = 4096
LUN0_BLOCKS = 124552192
LUN0_FIRST_UNPROTECTED = 3632128
GPT_PRIMARY_SHA256 = '90a9d3bb038bca211aa60a6ea28dc787f8b744c0d213da156a19ab6541cceb99'
GPT_BACKUP_SHA256 = '21b04d671244d063d6eb6d8da618992a820dada5f81e9a1c093eb6e58e4455d3'
ROOTFS_INDEX, ROOTFS_FIRST, ROOTFS_LAST = 34, 56060928, 71789567
DATA_INDEX, DATA_FIRST = 35, 71789568
# linux_data's last LBA (the GPT's, out/persistent/gpt.json): the 27.3 line's root image from DATA_FIRST, its Data store window at the
# end below the reserve (docs/k273-line.md), bound to its LBA with data-store-lba.
DATA_LAST = 124552186
LEGACY_ROOT_PART = 'linux_rootfs'
LEGACY_DATA_PART = 'linux_data'
MACOS_ROOT_PART = 'macos_root'
MACOS_DATA_PART = 'macos_data'
SHARED_PART = 'shared_data'
XNU_ROOT_PARTS = (LEGACY_ROOT_PART, LEGACY_DATA_PART, MACOS_ROOT_PART)
PARTITION_ARGS = ('native-ufs-root-part', 'data-store-part')
ESP_INDEX = 36                                   # partition 37
ESP_BLOCKS = 262144                              # 1 GiB
ESP_FIRST = ROOTFS_LAST + 1 - ESP_BLOCKS         # 71527424 = bs=1M seek=279404
ROOTFS_NEW_LAST = ESP_FIRST - 1                  # 71527423
ESP_TYPE = 'C12A7328-F81F-11D2-BA4B-00A0C93EC93B'
ESP_NAME = 'esp'
# NativeUfs's reserve at the end of linux_rootfs (log-reserve, default 1024 MiB; unused while log=1 is never set) and the Data store
# just below it: first LBA = partition last + 1 - reserve - W (native_ufs_store_open).
RESERVE_BLOCKS = 1024 * 256
# A copy of the store in the free gap of linux_rootfs, well above the root image and below both store places (plan 3.0).
STORE_SCRATCH_FIRST = 64711424
# The boot triplet on LUN 4 (CRITICAL-BACKUP/boot-partitions.json; backups in partition_backup()'s sde/).
BOOT_A_SHA256 = '389d4271743bb4c69664bdb31c34440589978c8add3af0ce9190c46045259a87'      # 13-boot_a (Ubuntu, key f5151930)
VENDOR_BOOT_A_SHA256 = '50f70e361b927945afa4adb5ddc9947e39a136cd2cd2e28a311a4c3d2163829a'  # 23-vendor_boot_a (Ubuntu)
INIT_BOOT_A_SHA256 = 'bbebc3d156fa4bffbdf2fdf83940a71a1ec6d64dcddc60977ece057eb1147061'    # 28-init_boot_a (Ubuntu)
BOOT_PARTITION_BYTES = 100663296
# T-16 switcher (private evidence notes): stock Android's boot triplet (CRITICAL-BACKUP/android-set, THE
# rollback set; boot = boot_b's backup) and the Magisk init_boot (CRITICAL-BACKUP/android-set-root). With the switcher's resting
# state, vendor_boot_a/init_boot_a stay Android's and a switch writes boot_a only.
ANDROID_BOOT_A_SHA256 = '17e890568cecb350a63429f3456ffe12fd15ac142178182e361a32054b282d75'         # android-set boot.img
ANDROID_VENDOR_BOOT_SHA256 = '99ef425b51e64dfdebf45a6797e75acc3a57e97f562c66994f0d9621626c6f2d'    # android-set vendor_boot.img
ANDROID_INIT_BOOT_SHA256 = 'ae0b5153ab4231a10148d460659b9e2609d5326f34fb0df20fb41f88029f6e7f'      # android-set init_boot.img (stock)
ANDROID_INIT_BOOT_MAGISK_SHA256 = 'dce4a7520bf51e84506a4ff06a87afa6090747b0c69b9b22b40f4d9232f72573'  # android-set-root (Magisk v31.1)


def slot_a_pairs():
    """The known slot-A (vendor_boot_a, init_boot_a) pairs ABL loads with boot_a -> their name. A function, so a test that patches
    VENDOR_BOOT_A_SHA256 / INIT_BOOT_A_SHA256 (the Ubuntu-era pair of macos-set-v5) sees its own values."""
    return {(VENDOR_BOOT_A_SHA256, INIT_BOOT_A_SHA256): 'the Ubuntu-era pair (macos-set-v5)',
            (ANDROID_VENDOR_BOOT_SHA256, ANDROID_INIT_BOOT_MAGISK_SHA256): 'Android\'s pair with the Magisk init_boot (macos-set-v5a)',
            (ANDROID_VENDOR_BOOT_SHA256, ANDROID_INIT_BOOT_SHA256): 'Android\'s stock pair (android-set)'}


def slot_a_pair_name(vendor_boot, init_boot):
    """The name of a known slot-A pair, else None."""
    return slot_a_pairs().get((vendor_boot, init_boot))


BOOT_A_START_512, BOOT_A_SIZE_512 = 618800, 196608   # /sys/class/block/<boot_a>/{start,size}


# XNU's RAM window (/chosen darwinboot-memory-size, configs/k27-adt.toml owned_memory_size): DarwinBoot before
# firmware/patches/darwinboot/0001 refuses an ADT asking for more than this (EFI_COMPROMISED_DATA: no boot); with it, up to
# DARWIN_WINDOW_MAX (tooling/adt/check-ram-window.py).
OLD_DARWINBOOT_WINDOW_MAX = 0x200000000
DARWIN_WINDOW_MAX = 0x340000000


def adt_ram_window(path):
    """The ADT's /chosen darwinboot-memory-size (bytes), or None without one (DarwinBoot then takes 256 MiB). PATH or the bytes."""
    spec = importlib.util.spec_from_file_location('adt_dump', DEVICE / 'tooling/adt/adt-dump.py')
    adt = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(adt)
    (_, children), _ = adt.parse(path if isinstance(path, (bytes, bytearray)) else Path(path).read_bytes())
    for props, _ in children:
        named = dict(props)
        if named.get('name', b'').rstrip(b'\0') == b'chosen' and len(named.get('darwinboot-memory-size', b'')) == 8:
            return struct.unpack('<Q', named['darwinboot-memory-size'])[0]
    return None


# The RAM SKU table (tooling/adt/ram_profiles.py; REA-12g-ram-profile.md): one row per SKU, the only place its numbers live.
GPU_CAP_ARG = 'piano-gpu-mem-cap-mib'


def ram_profiles():
    """tooling/adt/ram_profiles.py as a module (the RAM SKU table)."""
    return by_path('ram_profiles', DEVICE / 'tooling/adt/ram_profiles.py')


def ram_profile_of_window(window):
    """The RAM profile ('8g', '12g', '16g') whose XNU window is WINDOW bytes, else None (a --ram-window test ADT, or no request).
    An ESP record carries it as 'ram_profile' only when it is not '16g': the 16g records and images do not change."""
    profile = ram_profiles().of_window(window)
    return profile.name if profile else None


def ram_record(window):
    """{'ram_profile': NAME} for a window of a SKU other than 16g, {} otherwise (merged beside a record's 'ram_window')."""
    name = ram_profile_of_window(window)
    return {'ram_profile': name} if name and name != ram_profiles().DEFAULT else {}


def ram_gpu_cap_args(name, given=()):
    """[piano-gpu-mem-cap-mib=N] for the RAM profile NAME when it is not 16g: its window less the margin the 16 GB release kept
    outside the cap. [] for 16g or no profile (the kext's own default stays, as in every 16g image), and [] when GIVEN (the
    argument names of the command line) already names it."""
    profile = ram_profiles().get(name)
    if profile is None or name == ram_profiles().DEFAULT or GPU_CAP_ARG in given:
        return []
    return [f'{GPU_CAP_ARG}={profile.gpu_cap_mib}']


def fd_ram_window(fd):
    """The window bound of the FD's DarwinBoot: its <fd>.ram-window stamp (tooling/firmware/build-fd.sh) when the stamp names this
    FD's SHA-256, else the bound of DarwinBoot without firmware/patches/darwinboot/0001."""
    stamp = Path(str(fd) + '.ram-window')
    if stamp.is_file():
        fields = stamp.read_text().split()
        if len(fields) == 2 and fields[0] == sha(fd):
            return int(fields[1], 0)
    return OLD_DARWINBOOT_WINDOW_MAX


def boot_fd_bound(record):
    """The DarwinBoot window bound of the FD in a build-boot.py record (boot.json, boot-vN.json): its fd.ram_window (series 5 on),
    else the .ram-window stamp beside the recorded FD when the stamp names the recorded sha256, else the bound without
    firmware/patches/darwinboot/0001 (the installed v4 of 2026-11-11: 8 GiB)."""
    fd = record.get('fd') or {}
    if fd.get('ram_window'):
        return int(fd['ram_window'])
    if fd.get('path'):
        stamp = Path(fd['path'] + '.ram-window')
        fields = stamp.read_text().split() if stamp.is_file() else []
        if len(fields) == 2 and fields[0] == fd.get('sha256'):
            return int(fields[1], 0)
    return OLD_DARWINBOOT_WINDOW_MAX


def adt_addon_slot(path):
    """True when the ADT's /chosen/memory-map has a GpuAddon slot (UniXNU's generator with addon=True: make-piano-adt.py --addon).
    DarwinBoot then needs Payloads/kernel.macho.gpuaddon next to the kernel and refuses the boot without it (EFI_COMPROMISED_DATA), and
    refuses an addon without the slot as well. Only a RAM test image that carries the sensor pack has it (PIANO_SENSOR_PACK,
    docs/drivers/sensors.md section 5b); the installed system's ADT never does."""
    spec = importlib.util.spec_from_file_location('adt_dump', DEVICE / 'tooling/adt/adt-dump.py')
    adt = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(adt)
    (_, children), _ = adt.parse(Path(path).read_bytes())
    for props, grandchildren in children:
        if dict(props).get('name', b'').rstrip(b'\0') != b'chosen':
            continue
        for child, _ in grandchildren:
            named = dict(child)
            if named.get('name', b'').rstrip(b'\0') == b'memory-map':
                return 'GpuAddon' in named
    return False


def sha(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for chunk in iter(lambda: f.read(1 << 22), b''):
            h.update(chunk)
    return h.hexdigest()


def hfsx_volume_header(vh):
    """The HFS+ volume header (the volume's 512 bytes at offset 1024) is big-endian: return
    (journalInfoBlock, blockSize, totalBlocks). journalInfoBlock != 0 is a journaled volume."""
    jib, = struct.unpack_from('>I', vh, 12)
    block_size, total_blocks = struct.unpack_from('>II', vh, 40)
    return jib, block_size, total_blocks


def ram_images():
    """tooling/bootimg/build-ram-images.py as a module (its name has dashes)."""
    return by_path('build_ram_images', DEVICE / 'tooling/bootimg/build-ram-images.py')


def by_path(name, path):
    """A repository Python file as a module (the tools' dashed names cannot be imported directly)."""
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def store_blocks(pages):
    """PersistOverlay.h windowBlocks: header + presence bitmap + one block per page."""
    return 1 + (pages + 8 * LBA - 1) // (8 * LBA) + pages


def store_first(partition_last, window):
    return partition_last + 1 - RESERVE_BLOCKS - window


def seed_info(path):
    """The packed Data seed (DBRDISK1, SparseDisk.h ramPackedLayout): logical size, pages, the store window W, and the seed identity
    NativeRamBlock records in the store header (SeedDisk.h seedIdentity for a disk above 2 GiB; SHA-256 of the whole disk below)."""
    data = path if isinstance(path, bytes) else Path(path).read_bytes()
    label = 'ESP seed payload' if isinstance(path, bytes) else path
    if len(data) < 32 or data[:8] != b'DBRDISK1' or struct.unpack_from('<II', data, 8) != (1, 4096):
        raise SystemExit(f'{label}: not a DBRDISK1 packed seed')
    size, count = struct.unpack_from('<QQ', data, 16)
    cursor, end, extents = 32 + count * 16, 0, []
    for i in range(count):
        at, length = struct.unpack_from('<QQ', data, 32 + i * 16)
        if not length or (at | length) & 4095 or at < end or at + length > size:
            raise SystemExit(f'{label}: extent {i} is malformed')
        extents.append((at, cursor, length))
        end, cursor = at + length, cursor + length
    if cursor != len(data):
        raise SystemExit(f'{label}: extents do not cover the file')
    zero = bytes(4096)
    h = hashlib.sha256()
    if size > 0x80000000:
        h.update(b'SHNGSEED2' + struct.pack('<Q', size))
        for at, offset, length in extents:
            for j in range(0, length, 4096):
                page = data[offset + j:offset + j + 4096]
                if page != zero:
                    h.update(struct.pack('<Q', (at + j) // 4096) + page)
    else:
        nxt = 0
        for at, offset, length in extents:
            for j in range(0, length, 4096):
                page = data[offset + j:offset + j + 4096]
                index = (at + j) // 4096
                if page == zero:
                    continue
                h.update(zero * (index - nxt))
                h.update(page)
                nxt = index + 1
        h.update(zero * (size // 4096 - nxt))
    pages = size // 4096
    return {'file_sha256': hashlib.sha256(data).hexdigest(), 'bytes': len(data), 'logical_bytes': size, 'extents': count,
            'pages': pages, 'store_blocks': store_blocks(pages), 'identity_sha256': h.hexdigest()}


SELF_CONTAINED = 1   # PersistOverlay.h kSelfContained
BOUND = 2            # PersistOverlay.h kBound: the store belongs to the window at its bound_lba (data-store-lba)
# The installed store's page count (a 12 GiB Data disk). The window's place depends on its size (store_first), so a seed of another
# size looks for its header elsewhere, finds a "blank" window inside the installed store and initialises it over the owner's pages:
# the store guard cannot see that. The tools refuse data-persist=2 for such a seed unless PIANO_DATA_STORE_RELAYOUT=1.
INSTALLED_STORE_PAGES = 3145728


def k273_store_first(seed):
    """First LBA of the 27.3 store window for SEED. The legacy and Phase A Data extents share their end LBA."""
    return store_first(DATA_LAST, seed['store_blocks'])


def boot_arg_edit(value):
    """An ESP command-line edit replaces one whole boot argument."""
    name, sep, _ = value.partition('=')
    if not name or not sep or any(c.isspace() or not c.isprintable() or c in '"\\' for c in value):
        raise argparse.ArgumentTypeError(f'expected one NAME=VALUE boot argument, got {value!r}')
    return value


def store_args_of(args):
    """(the Data store's partition, data-store-lba or None) of a kernel argument list: data-store-part when given (NativeUfs,
    2026-11-14: the store in another partition than the root image), else the root's (native-ufs-root-part, default linux_rootfs)."""
    named = dict(x.split('=', 1) for x in args if '=' in x)
    lba = named.get('data-store-lba')
    part = named.get('data-store-part', named.get('native-ufs-root-part', LEGACY_ROOT_PART))
    return part, int(lba, 0) if lba else None


def root_part_of(args):
    """The raw root GPT label, or None for pool-only."""
    args = tuple(args)
    named = dict(x.split('=', 1) for x in args if '=' in x)
    return None if pool_only_args(args) else named.get('native-ufs-root-part', LEGACY_ROOT_PART)


def pool_only_args(args):
    return any(word.split('=', 1)[0] == 'native-ufs-pool-only' and word != 'native-ufs-pool-only=0' for word in args)


def shared_part_of(args):
    shared = [word for word in args if word.split('=', 1)[0] == 'native-ufs-shared-part']
    if shared and shared != [f'native-ufs-shared-part={SHARED_PART}']:
        raise ValueError('native-ufs-shared-part only accepts one shared_data argument')
    return SHARED_PART if shared else None


def pool_store(args, seed, *, bounds=None, esp_first=ESP_FIRST):
    """Validate a pool-only entry and record its partition, reserve and bound SHNGDATA window."""
    keys = {*PARTITION_ARGS, 'native-ufs-root', 'native-ufs-pool-only', 'native-ufs-probe', 'data-store-lba', 'data-persist',
            'log-reserve', 'data-store-replace', 'data-store-flatten', 'sheng-data-reset'}
    names = [word.split('=', 1)[0] for word in args if word.split('=', 1)[0] in keys]
    if len(names) != len(set(names)):
        raise ValueError('duplicate pool-only boot arguments')
    shared_part_of(args)
    named = dict(word.split('=', 1) for word in args if '=' in word)
    part, lba = store_args_of(args)
    if (named.get('native-ufs-pool-only') != '1' or named.get('native-ufs-root') != '1' or
            'native-ufs-root-part' in names or named.get('native-ufs-probe', '0') != '0' or
            named.get('data-store-part') not in (MACOS_DATA_PART, LEGACY_DATA_PART) or
            named.get('data-persist') != '2' or not lba or lba < 0):
        raise ValueError('pool-only requires native-ufs-root=1, an explicit bound macos_data or linux_data store, data-persist=2, '
                         'and no native-ufs-root-part or probe')
    if any(named.get(key, '0') != '0' for key in ('sheng-data-reset', 'data-store-replace', 'data-store-flatten')):
        raise ValueError('pool-only requires an existing store and forbids reset, replace and flatten')
    reserve_mib = int(named.get('log-reserve', '1024'), 0)
    if not 0 <= reserve_mib <= 16384:
        raise ValueError('pool-only log-reserve must be between 0 and 16384 MiB')
    reserve = reserve_mib * 256
    if type(esp_first) is not int or not LUN0_FIRST_UNPROTECTED <= esp_first <= DATA_LAST + 1 - ESP_BLOCKS:
        raise ValueError('invalid ESP start LBA')
    lo, hi = bounds if bounds is not None else (esp_first + ESP_BLOCKS, DATA_LAST)
    if (type(lo) is not int or type(hi) is not int or not LUN0_FIRST_UNPROTECTED <= lo <= hi <= DATA_LAST or
            (lo < esp_first + ESP_BLOCKS and esp_first <= hi)):
        raise ValueError('invalid pool-only store partition bounds or overlap with ESP')
    blocks = seed['store_blocks']
    if type(blocks) is not int or blocks <= 0:
        raise ValueError('invalid pool-only seed geometry')
    expected = hi + 1 - reserve - blocks
    if expected - lo < 1024:
        raise ValueError('pool-only store and reserve do not fit inside the Data partition with its 4 MiB guard')
    if lba != expected:
        raise ValueError(f'{part} requires data-store-lba={expected} for the pool-only seed and partition bounds')
    return {'partition': part, 'first_lba': lba, 'blocks': blocks, 'last_lba': lba + blocks - 1, 'bound': True,
            'reserve_blocks': reserve, 'partition_first_lba': lo, 'partition_last_lba': hi, 'resume_only': True}


def is_phase_a(record):
    record = record or {}
    store = record.get('store') or {}
    if store.get('resume_only'):
        return False
    return (record.get('root_partition') == MACOS_ROOT_PART or
            store.get('partition') == MACOS_DATA_PART or
            any(phase_a_partition_args(line.split()) for line in (record.get('cmdlines') or {}).values() if isinstance(line, str)))


def phase_a_partition_args(args):
    args = tuple(args)
    return not pool_only_args(args) and any(key in PARTITION_ARGS and value in (MACOS_ROOT_PART, MACOS_DATA_PART)
                                            for key, _, value in (word.partition('=') for word in args))


def check_phase_a_args(args, seed, *, boot_entry=True):
    """Validate a persistent XNU entry's explicit Phase A partition names and store binding."""
    keys = {*PARTITION_ARGS, 'native-ufs-root', 'data-store-lba', 'data-persist', 'log-reserve'}
    names = [word.split('=', 1)[0] for word in args if word.split('=', 1)[0] in keys]
    if len(names) != len(set(names)):
        raise ValueError('duplicate Phase A root or Data store arguments')
    named = dict(word.split('=', 1) for word in args if '=' in word)
    required = {'native-ufs-root-part': MACOS_ROOT_PART, 'data-store-part': MACOS_DATA_PART}
    if boot_entry:
        required.update({'native-ufs-root': '1', 'data-persist': '2'})
    if any(named.get(key) != value for key, value in required.items()):
        raise ValueError('Phase A requires native-ufs-root=1 native-ufs-root-part=macos_root data-store-part=macos_data data-persist=2')
    if any(named.get(key, '0') != '0' for key in ('native-ufs-pool-only', 'native-ufs-probe')):
        raise ValueError('Phase A requires the standard NativeUfs root path')
    _, lba = store_args_of(args)
    expected = k273_store_first(seed)
    if named.get('log-reserve', '1024') != '1024' or lba != expected:
        raise ValueError(f'macos_data requires data-store-lba={expected} and a 1024 MiB log reserve')
    return lba


def bitmap_blocks(pages):
    """PersistOverlay.h bitmapBlocks: the presence bitmap's blocks for PAGES pages (one bit each)."""
    return (pages + 8 * LBA - 1) // (8 * LBA)


def store_header_block(pages, identity, generation, flags=0, flattened=0, bound_lba=None):
    """PersistOverlay.h encodeHeader: block 0 of a store window (LBA bytes). IDENTITY: the seed identity (hex). BOUND_LBA sets kBound."""
    if bound_lba:
        flags |= BOUND
    raw = bytearray(LBA)
    raw[:8] = b'SHNGDATA'
    struct.pack_into('<IIQ', raw, 8, 1, 64, pages)
    raw[24:56] = bytes.fromhex(identity)
    struct.pack_into('<I', raw, 56, generation)
    struct.pack_into('<I', raw, 60, zlib.crc32(bytes(raw[:60])))
    if flags:
        raw[64:72] = b'SHNGEXT1'
        struct.pack_into('<IIQ', raw, 72, flags, 0, flattened)
        if flags & BOUND:
            struct.pack_into('<Q', raw, 88, bound_lba)
        struct.pack_into('<I', raw, 124, zlib.crc32(bytes(raw[64:124]), zlib.crc32(bytes(raw[:60]))))
    return bytes(raw)


def bit_runs(bitmap, pages):
    """[(first page, count)] of the set bits of a presence bitmap (bit i: byte i // 8, bit i % 8), pages below PAGES only."""
    runs, start = [], None
    nbytes = (pages + 7) // 8
    zero = bytes(4096)
    for at in range(0, nbytes, 4096):
        chunk = bitmap[at:min(at + 4096, nbytes)]
        if chunk == zero[:len(chunk)]:   # fast path: no page present in these 32768 pages
            if start is not None:
                runs.append((start, at * 8 - start))
                start = None
            continue
        for j, byte in enumerate(chunk):
            for bit in range(8):
                i = (at + j) * 8 + bit
                if i >= pages:
                    break
                if byte >> bit & 1:
                    if start is None:
                        start = i
                elif start is not None:
                    runs.append((start, i - start))
                    start = None
    if start is not None:
        runs.append((start, pages - start))
    return runs


def merge_runs(runs, gap=32):
    """RUNS (first page, count) with gaps of at most GAP pages joined (fewer dd calls; the joined clear pages are copied as they are)."""
    out = []
    for first, count in runs:
        if out and first - (out[-1][0] + out[-1][1]) <= gap:
            out[-1] = (out[-1][0], first + count - out[-1][0])
        else:
            out.append((first, count))
    return out


def entry_uses_rootfs(entry):
    """Why a unixnu.toml entry (a dict) would use linux_rootfs, or None. NativeUfs mounts its root from linux_rootfs unless
    native-ufs-root-part names another partition, and the Data store lives on the root partition (store_args_of), so an entry that
    mounts a UFS root or opens a store without native-ufs-root-part uses linux_rootfs as much as one that names it."""
    if entry.get('type') != 'xnu':
        return None
    args = entry.get('args', '').split()
    named = dict(x.split('=', 1) for x in args if '=' in x)
    if LEGACY_ROOT_PART in (named.get('native-ufs-root-part'), named.get('data-store-part')):
        return 'names linux_rootfs'
    root = root_part_of(args)
    if named.get('native-ufs-root', '0') not in ('0', '') and root == LEGACY_ROOT_PART:
        return 'mounts its UFS root from linux_rootfs (no native-ufs-root-part)'
    if named.get('data-persist', '0') != '0' and named.get('data-store-part', root) == LEGACY_ROOT_PART:
        return 'opens a Data store on linux_rootfs (no native-ufs-root-part)'
    return None


def check_store_size(seed, args=(), *, bounds=None, esp_first=ESP_FIRST):
    """SystemExit when SEED (seed_info) would put its store window somewhere else than the installed store's. A store on linux_data
    (ARGS: native-ufs-root-part=linux_data, the 27.3 line) is not the installed one: any size, but only bound to its window
    (data-store-lba = k273_store_first(seed)), so it can never open another place."""
    args = tuple(args)
    try:
        shared_part_of(args)
        if pool_only_args(args):
            pool_store(args, seed, bounds=bounds, esp_first=esp_first)
            return
        if bounds is not None:
            raise ValueError('custom store partition bounds require pool-only')
    except ValueError as exc:
        raise SystemExit(str(exc)) from None
    if phase_a_partition_args(args):
        try:
            check_phase_a_args(args, seed, boot_entry=False)
        except ValueError as exc:
            raise SystemExit(str(exc)) from None
        return
    part, lba = store_args_of(args)
    if part == 'linux_data':
        if lba != k273_store_first(seed):
            raise SystemExit(f'a Data store on linux_data needs data-store-lba={k273_store_first(seed)} (its window for this '
                             f'{seed["logical_bytes"]}-byte seed), not {lba}: the binding keeps it from opening any other place')
        return
    if part != 'linux_rootfs':
        raise SystemExit(f'native-ufs-root-part={part}: no Data store layout is known there')
    if lba is not None:
        raise SystemExit('data-store-lba on linux_rootfs: the installed store is unbound (docs/data-store.md)')
    if seed['pages'] != INSTALLED_STORE_PAGES and os.environ.get('PIANO_DATA_STORE_RELAYOUT') != '1':
        raise SystemExit(f'this seed is {seed["logical_bytes"]} bytes ({seed["pages"]} pages), the installed store {INSTALLED_STORE_PAGES} '
                         'pages: its store window would start elsewhere, inside the installed store, and a first boot with '
                         'data-persist=2 would initialise it over the owner\'s pages (the store guard cannot see that). '
                         'data-persist=0, or PIANO_DATA_STORE_RELAYOUT=1 for a deliberate re-layout (docs/data-store.md section 8)')


# The M5 durability scratch store (docs/tools/durability.md, "Store and boot preflight"): a disposable bound Data window in the unused
# tail of linux_rootfs, for RAM qualification images only. check_store_size above keeps refusing any bound window on linux_rootfs;
# build-ram-images.py takes this path instead only with PIANO_SCRATCH_PLAN (a plan confirmed against a fresh maintenance map).
SCRATCH_KC_STRINGS = (b'data-store-lba', b'data-store-part', b'data-store-replace', b'piano-durability', b'data-store-write-back',
                      b'data-store-queue', b'data-store-concurrent')


def scratch_window(plan):
    """(first LBA, blocks) of the only window a scratch plan allows; SystemExit otherwise. The same rules as
    tooling/native/piano-durability/run_durability.py scratch_window: extents [first, count] in 4 KiB blocks, the window
    W = 1 + ceil(P / 32768) + P at partition end - 256 * reserve_mib - W, inside the approved interval, which starts after the root
    image and its 1024-block guard; clear of every protected extent."""
    def extent(name, value):
        if not (isinstance(value, list) and len(value) == 2 and all(type(x) is int for x in value) and
                0 < value[0] < value[0] + value[1] <= 0xFFFFFFFF):
            raise SystemExit(f'scratch plan: invalid {name} extent {value}')
        return value[0], value[0] + value[1]

    if not isinstance(plan, dict):
        raise SystemExit('scratch plan: not an object')
    part_first, part_end = extent('linux_rootfs', plan.get('linux_rootfs'))
    approved_first, approved_end = extent('approved', plan.get('approved'))
    root, pages, reserve = (plan.get(k) for k in ('root_blocks', 'seed_pages', 'reserve_mib'))
    if not (all(type(x) is int and x > 0 for x in (root, pages, reserve)) and 288 <= reserve <= 16384):
        raise SystemExit('scratch plan: invalid root_blocks, seed_pages or reserve_mib')
    protected = plan.get('protected')
    if not isinstance(protected, list) or not protected:
        raise SystemExit('scratch plan: no protected extents (the owner store must be one)')
    size = store_blocks(pages)
    end = part_end - reserve * 256
    start = end - size
    if not part_first + root + 1024 <= approved_first <= start < end <= approved_end <= part_end:
        raise SystemExit(f'scratch plan: the window {start}+{size} does not fit the approved interval {plan["approved"]} after the '
                         f'root ({root} blocks + 1024) inside linux_rootfs {plan["linux_rootfs"]}')
    for value in protected:
        lo, hi = extent('protected', value)
        if not (end <= lo or hi <= start):
            raise SystemExit(f'scratch plan: the window {start}+{size} overlaps the protected extent {value}')
    return start, size


def installed_store(out=None):
    """The installed ESP's Data store (its build record's "store": partition, first_lba, blocks), from OUT/installed.json and the
    record beside it; None when unknown."""
    base = Path(out or os.environ.get('PIANO_PERSIST_OUT', DEVICE / 'out/persistent'))
    try:
        name = json.loads((base / 'installed.json').read_text())['image']
        return json.loads((base / (Path(name).stem + '.json')).read_text()).get('store')
    except (OSError, ValueError, KeyError):
        return None


def check_scratch_plan(path, seed, args, kc, out=None):
    """The record of a RAM image's scratch store, or SystemExit. PATH: the plan JSON (status CONFIRMED by the M5 confirm-map step
    against a fresh maintenance map); SEED: seed_info of the image's seed; ARGS: the image's kernel arguments; KC: its collection.
    Refused unless: the window is scratch_window's; the seed is the plan's pinned seed (page count and identity) and not the
    installed store's; the arguments bind exactly that window (native-ufs-root=1, root and store on linux_rootfs, data-store-lba,
    log-reserve = reserve_mib, log off, data-persist=2, data-store-concurrent=1|2, piano-durability=1, a piano-reset-after deadline
    to the bootloader) with no data-store-replace / -flatten / sheng-data-reset; the installed store is known and lies inside one
    protected extent; the collection knows the binding and the M5 switches."""
    path = Path(path)
    try:
        raw = path.read_bytes()
        plan = json.loads(raw)
    except (OSError, ValueError) as e:
        raise SystemExit(f'PIANO_SCRATCH_PLAN={path}: {e}')
    if not isinstance(plan, dict):
        raise SystemExit('scratch plan: not an object')
    if plan.get('status') != 'CONFIRMED':
        raise SystemExit(f'PIANO_SCRATCH_PLAN={path.name}: status {plan.get("status")!r}, not CONFIRMED (confirm-map.py on a fresh '
                         'maintenance map first)')
    start, size = scratch_window(plan)
    if plan.get('window') not in (None, [start, size]):
        raise SystemExit(f'scratch plan: its recorded window {plan.get("window")} is not the computed {start}+{size}')
    want = (plan.get('seed') or {}).get('identity_sha256')
    if seed['pages'] != plan['seed_pages'] or seed['identity_sha256'] != want:
        raise SystemExit(f'scratch plan: the image\'s seed ({seed["pages"]} pages, {seed["identity_sha256"][:16]}) is not the plan\'s '
                         f'({plan["seed_pages"]} pages, {str(want)[:16]})')
    installed, _ = installed_seed(out)
    if installed and seed['identity_sha256'].startswith(installed.lower()[:64]):
        raise SystemExit('scratch plan: the seed is the installed store\'s seed: a scratch store needs its own seed')
    need = {'data-persist': '2', 'native-ufs-root': '1', 'native-ufs-root-part': 'linux_rootfs', 'data-store-part': 'linux_rootfs',
            'data-store-lba': str(start), 'log-reserve': str(plan['reserve_mib']),
            'piano-durability': '1', 'piano-reset-to': 'bootloader'}
    checked = need.keys() | {'log', 'data-store-concurrent', 'piano-reset-after', 'data-store-write-back', 'data-store-queue'}
    forbidden = {'data-store-replace', 'data-store-flatten', 'sheng-data-reset'}
    named = {}
    for arg in args:
        key, sep, value = arg.partition('=')
        if key in forbidden:
            raise SystemExit(f'scratch plan: {key} is refused on a scratch store')
        if key in checked:
            if key in named or not sep:
                raise SystemExit(f'scratch plan: {key} must have a single explicit value')
            named[key] = value
    wrong = {k: named.get(k) for k, v in need.items() if named.get(k) != v}
    if wrong:
        raise SystemExit(f'scratch plan: the arguments must bind the window: {", ".join(f"{k}={need[k]} (has {v})" for k, v in wrong.items())}')
    # 1 starts concurrent before Data mounts; 2 (the daily line's) arms the switch and starts serial: the qualification turns
    # machdep.piano_data_concurrent on at run time before it measures (the durability tool refuses anything but mode=concurrent)
    if named.get('data-store-concurrent') not in ('1', '2'):
        raise SystemExit(f'scratch plan: data-store-concurrent=1 or =2 (has {named.get("data-store-concurrent")})')
    if named.get('log', '0') != '0':
        raise SystemExit('scratch plan: log must stay off (log=0): the log writes inside the reserve')
    if not re.fullmatch(r'[1-9][0-9]{0,4}', named.get('piano-reset-after', '')):
        raise SystemExit('scratch plan: piano-reset-after=N (the direct PSCI reset deadline) is required')
    owner = installed_store(out)
    if (not isinstance(owner, dict) or owner.get('partition') != 'linux_data' or
            any(type(owner.get(k)) is not int or owner[k] <= 0 for k in ('first_lba', 'blocks'))):
        raise SystemExit('scratch plan: the installed store is unknown (PIANO_PERSIST_OUT with installed.json and its ESP record)')
    lo, hi = owner['first_lba'], owner['first_lba'] + owner['blocks']
    if not any(p[0] <= lo and hi <= p[0] + p[1] for p in plan['protected']):
        raise SystemExit(f'scratch plan: the installed store {lo}+{owner["blocks"]} is not inside a protected extent')
    if not (start + size <= lo or hi <= start):
        raise SystemExit('scratch plan: the window overlaps the installed store')
    blob = Path(kc).read_bytes()
    missing = [s.decode() for s in SCRATCH_KC_STRINGS if s not in blob]
    if missing:
        raise SystemExit(f'{kc}: the collection lacks {", ".join(missing)} (the scratch binding and the M5 switches)')
    return {'plan': str(path), 'plan_sha256': hashlib.sha256(raw).hexdigest(), 'partition': 'linux_rootfs', 'window': [start, size],
            'reserve_mib': plan['reserve_mib'], 'seed_identity': seed['identity_sha256'], 'seed_pages': seed['pages'],
            'owner_store': [lo, owner['blocks']], 'protected': plan['protected'], 'confirmed_by': plan.get('confirmed_by')}


def store_header(raw):
    """Block 0 of a Data store window (PersistOverlay.h; at least its first 128 bytes): the version 1 header and the UniXNU-piano
    extension. state: 'blank' (no SHNGDATA), 'damaged' (version, size or CRC), 'valid'. A self-contained store (data-store-flatten)
    holds every page of its seed: NativeRamBlock uses it with any seed of its page count."""
    raw = bytes(raw)
    if raw[:8] != b'SHNGDATA':
        return {'state': 'blank', 'magic': raw[:8].decode(errors='replace')}
    version, header_bytes, pages = struct.unpack_from('<IIQ', raw, 8)
    generation, crc = struct.unpack_from('<II', raw, 56)
    if version != 1 or header_bytes != 64 or zlib.crc32(raw[:60]) & 0xffffffff != crc:
        return {'state': 'damaged', 'magic': 'SHNGDATA'}
    info = {'state': 'valid', 'magic': 'SHNGDATA', 'pages': pages, 'identity': raw[24:56].hex(), 'generation': generation,
            'flags': 0, 'self_contained': False, 'flattened': 0}
    if len(raw) >= 128 and raw[64:72] == b'SHNGEXT1' and \
            struct.unpack_from('<I', raw, 124)[0] == zlib.crc32(raw[64:124], zlib.crc32(raw[:60])) & 0xffffffff:
        flags, = struct.unpack_from('<I', raw, 72)
        info.update(flags=flags, self_contained=bool(flags & SELF_CONTAINED), flattened=struct.unpack_from('<Q', raw, 80)[0])
        if flags & BOUND:
            info['bound_lba'] = struct.unpack_from('<Q', raw, 88)[0]
    return info


def store_usable(header, seed):
    """Does NativeRamBlock (with the store guard) resume this store with SEED (seed_info)? Else it keeps it (another seed's store,
    Data volatile) or, for a blank or damaged window, starts a new one."""
    return header.get('state') == 'valid' and header.get('pages') == seed['pages'] and \
        (header.get('identity') == seed['identity_sha256'] or header.get('self_contained', False))


def piano_env(serial=None):
    """~/.config/piano/env as a dict, with SERIAL also ~/.config/piano/<serial>/env (the unit's file wins over the shared
    one; MULTICONFIG.md §4.3), and the PIANO_* variables of the environment on top (they win over both)."""
    env = {}
    paths = [Path.home() / '.config/piano/env']
    if serial:
        paths.append(Path.home() / '.config/piano' / str(serial) / 'env')
    for path in paths:
        if path.is_file():
            for line in path.read_text().splitlines():
                if '=' in line and not line.lstrip().startswith('#'):
                    k, v = line.split('=', 1)
                    value = v.strip()
                    if len(value) >= 2 and value[0] == value[-1] and value[0] in ('"', "'"):
                        value = value[1:-1]
                    env[k.strip().removeprefix('export ').strip()] = value
    env.update({k: v for k, v in os.environ.items() if k.startswith('PIANO_')})
    return env


def partition_backup():
    """The local partition backup of 2026-11-10 (its sde/<n>-<name>.img.zst images): PIANO_PARTITION_BACKUP from the environment or
    ~/.config/piano/env; no committed file names it."""
    value = piano_env().get('PIANO_PARTITION_BACKUP')
    if not value:
        raise SystemExit('PIANO_PARTITION_BACKUP is not set (environment or ~/.config/piano/env): the directory of the 2026-11-10 '
                         'partition backup, with its sde/*.img.zst images')
    return Path(os.path.expanduser(value))


def installed_seed(out=None):
    """The seed identity of the installed ESP (what the tablet's Data store was made for), as (hex or None, where it came from).
    PIANO_INSTALLED_SEED (environment or ~/.config/piano/env): the identity (at least 8 hex digits), or an ESP build record (.json); else
    OUT/installed.json (tooling/persist/maint-session.py writes it with every ESP it installs), OUT = out/persistent of this checkout."""
    value = piano_env().get('PIANO_INSTALLED_SEED', '').strip()
    if value:
        if value.endswith('.json'):
            path = Path(value).expanduser()
            if not path.is_file():
                raise SystemExit(f'PIANO_INSTALLED_SEED={value}: no such ESP record')
            return json.loads(path.read_text())['seed']['identity_sha256'], f'PIANO_INSTALLED_SEED ({path.name})'
        if not re.fullmatch(r'[0-9a-fA-F]{8,64}', value):
            raise SystemExit(f'PIANO_INSTALLED_SEED={value}: the seed identity (8 to 64 hex digits) or an ESP record (.json)')
        return value.lower(), 'PIANO_INSTALLED_SEED'
    record = Path(out or os.environ.get('PIANO_PERSIST_OUT', DEVICE / 'out/persistent')) / 'installed.json'
    if record.is_file():
        seed = (json.loads(record.read_text()).get('seed') or {}).get('identity_sha256')
        if seed:
            return seed, f'{record.parent.name}/installed.json'
    return None, 'unknown (set PIANO_INSTALLED_SEED in ~/.config/piano/env)'


def installed_trust(out=None):
    """The trust cache file the installed ESP was built with, when its build record says (PIANO_INSTALLED_SEED=<record>.json, or
    OUT/installed.json) and the file is still there; else None."""
    value = piano_env().get('PIANO_INSTALLED_SEED', '').strip()
    record = Path(value).expanduser() if value.endswith('.json') else \
        Path(out or os.environ.get('PIANO_PERSIST_OUT', DEVICE / 'out/persistent')) / 'installed.json'
    if not record.is_file():
        return None
    path = ((json.loads(record.read_text()).get('inputs') or {}).get('trust') or {}).get('path')
    return Path(path) if path and Path(path).is_file() else None


def base_dir():
    """Where the pinned bases live (tooling/persist/base-seed.py, docs/data-store.md section 9): PIANO_BASE_DIR (environment or
    ~/.config/piano/env), else out/base of this checkout. One directory per base, named by its identity's first 16 hex digits."""
    value = piano_env().get('PIANO_BASE_DIR', '').strip()
    return Path(os.path.expanduser(value)) if value else DEVICE / 'out/base'


def pinned_base(identity=None):
    """The pinned base whose identity starts with IDENTITY (default: the installed seed, installed_seed()): a dict with 'seed' and
    'trust' (paths), 'record' (its base.json) and 'dir'. Both files are checked against the record (sha256) and the seed's identity is
    computed again, so a base that changed since it was pinned is refused. SystemExit when there is none, or more than one."""
    if identity is None:
        identity, source = installed_seed()
        if not identity:
            raise SystemExit(f'the installed seed is unknown ({source}): no base to take (base-seed.py pin --expect HEX)')
    identity = identity.lower()
    root = base_dir()
    found = sorted(d for d in root.glob('*') if (d / 'base.json').is_file() and
                   json.loads((d / 'base.json').read_text())['identity_sha256'].startswith(identity)) if root.is_dir() else []
    if not found:
        raise SystemExit(f'no pinned base for seed {identity[:16]} in {root}: pin it from the installed ESP image first '
                         '(python3 tooling/persist/base-seed.py pin --esp <the installed ESP image>)')
    if len(found) > 1:
        raise SystemExit(f'{len(found)} pinned bases start with {identity}: give more hex digits')
    d = found[0]
    record = json.loads((d / 'base.json').read_text())
    seed, trust = d / 'scratch-data.img', d / 'kernel.macho.trustcache'
    for path, want in ((seed, record['seed']['file_sha256']), (trust, record['trust']['sha256'])):
        if not path.is_file() or sha(path) != want:
            raise SystemExit(f'{path}: not the file pinned as base {record["identity_sha256"][:16]} (sha256 differs or missing)')
    if seed_info(seed)['identity_sha256'] != record['identity_sha256']:
        raise SystemExit(f'{seed}: its identity is no longer {record["identity_sha256"][:16]}')
    return {'seed': seed, 'trust': trust, 'record': record, 'dir': d}


def trust_hashes(path):
    """The CDHashes of a trust cache bundle (count, offsets, version 2 modules: uuid, count, 20-byte hash + 4 bytes per entry)."""
    data = path if isinstance(path, bytes) else Path(path).read_bytes()
    count, = struct.unpack_from('<I', data)
    hashes = set()
    for offset in struct.unpack_from(f'<{count}I', data, 4):
        version, = struct.unpack_from('<I', data, offset)
        if version != 2:
            raise SystemExit(f'expected a version 2 trust cache module, found version {version}')
        entries, = struct.unpack_from('<I', data, offset + 20)
        hashes.update(data[offset + 24 + 24 * k:offset + 44 + 24 * k] for k in range(entries))
    return hashes


def same_seed(identity, installed):
    """INSTALLED may be a prefix (at least 8 hex digits) of the full identity."""
    return bool(installed) and identity.lower().startswith(installed.lower())


def kc_has_store_guard(kc):
    """Does this kernel collection's NativeRamBlock keep another seed's store (docs/data-store.md)? Earlier ones replace it."""
    return b'data-store-replace' in Path(kc).read_bytes()


def kc_has_derived_store(kc):
    """Does this kernel collection derive macos_data and data-store-lba from the GPT (args governance step 2, 2026-12-01)?"""
    data = Path(kc).read_bytes()
    return b'(data-store-lba source=%s)' in data and b'macos_data' in data


_kc_spec = importlib.util.spec_from_file_location('check_kc_output', DEVICE / 'tooling/kc/check-kc-output.py')
_kc_checker = importlib.util.module_from_spec(_kc_spec)
_kc_spec.loader.exec_module(_kc_checker)


def check_kc(source, *, name=None):
    """Apply the same Mach-O and XML checks to builder inputs and extracted payloads."""
    try:
        with (io.BytesIO(source) if isinstance(source, bytes) else Path(source).open('rb')) as stream:
            _kc_checker.validate_kc(stream)
    except (ValueError, OSError) as exc:
        raise ValueError(f'{name or source}: KC validation failed: {exc}') from None


def require_kc(path):
    try:
        check_kc(path)
    except ValueError as exc:
        raise SystemExit(str(exc)) from None


def ubuntu_esp_payloads(entry, files, record=None):
    """Validate and return the three payload paths for a configured Ubuntu EFI-stub entry."""
    line = entry.get('args', '')
    args = line.split()
    if (entry.get('type') != 'linux' or [x for x in args if x.startswith('root=')] != ['root=PARTLABEL=linux_rootfs'] or
            any(not ' ' <= char <= '~' or char in '"\\' for char in line) or
            any(x.startswith(('native-ufs-', 'data-store-', 'data-persist', 'piano.boot=')) or x == 'bootconfig' for x in args)):
        raise ValueError('Ubuntu requires a Linux entry with root=PARTLABEL=linux_rootfs and EFI boot arguments')
    paths = {}
    for role, key in (('kernel', 'path'), ('initrd', 'initrd'), ('dtb', 'dtb')):
        path = entry.get(key, '')
        if not re.fullmatch(r'Payloads/ubuntu(?:-[A-Za-z0-9_.-]+)?/[A-Za-z0-9_.-]+', path) or path.split('/')[-1] in ('.', '..'):
            raise ValueError(f'Ubuntu has an invalid {role} payload path')
        full = 'EFI/UniXNU/' + path
        if not files.get(full):
            raise ValueError(f'Ubuntu is missing {role} payload {path}')
        if record is not None and (record.get('files') or {}).get(full) != hashlib.sha256(files[full]).hexdigest():
            raise ValueError(f'Ubuntu {role} payload differs from the build record')
        paths[role] = full
    if len(set(paths.values())) != len(paths):
        raise ValueError('Ubuntu payload paths must be distinct')
    kernel = files[paths['kernel']]
    pe = struct.unpack_from('<I', kernel, 0x3c)[0] if len(kernel) >= 0x40 else 0
    if kernel[:2] != b'MZ' or pe < 0x40 or kernel[pe:pe + 6] != b'PE\0\0\x64\xaa':
        raise ValueError('Ubuntu kernel is not an AArch64 PE/COFF image')
    dtb = files[paths['dtb']]
    if len(dtb) < 40 or dtb[:4] != b'\xd0\x0d\xfe\xed' or not 40 <= struct.unpack_from('>I', dtb, 4)[0] <= len(dtb):
        raise ValueError('Ubuntu DTB has an invalid FDT header')
    return paths


def load_ubuntu_dir(src):
    """Read the Ubuntu EFI-stub payload and its optional command line."""
    entry = {'id': 'ubuntu', 'title': 'Ubuntu', 'type': 'linux'}
    files = {}
    for key, names in (('path', ('Image',)), ('initrd', ('initrd.zst', 'initrd.img')), ('dtb', ('piano-boot.dtb', 'piano.dtb'))):
        name = next((name for name in names if (src / name).is_file()), names[0])
        entry[key] = 'Payloads/ubuntu/' + name
        files['EFI/UniXNU/' + entry[key]] = (src / name).read_bytes()
    cmdline = src / 'cmdline.txt'
    entry['args'] = cmdline.read_text().strip() if cmdline.is_file() else (
        'root=PARTLABEL=linux_rootfs rootfstype=ext4 rw rootwait msm.separate_gpu_kms=0 systemd.gpt_auto=0')
    ubuntu_esp_payloads(entry, files)
    return entry, files


def check_phase_a_esp(entries, default, files, record):
    seed = (record or {}).get('seed') or {}
    store = (record or {}).get('store') or {}
    if (store.get('partition') != MACOS_DATA_PART or type(store.get('first_lba')) is not int or
            type(seed.get('store_blocks')) is not int or seed['store_blocks'] <= 0 or store.get('blocks') != seed['store_blocks']):
        raise ValueError('Phase A ESP requires a macos_data store record matching its seed')
    ba = ram_images().boot_args_module()
    for entry in entries.values():
        if entry['type'] != 'xnu':
            continue
        path = 'EFI/UniXNU/' + entry['path']
        line = entry.get('args', '')
        merged, status = ba.merged(line, files[path + '.adt'])
        if status not in ('appended', 'none', 'off'):
            raise ValueError(f'{entry["id"]}: invalid ADT boot arguments ({status})')
        args = merged.split()
        if pool_only_args(args):
            continue
        active = any(key in (*PARTITION_ARGS, 'data-store-lba') or
                     (key in ('native-ufs-root', 'data-persist', 'native-ufs-pool-only', 'native-ufs-probe') and value != '0')
                     for key, _, value in (word.partition('=') for word in args))
        if entry['id'] == 'fastboot' and active:
            raise ValueError('Phase A fastboot entry has NativeUfs root or Data store arguments')
        if entry['id'] in (default, 'macos-rollback') or active:
            if check_phase_a_args(line.split(), seed) != store['first_lba'] or check_phase_a_args(args, seed) != store['first_lba']:
                raise ValueError(f'{entry["id"]}: Phase A Data store LBA differs from the build record')
            if b'macos_data\0' not in files[path]:
                raise ValueError(f'{entry["id"]}: kernel collection lacks NativeUfs macos_data support')
    if entries[default]['type'] != 'xnu':
        raise ValueError('Phase A ESP requires an XNU default')


def check_pool_shared_esp(entries, default, files, record):
    """Validate pool-only and Shared selections in the loader line and effective ADT arguments."""
    store = (record or {}).get('store') or {}
    if store.get('resume_only') and entries[default]['type'] != 'xnu':
        raise ValueError('pool-only store record requires a pool-only XNU default')
    esp_first = ((record or {}).get('partition') or {}).get('first_lba', ESP_FIRST)
    bounds = (store.get('partition_first_lba'), store.get('partition_last_lba'))
    ba = None
    for entry in entries.values():
        if entry['type'] != 'xnu':
            continue
        path = 'EFI/UniXNU/' + entry['path']
        line = entry.get('args', '')
        adt = files.get(path + '.adt', b'')
        markers = (b'native-ufs-pool-only', b'native-ufs-shared-part')
        relevant = (store.get('resume_only') or any(m in adt or m.decode() in line for m in markers))
        if not relevant:
            continue
        ba = ba or ram_images().boot_args_module()
        merged, status = ba.merged(line, adt)
        if status not in ('appended', 'none', 'off'):
            raise ValueError(f'{entry["id"]}: invalid ADT boot arguments ({status})')
        args = merged.split()
        shared = shared_part_of(args)
        if shared or pool_only_args(args):
            if entry['id'] == 'fastboot':
                raise ValueError('fastboot entry has pool-only or Shared boot arguments')
            if shared != shared_part_of(line.split()):
                raise ValueError(f'{entry["id"]}: Shared selection must be in the loader line')
            named = dict(word.split('=', 1) for word in args if '=' in word)
            if shared and (named.get('native-ufs-root') != '1' or named.get('native-ufs-probe', '0') != '0' or
                           b'native-ufs-shared-part\0' not in files[path]):
                raise ValueError(f'{entry["id"]}: Shared requires NativeUfs root mode and a KC with Shared support')
        if pool_only_args(args):
            if not store.get('resume_only'):
                raise ValueError(f'{entry["id"]}: pool-only requires a resume-only store record')
            if (b'native-ufs-pool-only\0' not in files[path] or
                    b'NativeRamBlock: pool-only refused:' not in files[path]):
                raise ValueError(f'{entry["id"]}: KC lacks NativeUfs pool-only or NativeRamBlock resume-only support')
            payload = files.get('EFI/UniXNU/' + entry.get('initrd', ''))
            if not payload:
                raise ValueError(f'{entry["id"]}: pool-only requires a packed Data seed')
            seed = seed_info(payload)
            if seed['identity_sha256'] != ((record or {}).get('seed') or {}).get('identity_sha256'):
                raise ValueError(f'{entry["id"]}: pool-only seed differs from the build record')
            for selection in (line.split(), args):
                # args governance step 2 (2026-12-01): the derived line omits data-store-part / data-store-lba
                # (the kext re-derives them from the GPT). Their effective values are the build record's store
                # (value-equality proven at build time): stand them in so the geometry check sees the same store.
                words = list(selection)
                names = {word.split('=', 1)[0] for word in words if '=' in word}
                if 'data-store-part' not in names and store.get('partition'):
                    words.append(f'data-store-part={store["partition"]}')
                if 'data-store-lba' not in names and store.get('first_lba') is not None:
                    words.append(f'data-store-lba={store["first_lba"]}')
                selected = pool_store(words, seed, bounds=bounds, esp_first=esp_first)
                if any(store.get(key) != value for key, value in selected.items()):
                    raise ValueError(f'{entry["id"]}: pool-only Data geometry differs from the build record')
        elif entry['id'] == default and store.get('resume_only'):
            raise ValueError('pool-only store record requires a pool-only XNU default')


def check_esp_payloads(files, record=None):
    """Check every bootable KC and every packaged kernel.macho. Return the largest ADT window."""
    root = 'EFI/UniXNU/'
    menu = toml_loads(files[root + 'unixnu.toml'].decode())
    entries = {entry['id']: entry for entry in menu['entry']}
    if len(entries) != len(menu['entry']) or menu['boot']['default'] not in entries:
        raise ValueError('ESP boot menu has duplicate IDs or an unknown default')
    if record and (menu['boot']['default'] != record['default'] or any(
            entries.get(name, {}).get('args') != line for name, line in (record.get('cmdlines') or {}).items())):
        raise ValueError('ESP menu default or command lines differ from the build record')
    default = entries[menu['boot']['default']]
    phase_a = not pool_only_args(default.get('args', '').split()) and (is_phase_a(record) or any(
        e['type'] == 'xnu' and phase_a_partition_args(e.get('args', '').split()) for e in entries.values()))
    ubuntu = entries.get('ubuntu')
    if ubuntu is not None and (phase_a or ubuntu.get('type') == 'linux'):
        ubuntu_esp_payloads(ubuntu, files, record)
    elif (record or {}).get('ubuntu'):
        raise ValueError('ESP menu is missing the recorded Ubuntu Linux entry')
    paths = {path for path in files if path.rsplit('/', 1)[-1].lower() == 'kernel.macho'}
    adts = set()
    for entry in entries.values():
        if entry['type'] != 'xnu':
            continue
        path = root + entry['path']
        if not path.startswith(root + 'Payloads/') or any(part in ('', '.', '..') for part in path.split('/')) or '\\' in path:
            raise ValueError('invalid ESP kernel path')
        paths.add(path)
        adts.add(path + '.adt')
    if not adts:
        raise ValueError('ESP boot menu has no XNU entry')
    for path in sorted(paths):
        check_kc(files[path], name=path)
    if phase_a:
        check_phase_a_esp(entries, menu['boot']['default'], files, record)
    check_pool_shared_esp(entries, menu['boot']['default'], files, record)
    windows = [adt_ram_window(files[path]) if path in files else None for path in adts]
    return max(window if window is not None else 256 * (1 << 20) for window in windows)


# ---------------------------------------------------------------------------------------------------------------------------
# FAT32 reader (independent of mtools, which wrote the image): BPB checks as EDK2's FatPkg (EnhancedFatDxe/Init.c FatCheckVolume)
# makes them, then every file through its cluster chain.

def esp_hiddsec(value):
    try:
        first = int(value, 0)
    except ValueError:
        raise argparse.ArgumentTypeError('expected an ESP start LBA') from None
    if not LUN0_FIRST_UNPROTECTED <= first <= DATA_LAST + 1 - ESP_BLOCKS:
        raise argparse.ArgumentTypeError('ESP must fit in LUN 0 after the protected partitions')
    return first


def esp_partition(first, blocks=ESP_BLOCKS):
    dd = (f'bs=1M seek={first // 256} count={blocks // 256}' if first % 256 == 0 and blocks % 256 == 0 else
          f'bs=4096 seek={first} count={blocks}')
    return {'lun': 0, 'index': ESP_INDEX + 1, 'first_lba': first, 'blocks': blocks, 'dd': dd}


def set_esp_hiddsec(image, first):
    """Set BPB_HiddSec in the 4 KiB ESP's primary and alternate boot sectors."""
    with Path(image).open('r+b') as stream:
        for lba in (0, 6):
            stream.seek(lba * LBA)
            boot = stream.read(512)
            if len(boot) != 512 or boot[510:512] != b'\x55\xaa' or struct.unpack_from('<H', boot, 11)[0] != LBA:
                raise ValueError(f'ESP boot sector {lba} is invalid')
            if lba == 0 and struct.unpack_from('<H', boot, 50)[0] != 6:
                raise ValueError('ESP must record its backup boot sector at LBA 6')
        for lba in (0, 6):
            stream.seek(lba * LBA + 28)
            stream.write(struct.pack('<I', first))


def fat32_read(image, *, expected_sha=None):
    if isinstance(image, (bytes, bytearray)):
        return _fat32_read(image)
    with Path(image).open('rb') as stream:
        if os.fstat(stream.fileno()).st_size < 512:
            return {'files': {}, 'problems': ['truncated FAT32 boot sector']}
        with mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as data:
            if expected_sha is not None and hashlib.sha256(data).hexdigest() != expected_sha:
                raise ValueError('ESP image SHA-256 differs from its record')
            return _fat32_read(data)


def _fat32_read(data):
    bs = data[:512]
    if len(bs) != 512:
        return {'files': {}, 'problems': ['truncated FAT32 boot sector']}
    (sector, spc, reserved, nfats, root_entries, small, media, fat16_len, _spt, _heads, hidden, big,
     fat_len, ext_flags, fs_version, root_cluster, fsinfo, backup) = struct.unpack_from('<HBHBHHBHHHIIIHHIHH', bs, 11)
    problems = []
    if bs[510:512] != b'\x55\xaa':
        problems.append('boot sector signature')
    if sector & (sector - 1) or not 512 <= sector <= 4096:
        problems.append(f'sector size {sector}')
    if spc & (spc - 1) or not spc:
        problems.append(f'sectors per cluster {spc}')
    if not reserved or not nfats or not fat_len:
        problems.append('missing reserved sectors or FAT')
    if not 0 < fsinfo < reserved:
        problems.append('FSInfo lies outside the reserved sectors')
    if fat16_len or root_entries or fs_version or ext_flags & 0x80 or media < 0xf8:
        problems.append('not a mirrored FAT32 EDK2 mounts (FsVersion 0, ExtendedFlags bit 7 clear, media >= 0xf8)')
    sectors = small or big
    first_data = reserved + nfats * fat_len
    if first_data >= sectors or sectors * sector > len(data):
        problems.append('FAT32 layout exceeds the image or leaves no data sectors')
    if problems:
        return {'files': {}, 'problems': problems}
    if backup:
        if backup >= reserved:
            problems.append('backup boot sector lies outside the reserved sectors')
        else:
            boot_copy = data[backup * sector:backup * sector + 512]
            if boot_copy[510:512] != b'\x55\xaa' or struct.unpack_from('<I', boot_copy, 28)[0] != hidden:
                problems.append('backup boot sector signature or hidden sectors differ')
    clusters = (sectors - first_data) // spc
    if clusters < 65525:
        problems.append(f'{clusters} clusters: too few for FAT32')
    if fat_len * sector // 4 < clusters + 2:
        problems.append('FAT shorter than the cluster count')
    if not 2 <= root_cluster < clusters + 2:
        problems.append('root cluster outside the data region')
    if problems:
        return {'files': {}, 'problems': problems}
    info = data[fsinfo * sector:fsinfo * sector + 512]
    if info[:4] != b'RRaA' or info[484:488] != b'rrAa' or info[508:512] != b'\x00\x00\x55\xaa':
        problems.append('FSInfo signatures')
    fats = [data[(reserved + i * fat_len) * sector:(reserved + (i + 1) * fat_len) * sector] for i in range(nfats)]
    if any(f != fats[0] for f in fats[1:]):
        problems.append('FAT copies differ')
    fat = fats[0]
    csize = sector * spc

    allocated = set()

    def chain(first):
        out, c, seen = [], first, set()
        while True:
            if c in seen or c in allocated or not 2 <= c < min(clusters + 2, 0x0ffffff0):
                problems.append(f'bad cluster chain at {c}')
                break
            seen.add(c)
            out.append(c)
            c = struct.unpack_from('<I', fat, c * 4)[0] & 0x0fffffff
            if c >= 0x0ffffff8:
                break
        allocated.update(seen)
        return out

    def read(first, size=None):
        blob = b''.join(data[(first_data + (c - 2) * spc) * sector:(first_data + (c - 1) * spc) * sector] for c in chain(first))
        return blob if size is None else blob[:size]

    files, label, directories, used_names = {}, None, set(), set()

    def walk(cluster, prefix, depth=0):
        nonlocal label
        if cluster in directories or depth > 64:
            problems.append(f'repeated or deeply nested directory at cluster {cluster}')
            return
        directories.add(cluster)
        raw, lfn = read(cluster), []
        aliases = set()
        for off in range(0, len(raw), 32):
            e = raw[off:off + 32]
            if e[0] == 0:
                if lfn:
                    problems.append(f'{prefix}orphaned FAT long name')
                break
            if e[0] == 0xe5:
                lfn = []
                continue
            if e[11] == 0x0f:
                lfn.append(e)
                continue
            # a short name's case flags (byte 12: 0x08 base, 0x10 extension in lower case), as EDK2 FatPkg's
            # FatGetFileNameViaCaseFlag reads them: mtools stores a lower-case 8.3 name ("firmware") so, without a long name
            base, ext = e[0:8].decode().rstrip(), e[8:11].decode().rstrip()
            base, ext = base.lower() if e[12] & 0x08 else base, ext.lower() if e[12] & 0x10 else ext
            short = base + ('.' + ext if ext else '')
            name = short
            if lfn:
                checksum = 0
                for byte in e[:11]:
                    checksum = (((checksum & 1) << 7) + (checksum >> 1) + byte) & 0xff
                count = len(lfn)
                if count > 20 or any(
                        entry[0] != ((count - index) | (0x40 if index == 0 else 0)) or entry[12]
                        or entry[13] != checksum or entry[26:28] != b'\0\0' for index, entry in enumerate(lfn)):
                    problems.append(f'{prefix}{short}: invalid FAT long-name chain')
                name = b''.join(entry[1:11] + entry[14:26] + entry[28:32] for entry in reversed(lfn)).decode('utf-16le').split('\0')[0]
                lfn = []
            attr = e[11]
            if attr & 0x08:
                label = e[0:11].decode().rstrip()
                continue
            if name in ('.', '..'):
                continue
            names = {name.casefold(), short.casefold()}
            if not name or '/' in name or '\\' in name or names & aliases or (prefix + name).casefold() in used_names:
                problems.append(f'invalid or duplicate FAT name {prefix + name!r}')
                continue
            used_names.add((prefix + name).casefold())
            aliases.update(names)
            first = struct.unpack_from('<H', e, 20)[0] << 16 | struct.unpack_from('<H', e, 26)[0]
            size = struct.unpack_from('<I', e, 28)[0]
            if attr & 0x10:
                walk(first, prefix + name + '/', depth + 1)
            else:
                content = read(first, size) if size else b''
                if len(content) != size:
                    problems.append(f'{prefix}{name}: chain holds {len(content)} of {size} bytes')
                files[prefix + name] = content

    walk(root_cluster, '')
    return {'sector_bytes': sector, 'sectors_per_cluster': spc, 'reserved': reserved, 'fats': nfats, 'fat_sectors': fat_len,
            'total_sectors': sectors, 'hidden_sectors': hidden, 'clusters': clusters, 'root_cluster': root_cluster,
            'backup_boot': backup, 'media': media, 'label': label, 'serial': f'{struct.unpack_from("<I", bs, 67)[0]:08x}',
            'boot_label': bs[71:82].decode(errors='replace').rstrip(), 'problems': problems, 'files': files}


def write_json(path, obj):
    Path(path).write_text(json.dumps(obj, indent=2) + '\n')


def checked_esp_base(record_path, record):
    image = record_path.with_name(record['image'])
    size = ESP_BLOCKS * LBA
    if not image.is_file():
        raise SystemExit(f'{image}: base ESP image is missing')
    if image.stat().st_size != size or record.get('bytes') != size:
        raise SystemExit(f'{image}: base ESP image and record must both be {size} bytes')
    if sha(image) != record['sha256']:
        raise SystemExit(f'{image}: not the image its record {record_path.name} names')
    return image


@contextlib.contextmanager
def stage_esp_output(out, name, base_image=None, base_record=None):
    if not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9_.-]*', name):
        raise SystemExit('the output name must be a single file stem')
    if name.casefold() == 'installed':
        raise SystemExit('installed.json is reserved for read-back-verified installs')
    image, record = out / f'{name}.img', out / f'{name}.json'
    inputs = {path.resolve() for path in (base_image, base_record) if path is not None}
    if image.resolve() in inputs or record.resolve() in inputs:
        raise SystemExit('the ESP output would overwrite the rollback base')
    if image.is_dir() or record.is_dir():
        raise SystemExit('an ESP output path is a directory')
    out.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='.esp-output-', dir=out) as scratch:
        staged = Path(scratch) / image.name
        yield staged
        staged.replace(image)
        staged.with_suffix('.json').replace(record)
