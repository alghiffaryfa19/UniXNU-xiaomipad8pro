# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Passive HCI capability, audio transport and cadence observations."""

import struct
from collections import Counter
from dataclasses import dataclass, field

from bt_audio_l2cap import Cadence, DIRECTION, Profiles, u16

READ_COMMANDS = 0x1002
READ_FEATURES = 0x1003
READ_EXT_FEATURES = 0x1004
READ_BUFFER_SIZE = 0x1005
SYNC_SETUP = {0x0428: ("Setup Synchronous Connection", 17, 2),
              0x0429: ("Accept Synchronous Connection", 21, 6),
              0x043d: ("Enhanced Setup Synchronous Connection", 59, 2),
              0x043e: ("Enhanced Accept Synchronous Connection", 63, 6)}
COMMANDS = {0x0c01: ("Set Event Mask", 8),
            0x0c25: ("Read Voice Setting", 0), 0x0c26: ("Write Voice Setting", 2),
            0x0c2e: ("Read Synchronous Flow Control Enable", 0),
            0x0c2f: ("Write Synchronous Flow Control Enable", 1),
            0x0c31: ("Set Controller To Host Flow Control", 1), 0x0c33: ("Host Buffer Size", 7),
            0x0c5a: ("Read Default Erroneous Data Reporting", 0),
            0x0c5b: ("Write Default Erroneous Data Reporting", 1),
            READ_COMMANDS: ("Read Local Supported Commands", 0),
            READ_FEATURES: ("Read Local Supported Features", 0),
            READ_EXT_FEATURES: ("Read Local Extended Features", 1),
            READ_BUFFER_SIZE: ("Read Buffer Size", 0)}
COMMANDS.update({opcode: (name, size) for opcode, (name, size, _) in SYNC_SETUP.items()})

# Core, Vol 2 Part C, feature mask pages 0–2. Bit 37 is the legacy
# BR/EDR Not Supported flag. Page 1 describes host support.
FEATURES = {
    0: {0: "acl_3_slot", 1: "acl_5_slot", 2: "encryption", 11: "sco", 12: "hv2", 13: "hv3",
        14: "ulaw", 15: "alaw", 16: "cvsd", 19: "transparent_sync", 25: "edr_acl_2m",
        26: "edr_acl_3m", 31: "esco_ev3", 32: "esco_ev4", 33: "esco_ev5",
        37: "legacy_no_bredr", 38: "le_controller", 39: "edr_acl_3_slot", 40: "edr_acl_5_slot",
        45: "edr_esco_2m", 46: "edr_esco_3m", 47: "edr_esco_3_slot",
        49: "simultaneous_le_bredr_controller", 51: "ssp_controller",
        53: "erroneous_data_reporting", 54: "nonflushable_acl", 63: "extended_features"},
    1: {0: "ssp_host", 1: "le_host", 3: "secure_connections_host"},
    2: {8: "secure_connections_controller", 9: "ping"},
}
SUPPORTED_COMMANDS = {
    46: "set_event_mask", 74: "read_voice_setting", 75: "write_voice_setting",
    83: "read_sync_flow", 84: "write_sync_flow", 85: "controller_to_host_flow",
    86: "host_buffer_size", 87: "host_completed_packets", 117: "read_features",
    118: "read_extended_features", 119: "read_buffer_size", 131: "setup_sync",
    132: "accept_sync", 146: "read_erroneous_data_reporting", 147: "write_erroneous_data_reporting",
    235: "enhanced_setup_sync", 236: "enhanced_accept_sync",
}
COMPLETE_LENGTH = {READ_COMMANDS: 65, READ_FEATURES: 9, READ_EXT_FEATURES: 11, READ_BUFFER_SIZE: 8,
                   0x0c25: 3, 0x0c2e: 2, 0x0c5a: 2}
VOICE_AIR = ("CVSD", "u-law", "A-law", "transparent")
EVENT_AIR = ("u-law", "A-law", "CVSD", "transparent")
SCO_STATUS = ("good", "possibly_invalid", "no_data", "partially_lost")
H2_SEQUENCE = {0x08: 0, 0x38: 1, 0xc8: 2, 0xf8: 3}


def bit_fields(mask, names):
    return " ".join(f"{name}={int(bool(mask & (1 << bit)))}" for bit, name in names.items())


