#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Origin: adapted from yzddmr6/onepluspad-2pro-macos image/trust_gate.py (BSD-2-Clause-Patent); the
# MACHINV1 inventory format, the version-2 trust cache layout, the CodeDirectory ranking and the
# coverage gate follow that design. Piano adaptation: the gate validates a final Mach-O inventory
# against the DarwinBoot sidecar trust bundle (kernel.macho.trustcache, tooling/k273/make-trust.py)
# instead of parsing packed boot payloads, so both sides are host-testable without an APFS VM.
"""Validate a Mach-O inventory against a piano trust bundle: every signable slice's CDHash must be trusted.

    trust_gate.py --inventory inventory.json --bundle kernel.macho.trustcache
    trust_gate.py --inventory inventory.json --base-bundle BASE --write-trustcache OUT

The inventory is the JSON written beside a scan (records: path, cpu, subtype, filetype, hash_type,
cdhash). Unsigned GPU shaders, boot kernel images and unselected x86 FAT slices are recorded
separately; any unsigned ARM64 userspace image fails the gate.
"""
import argparse
import hashlib
import json
import struct
import sys
import uuid
from pathlib import Path


def inventory_records(path):
    """Parse the MACHINV1 stream the scanner (macho_inventory.c) writes; same selection rule as the reference."""
    records = []
    with Path(path).open('rb') as f:
        if f.read(8) != b'MACHINV1':
            raise ValueError(f'{path}: incomplete Mach-O inventory')
        while True:
            header = f.read(20)
            if len(header) != 20:
                raise ValueError(f'{path}: truncated inventory')
            length, cpu, sub, kind, size = struct.unpack('<5I', header)
            if not length:
                break
            name = f.read(length).decode('utf-8', 'surrogateescape')
            blob = f.read(size)
            if len(blob) != size:
                raise ValueError(f'{name}: truncated signature')
            directories = []
            if size:
                magic, total, count = struct.unpack_from('>III', blob)
                if magic != 0xfade0cc0 or total > size or 12 + count * 8 > total:
                    raise ValueError(f'{name}: invalid embedded signature')
                for i in range(count):
                    slot, at = struct.unpack_from('>II', blob, 12 + i * 8)
                    if at + 8 > total:
                        raise ValueError(f'{name}: invalid signature slot')
                    tag, n = struct.unpack_from('>II', blob, at)
                    if at + n > total:
                        raise ValueError(f'{name}: invalid signature length')
                    if tag != 0xfade0c02:
                        continue
                    if n < 44:
                        raise ValueError(f'{name}: short CodeDirectory')
                    algorithm = blob[at + 37]
                    hashes = {1: 'sha1', 2: 'sha256', 3: 'sha256', 4: 'sha384'}
                    if algorithm not in hashes:
                        raise ValueError(f'{name}: unsupported CodeDirectory hash {algorithm}')
                    digest = hashlib.new(hashes[algorithm], blob[at:at + n]).digest()[:20]
                    directories.append((algorithm, digest.hex()))
            # XNU prefers full SHA-256 over truncated SHA-256, and SHA-384 over either.
            rank = {1: 1, 3: 2, 2: 3, 4: 4}
            best = max(directories, key=lambda d: rank[d[0]]) if directories else (0, None)
            records.append(dict(path=name, cpu=cpu, subtype=sub, filetype=kind, hash_type=best[0], cdhash=best[1]))
    return records


def modules(blob):
    """Split a trust bundle (u32 count, u32 offsets[count], modules) into its modules."""
    count, = struct.unpack_from('<I', blob)
    if count < 1 or 4 + 4 * count > len(blob):
        raise ValueError('Invalid trust-cache module table')
    starts = struct.unpack_from(f'<{count}I', blob, 4)
    if starts[0] != 4 + 4 * count or list(starts) != sorted(set(starts)):
        raise ValueError('Invalid trust-cache offsets')
    return [blob[a:b] for a, b in zip(starts, (*starts[1:], len(blob)))]


def check_module(module, what='module'):
    """A complete version-2 trust cache module (the same check as tooling/k273/make-trust.py)."""
    if len(module) < 24 or struct.unpack_from('<I', module)[0] != 2 or \
            len(module) != 24 + struct.unpack_from('<I', module, 20)[0] * 24:
        raise ValueError(f'{what}: not a complete version-2 trust cache')
    return module


