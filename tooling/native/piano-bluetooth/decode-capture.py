#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Read timestamped HCI records and emit only link and audio diagnostics."""

import argparse
import collections
import datetime
import struct
import sys
from pathlib import Path

from bt_audio_capture import AudioCapture


commands = {
    0x0401: "Inquiry", 0x0402: "Inquiry Cancel", 0x0405: "Classic Create Connection",
    0x0406: "Disconnect", 0x0C03: "Reset", 0x2001: "LE Set Event Mask",
    0x200D: "LE Create Connection", 0x200E: "LE Create Connection Cancel",
    0x2013: "LE Connection Update", 0x2016: "LE Read Remote Features",
    0x2019: "LE Enable Encryption", 0x2022: "LE Set Data Length",
    0x2032: "LE Set PHY", 0x2043: "LE Extended Create Connection",
    0x2085: "LE Extended Create Connection v2",
}


def u16(data, offset):
    return struct.unpack_from("<H", data, offset)[0]


def handle(data, offset):
    return f"handle=0x{u16(data, offset) & 0xfff:03x}"


def requested(data, offset):
    low, high, latency, timeout = struct.unpack_from("<4H", data, offset)
    return f"interval_min_ms={low * 1.25:g} interval_max_ms={high * 1.25:g} latency={latency} supervision_timeout_ms={timeout * 10}"


def negotiated(data, offset):
    interval, latency, timeout = struct.unpack_from("<3H", data, offset)
    return f"interval_ms={interval * 1.25:g} latency={latency} supervision_timeout_ms={timeout * 10}"


def command(data):
    opcode = u16(data, 0)
    if opcode not in commands:
        return
    prefix = f"CMD 0x{opcode:04x} {commands[opcode]}"
    p = data[3:]
    if opcode == 0x2001 and len(p) == 8:
        yield f"{prefix} host_mask=0x{int.from_bytes(p, 'little'):016x}"
    elif opcode == 0x200D and len(p) >= 25:
        yield f"{prefix} {requested(p, 13)}"
    elif opcode in (0x2043, 0x2085) and len(p) >= (12 if opcode == 0x2085 else 10):
        offset = 12 if opcode == 0x2085 else 10
        phys = p[offset - 1]
        yield f"{prefix} initiating_phys=0x{phys:02x}"
        for bit in range(8):
            if phys & (1 << bit):
                if len(p) >= offset + 16:
                    yield f"  phy_bit={bit} {requested(p, offset + 4)}"
                offset += 16
    elif opcode == 0x2013 and len(p) >= 14:
        yield f"{prefix} {handle(p, 0)} {requested(p, 2)}"
    elif opcode == 0x0406 and len(p) >= 3:
        yield f"{prefix} {handle(p, 0)} reason=0x{p[2]:02x}"
    else:
        yield prefix


def event(code, p):
    if code in (0x0E, 0x0F) and len(p) >= 4:
        opcode = u16(p, 1 if code == 0x0E else 2)
        if opcode in commands:
            kind, status = ("Command Complete", p[3]) if code == 0x0E else ("Command Status", p[0])
            return f"{kind} 0x{opcode:04x} {commands[opcode]} status=0x{status:02x}"
    if code == 0x01 and p:
        return f"Inquiry Complete status=0x{p[0]:02x}"
    if code == 0x03 and len(p) >= 3:
        return f"Classic Connection Complete status=0x{p[0]:02x} {handle(p, 1)}"
    if code == 0x05 and len(p) >= 4:
        return f"Disconnection Complete status=0x{p[0]:02x} {handle(p, 1)} reason=0x{p[3]:02x}"
    if code in (0x06, 0x08, 0x0C, 0x30, 0x36, 0x59) and len(p) >= 3:
        names = {0x06: "Authentication Complete", 0x08: "Encryption Change",
                 0x0C: "Remote Version Complete", 0x30: "Encryption Key Refresh",
                 0x36: "Simple Pairing Complete", 0x59: "Encryption Change v2"}
        # Simple Pairing Complete contains an address at this offset, not a handle.
        link = "" if code == 0x36 else f" {handle(p, 1)}"
        enabled = f" enabled=0x{p[3]:02x}" if code in (0x08, 0x59) and len(p) >= 4 else ""
        return f"{names[code]} status=0x{p[0]:02x}{link}{enabled}"
    if code == 0x10 and p:
        return f"Hardware Error code=0x{p[0]:02x}"
    if code != 0x3E or not p:
        return
    sub = p[0]
    if sub in (0x01, 0x0A, 0x29) and len(p) >= 4:
        prefix = f"LE Connection Complete subevent=0x{sub:02x} status=0x{p[1]:02x}"
        offset = 12 if sub == 0x01 else 24
        if p[1] == 0 and len(p) >= offset + 6:
            return f"{prefix} {handle(p, 2)} role={p[4]} {negotiated(p, offset)}"
        return prefix
    if sub == 0x03 and len(p) >= 10:
        return f"LE Connection Update Complete status=0x{p[1]:02x} {handle(p, 2)} {negotiated(p, 4)}"
    if sub == 0x04 and len(p) >= 12:
        return (f"LE Remote Features Complete status=0x{p[1]:02x} {handle(p, 2)} "
                f"dle={int(bool(p[4] & 0x20))} phy_2m={int(bool(p[5] & 1))}")
    if sub == 0x07 and len(p) >= 11:
        tx_octets, tx_us, rx_octets, rx_us = struct.unpack_from("<4H", p, 3)
        return (f"LE Data Length Change {handle(p, 1)} tx_octets={tx_octets} tx_us={tx_us} "
                f"rx_octets={rx_octets} rx_us={rx_us}")
    if sub == 0x0C and len(p) >= 6:
        return f"LE PHY Update Complete status=0x{p[1]:02x} {handle(p, 2)} tx_phy={p[4]} rx_phy={p[5]}"
    if sub == 0x06 and len(p) >= 11:
        return f"LE Remote Connection Parameter Request {handle(p, 1)} {requested(p, 3)}"


