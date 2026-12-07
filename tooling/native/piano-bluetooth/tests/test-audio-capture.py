#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Synthetic wire fixtures for the passive host capture decoder."""

import importlib.util
import io
import os
import random
import shlex
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

DECODER = Path(__file__).resolve().parents[1] / "decode-capture.py"
sys.path.insert(0, str(DECODER.parent))
SPEC = importlib.util.spec_from_file_location("decode_capture", DECODER)
decoder = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(decoder)

EPOCH = 1_700_000_000
ACL = 0x042
SCO = 0x073
ISO = 0x091
ADDRESS = bytes((0x02, 0x32, 0x54, 0x76, 0x98, 0xba))
PRIVATE_TEXT = b"synthetic-headset-name-and-media"
VOICE = b"SYNTHETIC-VOICE-CONTENT"
SBC = bytes.fromhex("00 00 11 15 02 35")  # 48 kHz, joint stereo, 16 blocks, 8 subbands.
AAC = bytes.fromhex("00 02 40 00 84 82 ee 00")  # MPEG-4 AAC-LC, 48 kHz, two channels.
# Encoded synthetic silence from FFmpeg anullsrc. LATM fixtures omit the
# three-byte LOAS file header. The tests require no encoder or trace files.
SBC_FRAME = bytes.fromhex("9cfd0ac3") + bytes(9) + b"\x55" * 20
LATM_CONFIG = bytes.fromhex("200011901fe0310880230460e0")
LATM_NEXT = bytes.fromhex("8310880230460e00")
MSBC_FRAME = bytes.fromhex("ad0000c500000000" + "776db6dddb6db" * 7 + "776db6c")


def shorts(*args):
    return struct.pack("<" + "H" * len(args), *args)


def rtp(seq, ts, payload, *, marker=False, extended=False, source=0xa1b2c3d4):
    bit = 0xb1 if extended else 0x80
    packet = struct.pack(">BBHII", bit, 96 | (0x80 if marker else 0), seq, ts, source)
    if extended:
        packet += bytes(4) + bytes.fromhex("de ad 00 01") + bytes(4)
    return packet + payload + (b"\0\2" if extended else b"")


def sbc_packet(frames=1):
    return bytes([frames]) + SBC_FRAME * frames


MONITOR_OPCODES = {(1, 0): 2, (4, 1): 3, (2, 0): 4, (2, 1): 5, (3, 0): 6, (3, 1): 7, (5, 0): 18, (5, 1): 19}


