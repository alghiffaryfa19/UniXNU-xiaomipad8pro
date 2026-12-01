#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Apply k27 patch 0082 to scratch copies of its four files and check that the boot argument's behaviour is unchanged.

The XNU source is read only. It must carry the k27 series through 0080 as the 27.3 line builds it (0062/0064's piano_pm.c,
0063/0069/0080's piano_pm.h). Checked: the round trip; piano_sleep_init (piano-sleep-max's parse and the 30 s test default)
and piano_sleep_format (machdep.piano_sleep) unchanged; the poll loop's only change is its limit, now this suspend's; the entry
sets that limit from piano_sleep_limit_s(piano_sleep_max_s, the one-shot) before any use and before the cancel check, and keeps
the piano-sleep-max line for a suspend without a one-shot; the new OID is root-writable only (no CTLFLAG_ANYBODY) and
machdep.piano_sleep is unchanged. The decisions themselves: tooling/k27/piano-pm/test_piano_sleep_next_policy.c.
"""

import argparse
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
PATCH = REPO / 'patches/k27/0082-k27-piano-sleep-max-next-one-shot-timer-wake.patch'
FILES = [Path('osfmk/arm64/piano_pm.c'), Path('osfmk/arm64/piano_pm.h'), Path('bsd/dev/arm64/sysctl.c')]
NEW = Path('osfmk/arm64/piano_sleep_next_policy.h')


def code_lines(source):
    source = re.sub(r'/\*.*?\*/', '', source, flags=re.S)
    return [' '.join(code.split()) for line in source.splitlines()
            if (code := line.partition('//')[0].strip())]


def function_body(lines, name, nth=0):
    starts = [i for i, line in enumerate(lines) if line == name or line.startswith(name + '(')]
    start = starts[nth]
    while lines[start] != '{':
        start += 1
    depth, end = 0, start
    for end in range(start, len(lines)):
        depth += lines[end].count('{') - lines[end].count('}')
        if depth == 0:
            break
    return lines[start + 1:end]


class SleepNextTests(unittest.TestCase):
    xnu = None

    @classmethod
    def setUpClass(cls):
        cls.scratch = tempfile.TemporaryDirectory(prefix='piano-sleep-next-')
        root = Path(cls.scratch.name)
        cls.base, cls.new = {}, {}
        for f in FILES:
            data = (cls.xnu / f).read_bytes()
            cls.base[f] = data
            (root / f).parent.mkdir(parents=True, exist_ok=True)
            (root / f).write_bytes(data)
        apply = ['git', '--git-dir=/dev/null', 'apply', '--whitespace=error-all']
        subprocess.run([*apply, '--check', PATCH], cwd=root, check=True)
        subprocess.run([*apply, PATCH], cwd=root, check=True)
        for f in FILES + [NEW]:
            cls.new[f] = (root / f).read_bytes()
        reverse = root / 'reverse'
        for f in FILES + [NEW]:
            (reverse / f).parent.mkdir(parents=True, exist_ok=True)
            (reverse / f).write_bytes(cls.new[f])
        subprocess.run([*apply, '--reverse', PATCH], cwd=reverse, check=True)
        cls.round_trip = ({f: cls.base[f] for f in FILES}, {f: (reverse / f).read_bytes() for f in FILES},
                          (reverse / NEW).exists())
        cls.pm0 = code_lines(cls.base[FILES[0]].decode())
        cls.pm1 = code_lines(cls.new[FILES[0]].decode())

    @classmethod
    def tearDownClass(cls):
        cls.scratch.cleanup()

    def test_round_trip(self):
        before, after, new_left = self.round_trip
        self.assertEqual(before, after)
        self.assertFalse(new_left)

    def test_header_is_the_host_tested_copy(self):
        self.assertEqual(self.new[NEW], (REPO / 'tooling/k27/piano-pm/piano_sleep_next_policy.h').read_bytes())

    def test_boot_argument_parse_and_sysctl_format_unchanged(self):
        for name in ('piano_sleep_init', 'piano_sleep_format', 'piano_wake_poll', 'piano_sleep_system_up'):
            self.assertEqual(function_body(self.pm1, name), function_body(self.pm0, name), name)
        init = function_body(self.pm1, 'piano_sleep_init')
        self.assertIn('PE_parse_boot_argn("piano-sleep-max", &piano_sleep_max_s, sizeof(piano_sleep_max_s));', init)
        self.assertIn('piano_sleep_max_s = 30;', init)

    def test_loop_changes_only_its_limit(self):
        old = function_body(self.pm0, 'piano_s2idle_loop')
        new = function_body(self.pm1, 'piano_s2idle_loop')
        i = old.index('const uint64_t limit = (uint64_t)piano_sleep_max_s * frq;')
        self.assertEqual(new[:i] + new[i + 1:], old[:i] + old[i + 1:])
        self.assertEqual(new[i], 'const uint64_t limit = (uint64_t)piano_sleep_cur_max_s * frq;')
        # no other timer is made from the boot argument's value directly
        self.assertFalse(any('piano_sleep_max_s * frq' in line for line in self.pm1))
        self.assertEqual(sum('piano_sleep_cur_max_s * frq' in line for line in self.pm1), 1)

    def test_entry_sets_the_limit_first_and_keeps_the_boot_line(self):
        body = function_body(self.pm1, 'piano_s2idle_enter')
        count = body.index('const uint32_t n = ++piano_sleep_count;')
        self.assertEqual(body[count + 1:count + 3], [
            'const uint32_t next_s = piano_sleep_next_take_now();',
            'piano_sleep_cur_max_s = piano_sleep_limit_s(piano_sleep_max_s, next_s);',
        ])
        first_use = min(i for i, line in enumerate(body) if 'piano_sleep_cur_max_s' in line)
        self.assertEqual(first_use, count + 2)
        self.assertLess(count + 2, body.index('if (piano_cancel_take(true, cancel_who, cancel_why)) {'))
        self.assertIn('} else if (piano_sleep_max_s) {', body)
        k = body.index('} else if (piano_sleep_max_s) {')
        self.assertEqual(body[k + 1], 'printf("piano-sleep: automatic wake after %u s (piano-sleep-max)\\n", piano_sleep_max_s);')
        self.assertTrue(any('piano_sleep_cur_max_s ? " timer" : ""' in line for line in body))
        self.assertFalse(any('piano_sleep_max_s ? " timer" : ""' in line for line in body))
        # every line of the entry before 0082 is still there, in order (the timer word now from this suspend's limit), and
        # each added line belongs to the one-shot: with next_s 0 the entry runs as before
        old = [line.replace('piano_sleep_max_s ? " timer"', 'piano_sleep_cur_max_s ? " timer"')
               for line in function_body(self.pm0, 'piano_s2idle_enter')]
        old[old.index('if (piano_sleep_max_s) {')] = '} else if (piano_sleep_max_s) {'
        it, added = iter(range(len(body))), []
        for want in old:
            for i in it:
                if body[i] == want:
                    break
                added.append(body[i])
            else:
                self.fail(f'entry line lost: {want}')
        added += [body[i] for i in it]
        self.assertTrue(added)
        for line in added:
            self.assertTrue('next_s' in line or 'piano_sleep_cur_max_s' in line or 'piano_sleep_max_next' in line or
                            line in ('}', 'piano_sleep_cur_max_s, piano_sleep_max_s);', 'next_s);'), line)

    def test_sysctl_is_root_writable_only_and_piano_sleep_unchanged(self):
        s0 = code_lines(self.base[FILES[2]].decode())
        s1 = code_lines(self.new[FILES[2]].decode())
        i = s1.index('SYSCTL_PROC(_machdep, OID_AUTO, piano_sleep_max_next,')
        self.assertEqual(s1[i + 1], 'CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_KERN | CTLFLAG_LOCKED,')
        self.assertFalse(any('ANYBODY' in line for line in s1[i:i + 4]))
        j0, j1 = s0.index('SYSCTL_PROC(_machdep, OID_AUTO, piano_sleep,'), s1.index('SYSCTL_PROC(_machdep, OID_AUTO, piano_sleep,')
        self.assertEqual(s1[j1:j1 + 4], s0[j0:j0 + 4])
        self.assertEqual(function_body(s1, 'sysctl_piano_sleep SYSCTL_HANDLER_ARGS'),
                         function_body(s0, 'sysctl_piano_sleep SYSCTL_HANDLER_ARGS'))

    def test_stubs_for_a_kernel_without_the_sleep(self):
        self.assertEqual(len([line for line in self.pm1 if line == 'piano_sleep_max_next_get(void)']), 2)
        self.assertEqual(len([line for line in self.pm1 if line.startswith('piano_sleep_max_next_set(int seconds')]), 2)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('xnu', type=Path, help='read-only k27 XNU source through 0080 or 0081, before 0082')
    args = parser.parse_args()
    SleepNextTests.xnu = args.xnu.resolve()
    unittest.main(argv=[__file__], verbosity=2)
