#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""loggaps: where did a launch wait? The largest silences in one process's unified log over a launch window.

Part of piano-launch-probe (the release analysis). The 11-22 LAUNCH-WAIT root cause was found
exactly this way: a 5.002 s gap between MobileGestalt's first-call lines and "giving up waiting for match" in Calculator's log,
matched against the spindump. Input: `log show --style ndjson` (preferred: thread ids) or `--style compact` text, already
limited to the process (`--predicate 'processID == N'`) or filtered here with --pid.

  loggaps.py FILE [--pid N] [--start EPOCH] [--end EPOCH] [--top 5] [--min-gap 0.25]

Prints: events, span, the top gaps over all events (with the line before and after each), and per thread (threads with >= 5
events) its largest gap. A gap is a candidate wait, not a proof: confirm it with the spindump of the same launch.
"""
import argparse
import datetime as dt
import json
import re
import sys

COMPACT = re.compile(
    r"^(?P<ts>\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}\.\d+)\s+\S+\s+(?P<proc>[^\[\s]+)\[(?P<pid>\d+):(?P<tid>[0-9a-fA-F]+)\]\s?(?P<msg>.*)$"
)


def parse_ts(text):
    """'2026-12-01 16:02:37.327261+0800' or '2026-12-01 16:02:37.327' (local) -> epoch seconds."""
    text = text.strip()
    m = re.match(r"^(\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2})(\.\d+)?([+-]\d{4})?$", text)
    if not m:
        raise ValueError(f"bad timestamp {text!r}")
    base = dt.datetime.strptime(m.group(1), "%Y-%m-%d %H:%M:%S")
    frac = float(m.group(2) or 0.0)
    if m.group(3):
        sign = 1 if m.group(3)[0] == "+" else -1
        off = dt.timedelta(hours=int(m.group(3)[1:3]), minutes=int(m.group(3)[3:5])) * sign
        base = base.replace(tzinfo=dt.timezone(off))
        return base.timestamp() + frac
    return base.timestamp() + frac  # naive = this host's local time zone


def read_events(lines, pid=None):
    events = []
    for raw in lines:
        raw = raw.rstrip("\n")
        if not raw.strip():
            continue
        if raw.lstrip().startswith("{"):
            try:
                o = json.loads(raw)
            except json.JSONDecodeError:
                continue
            if "timestamp" not in o:
                continue
            e_pid = o.get("processID")
            msg = o.get("eventMessage") or ""
            sub = o.get("subsystem") or ""
            cat = o.get("category") or ""
            tag = f"[{sub}:{cat}] " if sub else ""
            events.append((parse_ts(o["timestamp"]), e_pid, o.get("threadID"), tag + msg))
            continue
        m = COMPACT.match(raw)
        if m:
            events.append((parse_ts(m.group("ts")), int(m.group("pid")), int(m.group("tid"), 16), m.group("msg")))
    if pid is not None:
        events = [e for e in events if e[1] == pid]
    events.sort(key=lambda e: e[0])
    return events


def gaps(events, top, min_gap):
    out = []
    for i in range(1, len(events)):
        g = events[i][0] - events[i - 1][0]
        if g >= min_gap:
            out.append((g, i))
    out.sort(key=lambda x: -x[0])
    return out[:top]


def report(events, top=5, min_gap=0.25, out=sys.stdout):
    if not events:
        print("events 0 (nothing to analyse: check the predicate, the pid and the time window)", file=out)
        return []
    t0 = events[0][0]
    span = events[-1][0] - t0
    print(f"events {len(events)}  span {span:.3f} s  first {dt.datetime.fromtimestamp(t0):%H:%M:%S.%f}", file=out)
    found = gaps(events, top, min_gap)
    print(f"top gaps >= {min_gap:.2f} s (all threads):", file=out)
    for g, i in found:
        a, b = events[i - 1], events[i]
        print(f"  {g:7.3f} s  at +{a[0] - t0:.3f}", file=out)
        print(f"      before: tid {a[2]}: {a[3][:200]}", file=out)
        print(f"      after:  tid {b[2]}: {b[3][:200]}", file=out)
    by_tid = {}
    for e in events:
        by_tid.setdefault(e[2], []).append(e)
    rows = []
    for tid, evs in by_tid.items():
        if len(evs) < 5:
            continue
        g = gaps(evs, 1, 0.0)
        if g:
            gap, i = g[0]
            rows.append((gap, tid, len(evs), evs[i - 1][0] - t0, evs[i - 1][3]))
    rows.sort(key=lambda r: -r[0])
    if rows:
        print("largest gap per thread (threads with >= 5 events):", file=out)
        for gap, tid, n, at, before in rows[:top]:
            print(f"  tid {tid}: {gap:.3f} s at +{at:.3f} ({n} events)  before: {before[:160]}", file=out)
    return found


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("file")
    ap.add_argument("--pid", type=int)
    ap.add_argument("--start", type=float, help="epoch seconds")
    ap.add_argument("--end", type=float, help="epoch seconds")
    ap.add_argument("--top", type=int, default=5)
    ap.add_argument("--min-gap", type=float, default=0.25)
    a = ap.parse_args(argv)
    with open(a.file, encoding="utf-8", errors="replace") as f:
        events = read_events(f, a.pid)
    if a.start is not None:
        events = [e for e in events if e[0] >= a.start]
    if a.end is not None:
        events = [e for e in events if e[0] <= a.end]
    report(events, a.top, a.min_gap)
    return 0


if __name__ == "__main__":
    sys.exit(main())
