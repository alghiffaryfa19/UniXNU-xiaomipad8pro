#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the offline mixed-arena grader with synthetic captures."""

import hashlib
import json
import runpy
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[3]
FIXTURE = Path(__file__).resolve().parent / "fixtures" / "hevc-mixed"
REFERENCE = json.loads((FIXTURE / "reference.json").read_text())
VERDICT = runpy.run_path(str(ROOT / "tooling/native/video-hevc-mixed-verdict.py"))
evaluate = VERDICT["evaluate"]


def fixture_line():
    return f"video-v6: hevc-fixture bytes={REFERENCE['file_bytes']} sha256={REFERENCE['file_sha256']}"


def mixed_capture(reuse_wire_tokens=False):
    console = [VERDICT["BOOT"],
               "RAM16G HEVC mixed boundary: type 10 index 1 IOVA 8c8bc000 bytes 83558912 seam 91600000",
               "V9 HEVC PSC active 3840x2160 coded 3840x2176 crop 00000000/00000010 depth 10 byte-stride 7680"]
    tool = ["video-v6: hevc-begin pid=91 mode=mixed", fixture_line()]
    aus = [(i + 100, hashlib.sha256(bytes([i])).hexdigest()) for i in range(12)]
    tool += [f"video-v6: hevc-au index={i} normalized-bytes={size} sha256={digest}"
             for i, (size, digest) in enumerate(aus)]
    for run, phase in enumerate(("hevc-first", "hevc-reopen")):
        session = 0x56350020 + run
        sid = f"{session:08x}"
        epoch = 91 * 2 + run
        tool.append(f"video-v6: phase-begin name={phase}")
        console += [
            f"PianoVideoVT V9: dsta native session {session} bounded-format 3840x2160 codec 68766331 profile 2 level 150 depth 10",
            f"V9h boot reservation leased session {sid} backing 717225984 layout 717225984 resident {run}",
            f"V6 persistent OPEN ready session {sid} PSC 1 N 8 decode-order 1 aperture 716914688 entries 31",
        ]
        for i, (size, digest) in enumerate(aus, 1):
            wire_token = i if reuse_wire_tokens else run * 20 + i
            console += [
                f"V6: accepted session {session} token {wire_token} flags 1 normalized-bytes {size} SHA256 {digest} pending 1",
                f"V6 native submit session {sid} token {wire_token} bytes {size} SHA256 {digest} persistent 1",
                f"V6 EBD session {sid} index 0 token {wire_token} count {i}",
                f"V6 FBD session {sid} token {wire_token} index 0 picture 2 count {i}",
                f"V6: copy timing token {wire_token} lookup-ms 1 map-copy-unmap-ms 2 close-ms 0 "
                f"surface-open {i} surface-close {i} maps 0",
                f"V6: Demt session {session} token {wire_token} status 0 image 1 completed-once 1",
                f"V6: Demt ACK token {wire_token} wait-ms 1",
            ]
            tool.append(f"video-v6: submit phase={phase} epoch={epoch} index={i-1} token={(epoch << 32) | i} "
                        f"flags=1 pts={(i-1)*3000}/90000 dts={i-1}/30 bytes={size} sha256={digest} status=0 info=0")
        console.append(f"V6 native close session {sid} result 0 ETB 12 EBD 12 PSC 1 decoded 12 "
                       "drain-ack 0 LAST 0 STOP 1/1 CLOSE 1 teardown 0 dma-held 1 watchdog 0 fault-bits 00000000")
        # Callback arrival order and rational time scale can differ from the reference.
        for i, frame in reversed(list(enumerate(REFERENCE["frames"]))):
            tool.append(f"video-v6: frame phase={phase} epoch={epoch} token={(epoch << 32) | (i+1)} callback=1 "
                        f"status=0 flags=0 pts={i}/30 duration=1/30 image=1 sha256={frame['sha256']} latency-us=1000")
        tool.append(f"video-v6: phase-pass name={phase}")
    tool += ["video-v6: PASS hevc-mixed failures=0", "HEVC_TOOL_EXIT=0"]
    return "\n".join(console), "\n".join(tool)


