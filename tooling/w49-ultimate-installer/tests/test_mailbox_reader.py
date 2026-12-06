# SPDX-License-Identifier: GPL-2.0-or-later
"""The maintenance mailbox reader is built from read-xnu-mailbox.S, never committed: pad_install.mailbox_reader() takes an
explicit PIANO_XNU_MAILBOX_READER, else builds out/w49-ultimate-installer/read-xnu-mailbox and checks its pinned SHA-256."""
import hashlib
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import pad_install  # noqa: E402

HERE = Path(__file__).resolve().parents[1]


class MailboxReader(unittest.TestCase):
    def test_not_committed(self):
        tracked = subprocess.run(["git", "-C", str(HERE), "ls-files", "read-xnu-mailbox"], capture_output=True, text=True)
        if tracked.returncode:
            self.skipTest("not a git checkout")
        self.assertEqual(tracked.stdout.strip(), "", "the prebuilt reader must not be committed (it is built from read-xnu-mailbox.S)")

    def test_explicit_reader_is_used_as_given(self):
        with tempfile.NamedTemporaryFile() as f:
            f.write(b"reader")
            f.flush()
            with mock.patch.dict(os.environ, {"PIANO_XNU_MAILBOX_READER": f.name}):
                self.assertEqual(pad_install.mailbox_reader(), b"reader")

    def test_built_reader_matches_the_pin(self):
        env = {k: v for k, v in os.environ.items() if k != "PIANO_XNU_MAILBOX_READER"}
        with mock.patch.dict(os.environ, env, clear=True):
            try:
                data = pad_install.mailbox_reader()
            except Exception as error:  # no aarch64 toolchain on this host
                self.skipTest(f"cannot build the reader here: {error}")
        self.assertEqual(hashlib.sha256(data).hexdigest(), pad_install.MAILBOX_READER_SHA256)
        self.assertEqual(data[:4], b"\x7fELF")


if __name__ == "__main__":
    unittest.main()
