#!/usr/bin/env python3
"""One function from LUN 0's block count to the partition table to build, so every storage capacity of this model gets the
same designed layout (LAYOUT.md "Size rule" and "Layout v3"; the 2026-12-07 storage-SKU design). The table depends on the block
count alone — RAM (8/12/16/24 GB) and HyperOS (3/4) change nothing here (MULTICONFIG.md: RAM sizes the DarwinBoot window and the
driver pools, the OS version selects the known-sets; nothing in the GPT path reads either).

Everything is 4 KiB LBAs (LUN 0 is 4 KiB-native, getvar logical-block-size 0x1000). New partitions align to 8 MiB (2048 blocks),
a superset of 1 MiB and 128 KiB. `userdata` keeps its stock start, type GUID, unique GUID and attributes; only its end moves.
Entries 1-33 keep their indexes, numbers and LBAs byte for byte; the backup GPT stays at the end of the disk.

The DEFAULT POLICY is the bootable triple-OS table of Layout v3 (default_spec: userdata, esp, macos_data, linux_rootfs,
shared_data, a reserved tail), sized per capacity class from the live block count — 128 GB / 256 GB / 512 GB / 1 TB / 2 TB. Below
160 GiB it is `full-disk-macos` (Android + macOS only: userdata, esp, macos_data). A capacity class is a BAND over the block
count, never an exact allowlist; no disk size is written in any module. The A/B size rule (table(): macos_root_a/b,
macos_store, linux_area) stays for the phase-a tables already in the field and behind --policy size-rule; it is NOT installable
— the driver refuses its names (DRIVER_NAMES) — and nothing builds it by default.

  layout-pad2.py --blocks LUN0_BLOCKS [--policy auto|triple-os|full-disk-macos|size-rule] [--windows-gib N] [--json OUT.json]
  layout-pad2.py --triple-os SPEC.json [--json OUT.json]

--blocks prints the default policy's table for that capacity (auto = triple-os, or full-disk-macos below 160 GiB) and --json
writes the completed unit profile (layout_spec + computed table, kind pad2-triple-os, no serial, no stock pins) that
unit_profile.profile_of and build-gpt-pad2.py --profile accept. With --triple-os it builds a unit profile's explicit layout
instead (the 1 TB reference unit's is the committed pad2-triple-os.template.json: copy it, fill in the serial, keep the copy out
of the repo). The stock GPT of a unit is read by build-gpt-pad2.py, which turns either table into new-primary.bin /
new-backup.bin; nothing here touches a device.
"""
import argparse
import json
import math
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import common  # noqa: E402

B = common.LBA
GIB = 262144                        # one GiB in 4 KiB blocks
# A capacity CLASS is a band over the live LUN 0 block count. One sample per class was ever measured (MEASURED, the committed
# registry: 256 GB INSTALL.en.md:221, 512 GB persistent-boot.md:22, 1 TB the reference unit's backup), and another UFS part of
# the same nominal capacity reports another count (the 1 TB sample is +5.7 % over nominal) — so an exact allowlist refused
# every unit but the three that were measured. The edges sit at the geometric mean of neighbouring nominal sizes (decimal GB,
# 1 TB = 1024 GB): 181 / 362 / 724 / 1448 GB -> 44.2M / 88.4M / 176.8M / 353.5M blocks (proportionality estimates until
# more parts are measured). Below the 128 GB band, and at or above the driver's ceiling, a LUN 0 is refused.
NOMINAL_GB = (('128GB', 128), ('256GB', 256), ('512GB', 512), ('1TB', 1024), ('2TB', 2048))
LOWEST_EDGE_GB = 64                 # the geometric mean below 128 GB: a smaller LUN 0 has no class
LUN0_BLOCKS_MAX = 1 << 32           # READ(10): LUN 0 stays below 2^32 blocks (RootLayout.h; 16 TiB at 4 KiB)
MEASURED = {
    64167936: ('256GB', 'INSTALL.en.md:221 (the Ubuntu port, one unit)'),
    124552192: ('512GB', 'the 512 GB reference unit (stock GPT header AlternateLBA)'),
    257933312: ('1TB', 'the 1 TB reference unit (stock GPT header AlternateLBA)'),
}
# The partition names the installed driver accepts (package/NativeUfs/RootLayout.h: the store partitions kStorePartitionNames,
# the shared_data share, the ESP; userdata is Android's own). A table with another name builds unbootable: the A/B size rule's
# macos_root_a/b, macos_store and linux_area are nowhere in the driver. test_sku_storage.py parses the header so this cannot drift.
DRIVER_STORE_PARTS = ('linux_rootfs', 'linux_data', 'macos_data')
DRIVER_NAMES = DRIVER_STORE_PARTS + ('shared_data', 'esp', 'userdata')
ALIGN = 2048                       # 8 MiB, every new partition's start and size
USERDATA_FIRST = 3632128           # stock start (kept; `super` #33 ends at 3632127)
SUPER_LAST = USERDATA_FIRST - 1
USERDATA_TYPE = '1B81E7E6-F50D-419B-A739-2AEEF8DA3335'   # stock type GUID (kept)
USERDATA_GIB_MIN, USERDATA_GIB_MAX = 16, 128             # Android keeps one eighth, on a power-of-two grid
ESP_BLOCKS = 524288                # 2 GiB (pad1's 1 GiB is the floor)
ESP_TYPE = 'C12A7328-F81F-11D2-BA4B-00A0C93EC93B'        # EFI system, as pad1
ROOT_BLOCKS = 8388608              # 32 GiB each (macos_root_a, macos_root_b)
MIN_ROOT_BLOCKS = 6291456          # 24 GiB floor: image + 1 GiB reserve + 1024-block fit + slack; refuse below
DATA_TYPE = 'EBD0A0A2-B9E5-4433-87C0-68B6B72699C7'       # basic data (roots, store)
STORE_RESERVE = 262144             # 1 GiB NativeUfs always keeps at the end of the store partition
STORE_FRONT_PAD = 2047             # puts the window's first LBA at store_first + 2047 when the raw sum is 8 MiB-aligned
SEED_GIB_MIN, SEED_GIB_MAX = 16, 512                     # Data seed bounds; 512 GiB is policy (growing means a full store copy)
LINUX_AREA_BLOCKS = 16777216       # 64 GiB, optional
LINUX_TYPE = '0FC63DAF-8483-4772-8E79-3D69D8477DE4'      # Linux filesystem
TAIL_MIN = 524288                  # 2 GiB unallocated before the backup GPT
ENTRY_COUNT = 64                   # stock header value, unchanged