def acl(kind, data, seen_acl):
    # A start fragment has an L2CAP header. Only report the first ATT/SMP packet per
    # direction and handle within this file, even if the payload spans fragments.
    if len(data) < 9 or (u16(data, 0) & 0x3000) == 0x1000:
        return
    proto = {4: "ATT", 6: "LE SMP"}.get(u16(data, 6))
    if proto:
        key = (kind, handle(data, 0), proto)
        if key not in seen_acl:
            seen_acl.add(key)
            return f'first {proto} direction={"host-to-controller" if kind == 2 else "controller-to-host"} {key[1]}'


# PacketLogger carries the HCI packet without its H4 indicator. BTSnoop link type
# 1002 carries a complete H4 packet and the direction in the record flags. Link type
# 2001 is the Linux monitor format btmon -w writes (a BlueZ peer's trace): the low
# 16 flag bits are the monitor opcode, the high 16 the controller index, and the data
# is the HCI packet without an indicator. Index notes and other opcodes are skipped.
PKLG_TYPES = {0: (1, 0), 1: (4, 1), 2: (2, 0), 3: (2, 1),
              8: (3, 0), 9: (3, 1), 12: (5, 0), 13: (5, 1)}
BTSNOOP_EPOCH_US = 0x00dcddb30f2f8000
MAX_RECORD = 4 * 1024 * 1024
HCI_HEADERS = {1: 3, 2: 4, 3: 3, 4: 2, 5: 4}
MONITOR_TYPES = {2: (1, 0), 3: (4, 1), 4: (2, 0), 5: (2, 1), 6: (3, 0), 7: (3, 1), 18: (5, 0), 19: (5, 1)}


class PartialTrace(ValueError):
    pass


def records(trace, capture_format, index=0):
    if capture_format == "pklg":
        while header := trace.read(13):
            if len(header) != 13:
                raise PartialTrace("trailing partial PacketLogger header")
            length, seconds, usec, kind = struct.unpack(">IIIB", header)
            if not 9 <= length <= MAX_RECORD or usec >= 1_000_000:
                raise PartialTrace("invalid PacketLogger record header")
            data = trace.read(length - 9)
            if len(data) != length - 9:
                raise PartialTrace("trailing partial PacketLogger record")
            if kind in PKLG_TYPES:
                packet_type, direction = PKLG_TYPES[kind]
                yield seconds * 1_000_000 + usec, packet_type, direction, data, 0, False
        return

    monitor = capture_format == "btsnoop-monitor"
    if trace.read(16) != struct.pack(">8sII", b"btsnoop\0", 1, 2001 if monitor else 1002):
        raise PartialTrace("expected BTSnoop version 1 link type 2001 (btmon monitor)" if monitor else
                           "expected BTSnoop version 1 link type 1002 (H4)")
    previous_drops = 0
    while header := trace.read(24):
        if len(header) != 24:
            raise PartialTrace("trailing partial BTSnoop header")
        original, length, flags, drops, stamp = struct.unpack(">IIIIQ", header)
        if not 0 <= length <= original <= MAX_RECORD or stamp < BTSNOOP_EPOCH_US:
            raise PartialTrace("invalid BTSnoop record header")
        stamp -= BTSNOOP_EPOCH_US
        if stamp // 1_000_000 > 0xffffffff:
            raise PartialTrace("BTSnoop timestamp out of range")
        data = trace.read(length)
        if len(data) != length:
            raise PartialTrace("trailing partial BTSnoop record")
        drop_delta = drops - previous_drops if drops >= previous_drops else drops
        previous_drops = drops
        if monitor:
            kind = MONITOR_TYPES.get(flags & 0xffff)
            if kind is None or flags >> 16 != index:
                continue
            yield stamp, kind[0], kind[1], data, drop_delta, length != original
            continue
        yield stamp, data[0] if data else 0, flags & 1, data[1:], drop_delta, length != original