def hci_handle(p, offset=0):
    return u16(p, offset) & 0xfff


def voice_setting(setting):
    return (f"voice_setting=0x{setting:04x} air_coding={VOICE_AIR[setting & 3]} "
            f"input_coding={(setting >> 8) & 3} input_data_format={(setting >> 6) & 3} "
            f"input_sample_bits={16 if setting & 0x20 else 8} linear_pcm_bit_pos={(setting >> 2) & 7}")


def buffer_info(p):
    acl_len, sco_len, acl_total, sco_total = struct.unpack("<HBHH", p)
    return f"acl_length={acl_len} sco_length={sco_len} acl_total={acl_total} sco_total={sco_total}"


def feature_info(p, extended):
    page = p[0] if extended else 0
    mask = int.from_bytes(p[2:] if extended else p, "little")
    fields = f"page={page} mask=0x{mask:016x}"
    if extended:
        fields += f" max_page={p[1]}"
    if page == 0:
        classic = sum(1 << bit for bit in FEATURES[0] if bit not in (37, 38, 49, 63))
        bredr = "0" if mask & (1 << 37) else "1" if mask & classic else "unknown"
        fields += f" bredr={bredr}"
    known = bit_fields(mask, FEATURES.get(page, {}))
    return fields + (f" {known}" if known else "")


@dataclass
class Synchronous:
    interval_us: int
    rx_length: int
    tx_length: int
    air_mode: int


@dataclass
class ScoTraffic:
    cadence: Cadence = field(default_factory=Cadence)
    counters: Counter = field(default_factory=Counter)
    h2_tail: bytes = b""
    h2_previous: int = None
    previous_aligned: bool = False

    def discontinuity(self):
        self.cadence.previous = self.h2_previous = None
        self.h2_tail = b""
        self.previous_aligned = False

    def msbc(self, p, status, transparent):
        if status or transparent is False:
            self.h2_tail = b""
            return
        data = self.h2_tail + p
        offset = 0
        while offset + 60 <= len(data):
            if (data[offset] == 1 and data[offset + 1] in H2_SEQUENCE
                    and data[offset + 2:offset + 5] == b"\xad\x00\x00"):
                seq = H2_SEQUENCE[data[offset + 1]]
                self.counters["msbc_h2_frames"] += 1
                if self.h2_previous is not None:
                    self.counters["msbc_h2_discontinuities"] += (seq - self.h2_previous) % 4 != 1
                self.h2_previous = seq
                offset += 60
            elif transparent:
                offset += 1
            else:
                break  # Without link context, require an H2 header aligned to an HCI packet.
        self.h2_tail = data[offset:] if transparent else b""


class Credits:
    """Observed HCI packet-mode ledger. Disconnection implicitly returns credits."""

    def __init__(self):
        self.pending = {}
        self.kind = {}
        self.totals = Counter()
        self.peak = Counter()
        self.counters = Counter()
        self.activity = {}

    def identify(self, handle, kind):
        previous = self.kind.get(handle)
        if previous is not None and previous != kind:
            self.forget(handle)
        self.kind[handle] = kind

    def send(self, handle, kind, observe, track=True):
        self.identify(handle, kind)
        if track:
            self.pending[handle] = self.pending.get(handle, 0) + 1
            self.totals[kind] += 1
        if observe:
            self.counters[f"{kind}_tx"] += 1
            self.peak[kind] = max(self.peak[kind], self.totals[kind])
            activity = self.activity.setdefault(handle, Counter())
            activity["tx"] += 1
            activity["peak"] = max(activity["peak"], self.pending.get(handle, 0))

    def completed(self, handle, count, observe):
        kind = self.kind.get(handle, "unknown")
        outstanding = self.pending.get(handle, 0)
        matched = min(outstanding, count)
        if matched:
            self.pending[handle] = outstanding - matched
            self.totals[kind] -= matched
        if observe:
            self.counters[f"{kind}_completed"] += count
            self.counters["unmatched_completed"] += count - matched
            activity = self.activity.setdefault(handle, Counter())
            activity["completed"] += count
            activity["peak"] = max(activity["peak"], outstanding)

    def summary(self, handle):
        activity = self.activity.pop(handle, None)
        if activity:
            kind = self.kind.get(handle, "unknown")
            return (f"credits handle=0x{handle:03x} kind={kind} observed_tx={activity['tx']} "
                    f"completed={activity['completed']} observed_outstanding={self.pending.get(handle, 0)} "
                    f"observed_peak={activity['peak']}")

    def forget(self, handle):
        kind = self.kind.pop(handle, None)
        count = self.pending.pop(handle, 0)
        if kind:
            self.totals[kind] -= count

    def gap(self):
        self.pending.clear()
        self.totals.clear()


