#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Grade the video-v6 4K Main10 captures offline."""

import argparse
import json
import re
from pathlib import Path


BOOT = "RAM16G HEVC mixed boot self-test PASS: reserved 684 MiB region0 274 MiB XNU 410 MiB"
NATIVE_DSTA = r"V9: dsta native session (\d+) bounded-format 3840x2160 codec 68766331 profile 2 level 150 depth 10"
FRAME = re.compile(
    r"video-v6: frame phase=(hevc-(?:first|reopen)) epoch=(\d+) token=(\d+) "
    r"callback=1 status=0 flags=\d+ pts=(-?\d+)/(\d+) duration=\d+/[1-9]\d* "
    r"image=1 sha256=([a-f0-9]{64}) latency-us=\d+"
)
SUBMIT = re.compile(
    r"video-v6: submit phase=(hevc-(?:first|reopen)) epoch=(\d+) index=(\d+) token=(\d+) flags=\d+ "
    r"pts=(-?\d+)/(\d+) dts=-?\d+/\d+ bytes=[1-9]\d* sha256=[a-f0-9]{64} status=0 info=\d+"
)
PHASES = ("hevc-first", "hevc-reopen")
TIMING = re.compile(r"V6: (?:(?P<copy>copy timing)|(?P<ack>Demt ACK)|Demt session (?P<session>\d+)) "
                    r"token (?P<token>\d+) (?P<data>[^\r\n]*)")


def native_windows(console, sid, records):
    starts = [m.start() for m in re.finditer(NATIVE_DSTA, console) if int(m[1]) == int(sid, 16)]
    closes = records["close"]
    if len(starts) != len(closes):
        return []
    windows = []
    for start, close in zip(starts, closes):
        if start >= close.start() or (windows and start < windows[-1][1]):
            return []
        windows.append((start, close.end()))
    if any(not any(lo <= m.start() < hi for lo, hi in windows)
           for matches in records.values() for m in matches):
        return []
    return windows


def native_records(console, sid):
    return {stage: list(re.finditer(pattern, console)) for stage, pattern in {
        "accept": rf"V6: accepted session {int(sid, 16)} token (\d+) flags \d+ "
                  r"normalized-bytes (\d+) SHA256 ([a-f0-9]{64})",
        "submit": rf"V6 native submit session {sid} token (\d+) bytes (\d+) SHA256 ([a-f0-9]{{64}})",
        "ebd": rf"V6 EBD session {sid} index \d+ token (\d+) count (\d+)",
        "fbd": rf"V6 FBD session {sid} token (\d+) index \d+ picture \d+ count (\d+)",
        "close": rf"V6 native close session {sid} ([^\r\n]+)",
    }.items()}


def timing_records(console):
    for m in TIMING.finditer(console):
        stage = "copy" if m["copy"] else "ack" if m["ack"] else "demt"
        session = f"{int(m['session']):08x}" if m["session"] else None
        yield m.start(), stage, session, m["token"], m["data"]


def valid_timing_split(records, fbd, sid):
    stages = {"copy": {}, "demt": {}, "ack": {}}
    for pos, stage, session, token, data in records:
        if token not in fbd or token in stages[stage] or session not in (None, sid):
            return False
        if stage == "copy":
            copy = re.fullmatch(r"lookup-ms \d+ map-copy-unmap-ms \d+ close-ms \d+ "
                                r"surface-open ([1-9]\d*) surface-close \1 maps 0", data)
            if not copy:
                return False
        elif stage == "demt":
            if data != "status 0 image 1 completed-once 1":
                return False
        elif not re.fullmatch(r"wait-ms \d+", data):
            return False
        stages[stage][token] = pos
    return (bool(fbd) and all(fbd.keys() == stage.keys() for stage in stages.values()) and
            all(pos < stages["copy"][t] < stages["demt"][t] < stages["ack"][t] for t, pos in fbd.items()))


def pts90k(value, scale):
    if int(scale):
        pts, remainder = divmod(int(value) * 90000, int(scale))
        if not remainder:
            return pts
    return None


