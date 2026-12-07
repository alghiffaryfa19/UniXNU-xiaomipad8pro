# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Bounded BR/EDR L2CAP and audio profile observations for the host capture decoder."""

import math
import re
import struct
from collections import Counter
from dataclasses import dataclass, field

DIRECTION = ("host-to-controller", "controller-to-host")
PSM = {1: "SDP", 3: "RFCOMM", 0x19: "AVDTP"}
SIGNAL = {1: "Discover", 2: "GetCapabilities", 3: "SetConfiguration",
          4: "GetConfiguration", 5: "Reconfigure", 6: "Open", 7: "Start",
          8: "Close", 9: "Suspend", 10: "Abort", 11: "SecurityControl",
          12: "GetAllCapabilities", 13: "DelayReport"}
MAX_INFLIGHT_ACL = 64
MAX_LINKS = 64
MAX_CHANNELS = 64
MAX_SIGNAL = 4096
MAX_INFLIGHT_SIGNAL = 8


def u16(data, offset=0):
    return struct.unpack_from("<H", data, offset)[0]


class Cadence:
    """Online capture-clock statistics, with a separate protocol-clock gap test."""

    def __init__(self):
        self.packets = self.octets = self.intervals = self.regressions = self.gaps = 0
        self.expected_intervals = 0
        self.first = self.last = self.previous = None
        self.first_octets = 0
        self.minimum = self.maximum = self.mean = self.m2 = 0.0

    def add(self, stamp, size, expected_us=0):
        self.packets += 1
        self.octets += size
        if self.first is None or stamp < self.first:
            self.first = stamp
            self.first_octets = size
        self.last = stamp if self.last is None else max(stamp, self.last)
        previous, self.previous = self.previous, stamp
        if previous is None:
            return
        interval = stamp - previous
        if interval < 0:
            self.regressions += 1
            return
        self.minimum = interval if not self.intervals else min(interval, self.minimum)
        self.maximum = max(interval, self.maximum)
        self.intervals += 1
        delta = interval - self.mean
        self.mean += delta / self.intervals
        self.m2 += delta * (interval - self.mean)
        if expected_us:
            self.expected_intervals += 1
            self.gaps += int(interval > 1.5 * expected_us)

    def summary(self):
        duration = self.last - self.first
        rate = f"{(self.octets - self.first_octets) * 8_000_000 / duration:.1f}" if duration else "unknown"
        line = (f"packets={self.packets} bytes={self.octets} observed_bps={rate} "
                f"intervals={self.intervals} clock_regressions={self.regressions} "
                f"underrun_proxy_gaps={self.gaps} comparable_intervals={self.expected_intervals}")
        if self.intervals:
            jitter = math.sqrt(max(0.0, self.m2 / self.intervals))
            line += (f" interval_min_ms={self.minimum / 1000:.3f} interval_mean_ms={self.mean / 1000:.3f}"
                     f" interval_max_ms={self.maximum / 1000:.3f} jitter_stddev_ms={jitter / 1000:.3f}")
        return line


def tlvs(data):
    """Return complete 8-bit tag/length fields or raise on a truncated entry."""
    offset = 0
    while offset < len(data):
        if len(data) - offset < 2:
            raise ValueError
        tag, length = data[offset:offset + 2]
        start = offset + 2
        offset = start + length
        if offset > len(data):
            raise ValueError
        yield tag, data[start:offset]


@dataclass
class Codec:
    name: str = "unknown"
    rate: int = 0
    blocks: int = 0
    subbands: int = 0
    channels: int = 0
    object_type: str = ""