# The "triple-os" layout kind (LAYOUT.md "Layout v3 (triple-OS, owner 2026-12-01)"): pad1's installed structure —
# userdata | esp | macos_data (ONE APFS pool in a bound store) | linux_rootfs | shared_data (HFSX share) — with a
# unit profile's explicit sizes, order and reserved tail instead of the size rule's A/B roots. A per-unit profile
# states the sizes; the serial never enters the repo (the template is committed, serial-bearing copies live in
# private/ or ~/.config/piano/<serial>/).
TRIPLE_OS_MARKER = 'pad2-triple-os'
TRIPLE_OS_ORDER = ('userdata', 'esp', 'macos_data', 'linux_rootfs', 'shared_data')
MACOS_DATA_TYPE = LINUX_TYPE       # pad1's macos_data carries the Linux-fs type GUID (kit-v2-final, cosmetic: nothing reads it)
SHARED_TYPE = '48465300-0000-11AA-AA11-00306543ECAC'      # HFS+ (the HFSX share), as pad1's #38
ESP_GIB_MAX = 16                   # 2 GiB is the design point; a profile may oversize but not wildly
ROOTFS_GIB_MAX = 512               # policy ceiling on any explicit size
# The two installable policies (the 2026-12-07 storage-SKU design D2). triple-os is Layout v3, what both reference units
# run; full-disk-macos is Android + macOS only (DESIGN §6.1), the default below FULL_DISK_MACOS_BELOW_GIB. The A/B size
# rule above is the third "policy" for --policy size-rule only: its names are refused by the driver, so it is never a
# default and no install tool builds it.
POLICY_TRIPLE_OS = 'triple-os'
POLICY_FULL_DISK_MACOS = 'full-disk-macos'
POLICY_SIZE_RULE = 'size-rule'
POLICIES = (POLICY_TRIPLE_OS, POLICY_FULL_DISK_MACOS)
FULL_DISK_MACOS_ORDER = ('userdata', 'esp', 'macos_data')
ORDERS = {POLICY_TRIPLE_OS: TRIPLE_OS_ORDER, POLICY_FULL_DISK_MACOS: FULL_DISK_MACOS_ORDER}
# default_spec's policy numbers. None is a disk size: every table is computed from the live block count.
FULL_DISK_MACOS_BELOW_GIB = 160     # below this usable the triple-OS rule would leave a ~32 GiB pool (DESIGN §6.1)
SHARE_FRACTION = 0.15               # the share floor: max(SEED_GIB_MIN, 15 % of what is free)
LINUX_ROOTFS_GIB = (128, 32)        # the preference, then the fallback (MIN_ROOT 24 GiB is never traded)
MIN_USEFUL_POOL_GIB = 64            # Linux takes 128 GiB only when a 64 GiB pool beside it still clears the share floor
POOL_GIB_STEP_FULL_DISK = 8         # full-disk-macos: the pool seed in 8 GiB steps; macos_data takes the rest


