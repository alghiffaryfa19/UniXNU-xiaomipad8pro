#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Validate and summarize a finalized WindowServer composition ledger phase."""

import argparse
from bisect import bisect_right
from collections import Counter, defaultdict
from dataclasses import dataclass
import json
from pathlib import Path
import struct
import sys


VERSION = 1
SLOT_BYTES = 128
MAX_RECORDS = (8 * 1024 * 1024) // SLOT_BYTES - 1
NATIVE_MAX_IBS = 128
UNKNOWN = (1 << 32) - 1
CROSSING, UNRESOLVED, TRUNCATED = 1, 2, 4
FEATURES = ("frames", "metal", "vulkan", "bridge", "submit", "native", "barriers",
            "emissions", "feedback", "backing", "slice_fence", "map_copy")
ROLES = ("unknown", "window_server", "external", "mixed")
CAUSES = (
    "unknown", "feedback_begin", "feedback_next", "feedback_dynamic", "explicit_local",
    "external_dependency", "implicit_dependency", "resource_hazard", "runtime_inline_split",
    "runtime_other_split", "copy_boundary", "cb_init", "mode_change", "epilogue", "patch_0007",
    "broad_unclassified", "debug", "native_prologue", "native_epilogue",
)
OPERATIONS = (
    "ccu_color_clean", "ccu_color_invalidate", "ccu_depth_clean", "ccu_depth_invalidate",
    "uche_clean", "uche_invalidate", "blit_clean", "descriptor_invalidate", "cche_invalidate",
    "wfi", "wait_for_mem_writes", "wait_for_me", "wait_for_br", "wait_reg_mem",
    "subpass_fence", "subpass_slice_fence", "label",
)
BRANCHES = ("coalesced", "ccu_prerequisite", "cche_wait", "br_patch", "patch_0007",
            "standalone", "native_prologue", "native_epilogue")
CONDITIONS = ("always", "sysmem", "gmem", "binning", "concurrent_binning", "unknown")
CALLSITES = ("unknown", "ca_flush", "ca_flush_sync", "ca_intermediate_flush", "other")
BOUNDARIES = ("unknown", "ordinary", "signal", "host_step", "other")
RETIRE_RESULTS = ("unknown", "completed", "reset", "failure")
MAP_COPY_KINDS = ("map", "unmap", "tlbi", "sync", "alias_refusal", "shadow_copy", "stand_in_copy")
PATCH_CAUSE = 1 << CAUSES.index("patch_0007")
PATCH_BRANCH = BRANCHES.index("patch_0007")
WFI = OPERATIONS.index("wfi")
PASS_FEEDBACK = {"feedback_begin", "feedback_next", "feedback_dynamic"}


class LedgerError(ValueError):
    """The file violates the versioned wire format."""


def layout(fields):
    """A schema line lists little-endian struct fields as name:type."""
    names, codes = zip(*(field.split(":") for field in fields.split()))
    return struct.Struct("<" + "".join(codes)), names


HEADER = layout("""
    signature:8s version:H header_size:H record_size:H flags:H build_uuid:16s
    epoch:Q process_generation:Q begin_ns:Q end_ns:Q feature_bits:Q
    records:Q attempted:Q dropped:Q omitted:Q saturated:Q role:I arm:I reserved:Q
""")
PREFIX = struct.Struct("<QHHIQQ")
SCHEMA = [
    ("window", "end:Q scene:I width:I height:I expected_frames:I expected_ws:I expected_ext:I "
               "app_completions:I flips:I vsyncs:I"),
    ("frame", "window:Q end:Q expected_ws:I expected_ext:I app_completions:I flips:I"),
    ("metal_cb", "id:Q runtime:Q created:Q committed:Q scheduled:Q completed:Q present_call:Q "
                 "role:I commit:I callsite:I pass_count:I draws:I outcome:I"),
    ("metal_pass", "id:Q cb:Q ordinal:I width:I height:I samples:I layers:I attachments:I draws:I"),
    ("metal_attachment", "pass:Q texture:Q resolve_texture:Q slot:I mip:I layer:I "
                         "resolve_mip:I resolve_layer:I load:H store:H final_store:H resolve:H storage:H aspects:H"),
    ("vk_cb", "id:Q metal_cb:Q runtime:Q role:I pass_count:I level:I"),
    ("vk_edge", "id:Q parent:Q child:Q ordinal:I role:I"),
    ("vk_pass", "id:Q cb:Q metal_pass:Q framebuffer:Q ordinal:I subpass:I instance:I x:i y:i "
                "width:I height:I layers:I view_mask:I attachments:I declared_mode:I mode:I mode_reason:I "
                "role:I draws:I fetches:I"),
    ("vk_attachment", "pass:Q attachment:Q view:Q image:Q resolve_view:Q slot:I format:I aspect:I mip:I "
                      "layer:I layers:I samples:I resolve_mode:I declared_load:H declared_store:H effective_load:H "
                      "effective_store:H clears:I stores:I resolves:I copies:I"),
    ("attachment_backing", "image:Q view:Q texture:Q parent:Q create_flags:I format_count:I plane:H storage:H "
                           "kind:H tiling:H ubwc:H bo_tier:H view_formats:H formats_stored:H " +
                           " ".join(f"format{i}:I" for i in range(8))),
    ("barrier", "cb:Q pass:Q src_stages:Q dst_stages:Q src_access:Q dst_access:Q effects:Q "
                "subpass:I mask:I dependency_flags:I count:I runtime_reason:I"),
    ("emission", "submit:Q pass_use:Q ib:I mask:I operation:H branch:H condition:I encoded:I effective:I"),
    ("patch_feedback", "pass:Q pass_use:Q submit:Q reason:I qualifying:I suppressed:I encoded:I effective:I"),
    ("submit", "id:Q queue:Q client_epoch:Q role:I ib_count:I info_count:I boundary:I"),
    ("submit_info", "id:Q submit:Q call:Q runtime_batch:Q index:I waits:I signals:I flags:I"),
    ("ib_range", "submit:Q cb:Q info:Q begin:I end:I role:I"),
    ("pass_use", "id:Q submit:Q pass:Q edge:Q ib:I execution:I multiplicity:I"),
    ("native_chunk", "submit:Q client_epoch:Q queue:Q submit_ns:Q index:I total:I "
                     "begin:I end:I fence:I wrap:I result:I attempt:I context_reset:I role:I"),
    ("map_copy", "image:Q src_image:Q bytes:Q kind:I count:I policy:I backing:I x:I y:I width:I height:I scope:I"),
    ("native_retire", "client_epoch:Q queue:Q fence:I wrap:I result:I"),
]
RECORDS = {i: (name, *layout(fields)) for i, (name, fields) in enumerate(SCHEMA, 1)}
IDENTITIES = {"metal_cb", "metal_pass", "vk_cb", "vk_edge", "vk_pass", "submit", "submit_info", "pass_use"}


