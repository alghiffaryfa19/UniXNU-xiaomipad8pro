#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Synthetic host tests for the saved dumpbtm reader and its JSON reports."""

import importlib.util
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(__file__).with_name('btm-audit.py')
SPEC = importlib.util.spec_from_file_location('btm_audit', SCRIPT)
audit = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(audit)

COMPAT = 'com.unixnu.piano-coreimage-compat'
RESTORE = 'com.unixnu.piano-coreimage-restore'
HELPER = '/usr/local/bin/piano-coreimage-compat'
NOTIFIED = '[enabled, allowed, visible, notified] (0xb)'
STORE_ID = '10000000-0000-4000-8000-000000000001'
OTHER_STORE_ID = '10000000-0000-4000-8000-000000000002'


def uuid(n):
    return f'00000000-0000-4000-8000-{n:012X}'


def item(n, label=COMPAT, **fields):
    data = {
        'UUID': uuid(n), 'Name': 'piano-coreimage-compat', 'Type': 'legacy agent (0x10008)',
        'Flags': '[  ] (0)', 'Disposition': NOTIFIED, 'Identifier': f'8.{label}',
        'URL': f'file:///Library/LaunchAgents/{label}.plist', 'Executable Path': HELPER,
        'Generation': '4', 'Parent Identifier': 'Unknown Developer',
    }
    data.update(fields)
    return f'\n #{n}:\n' + ''.join(f'{key:>24}: {value}\n' for key, value in data.items() if value is not None)


def store(*items, uid=501, store_id=STORE_ID):
    return (f'========================\n Records for UID {uid} : {store_id}\n========================\n\n'
            ' ServiceManagement migrated: true\n LaunchServices registered: true\n\n Items:\n' + ''.join(items))


