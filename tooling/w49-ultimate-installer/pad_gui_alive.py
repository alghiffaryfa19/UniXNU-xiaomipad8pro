"""Score the WindowServer, display, crash, Metal log and trust evidence of one boot."""

from dataclasses import dataclass, field
import json
from pathlib import Path
import re
import shlex
import struct
import subprocess
from subprocess import SubprocessError
import sys
from time import monotonic, sleep

from pad_userland_gate import ADRENO_FRAMEWORKS, CDHASH

GUI_TIMEOUT = 180
GUI_GRACE = 120
STABLE_SECONDS = 60
FRAME_INTERVAL = 10
# A dark lock screen composes no frames until input arrives. A one-pixel pointer
# nudge (out and back) plus one shift keystroke wakes the panel: pad2 (2026-12-07)
# stayed dark on a pointer nudge alone, while a keystroke woke it.
WAKE_MOTIONS = (("1", "0"), ("-1", "0"))
WAKE_KEYS = ("shift",)
WAKE_TIMEOUT = 20
# Panel gates hold the display with caffeinate (-d blocks display sleep, -u asserts user activity)
# for the gate budget plus a margin; the explicit kill when the gate ends is what stops it early.
PANEL_HOLD_SECONDS = 120
CRYPTEX_METAL = ADRENO_FRAMEWORKS[1] + "NativeAdrenoMetal"
METAL_ERRORS = ("No suitable Metal devices", "Metal device initially absent")


class GuiDead(ValueError):
    pass


class GuiUnverified(ValueError):
    pass


@dataclass(frozen=True)
class BootIdentity:
    session: str
    # Keep the observed epoch for crash and process timestamps. The UUID
    # identifies the boot even if its wall-clock time is corrected later.
    epoch: int = field(compare=False)


