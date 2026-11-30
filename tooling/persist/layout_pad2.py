#!/usr/bin/env python3
"""The pad2 size rule (the 2026-11-30 pad2 design, LAYOUT.md "Size rule"): one function from LUN 0's block count to the
partition table to build, so every storage capacity of this model gets the same designed layout. The table depends on B alone —
RAM (8/12/16/24 GB) and HyperOS (3/4) change nothing here (MULTICONFIG.md: RAM sizes the DarwinBoot window and the driver pools,
the OS version selects the known-sets; nothing in the GPT path reads either).

Everything is 4 KiB LBAs (LUN 0 is 4 KiB-native, getvar logical-block-size 0x1000). New partitions align to 8 MiB (2048 blocks),
a superset of 1 MiB and 128 KiB. `userdata` keeps its stock start, type GUID, unique GUID and attributes; only its end moves.
Entries 1-33 keep their indexes, numbers and LBAs byte for byte; the backup GPT stays at the end of the disk.

  layout-pad2.py [--blocks LUN0_BLOCKS] [--json OUT.json]
  layout-pad2.py --triple-os SPEC.json [--json OUT.json]

prints the table for a capacity (257933312 = 1 TB by default) and refuses a capacity the rule cannot serve. With --triple-os it
builds the unit profile's explicit triple-os layout instead (pad2's is the committed pad2-triple-os.template.json: copy it, fill
in the serial, keep the copy out of the repo) and --json writes the completed unit profile (spec + computed table) that
unit_profile.profile_of and build-gpt-pad2.py --profile accept. The stock GPT of the 1 TB unit is read by build-gpt-pad2.py,
which turns either table into new-primary.bin / new-backup.bin; nothing here touches a device.
"""
import argparse
import json
import math
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import common  # noqa: E402

B = common.LBA
# LAYOUT.md "Size rule": measured capacities (256 GB INSTALL.en.md:221, 512 GB persistent-boot.md:22, 1 TB the pad2 backup).
CAPACITIES = {64167936: '256GB', 124552192: '512GB', 257933312: '1TB'}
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


