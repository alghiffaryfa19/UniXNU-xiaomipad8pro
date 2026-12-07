// SPDX-License-Identifier: GPL-2.0-or-later
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <libkern/c++/OSObject.h>
#include "../common/PianoIrq.h"
#include "DpuBandwidth.h"
#include "DpuClockRead.h"
#include "DpuDpKernel.h"
#include "PianoDpuFlipClient.h"

namespace pianodpu::dp {

namespace {

using namespace pianodpd;
using pianoirq::dsb;
using pianoirq::rd32;
using pianoirq::wr32;
constexpr uint32_t kVbifHaltRequest = 0x200, kVbifHaltStatus = 0x204;
constexpr unsigned kFirstDpXin = 14;

IOLock *gLock;
Scanout gScanout;
OSObject *gOwner;
bool gPanelReady;
Stream gStream;

IOMemoryMap *mapRange(uint64_t base, uint32_t bytes)
{
  auto *memory = IODeviceMemory::withRange(base, bytes);
  auto *mapping = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  OSSafeReleaseNULL(memory);
  return mapping;
}

uintptr_t map(uint64_t base, uint32_t bytes)
{
  auto *mapping = mapRange(base, bytes);
  return mapping ? mapping->getVirtualAddress() : 0; // shared MMIO, held for this boot profile
}

void delay(void *, unsigned us)
{
  if (us >= 1000) IOSleep(us / 1000);
  if (us % 1000) IODelay(us % 1000);
}

uint32_t rpmhRead(void *base, uint32_t off) { return rd32(uintptr_t(base) + off); }
void rpmhWrite(void *base, uint32_t off, uint32_t value) { wr32(uintptr_t(base) + off, value); }

struct Bandwidth {
  uint32_t addr = 0, unit = 0, saved = 0, target = 0;
  uint16_t width = 0;
  uintptr_t drv = 0;
  bool pending = false;
  bool transportFailed = false;

  bool discover()
  {
    if (drv) return true;
    auto *mapping = mapRange(0x81c60000, Sm8750CmdDbBytes);
    if (!mapping) return false;
    const uintptr_t base = mapping->getVirtualAddress();
    auto *db = static_cast<Sm8750CmdDb *>(IOMallocData(sizeof(Sm8750CmdDb)));
    const Sm8750RpmhIo io{reinterpret_cast<void *>(base), rpmhRead, nullptr, nullptr};
    uint8_t vcd;
    const bool ok = base && db && !Sm8750CmdDbCopy(&io, db) &&
                    !Sm8750CmdDbBcm(db, "MM0", &addr, &unit, &width, &vcd) && unit && width;
    if (db) IOFreeData(db, sizeof(*db));
    mapping->release();
    if (ok) drv = map(0x16520000, 0x10000);
    return drv;
  }

  Sm8750RpmhIo io() const { return {reinterpret_cast<void *>(drv), rpmhRead, rpmhWrite, delay}; }

  bool read(uint32_t &value)
  {
    const auto bus = io();
    Sm8750RpmhResult result{};
    const int rc = Sm8750RpmhReadActive(&bus, addr, &value, &result);
    transportFailed |= rc == Sm8750RpmhTimeout || rc == Sm8750RpmhIoError;
    return !rc && value != UINT32_MAX;
  }

  bool set(uint32_t value)
  {
    const auto bus = io();
    const Sm8750RpmhCmd cmd{addr, value | (1u << 30)};
    Sm8750RpmhResult result{};
    const int rc = Sm8750RpmhWriteActive(&bus, &cmd, 1, 1, &result);
    transportFailed |= rc == Sm8750RpmhTimeout || rc == Sm8750RpmhIoError;
    uint32_t actual;
    return !rc && read(actual) && !((actual ^ value) & 0x3fffffffu);
  }

  bool raise(const Vote &vote)
  {
    if (transportFailed || !discover() || !read(saved)) return false;
    const uint32_t peak = modes::mm0Field(uint32_t(vote.aggregatePeakBps / 1000), unit, width, 1);
    const uint32_t add = modes::mm0Field(uint32_t(vote.addedAverageBps / 1000), unit, width, 2);
    const uint32_t floor = modes::mm0Field(modes::scanoutAvgKBps(kModes[1]), unit, width, 2);
    const uint32_t inherited = clkread::bcmValid(saved) ? clkread::bcmX(saved) : 0;
    const uint32_t inheritedPeak = clkread::bcmValid(saved) ? clkread::bcmY(saved) : 0;
    const uint32_t average = (inherited > floor ? inherited : floor) + add;
    if (!add || !peak || average > Sm8750RpmhBcmVoteMask || peak == Sm8750RpmhBcmVoteMask) return false;
    target = Sm8750BcmCommand(1, 1, average, peak > inheritedPeak ? peak : inheritedPeak);
    pending = true;
    return set(target);
  }