class AudioCapture:
    def __init__(self, output):
        self.output = output
        self.observe = False
        self.faults = Counter()
        self.before_window = {}
        self.controller_buffers = None
        self.sync_flow = None
        self.pending_settings = {}
        self.sync = {}
        self.sco = {}
        self.iso = {}
        self.iso_fragments = {}
        self.iso_counts = {}
        self.credits = Credits()
        self.profiles = Profiles(self.report, self.fault)
        self.stamp = 0
        self.window_start = None

    def begin(self):
        self.observe = True
        self.credits.peak.update(self.credits.totals)
        for line in self.before_window.values():
            self.output(f"audio before_window {line}")
        self.before_window.clear()

    def report(self, line):
        if self.observe:
            offset = (self.stamp - self.window_start) / 1_000_000
            self.output(f"audio t={offset:.6f}s {line}")

    def fault(self, name):
        if self.observe:
            self.faults[name] += 1

    def capture_gap(self):
        self.profiles.gap()
        self.pending_settings.clear()
        self.credits.gap()
        self.iso_fragments.clear()
        for traffic in self.sco.values():
            traffic.discontinuity()
        for cadence in self.iso.values():
            cadence.previous = None

    def packet(self, stamp, kind, direction, data):
        self.stamp = stamp
        if self.observe and self.window_start is None:
            self.window_start = stamp
        if kind == 1:
            self.command(u16(data), data[3:])
        elif kind == 4:
            self.event(data[0], data[2:])
        else:
            header = u16(data)
            handle = header & 0xfff
            if handle > 0xeff:
                self.fault("reserved_handle")
                return
            if kind == 2:
                pool = "le_acl" if self.credits.kind.get(handle) == "le_acl" else "acl"
                if not direction:
                    self.credits.send(handle, pool, self.observe)
                if pool == "acl" and not header & 0xc000:  # BR/EDR point-to-point.
                    self.profiles.acl(handle, direction, (header >> 12) & 3, stamp, data[4:], self.observe)
            elif kind == 3:
                self.sco_packet(handle, direction, header, data[3:])
            elif kind == 5:
                self.iso_packet(handle, direction, header, data[4:])

    def command(self, opcode, p):
        if opcode not in COMMANDS:
            return
        name, length = COMMANDS[opcode]
        if len(p) != length:
            self.pending_settings.pop(opcode, None)
            self.fault("command_length")
            return
        details = ""
        if opcode == 0x0c01:
            mask = int.from_bytes(p, "little")
            details = f" mask=0x{mask:016x} " + bit_fields(mask, {18: "completed_packets", 25: "overflow",
                                                                 43: "sync_complete", 44: "sync_changed"})
        elif opcode == 0x0c26:
            details = " " + voice_setting(u16(p))
        elif opcode in (0x0c2f, 0x0c31, 0x0c5b):
            details = f" mode={p[0]}"
        elif opcode == 0x0c33:
            details = " " + buffer_info(p)
        elif opcode == READ_EXT_FEATURES:
            details = f" page={p[0]}"
        elif opcode in SYNC_SETUP:
            details = self.sync_setup(opcode, p)
        if opcode in (0x0c01, 0x0c26, 0x0c2f, 0x0c31, 0x0c33, 0x0c5b):
            self.pending_settings[opcode] = (p, details)
        self.report(f"CMD 0x{opcode:04x} {name}{details}")

    @staticmethod
    def sync_setup(opcode, p):
        _, _, offset = SYNC_SETUP[opcode]
        handle = f" handle=0x{hci_handle(p):03x}" if offset == 2 else ""
        tx, rx = struct.unpack_from("<II", p, offset)
        prefix = f"{handle} tx_bandwidth_Bps={tx} rx_bandwidth_Bps={rx}"
        if opcode < 0x043d:
            latency, voice, effort, packet_types = struct.unpack_from("<HHBH", p, offset + 8)
            details = voice_setting(voice)
        else:
            latency, packet_types, effort = struct.unpack_from("<HHB", p, offset + 52)
            input_bw, output_bw = struct.unpack_from("<II", p, offset + 22)
            details = (f"tx_coding=0x{p[offset + 8]:02x} rx_coding=0x{p[offset + 13]:02x} "
                       f"tx_codec_frame_bytes={u16(p, offset + 18)} rx_codec_frame_bytes={u16(p, offset + 20)} "
                       f"input_bandwidth_Bps={input_bw} output_bandwidth_Bps={output_bw} "
                       f"input_coding=0x{p[offset + 30]:02x} output_coding=0x{p[offset + 35]:02x} "
                       f"input_data_path=0x{p[offset + 48]:02x} output_data_path=0x{p[offset + 49]:02x}")
        return (f"{prefix} max_latency_ms={latency} retransmission_effort={effort} "
                f"packet_types=0x{packet_types:04x} {details}")

    def capability(self, key, line):
        if not self.observe:
            self.before_window[key] = line
        self.report(line)

    def command_complete(self, opcode, p):
        if opcode == 0x0c03 and p == b"\0":
            self.reset()
        if opcode not in COMMANDS:
            return
        if not p:
            self.fault("command_complete_length")
            return
        name = COMMANDS[opcode][0]
        prefix = f"Command Complete 0x{opcode:04x} {name} status=0x{p[0]:02x}"
        params, requested = self.pending_settings.pop(opcode, (b"", ""))
        if p[0]:
            self.report(prefix)
            return  # Error replies may omit all other return parameters.
        if len(p) != COMPLETE_LENGTH.get(opcode, 1):
            self.fault("command_complete_length")
            return
        key = opcode
        if opcode == READ_COMMANDS:
            requested = " " + bit_fields(int.from_bytes(p[1:], "little"), SUPPORTED_COMMANDS)
        elif opcode in (READ_FEATURES, READ_EXT_FEATURES):
            if opcode == READ_EXT_FEATURES:
                key = opcode, p[1]
                if p[1] > p[2]:
                    self.fault("extended_feature_page")
                    return
            requested = " " + feature_info(p[1:], opcode == READ_EXT_FEATURES)
        elif opcode == READ_BUFFER_SIZE:
            requested = " " + buffer_info(p[1:])
            self.controller_buffers = struct.unpack("<HBHH", p[1:])
        elif opcode == 0x0c25:
            requested = " " + voice_setting(u16(p, 1))
        elif opcode in (0x0c2e, 0x0c5a):
            requested = f" mode={p[1]}"
        if opcode == 0x0c2e or (opcode == 0x0c2f and params):
            mode = p[1] if opcode == 0x0c2e else params[0]
            self.sync_flow = mode if mode in (0, 1) else None
            if self.sync_flow == 0:
                for handle, kind in self.credits.kind.items():
                    if kind == "sco":
                        self.credits.totals[kind] -= self.credits.pending.pop(handle, 0)
        self.capability(key, prefix + requested)

    def event(self, code, p):
        if code == 0x0e and len(p) >= 3:
            self.command_complete(u16(p, 1), p[3:])
        elif code == 0x0f and len(p) == 4 and u16(p, 2) in COMMANDS:
            opcode = u16(p, 2)
            self.report(f"Command Status 0x{opcode:04x} {COMMANDS[opcode][0]} status=0x{p[0]:02x}")
            if p[0]:
                self.pending_settings.pop(opcode, None)
        elif code == 0x13:
            if not p or len(p) != 1 + 4 * p[0]:
                self.fault("completed_packets_length")
                return
            for handle, count in struct.iter_unpack("<HH", p[1:]):
                if handle <= 0xeff:
                    self.credits.completed(handle, count, self.observe)
                else:
                    self.fault("reserved_handle")
        elif code == 0x1a:
            if len(p) == 1:
                self.report(f"Data Buffer Overflow link_type=0x{p[0]:02x}")
                self.fault("controller_buffer_overflow")
            else:
                self.fault("overflow_length")
        elif code in (0x2c, 0x2d):
            self.sync_event(code, p)
        elif code == 0x05 and len(p) == 4 and not p[0]:
            self.drop_link(hci_handle(p, 1))
        elif code == 0x03 and len(p) == 11 and not p[0]:
            self.new_link(hci_handle(p, 1), {0: "sco", 1: "acl", 2: "sco"}.get(p[9]))
        elif code == 0x3e and len(p) >= 4 and p[1] == 0:
            if p[0] in (0x01, 0x0a, 0x29):
                self.new_link(hci_handle(p, 2), "le_acl")
            elif p[0] == 0x19:
                self.new_link(hci_handle(p, 2), "iso")

    def sync_event(self, code, p):
        complete = code == 0x2c
        if len(p) != (17 if complete else 9):
            self.fault("synchronous_event_length")
            return
        label = "Complete" if complete else "Changed"
        prefix = f"Synchronous Connection {label} evt=0x{code:02x} status=0x{p[0]:02x}"
        if p[0]:
            self.report(prefix)
            return
        handle = hci_handle(p, 1)
        if handle > 0xeff:
            self.fault("reserved_handle")
            return
        offset = 10 if complete else 3
        slots, window, rx, tx = struct.unpack_from("<BBHH", p, offset)
        prior = self.sync.get(handle)
        air = p[16] if complete else prior.air_mode if prior else None
        if complete:
            self.new_link(handle, "sco")
        else:
            self.flush_sco(handle)
        self.sync[handle] = Synchronous(slots * 625, rx, tx, air)
        link_type = " link_type=" + {0: "SCO", 2: "eSCO"}.get(p[9], "unknown") if complete else ""
        air_label = EVENT_AIR[air] if air is not None and air < len(EVENT_AIR) else "unknown"
        self.report(f"{prefix} handle=0x{handle:03x}{link_type} interval_ms={slots * 0.625:g} "
                    f"retransmission_window_slots={window} rx_packet_length={rx} tx_packet_length={tx} "
                    f"air_coding={air_label}")

    def new_link(self, handle, kind):
        if kind is not None and handle <= 0xeff:
            self.drop_link(handle)
            self.credits.identify(handle, kind)

    def drop_link(self, handle):
        self.profiles.drop_link(handle)
        self.flush_sco(handle)
        self.sync.pop(handle, None)
        self.flush_credit(handle)
        self.credits.forget(handle)
        self.flush_iso(handle)

    def reset(self):
        self.finish_streams()
        for handle in sorted(self.credits.activity):
            self.flush_credit(handle)
        self.sync.clear()
        self.sync_flow = 0
        self.controller_buffers = None
        self.credits.gap()
        self.credits.kind.clear()
        self.before_window.clear()
        self.pending_settings.clear()

    def sco_packet(self, handle, direction, header, p):
        status = (header >> 12) & 3
        if header & 0xc000 or (not direction and status):
            self.fault("sco_header_flags")
            return
        if not direction:
            self.credits.send(handle, "sco", self.observe, self.sync_flow != 0)
        if not self.observe:
            return
        traffic = self.sco.setdefault((handle, direction), ScoTraffic())
        link = self.sync.get(handle)
        aligned = bool(link and len(p) and len(p) == (link.rx_length if direction else link.tx_length))
        expected = link.interval_us if aligned and traffic.previous_aligned else 0
        traffic.cadence.add(self.stamp, len(p), expected)
        traffic.previous_aligned = aligned
        traffic.counters[SCO_STATUS[status]] += 1
        traffic.msbc(p, status, link.air_mode == 3 if link and link.air_mode is not None else None)

    def flush_sco(self, handle):
        for direction in range(2):
            traffic = self.sco.pop((handle, direction), None)
            if traffic is None:
                continue
            c = traffic.counters
            statuses = " ".join(f"{status}={c[status]}" for status in SCO_STATUS)
            self.report(f"SCO handle=0x{handle:03x} direction={DIRECTION[direction]} {traffic.cadence.summary()} "
                        f"{statuses} msbc_h2_frames={c['msbc_h2_frames']} "
                        f"msbc_h2_discontinuities={c['msbc_h2_discontinuities']}")

    def iso_packet(self, handle, direction, header, p):
        key = handle, direction
        pb, ts = (header >> 12) & 3, bool(header & 0x4000)
        pending = self.iso_fragments.pop(key, None)
        payload = len(p)
        status = None
        if header & 0x8000 or (ts and pb in (1, 3)):
            self.fault("iso_header_flags")
            return
        if pb in (0, 2):
            if pending is not None:
                self.fault("iso_interrupted_sdu")
            offset = 4 if ts else 0
            if len(p) < offset + 4:
                self.fault("iso_sdu_header")
                return
            field = u16(p, offset + 2)
            expected, status = field & 0xfff, field >> 14
            payload -= offset + 4
            if (field & 0x3000 or status == 3 or (not direction and status)
                    or (status == 2 and (expected or payload or pb != 2))
                    or payload > expected or (pb == 2 and status == 0 and payload != expected)):
                self.fault("iso_sdu_length_or_flags")
                return
            if pb == 0:
                self.iso_fragments[key] = expected - payload, status
        elif pending is None:
            self.fault("iso_orphan_fragment")
            return
        else:
            remaining, prior_status = pending
            if payload > remaining or (pb == 3 and prior_status == 0 and payload != remaining):
                self.fault("iso_sdu_length_or_flags")
                return
            if pb == 1:
                self.iso_fragments[key] = remaining - payload, prior_status
        if direction:
            self.credits.identify(handle, "iso")
        else:
            self.credits.send(handle, "iso", self.observe)
        if self.observe:
            self.iso.setdefault(key, Cadence()).add(self.stamp, payload)
            counts = self.iso_counts.setdefault(key, Counter())
            counts[f"pb{pb}"] += 1
            counts["timestamped"] += ts
            if status is not None:
                counts[f"sdu_status{status}"] += 1

    def flush_iso(self, handle):
        for direction in range(2):
            key = handle, direction
            self.iso_fragments.pop(key, None)
            cadence = self.iso.pop(key, None)
            if cadence is not None:
                c = self.iso_counts.pop(key)
                fields = ("pb0", "pb1", "pb2", "pb3", "timestamped", "sdu_status0", "sdu_status1", "sdu_status2")
                details = " ".join(f"{field}={c[field]}" for field in fields)
                self.report(f"ISO handle=0x{handle:03x} direction={DIRECTION[direction]} {cadence.summary()} {details}")

    def finish_streams(self):
        for handle in sorted(self.profiles.links.keys() | {handle for handle, _ in self.profiles.acl_fragments}):
            self.profiles.drop_link(handle)
        for handle in sorted({handle for handle, _ in self.sco}):
            self.flush_sco(handle)
        for handle in sorted({handle for handle, _ in self.iso.keys() | self.iso_fragments.keys()}):
            self.flush_iso(handle)

    def flush_credit(self, handle):
        detail = self.credits.summary(handle)
        if detail:
            self.report(detail)

    def finish(self):
        if not self.observe or self.window_start is None:
            return
        if self.profiles.acl_fragments:
            self.faults["acl_incomplete_at_window_end"] = len(self.profiles.acl_fragments)
        if self.iso_fragments:
            self.faults["iso_incomplete_at_window_end"] = len(self.iso_fragments)
        self.finish_streams()
        credits = self.credits
        c = credits.counters
        if c:
            for handle in sorted(credits.activity):
                self.flush_credit(handle)
            capacity = self.controller_buffers
            for kind, index in (("acl", 2), ("sco", 3), ("le_acl", None), ("iso", None), ("unknown", None)):
                if not (c[f"{kind}_tx"] or c[f"{kind}_completed"]):
                    continue
                advertised = capacity[index] if capacity and index is not None else "unknown"
                flow = f" flow_control={self.sync_flow if self.sync_flow is not None else 'unknown'}" if kind == "sco" else ""
                self.report(f"credits kind={kind} observed_tx={c[f'{kind}_tx']} completed={c[f'{kind}_completed']} "
                            f"observed_outstanding={credits.totals[kind]} observed_peak={credits.peak[kind]} "
                            f"advertised_buffers={advertised}{flow}")
            self.report(f"credits unmatched_completed={c['unmatched_completed']}")
        for fault, count in sorted(self.faults.items()):
            self.report(f"diagnostic={fault} count={count}")
