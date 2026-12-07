// SPDX-License-Identifier: GPL-2.0-or-later
#include "DpuDpScanout.h"
#include "DpuBandwidth.h"
#include <cstdio>
#include <cstdlib>
#include <map>
#include <vector>

using namespace pianodpu;
using namespace pianodpu::dp;
using pianodpd::Result;

static unsigned checks;
#define CHECK(expr) do { ++checks; if (!(expr)) { std::fprintf(stderr, "%d: %s\n", __LINE__, #expr); std::abort(); } } while (0)

constexpr Connection mode(pianodp::DpExternalAxis h, pianodp::DpExternalAxis v, uint32_t clock)
{
  const uint32_t pixels = uint32_t(h.total) * v.total;
  return {{0x4c2d, 0x1234, 527, 296, 12345},
          {h, v, clock, uint32_t(((uint64_t(clock) << 16) + pixels / 2) / pixels)},
          {pianodp::kDpHbr2Khz, 4}};
}

constexpr auto hd = mode({2200, 1920, 44, 148, 88, true}, {1125, 1080, 5, 36, 4, true}, 148500000);
constexpr auto qhd = mode({2720, 2560, 32, 80, 48, true}, {1481, 1440, 5, 33, 3, false}, 241500000);
constexpr auto uhd = mode({4400, 3840, 88, 296, 176, true}, {2250, 2160, 10, 72, 8, true}, 594000000);
static_assert(kModes[1].hz == 120);
constexpr Budget budget{uint64_t(modes::scanoutAvgKBps(kModes[1])) * 1000,
                        kSplashPeakKBps * 1000, 575000000, 7000000000, 4500000000, 575000000};
constexpr Occupancy panel{1, 3, (3u << 16), 3, 1, 6};