def codec_info(data):
    if len(data) < 2:
        raise ValueError
    if data[0] >> 4:
        return Codec("non-audio")
    if data[1] == 0:
        if len(data) != 6:
            raise ValueError
        modes = data[2] & 15
        return Codec("SBC", {8: 16000, 4: 32000, 2: 44100, 1: 48000}.get(data[2] >> 4, 0),
                     {8: 4, 4: 8, 2: 12, 1: 16}.get(data[3] >> 4, 0),
                     {8: 4, 4: 8}.get(data[3] & 12, 0),
                     {8: 1, 4: 2, 2: 2, 1: 2}.get(modes, 0))
    if data[1] == 2:
        if len(data) != 8:
            raise ValueError
        rates = (96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000)
        rate_mask = (data[3] << 4) | (data[4] >> 4)
        rate = rates[rate_mask.bit_length() - 1] if rate_mask and not rate_mask & (rate_mask - 1) else 0
        return Codec("AAC", rate, channels={8: 1, 4: 2, 2: 6, 1: 8}.get(data[4] & 15, 0),
                     object_type={0x80: "MPEG2-AAC-LC", 0x40: "MPEG4-AAC-LC"}.get(data[2] & 0xfe, "other"))
    return Codec("other")


@dataclass(eq=False)
class Stream:
    codec: Codec
    protection: bool
    basic_transport: bool
    started: bool = False


@dataclass
class Media:
    cadence: Cadence = field(default_factory=Cadence)
    counters: Counter = field(default_factory=Counter)
    seq: int = None
    rtp: int = None
    ssrc: int = None
    samples: int = 0
    payload_types: set = field(default_factory=set)
    header_min: int = None
    header_max: int = 0

    def discontinuity(self):
        self.seq = self.rtp = self.ssrc = self.cadence.previous = None
        self.samples = 0

    def packet(self, stamp, p, codec, protection):
        if len(p) < 12 or p[0] >> 6 != 2:
            raise ValueError
        start = 12 + 4 * (p[0] & 15)
        end = len(p)
        if p[0] & 0x10:
            if start + 4 > end:
                raise ValueError
            start += 4 + 4 * struct.unpack_from(">H", p, start + 2)[0]
        if p[0] & 0x20:
            if not p[-1]:
                raise ValueError
            end -= p[-1]
        if start >= end:
            raise ValueError

        seq, rtp, ssrc = struct.unpack_from(">HII", p, 2)
        samples = 0
        sbc_frames = sbc_fragments = aac_marker = 0
        clock_rate = 90000 if codec.name == "AAC" else codec.rate
        if codec.name == "SBC" and not protection:
            if end - start < 2:
                raise ValueError
            header = p[start]
            count = header & 15
            fragmented, first, last = bool(header & 128), bool(header & 64), bool(header & 32)
            if (not count or header & 16 or (not fragmented and (first or last))
                    or (fragmented and (last != (count == 1) or (first and last)))):
                raise ValueError
            sbc_fragments = int(fragmented)
            if not fragmented:
                sbc_frames = count
                samples = codec.blocks * codec.subbands * count
        elif codec.name == "AAC" and p[1] & 128:
            # In the LATM RTP mapping the marker indicates the final packet of a mux element.
            aac_marker = 1

        expected = 0
        if self.ssrc is not None and self.ssrc != ssrc:
            self.discontinuity()
            self.counters["rtp_source_changes"] += 1
        if self.seq is not None:
            step = (seq - self.seq) & 0xffff
            if step == 0 or step >= 0x8000:
                self.counters["rtp_duplicate_or_reordered"] += 1
                return
            self.counters["rtp_missing"] += step - 1
            ticks = (rtp - self.rtp) & 0xffffffff
            if clock_rate and 0 < ticks < 0x80000000:
                # For complete SBC packets use the preceding frame count so a
                # sequence gap cannot inflate the expected interval. AAC LATM
                # (RFC 6416 default clock) and fragmented SBC require advancing TS.
                if self.samples or step == 1:
                    expected = (self.samples or ticks) * 1_000_000 / clock_rate
        self.counters["sbc_frames"] += sbc_frames
        self.counters["sbc_fragments"] += sbc_fragments
        self.counters["aac_marker_packets"] += aac_marker
        self.payload_types.add(p[1] & 0x7f)
        self.header_min = start if self.header_min is None else min(self.header_min, start)
        self.header_max = max(self.header_max, start)
        self.cadence.add(stamp, end - start, expected)
        self.seq, self.rtp, self.ssrc, self.samples = seq, rtp, ssrc, samples


