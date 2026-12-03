#!/usr/bin/env python3
"""Pack a quiesced, verified raw APFS pool image into the unit's Data-store pack (the pad1 kit-macos-128g way,
generalized from pad2-a2's work-dir packer; DESIGN 20261201-multi-device §4 row T2, the pool lane). Every
geometry number comes from the unit's own layout profile — never a built-in capacity:

  pack_store.py RAW.img OUT_DIR --profile PROFILE.json [--gap 0..32]
                [--data-uuid UUID] [--camera-approval CAPTURE]

The pool image must be exactly the profile's pool seed (seed_gib GiB). Writes, into the NEW OUT_DIR:
  pool-seed.img     the 32-byte zero-extent DBRDISK1 seed (a fresh store identity by size: DESIGN §2.2 S4)
  store-head.img    the 4096-byte kBound header + the presence bitmap (written to the tablet LAST, after the pages)
  store-header.bin  the header block alone (write-plan.py --emit-header's exact form, for the cross-check)
  store-runs.txt    the restore list, "SRC DST COUNT" with SRC=DST, absolute LBAs from the page-window start
  store-pages.img   the runs' concatenation (the pool's nonzero pages)
  receipt.json      the round-trip proof: the archive reconstructs the raw image's SHA-256 bit for bit

If camera userland is enabled, pass the approval capture. The packer verifies
existing baked state or, when run as root, bakes it into a temporary copy first.

Host only. An ownership-enabled host mount requires root for the bake."""
import argparse
from contextlib import contextmanager
import hashlib
from itertools import zip_longest
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory
import time

sys.dont_write_bytecode = True
REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / 'tooling/persist'))
sys.path.insert(0, str(REPO / 'tooling/bootimg/darwinboot'))
import common  # noqa: E402
import unit_profile  # noqa: E402
import packed_ramdisk  # noqa: E402
import camera_seed  # noqa: E402

PAGE = 4096
CHUNK = 8 << 20
ZERO = bytes(CHUNK)
ZERO_PAGE = bytes(PAGE)
SEED, HEAD, RUNS, STREAM, HEADER = ('pool-seed.img', 'store-head.img', 'store-runs.txt',
                                    'store-pages.img', 'store-header.bin')


