// SPDX-License-Identifier: GPL-2.0-or-later
#include "DpAuxEngine.h"
#include "DpSm8750.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <vector>

using namespace pianodp;

namespace {

unsigned checks;
#define CHECK(expr) do { ++checks; if (!(expr)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); std::abort(); } } while (0)

// Fixture addresses and behavior are independent of the provider's constants.
constexpr uint64_t kGcc = 0x100000, kQmp = 0x88e8000, kDisp = 0xaf00000, kGeni = 0xa8c000;
constexpr uint64_t kAux = 0xaf54200, kLink = 0xaf55000, kPipe = 0xa6f8808, kRef = 0xf207008;
constexpr uint64_t kQmpPower = kGcc + 0x50018, kQmpAux = kGcc + 0x39064, kQmpComAux = kGcc + 0x39068;
constexpr uint64_t kQupVote = kGcc + 0x52008, kQupRcg = kGcc + 0x182a0;
constexpr uint64_t kAuxCbcr = kDisp + 0x8064, kLinkCbcr = kDisp + 0x804c, kIntfCbcr = kDisp + 0x8054;
constexpr uint32_t kOff = 0x80000000, kWrap = 3u << 20, kSe3 = 1u << 25;

struct Board {
  std::map<uint64_t, uint32_t> regs{
    {kGcc + 0x39004, 1}, {kQmpPower, 1}, {kGcc + 0x27004, 1},
    {kDisp + 0x9000, kOff}, {kDisp + 0x80b0, 1}, {kDisp + 0x8238, 0x400},
    {kDisp + 0x81ec, 0x400}, {kDisp + 0x54000, 0x10020000},
    {kQupVote, kWrap | 0x40}, {kQupRcg + 4, 0x400},
    {kGeni + 0x68, 0x0301}, {0xf12c000, 0x201}, {0xf12d000, 0x202},
    {kQmp + 0x3c18, 2}, {kAux + 0x30, 0}, {kAux + 0x3c, 0x31}, {kAux + 0x40, 0x55},
  };
  std::array<uint8_t, 256> mux{0xf6, 0, 0, 0, 0x98, 0x18};
  std::vector<std::pair<uint64_t, uint32_t>> stores;
  uint64_t ignoredWrite = 0, blockedRcg = 0, now = 0, sbuOffAt = 0;
  uint64_t slowBranch = 0;
  unsigned dioWrites = 0, command = 0, votes = 0;
  uint32_t genIrq = 0;
  uint8_t index = 0;
  bool rails = true, clockLock = true, mmcx = false, failVote = false, failUnvote = false;
  bool locked = false, held = false, hasRx = false, nacked = false, holdGeni = false, brokenSbu = false;
  bool noPhyPower = false, brokenSelect = false;

  static Board &self(void *p) { return *static_cast<Board *>(p); }
  DpBoardIo io()
  {
    return {{this,
             [](void *p, uint64_t reg) { return self(p).read(reg); },
             [](void *p, uint64_t reg, uint32_t val) { self(p).write(reg, val); },
             [](void *p, unsigned us) { self(p).now += us; }},
            [](void *p) { return self(p).rails; },
            [](void *p, bool on) {
              auto &b = self(p);
              if (on ? b.failVote : b.failUnvote) return false;
              b.votes++;
              b.mmcx = on;
              return true;
            },
            [](void *p) {
              auto &b = self(p);
              CHECK(!b.locked);
              return b.locked = b.clockLock;
            },
            [](void *p) {
              auto &b = self(p);
              CHECK(b.locked);
              b.locked = false;
            }};
  }

  void usb3(bool flipped)
  {
    regs[kQmpPower] = 0;
    regs[kQmpAux] = regs[kQmpComAux] = regs[kRef] = regs[kGcc + 0x3906c] = 1;
    regs[kQmp] = regs[kQmp + 8] = regs[kQmp + 0x1e40] = 1;
    regs[kQmp + 0x10] = flipped ? 3 : 2;
    regs[kQmp + 0x1e44] = 3;
  }

  void deviceHalted()
  {
    regs[kGcc + 0x39004] = kOff;
    for (auto off : {0x39018u, 0x3902cu, 0x3908cu, 0x39090u}) regs[kGcc + off] = 1;
    regs[kGcc + 0x3904c] = 1;
    regs[0xa60c120] = 0x33310000;
    regs[0xa60c110] = 0x2000;
    regs[0xa60c70c] = 1u << 22;
    regs[kPipe] = 0x4020;
  }

