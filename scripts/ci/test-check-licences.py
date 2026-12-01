#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Licence coverage check (release-readiness B6): the real tree must pass, and the coverage rules must
classify known positives and negatives correctly (assembled in a temporary tree, no git needed)."""
import importlib.util
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
CHECKER = ROOT / 'tooling' / 'ci' / 'check-licences.py'

spec = importlib.util.spec_from_file_location('check_licences', CHECKER)
cl = importlib.util.module_from_spec(spec)
spec.loader.exec_module(cl)

BSD2P = 'Copyright (c) 2026, someone.\n\nSPDX-License-Identifier: BSD-2-Clause-Patent\n'
GPL2P = ('Copyright (c) 2026, someone. All rights reserved.\n\nSPDX-License-Identifier: GPL-2.0-or-later\n'
         '\nThis program is free software; you can redistribute it and/or modify it under the terms of the '
         'GNU General Public License as published by the Free Software Foundation; either version 2 of the '
         'License, or (at your option) any later version.\n')


class RealTree(unittest.TestCase):
    def test_repo_is_green(self):
        r = subprocess.run([sys.executable, str(CHECKER)], capture_output=True, text=True,
                           cwd=str(HERE))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn('licence check: OK', r.stdout)
        self.assertIn('UPSTREAM directories checked', r.stdout)


class CoverageRules(unittest.TestCase):
    def tree(self, files):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        for rel, body in files.items():
            p = Path(tmp.name) / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(body)
        return tmp.name

    def test_spdx_header(self):
        root = self.tree({'pkg/a.c': '// SPDX-License-Identifier: MIT\nint a;\n'})
        errors, counts = cl.check(root, ['pkg/a.c'], notice_text='# NOTICE\n')
        self.assertEqual(counts['spdx'], 1)
        self.assertEqual([p for p, _ in errors if p == 'pkg/a.c'], [])

    def test_gpl_spdx_header(self):
        root = self.tree({'LICENSE': GPL2P, 'pkg/a.c': '// SPDX-License-Identifier: GPL-2.0-or-later\nint a;\n'})
        errors, counts = cl.check(root, ['pkg/a.c'], notice_text='# NOTICE\n')
        self.assertEqual(counts['spdx'], 1)
        self.assertEqual(errors, [])

    def test_dir_licence_covers(self):
        root = self.tree({'pkg/LICENSE': BSD2P, 'pkg/a.c': 'int a;\n'})
        kind, detail = cl.nearest_cover(root, 'pkg/a.c')
        self.assertEqual((kind, detail), ('local', 'pkg/LICENSE'))

    def test_upstream_with_licence_reference(self):
        root = self.tree({'pkg/UPSTREAM': 'from X, BSD-2-Clause-Patent, see LICENSE there.\n',
                          'pkg/a.py': 'x = 1\n'})
        self.assertEqual(cl.nearest_cover(root, 'pkg/a.py'), ('upstream', 'pkg/UPSTREAM'))

    def test_upstream_boundary_without_licence_is_an_error(self):
        root = self.tree({'pkg/UPSTREAM': 'derived from repo XYZ at abc123.\n',
                          'pkg/a.c': 'int a;\n'})
        self.assertEqual(cl.nearest_cover(root, 'pkg/a.c'), ('boundary', 'pkg/UPSTREAM'))
        errors, _ = cl.check(root, ['pkg/a.c'])
        self.assertTrue(any('boundary' in m for _, m in errors), errors)

    def test_root_licence_is_the_fallback(self):
        root = self.tree({'LICENSE': GPL2P, 'tool/a.sh': 'echo hi\n'})
        self.assertEqual(cl.nearest_cover(root, 'tool/a.sh'), ('root', 'LICENSE'))
        errors, counts = cl.check(root, ['tool/a.sh'], notice_text='# NOTICE\n')
        self.assertEqual((errors, counts['root']), ([], 1))

    def test_boundary_beats_root_licence(self):
        root = self.tree({'LICENSE': GPL2P,
                          'pkg/UPSTREAM': 'derived from repo XYZ at abc123.\n',
                          'pkg/a.c': 'int a;\n'})
        errors, _ = cl.check(root, ['pkg/a.c'])
        self.assertTrue(errors, 'the root licence must not reach past an UPSTREAM boundary')

    def test_dir_licence_beats_upstream_boundary(self):
        root = self.tree({'pkg/UPSTREAM': 'derived from repo XYZ at abc123.\n',
                          'pkg/LICENSE': BSD2P, 'pkg/a.c': 'int a;\n'})
        errors, counts = cl.check(root, ['pkg/a.c'], notice_text='# NOTICE\n')
        self.assertEqual(([e for e in errors if e[0] == 'pkg/a.c'], counts['local']), ([], 1))

    def test_unexpected_spdx_id_is_refused(self):
        root = self.tree({'LICENSE': GPL2P, 'a.c': '// SPDX-License-Identifier: Apache-2.0\nint a;\n'})
        errors, counts = cl.check(root, ['a.c'])
        self.assertEqual(counts['spdx'], 0)
        self.assertTrue(any('allow-list' in m for _, m in errors), errors)

    def test_root_licence_must_state_the_default_id(self):
        root = self.tree({'LICENSE': BSD2P, 'a.c': 'int a;\n'})
        errors, _ = cl.check(root, ['a.c'], notice_text='# NOTICE\n')
        self.assertTrue(any('does not state GPL-2.0-or-later' in m for _, m in errors), errors)

    def test_notice_must_list_upstream_dirs(self):
        root = self.tree({'LICENSE': GPL2P,
                          'pkg/UPSTREAM': 'BSD-2-Clause-Patent, see LICENSE.\n',
                          'pkg/a.c': '// SPDX-License-Identifier: MIT\nint a;\n'})
        errors, _ = cl.check(root, ['pkg/UPSTREAM', 'pkg/a.c'], notice_text='# NOTICE\n')
        self.assertTrue(any('pkg/UPSTREAM' in p for p, _ in errors), errors)
        errors, _ = cl.check(root, ['pkg/UPSTREAM', 'pkg/a.c'],
                             notice_text='# NOTICE\n- `pkg/` provenance\n')
        self.assertEqual(errors, [])

    def test_missing_root_licence_is_an_error(self):
        root = self.tree({'a.c': 'int a;\n'})
        errors, _ = cl.check(root, ['a.c'], notice_text='# NOTICE\n')
        self.assertTrue(any(p == 'LICENSE' for p, _ in errors), errors)

    def test_non_source_files_are_ignored(self):
        root = self.tree({'LICENSE': GPL2P, 'README.md': '# x\n', 'data/t.tbl': '00\n'})
        errors, counts = cl.check(root, ['README.md', 'data/t.tbl'], notice_text='# NOTICE\n')
        self.assertEqual((errors, sum(counts.values())), ([], 0))


if __name__ == '__main__':
    sys.exit(unittest.main())
