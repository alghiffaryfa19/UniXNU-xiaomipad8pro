#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Validate a linked k27 KC or check the external builder source before running it."""
import argparse
import ast
import json
import plistlib
import struct
import sys
import tokenize
from pathlib import Path
from xml.etree import ElementTree
from xml.parsers.expat import ExpatError

PAGE_SIZE = 0x4000
MACH_HEADER = struct.Struct('<8I')
COMMAND_HEADER = struct.Struct('<2I')
SEGMENT = struct.Struct('<2I16s4Q4I')
SECTION = struct.Struct('<16s16sQQ8I')
LC_SEGMENT_64 = 0x19
PRELINK = b'__PRELINK_INFO'


def prelink_extent(kc):
    """Return the file range that XNU reads for the prelink plist."""
    header = kc.read(MACH_HEADER.size)
    if len(header) != MACH_HEADER.size:
        raise ValueError('truncated 64-bit Mach-O header')
    magic, cpu, _, filetype, count, size, _, _ = MACH_HEADER.unpack(header)
    if (magic, cpu, filetype) != (0xfeedfacf, 0x0100000c, 12):
        raise ValueError('expected a little-endian 64-bit arm64 MH_FILESET Mach-O')
    if not count or count * COMMAND_HEADER.size > size or MACH_HEADER.size + size > PAGE_SIZE:
        raise ValueError('invalid Mach-O load command table size or count')
    commands = kc.read(size)
    if len(commands) != size:
        raise ValueError('truncated Mach-O load command table')
    file_size = kc.seek(0, 2)
    offset = 0
    prelink = None
    for _ in range(count):
        if offset + COMMAND_HEADER.size > size:
            raise ValueError('truncated Mach-O load command')
        cmd, cmd_size = COMMAND_HEADER.unpack_from(commands, offset)
        if cmd_size < COMMAND_HEADER.size or cmd_size % 8 or offset + cmd_size > size:
            raise ValueError('invalid 64-bit Mach-O load command size')
        at = offset
        offset += cmd_size
        if cmd != LC_SEGMENT_64:
            continue
        if cmd_size < SEGMENT.size:
            raise ValueError('truncated LC_SEGMENT_64')
        _, _, raw_name, va, vm_size, file_offset, file_length, _, _, sections, _ = SEGMENT.unpack_from(commands, at)
        name = raw_name.rstrip(b'\0')
        if cmd_size != SEGMENT.size + sections * SECTION.size:
            raise ValueError(f'{name!r}: invalid LC_SEGMENT_64 section count')
        if any(value % PAGE_SIZE for value in (va, vm_size, file_offset, file_length)):
            raise ValueError(f'{name!r}: segment address, offset or size is not 16 KiB aligned')
        if file_length > vm_size or file_offset + file_length > file_size or va + vm_size > 1 << 64:
            raise ValueError(f'{name!r}: segment extent out of bounds')
        if name != PRELINK:
            continue
        if prelink is not None:
            raise ValueError('duplicate __PRELINK_INFO segment')
        # The plist must start at the segment base and at the loader's __info section.
        for index in range(sections):
            section = at + SEGMENT.size + index * SECTION.size
            sname, sseg, sva, length, soff, *_ = SECTION.unpack_from(commands, section)
            if sname.rstrip(b'\0') != b'__info':
                continue
            if prelink is not None or sseg.rstrip(b'\0') != PRELINK or (sva, soff) != (va, file_offset):
                raise ValueError('invalid __PRELINK_INFO,__info section location')
            if not length or length > file_length or soff < MACH_HEADER.size + size:
                raise ValueError('__PRELINK_INFO,__info section extent out of bounds')
            prelink = soff, length
        if prelink is None:
            raise ValueError('missing __PRELINK_INFO,__info section')
    if offset != size:
        raise ValueError('Mach-O load command count does not match table size')
    if prelink is None:
        raise ValueError('missing __PRELINK_INFO segment')
    return prelink


def check_plist_shape(root):
    """Check the XML structure that plistlib's value decoder can ignore."""
    if root.tag != 'plist' or len(root) != 1 or root[0].tag != 'dict':
        raise ValueError('expected a plist containing one dictionary')
    for element in root.iter():
        if element.tag == 'plist' and element is not root:
            raise ValueError('unexpected nested <plist>')
        if element.tag in ('plist', 'dict', 'array'):
            if (element.text or '').strip() or any((child.tail or '').strip() for child in element):
                raise ValueError(f'unexpected text in <{element.tag}>')
            if element.tag == 'dict':
                if len(element) % 2 or any((child.tag == 'key') != (i % 2 == 0) for i, child in enumerate(element)):
                    raise ValueError('expected alternating keys and values in <dict>')
            elif any(child.tag == 'key' for child in element):
                raise ValueError(f'unexpected key in <{element.tag}>')
        elif element.tag not in ('key', 'string', 'data', 'date', 'integer', 'real', 'true', 'false') or len(element):
            raise ValueError(f'invalid plist element <{element.tag}>')
        elif element.tag in ('true', 'false') and (element.text or '').strip():
            raise ValueError(f'unexpected text in <{element.tag}>')