@dataclass
class Row:
    kind: str
    scope: int
    time: int
    flags: int
    sequence: int
    data: dict

    def __getitem__(self, key):
        return self.data[key]


def check(condition, message):
    if not condition:
        raise LedgerError(message)


def mask_names(mask):
    return tuple(name for i, name in enumerate(CAUSES) if mask & (1 << i))


def validate_row(row):
    if row.kind in IDENTITIES:
        check(row["id"] > 0, f"{row.kind} has a zero ID")
    if row.kind in ("metal_cb", "submit", "native_chunk"):
        check(row["role"] < 3, f"{row.kind} has an invalid job role")
    if row.kind == "metal_cb":
        check(row["commit"] < 3 and row["callsite"] < len(CALLSITES), "invalid Metal commit category")
    if row.kind == "submit":
        check(row["boundary"] < len(BOUNDARIES) and row["queue"] and row["client_epoch"],
              "invalid merged submit boundary or identity")
    if row.kind == "vk_cb":
        check(row["role"] < 7 and row["level"] < 3, "invalid Vulkan recording role or level")
    if row.kind in ("vk_edge", "vk_pass", "ib_range"):
        check(row["role"] < 7, f"invalid {row.kind} role")
    if row.kind in ("barrier", "emission"):
        check(0 < row["mask"] < (1 << len(CAUSES)), f"invalid {row.kind} contributor mask")
    if row.kind == "barrier":
        check(row["count"] > 0 and row["effects"] < (1 << 15), "invalid barrier request")
    if row.kind == "emission":
        check(row["operation"] < len(OPERATIONS) and row["branch"] < len(BRANCHES)
              and row["condition"] < len(CONDITIONS), "invalid emission branch, operation or condition")
        check(row["encoded"] < UNKNOWN and (row["encoded"] or not row["effective"]),
              "invalid emission count")
        check((row["branch"] == PATCH_BRANCH) == (row["mask"] == PATCH_CAUSE)
              and (not row["mask"] & PATCH_CAUSE or row["mask"] == PATCH_CAUSE),
              "patch-0007 PM4 must have a separate contributor bucket")
        check(row["branch"] != PATCH_BRANCH or row["condition"] == 1, "patch-0007 PM4 must be sysmem conditional")
    if row.kind == "patch_feedback":
        check(row["reason"] < 6 and row["suppressed"] + row["encoded"] <= row["qualifying"],
              "invalid patch-0007 counters")
        check(row["encoded"] or not row["effective"], "invalid patch-0007 effective count")
    if row.kind == "attachment_backing":
        stored = row["formats_stored"]
        check(stored <= 8 and stored <= row["format_count"] and row["view_formats"] <= 4,
              "invalid attachment format list size or state")
        check(row["view_formats"] != 3 or stored == row["format_count"], "incomplete explicit attachment format list")
        check(row["view_formats"] != 4 or stored < row["format_count"], "invalid truncated attachment format list")
        check(row["view_formats"] not in (1, 2) or not row["format_count"], "nonempty absent or empty format list")
        check(not any(row[f"format{i}"] for i in range(stored, 8)), "nonzero unused attachment formats")
        check(row["storage"] < 5 and row["kind"] < 6 and row["tiling"] < 3 and row["ubwc"] < 3 and row["bo_tier"] < 7,
              "invalid attachment backing category")
    if row.kind == "native_chunk":
        check(row["result"] < 4 and row["context_reset"] < 3, "invalid native result or context reset")
        check(row["client_epoch"] and row["queue"] and row["submit"], "zero native identity")
        if row["result"] == 1:
            check(not any(row[field] for field in ("index", "total", "begin", "end")),
                  "empty submit claims a chunk or an IB")
            check(row["fence"] or not row["wrap"], "unissued empty fence has a wrap generation")
        else:
            check(row["index"] < row["total"] and row["begin"] == row["index"] * NATIVE_MAX_IBS
                  and 0 < row["end"] - row["begin"] <= NATIVE_MAX_IBS
                  and (row["index"] + 1 == row["total"] or row["end"] - row["begin"] == NATIVE_MAX_IBS),
                  "invalid native chunk index or IB interval")
            check(bool(row["fence"]) == (row["result"] == 0), "invalid native result fence")
            check(row["fence"] or not row["wrap"], "unsuccessful native result has a wrap generation")
    if row.kind == "native_retire":
        check(row["client_epoch"] and row["queue"] and row["fence"] and row["result"] < len(RETIRE_RESULTS),
              "invalid native retire identity or result")
    if row.kind == "map_copy":
        check(row["kind"] < len(MAP_COPY_KINDS) and row["count"] > 0, "invalid map/copy counter")