def align8(x):
    return -(-x // ALIGN) * ALIGN


def window_blocks(seed_gib):
    """PersistOverlay.h windowBlocks for a D GiB seed: one block per page + header + presence bitmap
    (pages = D * 262144; bitmap = ceil(pages / 32768) = 8*D). common.store_blocks over the same geometry."""
    pages = seed_gib * 262144
    assert common.store_blocks(pages) == pages + 8 * seed_gib + 1
    return common.store_blocks(pages)


def userdata_blocks(blocks):
    """Android keeps one eighth of the disk, on a power-of-two grid, clamped 16..128 GiB."""
    gib = blocks * B / 8 / 2 ** 30
    u = 2 ** round(math.log2(gib))
    return min(USERDATA_GIB_MAX, max(USERDATA_GIB_MIN, u)) * 262144


def capacity_of(blocks):
    return CAPACITIES.get(blocks)


def unique_guid(disk_guid, name, number):
    """Deterministic per-unit GUID (pad1's builder derives the ESP GUID the same way, build-gpt.py:122): a rebuild of the same
    stock table gives the same GUIDs; another unit (another disk GUID) gives different ones."""
    import uuid
    return uuid.uuid5(uuid.UUID(str(disk_guid)), f'piano pad2: {name} (LUN 0 partition {number})')


def table(blocks):
    """The default size-rule layout for LUN 0 with BLOCKS 4 KiB blocks: entries #34.. (userdata shrunk, esp, two roots,
    store, optional linux_area) plus every number the later stages pin: data-store-lba, ESP -H, the store bounds
    (window .. partition last).

    Raises ValueError for a capacity the rule refuses: unknown, a root below MIN_ROOT, no Data seed left, or a tail under
    TAIL_MIN (256 GB's documented escape hatches — dropping macos_root_b or a smaller userdata — are deliberate one-offs,
    not something the rule picks on its own)."""
    last_usable = blocks - 6
    if blocks not in CAPACITIES:
        raise ValueError(f'LUN 0 with {blocks} blocks: no measured capacity class ({sorted(CAPACITIES)}); the rule '
                         'refuses to guess — read the block count again (maintenance image /sys/block/sdX/size)')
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
    return {'blocks': blocks, 'capacity': capacity_of(blocks), 'first_usable': 6, 'last_usable': last_usable,
            'entries': entries, 'seed_gib': seed_gib, 'window_blocks': window, 'store_blocks': store_blocks_,
            'data_store_lba': data_store_lba, 'esp_first': esp_first, 'esp_blocks': ESP_BLOCKS,
            'store_bounds': (data_store_lba, store_last), 'tail_blocks': tail_blocks,
            'entries_used': 34 + len(entries) - 1}


def _gib(value, what, lo, hi):
    if not isinstance(value, int) or isinstance(value, bool) or not lo <= value <= hi:
        raise ValueError(f'{what}: expected whole GiB in [{lo}, {hi}], got {value!r}')
    return value


def triple_os(spec):
    """The triple-os layout (LAYOUT.md "Layout v3") of a unit profile's explicit SPEC: pad1's installed structure with
    this unit's sizes, in this order, ending in a reserved tail no tool may allocate. Spec keys: lun0_blocks,
    userdata_gib, esp_gib, pool_gib (the ONE APFS pool), linux_rootfs_gib, reserved_tail_blocks, order (must equal
    TRIPLE_OS_ORDER when present). Returns the same shape as table() plus 'kind' and 'reserved_tail'.

    macos_data is sized by pad1's store rule (the cutover kit, TRIPLE-OS-DISK-ARCHITECTURE.md §5.1): the bound store
    occupies W(pool) blocks, placed end-derived below a 1 GiB reserve (store_first = partition_last + 1 - reserve - W,
    NativeUfs.cpp:1748; pad1's installed store 90,734,586 = 124,552,186 + 1 - 262144 - W(128) reproduces), so the
    partition is align8(2047 + W + reserve) and the window lands at store_first + 2047 — the same arithmetic as the
    default rule's step 4. shared_data takes everything the reserved tail leaves, floored to 8 MiB: the tail can only
    end up larger than requested, never smaller.

    Raises ValueError for an unknown capacity, a size outside its bounds, or no room left for shared_data."""
    if not isinstance(spec, dict):
        raise ValueError('the triple-os spec must be a JSON object')
    order = spec.get('order', TRIPLE_OS_ORDER)
    if tuple(order) != TRIPLE_OS_ORDER:
        raise ValueError(f'order must be {list(TRIPLE_OS_ORDER)}, got {order!r}')
    blocks = spec.get('lun0_blocks')
    if blocks not in CAPACITIES:
        raise ValueError(f'LUN 0 with {blocks} blocks: no measured capacity class ({sorted(CAPACITIES)}); the profile '
                         'refuses to guess — read the block count again (maintenance image /sys/block/sdX/size)')
    last_usable = blocks - 6
    u_gib = _gib(spec.get('userdata_gib'), 'userdata_gib', USERDATA_GIB_MIN, USERDATA_GIB_MAX)
    esp_gib = _gib(spec.get('esp_gib'), 'esp_gib', 1, ESP_GIB_MAX)
    pool_gib = _gib(spec.get('pool_gib'), 'pool_gib', SEED_GIB_MIN, SEED_GIB_MAX)
    rootfs_gib = _gib(spec.get('linux_rootfs_gib'), 'linux_rootfs_gib', MIN_ROOT_BLOCKS // 262144, ROOTFS_GIB_MAX)
    tail = spec.get('reserved_tail_blocks')
    if not isinstance(tail, int) or isinstance(tail, bool) or not TAIL_MIN <= tail <= last_usable:
        raise ValueError(f'reserved_tail_blocks: expected blocks in [{TAIL_MIN}, {last_usable}], got {tail!r}')
    userdata_last = USERDATA_FIRST + u_gib * 262144 - 1
    esp_first, esp_blocks = align8(userdata_last + 1), esp_gib * 262144
    esp_last = esp_first + esp_blocks - 1
    md_first = align8(esp_last + 1)
    window = window_blocks(pool_gib)
    md_blocks = align8(STORE_FRONT_PAD + window + STORE_RESERVE)
    md_last = md_first + md_blocks - 1
    tailpad = md_blocks - (STORE_FRONT_PAD + window + STORE_RESERVE)
    data_store_lba = md_last + 1 - STORE_RESERVE - window
    assert data_store_lba == md_first + STORE_FRONT_PAD + tailpad
    lr_first = align8(md_last + 1)
    lr_last = lr_first + rootfs_gib * 262144 - 1
    sd_first = lr_last + 1
    sd_blocks = (last_usable - sd_first + 1 - tail) // ALIGN * ALIGN
    if sd_blocks < ALIGN:
        raise ValueError(f'no room for shared_data: {last_usable - sd_first + 1} blocks remain after linux_rootfs, '
                         f'the reserved tail asks {tail} — shrink a size or the tail')
    sd_last = sd_first + sd_blocks - 1
    real_tail = last_usable - sd_last
    entries = [
        {'index': 33, 'number': 34, 'name': 'userdata', 'first': USERDATA_FIRST, 'last': userdata_last,
         'blocks': u_gib * 262144, 'type_guid': USERDATA_TYPE, 'stock': True},
        {'index': 34, 'number': 35, 'name': 'esp', 'first': esp_first, 'last': esp_last, 'blocks': esp_blocks,
         'type_guid': ESP_TYPE},
        {'index': 35, 'number': 36, 'name': 'macos_data', 'first': md_first, 'last': md_last, 'blocks': md_blocks,
         'type_guid': MACOS_DATA_TYPE},
        {'index': 36, 'number': 37, 'name': 'linux_rootfs', 'first': lr_first, 'last': lr_last,
         'blocks': rootfs_gib * 262144, 'type_guid': LINUX_TYPE},
        {'index': 37, 'number': 38, 'name': 'shared_data', 'first': sd_first, 'last': sd_last, 'blocks': sd_blocks,
         'type_guid': SHARED_TYPE},
    ]
    return {'kind': TRIPLE_OS_MARKER, 'blocks': blocks, 'capacity': capacity_of(blocks), 'first_usable': 6,
            'last_usable': last_usable, 'entries': entries, 'seed_gib': pool_gib, 'window_blocks': window,
            'store_blocks': md_blocks, 'data_store_lba': data_store_lba, 'esp_first': esp_first,
            'esp_blocks': esp_blocks, 'store_bounds': (data_store_lba, md_last),
            'reserved_tail': {'first': sd_last + 1, 'last': last_usable, 'blocks': real_tail},
            'tail_blocks': real_tail, 'entries_used': 34 + len(entries) - 1}


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--blocks', type=int, default=257933312, help='LUN 0 block count in 4 KiB LBAs (default 1 TB)')
    p.add_argument('--triple-os', type=Path, help='a triple-os spec JSON (the committed template, serial filled in): build '
                   'that unit profile\'s layout instead of the default size rule')
    p.add_argument('--json', type=Path, help='output: the layout table, or with --triple-os the completed unit profile')
    a = p.parse_args()
    try:
        if a.triple_os:
            loaded = json.loads(a.triple_os.read_text())
            spec = loaded.get('layout_spec') if isinstance(loaded, dict) else None
            t = triple_os(spec if isinstance(spec, dict) else loaded)
        else:
            t = table(a.blocks)
    except (ValueError, OSError) as exc:
        raise SystemExit(str(exc)) from None
    lines = [f'LUN 0: {t["blocks"]} blocks = {t["blocks"] * B / 2 ** 30:.2f} GiB ({t["capacity"]}), '
             f'usable 6-{t["last_usable"]}, {t["entries_used"]} of {ENTRY_COUNT} entries used',
             f'Data seed D = {t["seed_gib"]} GiB, window W = {t["window_blocks"]} blocks, '
             f'data-store-lba = {t["data_store_lba"]}, store bounds {t["store_bounds"][0]}..{t["store_bounds"][1]}',
             f'ESP -H {t["esp_first"]}, unallocated tail {t["tail_blocks"]} blocks = {t["tail_blocks"] * B / 2 ** 30:.2f} GiB']
    if t.get('kind') == TRIPLE_OS_MARKER:
        rt = t['reserved_tail']
        lines[2] += f' (reserved tail {rt["first"]}-{rt["last"]}: no tool may allocate it)'
    for e in t['entries']:
        lines.append(f'  #{e["number"]:2d} {e["name"]:12} {e["first"]:>10}-{e["last"]:<10} {e["blocks"]:>10} blocks '
                     f'{e["blocks"] * B / 2 ** 30:8.2f} GiB  {e["type_guid"]}')
    print('\n'.join(lines))
    if a.json:
        a.json.parent.mkdir(parents=True, exist_ok=True)
        if a.triple_os:
            profile = dict(loaded if isinstance(loaded, dict) else {})
            profile['layout'] = json.loads(json.dumps(t))
            a.json.write_text(json.dumps(profile, indent=1) + '\n')
        else:
            a.json.write_text(json.dumps(t, indent=1) + '\n')


if __name__ == '__main__':
    main()