def prelink_bundles(data):
    if data.startswith(b'bplist00'):
        raise ValueError('__PRELINK_INFO: binary plist (bplist00); the linker must emit FMT_XML')
    if not data.startswith(b'<?xml '):
        raise ValueError('__PRELINK_INFO: expected an XML plist starting with <?xml ')
    try:
        xml = data.rstrip(b'\0')
        # Parse with plistlib first. It rejects XML entity declarations.
        plist = plistlib.loads(xml, fmt=plistlib.FMT_XML)
        check_plist_shape(ElementTree.fromstring(xml))
    except (ValueError, ExpatError, ElementTree.ParseError, TypeError, AttributeError, IndexError, OverflowError) as error:
        raise ValueError(f'__PRELINK_INFO: invalid XML plist: {error}') from None
    entries = plist.get('_PrelinkInfoDictionary') if isinstance(plist, dict) else None
    if not isinstance(entries, list):
        raise ValueError('__PRELINK_INFO: _PrelinkInfoDictionary must be an array')
    identifiers = set()
    for entry in entries:
        identifier = entry.get('CFBundleIdentifier') if isinstance(entry, dict) else None
        if not isinstance(identifier, str) or not identifier:
            raise ValueError('__PRELINK_INFO: entry lacks a valid CFBundleIdentifier')
        identifiers.add(identifier)
    return identifiers


def validate_kc(stream):
    """Validate a seekable KC and return its XML extent length and bundle identifiers."""
    offset, length = prelink_extent(stream)
    stream.seek(offset)
    data = stream.read(length)
    if len(data) != length:
        raise ValueError('truncated __PRELINK_INFO,__info section')
    return length, prelink_bundles(data)


def check_output(path, descriptors):
    expected = set()
    for descriptor in descriptors:
        spec = json.loads(descriptor.read_text())
        bundle = spec.get('bundle') if isinstance(spec, dict) else None
        if not isinstance(bundle, str) or not bundle:
            raise ValueError(f'{descriptor}: descriptor lacks a valid bundle identifier')
        expected.add(bundle)
    with path.open('rb') as kc:
        length, bundles = validate_kc(kc)
    missing = expected - bundles
    if missing:
        raise ValueError(f'__PRELINK_INFO: missing native bundles: {", ".join(sorted(missing))}')
    print(f'KC output check: valid arm64 fileset and XML __PRELINK_INFO ({length} bytes, {len(expected)} expected bundles)')


def check_tree(tree):
    """Read the builder as source. Its plist writer emits _PrelinkInfoDictionary."""
    builder = tree / 'scripts/kc-build.py'
    with tokenize.open(builder) as source:
        module = ast.parse(source.read(), filename=str(builder))
    writers = {'dump', 'dumps'}
    binary_names = {'FMT_BINARY'}
    for node in ast.walk(module):
        if isinstance(node, ast.ImportFrom) and node.module == 'plistlib':
            for alias in node.names:
                if alias.name in ('dump', 'dumps'):
                    writers.add(alias.asname or alias.name)
                if alias.name == 'FMT_BINARY':
                    binary_names.add(alias.asname or alias.name)
    for node in ast.walk(module):
        if not isinstance(node, ast.Call):
            continue
        function = node.func
        if isinstance(function, ast.Name):
            writer = function.id
        elif isinstance(function, ast.Attribute):
            writer = function.attr
        else:
            continue
        if writer not in writers:
            continue
        for keyword in node.keywords:
            if keyword.arg == 'fmt' and any(
                (isinstance(value, ast.Name) and value.id in binary_names)
                or (isinstance(value, ast.Attribute) and value.attr == 'FMT_BINARY')
                for value in ast.walk(keyword.value)
            ):
                raise ValueError(f'{builder}:{node.lineno}: FMT_BINARY in plist writer; '
                                 '_PrelinkInfoDictionary requires FMT_XML')
    print('KC tree preflight: no FMT_BINARY writer in scripts/kc-build.py')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--tree', type=Path, help='preflight this PIANO_K27_TREE before running its builder')
    parser.add_argument('kc', type=Path, nargs='?', help='linked kernel collection to inspect')
    parser.add_argument('descriptors', type=Path, nargs='*', help='native kext JSON descriptors passed to the linker')
    args = parser.parse_args()
    if args.tree is None and args.kc is None:
        parser.error('specify --tree DIR or a linked KC')
    try:
        if args.tree is not None:
            check_tree(args.tree)
        if args.kc is not None:
            check_output(args.kc, args.descriptors)
    except (OSError, SyntaxError, ValueError) as error:
        print(f'KC validation failed: {error}', file=sys.stderr)
        return 2
    return 0


if __name__ == '__main__':
    sys.exit(main())