def read_ledger(stream):
    fmt, names = HEADER
    data = stream.read(fmt.size)
    check(len(data) == fmt.size, "truncated ledger header")
    header = dict(zip(names, fmt.unpack(data)))
    check(header["signature"] == b"WSLEDGER", "invalid ledger magic")
    check(header["version"] == VERSION, f"unsupported ledger version {header['version']}")
    check(header["header_size"] == header["record_size"] == SLOT_BYTES, "invalid ledger slot size")
    check(header["flags"] in (1, 3) and header["reserved"] == 0, "unfinalized or invalid phase header")
    check(header["epoch"] and header["process_generation"] and header["begin_ns"] <= header["end_ns"],
          "invalid phase epoch, generation or time bounds")
    check(header["role"] < len(ROLES) and header["feature_bits"] < (1 << len(FEATURES)),
          "invalid process role or feature bits")
    check(header["records"] <= MAX_RECORDS, "ledger exceeds the phase size cap")
    check(header["attempted"] == header["records"] + header["dropped"] + header["omitted"],
          "inconsistent record/drop accounting")
    check(bool(header["flags"] & 2) == bool(header["omitted"]), "inconsistent cap accounting")
    rows = []
    for expected_sequence in range(header["records"]):
        data = stream.read(SLOT_BYTES)
        check(len(data) == SLOT_BYTES, f"truncated ledger record {expected_sequence}")
        sequence, kind, flags, reserved, scope, uptime = PREFIX.unpack_from(data)
        check(sequence == expected_sequence, f"stale or missing sequence at record {expected_sequence}")
        check(kind in RECORDS and not reserved and flags < 8, f"invalid record prefix at sequence {sequence}")
        check(scope > 0, f"zero frame/window at sequence {sequence}")
        check(flags & CROSSING or header["begin_ns"] <= uptime <= header["end_ns"],
              f"unmarked phase crossing at sequence {sequence}")
        name, fmt, names = RECORDS[kind]
        check(not any(data[PREFIX.size + fmt.size:]), f"nonzero reserved payload at sequence {sequence}")
        row = Row(name, scope, uptime, flags, sequence, dict(zip(names, fmt.unpack_from(data, PREFIX.size))))
        validate_row(row)
        rows.append(row)
    check(not stream.read(1), "trailing data after ledger records")
    return header, rows


def group(rows, key):
    grouped = defaultdict(list)
    for row in rows:
        grouped[row[key]].append(row)
    return grouped


def fence_key(row):
    return row["client_epoch"], row["queue"], row["wrap"], row["fence"]


def unique(rows, key):
    indexed = {}
    for row in rows:
        value = row[key] if key else row.scope
        check(value not in indexed, f"duplicate {row.kind} ID {value}")
        indexed[value] = row
    return indexed


def value_or_none(value):
    return None if value == UNKNOWN else value


def compare_expected(row, field, observed, problems):
    expected = value_or_none(row[field])
    if expected is not None and observed != expected:
        problems.add(f"{field}_mismatch")


def flag_reasons(rows, problems):
    flags = 0
    for row in rows:
        flags |= row.flags
    for bit, reason in ((CROSSING, "phase_crossing"), (UNRESOLVED, "unresolved_records"),
                        (TRUNCATED, "truncated_records")):
        if flags & bit:
            problems.add(reason)


def job_summary(counts, problems):
    ws, ext = counts["window_server"], counts["external"]
    return {
        "observed": {name: counts[name] for name in ROLES[:3]},
        "ws_per_external": ws / ext if ext and not problems else None,
        "unknown": bool(problems or not ext),
        "reasons": sorted(problems | ({"no_external_jobs"} if not ext else set())),
    }


def fence_issues(chunks):
    problems = defaultdict(set)
    last = {}
    seen = set()
    for chunk in sorted(chunks, key=lambda row: (row["submit_ns"], row.sequence)):
        queue = (chunk["client_epoch"], chunk["queue"])
        fence = (chunk["wrap"], chunk["fence"])
        prev = last.get(queue)
        if chunk["result"] == 1 and prev and fence != prev[0]:
            problems[chunk.scope].add("empty_fence_mismatch")
        if chunk["result"] != 0:
            continue
        distance = ((fence[0] - prev[0][0]) << 32) + fence[1] - prev[0][1] if prev else 1
        if (queue, fence) in seen or not 0 < distance < (1 << 31):
            problems[chunk.scope].add("invalid_native_fence_sequence")
            if prev:
                problems[prev[1]].add("invalid_native_fence_sequence")
        last[queue] = (fence, chunk.scope)
        seen.add((queue, fence))
    return problems


def check_submit(submit, chunks, problems):
    successes = sorted((row for row in chunks if row["result"] == 0), key=lambda row: row["index"])
    empties = [row for row in chunks if row["result"] == 1]
    if any((row["role"], row["queue"], row["client_epoch"]) !=
           (submit["role"], submit["queue"], submit["client_epoch"]) for row in chunks):
        problems.add("native_submit_identity_mismatch")
    ibs = submit["ib_count"]
    total = (ibs + NATIVE_MAX_IBS - 1) // NATIVE_MAX_IBS
    if any(row["result"] != 1 and (row["total"] != total or row["end"] != min(row["begin"] + NATIVE_MAX_IBS, ibs))
           for row in chunks):
        problems.add("native_attempt_interval_mismatch")
    if not ibs:
        if len(empties) != 1 or successes:
            problems.add("empty_submit_not_conserved")
    elif (empties or len(successes) != total or any(
            (row["index"], row["total"], row["begin"], row["end"]) !=
            (i, total, i * NATIVE_MAX_IBS, min((i + 1) * NATIVE_MAX_IBS, ibs))
            for i, row in enumerate(successes))):
        problems.add("native_ibs_not_conserved")
    return successes


