// SPDX-License-Identifier: BSD-2-Clause-Patent
// HCI over a UART (H4, Bluetooth Core Specification Vol 4 Part A): the packet indicators, an encoder for commands and ACL data, and an
// incremental decoder that turns the byte stream from the controller into whole packets. Portable (host tests in tests/bt_host.cpp);
// no allocation, bounded buffers, every length checked before it is used.
//
// The Qualcomm parts add single-byte in-band sleep messages (IBS) between packets: 0xfc WAKE_ACK, 0xfd WAKE_IND, 0xfe SLEEP_IND (the
// Ubuntu piano kernel's hci_qca.c, read as the specification of the wire protocol). They are not H4 indicators, so the decoder
// reports them as such wherever a packet may start. Command packets are decoded too: the UART loopback self test sees its own.
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace pianobt {

enum : uint8_t { kH4Command = 0x01, kH4Acl = 0x02, kH4Sco = 0x03, kH4Event = 0x04, kH4Iso = 0x05 };
enum : uint8_t { kIbsWakeAck = 0xfc, kIbsWakeInd = 0xfd, kIbsSleepInd = 0xfe };
enum : uint8_t { kEvCommandComplete = 0x0e, kEvCommandStatus = 0x0f, kEvHardwareError = 0x10, kEvVendor = 0xff };
inline bool isIbs(uint8_t b) { return b == kIbsWakeAck || b == kIbsWakeInd || b == kIbsSleepInd; }

inline uint16_t le16(const uint8_t *p) { return uint16_t(p[0] | p[1] << 8); }
inline uint32_t le32(const uint8_t *p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }

// Wideband speech (piano-bt-wbs; HFP 1.8 mSBC over eSCO): the coding facts the opt-in wideband lane detects and
// passes through. An mSBC synchronous link names air coding transparent (0x03; the CVSD narrowband call is 0x02)
// in the enhanced set-up/accept (0x043d/0x043e, input and output coding transparent, codec frame 60 bytes,
// 8000 B/s of eSCO wire rate for the 16 kHz sample rate, eSCO T2/T1 latency and packet types as the host asked)
// and in the Synchronous Connection Complete (0x2c) answer, and its SCO packets are H2-framed: each 60-byte eSCO
// packet is one H2 frame whose header starts with the sync byte 0x01 and one of the four sequence words
// 0x08/0x38/0xc8/0xf8 (the sequence bit alternates per frame, so a 120-byte coalesced packet split at rx-len
// keeps a sync word at each half's start). The namespace has no state; the kext counts with it only while the
// switch is on, so a CVSD call and the default-off stream stay byte for byte what they were.
namespace H4Wbs {
enum : uint8_t { kAirCvsd = 0x02, kAirTransparent = 0x03 };
inline bool h2Sync(const uint8_t *p) { return p[0] == 0x01 && (p[1] == 0x08 || p[1] == 0x38 || p[1] == 0xc8 || p[1] == 0xf8); }
inline bool transparentVoice(uint16_t voice) { return (voice & 0x3u) == 0x3u; }
inline bool cvsdVoice(uint16_t voice) { return voice == 0x0060; }
}

// An H4 command: 01, opcode (little endian), parameter length, parameters. Returns the frame's length, 0 when it does not fit.
inline size_t h4Command(uint8_t *out, size_t cap, uint16_t opcode, const uint8_t *params, uint8_t len)
{
  if (cap < size_t(4) + len || (len && !params)) return 0;
  out[0] = kH4Command;
  out[1] = uint8_t(opcode);
  out[2] = uint8_t(opcode >> 8);
  out[3] = len;
  for (uint8_t i = 0; i < len; ++i) out[4 + i] = params[i];
  return size_t(4) + len;
}
// An H4 ACL packet: 02, handle (12 bits) with packet boundary and broadcast flags (bits 15:12), length (little endian), data.
inline size_t h4Acl(uint8_t *out, size_t cap, uint16_t handle, uint8_t flags, const uint8_t *data, uint16_t len)
{
  if (cap < size_t(5) + len || handle > 0xeff || (len && !data)) return 0;
  const uint16_t h = uint16_t(handle | uint16_t(flags & 0xfu) << 12);
  out[0] = kH4Acl;
  out[1] = uint8_t(h);
  out[2] = uint8_t(h >> 8);
  out[3] = uint8_t(len);
  out[4] = uint8_t(len >> 8);
  for (uint16_t i = 0; i < len; ++i) out[5 + i] = data[i];
  return size_t(5) + len;
}

// The byte-stream decoder. feed() hands each complete packet to sink(type, packet, length), the packet being its header and
// payload without the indicator byte, and each IBS byte to sink(byte, nullptr, 0). A byte that cannot start a packet is skipped and
// counted (resynchronisation); a packet longer than the buffer is skipped whole and counted.
class H4Decoder {
 public:
  static constexpr size_t kMax = 4 + 1024;   // the longest header (ACL/ISO: 4) and 1024 payload bytes
  struct Stats {
    uint64_t packets = 0, ibs = 0, resyncs = 0, oversized = 0, bytes = 0;
  };

  template <class Sink> size_t feed(const uint8_t *in, size_t n, Sink &&sink)
  {
    for (size_t i = 0; i < n; ++i) {
      const uint8_t b = in[i];
      ++stats_.bytes;
      if (!type_) {
        if (isIbs(b)) {
          ++stats_.ibs;
          sink(b, static_cast<const uint8_t *>(nullptr), size_t(0));
          continue;
        }
        header_ = headerLength(b);
        if (!header_) {
          ++stats_.resyncs;
          continue;
        }
        type_ = b;
        have_ = 0;
        need_ = header_;
        skip_ = false;
        continue;
      }
      if (!skip_) buf_[have_] = b;
      ++have_;
      if (have_ < need_) continue;
      if (need_ == header_) {
        const size_t payload = payloadLength();
        need_ = header_ + payload;
        if (need_ > kMax) {
          skip_ = true;
          ++stats_.oversized;
        }
        if (payload) continue;
      }
      if (!skip_) {
        ++stats_.packets;
        sink(type_, static_cast<const uint8_t *>(buf_), have_);
      }
      type_ = 0;
    }
    return n;
  }
  bool idle() const { return type_ == 0; }
  const Stats &stats() const { return stats_; }
  void reset()
  {
    type_ = 0;
    have_ = need_ = header_ = 0;
    skip_ = false;
  }

 private:
  static size_t headerLength(uint8_t type)
  {
    switch (type) {
    case kH4Command: return 3;
    case kH4Acl: return 4;
    case kH4Sco: return 3;
    case kH4Event: return 2;
    case kH4Iso: return 4;
    default: return 0;
    }
  }
  size_t payloadLength() const
  {
    switch (type_) {
    case kH4Command: return buf_[2];
    case kH4Acl: return le16(buf_ + 2);
    case kH4Sco: return buf_[2];
    case kH4Event: return buf_[1];
    case kH4Iso: return le16(buf_ + 2) & 0x3fffu;
    default: return 0;
    }
  }
  uint8_t buf_[kMax] = {};
  uint8_t type_ = 0;
  size_t have_ = 0, need_ = 0, header_ = 0;
  bool skip_ = false;
  Stats stats_;
};

// The host's LE event mask, patched in the host-to-controller byte stream (piano-bt-lemask; docs/drivers/bluetooth.md, "LE link
// ready"). The 27.3 bluetoothd sends a type-zero controller the LE event mask 0x1f (our runtime patch adds 0x1000), which masks LE
// Data Length Change (bit 6) and LE PHY Update Complete (bit 11). Its link-ready state machine still waits for them after the
// remote features (LE_READY_WAIT_FOR_LENGTH, then _WAIT_FOR_PHY): an LE link connects and never reaches GATT. The patcher ORs both
// bits into an LE Set Event Mask (0x2001, 8 parameter bytes) that enables LE Connection Complete (bit 0) and leaves every other byte
// of the stream as it is. It is stateful, so a command split across writes is patched too; it never shifts or drops a byte. A byte
// that cannot start a packet is passed on and counted (the host's stream is well formed; the controller answers such a byte).
class H4LeMaskPatcher {
 public:
  static constexpr uint16_t kOpcode = 0x2001;
  static constexpr uint8_t kAdd0 = 0x40;   // bit 6: LE Data Length Change
  static constexpr uint8_t kAdd1 = 0x08;   // bit 11: LE PHY Update Complete
  struct Seen {
    uint64_t from = 0, to = 0;   // the host's mask and the one sent
  };
  struct Stats {
    uint64_t masks = 0, patched = 0, resyncs = 0;
  };

  // Patches data[0..n) in place when enabled. sink(seen) is called once per complete LE Set Event Mask command.
  template <class Sink> void patch(uint8_t *data, size_t n, bool enabled, Sink &&sink)
  {
    for (size_t i = 0; i < n; ++i) {
      uint8_t &b = data[i];
      if (!type_) {
        if (isIbs(b)) continue;
        header_ = headerLength(b);
        if (!header_) {
          ++stats_.resyncs;
          continue;
        }
        type_ = b;
        have_ = 0;
        mask_ = false;
        continue;
      }
      if (have_ < header_) {
        hdr_[have_++] = b;
        if (have_ < header_) continue;
        remain_ = payloadLength();
        if (type_ == kH4Command && le16(hdr_) == kOpcode && hdr_[2] == 8) {
          mask_ = true;
          enabled_ = enabled;
          seen_ = Seen{};
          at_ = 0;
        }
        if (!remain_) type_ = 0;
        continue;
      }
      if (mask_) {
        seen_.from |= uint64_t(b) << (8 * at_);
        if (at_ == 0) add_ = enabled_ && (b & 0x01);
        if (add_ && at_ == 0) b = uint8_t(b | kAdd0);
        if (add_ && at_ == 1) b = uint8_t(b | kAdd1);
        seen_.to |= uint64_t(b) << (8 * at_);
        ++at_;
      }
      if (--remain_ == 0) {
        if (mask_) {
          ++stats_.masks;
          if (seen_.to != seen_.from) ++stats_.patched;
          sink(seen_);
        }
        type_ = 0;
      }
    }
  }
  const Stats &stats() const { return stats_; }
  void reset() { type_ = 0; }

 private:
  static size_t headerLength(uint8_t type)
  {
    switch (type) {
    case kH4Command: return 3;
    case kH4Acl: return 4;
    case kH4Sco: return 3;
    case kH4Iso: return 4;
    default: return 0;   // events do not travel from the host
    }
  }
  size_t payloadLength() const
  {
    switch (type_) {
    case kH4Command: return hdr_[2];
    case kH4Acl: return le16(hdr_ + 2);
    case kH4Sco: return hdr_[2];
    case kH4Iso: return le16(hdr_ + 2) & 0x3fffu;
    default: return 0;
    }
  }
  uint8_t hdr_[4] = {};
  uint8_t type_ = 0;
  size_t header_ = 0, have_ = 0, remain_ = 0;
  bool mask_ = false, enabled_ = false, add_ = false;
  unsigned at_ = 0;
  Seen seen_;
  Stats stats_;
};

// The LE link-ready assist (piano-bt-lerdy; docs/drivers/bluetooth.md, "LE link ready"). The 27.3 bluetoothd leaves an LE link in LE_READY_WAIT_FOR_LENGTH after the remote features
// when both sides support data length extension, and in LE_READY_WAIT_FOR_PHY when both support 2M, until the controller reports
// LE Data Length Change (subevent 0x07) or LE PHY Update Complete (0x0c). It never requests either procedure itself. A controller
// (or peer) that does not run them leaves the link without GATT forever. The assist watches the controller's events and the host's
// ACL data and, only for a link that has its remote features but on which the host has not started GATT or SMP as a client, hands
// the host the event the controller would have sent had the procedure run and changed nothing: Data Length Change with the
// specification's defaults (27 octets, 328 us both ways) and PHY Update Complete with status 0 on LE 1M both ways. These are the
// link's true values when no procedure ran. Each injection is at most once per kind and step; a real event for the link cancels its
// kind. The second Data Length Change (same values) completes bluetoothd's length probe when the first one made it rescale.
// Portable, no allocation: the host tests drive it with bluetoothd's and the controller's recorded packets.
class LeReadyAssist {
 public:
  static constexpr unsigned kSlots = 8;
  static constexpr uint64_t kStepMs = 750;   // after the remote features: DLC at 1 step, PHY at 2, DLC again at 3
  static constexpr uint16_t kDefaultOctets = 27, kDefaultTimeUs = 328;
  enum : uint8_t { kInjectLength = 1, kInjectPhy = 2 };
  struct Inject {
    uint8_t bytes[16] = {};   // an H4 event, indicator first
    size_t len = 0;
    uint16_t handle = 0;
    uint8_t kind = 0, step = 0;
  };
  struct Stats {
    uint64_t links = 0, features = 0, realLength = 0, realPhy = 0, hostStarted = 0, injectedLength = 0, injectedPhy = 0,
             disconnects = 0, full = 0;
  };

  // A controller event, the packet without its H4 indicator: [code][length][parameters].
  void onEvent(const uint8_t *ev, size_t len, uint64_t nowMs)
  {
    if (len < 2 || size_t(ev[1]) + 2 != len) return;
    if (ev[0] == 0x05 && len >= 6) {   // Disconnection Complete: status, handle, reason
      if (ev[2] == 0) {
        Slot *s = find(le16(ev + 3) & 0xfffu);
        if (s) {
          *s = Slot{};
          ++stats_.disconnects;
        }
      }
      return;
    }
    if (ev[0] != 0x3e || len < 3) return;
    const uint8_t sub = ev[2];
    if ((sub == 0x01 || sub == 0x0a || sub == 0x29) && len >= 6) {   // LE (Enhanced) Connection Complete: status, handle
      if (ev[3] != 0) return;
      const uint16_t h = le16(ev + 4) & 0xfffu;
      Slot *s = find(h);
      if (!s) s = find(kFree);
      if (!s) {
        ++stats_.full;
        return;
      }
      *s = Slot{};
      s->handle = h;
      ++stats_.links;
    } else if (sub == 0x04 && len >= 14) {   // LE Read Remote Features Complete: status, handle, 8 feature bytes
      Slot *s = find(le16(ev + 4) & 0xfffu);
      if (!s || ev[3] != 0 || s->featuresAt) return;
      s->featuresAt = nowMs ? nowMs : 1;
      s->remoteLength = (ev[6] & 0x20) != 0;   // bit 5: LE Data Packet Length Extension
      s->remote2m = (ev[7] & 0x01) != 0;       // bit 8: LE 2M PHY
      ++stats_.features;
    } else if (sub == 0x07 && len >= 5) {   // LE Data Length Change: handle, ...
      Slot *s = find(le16(ev + 3) & 0xfffu);
      if (s && !s->realLength) {
        s->realLength = true;
        ++stats_.realLength;
      }
    } else if (sub == 0x0c && len >= 6) {   // LE PHY Update Complete: status, handle, ...
      Slot *s = find(le16(ev + 4) & 0xfffu);
      if (s && !s->realPhy) {
        s->realPhy = true;
        ++stats_.realPhy;
      }
    }
  }
  // The host's ACL packet without its indicator: [handle+flags][length][L2CAP length][CID][payload]. Only a first fragment's
  // L2CAP header is read: ATT client requests (Exchange MTU, Find Information, Find By Type Value, Read By Type, Read Blob, Read By
  // Group Type, Read Multiple; opcodes 0x02..0x12 even) or an SMP Pairing Request mean bluetoothd's link is ready.
  void onHostAcl(const uint8_t *acl, size_t len)
  {
    if (len < 9 || le16(acl + 2) != len - 4 || le16(acl + 4) < len - 8) return;
    const uint16_t hf = le16(acl);
    if (((hf >> 12) & 0x3u) == 0x1u) return;   // a continuing fragment
    Slot *s = find(hf & 0xfffu);
    if (!s || s->hostStarted) return;
    const uint16_t cid = le16(acl + 6);
    const uint8_t op = acl[8];
    const bool att = cid == 0x0004 && op >= 0x02 && op <= 0x12 && !(op & 1);
    const bool smp = cid == 0x0006 && op == 0x01;
    if (att || smp) {
      s->hostStarted = true;
      ++stats_.hostStarted;
    }
  }
  // The next injection due at nowMs, if any. Called by the worker between packets; returns true with one event in out.
  bool due(uint64_t nowMs, bool enabled, Inject &out)
  {
    if (!enabled) return false;
    for (Slot &s : slots_) {
      if (s.handle == kFree || !s.featuresAt || s.hostStarted) continue;
      while (s.step < 3 && nowMs >= s.featuresAt + kStepMs * (s.step + 1u)) {   // a step with nothing to do is passed over
        const uint8_t step = ++s.step;
        if ((step == 1 || step == 3) && s.remoteLength && !s.realLength) {
          lengthEvent(s.handle, out);
          out.step = step;
          ++stats_.injectedLength;
          return true;
        }
        if (step == 2 && s.remote2m && !s.realPhy) {
          phyEvent(s.handle, out);
          out.step = step;
          ++stats_.injectedPhy;
          return true;
        }
      }
    }
    return false;
  }
  const Stats &stats() const { return stats_; }
  // LE links the controller holds now (connection complete seen, no disconnection yet).
  unsigned liveLinks() const
  {
    unsigned n = 0;
    for (const Slot &s : slots_) n += s.handle != kFree;
    return n;
  }
  void reset()
  {
    for (Slot &s : slots_) s = Slot{};
  }

 private:
  static constexpr uint16_t kFree = 0xffff;
  struct Slot {
    uint16_t handle = kFree;
    uint64_t featuresAt = 0;
    uint8_t step = 0;
    bool remoteLength = false, remote2m = false, realLength = false, realPhy = false, hostStarted = false;
  };
  Slot *find(uint16_t h)
  {
    for (Slot &s : slots_)
      if (s.handle == h) return &s;
    return nullptr;
  }
  static void put16(uint8_t *p, uint16_t v)
  {
    p[0] = uint8_t(v);
    p[1] = uint8_t(v >> 8);
  }
  static void lengthEvent(uint16_t h, Inject &out)
  {
    const uint8_t e[] = {kH4Event, 0x3e, 0x0b, 0x07, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    for (size_t i = 0; i < sizeof e; ++i) out.bytes[i] = e[i];
    put16(out.bytes + 4, h);
    put16(out.bytes + 6, kDefaultOctets);
    put16(out.bytes + 8, kDefaultTimeUs);
    put16(out.bytes + 10, kDefaultOctets);
    put16(out.bytes + 12, kDefaultTimeUs);
    out.len = sizeof e;
    out.handle = h;
    out.kind = kInjectLength;
  }
  static void phyEvent(uint16_t h, Inject &out)
  {
    const uint8_t e[] = {kH4Event, 0x3e, 0x06, 0x0c, 0x00, 0, 0, 0x01, 0x01};
    for (size_t i = 0; i < sizeof e; ++i) out.bytes[i] = e[i];
    put16(out.bytes + 5, h);
    out.len = sizeof e;
    out.handle = h;
    out.kind = kInjectPhy;
  }
  Slot slots_[kSlots];
  Stats stats_;
};

// The radio's health as the host sees it (bt-radio1; docs/drivers/bluetooth.md, "Radio health"). It counts every advertising and
// inquiry report the controller sends and buckets its RSSI, so a boot can tell a deaf receiver from a quiet room without a
// bluetoothd trace: on 11-20/11-22 about 90 % of the LE reports sat at -105..-119 dBm, outside short windows that matched
// PianoWifi's background scans (host-checks 20261124-bt-pair, 20261126-bt-hid). Reports: LE Advertising Report (subevent 0x02,
// one report, RSSI after the data), LE Extended Advertising Report (0x0d, 24 fixed bytes plus data per report, RSSI at +13),
// Inquiry Result with RSSI (0x22, 14 bytes per response, RSSI at +13), Extended Inquiry Result (0x2f, RSSI at +13) and the plain
// Inquiry Result (0x02, no RSSI: counted only). Inquiry Complete (0x01) is counted so a classic search with no answer shows. RSSI
// 127 ("not available") is counted apart. No address is kept or logged.
// bt-classic2: the controller's answers to the two classic procedures the host starts are counted too, so a boot shows without a
// bluetoothd trace whether a search or a page reached the controller and how it ended: Command Status for Inquiry (0x0401) and
// Create Connection (0x0405) with the last status, ACL Connection Complete (0x03) by status (0x04 = page timeout: no answer
// heard) and incoming ACL Connection Requests (0x04; none while the host leaves page scan off).
class RadioRssi {
 public:
  // Buckets: [0] >= -60, [1] -61..-75, [2] -76..-90, [3] -91..-100, [4] <= -101 dBm.
  static constexpr unsigned kBuckets = 5;
  struct Stats {
    uint64_t le[kBuckets] = {}, classic[kBuckets] = {};
    uint64_t leReports = 0, classicResults = 0, classicNoRssi = 0, inquiries = 0, unavailable = 0, malformed = 0;
    int leBest = -128, classicBest = -128;   // the strongest RSSI seen (-128: none)
    uint64_t inquiryStarts = 0, inquiryRejects = 0, pages = 0, pageRejects = 0, connected = 0, connectFails = 0, connectRequests = 0;
    uint8_t inquiryStatus = 0xff, pageStatus = 0xff, connectStatus = 0xff;   // the last status of each (0xff: none yet)
  };

  static unsigned bucket(int rssi)
  {
    if (rssi >= -60) return 0;
    if (rssi >= -75) return 1;
    if (rssi >= -90) return 2;
    if (rssi >= -100) return 3;
    return 4;
  }

  // ev = [code][parameter length][parameters...], bytes = the whole event.
  void onEvent(const uint8_t *ev, size_t bytes)
  {
    if (bytes < 2 || size_t(ev[1]) + 2 != bytes) return;
    const uint8_t code = ev[0];
    if (code == 0x01) {
      ++stats_.inquiries;
    } else if (code == 0x0f) {
      // Command Status: [status][ncmd][opcode 2].
      if (bytes != 6) return;
      const uint16_t opcode = le16(ev + 4);
      if (opcode == 0x0401) {
        ++stats_.inquiryStarts;
        if (ev[2]) ++stats_.inquiryRejects;
        stats_.inquiryStatus = ev[2];
      } else if (opcode == 0x0405) {
        ++stats_.pages;
        if (ev[2]) ++stats_.pageRejects;
        stats_.pageStatus = ev[2];
      }
    } else if (code == 0x03) {
      // Connection Complete: [status][handle 2][addr 6][link type][encryption]; ACL only (SCO/eSCO ride on an ACL).
      if (bytes != 13) {
        ++stats_.malformed;
        return;
      }
      if (ev[11] != 0x01) return;
      if (ev[2]) ++stats_.connectFails;
      else ++stats_.connected;
      stats_.connectStatus = ev[2];
    } else if (code == 0x04) {
      // Connection Request: [addr 6][class 3][link type].
      if (bytes != 12) {
        ++stats_.malformed;
        return;
      }
      if (ev[11] == 0x01) ++stats_.connectRequests;
    } else if (code == 0x02) {
      if (bytes >= 3) stats_.classicNoRssi += ev[2];
    } else if (code == 0x22 || code == 0x2f) {
      if (bytes < 3) return;
      const unsigned n = ev[2];
      const size_t step = code == 0x22 ? 14 : 0;   // the extended result carries one response and 240 EIR bytes
      if (code == 0x2f && n != 1) {
        ++stats_.malformed;
        return;
      }
      for (unsigned i = 0; i < n; ++i) {
        const size_t at = 3 + i * step + 13;
        if (at >= bytes) {
          ++stats_.malformed;
          return;
        }
        add(int8_t(ev[at]), false);
      }
    } else if (code == 0x3e && bytes >= 4) {
      const uint8_t sub = ev[2];
      const unsigned n = ev[3];
      if (sub == 0x02) {
        // One report: [type][addr type][addr 6][data len][data][rssi]. Several reports in one event are rare and laid out per
        // field in the specification; they are counted as malformed rather than guessed.
        if (n != 1 || bytes < 4 + 9) {
          ++stats_.malformed;
          return;
        }
        const size_t dataLen = ev[4 + 8];
        const size_t at = 4 + 9 + dataLen;
        if (at >= bytes) {
          ++stats_.malformed;
          return;
        }
        add(int8_t(ev[at]), true);
      } else if (sub == 0x0d) {
        size_t o = 4;
        for (unsigned i = 0; i < n; ++i) {
          if (bytes - o < 24 || ev[o + 23] > bytes - o - 24) {
            ++stats_.malformed;
            return;
          }
          add(int8_t(ev[o + 13]), true);
          o += 24 + ev[o + 23];
        }
      }
    }
  }
  const Stats &stats() const { return stats_; }

 private:
  void add(int rssi, bool le)
  {
    if (le) ++stats_.leReports;
    else ++stats_.classicResults;
    if (rssi == 127) {
      ++stats_.unavailable;
      return;
    }
    (le ? stats_.le : stats_.classic)[bucket(rssi)]++;
    int &best = le ? stats_.leBest : stats_.classicBest;
    if (rssi > best) best = rssi;
  }
  Stats stats_;
};

// What the H4 stream carries for Bluetooth audio (bt-audio1; docs/drivers/bluetooth-audio-analysis.md, "Kernel audio counters").
// Counts only: no payload, address, name or key is kept. Per direction: ACL, SCO and ISO packets and bytes. From the controller: its
// Read Buffer Size reply (the BR/EDR ACL and SCO packet lengths and counts bluetoothd works with), Number Of Completed Packets
// attributed per link (a BR/EDR ACL handle from Connection Complete, a synchronous handle, anything else: LE), Data Buffer
// Overflow, and Synchronous Connection Complete / Changed (status, link type, air mode, RX/TX packet lengths). From the host: the
// voice setting it writes (0x0c26) and its synchronous set-up commands by opcode, legacy Setup/Accept Synchronous Connection
// (0x0428/0x0429: the last packet types and voice setting or content format) or the enhanced ones (0x043d/0x043e: the last input and
// output data paths, 0x00 = HCI). The BR/EDR ACL packets the host has sent and the controller not yet completed are tracked per
// link, with their peak: an A2DP stream whose credits stop coming back sits at the controller's buffer count. SCO packets from the
// controller whose packet status flags are not 0 (possibly invalid, no data, partly lost) are counted apart. A synchronous link that
// completed, with SCO from the host and none from the controller, means the controller routes voice somewhere other than HCI.
// Portable, no allocation; the host tests drive it with the packets the H4 decoders hand out (indicator stripped).
class H4AudioStats {
 public:
  static constexpr unsigned kLinks = 4;
  static constexpr uint16_t kNone16 = 0xffff;
  static constexpr uint8_t kNone8 = 0xff;
  struct Stats {
    uint64_t aclTx = 0, aclRx = 0, aclTxBytes = 0, aclRxBytes = 0;
    uint64_t scoTx = 0, scoRx = 0, scoTxBytes = 0, scoRxBytes = 0, scoRxFlagged = 0, isoTx = 0, isoRx = 0;
    uint64_t bredrTx = 0, bredrDone = 0, bredrPeak = 0, syncDone = 0, otherDone = 0, overDone = 0, completedEvents = 0;
    uint64_t setupLegacy = 0, acceptLegacy = 0, setupEnhanced = 0, acceptEnhanced = 0;
    uint64_t syncComplete = 0, syncFailed = 0, syncChanged = 0, overflows = 0, malformed = 0, full = 0;
    bool buffers = false;   // Read Buffer Size answered with status 0
    uint16_t aclLength = 0, aclCount = 0, scoCount = 0;
    uint8_t scoLength = 0;
    uint16_t maxAclTx = 0, maxScoTx = 0, maxScoRx = 0;
    uint16_t voiceSetting = kNone16;                     // the last Write Voice Setting
    uint16_t packetTypes = kNone16, voiceOrFormat = kNone16;   // the last legacy set-up/accept
    uint8_t inPath = kNone8, outPath = kNone8;           // the last enhanced set-up/accept
    uint8_t status = kNone8, linkType = kNone8, airMode = kNone8, interval = 0;   // the last Synchronous Connection Complete
    uint16_t rxLength = 0, txLength = 0;
    uint16_t maxLatency = kNone16;   // the last set-up/accept's maximum latency (ms) and retransmission effort
    uint8_t retransmission = kNone8;
    uint64_t vendorCommands = 0;     // host commands with OGF 0x3f (a vendor backend that should be idle on a type-zero controller)
    uint16_t lastVendor = 0;
  };

  // A packet from the host: [header][payload], without the H4 indicator.
  void onHost(uint8_t type, const uint8_t *p, size_t n)
  {
    if (type == kH4Acl && n >= 4 && size_t(le16(p + 2)) + 4 == n) {
      const uint16_t len = le16(p + 2);
      ++s_.aclTx;
      s_.aclTxBytes += len;
      if (len > s_.maxAclTx) s_.maxAclTx = len;
      if (Link *l = find(acl_, le16(p) & 0xfffu)) {
        ++s_.bredrTx;
        ++l->outstanding;
        const uint64_t out = outstanding();
        if (out > s_.bredrPeak) s_.bredrPeak = out;
      }
    } else if (type == kH4Sco && n >= 3 && size_t(p[2]) + 3 == n) {
      ++s_.scoTx;
      s_.scoTxBytes += p[2];
      if (p[2] > s_.maxScoTx) s_.maxScoTx = p[2];
    } else if (type == kH4Iso && n >= 4) {
      ++s_.isoTx;
    } else if (type == kH4Command && n >= 3 && size_t(p[2]) + 3 == n) {
      command(le16(p), p + 3, p[2]);
    }
  }

  // A packet from the controller: [header][payload], without the H4 indicator.
  void onController(uint8_t type, const uint8_t *p, size_t n)
  {
    if (type == kH4Acl && n >= 4 && size_t(le16(p + 2)) + 4 == n) {
      ++s_.aclRx;
      s_.aclRxBytes += le16(p + 2);
    } else if (type == kH4Sco && n >= 3 && size_t(p[2]) + 3 == n) {
      ++s_.scoRx;
      s_.scoRxBytes += p[2];
      if (p[2] > s_.maxScoRx) s_.maxScoRx = p[2];
      if ((le16(p) >> 12) & 0x3u) ++s_.scoRxFlagged;
    } else if (type == kH4Iso && n >= 4) {
      ++s_.isoRx;
    } else if (type == kH4Event && n >= 2 && size_t(p[1]) + 2 == n) {
      event(p[0], p + 2, p[1]);
    }
  }

  uint64_t outstanding() const
  {
    uint64_t sum = 0;
    for (const Link &l : acl_)
      if (l.handle != kFree) sum += l.outstanding;
    return sum;
  }
  unsigned bredrLinks() const { return count(acl_); }
  unsigned syncLinks() const { return count(sync_); }
  const Stats &stats() const { return s_; }
  // Bumped by every synchronous set-up command, synchronous event and buffer reply (the driver logs those as they come).
  uint64_t changes() const { return changes_; }
  // A new session or an HCI reset: the controller holds no link and no packet any more; the counters stay.
  void reset()
  {
    for (Link &l : acl_) l = Link{};
    for (Link &l : sync_) l = Link{};
  }

 private:
  static constexpr uint16_t kFree = 0xffff;
  struct Link {
    uint16_t handle = kFree;
    uint64_t outstanding = 0;
  };
  static Link *find(Link (&links)[kLinks], uint16_t h)
  {
    for (Link &l : links)
      if (l.handle == h) return &l;
    return nullptr;
  }
  static unsigned count(const Link (&links)[kLinks])
  {
    unsigned n = 0;
    for (const Link &l : links) n += l.handle != kFree;
    return n;
  }
  void add(Link (&links)[kLinks], uint16_t h)
  {
    Link *l = find(links, h);
    if (!l) l = find(links, kFree);
    if (!l) {
      ++s_.full;
      return;
    }
    *l = Link{};
    l->handle = h;
  }
  void command(uint16_t opcode, const uint8_t *q, uint8_t len)
  {
    if ((opcode >> 10) == 0x3f) {
      ++s_.vendorCommands;
      s_.lastVendor = opcode;
    }
    if (opcode == 0x0c26 && len == 2) {   // Write Voice Setting
      s_.voiceSetting = le16(q);
      ++changes_;
    } else if (opcode == 0x0428 && len == 17) {   // Setup Synchronous Connection: handle, bandwidths, latency, voice, retx, types
      ++s_.setupLegacy;
      s_.voiceOrFormat = le16(q + 12);
      s_.packetTypes = le16(q + 15);
      s_.maxLatency = le16(q + 10);
      s_.retransmission = q[14];
      ++changes_;
    } else if (opcode == 0x0429 && len == 21) {   // Accept Synchronous Connection Request: address, bandwidths, latency, format, ...
      ++s_.acceptLegacy;
      s_.voiceOrFormat = le16(q + 16);
      s_.packetTypes = le16(q + 19);
      s_.maxLatency = le16(q + 14);
      s_.retransmission = q[18];
      ++changes_;
    } else if (opcode == 0x043d && len == 59) {   // Enhanced Setup Synchronous Connection: data paths at 50/51, packet types at 56
      ++s_.setupEnhanced;
      s_.inPath = q[50];
      s_.outPath = q[51];
      s_.packetTypes = le16(q + 56);
      s_.maxLatency = le16(q + 54);
      s_.retransmission = q[58];
      ++changes_;
    } else if (opcode == 0x043e && len == 63) {   // Enhanced Accept: an address instead of the handle, so 4 bytes later
      ++s_.acceptEnhanced;
      s_.inPath = q[54];
      s_.outPath = q[55];
      s_.packetTypes = le16(q + 60);
      s_.maxLatency = le16(q + 58);
      s_.retransmission = q[62];
      ++changes_;
    } else if (opcode == 0x0428 || opcode == 0x0429 || opcode == 0x043d || opcode == 0x043e || opcode == 0x0c26) {
      ++s_.malformed;
    }
  }
  void event(uint8_t code, const uint8_t *q, uint8_t len)
  {
    switch (code) {
    case 0x0e:   // Command Complete: ncmd, opcode, return parameters
      if (len >= 4 && le16(q + 1) == 0x1005) {   // Read Buffer Size: status, ACL length, SCO length, ACL count, SCO count
        if (len >= 11 && q[3] == 0) {
          s_.buffers = true;
          s_.aclLength = le16(q + 4);
          s_.scoLength = q[6];
          s_.aclCount = le16(q + 7);
          s_.scoCount = le16(q + 9);
        }
        ++changes_;
      } else if (len >= 4 && le16(q + 1) == 0x0c03 && q[3] == 0) {   // Reset
        reset();
      }
      break;
    case 0x03:   // Connection Complete: status, handle, address, link type (1 = ACL), encryption
      if (len == 11 && q[0] == 0 && q[9] == 0x01) add(acl_, le16(q + 1) & 0xfffu);
      else if (len != 11) ++s_.malformed;
      break;
    case 0x05:   // Disconnection Complete: status, handle, reason. Packets still in the controller are flushed with the link.
      if (len == 4 && q[0] == 0) {
        const uint16_t h = le16(q + 1) & 0xfffu;
        if (Link *l = find(acl_, h)) *l = Link{};
        if (Link *l = find(sync_, h)) *l = Link{};
      }
      break;
    case 0x13: {   // Number Of Completed Packets: count, then (handle, completed) pairs
      if (len < 1 || size_t(len) != 1 + 4u * q[0]) {
        ++s_.malformed;
        break;
      }
      ++s_.completedEvents;
      for (unsigned i = 0; i < q[0]; ++i) {
        const uint16_t h = le16(q + 1 + 4 * i) & 0xfffu, done = le16(q + 3 + 4 * i);
        if (Link *l = find(acl_, h)) {
          const uint64_t take = done < l->outstanding ? done : l->outstanding;
          l->outstanding -= take;
          s_.bredrDone += take;
          s_.overDone += done - take;
        } else if (find(sync_, h)) {
          s_.syncDone += done;
        } else {
          s_.otherDone += done;
        }
      }
      break;
    }
    case 0x1a:   // Data Buffer Overflow: link type
      ++s_.overflows;
      ++changes_;
      break;
    case 0x2c:   // Synchronous Connection Complete: status, handle, address, link type, interval, window, RX/TX length, air mode
      if (len != 17) {
        ++s_.malformed;
        break;
      }
      s_.status = q[0];
      s_.linkType = q[9];
      s_.interval = q[10];
      s_.rxLength = le16(q + 12);
      s_.txLength = le16(q + 14);
      s_.airMode = q[16];
      if (q[0] == 0) {
        ++s_.syncComplete;
        add(sync_, le16(q + 1) & 0xfffu);
      } else {
        ++s_.syncFailed;
      }
      ++changes_;
      break;
    case 0x2d:   // Synchronous Connection Changed: status, handle, interval, window, RX/TX length
      if (len != 9) {
        ++s_.malformed;
        break;
      }
      ++s_.syncChanged;
      if (q[0] == 0) {
        s_.interval = q[3];
        s_.rxLength = le16(q + 5);
        s_.txLength = le16(q + 7);
      }
      ++changes_;
      break;
    default:
      break;
    }
  }
  Link acl_[kLinks], sync_[kLinks];
  Stats s_;
  uint64_t changes_ = 0;
};

// The host's synchronous packet types (piano-bt-scotypes; bt-audio HFP-RUN2). bluetoothd sets up every call with the legacy Setup /
// Accept Synchronous Connection (0x0428 / 0x0429, confirmed by bt-audio1 on the tablet: setup legacy=1/0 enhanced=0/0) and packet
// types 0x02be (HV2, HV3, EV3, EV4, EV5, 2-EV3, 2-EV5). A nonzero override replaces those two bytes (0x0428 parameter offset 15,
// 0x0429 offset 19), so a test can offer SCO HV3 only (0x03c4), eSCO EV3 only (0x03c8) or any other mask on the running system;
// 0 leaves the stream as it is. Same length and opcode: the controller's Command Status and Synchronous Connection Complete still
// answer the host's own command. The override is latched when a command's header completes, so a change mid-command never splits
// a value. Stateful across split writes; it never shifts or drops a byte. The enhanced variants (0x043d/0x043e) are left alone
// (bluetoothd sends none).
class H4ScoTypesPatcher {
 public:
  static constexpr uint16_t kSetup = 0x0428, kAccept = 0x0429;
  struct Seen {
    uint16_t opcode = 0, from = 0, to = 0;   // the host's packet types and the ones sent
  };
  struct Stats {
    uint64_t commands = 0, patched = 0, resyncs = 0;
  };

  template <class Sink> void patch(uint8_t *data, size_t n, uint16_t types, Sink &&sink)
  {
    for (size_t i = 0; i < n; ++i) {
      uint8_t &b = data[i];
      if (!type_) {
        if (isIbs(b)) continue;
        header_ = headerLength(b);
        if (!header_) {
          ++stats_.resyncs;
          continue;
        }
        type_ = b;
        have_ = 0;
        continue;
      }
      if (have_ < header_) {
        hdr_[have_++] = b;
        if (have_ < header_) continue;
        remain_ = payloadLength();
        pos_ = 0;
        at_ = kNone;
        if (type_ == kH4Command) {
          const uint16_t op = le16(hdr_);
          if (op == kSetup && hdr_[2] == 17) at_ = 15;
          else if (op == kAccept && hdr_[2] == 21) at_ = 19;
          if (at_ != kNone) {
            seen_ = Seen{};
            seen_.opcode = op;
            types_ = types;
          }
        }
        if (!remain_) type_ = 0;
        continue;
      }
      if (at_ != kNone && (pos_ == at_ || pos_ == at_ + 1)) {
        const unsigned shift = pos_ == at_ ? 0 : 8;
        seen_.from = uint16_t(seen_.from | b << shift);
        if (types_) b = uint8_t(types_ >> shift);
        seen_.to = uint16_t(seen_.to | b << shift);
      }
      ++pos_;
      if (--remain_ == 0) {
        if (at_ != kNone) {
          ++stats_.commands;
          if (seen_.to != seen_.from) ++stats_.patched;
          sink(seen_);
        }
        type_ = 0;
      }
    }
  }
  const Stats &stats() const { return stats_; }
  void reset() { type_ = 0; }

 private:
  static constexpr size_t kNone = ~size_t(0);
  static size_t headerLength(uint8_t type)
  {
    switch (type) {
    case kH4Command: return 3;
    case kH4Acl: return 4;
    case kH4Sco: return 3;
    case kH4Iso: return 4;
    default: return 0;   // events do not travel from the host
    }
  }
  size_t payloadLength() const
  {
    switch (type_) {
    case kH4Command: return hdr_[2];
    case kH4Acl: return le16(hdr_ + 2);
    case kH4Sco: return hdr_[2];
    case kH4Iso: return le16(hdr_ + 2) & 0x3fffu;
    default: return 0;
    }
  }
  uint8_t hdr_[4] = {};
  uint8_t type_ = 0;
  size_t header_ = 0, have_ = 0, remain_ = 0, pos_ = 0, at_ = kNone;
  uint16_t types_ = 0;
  Seen seen_;
  Stats stats_;
};

// The voice data path of the host's synchronous set-up (piano-bt-esco-hci; docs/drivers/bluetooth.md, "HFP voice path").
// bluetoothd sets up every call with the legacy Setup / Accept Synchronous Connection (0x0428 / 0x0429), which names no data path:
// the controller then routes voice wherever its own default points. The WCN7860 has an HCI path and a vendor (non-HCI, SoC audio)
// path; Linux never relies on the default on this chip and always sends the enhanced variants with input and output data path
// 0x00 (HCI). With the switch on, the filter sends a legacy command whose voice setting is CVSD with 16-bit linear samples
// (0x0060), or a transparent air mode (bits 0-1 = 3), as Enhanced Setup / Accept Synchronous Connection (0x043d / 0x043e) with
// the same handle or address, bandwidths, maximum latency, packet types and retransmission effort, coding formats from the Core
// specification (air CVSD 0x02 or transparent 0x03; host side linear PCM 0x04, 16-bit two's complement, or transparent) and both
// data paths 0x00. Any other voice setting goes out unchanged (counted as skipped). The controller's Command Status (or Command
// Complete) for a converted command carries the enhanced opcode; the filter writes the legacy opcode back into it, so bluetoothd
// sees the answer to the command it sent. The Synchronous Connection Complete event is the same for both variants.
// Wideband (piano-bt-wbs): the wbs argument arms the mSBC detection — every conversion names the air coding it sent
// in Seen::air (H4Wbs::kAirCvsd / kAirTransparent), and while wbs is on a transparent (mSBC) conversion is counted
// in Stats::msbc. The wideband lane's conversion is the same code as the CVSD one: the transparent parameters (air
// coding transparent 0x03 both ways, host coding transparent, codec frame 60, 8000 B/s, transport unit 1) and the
// host's eSCO T2/T1 latency and packet types pass exactly as without the switch, so the wire bytes never depend on
// it; a CVSD call is untouched either way.
// Host side: a stream filter (the converted command is longer, so it writes to its own buffer of outCap(n) bytes), stateful
// across split writes. A command header is held until its opcode is known only while the switch is on; with the switch off the
// output is the input, byte for byte. Controller side: in place. While a converted command waits for its answer, the bytes of an
// event up to its opcode are held back from the host (holdBack(), at most 6), so the opcode can still be rewritten when it arrives
// split across reads. An HCI Reset's Command Complete or reset() forgets the waiting commands.
class H4SyncEnhancer {
 public:
  static constexpr uint16_t kSetup = 0x0428, kAccept = 0x0429, kEnhancedSetup = 0x043d, kEnhancedAccept = 0x043e;
  static constexpr uint8_t kSetupLen = 17, kAcceptLen = 21, kEnhancedSetupLen = 59, kEnhancedAcceptLen = 63;
  // A 21-byte H4 set-up becomes 63 bytes and a 25-byte accept 67: the output never exceeds three times the input plus one held command.
  static constexpr size_t outCap(size_t in) { return 3 * in + 4 + kEnhancedAcceptLen; }
  struct Seen {
    uint16_t opcode = 0, sent = 0, voice = 0;   // the host's opcode, the one that went out, the command's voice setting
    uint8_t air = 0;                            // a conversion's air coding: H4Wbs::kAirCvsd / kAirTransparent, else 0
  };
  struct Stats {
    uint64_t commands = 0, converted = 0, skipped = 0, mapped = 0, resyncs = 0, msbc = 0;   // msbc: transparent conversions while wbs is on
    uint8_t lastStatus = 0xff;   // the status of the last mapped answer
  };

  // Host -> controller: in[0..n) to out (cap >= outCap(n)); returns the bytes written. sink(seen) once per legacy command seen
  // while the switch was on (converted or skipped). wbs arms the mSBC counting; the bytes are the same either way.
  template <class Sink> size_t host(const uint8_t *in, size_t n, uint8_t *out, size_t cap, bool enabled, bool wbs, Sink &&sink)
  {
    size_t w = 0;
    auto put = [&](uint8_t b) {
      if (w < cap) out[w++] = b;
    };
    for (size_t i = 0; i < n; ++i) {
      const uint8_t b = in[i];
      if (!tType_) {
        if (isIbs(b)) {
          put(b);
          continue;
        }
        tHeader_ = headerLength(b, false);
        if (!tHeader_) {
          ++stats_.resyncs;
          put(b);
          continue;
        }
        tType_ = b;
        tHave_ = 0;
        holding_ = b == kH4Command && enabled;
        capture_ = false;
        hold_[0] = b;
        holdLen_ = 1;
        if (!holding_) put(b);
        continue;
      }
      if (tHave_ < tHeader_) {
        tHdr_[tHave_++] = b;
        if (holding_) hold_[holdLen_++] = b;
        else put(b);
        if (tHave_ < tHeader_) continue;
        tRemain_ = payloadLength(tType_, tHdr_);
        if (holding_) {
          const uint16_t op = le16(tHdr_);
          capture_ = (op == kSetup && tHdr_[2] == kSetupLen) || (op == kAccept && tHdr_[2] == kAcceptLen);
          if (!capture_) {
            for (size_t k = 0; k < holdLen_; ++k) put(hold_[k]);
            holding_ = false;
          }
        }
        if (!tRemain_) tType_ = 0;
        continue;
      }
      if (capture_) hold_[holdLen_++] = b;
      else put(b);
      if (--tRemain_ == 0) {
        if (capture_) {
          Seen seen;
          w += emit(out + w, cap - w, seen, wbs);
          ++stats_.commands;
          sink(seen);
          capture_ = holding_ = false;
        }
        tType_ = 0;
      }
    }
    return w;
  }

  // Controller -> host, in place: buf[from..to) are the bytes new since the last call; buf[from - 1] may be rewritten, which
  // holdBack() guarantees is still the event's previous byte.
  void controller(uint8_t *buf, size_t from, size_t to)
  {
    for (size_t i = from; i < to; ++i) {
      const uint8_t b = buf[i];
      if (!rType_) {
        if (isIbs(b)) continue;
        rHeader_ = headerLength(b, true);
        if (!rHeader_) continue;
        rType_ = b;
        rPos_ = 1;
        waitingAtStart_ = b == kH4Event && (pendSetup_ || pendAccept_);
        continue;
      }
      const size_t k = rPos_++;   // the byte's index in the packet, the indicator being 0
      if (k <= 4) rHdr_[k - 1] = b;
      if (k == rHeader_) {
        rRemain_ = payloadLength(rType_, rHdr_);
        if (!rRemain_) rType_ = 0;
        continue;
      }
      if (k < rHeader_) continue;
      if (rType_ == kH4Event) answer(buf, i, k, b);
      if (--rRemain_ == 0) rType_ = 0;
    }
  }

  // Trailing controller bytes the host must not get yet: the event being received, up to its opcode, while a converted command
  // waits for its answer.
  size_t holdBack() const
  {
    if (!rType_ || rType_ != kH4Event || !waitingAtStart_) return 0;
    const uint8_t code = rPos_ > 1 ? rHdr_[0] : 0;
    if (code && code != kEvCommandStatus && code != kEvCommandComplete) return 0;
    const size_t opHi = code == kEvCommandComplete ? 5 : 6;
    return rPos_ <= opHi ? rPos_ : 0;
  }
  unsigned waiting() const { return pendSetup_ + pendAccept_; }
  const Stats &stats() const { return stats_; }
  void reset()
  {
    tType_ = rType_ = 0;
    holding_ = capture_ = false;
    pendSetup_ = pendAccept_ = 0;
  }

 private:
  static size_t headerLength(uint8_t type, bool events)
  {
    switch (type) {
    case kH4Command: return 3;
    case kH4Acl: return 4;
    case kH4Sco: return 3;
    case kH4Iso: return 4;
    case kH4Event: return events ? 2 : 0;
    default: return 0;
    }
  }
  static size_t payloadLength(uint8_t type, const uint8_t *h)
  {
    switch (type) {
    case kH4Command: return h[2];
    case kH4Acl: return le16(h + 2);
    case kH4Sco: return h[2];
    case kH4Event: return h[1];
    case kH4Iso: return le16(h + 2) & 0x3fffu;
    default: return 0;
    }
  }
  static void put16(uint8_t *p, uint16_t v)
  {
    p[0] = uint8_t(v);
    p[1] = uint8_t(v >> 8);
  }
  static void put32(uint8_t *p, uint32_t v)
  {
    put16(p, uint16_t(v));
    put16(p + 2, uint16_t(v >> 16));
  }
  // The held legacy command (hold_[0..holdLen_)) as it goes out; returns the bytes written to out. The wire bytes never
  // depend on wbs (the transparent branch is already the mSBC lane); wbs only names and counts it.
  size_t emit(uint8_t *out, size_t cap, Seen &seen, bool wbs)
  {
    const uint16_t op = le16(hold_ + 1);
    const bool setup = op == kSetup;
    const uint8_t *q = hold_ + 4;
    const uint16_t voice = le16(q + (setup ? 12 : 16));
    seen.opcode = seen.sent = op;
    seen.voice = voice;
    const bool cvsd = voice == 0x0060, transparent = (voice & 0x3u) == 0x3u;
    const size_t head = setup ? 10 : 14;   // handle + bandwidths, or address + bandwidths
    const uint8_t len = setup ? kEnhancedSetupLen : kEnhancedAcceptLen;
    if ((!cvsd && !transparent) || cap < size_t(4) + len) {
      ++stats_.skipped;
      const size_t m = holdLen_ <= cap ? holdLen_ : cap;
      for (size_t k = 0; k < m; ++k) out[k] = hold_[k];
      return m;
    }
    const uint16_t latency = le16(q + (setup ? 10 : 14)), types = le16(q + (setup ? 15 : 19));
    const uint8_t retx = q[setup ? 14 : 18];
    const uint16_t sent = setup ? kEnhancedSetup : kEnhancedAccept;
    uint8_t *p = out;
    p[0] = kH4Command;
    put16(p + 1, sent);
    p[3] = len;
    p += 4;
    for (size_t k = 0; k < len; ++k) p[k] = k < head ? q[k] : 0;
    uint8_t *t = p + head;
    t[0] = cvsd ? 0x02 : 0x03;   // transmit coding format (air): CVSD or transparent; company and vendor codec 0
    t[5] = t[0];                 // receive coding format
    put16(t + 10, 60);           // transmit / receive codec frame size
    put16(t + 12, 60);
    const uint32_t hostRate = cvsd ? 16000 : 8000;   // host side: 8 kHz x 16 bit, or the transparent air rate
    put32(t + 14, hostRate);     // input / output bandwidth
    put32(t + 18, hostRate);
    t[22] = cvsd ? 0x04 : 0x03;  // input / output coding format: linear PCM, or transparent
    t[27] = t[22];
    put16(t + 32, 16);           // input / output coded data size (bits)
    put16(t + 34, 16);
    t[36] = 2;                   // input / output PCM data format: two's complement
    t[37] = 2;
    t[38] = 0;                   // input / output PCM sample payload MSB position
    t[39] = 0;
    t[40] = 0x00;                // input / output data path: HCI
    t[41] = 0x00;
    t[42] = cvsd ? 16 : 1;       // input / output transport unit size
    t[43] = t[42];
    put16(t + 44, latency);
    put16(t + 46, types);
    t[48] = retx;
    if (setup) ++pendSetup_;
    else ++pendAccept_;
    ++stats_.converted;
    seen.sent = sent;
    seen.air = transparent ? H4Wbs::kAirTransparent : H4Wbs::kAirCvsd;
    if (wbs && transparent) ++stats_.msbc;
    return size_t(4) + len;
  }
  // Event byte k (k >= 3) of the packet being received at buf[i].
  void answer(uint8_t *buf, size_t i, size_t k, uint8_t b)
  {
    const uint8_t code = rHdr_[0];
    if (k == 3 && code == kEvCommandStatus) status_ = b;
    const bool cs = code == kEvCommandStatus && rHdr_[1] == 4, cc = code == kEvCommandComplete && rHdr_[1] >= 3;
    const size_t opLo = cs ? 5 : 4;
    if (!(cs || cc)) return;
    if (k == opLo) opLo_ = b;
    if (k == opLo + 1) {
      const uint16_t op = uint16_t(opLo_ | b << 8);
      if (cc && op == 0x0c03) pendSetup_ = pendAccept_ = 0;   // HCI Reset: nothing waits any more
      if (waitingAtStart_ && i > 0 && b == 0x04) {
        if (opLo_ == 0x3d && pendSetup_) {
          buf[i - 1] = 0x28;
          --pendSetup_;
          mapped(cs);
        } else if (opLo_ == 0x3e && pendAccept_) {
          buf[i - 1] = 0x29;
          --pendAccept_;
          mapped(cs);
        }
      }
    }
    if (cc && k == 6 && mappedCc_) {
      stats_.lastStatus = b;
      mappedCc_ = false;
    }
  }
  void mapped(bool cs)
  {
    ++stats_.mapped;
    if (cs) stats_.lastStatus = status_;
    else mappedCc_ = true;
  }
  // host side
  uint8_t tHdr_[4] = {}, hold_[4 + kAcceptLen] = {};
  uint8_t tType_ = 0;
  size_t tHeader_ = 0, tHave_ = 0, tRemain_ = 0, holdLen_ = 0;
  bool holding_ = false, capture_ = false;
  // controller side
  uint8_t rHdr_[4] = {};
  uint8_t rType_ = 0, opLo_ = 0, status_ = 0;
  size_t rHeader_ = 0, rPos_ = 0, rRemain_ = 0;
  bool waitingAtStart_ = false, mappedCc_ = false;
  unsigned pendSetup_ = 0, pendAccept_ = 0;
  Stats stats_;
};

// bt-sco-split (2026-11-30-bt-hfp MORNING-FINDINGS.md, finding 2): the controller coalesces synchronous rx packets. The tablet's
// HFP call negotiated rx-len 60, but the controller shipped every SCO packet as exactly 120 B at ~133/s while bluetoothd expects
// 60 B at ~266/s; the kext re-framed nothing and the uplink take was 96 % zeros. With the switch on, this rx filter re-frames each
// H4 SCO packet whose payload is exactly 2 x the negotiated rx packet length as two packets of that length (the same handle and
// packet-status flags, the header rebuilt for each half, the first half first); any other packet passes as it came. The negotiated
// length is tracked from the controller's own Synchronous Connection Complete (0x2c) / Changed (0x2d) events, as H4AudioStats sees
// them. Everything downstream (the decoder and its audio counters, the host) sees the split stream. Portable, no allocation: a
// stream filter stateful across split writes that never shifts or drops a byte (an IBS byte or one that cannot start a packet
// passes through); with the switch off the output is the input, byte for byte.
class H4ScoSplitter {
 public:
  // The worst total output for in input bytes of one stream: a split adds 4 bytes (one extra header) and the smallest splittable
  // packet is 6 bytes (indicator, 3-byte header, 2-byte payload). A caller sizes its buffer with it; feed() itself never writes
  // more than its cap.
  static constexpr size_t worstOut(size_t in) { return in + 4 * ((in + 5) / 6); }
  struct Seen {
    uint16_t handle = 0;   // the handle and packet-status flags, as received
    uint16_t rxLen = 0;    // the negotiated rx packet length the packet was split to
  };
  struct Stats {
    uint64_t split = 0, oddLen = 0;   // packets split; packets passed while armed whose length was neither rx-len nor 2 x rx-len
  };
  struct Fed {
    size_t in = 0, out = 0;   // the input bytes consumed and the output bytes written
  };

  // Controller -> host: consumes what of in[0..n) it can emit into out (cap bytes) and reports both counts. A completed SCO
  // packet goes out whole or waits for room in the next call (the rest of the input waits with it); everything else passes byte
  // for byte. sink(seen) once per split packet, when it is emitted.
  template <class Sink> Fed feed(const uint8_t *in, size_t n, uint8_t *out, size_t cap, bool enabled, Sink &&sink)
  {
    size_t w = 0, i = 0;
    if (full_ && !emit(out, cap, w, enabled, sink)) return {};   // still no room: the stream waits unchanged
    for (; i < n;) {
      if (full_) break;   // a packet that could not go out blocks the stream until the next call
      const uint8_t b = in[i];
      if (!type_) {
        if (w >= cap) break;   // a passing byte needs room
        if (isIbs(b) || !(header_ = headerLength(b))) {
          out[w++] = b;
          ++i;
          continue;
        }
        type_ = b;
        sco_ = b == kH4Sco;
        have_ = 0;
      }
      if (sco_) {   // a SCO packet is buffered whole: the split is decided at its last byte
        scoBuf_[have_++] = b;
        ++i;
        if (have_ < header_ + 1) continue;
        const size_t len = scoBuf_[3];
        if (have_ < size_t(4) + len) continue;
        full_ = true;
        if (!emit(out, cap, w, enabled, sink)) break;
        continue;
      }
      // Everything else passes byte for byte; a synchronous set-up answer sets the negotiated rx packet length. hdr_ carries
      // the indicator first, so a header here is headerLength() + 1 bytes.
      if (have_ < header_ + 1) {
        if (w >= cap) break;
        hdr_[have_++] = b;
        out[w++] = b;
        ++i;
        if (have_ == header_ + 1) {
          remain_ = payloadLength(type_, hdr_ + 1);
          if (type_ == kH4Event) {
            code_ = hdr_[1];
            plen_ = hdr_[2];
          }
          if (!remain_) type_ = 0;
        }
        continue;
      }
      if (w >= cap) break;
      if (type_ == kH4Event) {
        if (plen_ == 17 && code_ == 0x2c) {   // [status][handle 2][address 6][link type][interval][window][rx-len 2][tx-len 2][air]
          if (remain_ == 5) rxLo_ = b;
          if (remain_ == 4) rxLen_ = uint16_t(rxLo_ | b << 8);
        } else if (plen_ == 9 && code_ == 0x2d) {   // [status][handle 2][interval][window][rx-len 2][tx-len 2], on success only
          if (remain_ == 9) st2d_ = b;
          if (st2d_ == 0 && remain_ == 4) rxLo_ = b;
          if (st2d_ == 0 && remain_ == 3) rxLen_ = uint16_t(rxLo_ | b << 8);
        }
      }
      out[w++] = b;
      ++i;
      if (--remain_ == 0) type_ = 0;
    }
    return {i, w};
  }
  bool idle() const { return type_ == 0 && !full_; }
  const Stats &stats() const { return stats_; }
  void reset() { type_ = 0; have_ = 0; full_ = false; }   // a new stream; the counters and the negotiated length stay

 private:
  // The completed packet in scoBuf_ (scoBuf_[0..have_)) to out, whole: split when armed and its payload is 2 x rx-len, else as it
  // came (an unexpected length counts odd). false when cap has no room for it.
  template <class Sink> bool emit(uint8_t *out, size_t cap, size_t &w, bool enabled, Sink &&sink)
  {
    const size_t len = scoBuf_[3];
    const bool doubled = enabled && rxLen_ > 0 && len == size_t(2) * rxLen_;
    const size_t need = size_t(4) + len + (doubled ? 4 : 0);
    if (cap - w < need) return false;
    const uint8_t head[4] = {kH4Sco, scoBuf_[1], scoBuf_[2], uint8_t(rxLen_)};
    if (doubled) {
      for (unsigned h = 0; h < 2; ++h) {
        for (size_t k = 0; k < 4; ++k) out[w++] = head[k];
        for (size_t k = 0; k < rxLen_; ++k) out[w++] = scoBuf_[4 + h * rxLen_ + k];
      }
      ++stats_.split;
      Seen s;
      s.handle = le16(scoBuf_ + 1);
      s.rxLen = rxLen_;
      sink(s);
    } else {
      for (size_t k = 0; k < size_t(4) + len; ++k) out[w++] = scoBuf_[k];
      if (enabled && rxLen_ > 0 && len != rxLen_) ++stats_.oddLen;
    }
    have_ = 0;
    type_ = 0;
    full_ = false;
    return true;
  }
  static size_t headerLength(uint8_t type)
  {
    switch (type) {
    case kH4Command: return 3;
    case kH4Acl: return 4;
    case kH4Sco: return 3;
    case kH4Event: return 2;
    case kH4Iso: return 4;
    default: return 0;
    }
  }
  // h: the header without the indicator.
  static size_t payloadLength(uint8_t type, const uint8_t *h)
  {
    switch (type) {
    case kH4Command: return h[2];
    case kH4Acl: return le16(h + 2);
    case kH4Sco: return h[2];
    case kH4Event: return h[1];
    case kH4Iso: return le16(h + 2) & 0x3fffu;
    default: return 0;
    }
  }
  uint8_t hdr_[4] = {}, scoBuf_[4 + 255] = {};
  uint8_t type_ = 0, code_ = 0, plen_ = 0, st2d_ = 0, rxLo_ = 0;
  uint16_t rxLen_ = 0;
  size_t have_ = 0, header_ = 0, remain_ = 0;
  bool sco_ = false, full_ = false;   // full_: a completed packet waits in scoBuf_ for room to go out
  Stats stats_;
};

// Events: [code][parameter length][parameters].
struct CommandComplete {
  uint8_t ncmd = 0;
  uint16_t opcode = 0;
  const uint8_t *ret = nullptr;   // the return parameters (the first is the status of most commands)
  size_t retLen = 0;
};
inline bool parseCommandComplete(const uint8_t *ev, size_t len, CommandComplete &cc)
{
  if (len < 5 || ev[0] != kEvCommandComplete || size_t(ev[1]) + 2 != len || ev[1] < 3) return false;
  cc.ncmd = ev[2];
  cc.opcode = le16(ev + 3);
  cc.ret = ev + 5;
  cc.retLen = len - 5;
  return true;
}
struct CommandStatus {
  uint8_t status = 0, ncmd = 0;
  uint16_t opcode = 0;
};
inline bool parseCommandStatus(const uint8_t *ev, size_t len, CommandStatus &cs)
{
  if (len != 6 || ev[0] != kEvCommandStatus || ev[1] != 4) return false;
  cs.status = ev[2];
  cs.ncmd = ev[3];
  cs.opcode = le16(ev + 4);
  return true;
}

}  // namespace pianobt
