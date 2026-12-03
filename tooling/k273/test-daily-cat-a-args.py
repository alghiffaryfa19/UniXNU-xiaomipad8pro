#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host-only tests of the daily ESP line's Category A promotion (the 2026-12-02 hidden-features audit's
Fix-image gate): tooling/k273/daily-cat-a-args.py and its build-esp.py wiring (the daily profile's
--cat-a/--no-cat-a and the --arg override rule). No tablet, no build, no file of out/.

1. the promoted set itself: the six tokens, each NAME=VALUE, unique names, the audit's values.
2. merge(): adds only flags whose name the line does not carry (the A/B rollback tokens piano-usbhost=0
   piano-dp=0 native-gop-display-frame-info=0 stand as given, unduplicated), keeps the input list
   untouched, and is idempotent.
3. the daily macos line (build-esp.py args_of, the daily profile): every promoted flag exactly once with
   the promoted value; --no-cat-a leaves none; the overrides stand.
4. ZERO regressions to the DEFAULTS-0545 baseline: --no-cat-a's line today equals the pre-promotion set -
   every token of the promoted line's base is on both lines with the same value (PD buck charging, the
   debug USB console/hid, the input drivers, the boot guard, the store), and the governed defaults
   (piano-gpu-fullopp=1, piano-cpufreq-fullopp=1) stay OFF the line as governance keeps them (compiled
   defaults, check-args-defaults.py below).
5. the budgets via boot_args.fit: no ADT split (tail []), loader line <= 999 bytes, merged < 4096 bytes,
   for the promoted macos line and --merge's own plan(); a line that cannot fit is refused by fit.
6. the other entries: macos-diag and fastboot carry none of the promoted names (diag = the pre-promotion
   line + the reset tokens, the A/B baseline; fastboot stays minimal).
7. args governance untouched: check-args-defaults.py over this checkout reports 0 failed.
8. the CLI: --emit, --emit-arg, --merge and --check (it merges first, prints the fit report, and refuses a
   duplicated name; the library check() refuses a line without the flags).

  test-daily-cat-a-args.py
"""
import importlib.util
import os
import subprocess
import sys
import tempfile
import types
from pathlib import Path

HERE = Path(__file__).resolve().parent
D = HERE.parents[1]
sys.path.insert(0, str(D / 'tooling/persist'))
import common  # noqa: E402

daily_cat_a = common.by_path('daily_cat_a', HERE / 'daily-cat-a-args.py')
boot_args = common.by_path('boot_args', D / 'tooling/adt/boot_args.py')
build_esp = common.by_path('build_esp', D / 'tooling/persist/build-esp.py')

failures = []


def check(ok, what):
    print(('  ok    ' if ok else '  FAIL  ') + what, flush=True)
    if not ok:
        failures.append(what)


def ns(arg=(), cat_a=None, drop_arg=()):
    """A build-esp.py args_of() namespace: the parser's defaults, --arg ARG, --[no-]cat-a CAT_A."""
    return types.SimpleNamespace(arg=list(arg), drop_arg=list(drop_arg), rtc_offset=None, replace_data=None,
                                 flatten_data=None, diag_reset_after=240, boot_guard=None, fast_boot=None,
                                 deny_exec=[], cat_a=cat_a)


def daily_lines(arg=(), cat_a=None):
    return build_esp.args_of(ns(arg, cat_a), build_esp.PROFILES['daily'], 0)


def split(line):
    return line.split()


