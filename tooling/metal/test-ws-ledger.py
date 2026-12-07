#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run the portable ASan/UBSan writer tests and validate their binary capture."""

from collections import Counter
import io
import json
import os
from pathlib import Path
import runpy
import struct
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
SCRIPT = HERE / "analyze-ws-ledger.py"
LEDGER = runpy.run_path(str(SCRIPT))
HEADER = LEDGER["HEADER"]
PREFIX = LEDGER["PREFIX"]
SLOT_BYTES = LEDGER["SLOT_BYTES"]
UNKNOWN = LEDGER["UNKNOWN"]


def read(data):
    return LEDGER["read_ledger"](io.BytesIO(data))


def header_with(data, **updates):
    fmt, names = HEADER
    header = dict(zip(names, fmt.unpack_from(data)))
    header.update(updates)
    return fmt.pack(*(header[name] for name in names)) + data[fmt.size:]


def record_with(data, row, **updates):
    slot_offset = SLOT_BYTES * (row.sequence + 1)
    payload_offset = slot_offset + PREFIX.size
    _, fmt, names = next(item for item in LEDGER["RECORDS"].values() if item[0] == row.kind)
    fields = row.data | updates
    return (data[:payload_offset] + fmt.pack(*(fields[name] for name in names))
            + data[payload_offset + fmt.size:])


class LedgerTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        scratch = tempfile.TemporaryDirectory(prefix="ws-ledger-")
        cls.addClassCleanup(scratch.cleanup)
        directory = Path(scratch.name)
        binary = directory / "ledger-host"
        cls.fixture = directory / "phase.bin"
        subprocess.run([
            os.environ.get("CXX", "c++"), "-std=c++20", "-O1", "-g", "-pthread",
            "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
            "-fno-sanitize-recover=all", HERE / "ws-ledger/ledger_host.cpp", "-o", binary,
        ], check=True, timeout=60)
        subprocess.run([binary, cls.fixture], check=True, timeout=30)
        cls.data = cls.fixture.read_bytes()

    def report(self, data=None):
        return LEDGER["analyze"](*read(self.data if data is None else data))

    def row(self, kind, **keys):
        return next(row for row in read(self.data)[1] if row.kind == kind
                    and all(row[field] == value for field, value in keys.items()))

    def run_cli(self, *args):
        return subprocess.check_output([sys.executable, SCRIPT, self.fixture, *args], text=True, timeout=15)

    def test_writer_analyzer_cli(self):
        result = self.run_cli("--format", "json")
        self.assertEqual(result, self.run_cli("--format", "json"))
        report = json.loads(result)
        windowed, fullscreen = report["windows"]
        self.assertEqual([window["jobs"]["ws_per_external"] for window in report["windows"]], [2, 1])
        self.assertEqual([window["frames"][0]["jobs"]["ws_per_external"] for window in report["windows"]], [2, 1])
        self.assertEqual(windowed["job_evidence"], ["native_ib_chunking"])
        self.assertEqual(fullscreen["job_evidence"], [])
        self.assertFalse(windowed["conservation_unknown"])
        self.assertFalse(fullscreen["conservation_unknown"])
        self.assertFalse(report["capture"]["slice_fence_supported"])
        self.assertEqual(report["capture"]["dropped"], 0)
        primary, second, external = windowed["frames"][0]["conservation"]["job_links"]
        self.assertEqual([primary["ib_range"], second["ib_range"]], [[0, 128], [128, 130]])
        self.assertEqual([primary["pass_uses"], second["pass_uses"]], [[1, 2], [3, 4]])
        self.assertEqual([primary["vulkan_passes"], second["vulkan_passes"]], [[1, 2], [2, 3]])
        self.assertEqual([primary["metal_passes"], second["metal_passes"]], [[1], [1]])
        self.assertEqual([primary["fence_wrap"], second["fence_wrap"]], [0, 1])
        self.assertEqual([primary["retire_result"], second["retire_result"]], ["unknown", "completed"])
        self.assertGreater(second["completed_ns"], second["submitted_ns"])
        self.assertEqual(external["role"], "external")
        self.assertEqual(windowed["frames"][0]["conservation"]["observed_empty_submits"], 1)
        self.assertEqual(windowed["frames"][0]["conservation"]["observed_retries"], 1)
        self.assertEqual(windowed["frames"][0]["attachments"]["observed_ubwc_planes"], 1)
        self.assertEqual(windowed["frames"][0]["map_copy"]["observed"], {"shadow_copy": {"count": 1, "bytes": 4096}})
        self.assertEqual(fullscreen["frames"][0]["map_copy"]["observed"], {})
        markdown = self.run_cli("--format", "markdown")
        self.assertIn("| 1 | 1 | 2 | 1 | 2 | native_ib_chunking |", markdown)
        self.assertIn("| 2 | 1 | 1 | 1 | 1 |", markdown)
        self.assertIn("patch 0007 25.0%", markdown)
        self.assertEqual(self.run_cli(), markdown + "\n```json\n" + result + "```\n")

    def test_shared_and_exclusive_physical_counts(self):
        window = self.report()["windows"][0]
        flush = window["flush"]
        self.assertEqual(flush["totals"]["wfi"]["effective"], 4)
        self.assertEqual(Counter(row["attribution"] for row in flush["observed"] if row["operation"] == "wfi"),
                         {"exclusive": 3, "shared": 1})
        clean = next(row for row in flush["observed"] if row["branch"] == "ccu_prerequisite")
        self.assertEqual(clean["causes"], ("feedback_begin", "explicit_local"))
        self.assertEqual(clean["effective"], 1)
        self.assertEqual(flush["totals"]["ccu_color_clean"]["effective"], 2)
        self.assertEqual(flush["totals"]["uche_invalidate"]["effective"], 2)
        self.assertEqual(flush["totals"]["blit_clean"]["effective"], 2)
        self.assertEqual(window["patch_0007"]["suppressed_draws"], 1)
        self.assertEqual(window["barriers"]["wait_for_br_requests"], 1)
        self.assertEqual(flush["totals"]["wait_for_br"]["encoded"], 1)
        self.assertEqual(flush["totals"]["wait_for_br"]["effective"], 0)
        self.assertEqual(flush["totals"]["wait_reg_mem"]["encoded"], 2)
        self.assertEqual(flush["totals"]["wait_reg_mem"]["effective"], 0)
        for reason in ("inline_split", "pass_feedback", "patch_0007", "shared"):
            self.assertEqual(flush["shares"]["wfi"]["effective_share"][reason], 0.25)

    def test_external_operations_excluded_from_ws_share(self):
        row = self.row("emission", submit=4, operation=LEDGER["WFI"])
        header, rows = read(record_with(self.data, row, submit=5, pass_use=106))
        report = LEDGER["analyze"](header, rows)
        self.assertEqual(report["windows"][1]["flush"]["totals"]["wfi"]["effective"], 0)
        self.assertEqual(report["windows"][1]["jobs"]["ws_per_external"], 1)

    def test_unknown_execution_and_broad_signatures(self):
        row = self.row("emission", submit=1, operation=LEDGER["WFI"], branch=0)
        flush = self.report(record_with(self.data, row, effective=UNKNOWN))["windows"][0]["flush"]
        self.assertTrue(flush["unknown_execution"])
        self.assertIsNone(flush["totals"]["wfi"]["effective"])
        self.assertEqual(flush["totals"]["wfi"]["known_effective"], 3)
        self.assertIsNone(flush["shares"]["wfi"]["effective_share"])
        broad = 1 << LEDGER["CAUSES"].index("broad_unclassified")
        flush = self.report(record_with(self.data, row, mask=broad))["windows"][0]["flush"]
        self.assertEqual(flush["totals"]["wfi"]["effective"], 4)
        self.assertIsNone(flush["shares"]["wfi"]["effective_share"])
        self.assertIn("unknown_cause", flush["shares"]["wfi"]["reasons"])

    def test_drop_cap_and_saturation_withhold_ratios(self):
        header = read(self.data)[0]
        for updates in ({"dropped": 1, "attempted": header["records"] + 1},
                        {"omitted": 3, "flags": 3, "attempted": header["records"] + 3},
                        {"saturated": 1}):
            with self.subTest(updates=updates):
                report = self.report(header_with(self.data, **updates))
                self.assertTrue(report["capture"]["coverage_unknown"])
                for window in report["windows"]:
                    self.assertGreater(window["jobs"]["observed"]["window_server"], 0)
                    self.assertIsNone(window["jobs"]["ws_per_external"])
                    self.assertIsNone(window["frames"][0]["jobs"]["ws_per_external"])
                    self.assertIsNone(window["flush"]["shares"]["wfi"]["effective_share"])

    def test_window_conservation_and_missing_bridge(self):
        window = self.row("window", scene=1)
        report = self.report(record_with(self.data, window, expected_frames=2))
        self.assertEqual(report["windows"][0]["jobs"]["reasons"], ["expected_frames_mismatch"])
        self.assertIsNone(report["windows"][0]["jobs"]["ws_per_external"])
        self.assertEqual(report["windows"][1]["jobs"]["ws_per_external"], 1)
        bits = read(self.data)[0]["feature_bits"] & ~(1 << LEDGER["FEATURES"].index("bridge"))
        missing = self.report(header_with(self.data, feature_bits=bits))["windows"][0]
        self.assertEqual(missing["jobs"]["ws_per_external"], 2)
        self.assertTrue(missing["conservation_unknown"])
        self.assertEqual(missing["job_evidence"], ["native_ib_chunking"])
        self.assertIsNone(missing["flush"]["shares"]["wfi"]["effective_share"])

    def test_fence_reuse_and_ib_owner_validation(self):
        row = self.row("native_chunk", result=1)
        first = self.report(record_with(self.data, row, fence=2))["windows"][0]
        self.assertIn("empty_fence_mismatch", first["jobs"]["reasons"])
        self.assertIsNone(first["jobs"]["ws_per_external"])
        row = self.row("ib_range", submit=1, begin=129)
        result = self.report(record_with(self.data, row, begin=128))["windows"][0]["frames"][0]
        self.assertEqual(result["jobs"]["ws_per_external"], 2)
        self.assertIn("ib_owners_not_conserved", result["conservation"]["reasons"])
        self.assertEqual(result["conservation"]["job_evidence"], ["native_ib_chunking"])

    def test_distinct_commit_and_runtime_submit_evidence(self):
        evidence = LEDGER["job_evidence"]
        commits = {1: {"callsite": 1}, 2: {"callsite": 3}}
        first = {"role": "window_server", "metal_cbs": [1], "submit": 1, "chunks": 1, "boundary": "ordinary"}
        second = first | {"metal_cbs": [2], "submit": 2}
        self.assertEqual(evidence([first, second], commits, set(), set()), ["distinct_ca_commits"])
        self.assertEqual(evidence([first, second | {"metal_cbs": [1]}], commits, set(), set()), [])
        self.assertEqual(evidence([first, second | {"metal_cbs": [1], "boundary": "host_step"}], commits, set(), set()),
                         ["runtime_submit_boundary"])
        self.assertEqual(evidence([first, second], commits, set(), {"missing_bridge"}), [])

    def test_wire_corruption_rejected(self):
        bad_sequence = bytearray(self.data)
        struct.pack_into("<Q", bad_sequence, SLOT_BYTES * 2, 0)
        data = self.data
        for malformed, error in (
            (data[:127], "truncated ledger header"), (data[:-1], "truncated ledger record"),
            (data + b"\0", "trailing data"), (header_with(data, version=2), "unsupported ledger version"),
            (header_with(data, dropped=1), "record/drop accounting"),
            (header_with(data, flags=3), "cap accounting"), (header_with(data, flags=0), "unfinalized"),
            (bad_sequence, "stale or missing sequence"),
            (record_with(data, self.row("native_chunk", result=0, submit=1, index=0), end=127), "invalid native chunk"),
            (record_with(data, self.row("emission", submit=1, branch=4), mask=2), "separate contributor bucket"),
        ):
            with self.subTest(error=error), self.assertRaisesRegex(LEDGER["LedgerError"], error):
                read(malformed)


if __name__ == "__main__":
    unittest.main()
