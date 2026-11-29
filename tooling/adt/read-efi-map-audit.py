#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Decode DarwinBoot's /chosen EFI map audit from ioreg -l -x -w0 on stdin."""
import struct
import sys
from collections import Counter

from boot_args import EFI_MAP_AUDIT, EFI_MAP_AUDIT_BYTES

HEADER = struct.Struct('<8sIIQQQIIQQ')
DESCRIPTOR = struct.Struct('<IQQQ')
SLAB_BYTES = 1 << 21
PAGE_BYTES = 1 << 12
RANGES = (
    ('CMA', 0xe3800000, 0xf3800000),
    ('DXE', 0xbda00000, 0xd4e00000),
    ('FD', 0xa7000000, 0xa8000000),
)
# Format 2 (S4) appends the UEFI "Kernel" load area and the whole slabs of the upper DXE heap tail
# (0xd5100000..0xd7f00000 between hwfence and Piano_Log); the first 322 slab bytes keep format 1's order.
RANGES_S4 = (
    ('KERNEL', 0xa8000000, 0xb8000000),
    ('DXETAIL', 0xd5200000, 0xd7e00000),
)
FORMATS = {b'PIEFAUD1': RANGES, b'PIEFAUD2': RANGES + RANGES_S4}
SLABS = sum((end - base) // SLAB_BYTES for _, base, end in RANGES)
ERRORS = {2: 'invalid-map', 3: 'capacity', 4: 'invalid-descriptor'}


def report(record):
    if record is None:
        raise ValueError('not-recorded reason=absent')
    if not isinstance(record, bytes) or len(record) != EFI_MAP_AUDIT_BYTES:
        raise ValueError('invalid reason=property-size-or-type')
    if not any(record):
        raise ValueError('not-recorded reason=blank-slot')
    magic, status, attempt, key, size, stride, version, slabs, gop, gop_bytes = HEADER.unpack_from(record)
    if magic not in FORMATS or not 1 <= attempt <= 3:
        raise ValueError('invalid reason=header')
    ranges = FORMATS[magic]
    expected_slabs = sum((end - base) // SLAB_BYTES for _, base, end in ranges)
    metadata = f'attempt={attempt} key={key:#x} map_bytes={size} stride={stride} version={version}'
    if status in ERRORS:
        raise ValueError(f'{ERRORS[status]} {metadata}')
    if status != 1 or version != 1 or not size or stride < 40 or size % stride or slabs != expected_slabs:
        raise ValueError('invalid reason=metadata')
    count = size // stride
    slab_offset = HEADER.size + count * DESCRIPTOR.size
    tail = slab_offset + slabs
    if tail > len(record) or any(record[tail:]) or gop + gop_bytes >= 1 << 64:
        raise ValueError('invalid reason=extent')

    lines = [f'EFI_MAP status=complete {metadata} descriptors={count} slabs={slabs}']
    for index, (kind, base, pages, attr) in enumerate(
        DESCRIPTOR.iter_unpack(record[HEADER.size:slab_offset])
    ):
        if base % PAGE_BYTES or not pages or base + pages * PAGE_BYTES >= 1 << 64:
            raise ValueError(f'invalid reason=descriptor index={index}')
        lines.append(f'EFI_DESC index={index} type={kind} base={base:#x} pages={pages:#x} attr={attr:#018x}')

    gop_status = 'observed' if gop_bytes else 'unknown'
    lines += [
        f'OWNER kind=gop state={gop_status} base={gop:#x} end={gop + gop_bytes:#x}',
        'OWNER kind=secure-world state=unknown',
        'OWNER kind=vm state=unknown',
        f'OWNER kind=retained-dma state={"partial" if gop_bytes else "unknown"}',
    ]
    offset = slab_offset
    for name, first, limit in ranges:
        counts = Counter()
        for base in range(first, limit, SLAB_BYTES):
            flags = record[offset]
            offset += 1
            if flags & 0x80:
                raise ValueError(f'invalid reason=slab-flags base={base:#x}')
            runtime_type, runtime_attr, gap, overlap, other_type, missing_wb, gop_overlap = (
                (flags >> bit) & 1 for bit in range(7)
            )
            full = not (gap or overlap)
            efi = 'runtime' if runtime_type or runtime_attr else 'non-runtime' if full else 'unknown'
            counts[efi] += 1
            counts['gop'] += gop_overlap
            lines.append(
                f'SLAB range={name} base={base:#x} end={base + SLAB_BYTES:#x} efi={efi} '
                f'runtime_type={runtime_type} runtime_attr={runtime_attr} gap={gap} overlap={overlap} '
                f'conventional={int(full and not other_type)} wb={int(full and not missing_wb)} '
                f'gop_overlap={gop_overlap}'
            )
        lines.append(
            f'SUMMARY range={name} slabs={(limit - first) // SLAB_BYTES} '
            f'non_runtime={counts["non-runtime"]} runtime={counts["runtime"]} '
            f'unknown={counts["unknown"]} gop_overlap={counts["gop"]}'
        )
    return '\n'.join(lines)


def read_chosen(stream):
    prefix = f'"{EFI_MAP_AUDIT}" = '
    value = None
    for line in stream:
        prop = line.lstrip(' |\t').rstrip()
        if not prop.startswith(prefix):
            continue
        if value is not None:
            raise ValueError('invalid reason=duplicate-property')
        data = prop[len(prefix):]
        if not data.startswith('<') or not data.endswith('>'):
            raise ValueError('invalid reason=ioreg-hex')
        try:
            value = bytes.fromhex(data[1:-1])
        except ValueError as error:
            raise ValueError('invalid reason=ioreg-hex') from error
    return value


if __name__ == '__main__':
    try:
        print(report(read_chosen(sys.stdin)))
    except ValueError as error:
        sys.exit(f'EFI_MAP status={error}')
