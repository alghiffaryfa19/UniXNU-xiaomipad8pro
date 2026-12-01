# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Build the XML metadata read by XNU's fileset loader."""

import hashlib
import plistlib
from struct import pack
import uuid

from kc_native import signed

USB_INTERFACE = 'com.apple.driver.usb.AppleUSBHostPlatformProperties'
SENTINEL = (1 << 63) - 1
EXECUTABLE_ADDRESSES = ('_PrelinkExecutableLoadAddr', '_PrelinkExecutableSourceAddr')


def normalize_bluetooth(info, filesets):
    rows = [r for r in info['_PrelinkInfoDictionary'] if r['CFBundleIdentifier'] == USB_INTERFACE]
    if not rows:
        return False
    if len(rows) != 1 or USB_INTERFACE in filesets:
        raise ValueError('codeless interface layout differs')
    row = rows[0]
    load, source = EXECUTABLE_ADDRESSES
    if load not in row:
        return False
    if row[load] != SENTINEL:
        raise ValueError('unexpected executable address on interface')
    if row.get(source) != SENTINEL or row.get('OSBundleLibraries') != {
        'com.apple.driver.AppleUSBHostMergeProperties': '1.2', 'com.apple.kpi.iokit': '23.0.0'
    }:
        raise ValueError('codeless interface dependencies or sentinel differ')
    del row[load], row[source]
    return True


def xml_bytes(info):
    return plistlib.dumps(info, fmt=plistlib.FMT_XML) + b'\0'


def bundle_uuid(identifier, text):
    # Unified logging caches kext format strings by UUID and __TEXT-relative offset.
    # A new string table must not share the UUID of a previously logged layout.
    digest = hashlib.sha256(text['data'])
    for name, address, size, flags in text['sections']:
        digest.update(pack('<16sQQI', name.encode(), address - text['va'], size, flags))
    return uuid.uuid5(uuid.NAMESPACE_URL, f'{identifier}:{digest.hexdigest()}').bytes


def descriptor_metadata(spec, segments=None, image_uuid=None):
    name, identifier = spec['name'], spec['bundle']
    version = spec.get('version', '1.0.0')
    metadata = {
        'CFBundleIdentifier': identifier,
        'CFBundleName': name,
        'CFBundleVersion': version,
        'CFBundleShortVersionString': version,
        'CFBundlePackageType': 'KEXT',
        'CFBundleInfoDictionaryVersion': '6.0',
        'OSBundleRequired': 'Root',
        'OSBundleLibraries': spec['libraries'],
        'IOKitPersonalities': spec['personalities'],
        '_PrelinkBundlePath': f'/System/Library/Extensions/{name}.kext',
    }
    if segments is not None:
        text = segments['__TEXT']
        metadata.update({
            'CFBundleExecutable': name,
            'OSBundleCompatibleVersion': '1.0.0',
            'OSBundleUUID': image_uuid,
            '_PrelinkExecutableRelativePath': f'Contents/MacOS/{name}',
            '_PrelinkExecutableLoadAddr': signed(text['va'], 64),
            '_PrelinkExecutableSourceAddr': signed(text['va'], 64),
            '_PrelinkExecutableSize': len(text['data']),
            '_PrelinkKmodInfo': signed(segments['__DATA']['va'], 64),
        })
    return metadata


def rebuild(info, keep, stand_ins, linked, codeless, shift):
    original = info['_PrelinkInfoDictionary']
    resources = {row['CFBundleIdentifier'] for row in original if row.get('OSKernelResource')}
    patches = {}
    for spec in [*(spec for spec, _, _ in linked), *codeless]:
        for name, personalities in spec.get('patch_personalities', {}).items():
            patches.setdefault(name, []).append(personalities)
    retained = []
    for row in original:
        identifier = row['CFBundleIdentifier']
        for patch in patches.get(identifier, ()):
            for personality, values in patch.items():
                row['IOKitPersonalities'][personality].update(values)
        if identifier in keep:
            for address in (*EXECUTABLE_ADDRESSES, '_PrelinkKmodInfo'):
                if address in row:
                    row[address] += shift
            libraries = row.get('OSBundleLibraries', {})
            for old in tuple(libraries):
                if old in stand_ins:
                    del libraries[old]
                    spec = stand_ins[old]
                    libraries[spec['bundle']] = spec.get('version', '1.0.0')
        elif identifier not in resources and (EXECUTABLE_ADDRESSES[0] in row or
                                               set(row.get('OSBundleLibraries', {})) - (keep | resources)):
            continue
        retained.append(row)
    retained.extend(descriptor_metadata(spec, segments, image_uuid) for spec, segments, image_uuid in linked)
    retained.extend(descriptor_metadata(spec) for spec in codeless)
    return xml_bytes(dict(info, _PrelinkInfoDictionary=retained))