  void guard(uint64_t reg)
  {
    if (reg >= kQmp && reg < kQmp + 0x4000)
      CHECK(!(regs[kQmpPower] & 1) && regs[kQmpAux] && regs[kQmpComAux] && regs[kRef] && !noPhyPower);
    if (reg >= kGeni && reg < kGeni + 0x4000) CHECK((regs[kQupVote] & (kWrap | kSe3)) == (kWrap | kSe3));
    if (reg >= 0xaf54000 && reg < 0xaf55000) CHECK(mmcx && regs[kAuxCbcr]);
    if (reg >= kLink && reg < kLink + 0x770) CHECK(mmcx && regs[kLinkCbcr] && regs[kIntfCbcr]);
    if (reg >= kDpP0 && reg < kDpP0 + 0x100) CHECK(regs[kDisp + kCcDpPixel0]);
    if (reg == kPipe) CHECK(!(regs[kGcc + 0x39004] & 1));
  }

  uint32_t read(uint64_t reg)
  {
    guard(reg);
    switch (reg) {
      case kQmpPower: return regs[reg] | ((regs[reg] & 1) || noPhyPower ? 0u : kOff);
      case kQmpPower + 4: return (regs[kQmpPower] & 1) ? 1u << 15 : noPhyPower ? 0u : 1u << 16;
      case kGcc + 0x23140:
      case kGcc + 0x23144: return (regs[kQupVote] & kWrap) == kWrap ? 0 : kOff;
      case kGcc + 0x18290: return (regs[kQupVote] & kSe3) ? 0 : kOff;
      case kAuxCbcr:
      case kLinkCbcr:
      case kIntfCbcr:
        if (reg == slowBranch && !regs[reg]) return 0;
        return regs[reg] ? 1 : kOff;
      case kDisp + 0x8050:
      case kDisp + 0x8058:
      case kDisp + 0x805c:
      case kDisp + 0x8060:
      case kQmpAux:
      case kQmpComAux:
      case kGcc + 0x3906c: return regs[reg] ? 1 : kOff;
      case kGeni + 0x40: return holdGeni && command ? 1 : 0;
      case kGeni + 0x610: return genIrq;
      case kGeni + 0x804: return hasRx ? 0x90000001 : 0;
      case kGeni + 0x908: return held ? 1 : 3;
      case kGeni + 0x780:
        CHECK(hasRx);
        hasRx = false;
        return mux[index];
      default: return regs[reg];
    }
  }

