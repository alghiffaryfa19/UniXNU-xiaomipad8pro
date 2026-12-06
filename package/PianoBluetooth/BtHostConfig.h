// SPDX-License-Identifier: BSD-2-Clause-Patent
// The host's controller configuration, kept over a system sleep (FIXLIST 56). Apple's Bluetooth controllers keep their host
// configuration over a sleep, so the 27.3 bluetoothd re-sends only LE Set Event Mask after a wake. This driver powers the WCN7860
// off for the sleep and climbs again on the wake (rails, rampatch, NVM, HCI_Reset), so the controller comes back with the reset
// defaults: no Secure Simple Pairing, no Secure Connections host support (a pairing falls back to a legacy PIN), no page/inquiry
// scan. The host's tty file stays open over the climb and its writes are held until the climb's result.
//
// HostConfigCache records the last parameters of the host's configuration commands as they go to the controller (the bytes as
// sent, after this driver's own patches); replayHostConfig sends them again on a wake climb, after the set-up and before the held
// writes are released, through the set-up's command path, which consumes their Command Complete / Command Status events: the
// port is still in its decoder mode then, so no replayed answer reaches the host. A host HCI_Reset empties the cache (the
// controller's configuration is the reset default again, and the host sends what it wants after it). Portable; host tests in
// tests/bt_host_config_host.cpp. No allocation: a fixed table, parameters bounded by the HCI maximum (255).
#pragma once
#include "HciH4.h"
#include "QcaCodec.h"

namespace pianobt {

class HostConfigCache {
 public:
  // The recorded set. Write Scan Enable is always replayed last (it lets the radio answer pages and inquiries); the others go in
  // the order the host first sent them.
  static constexpr uint16_t kWriteScanEnable = 0x0c1a;
  static constexpr uint16_t kOpcodes[] = {
      0x0c01,   // Set Event Mask
      0x0c63,   // Set Event Mask Page 2
      0x0c56,   // Write Simple Pairing Mode
      0x0c7a,   // Write Secure Connections Host Support
      0x0c6d,   // Write LE Host Support
      0x2001,   // LE Set Event Mask
      0x0c24,   // Write Class of Device
      0x0c13,   // Write Local Name
      0x0c52,   // Write Extended Inquiry Response
      0x0c45,   // Write Inquiry Mode
      0x0c18,   // Write Page Timeout
      0x0c1c,   // Write Page Scan Activity
      0x0c1e,   // Write Inquiry Scan Activity
      0x0c47,   // Write Page Scan Type
      0x0c43,   // Write Inquiry Scan Type
      0x080f,   // Write Default Link Policy Settings
      0x0c20,   // Write Authentication Enable
      0x0c26,   // Write Voice Setting
      kWriteScanEnable,
  };
  static constexpr size_t kSlots = sizeof kOpcodes / sizeof kOpcodes[0];
  static constexpr size_t kMaxParams = 255;
  struct Entry {
    uint16_t opcode = 0;
    uint8_t len = 0;
    bool valid = false;
    uint32_t order = 0;   // when the host first sent it (since the last reset)
    uint8_t params[kMaxParams] = {};
  };

  static int slotOf(uint16_t opcode)
  {
    for (size_t i = 0; i < kSlots; ++i)
      if (kOpcodes[i] == opcode) return int(i);
    return -1;
  }

  // One whole host command as the H4 decoder hands it out: opcode (little endian), parameter length, parameters. Returns true when
  // it changed the cache (recorded, or a reset that emptied it).
  bool observe(const uint8_t *packet, size_t bytes)
  {
    if (!packet || bytes < 3 || size_t(packet[2]) + 3 != bytes) return false;
    const uint16_t opcode = le16(packet);
    if (opcode == kOpReset) {
      const bool had = count() != 0;
      clear();
      ++resets_;
      return had;
    }
    const int i = slotOf(opcode);
    if (i < 0) return false;
    Entry &e = slots_[i];
    if (!e.valid) e.order = next_++;
    e.opcode = opcode;
    e.len = packet[2];
    for (size_t k = 0; k < e.len; ++k) e.params[k] = packet[3 + k];
    e.valid = true;
    ++recorded_;
    return true;
  }
  void clear()
  {
    for (Entry &e : slots_) e.valid = false;
    next_ = 0;
  }
  size_t count() const
  {
    size_t n = 0;
    for (const Entry &e : slots_) n += e.valid;
    return n;
  }
  const Entry *find(uint16_t opcode) const
  {
    const int i = slotOf(opcode);
    return i >= 0 && slots_[i].valid ? &slots_[i] : nullptr;
  }
  // The valid entries in replay order: by first send, Write Scan Enable last. At most kSlots; returns how many.
  size_t replayOrder(const Entry *out[kSlots]) const
  {
    size_t n = 0;
    for (const Entry &e : slots_)
      if (e.valid && e.opcode != kWriteScanEnable) {
        size_t at = n++;
        while (at && out[at - 1]->order > e.order) {
          out[at] = out[at - 1];
          --at;
        }
        out[at] = &e;
      }
    if (const Entry *scan = find(kWriteScanEnable)) out[n++] = scan;
    return n;
  }
  uint64_t recorded() const { return recorded_; }
  uint64_t resets() const { return resets_; }

 private:
  Entry slots_[kSlots];
  uint32_t next_ = 0;
  uint64_t recorded_ = 0, resets_ = 0;
};

struct HostReplay {
  unsigned cached = 0, sent = 0, ok = 0, failed = 0;
  bool stopped = false;   // the controller stopped answering (timeout or transport): the rest was not sent
  uint16_t lastFailedOpcode = 0;
  int lastError = 0;
  uint8_t lastStatus = 0;
};

// Replays the cache on a wake climb (runs > 1; the first climb has nothing to restore) through the set-up's command path. Each
// command waits for its Command Complete (a failing Command Status ends its wait); other events met meanwhile are passed over, like
// the set-up's. onFail(opcode, error, status) is called for each failed command: error is a SetupError (kSetupStatus with the
// controller's status byte for a refused one). A status failure goes on to the next command; a timeout or a transport failure
// stops the replay (the controller no longer answers). Never fails the climb: the caller releases the host either way.
template <class OnFail>
HostReplay replayHostConfig(unsigned runs, const HostConfigCache &cache, const SetupIo &io, unsigned commandMs, OnFail &&onFail)
{
  HostReplay h;
  if (runs <= 1 || !io.send || !io.event || !io.nowUs) return h;
  const HostConfigCache::Entry *order[HostConfigCache::kSlots];
  const size_t n = cache.replayOrder(order);
  h.cached = unsigned(n);
  SetupOptions o;
  o.commandMs = commandMs;
  SetupResult r;
  detail::Setup s{io, o, r, {}, {}};
  for (size_t i = 0; i < n; ++i) {
    const HostConfigCache::Entry &e = *order[i];
    CommandComplete cc;
    r.lastStatus = 0;
    ++h.sent;
    int err = s.command(h4Command(s.frame, sizeof s.frame, e.opcode, e.params, e.len), e.opcode, cc, commandMs);
    uint8_t status = r.lastStatus;
    if (!err && cc.retLen && cc.ret[0]) {
      err = kSetupStatus;
      status = cc.ret[0];
    }
    if (!err) {
      ++h.ok;
      continue;
    }
    ++h.failed;
    h.lastFailedOpcode = e.opcode;
    h.lastError = err;
    h.lastStatus = status;
    onFail(e.opcode, err, status);
    if (err != kSetupStatus) {
      h.stopped = true;
      break;
    }
  }
  return h;
}

}  // namespace pianobt
