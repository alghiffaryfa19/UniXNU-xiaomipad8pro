#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The daily ESP line's Category A additions (the 2026-12-02 hidden-features audit,
HIDDEN-IMPLEMENTED-FEATURES-AUDIT.md, its Fix-image gate): six implemented-but-off boot arguments
promoted onto the daily profile's boot-args line, with the fit and the A/B rollback kept explicit.

  piano-usbhost=4                  read-only UCSI role observation (U1/U2/Phase-U Arm 1/2/U3b proven; +1 wake/s idle)
  piano-dp=2                       DP survey: DPCD + EDID read, one status line (proven, stays device)
  native-gop-display-frame-info=1  the CoreAnimation frame-info heartbeat (presentedTime, the 61.45 Hz pacing path)
  piano-keyboard-auth=1            the cover's authentication answered (the test-image recipes' proven run)
  piano-wifi-join-current=1        the current-join receipt rule for scans (pure software)
  piano-wifi-avail-retry=1         the availability retry for scans (pure software)

Governance (args-governed-defaults.txt:15-16): absence keeps a driver inert, so promotion means adding the
tokens to the daily ESP line, never a compiled-default flip. None of the six names has a row in
args-governed-defaults.txt (the checker still pins every governed default; check-args-defaults.py).

The A/B escape stays on the command line: give a rollback token explicitly (--arg piano-usbhost=0, and the
audit's pair piano-dp=0, native-gop-display-frame-info=0) and that given value wins - merge() adds only
flags whose name the line does not carry yet, so nothing is ever duplicated and the last value wins as
usual. Pure functions over argument lists, so another helper's tokens compose after these
(merge(merge(daily_args, cat_a), sleep_args) - the shape m2-sleep-args.py can use).

  daily-cat-a-args.py --emit                   the six tokens, space separated
  daily-cat-a-args.py --emit-arg               the six tokens as build-esp.py --arg NAME=VALUE words
  daily-cat-a-args.py --merge ARG [ARG ...]    the arguments with the flags added, then the fit report
  daily-cat-a-args.py --check ARG [ARG ...]    --merge plus: every flag exactly once (or explicitly
                                               overridden), the loader line <= 999 bytes, merged < 4096
"""
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / 'adt'))
import boot_args  # noqa: E402   fit(), line_max(), MERGED_MAX: the split and the budgets

# The exact Fix-image gate set (the audit's tier 1 + the zero-risk set): nothing else moves here. Values are
# the implemented levels the readers take (usbhost 4 = the decision-only observation; dp 2 = the survey).
CAT_A_FLAGS = ['piano-usbhost=4', 'piano-dp=2', 'native-gop-display-frame-info=1',
               'piano-keyboard-auth=1', 'piano-wifi-join-current=1', 'piano-wifi-avail-retry=1']
# The A/B rollback tokens (the audit's gate names the first three; the wifi/auth pair is pure software and
# its --arg NAME=0 works the same way through merge()'s override rule).
ROLLBACK = ['piano-usbhost=0', 'piano-dp=0', 'native-gop-display-frame-info=0']
LOADER_MAX = boot_args.LINE_MAX - 1   # 999: the tools' loader-line budget (build-esp.py refuses at >= 1000)
MERGED_MAX = boot_args.MERGED_MAX     # 4095: k27 0066's PIANO_BOOT_ARGS_SIZE - 1


def name_of(arg):
    return arg.split('=', 1)[0]


def names(args):
    return [name_of(x) for x in args]


def merge(args, cat_a=None):
    """ARGS (a boot-args line as a list) with the Category A flags added: a flag whose name is already
    present anywhere in ARGS (an explicit --arg, the A/B rollback tokens among them) wins and is not
    duplicated; the rest join in CAT_A order at the end. Returns a new list; ARGS is not touched, so
    composing another helper's tokens after this one stays a plain function call."""
    cat_a = CAT_A_FLAGS if cat_a is None else list(cat_a)
    present = set(names(args))
    return list(args) + [x for x in cat_a if name_of(x) not in present]


def plan(args):
    """(line, tail, report) for merge(ARGS): boot_args.fit's split (the tail is [] while the line fits -
    the six flags together fit today's daily line with room to spare), plus the byte counts against the
    budgets. SystemExit (from fit) when no split can meet them."""
    line, tail = boot_args.fit(merge(args), None)
    line_bytes = len(' '.join(line).encode())
    tail_bytes = len(' '.join(tail).encode())
    report = {'line_bytes': line_bytes, 'loader_max': boot_args.line_max(line), 'tail_bytes': tail_bytes,
              'merged_bytes': line_bytes + (1 + tail_bytes if tail else 0), 'merged_max': MERGED_MAX}
    return line, tail, report


def check(args, cat_a=None):
    """The --check contract over ARGS (the line a build made, merged or not): every flag of CAT_A_FLAGS
    exactly once (a name given twice is ambiguous - refused), its value either the promoted one or an
    explicit override (the A/B rollback), and plan()'s budgets. Returns the fit report; SystemExit says
    what fails."""
    cat_a = CAT_A_FLAGS if cat_a is None else list(cat_a)
    seen = {}
    for word in args:
        name = name_of(word)
        if name in names(cat_a):
            if name in seen:
                raise SystemExit(f'{name} twice on the line ({seen[name]!r}, {word!r}): the reader takes the last, '
                                 'the line must carry one')
            seen[name] = word
    missing = [x for x in cat_a if name_of(x) not in seen]
    if missing:
        raise SystemExit(f'not on the line: {" ".join(missing)} (a --no-cat-a build, or merge() was skipped)')
    overrides = [word for name, word in seen.items() if word not in cat_a]
    line, tail, report = plan(args)
    if report['line_bytes'] > report['loader_max']:
        raise SystemExit(f"the loader line is {report['line_bytes']} bytes; the budget is {report['loader_max']}")
    if report['merged_bytes'] >= MERGED_MAX:
        raise SystemExit(f"the merged boot-args would be {report['merged_bytes']} bytes; the kernel takes {MERGED_MAX}")
    report['overrides'] = overrides
    report['tail'] = tail
    return report


def main():
    args = [x for x in sys.argv[1:]]
    mode, rest = '--emit', []
    if args and args[0] in ('--emit', '--emit-arg', '--merge', '--check'):
        mode, rest = args[0], args[1:]
    if mode == '--emit':
        print(' '.join(CAT_A_FLAGS))
    elif mode == '--emit-arg':
        print(' '.join(f'--arg {x}' for x in CAT_A_FLAGS))
    else:
        merged = merge(rest)
        if mode == '--merge':
            print(' '.join(merged))
        else:
            report = check(merged)
            print(' '.join(merged))
            tail = f", tail {report['tail_bytes']} B: {' '.join(report['tail'])}" if report['tail'] else ''
            print(f"fit: line {report['line_bytes']}/{report['loader_max']} B{tail}; merged "
                  f"{report['merged_bytes']} < {report['merged_max']} B"
                  + (f"; overrides {', '.join(report['overrides'])}" if report['overrides'] else ''), file=sys.stderr)


if __name__ == '__main__':
    main()