# Successful probes report observed failures on stdout and collection errors on stderr.
GUI_PROBE = r"""
#!/bin/sh
set -eu
export LC_ALL=C
emit() { printf 'PIANO_GUI\t%s\t%s\n' "$1" "$2"; }
fail() { emit ERROR "$1" >&2; exit 1; }
dead() { emit DEAD "$1"; exit 0; }
expected_session=$2
boot=$3
check_boot() {
    session=$(/usr/sbin/sysctl -n kern.bootsessionuuid) || fail 'cannot read macOS boot session UUID'
    [ -n "$session" ] || fail 'empty macOS boot session UUID'
    [ "$session" = "$expected_session" ] ||
        fail "macOS SSH boot session changed (expected $expected_session, observed $session)"
}
windowserver() {
    if pid=$(/usr/bin/pgrep -x WindowServer); then
        case "$pid" in ''|*[!0-9]*) fail 'ambiguous WindowServer PID';; esac
        state=$(/bin/ps -p "$pid" -o state= -o lstart=) || fail 'cannot read WindowServer process state'
        read -r status lstart <<EOF
$state
EOF
        case "$status" in '') fail 'empty WindowServer process state';; Z*|X*) return 0;; esac
        started=$(/bin/date -j -f '%a %b %e %T %Y' "$lstart" +%s) ||
            fail 'cannot read WindowServer start time'
        printf '%s %s\n' "$pid" "$started"
    elif [ "$?" -ne 1 ]; then
        fail 'cannot enumerate WindowServer'
    fi
}
scanout() {
    # The ring records each new surface after the DPU observes its latch.
    header=$(/usr/sbin/sysctl -b machdep.piano_dpu_flip_ring 2>/dev/null |
        /usr/bin/od -An -v -N 40 -tx1 | /usr/bin/tr -d ' \n')
    [ -z "$header" ] || emit FLIP_RING "$header"
    # The DPU report counts latched flips. GOP's "shown" total counts base
    # changes, so for the copy path also require completed writes to the panel.
    messages=$(/sbin/dmesg) || return 0
    printf '%s\n' "$messages" | /usr/bin/awk '
        match($0, /PianoDpu: flips: [0-9]+ in the last [0-9]+ s \([0-9]+ in all:/) {
            total = substr($0, RSTART, RLENGTH)
            sub(/^.* \(/, "", total)
            sub(/ in all:$/, "", total)
            flips = total
        }
        match($0, /NativeGopDisplay: damage: [0-9]+ of /) {
            split(substr($0, RSTART, RLENGTH), fields, " ")
            damage = fields[3] + 0
        }
        match($0, /NativeGopDisplay: [0-9]+ swaps submitted, [0-9]+ shown, [0-9]+ dropped,[^;]*; [0-9]+ copies mean /) {
            row = substr($0, RSTART, RLENGTH)
            n = split(row, fields, " ")
            shown = fields[5]
            copied = (damage > 0 || fields[n - 2] + 0 > 0) ? 1 : 0
            damage = 0
        }
        END {
            if (flips != "") printf "PIANO_GUI\tFLIPS\t%s\n", flips
            if (shown != "") printf "PIANO_GUI\tSWAPS\t%s %d\n", shown, copied
        }'
}
check_reports() {
    cutoff=${1:-}
    dir=/Library/Logs/DiagnosticReports
    [ -d "$dir" ] && [ -r "$dir" ] && [ -x "$dir" ] || fail 'cannot read WindowServer crash reports'
    for report in "$dir"/WindowServer-*.ips "$dir"/WindowServer_*.ips; do
        [ -e "$report" ] || continue
        birth=$(/usr/bin/stat -f %B "$report") || fail 'cannot date a WindowServer crash report'
        case "$birth" in ''|0|*[!0-9]*) fail 'missing WindowServer crash report creation time';; esac
        [ "$birth" -ge "$boot" ] || continue
        if [ -z "$cutoff" ]; then
            dead "new WindowServer crash report ${report##*/}"
        elif [ "$birth" -le "$cutoff" ]; then
            emit REPORT "${report##*/}"
        fi
    done
}

check_boot
if [ "$1" = reports ]; then
    check_reports "$4"
    check_boot
    emit REPORTS complete
    exit 0
fi
[ "$1" = panel ] || check_reports
case "$1" in
sample|panel)
    ws=$(windowserver) || exit 1
    dpu=$(/usr/sbin/sysctl -n machdep.piano_dpu_idle_state) || dpu=-
    emit WS "${ws:--}"
    emit DPU "$dpu"
    scanout
    check_boot
    ;;
final)
    pid=$4
    started=$5
    metal=$6
    want="$pid $started"
    ws=$(windowserver) || exit 1
    [ "$ws" = "$want" ] || dead 'WindowServer changed before Metal verification'
    # A new regular file lets codesign inspect the actual Cryptex bytes even
    # when the filesystem view cannot provide signing information itself.
    tmp=$(/usr/bin/mktemp -d /private/var/tmp/pad-gui-alive.XXXXXXXX) ||
        fail 'cannot allocate space to read the live NativeAdrenoMetal CDHash'
    trap '/bin/rm -rf "$tmp"' EXIT
    trap 'exit 1' HUP INT TERM
    code="$tmp/NativeAdrenoMetal"
    /bin/cat "$metal" > "$code" || fail 'cannot read NativeAdrenoMetal in the Cryptex view'
    detail=$(/usr/bin/codesign -dvvv --arch arm64e "$code" 2>&1) ||
        fail 'cannot read the live NativeAdrenoMetal arm64e CDHash'
    /usr/bin/cmp -s "$metal" "$code" || fail 'NativeAdrenoMetal Cryptex bytes changed during verification'
    cdhash=$(printf '%s\n' "$detail" | /usr/bin/sed -n 's/^CDHash=//p')
    prefix='process == "WindowServer"'
    absent='eventMessage CONTAINS[c] "No suitable Metal devices" OR eventMessage CONTAINS[c] "Metal device initially absent"'
    events=$(/usr/bin/log show --style ndjson --no-pager --info --debug --start "@$started" \
        --predicate "$prefix AND processIdentifier == $pid AND ($absent)") ||
        fail 'cannot query the current WindowServer Metal log'
    check_boot
    check_reports
    ws=$(windowserver) || exit 1
    [ "$ws" = "$want" ] || dead 'WindowServer changed during Metal verification'
    printf '%s\n' "$events" | while IFS= read -r event; do emit LOG "$event"; done
    emit CDHASH "$cdhash"
    ;;
*) exit 2;;
esac
"""


