"""Host regression tests for maintainer-only installer path resolution."""

import hashlib
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch


HERE = Path(__file__).resolve().parent
INSTALLER = HERE.parent
sys.path.insert(0, str(INSTALLER))

import installer_paths  # noqa: E402


def load_writer():
    spec = importlib.util.spec_from_file_location("esp_write_path_test", INSTALLER / "esp-write.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class EspWriterPathTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="installer-paths-")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)

    def test_dynamic_writer_import_from_any_cwd(self):
        script = (
            "import importlib.util, pathlib, sys; "
            "p = pathlib.Path(sys.argv[1]); "
            "s = importlib.util.spec_from_file_location('writer_from_elsewhere', p); "
            "m = importlib.util.module_from_spec(s); s.loader.exec_module(m); "
            "assert m.W == p.resolve().parents[2]; "
            "assert m.FAST_IO == m.W / 'out/persist/maint-fast-io'; "
            "assert m.common.ESP_FIRST == 71527424; "
            "print('WRITER_IMPORT_OK')"
        )
        result = subprocess.run(
            [sys.executable, "-I", "-c", script, str(INSTALLER / "esp-write.py")],
            cwd=self.root, capture_output=True, text=True, timeout=20,
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("WRITER_IMPORT_OK", result.stdout)

    def test_missing_gpt_directory_is_a_stop_not_a_traceback(self):
        with patch.dict(os.environ, {"PIANO_GPT_DIR": str(self.root / "missing")}, clear=False):
            writer = load_writer()
            with self.assertRaises(writer.Stop) as caught:
                writer.gpt_dir()
        message = str(caught.exception)
        self.assertIn("final-gpt-head.bin", message)
        self.assertIn("PIANO_GPT_DIR", message)

        gpt = self.root / "gpt"
        gpt.mkdir()
        for part in ("head", "tail"):
            (gpt / f"final-gpt-{part}.bin").write_bytes(part.encode())
        argv = [
            sys.executable, str(INSTALLER / "esp-write-pad1.py"),
            "--legacy-writer", str(INSTALLER / "esp-write.py"), "--out", str(self.root),
            "--gpt-head", "0" * 64, "--gpt-tail", "0" * 64, "--log", str(self.root / "writer.log"),
            "install", "--new", str(self.root / "new.img"), "--new-sha", "0" * 64,
            "--expect-record", str(self.root / "record.json"), "--backup-dir", str(self.root),
        ]
        env = dict(os.environ, PIANO_GPT_DIR=str(self.root / "absent"))
        result = subprocess.run(argv, cwd=self.root, env=env, capture_output=True, text=True, timeout=20)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("STOP:", result.stderr)
        self.assertIn("final-gpt-head.bin", result.stderr)
        self.assertNotIn("Traceback", result.stderr)

    def test_gpt_overlay_and_environment_override(self):
        overlay = self.root / "overlay.json"
        overlay.write_text(json.dumps({"gpt_dir": str(self.root / "from-overlay")}))
        env = {"PIANO_USERLAND_RECORDS_LOCAL": str(overlay)}
        with patch.dict(os.environ, env, clear=False):
            os.environ.pop("PIANO_GPT_DIR", None)
            self.assertEqual(installer_paths.configured_gpt_dir(self.root), self.root / "from-overlay")
            os.environ["PIANO_GPT_DIR"] = str(self.root / "from-env")
            self.assertEqual(installer_paths.configured_gpt_dir(self.root), self.root / "from-env")


if __name__ == "__main__":
    unittest.main()
