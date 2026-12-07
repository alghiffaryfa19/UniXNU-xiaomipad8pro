#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The M2 deep-sleep ESP boot-args profile gates (tooling/k273/m2-sleep-args.py, goal M2's ONE change:
the stage-2 deep-sleep set on the daily line, REA docs/drivers/20261202-daily-sleep/
L2-SLEEP-LID-POWERKEY-REA.md). Checked here, on the generated profile only - no tablet, no ESP image:

- the budgets: the merged boot-args (the loader line + one space + the k27 0066 ADT tail, the kernel's
  own arithmetic) is < 4095 bytes (the kernel's PIANO_BOOT_ARGS_SIZE - 1) and meets this profile's
  <= 3900 target; the loader line is <= 999 bytes and fits its budget; the pinned base is
  still the 3732-byte c17 line minus the ledger-19 fix's frozen piano-rtc-offset (a drift refuses
  here, not silently);
- the stage-2 set: all nine tokens (piano-sleep-state=3 piano-sleep-rpmh=1 piano-llcc-island-live=1
  piano-gpu-suspend=1 piano-gpu-sleep-ddr=1 piano-wcn-sleep-release=1 piano-sleep-usb=0
  piano-dark-idle=15 piano-sleep-sched=1), each exactly once with the exact value;
- the prune's soundness: every dropped name is a governed row of tooling/k27/args-governed-defaults.txt
  whose installed value equals the value the line carried (the checker tooling/k27/check-args-defaults.py
  proves the compiled default: this test additionally runs it and requires 0 failed), and no KEEP pin is
  dropped; the checked-in m2-sleep-drop.txt matches the generator's list;
- the preset/second-reader retention: the line keeps piano-gpu-fullopp=1 and piano-gpu-hfi=0, and ONE
  given preset argument switches the whole Android-curve preset off (PianoGpuAndroidPreset.h
  presetActive) - so every preset-coupled GPU token the base carries (r3b, daily, governor, profile,
  speedbin, dcvs, maxlevel, dcvs-max, dcvs-min, acd, rails, ddr, ddr-floor) stays verbatim (a pruned
  r3b reads 0 and the qualification refuses the fullopp line; dcvs-max loses its given flag), and the
  audited multi-reader tokens (piano-dpu-flip: NativeGopDisplay/PianoDpDisplay read it defaulting 1;
  piano-backlight-android: PianoSensors reads it defaulting 0; piano-power-policy: PianoUsbHost reads
  it defaulting 0) stay verbatim too - pruning would change that reader's runtime;
- zero regressions on the mandatory daily defaults: every base token the prune keeps survives verbatim;
  the daily gate's required values (DEFAULTS-0545: fullopp x2, PD buck, skin table; piano-power-hv >= 1;
  no charge-pump / MiPPS token), the USB debug access (piano-usb=2, -net=1, -shell=1, -hid=1,
  -net-txflow=1, the pstore console mirror), the sleep/lid safety pins (piano-sleep=1, -max=0, -poll=100,
  -cancel=1, -wake=19, lid=1, lid-arm=1, lid-sleep-ac=0, hall-active-low=1, llcc-island=4) and the store
  binding (native-ufs-root=1, data-persist=2, the bound LBA) all hold.
