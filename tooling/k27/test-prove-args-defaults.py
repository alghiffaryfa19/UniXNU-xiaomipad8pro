#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the c17.9 governed harness policy without building an ESP."""
import copy
import importlib.util
from pathlib import Path
import unittest


spec = importlib.util.spec_from_file_location('prove_args_defaults', Path(__file__).with_name('prove-args-defaults.py'))
proof = importlib.util.module_from_spec(spec)
spec.loader.exec_module(proof)


def tokens(rules):
    return [key if value is None else f'{key}={value}' for key, value in rules.items()]


class HarnessProof(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.pins = proof.pins(proof.REPO)
        cls.rules = proof.harness_rules(proof.HARNESS, cls.pins)
        loader = tokens(cls.rules['installed-loader']) + ['piano-boot-args=macos']
        cls.tail = tokens(cls.rules['installed-merged'])
        cls.entries = [
            {'id': 'macos', 'type': 'xnu', 'args': ' '.join(loader)},
            {'id': 'macos-diag', 'type': 'xnu', 'args': ' '.join(loader + tokens(cls.rules['timed-reset']))},
            {'id': 'fastboot', 'type': 'xnu', 'args': ' '.join(tokens(cls.rules['fastboot']))},
        ]

    def check(self, entries, tail):
        adt = proof.boot_args.with_set(proof.boot_args.tiny_adt(), 'macos', tail)
        proof.check_menu_harness({'boot': {'default': 'macos'}, 'entry': entries}, adt, self.rules)

    def test_valid_installed_and_reset_profiles(self):
        self.check(self.entries, self.tail)
        self.check(self.entries, self.tail + ['piano-wifi=0'])

    def test_default_profile_only(self):
        self.check(self.entries[:1], self.tail)

    def test_a_missing_loader_token_fails_both_installed_profiles(self):
        for index in (0, 1):
            for token in tokens(self.rules['installed-loader']):
                with self.subTest(entry=self.entries[index]['id'], token=token):
                    entries = copy.deepcopy(self.entries)
                    entries[index]['args'] = ' '.join(word for word in entries[index]['args'].split() if word != token)
                    with self.assertRaisesRegex(SystemExit, f'{entries[index]["id"]} loader: missing governed harness'):
                        self.check(entries, self.tail)

    def test_a_missing_adt_token_fails(self):
        for token in self.tail:
            with self.subTest(token=token), self.assertRaisesRegex(SystemExit, 'macos merged: missing governed harness'):
                self.check(self.entries, [word for word in self.tail if word != token])

    def test_a_missing_reset_token_fails(self):
        for index, scope in ((1, 'timed-reset'), (2, 'fastboot')):
            for token in tokens(self.rules[scope]):
                with self.subTest(profile=scope, token=token):
                    entries = copy.deepcopy(self.entries)
                    entries[index]['args'] = ' '.join(word for word in entries[index]['args'].split() if word != token)
                    with self.assertRaisesRegex(SystemExit, 'missing governed harness'):
                        self.check(entries, self.tail)

    def test_an_early_token_in_the_tail_fails(self):
        entries = copy.deepcopy(self.entries)
        mailbox_arg = 'pstore-console=0x9cb00000'
        entries[0]['args'] = ' '.join(word for word in entries[0]['args'].split() if word != mailbox_arg)
        with self.assertRaisesRegex(SystemExit, 'macos loader: missing governed harness.*pstore-console='):
            self.check(entries, self.tail + [mailbox_arg])

    def test_disabled_or_duplicated_harness_token_fails(self):
        entries = copy.deepcopy(self.entries)
        entries[0]['args'] = entries[0]['args'].replace('pstore-console=0x9cb00000', 'pstore-console=0')
        with self.assertRaisesRegex(SystemExit, 'missing governed harness.*pstore-console=0x9cb00000'):
            self.check(entries, self.tail)
        with self.assertRaisesRegex(SystemExit, 'duplicate boot argument: piano-usb-net'):
            self.check(self.entries, self.tail + ['piano-usb-net=0'])

    def test_matching_defaults_cannot_remove_a_class_c_token(self):
        for scope in ('installed-loader', 'installed-merged'):
            for token in tokens(self.rules[scope]):
                name, _, value = token.partition('=')
                with self.subTest(token=token):
                    self.assertFalse(proof.allowed_to_drop(token, self.pins, {name: value}))


if __name__ == '__main__':
    unittest.main()