def align8(x):
    return -(-x // ALIGN) * ALIGN


def window_blocks(seed_gib):
    """PersistOverlay.h windowBlocks for a D GiB seed: one block per page + header + presence bitmap
    (pages = D * 262144; bitmap = ceil(pages / 32768) = 8*D). common.store_blocks over the same geometry."""
    pages = seed_gib * 262144
    assert common.store_blocks(pages) == pages + 8 * seed_gib + 1
    return common.store_blocks(pages)


def _edge_blocks(gb_low, gb_high):
    """The band edge between two nominal sizes: their geometric mean, in 4 KiB blocks (decimal GB)."""
    return int(math.sqrt(gb_low * gb_high) * 10 ** 9) // B


def band_edges():
    """[(label, low, high)]: a LUN 0 with low <= blocks < high is of the class. The last class ends at LUN0_BLOCKS_MAX."""
    out = []
    for i, (label, gb) in enumerate(NOMINAL_GB):
        low = _edge_blocks(LOWEST_EDGE_GB, gb) if i == 0 else out[-1][2]
        high = _edge_blocks(gb, NOMINAL_GB[i + 1][1]) if i + 1 < len(NOMINAL_GB) else LUN0_BLOCKS_MAX
        out.append((label, low, high))
    return out


BANDS = band_edges()


def capacity_class(blocks):
    """(class label, measured) of a LUN 0 with BLOCKS 4 KiB blocks, or (None, False) outside every band: below the 128 GB
    band, or at / above the driver's 2^32-block ceiling. `measured` says whether this exact count is in the registry: an
    unmeasured count inside a band is a class member (a loud note in the profile), never a refusal."""
    if not isinstance(blocks, int) or isinstance(blocks, bool) or blocks < BANDS[0][1] or blocks >= LUN0_BLOCKS_MAX:
        return None, False
    for label, low, high in BANDS:
        if low <= blocks < high:
            return label, blocks in MEASURED
    return None, False


def capacity_of(blocks):
    """The capacity class label of BLOCKS, or None outside every band."""
    return capacity_class(blocks)[0]


def capacity_measured(blocks):
    """Whether BLOCKS is one of the committed measured counts (MEASURED)."""
    return capacity_class(blocks)[1]


def _capacity(blocks, what):
    """The (label, measured) class of BLOCKS, or a ValueError naming the refusal."""
    label, measured = capacity_class(blocks)
    if label is None:
        raise ValueError(
            f'{what}: LUN 0 with {blocks} blocks is outside every capacity band ({BANDS[0][1]}..{LUN0_BLOCKS_MAX - 1} blocks, '
            'the 128 GB to the 2 TB class) — refused, never guessed; read the block count again (tablet.sh map lun0_bytes, '
            'or the stock GPT header\'s AlternateLBA + 1)')
    return label, measured


def userdata_gib(blocks):
    """Android keeps one eighth of the disk, on a power-of-two grid, clamped 16..128 GiB."""
    gib = blocks * B / 8 / 2 ** 30
    return min(USERDATA_GIB_MAX, max(USERDATA_GIB_MIN, 2 ** round(math.log2(gib))))


def userdata_blocks(blocks):
    return userdata_gib(blocks) * GIB


def uninstallable_names(table):
    """The partition names of TABLE the installed driver refuses (DRIVER_NAMES). Non-empty means unbootable: no install
    tool may build or write such a table (the A/B size rule's macos_root_a/b, macos_store, linux_area)."""
    return sorted({e['name'] for e in table['entries']} - set(DRIVER_NAMES))


def unique_guid(disk_guid, name, number):
    """Deterministic per-unit GUID (pad1's builder derives the ESP GUID the same way, build-gpt.py:122): a rebuild of the same
    stock table gives the same GUIDs; another unit (another disk GUID) gives different ones."""
    import uuid
    return uuid.uuid5(uuid.UUID(str(disk_guid)), f'piano pad2: {name} (LUN 0 partition {number})')


def table(blocks):
    """The default size-rule layout for LUN 0 with BLOCKS 4 KiB blocks: entries #34.. (userdata shrunk, esp, two roots,
    store, optional linux_area) plus every number the later stages pin: data-store-lba, ESP -H, the store bounds
    (window .. partition last).

    The A/B size rule is NOT a default any more and NOT installable: its names are refused by the driver (uninstallable_names).
    It stays for the phase-a tables already in the field (unit_probe verifies them against it) and behind --policy size-rule.

    Raises ValueError for a capacity outside every band, a root below MIN_ROOT, no Data seed left, or a tail under
    TAIL_MIN (256 GB's documented escape hatches — dropping macos_root_b or a smaller userdata — are deliberate one-offs,
    not something the rule picks on its own)."""
    capacity, measured = _capacity(blocks, 'the size rule')
    last_usable = blocks - 6
    u = userdata_blocks(blocks)
    userdata_last = USERDATA_FIRST + u - 1
    esp_first = align8(userdata_last + 1)
    esp_last = esp_first + ESP_BLOCKS - 1
    root_a_first, root_a_last = esp_last + 1, esp_last + ROOT_BLOCKS
    root_b_first, root_b_last = root_a_last + 1, root_a_last + ROOT_BLOCKS
    if ROOT_BLOCKS < MIN_ROOT_BLOCKS:
        raise ValueError(f'root partition {ROOT_BLOCKS} blocks is below MIN_ROOT ({MIN_ROOT_BLOCKS})')
    # The largest power-of-two Data seed in [SEED_GIB_MIN, SEED_GIB_MAX] whose store fits leaving TAIL_MIN.
    seed_gib, window, store_blocks_ = None, None, None
    for d in (SEED_GIB_MAX >> i for i in range(10) if SEED_GIB_MAX >> i >= SEED_GIB_MIN):
        raw = STORE_FRONT_PAD + window_blocks(d) + STORE_RESERVE
        fit = align8(raw)
        if root_b_last + 1 + fit + TAIL_MIN <= last_usable:
            seed_gib, window, store_blocks_ = d, window_blocks(d), fit
            break
    if seed_gib is None:
        raise ValueError('no Data seed of at least 16 GiB fits above the TAIL_MIN reserve')
    store_first, store_last = root_b_last + 1, root_b_last + store_blocks_
    # The window sits at the end, below the reserve; where the raw sum is not aligned the remainder pads the end and the
    # end-derived window shifts by that pad. data-store-lba is store_first + 2047 + tailpad == the end-derived place.
    tailpad = store_blocks_ - (STORE_FRONT_PAD + window + STORE_RESERVE)
    data_store_lba = store_last + 1 - STORE_RESERVE - window
    assert data_store_lba == store_first + STORE_FRONT_PAD + tailpad
    linux_area = None
    if store_last + LINUX_AREA_BLOCKS + TAIL_MIN <= last_usable:
        la_first = store_last + 1
        linux_area = {'index': 38, 'number': 39, 'name': 'linux_area', 'first': la_first,
                      'last': la_first + LINUX_AREA_BLOCKS - 1, 'blocks': LINUX_AREA_BLOCKS, 'type_guid': LINUX_TYPE}
    tail_blocks = last_usable - (linux_area['last'] if linux_area else store_last)
    entries = [
        {'index': 33, 'number': 34, 'name': 'userdata', 'first': USERDATA_FIRST, 'last': userdata_last, 'blocks': u,
         'type_guid': USERDATA_TYPE, 'stock': True},
        {'index': 34, 'number': 35, 'name': 'esp', 'first': esp_first, 'last': esp_last, 'blocks': ESP_BLOCKS,
         'type_guid': ESP_TYPE},
        {'index': 35, 'number': 36, 'name': 'macos_root_a', 'first': root_a_first, 'last': root_a_last,
         'blocks': ROOT_BLOCKS, 'type_guid': DATA_TYPE},
        {'index': 36, 'number': 37, 'name': 'macos_root_b', 'first': root_b_first, 'last': root_b_last,
         'blocks': ROOT_BLOCKS, 'type_guid': DATA_TYPE},
        {'index': 37, 'number': 38, 'name': 'macos_store', 'first': store_first, 'last': store_last,
         'blocks': store_blocks_, 'type_guid': DATA_TYPE},
    ]
    if linux_area:
        entries.append(linux_area)
    return {'policy': POLICY_SIZE_RULE, 'blocks': blocks, 'capacity': capacity, 'capacity_measured': measured,
            'first_usable': 6, 'last_usable': last_usable,
            'entries': entries, 'seed_gib': seed_gib, 'window_blocks': window, 'store_blocks': store_blocks_,
            'data_store_lba': data_store_lba, 'esp_first': esp_first, 'esp_blocks': ESP_BLOCKS,
            'store_bounds': (data_store_lba, store_last), 'tail_blocks': tail_blocks,
            'entries_used': 34 + len(entries) - 1}


def _gib(value, what, lo, hi):
    if not isinstance(value, int) or isinstance(value, bool) or not lo <= value <= hi:
        raise ValueError(f'{what}: expected whole GiB in [{lo}, {hi}], got {value!r}')
    return value


def store_partition_blocks(seed_gib):
    """The partition a bound store of SEED_GIB GiB needs: 8 MiB-aligned, the window's raw size plus the front pad and the
    1 GiB reserve NativeUfs always keeps at the end (triple_os sizes macos_data with it)."""
    return align8(STORE_FRONT_PAD + window_blocks(seed_gib) + STORE_RESERVE)


def _reserved_tail(spec, last_usable):
    """The reserved tail of a triple-os spec (a floor, in blocks): reserved_tail_blocks when given, else windows_gib GiB
    (the Windows reservation; 0 = none -> TAIL_MIN)."""
    tail, windows = spec.get('reserved_tail_blocks'), spec.get('windows_gib')
    if tail is None and windows is not None:
        if not isinstance(windows, int) or isinstance(windows, bool) or windows < 0:
            raise ValueError(f'windows_gib: expected whole GiB (0 = none), got {windows!r}')
        if 0 < windows * GIB < TAIL_MIN:
            raise ValueError(f'windows_gib: 0, or at least {TAIL_MIN // GIB} (the {TAIL_MIN // GIB} GiB tail reserve), '
                             f'got {windows}')
        tail = windows * GIB or TAIL_MIN
    if not isinstance(tail, int) or isinstance(tail, bool) or not TAIL_MIN <= tail <= last_usable:
        raise ValueError(f'reserved_tail_blocks: expected blocks in [{TAIL_MIN}, {last_usable}], got {tail!r}')
    return tail


def default_spec(blocks, windows_gib=0, policy=None):
    """The default policy's EXPLICIT spec for a LUN 0 with BLOCKS 4 KiB blocks — every number follows the live block count
    (the 2026-12-07 storage-SKU design D2); no disk size is written anywhere.

    policy None picks full-disk-macos below FULL_DISK_MACOS_BELOW_GIB usable (the 128 GB class: Android + macOS only), else
    triple-os:
      userdata    = userdata_gib(blocks): one eighth of the disk on the power-of-two grid, clamped 16..128 GiB;
      esp         = 2 GiB (ESP_BLOCKS);
      windows_gib = a tail reserved for Windows in whole GiB (0 = none), taken out first;
      free        = everything up to LastUsable after userdata, its alignment pad, the ESP and the tail (TAIL_MIN without
                    Windows);
      Linux       = 128 GiB when a 64 GiB pool beside it still clears the share floor, else 32 GiB;
      share floor = max(SEED_GIB_MIN, SHARE_FRACTION of free);
      pool        = the largest power-of-two GiB in [SEED_GIB_MIN, SEED_GIB_MAX] whose store fits with Linux and the floor;
      shared_data = the rest (what triple_os leaves after them).
    full-disk-macos: the pool seed is the largest multiple of POOL_GIB_STEP_FULL_DISK GiB (at most SEED_GIB_MAX) whose
    store fits in free, and at least SEED_GIB_MIN — the macOS minimum —; macos_data takes everything the tail leaves.

    Raises ValueError — a clear refusal naming the minimums — for a LUN 0 outside every band, a bad windows_gib, or a LUN 0
    the policy minimums do not fit on."""
    capacity, _ = _capacity(blocks, 'the default policy')
    if not isinstance(windows_gib, int) or isinstance(windows_gib, bool) or windows_gib < 0:
        raise ValueError(f'windows_gib: expected whole GiB (0 = none), got {windows_gib!r}')
    if windows_gib and windows_gib * GIB < TAIL_MIN:
        raise ValueError(f'windows_gib: 0, or at least {TAIL_MIN // GIB} (the {TAIL_MIN // GIB} GiB tail reserve), '
                         f'got {windows_gib}')
    usable_gib = blocks * B / 2 ** 30
    if policy is None:
        policy = POLICY_FULL_DISK_MACOS if usable_gib < FULL_DISK_MACOS_BELOW_GIB else POLICY_TRIPLE_OS
    if policy not in POLICIES:
        raise ValueError(f'policy: expected one of {POLICIES}, got {policy!r}')
    last_usable = blocks - 6
    u_gib, esp_gib = userdata_gib(blocks), ESP_BLOCKS // GIB
    spec = {'policy': policy, 'lun0_blocks': blocks, 'order': list(ORDERS[policy]), 'userdata_gib': u_gib, 'esp_gib': esp_gib}
    md_first = align8(align8(USERDATA_FIRST + u_gib * GIB) + esp_gib * GIB)   # after userdata, its pad and the ESP
    tail = windows_gib * GIB if windows_gib else TAIL_MIN
    free = last_usable - md_first + 1 - tail      # the pool, Linux and the share share it (full-disk-macos: the pool alone)
    left = f'{last_usable - md_first + 1} blocks are left after userdata {u_gib} GiB and esp {esp_gib} GiB'
    if free <= 0:
        raise ValueError(f'LUN 0 with {blocks} blocks ({capacity}, {usable_gib:.1f} GiB): {left} and the reserved tail '
                         f'asks {tail} ({tail / GIB:.2f} GiB) — nothing is left for a pool; shrink windows_gib')
    if policy == POLICY_FULL_DISK_MACOS:
        step = POOL_GIB_STEP_FULL_DISK
        pool_gib = next((d for d in range(min(free // GIB, SEED_GIB_MAX) // step * step, SEED_GIB_MIN - 1, -step)
                         if store_partition_blocks(d) <= free), None)
        if pool_gib is None:
            raise ValueError(f'LUN 0 with {blocks} blocks ({capacity}, {usable_gib:.1f} GiB): full-disk-macos does not fit — '
                             f'{left} and the {tail // GIB} GiB tail, and macOS needs a Data pool of at least {SEED_GIB_MIN} '
                             f'GiB ({store_partition_blocks(SEED_GIB_MIN)} blocks)')
        spec['pool_gib'] = pool_gib
        return spec
    share_floor = max(SEED_GIB_MIN * GIB, int(free * SHARE_FRACTION))
    linux_gib = LINUX_ROOTFS_GIB[0] if free - (LINUX_ROOTFS_GIB[0] + MIN_USEFUL_POOL_GIB) * GIB >= share_floor \
        else LINUX_ROOTFS_GIB[1]
    pool_gib = next((d for d in (SEED_GIB_MAX >> i for i in range(10) if SEED_GIB_MAX >> i >= SEED_GIB_MIN)
                     if store_partition_blocks(d) + linux_gib * GIB + share_floor <= free), None)
    if pool_gib is None:
        raise ValueError(f'LUN 0 with {blocks} blocks ({capacity}, {usable_gib:.1f} GiB): the triple-OS minimums do not '
                         f'fit — {left} and the reserved tail ({tail / GIB:.2f} GiB) leave {free / GIB:.2f} GiB, and Linux '
                         f'{linux_gib} GiB + a {SEED_GIB_MIN} GiB pool + the share floor ({share_floor / GIB:.2f} GiB) need '
                         'more; shrink windows_gib or use full-disk-macos')
    spec.update(pool_gib=pool_gib, linux_rootfs_gib=linux_gib, reserved_tail_blocks=tail)
    return spec


def default_table(blocks, windows_gib=0, policy=None):
    """The default policy's table for BLOCKS: triple_os(default_spec(...)) — what detect-unit.py writes into a profile."""
    return triple_os(default_spec(blocks, windows_gib, policy))


def triple_os(spec):
    """The installable layout of a unit profile's explicit SPEC (LAYOUT.md "Layout v3"), in one of two policies.

    triple-os (the default; pad1's installed structure): userdata, esp, macos_data (the ONE APFS pool), linux_rootfs,
    shared_data, ending in a reserved tail no tool may allocate. Spec keys: lun0_blocks, userdata_gib, esp_gib, pool_gib,
    linux_rootfs_gib, reserved_tail_blocks (or windows_gib: the reserved tail in whole GiB, 0 = none -> TAIL_MIN), order
    (must equal TRIPLE_OS_ORDER when present). Returns the same shape as table() plus 'kind', 'policy' and 'reserved_tail'.

    full-disk-macos (Android + macOS only; the 128 GB class): userdata, esp, macos_data and nothing else — no Linux, no
    shared_data, no reserved tail beyond TAIL_MIN. Spec keys: lun0_blocks, userdata_gib, esp_gib, pool_gib (any whole GiB
    in [SEED_GIB_MIN, SEED_GIB_MAX], not only powers of two), order (FULL_DISK_MACOS_ORDER). macos_data takes every block
    the tail leaves, so its size follows the disk. The triple-os-only keys are refused here.

    macos_data is sized by pad1's store rule (the cutover kit, TRIPLE-OS-DISK-ARCHITECTURE.md §5.1): the bound store
    occupies W(pool) blocks, placed end-derived below a 1 GiB reserve (store_first = partition_last + 1 - reserve - W,
    NativeUfs.cpp:1748; pad1's installed store 90,734,586 = 124,552,186 + 1 - 262144 - W(128) reproduces), so the
    partition is align8(2047 + W + reserve) and the window lands at store_first + 2047 — the same arithmetic as the
    default rule's step 4. shared_data takes everything the reserved tail leaves, floored to 8 MiB: the tail can only
    end up larger than requested, never smaller.

    Raises ValueError for a capacity outside every band, a size outside its bounds, no room left for shared_data, or a
    pool that does not fit."""
    if not isinstance(spec, dict):
        raise ValueError('the triple-os spec must be a JSON object')
    policy = spec.get('policy', POLICY_TRIPLE_OS)
    if policy not in POLICIES:
        raise ValueError(f'policy: expected one of {POLICIES}, got {policy!r}')
    order = spec.get('order', ORDERS[policy])
    if tuple(order) != ORDERS[policy]:
        raise ValueError(f'order must be {list(ORDERS[policy])}, got {order!r}')
    blocks = spec.get('lun0_blocks')
    capacity, measured = _capacity(blocks, 'the triple-os spec')
    last_usable = blocks - 6
    u_gib = _gib(spec.get('userdata_gib'), 'userdata_gib', USERDATA_GIB_MIN, USERDATA_GIB_MAX)
    esp_gib = _gib(spec.get('esp_gib'), 'esp_gib', 1, ESP_GIB_MAX)
    pool_gib = _gib(spec.get('pool_gib'), 'pool_gib', SEED_GIB_MIN, SEED_GIB_MAX)
    userdata_last = USERDATA_FIRST + u_gib * GIB - 1
    esp_first, esp_blocks = align8(userdata_last + 1), esp_gib * GIB
    esp_last = esp_first + esp_blocks - 1
    md_first = align8(esp_last + 1)
    window = window_blocks(pool_gib)
    store_fit = store_partition_blocks(pool_gib)      # the partition the bound store needs
    if policy == POLICY_FULL_DISK_MACOS:
        for key in ('linux_rootfs_gib', 'reserved_tail_blocks', 'windows_gib'):
            if spec.get(key) is not None:
                raise ValueError(f'{key}: full-disk-macos has no Linux, no shared_data and no tail beyond TAIL_MIN')
        tail, rootfs_gib = TAIL_MIN, None
        md_blocks = (last_usable - md_first + 1 - tail) // ALIGN * ALIGN     # the pool takes everything the tail leaves
        if md_blocks < store_fit:
            raise ValueError(f'no room for the {pool_gib} GiB pool: {last_usable - md_first + 1 - tail} blocks remain '
                             f'after userdata {u_gib} GiB + esp {esp_gib} GiB + the {tail // GIB} GiB tail, the pool needs '
                             f'{store_fit} — the full-disk-macos minimums do not fit on this LUN 0')
    else:
        rootfs_gib = _gib(spec.get('linux_rootfs_gib'), 'linux_rootfs_gib', MIN_ROOT_BLOCKS // GIB, ROOTFS_GIB_MAX)
        tail = _reserved_tail(spec, last_usable)
        md_blocks = store_fit
    md_last = md_first + md_blocks - 1
    tailpad = md_blocks - (STORE_FRONT_PAD + window + STORE_RESERVE)
    data_store_lba = md_last + 1 - STORE_RESERVE - window
    assert data_store_lba == md_first + STORE_FRONT_PAD + tailpad
    entries = [
        {'index': 33, 'number': 34, 'name': 'userdata', 'first': USERDATA_FIRST, 'last': userdata_last,
         'blocks': u_gib * GIB, 'type_guid': USERDATA_TYPE, 'stock': True},
        {'index': 34, 'number': 35, 'name': 'esp', 'first': esp_first, 'last': esp_last, 'blocks': esp_blocks,
         'type_guid': ESP_TYPE},
        {'index': 35, 'number': 36, 'name': 'macos_data', 'first': md_first, 'last': md_last, 'blocks': md_blocks,
         'type_guid': MACOS_DATA_TYPE},
    ]
    real_tail = last_usable - md_last
    if policy == POLICY_TRIPLE_OS:
        lr_first = align8(md_last + 1)
        lr_last = lr_first + rootfs_gib * GIB - 1
        sd_first = lr_last + 1
        sd_blocks = (last_usable - sd_first + 1 - tail) // ALIGN * ALIGN
        if sd_blocks < ALIGN:
            raise ValueError(f'no room for shared_data: {last_usable - sd_first + 1} blocks remain after linux_rootfs, '
                             f'the reserved tail asks {tail} — shrink a size or the tail')
        sd_last = sd_first + sd_blocks - 1
        real_tail = last_usable - sd_last
        entries += [
            {'index': 36, 'number': 37, 'name': 'linux_rootfs', 'first': lr_first, 'last': lr_last,
             'blocks': rootfs_gib * GIB, 'type_guid': LINUX_TYPE},
            {'index': 37, 'number': 38, 'name': 'shared_data', 'first': sd_first, 'last': sd_last, 'blocks': sd_blocks,
             'type_guid': SHARED_TYPE},
        ]
    return {'kind': TRIPLE_OS_MARKER, 'policy': policy, 'blocks': blocks, 'capacity': capacity,
            'capacity_measured': measured, 'first_usable': 6,
            'last_usable': last_usable, 'entries': entries, 'seed_gib': pool_gib, 'window_blocks': window,
            'store_blocks': md_blocks, 'data_store_lba': data_store_lba, 'esp_first': esp_first,
            'esp_blocks': esp_blocks, 'store_bounds': (data_store_lba, md_last),
            'reserved_tail': {'first': entries[-1]['last'] + 1, 'last': last_usable, 'blocks': real_tail},
            'tail_blocks': real_tail, 'entries_used': 34 + len(entries) - 1}


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--blocks', type=int, help='LUN 0 block count in 4 KiB LBAs, read from the unit (tablet.sh map '
                   'lun0_bytes / 4096, or the stock GPT header\'s AlternateLBA + 1); required without --triple-os')
    p.add_argument('--policy', choices=('auto', *POLICIES, POLICY_SIZE_RULE), default='auto',
                   help='auto (default): full-disk-macos below 160 GiB usable, else triple-os; size-rule is the A/B table '
                        'the installed driver cannot boot (NOT installable), kept for the phase-a tables in the field')
    p.add_argument('--windows-gib', type=int, default=0,
                   help='reserve this many whole GiB at the end of the disk for Windows (default 0; the 1 TB reference '
                        'unit reserves 199 in its own profile)')
    p.add_argument('--triple-os', type=Path, help='a triple-os spec JSON (the committed template, serial filled in): build '
                   'that unit profile\'s explicit layout instead of the default policy')
    p.add_argument('--json', type=Path, help='output: with --triple-os or the default policy the completed unit profile '
                   '(layout_spec + table); with --policy size-rule the table, marked not installable')
    a = p.parse_args()
    spec, loaded = None, None
    try:
        if a.triple_os:
            loaded = json.loads(a.triple_os.read_text())
            spec = loaded.get('layout_spec') if isinstance(loaded, dict) else None
            t = triple_os(spec if isinstance(spec, dict) else loaded)
        else:
            if a.blocks is None:
                raise ValueError('--blocks is required: read the LUN 0 block count from the unit (tablet.sh map '
                                 'lun0_bytes / 4096, or the stock GPT header\'s AlternateLBA + 1)')
            if a.policy == POLICY_SIZE_RULE:
                t = table(a.blocks)
            else:
                spec = default_spec(a.blocks, a.windows_gib, None if a.policy == 'auto' else a.policy)
                t = triple_os(spec)
                loaded = {'layout_kind': TRIPLE_OS_MARKER, 'serial': '', 'layout_spec': spec,
                          'comment': 'the default policy of layout_pad2.py for this LUN 0 block count (2026-12-07 storage-SKU '
                                     'design): copy me, fill in the serial, add the stock_gpt pins of this unit\'s own backup '
                                     'set (the head bin\'s sha256, the tail bin\'s LAST 5 LBAs) and keep the copy out of the '
                                     'repo (private/ or ~/.config/piano/<serial>/). Complete it again with layout_pad2.py '
                                     '--triple-os SPEC.json --json PROFILE.json after any edit; build the tables with '
                                     'build-gpt-pad2.py --backup-dir ... --profile PROFILE.json.'}
    except (ValueError, OSError) as exc:
        raise SystemExit(str(exc)) from None
    lines = [f'LUN 0: {t["blocks"]} blocks = {t["blocks"] * B / 2 ** 30:.2f} GiB ({t["capacity"]} class, '
             + ('a measured count' if t['capacity_measured'] else
                'NOT a measured count: the class is a band estimate, a note and never a refusal') + '), '
             f'usable 6-{t["last_usable"]}, {t["entries_used"]} of {ENTRY_COUNT} entries used, policy {t["policy"]}',
             f'Data seed D = {t["seed_gib"]} GiB, window W = {t["window_blocks"]} blocks, '
             f'data-store-lba = {t["data_store_lba"]}, store bounds {t["store_bounds"][0]}..{t["store_bounds"][1]}',
             f'ESP -H {t["esp_first"]}, unallocated tail {t["tail_blocks"]} blocks = {t["tail_blocks"] * B / 2 ** 30:.2f} GiB']
    if t.get('kind') == TRIPLE_OS_MARKER:
        rt = t['reserved_tail']
        lines[2] += f' (reserved tail {rt["first"]}-{rt["last"]}: no tool may allocate it)'
    refused = uninstallable_names(t)
    if refused:
        lines.append(f'NOT INSTALLABLE: the installed driver refuses {", ".join(refused)} (RootLayout.h); no install tool '
                     'builds or writes this table')
    for e in t['entries']:
        lines.append(f'  #{e["number"]:2d} {e["name"]:12} {e["first"]:>10}-{e["last"]:<10} {e["blocks"]:>10} blocks '
                     f'{e["blocks"] * B / 2 ** 30:8.2f} GiB  {e["type_guid"]}')
    print('\n'.join(lines))
    if a.json:
        a.json.parent.mkdir(parents=True, exist_ok=True)
        table_json = json.loads(json.dumps(t))
        if a.triple_os:
            profile = dict(loaded if isinstance(loaded, dict) else {})
            profile['layout'] = table_json
            a.json.write_text(json.dumps(profile, indent=1) + '\n')
        elif spec is not None:          # the default policy: a completed unit profile (no serial, no stock pins yet)
            a.json.write_text(json.dumps({**loaded, 'layout': table_json}, indent=1) + '\n')
        else:                           # the size rule: a table that is not a profile
            a.json.write_text(json.dumps({'installable': False, 'uninstallable_names': refused, 'layout': table_json},
                                         indent=1) + '\n')


if __name__ == '__main__':
    main()
