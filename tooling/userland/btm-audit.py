#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Read saved sfltool dumpbtm text and report Piano records as redacted JSON."""

import argparse
import json
import re
from collections import defaultdict
from dataclasses import dataclass
from pathlib import Path
from typing import Optional
from urllib.parse import unquote, urlsplit

SCHEMA_VERSION = 18
REDACTED = '[redacted]'
UUID = r'[0-9a-fA-F]{8}(?:-[0-9a-fA-F]{4}){3}-[0-9a-fA-F]{12}'
STORE = re.compile(r'Records for UID\s+(-?\d+)\s*(?::\s*(?:(' + UUID + r')|\(null\))?)?', re.I)
SCHEMA = re.compile(r'(?:BTM )?(?:(?:Database|Store) )?Schema(?: Version)?\s*:\s*(\d+)', re.I)
ITEM = re.compile(r'#\d+:')
PIANO_LABEL = r'com\.unixnu\.(?:piano[.-][a-z0-9][a-z0-9._-]*|pianousb-shell)'
PIANO_HELPER = r'(?:piano-[a-z0-9][a-z0-9._-]*|pianousb-shell)'
PIANO_IDENTIFIER = re.compile(r'(?:(?:\d+|0x[0-9a-f]+)\.)?(' + PIANO_LABEL + r')')
PIANO_PLIST = re.compile(r'(?:/(?:System/Volumes/Data/)?|Contents/)Library/Launch(?:Agents|Daemons)/' + PIANO_LABEL + r'\.plist')
PIANO_EXECUTABLE = re.compile(r'(?:/usr/local/(?:bin|libexec)/|Contents/(?:MacOS|Resources)/)' + PIANO_HELPER)
SYSTEM_EXECUTABLES = {'/bin/sh', '/usr/bin/notifyutil'}
CORE_IMAGE_HELPER = 'piano-coreimage-compat'
CORE_IMAGE_LABELS = {'com.unixnu.piano-coreimage-compat', 'com.unixnu.piano-coreimage-restore'}
DISPOSITION = re.compile(r'(?:\[([^\]]*)\]\s*)?(?:\((0x[0-9a-f]+|\d+)\)|(0x[0-9a-f]+|\d+))?', re.I)
FLAGS = {'enabled', 'disabled', 'allowed', 'disallowed', 'not allowed', 'visible', 'hidden', 'not visible',
         'notified', 'not notified', 'managed', 'unmanaged', 'not managed'}
STATE_FIELDS = ('disposition', 'notified', 'allowed')
ITEM_FIELDS = {'uuid', 'label', 'identifier', 'name', 'url', 'path', 'executable path', 'executable', 'program',
               'parent identifier', 'parent', 'parent uuid', 'container identifier', 'container', 'container uuid',
               'generation', *STATE_FIELDS}


@dataclass
class Snapshot:
    schema_version: Optional[int]
    # The store ID disambiguates reused UIDs and stays out of the JSON.
    stores: dict


def number(value):
    if value and re.fullmatch(r'0x[0-9a-f]+|\d+', value, re.I):
        return int(value, 16 if value.lower().startswith('0x') else 10)
    return None


def path_from(value):
    if not value:
        return None
    if not value.lower().startswith('file:'):
        return value
    try:
        url = urlsplit(value)
    except ValueError:
        return None
    if url.netloc.lower() in ('', 'localhost') and not (url.query or url.fragment):
        return unquote(url.path)
    return None


def piano_label(value):
    match = PIANO_IDENTIFIER.fullmatch(value or '')
    return match[1] if match else None


def piano_name(value):
    if value and re.fullmatch(PIANO_HELPER, value):
        return value
    return piano_label(value)


def safe_relationship(value):
    if value in (None, 'Unknown Developer'):
        return value
    path = path_from(value)
    if path and PIANO_PLIST.fullmatch(path):
        return path
    return piano_label(value) or REDACTED