def cause_class(names):
    names = set(names)
    if names & {"unknown", "broad_unclassified"}:
        return "unknown"
    if names <= PASS_FEEDBACK:
        return "pass_feedback"
    if names == {"patch_0007"}:
        return "patch_0007"
    if names == {"runtime_inline_split"}:
        return "inline_split"
    if names & (PASS_FEEDBACK | {"patch_0007", "runtime_inline_split"}):
        return "shared"
    return "other"


def flush_summary(rows, problems, features):
    buckets = defaultdict(list)
    for row in rows:
        buckets[(row["operation"], row["branch"], row["condition"], row["mask"])].append(row)
    breakdown = []
    totals = defaultdict(Counter)
    share_counts = {"wfi": Counter(), "packets": Counter()}
    unknown_execution = {"wfi": False, "packets": False}
    for (op, branch, condition, mask), entries in sorted(buckets.items()):
        names = mask_names(mask)
        encoded = sum(row["encoded"] for row in entries)
        known_effective = sum(row["effective"] for row in entries if row["effective"] != UNKNOWN)
        execution_unknown = any(row["effective"] == UNKNOWN for row in entries)
        breakdown.append({
            "operation": OPERATIONS[op], "branch": BRANCHES[branch], "condition": CONDITIONS[condition],
            "contributor_mask": mask, "causes": names,
            "attribution": "unknown" if cause_class(names) == "unknown" else ("exclusive" if len(names) == 1 else "shared"),
            "encoded": encoded, "effective": None if execution_unknown else known_effective,
            "known_effective": known_effective,
        })
        total = totals[OPERATIONS[op]]
        total["encoded"] += encoded
        total["known_effective"] += known_effective
        total["unknown_execution_buckets"] += execution_unknown
        classes = ["wfi", "packets"] if op == WFI else ["packets"]
        if OPERATIONS[op] == "wait_for_br":  # a handshake, with separate packet counts
            classes = []
        for category in classes:
            share_counts[category][cause_class(names)] += known_effective
            unknown_execution[category] |= execution_unknown

    shares = {}
    for category, counts in share_counts.items():
        total = sum(counts.values())
        reasons = problems | {f"missing_feature_{name}" for name in ("bridge", "feedback") if name not in features}
        if unknown_execution[category]:
            reasons.add("unknown_execution")
        if counts["unknown"]:
            reasons.add("unknown_cause")
        if not total:
            reasons.add("no_effective_operations")
        shares[category] = {
            "known_counts": {name: counts[name] for name in
                             ("inline_split", "pass_feedback", "patch_0007", "shared", "other", "unknown")},
            "effective_share": None if reasons else {name: count / total for name, count in sorted(counts.items())},
            "reasons": sorted(reasons),
        }
    return {
        "observed": breakdown,
        "totals": {op: {"encoded": totals[op]["encoded"], "known_effective": totals[op]["known_effective"],
                        "effective": None if problems or totals[op]["unknown_execution_buckets"] else
                        totals[op]["known_effective"]} for op in OPERATIONS
                   if op in totals or "slice_fence" in features or op not in ("subpass_fence", "subpass_slice_fence")},
        "shares": shares,
        "unknown_execution": any(counts["unknown_execution_buckets"] for counts in totals.values()),
        "coverage_unknown": bool(problems),
        "reasons": sorted(problems),
    }


class Join:
    def __init__(self, by_kind):
        self.ids = {name: unique(by_kind[name], "id") for name in sorted(IDENTITIES)}
        self.metal_passes = group(by_kind["metal_pass"], "cb")
        self.vk_passes = group(by_kind["vk_pass"], "cb")
        self.metal_attachments = group(by_kind["metal_attachment"], "pass")
        self.vk_attachments = group(by_kind["vk_attachment"], "pass")
        self.edges = group(by_kind["vk_edge"], "parent")
        self.reachability = {}
        self.retirements = defaultdict(list)
        for row in by_kind["native_retire"]:
            self.retirements[fence_key(row)].append(row)

    def retirement(self, chunk):
        rows = self.retirements.get(fence_key(chunk), ())
        if len(rows) == 1:
            row = rows[0]
            if row.scope == chunk.scope and row.time >= chunk["submit_ns"] and not row.flags:
                return RETIRE_RESULTS[row["result"]], row.time if row["result"] == 1 else None
        return "unknown", None

    def ref(self, kind, key, problems):
        row = self.ids[kind].get(key)
        if row is None:
            problems.add(f"missing_{kind}")
        else:
            flag_reasons((row,), problems)
        return row

    def reachable(self, first, target):
        if first == target:
            return True
        if (first, target) not in self.reachability:
            seen = set()
            todo = [first]
            while todo:
                parent = todo.pop()
                if parent == target:
                    break
                if parent not in seen:
                    seen.add(parent)
                    todo.extend(edge["child"] for edge in self.edges[parent])
            self.reachability[first, target] = parent == target
        return self.reachability[first, target]

    def verify_pass_counts(self, metal_ids, vk_ids, problems):
        for kind, ids, passes, attachments in (
            ("metal_cb", metal_ids, self.metal_passes, self.metal_attachments),
            ("vk_cb", vk_ids, self.vk_passes, self.vk_attachments),
        ):
            for key in ids:
                cb = self.ref(kind, key, problems)
                if cb is None:
                    continue
                compare_expected(cb, "pass_count", len(passes[key]), problems)
                flag_reasons(passes[key], problems)
                for render_pass in passes[key]:
                    slots = attachments[render_pass["id"]]
                    compare_expected(render_pass, "attachments", len(slots), problems)
                    flag_reasons(slots, problems)
                    if len({attachment["slot"] for attachment in slots}) != len(slots):
                        problems.add("duplicate_attachment_slot")


