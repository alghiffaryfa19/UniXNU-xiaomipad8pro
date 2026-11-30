#!/usr/bin/env python3
"""The pad2 size rule (the 2026-11-30 pad2 design, LAYOUT.md "Size rule"): one function from LUN 0's block count to the
partition table to build, so every storage capacity of this model gets the same designed layout. The table depends on B alone —
RAM (8/12/16/24 GB) and HyperOS (3/4) change nothing here (MULTICONFIG.md: RAM sizes the DarwinBoot window and the driver pools,
the OS version selects the known-sets; nothing in the GPT path reads either).

Everything is 4 KiB LBAs (LUN 0 is 4 KiB-native, getvar logical-block-size 0x1000). New partitions align to 8 MiB (2048 blocks),
a superset of 1 MiB and 128 KiB. `userdata` keeps its stock start, type GUID, unique GUID and attributes; only its end moves.
Entries 1-33 keep their indexes, numbers and LBAs byte for byte; the backup GPT stays at the end of the disk.

  layout-pad2.py [--blocks LUN0_BLOCKS] [--json OUT.json]

prints the table for a capacity (257933312 = 1 TB by default) and refuses a capacity the rule cannot serve. The stock GPT of the
1 TB unit is read by build-gpt-pad2.py, which turns this table into new-primary.bin / new-backup.bin; nothing here touches a device.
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
    """The layout for LUN 0 with BLOCKS 4 KiB blocks: entries #34.. (userdata shrunk, esp, two roots, store, optional
    linux_area) plus every number the later stages pin: data-store-lba, ESP -H, the store bounds (window .. partition last).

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


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--blocks', type=int, default=257933312, help='LUN 0 block count in 4 KiB LBAs (default 1 TB)')
    p.add_argument('--json', type=Path)
    a = p.parse_args()
    try:
        t = table(a.blocks)
    except ValueError as exc:
        raise SystemExit(str(exc)) from None
    lines = [f'LUN 0: {t["blocks"]} blocks = {t["blocks"] * B / 2 ** 30:.2f} GiB ({t["capacity"]}), '
             f'usable 6-{t["last_usable"]}, {t["entries_used"]} of {ENTRY_COUNT} entries used',
             f'Data seed D = {t["seed_gib"]} GiB, window W = {t["window_blocks"]} blocks, '
             f'data-store-lba = {t["data_store_lba"]}, store bounds {t["store_bounds"][0]}..{t["store_bounds"][1]}',
             f'ESP -H {t["esp_first"]}, unallocated tail {t["tail_blocks"]} blocks = {t["tail_blocks"] * B / 2 ** 30:.2f} GiB']
    for e in t['entries']:
        lines.append(f'  #{e["number"]:2d} {e["name"]:12} {e["first"]:>10}-{e["last"]:<10} {e["blocks"]:>10} blocks '
                     f'{e["blocks"] * B / 2 ** 30:8.2f} GiB  {e["type_guid"]}')
    print('\n'.join(lines))
    if a.json:
        a.json.parent.mkdir(parents=True, exist_ok=True)
        a.json.write_text(json.dumps(t, indent=1) + '\n')


if __name__ == '__main__':
    main()