def valid_hci(kind, direction, data):
    header = HCI_HEADERS.get(kind)
    if header is None or len(data) < header or (kind, direction) in ((1, 1), (4, 0)):
        return False
    length = (u16(data, 2) & 0x3fff if kind == 5 else
              u16(data, 2) if kind == 2 else data[header - 1])
    return len(data) == header + length


def timestamp(stamp):
    seconds, usec = divmod(stamp, 1_000_000)
    date = datetime.datetime.fromtimestamp(seconds, datetime.timezone.utc)
    return f"{date:%Y-%m-%dT%H:%M:%S}.{usec:06d}Z"


def decode(trace, capture_format, start, end, require_events, output=print, index=0):
    counts = collections.Counter()
    seen_acl = set()
    audio = AudioCapture(output)
    first = last = None
    valid = malformed = truncated = dropped = 0
    issue = None
    try:
        for stamp, kind, direction, data, drops, cut in records(trace, capture_format, index):
            seconds = stamp // 1_000_000
            if seconds > end or (seconds < start and first is not None):
                continue
            in_window = seconds >= start
            if in_window:
                if first is None:
                    audio.begin()
                first = seconds if first is None else min(first, seconds)
                last = seconds if last is None else max(last, seconds)
                dropped += drops
            if drops or cut:
                audio.capture_gap()
            if cut or not valid_hci(kind, direction, data):
                if not cut and not drops:
                    audio.capture_gap()
                if in_window:
                    truncated += int(cut)
                    malformed += int(not cut)
                continue
            audio.packet(stamp, kind, direction, data)
            if not in_window:
                continue
            valid += 1
            if kind == 1:
                for line in command(data):
                    output(f"{timestamp(stamp)} {line}")
            elif kind == 4:
                code, p = data[0], data[2:]
                key = f"0x{code:02x}" + (f"/0x{p[0]:02x}" if code == 0x3e and p else "")
                counts[key] += 1
                detail = event(code, p)
                if detail:
                    output(f"{timestamp(stamp)} EVT {key} {detail}")
                if code == 0x05 and len(p) >= 4 and p[0] == 0:
                    seen_acl = {entry for entry in seen_acl if entry[1] != handle(p, 1)}
            elif kind == 2:
                detail = acl(2 + direction, data, seen_acl)
                if detail:
                    output(f"{timestamp(stamp)} {detail}")
    except PartialTrace as error:
        issue = str(error)

    audio.finish()
    if first is not None:
        output(f"record_window_utc_epoch={first}..{last}")
    if audio.window_start is not None:
        output(f"audio_time_origin_utc={timestamp(audio.window_start)}")
    output(f"hci_event_count={sum(counts.values())}")
    for key, count in sorted(counts.items()):
        output(f"hci_event={key} count={count}")
    output(f"hci_records={valid} malformed_hci={malformed} truncated_hci={truncated} capture_drops={dropped}")
    if issue:
        output(f"partial_trace={issue}")
        return 3
    if require_events and not counts:
        output("coverage=no HCI event records in the marked window")
        return 4
    if not valid:
        output("coverage=no valid HCI records in the marked window")
        return 4
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("capture", nargs="?", type=Path, help="capture file (default: stdin)")
    parser.add_argument("--format", choices=("pklg", "btsnoop-h4", "btsnoop-monitor"), default="pklg",
                        help="btsnoop-monitor: a btmon -w trace (BTSnoop link type 2001)")
    parser.add_argument("--index", type=int, default=0, help="btsnoop-monitor: the controller index (hciN)")
    parser.add_argument("--start", type=int, default=0, help="first included UTC epoch second")
    parser.add_argument("--end", type=int, default=0xffffffff, help="last included UTC epoch second")
    parser.add_argument("--require-events", action="store_true", help="require in-window HCI event coverage")
    args = parser.parse_args()
    if not 0 <= args.start <= args.end <= 0xffffffff:
        parser.error("expected an ordered UTC epoch window")
    if not 0 <= args.index <= 0xffff:
        parser.error("expected a controller index 0..65535")
    options = (args.format, args.start, args.end, args.require_events)
    try:
        if args.capture is None:
            return decode(sys.stdin.buffer, *options, index=args.index)
        with args.capture.open("rb") as trace:
            return decode(trace, *options, index=args.index)
    except OSError:
        print("capture input/output error", file=sys.stderr)
        return 3


if __name__ == "__main__":
    sys.exit(main())