def probe(run, log, deadline, mode, boot, *args):
    remaining = deadline - monotonic()
    if remaining <= 0:
        raise GuiUnverified("GUI evidence deadline expired before the probe could start")
    command = shlex.join(["/bin/sh", "-c", GUI_PROBE, "pad-gui-alive", mode,
                          boot.session, str(boot.epoch), *map(str, args)])
    with log.open("a") as handle:
        print(f"\n[sudo GUI probe {mode}] /usr/bin/sudo -S -p '' {command}", file=handle)
    try:
        result = run.remote(command, log, timeout=min(25, remaining), sudo=True, gui_probe=True)
    except (OSError, SubprocessError) as error:
        with log.open("a") as handle:
            print(f"[probe exit unavailable]\n[stdout]\n[stderr]\n{error}", file=handle)
        raise GuiUnverified(f"could not run {mode} probe: {error}") from error
    if result.returncode:
        raise GuiUnverified(f"cannot collect {mode} evidence over root SSH (exit {result.returncode})")
    fields = {}
    for line in (result.stdout or "").splitlines():
        parts = line.split("\t", 2)
        if len(parts) == 3 and parts[0] == "PIANO_GUI":
            _, key, value = parts
            fields.setdefault(key, []).append(value)
    if not fields or "ERROR" in fields:
        raise GuiUnverified(f"{mode} probe returned no usable GUI evidence")
    if set(fields) == {"DEAD"} and len(fields["DEAD"]) == 1 and fields["DEAD"][0]:
        raise GuiDead(fields["DEAD"][0])
    return fields


def pre_deploy_reports(run, boot, cutoff, log):
    if cutoff is None or cutoff < boot.epoch:
        raise GuiUnverified("no valid deployment verification timestamp")
    fields = probe(run, log, monotonic() + 25, "reports", boot, cutoff)
    if fields.get("REPORTS") != ["complete"] or set(fields) - {"REPORTS", "REPORT"}:
        raise GuiUnverified("incomplete WindowServer crash report listing")
    return fields.get("REPORT", [])


def wake_panel(run, log):
    """Send a net-zero pointer nudge and one shift keystroke through the tablet's USB HID input port."""
    device = getattr(getattr(run, "args", None), "input_device", None)
    repo = getattr(run, "repo", None)
    if not device or repo is None:
        return False
    helper = Path(repo) / "tooling/native/piano-input.py"
    try:
        if not helper.is_file():
            raise OSError(f"missing {helper}")
        for dx, dy in WAKE_MOTIONS:
            # The helper's replies can echo input data. Discard both streams.
            subprocess.run([sys.executable, "-B", str(helper), "--device", device, "move", dx, dy],
                           stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                           cwd=repo, timeout=WAKE_TIMEOUT, check=True)
        for key in WAKE_KEYS:
            subprocess.run([sys.executable, "-B", str(helper), "--device", device, "key", key],
                           stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                           cwd=repo, timeout=WAKE_TIMEOUT, check=True)
    except (OSError, SubprocessError) as error:
        with log.open("a") as handle:
            print(f"[panel wake unavailable: {type(error).__name__}]", file=handle)
        return False
    with log.open("a") as handle:
        print("[panel wake] pointer nudge and shift keystroke sent before the next frame sample", file=handle)
    return True


def hold_display_on(run, log, seconds):
    """Start a time-bounded display hold on the tablet over SSH; returns its PID, or None."""
    command = (f"/usr/bin/nohup /usr/bin/caffeinate -d -u -t {int(seconds)} "
               "</dev/null >/dev/null 2>&1 & echo $!")
    try:
        result = run.remote(command, log, timeout=15)
        pid = re.fullmatch(r"[1-9][0-9]*", (result.stdout or "").strip())
        code = result.returncode
    except (OSError, SubprocessError) as error:
        pid, code = None, type(error).__name__
    with log.open("a") as handle:
        if pid:
            print(f"[panel hold] caffeinate -d -u -t {int(seconds)} running as PID {pid.group()}", file=handle)
        else:
            print(f"[panel hold] display hold unavailable over SSH (exit {code})", file=handle)
    return int(pid.group()) if pid else None