def main():
    for var in ('PIANO_RESET_AFTER', 'PIANO_FAST_BOOT', 'PIANO_DENY_EXEC'):
        os.environ.pop(var, None)   # the canonical line, whatever the shell had set

    flags, rollback = daily_cat_a.CAT_A_FLAGS, daily_cat_a.ROLLBACK
    names = daily_cat_a.names(flags)

    print('1. the promoted set')
    check(len(flags) == 6, f'six flags, got {len(flags)}')
    check(len(set(names)) == 6, 'unique names')
    check(all('=' in x and x.split('=', 1)[1].isdigit() for x in flags), 'every flag is NAME=VALUE')
    check([x.split('=', 1) for x in flags] == [['piano-usbhost', '4'], ['piano-dp', '2'],
                                               ['native-gop-display-frame-info', '1'], ['piano-keyboard-auth', '1'],
                                               ['piano-wifi-join-current', '1'], ['piano-wifi-avail-retry', '1']],
          'the audit values: usbhost=4 dp=2 frame-info=1 keyboard-auth=1 wifi join-current/avail-retry=1')
    check(set(daily_cat_a.names(rollback)) <= set(names), 'the rollback names are promoted names')

    print('2. merge()')
    check(daily_cat_a.merge([]) == flags, 'on an empty line it is exactly the six flags')
    base = ['debug=0x14e', 'piano-gpu=2', 'data-persist=0']
    merged = daily_cat_a.merge(base)
    check(merged == base + flags and base == ['debug=0x14e', 'piano-gpu=2', 'data-persist=0'],
          'the flags join at the end and ARGS is not touched')
    over = daily_cat_a.merge(['piano-usbhost=0', 'piano-dp=0', 'native-gop-display-frame-info=0'])
    check(all(x in over for x in rollback), 'the A/B rollback tokens stand as given')
    check(not any(x in over for x in ('piano-usbhost=4', 'piano-dp=2', 'native-gop-display-frame-info=1')),
          'an overridden name is not added in its promoted value')
    check([x for x in over if x not in rollback] == flags[3:], 'the un-overridden flags are still added')
    check(daily_cat_a.merge(merged) == merged, 'merge() is idempotent')
    check(daily_cat_a.merge(base + ['piano-wifi-avail-retry=2']) == base + ['piano-wifi-avail-retry=2'] + flags[:5],
          'a differently valued override keeps its own value')

    print('3. the daily macos line')
    lines = daily_lines()
    words = split(lines['macos'])
    for flag in flags[2:]:
        check(words.count(flag) == 1, f'{flag} exactly once')
    check(not any(daily_cat_a.name_of(w) in names[:2] for w in words), 'the two governed levels are absent')
    off = daily_lines(cat_a=False)['macos']
    check(set(w for w in split(off) if daily_cat_a.name_of(w) in names) == set(rollback[:2]),
          '--no-cat-a explicitly disables the two default-on drivers')
    over_lines = daily_lines(rollback)
    over_words = split(over_lines['macos'])
    check(all(over_words.count(x) == 1 for x in rollback), 'the rollback --arg tokens stand exactly once')
    check(not any(x in over_words for x in flags[:3]), 'and replace the promoted values')
    check(all(over_words.count(x) == 1 for x in flags[3:]), 'the un-overridden flags are still promoted')

    print('4. DEFAULTS-0545 zero regressions')
    baseline = daily_lines(cat_a=False)['macos']
    promoted = lines['macos']
    base_values = {}
    for w in split(baseline):
        name, _, value = w.partition('=')
        base_values[name] = value
    regressions = []
    for w in split(promoted):
        name, _, value = w.partition('=')
        if name in names:
            continue
        if name not in base_values:
            regressions.append(f'{name} is new outside the promoted set')
        elif base_values[name] != value:
            regressions.append(f'{name}={value} was {base_values[name]}')
    check(not regressions, f'every pre-promotion token keeps its value ({regressions})')
    for keep in ('piano-power-policy=1', 'piano-power-rp=1', 'piano-thermal=1', 'piano-thermal-adc=1',
                 'piano-usb-hid=1', 'piano-boot-guard=180', 'data-persist=2', 'sheng-smp=1',
                 'piano-wifi-native-boot=1'):
        check(keep in promoted, f'DEFAULTS-0545 keeps {keep}')
    # the governed defaults stay OFF the line: governance removed them (their compiled defaults pin the
    # values), so the promoted line must not carry them either
    off_line = ' '.join(split(promoted))
    check('piano-gpu-fullopp' not in off_line and 'piano-cpufreq-fullopp' not in off_line,
          'the governed fullopp defaults stay off the line (pinned by check-args-defaults.py)')

    print('5. the budgets (boot_args.fit)')
    for label, line in (('macos', promoted), ('plan(line)', ' '.join(daily_cat_a.plan(split(promoted))[0]))):
        args = split(line)
        prefix, tail = boot_args.fit(args, None)
        report = dict(line_bytes=len(' '.join(prefix).encode()), loader_max=boot_args.line_max(prefix),
                      merged_bytes=len(line.encode()))
        check(tail == [], f'{label}: no ADT tail needed')
        check(report['line_bytes'] <= daily_cat_a.LOADER_MAX, f"{label}: loader line {report['line_bytes']} <= {daily_cat_a.LOADER_MAX}")
        check(report['merged_bytes'] < daily_cat_a.MERGED_MAX, f"{label}: merged {report['merged_bytes']} < {daily_cat_a.MERGED_MAX}")
    try:
        boot_args.fit(['a' * 1200], None)   # nothing movable: the split cannot help
        refused = False
    except SystemExit:
        refused = True
    check(refused, 'a line that cannot fit is refused by fit')
    try:
        daily_cat_a.check(['debug=0x14e'])
        missing_refused = False
    except SystemExit as error:
        missing_refused = 'not on the line' in str(error)
    check(missing_refused, 'check() refuses a line without the flags')

    print('6. the other entries')
    diag = split(lines['macos-diag'])
    fastboot = split(lines['fastboot'])
    check(set(w for w in diag if daily_cat_a.name_of(w) in names) == set(rollback[:2]),
          'macos-diag explicitly disables the two qualified drivers')
    check(set(w for w in fastboot if daily_cat_a.name_of(w) in names) == set(rollback[:2]),
          'fastboot explicitly disables the two qualified drivers')
    check(set(boot_args.diagnostic_driver_args([])) <= set(fastboot), 'all installed driver levels are disabled on fastboot')
    check('piano-keyboard=2' in diag and 'piano-video=0' in diag and 'piano-video-vt=0' in diag,
          'diag preserves legacy profile levels and keeps unselected video/VideoToolbox off')
    check(f'piano-reset-after={ns().diag_reset_after}' in diag and 'piano-reset-to=bootloader' in diag,
          'diag retains the timed reset')
    with tempfile.TemporaryDirectory(prefix='piano-diag-fit-') as tmp:
        kc = Path(tmp) / 'kc'
        kc.write_bytes(boot_args.KC_MARKER)
        prefixes, staged = build_esp.fit_entry_args(lines, boot_args.tiny_adt(), kc)
        for name, line in lines.items():
            restored, _ = boot_args.merged(prefixes[name], staged)
            restored = [w for w in restored.split() if boot_args.name_of(w) != boot_args.PROP]
            check(set(restored) == set(line.split()), f'{name} survives the loader/ADT split')

    print('7. args governance untouched')
    run = subprocess.run([sys.executable, str(D / 'tooling/k27/check-args-defaults.py'), str(D)],
                         capture_output=True, text=True, timeout=300)
    check(run.returncode == 0 and ' 0 failed' in run.stdout,
          f"check-args-defaults.py: 0 failed ({run.stdout.strip().splitlines()[-1] if run.stdout else run.stderr.strip()})")
    run = subprocess.run([sys.executable, str(D / 'tooling/adt/boot_args.py'), '--self-test'],
                         capture_output=True, text=True, timeout=300)
    check(run.returncode == 0, 'boot_args.py --self-test passes')

    print('8. the CLI')
    run = subprocess.run([sys.executable, str(HERE / 'daily-cat-a-args.py'), '--emit'],
                         capture_output=True, text=True, timeout=60)
    check(run.stdout.strip() == ' '.join(flags), '--emit prints the six tokens')
    run = subprocess.run([sys.executable, str(HERE / 'daily-cat-a-args.py'), '--emit-arg'],
                         capture_output=True, text=True, timeout=60)
    check(run.stdout.strip() == ' '.join(f'--arg {x}' for x in flags), '--emit-arg prints --arg words')
    run = subprocess.run([sys.executable, str(HERE / 'daily-cat-a-args.py'), '--check', 'debug=0x14e'],
                         capture_output=True, text=True, timeout=60)
    check(run.returncode == 0 and 'piano-usbhost=4' in run.stdout and 'fit:' in run.stderr,
          '--check merges first and passes with the fit report')
    run = subprocess.run([sys.executable, str(HERE / 'daily-cat-a-args.py'), '--check'] + split(promoted),
                         capture_output=True, text=True, timeout=60)
    check(run.returncode == 0 and 'overrides' not in run.stderr, '--check passes the promoted daily line')
    run = subprocess.run([sys.executable, str(HERE / 'daily-cat-a-args.py'), '--check'] + over_lines['macos'].split(),
                         capture_output=True, text=True, timeout=60)
    check(run.returncode == 0 and 'piano-usbhost=0' in run.stderr, '--check reports the overrides')
    doubled = daily_cat_a.merge(split(promoted)) + ['piano-usbhost=4']
    run = subprocess.run([sys.executable, str(HERE / 'daily-cat-a-args.py'), '--check'] + doubled,
                         capture_output=True, text=True, timeout=60)
    check(run.returncode != 0 and 'twice' in run.stderr, '--check refuses a duplicated name')
    run = subprocess.run([sys.executable, str(HERE / 'daily-cat-a-args.py'), '--merge', 'debug=0x14e'],
                         capture_output=True, text=True, timeout=60)
    check(run.stdout.strip() == 'debug=0x14e ' + ' '.join(flags), '--merge prints the merged line')

    print(f'\n{"FAILURES: " + str(len(failures)) if failures else "test-daily-cat-a-args: all checks passed"}')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