  bool restore()
  {
    if (!pending) return true;
    uint32_t actual;
    if (transportFailed || !read(actual)) return false;
    if ((actual ^ saved) & 0x3fffffffu) {
      if (((actual ^ target) & 0x3fffffffu) || !set(saved & 0x3fffffffu)) return false;
    }
    pending = false;
    return true;
  }
};

struct Live {
  Source source{};
  const Pixels *producer = nullptr;
  uintptr_t mdp = 0, vbif = 0, disp = 0, gcc = 0;
  void *frames[kSlotCount]{};
  uint32_t stride = 0, width = 0, height = 0, haltMask = 0;
  bool querying = false, queryBusy = false;
  bool dmaPinned = false, streamAttempted = false, haltRequested = false, haltAcknowledged = false;
  Bandwidth bandwidth;

  uint32_t clocks(uint64_t reg) const
  {
    if (reg == kGcc + kGccDispAhb) return rd32(gcc);
    if (reg == kGcc + kGccDispHfAxi) return rd32(gcc + kGccDispHfAxi - kGccDispAhb);
    if (reg >= kDispCc && reg < kDispCc + 0xa000) return rd32(disp + reg - kDispCc);
    return UINT32_MAX;
  }

  ClockGate gate() const
  {
    ClockGate g;
    g.gccDispAhb = clocks(kGcc + kGccDispAhb);
    if (!branchOn(g.gccDispAhb) && !branchHwGated(g.gccDispAhb)) return g;
    g.gdsc = clocks(kDispCc + kCcMdssGdsc);
    g.ahb = clocks(kDispCc + kCcAhb);
    g.mdp = clocks(kDispCc + kCcMdp);
    g.nonGdscAhb = clocks(kDispCc + kCcNonGdscAhb);
    g.readable = gdscOn(g.gdsc) && branchOn(g.ahb) && branchOn(g.mdp);
    return g;
  }

  bool inspect(Budget &budget)
  {
    if (!gcc) {
      const auto base = map(kGcc + (kGccDispAhb & ~4095u), 4096);
      if (base) gcc = base + (kGccDispAhb & 4095u);
    }
    if (!disp) disp = map(kDispCc, 0xa000);
    if (!mdp) mdp = map(kMdp, kMdpBytes);
    if (!vbif) vbif = map(kVbif, 4096);
    if (!mdp || !vbif || !disp || !gcc || dpDmaHealth(true) != kIOReturnSuccess) return false;
    const auto rate = clkread::capture(gate(), [this](uint64_t reg) { return clocks(reg); }).mdpHz;
    if (!rate || rate > 575001000) return false;
    // The panel's measured fixed 120 Hz boot mode owns the inherited MDP
    // clock. Allow PLL quantization around the top OPP.
    budget = {uint64_t(modes::scanoutAvgKBps(kModes[1])) * 1000, kSplashPeakKBps * 1000,
              uint32_t(rate > 575000000 ? 575000000 : rate), 18900000000ull, 28500000000ull, 575000000};
    // The cursor plane holds DMA4 by configuration (its switch, as NativeGopDisplay and the flip path read it): no CTL bit shows it
    // between two cursor-only swaps, so the lease never chooses that pipe. A two-pipe (4K) mode then needs the plane off.
    budget.reservedFetch = pianoirq::bootArg(kPianoDpuCursorSwitch, 1) == 1 ? 1u << kPipes[overlay::kCursorPipe].activeBit : 0;
    return true;
  }

