// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "DpPort.h"

namespace pianodp {

// Register fields from msm's dp_reg.h and DP controller register accesses.
constexpr uint32_t kAuxEnable = 1, kAuxReset = 2;
constexpr uint32_t kAuxData = 0x34, kAuxPhyIrqClear = 0x4c, kAuxPhyIrqStatus = 0xbc;
constexpr uint32_t kAuxFifoIndexWrite = 1u << 31, kAuxFifoRead = 1;
constexpr unsigned kAuxFifoByteShift = 8, kAuxFifoIndexShift = 16;
constexpr uint32_t kAuxI2c = 1u << 8, kAuxGo = 1u << 9;
constexpr uint32_t kAuxNoSendAddr = 1u << 10, kAuxNoSendStop = 1u << 11;
constexpr uint32_t kAuxDone = 1u << 3, kAuxWrongAddr = 1u << 6, kAuxTimeout = 1u << 9;
constexpr uint32_t kAuxNackDefer = 1u << 12, kAuxWrongCount = 1u << 15;
constexpr uint32_t kAuxI2cNack = 1u << 18, kAuxI2cDefer = 1u << 21, kAuxPhyError = 1u << 27;
constexpr uint32_t kAuxInterrupts = kAuxDone | kAuxWrongAddr | kAuxTimeout | kAuxNackDefer |
                                   kAuxWrongCount | kAuxI2cNack | kAuxI2cDefer | kAuxPhyError;
constexpr unsigned kDpIrqAckShift = 1, kDpIrqMaskShift = 2;
constexpr uint32_t kDpIrqMaskBits = 0x24924924; // Third bit of each AHB interrupt's status/ack/mask triplet.

constexpr uint32_t kMainlinkEnable = 1, kMainlinkReset = 2, kMainlinkFrameBoundary = 1u << 25;
constexpr uint32_t kMainlinkTps1 = 1, kMainlinkTps2 = 2, kMainlinkTps3 = 4, kMainlinkTps4 = 8;
constexpr uint32_t kMainlinkSendVideo = 1u << 7, kMainlinkPushIdle = 1u << 8;
constexpr uint32_t kMainlinkVideoReady = 1, kMainlinkIdleSent = 1u << 3;
constexpr unsigned kMainlinkTrainingReadyShift = 3;
constexpr uint32_t kLinkMap0123 = 0xe4; // DT data-lanes; the QMP PHY handles cable orientation.
constexpr uint32_t kLinkConfigEnhanced = 1u << 6, kLinkConfigRgb8 = 1u << 8, kLinkConfigAssr = 1u << 10;
constexpr uint32_t kLinkConfigProgressiveStatic = 7, kLinkConfigSymbolClockDiv4 = 2u << 13;
constexpr unsigned kLinkConfigLanesShift = 4;

struct DpMmioOps {
  // Addresses are physical. The provider maps clocked device memory and
  // completes each store before the next access or delay.
  void *context;
  uint32_t (*read32)(void *, uint64_t);
  void (*write32)(void *, uint64_t, uint32_t);
  void (*delay_us)(void *, unsigned);

  bool valid() const { return read32 && write32 && delay_us; }
  uint32_t read(uint64_t reg) const { return read32(context, reg); }
  void write(uint64_t reg, uint32_t value) const { write32(context, reg, value); }
  void delay(unsigned us) const { delay_us(context, us); }
  void update(uint64_t reg, uint32_t mask, uint32_t value) const
  {
    const uint32_t before = read(reg);
    if (before != UINT32_MAX) {
      const uint32_t after = (before & ~mask) | (value & mask);
      if (after != before) write(reg, after);
    }
  }

  bool waitSet(uint64_t reg, uint32_t mask, unsigned intervalUs, unsigned intervals,
               const DpTrainingTicket *ticket = nullptr) const
  {
    for (unsigned i = 0; ; ++i) {
      if (ticket && !ticket->current()) return false;
      const uint32_t value = read(reg);
      if (value != UINT32_MAX && (value & mask) == mask) return true;
      if (i == intervals) return false;
      delay(intervalUs);
    }
  }
};

} // namespace pianodp