def disposition_fields(fields):
    match = DISPOSITION.fullmatch(fields.get('disposition', ''))
    flags, mask = set(), None
    if match:
        flags = {flag.strip().lower() for flag in (match[1] or '').split(',') if flag.strip()}
        mask = number(match[2] or match[3])
    disposition = None
    if flags or mask is not None:
        disposition = {'flags': sorted({flag if flag in FLAGS else REDACTED for flag in flags}), 'value': mask}

    def state(key, negative, bit):
        explicit = fields.get(key, '').lower()
        if explicit in ('true', 'yes', '1', 'false', 'no', '0'):
            return explicit in ('true', 'yes', '1')
        if key in flags or flags.intersection(negative):
            return key in flags if not (key in flags and flags.intersection(negative)) else None
        return bool(mask & bit) if mask is not None else None

    return disposition, state('notified', {'not notified'}, 0x8), state('allowed', {'disallowed', 'not allowed'}, 0x2)


def piano_record(fields, uid):
    fields = {key: value for key, value in fields.items() if value.lower() not in ('', '(null)', '(none)', '<null>')}
    url = fields.get('url')
    item_path = path_from(url or fields.get('path'))
    program = fields.get('executable path') or fields.get('executable') or fields.get('program')
    executable = path_from(program)
    public_item = item_path if item_path and PIANO_PLIST.fullmatch(item_path) else None
    piano_executable = executable if executable and PIANO_EXECUTABLE.fullmatch(executable) else None
    label = piano_label(fields.get('label')) or piano_label(fields.get('identifier'))
    if not label and item_path and item_path.endswith('.plist'):
        label = piano_label(item_path.rsplit('/', 1)[-1][:-len('.plist')])
    if not (label or piano_executable):
        return None
    uuid = fields.get('uuid', '')
    if not re.fullmatch(UUID, uuid):
        raise ValueError('a Piano item has a missing or invalid UUID')
    disposition, notified, allowed = disposition_fields(fields)
    safe_url = None
    if url:
        safe_url = public_item or REDACTED
        if public_item and url.lower().startswith('file:'):
            safe_url = 'file://' + public_item
    safe_executable = piano_executable or (executable if executable in SYSTEM_EXECUTABLES else None)
    return {
        'uid': uid, 'uuid': uuid.upper(), 'label': label or REDACTED,
        'name': piano_name(fields.get('name')) or (REDACTED if 'name' in fields else None),
        'url': safe_url,
        'path': public_item or (REDACTED if url or 'path' in fields else None),
        'executable': safe_executable or (REDACTED if program else None),
        'parent': safe_relationship(fields.get('parent identifier') or fields.get('parent') or fields.get('parent uuid')),
        'container': safe_relationship(fields.get('container identifier') or fields.get('container') or fields.get('container uuid')),
        'generation': number(fields.get('generation')),
        'disposition': disposition, 'notified': notified, 'allowed': allowed,
    }


def parse_dump(source):
    """Parse the record layout used for schema 18. A schema header is optional."""
    schema, scope, item_indent = None, (None, None), None
    fields, stores = {}, defaultdict(dict)
    recognized = False

    def finish_item():
        record = piano_record(fields, scope[0])
        fields.clear()
        if record:
            uuid = record['uuid']
            if uuid in stores[scope]:
                raise ValueError('a Piano item UUID is repeated within one user store')
            stores[scope][uuid] = record

    for line in source.splitlines():
        text = line.strip()
        if match := STORE.fullmatch(text):
            finish_item()
            scope = (int(match[1]), match[2].upper() if match[2] else None)
            item_indent = None
        elif text.lower().startswith('records for uid '):
            raise ValueError('invalid dumpbtm user-store header')
        elif match := SCHEMA.fullmatch(text):
            schema = number(match[1])
            if schema != SCHEMA_VERSION:
                raise ValueError('expected BTM schema 18')
        elif text == 'Items:' and scope[0] is not None:
            recognized = True
        elif ITEM.fullmatch(text):
            indent = len(line) - len(line.lstrip())
            if item_indent is None or indent <= item_indent:
                finish_item()
                item_indent = indent
        else:
            key, colon, value = text.partition(':')
            key = key.lower().strip()
            if colon and key in ITEM_FIELDS:
                if key == 'uuid':
                    recognized |= re.fullmatch(UUID, value.strip()) is not None
                    if 'uuid' in fields:
                        finish_item()
                fields[key] = value.strip()
    finish_item()
    if not recognized:
        raise ValueError('no dumpbtm user items or record UUIDs found')
    return Snapshot(schema, dict(stores))