def join_submit(submit, chunks, infos, ranges, uses, join, problems):
    if submit["info_count"] != len(infos) or len({(row["call"], row["index"]) for row in infos}) != len(infos):
        problems.add("submit_infos_not_conserved")
    info_ids = {row["id"] for row in infos}
    begin_indices = [row["begin"] for row in ranges]
    end = 0
    for row in ranges:
        if row["begin"] != end or row["end"] <= row["begin"] or row["end"] > submit["ib_count"]:
            problems.add("ib_owners_not_conserved")
        if row["info"] not in info_ids:
            problems.add("missing_submit_info_owner")
        end = row["end"]
    if end != submit["ib_count"]:
        problems.add("ib_owners_not_conserved")

    def owners(begin, end):
        index = max(0, bisect_right(begin_indices, begin) - 1)
        while index < len(ranges) and ranges[index]["begin"] < end:
            if ranges[index]["end"] > begin:
                yield ranges[index]
            index += 1

    uses_by_chunk = defaultdict(list)
    execution_keys = set()
    routed = {row["pass"] for row in uses}
    routed_edges = {row["edge"] for row in uses}
    ib_owners = {row["cb"] for row in ranges}
    for owner in ib_owners:
        if any(row["id"] not in routed for row in join.vk_passes[owner]):
            problems.add("unrouted_vulkan_pass")
    for owner in ib_owners:
        for edge in join.edges[owner]:
            if edge["role"] == 2 and join.vk_passes[edge["child"]] and edge["id"] not in routed_edges:
                problems.add("unrouted_secondary_execution")
    for use in uses:
        render_pass = join.ref("vk_pass", use["pass"], problems)
        key = (use["pass"], use["ib"], use["execution"], use["edge"])
        if key in execution_keys or use["ib"] >= submit["ib_count"] or not use["multiplicity"]:
            problems.add("invalid_pass_execution")
        execution_keys.add(key)
        owner = next(owners(use["ib"], use["ib"] + 1), None)
        if not owner or not render_pass:
            problems.add("pass_ib_owner_missing")
        elif use["edge"]:
            edge = join.ref("vk_edge", use["edge"], problems)
            if not edge or edge["child"] != render_pass["cb"] or not join.reachable(owner["cb"], edge["parent"]):
                problems.add("invalid_pass_execution_edge")
        elif owner["cb"] != render_pass["cb"]:
            problems.add("pass_ib_owner_mismatch")
        uses_by_chunk[use["ib"] // NATIVE_MAX_IBS].append((use, render_pass))

    links = []
    for chunk in chunks:
        vk_ids = {row["cb"] for row in owners(chunk["begin"], chunk["end"])}
        pass_uses = uses_by_chunk[chunk["index"]]
        vk_ids.update(render_pass["cb"] for _, render_pass in pass_uses if render_pass)
        metal_ids = set()
        for vk_id in vk_ids:
            vk_cb = join.ref("vk_cb", vk_id, problems)
            if vk_cb is not None:
                metal_ids.add(vk_cb["metal_cb"])
        for _, render_pass in pass_uses:
            if render_pass is None:
                continue
            metal_pass = join.ref("metal_pass", render_pass["metal_pass"], problems)
            if metal_pass is not None:
                metal_ids.add(metal_pass["cb"])
                vk_cb = join.ids["vk_cb"].get(render_pass["cb"])
                if vk_cb is not None and vk_cb["metal_cb"] != metal_pass["cb"]:
                    problems.add("metal_pass_owner_mismatch")
        join.verify_pass_counts(metal_ids, vk_ids, problems)
        for metal_id in metal_ids:
            cb = join.ids["metal_cb"].get(metal_id)
            if cb is not None and (cb["role"] != submit["role"] or not cb["committed"]):
                problems.add("metal_commit_owner_mismatch")
        retire_result, completed_ns = join.retirement(chunk)
        links.append({
            "submit": submit["id"], "chunk": chunk["index"], "chunks": chunk["total"],
            "queue": chunk["queue"], "client_epoch": chunk["client_epoch"], "fence": chunk["fence"],
            "fence_wrap": chunk["wrap"], "role": ROLES[chunk["role"]], "ib_range": [chunk["begin"], chunk["end"]],
            "submitted_ns": chunk["submit_ns"], "completed_ns": completed_ns, "retire_result": retire_result,
            "context_reset": None if chunk["context_reset"] == 2 else bool(chunk["context_reset"]),
            "boundary": BOUNDARIES[submit["boundary"]], "vk_cbs": sorted(vk_ids),
            "metal_cbs": sorted(metal_ids - {0}), "pass_uses": sorted(use["id"] for use, _ in pass_uses),
            "metal_commit_sites": {str(key): CALLSITES[join.ids["metal_cb"][key]["callsite"]]
                                   for key in sorted(metal_ids) if key in join.ids["metal_cb"]},
            "vulkan_passes": sorted({render_pass["id"] for _, render_pass in pass_uses if render_pass}),
            "metal_passes": sorted({render_pass["metal_pass"] for _, render_pass in pass_uses
                                    if render_pass and render_pass["metal_pass"]}),
        })
    return links


def job_evidence(links, metal_cbs, job_problems, join_problems):
    if job_problems:
        return []
    links = [link for link in links if link["role"] == "window_server"]
    evidence = []
    if any(link["chunks"] > 1 for link in links):
        evidence.append("native_ib_chunking")
    if join_problems:
        return evidence
    by_commit = defaultdict(set)
    split_submits = {link["submit"] for link in links if link["boundary"] in ("signal", "host_step")}
    for link in links:
        if len(link["metal_cbs"]) == 1:
            by_commit[link["metal_cbs"][0]].add(link["submit"])
    if len({link["metal_cbs"][0] for link in links if len(link["metal_cbs"]) == 1 and link["chunks"] == 1
            and CALLSITES[metal_cbs[link["metal_cbs"][0]]["callsite"]].startswith("ca_")}) > 1:
        evidence.append("distinct_ca_commits")
    if any(len(ids) > 1 and ids & split_submits for ids in by_commit.values()):
        evidence.append("runtime_submit_boundary")
    return evidence


def request_summary(rows, problems):
    counts = Counter()
    br = 0
    for row in rows:
        counts[row["mask"]] += row["count"]
        if row["effects"] & (1 << 12):
            br += row["count"]
    return {
        "observed": [{"contributor_mask": mask, "causes": mask_names(mask), "requests": count}
                     for mask, count in sorted(counts.items())],
        "wait_for_br_requests": br,
        "coverage_unknown": bool(problems),
        "reasons": sorted(problems),
    }


def feedback_summary(rows, problems):
    if any(row["effective"] == UNKNOWN for row in rows):
        problems = problems | {"unknown_execution"}
    return {
        "qualifying_draws": sum(row["qualifying"] for row in rows),
        "suppressed_draws": sum(row["suppressed"] for row in rows),
        "encoded_blocks": sum(row["encoded"] for row in rows),
        "effective_blocks": None if problems else sum(row["effective"] for row in rows),
        "reasons": sorted(problems),
    }


def map_copy_summary(rows, problems):
    counts, sizes = Counter(), Counter()
    for row in rows:
        kind = MAP_COPY_KINDS[row["kind"]]
        counts[kind] += row["count"]
        sizes[kind] += row["bytes"]
    return {"observed": {kind: {"count": counts[kind], "bytes": sizes[kind]} for kind in sorted(counts)},
            "coverage_unknown": bool(problems), "reasons": sorted(problems)}


def scope_problems(base, features, required, marker, rows=()):
    problems = base | {f"missing_feature_{name}" for name in required if name not in features}
    flag_reasons((marker, *rows), problems)
    return problems


def find_orphan_groups(rows, known_submits, problems):
    if any(row["submit"] not in known_submits for row in rows):
        problems.add("unjoined_submit_records")


def ws_rows(rows, role_of):
    selected = []
    unresolved = False
    for row in rows:
        role = role_of(row)
        if role == 1:
            selected.append(row)
        elif role != 2:
            unresolved = True
    return selected, unresolved


def frame_report(frame, by_kind, join, features, base, process_role):
    jobs = by_kind["native_chunk"]
    submits = by_kind["submit"]
    counts = Counter(ROLES[row["role"]] for row in jobs if row["result"] == 0)
    job_problems = scope_problems(base, features, ("frames", "submit", "native"), frame, (*jobs, *submits))
    if counts["unknown"]:
        job_problems.add("unknown_native_role")
    compare_expected(frame, "expected_ws", counts["window_server"], job_problems)
    compare_expected(frame, "expected_ext", counts["external"], job_problems)
    submit_ids = {row["id"] for row in submits}
    find_orphan_groups(jobs, submit_ids, job_problems)
    by_submit_jobs = group(jobs, "submit")
    successes = {submit["id"]: check_submit(submit, by_submit_jobs[submit["id"]], job_problems) for submit in submits}

    grouping = ("submit_info", "ib_range", "pass_use")
    joined_rows = [row for name in grouping for row in by_kind[name]]
    join_problems = scope_problems(job_problems, features, ("metal", "vulkan", "bridge"), frame, joined_rows)
    find_orphan_groups(joined_rows, submit_ids, join_problems)
    infos, ranges, uses = (group(by_kind[name], "submit") for name in grouping)
    links = []
    for submit in sorted(submits, key=lambda row: row["id"]):
        key = submit["id"]
        links.extend(join_submit(submit, successes[key], infos[key],
                                 sorted(ranges[key], key=lambda row: row["begin"]), uses[key], join, join_problems))
    join.verify_pass_counts({row["id"] for row in by_kind["metal_cb"]},
                            {row["id"] for row in by_kind["vk_cb"]}, join_problems)
    for kind, owner_kind, field in (("metal_pass", "metal_cb", "cb"), ("vk_pass", "vk_cb", "cb"),
                                    ("metal_attachment", "metal_pass", "pass"), ("vk_attachment", "vk_pass", "pass")):
        for row in by_kind[kind]:
            join.ref(owner_kind, row[field], join_problems)

    submit_roles = {row["id"]: row["role"] for row in submits}

    def barrier_role(row):
        cb = join.ids["vk_cb"].get(row["cb"])
        metal_cb = join.ids["metal_cb"].get(cb["metal_cb"]) if cb else None
        return metal_cb["role"] if metal_cb else process_role

    emissions, emission_unowned = ws_rows(by_kind["emission"], lambda row: submit_roles.get(row["submit"]))
    feedback, feedback_unowned = ws_rows(by_kind["patch_feedback"], lambda row: submit_roles.get(row["submit"]))
    barriers, barrier_unowned = ws_rows(by_kind["barrier"], barrier_role)
    flush_problems = scope_problems(job_problems, features, ("emissions",), frame, emissions)
    feedback_problems = scope_problems(job_problems, features, ("feedback",), frame, feedback)
    barrier_problems = scope_problems(base, features, ("barriers",), frame, barriers)
    for unowned, problems in ((emission_unowned, flush_problems), (feedback_unowned, feedback_problems),
                              (barrier_unowned, barrier_problems)):
        if unowned:
            problems.add("unknown_record_role")
    valid_intervals = {(key, row["index"]): row for key, rows in successes.items() for row in rows}
    use_index = {row["id"]: row for row in by_kind["pass_use"]}
    for row in emissions:
        chunk = valid_intervals.get((row["submit"], row["ib"] // NATIVE_MAX_IBS))
        if not chunk or not chunk["begin"] <= row["ib"] < chunk["end"]:
            flush_problems.add("emission_without_submitted_ib")
        if row["pass_use"]:
            use = use_index.get(row["pass_use"])
            if use is None or (use["submit"], use["ib"]) != (row["submit"], row["ib"]):
                flush_problems.add("emission_pass_use_mismatch")
        if OPERATIONS[row["operation"]] in ("subpass_fence", "subpass_slice_fence") and "slice_fence" not in features:
            flush_problems.add("slice_fence_feature_mismatch")
    for row in feedback:
        use = use_index.get(row["pass_use"])
        if use is None or (use["submit"], use["pass"]) != (row["submit"], row["pass"]):
            feedback_problems.add("feedback_pass_use_mismatch")
    if "feedback" in features and "emissions" in features:
        by_use = group([row for row in emissions if row["branch"] == PATCH_BRANCH and row["operation"] == WFI], "pass_use")
        block_rows = group(feedback, "pass_use")
        for key in by_use.keys() | block_rows.keys():
            blocks, wfi = block_rows[key], by_use[key]
            if (sum(row["encoded"] for row in blocks) != sum(row["encoded"] for row in wfi)
                    or (all(row["effective"] != UNKNOWN for row in (*blocks, *wfi))
                        and sum(row["effective"] for row in blocks) != sum(row["effective"] for row in wfi))):
                feedback_problems.add("patch_blocks_wfi_mismatch")
                flush_problems.add("patch_blocks_wfi_mismatch")
    evidence = job_evidence(links, join.ids["metal_cb"], job_problems, join_problems)
    if counts["window_server"] > 1 and not evidence:
        join_problems.add("second_job_origin_unknown")
    result = {
        "frame": frame.scope, "begin_ns": frame.time, "end_ns": frame["end"],
        "expected_ws_jobs": value_or_none(frame["expected_ws"]), "expected_external_jobs": value_or_none(frame["expected_ext"]),
        "app_completions": value_or_none(frame["app_completions"]), "flips": value_or_none(frame["flips"]),
        "jobs": job_summary(counts, job_problems),
        "conservation": {
            "unknown": bool(join_problems), "reasons": sorted(join_problems), "job_evidence": evidence,
            "observed_metal_cbs": len(by_kind["metal_cb"]), "observed_vulkan_recordings": len(by_kind["vk_cb"]),
            "observed_metal_passes": len(by_kind["metal_pass"]), "observed_vulkan_passes": len(by_kind["vk_pass"]),
            "observed_input_infos": len(by_kind["submit_info"]), "observed_merged_submits": len(submits),
            "observed_submit_boundaries": [{"call": row["call"], "index": row["index"], "submit": row["submit"],
                                           "runtime_batch": row["runtime_batch"], "waits": row["waits"],
                                           "signals": row["signals"]} for row in by_kind["submit_info"]],
            "observed_empty_submits": sum(row["result"] == 1 for row in jobs),
            "observed_retries": sum(row["result"] == 2 for row in jobs),
            "observed_failures": sum(row["result"] == 3 for row in jobs),
            "observed_pass_uses": len(by_kind["pass_use"]), "job_links": links,
        },
        "flush": flush_summary(emissions, flush_problems, features),
        "barriers": request_summary(barriers, barrier_problems),
        "patch_0007": feedback_summary(feedback, feedback_problems),
        "map_copy": map_copy_summary(by_kind["map_copy"], scope_problems(base, features, ("map_copy",), frame,
                                                                       by_kind["map_copy"])),
        "attachments": {
            "observed_metal": len(by_kind["metal_attachment"]),
            "observed_vulkan": len(by_kind["vk_attachment"]),
            "observed_backings": len(by_kind["attachment_backing"]),
            "observed_ubwc_planes": sum(row["ubwc"] == 2 for row in by_kind["attachment_backing"]),
            "observed_work": {op: sum(row[op] for row in by_kind["vk_attachment"])
                              for op in ("clears", "stores", "resolves", "copies")},
        },
    }
    return result, job_problems, (emissions, flush_problems), (barriers, barrier_problems), (feedback, feedback_problems)


def analyze(header, rows):
    features = {name for i, name in enumerate(FEATURES) if header["feature_bits"] & (1 << i)}
    by_kind = defaultdict(list)
    by_scope = defaultdict(lambda: defaultdict(list))
    for row in rows:
        by_kind[row.kind].append(row)
        if row.kind not in ("window", "frame"):
            by_scope[row.scope][row.kind].append(row)

    windows = unique(by_kind["window"], None)
    frames = unique(by_kind["frame"], None)
    frames_by_window = group(frames.values(), "window")
    join = Join(by_kind)
    base = set()
    if header["dropped"]:
        base.add("ring_drops")
    if header["omitted"]:
        base.add("phase_capped")
    if header["saturated"]:
        base.add("counter_saturation")
    if set(by_scope) - frames.keys() or frames_by_window.keys() - windows.keys():
        base.add("unscoped_records")
    if not windows or not frames:
        base.add("missing_window_or_frame_markers")

    fence_problems = fence_issues(by_kind["native_chunk"])
    reports = {}
    for frame in frames.values():
        problems = base | fence_problems[frame.scope]
        window = windows.get(frame["window"])
        if frame.time > frame["end"] or (window and not window.time <= frame.time <= frame["end"] <= window["end"]):
            problems.add("invalid_frame_bounds")
        if not header["begin_ns"] <= frame["end"] <= header["end_ns"]:
            problems.add("phase_crossing")
        if window:
            flag_reasons((window,), problems)
        reports[frame.scope] = frame_report(frame, by_scope[frame.scope], join, features, problems, header["role"])

    report_windows = []
    for window in sorted(windows.values(), key=lambda row: row.scope):
        window_frames = sorted(frames_by_window[window.scope], key=lambda row: row.scope)
        problems = scope_problems(base, features, ("frames", "submit", "native"), window)
        if not window_frames:
            problems.add("missing_frame_markers")
        if not header["begin_ns"] <= window.time <= window["end"] <= header["end_ns"]:
            problems.add("phase_crossing")
        compare_expected(window, "expected_frames", len(window_frames), problems)
        counts = Counter()
        frame_results = []
        selected = [(list(), set()) for _ in range(3)]
        for frame in window_frames:
            result, job_issues, *metrics = reports[frame.scope]
            counts.update(result["jobs"]["observed"])
            frame_results.append(result)
            problems.update(job_issues)
            for (rows, issues), (window_rows, window_issues) in zip(metrics, selected):
                window_rows.extend(rows)
                window_issues.update(issues)
        compare_expected(window, "expected_ws", counts["window_server"], problems)
        compare_expected(window, "expected_ext", counts["external"], problems)
        # Window-level meter discrepancies limit whole-window coverage, even if a
        # particular frame can independently reconcile its measurement.
        for (name, (_, issues)) in zip(("emissions", "barriers", "feedback"), selected):
            issues.update(problems)
            if name not in features:
                issues.add(f"missing_feature_{name}")
        window_evidence = sorted({evidence for frame in frame_results for evidence in frame["conservation"]["job_evidence"]})

        report_windows.append({
            "window": window.scope, "scene": window["scene"], "width": window["width"], "height": window["height"],
            "begin_ns": window.time, "end_ns": window["end"], "observed_frames": len(window_frames),
            "expected_frames": value_or_none(window["expected_frames"]),
            "expected_ws_jobs": value_or_none(window["expected_ws"]), "expected_external_jobs": value_or_none(window["expected_ext"]),
            "app_completions": value_or_none(window["app_completions"]),
            "flips": value_or_none(window["flips"]), "vsyncs": value_or_none(window["vsyncs"]),
            "jobs": job_summary(counts, problems), "job_evidence": window_evidence,
            "conservation_unknown": bool(problems or any(frame["conservation"]["unknown"] for frame in frame_results)),
            "flush": flush_summary(*selected[0], features),
            "barriers": request_summary(*selected[1]),
            "patch_0007": feedback_summary(*selected[2]),
            "frames": frame_results,
        })

    return {
        "capture": {
            **{key: header[key] for key in ("version", "arm", "epoch", "process_generation", "begin_ns", "end_ns",
                                            "records", "attempted", "dropped", "omitted", "saturated")},
            "build_uuid": header["build_uuid"].hex(), "process_role": ROLES[header["role"]],
            "features": sorted(features), "slice_fence_supported": "slice_fence" in features,
            "capped": bool(header["omitted"]), "coverage_unknown": bool(base), "reasons": sorted(base),
        },
        "windows": report_windows,
        "unjoined_frames": sorted(frame.scope for frame in frames.values() if frame["window"] not in windows),
    }


def markdown(report):
    capture = report["capture"]
    lines = [
        "# WindowServer composition ledger", "",
        f"Phase {capture['epoch']} · {capture['records']} records · {capture['dropped']} drops · "
        f"{capture['omitted']} omitted · {capture['saturated']} saturations",
    ]
    if capture["coverage_unknown"]:
        lines.extend(("", "Capture coverage unknown (" + ", ".join(capture["reasons"]) + ")."))
    lines.extend(("", "| Window | Frames | WS jobs | External jobs | WS per external | Job evidence |",
                  "| --- | ---: | ---: | ---: | ---: | --- |"))
    for window in report["windows"]:
        jobs = window["jobs"]
        ratio = jobs["ws_per_external"]
        ratio_text = f"{ratio:.3g}" if ratio is not None else "unknown"
        counts = jobs["observed"]
        evidence = ", ".join(window["job_evidence"]) or ("unknown" if window["conservation_unknown"] else "—")
        lines.append(f"| {window['window']} | {window['observed_frames']} | {counts['window_server']} | "
                     f"{counts['external']} | {ratio_text} | {evidence} |")
    for window in report["windows"]:
        flush = window["flush"]
        totals = flush["totals"]
        operations = []
        for name, keys in (("WFI", ("wfi",)), ("UCHE", ("uche_clean", "uche_invalidate")),
                           ("CCU", ("ccu_color_clean", "ccu_color_invalidate", "ccu_depth_clean", "ccu_depth_invalidate")),
                           ("BLIT", ("blit_clean",))):
            counts = [totals[key]["effective"] for key in keys]
            operations.append(f"{name} {sum(counts) if None not in counts else 'unknown'}")
        wfi = flush["shares"]["wfi"]
        shares = wfi["effective_share"]
        if shares is None:
            detail = "WFI shares unknown (" + ", ".join(wfi["reasons"]) + ")"
        else:
            detail = (f"effective WFI · inline split {shares.get('inline_split', 0):.1%} · "
                      f"pass feedback {shares.get('pass_feedback', 0):.1%} · patch 0007 {shares.get('patch_0007', 0):.1%} · "
                      f"shared {shares.get('shared', 0):.1%}")
        if window["jobs"]["reasons"]:
            detail += " · job ratio unknown (" + ", ".join(window["jobs"]["reasons"]) + ")"
        lines.extend(("", f"- Window {window['window']} · {', '.join(operations)}. {detail}."))
    return "\n".join(lines)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ledger", type=Path)
    parser.add_argument("--format", choices=("both", "json", "markdown"), default="both")
    args = parser.parse_args()
    try:
        with args.ledger.open("rb") as stream:
            report = analyze(*read_ledger(stream))
    except (OSError, LedgerError) as exc:
        parser.exit(1, f"{parser.prog}: {exc}\n")
    if args.format != "json":
        print(markdown(report))
    if args.format == "both":
        print("\n```json")
    if args.format != "markdown":
        print(json.dumps(report, sort_keys=True, indent=2))
    if args.format == "both":
        print("```")


if __name__ == "__main__":
    main()
