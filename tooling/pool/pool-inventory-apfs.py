#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Locate the owner Data volume in a captured diskutil APFS listing."""
import plistlib
import re
import sys
from pathlib import Path
from xml.parsers.expat import ExpatError

UUID = r'[0-9a-fA-F]{8}(?:-[0-9a-fA-F]{4}){3}-[0-9a-fA-F]{12}'
UNSAFE = ('Fusion', 'FusionDrive', 'FileVault', 'Encrypted', 'Encryption', 'Sealed')


def plist_containers(path):
    data = plistlib.loads(path.read_bytes())
    for container in data['Containers']:
        volumes = container['Volumes']
        if not isinstance(volumes, list):
            raise ValueError('invalid Volumes array')
        uuids = [volume['APFSVolumeUUID'] for volume in volumes]
        if any(not re.fullmatch(UUID, uuid) for uuid in uuids):
            raise ValueError('invalid APFS volume UUID')
        unsafe = (len(container.get('PhysicalStores', [])) > 1 or
                  any(record.get(key, False) not in (False, 'No')
                      for record in [container, *volumes] for key in UNSAFE))
        yield container['ContainerReference'], uuids, unsafe


def text_containers(path):
    # A Container header ends the preceding section immediately. Its Reference
    # line (also present on older captures) identifies the same section.
    source = path.read_text()
    if re.search(r'^RC=(?!0$)', source, re.M):
        raise ValueError('diskutil reported a failed list')
    containers = []
    current = None
    volume = None
    for line in source.splitlines():
        line = line.lstrip(' |')
        if line.startswith('+-- Container '):
            current = [line.split()[2], [], False]
            containers.append(current)
            volume = None
        elif line.startswith('APFS Container Reference:'):
            ref = line.split(':', 1)[1].strip()
            if current is None or current[0] != ref:
                current = [ref, [], False]
                containers.append(current)
            volume = None
        elif current is not None:
            if line.startswith('+-> Volume '):
                volume = re.fullmatch(r'\+-> Volume disk\d+s\d+(?: (' + UUID + r'))?', line)
                if not volume:
                    raise ValueError('invalid APFS volume header')
                if volume[1]:
                    current[1].append(volume[1])
            elif line.startswith('Volume UUID:'):
                uuid = line.split(':', 1)[1].strip()
                if not re.fullmatch(UUID, uuid) or (volume and volume[1] and uuid.upper() != volume[1].upper()):
                    raise ValueError('invalid or conflicting APFS volume UUID')
                if not volume or not volume[1]:
                    current[1].append(uuid)
            elif 'Fusion' in line or re.match(r'(FileVault|Sealed|Encrypted):\s*Yes\b', line):
                current[2] = True
    if not containers:
        raise ValueError('no APFS containers in the captured list')
    return containers


def main(directory, expected):
    path = directory / 'apfs.plist'
    try:
        containers = list(plist_containers(path)) if path.exists() else text_containers(directory / 'apfs-list.txt')
        matches = [(ref, unsafe) for ref, uuids, unsafe in containers for uuid in uuids if uuid.upper() == expected]
    except (OSError, ValueError, KeyError, TypeError, plistlib.InvalidFileException, ExpatError) as exc:
        print(f'unusable APFS listing ({exc})')
        return 2
    if len(matches) != 1:
        print(f'the Data volume {expected} must occur once in the APFS list (found {len(matches)})')
        return 1
    ref, unsafe = matches[0]
    if not re.fullmatch(r'disk[0-9]+', ref):
        print(f'invalid APFS container target: {ref}')
        return 1
    if unsafe:
        print(f'container {ref}: Fusion, FileVault, encrypted or sealed; addVolume refused')
        return 1
    print(f'the Data volume in APFS container {ref} as diskutil lists it (addVolume target)')
    return 0


if __name__ == '__main__':
    sys.exit(main(Path(sys.argv[1]), sys.argv[2]))