def release_display_on(run, log, pid):
    """End the gate's display hold: stop the caffeinate this gate started, leaving the keep-awake one alone."""
    if pid is None:
        return
    try:
        stopped = not run.remote(f"/bin/kill {pid} 2>/dev/null; /bin/true", log, timeout=15).returncode
    except (OSError, SubprocessError):
        stopped = False
    with log.open("a") as handle:
        print(f"[panel hold] caffeinate {pid} {'released' if stopped else 'could not be stopped'}", file=handle)


class PanelWaker:
    """Wake a dark panel when the frame counters stop, at most once per frame interval."""

    def __init__(self, run, log):
        self.run, self.log, self.last = run, log, None
        self.sent = 0

    def stalled(self):
        now = monotonic()
        if self.last is not None and now - self.last < FRAME_INTERVAL:
            return
        self.last = now
        if wake_panel(self.run, self.log):
            self.sent += 1


def scanout_counters(result):
    ring = result.get("FLIP_RING", [])
    flips, swaps = result.get("FLIPS", []), result.get("SWAPS", [])
    counters = {}
    if ring:
        if len(ring) != 1 or not re.fullmatch(r"[0-9a-f]{80}", ring[0]):
            raise GuiUnverified("incomplete PianoDpu flip ring header")
        magic, version, header, entry, capacity, count, first, total = struct.unpack("<6I2Q", bytes.fromhex(ring[0]))
        if (magic, version, header, entry) != (0x31524650, 1, 56, 32) or count > capacity or first + count != total:
            raise GuiUnverified("invalid PianoDpu flip ring header")
        counters["PianoDpu flip ring"] = (total, True)
    elif flips:
        if len(flips) != 1 or not re.fullmatch(r"[0-9]{1,20}", flips[0]):
            raise GuiUnverified("invalid PianoDpu flip total")
        counters["PianoDpu flips"] = (int(flips[0]), True)
    if swaps:
        if len(swaps) != 1 or not re.fullmatch(r"[0-9]{1,20} [01]", swaps[0]):
            raise GuiUnverified("invalid NativeGopDisplay swap total")
        shown, copied = map(int, swaps[0].split())
        counters["NativeGopDisplay swaps"] = (shown, bool(copied))
    return counters


def frame_progress(previous, counters):
    progress = None
    for name, (total, shown) in counters.items():
        before = previous.get(name)
        if progress is None and shown and before is not None and total > before:
            progress = f"{name} {before} to {total}"
        previous[name] = total
    return progress


def verify_metal(run, log, deadline, boot, ws, cache):
    result = probe(run, log, deadline, "final", boot, *ws, CRYPTEX_METAL)
    try:
        events = [json.loads(line) for line in result.get("LOG", [])]
        if not events or events[-1] != {"count": len(events) - 1, "finished": 1}:
            raise ValueError
        for event in events[:-1]:
            message = event["eventMessage"]
            for phrase in METAL_ERRORS:
                if phrase.casefold() in message.casefold():
                    raise GuiDead(f"WindowServer PID {ws[0]} logged {message}")
            raise ValueError
    except GuiDead:
        raise
    except (KeyError, TypeError, ValueError, AttributeError):
        raise GuiUnverified("incomplete or invalid WindowServer Metal log evidence") from None
    hashes = result.get("CDHASH", [])
    if len(hashes) != 1 or not CDHASH.fullmatch(hashes[0].lower()):
        raise GuiUnverified("cannot read the live NativeAdrenoMetal arm64e CDHash")
    cdhash = hashes[0].lower()
    if cdhash not in cache:
        raise GuiUnverified(f"NativeAdrenoMetal CDHash {cdhash} is absent from the ESP trust cache")
    return cdhash


def sample_windowserver(run, log, deadline, boot, *, mode="sample"):
    result = probe(run, log, deadline, mode, boot)
    rows, states = result.get("WS", []), result.get("DPU", [])
    if len(rows) != 1 or len(states) != 1:
        raise GuiUnverified("incomplete WindowServer or DPU sample")
    if rows[0] == "-":
        return None, {}
    if not re.fullmatch(r"[1-9][0-9]* [1-9][0-9]*", rows[0]):
        raise GuiUnverified("invalid WindowServer PID or start time")
    ws = tuple(map(int, rows[0].split()))
    if ws[1] < boot.epoch:
        raise GuiUnverified("WindowServer start time precedes the current boot")
    return ws, scanout_counters(result)