class Trace:
    def __init__(self, h4=False, monitor=False):
        self.h4 = h4
        self.monitor = monitor
        self.stamp = EPOCH * 1_000_000
        self.data = bytearray(b"btsnoop\0" + struct.pack(">II", 1, 2001 if monitor else 1002) if h4 or monitor else b"")

    def monitor_record(self, opcode, data, *, index=0, advance=100):
        self.stamp += advance
        self.data.extend(struct.pack(">IIIIQ", len(data), len(data), index << 16 | opcode, 0, self.stamp + 0x00dcddb30f2f8000))
        self.data.extend(data)

    def record(self, kind, direction, data, *, advance=100, omit=0, drops=0):
        self.stamp += advance
        if self.monitor:
            captured = len(data) - omit
            self.data.extend(struct.pack(">IIIIQ", len(data), captured, MONITOR_OPCODES[kind, direction], drops,
                                         self.stamp + 0x00dcddb30f2f8000))
            self.data.extend(data[:captured])
        elif self.h4:
            packet = bytes([kind]) + data
            captured = len(packet) - omit
            self.data.extend(struct.pack(">IIIIQ", len(packet), captured, direction, drops,
                                         self.stamp + 0x00dcddb30f2f8000))
            self.data.extend(packet[:captured])
        else:
            pklg_type = {(1, 0): 0, (4, 1): 1, (2, 0): 2, (2, 1): 3,
                         (3, 0): 8, (3, 1): 9, (5, 0): 12, (5, 1): 13}[kind, direction]
            seconds, usec = divmod(self.stamp, 1_000_000)
            self.data.extend(struct.pack(">IIIB", 9 + len(data), seconds, usec, pklg_type) + data)

    def command(self, opcode, p=b""):
        self.record(1, 0, shorts(opcode) + bytes([len(p)]) + p)

    def event(self, code, p):
        self.record(4, 1, bytes([code, len(p)]) + p)

    def complete(self, opcode, p=b"", status=0):
        self.event(0x0e, b"\x01" + shorts(opcode) + bytes([status]) + p)

    def acl(self, cid, p, *, handle=ACL, direction=0, split=None, advance=100):
        pdu = shorts(len(p), cid) + p
        if split is None:
            self.record(2, direction, shorts(handle | 0x2000, len(pdu)) + pdu, advance=advance)
        else:
            first, rest = pdu[:split], pdu[split:]
            self.record(2, direction, shorts(handle | 0x2000, len(first)) + first, advance=advance)
            self.record(2, direction, shorts(handle | 0x1000, len(rest)) + rest)

    def l2(self, code, ident, p, **kw):
        self.acl(1, bytes([code, ident]) + shorts(len(p)) + p, **kw)

    def connect(self, psm, scid, dcid, *, direction=0, pending=False, split=None):
        self.l2(2, 1, shorts(psm, scid), direction=direction, split=split)
        if pending:
            self.l2(3, 1, shorts(0, scid, 1, 2), direction=1 - direction)
        self.l2(3, 1, shorts(dcid, scid, 0, 0), direction=1 - direction)

    def avdtp(self, signal, payload=b"", *, label=0, direction=0, message=0, cids=(0x70, 0x40)):
        self.acl(cids[direction], bytes([label << 4 | message, signal]) + payload, direction=direction)

    def negotiate(self, codec=SBC, *, direction=0, media=True, protected=False, start=True):
        cids = (0x70, 0x40) if not direction else (0x40, 0x70)
        self.connect(0x19, 0x40, 0x70, direction=direction)
        self.avdtp(3, b"\x04\x08\x01\x00" + bytes([7, len(codec)]) + codec
                   + (bytes.fromhex("04 02 00 02") if protected else b""), direction=direction, cids=cids)
        self.avdtp(3, direction=1 - direction, message=2, cids=cids)
        self.action(6, direction=direction, cids=cids)
        if media:
            self.connect(0x19, 0x41, 0x71, direction=direction)
        if start:
            self.action(7, direction=direction, cids=cids)

    def action(self, signal, *, direction=0, cids=(0x70, 0x40)):
        self.avdtp(signal, b"\x04", label=1, direction=direction, cids=cids)
        self.avdtp(signal, label=1, message=2, direction=1 - direction, cids=cids)

    def sync_link(self, *, status=0, air=3, slots=12, size=60):
        self.event(0x2c, bytes([status]) + shorts(SCO) + ADDRESS + bytes([2, slots, 2])
                   + shorts(size, size) + bytes([air]))

    def sco(self, direction, data, *, status=0, advance=100):
        self.record(3, direction, shorts(SCO | (status << 12)) + bytes([len(data)]) + data,
                    advance=advance)

    def iso(self, direction, pb, data, *, ts=False, **kw):
        self.record(5, direction, shorts(ISO | (pb << 12) | (0x4000 if ts else 0), len(data)) + data, **kw)

    def output(self, start=0, end=0xffffffff, require_events=False):
        lines = []
        rc = decoder.decode(io.BytesIO(self.data), "btsnoop-monitor" if self.monitor else "btsnoop-h4" if self.h4 else "pklg",
                            start, end, require_events, lines.append)
        return rc, "\n".join(lines)


def sync_frame(sequence):
    return bytes([1, (0x08, 0x38, 0xc8, 0xf8)[sequence]]) + MSBC_FRAME + b"\0"


def ui_frame(p, *, credit=False, dlci=3):
    addr, control = (dlci << 2) | 3, 0xff if credit else 0xef
    # Reference FCS table entries for DLCI 3 UIH, chosen as fixed on-wire vectors.
    assert dlci == 3 and len(p) < 128
    return bytes([addr, control, (len(p) << 1) | 1]) + (b"\x05" if credit else b"") + p + bytes([0xf3 if credit else 0xef])