@dataclass
class Channel:
    role: str
    cids: tuple
    stream: Stream = None
    mtu: list = field(default_factory=lambda: [None, None])
    nonbasic: bool = False
    media: dict = field(default_factory=dict)
    fragments: dict = field(default_factory=dict)
    transactions: dict = field(default_factory=dict)
    at_pending: dict = field(default_factory=dict)
    at_lines: dict = field(default_factory=dict)


@dataclass
class Link:
    channels: list = field(default_factory=list)
    connections: dict = field(default_factory=dict)
    configs: dict = field(default_factory=dict)
    streams: dict = field(default_factory=dict)
    opening: list = field(default_factory=lambda: [[], []])

    def channel(self, direction, cid):
        return next((ch for ch in self.channels if ch.cids[direction] == cid), None)


# Only fixed protocol labels and numbers from explicitly recognized commands
# may leave RFCOMM. In particular names, call numbers and arbitrary AT strings
# are never forwarded, even on a recognized HFP channel.
AT_PATTERNS = (
    (rb"AT\+BRSF=([0-9]{1,10})", "features"),
    (rb"\+BRSF: *([0-9]{1,10})", "features"),
    (rb"AT\+BAC=([1-3](?:,[1-3]){0,2})", "codec_list"),
    (rb"(?:AT\+BCS=|\+BCS: *)([1-3])", "codec"),
    (rb"AT\+CMER=3,0,0,1(?:,0)?", "indicator_reporting_request"),
    (rb"AT\+CIND(?:=\?|\?)", "indicator_query"),
)
SDP_SERVICES = {0x110a: "AudioSource", 0x110b: "AudioSink", 0x110d: "A2DP",
                0x1108: "Headset", 0x1112: "HeadsetAudioGateway",
                0x111e: "HandsFree", 0x111f: "HandsFreeAudioGateway"}


def sdp_elements(data, depth=0):
    if depth > 12:
        raise ValueError
    offset = 0
    while offset < len(data):
        header = data[offset]
        offset += 1
        kind, size = header >> 3, header & 7
        if size >= 5:
            width = 1 << (size - 5)
            if offset + width > len(data):
                raise ValueError
            length = int.from_bytes(data[offset:offset + width], "big")
            offset += width
        else:
            length = 1 << size if kind else 0
        end = offset + length
        if end > len(data):
            raise ValueError
        if kind == 3:
            value = data[offset:end]
            if len(value) == 16 and value[4:] == bytes.fromhex("00001000800000805f9b34fb"):
                value = value[:4]
            if len(value) in (2, 4) and (uuid := int.from_bytes(value, "big")) in SDP_SERVICES:
                yield SDP_SERVICES[uuid]
        if kind in (6, 7):
            yield from sdp_elements(data[offset:end], depth + 1)
        offset = end