def verify_panel_scanout(run, boot, log):
    # The deployment boot can have pre-deploy crashes, but its panel probe
    # still needs one continuous WindowServer and fresh scanout evidence.
    deadline = monotonic() + 80  # Allow the periodic DPU report to roll over.
    hold = hold_display_on(run, log, PANEL_HOLD_SECONDS)
    try:
        expected_ws, previous = None, {}
        waker = PanelWaker(run, log)
        waker.stalled()  # A dark panel composes no frames until a keystroke arrives; wake before the first sample.
        while monotonic() < deadline:
            ws, counters = sample_windowserver(run, log, deadline, boot, mode="panel")
            if ws is None or (expected_ws is not None and ws != expected_ws):
                raise GuiUnverified("WindowServer missing or changed during panel verification")
            expected_ws = ws
            sampled = bool(previous)
            if evidence := frame_progress(previous, counters):
                run.log(f"Panel scanout verified: {evidence}" + (" after a panel wake" if waker.sent else ""))
                return
            if sampled:
                waker.stalled()
            sleep(max(0, min(FRAME_INTERVAL, deadline - monotonic())))
        raise GuiUnverified("panel frame counters did not advance")
    finally:
        release_display_on(run, log, hold)


def verify_gui_alive(run, boot, cache, log, deadline, *, check_boot=None):
    """Require all GUI evidence, with extra time when a probe cannot verify it."""
    grace_deadline = deadline + GUI_GRACE
    if monotonic() >= deadline:
        deadline = grace_deadline
    expected_ws, stable_since = None, None
    previous_counters = {}
    frame_evidence = None
    metal_checked = False
    observed_absence = False
    reason = "no GUI probe could complete"
    backoff = 2
    waker = PanelWaker(run, log)
    while monotonic() < deadline:
        if check_boot is not None:
            check_boot()
        interval = FRAME_INTERVAL
        try:
            ws, counters = sample_windowserver(run, log, deadline, boot)
            now = monotonic()
            observed_absence = ws is None
            if ws is None:
                reason = "WindowServer is missing"
                if expected_ws is not None:
                    raise GuiDead(f"{reason} after observing PID {expected_ws[0]}")
            elif expected_ws is not None and ws != expected_ws:
                raise GuiDead(f"WindowServer changed from PID {expected_ws[0]} started at {expected_ws[1]} "
                              f"to PID {ws[0]} started at {ws[1]}")
            else:
                if expected_ws is None:
                    expected_ws, stable_since = ws, now
                    if now + STABLE_SECONDS >= deadline:
                        deadline = grace_deadline
                    reason = f"insufficient samples to verify WindowServer PID {ws[0]} for {STABLE_SECONDS} s"
                sampled = bool(previous_counters)
                frame_evidence = frame_progress(previous_counters, counters) or frame_evidence
                if not frame_evidence and sampled and counters:
                    waker.stalled()
                if now - stable_since >= STABLE_SECONDS:
                    if frame_evidence or not metal_checked:
                        cdhash = verify_metal(run, log, deadline, boot, ws, cache)
                        metal_checked = True
                    if frame_evidence:
                        woke = f" after {waker.sent} panel wake(s)" if waker.sent else ""
                        run.log(f"GUI verified: WindowServer PID {ws[0]} stable for {now - stable_since:.0f} s, "
                                f"{frame_evidence}{woke}, no new crash reports or Metal errors, "
                                f"NativeAdrenoMetal CDHash {cdhash} in ESP")
                        return
                    reason = ("panel frame counters did not advance" if previous_counters
                              else "panel frame counters unavailable")
            backoff = 2
        except GuiUnverified as error:
            observed_absence = False
            reason = str(error)
            deadline = grace_deadline
            interval = backoff
            backoff = min(2 * backoff, FRAME_INTERVAL)
            with log.open("a") as handle:
                print(f"[unknown] {reason}", file=handle)
        pause = min(interval, deadline - monotonic())
        if pause > 0:
            sleep(pause)
    window = GUI_TIMEOUT + (GUI_GRACE if deadline == grace_deadline else 0)
    if observed_absence:
        raise GuiDead(f"{reason} within {window} s of SSH readiness")
    raise GuiUnverified(f"{reason} within {window} s of SSH readiness. See {log}")
