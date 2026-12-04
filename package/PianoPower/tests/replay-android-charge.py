#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Replay the 2026-11-20 Pad1 capture through charge_parity_host --capture."""
import argparse
import csv
from pathlib import Path
import re
import subprocess

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("capture", type=Path)
parser.add_argument("test_binary", type=Path)
args = parser.parse_args()
events = []
cells = {}
start = None
wired = {102444, 104932, 106169, 118484, 137020, 155564, 171837, 181840, 197890}
last_temp = None


def timestamp_ms(line):
    h, m, s = line.split()[1].split(":")
    return (int(h) * 3600 + int(m) * 60) * 1000 + int(s.replace(".", ""))


pack = re.compile(r"fg_index\[([01])\], CURRENT:(-?\d+) RSOC:(\d+) VOLTAGE:(\d+) TEMP:(\d+)")
sample = re.compile(r"fg_update_status: \d+ UISOC:(\d+) CURRENT:(-?\d+) RSOC:\d+ VOLTAGE:(\d+) TEMP:(\d+)")
votes = re.compile(r"enable cp and buck charging, pmih_fcc :(\d+), pmih_icl :(\d+)")
# The kernel ring records the thermal table and a buck sample preceding the
# verification marker. Neither sample is evidence of the pump input current.
with (args.capture / "logcat/logcat-kernel.txt").open() as kernel:
    for n, line in enumerate(kernel, 1):
        if 7233 <= n <= 7239:
            row = re.search(r"temp_para (-?\d+) (-?\d+) \d+ \d+ (\d+) ", line)
            if not row:
                raise ValueError(f"missing JEITA row at logcat-kernel:{n}")
            events.append(["jeita", *row.groups()])
        if n == 20797:
            row = re.search(r"chg_type: (\d+), vbat: \d+, vbus: (\d+), ibus: (\d+)", line)
            if not row:
                raise ValueError(f"missing pre-auth buck reading at logcat-kernel:{n}")
            events.append(["preauth", *row.groups()])
            break

with (args.capture / "logcat/logcat-all.txt").open() as log:
    for n, line in enumerate(log, 1):
        if n < 30109:
            continue
        if n > max(wired):
            break
        if n in (30212, 30231, 30669):
            pattern, tag = {30212: (r"set pd_verifed: (\d+)", "verified"),
                            30231: (r"real_type changed: 10 => (\d+)", "type"),
                            30669: (r"sc8541 charger enable", "enable")}[n]
            match = re.search(pattern, line)
            if not match:
                raise ValueError(f"missing {tag} at logcat-all:{n}")
            if tag == "enable":
                if start is None:
                    raise ValueError("missing entry gauges")
                events.append(["entry", *start])
            events.append([tag, timestamp_ms(line)] if tag == "enable" else [tag, *match.groups()])
        if n <= 102072:
            match = pack.search(line)
            if match:
                index, ua, soc, mv, dc = map(int, match.groups())
                cells[index] = (ua, soc, mv, dc)
            match = sample.search(line)
            if match and len(cells) == 2:
                ui, total, mv, dc = map(int, match.groups())
                a, b = cells[0], cells[1]
                if a[0] + b[0] != total:
                    raise ValueError(f"unpaired currents at logcat-all:{n}")
                row = [timestamp_ms(line), n, ui, mv, dc, *a, *b]
                if n < 30669:
                    start = row
                else:
                    events.append(["fg", *row])
                cells.clear()
            match = votes.search(line)
            if 30669 < n <= 30788 and match:
                events.append(["vote", *match.groups()])
        match = re.search(r"/power_supply/battery/temp value = (\d+)", line)
        if match:
            last_temp = (n, int(match[1]))
        if n in wired:
            level = re.search(r"/charger_thermal/wired_ctrl_limit value = (\d+)", line)
            if not level or not last_temp or not 0 < n - last_temp[0] <= 8:
                raise ValueError(f"missing paired wired level and temperature at logcat-all:{n}")
            events.append(["thermal", level[1], last_temp[1]])

with (args.capture / "perf/charging-current-now-60s.csv").open() as stream:
    for row in csv.DictReader(stream):
        events.append(["perf", row["level"], row["temp"], row["current_now"]])
with (args.capture / "perf/charging.csv").open() as stream:
    rows = list(csv.DictReader(stream))
    hours = (float(rows[-1]["elapsed_s"]) - float(rows[0]["elapsed_s"])) / 3600
    mean_ma = (int(rows[-1]["charge_counter"]) - int(rows[0]["charge_counter"])) / 1000 / hours
    events.append(["counter", round(mean_ma)])
subprocess.run([args.test_binary.resolve(), "--capture"], check=True, text=True,
               input="".join(" ".join(map(str, row)) + "\n" for row in events))