def ordered_stores(snapshot):
    return sorted(snapshot.stores, key=lambda scope: (scope[0] is None, scope[0] or 0, scope[1] or ''))


def records(snapshot):
    return [record for scope in ordered_stores(snapshot) for _, record in sorted(snapshot.stores[scope].items())]


def attributions(snapshot):
    duplicates, core_image = [], []
    for scope in ordered_stores(snapshot):
        groups = defaultdict(list)
        for _, record in sorted(snapshot.stores[scope].items()):
            executable = record['executable'] or ''
            helper = executable.rsplit('/', 1)[-1] if PIANO_EXECUTABLE.fullmatch(executable) else None
            if record['label'] in CORE_IMAGE_LABELS or CORE_IMAGE_HELPER in (record['name'], helper):
                core_image.append(record)
            for field, value in (('label', record['label']), ('name', record['name']), ('executable_name', helper)):
                if value and value != REDACTED:
                    groups[field, value].append({key: record[key] for key in ('uuid', 'label', 'executable')})
        for (field, value), items in sorted(groups.items()):
            if len(items) > 1:
                duplicates.append({'uid': scope[0], 'field': field, 'value': value, 'items': items})
    return {'duplicate_attributions': duplicates, 'core_image_records': core_image}


def compare(before, after):
    old = {(scope, uuid): record for scope in ordered_stores(before) for uuid, record in sorted(before.stores[scope].items())}
    new = {(scope, uuid): record for scope in ordered_stores(after) for uuid, record in sorted(after.stores[scope].items())}
    added = [record for key, record in new.items() if key not in old]
    removed = [record for key, record in old.items() if key not in new]
    changed, matched = [], 0
    state_changed, incomplete = False, bool(added or removed)
    for key, previous in old.items():
        if key not in new:
            continue
        matched += 1
        current = new[key]
        differences = {field: {'before': value, 'after': current[field]}
                       for field, value in previous.items() if value != current[field]}
        if differences:
            changed.append({'uid': current['uid'], 'uuid': current['uuid'], 'label': current['label'], 'fields': differences})
        for field in STATE_FIELDS:
            if previous[field] is None or current[field] is None:
                incomplete = True
            elif field in differences:
                state_changed = True
    if state_changed:
        state = 'changed'
    elif incomplete or not matched:
        state = 'insufficient_evidence'
    else:
        state = 'unchanged'
    return {
        'schema_versions': {'before': before.schema_version, 'after': after.schema_version},
        'gate_1': {'notification_state': state, 'matched': matched, 'added': added, 'removed': removed, 'changed': changed},
        'gate_2': {'before': attributions(before), 'after': attributions(after)},
    }


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    commands = cli.add_subparsers(dest='command', required=True)
    commands.add_parser('parse', help='report Piano items in one saved snapshot').add_argument('snapshot', type=Path)
    diff = commands.add_parser('diff', help='compare two saved snapshots from an unchanged boot')
    diff.add_argument('before', type=Path)
    diff.add_argument('after', type=Path)
    args = cli.parse_args()

    def read(argument):
        try:
            source = getattr(args, argument).read_text(encoding='utf-8-sig')
        except (OSError, UnicodeError):
            cli.error(f'{argument}: cannot read snapshot as UTF-8 text')
        try:
            return parse_dump(source)
        except ValueError as error:
            cli.error(f'{argument}: {error}')

    if args.command == 'parse':
        snapshot = read('snapshot')
        report = {'schema_version': snapshot.schema_version, 'records': records(snapshot), 'gate_2': attributions(snapshot)}
    else:
        report = compare(read('before'), read('after'))
    print(json.dumps(report, indent=2))


if __name__ == '__main__':
    main()