def evaluate(mode, console, tool, manifest, timing_split=False):
    errors = []

    def require(ok, label):
        if not ok:
            errors.append(label)

    tool_lines = tool.splitlines()
    start = list(re.finditer(rf"^video-v6: hevc-begin pid=([1-9]\d*) mode={mode}$", tool, re.M))
    require(len(start) == 1 and console.strip(), "fresh tool and kernel captures")
    passed = list(re.finditer(rf"^video-v6: PASS hevc-{mode} failures=0$", tool, re.M))
    exits = list(re.finditer(r"^HEVC_TOOL_EXIT=.*$", tool, re.M))
    window_ok = len(start) == len(passed) == len(exits) == 1 and start[0].start() < passed[0].start() < exits[0].start()
    require(window_ok and exits[0][0] == "HEVC_TOOL_EXIT=0" and "video-v6: FAIL " not in tool, "tool exit and checks")
    tool_window = tool[start[0].end():passed[0].start()].splitlines() if window_ok else []
    fixture = f"video-v6: hevc-fixture bytes={manifest['file_bytes']} sha256={manifest['file_sha256']}"
    require(tool_lines.count(fixture) == tool_window.count(fixture) == 1, "tool checked the pinned MP4")
    native_ids = list(dict.fromkeys(f"{int(sid):08x}" for sid in re.findall(NATIVE_DSTA, console)))

    if mode == "control":
        pid = start[0][1] if len(start) == 1 else r"(?!)"
        decline = re.search(rf"V9d: HEVC decline pid {pid} request \d+ size 3840x2160 native-reserve 0 before-PAS-HFI 1", console)
        capped = ("V9d: dcap codec 68766331 version6 metadata-only native-owner-unchanged 1 "
                  "HEVC-admission-level120 geometry1920x1080" in console)
        require(re.search(r"^video-v6: PASS hevc-wide-declined status=-(?:12906|12910)$", tool, re.M) and
                (decline or capped), "wide stream declined at HEVC admission")
        require(not native_ids and BOOT not in console and "video-v6: frame " not in tool, "control had no 4K output")
        require(not timing_split, "timing split requires the mixed decode")
        return errors

    require(BOOT in console, "684 MiB mixed reservation with both backing owners")
    require(re.search(r"RAM16G HEVC mixed boundary: type 10 index 1 IOVA 8c8bc000 bytes 83558912 seam 91600000",
                      console), "4K layout crosses the region0/XNU seam")
    require(re.search(r"V9 HEVC PSC active 3840x2160 coded 3840x(?:2160|2176) crop [a-f0-9/]+ depth 10 ", console),
            "firmware reported active 4K Main10")
    require(not re.search(r"smmu: FAULT on the video bank|V9c cycle quarantined session", console), "no SMMU fault or quarantine")
    gold = {f["pts_90k"]: f["sha256"] for f in manifest["frames"]}
    require(sorted(gold) == list(range(0, 36000, 3000)) and len(manifest["frames"]) == 12, "complete 12-frame reference")
    digest_lines = [line for line in tool_lines if line.startswith("video-v6: hevc-au ")]
    aus = re.findall(r"^video-v6: hevc-au index=(\d+) normalized-bytes=([1-9]\d*) sha256=([a-f0-9]{64})$",
                     "\n".join(tool_window), re.M)
    require(len(digest_lines) == len(aus) == 12 and [int(i) for i, _, _ in aus] == list(range(12)),
            "complete tool AU hashes")
    expected_aus = {(size, digest) for _, size, digest in aus}
    matching = {}
    for sid in native_ids:
        records = native_records(console, sid)
        submitted = {m.groups() for m in records["submit"]}
        if len(submitted) == 12 and {(size, digest) for _, size, digest in submitted} == expected_aus:
            matching[sid] = records
    sessions = list(matching)
    require(len(sessions) == 2, "both sessions submitted the fixture AUs to Iris")
    timing = list(timing_records(console)) if timing_split else []
    timing_windows, timing_tokens = [], set()

    for run, phase in enumerate(PHASES):
        begin = f"video-v6: phase-begin name={phase}"
        end = f"video-v6: phase-pass name={phase}"
        scope = []
        if tool_window.count(begin) == tool_window.count(end) == 1:
            scope = tool_window[tool_window.index(begin) + 1:tool_window.index(end)]
        epoch = int(start[0][1]) * 2 + run if start else 0
        expected_tokens = {(epoch << 32) | i for i in range(1, 13)}
        submitted = {}
        submit_lines = [line for line in tool_lines if line.startswith(f"video-v6: submit phase={phase} ")]
        for line in submit_lines:
            match = SUBMIT.fullmatch(line)
            if match and line in scope:
                _, submit_epoch, index, token, value, scale = match.groups()
                if int(submit_epoch) == epoch and int(token) == ((epoch << 32) | (int(index) + 1)):
                    submitted[int(token)] = pts90k(value, scale)
        require(len(submit_lines) == 12 and submitted.keys() == expected_tokens and None not in submitted.values(),
                f"{phase} every submitted callback identity captured")

        tokens, timestamps = set(), set()
        lines = [line for line in tool_lines if line.startswith(f"video-v6: frame phase={phase} ")]
        require(len(lines) == 12, f"{phase} every callback captured")
        for line in lines:
            match = FRAME.fullmatch(line)
            if not match or line not in scope:
                require(False, f"{phase} invalid or unsuccessful callback")
                continue
            _, frame_epoch, token, value, scale, digest = match.groups()
            token, pts = int(token), pts90k(value, scale)
            require(int(frame_epoch) == epoch and token in submitted and submitted[token] == pts,
                    f"{phase} callback token matches submitted PTS")
            require(pts in gold and gold[pts] == digest, f"{phase} P010 hash at PTS {pts}")
            require(pts not in timestamps and token not in tokens, f"{phase} duplicate PTS or token")
            tokens.add(token)
            timestamps.add(pts)
        require(timestamps == gold.keys(), f"{phase} every reference PTS observed")

        if len(sessions) != 2:
            continue
        sid = sessions[run]
        # VT's wire tokens and the tool's callback cookies have separate lifetimes.
        records = matching[sid]
        windows = native_windows(console, sid, records)
        require(windows, f"{phase} native records fenced by dsta and CLOSE")
        resident = "[01]" if phase == "hevc-first" else "1"
        require(re.search(rf"V9h boot reservation leased session {sid} backing 717225984 layout 717225984 resident {resident}\b",
                          console), f"{phase} leased the mixed arena")
        require(re.search(rf"V6 persistent OPEN ready session {sid} PSC 1 N (?:[1-9]|10) "
                          r"decode-order 1 aperture 716914688 entries 31", console), f"{phase} 4K PSC accepted")
        for lo, hi in windows:
            scoped = {stage: [m for m in matches if lo <= m.start() < hi] for stage, matches in records.items()}
            submitted = {m.groups() for m in scoped["submit"]}
            wire_tokens = {token for token, _, _ in submitted}
            require(len(wire_tokens) == len(scoped["accept"]) == len(scoped["submit"]) == 12 and
                    {m.groups() for m in scoped["accept"]} == submitted and
                    {(size, digest) for _, size, digest in submitted} == expected_aus,
                    f"{phase} same VT AUs reached Iris")
            for stage in ("ebd", "fbd"):
                returns = scoped[stage]
                require(len(returns) == 12 and {m[1] for m in returns} == wire_tokens and
                        [int(m[2]) for m in returns] == list(range(1, 13)), f"{phase} all native {stage.upper()} tokens")
            # CLOSE fences the session. The healthy core keeps the boot arena.
            require(re.fullmatch(
                r"result 0 ETB 12 EBD 12 PSC 1 decoded 12 drain-ack [01] LAST [01] STOP 1/1 CLOSE 1 "
                r"teardown 0 dma-held 1 watchdog 0 fault-bits 00000000", scoped["close"][0][1]), f"{phase} safe STOP and CLOSE")
            if timing_split:
                timing_windows.append((lo, hi, sid))
                timing_tokens.update(wire_tokens)
                require(valid_timing_split((r for r in timing if lo <= r[0] < hi),
                                           {m[1]: m.start() for m in scoped["fbd"]}, sid),
                        f"{phase} complete ordered copy, Demt and ACK timing per token")
    if timing_split:
        require(timing_windows and all(any(lo <= pos < hi and session in (None, sid)
                                           for lo, hi, sid in timing_windows)
                                       for pos, _, session, token, _ in timing
                                       if session in matching or token in timing_tokens),
                "timing records inside their native session windows")
    return errors


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("control", "mixed"))
    parser.add_argument("console", type=Path)
    parser.add_argument("tool", type=Path)
    parser.add_argument("reference", type=Path)
    parser.add_argument("--timing-split", action="store_true",
                        help="also require per-token copy, Demt and ACK evidence from the mixed capture")
    args = parser.parse_args()
    try:
        errors = evaluate(args.mode, args.console.read_text(errors="replace"), args.tool.read_text(errors="replace"),
                          json.loads(args.reference.read_text()), timing_split=args.timing_split)
    except (OSError, ValueError, KeyError, TypeError) as error:
        errors = [f"invalid capture or reference: {error}"]
    for error in errors:
        print(f"HEVC_MIXED_FAIL {error}")
    print("HEVC_MIXED_" + ("FAIL" if errors else "PASS"))
    return bool(errors)


if __name__ == "__main__":
    raise SystemExit(main())