class CaptureTests(unittest.TestCase):
    def check_output(self, trace, **kw):
        code, summary = trace.output(**kw)
        self.assertEqual(code, 0, summary)
        for secret in (PRIVATE_TEXT, VOICE, ADDRESS):
            for spelling in (secret.decode("ascii", "ignore"), secret.hex(), secret.hex(":")):
                self.assertNotIn(spelling, summary)
        for payload in (SBC_FRAME, LATM_CONFIG, LATM_NEXT, MSBC_FRAME):
            self.assertNotIn(payload.hex(), summary)
        return summary

    def test_wcn7860_audio_feature_masks_and_buffers(self):
        # Synthetic WCN7860 test inputs. No controller readback is claimed.
        trace = Trace()
        trace.complete(0x1003, bytes.fromhex("ff fe 0d fe db ff 7b 87"))
        trace.command(0x1004, b"\x00")
        trace.complete(0x1004, b"\x00\x02" + bytes.fromhex("ff fe 0d fe db ff 7b 87"))
        trace.complete(0x1004, b"\x01\x02" + shorts(11) + bytes(6))
        trace.complete(0x1004, b"\x02\x02" + shorts(0x300) + bytes(6))
        commands = bytearray(64)
        commands[9] = 0x0c  # Read/Write Voice Setting (octet 9, bits 2/3).
        commands[10] = 0x18
        commands[16] = 0x18
        commands[18] = 0x0c
        commands[29] = 0x18
        trace.complete(0x1002, commands)
        trace.complete(0x1005, struct.pack("<HBHH", 1021, 60, 8, 4))
        summary = self.check_output(trace)
        for field in ("page=0 mask=0x877bffdbfe0dfeff bredr=1", "sco=1 hv2=1 hv3=1", "cvsd=1 transparent_sync=1",
                      "esco_ev3=1 esco_ev4=1 esco_ev5=1", "edr_acl_2m=1 edr_acl_3m=1",
                      "edr_esco_2m=1 edr_esco_3m=1", "extended_features=1",
                      "max_page=2 ssp_host=1 le_host=1 secure_connections_host=1",
                      "secure_connections_controller=1 ping=1", "setup_sync=1 accept_sync=1",
                      "enhanced_setup_sync=1 enhanced_accept_sync=1", "read_voice_setting=1 write_voice_setting=1",
                      "read_erroneous_data_reporting=1 write_erroneous_data_reporting=1",
                      "acl_length=1021 sco_length=60 acl_total=8 sco_total=4"):
            self.assertIn(field, summary)

    def test_absent_classic_audio_and_error_replies(self):
        trace = Trace()
        trace.complete(0x1003, bytes.fromhex("00 00 00 00 60 00 00 80"))
        trace.complete(0x1005, struct.pack("<HBHH", 0, 0, 0, 0))
        trace.complete(0x1004, bytes([3, 2]) + bytes(8))
        trace.complete(0x1004, status=0x11)
        trace.complete(0x1003, b"\x08")
        summary = self.check_output(trace)
        for field in ("bredr=0", "sco=0", "esco_ev3=0", "sco_total=0", "status=0x11",
                      "diagnostic=extended_feature_page count=1", "diagnostic=command_complete_length count=1"):
            self.assertIn(field, summary)

    def test_synchronous_commands_and_events(self):
        trace = Trace()
        trace.command(0x0c01, ((1 << 25) | (1 << 43) | (1 << 44)).to_bytes(8, "little"))
        trace.complete(0x0c01)
        trace.command(0x0c26, shorts(0x0063))
        trace.complete(0x0c26)
        trace.command(0x0c2f, b"\x01")
        trace.complete(0x0c2f, status=0x12)
        legacy = struct.pack("<IIHHBH", 8000, 8000, 13, 0x0063, 2, 0x0388)
        trace.command(0x0428, shorts(ACL) + legacy)
        trace.command(0x0429, ADDRESS + legacy)
        enhanced = bytearray(57)
        struct.pack_into("<II", enhanced, 0, 8000, 8000)
        enhanced[8] = enhanced[13] = 3
        struct.pack_into("<HHII", enhanced, 18, 60, 60, 8000, 8000)
        enhanced[30] = enhanced[35] = 5
        enhanced[48] = 0
        enhanced[49] = 2
        struct.pack_into("<HHB", enhanced, 52, 13, 0x0388, 2)
        trace.command(0x043d, shorts(ACL) + enhanced)
        trace.command(0x043e, ADDRESS + enhanced)
        trace.event(0x0f, b"\x00\x01" + shorts(0x043e))
        trace.sync_link()
        trace.event(0x2d, b"\x00" + shorts(SCO) + b"\x08\x04" + shorts(44, 46))
        trace.sync_link(status=0x1a)
        trace.event(0x1a, b"\x00")
        summary = self.check_output(trace)
        for field in ("overflow=1 sync_complete=1 sync_changed=1", "voice_setting=0x0063 air_coding=transparent",
                      "0x0c2f Write Synchronous Flow Control Enable status=0x12", "0x0428 Setup Synchronous Connection",
                      "0x0429 Accept Synchronous Connection tx_bandwidth_Bps=8000",
                      "input_data_path=0x00 output_data_path=0x02", "tx_coding=0x03 rx_coding=0x03",
                      "Command Status 0x043e", "link_type=eSCO interval_ms=7.5", "interval_ms=5",
                      "rx_packet_length=44 tx_packet_length=46", "status=0x1a", "controller_buffer_overflow count=1"):
            self.assertIn(field, summary)

    def test_sbc_fragmented_signaling_and_media_cadence(self):
        trace = Trace()
        trace.connect(0x19, 0x40, 0x70, pending=True, split=6)
        trace.avdtp(1)
        trace.avdtp(1, b"\x04\x08", direction=1, message=2)
        trace.avdtp(12, b"\x04", label=2)
        trace.acl(0x40, b"\x26\x03\x0c\x01", direction=1)
        trace.acl(0x40, b"\x2a\x00\x07", direction=1)
        trace.acl(0x40, b"\x2e\x06" + SBC, direction=1)
        trace.avdtp(3, b"\x04\x08\x01\x00\x07\x06" + SBC)
        trace.avdtp(3, direction=1, message=2)
        trace.action(6)
        trace.connect(0x19, 0x41, 0x71)
        trace.l2(4, 8, shorts(0x41, 0) + b"\x01\x02" + shorts(800), direction=1)
        trace.l2(5, 8, shorts(0x71, 0, 0))
        trace.action(7)
        trace.acl(0x71, rtp(65535, 0xffffff00, sbc_packet(2)), split=18)
        trace.acl(0x71, rtp(0, 0, sbc_packet(2), extended=True), advance=5233)
        trace.acl(0x71, rtp(2, 512, sbc_packet(2)), advance=10667)
        trace.acl(0x71, rtp(2, 512, sbc_packet(2)), advance=100)
        trace.action(9)
        trace.action(7)
        trace.acl(0x71, rtp(9, 700, sbc_packet(1)), advance=900_000)
        summary = self.check_output(trace)
        for field in ("result=1 status=2", "audio_sinks=1", "GetAllCapabilities accepted codecs=SBC",
                      "codec=SBC sample_rate_hz=48000 channels=2", "role=A2DP-media tx_cid=0x0071 rx_cid=0x0041",
                      "mtu=800 basic_mode=1", "rtp_header_bytes=12..24", "sbc_frames=6",
                      "rtp_missing=1 rtp_duplicate_or_reordered=1", "interval_min_ms=5.333",
                      "jitter_stddev_ms=2.667", "underrun_proxy_gaps=1 comparable_intervals=2"):
            self.assertIn(field, summary)
        self.assertEqual(summary.count("A2DP media handle="), 2)
        self.assertNotIn("diagnostic=", summary)
        self.assertNotIn("a1b2c3d4", summary)

    def test_mtu_and_avdtp_fragment_limits(self):
        trace = Trace()
        trace.negotiate()
        trace.acl(0x70, b"\x14\x02\x03" + bytes(4096))
        trace.l2(4, 8, shorts(0x41, 0) + b"\x01\x02" + shorts(100), direction=1)
        trace.l2(5, 8, shorts(0x71, 0, 0))
        trace.acl(0x71, rtp(1, 0, sbc_packet(6)))
        summary = self.check_output(trace)
        self.assertIn("diagnostic=AVDTP-signaling_malformed count=1", summary)
        self.assertIn("diagnostic=l2cap_mtu_exceeded count=1", summary)

    def test_aac_remote_initiated_stream_with_latm_marker(self):
        trace = Trace(h4=True)
        trace.negotiate(AAC, direction=1)
        trace.acl(0x71, rtp(7, 0, LATM_CONFIG[:5], marker=False), direction=1)
        trace.acl(0x71, rtp(8, 0, LATM_CONFIG[5:], marker=True), direction=1, advance=300)
        trace.acl(0x71, rtp(9, 1920, LATM_NEXT, marker=True), direction=1, advance=21_333)
        trace.acl(0x71, rtp(10, 3840, LATM_NEXT, marker=True), direction=1, advance=45_000)
        summary = self.check_output(trace)
        for field in ("codec=AAC sample_rate_hz=48000 channels=2", "object_type=MPEG4-AAC-LC",
                      "direction=controller-to-host cid=0x0071 codec=AAC start_observed=1 packets=4",
                      "aac_marker_packets=3", "underrun_proxy_gaps=1 comparable_intervals=2"):
            self.assertIn(field, summary)

    def test_btmon_peer_trace_remote_source_sbc_and_sco(self):
        # A BlueZ sink's btmon -w trace (the CardputerZero peer): the tablet is the remote A2DP source, so its signaling and media
        # arrive controller-to-host. Index notes, a system note and a second controller's packets are skipped.
        trace = Trace(monitor=True)
        trace.monitor_record(0, b"\x01\x00" + ADDRESS + b"hci0\0\0\0\0")   # NEW_INDEX
        trace.monitor_record(12, b"Bluetooth monitor ver 5.82\0", index=0xffff)   # SYSTEM_NOTE
        trace.complete(0x1005, struct.pack("<HBHH", 1021, 64, 8, 1))
        trace.negotiate(SBC, direction=1)
        trace.monitor_record(5, shorts(ACL | 0x2000, 8) + shorts(4, 0x71) + PRIVATE_TEXT[:4], index=1)
        for n in range(4):
            trace.acl(0x71, rtp(100 + n, 128 * 8 * n, sbc_packet(8)), direction=1, advance=21_333)
        trace.sync_link(air=2, slots=6, size=60)
        trace.sco(1, VOICE)
        trace.sco(0, VOICE)
        summary = self.check_output(trace)
        for field in ("codec=SBC sample_rate_hz=48000 channels=2", "direction=controller-to-host cid=0x0071 codec=SBC",
                      "packets=4", "sbc_frames=32", "acl_length=1021 sco_length=64 acl_total=8 sco_total=1"):
            self.assertIn(field, summary)
        self.assertNotIn("PRIVATE", summary)
        self.assertNotIn("monitor ver", summary)
        self.assertIn("hci_records=", summary)
        records = [r for r in decoder.records(io.BytesIO(trace.data), "btsnoop-monitor", 1)]
        self.assertEqual([(kind, direction) for _, kind, direction, *_ in records], [(2, 1)])
        bad = io.BytesIO(Trace(h4=True).data)
        lines = []
        self.assertEqual(decoder.decode(bad, "btsnoop-monitor", 0, 0xffffffff, False, lines.append), 3)
        self.assertIn("link type 2001", "\n".join(lines))
        cut = Trace(monitor=True)
        cut.sco(1, VOICE)
        cut.data.pop()
        self.assertEqual(cut.output()[0], 3)

    def test_rejected_configuration_and_unmapped_cid_do_not_create_media(self):
        trace = Trace()
        trace.connect(0x19, 0x40, 0x70)
        trace.avdtp(3, b"\x04\x08\x01\x00\x07\x06" + SBC)
        trace.avdtp(3, b"\x07\x29", direction=1, message=3)
        trace.avdtp(3, direction=1, message=2)  # No outstanding matching command.
        trace.action(6)
        trace.connect(0x19, 0x41, 0x71)
        trace.acl(0x71, rtp(1, 0, sbc_packet()))
        trace.acl(0x77, rtp(2, 128, sbc_packet()))
        summary = self.check_output(trace)
        self.assertIn("SetConfiguration rejected error=0x29", summary)
        self.assertIn("SetConfiguration accepted matched=0", summary)
        self.assertIn("role=AVDTP-unclassified", summary)
        self.assertNotIn("A2DP media", summary)

    def test_media_fragment_headers_and_source_discontinuity(self):
        trace = Trace()
        trace.negotiate()
        for seq, header in enumerate((0xc3, 0x82, 0xa1)):
            trace.acl(0x71, rtp(seq, 0, bytes([header]) + PRIVATE_TEXT))
        trace.acl(0x71, rtp(190, 0, sbc_packet(), source=7))
        summary = self.check_output(trace)
        self.assertIn("sbc_frames=1 sbc_fragments=3", summary)
        self.assertIn("rtp_missing=0", summary)
        self.assertIn("rtp_source_changes=1", summary)

    def test_content_protection_skips_codec_payload_header(self):
        trace = Trace()
        trace.negotiate(protected=True)
        trace.acl(0x71, rtp(0, 0, b"\x00" + PRIVATE_TEXT))
        summary = self.check_output(trace)
        self.assertIn("content_protection=1", summary)
        self.assertIn("sbc_frames=0 sbc_fragments=0", summary)

    def test_nonbasic_l2cap_media_is_not_parsed(self):
        trace = Trace()
        trace.negotiate()
        trace.l2(4, 9, shorts(0x71, 0) + b"\x04\x09\x03" + bytes(8))
        trace.l2(5, 9, shorts(0x41, 0, 0), direction=1)
        trace.acl(0x71, rtp(1, 0, sbc_packet()))
        summary = self.check_output(trace)
        self.assertIn("basic_mode=0", summary)
        self.assertNotIn("A2DP media", summary)

    def test_hci_handle_reuse_flushes_and_clears_channels(self):
        trace = Trace()
        trace.negotiate()
        trace.acl(0x71, rtp(1, 0, sbc_packet()))
        trace.event(0x05, b"\x00" + shorts(ACL) + b"\x13")
        trace.event(0x03, b"\x00" + shorts(ACL) + ADDRESS + b"\x01\x00")
        trace.acl(0x71, rtp(2, 128, sbc_packet()))
        summary = self.check_output(trace)
        self.assertEqual(summary.count("A2DP media handle="), 1)
        self.assertIn("codec=SBC start_observed=1 packets=1", summary)
        self.assertIn("observed_outstanding=1", summary)

    def test_pre_window_state_and_legacy_hid_summary(self):
        trace = Trace()
        trace.complete(0x1005, struct.pack("<HBHH", 1021, 60, 8, 4))
        trace.negotiate()
        trace.acl(0x71, rtp(1, 0, sbc_packet()))
        trace.stamp = (EPOCH + 1) * 1_000_000
        trace.command(0x2001, shorts(0x101f) + bytes(6))
        trace.complete(0x2001)
        trace.acl(4, b"ATT")
        trace.acl(4, b"ATT")
        trace.acl(0x71, rtp(2, 128, sbc_packet()))
        summary = self.check_output(trace, start=EPOCH + 1, end=EPOCH + 1, require_events=True)
        self.assertIn("audio before_window Command Complete 0x1005", summary)
        self.assertIn("audio_time_origin_utc=2023-11-14T22:13:21.000100Z", summary)
        self.assertIn("LE Set Event Mask host_mask=0x000000000000101f", summary)
        self.assertEqual(summary.count("first ATT direction=host-to-controller"), 1)
        self.assertIn("codec=SBC start_observed=1 packets=1", summary)
        self.assertIn("hci_event_count=1", summary)
        self.assertNotIn("l2cap_start", summary)

    def test_sdp_and_hfp_whitelist_and_split_at(self):
        trace = Trace()
        trace.connect(1, 0x42, 0x72)
        search = b"\x35\x03\x19\x11\x0b\x00\x04\x00"
        trace.acl(0x72, b"\x02\x00\x01\x00" + bytes([len(search)]) + search, split=8)
        attributes = b"\x35\x03\x19\x11\x0b"
        trace.acl(0x42, b"\x07\x00\x03\x00" + bytes([len(attributes) + 3])
                  + b"\x00" + bytes([len(attributes)]) + attributes + b"\x00", direction=1)
        trace.connect(3, 0x43, 0x73)
        trace.acl(0x73, ui_frame(b"AT+BR"))
        trace.acl(0x73, ui_frame(b"SF=128\rAT+BAC=1,2\r", credit=True))
        trace.acl(0x43, ui_frame(b"\r\n+BCS: 2\r\n"), direction=1)
        trace.acl(0x73, ui_frame(b"AT+BCS=2\r"))
        trace.acl(0x43, ui_frame(b"\r\nOK\r\n"), direction=1)
        trace.acl(0x73, ui_frame(b"AT+CIND=?\r"))
        trace.acl(0x43, ui_frame(b"\r\nOK\r\n"), direction=1)
        trace.acl(0x73, ui_frame(b"AT+CMER=3,0,0,1\r"))
        trace.acl(0x43, ui_frame(b"\r\nOK\r\n"), direction=1)
        trace.acl(0x43, ui_frame(b"\r\n+CLIP: " + PRIVATE_TEXT + b"\r\n"), direction=1)
        summary = self.check_output(trace)
        for field in ("search=AudioSink", "audio_uuids=AudioSink", "features=128", "codec_list=1,2",
                      "codec=2", "codec result=ok", "indicator_query result=ok",
                      "indicator_reporting_request result=ok"):
            self.assertIn(field, summary)
        self.assertNotIn("CLIP", summary)
        self.assertNotIn("diagnostic=", summary)

    def test_esco_bidirectional_h2_cadence_and_status(self):
        trace = Trace(h4=True)
        trace.complete(0x1005, struct.pack("<HBHH", 1021, 60, 8, 4))
        trace.command(0x0c2f, b"\1")
        trace.complete(0x0c2f)
        trace.sync_link()
        trace.sco(0, sync_frame(3))
        trace.sco(1, sync_frame(0), advance=500)
        trace.sco(0, sync_frame(0), advance=7000)
        trace.sco(1, sync_frame(1), advance=500)
        trace.sco(0, sync_frame(2), advance=14_500)
        trace.sco(1, bytes(60), status=2, advance=500)
        trace.sco(1, bytes(60), status=1, advance=7500)
        trace.sco(1, bytes(60), status=3, advance=7500)
        trace.event(0x13, b"\x01" + shorts(SCO, 3))
        summary = self.check_output(trace)
        outgoing = next(line for line in summary.splitlines() if "SCO handle=0x073 direction=host" in line)
        incoming = next(line for line in summary.splitlines() if "SCO handle=0x073 direction=controller" in line)
        self.assertIn("packets=3 bytes=180", outgoing)
        self.assertIn("underrun_proxy_gaps=1 comparable_intervals=2", outgoing)
        self.assertIn("jitter_stddev_ms=3.750", outgoing)
        self.assertIn("msbc_h2_frames=3 msbc_h2_discontinuities=1", outgoing)
        self.assertIn("good=2 possibly_invalid=1 no_data=1 partially_lost=1 msbc_h2_frames=2", incoming)
        self.assertIn("observed_tx=3 completed=3 observed_outstanding=0 observed_peak=3", summary)
        self.assertIn("advertised_buffers=4 flow_control=1", summary)

    def test_msbc_split_and_cvsd_negative_control(self):
        trace = Trace()
        trace.sync_link()
        frame = sync_frame(1)
        trace.sco(1, frame[:24])
        trace.sco(1, frame[24:])
        trace.event(0x05, b"\x00" + shorts(SCO) + b"\x13")
        trace.sync_link(air=2, size=60)
        trace.sco(1, sync_frame(2))
        summary = self.check_output(trace)
        self.assertIn("msbc_h2_frames=1", summary)
        self.assertIn("msbc_h2_frames=0", summary)
        self.assertNotIn("comparable_intervals=1", summary)

    def test_sync_flow_disabled_and_unknown_credit_baseline(self):
        trace = Trace()
        trace.command(0x0c2f, b"\0")
        trace.complete(0x0c2f)
        trace.sync_link()
        trace.sco(0, sync_frame(0))
        trace.event(0x13, b"\x01" + shorts(0x202, 11))
        summary = self.check_output(trace)
        self.assertIn("credits kind=sco observed_tx=1 completed=0 observed_outstanding=0 observed_peak=0", summary)
        self.assertIn("flow_control=0", summary)
        self.assertIn("credits unmatched_completed=11", summary)

    def test_iso_h4_timestamped_complete_and_fragmented(self):
        trace = Trace(h4=True)
        trace.iso(1, 2, struct.pack("<IHH", 0x12345678, 45, len(VOICE)) + VOICE, ts=True)
        trace.iso(1, 0, shorts(46, len(VOICE)) + VOICE[:5])
        trace.iso(1, 1, VOICE[5:10])
        trace.iso(1, 3, VOICE[10:])
        trace.iso(1, 2, shorts(47, 0x8000))
        trace.iso(0, 2, shorts(48, len(VOICE)) + VOICE)
        summary = self.check_output(trace)
        self.assertIn("pb0=1 pb1=1 pb2=2 pb3=1 timestamped=1 sdu_status0=2 sdu_status1=0 sdu_status2=1", summary)
        self.assertIn("ISO handle=0x091 direction=host-to-controller packets=1", summary)
        self.assertNotIn("diagnostic=", summary)
        self.assertNotIn("12345678", summary)

    def test_h4_max_sco_and_large_iso_lengths(self):
        trace = Trace(h4=True)
        trace.sco(1, bytes(255))
        trace.iso(0, 2, shorts(48, 4095) + bytes(4095))
        trace.event(0x13, b"\x01" + shorts(ISO, 1))
        summary = self.check_output(trace)
        self.assertIn("direction=controller-to-host packets=1 bytes=255", summary)
        self.assertIn("direction=host-to-controller packets=1 bytes=4095", summary)
        self.assertIn("credits handle=0x091 kind=iso observed_tx=1 completed=1 observed_outstanding=0", summary)
        self.assertNotIn("diagnostic=", summary)

    def test_truncated_h4_records_and_drops_break_continuity(self):
        trace = Trace(h4=True)
        trace.sco(1, sync_frame(0))
        trace.record(3, 1, shorts(SCO) + b"\x3c" + sync_frame(1), omit=10, drops=3)
        trace.record(3, 1, shorts(SCO) + b"\x3c" + sync_frame(2), drops=3)
        trace.record(2, 0, shorts(ACL, 50) + b"\x00", drops=3)
        trace.iso(1, 1, VOICE, ts=True, drops=3)
        trace.iso(1, 2, b"\x00\x01", drops=3)
        summary = self.check_output(trace)
        self.assertIn("malformed_hci=1 truncated_hci=1 capture_drops=3", summary)
        self.assertIn("diagnostic=iso_header_flags count=1", summary)
        self.assertIn("diagnostic=iso_sdu_header count=1", summary)
        self.assertIn("msbc_h2_frames=2 msbc_h2_discontinuities=0", summary)
        self.assertIn("intervals=0", summary)

    def test_malformed_nested_lengths_and_incomplete_reassembly(self):
        trace = Trace()
        trace.negotiate()
        trace.acl(0x71, b"\xb0\x60" + bytes(12))  # Extension and zero RTP padding.
        trace.acl(0x71, rtp(0, 0, b"\xa2" + PRIVATE_TEXT))
        trace.acl(0x70, b"\x14\x02\x03\x04")
        trace.acl(0x70, b"\x18\x08")  # Expected END, not CONTINUE.
        trace.avdtp(3, b"\x04\x08\x07\x7f")
        trace.acl(1, b"\x02\x01\xff\xff" + PRIVATE_TEXT)
        trace.record(2, 0, shorts(ACL | 0x2000, 4, 99, 1))
        trace.event(0x2c, b"\x00" + shorts(SCO))
        trace.event(0x13, b"\x02" + shorts(ACL, 3))
        trace.event(0x1a, b"")
        trace.iso(1, 0, shorts(5, 30) + b"abc")
        summary = self.check_output(trace)
        for name, count in (("A2DP-media_malformed", 2), ("AVDTP-signaling_malformed", 2),
                            ("l2cap_signaling", 1), ("acl_incomplete_at_window_end", 1),
                            ("synchronous_event_length", 1), ("completed_packets_length", 1),
                            ("overflow_length", 1), ("iso_incomplete_at_window_end", 1)):
            self.assertIn(f"diagnostic={name} count={count}", summary)
        self.assertNotIn("A2DP media", summary)

    def test_trailing_partial_and_invalid_container_headers(self):
        for h4 in (False, True):
            with self.subTest(h4=h4):
                trace = Trace(h4)
                trace.sco(1, sync_frame(0))
                original = trace.data[:]
                trace.data.pop()
                rc, summary = trace.output()
                self.assertEqual(rc, 3)
                self.assertIn("trailing partial", summary)
                trace.data = original + b"\0"
                rc, summary = trace.output()
                self.assertEqual(rc, 3)
                self.assertIn("partial_trace=", summary)
        trace = Trace(h4=True)
        trace.data[-1] = 0
        self.assertEqual(trace.output()[0], 3)
        trace = Trace()
        trace.data.extend(struct.pack(">IIIB", 0xffffffff, 0, 0, 0))
        self.assertEqual(trace.output()[0], 3)

    def test_timestamp_regression_and_window_exit_codes(self):
        trace = Trace()
        trace.sco(1, sync_frame(0), advance=8000)
        trace.sco(1, sync_frame(1), advance=-7000)
        trace.sco(1, sync_frame(2), advance=8000)
        result = self.check_output(trace)
        self.assertIn("clock_regressions=1", result)
        self.assertEqual(trace.output(require_events=True)[0], 4)
        self.assertEqual(trace.output(start=EPOCH + 1)[0], 4)

    def test_stdin_cli_and_fixed_summary(self):
        trace = Trace()
        trace.sco(1, sync_frame(0))
        trace.sco(0, VOICE)
        p = subprocess.run([sys.executable, str(DECODER)], input=trace.data, capture_output=True, check=True)
        self.assertIn(b"msbc_h2_frames=1", p.stdout)
        self.assertNotIn(VOICE, p.stdout)
        self.assertEqual(p.stderr, b"")

    def test_session_finish_runs_decoder_with_mock_capture(self):
        trace = Trace()
        trace.complete(0x1005, struct.pack("<HBHH", 1021, 60, 8, 4))
        trace.sco(1, sync_frame(0))
        with tempfile.TemporaryDirectory(prefix="bt-capture-test-") as tmp:
            directory = Path(tmp)
            raw = directory / "fixture.pklg"
            raw.write_bytes(trace.data)
            # The shell capture calls only this local mock. It never invokes a
            # real SSH client or any of the commands passed to the mock.
            ssh = directory / "mock-ssh"
            ssh.write_text(f"""#!/bin/bash
case "$2" in
    *'stat -f %m'*) printf '%s\\n' fixture.pklg ;;
    *'/bin/cat '*) cat {shlex.quote(str(raw))} ;;
esac
""")
            ssh.chmod(0o700)
            redactor = directory / "mock-redactor.py"
            redactor.write_text("import sys\nsys.stdout.write(sys.stdin.read())\n")
            date = directory / "date"
            date.write_text("#!/bin/bash\nprintf '%s\\n' '2023-11-14 22:13:20+0000'\n")
            date.chmod(0o700)
            run = directory / "session"
            run.mkdir()
            (run / "markers.tsv").write_text(f"session-start\t-\t{EPOCH}\t-\t\nsession-end\t-\t{EPOCH}\t-\t\n")
            (run / "status.tsv").write_text("capture\tstatus\n")
            env = dict(os.environ, BT_SESSION_SSH=str(ssh), REDACT_WIFI=str(redactor),
                       PATH=f"{directory}{os.pathsep}{os.environ.get('PATH', '')}")
            helper = DECODER.parents[1] / "bt-session-capture.sh"
            p = subprocess.run([str(helper), "finish", str(run)], cwd=directory, env=env,
                               capture_output=True, text=True, timeout=10)
            self.assertEqual(p.returncode, 0, p.stderr)
            self.assertIn("hci.1\tok", (run / "status.tsv").read_text())
            summary = (run / "hci.txt").read_text()
            self.assertIn("acl_length=1021 sco_length=60", summary)
            self.assertIn("msbc_h2_frames=1", summary)
            self.assertNotIn(VOICE.decode(), summary)

    def test_randomized_payload_lengths_do_not_escape_parser(self):
        # Exercise nested protocol dispatch with deterministic artificial bytes.
        rng = random.Random(34)
        trace = Trace(h4=True)
        trace.negotiate()
        trace.connect(1, 0x42, 0x72)
        trace.connect(3, 0x43, 0x73)
        for size in range(120):
            data = bytes(rng.randrange(256) for _ in range(size))
            for cid in (1, 0x70, 0x71, 0x72, 0x73):
                trace.acl(cid, data)
            trace.event(rng.choice([0x05, 0x0e, 0x0f, 0x13, 0x1a, 0x2c, 0x2d, 0x3e]), data)
            trace.iso(1, size % 4, data)
        self.check_output(trace)


if __name__ == "__main__":
    unittest.main()