static void modesAndReservations()
{
  Plan p;
  CHECK(plan(hd, panel, budget, p) == Result::ok);
  CHECK(p.path.ctl == 1 && p.path.firstLm == 4 && p.path.merge == 2 && p.path.count == 1);
  CHECK(p.path.pipe[0] == 8);
  CHECK(p.width == 1920 && p.height == 1080);
  CHECK(p.vote.activeBps == 497664000 && p.vote.addedAverageBps == 622080000);
  CHECK(p.vote.aggregateAverageBps == budget.reservedAverageBps + 622080000);
  CHECK(p.vote.dpPixelHz == 74250000 && p.vote.minimumMdpHz == 156000000);
  CHECK(p.timing.hsync == (1100u << 16 | 22) && p.timing.period == 1237500 && p.timing.pulse == 5500);
  CHECK(p.timing.hctl == (1099u << 16 | 140) && p.timing.vstart == 49640);
  CHECK(p.timing.vend == 1237499 && p.timing.activeVend == 1237639 && p.timing.polarity == 0);
  CHECK(p.stream.hTotal == 2200 && p.stream.hStart == 192 && p.stream.vStart == 41);
  CHECK(plan(qhd, panel, budget, p) == Result::ok && p.path.count == 1);
  CHECK(p.width == 2560 && p.timing.hsync == (1360u << 16 | 16) && p.timing.polarity == 2);
  CHECK(p.vote.activeBps == 884006832 && p.vote.addedAverageBps == 1091011765);
  CHECK(plan(uhd, panel, budget, p) == Result::ok && p.path.count == 2);
  CHECK(p.path.pipe[0] == 8 && p.path.pipe[1] == 9);
  CHECK(p.vote.activeBps == 1990656000 && p.vote.addedAverageBps == 2488320000);
  CHECK(p.vote.aggregateAverageBps == budget.reservedAverageBps + 2488320000);
  CHECK(p.vote.dpPixelHz == 297000000 && p.timing.hsync == (2200u << 16 | 44) && p.timing.period == 4950000);

  auto limit = budget;
  limit.maxAverageBps = budget.reservedAverageBps + 2488320000;
  CHECK(plan(uhd, panel, limit, p) == Result::ok);
  --limit.maxAverageBps;
  CHECK(plan(uhd, panel, limit, p) == Result::budget && plan(qhd, panel, limit, p) == Result::ok);
  limit = budget;
  limit.reservedAverageBps = UINT64_MAX;
  CHECK(plan(hd, panel, limit, p) == Result::budget);
  limit = budget;
  limit.maxPeakBps = budget.reservedPeakBps - 1;
  CHECK(plan(uhd, panel, limit, p) == Result::budget);
  limit = budget;
  --limit.reservedAverageBps;
  CHECK(plan(hd, panel, limit, p) == Result::budget);
  limit = budget;
  --limit.reservedPeakBps;
  CHECK(plan(hd, panel, limit, p) == Result::budget);
  limit = budget;
  limit.maxMdpHz = budget.inheritedMdpHz - 1;
  CHECK(plan(hd, panel, limit, p) == Result::budget);
  limit = budget;
  limit.inheritedMdpHz = 156000000;
  CHECK(plan(hd, panel, limit, p) == Result::ok && p.vote.minimumMdpHz == 156000000);
  CHECK(plan(qhd, panel, limit, p) == Result::budget && p.vote.minimumMdpHz == 337000000);
  limit.inheritedMdpHz = 337000000;
  CHECK(plan(qhd, panel, limit, p) == Result::ok);
  limit.inheritedMdpHz = 574999999;
  CHECK(plan(uhd, panel, limit, p) == Result::budget);
  limit.inheritedMdpHz = 575000000;
  CHECK(plan(uhd, panel, limit, p) == Result::ok && p.vote.minimumMdpHz == 575000000);
  limit.inheritedMdpHz = 336999999;
  CHECK(plan(qhd, panel, limit, p) == Result::budget);
  limit = budget;
  limit.inheritedMdpHz = limit.maxMdpHz = 575000001;
  CHECK(plan(hd, panel, limit, p) == Result::budget);
  limit = budget;
  limit.reservedAverageBps = 28000000000;
  limit.maxAverageBps = UINT64_MAX;
  CHECK(plan(hd, panel, limit, p) == Result::budget);
  const auto shortBlank = mode(hd.mode.horizontal, {1104, 1080, 5, 15, 4, true}, 145728000);
  CHECK(plan(shortBlank, panel, budget, p) == Result::ok && p.vote.addedAverageBps == 890265600);

  auto bad = uhd;
  bad.link.lanes = 2;
  CHECK(plan(bad, panel, budget, p) == Result::mode);
  bad = hd;
  bad.link.lanes = 2;
  CHECK(plan(bad, panel, budget, p) == Result::ok);
  bad = hd;
  bad.mode.horizontal.syncWidth++;
  bad.mode.horizontal.backPorch--;
  CHECK(plan(bad, panel, budget, p) == Result::mode);
  bad = hd;
  bad.mode.vertical.total++;
  CHECK(plan(bad, panel, budget, p) == Result::mode);
  bad = hd;
  bad.mode.refresh16_16--;
  CHECK(plan(bad, panel, budget, p) == Result::mode);
  bad = hd;
  bad.mode.pixelHz = UINT32_MAX;
  CHECK(plan(bad, panel, budget, p) == Result::mode);
  bad = hd;
  bad.mode.vertical = {};
  CHECK(plan(bad, panel, budget, p) == Result::mode);
  bad = hd;
  bad.sink.manufacturer = 0;
  CHECK(plan(bad, panel, budget, p) == Result::mode);

  for (auto mask : {1u, 8u}) {
    auto busy = panel;
    busy.intf |= mask;
    CHECK(plan(hd, busy, budget, p) == Result::resources);
  }
  auto busy = panel;
  busy.ctl = 0x3f;
  CHECK(plan(hd, busy, budget, p) == Result::resources);
  busy = panel;
  busy.ctl |= 2;
  busy.pp |= 1u << 5;
  busy.fetch |= 1u << 4;
  CHECK(plan(hd, busy, budget, p) == Result::ok);
  CHECK(p.path.ctl == 2 && p.path.firstLm == 6 && p.path.pipe[0] == 9);
  CHECK(plan(uhd, busy, budget, p) == Result::resources);
  busy.merge |= 1u << 3;
  CHECK(plan(hd, busy, budget, p) == Result::resources);
  busy = panel;
  busy.lm |= 1u << 4 | 1u << 7;
  CHECK(plan(hd, busy, budget, p) == Result::resources);
}