  bool acquire(const Plan &plan)
  {
    stride = (plan.width * 4 + 63u) & ~63u;
    width = plan.width;
    height = plan.height;
    haltMask = 0;
    for (unsigned i = 0; i < plan.path.count; ++i)
      haltMask |= 1u << (kFirstDpXin + kPipes[plan.path.pipe[i]].id - 4);
    if (!vbifReady()) return false;
    const auto halt = rd32(vbif + kVbifHaltRequest), status = rd32(vbif + kVbifHaltStatus);
    if ((halt | status) & haltMask || !bandwidth.raise(plan.vote)) return false;
    streamAttempted = true;
    if (!source.configure(source.context, plan.vote.dpPixelHz, plan.stream)) return false;
    dmaPinned = true;
    for (unsigned i = 0; i < kSlotCount; ++i)
      if (!mapDpDma(i, stride * height, frames[i])) return false;
    if (gStream == Stream::pattern) {
      constexpr uint32_t bars[] = {0xffffff, 0xffff00, 0x00ffff, 0x00ff00, 0xff00ff, 0xff0000, 0x0000ff, 0};
      auto *pixels = static_cast<uint32_t *>(frames[0]);
      for (unsigned y = 0; y < height; ++y)
        for (unsigned x = 0; x < width; ++x)
          pixels[y * (stride / 4) + x] = bars[x * 8 / width];
    }
    return true;
  }

  bool prepare(unsigned slot, Frame &frame)
  {
    if (slot >= kSlotCount || !frames[slot]) return false;
    if (producer) {
      const auto &p = *producer;
      if (!p.address || p.stride < width * 4 || uint64_t(p.stride) * height != p.bytes) return false;
      const auto *src = static_cast<const uint8_t *>(p.address);
      auto *dst = static_cast<uint8_t *>(frames[slot]);
      for (unsigned y = 0; y < height; ++y)
        memcpy(dst + y * stride, src + y * p.stride, width * 4);
    }
    cleanDpDma(frames[slot], stride * height);
    frame = {stride, stride * height};
    return true;
  }

  bool vbifReady() const
  {
    const uint32_t branch = clocks(kGcc + kGccDispHfAxi);
    return (branchOn(branch) || branchHwGated(branch)) && gate().readable;
  }

  bool retire()
  {
    if (!vbifReady()) return false;
    const auto reg = vbif + kVbifHaltRequest;
    const auto before = rd32(reg);
    if (before == UINT32_MAX) return false;
    haltRequested = true;
    wr32(reg, before | haltMask);
    dsb();
    const uint32_t requested = rd32(reg);
    if (requested == UINT32_MAX || (requested & haltMask) != haltMask) return false;
    for (unsigned i = 0; i < 100; ++i) {
      const auto status = rd32(vbif + kVbifHaltStatus);
      if (status != UINT32_MAX && (status & haltMask) == haltMask) {
        haltAcknowledged = true;
        return true;
      }
      delay(nullptr, 1000);
    }
    return false;
  }