class VerdictTests(unittest.TestCase):
    def setUp(self):
        self.console, self.tool = mixed_capture()

    def mixed(self, console=None, tool=None, timing_split=False):
        return evaluate("mixed", self.console if console is None else console,
                        self.tool if tool is None else tool, REFERENCE, timing_split=timing_split)

    def test_both_sessions_with_reordered_callbacks_and_console_replay(self):
        self.assertEqual(self.mixed(console=self.console + "\n" + self.console), [])

    def test_changed_pixels(self):
        digest = REFERENCE["frames"][0]["sha256"]
        errors = self.mixed(tool=self.tool.replace(digest, "f" * 64, 1))
        self.assertIn("hevc-first P010 hash at PTS 0", errors)

    def test_missing_duplicate_unsuccessful_and_invalid_time_callbacks(self):
        line = next(line for line in self.tool.splitlines() if line.startswith("video-v6: frame phase=hevc-reopen "))
        for replacement in ("", line + "\n" + line, line.replace("callback=1", "callback=2"),
                            line.replace("status=0", "status=-1"), line.replace("pts=11/30", "pts=11/0")):
            with self.subTest(replacement=replacement):
                self.assertTrue(self.mixed(tool=self.tool.replace(line, replacement)))

    def test_empty_and_zero_count_known_positive(self):
        self.assertTrue(self.mixed(console=""))
        self.assertTrue(self.mixed(tool=""))
        self.assertTrue(self.mixed(tool="\n".join(line for line in self.tool.splitlines()
                                                  if not line.startswith("video-v6: frame "))))
        self.assertTrue(self.mixed(tool=self.tool.replace("normalized-bytes=100", "normalized-bytes=0", 1)))
        self.assertTrue(self.mixed(console=self.console.replace("ETB 12 EBD 12", "ETB 0 EBD 0", 1)))

    def test_duplicate_late_and_mismatched_known_positive(self):
        for marker in ("V6: accepted ", "V6 native submit ", "V6 EBD ", "V6 FBD "):
            line = next(line for line in self.console.splitlines() if line.startswith(marker))
            rest = self.console.replace(line + "\n", "", 1)
            with self.subTest(marker=marker):
                self.assertTrue(self.mixed(console=self.console.replace(line, f"{line}\n{line}", 1)))
                self.assertTrue(self.mixed(console=f"{rest}\n{line}"))
                self.assertTrue(self.mixed(console=self.console.replace(line, line.replace("token 1 ", "token 999 "), 1)))
        line = next(line for line in self.tool.splitlines() if line.startswith("video-v6: frame phase=hevc-first "))
        self.assertTrue(self.mixed(tool=self.tool.replace(line + "\n", "", 1) + "\n" + line))
        # Unique cookies and PTS are insufficient if the recorded pairs were swapped.
        lines = [line for line in self.tool.splitlines() if line.startswith("video-v6: frame phase=hevc-first ")]
        a, b = lines[0].split("token=")[1].split()[0], lines[1].split("token=")[1].split()[0]
        swapped = self.tool.replace(lines[0], lines[0].replace(f"token={a}", f"token={b}"), 1)
        swapped = swapped.replace(lines[1], lines[1].replace(f"token={b}", f"token={a}"), 1)
        self.assertIn("hevc-first callback token matches submitted PTS", self.mixed(tool=swapped))

    def test_known_positive_timing_split(self):
        self.assertEqual(self.mixed(timing_split=True), [])
        same_tokens, tool = mixed_capture(reuse_wire_tokens=True)
        self.assertEqual(self.mixed(console=same_tokens, tool=tool, timing_split=True), [])
        self.assertEqual(self.mixed(console=self.console + "\n" + self.console, timing_split=True), [])
        untimed = "\n".join(line for line in self.console.splitlines()
                            if not line.startswith(("V6: copy timing ", "V6: Demt ")))
        self.assertEqual(self.mixed(console=untimed), [])
        self.assertTrue(self.mixed(console=untimed, timing_split=True))
        self.assertTrue(self.mixed(console="", timing_split=True))

    def test_timing_rejects_duplicate_late_and_mismatched_token_or_session(self):
        first_close = self.console.index("V6 native close session")
        for marker in ("V6: copy timing ", "V6: Demt session ", "V6: Demt ACK "):
            line = next(line for line in self.console.splitlines() if line.startswith(marker))
            rest = self.console.replace(line + "\n", "", 1)
            with self.subTest(marker=marker):
                self.assertTrue(self.mixed(console=rest, timing_split=True))
                self.assertTrue(self.mixed(console=self.console.replace(line, f"{line}\n{line}", 1), timing_split=True))
                self.assertTrue(self.mixed(console=f"{rest}\n{line}", timing_split=True))
                self.assertTrue(self.mixed(console=self.console.replace(line, line.replace("token 1 ", "token 999 "), 1),
                                           timing_split=True))
        zero = self.console.replace("surface-open 1 surface-close 1", "surface-open 0 surface-close 0", 1)
        self.assertTrue(self.mixed(console=zero, timing_split=True))
        wrong_session = self.console.replace(f"V6: Demt session {0x56350020}", f"V6: Demt session {0x56350021}", 1)
        self.assertTrue(self.mixed(console=wrong_session, timing_split=True))
        ack = next(line for line in self.console.splitlines() if line.startswith("V6: Demt ACK "))
        self.assertTrue(self.mixed(console=ack + "\n" + self.console, timing_split=True))
        copy = next(line for line in self.console.splitlines() if line.startswith("V6: copy timing "))
        early_ack = self.console.replace(ack + "\n", "", 1).replace(copy, ack + "\n" + copy, 1)
        self.assertTrue(self.mixed(console=early_ack, timing_split=True))
        # In-window arrival after the associated session's last ACK is still
        # a duplicate, even when a subsequent run reuses the same timing data.
        self.assertTrue(self.mixed(console=self.console[:first_close] + ack + "\n" + self.console[first_close:],
                                   timing_split=True))

    def test_stale_pin_or_failed_tool_exit(self):
        self.assertTrue(self.mixed(tool=self.tool.replace(fixture_line(), "")))
        self.assertTrue(self.mixed(tool=self.tool.replace("HEVC_TOOL_EXIT=0", "HEVC_TOOL_EXIT=1")))

    def test_pixels_alone_do_not_prove_native_mixed_decode(self):
        for marker, replacement in (("seam 91600000", "seam 92000000"), ("resident 1", "resident 0"),
                                    ("V6 native submit session", "unmatched submit"),
                                    ("V6 FBD session", "unmatched FBD"),
                                    ("STOP 1/1", "STOP 1/0"), ("fault-bits 00000000", "fault-bits 00000001")):
            with self.subTest(marker=marker):
                self.assertTrue(self.mixed(console=self.console.replace(marker, replacement, 1)))

    def test_control_requires_kernel_admission_evidence(self):
        tool = "\n".join(["video-v6: hevc-begin pid=91 mode=control", fixture_line(),
                          "video-v6: PASS hevc-wide-declined status=-12910",
                          "video-v6: PASS hevc-control failures=0", "HEVC_TOOL_EXIT=0"])
        decline = "V9d: HEVC decline pid 91 request 1 size 3840x2160 native-reserve 0 before-PAS-HFI 1"
        dcap = ("V9d: dcap codec 68766331 version6 metadata-only native-owner-unchanged 1 "
                "HEVC-admission-level120 geometry1920x1080 runtime-unqualified 1")
        self.assertEqual(evaluate("control", decline, tool, REFERENCE), [])
        self.assertEqual(evaluate("control", dcap, tool, REFERENCE), [])
        self.assertTrue(evaluate("control", decline.replace("pid 91", "pid 92"), tool, REFERENCE))
        self.assertTrue(evaluate("control", decline + "\n" + self.console, tool, REFERENCE))


if __name__ == "__main__":
    unittest.main()
