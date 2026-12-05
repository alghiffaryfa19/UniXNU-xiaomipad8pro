#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile the fixture-only CLI against macOS SystemConfiguration and exercise the live wrappers.

Run as root for native lock, commit and apply on absolute scratch paths. As an
ordinary user the fixture exports the mutated SC session and records notifications.
The staged daemon contains neither the fixture path nor the test adapters.
"""
import copy
import hashlib
import os
import plistlib
import shutil
import subprocess
import tempfile
import time
import unittest
import uuid
from pathlib import Path

HERE = Path(__file__).resolve().parent
# Synthetic identifiers. Names, device bindings, service order and JoinMode follow
# the repaired unit. The preimage changes en0's three labels and omits its entity.
SID, USB, WIRED = ('service-a', 'service-b', 'service-c')
SET = 'location-a'


def fixture(correct=False):
    def svc(device, name, display):
        return {'Interface': {'DeviceName': device, 'Type': 'Ethernet', 'Hardware': 'Ethernet',
                              'UserDefinedName': name},
                'UserDefinedName': display, 'IPv4': {'ConfigMethod': 'DHCP'},
                'IPv6': {'ConfigMethod': 'Automatic'}, 'DNS': {'SearchDomains': ['fixture.invalid']},
                'Proxies': {'ExceptionsList': ['*.example.invalid'], 'FTPPassive': 1},
                'SMB': {'Workgroup': 'WORKGROUP'}}
    services = {SID: svc('en0', 'Ethernet', 'Ethernet'), USB: svc('en2', 'Ethernet', 'Ethernet 2'),
                WIRED: svc('en1', 'Ethernet Adapter (en1)', 'Ethernet Adapter (en1)')}
    network = {'Service': {k: {'__LINK__': '/NetworkServices/' + k} for k in services},
               'Global': {'IPv4': {'ServiceOrder': [SID, USB, WIRED]}},
               'Interface': {'en2': {'Ethernet': {'MediaSubType': 'autoselect'}}}}
    tree = {'CurrentSet': '/Sets/' + SET, 'NetworkServices': services,
            'Sets': {SET: {'Network': network, 'UserDefinedName': 'Automatic'},
                     'location-b': {'Network': copy.deepcopy(network), 'UserDefinedName': 'Travel'}},
            'System': {'System': {'Opaque': bytes(range(64))}}, 'Version': 20260101}
    if correct:
        services[SID]['Interface'].update(Hardware='AirPort', UserDefinedName='Wi-Fi')
        services[SID]['UserDefinedName'] = 'Wi-Fi'
        network['Interface']['en0'] = {'AirPort': {'JoinMode': 'Automatic'}}
    return tree


def write_plist(path, tree, fmt=plistlib.FMT_XML):
    path.write_bytes(plistlib.dumps(tree, fmt=fmt))


def read_plist(path):
    return plistlib.loads(path.read_bytes())


def identity(path):
    st = path.stat()
    return path.read_bytes(), st.st_ino, st.st_mtime_ns, st.st_mode


class Retype(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.work = tempfile.TemporaryDirectory(prefix='en0-tests-')
        cls.addClassCleanup(cls.work.cleanup)
        cls.kit = Path(cls.work.name)
        subprocess.run(['xcrun', 'clang', '-Wall', '-Wextra', '-Werror', '-fobjc-arc', str(HERE / 'fixture.m'),
                        '-framework', 'Foundation', '-framework', 'IOKit', '-framework', 'SystemConfiguration',
                        '-o', str(cls.kit / 'piano-en0-wifi-service')], check=True)
        for script in HERE.glob('live-*-item.sh'):
            shutil.copy2(script, cls.kit)

    def setUp(self):
        case = tempfile.TemporaryDirectory(dir=self.kit)
        self.addCleanup(case.cleanup)
        self.root = Path(case.name)
        self.prefs = self.root / 'preferences.plist'
        self.log = self.root / 'decision.log'
        self.backups = self.root / 'piano/live-backups/en0-wifi-service'
        self.trace = self.root / 'calls'
        self.expected = fixture(True)
        self.fresh = fixture()
        write_plist(self.prefs, self.fresh)
        self.env = dict(os.environ, EN0_FIXTURE=str(self.root), TEST_BOOTARGS='piano-wifi-native-boot=1')
        self.protected = []
        for sub in ('private/var/db/piano-wifi/profile', 'Library/Keychains/System.keychain',
                    'Library/Preferences/com.apple.wifi.known-networks.plist', 'NetworkInterfaces.plist'):
            p = self.root / sub
            p.parent.mkdir(exist_ok=True, parents=True)
            p.write_bytes(os.urandom(127))
            self.protected.append((p, identity(p)))

    def tearDown(self):
        for p, original in self.protected:
            self.assertEqual(identity(p), original)

    def invoke(self, *args, ok=True, boot=False, **env):
        executable = (self.kit / 'piano-en0-wifi-service' if boot else self.kit /
                      ('live-revert-item.sh' if args else 'live-apply-item.sh'))
        count = len(self.log.read_text().splitlines()) if self.log.exists() else 0
        r = subprocess.run([executable, *args], env={**self.env, **env}, text=True,
                           capture_output=True, timeout=8)
        self.assertEqual(r.returncode == 0, ok, (r.returncode, r.stdout, r.stderr))
        lines = self.log.read_text().splitlines()
        self.assertEqual(len(lines), count + 1, lines)
        return r.stdout.strip(), lines[-1]

    def no_write(self, tree, reason, ok=False, **env):
        write_plist(self.prefs, tree, plistlib.FMT_BINARY)
        old = identity(self.prefs)
        _, decision = self.invoke(ok=ok, **env)
        self.assertIn(reason, decision)
        self.assertEqual(identity(self.prefs), old)
        self.assertFalse(self.backups.exists())
        self.assertFalse(self.trace.exists())

    def test_effective_native_boot_without_a_boot_token(self):
        _, decision = self.invoke(boot=True, TEST_BOOTARGS='', TEST_NATIVE_BOOT='1')
        self.assertIn('native boot confirmed by machdep.piano_wifi_native_boot', decision)
        self.assertEqual(read_plist(self.prefs), self.expected)

    def test_effective_native_boot_off_overrides_boot_token(self):
        self.no_write(self.fresh, 'skipped', boot=True, ok=True, TEST_NATIVE_BOOT='0')

    def test_en0_disabled_overrides_effective_native_boot(self):
        self.no_write(self.fresh, 'skipped', boot=True, ok=True, TEST_BOOTARGS='piano-wifi-en0=0', TEST_NATIVE_BOOT='1')

    def test_evidence_round_trip(self):
        before = self.prefs.read_bytes()
        snapshot, decision = self.invoke()
        self.assertIn('retyped en0 service', decision)
        self.assertEqual((Path(snapshot) / 'preferences.plist').read_bytes(), before)
        self.assertEqual((Path(snapshot) / 'preferences.plist').stat().st_mode & 0o777, 0o600)
        # Construct the expected after independently, normalize with Apple's plist
        # writer, then compare the *entire* output, including unknown data bytes.
        expected = self.root / 'expected.plist'
        write_plist(expected, self.expected)
        subprocess.run(['plutil', '-convert', 'xml1', str(expected)], check=True)
        self.assertEqual(self.prefs.read_bytes(), expected.read_bytes())
        after = identity(self.prefs)
        self.assertEqual(self.invoke()[0], snapshot)
        self.assertEqual(identity(self.prefs), after)
        self.assertEqual(self.trace.read_text().splitlines(), ['commit', 'apply'])
        self.invoke(snapshot)
        self.assertEqual(read_plist(self.prefs), self.fresh)
        reverted = identity(self.prefs)
        self.assertIn('already reverted', self.invoke(snapshot)[1])
        self.assertEqual(identity(self.prefs), reverted)
        self.assertEqual(self.trace.read_text().splitlines(), ['commit', 'apply'] * 2)

    def test_binary_backup_is_exact(self):
        write_plist(self.prefs, self.fresh, plistlib.FMT_BINARY)
        binary = self.prefs.read_bytes()
        backup, _ = self.invoke()
        self.assertEqual((Path(backup) / 'preferences.plist').read_bytes(), binary)
        self.assertEqual(read_plist(self.prefs), self.expected)

    def test_waits_for_configd_membership(self):
        incomplete = fixture()
        incomplete['Sets'][SET]['Network']['Service'].pop(SID)
        write_plist(self.prefs, incomplete)
        with subprocess.Popen([self.kit / 'live-apply-item.sh'], env={**self.env, 'TEST_TIMEOUT': '3'},
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as proc:
            # The child publishes this observation after releasing its first lock.
            observed = self.root / 'polled'
            limit = time.monotonic() + 2
            while not observed.exists() and time.monotonic() < limit:
                time.sleep(0.01)
            self.assertTrue(observed.exists())
            complete = self.root / 'configd.plist'
            write_plist(complete, self.fresh)
            complete.replace(self.prefs)
            stdout, stderr = proc.communicate(timeout=5)
        self.assertEqual(proc.returncode, 0, stderr)
        self.assertEqual(read_plist(Path(stdout.strip()) / 'preferences.plist'), self.fresh)
        self.assertEqual(read_plist(self.prefs), self.expected)
        self.assertEqual(len(self.log.read_text().splitlines()), 1)

    def test_hand_repaired_is_noop(self):
        self.assertNotIn('Interface', self.expected['Sets'][SET])
        self.no_write(self.expected, 'already correct', ok=True)
        self.assertEqual(self.invoke()[0], 'none')
        self.assertIn('no live change', self.invoke('none')[1])

    def legacy_transaction(self, original, state):
        # Release 9a407993 saved this receipt and the exact original plist.
        backup = self.backups / str(uuid.uuid4())
        backup.mkdir(parents=True, mode=0o700)
        data = plistlib.dumps(original, fmt=plistlib.FMT_BINARY)
        (backup / 'preferences.plist').write_bytes(data)
        receipt = self.backups / 'transaction.plist'
        write_plist(receipt, {'id': backup.name, 'sha256': hashlib.sha256(data).hexdigest(), 'state': state})
        receipt.chmod(0o600)
        return str(backup)

    def test_migrate_legacy_receipt(self):
        for state, native, fail in [('applied', None, False), ('applying', {'AirPort': {}}, True),
                                    ('applied', {'AirPort': {'JoinMode': 'Automatic'}}, True)]:
            with self.subTest(state=state, native=native, fail=fail):
                original = fixture()
                original['Sets'][SET]['Interface'] = {'en1': {'Owner': 'keep'}}
                original['Sets']['location-b']['Interface'] = {'en0': {'AirPort': {'JoinMode': 'Automatic'}}}
                backup = self.legacy_transaction(original, state)
                old = copy.deepcopy(original)
                old['NetworkServices'] = fixture(True)['NetworkServices']
                old['Sets'][SET]['Interface']['en0'] = {'AirPort': {'JoinMode': 'Automatic'}}
                if native is not None:  # Owner-created native keys after the first run.
                    old['Sets'][SET]['Network']['Interface']['en0'] = native
                if not fail:
                    drift = copy.deepcopy(old)
                    drift['Sets'][SET]['Interface']['en0']['AirPort']['JoinMode'] = 'Recent'
                    write_plist(self.prefs, drift)
                    before = identity(self.prefs)
                    self.assertIn('refused', self.invoke(ok=False)[1])
                    self.assertEqual(identity(self.prefs), before)
                write_plist(self.prefs, old)
                if fail:
                    self.assertIn('apply failed', self.invoke(ok=False, TEST_APPLY_FAILURE='1')[1])
                    after_commit = identity(self.prefs)
                self.assertEqual(self.invoke()[0], backup)
                if fail:
                    self.assertEqual(identity(self.prefs), after_commit)
                expected = fixture(True)
                expected['Sets'][SET]['Interface'] = original['Sets'][SET]['Interface']
                expected['Sets']['location-b'] = original['Sets']['location-b']
                self.assertEqual(read_plist(self.prefs), expected)
                after = identity(self.prefs)
                self.assertEqual(self.invoke()[0], backup)
                self.assertEqual(identity(self.prefs), after)
                self.invoke(backup)
                if native is not None:
                    original['Sets'][SET]['Network'] = old['Sets'][SET]['Network']
                self.assertEqual(read_plist(self.prefs), original)

    def test_revert_legacy_receipt(self):
        for prior in (None, {}, {'AirPort': {'JoinMode': 'Automatic'}}):
            with self.subTest(prior=prior):
                original = fixture()
                old = fixture(True)
                entity = old['Sets'][SET]['Network']['Interface'].pop('en0')
                if prior is not None:
                    original['Sets'][SET]['Interface'] = {'en0': prior}
                backup = self.legacy_transaction(original, 'applied')
                old['Sets'][SET]['Interface'] = {'en0': entity}
                if prior == {}:  # A sibling added since the first repair.
                    entity['AirPort']['Other'] = b'keep'
                    original['Sets'][SET]['Interface']['en0'] = {'AirPort': {'Other': b'keep'}}
                write_plist(self.prefs, old)
                self.invoke(backup)
                self.assertEqual(read_plist(self.prefs), original)

    def test_foreign_or_missing_service(self):
        self.fresh['NetworkServices'][SID]['Interface']['DeviceName'] = 'en9'
        self.no_write(self.fresh, 'deferred')

    def test_multiple_global_matches(self):
        self.fresh['NetworkServices']['orphan'] = copy.deepcopy(self.fresh['NetworkServices'][SID])
        self.no_write(self.fresh, 'ambiguous en0')

    def test_missing_membership(self):
        self.fresh['Sets'][SET]['Network']['Service'].pop(SID)
        self.no_write(self.fresh, 'current-set en0 service')

    def test_malformed_links(self):
        for target in ('/NetworkServices/' + USB, '/NetworkServices/missing'):
            with self.subTest(target=target):
                self.fresh['Sets'][SET]['Network']['Service'][SID]['__LINK__'] = target
                self.no_write(self.fresh, 'service link')

    def test_malformed_set(self):
        self.fresh['CurrentSet'] += '/Network'
        self.no_write(self.fresh, 'CurrentSet')

    def test_unexpected_service(self):
        for path, value in [(('UserDefinedName',), 'Office'), (('Interface', 'UserDefinedName'), 'USB'),
                            (('Interface', 'Hardware'), 'AirPort'), (('Interface', 'Type'), 'PPP')]:
            with self.subTest(path=path):
                tree = fixture()
                target = tree['NetworkServices'][SID]
                for key in path[:-1]:
                    target = target[key]
                target[path[-1]] = value
                self.no_write(tree, 'refused')

    def test_name_conflict(self):
        self.fresh['NetworkServices'][USB]['UserDefinedName'] = 'Wi-Fi'
        self.no_write(self.fresh, 'another Wi-Fi service')

    def test_malformed_ancestors_or_owner_join_choice(self):
        for en0 in ('invalid', {'AirPort': []}, {'AirPort': {'__LINK__': '/elsewhere'}},
                    {'AirPort': {'JoinMode': 'Recent'}}):
            with self.subTest(en0=en0):
                self.fresh['Sets'][SET]['Network']['Interface']['en0'] = en0
                self.no_write(self.fresh, 'refused')

    def test_partial_repair(self):
        del self.expected['Sets'][SET]['Network']['Interface']['en0']['AirPort']['JoinMode']
        self.no_write(self.expected, 'refused')
        self.expected['Sets'][SET]['Interface'] = {'en0': {'AirPort': {'JoinMode': 'Automatic'}}}
        self.no_write(self.expected, 'refused')

    def test_boot_selectors(self):
        for args in ('', 'piano-wifi-native-boot=10', 'other-piano-wifi-native-boot=1',
                     'piano-wifi-native-boot=1 piano-wifi-en0=0'):
            with self.subTest(args=args):
                self.no_write(self.fresh, 'skipped', boot=True, ok=True, TEST_BOOTARGS=args)

    def test_handover_timeout_and_retry(self):
        self.no_write(self.fresh, 'IEEE80211 en0 unavailable', boot=True, ok=True, TEST_PLACEHOLDER_PROBES='999')
        self.assertIn('retyped en0', self.invoke(boot=True, TEST_PLACEHOLDER_PROBES='1', TEST_TIMEOUT='2')[1])

    def test_recheck_handover_under_lock(self):
        # Probe counter -1 below is a dedicated fixture edge: first check passes,
        # the second (under the preferences lock) sees the placeholder again.
        self.no_write(self.fresh, 'deferred', TEST_PLACEHOLDER_PROBES='-1')

    def test_preserve_existing_automatic(self):
        entity = {'JoinMode': 'Automatic', 'Extra': b'keep'}
        self.fresh['Sets'][SET]['Network']['Interface']['en0'] = {'AirPort': entity}
        self.fresh['Sets'][SET]['Interface'] = {'en0': {'AirPort': {'JoinMode': 'Automatic'}}}
        write_plist(self.prefs, self.fresh)
        backup, _ = self.invoke()
        self.assertEqual(read_plist(self.prefs)['Sets'], self.fresh['Sets'])
        self.invoke(backup)
        self.assertEqual(read_plist(self.prefs), self.fresh)

    def test_revert_respects_intervening_edits(self):
        self.assertNotIn('en0', self.fresh['Sets'][SET]['Network']['Interface'])
        write_plist(self.prefs, self.fresh)
        backup, _ = self.invoke()
        tree = read_plist(self.prefs)
        tree['NetworkServices'][SID]['DNS']['SearchDomains'] = ['new.example.invalid']
        tree['Sets'][SET]['Network']['Interface']['en0']['AirPort']['Other'] = 'later'
        tree['System']['New'] = [1, 2, 3]
        write_plist(self.prefs, tree)
        self.invoke(backup)
        self.fresh['NetworkServices'][SID]['DNS'] = tree['NetworkServices'][SID]['DNS']
        self.fresh['Sets'][SET]['Network']['Interface']['en0'] = {'AirPort': {'Other': 'later'}}
        self.fresh['System']['New'] = [1, 2, 3]
        self.assertEqual(read_plist(self.prefs), self.fresh)

    def test_revert_prunes_only_created_parents(self):
        del self.fresh['Sets'][SET]['Network']['Interface']
        write_plist(self.prefs, self.fresh)
        backup, _ = self.invoke()
        self.invoke(backup)
        self.assertEqual(read_plist(self.prefs), self.fresh)

    def test_revert_refuses_drift_and_corrupt_backup(self):
        backup, _ = self.invoke()
        tree = read_plist(self.prefs)
        tree['NetworkServices'][SID]['UserDefinedName'] = 'Lab'
        write_plist(self.prefs, tree)
        drift = identity(self.prefs)
        self.assertIn('refused', self.invoke(backup, ok=False)[1])
        self.assertEqual(identity(self.prefs), drift)
        write_plist(self.prefs, self.expected)
        drift = identity(self.prefs)
        (Path(backup) / 'preferences.plist').write_bytes(b'corrupt')
        self.assertIn('digest mismatch', self.invoke(backup, ok=False)[1])
        self.assertEqual(identity(self.prefs), drift)

    def test_recover_interrupted_apply_and_revert(self):
        self.assertIn('apply failed', self.invoke(ok=False, TEST_APPLY_FAILURE='1')[1])
        after = identity(self.prefs)
        backup, _ = self.invoke()
        self.assertEqual(identity(self.prefs), after)
        self.assertEqual(self.trace.read_text().splitlines(), ['commit', 'apply', 'apply'])
        self.invoke(backup, ok=False, TEST_APPLY_FAILURE='1')
        reverted = identity(self.prefs)
        self.assertIn('interrupted revert', self.invoke(ok=False)[1])
        self.invoke(backup)
        self.assertEqual(identity(self.prefs), reverted)
        self.assertEqual(read_plist(self.prefs), self.fresh)

    def test_backup_failure_precedes_mutation(self):
        (self.root / 'piano').write_text('occupied')
        old = identity(self.prefs)
        self.assertIn('unsafe backup directory', self.invoke(ok=False)[1])
        self.assertEqual(identity(self.prefs), old)
        self.assertFalse(self.trace.exists())

    def test_revert_refuses_changed_identity(self):
        backup, _ = self.invoke()
        tree = read_plist(self.prefs)
        other = tree['Sets']['location-b']
        other['Network']['Interface']['en0'] = {'AirPort': {'JoinMode': 'Automatic'}}
        tree['CurrentSet'] = '/Sets/location-b'
        write_plist(self.prefs, tree)
        old = identity(self.prefs)
        self.assertIn('changed service or current set', self.invoke(backup, ok=False)[1])
        self.assertEqual(identity(self.prefs), old)
        self.assertEqual(self.trace.read_text().splitlines(), ['commit', 'apply'])

    def test_existing_empty_containers_survive_revert(self):
        self.fresh['Sets'][SET]['Network']['Interface']['en0'] = {'AirPort': {}}
        write_plist(self.prefs, self.fresh)
        backup, _ = self.invoke()
        self.invoke(backup)
        self.assertEqual(read_plist(self.prefs), self.fresh)

    def test_revert_refuses_superseded_receipt(self):
        a, _ = self.invoke()
        self.invoke(a)
        b, _ = self.invoke()
        self.assertNotEqual(a, b)
        after = identity(self.prefs)
        self.assertIn('superseded', self.invoke(a, ok=False)[1])
        self.assertEqual(after, identity(self.prefs))


if __name__ == '__main__':
    print('SCPreferences on fixture paths; ' + ('native lock/commit/apply' if os.geteuid() == 0
          else 'unprivileged snapshot export and notification trace'), flush=True)
    unittest.main(verbosity=2)