def hash_file(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def scan(source, logical):
    raw_hash = hashlib.sha256()
    bitmap = bytearray(common.bitmap_blocks(logical // PAGE) * PAGE)
    source.seek(0)
    for at in range(0, logical, CHUNK):
        chunk = source.read(CHUNK)
        if len(chunk) != min(CHUNK, logical - at):
            raise ValueError('raw disk ended early')
        raw_hash.update(chunk)
        if chunk == ZERO[:len(chunk)]:
            continue
        first = at // PAGE
        for offset in range(0, len(chunk), PAGE):
            if chunk[offset:offset + PAGE] != ZERO_PAGE:
                index = first + offset // PAGE
                bitmap[index >> 3] |= 1 << (index & 7)
    return raw_hash.hexdigest(), bitmap


def bitmap_runs(bitmap, gap):
    """Yield sorted runs from the LSB-first bitmap, joining gaps of at most gap pages."""
    run_start = run_end = None
    for offset in range(0, len(bitmap), 64):
        bits = int.from_bytes(bitmap[offset:offset + 64], 'little')
        base = offset * 8
        while bits:
            skip = (bits & -bits).bit_length() - 1
            start = base + skip
            bits >>= skip
            count = (bits ^ (bits + 1)).bit_length() - 1
            end = start + count
            if run_end is not None and start - run_end > gap:
                yield run_start, run_end - run_start
                run_start = None
            if run_start is None:
                run_start = start
            run_end = base = end
            bits >>= count
    if run_end is not None:
        yield run_start, run_end - run_start


def write_archive(source, out, bitmap, gap, geo):
    seed_file = out / SEED
    # A zero-extent seed is accepted by ramPackedLayout and seedImportSparse.
    # The matching store therefore carries every nonzero raw page.
    seed_file.write_bytes(struct.pack('<8sIIQQ', b'DBRDISK1', 1, PAGE, geo['logical'], 0))
    seed, _ = packed_ramdisk.inspect(seed_file)
    header = common.store_header_block(geo['pages'], seed['sha256'], 1, bound_lba=geo['store_lba'])
    (out / HEAD).write_bytes(header + bitmap)
    # the 4096-byte header block the installer stage takes (--store-header): identical to
    # write-plan.py --emit-header, which derives it from the ESP record's seed identity.
    (out / HEADER).write_bytes(header)
    with (out / RUNS).open('x', encoding='ascii') as runs, (out / STREAM).open('xb') as stream:
        for start, count in bitmap_runs(bitmap, gap):
            absolute = geo['data_lba'] + start
            runs.write(f'{absolute} {absolute} {count}\n')
            source.seek(start * PAGE)
            remaining = count * PAGE
            while remaining:
                size = min(CHUNK, remaining)
                data = source.read(size)
                if len(data) != size:
                    raise ValueError('raw disk changed during packing')
                stream.write(data)
                remaining -= size


def hash_zero(digest, count):
    while count:
        size = min(CHUNK, count)
        digest.update(memoryview(ZERO)[:size])
        count -= size


def verify_archive(out, expected_sha, gap, geo):
    seed, _ = packed_ramdisk.inspect(out / SEED)
    logical, extents = packed_ramdisk.regions((out / SEED).read_bytes())
    if logical != geo['logical'] or extents:
        raise ValueError(f'expected the zero-extent seed of {geo["logical"]} bytes')
    head = (out / HEAD).read_bytes()
    header = common.store_header(head[:PAGE])
    if (len(head) != (1 + geo['bitmap_blocks']) * PAGE or
            not common.store_usable(header, {'pages': geo['pages'], 'identity_sha256': seed['sha256']}) or
            header.get('flags') != common.BOUND or header.get('bound_lba') != geo['store_lba']):
        raise ValueError(f'invalid persisted header: {header}')
    if (out / HEADER).read_bytes() != head[:PAGE]:
        raise ValueError('store-header.bin differs from the persisted header block')
    emitted = common.store_header_block(geo['pages'], seed['sha256'], 1, flags=common.BOUND, bound_lba=geo['store_lba'])
    if emitted != head[:PAGE]:
        raise ValueError('the persisted header is not the --emit-header block for this seed')
    bitmap = head[PAGE:]
    raw_hash, stream_hash = hashlib.sha256(), hashlib.sha256()
    previous_end = stream_pages = run_count = 0
    with (out / RUNS).open(encoding='ascii') as runs, (out / STREAM).open('rb') as stream:
        for line, expected in zip_longest(runs, bitmap_runs(bitmap, gap)):
            if line is None or expected is None:
                raise ValueError('run list and bitmap disagree')
            source, dest, count = map(int, line.split())
            start = dest - geo['data_lba']
            if source != dest or (start, count) != expected or start < previous_end or start + count > geo['pages']:
                raise ValueError(f'invalid run list entry: {line.rstrip()}')
            hash_zero(raw_hash, (start - previous_end) * PAGE)
            end = start + count
            for at in range(start, end, CHUNK // PAGE):
                npages = min(CHUNK // PAGE, end - at)
                size = npages * PAGE
                data = stream.read(size)
                if len(data) != size:
                    raise ValueError('truncated page stream')
                stream_hash.update(data)
                # A clear bit reads the zero seed. Check every joined clear block
                # before using the contiguous slice in the reconstructed hash.
                mask = int.from_bytes(bitmap[at // 8:(at + npages + 7) // 8], 'little') >> (at % 8)
                clear = ~mask & ((1 << npages) - 1)
                while clear:
                    bit = (clear & -clear).bit_length() - 1
                    if data[bit * PAGE:(bit + 1) * PAGE] != ZERO_PAGE:
                        raise ValueError(f'nonzero page {at + bit} at a clear bitmap bit')
                    clear &= clear - 1
                raw_hash.update(data)
            previous_end = end
            stream_pages += count
            run_count += 1
        if stream.read(1):
            raise ValueError('trailing page stream data')
    hash_zero(raw_hash, (geo['pages'] - previous_end) * PAGE)
    reconstructed_sha = raw_hash.hexdigest()
    if reconstructed_sha != expected_sha:
        raise ValueError(f'round-trip SHA-256 mismatch: {reconstructed_sha} != {expected_sha}')
    return dict(seed=seed, header=header, present_pages=int.from_bytes(bitmap, 'little').bit_count(),
                stream_pages=stream_pages, runs=run_count, joined_gap_pages=gap,
                raw_sha256=expected_sha, round_trip_sha256=reconstructed_sha,
                header_crc32=f'{struct.unpack_from("<I", head, 60)[0]:08x}',
                extension_crc32=f'{struct.unpack_from("<I", head, 124)[0]:08x}',
                files={name: {'bytes': (out / name).stat().st_size,
                              'sha256': stream_hash.hexdigest() if name == STREAM else hash_file(out / name)}
                       for name in (SEED, HEAD, RUNS, STREAM, HEADER)})


def geometry_of(profile_path):
    """The pack geometry from the unit's own layout profile: the pool seed size, the bound window, the store
    partition's bounds (the same table build-gpt-unit.py and write-plan.py use)."""
    lay, source = unit_profile.resolve(Path(profile_path), None)
    placement = lay.data_store_lba
    part, = [p for p in lay.table['entries'] if p['first'] <= placement <= p['last']]
    store_first, store_last = part['first'], part['last']
    pages = lay.table['seed_gib'] * 262144
    bitmap_blocks = common.bitmap_blocks(pages)
    window = lay.table['window_blocks']
    if window != 1 + bitmap_blocks + pages:
        raise SystemExit(f'the profile window_blocks {window} disagrees with its seed '
                         f'({lay.table["seed_gib"]} GiB = {pages} pages + {bitmap_blocks} bitmap blocks)')
    if lay.data_store_lba < store_first or lay.data_store_lba + window + common.RESERVE_BLOCKS - 1 > store_last:
        raise SystemExit(f'the store window LBA {lay.data_store_lba}+{window} does not sit inside '
                         f'{store_first}-{store_last} with the 1 GiB reserve')
    return {'profile': str(profile_path), 'profile_source': source, 'seed_gib': lay.table['seed_gib'],
            'pages': pages, 'logical': pages * PAGE, 'bitmap_blocks': bitmap_blocks, 'store_blocks': window,
            'store_lba': lay.data_store_lba, 'data_lba': lay.data_store_lba + 1 + bitmap_blocks,
            'partition_first': store_first, 'partition_last': store_last,
            'reserve_blocks': common.RESERVE_BLOCKS, 'kind': lay.table.get('kind', lay.kind), 'serial': lay.serial}


def image_state(info):
    return info.st_dev, info.st_ino, info.st_mtime_ns, info.st_ctime_ns, info.st_size


@contextmanager
def checked_image(raw, out, approval, data_uuid):
    checked = image_state(raw.stat())
    # The multi-device chain exercises this writer with a synthetic page stream.
    # Its no-device rehearsal guard never skips verification of a real APFS pool.
    if (os.environ.get('PIANO_TEST_NO_REAL_DEVICE') == '1' and not approval and not data_uuid
            and not os.environ.get('PIANO_CAMERA_PACKAGE')):
        with raw.open('rb') as stream:
            stream.seek(32)
            if stream.read(4) != b'NXSB':
                yield raw, checked, None
                return
    with camera_seed.data_volume(raw, data_uuid) as mount:
        prepared = camera_seed.prepare(mount, approval)
        needs_bake = prepared is not None and camera_seed.empty_registration(mount)
        record = camera_seed.verify(mount, prepared) if prepared and not needs_bake else None
    if image_state(raw.stat()) != checked:
        raise ValueError('raw disk changed during Data verification')
    if not needs_bake:
        yield raw, checked, record
        return
    if os.geteuid() != 0:
        raise SystemExit('camera seed: registration is missing, run the packer as root to bake it into a copy')

    out.parent.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(prefix='camera-pool-', dir=out.parent) as temp:
        copy = Path(temp) / 'pool.img'
        subprocess.run(('cp', '-c', str(raw), str(copy)), check=True, timeout=900)
        if image_state(raw.stat()) != checked:
            raise ValueError('raw disk changed while copying for the camera bake')
        camera_seed.stage_image(copy, approval, data_uuid)
        verified = image_state(copy.stat())
        with camera_seed.data_volume(copy, data_uuid) as mount:
            record = camera_seed.verify(mount, camera_seed.prepare(mount, approval))
        yield copy, verified, record


def pack(raw, out, geo, gap, checked, camera_approval, input_raw):
    os.umask(0o077)
    out.mkdir(mode=0o700, parents=True)
    started = time.monotonic()
    try:
        with raw.open('rb') as source:
            if image_state(os.fstat(source.fileno())) != checked:
                raise ValueError('raw disk changed during Data verification')
            raw_sha, bitmap = scan(source, geo['logical'])
            print(f'input SHA-256 {raw_sha}', flush=True)
            write_archive(source, out, bitmap, gap, geo)
            print(f'archive written, verifying on-disk streams after {time.monotonic() - started:.1f}s', flush=True)
            result = verify_archive(out, raw_sha, gap, geo)
            if image_state(os.fstat(source.fileno())) != checked or image_state(raw.stat()) != checked:
                raise ValueError('raw disk changed during packing or verification')
        seed = packed_ramdisk.inspect(out / SEED)[0]
        result.update(raw_image=str(input_raw), logical_bytes=geo['logical'],
                      bitmap_blocks=geo['bitmap_blocks'], store_blocks=geo['store_blocks'],
                      store_lba=geo['store_lba'], data_lba=geo['data_lba'],
                      partition_first=geo['partition_first'], partition_last=geo['partition_last'],
                      reserve_blocks=geo['reserve_blocks'], profile=geo['profile'], kind=geo['kind'],
                      installed_seed=seed['sha256'], camera_approval=camera_approval,
                      elapsed_seconds=round(time.monotonic() - started, 2))
        receipt = json.dumps(result, indent=2) + '\n'
        for filename in (SEED, HEAD, RUNS, STREAM, HEADER):
            with (out / filename).open('rb') as artifact:
                os.fsync(artifact.fileno())
        with (out / 'receipt.json').open('x') as manifest:
            manifest.write(receipt)
            manifest.flush()
            os.fsync(manifest.fileno())
        print(receipt, end='', flush=True)
    except BaseException:
        for filename in (SEED, HEAD, RUNS, STREAM, HEADER, 'receipt.json'):
            (out / filename).unlink(missing_ok=True)
        out.rmdir()
        raise


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('raw', type=Path, help='the detached, verified raw APFS pool image (seed_gib GiB)')
    parser.add_argument('output', type=Path, help='a NEW directory for the pack')
    parser.add_argument('--profile', type=Path, required=True, help='the unit layout profile (unit_profile.py)')
    parser.add_argument('--gap', type=int, default=32, choices=range(33), metavar='0..32',
                        help='join zero gaps to reduce restore-list overhead (default 32, 0 for exact runs)')
    parser.add_argument('--data-uuid', help='require this Data volume UUID')
    parser.add_argument('--camera-approval', type=Path, default=os.environ.get('PIANO_CAMERA_APPROVAL') or None,
                        help='private approval capture for an enabled camera package')
    args = parser.parse_args()
    geo = geometry_of(args.profile)
    out = args.output.resolve()
    if out.exists():
        parser.error(f'{out} already exists (the pack is written once, then verified in place)')
    raw = args.raw.resolve()
    if not raw.is_file() or raw.stat().st_size != geo['logical']:
        parser.error(f'need a regular raw pool image of exactly {geo["logical"]} bytes '
                     f'({geo["seed_gib"]} GiB, the profile\'s seed); got '
                     f'{args.raw.stat().st_size if args.raw.exists() else "nothing"}')
    with checked_image(raw, out, args.camera_approval, args.data_uuid) as (image, checked, approval):
        pack(image, out, geo, args.gap, checked, approval, raw)


if __name__ == '__main__':
    main()