  void write(uint64_t reg, uint32_t value)
  {
    guard(reg);
    stores.emplace_back(reg, value);
    CHECK(reg != kDisp + 0x80b0 && reg != kDisp + 0x9000);
    if (reg == kQupVote) CHECK(locked && ((regs[reg] ^ value) & ~kSe3) == 0);
    if (reg == ignoredWrite) return;
    if (reg == kQupRcg || reg == kDisp + 0x8234 || reg == kDisp + 0x81e8 || reg == kDisp + kCcDpPixel0Rcg) {
      CHECK(value & 1);
      regs[reg] = reg == blockedRcg ? value : value & ~1u;
    } else if (reg == kGeni + 0x618) {
      genIrq &= ~value;
    } else if (reg == kGeni + 0x600) {
      command = value >> 27;
      if (command != 7) CHECK(((value >> 9) & 0x7f) == 0x42);
      if (holdGeni) return;
      if (command == 1) held = value & 4;
      if (command == 2) {
        CHECK(held && regs[kGeni + 0x270] == 1);
        held = false;
        hasRx = true;
        genIrq = 1;
      }
      if (command == 7) {
        held = false;
        genIrq = 1;
      }
    } else if (reg == kGeni + 0x700) {
      CHECK(command == 1);
      if (holdGeni) return;
      index = uint8_t(value);
      if (regs[kGeni + 0x26c] == 2) {
        CHECK(index == 4 || index == 5);
        if (index == 5) CHECK(!(mux[4] & 0x60) && now - sbuOffAt >= 35);
        if (index == 4 && !(value & 0x6000)) sbuOffAt = now;
        if (!brokenSbu && !(brokenSelect && index == 5)) mux[index] = uint8_t(value >> 8);
        if (brokenSelect && index == 4) CHECK(!(value & 0x6000));
        dioWrites++;
      }
      genIrq = nacked ? 1u << 10 : 1;
    } else {
      if (reg == kQmpPower) value &= ~kOff;
      if (reg == kQmpAux || reg == kQmpComAux || reg == kAuxCbcr ||
          reg == kLinkCbcr || reg == kIntfCbcr || reg == kDisp + kCcDpPixel0) value &= 1;
      regs[reg] = value;
    }
  }
};

PortEvent route(uint8_t pin, bool flip)
{
  return {.valid = true, .orientation = uint8_t(flip), .mux = uint8_t(pin == 3 || pin == 5 ? 2 : 3),
          .pin = pin, .dp = true, .hpd = true};
}

void testRoutes()
{
  for (uint8_t pin : {3, 4, 5, 6}) {
    for (bool flip : {false, true}) {
      PianoUsbComboLease lease;
      Board hw;
      hw.deviceHalted();
      const bool share = pin == 4 || pin == 6;
      if (share) hw.usb3(flip);
      // Represent a USB owner keeping its own claim across the DP2 lease.
      if (share) CHECK(lease.claimUsb3(flip));
      DpSm8750 board(hw.io(), lease);
      const auto ops = board.ops();
      DpComboPhy combo(ops);
      DpAuxEngine aux(2, combo), other(2, combo);
      CHECK(aux.hpd(route(pin, flip)) && !other.hpd(route(pin, flip)));
      CHECK(hw.mux[4] == (share ? 0xf8 : 0xe0) && hw.mux[5] == ((share ? 0x18 : 0) | (flip ? 0x60 : 0)));
      CHECK(hw.regs[kQmp] == (share ? 3u : 2u) && hw.regs[kQmp + 0x10] == (flip ? 3u : 2u));
      CHECK(hw.regs[kQmp + 0x3c1c] == (flip ? 0x4cu : 0x5cu));
      CHECK(hw.regs[kQmp + 0x1c] == (share ? 0u : 12u));
      CHECK(hw.regs[kPipe] == (share ? 0x4020u : 0x4029u));
      CHECK(hw.mmcx && hw.regs[kDisp + 0x8238] == 1);
      CHECK(!lease.claimUsb3(!flip));
      if (share) CHECK(!lease.releaseUsb3(flip));

      for (uint32_t hz : {162000000u, 270000000u, 540000000u}) {
        CHECK(ops.acquire(ops.mmio.context, DpResource::LinkClocks, hz));
        CHECK(ops.ready(ops.mmio.context, DpResource::LinkClocks));
        CHECK(hw.regs[kDisp + 0x81ec] == 0x101);
        CHECK(ops.release(ops.mmio.context, DpResource::LinkClocks));
        CHECK(!hw.regs[kLinkCbcr] && !hw.regs[kIntfCbcr] && hw.regs[kDisp + 0x81ec] == 0x400);
      }

      CHECK(aux.close() && aux.close());
      CHECK(hw.regs[kPipe] == 0x4020 && hw.regs[kQmp + 0x1c] == 0 && hw.regs[kQmp + 0x3c18] == 2);
      CHECK(hw.mux[4] == 0x98 && hw.mux[5] == 0x18);
      CHECK(hw.regs[kGeni + 0x48] == 0 && hw.regs[0xf12c000] == 0x201 && hw.regs[0xf12d000] == 0x202);
      CHECK(hw.regs[kQupVote] == (kWrap | 0x40) && hw.regs[kQupRcg + 4] == 0x400);
      CHECK(!hw.mmcx && hw.votes == 2 && !hw.regs[kAuxCbcr] && hw.regs[kDisp + 0x8238] == 0x400);
      if (share) {
        CHECK(hw.regs[kQmpPower] == 0 && hw.regs[kQmpAux] == 1 && hw.regs[kQmpComAux] == 1);
        CHECK(hw.regs[kQmp] == 1 && hw.regs[kQmp + 0x1e44] == 3 && lease.releaseUsb3(flip));
        for (auto [addr, value] : hw.stores) {
          (void)value;
          CHECK(addr != kPipe && addr != kQmpPower && addr != kQmpAux && addr != kQmpComAux &&
                !(addr >= kQmp + 0x1000 && addr < kQmp + 0x3000));
        }
      } else {
        CHECK(hw.regs[kQmpPower] == 1 && hw.regs[kQmpAux] == 0 && hw.regs[kQmpComAux] == 0);
      }
      CHECK(lease.claimUsb3(flip) && lease.releaseUsb3(flip));
    }
  }
}

void testFailures()
{
  for (unsigned fault = 0; fault != 15; ++fault) {
    PianoUsbComboLease lease;
    Board hw;
    bool four = true;
    switch (fault) {
      case 0: hw.rails = false; break;
      case 1: hw.noPhyPower = true; break;
      case 2: hw.ignoredWrite = kQmpAux; break;
      case 3: hw.clockLock = false; break;
      case 4: hw.regs[kGeni + 0x64] = 1; break; // FIFO disabled, board requires GPI.
      case 5: hw.mux[0] = 0xff; break;
      case 6: hw.nacked = true; break;
      case 7: hw.failVote = true; break;
      case 8: hw.regs[kDisp + 0x805c] = 1; break; // DP0 already in use.
      case 9: hw.usb3(true); four = false; break; // Orientation conflict.
      case 10: hw.usb3(false); break; // Live USB3 cannot be removed by DP4.
      case 11: hw.deviceHalted(); hw.regs[0xa60c704] = 1u << 31; break;
      case 12: hw.regs[kDisp + 0x80b0] = kOff; break; // Shared MDSS AHB is borrowed read-only.
      case 13: hw.regs[kDisp + 0x9000] = kOff | 1; break; // Collapse requested.
      case 14: hw.brokenSelect = true; break; // ACK without changing the SBU selection.
    }
    DpSm8750 board(hw.io(), lease);
    DpComboPhy combo(board.ops());
    DpAuxEngine aux(2, combo);
    CHECK(!aux.hpd(route(four ? 3 : 4, false)) && !aux.restorePending() && aux.close());
    CHECK(!hw.mmcx && !hw.regs[kAuxCbcr] && hw.regs[kQupVote] == (kWrap | 0x40));
    CHECK(hw.mux[4] == 0x98 && hw.mux[5] == 0x18);
    CHECK(lease.claimUsb3(true) && lease.releaseUsb3(true));
  }

  for (unsigned failure : {0, 1, 2}) {
    PianoUsbComboLease lease;
    Board hw;
    DpSm8750 board(hw.io(), lease);
    DpComboPhy combo(board.ops());
    DpAuxEngine aux(2, combo), other(2, combo);
    CHECK(aux.hpd(route(5, true)));
    if (failure == 0) hw.brokenSbu = true;
    if (failure == 1) hw.ignoredWrite = kAux + 0x30;
    if (failure == 2) hw.failUnvote = true;
    CHECK(!aux.close() && aux.restorePending() && !lease.claimUsb3(true));
    if (failure == 2) CHECK(hw.mux[4] == 0x98 && hw.mux[5] == 0x18);
    CHECK(!other.hpd(route(3, false)));
    hw.brokenSbu = false;
    hw.ignoredWrite = 0;
    hw.failUnvote = false;
    CHECK(aux.close() && !aux.restorePending() && lease.claimUsb3(false));
  }

  {
    PianoUsbComboLease lease;
    Board hw;
    DpSm8750 board(hw.io(), lease);
    DpComboPhy combo(board.ops());
    DpAuxEngine aux(2, combo);
    CHECK(aux.hpd(route(3, false)));
    hw.slowBranch = kAuxCbcr;
    CHECK(!aux.close() && aux.restorePending() && hw.mmcx);
    CHECK(hw.regs[kDisp + 0x8238] == 1 && !lease.claimUsb3(false));
    hw.slowBranch = 0;
    CHECK(aux.close() && hw.regs[kDisp + 0x8238] == 0x400 && !hw.mmcx);
    CHECK(lease.claimUsb3(false) && lease.releaseUsb3(false));
  }
  {
    PianoUsbComboLease lease;
    Board hw;
    DpSm8750 board(hw.io(), lease);
    DpComboPhy combo(board.ops());
    DpAuxEngine aux(2, combo);
    hw.blockedRcg = kDisp + 0x8234;
    CHECK(!aux.hpd(route(3, false)) && aux.restorePending() && !lease.claimUsb3(false));
    hw.blockedRcg = 0;
    CHECK(aux.close() && !hw.mmcx && lease.claimUsb3(true));
  }
  {
    PianoUsbComboLease lease;
    Board hw;
    DpSm8750 board(hw.io(), lease);
    DpComboPhy combo(board.ops());
    DpAuxEngine aux(2, combo);
    hw.holdGeni = true;
    CHECK(!aux.hpd(route(3, false)) && aux.restorePending() && !lease.claimUsb3(false));
    hw.holdGeni = false;
    CHECK(aux.close() && hw.regs[kQupVote] == (kWrap | 0x40) && lease.claimUsb3(false));
  }
  {
    PianoUsbComboLease lease;
    Board hw;
    hw.usb3(true); // No native USB lease yet. Borrow the verified firmware PHY.
    DpSm8750 board(hw.io(), lease);
    DpComboPhy combo(board.ops());
    DpAuxEngine aux(2, combo);
    CHECK(aux.hpd(route(4, true)) && !lease.releaseUsb3(true));
    CHECK(aux.close() && lease.claimUsb3(false) && lease.releaseUsb3(false));
    CHECK(hw.regs[kQmp] == 1 && hw.regs[kQmp + 0x10] == 3 && hw.regs[kQmp + 0x1e44] == 3);
  }
}

void testPixelAndStream()
{
  constexpr uint64_t pixel = kDisp + kCcDpPixel0, rcg = kDisp + kCcDpPixel0Rcg;
  const auto fractional = pixelClock({540000, 4}, 73003500);
  const uint32_t denominator = uint16_t(~fractional.d);
  CHECK(fractional.m && denominator && fractional.cfg == 0x2201);
  const auto generatedHz = uint64_t(fractional.m) * 1350000000 / denominator;
  CHECK(generatedHz >= 73003490 && generatedHz <= 73003510);
  const DpTiming mode{148500, 1920, 280, 88, 44, 1080, 45, 4, 5, true, true};
  for (uint32_t rate : {162000u, 270000u, 540000u}) {
    for (uint64_t blocked : {uint64_t(0), rcg, pixel, kDpP0 + kP0IntfConfig, kLink + 0x10}) {
      PianoUsbComboLease lease;
      Board hw;
      hw.deviceHalted();
      hw.regs[rcg + kRcgCfg] = 0x400;
      hw.regs[kDpP0 + kP0IntfConfig] = 2;
      DpSm8750 board(hw.io(), lease);
      const auto ops = board.ops();
      DpComboPhy combo(ops);
      DpAuxEngine aux(2, combo);
      DpMsaTu msa;
      const DpLink link{rate, 4};
      CHECK(computeDpMsaTu(mode, link, msa));
      CHECK(aux.hpd(route(3, false)));
      CHECK(ops.acquire(ops.mmio.context, DpResource::LinkClocks, rate * 1000));
      const auto beforeUpdate = hw.stores.size();
      hw.regs[rcg] = 1; // An inherited UPDATE is still in flight.
      CHECK(!board.startStream(link, 74250000, msa) && hw.stores.size() == beforeUpdate);
      hw.regs[rcg] = 0;
      if (blocked == rcg) hw.blockedRcg = rcg;
      else hw.ignoredWrite = blocked;
      CHECK(board.startStream(link, 74250000, msa) == !blocked);
      CHECK(!ops.release(ops.mmio.context, DpResource::LinkClocks));
      if (!blocked) {
        const auto clock = pixelClock(link, 74250000);
        CHECK(clock.m == 11 && uint16_t(~clock.d) == (rate == 162000 ? 120 : 200));
        CHECK(hw.regs[rcg + kRcgCfg] == 0x2201 && hw.regs[pixel] == 1);
        CHECK(hw.regs[kDpP0 + kP0IntfConfig] == 0x12 && hw.regs[kDpP0 + kP0TimingEngineEn] == 0);
        CHECK(hw.regs[kLink + 0x10] == msa.mvid && hw.regs[kLink + 0x18] == 0x8000);
        CHECK(hw.regs[kLink + 0x1c] == (1125u << 16 | 2200) && hw.regs[kLink + 0x20] == (41u << 16 | 192));
        CHECK(hw.regs[kLink + 0x24] == (5u << 16 | 44) && hw.regs[kLink + 0x28] == (1080u << 16 | 1920));
        const auto tu = tuWords(msa, link, 148500000);
        CHECK(hw.regs[kLink + 0x4c] == 63 && hw.regs[kLink + 0x30] == tu.boundary && hw.regs[kLink + 0x34] == tu.moderation);
        hw.ignoredWrite = pixel;
        CHECK(!board.stopStream() && hw.regs[pixel] == 1);
      }
      if (blocked == rcg) {
        const auto beforeRestore = hw.stores.size();
        CHECK(!board.stopStream() && hw.stores.size() == beforeRestore);
        hw.regs[rcg] = 0; // The pending UPDATE has now completed.
      }
      hw.ignoredWrite = hw.blockedRcg = 0;
      CHECK(board.stopStream() && board.stopStream());
      CHECK(!hw.regs[pixel] && hw.regs[rcg + kRcgCfg] == 0x400 && hw.regs[kDpP0 + kP0IntfConfig] == 2);
      CHECK(!hw.regs[kLink + 0x10] && !hw.regs[kLink + 0x4c] && !hw.regs[rcg + kRcgM]);
      CHECK(ops.release(ops.mmio.context, DpResource::LinkClocks) && aux.close());
    }
  }
}

void testGateAndLease()
{
  CHECK(dpLiveProfile(2, 1, 1, false));
  CHECK(!dpLiveProfile(0, 1, 1, false));
  CHECK(!dpLiveProfile(1, 1, 1, false));
  CHECK(!dpLiveProfile(2, 0, 1, false));
  CHECK(!dpLiveProfile(2, 1, 0, false));
  CHECK(!dpLiveProfile(2, 1, 1, true));
  // C0: the debug gadget, a host loan, UOR and sleep are run-time admissions now (lease word, live sleep gate), not boot exclusions.
  PianoUsbComboLease lease;
  CHECK(!lease.claimDp(true, false));
  CHECK(lease.claimUsb3(false) && !lease.claimDp(false, false) && !lease.claimDp(true, true));
  CHECK(lease.claimDp(true, false) && !lease.releaseUsb3(false) && !lease.claimDp(true, false));
  lease.releaseDp();
  CHECK(lease.releaseUsb3(false) && lease.claimDp(false, true) && !lease.claimUsb3(true));
  lease.releaseDp();
  CHECK(lease.claimUsb3(true) && lease.releaseUsb3(true));
}

// C0 (G2, G12): 4-lane DP beside a RUNNING controller whose PIPE already selects UTMI (the USB2 host loan or device mode): the claim
// succeeds without parking it and without a single QSCRATCH store; with the host's USB2HOST bit held a PIPE switch is never made;
// D/F still needs a parked controller; the DIO4485 keeps its USB pair in C/E when asked (0xf8 / 0x18, | 0x60 reversed) and drops it
// as Linux's DP-only route otherwise (0xe0 / 0x00).
void testUsb2HostBeside()
{
  constexpr uint64_t kGctl = 0xa60c110, kDctl = 0xa60c704, kDsts = 0xa60c70c, kXhci = 0xa600000;
  enum Controller { kDeviceRunning, kHostRunning };
  for (const Controller controller : {kDeviceRunning, kHostRunning}) {
    for (uint8_t pin : {3, 5}) {
      for (bool flip : {false, true}) {
        for (bool keepUsb2 : {true, false}) {
          for (bool hostLease : {false, true}) {
            PianoUsbComboLease lease;
            Board hw;
            hw.deviceHalted();
            hw.regs[kPipe] = 0x4029;   // UTMI_CLK_SEL | PIPE3_PHYSTATUS_SW, as PianoDwc3 sets them at its takeover
            if (controller == kDeviceRunning) {
              hw.regs[kDctl] = 1u << 31;
              hw.regs[kDsts] = 0;
            } else {
              hw.regs[kGctl] = 0x1000;          // PRTCAPDIR host
              hw.regs[kXhci] = 0x20;            // CAPLENGTH
              hw.regs[kXhci + 0x20] = 1;        // USBCMD.RUN
              hw.regs[kXhci + 0x24] = 0;        // USBSTS running
            }
            if (hostLease) CHECK(lease.claimUsb2Host());
            DpSm8750 board(hw.io(), lease);
            const auto ops = board.ops();
            DpComboPhy combo(ops);
            combo.keepUsb2(keepUsb2);
            DpAuxEngine aux(2, combo);
            CHECK(aux.hpd(route(pin, flip)));
            CHECK(hw.mux[4] == (keepUsb2 ? 0xf8 : 0xe0) && hw.mux[5] == ((keepUsb2 ? 0x18 : 0) | (flip ? 0x60 : 0)));
            CHECK(hw.regs[kQmp] == 2u && hw.regs[kQmp + 0x10] == (flip ? 3u : 2u));
            CHECK(lease.word() == (PianoUsbComboLease::kDp | (hostLease ? PianoUsbComboLease::kUsb2Host : 0)));
            CHECK(!lease.claimUsb3(flip) && !lease.claimDp(false, flip));
            for (auto [addr, value] : hw.stores) {
              (void)value;
              CHECK(addr != kPipe && addr != kDctl && addr != kGctl && !(addr >= kXhci && addr < kXhci + 0x1000));
            }
            CHECK(hw.regs[kPipe] == 0x4029);
            CHECK(aux.close());
            CHECK(hw.regs[kPipe] == 0x4029 && hw.mux[4] == 0x98 && hw.mux[5] == 0x18);
            // DP's end never touches the host's bit; the host's end never touches DP's.
            CHECK(lease.word() == (hostLease ? PianoUsbComboLease::kUsb2Host : 0));
            if (hostLease) lease.releaseUsb2Host();
            CHECK(!lease.word());
          }
        }
      }
    }
  }
  // A running controller whose PIPE is not on UTMI: refused, nothing written. Under the host lease even a halted one is refused.
  for (bool running : {true, false}) {
    PianoUsbComboLease lease;
    Board hw;
    hw.deviceHalted();
    if (running) {
      hw.regs[kDctl] = 1u << 31;
      hw.regs[kDsts] = 0;
    } else {
      CHECK(lease.claimUsb2Host());
    }
    DpSm8750 board(hw.io(), lease);
    DpComboPhy combo(board.ops());
    DpAuxEngine aux(2, combo);
    CHECK(!aux.hpd(route(3, false)));
    CHECK(hw.regs[kPipe] == 0x4020 && hw.mux[4] == 0x98);
    for (auto [addr, value] : hw.stores) {
      (void)value;
      CHECK(addr != kPipe);
    }
    CHECK(aux.close());
    CHECK(lease.word() == (running ? 0u : PianoUsbComboLease::kUsb2Host));
  }
  // D/F beside a running controller stays refused (it shares the QMP's USB3 route; "DP2 with USB3 dark" is stage C2).
  {
    PianoUsbComboLease lease;
    Board hw;
    hw.deviceHalted();
    hw.usb3(false);
    hw.regs[kPipe] = 0x4029;
    hw.regs[kDctl] = 1u << 31;
    hw.regs[kDsts] = 0;
    CHECK(lease.claimUsb3(false));
    DpSm8750 board(hw.io(), lease);
    DpComboPhy combo(board.ops());
    combo.keepUsb2(true);
    DpAuxEngine aux(2, combo);
    CHECK(!aux.hpd(route(4, false)));
    CHECK(aux.close() && lease.releaseUsb3(false) && !lease.word());
  }
  // dioRoute: only C/E change; D/F already carry USB; A/B stay unsupported.
  for (uint8_t pin = 0; pin != 8; ++pin) {
    const PinInfo p = pinInfo(pin), on = dioRoute(p, true), off = dioRoute(p, false);
    CHECK(off.dioEnable == p.dioEnable && off.dioSelect == p.dioSelect);
    if (p.supported && !p.usb3) CHECK(on.dioEnable == 0xf8 && on.dioSelect == 0x18);
    else CHECK(on.dioEnable == p.dioEnable && on.dioSelect == p.dioSelect);
  }
}

} // namespace

int main()
{
  testGateAndLease();
  testUsb2HostBeside();
  testRoutes();
  testFailures();
  testPixelAndStream();
  std::printf("PianoDp SM8750 board provider host tests: %u checks, 0 failures\n", checks);
}