class Profiles:
    def __init__(self, report, fault):
        self.report, self.fault = report, fault
        self.links = {}
        self.acl_fragments = {}

    def drop_link(self, handle):
        for direction in range(2):
            self.acl_fragments.pop((handle, direction), None)
        link = self.links.pop(handle, None)
        if link:
            for channel in link.channels:
                self.flush_media(handle, channel)

    def gap(self):
        self.acl_fragments.clear()
        for link in self.links.values():
            link.connections.clear()
            link.configs.clear()
            for opening in link.opening:
                opening.clear()
            for channel in link.channels:
                channel.fragments.clear()
                channel.transactions.clear()
                channel.at_pending.clear()
                channel.at_lines.clear()
                for media in channel.media.values():
                    media.discontinuity()

    def flush_media(self, handle, channel):
        for direction, media in sorted(channel.media.items()):
            c = media.counters
            if media.cadence.packets:
                types = ",".join(str(value) for value in sorted(media.payload_types))
                self.report(
                    f"A2DP media handle=0x{handle:03x} direction={DIRECTION[direction]} "
                    f"cid=0x{channel.cids[direction]:04x} codec={channel.stream.codec.name} "
                    f"start_observed={int(channel.stream.started)} {media.cadence.summary()} "
                    f"rtp_payload_types={types} rtp_header_bytes={media.header_min}..{media.header_max} "
                    f"sbc_frames={c['sbc_frames']} sbc_fragments={c['sbc_fragments']} "
                    f"aac_marker_packets={c['aac_marker_packets']} rtp_missing={c['rtp_missing']} "
                    f"rtp_duplicate_or_reordered={c['rtp_duplicate_or_reordered']} "
                    f"rtp_source_changes={c['rtp_source_changes']}")
        channel.media.clear()

    def acl(self, handle, direction, pb, stamp, payload, observe):
        key = handle, direction
        pending = self.acl_fragments.pop(key, None)
        if pb == 1:
            if pending is None:
                # Could be a continuation on a channel deliberately ignored.
                return
            total, data, first_stamp, started_in_window = pending
            data.extend(payload)
        else:
            if pending:
                self.fault("acl_interrupted")
            if len(payload) < 4:
                self.fault("acl_start_header")
                return
            link = self.links.get(handle)
            cid = u16(payload, 2)
            if cid != 1 and (link is None or link.channel(direction, cid) is None):
                return
            total, data, first_stamp = u16(payload) + 4, bytearray(payload), stamp
            started_in_window = observe
        if len(data) < total:
            if len(self.acl_fragments) >= MAX_INFLIGHT_ACL:
                self.fault("acl_fragment_limit")
            else:
                self.acl_fragments[key] = total, data, first_stamp, started_in_window
            return
        if len(data) != total:
            self.fault("l2cap_length")
            return
        if u16(data, 2) == 1:
            if handle not in self.links and len(self.links) >= MAX_LINKS:
                self.fault("l2cap_link_limit")
                return
            link = self.links.setdefault(handle, Link())
            self.signaling(handle, direction, link, data[4:])
            return
        link = self.links.get(handle)
        channel = link.channel(direction, u16(data, 2)) if link else None
        if channel is None or channel.nonbasic:
            return
        mtu = channel.mtu[direction]
        if mtu is not None and len(data) - 4 > mtu:
            self.fault("l2cap_mtu_exceeded")
        p = bytes(data[4:])
        try:
            if channel.role == "AVDTP-signaling":
                self.avdtp(handle, direction, link, channel, p)
            elif channel.role == "A2DP-media" and started_in_window:
                media = channel.media.setdefault(direction, Media())
                media.packet(first_stamp, p, channel.stream.codec, channel.stream.protection)
            elif channel.role == "SDP":
                self.sdp(handle, direction, p)
            elif channel.role == "RFCOMM":
                self.rfcomm(handle, direction, channel, p)
        except ValueError:
            self.fault(f"{channel.role}_malformed")

    def signaling(self, handle, direction, link, data):
        offset = 0
        while offset + 4 <= len(data):
            code, ident, length = struct.unpack_from("<BBH", data, offset)
            offset += 4
            if not ident or offset + length > len(data):
                self.fault("l2cap_signaling")
                return
            p = data[offset:offset + length]
            offset += length
            try:
                self.signal_command(handle, direction, link, code, ident, p)
            except ValueError:
                self.fault("l2cap_signaling")
        if offset != len(data):
            self.fault("l2cap_signaling")

    def signal_command(self, handle, direction, link, code, ident, p):
        local, peer = (direction, ident), (1 - direction, ident)
        prefix = f"L2CAP handle=0x{handle:03x} direction={DIRECTION[direction]}"
        if code == 2:
            if len(p) != 4:
                raise ValueError
            psm, cid = struct.unpack("<HH", p)
            link.connections.pop(local, None)
            if psm in PSM and cid >= 0x40:
                link.connections[local] = psm, cid
                self.report(f"{prefix} connect_request psm={PSM[psm]} source_cid=0x{cid:04x}")
        elif code == 3:
            if len(p) != 8:
                raise ValueError
            dcid, scid, result, status = struct.unpack("<HHHH", p)
            request = link.connections.get(peer)
            if request is None:
                return
            psm, requested_cid = request
            self.report(f"{prefix} connect_response psm={PSM[psm]} result={result} status={status}")
            if result == 1:
                return
            del link.connections[peer]
            if result:
                return
            cids = (dcid, scid) if direction else (scid, dcid)
            if (scid != requested_cid or dcid < 0x40 or len(link.channels) >= MAX_CHANNELS
                    or any(link.channel(d, cid) for d, cid in enumerate(cids))):
                raise ValueError
            role, stream = PSM[psm], None
            if psm == 0x19:
                opening = link.opening[1 - direction]
                if len(opening) == 1:
                    stream = opening.pop()
                    role = "A2DP-media" if stream.basic_transport and stream.codec.name in ("SBC", "AAC") else "AVDTP-transport"
                elif opening or any(ch.role == "AVDTP-signaling" for ch in link.channels):
                    role = "AVDTP-unclassified"
                else:
                    role = "AVDTP-signaling"
            link.channels.append(Channel(role, cids, stream))
            self.report(f"L2CAP channel handle=0x{handle:03x} role={role} "
                        f"tx_cid=0x{cids[0]:04x} rx_cid=0x{cids[1]:04x}")
        elif code == 4:
            if len(p) < 4:
                raise ValueError
            cid, flags = struct.unpack_from("<HH", p)
            channel = link.channel(direction, cid)
            link.configs.pop(local, None)
            if channel:
                if flags:
                    # Split configuration options require more context before
                    # claiming Basic Mode. Suppress payload classification.
                    channel.nonbasic = True
                    return
                mtu, mode = self.config_options(p[4:])
                link.configs[local] = channel, mtu, mode
        elif code == 5:
            if len(p) < 6:
                raise ValueError
            cid, flags, result = struct.unpack_from("<HHH", p)
            pending = link.configs.get(peer)
            if not pending or result == 4:
                return
            del link.configs[peer]
            channel, mtu, mode = pending
            if cid == channel.cids[direction] and not result:
                response_mtu, response_mode = self.config_options(p[6:])
                channel.nonbasic |= bool(flags or mode or response_mode)
                channel.mtu[direction] = response_mtu or mtu or channel.mtu[direction] or 672
                self.report(f"{prefix} configured role={channel.role} cid=0x{channel.cids[direction]:04x} "
                            f"mtu={channel.mtu[direction]} basic_mode={int(not channel.nonbasic)}")
        elif code == 6:
            if len(p) != 4:
                raise ValueError
            cid, scid = struct.unpack("<HH", p)
            channel = link.channel(direction, cid)
            if channel and channel.cids[1 - direction] == scid:
                self.flush_media(handle, channel)
                link.channels.remove(channel)
                link.configs = {key: value for key, value in link.configs.items() if value[0] is not channel}
                for d in range(2):
                    self.acl_fragments.pop((handle, d), None)
                if channel.role == "AVDTP-signaling":
                    link.streams.clear()
                    link.opening = [[], []]
                    for transport in link.channels:
                        if transport.stream is not None:
                            self.flush_media(handle, transport)
                            transport.stream = None
                            transport.role = "AVDTP-unclassified"
                self.report(f"{prefix} disconnect_request role={channel.role} cid=0x{cid:04x}")

    @staticmethod
    def config_options(p):
        mtu, mode = None, 0
        for tag, value in tlvs(p):
            if tag & 0x7f == 1:
                if len(value) != 2:
                    raise ValueError
                mtu = u16(value)
            if tag & 0x7f == 4:
                if len(value) != 9:
                    raise ValueError
                mode = value[0]
        return mtu, mode

    def avdtp(self, handle, direction, link, channel, p):
        if not p:
            raise ValueError
        label, packet, message = p[0] >> 4, (p[0] >> 2) & 3, p[0] & 3
        key = direction, label, message
        partial = channel.fragments.pop(key, None)
        if packet == 0:
            if len(p) < 2 or len(p) > MAX_SIGNAL or p[1] & 0xc0:
                raise ValueError
            signal, payload = p[1], p[2:]
        elif packet == 1:
            if (len(p) < 3 or p[1] < 2 or len(p) > MAX_SIGNAL or p[2] & 0xc0
                    or len(channel.fragments) >= MAX_INFLIGHT_SIGNAL):
                raise ValueError
            channel.fragments[key] = p[1] - 1, p[2], p[3:]
            return
        else:
            if partial is None:
                raise ValueError
            remaining, signal, payload = partial
            if (packet == 3) != (remaining == 1) or len(payload) + len(p) - 1 > MAX_SIGNAL:
                raise ValueError
            payload += p[1:]
            if remaining > 1:
                channel.fragments[key] = remaining - 1, signal, payload
                return
        if signal not in SIGNAL:
            return
        self.avdtp_message(handle, direction, label, message, signal, link, channel, payload)

    def avdtp_message(self, handle, direction, label, message, signal, link, channel, p):
        prefix = f"AVDTP handle=0x{handle:03x} direction={DIRECTION[direction]} {SIGNAL[signal]}"
        if message == 0:
            channel.transactions.pop((direction, label), None)
            stream = None
            endpoints = ()
            if signal in (3, 5):
                count = 2 if signal == 3 else 1
                endpoints = self.endpoints(p[:count], count)
                options = dict(tlvs(p[count:]))
                codec = codec_info(options[7]) if 7 in options else Codec()
                old = link.streams.get((direction, endpoints[0]))
                if signal == 5 and old:
                    stream = Stream(codec if 7 in options else old.codec, 4 in options or old.protection,
                                    old.basic_transport, old.started)
                else:
                    stream = Stream(codec, 4 in options, 1 in options and not {2, 3, 6} & options.keys())
            elif signal in (6, 7, 8, 9, 10):
                endpoints = self.endpoints(p, 1 if signal in (6, 8, 10) else len(p))
            channel.transactions[(direction, label)] = signal, endpoints, stream
            detail = f" proposed_codec={stream.codec.name}" if stream else ""
            self.report(f"{prefix} command{detail}")
            return
        request = channel.transactions.get((1 - direction, label))
        if request and request[0] == signal:
            del channel.transactions[(1 - direction, label)]
        else:
            request = None
        if message != 2:
            error_length = 2 if signal in (3, 5, 7, 9) else 1
            if len(p) != (error_length if message == 3 else 0):
                raise ValueError
            self.report(f"{prefix} rejected" + (f" error=0x{p[-1]:02x}" if p else ""))
            return
        if signal == 1:
            if len(p) % 2:
                raise ValueError
            sinks = sum(bool(p[i + 1] & 8) and p[i + 1] >> 4 == 0 for i in range(0, len(p), 2))
            sources = sum(not p[i + 1] & 8 and p[i + 1] >> 4 == 0 for i in range(0, len(p), 2))
            self.report(f"{prefix} accepted audio_sources={sources} audio_sinks={sinks}")
            return
        if signal in (2, 4, 12):
            codecs = [codec_info(value).name for category, value in tlvs(p) if category == 7]
            self.report(f"{prefix} accepted codecs={','.join(codecs) or 'none'}")
            return
        if signal in (3, 5, 6, 7, 8, 9, 10) and p:
            raise ValueError
        self.report(f"{prefix} accepted matched={int(request is not None)}")
        if request is None:
            return
        _, endpoints, stream = request
        initiator = 1 - direction
        if signal in (3, 5):
            key = initiator, endpoints[0]
            if signal == 3:
                link.streams[key] = stream
                link.streams[direction, endpoints[1]] = stream
            elif (old := link.streams.get(key)) is not None:
                for ch in link.channels:
                    if ch.stream is old:
                        self.flush_media(handle, ch)
                        ch.stream = stream
                for endpoint, value in link.streams.items():
                    if value is old:
                        link.streams[endpoint] = stream
            codec = stream.codec
            self.report(f"A2DP configuration handle=0x{handle:03x} codec={codec.name} sample_rate_hz={codec.rate} "
                        f"channels={codec.channels} content_protection={int(stream.protection)}"
                        + (f" object_type={codec.object_type}" if codec.object_type else ""))
        for endpoint in endpoints if signal in (6, 7, 8, 9, 10) else ():
            stream = link.streams.get((initiator, endpoint))
            if stream is None:
                continue
            if signal == 6:
                if stream not in link.opening[initiator]:
                    link.opening[initiator].append(stream)
                continue
            for ch in link.channels:
                if ch.stream is stream:
                    self.flush_media(handle, ch)
                    if signal in (8, 10):
                        ch.role = "AVDTP-transport"
            stream.started = signal == 7
            if signal in (8, 10):
                link.streams = {key: value for key, value in link.streams.items() if value is not stream}
                for opening in link.opening:
                    if stream in opening:
                        opening.remove(stream)

    @staticmethod
    def endpoints(p, count):
        if not count or len(p) != count or any(b & 3 or not 1 <= b >> 2 <= 62 for b in p):
            raise ValueError
        return tuple(b >> 2 for b in p)

    def sdp(self, handle, direction, p):
        if len(p) < 5 or int.from_bytes(p[3:5], "big") != len(p) - 5:
            raise ValueError
        code = p[0]
        if code in (2, 6):
            # Search pattern is the first Data Element Sequence.
            data = p[5:]
            if not data or data[0] not in (0x35, 0x36, 0x37):
                raise ValueError
            width = 1 << ((data[0] & 7) - 5)
            if len(data) < 1 + width:
                raise ValueError
            length = int.from_bytes(data[1:1 + width], "big")
            if len(data) < 1 + width + length:
                raise ValueError
            services = set(sdp_elements(data[:1 + width + length]))
            detail = f"search={','.join(sorted(services))}" if services else ""
        elif code in (5, 7):
            if len(p) < 8:
                raise ValueError
            end = 7 + int.from_bytes(p[5:7], "big")
            if end >= len(p) or end + 1 + p[end] != len(p):
                raise ValueError
            detail = f"attribute_bytes={end - 7} continuation={int(bool(p[end]))}"
            # A continued list can start or end inside a data element.
            if not p[end]:
                try:
                    services = set(sdp_elements(p[7:end]))
                except ValueError:
                    services = set()
                if services:
                    detail += f" audio_uuids={','.join(sorted(services))}"
        elif code == 3 and len(p) >= 10:
            count = int.from_bytes(p[7:9], "big")
            end = 9 + 4 * count
            if end >= len(p) or end + 1 + p[end] != len(p):
                raise ValueError
            detail = f"search_records={count} continuation={int(bool(p[end]))}"
        else:
            return
        if detail:
            self.report(f"SDP handle=0x{handle:03x} direction={DIRECTION[direction]} {detail}")

    def rfcomm(self, handle, direction, channel, p):
        if len(p) < 4 or not p[0] & 1:
            raise ValueError
        dlci = p[0] >> 2
        if not dlci or p[1] & 0xef != 0xef:
            return  # Multiplexer control and non-UIH frames carry no HFP AT payload.
        length, offset = p[2] >> 1, 3
        if not p[2] & 1:
            length |= p[3] << 7
            offset += 1
        if p[1] & 0x10 and len(p) == offset + length + 2:
            offset += 1  # Credit octet precedes the UIH information field.
        if len(p) != offset + length + 1:
            raise ValueError
        fcs = 0xff
        for octet in p[:2] + p[-1:]:
            fcs ^= octet
            for _ in range(8):
                fcs = (fcs >> 1) ^ (0xe0 if fcs & 1 else 0)
        if fcs != 0xcf:
            raise ValueError
        key = direction, dlci
        pending = channel.at_lines.pop(key, b"")
        *lines, tail = re.split(rb"[\r\n]", pending + p[offset:-1])
        for line in lines:
            self.at_line(handle, direction, dlci, channel, line)
        if len(tail) <= 128:
            channel.at_lines[key] = tail
        else:
            # Discard until the next line terminator, including any suffix
            # that happens to resemble a whitelisted AT command.
            channel.at_lines[key] = b"\x00"

    def at_line(self, handle, direction, dlci, channel, line):
        prefix = f"HFP handle=0x{handle:03x} direction={DIRECTION[direction]} dlci={dlci}"
        key = direction, dlci
        if line == b"OK" or line == b"ERROR":
            pending = channel.at_pending.pop((1 - direction, dlci), None)
            if pending:
                self.report(f"{prefix} {pending} result={'ok' if line == b'OK' else 'error'}")
            return
        if line.startswith(b"AT"):
            channel.at_pending.pop(key, None)
        for pattern, label in AT_PATTERNS:
            match = re.fullmatch(pattern, line)
            if match:
                detail = f"={match[1].decode('ascii')}" if match.lastindex else ""
                self.report(f"{prefix} {label}{detail}")
                if line.startswith(b"AT"):
                    channel.at_pending[key] = label
                return