def trusted(blob):
    """The (cdhash, hash_type) set a bundle trusts."""
    hashes = set()
    for module in modules(blob):
        version, _, count = struct.unpack_from('<I16sI', module)
        if version != 2 or len(module) != 24 + 24 * count:
            raise ValueError('Expected version-2 trust cache')
        for i in range(count):
            at = 24 + 24 * i
            hashes.add((module[at:at + 20].hex(), module[at + 20]))
    return hashes


def signable_records(records, root_prefix='/image/OS'):
    """Split records into the ones a trust cache must carry and the recorded exclusions."""
    # Inventory every slice. Unsigned GPU executables and boot-kernel images
    # have no AMFI CodeDirectory; do not manufacture a userspace hash for them.
    # A foreign unsigned FAT slice is not selected when a signed ARM64 slice
    # exists. An unsigned ARM64 userspace image always fails the gate.
    arm64 = {r['path'] for r in records if r['cpu'] == 0x100000c and r['cdhash']}
    checked, excluded = [], []
    for r in records:
        reason = None
        if not r['cdhash']:
            if r['cpu'] == 0x1000013 and r['filetype'] == 13:
                reason = 'MH_GPU_EXECUTE shader (GPU ISA)'
            elif r['path'].startswith(f'{root_prefix}/System/Library/Kernels/') and \
                    (r['subtype'] & 0x40000000 or r['cpu'] == 0x1000007):
                reason = 'boot kernel image (IMG4 authentication, no AMFI CodeDirectory)'
            elif r['cpu'] in (7, 0x1000007) and r['path'] in arm64:
                reason = 'unselected x86 FAT slice; signed ARM64 slice checked'
        if reason:
            excluded.append(dict(r, reason=reason))
        else:
            checked.append(r)
    return checked, excluded


def make_trust(records, base):
    """The own module to prepend to a base bundle, built from the inventory records."""
    records, _ = signable_records(records)
    missing = [r for r in records if not r['cdhash']]
    if missing:
        raise ValueError('Unsigned Mach-O files: ' + ', '.join(r['path'] for r in missing))
    entries = sorted({(r['cdhash'], r['hash_type']) for r in records} - trusted(base))
    raw = b''.join(bytes.fromhex(h) + bytes([t, 0, 0, 0]) for h, t in entries)
    identifier = uuid.uuid5(uuid.NAMESPACE_URL, 'unixnu-piano:' + hashlib.sha256(raw).hexdigest())
    own = struct.pack('<I16sI', 2, identifier.bytes, len(entries)) + raw
    layers = [own, *modules(base)]
    starts = []
    at = 4 + 4 * len(layers)
    for layer in layers:
        starts.append(at)
        at += len(layer)
    return struct.pack(f'<{len(layers) + 1}I', len(layers), *starts) + b''.join(layers)


def coverage(inventory, bundle):
    """Every signable record must be in the bundle's trusted set; return the missing ones."""
    records, excluded = signable_records(inventory['records'])
    hashes = trusted(bundle)
    absent = [r for r in records if (r['cdhash'], r['hash_type']) not in hashes]
    for r in absent:
        print(f"MISSING: {r['path']} cpu={r['cpu']:#x} cdhash={r['cdhash'] or 'UNSIGNED'}")
    print(f"{'FAIL' if absent else 'PASS'}: {len(inventory['records'])} Mach-O slices, "
          f"{len(excluded)} recorded separately, {len(absent)} missing")
    return absent


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--inventory', type=Path, required=True, help='inventory.json of a final scan')
    parser.add_argument('--bundle', type=Path, help='the trust bundle to check coverage against')
    parser.add_argument('--base-bundle', type=Path, help='base bundle for --write-trustcache')
    parser.add_argument('--write-trustcache', type=Path, help='write the bundle with the inventory records added')
    args = parser.parse_args()
    inventory = json.loads(args.inventory.read_text())
    if args.bundle:
        if coverage(inventory, args.bundle.read_bytes()):
            sys.exit(1)
    if args.write_trustcache:
        if not args.base_bundle:
            parser.error('--write-trustcache requires --base-bundle')
        args.write_trustcache.write_bytes(make_trust(inventory['records'], args.base_bundle.read_bytes()))


if __name__ == '__main__':
    main()
