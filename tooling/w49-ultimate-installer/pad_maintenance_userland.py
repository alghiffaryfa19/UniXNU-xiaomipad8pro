"""Read the installed staging manifest from a quiesced, zero-seed Piano Data store.

The APFS metadata walk follows the local read-only apfs-extract.py from the
2026-12-03 camera-sysext pack proof. Reads here are limited to the Data volume
and the catalog ranges needed to resolve one file.
"""

import base64
from functools import lru_cache
import re
import stat
import struct

from pad_userland import STAGE, check

BLOCK = 4096
MANIFEST_LIMIT = 1 << 20
OID_MASK = (1 << 60) - 1


def fletcher64(data):
    low = high = 0
    for word, in struct.iter_unpack("<I", data):
        low += word
        high += low
    mod = 0xffffffff
    first = mod - (low + high) % mod
    return struct.pack("<II", first, mod - (low + first) % mod)


def field(fmt, data, offset):
    return struct.unpack_from("<" + fmt, data, offset)[0]


def node_entries(data, fixed):
    flags, level, count, toc_offset, toc_size = struct.unpack_from("<HHIHH", data, 32)
    width = 4 if fixed else 8
    check(bool(flags & 4) == fixed and count * width <= toc_size, "Malformed APFS B-tree table")
    toc = 56 + toc_offset
    keys = toc + toc_size
    values = BLOCK - (40 if flags & 1 else 0)
    check(keys <= values, "APFS B-tree table exceeds its block")
    for offset in range(toc, toc + count * width, width):
        if fixed:
            key, value = struct.unpack_from("<HH", data, offset)
            key_size, value_size = 16, 8 if level else 16
        else:
            key, key_size, value, value_size = struct.unpack_from("<4H", data, offset)
        if not value_size or value == 0xffff:
            continue
        start, end = keys + key, values - value
        check(keys <= start <= start + key_size <= end <= end + value_size <= values,
              "APFS B-tree entry exceeds its block")
        yield level, data[start:start + key_size], data[end:end + value_size]


