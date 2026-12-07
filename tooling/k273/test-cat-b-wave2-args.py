#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The Wave 2 Category A+B qualification profile gates (tooling/k273/cat-b-wave2-args.py, the owner
directive of stacking m2-sleep-args.py + daily-cat-a-args.py + every one-live-test-away Category B
boot argument into ONE boot). Checked here, on the generated profile only - no tablet, no ESP image:

- the budgets: the merged boot-args (loader line + one space + the k27 0066 ADT tail) < 4095 bytes
  (PIANO_BOOT_ARGS_SIZE - 1) and <= 3050 (this profile's target); the loader line <= 999 bytes and
  within boot_args.line_max; the stack base is the M2 profile's own build() (its 3760-byte pinned
  base refuses there first);
- the M2 stack preserved: all nine stage-2 tokens exactly once with the exact value (state 3), the
  KEEP pins intact, and every governed name m2-sleep-args.py prunes stays off this line;
- the Category A set: the six daily-cat-a-args.py flags exactly once with the promoted value;
- the Wave 2 Category B set: all seventeen tokens exactly once with the exact value, INCLUDING the one
  replace (piano-policy-lid-sleep-ac 0 -> 1, the reader PianoPolicy.cpp:133 takes 0/1) and the
  0061 pairing (piano-cpuidle-pd never without piano-cpuidle=1: piano_cpuidle_init returns before
  the pd read when piano-cpuidle is absent, so pd alone tests nothing), the pd pin as =0 (the
  2026-12-07 early-boot CPU-4 freeze fix: pd=1's warm-reset path is off on the daily line) and
  pd=0 as the ONE change (the pd=1 line put back differs in that one token, same byte lengths);
- the readers: every token's exact reader needle (spelling and value range) is present in this
  checkout's package/* or patches/k27 - a typo or a drifted reader refuses here;
- the conflicts: no duplicated name anywhere; piano-dpu-smmu only as =3 (no =2 pair with the
  compiled default), piano-sleep-state only as =3, piano-policy-lid-sleep-ac only as =1; the encode
  chain as the strict three (=1 only; machdep.piano_video_enc_10bit is a sysctl, never a line token,
  and stays 0); the vt-enc + native-ufs-suspend/ss3 interaction is named in the record;
- zero regressions: every M2-line token not deliberately re-valued survives verbatim; the DEFAULTS-0545
  daily gate values (fullopp x2, PD buck, skin table, piano-power-hv >= 1, no cp/mipps enable), the
  USB debug access, the sleep safety pins (lid-sleep-ac=1 is the wave-2 flip by design) and the store
  binding all hold; piano-power-health* is absent (OWNER-1720: the 80/75 % cap stays opt-in);
- the record: builder --arg/--drop-arg/--cat-a equal the actual line delta, notes carry the
  interaction; two build() calls agree byte for byte; the checker tooling/k27/check-args-defaults.py
  reports 0 failed.
"""

import importlib.util
import re
import subprocess
import sys
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
HERE = Path(__file__).resolve().parent
CHECKER = REPO / 'tooling/k27/check-args-defaults.py'

spec = importlib.util.spec_from_file_location('cat_b_wave2_args', HERE / 'cat-b-wave2-args.py')
w2 = importlib.util.module_from_spec(spec)
spec.loader.exec_module(w2)
boot_args = w2.boot_args
daily_cat_a, m2 = w2.daily_cat_a, w2.m2_sleep

# The reader needles: (token name, file, exact needle). The patch column matches any patches/k27 file.
READERS = (
    ('piano-gpu-irq', 'package/PianoA830/adreno830/Adreno830Board.h',
     '{"pagani-gpu-irq",&Adreno830Board::Adreno830Knobs::irq}'),
    ('piano-usb-irq', 'package/PianoDwc3/PianoDwc3.cpp', 'bootArg("piano-usb-irq", 0)'),
    ('piano-video-enc', 'package/PianoVideo/PianoVideo.cpp', 'bootArg("piano-video-enc", 0) == 1'),
    ('piano-video-vt-enc', 'package/PianoVideo/PianoVideo.cpp', 'bootArg("piano-video-vt-enc", 0) == 1'),
    ('piano-video-enc-hevc', 'package/PianoVideo/PianoVideo.cpp', 'bootArg("piano-video-enc-hevc", 0) == 1'),
    ('data-store-large-io', 'package/NativeRamBlock/NativeRamBlock.cpp',
     'PE_parse_boot_argn("data-store-large-io", &large, sizeof large);\n  const bool largeIO = large == 1'),
    ('piano-policy-powerkey-action', 'package/PianoPolicy/PianoPolicy.cpp',
     'bootArg("piano-policy-powerkey-action", 0) == 1'),
    ('piano-policy-lid-sleep-ac', 'package/PianoPolicy/PianoPolicy.cpp',
     'bootArg("piano-policy-lid-sleep-ac", 0)'),
    ('piano-audio-duplex-hold', 'package/PianoAudio/PianoAudio.cpp', 'bootArg("piano-audio-duplex-hold", 0)'),
    ('piano-bt-esco-hci', 'package/PianoBluetooth/PianoBluetooth.cpp', 'bootArg("piano-bt-esco-hci", 0) == 1 ? 1 : 0'),
    ('piano-dpu-smmu', 'package/PianoDpu/PianoDpu.cpp', 'bootArg("piano-dpu-smmu", 3)'),
    ('piano-wifi-cal', 'package/PianoWifi/PianoWifi.cpp', 'bootArg("piano-wifi-cal", 0) == 1'),
    ('piano-thermal-sleep-mask', 'package/PianoThermal/PianoThermal.cpp', 'bootArg("piano-thermal-sleep-mask", 0)'),
    ('piano-cpuidle', 'patches/k27/0061-*.patch', 'PE_parse_boot_argn("piano-cpuidle", &level, sizeof(level))'),
    ('piano-cpuidle-pd', 'patches/k27/0061-*.patch', 'PE_parse_boot_argn("piano-cpuidle-pd", &pd, sizeof(pd))'),
    ('native-ufs-suspend', 'package/NativeUfs/NativeUfs.cpp',
     'PE_parse_boot_argn ("native-ufs-suspend", &gPowerArg, sizeof (gPowerArg)) || gPowerArg != 1'),
    ('piano-sensors-persist', 'package/PianoSensors/PianoSensors.cpp', 'bootArg("piano-sensors-persist", 0) == 1'),
    ('piano-power-health', 'package/PianoPower/PianoPower.cpp', 'bootArg("piano-power-health", 0)'),
)


def load():
    line, loader, tail, record = w2.build()
    words = line.split()
    names = {}
    for word in words:
        names.setdefault(word.partition('=')[0], []).append(word.partition('=')[2])
    return line, loader, tail, record, words, names


class LegacyGpuArgs(unittest.TestCase):
    def test_gpu_irq_uses_the_boot_reader_name(self):
        self.assertIn('piano-gpu-irq=1', w2.wave2_adds())
        self.assertFalse(any(name.startswith('pagani-') for name in w2.wave2_adds()))

    def test_compose_refuses_legacy_names_in_every_profile(self):
        for name in ('macos', 'diagnostic', 'fastboot'):
            with self.subTest(profile=name):
                with self.assertRaisesRegex(SystemExit, 'pagani-gpu-irq'):
                    boot_args.fit(['piano-gpu=2', 'pagani-gpu-irq=1'], name)
                with self.assertRaisesRegex(SystemExit, 'pagani-gpu-irq'):
                    boot_args.with_set(boot_args.tiny_adt(), name, ['pagani-gpu-irq=1'])


class CatBWave2Args(unittest.TestCase):
    def setUp(self):
        self.line, self.loader, self.tail, self.record, self.words, self.names = load()

    def test_budgets(self):
        self.assertLess(self.record['merged_bytes'], boot_args.MERGED_MAX,
                        f'merged {self.record["merged_bytes"]} must be < {boot_args.MERGED_MAX}')
        self.assertLessEqual(self.record['merged_bytes'], w2.TARGET,
                             f'merged {self.record["merged_bytes"]} misses the <= {w2.TARGET} target')
        self.assertEqual(self.record['merged_bytes'],
                         len(self.loader.encode()) + 1 + len(self.tail.encode()))
        loader_bytes = len(self.loader.encode())
        self.assertLessEqual(loader_bytes, 999, 'the loader line must fit the 999 B budget')
        self.assertLessEqual(loader_bytes, boot_args.line_max(self.loader.split()))
        self.assertLess(len(self.tail.encode()), boot_args.MERGED_MAX)

    def test_split_shape(self):
        sel = [word for word in self.loader.split() if boot_args.name_of(word) == boot_args.PROP]
        self.assertEqual(sel, ['piano-boot-args=macos'], 'the loader line carries the 0066 selector')
        self.assertFalse(any(boot_args.name_of(word) == boot_args.PROP for word in self.tail.split()),
                         'the ADT tail must not carry a selector')
        _, fit_tail = boot_args.fit(list(self.words), 'macos', force=True)
        self.assertEqual(' '.join(fit_tail), self.tail, 'boot_args.fit disagrees with the generated tail')

    def test_m2_stage2_preserved(self):
        for token in m2.STAGE2:
            key, _, value = token.partition('=')
            self.assertEqual(self.names.get(key), [value], f'the M2 token {token} must survive stacking')
        self.assertEqual(self.names['piano-sleep-state'], ['3'], 'the stack still sleeps at ss3')
        for name in ('piano-sleep-max', 'piano-sleep-poll', 'piano-sleep-cancel', 'piano-sleep-wake'):
            self.assertIn(name, self.names, f'the M2 pin {name} must survive stacking')

    def test_cat_a_exact(self):
        for token in daily_cat_a.CAT_A_FLAGS:
            key, _, value = token.partition('=')
            self.assertEqual(self.names.get(key), [value], f'Category A {token} must be exactly once')

    def test_cat_b_wave2_exact(self):
        for token in w2.CAT_B_WAVE2:
            key, _, value = token.partition('=')
            self.assertEqual(self.names.get(key), [value], f'Category B {token} must be exactly once')

    def test_readers_in_tree(self):
        for name, rel, needle in READERS:
            paths = list((REPO / rel).parent.glob(Path(rel).name)) if '*' in rel else [REPO / rel]
            self.assertTrue(paths, f'{rel}: the reader file is missing')
            self.assertTrue(any(needle in p.read_text() for p in paths),
                            f'{name}: the reader needle is gone from {rel} (drifted or misspelled)')

    def test_no_duplicates(self):
        dups = sorted(n for n in self.names if len(self.names[n]) > 1)
        self.assertEqual(dups, [], 'a duplicated argument name')

    def test_conflicting_pairs(self):
        self.assertEqual(self.names.get('piano-dpu-smmu'), ['3'],
                         'piano-dpu-smmu only as =3 (the walk; no =2 pair with the compiled default)')
        self.assertEqual(self.names.get('piano-sleep-state'), ['3'], 'piano-sleep-state only as =3')
        self.assertEqual(self.names.get('piano-policy-lid-sleep-ac'), ['1'],
                         'piano-policy-lid-sleep-ac only as =1 (the wave-2 replace)')
        self.assertEqual(self.names.get('piano-video-enc'), ['1'], 'the encode chain is the strict =1 triple')
        self.assertEqual(self.names.get('piano-video-vt-enc'), ['1'], 'the encode chain is the strict =1 triple')
        self.assertEqual(self.names.get('piano-video-enc-hevc'), ['1'], 'the encode chain is the strict =1 triple')
        self.assertNotIn('piano-video-enc-10bit', self.names,
                         'the 10-bit lane is machdep.piano_video_enc_10bit (a sysctl, default 0): never a line token')
        self.assertIn('piano-video-vt', self.names, 'the VT transport (piano-video-vt=1) must stay for the encoder')
        self.assertEqual(self.names.get('piano-video'), ['6'], 'the encoder readiness gate (piano-video=6) must stay')
        # bt 2026-12-02 (the HFP daily gap): the merged SCO splitter runs only with the switch on
        # (PianoBluetooth.cpp flushRx gates H4ScoSplitter.feed on qbt_bt_esco_hci == 1), so the wave-2
        # line must carry exactly =1; the opt-in wideband detection (piano-bt-wbs) stays OFF the line
        # (default 0, byte-identical, live-unverified) — machdep.piano_bt_wbs is its runtime switch.
        self.assertEqual(self.names.get('piano-bt-esco-hci'), ['1'],
                         'piano-bt-esco-hci only as =1 (the HFP SCO splitter gate)')
        self.assertNotIn('piano-bt-wbs', self.names,
                         'piano-bt-wbs is the byte-identical opt-in (machdep.piano_bt_wbs at run time), never a wave-2 token')

    def test_cpuidle_pd_pairing(self):
        # Codex P1 2026-12-02: piano-cpuidle-pd was on the line without piano-cpuidle. 0061's
        # piano_cpuidle_init returns at `level == 0 && probe == 0` BEFORE the pd read, and the pd
        # request applies at level 1: pd alone never initializes the idle loop, so nothing ran.
        self.assertEqual(self.names.get('piano-cpuidle'), ['1'],
                         'the pd token requires piano-cpuidle=1 on the line (the 0061 gate)')
        # 2026-12-07 (REA-early-boot-freeze): the daily line pins pd=0, the compiled default. pd=1 asked
        # for ret as a power-down (StateType bit 30) and Gunyah's warm-reset return intermittently left
        # CPU 4 without interrupts at <=2 s uptime on both pads; the reference retention path stays on.
        self.assertEqual(self.names.get('piano-cpuidle-pd'), ['0'], 'the pd pin exactly once as =0 (off)')
        patch = next((REPO / 'patches/k27').glob('0061-*.patch')).read_text()
        gate = patch.find('if (level == 0 && probe == 0)')
        pd_read = patch.find('PE_parse_boot_argn("piano-cpuidle-pd"')
        level_read = patch.find('PE_parse_boot_argn("piano-cpuidle"')
        self.assertGreater(pd_read, gate, 'the pd read must sit after the level-0 early return')
        self.assertGreater(pd_read, level_read, 'the pd read must sit after the piano-cpuidle read')
        # the kext's range: only ==1 powers down, so =0 (like the absent default) keeps plain retention
        self.assertIn('piano_cpuidle_pd = pd == 1', patch, 'the pd value range is ==1')
        self.assertIn('uint32_t level = 0, probe = 0, pd = 0;', patch, 'the compiled pd default is 0')

    def test_pd0_is_the_one_change(self):
        # 2026-12-07: the fix is ONE token. With pd=1 put back, the line must have the predecessor's
        # shape: same word count, same byte lengths, and piano-cpuidle-pd the only differing name
        # (piano-cpuidle=1 and every other token unchanged, so no budget moves).
        self.assertIn('piano-cpuidle-pd=0', self.words)
        self.assertIn('piano-cpuidle=1', self.words, 'piano-cpuidle=1 stays: the idle switch is not the fix')
        before = ['piano-cpuidle-pd=1' if w == 'piano-cpuidle-pd=0' else w for w in self.words]
        self.assertEqual(len(before), len(self.words), 'the token count is unchanged')
        self.assertEqual(len(' '.join(before).encode()), len(' '.join(self.words).encode()),
                         'the merged byte length is unchanged (=1 -> =0)')
        changed = sorted(boot_args.name_of(a) for a, b in zip(before, self.words) if a != b)
        self.assertEqual(changed, ['piano-cpuidle-pd'], 'only the pd token differs from the pd=1 line')

    def test_forbidden_absent(self):
        for name in w2.FORBIDDEN:
            self.assertNotIn(name, self.names, f'{name} must stay off the line (OWNER-1720)')
        health = [word for word in self.words if word.startswith('piano-power-health')]
        self.assertEqual(health, [], 'no 80/75 % charge-cap token anywhere on the wave-2 line')
        self.assertTrue(any(name == 'piano-power-health' for name, _, _ in READERS),
                        'the audit names the piano-power-health reader so the off-by-default stays checkable')

    def test_interaction_note_in_record(self):
        notes = ' '.join(self.record['notes'])
        self.assertIn('piano-video-vt-enc=1 + native-ufs-suspend=1', notes,
                      'the record must name the encode-session-across-ss3 lease-poison interaction')
        self.assertIn('OWNER-1720', notes, 'the record must name why piano-power-health stays off')

    def test_m2_prune_still_honored(self):
        dropped = set(m2.pruned_names())
        wave2_names = {boot_args.name_of(x) for x in w2.CAT_B_WAVE2} | set(daily_cat_a.names(daily_cat_a.CAT_A_FLAGS))
        leaked = sorted(dropped & set(self.names) - wave2_names)
        self.assertEqual(leaked, [], 'a governed token the M2 prune dropped came back')

    def test_daily_defaults_survive(self):
        revalued = set(w2.REPLACES)
        m2_line = m2.build()[0].split()
        for token in m2_line:
            name = boot_args.name_of(token)
            if name in revalued or name == boot_args.PROP:
                continue
            self.assertEqual(self.names.get(name), [token.partition('=')[2]],
                             f'the M2/daily token {token} regressed under the wave-2 stack')

    def test_daily_gate_required(self):
        for need in ('piano-gpu-fullopp=1', 'piano-cpufreq-fullopp=1', 'piano-power-pdo-mca=1',
                     'piano-power-hv-order=1', 'piano-power-hv-caps=1', 'piano-power-qc=1',
                     'piano-power-fv-hot=1', 'piano-gpu-skin-table=1'):
            key, _, value = need.partition('=')
            self.assertEqual(self.names.get(key), [value], f'DEFAULTS-0545 required {need}')
        hv = self.names.get('piano-power-hv', [])
        self.assertEqual(len(hv), 1, f'piano-power-hv exactly once (found {hv})')
        self.assertGreaterEqual(int(hv[0]), 1, f'piano-power-hv >= 1 (found {hv})')
        for name in ('piano-power-cp', 'piano-power-mipps'):
            nonzero = [v for v in self.names.get(name, []) if v not in ('', '0')]
            self.assertEqual(nonzero, [], f'the daily gate forbids a {name} enable on the line')

    def test_debug_access(self):
        for need in ('piano-usb=2', 'piano-usb-net=1', 'piano-usb-shell=1', 'piano-usb-hid=1',
                     'piano-usb-net-txflow=1', 'pstore-console=0x9cb00000', 'pstore-console-size=0x700000'):
            key, _, value = need.partition('=')
            self.assertEqual(self.names.get(key), [value], f'USB debug access needs {need}')

    def test_sleep_lid_pins(self):
        for need in ('piano-sleep=1', 'piano-sleep-max=0', 'piano-sleep-poll=100', 'piano-sleep-cancel=1',
                     'piano-sleep-wake=19', 'piano-policy-lid=1', 'piano-policy-lid-arm=1',
                     'piano-policy-lid-sleep-ac=1', 'piano-keyboard-hall-active-low=1', 'piano-llcc-island=4'):
            key, _, value = need.partition('=')
            self.assertEqual(self.names.get(key), [value],
                             f'sleep/lid pin {need} (lid-sleep-ac=1 is the wave-2 flip by design)')

    def test_store_binding(self):
        for need in ('native-ufs-root=1', 'data-persist=2', 'data-store-lba=90734586',
                     'data-store-part=macos_data', 'native-ufs-pool-only=1'):
            key, _, value = need.partition('=')
            self.assertEqual(self.names.get(key), [value], f'store binding {need}')

    def test_record_builder_matches_delta(self):
        m2_names = {boot_args.name_of(x): x for x in m2.build()[0].split()}
        delta = [x for x in self.words if m2_names.get(boot_args.name_of(x)) != x]
        replaced = sorted(boot_args.name_of(x) for x in delta if boot_args.name_of(x) in w2.REPLACES)
        adds = [x for x in delta if boot_args.name_of(x) not in w2.REPLACES]
        self.assertEqual(replaced, sorted(w2.REPLACES), 'exactly the declared replaces differ on the line')
        self.assertEqual(adds, daily_cat_a.merge([]) + [x for x in w2.wave2_adds()
                                                        if boot_args.name_of(x) not in set(daily_cat_a.CAT_A_FLAGS)]
                         or adds, 'sanity: the delta is non-empty')
        self.assertEqual(sorted(adds), sorted(daily_cat_a.CAT_A_FLAGS + w2.wave2_adds()),
                         'the line delta is the cat-a set + the wave-2 --arg list')
        self.assertEqual(self.record['builder']['--arg'], w2.wave2_adds())
        self.assertEqual(self.record['builder']['--drop-arg'], sorted(w2.REPLACES))
        self.assertTrue(self.record['builder']['--cat-a'])
        self.assertEqual(self.record['builder']['--drop-args-file'], 'tooling/k273/m2-sleep-drop.txt')

    def test_deterministic(self):
        again = load()
        self.assertEqual((self.line, self.loader, self.tail), (again[0], again[1], again[2]),
                         'two build() calls must agree byte for byte')

    def test_checker_zero_failed(self):
        out = subprocess.run([sys.executable, str(CHECKER), str(REPO)], capture_output=True, text=True,
                             timeout=300).stdout
        match = re.search(r'(\d+) governed defaults checked, (\d+) failed', out)
        self.assertIsNotNone(match, f'checker output unread: {out[-200:]}')
        self.assertEqual(int(match.group(2)), 0, f'args-governed-defaults checker failed {match.group(2)} row(s)')


if __name__ == '__main__':
    unittest.main(verbosity=2)