  bool release(bool wasStaged)
  {
    if (dmaPinned) {
      bool quiescent = !wasStaged;
      if (wasStaged && haltAcknowledged && vbifReady()) {
        const auto request = rd32(vbif + kVbifHaltRequest), status = rd32(vbif + kVbifHaltStatus);
        quiescent = request != UINT32_MAX && status != UINT32_MAX && (request & status & haltMask) == haltMask;
      }
      if (!retireDpDma(quiescent)) return false;
    }
    dmaPinned = false;
    for (auto &p : frames) p = nullptr;
    if (streamAttempted && !source.unconfigure(source.context)) return false;
    streamAttempted = false;
    if (!bandwidth.restore()) return false;
    if (haltRequested) {
      if (!vbifReady()) return false;
      const auto reg = vbif + kVbifHaltRequest;
      const auto before = rd32(reg);
      if (before == UINT32_MAX) return false;
      wr32(reg, before & ~haltMask);
      dsb();
      if ((rd32(reg) | rd32(vbif + kVbifHaltStatus)) & haltMask) return false;
      haltRequested = false;
      haltAcknowledged = false;
    }
    return true;
  }
};

Live gLive;

// The SSPPs the DP scanout routes (kPipes indices, one bit each): published under the DP lock after every request, read without
// that lock by the cursor plane's request path (which holds the flip transaction lock and must never wait for the DP lock).
uint32_t gHeldPipes = 0;

const Backend kBackend{
  &gLive,
  [](void *p, uint64_t gen) {
    auto &s = *static_cast<Live *>(p);
    if (!s.source.current(s.source.context, gen)) return false;
    const auto health = dpDmaHealth(!s.querying);
    s.queryBusy = health == kIOReturnBusy;
    return health == kIOReturnSuccess;
  },
  [](void *p, Occupancy &, Budget &budget) { return static_cast<Live *>(p)->inspect(budget); },
  [](void *p, uint32_t reg, uint32_t &value) {
    auto &s = *static_cast<Live *>(p);
    if (reg >= kMdpBytes || (reg & 3) || !s.gate().readable) return false;
    value = rd32(s.mdp + reg);
    return true;
  },
  [](void *p, uint32_t reg, uint32_t value) {
    auto &s = *static_cast<Live *>(p);
    if (reg >= kMdpBytes || (reg & 3) || !s.gate().readable) return false;
    wr32(s.mdp + reg, value);
    return true;
  },
  [](void *) { dsb(); },
  delay,
  [](void *p, uint64_t, const Plan &plan) { return static_cast<Live *>(p)->acquire(plan); },
  [](void *p, uint64_t, unsigned slot, Frame &frame) { return static_cast<Live *>(p)->prepare(slot, frame); },
  [](void *p, uint64_t) { const auto &s = static_cast<Live *>(p)->source; return s.video(s.context); },
  [](void *p, uint64_t) { const auto &s = static_cast<Live *>(p)->source; return s.idle(s.context); },
  [](void *p, uint64_t) { return static_cast<Live *>(p)->retire(); },
  [](void *p, uint64_t, bool wasStaged) { return static_cast<Live *>(p)->release(wasStaged); },
};

}  // namespace

bool startDpScanout(bool fixedPanel)
{
  gStream = streamProfile(pianoirq::bootArg);
  if (gStream != Stream::off && fixedPanel) gLock = IOLockAlloc();
  return gLock != nullptr;
}

void dpPanelReady()
{
  __atomic_store_n(&gPanelReady, true, __ATOMIC_RELEASE);
}

IOReturn dpScanoutRequest(void *request, const void *connection, const void *sourceOrPixels, OSObject *owner)
{
  if (!gLock) return kIOReturnUnsupported;
  auto *r = static_cast<Request *>(request);
  if (!r || !valid(*r)) return kIOReturnBadArgument;
  // The display work loop polls the head and must not block on a swap or
  // teardown. The port worker retries a contended mutation.
  if (!IOLockTryLock(gLock)) return kIOReturnBusy;
  OSObject *release = nullptr;
  IOReturn status = kIOReturnSuccess;
  r->head = {};
  r->result = Result::offline;
  switch (r->action) {
  case Action::query:
    gLive.querying = true;
    gLive.queryBusy = false;
    r->head = gScanout.head();
    gLive.querying = false;
    if (gLive.queryBusy) status = kIOReturnBusy;
    else if (!r->head.generation) gScanout.revoke();
    r->result = r->head.generation ? Result::ok : Result::offline;
    break;
  case Action::connect: {
    const auto *source = static_cast<const Source *>(sourceOrPixels);
    if (!connection || !source || !source->current || !source->configure || !source->video ||
        !source->idle || !source->unconfigure || !owner) {
      status = kIOReturnBadArgument;
      break;
    }
    if (!__atomic_load_n(&gPanelReady, __ATOMIC_ACQUIRE)) {
      r->result = Result::busy;
      break;
    }
    if (gOwner) {
      r->result = Result::busy;
      break;
    }
    owner->retain();
    gOwner = owner;
    gLive.source = *source;
    r->result = gScanout.connect(r->generation, *static_cast<const Connection *>(connection), kBackend);
    break;
  }
  case Action::present: {
    if (!gOwner || gOwner != owner || gStream != Stream::desktop || !sourceOrPixels) {
      status = kIOReturnNotPermitted;
      break;
    }
    const auto head = gScanout.head();
    if (!head.generation || head.generation != r->generation) {
      r->result = Result::stale;
      break;
    }
    gLive.producer = static_cast<const Pixels *>(sourceOrPixels);
    r->slot = head.frontSlot ^ 1;
    r->result = gScanout.present(r->generation, r->slot);
    gLive.producer = nullptr;
    break;
  }
  case Action::disconnect:
    if (gOwner && gOwner != owner) {
      status = kIOReturnNotPermitted;
      break;
    }
    r->result = gScanout.disconnect(r->generation);
    break;
  default:
    status = kIOReturnBadArgument;
    break;
  }
  if (!gScanout.ownsLease()) {
    release = gOwner;
    gOwner = nullptr;
    gLive.source = {};
  }
  __atomic_store_n(&gHeldPipes, gScanout.heldPipes(), __ATOMIC_RELEASE);
  IOLockUnlock(gLock);
  OSSafeReleaseNULL(release);
  return status;
}

bool dpScanoutHoldsPipe(unsigned pipe)
{
  return (__atomic_load_n(&gHeldPipes, __ATOMIC_ACQUIRE) >> pipe) & 1u;
}

}  // namespace pianodpu::dp
