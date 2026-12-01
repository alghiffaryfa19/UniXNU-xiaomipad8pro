// SPDX-License-Identifier: GPL-2.0-or-later
#include "DpSm8750Kernel.h"
#include "DpSm8750.h"

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include "PianoMmVotes.h"
#include "SpmiObserver.h"
#include "UsbHostHw.h"
#include "../PianoA830/adreno830/platform/sm8750/Sm8750Rpmh.h"

extern "C" {
extern volatile uint32_t sm8750_gcc_vote_owner;
extern volatile uint32_t piano_mm_votes_owner;
extern volatile uint32_t piano_mm_votes[PIANO_MM_WORDS];
}

namespace pianodp {
namespace {

constexpr uint32_t kTag = 0x44503041; // DP0A
constexpr uint32_t kMmcxHbr2 = 0xc0; // DT dp_opp_table: SVS_L1
constexpr uint32_t kMmcxPanelFloor = 0x140; // existing firmware panel floor (PianoMmVotes.h)

struct Page {
  uint64_t base;
  IOMemoryMap *map;
};
Page gPages[32];
unsigned gPageCount;
IOMemoryMap *gRpmhMap;
Sm8750RpmhArc gMmcx;
bool gMmcxRequested, gMmcxUncertain;

IOMemoryMap *mapRange(uint64_t pa, uint64_t size)
{
  IODeviceMemory *memory = IODeviceMemory::withRange(pa, size);
  IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (memory) memory->release();
  return map;
}

uintptr_t address(uint64_t reg)
{
  const uint64_t base = reg & ~0xfffull;
  for (unsigned i = 0; i < gPageCount; ++i)
    if (gPages[i].base == base) return gPages[i].map->getVirtualAddress() + (reg - base);
  if (gPageCount == sizeof gPages / sizeof gPages[0]) return 0;
  auto *map = mapRange(base, 0x1000);
  if (!map) return 0;
  gPages[gPageCount++] = {base, map};
  return map->getVirtualAddress() + (reg - base);
}

uint32_t load(uintptr_t va)
{
  uint32_t word;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(word) : "r"(va) : "memory");
  return word;
}

void store(uintptr_t va, uint32_t word)
{
  __asm__ volatile("str %w0, [%1]; dsb osh" :: "r"(word), "r"(va) : "memory");
}

uint32_t read(void *, uint64_t reg)
{
  const uintptr_t va = address(reg);
  return va ? load(va) : UINT32_MAX;
}

void write(void *, uint64_t reg, uint32_t word)
{
  if (const uintptr_t va = address(reg)) store(va, word);
}

void delay(void *, unsigned us)
{
  if (us >= 1000) IOSleep(us / 1000);
  if (us % 1000) IODelay(us % 1000);
}

bool gccLock(void *)
{
  for (unsigned i = 0; i < 500; ++i) {
    uint32_t expected = 0;
    if (__atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &expected, kTag, false,
                                    __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return true;
    IODelay(10);
  }
  return false;
}

void gccUnlock(void *) { __atomic_store_n(&sm8750_gcc_vote_owner, 0u, __ATOMIC_RELEASE); }

uint64_t spmiAddress(pianopower::Window window, uint32_t offset)
{
  using namespace pianopower;
  constexpr uint64_t bases[] = {kSpmiCore, kSpmiCnfg, kSpmiObsv};
  return bases[unsigned(window)] + offset;
}

bool railsReady(void *)
{
  using namespace pianopower;
  static const Io io{
    nullptr,
    [](void *, Window w, uint32_t off) { return read(nullptr, spmiAddress(w, off)); },
    [](void *, Window w, uint32_t off, uint32_t val) { write(nullptr, spmiAddress(w, off), val); },
    delay,
  };
  // Same shared LDOs as the native M31 and DSI PHYs. Observe through the
  // common SPMI lock. The DP probe does not take over their regulator votes.
  const auto arb = spmiArbiter(io);
  if (!arb.v7) return false;

  const auto ldoReady = [&](uint16_t ppid, unsigned low, unsigned high) {
    const auto apid = spmiFindApid(io, arb, ppid).apid;
    uint8_t type = 0, status = 0, setpoint[7]{};
    if (spmiRead(io, apid, 4, &type, 1) != ReadResult::ok || type != 4 ||
        spmiRead(io, apid, 8, &status, 1) != ReadResult::ok ||
        spmiRead(io, apid, 0x40, setpoint, sizeof setpoint) != ReadResult::ok) return false;
    const unsigned mv = setpoint[0] | unsigned(setpoint[1]) << 8;
    return (status & setpoint[6] & 0x80) && mv >= low && mv <= high;
  };
  return (ldoReady(0x3c2, 880, 912) || ldoReady(0x341, 880, 912)) &&
         (ldoReady(0x6c3, 1200, 1256) || ldoReady(0x642, 1200, 1256));
}

uint32_t rpmhLoad(void *base, uint32_t off) { return load(uintptr_t(base) + off); }
void rpmhStore(void *base, uint32_t off, uint32_t word) { store(uintptr_t(base) + off, word); }

bool loadMmcx()
{
  if (gRpmhMap) return true;
  auto *db = static_cast<Sm8750CmdDb *>(IOMallocData(sizeof(Sm8750CmdDb)));
  if (!db) return false;
  auto *map = mapRange(pianohw::kCmdDb, Sm8750CmdDbBytes);
  bool ok = false;
  if (map) {
    const Sm8750RpmhIo io{reinterpret_cast<void *>(map->getVirtualAddress()), rpmhLoad, nullptr, nullptr};
    unsigned count = 0;
    ok = !Sm8750CmdDbCopy(&io, db) &&
         !Sm8750CmdDbArc(db, "mmcx.lvl", &gMmcx.addr, gMmcx.vlvl, &count);
    if (ok) gMmcx.count = uint8_t(count);
    map->release();
  }
  IOFreeData(db, sizeof(Sm8750CmdDb));
  gMmcx.present = ok;
  if (ok) gRpmhMap = mapRange(pianohw::kRscDrv2, pianohw::kRscDrv2Bytes);
  return gRpmhMap != nullptr;
}

Sm8750RpmhIo rpmhIo()
{
  return {reinterpret_cast<void *>(gRpmhMap->getVirtualAddress()), rpmhLoad, rpmhStore, delay};
}

bool voteMmcx(void *, bool on)
{
  if (gMmcxUncertain) return false;
  if (!on && !gMmcxRequested) return true;
  if (!loadMmcx()) return false;
  static const PianoMmVotesOps ops{
    nullptr,
    [](void *, unsigned resource) { return resource == PIANO_MM_MMCX ? gMmcx.addr : 0u; },
    [](void *, unsigned resource, uint32_t value, uint32_t *level) {
      return resource == PIANO_MM_MMCX ? Sm8750RpmhArcLevel(&gMmcx, value, level) : int(Sm8750RpmhArgument);
    },
    [](void *, const PianoMmCmd *commands, unsigned count) {
      if (count != 1) return int(Sm8750RpmhArgument);
      const Sm8750RpmhCmd cmd{commands[0].addr, commands[0].data};
      const auto io = rpmhIo();
      Sm8750RpmhResult result{};
      const int rc = Sm8750RpmhWriteActive(&io, &cmd, 1, 1, &result);
      gMmcxUncertain = rc == Sm8750RpmhTimeout || rc == Sm8750RpmhIoError;
      return rc;
    },
    [](void *, uint32_t ms) { IOSleep(ms); },
    nullptr,
  };
  PianoMmVotes vote{};
  vote.words = piano_mm_votes;
  vote.lock = &piano_mm_votes_owner;
  vote.tag = kTag;
  vote.client = PIANO_MM_DISPLAY;
  vote.bound_ms = 100;
  vote.floor[PIANO_MM_MMCX] = kMmcxPanelFloor;
  vote.ops = &ops;
  const uint32_t needs[PIANO_MM_RESOURCES] = {0, on ? kMmcxHbr2 : 0u, 0};
  if (piano_mm_votes_update(&vote, 1u << PIANO_MM_MMCX, needs) != PianoMmOk) return false;
  gMmcxRequested = gMmcxRequested || on;
  const auto io = rpmhIo();
  Sm8750RpmhResult result{};
  uint32_t actual = UINT32_MAX;
  const int rc = Sm8750RpmhReadActive(&io, gMmcx.addr, &actual, &result);
  // Other broker users can change their own needs after the update. This
  // client's requirement is covered by the permanent panel floor.
  const bool ok = !rc && actual < gMmcx.count && gMmcx.vlvl[actual] >= kMmcxPanelFloor;
  if (ok && !on) gMmcxRequested = false;
  return ok;
}

DpSm8750 gBoard({{nullptr, read, write, delay}, railsReady, voteMmcx, gccLock, gccUnlock}, piano_usbc_combo_lease);
DpComboPhy gCombo(gBoard.ops());

} // namespace

DpSm8750 &dpBoard() { return gBoard; }

DpComboPhy &dpBoardCombo() { return gCombo; }

int dpBoardOrientation()
{
  using namespace pianousbhost;
  // Resolve the GPIO page on the port worker before the first ticket is
  // issued. Scanout queries on other threads only use this cached VA.
  static uintptr_t gpioVa;
  uintptr_t va = __atomic_load_n(&gpioVa, __ATOMIC_ACQUIRE);
  if (!va) {
    va = address(tlmmCfg(kGpioOrientation));
    if (!va) return -1;
    __atomic_store_n(&gpioVa, va, __ATOMIC_RELEASE);
  }
  const uint32_t cfg = load(va);
  if (cfg == UINT32_MAX || (cfg & ((0xfu << 2) | (1u << 9)))) return -1;
  const uint32_t value = load(va + 4);
  return value == UINT32_MAX || load(va) != cfg ? -1 : int(value & 1);
}

} // namespace pianodp