namespace {
constexpr uint32_t ctl1 = kCtlBase + kCtlStride;
struct Board {
  enum Event { acquire, prepare, flush, start, send, idle, stop, retire, reset, release };
  std::map<uint32_t, uint32_t> regs;
  std::vector<Event> events;
  Scanout engine;
  uint64_t epoch = 1;
  uint32_t ctl = ctl1;
  uint32_t skipStore = UINT32_MAX, ignoreStore = UINT32_MAX;
  uint32_t reserveFetch = 0;   // SSPPs reserved to another owner by configuration (the cursor plane's pipe on the daily line)
  unsigned writes = 0, delays = 0, dropAfter = 0;
  bool vote = false, refuseAcquire = false, refuseFrame = false, refuseSend = false, refuseIdle = false,
       refuseRetire = false, refuseRelease = false, stuckStart = false, stuckFlush = false, stuckStop = false,
       stuckReset = false, malformedFrame = false, collideDuringAcquire = false, inspectDenied = false,
       loseDuringPrepare = false, loseDuringInspect = false, unreadableFrame = false, ignoreUnbind = false, ignoreStop = false,
       unreadableMixer = false, retired = false;

  Board()
  {
    regs = {
      {kCtlBase + kCtlIntfActive, 6}, {kCtlBase + kCtlLayerActive, 3}, {kCtlBase + kCtlFetchActive, 3u << 16},
      {kCtlBase + kCtlPipeActive, 3u << 16}, {kCtlBase + kCtlMerge3dActive, 1}, {kCtlBase + kCtlDscActive, 3},
      {kCtlBase + kCtlIntfMaster, 2},
      {kIntfBase + kIntfStride + kIntfEn, 1}, {kIntfBase + 2 * kIntfStride + kIntfEn, 1},
      {kIntfBase + kIntfStride + kIntfStatus, 1}, {kIntfBase + 2 * kIntfStride + kIntfStatus, 1},
      {kIntfBase + 2 * kIntfStride + kIntfMux, 1}, {kIntfBase + kIntfMux, 0x40f},
      {kTopSplitEn, 1}, {kTopIntrEn, 1u << 27}, {kPipes[0].base + kSrc0Addr, 0xfc800000},
      {kPipes[1].base + kSrc0Addr, 0xfc800000}, {kLmBase + kLmBgSrcSel, 0xc040},
      {kDsppBase + kPcc, 1}, {kMerge3dBase[0] + 4, 3}, {kDscBase + kDscEnc[0], 1},
    };
  }

  uint32_t read(uint32_t off) const
  {
    auto it = regs.find(off);
    return it == regs.end() ? 0 : it->second;
  }

  void write(uint32_t off, uint32_t value)
  {
    // Independent write-domain check. Every top, panel, DSPP, DSC, PP,
    // VBIF and SMMU register is outside the fixture's writable region.
    const bool allowed = (off >= ctl && off < ctl + kCtlStride) ||
                         (off >= kIntfBase && off < kIntfBase + kIntfStride) ||
                         (off >= kLmBase + 4 * kLmStride && off < kLmBase + 6 * kLmStride) ||
                         (off >= kPipes[8].base && off <= kPipes[9].base + kOpMode + 0x200) ||
                         (off >= kMerge3dBase[2] && off <= kMerge3dBase[2] + 4);
    CHECK(allowed && vote);
    if (off == ctl + kCtlFlush) events.push_back(flush);
    if (off == ctl + kCtlSwReset) {
      CHECK(retired);
      events.push_back(reset);
    }
    if (off == kIntfBase + kIntfEn) {
      CHECK(value || retired);
      events.push_back(value ? start : stop);
    }
    if (ignoreStop && off == kIntfBase + kIntfEn && !value) return;
    if (ignoreUnbind && off == kIntfBase + kIntfMux && (value & 0xfu) == 0xfu) return;
    regs[off] = value;
    writes++;
  }

