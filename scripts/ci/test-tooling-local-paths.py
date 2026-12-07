#!/usr/bin/env python3
"""Tests for check-tooling-local-paths.py, including the real checkout."""

import importlib.util
from pathlib import Path
import unittest


ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("check_tooling_local_paths", ROOT / "scripts/ci/check-tooling-local-paths.py")
CHECK = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(CHECK)


class ToolingLocalPathCheckTests(unittest.TestCase):
    def test_real_repository_has_no_unlisted_placeholders(self):
        self.assertEqual(CHECK.find_offenders(CHECK.repository_files()), [])

    def test_non_test_python_and_shell_are_rejected(self):
        files = [
            ("tooling/new/install.py", b"value = '<local path>'"),
            ("tooling/new/install.sh", b"GPT_DIR='<local path>'"),
        ]
        self.assertEqual(CHECK.find_offenders(files), ["tooling/new/install.py", "tooling/new/install.sh"])

    def test_tests_and_the_explicit_historic_allow_list_are_exempt(self):
        allowed = next(iter(CHECK.ALLOW_LIST))
        files = [
            ("tooling/new/tests/install.py", b"<local path>"),
            ("tooling/new/test_install.py", b"<local path>"),
            (allowed, b"<local path>"),
            ("scripts/new/install.py", b"<local path>"),
            ("tooling/new/install.py", b"no placeholder"),
        ]
        self.assertEqual(CHECK.find_offenders(files), [])

    def test_allow_list_cannot_cover_a_new_file(self):
        files = [("tooling/w49-ultimate-r5u9d/release.py", b"<local path>")]
        self.assertEqual(CHECK.find_offenders(files), ["tooling/w49-ultimate-r5u9d/release.py"])


if __name__ == "__main__":
    unittest.main()