class Apfs:
    def __init__(self, read, pages):
        self.read = read
        self.pages = pages
        self.cached = lru_cache(maxsize=512)(self.metadata)

    def metadata(self, page, kinds):
        check(0 <= page < self.pages, f"APFS block outside Data store: {page}")
        data = self.read(page, 1)
        check(len(data) == BLOCK and data[:8] == fletcher64(data[8:]), f"Bad APFS checksum at block {page}")
        check(field("I", data, 24) & 0xffff in kinds, f"Unexpected APFS object at block {page}")
        return data

    def superblock(self):
        first = self.cached(0, (1,))
        pages = field("Q", first, 40)
        desc_count = field("I", first, 104)
        desc_start = field("q", first, 112)
        check(first[32:36] == b"NXSB" and field("I", first, 36) == BLOCK and
              0 < desc_start < desc_start + desc_count <= pages <= self.pages and desc_count <= 1024,
              "Unsupported APFS checkpoint geometry")
        best = first
        for start in range(desc_start, desc_start + desc_count, 64):
            count = min(64, desc_start + desc_count - start)
            ring = self.read(start, count)
            check(len(ring) == count * BLOCK, "Short APFS checkpoint read")
            for offset in range(0, len(ring), BLOCK):
                block = ring[offset:offset + BLOCK]
                if (block[32:36] == b"NXSB" and block[72:88] == first[72:88]
                        and field("Q", block, 16) > field("Q", best, 16)):
                    check(block[:8] == fletcher64(block[8:]), "Newer APFS checkpoint checksum failed")
                    best = block
        return best

    def omap(self, omap_block, oid, xid):
        root = self.cached(omap_block, (0xb,))
        page = field("Q", root, 48)
        for _ in range(16):
            entries = node_entries(self.cached(page, (2, 3)), fixed=True)
            chosen = None
            for level, key, value in entries:
                current = struct.unpack_from("<QQ", key)
                if current > (oid, xid):
                    break
                if level or current[0] == oid:
                    chosen = level, value
            if chosen is None:
                return None
            level, value = chosen
            if level == 0:
                return None if field("I", value, 0) & 1 else field("Q", value, 8)
            page = field("Q", value, 0)
        raise ValueError("APFS object map exceeds depth limit")

    def data_catalog(self):
        sb = self.superblock()
        xid, omap = field("Q", sb, 16), field("Q", sb, 160)
        volumes = field("I", sb, 180)
        check(0 < volumes <= 100, "Invalid APFS volume count")
        data_volumes = []
        for index in range(volumes):
            oid = field("Q", sb, 184 + 8 * index)
            if not oid:
                continue
            page = self.omap(omap, oid, xid)
            check(page is not None, f"Missing APFS volume object {oid}")
            volume = self.cached(page, (0xd,))
            check(volume[32:36] == b"APSB", "Invalid APFS volume superblock")
            if volume[704:960].split(b"\0", 1)[0] == b"Data" and field("H", volume, 0x3c4) in (0, 0x40):
                data_volumes.append(volume)
        check(len(data_volumes) == 1, "APFS container needs exactly one Data volume")
        volume, = data_volumes
        omap, root = struct.unpack_from("<QQ", volume, 128)
        return omap, root, field("Q", volume, 16)

    def records(self, catalog, tree, oid, depth=0):
        omap, _, xid = catalog
        check(depth < 16, "APFS catalog exceeds depth limit")
        page = self.omap(omap, tree, xid)
        check(page is not None, f"Missing APFS catalog object {tree}")
        previous = None
        for level, key, value in node_entries(self.cached(page, (2, 3)), fixed=False):
            packed = field("Q", key, 0)
            current = packed & OID_MASK
            if level:
                # An object's records can span the boundary between two children.
                if previous is not None and current >= oid:
                    yield from self.records(catalog, previous, oid, depth + 1)
                if current > oid:
                    return
                previous = field("Q", value, 0)
            elif current == oid:
                yield packed >> 60, key, value
            elif current > oid:
                return
        if previous is not None:
            yield from self.records(catalog, previous, oid, depth + 1)

    def file(self, path):
        catalog = self.data_catalog()
        _, tree, _ = catalog
        oid = 2
        for part in path.strip("/").split("/"):
            matches = [
                field("Q", value, 0) for kind, key, value in self.records(catalog, tree, oid)
                if kind == 9 and (key[12:] == part.encode() + b"\0" or key[10:] == part.encode() + b"\0")
            ]
            check(len(matches) == 1, f"Expected one APFS directory entry for {part!r} in {path}")
            oid, = matches
        inodes = [v for kind, _, v in self.records(catalog, tree, oid) if kind == 3]
        check(len(inodes) == 1, f"Missing or ambiguous APFS inode for {path}")
        inode, = inodes
        check(stat.S_ISREG(field("H", inode, 80)), f"APFS manifest is not a regular file: {path}")
        stream = field("Q", inode, 8)
        size = field("Q", inode, 84)
        if len(inode) >= 96:
            count = field("H", inode, 92)
            offset = 96 + 4 * count
            for index in range(count):
                kind, _, length = struct.unpack_from("<BBH", inode, 96 + 4 * index)
                if kind == 8:
                    check(length >= 8, "Malformed APFS data-stream inode field")
                    size = field("Q", inode, offset)
                    break
                offset += (length + 7) & ~7
        check(0 < size <= MANIFEST_LIMIT, f"Unsupported APFS manifest length: {size}")
        extents = sorted((field("Q", key, 8), field("Q", value, 0) & OID_MASK, field("Q", value, 8))
                         for kind, key, value in self.records(catalog, tree, stream) if kind == 8)
        data = bytearray()
        for logical, length, physical in extents:
            check(logical == len(data) and 0 < length <= MANIFEST_LIMIT and length % BLOCK == 0
                  and 0 < physical <= self.pages - length // BLOCK, "Invalid APFS manifest extent")
            data.extend(self.read(physical, min(length, size - logical + BLOCK - 1) // BLOCK))
            if len(data) >= size:
                return bytes(data[:size])
        raise ValueError("APFS manifest has no complete uncompressed data stream")


DATA_PARTITION = r"""( set -eu;
for disk in /sys/block/sd*; do
    case "$(readlink -f "$disk/device")" in
        *1d84000*:0) test "$(cat "$disk/queue/logical_block_size")" = 4096 || exit 1 ;;
        *) continue ;;
    esac;
    for part in /sys/class/block/"${disk##*/}"[0-9]*; do
        grep -qx PARTNAME=macos_data "$part/uevent" || continue;
        printf '%s%s %s %s %s\n' PIANO_DATA_ PART "${part##*/}" "$(cat "$part/start")" "$(cat "$part/size")";
    done;
done )"""


class Store:
    """Map logical APFS reads through the NativeRamBlock presence bitmap."""

    def __init__(self, read, first, seed, common):
        self.read_blocks, self.pages = read, seed["pages"]
        head = common.store_header(read(0, 1))
        check(head.get("bound_lba") == first and common.store_usable(head, seed),
              "Installed Data store header or seed binding does not match the ESP")
        self.data_offset = 1 + common.bitmap_blocks(self.pages)
        self.bitmap = lru_cache(maxsize=64)(lambda block: read(1 + block, 1))

    def read(self, start, count):
        check(0 <= start <= start + count <= self.pages, "Read outside the logical Data store")
        result = bytearray(count * BLOCK)
        def present(index):
            page = start + index
            block, byte = divmod(page // 8, BLOCK)
            return self.bitmap(block)[byte] & (1 << (page % 8))

        offset = 0
        while offset < count:
            if not present(offset):
                offset += 1
                continue
            end = offset + 1
            while end < count and present(end):
                end += 1
            data = self.read_blocks(self.data_offset + start + offset, end - offset)
            check(len(data) == (end - offset) * BLOCK, "Short Data store read")
            result[offset * BLOCK:end * BLOCK] = data
            offset = end
        return bytes(result)


def maintenance_manifest(run, seed, common):
    check(seed and seed["extents"] == 0, "Maintenance reader requires a bound zero-extent Data seed")
    partition = run.ms(DATA_PARTITION)
    matches = re.findall(r"^PIANO_DATA_PART (sd[a-z]+[0-9]+) (\d+) (\d+)$", partition.stdout, re.M)
    check(partition.returncode == 0 and len(matches) == 1, "Maintenance cannot identify a unique macos_data partition")
    node, start, sectors = matches[0]
    start, sectors = int(start), int(sectors)
    check(start % 8 == sectors % 8 == 0 and (start // 8, sectors // 8) == run.unit.data_partition,
          "Maintenance macos_data geometry differs from the selected unit")
    first = common.store_first((start + sectors) // 8 - 1, seed["store_blocks"])
    relative = first - start // 8
    check(relative >= 0 and relative + seed["store_blocks"] <= sectors // 8,
          "Data store window is outside macos_data")

    def read(relative_block, count):
        check(0 < count and 0 <= relative_block <= relative_block + count <= seed["store_blocks"],
              "Read outside the bound Data store")
        data = bytearray()
        for i in range(0, count, 64):
            size = min(64, count - i)
            cmd = (f"( set -eo pipefail; printf '%s%s\\n' PIANO_DATA_ BEGIN; "
                   f"dd if=/dev/{node} bs={BLOCK} skip={relative + relative_block + i} count={size} 2>/dev/null "
                   "| /bin/busybox base64; "
                   "printf '%s%s\\n' PIANO_DATA_ END )")
            result = run.ms(cmd, timeout=30, sensitive=True)
            match = re.search(r"^PIANO_DATA_BEGIN\n([A-Za-z0-9+/=\n]+)^PIANO_DATA_END$", result.stdout, re.M)
            check(result.returncode == 0 and match, f"Maintenance block read failed at {relative_block + i}")
            part = base64.b64decode(match[1].replace("\n", ""), validate=True)
            check(len(part) == size * BLOCK, f"Short maintenance block read at {relative_block + i}")
            data.extend(part)
        return bytes(data)

    store = Store(read, first, seed, common)
    return Apfs(store.read, store.pages).file(f"{STAGE}/manifest.tsv").decode()
