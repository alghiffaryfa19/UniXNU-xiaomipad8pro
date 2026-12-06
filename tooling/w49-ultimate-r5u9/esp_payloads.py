"""Replace FAT payloads while preserving every byte outside their extents and allocation metadata."""
from pathlib import PurePosixPath
import os
import stat
import struct
import subprocess

from release import sha


def replace_esp_payloads(Fat, reference, image, before_files, replacements):
    tmp = image.with_name("esp.building")
    subprocess.run(["/bin/cp", "-c", reference, tmp], check=True)
    os.chflags(tmp, tmp.stat().st_flags & ~stat.UF_IMMUTABLE)
    tmp.chmod(0o600)
    fat = Fat(tmp)
    vol = fat.scan()
    ranges = []


    def fat_cell(cluster, new_value):
        for start in fat.fat_off:
            ranges.append((start + 4 * cluster, start + 4 * cluster + 4))
        fat.set_fat(cluster, new_value)


    def replace_payload(path, data):
        key = PurePosixPath(path)
        row = vol[str(key.parent) + '/']['entries'][key.name]
        old = row['chain']
        old_size = row['size']
        old_bytes = b''.join(bytes(fat.data[lo:hi]) for lo, hi in map(fat.cluster_bytes, old))[:old_size]
        assert sha(old_bytes) == before_files[path]
        need = (len(data) + fat.csize - 1) // fat.csize
        chain = old[:need]
        if need > len(old):
            fresh = fat._alloc(need - len(old))
            for cluster in fresh:
                for offset in fat.fat_off:
                    ranges.append((offset + 4 * cluster, offset + 4 * cluster + 4))
            fat_cell(old[-1], fresh[0])
            chain += fresh
        elif need < len(old):
            fat_cell(chain[-1], 0x0fffffff)
            for cluster in old[need:]:
                fat_cell(cluster, 0)
        for i, cluster in enumerate(chain):
            lo, _ = fat.cluster_bytes(cluster)
            piece = data[i * fat.csize:(i + 1) * fat.csize]
            if fat.data[lo:lo + len(piece)] != piece:
                fat.data[lo:lo + len(piece)] = piece
            ranges.append((lo, lo + len(piece)))
        if old_size != len(data):
            struct.pack_into('<I', fat.data, row['off'] + 28, len(data))
            ranges.append((row['off'] + 28, row['off'] + 32))
        return {'before_clusters': len(old), 'clusters': len(chain), 'size': len(data)}


    layout = {k: replace_payload(k, v) for k, v in replacements.items()}
    # Keep the FAT32 free-space summary in sync with the allocation table.
    info_sector, backup_sector = struct.unpack_from('<HH', fat.data, 48)
    free_clusters = 0
    next_free = 0xffffffff
    fat_start = fat.fat_off[0]
    for index, (entry,) in enumerate(struct.iter_unpack(
            '<I', fat.data[fat_start + 8:fat_start + 4 * (fat.clusters + 2)]), 2):
        if entry & 0x0fffffff == 0:
            free_clusters += 1
            next_free = min(next_free, index)
    for sector in (info_sector, backup_sector + info_sector):
        offset = sector * fat.sector
        if sector != info_sector and fat.data[offset:offset + 4] != b'RRaA':
            continue
        assert fat.data[offset:offset + 4] == b'RRaA'
        assert fat.data[offset + 484:offset + 488] == b'rrAa'
        struct.pack_into('<II', fat.data, offset + 488, free_clusters, next_free)
        ranges.append((offset + 488, offset + 496))
    fat.flush()
    del fat, vol
    extents = []
    for lo, hi in sorted(ranges):
        if extents and lo <= extents[-1][1]:
            extents[-1][1] = max(hi, extents[-1][1])
        else:
            extents.append([lo, hi])
    unchanged = 0
    with tmp.open('rb') as new, (reference).open('rb') as old:
        for lo, hi in [*extents, (tmp.stat().st_size, tmp.stat().st_size)]:
            if old.tell() < lo:
                while old.tell() < lo:
                    count = min(4 << 20, lo - old.tell())
                    assert old.read(count) == new.read(count)
                    unchanged += count
            new.seek(hi)
            old.seek(hi)
    assert unchanged + sum(hi - lo for lo, hi in extents) == tmp.stat().st_size
    os.replace(tmp, image)
    return layout, extents, unchanged