  void tick()
  {
    if (++delays == dropAfter) epoch++;
    if (!stuckStart && read(kIntfBase + kIntfEn)) regs[kIntfBase + kIntfStatus] = 1;
    if (!stuckStop && !read(kIntfBase + kIntfEn)) regs[kIntfBase + kIntfStatus] = 0;
    if (read(kIntfBase + kIntfStatus)) regs[kIntfBase + kIntfFrameCount]++;
    if (!stuckFlush) regs[ctl + kCtlFlush] = 0;
    if (!stuckReset && read(ctl + kCtlSwReset)) {
      regs[ctl + kCtlSwReset] = 0;
      regs[ctl + kCtlFlush] = 0;
    }
  }

  static Board &at(void *p) { return *static_cast<Board *>(p); }

  Backend backend()
  {
    return {this,
      [](void *p, uint64_t g) { return g == at(p).epoch; },
      [](void *p, Occupancy &, Budget &b) {
        auto &board = at(p);
        if (board.loseDuringInspect) ++board.epoch;
        b = budget;
        b.reservedFetch = board.reserveFetch;
        return !board.inspectDenied;
      },
      [](void *p, uint32_t off, uint32_t &value) {
        auto &b = at(p);
        if (b.unreadableFrame && off == kIntfBase + kIntfFrameCount) return false;
        // A mixer word the lease cannot read is never written back at the unwind: the connect must refuse first.
        if (b.unreadableMixer && off == kLmBase + 4 * kLmStride + lmStage(0) + kLmConstAlpha) return false;
        value = b.read(off);
        return true;
      },
      [](void *p, uint32_t off, uint32_t v) {
        auto &b = at(p);
        if (off == b.skipStore) {
          b.skipStore = UINT32_MAX;
          return false;
        }
        if (off != b.ignoreStore || !v) b.write(off, v);
        return true;
      },
      [](void *) {},
      [](void *p, unsigned) { at(p).tick(); },
      [](void *p, uint64_t, const Plan &config) {
        auto &b = at(p);
        b.events.push_back(acquire);
        CHECK(config.vote.aggregateAverageBps > budget.reservedAverageBps);
        b.vote = true;
        b.retired = false;
        b.ctl = kCtlBase + config.path.ctl * kCtlStride;
        if (b.collideDuringAcquire) b.regs[b.ctl + kCtlIntfActive] = 2;
        return !b.refuseAcquire;
      },
      [](void *p, uint64_t, unsigned, Frame &frame) {
        auto &b = at(p);
        b.events.push_back(prepare);
        if (b.loseDuringPrepare) ++b.epoch;
        if (b.refuseFrame) return false;
        frame = {b.malformedFrame ? 1u : 16384u, 16384u * 2160};
        return true;
      },
      [](void *p, uint64_t) {
        auto &b = at(p);
        b.events.push_back(send);
        CHECK(b.engine.head().generation == 0);
        return !b.refuseSend;
      },
      [](void *p, uint64_t) {
        auto &b = at(p);
        b.events.push_back(idle);
        CHECK(!b.engine.head().generation && b.retired && b.read(kIntfBase + kIntfEn));
        return !b.refuseIdle;
      },
      [](void *p, uint64_t) {
        auto &b = at(p);
        b.events.push_back(retire);
        CHECK(!b.engine.head().generation && b.vote);
        if (b.refuseRetire) return false;
        b.retired = true;
        return true;
      },
      [](void *p, uint64_t, bool wasStaged) {
        auto &b = at(p);
        b.events.push_back(release);
        CHECK(!b.engine.head().generation && !b.read(kIntfBase + kIntfStatus));
        CHECK(wasStaged == b.retired);
        if (!b.refuseRelease) b.vote = false;
        return !b.refuseRelease;
      }};
  }