class DumpAuditTests(unittest.TestCase):
    def test_schema_18_layout_and_aliases(self):
        source = ('Schema Version: 18\n' + store(item(1)) + store(item(2, RESTORE, **{
            'Identifier': None, 'Label': RESTORE, 'URL': None, 'Path': f'/Library/LaunchAgents/{RESTORE}.plist',
            'Executable Path': None, 'Program': '/bin/sh', 'Parent Identifier': None,
            'Container': '2.com.unixnu.piano.support', 'Disposition': '[disabled, disallowed, not notified] (0)',
        }), uid=-2))
        snapshot = audit.parse_dump(source)
        self.assertEqual(snapshot.schema_version, 18)
        alias, record = audit.records(snapshot)
        self.assertEqual(record, {
            'uid': 501, 'uuid': uuid(1), 'label': COMPAT, 'name': 'piano-coreimage-compat',
            'url': f'file:///Library/LaunchAgents/{COMPAT}.plist', 'path': f'/Library/LaunchAgents/{COMPAT}.plist',
            'executable': HELPER, 'parent': 'Unknown Developer', 'container': None, 'generation': 4,
            'disposition': {'flags': ['allowed', 'enabled', 'notified', 'visible'], 'value': 11},
            'notified': True, 'allowed': True,
        })
        self.assertEqual(alias['uid'], -2)
        self.assertEqual(alias['label'], RESTORE)
        self.assertEqual(alias['executable'], '/bin/sh')
        self.assertEqual(alias['path'], f'/Library/LaunchAgents/{RESTORE}.plist')
        self.assertEqual(alias['container'], 'com.unixnu.piano.support')
        self.assertIs(alias['notified'], False)
        self.assertIs(alias['allowed'], False)
        self.assertIsNone(audit.parse_dump(store(item(1))).schema_version)

    def test_nested_items_do_not_become_records(self):
        parent = item(1, 'org.example.owner', **{
            'Name': '(null)', 'Identifier': 'Unknown Developer', 'URL': '(null)', 'Executable Path': None,
        }) + f'      Embedded Item Identifiers:\n        #1: 8.{COMPAT}\n'
        child = item(2, **{'Identifier': None, 'Executable Path': None, 'Program': '/bin/sh'})
        records = audit.records(audit.parse_dump(store(parent, child)))
        self.assertEqual([(row['label'], row['uuid']) for row in records], [(COMPAT, uuid(2))])

    def test_duplicate_attributions_map_labels_and_uuids_within_each_store(self):
        third = 'com.unixnu.piano-coreimage-third'
        snapshot = audit.parse_dump(store(item(1), item(2, RESTORE), item(3, third), item(4))
                                    + store(item(1), uid=502))
        gate = audit.attributions(snapshot)
        duplicates = {group['field']: group for group in gate['duplicate_attributions']}
        self.assertEqual(set(duplicates), {'executable_name', 'name', 'label'})
        self.assertEqual(duplicates['executable_name']['value'], 'piano-coreimage-compat')
        self.assertEqual(duplicates['executable_name']['uid'], 501)
        self.assertEqual([(row['uuid'], row['label']) for row in duplicates['name']['items']],
                         [(uuid(1), COMPAT), (uuid(2), RESTORE), (uuid(3), third), (uuid(4), COMPAT)])
        self.assertEqual([row['uuid'] for row in duplicates['label']['items']], [uuid(1), uuid(4)])
        self.assertEqual(len(gate['core_image_records']), 5)

    def test_wrapped_core_image_records_and_shared_shell(self):
        wrapper = {'Name': 'sh', 'Executable Path': '/bin/sh'}
        source = store(item(1, COMPAT, **wrapper), item(2, RESTORE, **wrapper),
                       item(3, 'com.unixnu.piano-camera-default', **wrapper))
        gate = audit.attributions(audit.parse_dump(source))
        self.assertEqual(gate['duplicate_attributions'], [])
        self.assertEqual([(row['label'], row['executable']) for row in gate['core_image_records']],
                         [(COMPAT, '/bin/sh'), (RESTORE, '/bin/sh')])

    def test_unchanged_boot_ignores_item_order_and_flag_format(self):
        restore = item(2, RESTORE, Disposition='[disabled, allowed, not notified] (2)')
        before = audit.parse_dump(store(item(1), restore))
        after = audit.parse_dump(store(restore, item(1, Disposition='[notified, visible, allowed, enabled] (11)')))
        diff = audit.compare(before, after)
        self.assertEqual(diff['gate_1'], {
            'notification_state': 'unchanged', 'matched': 2, 'added': [], 'removed': [], 'changed': [],
        })
        self.assertEqual(diff['gate_2']['before'], diff['gate_2']['after'])

    def test_disposition_notified_allowed_and_generation_transitions(self):
        before = audit.parse_dump(store(item(1), item(2, RESTORE, Disposition='0xb')))
        after = audit.parse_dump(store(item(1, Disposition='[disabled, disallowed, not notified] (0)', Generation='5'),
                                       item(2, RESTORE, Disposition='0xb', Notified='false', Allowed='no')))
        gate = audit.compare(before, after)['gate_1']
        self.assertEqual(gate['notification_state'], 'changed')
        first, second = gate['changed']
        self.assertEqual(first['uuid'], uuid(1))
        self.assertEqual(set(first['fields']), {'disposition', 'notified', 'allowed', 'generation'})
        self.assertEqual(first['fields']['generation'], {'before': 4, 'after': 5})
        self.assertEqual(second['fields'], {'notified': {'before': True, 'after': False},
                                            'allowed': {'before': True, 'after': False}})

    def test_missing_state_empty_snapshots_and_record_replacement_are_inconclusive(self):
        before = audit.parse_dump(store(item(1)))
        after = audit.parse_dump(store(item(2)))
        gate = audit.compare(before, after)['gate_1']
        self.assertEqual(gate['notification_state'], 'insufficient_evidence')
        self.assertEqual([row['uuid'] for row in gate['removed']], [uuid(1)])
        self.assertEqual([row['uuid'] for row in gate['added']], [uuid(2)])
        for snapshot in (audit.parse_dump(store()), audit.parse_dump(store(item(1, Disposition=None)))):
            self.assertEqual(audit.compare(snapshot, snapshot)['gate_1']['notification_state'], 'insufficient_evidence')

    def test_reused_uid_does_not_match_a_different_user_store(self):
        before = audit.parse_dump(store(item(1)))
        after = audit.parse_dump(store(item(1), store_id=OTHER_STORE_ID))
        gate = audit.compare(before, after)['gate_1']
        self.assertEqual(gate['notification_state'], 'insufficient_evidence')
        self.assertEqual(gate['matched'], 0)
        self.assertEqual(gate['added'], gate['removed'])
        self.assertEqual(len(gate['added']), 1)

    def test_redacts_unrelated_records_and_personal_fields_of_piano_records(self):
        unrelated = item(7, 'org.example.unrelated', **{
            'Name': 'private unrelated name mentioning piano-coreimage-compat', 'Executable Path': '/Users/example/unrelated',
        })
        piano = item(1, **{
            'Name': 'private display name', 'URL': f'file:///Users/example/Library/LaunchAgents/{COMPAT}.plist',
            'Executable Path': 'file://personal.example/usr/local/bin/piano-coreimage-compat',
            'Parent Identifier': 'file:///Users/example/private-parent', 'Container': 'personal container',
            'Disposition': '[allowed, notified, private flag] (0xa)',
        })
        traversal = item(2, RESTORE, **{'URL': f'file:///Library/LaunchAgents/%2e%2e/{RESTORE}.plist'})
        before = audit.parse_dump(store(unrelated, piano, traversal))
        after = audit.parse_dump(store(item(1), unrelated))
        self.assertEqual([row['uuid'] for row in audit.records(before)], [uuid(1), uuid(2)])
        for field in ('name', 'url', 'path', 'executable', 'parent', 'container'):
            self.assertEqual(audit.records(before)[0][field], '[redacted]')
        self.assertEqual(audit.records(before)[1]['url'], '[redacted]')
        output = json.dumps([audit.records(before), audit.compare(before, after)])
        for value in (uuid(7), STORE_ID, 'org.example.unrelated', '/Users/', 'personal', 'private', '%2e'):
            self.assertNotIn(value, output)

    def test_invalid_input_uses_privacy_safe_errors(self):
        cases = [('', 'no dumpbtm'), ('Schema: 17\n' + store(item(1)), 'schema 18'),
                 (store(item(1, UUID='secret invalid value')), 'invalid UUID'),
                 (store(item(1), item(2, UUID=uuid(1))), 'repeated')]
        for source, error in cases:
            with self.subTest(error=error), self.assertRaisesRegex(ValueError, error):
                audit.parse_dump(source)

    def test_cli_parse_diff_and_input_errors(self):
        with tempfile.TemporaryDirectory() as tmp:
            before, after = Path(tmp) / 'before.txt', Path(tmp) / 'after.txt'
            source = 'Schema: 18\n' + store(item(10))
            before.write_text(source, encoding='utf-8')
            after.write_text(source, encoding='utf-8')

            def run(*args):
                return subprocess.run([sys.executable, str(SCRIPT), *map(str, args)], capture_output=True, text=True, timeout=10)

            parsed = run('parse', before)
            self.assertEqual(parsed.returncode, 0, parsed.stderr)
            self.assertEqual(json.loads(parsed.stdout)['records'][0]['uuid'], uuid(10))
            diff = run('diff', before, after)
            self.assertEqual(diff.returncode, 0, diff.stderr)
            self.assertEqual(json.loads(diff.stdout)['gate_1']['notification_state'], 'unchanged')
            self.assertEqual(before.read_text(encoding='utf-8'), source)
            self.assertEqual(after.read_text(encoding='utf-8'), source)
            invalid = run('parse', Path(tmp) / 'personal-name.txt')
            self.assertEqual(invalid.returncode, 2)
            self.assertEqual(invalid.stdout, '')
            self.assertNotIn('personal-name', invalid.stderr)


if __name__ == '__main__':
    unittest.main()
