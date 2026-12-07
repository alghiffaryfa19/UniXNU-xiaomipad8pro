"""Host regression tests for maintainer-only installer path resolution."""

import contextlib
import importlib.util
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
from types import SimpleNamespace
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


class UserlandRecordOverlayTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="installer-records-")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.sha = "a" * 64
        self.predecessor_sha = "b" * 64
        self.release = {
            "deployment": "<local path>",
            "deployment_sha256": "c" * 64,
            "esp_sha256": [self.sha],
            "rollback_userland": {
                self.predecessor_sha: {
                    "remove": [],
                    "restore": [{
                        "dest": "/usr/local/libexec/piano-test",
                        "mode": "0755", "owner": "root:wheel", "sha": "d" * 64,
                        "source": "<local path>",
                    }],
                },
            },
        }
        self.records = self.root / "records.json"
        self.records.write_text(json.dumps({"links": {}, "releases": [self.release]}))
        self.overlay = self.root / "overlay.json"

    def write_overlay(self, release):
        self.overlay.write_text(json.dumps({"releases": [release]}))

    def test_overlay_merges_only_private_path_values(self):
        private_deployment = self.root / "private deployment.tsv"
        private_source = self.root / "private source"
        local_release = {
            "esp_sha256": [self.sha],
            "deployment": str(private_deployment),
            # A local overlay cannot replace public hashes or other release metadata.
            "deployment_sha256": "e" * 64,
            "rollback_userland": {
                self.predecessor_sha: {"restore": [{"source": str(private_source)}]},
            },
        }
        self.write_overlay(local_release)
        with patch.dict(os.environ, {"PIANO_USERLAND_RECORDS_LOCAL": str(self.overlay)}, clear=False):
            merged = installer_paths.load_records(self.records)
        release = merged["releases"][0]
        self.assertEqual(release["deployment"], str(private_deployment))
        self.assertEqual(release["deployment_sha256"], "c" * 64)
        restore = release["rollback_userland"][self.predecessor_sha]["restore"][0]
        self.assertEqual(restore["source"], str(private_source))
        self.assertEqual(restore["sha"], "d" * 64)
        self.assertEqual(self.release["deployment"], "<local path>", "the input object was mutated")

    def test_packaged_release_uses_the_main_repo_overlay(self):
        repo = self.root / "main repo"
        local = repo / "private/installer/userland-records.local.json"
        local.parent.mkdir(parents=True)
        local.write_text(json.dumps({"releases": [{
            "esp_sha256": [self.sha], "deployment": str(self.root / "from main repo.tsv"),
        }]}))
        with patch.dict(os.environ, {"PAD_INSTALL_REPO": str(repo)}, clear=False):
            os.environ.pop("PIANO_USERLAND_RECORDS_LOCAL", None)
            merged = installer_paths.load_records(self.records)
        self.assertEqual(merged["releases"][0]["deployment"], str(self.root / "from main repo.tsv"))

    def test_unresolved_deployment_names_the_record_and_stops(self):
        import pad_install
        import pad_userland_gate

        self.write_overlay({"esp_sha256": [self.sha], "deployment": "<local path>"})
        with patch.dict(os.environ, {"PIANO_USERLAND_RECORDS_LOCAL": str(self.overlay)}, clear=False), \
                patch("pad_userland_gate.LEGACY_RECORDS", self.records):
            with self.assertRaises(ValueError) as caught:
                pad_userland_gate.published_release(self.sha)
        message = str(caught.exception)
        self.assertIn("Unresolved <local path>", message)
        self.assertIn(self.sha, message)
        self.assertIn("deployment", message)

        # Exercise the installer's real top-level error presentation.
        with patch("pad_install.parse_args"), patch("pad_install.Install", side_effect=ValueError(message)), \
                contextlib.redirect_stderr(io.StringIO()) as stderr:
            self.assertEqual(pad_install.main(), 1)
        self.assertIn("STOP: Unresolved <local path>", stderr.getvalue())

    def test_unresolved_rollback_source_names_the_release(self):
        import pad_userland_gate

        self.write_overlay({"esp_sha256": [self.sha], "deployment": str(self.root / "deployment.tsv")})
        predecessor = SimpleNamespace(sha=self.predecessor_sha, cdhashes=set())
        with patch.dict(os.environ, {"PIANO_USERLAND_RECORDS_LOCAL": str(self.overlay)}, clear=False), \
                patch("pad_userland_gate.LEGACY_RECORDS", self.records), \
                patch("pad_userland_gate.release_deployment", return_value={}):
            with self.assertRaises(ValueError) as caught:
                pad_userland_gate.rollback_changes(self.sha, predecessor, {})
        message = str(caught.exception)
        self.assertIn("Unresolved <local path>", message)
        self.assertIn(self.sha, message)
        self.assertIn("/usr/local/libexec/piano-test", message)
        self.assertIn("source", message)

    def test_scratch_root_token_still_expands_after_merge(self):
        import pad_userland_gate

        release = {"esp_sha256": [self.sha], "deployment": "${PIANO_SCRATCH_ROOT}/release/deployment.tsv"}
        records = dict(self.release, deployment=release["deployment"])
        self.records.write_text(json.dumps({"links": {}, "releases": [records]}))
        self.write_overlay(release)
        with patch.dict(os.environ, {
            "PIANO_USERLAND_RECORDS_LOCAL": str(self.overlay),
            "PIANO_SCRATCH_ROOT": str(self.root / "scratch"),
        }, clear=False), patch("pad_userland_gate.LEGACY_RECORDS", self.records):
            merged, _ = pad_userland_gate.published_release(self.sha)
        self.assertEqual(merged["deployment"], str(self.root / "scratch/release/deployment.tsv"))


if __name__ == "__main__":
    unittest.main()