"""

import importlib.util
import re
import subprocess
import sys
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
HERE = Path(__file__).resolve().parent
DROP_FILE = HERE / 'm2-sleep-drop.txt'
CHECKER = REPO / 'tooling/k27/check-args-defaults.py'

spec = importlib.util.spec_from_file_location('m2_sleep_args', HERE / 'm2-sleep-args.py')
m2 = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m2)

boot_args = m2.boot_args  # the repo's own tooling/adt/boot_args.py, loaded by the generator

# The preset-coupled GPU tokens (class P of args-governed-defaults.txt): the line's retained
# piano-gpu-fullopp=1/piano-gpu-hfi=0 disable the whole Android-curve preset (PianoGpuAndroidPreset.h
# presetActive returns false when ANY preset argument is given), so pruning one would fall back to its
# off-curve field default - r3b to 0 (the qualification refuses the fullopp line), dcvs-max without the
# given flag, governor/daily/maxlevel off the Android curve. All must stay, at the installed value.
PRESET_COUPLED_GPU = ('piano-gpu-r3b', 'piano-gpu-daily', 'piano-gpu-governor', 'piano-gpu-profile',
                      'piano-gpu-speedbin', 'piano-gpu-dcvs', 'piano-gpu-maxlevel', 'piano-gpu-dcvs-max',
                      'piano-gpu-dcvs-min', 'piano-gpu-acd', 'piano-gpu-rails', 'piano-gpu-ddr',
                      'piano-gpu-ddr-floor')
# The audited multi-reader tokens: a second reader's default differs from the installed value, so the
# token must stay (the package/* audit checked every other drop candidate's absent fallbacks too).
SECOND_READER_TOKENS = {
    'piano-dpu-flip': 'package/NativeGopDisplay/NativeGopDisplay.cpp + PianoDpDisplay.h read it defaulting 1',
    'piano-backlight-android': 'package/PianoSensors/PianoSensors.cpp reads it defaulting 0',
    'piano-power-policy': 'package/PianoUsbHost/PianoUsbHost.cpp reads it defaulting 0',
}


def load():
    line, loader, tail, record = m2.build()
    words = line.split()
    names = {}
    for w in words:
        k, _, v = w.partition('=')
        names.setdefault(k, []).append(v)
    return line, loader, tail, record, words, names


class M2SleepArgs(unittest.TestCase):
    def setUp(self):
        self.line, self.loader, self.tail, self.record, self.words, self.names = load()
        self.base = m2.base_tokens()
        self.drop = set(m2.pruned_names())

    def test_budgets(self):
        self.assertEqual(len(' '.join(self.base).encode()), 3732, 'the pinned c17 base drifted')
        merged = len(self.loader.encode()) + 1 + len(self.tail.encode())
        self.assertEqual(merged, self.record['merged_bytes'])
        self.assertLess(merged, boot_args.MERGED_MAX, f'merged {merged} must be < {boot_args.MERGED_MAX}')
        self.assertLessEqual(merged, 3900, f'merged {merged} misses the <= 3900 target')
        self.assertLessEqual(len(self.loader.encode()), 999, 'the loader line must fit the 999 B budget')
        self.assertLessEqual(len(self.loader.encode()), boot_args.line_max(self.loader.split()))
        self.assertLess(len(self.tail.encode()), boot_args.MERGED_MAX)

    def test_split_shape(self):
        sel = [w for w in self.loader.split() if boot_args.name_of(w) == boot_args.PROP]
        self.assertEqual(sel, ['piano-boot-args=macos'], 'the loader line carries the 0066 selector')
        self.assertFalse(any(boot_args.name_of(w) == boot_args.PROP for w in self.tail.split()),
                         'the ADT tail must not carry a selector')
        _, fit_tail = boot_args.fit(list(self.words), 'macos', force=True)
        self.assertEqual(' '.join(fit_tail), self.tail, 'boot_args.fit disagrees with the generated tail')

    def test_stage2_exact(self):
        for token in m2.STAGE2:
            k, _, v = token.partition('=')
            self.assertEqual(self.names.get(k), [v], f'{k} must be exactly {token}')
        self.assertEqual(self.names['piano-sleep-state'], ['3'], 'the daily line must sleep at state 3 (ss3)')
        for name in ('piano-sleep-rpmh', 'piano-llcc-island-live', 'piano-gpu-suspend', 'piano-gpu-sleep-ddr',
                     'piano-wcn-sleep-release', 'piano-sleep-usb', 'piano-dark-idle', 'piano-sleep-sched'):
            self.assertIn(name, self.names, f'{name} missing from the M2 line')

    def test_ledger19_clock_fix(self):
        # REA-ledger19 ONE change: the frozen piano-rtc-offset=1794397906 (measured against the
        # counter's 2026-11-11 zero point, stale after the 2026-11-23 full-drain re-zero) is off the
        # line - k27 0060 dates the boot from the SDAM cell instead; piano-rtc=1 stays.
        self.assertNotIn('piano-rtc-offset', self.names, 'the frozen RTC offset must be off the line')
        self.assertEqual(self.names.get('piano-rtc'), ['1'], 'piano-rtc=1 must stay on the line')

    def test_no_duplicates(self):
        dups = sorted(n for n in self.names if len(self.names[n]) > 1)
        self.assertEqual(dups, [], 'a duplicated argument name')

    def test_preset_coupled_gpu_tokens_retained(self):
        base = {boot_args.name_of(x): x.partition('=')[2] for x in self.base}
        self.assertEqual(self.names.get('piano-gpu-fullopp'), ['1'], 'the retained fullopp disables the preset')
        self.assertEqual(self.names.get('piano-gpu-hfi'), ['0'], 'the retained hfi disables the preset too')
        for name in PRESET_COUPLED_GPU:
            self.assertIn(name, self.names, f'preset token {name} must stay on the M2 line '
                                            f'(the preset is off under the retained fullopp=1)')
            self.assertNotIn(name, self.drop, f'preset token {name} must not be pruned')
            self.assertEqual(self.names[name], [base[name]],
                             f'preset token {name} must carry the installed value verbatim')

    def test_second_reader_tokens_retained(self):
        base = {boot_args.name_of(x): x.partition('=')[2] for x in self.base}
        for name, why in SECOND_READER_TOKENS.items():
            self.assertIn(name, self.names, f'second-reader token {name} must stay: {why}')
            self.assertNotIn(name, self.drop, f'second-reader token {name} must not be pruned: {why}')
            self.assertEqual(self.names[name], [base[name]],
                             f'second-reader token {name} must carry the installed value verbatim')

    def test_prune_soundness(self):
        governed = m2.governed_names()
        base_names = {boot_args.name_of(x) for x in self.base}
        for name in self.drop:
            self.assertIn(name, governed, f'{name} dropped but not governed')
            self.assertIn(name, base_names, f'{name} dropped but not on the base line')
        for name in m2.KEEP & governed:
            self.assertNotIn(name, self.drop, f'KEEP pin {name} must not be pruned')
            self.assertIn(name, self.names, f'KEEP pin {name} missing from the M2 line')
        # every dropped name's installed line value equals the governed row's installed value
        # (runtime-identical); site-pin rows ('-') are proven by the checker's needle instead.
        rows = {}
        for raw in (REPO / 'tooling/k27/args-governed-defaults.txt').read_text().splitlines():
            cols = raw.split('#', 1)[0].split('|')
            if len(cols) >= 3 and cols[0].strip():
                rows.setdefault(cols[0].strip(), []).append((cols[1].strip(), cols[2].strip()))
        for name in self.drop:
            values = [v for _, v in rows[name]]
            token = next(x for x in self.base if boot_args.name_of(x) == name)
            got = token.partition('=')[2]
            if got.isdigit() and all(v.isdigit() for v in values):
                self.assertIn(int(got), [int(v) for v in values], f'{name}={got} not the governed value {values}')
            elif '-' not in values:
                self.assertIn(got, values, f'{name}={got} not the governed value {values}')

    def test_checker_zero_failed(self):
        out = subprocess.run([sys.executable, str(CHECKER), str(REPO)], capture_output=True, text=True,
                             timeout=300).stdout
        m = re.search(r'(\d+) governed defaults checked, (\d+) failed', out)
        self.assertIsNotNone(m, f'checker output unread: {out[-200:]}')
        self.assertEqual(int(m.group(2)), 0, f'args-governed-defaults checker failed {m.group(2)} row(s)')

    def test_drop_file_matches(self):
        names = [raw.split('#', 1)[0].strip() for raw in DROP_FILE.read_text().splitlines()]
        names = [n for n in names if n]
        self.assertEqual(sorted(names), sorted(self.drop), 'the checked-in drop file drifted from the generator')
        self.assertEqual(len(names), len(set(names)), 'a duplicated drop-file name')
        self.assertEqual(set(names) & m2.KEEP, set(), 'a KEEP pin inside the drop file')

    def test_daily_defaults_survive(self):
        base_names = {boot_args.name_of(x): x for x in self.base}
        for token in self.base:
            name = boot_args.name_of(token)
            if name in self.drop or name in {'piano-sleep-state', boot_args.PROP}:
                continue
            self.assertEqual(self.names.get(name), [token.partition('=')[2]],
                             f'daily token {token} regressed')

    def test_daily_gate_required(self):
        # mirrors daily-gate defaults.json profile_required / profile_min / profile_forbidden_names_nonzero
        for need in ('piano-gpu-fullopp=1', 'piano-cpufreq-fullopp=1', 'piano-power-pdo-mca=1',
                     'piano-power-hv-order=1', 'piano-power-hv-caps=1', 'piano-power-qc=1',
                     'piano-power-fv-hot=1', 'piano-gpu-skin-table=1'):
            k, _, v = need.partition('=')
            self.assertEqual(self.names.get(k), [v], f'DEFAULTS-0545 required {need}')
        hv = self.names.get('piano-power-hv', [])
        self.assertEqual(len(hv), 1, f'piano-power-hv exactly once (found {hv})')
        self.assertGreaterEqual(int(hv[0]), 1, f'piano-power-hv >= 1 (found {hv})')
        for name in ('piano-power-cp', 'piano-power-mipps'):
            nonzero = [v for v in self.names.get(name, []) if v not in ('', '0')]
            self.assertEqual(nonzero, [], f'the daily gate forbids a {name} enable on the line')

    def test_debug_access(self):
        for need in ('piano-usb=2', 'piano-usb-net=1', 'piano-usb-shell=1', 'piano-usb-hid=1',
                     'piano-usb-net-txflow=1', 'pstore-console=0x9cb00000', 'pstore-console-size=0x700000'):
            k, _, v = need.partition('=')
            self.assertEqual(self.names.get(k), [v], f'USB debug access needs {need}')

    def test_sleep_lid_pins(self):
        for need in ('piano-sleep=1', 'piano-sleep-max=0', 'piano-sleep-poll=100', 'piano-sleep-cancel=1',
                     'piano-sleep-wake=19', 'piano-policy-lid=1', 'piano-policy-lid-arm=1',
                     'piano-policy-lid-sleep-ac=0', 'piano-keyboard-hall-active-low=1', 'piano-llcc-island=4'):
            k, _, v = need.partition('=')
            self.assertEqual(self.names.get(k), [v], f'sleep/lid pin {need}')

    def test_store_binding(self):
        for need in ('native-ufs-root=1', 'data-persist=2', 'data-store-lba=90734586',
                     'data-store-part=macos_data', 'native-ufs-pool-only=1'):
            k, _, v = need.partition('=')
            self.assertEqual(self.names.get(k), [v], f'store binding {need}')


if __name__ == '__main__':
    unittest.main(verbosity=2)