  void connect(const Connection &c = hd) { CHECK(engine.connect(epoch, c, backend()) == Result::ok && vote); }
};

// The mixers as an unused pair is found (hotplug): nothing staged, arbitrary blend op, constant alpha and op mode.
constexpr uint32_t kFoundBlend = 0x250, kFoundAlpha = 0x01ff0000, kFoundOpMode[2] = {0x3, 0x80000005};
void seedUnusedMixers(Board &b)
{
  for (unsigned i = 0; i < 2; ++i) {
    const uint32_t m = kLmBase + (4 + i) * kLmStride;
    b.regs[m + kLmBgSrcSel] = 0xc0c0;
    b.regs[m + lmStage(0) + kLmFgSrcSel] = 0xc0c0;
    b.regs[m + lmStage(0) + kLmBlendOp] = kFoundBlend;
    b.regs[m + lmStage(0) + kLmConstAlpha] = kFoundAlpha;
    b.regs[m + kLmOpMode] = kFoundOpMode[i];
  }
}

// While the lease is up each pipe carries the live DMA4 cursor's words (the op-mode override, format, unpack, a zero pixel
// extension whose window is the source size) and sits on its mixer's first numbered stage under the opaque blend; the base stage
// and the stages above blend nothing, and each mixer keeps the op-mode bits it was found with.
void stagedWords(const Board &b, unsigned count, uint32_t width, uint32_t height, unsigned firstPipe = 8)
{
  const uint32_t w = width / count, size = height << 16 | w;
  for (unsigned i = 0; i < count; ++i) {
    const uint32_t s = kPipes[firstPipe + i].base, m = kLmBase + (4 + i) * kLmStride;
    CHECK(b.read(s + kOpMode) == kPipeOpMode && b.read(s + kSrcFormat) == kPipeFormat && b.read(s + kUnpack) == kPipeUnpack);
    CHECK(b.read(s + kSrcSize) == size && b.read(s + kOutSize) == size && b.read(s + kSrcXy) == i * w);
    for (uint32_t ext : kPipePixelExt) CHECK(b.read(s + ext) == 0 && b.read(s + ext + 4) == 0 && b.read(s + ext + 8) == size);
    CHECK(b.read(m + kLmBgSrcSel) == 0xc0c0 && b.read(m + kLmOutSize) == size);
    CHECK(b.read(m + lmStage(0) + kLmFgSrcSel) == (0xc000u | kPipes[firstPipe + i].id) &&
          b.read(m + lmStage(0) + kLmBlendOp) == kPipeStageBlend && b.read(m + lmStage(0) + kLmConstAlpha) == kPipeStageAlpha);
    for (unsigned stage = 1; stage < kLmStages; ++stage) CHECK(b.read(m + lmStage(stage) + kLmFgSrcSel) == 0xc0c0);
    CHECK(b.read(m + kLmOpMode) == ((i ? 0x80000000u : 0u) | (kFoundOpMode[i] & 0x7fffffffu)));
  }
}

// After the unwind the two source selects are "none" and the other three words are the found ones.
void restoredWords(const Board &b, unsigned count)
{
  for (unsigned i = 0; i < count; ++i) {
    const uint32_t m = kLmBase + (4 + i) * kLmStride;
    CHECK(b.read(m + kLmBgSrcSel) == 0xc0c0 && b.read(m + lmStage(0) + kLmFgSrcSel) == 0xc0c0);
    CHECK(b.read(m + lmStage(0) + kLmBlendOp) == kFoundBlend && b.read(m + lmStage(0) + kLmConstAlpha) == kFoundAlpha &&
          b.read(m + kLmOpMode) == kFoundOpMode[i]);
  }
}

// The cursor plane's pipe (DMA4) is reserved by configuration: a one-pipe mode takes DMA5 beside it, a two-pipe (4K) mode needs
// both and is refused with nothing written. Without the reservation the lease takes the first free pipe and reports what it holds.
void reservedPipe()
{
  constexpr uint32_t cursorPipe = 1u << kPipes[overlay::kCursorPipe].activeBit;
  static_assert(overlay::kCursorPipe == 8);
  Board free;
  free.connect(uhd);
  CHECK(free.engine.heldPipes() == ((1u << 8) | (1u << 9)));
  CHECK(free.engine.disconnect(1) == Result::ok && free.engine.heldPipes() == 0);
  free.epoch = 2;
  free.connect();
  CHECK(free.engine.heldPipes() == (1u << 8) && free.read(kPipes[8].base + kSrc0Addr) == slotIova(0));
  CHECK(free.engine.disconnect(2) == Result::ok && free.engine.heldPipes() == 0);

  Board wide;
  seedUnusedMixers(wide);
  wide.reserveFetch = cursorPipe;
  CHECK(wide.engine.connect(1, uhd, wide.backend()) == Result::resources && !wide.writes && wide.events.empty() &&
        !wide.engine.ownsLease() && !wide.engine.heldPipes());
  wide.epoch = 2;
  wide.connect();
  CHECK(wide.engine.heldPipes() == (1u << 9) && wide.read(kPipes[9].base + kSrc0Addr) == slotIova(0));
  CHECK(!wide.read(kPipes[8].base + kSrc0Addr) && !wide.read(kPipes[8].base + kSrcFormat) && !wide.read(kPipes[8].base + kOpMode));
  stagedWords(wide, 1, hd.mode.horizontal.active, hd.mode.vertical.active, 9);
  CHECK(wide.engine.disconnect(2) == Result::ok && !wide.engine.heldPipes());
  restoredWords(wide, 1);

  // A held pipe is published only while the lease routes it: not in the acquired or retired states.
  Board publishing;
  publishing.connect();
  publishing.refuseRetire = true;
  CHECK(publishing.engine.disconnect(1) == Result::held && publishing.engine.heldPipes() == (1u << 8));
  publishing.refuseRetire = false;
  CHECK(publishing.engine.disconnect(1) == Result::ok && publishing.engine.heldPipes() == 0);
}

void hotplug()
{
  Board b;
  seedUnusedMixers(b);
  const auto panelRegs = b.regs;
  b.regs[kIntfBase + kIntfFrameCount] = UINT32_MAX - 1;
  b.connect(uhd);
  using E = Board::Event;
  CHECK(b.events == std::vector<E>({E::acquire, E::prepare, E::flush, E::start, E::send}));
  CHECK(b.engine.head().generation == 1 && b.engine.head().frontSlot == 0 && b.engine.head().frame == 0);
  stagedWords(b, 2, uhd.mode.horizontal.active, uhd.mode.vertical.active);
  CHECK(b.read(ctl1 + kCtlIntfActive) == 1 && b.read(ctl1 + kCtlLayerActive) == 0x30);
  CHECK(b.read(ctl1 + kCtlFetchActive) == 0x30 && b.read(ctl1 + kCtlMerge3dActive) == 4);
  CHECK(b.read(kIntfBase + kIntfMux) == 0x404 && b.read(kMerge3dBase[2] + 4) == 3);
  CHECK(b.read(kPipes[9].base + kSrcXy) == 1920 && b.read(kPipes[9].base + kSrc0Addr) == slotIova(0));
  CHECK(b.read(kIntfBase + kIntfConfig2) == 0x11);
  CHECK(b.engine.present(0, 1) == Result::stale && b.engine.present(1, 0) == Result::busy);
  b.malformedFrame = true;
  const auto before = b.writes;
  CHECK(b.engine.present(1, 1) == Result::backend && b.writes == before && b.engine.head().frontSlot == 0);
  b.malformedFrame = false;
  CHECK(b.engine.present(1, 1) == Result::ok && b.engine.head().frontSlot == 1);
  CHECK(b.read(kPipes[8].base + kSrc0Addr) == slotIova(1) && b.read(kPipes[9].base + kSrc0Addr) == slotIova(1));
  b.epoch++;
  CHECK(!b.engine.head().generation && b.engine.connect(b.epoch, hd, b.backend()) == Result::busy);
  CHECK(b.engine.disconnect(b.epoch) == Result::stale && b.vote);
  b.events.clear();
  CHECK(b.engine.disconnect(1) == Result::ok && !b.vote);
  CHECK(b.events == std::vector<E>({E::retire, E::idle, E::stop, E::reset, E::release}));
  CHECK(b.engine.disconnect(1) == Result::ok);
  CHECK(b.read(kIntfBase + kIntfMux) == 0x40f && !b.read(ctl1 + kCtlIntfActive));
  CHECK(!b.read(kMerge3dBase[2] + 4) && !b.read(kPipes[9].base + kSrc0Addr));
  restoredWords(b, 2);
  for (auto [reg, value] : panelRegs)
    if (reg != kIntfBase + kIntfMux) CHECK(b.read(reg) == value);
  b.connect();
  stagedWords(b, 1, hd.mode.horizontal.active, hd.mode.vertical.active);
  CHECK(b.engine.present(1, 0) == Result::stale && b.engine.disconnect(1) == Result::stale);
  CHECK(b.engine.head().generation == 2 && b.engine.disconnect(2) == Result::ok);
  restoredWords(b, 1);
  CHECK(b.engine.connect(2, hd, b.backend()) == Result::stale);
}

void failures()
{
  // A running INTF and zero CTL_FLUSH do not prove a skipped flush or a
  // silently ignored source update. Retire before the old slot can be reused.
  for (unsigned failure = 0; failure < 3; ++failure) {
    Board b;
    b.connect(uhd);
    if (failure == 0)
      b.skipStore = ctl1 + kCtlFlush;
    else if (failure == 1)
      b.ignoreStore = ctl1 + kCtlFlush;
    else
      b.ignoreStore = kPipes[9].base + kSrc0Addr;
    b.refuseRetire = true;
    CHECK(b.engine.present(1, 1) == Result::held && b.vote && !b.engine.head().generation);
    CHECK(b.engine.present(1, 0) == Result::offline && b.events.back() == Board::retire);
    b.refuseRetire = false;
    CHECK(b.engine.disconnect(1) == Result::ok && !b.vote);
  }
  {
    Board b;
    b.connect();
    b.skipStore = ctl1 + kCtlSwReset;
    CHECK(b.engine.disconnect(1) == Result::held && b.vote && b.retired);
    CHECK(b.events.back() == Board::stop);
    CHECK(b.engine.disconnect(1) == Result::ok && !b.vote);
  }

  for (auto failure : {&Board::inspectDenied, &Board::refuseAcquire, &Board::refuseFrame,
                        &Board::malformedFrame, &Board::collideDuringAcquire, &Board::stuckStart, &Board::refuseSend}) {
    Board b;
    b.*failure = true;
    const auto result = b.engine.connect(1, hd, b.backend());
    CHECK(result == (failure == &Board::collideDuringAcquire ? Result::resources : Result::backend));
    CHECK(!b.engine.ownsLease() && !b.vote && !b.engine.head().generation);
    if (failure != &Board::stuckStart && failure != &Board::refuseSend) CHECK(!b.writes);
  }

  for (auto failure : {&Board::stuckStop, &Board::refuseIdle, &Board::refuseRetire,
                        &Board::stuckReset, &Board::ignoreUnbind, &Board::refuseRelease}) {
    Board b;
    b.connect();
    b.*failure = true;
    CHECK(b.engine.disconnect(1) == Result::held && b.vote && !b.engine.head().generation);
    if (failure == &Board::refuseIdle || failure == &Board::refuseRetire)
      CHECK(b.read(ctl1 + kCtlIntfActive) == 1 && (b.read(kIntfBase + kIntfMux) & 0xfu) == 4);
    if (failure == &Board::refuseRetire)
      CHECK(!b.retired && b.read(kIntfBase + kIntfEn) == 1 && b.events.back() == Board::retire);
    CHECK(b.engine.present(1, 1) == Result::offline);
    CHECK(b.engine.connect(2, hd, b.backend()) == Result::busy);
    b.*failure = false;
    CHECK(b.engine.disconnect(1) == Result::ok && !b.vote && !b.engine.ownsLease());
  }

  Board b;
  b.connect();
  b.stuckFlush = true;
  b.dropAfter = b.delays + 1;
  CHECK(b.engine.present(1, 1) == Result::stale && !b.vote && !b.engine.head().generation);
  CHECK(b.engine.connect(1, hd, b.backend()) == Result::stale);
  b.stuckFlush = false;
  b.connect();
  CHECK(b.engine.disconnect(2) == Result::ok && !b.vote);

  Board c;
  c.regs[kIntfBase + 3 * kIntfStride + kIntfStatus] = 1;
  CHECK(c.engine.connect(1, hd, c.backend()) == Result::resources && !c.writes);
  c.regs[kIntfBase + 3 * kIntfStride + kIntfStatus] = 0;
  c.regs[kCtlBase + kCtlFlush] = 1u << kPipes[8].flushBit;
  CHECK(c.engine.connect(1, uhd, c.backend()) == Result::resources && !c.writes);
  c.regs[kCtlBase + kCtlFlush] = 0;
  c.regs[kCtlBase + kCtlLayerActive] = UINT32_MAX;
  CHECK(c.engine.connect(1, hd, c.backend()) == Result::backend && !c.writes);

  Board parked;
  parked.regs[kCtlBase + kCtlIntfActive] = 4;
  CHECK(parked.engine.connect(1, hd, parked.backend()) == Result::resources && parked.events.empty());
  Board moved;
  moved.regs[kIntfBase + kIntfStride + kIntfMux] = 4;
  CHECK(moved.engine.connect(1, hd, moved.backend()) == Result::resources && moved.events.empty());
  Board stagedPipe;
  stagedPipe.regs[kLmBase + lmStage(3) + kLmFgSrcSel] = 0xc004;
  CHECK(stagedPipe.engine.connect(1, uhd, stagedPipe.backend()) == Result::resources && stagedPipe.events.empty());

  Board changed;
  changed.loseDuringInspect = true;
  CHECK(changed.engine.connect(1, hd, changed.backend()) == Result::stale && changed.events.empty());
  changed.loseDuringInspect = false;
  changed.connect();
  changed.loseDuringPrepare = changed.refuseFrame = true;
  CHECK(changed.engine.present(2, 1) == Result::stale && !changed.vote && !changed.engine.head().generation);

  Board failedRead;
  failedRead.connect();
  const auto frame = failedRead.engine.head().frame;
  failedRead.unreadableFrame = true;
  CHECK(failedRead.engine.head().generation == 1 && failedRead.engine.head().frame == frame);
  CHECK(failedRead.engine.present(1, 1) == Result::backend && !failedRead.vote);

  Board failedStop;
  failedStop.stuckStart = failedStop.ignoreStop = true;
  CHECK(failedStop.engine.connect(1, hd, failedStop.backend()) == Result::held && failedStop.vote && failedStop.retired);
  failedStop.ignoreStop = false;
  CHECK(failedStop.engine.disconnect(1) == Result::ok && !failedStop.vote && failedStop.retired);

  // The mixers' found words: one the lease cannot read refuses the connect before anything is staged (nothing is ever written
  // back from an unknown word); a restore store that fails keeps the lease until the retry reads back.
  Board blind;
  blind.unreadableMixer = true;
  CHECK(blind.engine.connect(1, hd, blind.backend()) == Result::backend && !blind.engine.ownsLease() && !blind.vote);
  for (uint32_t word : {kLmBgSrcSel, lmStage(0) + kLmFgSrcSel, lmStage(0) + kLmBlendOp, lmStage(0) + kLmConstAlpha, kLmOpMode}) {
    Board r;
    seedUnusedMixers(r);
    r.connect(uhd);
    r.skipStore = kLmBase + 5 * kLmStride + word;
    CHECK(r.engine.disconnect(1) == Result::held && r.vote && !r.engine.head().generation);
    CHECK(r.engine.disconnect(1) == Result::ok && !r.vote && !r.engine.ownsLease());
    restoredWords(r, 2);
  }
}
}  // namespace

int main()
{
  modesAndReservations();
  reservedPipe();
  hotplug();
  failures();
  std::printf("PianoDpu DP scanout: %u checks, 0 failures\n", checks);
}
