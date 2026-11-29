// SPDX-License-Identifier: GPL-2.0-or-later
// PianoCamera level 3 (piano-camera=3): RAW10 frames from one sensor through CSIPHY -> CSID-lite0 -> TFE-lite0's RDI0 write master
// into one physically contiguous buffer, a bounded number of them, one frame's statistics logged, everything down again in
// reverse. No ISP. Portable over level 2's ops class O (CameraPower.h), which adds for this level:
//   int mmBus(bool on);                          MM1 (the camera NoC) through the shared multimedia votes (PianoMmVotes.h)
//   bool dmaAlloc(uint64_t bytes, bool tables, Dma &d);  void dmaFree(Dma &d);   the frame buffer (and the window's table pages)
//   void cacheClean(const void *p, uint64_t n);  void cacheInvalidate(const void *p, uint64_t n);   to/from the point of coherency
//   uint64_t nowUs();
// Every store goes through put()/putQuiet(), which refuse an address outside level 3's allowlist (writable(): GCC's camera HF AXI
// branch; CAMCC PLL0 and the stream's clock sources and branches; the sensor's CSIPHY; CSID-lite0; TFE-lite0's bus words and write
// master 0; the SMMU words of the route's own group and bank and the global TLB invalidate); level 2's Session keeps its own
// allowlist for the sensor's power and bus. Every wait is bounded; the stream has a hard deadline.
//
// The sequence (Linux's order: camss.c, camss-csiphy-3ph-1-0.c, camss-csid-980.c, camss-vfe-gen4.c, the sensor drivers; facts in
// CameraHw.h, the PHY's lane table and the sensors' tables data in data/camera):
//   300 the sensor powered and its chip ID read (level 2's steps 201-230, with TITAN_TOP and the camera AHB for either bus, CAMCC's
//       domains voted at 201; the rear's MCLK at 24 MHz); refused if TITAN_TOP was already on (someone else's CAMSS)
//   301 MM1 on (the shared votes)                           302 GCC's camera HF AXI branch (halt check skipped, as Linux)
//   303 CAMCC PLL0: Linux's configuration when not running (a PLL0 found running must be at L 0x3e), RUN, LOCK_DET <= 1.5 ms,
//       its outputs, OUTCTRL                                 304 the clock sources (cphy_rx, the PHY's timer, ife_lite and its CSID
//       at 400 MHz, camnoc_rt_axi at 200 MHz; each switched with its root forced on) and the eleven branches
//   305 CSID-lite0's and TFE-lite0's HW_VERSION              306 the SMMU route of stream 0x1c00 (CameraSmmu.h: our bounded window)
//   307 the frame buffer: the mode's stride x height + a guard of at least 256 KiB (a canary), 2 MiB aligned; the window applied
//   308 CSID-lite0 reset (RST_DONE <= 500 ms)                309 write master 0: frame mode, the frame increment, the address
//   310 CSID-lite0: RX (4 lanes, the PHY, the lane map), RDI0 (RAW10, payload only, MIPI packing), the interrupt masks, the
//       register updates (AUP, RUP, twice), RDI0 start       311 the CSIPHY: reset, version, lanes, the 103-entry table with the
//       settle count, interrupts masked                       312 the sensor's start/init/mode tables, the rear's controls (test
//       pattern, orientation, exposure, gain, frame length), stream on last
//   320 the stream: the four status words read and cleared just before stream-on (logged: what was set before any frame), then
//       BUF_DONE polled (first frame <= 1 s, each next <= 200 ms, all <= piano-camera-timeout-ms); a BUF_DONE less than 1 ms after
//       stream-on or after the previous frame is counted as stale, not as a frame; the write master re-armed with the same buffer
//       after each frame; per frame the times of SOF, EOF and BUF_DONE; the first CSI2 RX and RDI error words with their times; the
//       CSIPHY's status words at the first frame and at the end
//   330 stop: write master off, RDI0 stopped, the sensor's off table, PHY lanes off and reset, late frames counted, CSID reset
//   331 the statistics (min/max/mean and an 8-bin histogram per Bayer position, eight vertical bands, the written extent, the guard,
//       the first rows' bytes); everything level 3 found is logged here, before the power-down (c3rp/c3r, 2026-11-12: an abort in
//       the old power-down lost every line of the report, the chip ID's included)
//   340 down, nothing touched after its clock, power or vote is gone (c3rp/c3r): the SMMU route first, while MM1, GCC's HF AXI and
//       the camera NoC's clocks still run (its TLB maintenance reaches the camera's TBU, inferred); then the branches, the clock
//       sources (before PLL0), PLL0, HF AXI, MM1; level 2's power-down (the sensor's bus, TITAN_TOP, the MCLK, the rails, GCC,
//       CAMCC's domains last); the buffer freed only once the write master read back stopped, its clock off and the route released
#pragma once
#include <stdint.h>
#include <string.h>
#include "CameraPower.h"
#include "CameraSmmu.h"
#include "Gt9764.h"
#include "CameraAf.h"
#include "CameraPix.h"
#include "CameraTables.h"   // generated from data/camera (tooling/camera/sensor-tables.py header)

namespace pianocamera {

struct StreamOptions {
  unsigned frames = 2;            // BUF_DONEs to collect (piano-camera-frames, 1..8)
  bool live = false;              // one private DMA address queued at a time, until the owner cancels
  unsigned liveProbeFrames = 0;   // a bounded live run keeps its frames out of the client ring
  bool liveDiagnostics = false;
  bool pattern = true;            // the rear's colour bars (piano-camera-pattern; 0: the scene)
  unsigned timeoutMs = 3000;      // the stream's hard bound from stream-on (piano-camera-timeout-ms, 500..10000)
  unsigned firstFrameMs = 1000, frameMs = 200, pollUs = 100, lateMs = 100;
  unsigned staleUs = 1000;        // a BUF_DONE this soon after stream-on or the previous frame is stale, not a frame (30 fps: 33 ms)
  unsigned gain = 64;             // the rear's analogue gain code with its colour bars (32 = 1x; piano-camera-gain)
  int stopAt = 0;                 // piano-camera-stop: power down after this step (300..331)
  // The exposure loop (the scene: the front always, the rear without its colour bars; piano-camera-ae=0 leaves it out): from the
  // driver's defaults, a sample of every frame after a change, exposure x gain scaled toward aeTarget above black, aeSteps samples
  // at most, aeSettle frames after each change before its sample (the sensors apply a new exposure a frame or two later).
  bool ae = true;
  bool aeV2 = false;               // finite captures: piano-camera-ae-v2=1
  bool ae50Hz = true;              // live: piano-camera-ae-mains=0 disables the shutter grid
  bool rearFocus = false;          // live rear scene, opted in at boot
  // The Spectra pixel path (piano-camera-pix=1; live application streams only): full CSID IPP -> TFE -> NV12 slots (CameraPix.h).
  bool pix = false;
  unsigned pixWidth = 1920, pixHeight = 1080;
  unsigned pixFlip = 3;            // the rear's orientation register on this path: both flips (its 180 degree mount)
  // On the pixel path only (piano-camera-af=1): continuous contrast autofocus of the rear lens on the NV12 luma (CameraAf.h), and
  // white balance from the near-neutral samples when there are enough of them (piano-camera-awb-neutral).
  bool af = false, awbNeutral = false;
  bool frontPortrait = false;      // the front camera's exposure meters a head-and-shoulders region (pix::meter portrait)
  unsigned aeTarget = 160, aeSteps = 8, aeSettle = 2;
  // piano-camera-faststart=1 (live streams; machdep.piano_camera_faststart): the front's init and mode tables in sequential writes
  // (Stream::writeTables), verified by reading back the mode's longest run, single writes again on any doubt.
  bool faststart = false;
};

// One exposure-loop sample: rows in pairs (all four Bayer positions) spread over the frame.
struct AeStep {
  uint32_t exposure = 0, gain = 0;
  uint32_t mean[4] = {};          // per Bayer position, with the black level
  uint32_t above = 0;             // the mean of all four less the black level (0 at or below it)
  uint32_t hist[8] = {};          // all samples, 128 a bin
  uint32_t satPermille = 0;       // samples at or above kRawSaturated, per mille
  uint32_t p99 = 0;               // upper edge of the 16-code bin containing the RAW 99th percentile
  uint32_t samples = 0;
};
enum class AeVerdict : uint8_t { none, converged, dark, dim, bright, noResponse, steps, failed };
inline const char *aeVerdictName(AeVerdict v, bool aeV2 = false)
{
  switch (v) {
  case AeVerdict::none: return "not run";
  case AeVerdict::converged: return aeV2 ? "converged (AE v2 metering settled)" : "converged (the mean within a quarter of the target)";
  case AeVerdict::dark: return "DARK at the longest exposure and the highest gain (no light reaches the sensor, or its analogue path is off)";
  case AeVerdict::bright: return "saturated at the shortest exposure and the lowest gain";
  case AeVerdict::noResponse: return "the mean does NOT follow exposure x gain (the controls do not reach the pixels)";
  case AeVerdict::steps: return "not converged within its steps";
  case AeVerdict::failed: return "a control write failed";
  case AeVerdict::dim: return "below the target at the longest exposure and the highest gain (a dim scene)";
  }
  return "?";
}
inline const char *aeVerdictShort(AeVerdict v)
{
  static const char *const names[] = {"off", "converged", "DARK", "dim", "saturated", "NO RESPONSE", "not converged", "write failed"};
  return unsigned(v) < sizeof names / sizeof names[0] ? names[unsigned(v)] : "?";
}

struct AeV2State {
  static constexpr unsigned kMaxReversals = 3;
  int direction = 0;
  unsigned reversals = 0;
  bool settled = false;
};

// Moderate errors on opposite sides of the mean band can bracket a stable
// exposure. Halve the maximum EV movement on each reversal, then hold after
// three. A repeated direction releases the hold on a sustained lighting change.
inline bool aeDamp(AeV2State &state, int direction, uint64_t ev, uint64_t prevEv, uint64_t &n)
{
  if (!direction || direction != -state.direction) state.reversals = 0;
  else if (state.reversals < AeV2State::kMaxReversals) ++state.reversals;
  state.direction = direction;
  if (!state.reversals) return false;
  const uint64_t limit = (ev > prevEv ? ev - prevEv : prevEv - ev) / 2;
  if (!limit) state.reversals = AeV2State::kMaxReversals;
  if (state.reversals == AeV2State::kMaxReversals) return true;
  if (n > ev && n - ev > limit) n = ev + limit;
  if (n < ev && ev - n > limit) n = ev - limit;
  return false;
}

// The loop's rule, after a sample at exposure x gain `ev` (the sample before at `prevEv`, when there was one): a verdict that ends
// the loop, or none and the next exposure x gain in `next`. Converged within a quarter of the target with under 5 % saturated; more
// than a quarter saturated: a quarter of it; no signal (under 4 above black): 8 times it; else scaled to the target, by 8 at most
// either way; within the sensor's range. A change of 1.4 times or more that moved a mean of 8 or more by under 10 % is no response.
inline AeVerdict aeRule(const AeStep &s, const AeStep *prev, uint64_t ev, uint64_t prevEv, uint64_t evMin, uint64_t evMax,
                        unsigned target, uint64_t &next, AeV2State *v2 = nullptr)
{
  const uint32_t m = s.above, sat = s.satPermille;
  next = ev;
  // V2 enters the mean band at +/-20% and retains it to +/-25%.
  const unsigned tolerance = v2 && !v2->settled ? target / 5 : target / 4;
  if (m >= target - tolerance && m <= uint64_t(target) + tolerance && sat < 50) {
    if (v2) {
      // One phase of an ongoing oscillation can fall inside the mean band.
      const bool opposite = v2->direction > 0 ? m > target : m < target;
      if (v2->reversals == AeV2State::kMaxReversals && opposite) v2->direction = -v2->direction;
      else *v2 = {0, 0, true};
    }
    return AeVerdict::converged;
  }
  if (v2) v2->settled = false;
  const bool recoverHighlights = v2 && sat >= 50;
  if (!recoverHighlights && prev && prev->above >= 8 && m >= 8 && sat < 900 && prev->satPermille < 900) {
    const uint64_t low = ev < prevEv ? ev : prevEv, high = ev < prevEv ? prevEv : ev;
    const bool moved = high > low && (unsigned __int128)high * 5 >= (unsigned __int128)low * 7;
    const bool still = uint64_t(m) * 10 < uint64_t(prev->above) * 11 && uint64_t(prev->above) * 10 < uint64_t(m) * 11;
    if (moved && still) {
      if (v2) *v2 = {};
      return AeVerdict::noResponse;
    }
  }
  const uint64_t up = ev > UINT64_MAX / 8 ? UINT64_MAX : ev * 8;
  uint64_t n;
  if (sat > 250) {
    n = ev / 4;
  } else if (recoverHighlights) {
    // Cut EV by the clipped fraction (5..25%), rounding the reduction up.
    const uint64_t cut = ev / 1000 * sat + (ev % 1000 * sat + 999) / 1000;
    n = ev - cut;
  } else if (m < 4) {
    n = up;
  } else {
    // Split the quotient so only 64-bit division is needed in the kext.
    const uint64_t whole = ev / m, tail = ev % m * target / m;
    n = target && whole > (UINT64_MAX - tail) / target ? UINT64_MAX : whole * target + tail;
    if (n > up) n = up;
    if (n < ev / 8) n = ev / 8;
  }
  if (n < evMin) n = evMin;
  if (n > evMax) n = evMax;
  if (v2) {
    // Strong lighting changes and clipped highlights get the full correction.
    const bool moderate = !recoverHighlights && m >= target - target / 2 && m <= uint64_t(target) * 2;
    const int direction = moderate && n != ev ? (n > ev ? 1 : -1) : 0;
    if (aeDamp(*v2, direction, ev, prevEv, n)) return AeVerdict::converged;
  }
  if (n == ev) {
    if (recoverHighlights) return AeVerdict::bright;
    if (ev >= evMax) return m < 4 ? AeVerdict::dark : AeVerdict::dim;
    if (ev <= evMin) return AeVerdict::bright;
    return AeVerdict::steps;
  }
  next = n;
  return AeVerdict::none;
}
// Exposure x gain as the two controls: the exposure first (as long as the frame allows, at the lowest gain), then the gain.
inline bool aeSplit(const ExposureFacts &f, uint32_t eMax, uint64_t ev, uint32_t &e, uint32_t &g, const AeStep *current = nullptr)
{
  if (!f.gMin || f.gMax < f.gMin || !f.eMin || eMax < f.eMin) return false;
  uint64_t x = ev / f.gMin;
  if (x > eMax) x = eMax;
  if (x < f.eMin) x = f.eMin;
  uint64_t y = ev / x + (ev % x >= (x + 1) / 2);
  if (y < f.gMin) y = f.gMin;
  if (y > f.gMax) y = f.gMax;
  e = uint32_t(x);
  g = uint32_t(y);
  if (!current) return true;
  const uint64_t oldEv = uint64_t(current->exposure) * current->gain, newEv = uint64_t(e) * g;
  // A damped step can be smaller than the sensor's control granularity. If
  // rounding swallowed or reversed the step, move by one control code.
  if (ev < oldEv && newEv >= oldEv) {
    e = current->exposure;
    g = current->gain;
    if (e > f.eMin) --e;
    else if (g > f.gMin) --g;
  } else if (ev > oldEv && newEv <= oldEv) {
    e = current->exposure;
    g = current->gain;
    if (e < eMax) ++e;
    else if (g < f.gMax) ++g;
  }
  return true;
}

enum : int {
  kStepL3Sensor = 300, kStepL3Bus = 301, kStepL3Axi = 302, kStepL3Pll = 303, kStepL3Clocks = 304, kStepL3Versions = 305,
  kStepL3Smmu = 306, kStepL3Memory = 307, kStepL3CsidReset = 308, kStepL3Wm = 309, kStepL3Csid = 310, kStepL3Phy = 311,
  kStepL3Sensor2 = 312, kStepL3Stream = 320, kStepL3Stop = 330, kStepL3Stats = 331, kStepL3Down = 340,
};

enum class StreamFailure : uint8_t {
  none, sensor, refused, allowlist, votes, pll, rcg, branch, smmu, memory, csidReset, table, noFrame, frameTimeout, stopped, guard,
};
inline const char *streamFailureName(StreamFailure f)
{
  switch (f) {
  case StreamFailure::none: return "none";
  case StreamFailure::sensor: return "the sensor did not power up or answer (level 2)";
  case StreamFailure::refused: return "refused";
  case StreamFailure::allowlist: return "a store outside the allowlist";
  case StreamFailure::votes: return "MM1 was not voted";
  case StreamFailure::pll: return "CAMCC PLL0 did not lock (or runs at another rate)";
  case StreamFailure::rcg: return "a clock source did not update";
  case StreamFailure::branch: return "a clock branch did not run";
  case StreamFailure::smmu: return "the SMMU route could not be set up";
  case StreamFailure::memory: return "no frame buffer";
  case StreamFailure::csidReset: return "CSID-lite0 did not reset";
  case StreamFailure::table: return "a sensor table write failed";
  case StreamFailure::noFrame: return "no frame arrived";
  case StreamFailure::frameTimeout: return "the frames stopped (or the stream's deadline passed)";
  case StreamFailure::stopped: return "stopped (piano-camera-stop)";
  case StreamFailure::guard: return "the write master changed the DMA guard";
  }
  return "?";
}

// The owner's buffer: contiguous, 2 MiB aligned, a cacheable kernel view; with `tables`, two more 4 KiB pages (contiguous) for the
// window's level-1 and level-2 tables.
struct Dma {
  uint64_t pa = 0, bytes = 0;
  uint8_t *cpu = nullptr;
  uint64_t tablePa = 0;
  uint64_t *tables = nullptr;
  void *cookie = nullptr;
};

// Non-owning lease of an early allocation. Only the sequence's safe dmaFree()
// point may return it: a failed stop/window release must keep it pinned/busy.
// A smaller sensor maps only its requested extent, never the spare capacity.
class DmaReserve {
 public:
  void install(const Dma &d) { backing_ = d; }
  bool ready() const { return backing_.cookie != nullptr; }
  bool busy() const { return busy_; }
  bool take(uint64_t bytes, bool tables, Dma &d)
  {
    if (!ready() || busy_ || !bytes || bytes > backing_.bytes || (tables && !backing_.tables)) return false;
    d = backing_;
    d.bytes = bytes;
    busy_ = true;
    return true;
  }
  bool giveBack(Dma &d)
  {
    if (!busy_ || d.cookie != backing_.cookie || d.cpu != backing_.cpu || d.pa != backing_.pa) return false;
    busy_ = false;
    d = Dma();
    return true;
  }

 private:
  Dma backing_;
  bool busy_ = false;
};

struct ChannelStats {
  uint32_t min = 1023, max = 0;
  uint64_t sum = 0, count = 0;
  uint32_t hist[8] = {};
  uint32_t mean() const { return count ? uint32_t(sum / count) : 0; }
};
struct FrameStats {
  bool done = false;
  unsigned width = 0, height = 0;
  uint32_t bpl = 0, stride = 0;
  ChannelStats ch[4];           // Bayer positions (row 0 col 0), (0, 1), (1, 0), (1, 1)
  uint32_t band[8][4] = {};     // each position's mean in eight vertical bands
  uint64_t written = 0;         // one past the last byte that is not the fill (0x00), rounded up to 16 bytes
  bool guardIntact = false;
  uint32_t guardFirstBad = 0;   // offset into the guard of its first changed byte (when not intact)
  uint8_t head[32] = {};
  // The first rows' bytes (rows 0..3 and the last, at the stride found): each row's first 16 bytes and how many of its bytes per line
  // (bpl) are not the fill: a row the write master never reached reads 0 of bpl.
  unsigned rowIndex[5] = {};
  uint8_t rowHead[5][16] = {};
  uint32_t rowNonzero[5] = {};
};

struct StreamResult {
  bool attempted = false, streamed = false, ok = false, cleanOff = false, bufferFreed = false, wmStopped = false;
  Sensor which = Sensor::rear;
  int failedStep = 0;
  StreamFailure failure = StreamFailure::none;
  const char *why = nullptr;
  Route route = Route::refused;
  const char *routeWhy = nullptr;
  uint64_t busAddr = 0, pa = 0, bytes = 0;
  uint32_t frameBytes = 0, width = 0, height = 0;
  uint32_t csidVersion = 0, tfeVersion = 0, phyVersion = 0;
  uint8_t settle = 0;
  unsigned tableWrites = 0, controlWrites = 0, phyWritten = 0, phySkipped = 0;
  unsigned bufDone = 0, sof = 0, eof = 0, rupDone = 0, lateFrames = 0, polls = 0, staleBufDone = 0;
  uint32_t topOr = 0, bufOr = 0, rxOr = 0, rdiOr = 0;
  uint32_t preTop = 0, preBuf = 0, preRx = 0, preRdi = 0;   // the status words just before stream-on (then cleared)
  // Per frame (up to kFrameLog): the time from stream-on of its SOF, EOF and BUF_DONE (the poll that saw them; 0: not seen), the
  // RDI0 and CSI2 RX words seen since the previous frame.
  static constexpr unsigned kFrameLog = 8;
  uint64_t sofUs[kFrameLog] = {}, eofUs[kFrameLog] = {}, bufUs[kFrameLog] = {};
  uint32_t frameRdi[kFrameLog] = {}, frameRx[kFrameLog] = {};
  uint32_t rxFirst = 0, rdiErrFirst = 0;       // the first nonzero CSI2 RX word and the first RDI0 error bits
  uint64_t rxFirstUs = 0, rdiErrFirstUs = 0;
  bool phyFirstRead = false;
  uint32_t phyStatusFirst[11] = {};            // the CSIPHY's status words at the first frame (or the stream's end without one)
  uint32_t phyStatus[11] = {};
  uint64_t firstFrameUs = 0, lastIntervalUs = 0, streamUs = 0;
  unsigned writes = 0, quietWrites = 0, refusedStores = 0, offWarnings = 0;
  uint32_t lastValue = 0;
  iova::Fault fault;            // the window's bank before its release (FSR nonzero: the write master went outside the buffer)
  bool faultRead = false;
  Release release;              // what the window's release kept (CameraSmmu.h)
  FrameStats stats;
  // The exposure loop: its samples, the verdict, the controls the final frames had, and what the sensor read back after the first.
  static constexpr unsigned kAeLog = 8;
  AeStep ae[kAeLog];
  unsigned aeCount = 0, aeFrames = 0, aeWrites = 0;
  AeVerdict aeVerdict = AeVerdict::none;
  uint32_t exposure = 0, gain = 0;
  bool readBack = false;
  uint32_t readExposure = 0, readGain = 0;
  SensorResult sensor;
  // The pixel path (CameraPix.h): what it found and where its controls ended.
  bool pix = false;
  uint32_t csidFullVersion = 0, tfeFullVersion = 0, pixErrFirst = 0;
  unsigned pixSlots = 0, pixNoSlot = 0, pixUnarmed = 0, pixUpdates = 0;
  uint32_t pixRed = pix::kGainUnity, pixBlue = pix::kGainUnity, pixDigital = pix::kGainUnity;
  // Continuous autofocus (CameraAf.h): its state at the end (af::Continuous::State), searches, locks, searches from a lock, the
  // last lock's lens code and sharpness, the longest search in frames; full and short searches, short ones that went full, scene
  // changes and those judged with no search, samples held while exposure moved.
  unsigned afState = 0, afScans = 0, afLocks = 0, afRelocks = 0, afLongestFrames = 0;
  unsigned afFulls = 0, afLocals = 0, afEscalations = 0, afChanges = 0, afRecoveries = 0, afExposureHeld = 0;
  uint32_t afDac = kPianoCameraFocusUnknown, afSharp = 0;
  // The sensor's tables (start, init, mode): their time, and with faststart the sequential writes and their check.
  uint64_t tableUs = 0;
  bool burst = false, burstFallback = false;
  unsigned tableRuns = 0, burstVerified = 0;
  const char *burstWhy = nullptr;   // why the tables went out again in single writes
  uint16_t burstReg = 0;            // the register a failed run started at, or the one that read back otherwise
  uint8_t burstWrote = 0, burstRead = 0;
};

// The pixel path's branches in their enable order: the full CSID's two, the TFE's six (pix::TfeFacts), then the other two TFEs'
// CAMNOC branches (the reference enables all three; ours are not waited on).
constexpr unsigned kPixBranchCount = 10, kPixBranchOwn = 8, kPixSlotsWanted = 5;

struct StreamUndo {
  bool mm1 = false, hfAxi = false, pll = false, pllConfigured = false;
  bool pixGdsc = false, pixPll = false, pixRcg = false, pixCsidRcg = false, pixWm = false, pixCsid = false;
  uint32_t pixRcgCfg = 0, pixCsidRcgCfg = 0, pixGdscFound = 0;
  bool pixBranch[kPixBranchCount] = {};
  bool rcg[kL3RcgCount] = {};
  uint32_t rcgCfg[kL3RcgCount] = {};
  bool branch[kL3BranchCount] = {};
  bool route = false, dma = false, wm = false, csid = false, phy = false, streaming = false;
};

struct FrameLayout {
  uint32_t packed = 0, stride = 0, payload = 0, arena = 0;
};

inline bool frameLayout(uint32_t width, uint32_t height, FrameLayout &layout)
{
  layout = {};
  if (!width || (width & 3u) || !height) return false;
  constexpr uint32_t limit = iova::kWindowEnd - kIovaWindowBase, guard = 256u << 10;
  const uint64_t packed = uint64_t(width / 4) * 5, stride = (packed + 15) & ~15ull;
  if (stride > (limit - guard) / height) return false;
  const uint32_t payload = uint32_t(stride * height);
  const uint32_t arena = (payload + guard + kIovaBlockBytes - 1) & ~(kIovaBlockBytes - 1);
  layout = {uint32_t(packed), uint32_t(stride), payload, arena};
  return true;
}

// One frame's statistics: RAW10 MIPI-packed (4 pixels in 5 bytes: the 8 high bits of each, then a byte of their 2 low bits, pixel 0
// in bits 1:0); the line stride is the packed line rounded up to 16 bytes when the written extent says so (frame mode's padding is
// what the first dump settles), else the packed line.
inline void frameStats(const uint8_t *buf, uint64_t bytes, uint32_t frameBytes, unsigned width, unsigned height, FrameStats &s)
{
  renew(s);
  FrameLayout layout;
  if (!buf || !frameLayout(width, height, layout) || frameBytes < uint64_t(layout.packed) * height ||
      frameBytes > layout.payload || bytes < frameBytes || bytes > layout.arena) return;
  s.width = width;
  s.height = height;
  s.bpl = layout.packed;
  uint64_t last = 0;
  for (uint64_t i = frameBytes; i-- > 0;)
    if (buf[i]) {
      last = i + 1;
      break;
    }
  s.written = (last + 15u) & ~uint64_t(15);   // in 16-byte units (a pixel group may end in a zero byte)
  s.stride = last > uint64_t(s.bpl) * height ? layout.stride : s.bpl;
  if (uint64_t(height) * s.stride > frameBytes) return;
  s.guardIntact = true;
  for (uint64_t i = frameBytes; i < bytes; ++i)
    if (buf[i] != 0xa5) {
      s.guardIntact = false;
      s.guardFirstBad = uint32_t(i - frameBytes);
      break;
    }
  memcpy(s.head, buf, frameBytes < sizeof s.head ? frameBytes : sizeof s.head);
  for (unsigned k = 0; k < 5; ++k) {
    const unsigned y = k < 4 ? k : (height ? height - 1 : 0);
    s.rowIndex[k] = y;
    if (y >= height) continue;
    const uint64_t at = uint64_t(y) * s.stride;
    if (at + s.bpl > frameBytes) continue;
    memcpy(s.rowHead[k], buf + at, s.bpl < 16 ? s.bpl : 16);
    for (uint32_t i = 0; i < s.bpl; ++i) s.rowNonzero[k] += buf[at + i] != 0;
  }
  uint64_t bandSum[8][4] = {}, bandCount[8][4] = {};
  for (unsigned y = 0; y < height; ++y) {
    const uint8_t *line = buf + uint64_t(y) * s.stride;
    if (uint64_t(y) * s.stride + s.bpl > frameBytes) break;
    for (unsigned x = 0; x + 3 < width; x += 4) {
      const uint8_t *g = line + x / 4 * 5;
      for (unsigned k = 0; k < 4; ++k) {
        const uint32_t v = uint32_t(g[k]) << 2 | ((g[4] >> (2 * k)) & 3u);
        const unsigned px = x + k, pos = (y & 1u) * 2 + (px & 1u), band = px * 8 / width;
        ChannelStats &c = s.ch[pos];
        if (v < c.min) c.min = v;
        if (v > c.max) c.max = v;
        c.sum += v;
        ++c.count;
        ++c.hist[v >> 7];
        bandSum[band][pos] += v;
        ++bandCount[band][pos];
      }
    }
  }
  for (unsigned b = 0; b < 8; ++b)
    for (unsigned p = 0; p < 4; ++p) s.band[b][p] = bandCount[b][p] ? uint32_t(bandSum[b][p] / bandCount[b][p]) : 0;
  s.done = true;
}

// The sensor tables' sections (the generated header).
inline const CameraTableSection *tableSection(const char *sensor, const char *kind, const char *name)
{
  for (const CameraTableSection &t : kCameraTableSections)
    if (!strcmp(t.sensor, sensor) && !strcmp(t.kind, kind) && (!name || !strcmp(t.name, name))) return &t;
  return nullptr;
}
inline const CameraTableMode *tableMode(const char *sensor, unsigned width, unsigned height)
{
  for (const CameraTableMode &m : kCameraTableModes)
    if (!strcmp(m.sensor, sensor) && m.width == width && m.height == height) return &m;
  return nullptr;
}

inline uint32_t exposureMax(const CameraTableMode &mode, bool rear)
{
  const auto &f = rear ? kRearExposure : kFrontExposure;
  const uint32_t vts = rear ? mode.b : mode.c, margin = rear ? mode.d : f.eMargin;
  return vts >= margin + f.eMin ? vts - margin : f.eMin;
}

// Use the mode HTS and the pinned drivers' timing rates. OV32D40 exposes VTS
// rows, each of which spans frame_length / sensor_frame_length output rows.
// Keep this as a ratio so the rounding error never accumulates across periods.
struct ShutterGrid {
  uint32_t pixelsPerPeriod;
  uint32_t pixelsPerLine;

  uint32_t lines(unsigned periods) const
  {
    return (periods * pixelsPerPeriod + pixelsPerLine / 2) / pixelsPerLine;
  }
  uint32_t atMost(uint32_t limit) const
  {
    if (limit < lines(1)) return limit;
    const unsigned periods = ((limit + 1) * pixelsPerLine - 1 - pixelsPerLine / 2) / pixelsPerPeriod;
    return lines(periods);
  }
};
inline ShutterGrid shutter50Hz(const CameraTableMode &mode, bool rear)
{
  // 10 ms is one optical cycle of a lamp modulated at twice 50 Hz.
  return rear ? ShutterGrid{5600000, mode.a} : ShutterGrid{4000000, mode.a * (mode.b / mode.c)};
}

inline void aeLiveSplit(const ExposureFacts &f, uint32_t maxLines, const ShutterGrid *grid, uint64_t ev, uint32_t &e, uint32_t &g)
{
  // Use the longest permitted shutter for this EV, then fill the gap with
  // analogue gain. Round gain down to preserve the highlight EV ceiling.
  const uint64_t ideal = ev / f.gMin;
  e = ideal < f.eMin ? f.eMin : ideal > maxLines ? maxLines : uint32_t(ideal);
  if (grid) e = grid->atMost(e);
  const uint64_t gain = ev / e;
  g = gain < f.gMin ? f.gMin : gain > f.gMax ? f.gMax : uint32_t(gain);
}

inline uint64_t aeLiveTarget(const AeStep &s, unsigned target)
{
  const uint64_t ev = uint64_t(s.exposure) * s.gain;
  if (!s.samples) return ev;
  if (s.satPermille > 250) return ev / 4;
  if (s.satPermille >= 10) return ev * 2 / 3;

  // Reserve headroom for the brightest 1% of RAW samples. Use a dead band
  // between the increase ceiling and the point where recovery begins.
  constexpr unsigned kHighlightTarget = 896, kHighlightRecover = 928;
  uint64_t desired = ev;
  if (s.above < target - target / 5 || s.above > target + target / 5)
    desired = s.above < target / 4 ? ev * 4 : ev * target / s.above;
  if (s.p99 > kHighlightTarget && s.p99 <= kHighlightRecover && desired > ev) return ev;
  if ((desired > ev || s.p99 > kHighlightRecover) && s.p99 > kRawBlack) {
    const uint64_t ceiling = ev * (kHighlightTarget - kRawBlack) / (s.p99 - kRawBlack);
    if (ceiling < desired) desired = ceiling;
  }
  return desired;
}

struct LiveAeMeter {
  unsigned count = 0;
  uint32_t above = 0, p99 = 0, sat = 0;

  bool add(AeStep &sample, unsigned frames)
  {
    above += sample.above;
    if (sample.p99 > p99) p99 = sample.p99;
    if (sample.satPermille > sat) sat = sample.satPermille;
    if (++count < frames) return false;
    sample.above = above / count;
    sample.p99 = p99;
    sample.satPermille = sat;
    *this = {};
    return true;
  }
};

// Bytes as hex digits (no printf in the portable part: the kernel and the host tests format the rest).
inline const char *hexBytes(char *out, const uint8_t *p, unsigned n)
{
  static const char digits[] = "0123456789abcdef";
  for (unsigned i = 0; i < n; ++i) {
    out[2 * i] = digits[p[i] >> 4];
    out[2 * i + 1] = digits[p[i] & 15u];
  }
  out[2 * n] = 0;
  return out;
}

// Everything level 3 found, through ops.note: Stream::run logs it after the statistics and before its power-down, so that a fault in
// the power-down cannot lose it (c3rp/c3r, 2026-11-12, lost every line, the chip ID's too); the kernel adds the power-down's lines.
template <class O>
inline void reportStream(O &ops, const StreamResult &r, bool pattern, unsigned gain, bool aeV2)
{
  const SensorFacts &f = kSensors[r.which == Sensor::rear ? 0 : 1];
  const uint32_t bpl = raw10Bytes(r.width), padded = (bpl + 15u) & ~15u;
  if (r.failedStep)
    ops.note("level 3 (before the power-down): %s %s %ux%u RAW10: FAILED at step %d: %s%s%s", f.name, f.part, r.width, r.height,
             -r.failedStep, streamFailureName(r.failure), r.why ? ": " : "", r.why ? r.why : "");
  else
    ops.note("level 3 (before the power-down): %s %s %ux%u RAW10: %u frame(s) collected", f.name, f.part, r.width, r.height, r.bufDone);
  ops.note("route: %s (%s); bus %#llx -> pa %#llx, %llu bytes (frame %u = %u x %u + a guard)", routeName(r.route), r.routeWhy ? r.routeWhy : "-",
           (unsigned long long)r.busAddr, (unsigned long long)r.pa, (unsigned long long)r.bytes, r.frameBytes, padded, r.height);
  ops.note("versions: csid-lite0 %08x tfe-lite0 %08x csiphy%u %08x; settle %u; lane table %u written, %u skipped; sensor %u table writes, "
           "%u controls (pattern %u, gain %u)",
           r.csidVersion, r.tfeVersion, f.csiphy, r.phyVersion, r.settle, r.phyWritten, r.phySkipped, r.tableWrites, r.controlWrites,
           pattern ? 1u : 0u, gain);
  if (!r.streamed) return;
  if (r.aeVerdict != AeVerdict::none)
    ops.note("ae: %u sample(s) over %u frames, %u control writes: %s; the frames below at exposure %u gain %u", r.aeCount, r.aeFrames,
             r.aeWrites, aeVerdictName(r.aeVerdict, aeV2), r.exposure, r.gain);
  ops.note("stream: before stream-on: top %08x buf-done %08x csi2-rx %08x rdi0 %08x (cleared)", r.preTop, r.preBuf, r.preRx, r.preRdi);
  ops.note("stream: %u frame(s) (BUF_DONE) in %llu us: the first after %llu us, the last interval %llu us; SOF %u EOF %u RUP_DONE %u; "
           "stale BUF_DONE %u; late %u; %u polls",
           r.bufDone, (unsigned long long)r.streamUs, (unsigned long long)r.firstFrameUs, (unsigned long long)r.lastIntervalUs, r.sof,
           r.eof, r.rupDone, r.staleBufDone, r.lateFrames, r.polls);
  for (unsigned i = 0; i < r.bufDone && i < StreamResult::kFrameLog; ++i)
    ops.note("stream: frame %u: SOF +%llu us, EOF +%llu us, BUF_DONE +%llu us; rdi0 %08x csi2-rx %08x since the frame before", i + 1,
             (unsigned long long)r.sofUs[i], (unsigned long long)r.eofUs[i], (unsigned long long)r.bufUs[i], r.frameRdi[i], r.frameRx[i]);
  ops.note("irq seen: top %08x buf-done %08x csi2-rx %08x rdi0 %08x (error bits %08x); first csi2-rx word %08x at +%llu us, first rdi0 "
           "error %08x at +%llu us",
           r.topOr, r.bufOr, r.rxOr, r.rdiOr, r.rdiOr & kRdiErrors, r.rxFirst, (unsigned long long)r.rxFirstUs, r.rdiErrFirst,
           (unsigned long long)r.rdiErrFirstUs);
  for (unsigned k = 0; k < 2; ++k) {
    const uint32_t *w = k ? r.phyStatus : r.phyStatusFirst;
    if (!k && !r.phyFirstRead) continue;
    ops.note("csiphy%u status 0-10 %s: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x", f.csiphy,
             k ? "at the end" : "at the first frame", w[0] & 0xff, w[1] & 0xff, w[2] & 0xff, w[3] & 0xff,
             w[4] & 0xff, w[5] & 0xff, w[6] & 0xff, w[7] & 0xff, w[8] & 0xff, w[9] & 0xff, w[10] & 0xff);
  }
  if (r.faultRead)
    ops.note("smmu: the window's bank FSR %08x FAR %08x%08x FSYNR0 %08x GFSR %08x (%s)", r.fault.fsr, r.fault.farHi, r.fault.farLo,
             r.fault.fsynr0, r.fault.gfsr, (r.fault.fsr & iova::kFsrFaults) ? "a fault: the write master left the buffer" : "no fault");
  const FrameStats &s = r.stats;
  if (!s.done) return;
  ops.note("frame: written %llu bytes (%u unpadded, %u padded lines), stride %u; guard %s", (unsigned long long)s.written, bpl * r.height,
           padded * r.height, s.stride, s.guardIntact ? "intact" : "DAMAGED");
  if (!s.guardIntact) ops.note("frame: the guard's first changed byte at +%u: the write master wrote past the frame", s.guardFirstBad);
  static const char *const pos[4] = {"r0c0", "r0c1", "r1c0", "r1c1"};
  for (unsigned p = 0; p < 4; ++p)
    ops.note("frame: %s min %u mean %u max %u; histogram (128 a bin) %u %u %u %u %u %u %u %u", pos[p], s.ch[p].min, s.ch[p].mean(), s.ch[p].max,
             s.ch[p].hist[0], s.ch[p].hist[1], s.ch[p].hist[2], s.ch[p].hist[3], s.ch[p].hist[4], s.ch[p].hist[5], s.ch[p].hist[6],
             s.ch[p].hist[7]);
  // (each line under 240 characters: the console cuts a line at 255 with its prefix, and loses its newline: c3r's camcc lines)
  ops.note("frame: bands r0c0/r0c1/r1c0/r1c1: b0 %u/%u/%u/%u b1 %u/%u/%u/%u b2 %u/%u/%u/%u b3 %u/%u/%u/%u "
           "b4 %u/%u/%u/%u b5 %u/%u/%u/%u b6 %u/%u/%u/%u b7 %u/%u/%u/%u",
           s.band[0][0], s.band[0][1], s.band[0][2], s.band[0][3], s.band[1][0], s.band[1][1], s.band[1][2], s.band[1][3], s.band[2][0],
           s.band[2][1], s.band[2][2], s.band[2][3], s.band[3][0], s.band[3][1], s.band[3][2], s.band[3][3], s.band[4][0], s.band[4][1],
           s.band[4][2], s.band[4][3], s.band[5][0], s.band[5][1], s.band[5][2], s.band[5][3], s.band[6][0], s.band[6][1], s.band[6][2],
           s.band[6][3], s.band[7][0], s.band[7][1], s.band[7][2], s.band[7][3]);
  char hex[2 * 32 + 1];
  ops.note("frame: first %u bytes %s", unsigned(sizeof s.head), hexBytes(hex, s.head, sizeof s.head));
  for (unsigned k = 0; k < 5; ++k)
    ops.note("frame: row %u: %u of %u bytes not the fill; first 16 %s", s.rowIndex[k], s.rowNonzero[k], s.bpl, hexBytes(hex, s.rowHead[k], 16));
}

template <class O>
class Stream {
 public:
  Stream(O &ops, Session<O> &session, const StreamOptions &opt) : ops(ops), s(session), opt(opt) {}
  O &ops;
  Session<O> &s;
  StreamOptions opt;

  // The result is the stream's own (valid while it lives; a StreamResult is 1.5 KiB, never copied onto the camera thread's stack).
  const StreamResult &run(Sensor which, const Loader &loader, const Pmic &pmic, const SurveyOptions &so, Survey &survey)
  {
    if (u_.dma || quarantined_) return r_;   // an unsafe previous stop still owns this DMA
    renew(r_);
    renew(u_);
    renew(d_);
    renew(plan_);
    rup_ = 0;
    wmEver_ = false;
    mode_ = nullptr;
    aeStride_ = 0;
    aeRetryReg_ = 0;
    sofTicks_ = sequence_ = completedSequence_ = 0;
    liveGuardIntact_ = true;
    targetPending_ = quarantined_ = false;
    guardBadValue_ = 0xa5;
    r_.attempted = true;
    r_.which = which;
    if (which != Sensor::rear && which != Sensor::front) {
      fail(kStepL3Sensor, StreamFailure::refused, "unknown sensor");
      r_.cleanOff = true;
      return r_;
    }
    rear_ = which == Sensor::rear;
    t_ = &pix::kTfe[rear_ ? 0 : 1];
    r_.pix = pixOn();
    ctl_ = pix::Controls{};
    slots_.reset(0);
    focus_ = Gt9764{};
    // The actuator: on the RAW path the administrator's manual control (rearFocus), on the pixel path continuous autofocus (af).
    s.opt.rearFocus = opt.live && rear_ && !opt.pattern && (pixOn() ? opt.af : opt.rearFocus);
    af_ = af::Continuous{};
    afOn_ = aeSettled_ = false;
    aeMovedFrame_ = afNotes_ = 0;
    f_ = &kSensors[rear_ ? 0 : 1];
    r_.width = rear_ ? kRearL3Width : kFrontL3Width;
    r_.height = rear_ ? kRearL3Height : kFrontL3Height;
    mode_ = tableMode(rear_ ? "s5kjn1" : "ov32d40", r_.width, r_.height);
    if (!mode_) {
      fail(kStepL3Sensor2, StreamFailure::table, "the mode's parameters are missing");
      r_.cleanOff = true;
      return r_;
    }
    if (up(which, loader, pmic, so, survey)) {
      stream();
      if (!quarantined_) stop();
      if (opt.live) {
        if (!quarantined_ && r_.wmStopped) checkLiveDma(kStepL3Stats);
      } else if (!quarantined_) {
        statistics();
      }
    } else if (u_.streaming || u_.wm || u_.pixWm || u_.pixCsid) {
      stop();
    }
    if (u_.route && !quarantined_) {   // preserve the first fault across quarantine
      readDmaFault();
      if (opt.live && (r_.fault.fsr & iova::kFsrFaults)) {
        quarantineDma();
        fail(kStepL3Stats, StreamFailure::smmu, "live DMA translation fault; resources quarantined");
      } else if (opt.liveDiagnostics && r_.streamed && r_.wmStopped) {
        ops.note("dma final sensor=%u phase=%s frames=%u guard=intact fsr=%08x", rear_ ? 1 : 2,
                 livePhase(), r_.bufDone, r_.fault.fsr);
      }
    }
    if (!quarantined_) {
      if (r_.stats.done && r_.stats.guardIntact && !r_.failedStep && !(r_.fault.fsr & iova::kFsrFaults))
        ops.frameReady(d_.cpu, r_);
      reportStream(ops, r_, opt.pattern, opt.gain, opt.aeV2);
      down();
    } else {
      // Keep the translating bank, tables, DMA lease, clocks and rails pinned.
      // No speculative clock/power teardown with unconfirmed bus ownership.
      stopFocus(false);
      ops.note("dma quarantine sensor=%u pending=%u wm-stopped=%u bytes=%llu policy=live-dma-fence-v1", rear_ ? 1 : 2,
               targetPending_, r_.wmStopped, (unsigned long long)r_.bytes);
    }
    r_.sensor = s.result();
    r_.ok = !r_.failedStep && !(r_.fault.fsr & iova::kFsrFaults) && r_.cleanOff &&
            (opt.live ? liveGuardIntact_ : r_.bufDone >= opt.frames && r_.stats.done && r_.stats.guardIntact);
    return r_;
  }

  // ------------------------------------------------------------------------------------------------------ the allowlist
  bool writable(uint64_t pa) const
  {
    if (pa == kGcc + kGccCameraHfAxi) return true;
    if (pa >= kCamCc + kCcPll0 && pa <= kCamCc + kCcPll0 + 0x30 && !(pa & 3)) return true;
    for (unsigned i = 0; i < kL3RcgCount; ++i) {
      const uint64_t base = kCamCc + rcgOf(i);
      if (pa == base || pa == base + kRcgCfg) return true;
    }
    for (unsigned i = 0; i < kL3BranchCount; ++i)
      if (pa == kCamCc + branchOf(i)) return true;
    const uint64_t phy = csiphyBase(f_->csiphy);
    if (pa >= phy && pa < phy + kCsiphyBytes && !(pa & 3)) return true;
    if (pa >= kCsidLite0 && pa < kCsidLite0 + kCsidLiteBytes && !(pa & 3)) return true;
    if (pa == kTfeLite0 + kTfeCgcOverride || pa == kTfeLite0 + kTfeTestBus) return true;
    if (pa >= kTfeLite0 + kWm0 && pa < kTfeLite0 + kWm0 + 0x100 && !(pa & 3)) return true;
    if (pa >= kSmmu && pa < kSmmu + kSmmuBytes) return smmuWritable(plan_, uint32_t(pa - kSmmu));
    return pixOn() && pixWritable(pa);
  }
  // The pixel path's additions: its TFE's GDSC, PLL, clock source and branches, the full CSID's source, the sensor's full CSID,
  // and of its TFE the bus words, write masters 7/8 and the image modules CameraPix.h programs.
  bool pixOn() const { return opt.pix && opt.live && !opt.liveProbeFrames && !opt.pattern; }
  bool pixWritable(uint64_t pa) const
  {
    if (pa & 3) return false;
    if (pa == kCamCc + t_->gdsc) return true;
    if (pa >= kCamCc + t_->pll && pa <= kCamCc + t_->pll + 0x30) return true;
    if (pa == kCamCc + t_->rcg || pa == kCamCc + t_->rcg + kRcgCfg) return true;
    if (pa == kCamCc + pix::kCsidRcg || pa == kCamCc + pix::kCsidRcg + kRcgCfg) return true;
    for (unsigned i = 0; i < kPixBranchCount; ++i)
      if (pa == kCamCc + pixBranchOff(i)) return true;
    if (pa >= t_->csid && pa < t_->csid + pix::kCsidFullBytes) return true;
    if (pa < t_->tfe || pa >= t_->tfe + pix::kTfeFullBytes) return false;
    const uint32_t off = uint32_t(pa - t_->tfe);
    return (off >= pix::kBus && off < pix::kBus + 0x130) || (off >= pix::wm(pix::kWmFdY) && off < pix::wm(pix::kWmFdC + 1)) ||
           (off >= 0x6b00 && off < 0x7900) || (off >= 0xd000 && off < 0xd100) || (off >= 0xe000 && off < 0xe200);
  }
  uint32_t pixBranchOff(unsigned i) const
  {
    if (i == 0) return pix::kCsidBranch;
    if (i == 1) return pix::kCsidRxBranch;
    if (i < kPixBranchOwn) return t_->branch[i - 2];
    // the other two TFEs' CAMNOC main branches
    const unsigned own = rear_ ? 0 : 1, other = i - kPixBranchOwn;
    return pix::kCamnocRtTfeMain[other < own ? other : other + 1];
  }
  const RoutePlan &routePlan() const { return plan_; }

 private:
  // --------------------------------------------------------------------------------------------------------- stores
  bool put(uint64_t pa, uint32_t v, const char *what)
  {
    if (!writable(pa)) {
      ++r_.refusedStores;
      ops.note("REFUSED store %08x to %#llx (%s): not on level 3's allowlist", v, (unsigned long long)pa, what);
      return false;
    }
    ++r_.writes;
    ops.wr(pa, v, what);
    return true;
  }
  bool putQuiet(uint64_t pa, uint32_t v)
  {
    if (!writable(pa)) {
      ++r_.refusedStores;
      return false;
    }
    ++r_.quietWrites;
    ops.wrQuiet(pa, v);
    return true;
  }
  bool poll(uint64_t pa, uint32_t mask, uint32_t want, unsigned us)
  {
    for (unsigned waited = 0;; ++waited) {
      r_.lastValue = ops.rd(pa);
      if ((r_.lastValue & mask) == want) return true;
      if (waited >= us) return false;
      ops.udelay(1);
    }
  }
  bool fail(int step, StreamFailure f, const char *why = nullptr)
  {
    if (!r_.failedStep) {
      r_.failedStep = -step;
      r_.failure = f;
      r_.why = why;
      ops.note("stream failed step=%d reason=%s detail=%s last=%08x", step, streamFailureName(f), why ? why : "-", r_.lastValue);
    }
    return false;
  }
  bool stopHere(int step)
  {
    checkpoint(step);
    if (opt.live && ops.liveCancelled()) return true;
    return opt.stopAt && step >= opt.stopAt ? !fail(step, StreamFailure::stopped) : false;
  }

  void checkpoint(int step)
  {
    const unsigned sensor = rear_ ? 1 : 2;
    switch (step) {
    case kStepL3Sensor:
      ops.note("checkpoint step=%d sensor=%u id=%04x mclk-hz=%u", step, sensor, s.result().id, s.result().mclkHz);
      break;
    case kStepL3Bus:
    case kStepL3Axi:
      ops.note("checkpoint step=%d sensor=%u mm1=%u hf-axi=%08x", step, sensor, u_.mm1, ops.rd(kGcc + kGccCameraHfAxi));
      break;
    case kStepL3Pll:
      ops.note("checkpoint step=%d sensor=%u pll-mode=%08x opmode=%08x l=%08x", step, sensor,
               ops.rd(kCamCc + kCcPll0), ops.rd(kCamCc + kCcPll0 + kPllOpmode), ops.rd(kCamCc + kCcPll0 + kTaycanL));
      break;
    case kStepL3Clocks:
      ops.note("checkpoint step=%d sensor=%u ife-lite=%08x csid=%08x phy=%08x timer-cfg=%08x", step, sensor,
               ops.rd(kCamCc + kCcIfeLite), ops.rd(kCamCc + kCcIfeLiteCsid),
               ops.rd(kCamCc + csiphyBranch(f_->csiphy)), ops.rd(kCamCc + csiTimerRcg(f_->csiphy) + kRcgCfg));
      break;
    case kStepL3Versions:
      ops.note("checkpoint step=%d sensor=%u csid-version=%08x tfe-version=%08x", step, sensor, r_.csidVersion, r_.tfeVersion);
      break;
    case kStepL3Smmu:
    case kStepL3Memory:
      ops.note("checkpoint step=%d sensor=%u group=%u smr=%08x s2cr=%08x bus=%#llx pa=%#llx bytes=%llu", step, sensor, plan_.slot,
               ops.rd(kSmmu + iova::smrOffset(plan_.slot)), ops.rd(kSmmu + iova::s2crOffset(plan_.slot)),
               (unsigned long long)r_.busAddr, (unsigned long long)d_.pa, (unsigned long long)d_.bytes);
      break;
    case kStepL3CsidReset:
      ops.note("checkpoint step=%d sensor=%u csid-top=%08x", step, sensor, ops.rd(kCsidLite0 + kCsidTopStatus));
      break;
    case kStepL3Wm:
      ops.note("checkpoint step=%d sensor=%u wm-cfg=%08x addr=%08x incr=%08x", step, sensor,
               ops.rd(kTfeLite0 + kWm0 + kWmCfg), ops.rd(kTfeLite0 + kWm0 + kWmImageAddr), ops.rd(kTfeLite0 + kWm0 + kWmFrameIncr));
      break;
    case kStepL3Csid:
      ops.note("checkpoint step=%d sensor=%u rx-cfg0=%08x rdi-cfg0=%08x cfg1=%08x ctrl=%08x", step, sensor,
               ops.rd(kCsidLite0 + kCsidRxCfg0), ops.rd(kCsidLite0 + kCsidRdiCfg0),
               ops.rd(kCsidLite0 + kCsidRdiCfg1), ops.rd(kCsidLite0 + kCsidRdiCtrl));
      break;
    case kStepL3Phy:
      ops.note("checkpoint step=%d sensor=%u phy=%u version=%08x ctrl5=%08x ctrl6=%08x settle=%u writes=%u", step, sensor,
               f_->csiphy, r_.phyVersion, ops.rd(ctrl(5)), ops.rd(ctrl(6)), r_.settle, r_.phyWritten);
      break;
    case kStepL3Sensor2:
      ops.note("checkpoint step=%d sensor=%u table-writes=%u controls=%u readback=%u exposure=%u gain=%u", step, sensor,
               r_.tableWrites, r_.controlWrites, r_.readBack, r_.readExposure, r_.readGain);
      break;
    }
  }

  uint32_t rcgOf(unsigned i) const { return i == kL3RcgTimer ? csiTimerRcg(f_->csiphy) : kL3Rcgs[i].off; }
  uint32_t branchOf(unsigned i) const
  {
    return i == kL3BranchPhy ? csiphyBranch(f_->csiphy) : i == kL3BranchTimer ? csiTimerBranch(f_->csiphy) : kL3Branches[i].off;
  }
  uint64_t common() const { return csiphyBase(f_->csiphy) + kCsiphyTableCommon; }
  uint64_t ctrl(unsigned n) const { return common() + 4u * n; }
  uint64_t status(unsigned n) const { return common() + kCsiphyTableStatus + 4u * n; }

  // The shared-RCG switch (level 2's rcgSet): the root forced on, CFG, UPDATE, the root released.
  bool rcgSet(uint64_t base, uint32_t cfg, const char *what)
  {
    if (!put(base, ops.rd(base) | kRcgRootEn, "RCG CMD: ROOT_EN (forced on for the switch)")) return false;
    bool ok = poll(base, kRcgRootOff, 0, kRcgUpdatePolls);
    if (ok) {
      ok = put(base + kRcgCfg, (ops.rd(base + kRcgCfg) & ~kRcgCfgMask) | cfg, what);
      ok = ok && put(base, ops.rd(base) | kRcgUpdate, "RCG CMD: UPDATE");
      ok = ok && poll(base, kRcgUpdate, 0, kRcgUpdatePolls);
    }
    put(base, ops.rd(base) & ~kRcgRootEn, "RCG CMD: ROOT_EN released");
    return ok;
  }

  // --------------------------------------------------------------------------------------------------------------- up
  bool up(Sensor which, const Loader &loader, const Pmic &pmic, const SurveyOptions &so, Survey &survey)
  {
    ops.step(kStepL3Sensor, "the sensor: level 2's power-up and chip ID (TITAN_TOP, CAMCC's domains, the rear's MCLK at 24 MHz)");
    if (!s.begin(which, loader, pmic, so, survey)) return fail(kStepL3Sensor, StreamFailure::sensor, failureName(s.result().failure));
    {   // the chip ID now (level 2's line comes after the power-down: c3rp/c3r never printed it)
      const SensorResult &id = s.result();
      ops.note("%s %s: chip ID %#06x (expected %#06x): OK over %s after %u tr%s; MCLK %u Hz", f_->name, f_->part, id.id, f_->idValue, id.bus,
               id.tries, id.tries == 1 ? "y" : "ies", id.mclkHz);
    }
    if (!s.ownsTitan()) return fail(kStepL3Sensor, StreamFailure::refused, "TITAN_TOP was already on (someone else's CAMSS)");
    if (stopHere(kStepL3Sensor)) return false;

    ops.step(kStepL3Bus, "MM1 on (the camera NoC; the shared multimedia votes)");
    if (ops.mmBus(true)) return fail(kStepL3Bus, StreamFailure::votes);
    u_.mm1 = true;
    checkpoint(kStepL3Bus);
    ops.step(kStepL3Axi, "GCC camera HF AXI on (where off; halt check skipped, as Linux)");
    const uint32_t axi = ops.rd(kGcc + kGccCameraHfAxi);
    if (!branchEnabled(axi)) {
      ops.gccLock(true);
      const bool ok = put(kGcc + kGccCameraHfAxi, axi | kCbcrEnable, "GCC camera HF AXI: CLK_ENABLE");
      ops.gccLock(false);
      if (!ok) return fail(kStepL3Axi, StreamFailure::allowlist);
      u_.hfAxi = true;
    }
    if (stopHere(kStepL3Axi)) return false;

    ops.step(kStepL3Pll, "CAMCC PLL0 1200 MHz (Linux's configuration when not running), RUN, LOCK_DET, outputs, OUTCTRL");
    if (!pll0On()) return false;
    if (stopHere(kStepL3Pll)) return false;

    ops.step(kStepL3Clocks, "the clock sources (cphy_rx, the PHY timer, ife_lite, ife_lite_csid 400 MHz; camnoc_rt_axi 200 MHz), the branches");
    for (unsigned i = 0; i < kL3RcgCount; ++i) {
      const uint64_t base = kCamCc + rcgOf(i);
      const uint32_t cfg = ops.rd(base + kRcgCfg);
      if ((cfg & kRcgCfgMask) == kL3Rcgs[i].cfg) continue;
      u_.rcg[i] = true;
      u_.rcgCfg[i] = cfg;
      if (!rcgSet(base, kL3Rcgs[i].cfg, kL3Rcgs[i].name)) return fail(kStepL3Clocks, StreamFailure::rcg, kL3Rcgs[i].name);
    }
    for (unsigned i = 0; i < kL3BranchCount; ++i) {
      const uint64_t cbcr = kCamCc + branchOf(i);
      const uint32_t v = ops.rd(cbcr);
      if (branchEnabled(v) && (branchRunning(v) || !kL3Branches[i].halt)) continue;
      u_.branch[i] = true;
      if (!put(cbcr, v | kCbcrEnable, kL3Branches[i].name)) return fail(kStepL3Clocks, StreamFailure::allowlist);
      if (kL3Branches[i].halt && !poll(cbcr, kCbcrClkOff, 0, kBranchPollUs))
        return fail(kStepL3Clocks, StreamFailure::branch, kL3Branches[i].name);
    }
    if (stopHere(kStepL3Clocks)) return false;
    if (pixOn() && !pixClocksOn()) return false;

    ops.step(kStepL3Versions, "CSID-lite0 and TFE-lite0 HW_VERSION");
    r_.csidVersion = ops.rd(kCsidLite0);
    r_.tfeVersion = ops.rd(kTfeLite0);
    ops.note("csid-lite0 HW_VERSION %08x, tfe-lite0 HW_VERSION %08x", r_.csidVersion, r_.tfeVersion);
    if (pixOn()) {
      r_.csidFullVersion = ops.rd(t_->csid);
      r_.tfeFullVersion = ops.rd(t_->tfe);
      ops.note("pix: csid%u HW_VERSION %08x, tfe%u HW_VERSION %08x", rear_ ? 0 : 1, r_.csidFullVersion, rear_ ? 0 : 1, r_.tfeFullVersion);
      if (!r_.csidFullVersion || !r_.tfeFullVersion) return fail(kStepL3Versions, StreamFailure::refused, "pix: a full block reads no version");
    }
    if (stopHere(kStepL3Versions)) return false;

    ops.step(kStepL3Smmu, "the SMMU route of stream 0x1c00 on apps_smmu 0x15000000 (as the boot chain left it, else our window)");
    plan_ = planRoute(kSmmuBytes, [this](uint32_t off) { return ops.rd(kSmmu + off); });
    r_.route = plan_.route;
    r_.routeWhy = plan_.why;
    if (plan_.route == Route::window) {   // what the release puts back (CameraSmmu.h: only what this SMMU accepts)
      ops.note("smmu: window: group %u (found smr %08x s2cr %08x%s), bank %u of %u (found sctlr %08x cbar %08x%s cba2r %08x; tcr %08x "
               "ttbr0 %08x%08x mair0 %08x)",
               plan_.slot, plan_.foundSmr, plan_.foundS2cr, s2crRestorable(plan_.foundS2cr, plan_.window.banks) ? "" : ": not restorable",
               plan_.bank, plan_.window.banks, plan_.foundSctlr, plan_.foundCbar, cbarRestorable(plan_.foundCbar, plan_.window.idr0) ? "" : ": not restorable",
               plan_.foundCba2r, plan_.foundBank[1], plan_.foundBank[3], plan_.foundBank[2], plan_.foundBank[7]);
    } else {
      ops.note("smmu: route %s (%s): group %u smr %08x s2cr %08x", routeName(plan_.route), plan_.why ? plan_.why : "-", plan_.slot,
               plan_.smr, plan_.s2cr);
    }
    if (plan_.route != Route::window)
      return fail(kStepL3Smmu, StreamFailure::refused,
                  plan_.route == Route::bypass ? "RAW DMA requires a bounded translating window" : plan_.why);
    if (stopHere(kStepL3Smmu)) return false;

    ops.step(kStepL3Memory, "the frame buffer (stride x height + a guard, 2 MiB aligned), filled, cleaned to the PoC; the window applied");
    FrameLayout layout;
    if (pixOn() ? !pixLayout(layout) : !frameLayout(r_.width, r_.height, layout))
      return fail(kStepL3Memory, StreamFailure::memory, pixOn() ? "the NV12 slots do not fit the guarded window"
                                                                : "the mode does not fit the guarded RAW10 window");
    r_.frameBytes = layout.payload;
    r_.bytes = layout.arena;
    if (!ops.dmaAlloc(r_.bytes, true, d_)) return fail(kStepL3Memory, StreamFailure::memory);
    u_.dma = true;
    if (!d_.cpu || !d_.pa || (d_.pa & (kIovaBlockBytes - 1)) || d_.bytes < r_.bytes ||
        !iova::fitsPhysical(d_.pa, d_.bytes, kWmAddressLimit) ||
        !d_.tables || !d_.tablePa || (d_.tablePa & 0xfffu))
      return fail(kStepL3Memory, StreamFailure::memory, "invalid DMA allocation");
    const uint64_t paLimit = 1ull << iova::kPaBits[plan_.window.pasize];
    if (!iova::fitsPhysical(d_.pa, r_.bytes, paLimit) || !iova::fitsPhysical(d_.tablePa, iova::kTableBytes, paLimit))
      return fail(kStepL3Memory, StreamFailure::memory, "DMA allocation outside the SMMU output size");
    r_.pa = d_.pa;
    memset(d_.cpu, 0, r_.frameBytes);
    memset(d_.cpu + r_.frameBytes, 0xa5, size_t(r_.bytes - r_.frameBytes));
    ops.cacheClean(d_.cpu, r_.bytes);
    {
      iova::Window w;
      if (!iova::buildWindow(w, d_.tables, d_.tables + 512, d_.tablePa, d_.pa, uint32_t(r_.bytes), kIovaWindowBase) ||
          iova::translate(w, kIovaWindowBase) != d_.pa || iova::translate(w, kIovaWindowBase + r_.bytes - 1) != d_.pa + r_.bytes - 1 ||
          iova::translate(w, kIovaWindowBase + r_.bytes) != 0)
        return fail(kStepL3Memory, StreamFailure::smmu, "the window's table does not translate the buffer");
      ops.cacheClean(d_.tables, iova::kTableBytes);
      u_.route = true;
      unsigned spins = 0;
      const char *e = iova::apply(plan_.window, kCamStream, d_.tablePa, [this](uint32_t off) { return ops.rd(kSmmu + off); },
                                  [this](uint32_t off, uint32_t v) { put(kSmmu + off, v, "SMMU: the window"); },
                                  [this, &spins]() {
                                    ops.udelay(1);
                                    return ++spins > 10000;
                                  });
      if (opt.liveDiagnostics)
        ops.note("dma context sensor=%u phase=%s bank=%u sctlr=%08x policy=terminate-poll applied=%u", rear_ ? 1 : 2,
                 livePhase(), plan_.bank, ops.rd(kSmmu + plan_.window.cb + iova::kCbSctlr), !e);
      if (e) return fail(kStepL3Memory, StreamFailure::smmu, e);
      r_.busAddr = kIovaWindowBase;
    }
    if (stopHere(kStepL3Memory)) return false;
    if (pixOn()) return pixReceiver() && phyAndSensor();

    ops.step(kStepL3CsidReset, "CSID-lite0 reset (RST_DONE within 500 ms)");
    const uint64_t c = kCsidLite0;
    if (!resetCsid()) return fail(kStepL3CsidReset, StreamFailure::csidReset);
    if (stopHere(kStepL3CsidReset)) return false;

    ops.step(kStepL3Wm, "TFE-lite0 write master 0: frame mode, the frame increment, the buffer's address");
    const uint64_t t = kTfeLite0, wm = kTfeLite0 + kWm0;
    u_.wm = true;
    wmEver_ = true;
    put(t + kTfeCgcOverride, kWmCgcAll, "TFE bus CGC override: all");
    put(t + kTfeTestBus, 0, "TFE bus test bus: off");
    put(wm + kWmFrameIncr, r_.frameBytes >> 8, "WM0 FRAME_INCR: stride x height >> 8");
    put(wm + kWmImageCfg0, 0xffff, "WM0 IMAGE_CFG_0: the default width");
    put(wm + kWmImageCfg2, 0xffff, "WM0 IMAGE_CFG_2: the default stride");
    put(wm + kWmPacker, 0, "WM0 PACKER_CFG: 0");
    put(wm + kWmSubPeriod, 0, "WM0 IRQ subsample period 0");
    put(wm + kWmSubPattern, 1, "WM0 IRQ subsample pattern 1");
    put(wm + kWmPrefetch, 1, "WM0 MMU prefetch on");
    put(wm + kWmPrefetchMax, 0xffffffffu, "WM0 MMU prefetch max offset");
    put(wm + kWmCfg, kWmEnable | kWmFrameMode, "WM0 CFG: enable, frame mode");
    put(wm + kWmImageAddr, uint32_t(r_.busAddr >> 8), "WM0 IMAGE_ADDR: the buffer >> 8");
    if (stopHere(kStepL3Wm)) return false;

    u_.csid = true;
    ops.step(kStepL3Csid, "CSID-lite0: RX (4 lanes, the PHY, lane map 3210), RDI0 RAW10 payload-only MIPI-packed, masks, AUP/RUP x2, start");
    put(c + kCsidRxCfg0, csidRxCfg0(f_->lanes, f_->csiphy), "CSID RX_CFG0: lanes - 1, lane map, PHY + 1");
    put(c + kCsidRxCfg1, 1, "CSID RX_CFG1: ECC correction");
    put(c + kCsidRdiCfg0, kRdiCfg0Base, "CSID RDI0 CFG0: RAW10 (0x2b), payload only, VC 0, timestamps");
    if (opt.liveDiagnostics)
      put(c + kCsidRdiMeasureCtrl, ops.rd(c + kCsidRdiMeasureCtrl) & ~kRdiMeasureCompare, "CSID RDI0: disable dimension comparisons");
    put(c + kCsidRdiCfg1, kRdiCfg1Mipi | (opt.liveDiagnostics ? kRdiMeasureEnable : 0), "CSID RDI0 CFG1: MIPI packing");
    put(c + kCsidRdiCtrl, 0, "CSID RDI0 CTRL: 0");
    put(c + kCsidRdiCfg0, ops.rd(c + kCsidRdiCfg0) | kRdiCfg0Enable, "CSID RDI0 CFG0: enable");
    put(c + kCsidRxMask, 0xffffffffu, "CSID CSI2 RX IRQ mask: all (polled; no interrupt is attached)");
    put(c + kCsidRdiMask, kRdiMaskL3, "CSID RDI0 IRQ mask: SOF/EOF/RUP_DONE/errors (polled)");
    if (opt.live) {
      // Queue exactly one target. Repeating the AUP would permit hardware to
      // write the same address again while CPU consumption is in progress.
      put(c + kCsidRupAup, kCsidAupRdi0, "CSID RUP_AUP: single private DMA target");
      targetPending_ = true;
      put(c + kCsidRupAup, kCsidRupRdi0, "CSID RUP_AUP: RUP RDI0");
      put(c + kCsidRupAup, kCsidRupRdi0, "CSID RUP_AUP: RUP RDI0");
    } else for (unsigned k = 0; k < 2; ++k) {
      rup_ |= kCsidAupRdi0;
      put(c + kCsidRupAup, rup_, "CSID RUP_AUP: AUP RDI0");
      rup_ |= kCsidRupRdi0;
      put(c + kCsidRupAup, rup_, "CSID RUP_AUP: RUP RDI0");
    }
    put(c + kCsidRdiCtrl, 1, "CSID RDI0 CTRL: start");
    if (stopHere(kStepL3Csid)) return false;
    return phyAndSensor();
  }

  bool phyAndSensor()
  {
    ops.step(kStepL3Phy, "the CSIPHY: reset, version, lanes, the lane table with the settle count, interrupts masked");
    u_.phy = true;
    put(ctrl(0), 1, "CSIPHY CTRL0: reset");
    ops.udelay(kCsiphyResetUs);
    put(ctrl(0), 0, "CSIPHY CTRL0: out of reset");
    put(ctrl(6), kCsiphyShowRevId, "CSIPHY CTRL6: SHOW_REV_ID");
    r_.phyVersion = (ops.rd(status(12)) & 0xffu) | (ops.rd(status(13)) & 0xffu) << 8 | (ops.rd(status(14)) & 0xffu) << 16 |
                    (ops.rd(status(15)) & 0xffu) << 24;
    r_.settle = csiphySettle(f_->linkHz, kL3Rcgs[kL3RcgTimer].hz);
    put(ctrl(5), csiphyLaneMask(f_->lanes), "CSIPHY CTRL5: clock enable, data lanes 0-3");
    put(ctrl(6), kCsiphyPwrdnB, "CSIPHY CTRL6: COMMON_PWRDN_B");
    put(ctrl(7), kCsiphyCtrl7, "CSIPHY CTRL7: 2");
    put(ctrl(0), 0, "CSIPHY CTRL0: 0");
    const uint64_t phy = csiphyBase(f_->csiphy);
    for (const CsiphyLaneReg &e : kCsiphyLaneRegs) {
      if (e.kind == 4 || e.kind == 7) {   // dnp, skew calibration: not written (as the driver)
        ++r_.phySkipped;
        continue;
      }
      if (!putQuiet(phy + e.offset, e.kind == 2 ? r_.settle : e.value)) return fail(kStepL3Phy, StreamFailure::allowlist);
      ++r_.phyWritten;
      if (e.delayUs) ops.udelay(e.delayUs);
    }
    for (unsigned n = 11; n <= 21; ++n) putQuiet(ctrl(n), 0);
    ops.note("csiphy%u: version %08x; the lane table: %u entries written (settle %u for %u Hz), %u skipped (skew calibration); "
             "interrupts masked",
             f_->csiphy, r_.phyVersion, r_.phyWritten, r_.settle, f_->linkHz, r_.phySkipped);
    if (stopHere(kStepL3Phy)) return false;

    ops.step(kStepL3Sensor2, rear_ ? "the S5KJN1's tables (start, init, mode 4080x3072), its controls, stream on"
                                   : "the OV32D40's tables (start, init, mode 3264x1836), stream on");
    if (!sensorTables()) return false;
    return true;
  }

  bool pll0On()
  {
    const uint64_t p = kCamCc + kCcPll0;
    const uint32_t mode = ops.rd(p), opmode = ops.rd(p + kPllOpmode);
    if (pllRunning(mode, opmode)) {
      if ((ops.rd(p + kTaycanL) & 0xffffu) != (kPll0LVal & 0xffffu))
        return fail(kStepL3Pll, StreamFailure::pll, "PLL0 runs at another rate (someone else's)");
      ops.note("pll0: found running at Linux's rate: used as it is");
      return true;
    }
    if (ops.rd(p + kTaycanUserCtl) & (1u << 25)) return fail(kStepL3Pll, StreamFailure::pll, "PLL0 in FSM vote mode");
    put(p + kTaycanL, kPll0LVal, "PLL0 L_VAL: 0x3e, CAL_L 0x44");
    put(p + kTaycanAlpha, kPll0Alpha, "PLL0 ALPHA: 0x8000 (1200 MHz)");
    put(p + kTaycanConfigCtl, kPll0ConfigCtl, "PLL0 CONFIG_CTL");
    put(p + kTaycanConfigCtlU, kPll0ConfigCtlU, "PLL0 CONFIG_CTL_U");
    put(p + kTaycanConfigCtlU1, kPll0ConfigCtlU1, "PLL0 CONFIG_CTL_U1");
    put(p + kTaycanUserCtl, kPll0UserCtl, "PLL0 USER_CTL: even /2, odd /3");
    put(p + kTaycanUserCtlU, kPll0UserCtlU, "PLL0 USER_CTL_U");
    put(p, ops.rd(p) & ~kPllOutctrl, "PLL0 MODE: OUTCTRL off");
    put(p + kPllOpmode, 0, "PLL0 OPMODE: standby");
    put(p, ops.rd(p) | kPllResetN, "PLL0 MODE: RESET_N");
    u_.pllConfigured = true;
    u_.pll = true;
    put(p, ops.rd(p) | kPllResetN, "PLL0 MODE: RESET_N");
    put(p + kPllOpmode, 1, "PLL0 OPMODE: run");
    if (!poll(p, kPllLockDet, kPllLockDet, kPllLockUs)) return fail(kStepL3Pll, StreamFailure::pll, "no LOCK_DET within 1.5 ms");
    put(p + kTaycanUserCtl, ops.rd(p + kTaycanUserCtl) | kPllOutputs, "PLL0 USER_CTL: outputs on");
    put(p, ops.rd(p) | kPllOutctrl, "PLL0 MODE: OUTCTRL");
    return true;
  }
  void pll0Off()
  {
    if (!u_.pll) return;
    const uint64_t p = kCamCc + kCcPll0;
    put(p, ops.rd(p) & ~kPllOutctrl, "PLL0 MODE: OUTCTRL off");
    put(p + kTaycanUserCtl, ops.rd(p + kTaycanUserCtl) & ~kPllOutputs, "PLL0 USER_CTL: outputs off");
    put(p + kPllOpmode, 0, "PLL0 OPMODE: standby");
    u_.pll = false;
  }

  // The off table attempts every write, including stream-off itself, after a bus error. `burst` (faststart, the front's init and
  // mode): runs go out as sequential writes (burstRun), and the first failed one ends the section without failing the stream (the
  // caller sends the tables again in single writes).
  bool section(const char *kind, const char *name, bool soft = false, bool burst = false)
  {
    const CameraTableSection *t = tableSection(rear_ ? "s5kjn1" : "ov32d40", kind, name);
    if (!t) return soft || burst ? false : fail(kStepL3Sensor2, StreamFailure::table, "a table section is missing");
    bool ok = true;
    const uint32_t end = t->first + t->words;
    for (uint32_t k = t->first; k < end;) {
      const uint32_t a = kCameraTableWords[k], v = kCameraTableWords[k + 1];
      if ((a >> 16) == 0xffffu) {
        ops.udelay(v);
        k += 2;
        continue;
      }
      if (burst && burstable(a)) {
        const unsigned n = burstRun(k, end);
        uint8_t values[Session<O>::kSensorRunMax];
        for (unsigned i = 0; i < n; ++i) values[i] = uint8_t(kCameraTableWords[k + 2 * i + 1]);
        if (!s.sensorWriteRun(uint16_t(a & 0xffffu), values, n)) {
          r_.burstWhy = "a sequential write failed";
          r_.burstReg = uint16_t(a & 0xffffu);
          return false;
        }
        r_.tableWrites += n;
        ++r_.tableRuns;
        if (!strcmp(kind, "mode") && n > verifyRun_) {   // the mode's longest run: the one read back (verifyBursts)
          verifyRun_ = n;
          verifyAt_ = k;
        }
        k += 2 * n;
        continue;
      }
      k += 2;
      if (s.sensorWrite(uint16_t(a & 0xffffu), a >> 30, v)) ++r_.tableWrites;
      else if (burst) {
        r_.burstWhy = "a single write failed";
        r_.burstReg = uint16_t(a & 0xffffu);
        return false;
      } else if (!soft) return fail(kStepL3Sensor2, StreamFailure::table, kind);
      else ok = false;
    }
    return ok;
  }

  // faststart: which table entries may share a sequential write: 8-bit registers, never a command register (stream 0x0100, the
  // software reset 0x0103, group hold 0x3208, the start word 0x1001: each alone, as the driver writes it).
  static bool burstable(uint32_t a)
  {
    const uint16_t reg = uint16_t(a & 0xffffu);
    return (a >> 30) == 1 && (a >> 16) != 0xffffu && reg != 0x0100 && reg != 0x0103 && reg != 0x3208 && reg != 0x1001;
  }
  // The run that starts at table word k: the following entries at the next register addresses, up to kSensorRunMax, never past a
  // delay or a command register, never across a 256-register page (a conservative bound: each run stays inside one block of the
  // register map). At least 1.
  unsigned burstRun(uint32_t k, uint32_t end) const
  {
    const uint16_t first = uint16_t(kCameraTableWords[k] & 0xffffu);
    unsigned n = 1;
    for (uint32_t j = k + 2; j < end && n < Session<O>::kSensorRunMax; j += 2, ++n) {
      const uint32_t a = kCameraTableWords[j];
      const uint16_t reg = uint16_t(a & 0xffffu);
      if (!burstable(a) || reg != uint16_t(first + n) || (reg >> 8) != (first >> 8)) break;
    }
    return n;
  }
  // faststart: the sensor kept the sequential writes as written: each value after the first of the mode's longest run (up to
  // eight, from its end: on this mode the output size, line and frame length, 0x3808-0x380f) read back in single reads. A sensor
  // without the auto-increment would have put them all into the run's first register.
  bool verifyBursts()
  {
    if (verifyRun_ < 2) {
      r_.burstWhy = "the mode has no run to read back";
      return false;
    }
    const unsigned from = verifyRun_ > 8 ? verifyRun_ - 8 : 1;
    const uint16_t first = uint16_t(kCameraTableWords[verifyAt_] & 0xffffu);
    for (unsigned i = from; i < verifyRun_; ++i) {
      const uint8_t want = uint8_t(kCameraTableWords[verifyAt_ + 2 * i + 1]);
      uint8_t got = 0;
      const uint16_t reg = uint16_t(first + i);
      if (!s.sensorRead(reg, &got, 1) || got != want) {
        r_.burstWhy = got != want ? "a value did not read back" : "a read-back failed";
        r_.burstReg = reg;
        r_.burstWrote = want;
        r_.burstRead = got;
        return false;
      }
      ++r_.burstVerified;
    }
    return true;
  }
  // The start, init and mode tables. faststart (the front): init and mode in sequential writes, then verifyBursts; a failed run or a
  // value that does not read back sends the three tables again in single writes, exactly as without the option (init begins with
  // the software reset, so nothing of the first attempt survives it).
  bool writeTables(const CameraTableMode *m)
  {
    const uint64_t t0 = ops.nowUs();
    bool done = false;
    if (opt.faststart && !rear_) {
      r_.burst = true;
      verifyRun_ = 0;
      if (!section("start", nullptr)) return false;
      done = section("init", nullptr, false, true) && section("mode", m->name, false, true) && verifyBursts();
      if (!done) {
        r_.burstFallback = true;
        ops.note("faststart sensor=2 FALLBACK %s at %#06x (wrote %#04x read %#04x) after %u runs: the tables again in single writes",
                 r_.burstWhy ? r_.burstWhy : "?", r_.burstReg, r_.burstWrote, r_.burstRead, r_.tableRuns);
      }
    }
    if (!done && (!section("start", nullptr) || !section("init", nullptr) || !section("mode", m->name))) return false;
    r_.tableUs = ops.nowUs() - t0;
    if (r_.burst)
      ops.note("faststart sensor=2 tables writes=%u runs=%u verified=%u fallback=%u table-us=%llu", r_.tableWrites, r_.tableRuns,
               r_.burstVerified, r_.burstFallback, (unsigned long long)r_.tableUs);
    return true;
  }
  bool control(uint16_t reg, unsigned bytes, uint32_t value)
  {
    if (!s.sensorWrite(reg, bytes, value)) return fail(kStepL3Sensor2, StreamFailure::table, "a control");
    ++r_.controlWrites;
    return true;
  }
  bool sensorTables()
  {
    const CameraTableMode *m = mode_;
    if (!writeTables(m)) return false;
    // The controls (CameraHw.h ExposureFacts): the rear's exposure (the mode's default lines), analogue gain (its colour bars: the
    // option's; the scene: the driver's default, where the exposure loop starts), frame length, native orientation, the test pattern;
    // the front's exposure and gain at its driver's defaults and its test pattern off, as its driver's control setup writes them.
    const ExposureFacts &f = xf();
    r_.exposure = rear_ ? m->c : f.eDefault;
    r_.gain = rear_ && !aeOn() ? opt.gain : f.gDefault;
    if (opt.live && opt.ae50Hz && aeOn()) {
      const auto grid = shutter50Hz(*m, rear_);
      const uint64_t ev = uint64_t(r_.exposure) * r_.gain;
      r_.exposure = grid.atMost(r_.exposure);
      const uint64_t gain = ev / r_.exposure;
      r_.gain = gain > f.gMax ? f.gMax : uint32_t(gain);
    }
    if (rear_) {
      if (!control(kS5kOrientation, 1, pixOn() ? opt.pixFlip & 3u : 0) || !control(f.eReg, f.eBytes, r_.exposure) || !control(f.gReg, f.gBytes, r_.gain) ||
          !control(0x0340, 2, m->b) || !control(kS5kTestPattern, 2, opt.pattern ? 2u : 0u))
        return false;
    } else {
      if (!control(f.eReg, f.eBytes, r_.exposure) || !control(f.gReg, f.gBytes, r_.gain) || !control(kOvPatternCtl, 1, kOvPatternCtlOff) ||
          !control(kOvTestPattern, 1, 0))
        return false;
    }
    {   // what the sensor holds now (a register the sensor does not keep reads back otherwise)
      uint8_t e[3] = {}, g[2] = {};
      r_.readBack = s.sensorRead(f.eReg, e, f.eBytes) && s.sensorRead(f.gReg, g, f.gBytes);
      for (unsigned i = 0; i < f.eBytes; ++i) r_.readExposure = r_.readExposure << 8 | e[i];
      for (unsigned i = 0; i < f.gBytes; ++i) r_.readGain = r_.readGain << 8 | g[i];
      ops.note("controls: exposure %u (%#x) gain %u (%#x) written; read back %s: exposure %u gain %u", r_.exposure, f.eReg, r_.gain, f.gReg,
               r_.readBack ? "ok" : "FAILED", r_.readExposure, r_.readGain);
    }
    if (stopHere(kStepL3Sensor2)) {
      ops.note("stopped before stream-on (piano-camera-stop=%d): the tables and controls written, the stream-on table not", opt.stopAt);
      return false;
    }
    // What CSID-lite0 holds before any frame (a BUF_DONE or error set now is not the sensor's), logged and cleared, so the stream
    // counts only what comes after stream-on.
    if (pixOn()) {
      const uint64_t c = t_->csid;
      r_.preTop = ops.rd(c + pix::kCsidTopStatus);
      r_.preBuf = ops.rd(c + pix::kCsidBufStatus);
      r_.preRx = ops.rd(c + pix::kCsidRxStatus);
      r_.preRdi = ops.rd(c + pix::kCsidIppStatus);
      if (r_.preTop | r_.preBuf | r_.preRx | r_.preRdi) pixClear(r_.preTop, r_.preBuf, r_.preRx, r_.preRdi);
    } else {
      const uint64_t c = kCsidLite0;
      r_.preTop = ops.rd(c + kCsidTopStatus);
      r_.preBuf = ops.rd(c + kCsidBufStatus);
      r_.preRx = ops.rd(c + kCsidRxStatus);
      r_.preRdi = ops.rd(c + kCsidRdiStatus);
      if (r_.preTop | r_.preBuf | r_.preRx | r_.preRdi) {
        putQuiet(c + kCsidTopClear, r_.preTop);
        putQuiet(c + kCsidBufClear, r_.preBuf);
        putQuiet(c + kCsidRxClear, r_.preRx);
        putQuiet(c + kCsidRdiClear, r_.preRdi);
        putQuiet(c + kCsidIrqCmd, 1);
      }
    }
    u_.streaming = true;
    if (!section("on", nullptr)) return false;
    r_.streamed = true;
    uint8_t on = 0;
    const bool readOn = s.sensorRead(0x0100, &on, 1);
    ops.note("checkpoint step=312 sensor=%u event=stream-on reg0100=%02x readback=%u", rear_ ? 1 : 2, on, readOn);
    return true;
  }

  // ------------------------------------------------------------------------------------------------------------- stream
  // The exposure loop first when it runs (the scene: exposureLoop), then opt.frames frames (waitFrame).
  void stream()
  {
    ops.step(kStepL3Stream, "the stream: SOF/EOF/BUF_DONE polled, the write master re-armed after each frame");
    if (pixOn())
      ops.note("checkpoint step=320 sensor=%u event=pix-poll-start top=%08x buf=%08x rx=%08x ipp=%08x wm7=%08x wm8=%08x", rear_ ? 1 : 2,
               ops.rd(t_->csid + pix::kCsidTopStatus), ops.rd(t_->csid + pix::kCsidBufStatus), ops.rd(t_->csid + pix::kCsidRxStatus),
               ops.rd(t_->csid + pix::kCsidIppStatus), ops.rd(t_->tfe + pix::wm(pix::kWmFdY)), ops.rd(t_->tfe + pix::wm(pix::kWmFdC)));
    else
      ops.note("checkpoint step=320 sensor=%u event=poll-start top=%08x buf=%08x rx=%08x rdi=%08x wm=%08x", rear_ ? 1 : 2,
               ops.rd(kCsidLite0 + kCsidTopStatus), ops.rd(kCsidLite0 + kCsidBufStatus),
               ops.rd(kCsidLite0 + kCsidRxStatus), ops.rd(kCsidLite0 + kCsidRdiStatus), ops.rd(kTfeLite0 + kWm0 + kWmCfg));
    t0_ = ops.nowUs();
    // the exposure loop's frames on top of the stream's own bound
    const uint64_t loopUs = !opt.live && aeOn() ? uint64_t(opt.aeSteps) * (opt.aeSettle + 1) * opt.frameMs * 1000 : 0;
    deadline_ = t0_ + uint64_t(opt.timeoutMs) * 1000 + loopUs;
    frameDeadline_ = t0_ + uint64_t(opt.firstFrameMs) * 1000;
    last_ = t0_;
    rdiSince_ = rxSince_ = 0;
    sofLogged_ = eofLogged_ = 0;
    if (pixOn())
      streamPix();
    else if (opt.live)
      streamLive();
    else if (!aeOn() || exposureLoop())
      while (r_.bufDone < opt.frames && waitFrame(true)) {
      }
    r_.streamUs = ops.nowUs() - t0_;
    if (!quarantined_) readPhyStatus(r_.phyStatus);
  }

  bool guardIntact()
  {
    ops.cacheInvalidate(d_.cpu + r_.frameBytes, r_.bytes - r_.frameBytes);
    for (uint64_t i = r_.frameBytes; i < r_.bytes; ++i)
      if (d_.cpu[i] != 0xa5) {
        r_.stats.guardFirstBad = uint32_t(i - r_.frameBytes);
        guardBadValue_ = d_.cpu[i];
        return false;
      }
    return true;
  }

  const char *livePhase() const { return opt.liveProbeFrames ? "bounded" : "app"; }

  void readDmaFault()
  {
    r_.fault = iova::fault(plan_.window, [this](uint32_t off) { return ops.rd(kSmmu + off); });
    r_.faultRead = true;
  }

  void traceLiveFrame()
  {
    const uint64_t c = kCsidLite0, wm = kTfeLite0 + kWm0;
    const uint32_t measure = ops.rd(c + kCsidRdiMeasure0);
    const uint32_t ping = ops.rd(c + kCsidRdiBytesPing), pong = ops.rd(c + kCsidRdiBytesPong);
    ops.note("dma frame sensor=%u phase=%s n=%u bus=%#llx payload=%u window=%llu wm=%08x addr=%08x incr=%08x size0=%08x size2=%08x "
             "consumed=%08x last=%08x fifo=%08x current=%08x",
             rear_ ? 1 : 2, livePhase(), r_.bufDone, (unsigned long long)r_.busAddr, r_.frameBytes, (unsigned long long)r_.bytes,
             ops.rd(wm + kWmCfg), ops.rd(wm + kWmImageAddr), ops.rd(wm + kWmFrameIncr), ops.rd(wm + kWmImageCfg0),
             ops.rd(wm + kWmImageCfg2), ops.rd(wm + kWmLastConsumed), ops.rd(wm + kWmLastFrame), ops.rd(wm + kWmFifoCount),
             ops.rd(wm + kWmCurrentAddr));
    ops.note("dma rdi sensor=%u phase=%s n=%u lines=%u measure=%08x bytes-ping=%08x bytes-pong=%08x", rear_ ? 1 : 2,
             livePhase(), r_.bufDone, measure >> 16, measure, ping, pong);
  }

  // Called on the detecting thread before any error log, sensor transaction or
  // power teardown. A CFG readback alone is not a posted-write drain. Fault the
  // owned stream as well, and retain its mapping and backing memory until reboot.
  void quarantineDma()
  {
    if (pixOn()) {
      if (u_.pixWm) r_.wmStopped = pixWmOff(true);
      u_.pixWm = u_.pixWm && !r_.wmStopped;
    } else {
      putQuiet(kTfeLite0 + kWm0 + kWmCfg, 0);
      r_.wmStopped = !(ops.rd(kTfeLite0 + kWm0 + kWmCfg) & kWmEnable);
      u_.wm = !r_.wmStopped;
    }
    quarantined_ = true;
    if (!u_.route) return;
    putQuiet(kSmmu + iova::s2crOffset(plan_.slot), kS2crFault);
    if (!(r_.fault.fsr & iova::kFsrFaults)) readDmaFault();
    ops.note("dma fault sensor=%u fsr=%08x far=%08x%08x fsynr=%08x gfsr=%08x phase=%s frame=%u", rear_ ? 1 : 2,
             r_.fault.fsr, r_.fault.farHi, r_.fault.farLo, r_.fault.fsynr0, r_.fault.gfsr, livePhase(), r_.bufDone);
    const uint32_t blocked = ops.rd(kSmmu + iova::s2crOffset(plan_.slot));
    ops.note("dma fence sensor=%u wm-stopped=%u s2cr=%08x pending=%u guard-offset=%u value=%02x", rear_ ? 1 : 2,
             r_.wmStopped, blocked, targetPending_, r_.stats.guardFirstBad, guardBadValue_);
  }

  bool checkLiveDma(int step)
  {
    if (!opt.live || !u_.route || !u_.dma) return true;
    if (ops.rd(kSmmu + plan_.window.cb + iova::kCbFsr) & iova::kFsrFaults) {
      readDmaFault();
      quarantineDma();
      return fail(step, StreamFailure::smmu, "live DMA translation fault; resources quarantined");
    }
    if (!guardIntact()) {
      liveGuardIntact_ = false;
      quarantineDma();
      return fail(step, StreamFailure::guard, "live DMA guard changed; resources quarantined");
    }
    return true;
  }

  void streamLive()
  {
    uint64_t nextPublish = 0;
    const auto grid = shutter50Hz(*mode_, rear_);
    const ShutterGrid *shutter = opt.ae50Hz ? &grid : nullptr;
    LiveAeMeter meter;
    unsigned nextAe = 1;
    ops.note("abi2 live %s mode %ux%u RAW10 stride %u", f_->name, r_.width, r_.height, r_.frameBytes / r_.height);
    if (s.opt.rearFocus) {
      focus_.begin(s.focusPowered());
      ops.focusStatus(focus_.state, focus_.position);
      if (!s.focusPowered()) ops.note("gt9764: focus unavailable, requires CCI0 M1 and verified VAF-before-VIO rails");
    }
    while (waitFrame(true)) {
      // BUF_DONE consumed the single queued address. The private DMA target
      // stays unarmed during cache synchronization, copy and AE sampling.
      if (!checkLiveDma(kStepL3Stream) || ops.liveCancelled()) break;
      if (opt.liveDiagnostics && r_.bufDone <= 20) traceLiveFrame();
      if (opt.liveProbeFrames) {
        if (r_.bufDone >= opt.liveProbeFrames) break;
      } else if (sofTicks_ && sequence_ > completedSequence_) {
        const uint64_t missing = sequence_ - completedSequence_ - 1;
        const uint64_t at = captureUs_;
        const bool publish = !nextPublish || at + 2000 >= nextPublish;
        if (publish) {
          if (!nextPublish || at > nextPublish + 66667) nextPublish = at;
          nextPublish += 66667;
          ops.cacheInvalidate(d_.cpu, r_.frameBytes);
          ops.liveFrame(d_.cpu, r_, sequence_, sofTicks_, missing);
        } else {
          ops.livePaced(missing);
        }
        completedSequence_ = sequence_;
      } else {
        ops.livePaced(1);
      }
      sofTicks_ = 0;
      if (s.opt.rearFocus) focusFrame();
      if (!s.sensorBusReady() || focus_.scanning()) {
        meter = {};
      } else if (aeOn() && r_.bufDone >= nextAe && liveExposure(shutter, meter)) {
        nextAe = r_.bufDone + (r_.aeVerdict == AeVerdict::failed ? 30 : 6);
      }
      if (ops.liveCancelled()) break;
      if (opt.liveProbeFrames && ops.nowUs() >= deadline_) {
        fail(kStepL3Stream, StreamFailure::frameTimeout, "bounded live stream deadline");
        break;
      }
      putQuiet(kTfeLite0 + kWm0 + kWmImageAddr, uint32_t(r_.busAddr >> 8));
      putQuiet(kCsidLite0 + kCsidRupAup, kCsidAupRdi0);
      targetPending_ = true;
    }
  }

  // One frame (a BUF_DONE of RDI0 at least opt.staleUs after stream-on and after the previous frame), re-arming the write master
  // with the same buffer after it: `final` frames are the stream's (counted, timed, the last one not re-armed: only it is
  // analysed); the exposure loop's are counted apart and always re-armed. Every poll reads the four status words (each cleared once
  // seen), so nothing set between polls is lost. False (and the stream failed) when no frame came in time: the first within
  // firstFrameMs, each next within frameMs, all within the stream's bound.
  bool waitFrame(bool final)
  {
    const uint64_t c = kCsidLite0, wm = kTfeLite0 + kWm0;
    for (;;) {
      // Cancellation revokes future submissions, not the in-flight target.
      // Drain that target to BUF_DONE under the same bounded deadline first.
      const bool cancelled = opt.live && ops.liveCancelled();
      if (cancelled && !targetPending_) return false;
      if (!checkLiveDma(kStepL3Stream)) return false;
      ++r_.polls;
      const uint32_t top = ops.rd(c + kCsidTopStatus), buf = ops.rd(c + kCsidBufStatus), rx = ops.rd(c + kCsidRxStatus),
                     rdi = ops.rd(c + kCsidRdiStatus);
      const uint64_t now = ops.nowUs(), at = now - t0_;
      if (!cancelled && s.opt.rearFocus && r_.bufDone && !focus_.failed() && focus_.state != kPianoCameraFocusUnavailable)
        pumpFocus(now);
      r_.topOr |= top;
      r_.bufOr |= buf;
      r_.rxOr |= rx;
      r_.rdiOr |= rdi;
      rdiSince_ |= rdi;
      rxSince_ |= rx;
      if (rx && !r_.rxFirst) {
        r_.rxFirst = rx;
        r_.rxFirstUs = at;
      }
      if ((rdi & kRdiErrors) && !r_.rdiErrFirst) {
        r_.rdiErrFirst = rdi & kRdiErrors;
        r_.rdiErrFirstUs = at;
      }
      if (final && (rdi & kRdiInputSof)) {
        if (opt.live) {
          ++sequence_;
          sofTicks_ = ops.hostTicks();
          captureUs_ = now;
        }
        ++r_.sof;
        if (sofLogged_ < StreamResult::kFrameLog && sofLogged_ <= r_.bufDone) r_.sofUs[sofLogged_++] = at;
      }
      if (final && (rdi & kRdiInputEof)) {
        ++r_.eof;
        if (eofLogged_ < StreamResult::kFrameLog && eofLogged_ <= r_.bufDone) r_.eofUs[eofLogged_++] = at;
      }
      if (rdi & kRdiRupDone) {
        ++r_.rupDone;
        rup_ &= ~(kCsidRupRdi0 | kCsidAupRdi0);   // the hardware consumed them (the driver clears its copy here)
      }
      if (top | buf | rx | rdi) {
        putQuiet(c + kCsidTopClear, top);
        putQuiet(c + kCsidBufClear, buf);
        putQuiet(c + kCsidRxClear, rx);
        putQuiet(c + kCsidRdiClear, rdi);
        putQuiet(c + kCsidIrqCmd, 1);
      }
      if (buf & kCsidBufRdi0) {
        if (now - last_ < opt.staleUs) {   // too soon after stream-on or the last frame: not a frame of the sensor's
          ++r_.staleBufDone;
        } else {
          if (!r_.firstFrameUs) {
            ops.note("checkpoint step=320 sensor=%u event=first-done top=%08x buf=%08x rx=%08x rdi=%08x after-us=%llu", rear_ ? 1 : 2,
                     top, buf, rx, rdi, (unsigned long long)at);
            r_.firstFrameUs = at;
            readPhyStatus(r_.phyStatusFirst);
            r_.phyFirstRead = true;
          } else {
            r_.lastIntervalUs = now - last_;
          }
          bool rearm = true;
          if (opt.live) targetPending_ = false;
          if (final) {
            const unsigned i = r_.bufDone++;
            if (i < StreamResult::kFrameLog) {
              r_.bufUs[i] = at;
              r_.frameRdi[i] = rdiSince_;
              r_.frameRx[i] = rxSince_;
            }
            if (sofLogged_ < r_.bufDone) sofLogged_ = r_.bufDone;   // keep the per-frame columns aligned when an SOF was not seen
            if (eofLogged_ < r_.bufDone) eofLogged_ = r_.bufDone;
            rearm = !opt.live && r_.bufDone < opt.frames;   // the same buffer again (only the last frame is analysed)
          } else {
            ++r_.aeFrames;
          }
          rdiSince_ = rxSince_ = 0;
          last_ = now;
          frameDeadline_ = now + uint64_t(opt.frameMs) * 1000;
          if (rearm) {
            putQuiet(wm + kWmImageAddr, uint32_t(r_.busAddr >> 8));
            rup_ |= kCsidAupRdi0;
            putQuiet(c + kCsidRupAup, rup_);
          }
          return true;
        }
      }
      if (now >= frameDeadline_ || ((!opt.live || opt.liveProbeFrames) && now >= deadline_)) {
        if (opt.live && targetPending_) quarantineDma();
        ops.note("checkpoint step=320 sensor=%u event=timeout top=%08x buf=%08x rx=%08x rdi=%08x wm=%08x polls=%u", rear_ ? 1 : 2,
                 top, buf, rx, rdi, ops.rd(wm + kWmCfg), r_.polls);
        fail(kStepL3Stream, r_.bufDone || r_.aeFrames ? StreamFailure::frameTimeout : StreamFailure::noFrame);
        return false;
      }
      ops.udelay(opt.pollUs);
    }
  }

  // The same worker owns the image sensor and actuator. Pump the CCI queue
  // during normal frame polling, then sample only a completed RAW frame.
  void pumpFocus(uint64_t now)
  {
    const uint32_t state = focus_.state, position = focus_.position;
    focus_.service(s, now, r_.bufDone);
    if (focus_.state != state || focus_.position != position) ops.focusStatus(focus_.state, focus_.position);
  }

  void focusFrame()
  {
    if (focus_.canRequest() && (!aeOn() || r_.bufDone >= 12)) {
      const unsigned command = ops.takeFocusRequest();
      if (command <= kPianoCameraFocusScan) {
        focus_.request(command);
        ops.focusStatus(focus_.state, focus_.position);
      }
    }
    if (focus_.needsScore(ops.nowUs(), r_.bufDone)) focus_.score(focusContrast());
  }

  uint32_t focusContrast()
  {
    const uint32_t stride = aeStride(), bpl = raw10Bytes(r_.width);
    // Middle half in each dimension. GRBG, green on even x of even y.
    const unsigned left = (r_.width / 4 + 3) & ~3u, right = r_.width * 3 / 4;
    const unsigned top = (r_.height / 4 + 1) & ~1u, bottom = r_.height * 3 / 4;
    uint64_t sum = 0;
    unsigned pairs = 0;
    for (unsigned y = top; y + 2 < bottom; y += 8) {
      const uint8_t *row = d_.cpu + uint64_t(y) * stride, *below = row + 2 * stride;
      ops.cacheInvalidate(row, bpl);
      ops.cacheInvalidate(below, bpl);
      for (unsigned x = left; x + 3 < right; x += 8) {
        const uint8_t *a = row + x / 4 * 5, *b = below + x / 4 * 5;
        const uint32_t green = uint32_t(a[0]) << 2 | (a[4] & 3u);
        sum += focusGradient(green, uint32_t(a[2]) << 2 | ((a[4] >> 4) & 3u));
        sum += focusGradient(green, uint32_t(b[0]) << 2 | (b[4] & 3u));
        pairs += 2;
      }
    }
    return pairs ? uint32_t(sum / pairs) : 0;
  }

  void stopFocus(bool park)
  {
    if (!s.opt.rearFocus || focus_.state == kPianoCameraFocusOff || focus_.state == kPianoCameraFocusUnavailable) return;
    focus_.stop(park);
    const uint64_t start = ops.nowUs();
    while (!focus_.stopped()) {
      const uint64_t now = ops.nowUs();
      // End the ramp at the deadline, then drain the already-issued write or
      // its bounded recovery before touching the shared bus again.
      if (now - start >= Gt9764::kParkLimitUs) focus_.stop(false);
      pumpFocus(now);
      if (!focus_.stopped()) ops.msleep(1);
    }
    if (park && !focus_.failed() && focus_.position <= kPianoCameraFocusMax)
      ops.note("gt9764: stop dac=%u elapsed-us=%llu", focus_.position, (unsigned long long)(ops.nowUs() - start));
  }

  // ------------------------------------------------------------------------------------------------------- exposure loop
  bool aeOn() const { return opt.ae && (!rear_ || !opt.pattern); }
  const ExposureFacts &xf() const { return rear_ ? kRearExposure : kFrontExposure; }
  uint32_t eMax() const { return mode_ ? exposureMax(*mode_, rear_) : xf().eDefault; }
  bool aeApply(uint32_t e, uint32_t g)
  {
    const ExposureFacts &f = xf();
    if (!s.sensorWrite(f.eReg, f.eBytes, e) || !s.sensorWrite(f.gReg, f.gBytes, g)) return false;
    r_.aeWrites += 2;
    r_.exposure = e;
    r_.gain = g;
    return true;
  }
  // The line stride the write master uses, from where the first frame ends (the buffer was zeroed; the statistics' rule): the
  // packed line, or rounded up to 16 bytes when the frame runs past packed lines (the tablet's rear: 5104).
  uint32_t aeStride()
  {
    const uint32_t bpl = raw10Bytes(r_.width), padded = (bpl + 15u) & ~15u;
    if (padded == bpl || !aeStride_) {
      if (padded == bpl) return aeStride_ = bpl;
      const uint64_t from = r_.frameBytes > 65536 ? r_.frameBytes - 65536 : 0;
      ops.cacheInvalidate(d_.cpu + from, r_.frameBytes - from);
      uint64_t last = 0;
      for (uint64_t i = r_.frameBytes; i-- > from;)
        if (d_.cpu[i]) {
          last = i + 1;
          break;
        }
      aeStride_ = last > uint64_t(bpl) * r_.height ? padded : bpl;
    }
    return aeStride_;
  }
  // Rows in pairs at 64 places down the frame (all four Bayer positions), every pixel of them, from the buffer the last frame was
  // written to (invalidated from the caches first).
  void aeSample(AeStep &st)
  {
    const uint32_t bpl = raw10Bytes(r_.width), stride = aeStride();
    uint64_t sum[4] = {}, count[4] = {};
    uint32_t sat = 0, hist[64] = {};
    for (unsigned k = 0; k < 64; ++k) {
      const unsigned y0 = (k * (r_.height / 2) / 64) * 2;
      for (unsigned dy = 0; dy < 2; ++dy) {
        const unsigned y = y0 + dy;
        if (uint64_t(y) * stride + bpl > r_.frameBytes) break;
        const uint8_t *line = d_.cpu + uint64_t(y) * stride;
        ops.cacheInvalidate(line, bpl);
        for (unsigned x = 0; x + 3 < r_.width; x += 4) {
          const uint8_t *g = line + x / 4 * 5;
          for (unsigned j = 0; j < 4; ++j) {
            const uint32_t v = uint32_t(g[j]) << 2 | ((g[4] >> (2 * j)) & 3u);
            const unsigned pos = (y & 1u) * 2 + ((x + j) & 1u);
            sum[pos] += v;
            ++count[pos];
            ++hist[v >> 4];
            sat += v >= kRawSaturated;
          }
        }
      }
    }
    uint64_t all = 0, n = 0;
    for (unsigned p = 0; p < 4; ++p) {
      st.mean[p] = count[p] ? uint32_t(sum[p] / count[p]) : 0;
      all += sum[p];
      n += count[p];
    }
    st.samples = uint32_t(n);
    const uint32_t mean = n ? uint32_t(all / n) : 0;
    st.above = mean > kRawBlack ? mean - kRawBlack : 0;
    st.satPermille = n ? uint32_t(uint64_t(sat) * 1000 / n) : 0;
    const uint32_t rank = st.samples - st.samples / 100;
    uint32_t cumulative = 0;
    for (unsigned i = 0; i < 64; ++i) {
      st.hist[i / 8] += hist[i];
      if (cumulative < rank && cumulative + hist[i] >= rank) st.p99 = i * 16 + 15;
      cumulative += hist[i];
    }
  }

  bool liveWrite(uint16_t reg, unsigned bytes, uint32_t next, uint32_t &applied)
  {
    if (next == applied) return true;
    if (!s.sensorWrite(reg, bytes, next)) {
      aeRetryReg_ = reg;
      return false;
    }
    ++r_.aeWrites;
    applied = next;
    return true;
  }

  bool liveExposure(const ShutterGrid *grid, LiveAeMeter &meter)
  {
    const auto &f = xf();
    if (aeRetryReg_) {
      // A missing acknowledgement leaves the hardware setting uncertain.
      // Restore the last known setting and let it reach the pixels before metering.
      const bool exposure = aeRetryReg_ == f.eReg;
      if (s.sensorWrite(aeRetryReg_, exposure ? f.eBytes : f.gBytes, exposure ? r_.exposure : r_.gain)) {
        ++r_.aeWrites;
        aeRetryReg_ = 0;
        r_.aeVerdict = AeVerdict::none;
      }
      return true;
    }
    AeStep sample;
    sample.exposure = r_.exposure;
    sample.gain = r_.gain;
    aeSample(sample);
    // At 30 fps, consecutive frames cover the three phases of 100 Hz light
    // that a shutter shorter than one full period can still see.
    if (!meter.add(sample, grid && sample.exposure < grid->lines(1) ? 3 : 1)) return false;
    ++r_.aeCount;
    const uint64_t ev = uint64_t(r_.exposure) * r_.gain, next = aeLiveTarget(sample, opt.aeTarget);
    uint32_t e = r_.exposure, g = r_.gain;
    if (next != ev) aeLiveSplit(f, eMax(), grid, next, e, g);
    r_.aeVerdict = AeVerdict::converged;
    // A sub-code error can quantize back to the same EV. Keep integrating at
    // the existing settings until the meter asks for a representable change.
    const uint64_t applied = uint64_t(e) * g;
    if ((next > ev && applied <= ev) || (next < ev && applied >= ev) || next == ev) {
      if (next > ev && r_.gain == f.gMax) r_.aeVerdict = sample.above < 4 ? AeVerdict::dark : AeVerdict::dim;
      if (next < ev && ev == uint64_t(f.eMin) * f.gMin) r_.aeVerdict = AeVerdict::bright;
      return true;
    }
    // When one control rises and the other falls, apply the decrease first.
    // Track each successful write so metadata agrees with a partial update.
    const auto exposure = [&]() { return liveWrite(f.eReg, f.eBytes, e, r_.exposure); };
    const auto gain = [&]() { return liveWrite(f.gReg, f.gBytes, g, r_.gain); };
    const bool ok = g < r_.gain ? gain() && exposure() : exposure() && gain();
    r_.aeVerdict = ok ? AeVerdict::none : AeVerdict::failed;
    if (!ok || opt.liveDiagnostics)
      ops.note("live ae sensor=%u e=%u g=%u mean=%u p99=%u saturated-permille=%u applied=%u",
               rear_ ? 1 : 2, r_.exposure, r_.gain, sample.above, sample.p99, sample.satPermille, ok);
    return true;
  }
  // From the driver's defaults: each sample (the first after stream-on, then aeSettle frames after each change and the next one)
  // logged as it is taken; the loop's rule (aeRule) gives the next exposure x gain or its verdict. The last controls stay for the
  // stream's frames. False when the stream failed.
  bool exposureLoop()
  {
    const ExposureFacts &f = xf();
    const uint64_t evMin = uint64_t(f.eMin) * f.gMin, evMax = uint64_t(eMax()) * f.gMax;
    ops.note("ae: the exposure loop: target %u above black (%u), at most %u samples, %u frames after each change; exposure %u..%u, "
             "gain %u..%u (%u = 1x)",
             opt.aeTarget, kRawBlack, opt.aeSteps, opt.aeSettle, f.eMin, eMax(), f.gMin, f.gMax, f.gUnit);
    AeV2State v2;
    unsigned wait = 1;
    for (unsigned k = 0; k < opt.aeSteps; ++k) {
      for (unsigned i = 0; i < wait; ++i)
        if (!waitFrame(false)) return false;
      AeStep &st = r_.ae[r_.aeCount < StreamResult::kAeLog ? r_.aeCount : StreamResult::kAeLog - 1];
      st = AeStep();
      st.exposure = r_.exposure;
      st.gain = r_.gain;
      aeSample(st);
      const AeStep *prev = r_.aeCount ? &r_.ae[r_.aeCount - 1] : nullptr;
      if (r_.aeCount < StreamResult::kAeLog) ++r_.aeCount;
      const uint64_t ev = uint64_t(st.exposure) * st.gain, prevEv = prev ? uint64_t(prev->exposure) * prev->gain : 0;
      uint64_t next = ev;
      AeVerdict v = aeRule(st, prev, ev, prevEv, evMin, evMax, opt.aeTarget, next, opt.aeV2 ? &v2 : nullptr);
      if (v == AeVerdict::none && k + 1 == opt.aeSteps) v = AeVerdict::steps;
      ops.note("ae %u: exposure %u gain %u (%u.%02ux): means %u/%u/%u/%u, %u above black; histogram %u %u %u %u %u %u %u %u; "
               "saturated %u.%u %%%s%s",
               k + 1, st.exposure, st.gain, st.gain / f.gUnit, st.gain % f.gUnit * 100 / f.gUnit, st.mean[0], st.mean[1], st.mean[2],
               st.mean[3], st.above, st.hist[0], st.hist[1], st.hist[2], st.hist[3], st.hist[4], st.hist[5], st.hist[6], st.hist[7],
               st.satPermille / 10, st.satPermille % 10, v == AeVerdict::none ? "" : ": ", v == AeVerdict::none ? "" : aeVerdictShort(v));
      if (v != AeVerdict::none) {
        r_.aeVerdict = v;
        return true;
      }
      uint32_t e = 0, g = 0;
      if (!aeSplit(f, eMax(), next, e, g, opt.aeV2 ? &st : nullptr) || !aeApply(e, g)) {
        r_.aeVerdict = AeVerdict::failed;
        ops.note("ae: a control write failed (exposure %u gain %u): the stream goes on with the last controls", e, g);
        return true;
      }
      wait = opt.aeSettle + 1;
    }
    return true;
  }
  void readPhyStatus(uint32_t *w)
  {
    for (unsigned n = 0; n < 11; ++n) w[n] = ops.rd(status(n));
  }

  bool resetCsid()
  {
    const uint64_t c = kCsidLite0;
    put(c + kCsidTopClear, kCsidRstDone | kCsidTopBufDone, "CSID TOP_IRQ_CLEAR: RST_DONE, BUF_DONE");
    put(c + kCsidTopMask, kCsidRstDone | kCsidTopBufDone, "CSID TOP_IRQ_MASK: RST_DONE, BUF_DONE");
    put(c + kCsidBufClear, kCsidBufRdi0, "CSID BUF_DONE_IRQ_CLEAR: RDI0");
    put(c + kCsidBufMask, kCsidBufRdi0, "CSID BUF_DONE_IRQ_MASK: RDI0");
    put(c + kCsidIrqCmd, 1, "CSID IRQ_CMD: clear");
    put(c + kCsidRstCfg, kCsidRstValue, "CSID RST_CFG: mode, location");
    put(c + kCsidRstCmd, kCsidRstCmdValue, "CSID RST_CMD: hardware and IRQ reset");
    bool reset = false;
    for (unsigned ms = 0; ms <= kCsidResetMs && !reset; ++ms) {
      reset = (ops.rd(c + kCsidTopStatus) & kCsidRstDone) != 0;
      if (!reset) ops.msleep(1);
    }
    if (!reset) return false;
    put(c + kCsidTopClear, kCsidRstDone, "CSID TOP_IRQ_CLEAR: RST_DONE");
    put(c + kCsidIrqCmd, 1, "CSID IRQ_CMD: clear");
    return true;
  }

  // Stop delivery first, then stop the sensor and reset the receiver while its clocks and mapping are still live.
  void stop()
  {
    if (pixOn()) return pixStop();
    ops.step(kStepL3Stop, "stop: write master and RDI0 off, sensor off, CSIPHY and CSID reset");
    const uint64_t c = kCsidLite0, wm = kTfeLite0 + kWm0;
    if (u_.wm) {
      put(wm + kWmCfg, 0, "WM0 CFG: off");
      r_.wmStopped = (ops.rd(wm + kWmCfg) & kWmEnable) == 0;
      u_.wm = !r_.wmStopped;
      if (!r_.wmStopped) {
        quarantineDma();
        fail(kStepL3Stop, StreamFailure::refused, "WM disable unconfirmed; resources quarantined");
        return;
      }
    } else {
      r_.wmStopped = true;
    }
    if (!checkLiveDma(kStepL3Stop)) return;
    if (u_.csid) {
      put(c + kCsidRdiCtrl, 0, "CSID RDI0 CTRL: stop");
      put(c + kCsidRdiCfg0, ops.rd(c + kCsidRdiCfg0) & ~kRdiCfg0Enable, "CSID RDI0 CFG0: disable");
    }
    sensorAndPhyOff();
    if (u_.csid) {
      for (unsigned ms = 0; ms < opt.lateMs; ++ms) {
        if (!checkLiveDma(kStepL3Stop)) return;
        const uint32_t buf = ops.rd(c + kCsidBufStatus);
        if (buf & kCsidBufRdi0) {
          ++r_.lateFrames;
          putQuiet(c + kCsidBufClear, buf);
          putQuiet(c + kCsidIrqCmd, 1);
        }
        ops.msleep(1);
      }
      if (!resetCsid()) {
        quarantineDma();
        fail(kStepL3Stop, StreamFailure::csidReset, "receiver reset unconfirmed; resources quarantined");
        return;
      }
      u_.csid = false;
      targetPending_ = false;
    }
    ops.note("checkpoint step=330 sensor=%u wm=%08x stopped=%u rdi-ctrl=%08x phy-ctrl5=%08x late=%u", rear_ ? 1 : 2,
             ops.rd(wm + kWmCfg), r_.wmStopped, ops.rd(c + kCsidRdiCtrl), ops.rd(ctrl(5)), r_.lateFrames);
  }

  void sensorAndPhyOff()
  {
    if (u_.streaming) {
      stopFocus(true);
      if (!s.sensorBusReady()) {
        // End streaming via the sensor's reset pin if CCI recovery failed.
        s.assertReset();
      } else if (!section("off", nullptr, true)) {
        ++r_.offWarnings;
        s.assertReset();
        fail(kStepL3Stop, StreamFailure::table, "sensor stream-off");
      }
      u_.streaming = false;
    }
    if (u_.phy) {
      put(ctrl(5), 0, "CSIPHY CTRL5: 0 (lanes off)");
      put(ctrl(6), 0, "CSIPHY CTRL6: 0 (powered down)");
      put(ctrl(0), 1, "CSIPHY CTRL0: reset");
      ops.udelay(kCsiphyResetUs);
      put(ctrl(0), 0, "CSIPHY CTRL0: out of reset");
      u_.phy = false;
    }
  }

  void statistics()
  {
    if (!r_.bufDone || !u_.dma || !r_.wmStopped) return;
    ops.step(kStepL3Stats, "the frame's statistics (the buffer invalidated from the caches first)");
    ops.cacheInvalidate(d_.cpu, r_.bytes);
    frameStats(d_.cpu, r_.bytes, r_.frameBytes, r_.width, r_.height, r_.stats);
  }

  // ---------------------------------------------------------------------------------------------------------------- down
  // Nothing is touched after its clock, power or vote is gone (c3rp/c3r): the SMMU window first, while the camera NoC is still voted
  // (MM1) and clocked (GCC's HF AXI, the CAMNOC branches): its release ends with the TLB invalidate and sync, which reach the camera's
  // TBU (inferred); stop() has stopped the sensor and write master and reset CSIPHY/CSID. Then the clocks in reverse,
  // PLL0, HF AXI, MM1; then level 2's power-down (the sensor's bus, TITAN_TOP collapsed, the MCLK, the rails, GCC, CAMCC's domains).
  void down()
  {
    ops.step(kStepL3Down, "power down: the SMMU window first (MM1 and the camera NoC's clocks on), the clocks, PLL0, HF AXI, MM1, then "
                          "level 2's");
    if (u_.route) {
      unsigned spins = 0;
      r_.release = releaseRoute(plan_, [this](uint32_t off) { return ops.rd(kSmmu + off); },
                                [this](uint32_t off, uint32_t v) { put(kSmmu + off, v, "SMMU: the window released"); },
                                [this, &spins]() {
                                  ops.udelay(1);
                                  return ++spins > 10000;
                                });
      if (r_.release.s2crKept)
        ops.note("smmu: group %u's S2CR left at fault (%08x): the found %08x is not a configuration of this SMMU (%u banks)", plan_.slot,
                 r_.release.s2cr, plan_.foundS2cr, plan_.window.banks);
      if (r_.release.cbarKept)
        ops.note("smmu: bank %u's CBAR/CBA2R left at %08x/%08x (stage 1, translation off): the found %08x/%08x is a context type "
                 "this SMMU lacks (IDR0 %08x)",
                 plan_.bank, r_.release.cbar, r_.release.cba2r, plan_.foundCbar, plan_.foundCba2r, plan_.window.idr0);
      if (r_.release.error) {
        ++r_.offWarnings;
        ops.note("smmu: release: %s", r_.release.error);
      } else {
        u_.route = false;
      }
    }
    const bool pixOff = pixClocksOff();
    bool ifeLiteOff = true;
    for (unsigned i = kL3BranchCount; i-- > 0;) {
      if (!u_.branch[i]) continue;
      const uint64_t cbcr = kCamCc + branchOf(i);
      put(cbcr, ops.rd(cbcr) & ~kCbcrEnable, kL3Branches[i].name);
      if (kL3Branches[i].halt && !poll(cbcr, kCbcrClkOff, kCbcrClkOff, kBranchPollUs)) {
        ++r_.offWarnings;
        if (branchOf(i) == kCcIfeLite) ifeLiteOff = false;
      }
      u_.branch[i] = false;
    }
    for (unsigned i = kL3RcgCount; i-- > 0;) {   // back to their sources as found, before PLL0 stops
      if (!u_.rcg[i]) continue;
      if (!rcgSet(kCamCc + rcgOf(i), u_.rcgCfg[i] & kRcgCfgMask, "RCG CFG: as found")) ++r_.offWarnings;
      u_.rcg[i] = false;
    }
    pll0Off();
    if (u_.hfAxi) {
      ops.gccLock(true);
      put(kGcc + kGccCameraHfAxi, ops.rd(kGcc + kGccCameraHfAxi) & ~kCbcrEnable, "GCC camera HF AXI: off (as found)");
      ops.gccLock(false);
      u_.hfAxi = false;
    }
    if (u_.mm1) {
      if (ops.mmBus(false)) ++r_.offWarnings;
      else u_.mm1 = false;
    }
    s.end();   // level 2's power-down: the sensor, its bus, TITAN_TOP collapsed, the MCLK, the rails, GCC, CAMCC's domains
    if (u_.dma) {
      if ((!wmEver_ || r_.wmStopped) && ifeLiteOff && pixOff && !u_.route) {
        ops.dmaFree(d_);
        u_.dma = false;
        r_.bufferFreed = true;
      } else {
        ops.note("dma: the frame buffer %#llx (%llu bytes) is KEPT: the write master was not confirmed stopped or its route not released",
                 (unsigned long long)d_.pa, (unsigned long long)d_.bytes);
      }
    }
    r_.cleanOff = s.result().cleanOff && !u_.mm1 && !u_.hfAxi && !u_.pll && !u_.route && !u_.dma && !u_.streaming && !u_.phy && !u_.wm;
    for (bool b : u_.branch) r_.cleanOff = r_.cleanOff && !b;
    for (bool b : u_.rcg) r_.cleanOff = r_.cleanOff && !b;
    r_.cleanOff = r_.cleanOff && pixOff && !u_.pixWm && !u_.pixCsid;
    ops.note("checkpoint step=340 sensor=%u route-released=%u dma-returned=%u clean=%u hf-axi=%08x", rear_ ? 1 : 2,
             !u_.route, r_.bufferFreed, r_.cleanOff, ops.rd(kGcc + kGccCameraHfAxi));
  }

  // =========================================================================================== the pixel path (CameraPix.h)
  // The reference's order (camss.c, camss-vfe.c, camss-vfe-gen4.c, camss-csid-980.c at linux-sm8750-piano 51d28211; the Ubuntu
  // port's piano-camerad for the routing and the 3A): the TFE's power domain, its PLL and clocks and the full CSID's; the full
  // CSID's reset; the TFE's image pipeline and write masters 7/8; the first slot's addresses; the CSID's RX and IPP port, one
  // address update and the register updates, IPP start; then the CSIPHY and the sensor as on the RAW path. Per frame: BUF_DONE,
  // the next slot armed at once (addresses, address update, register update), then the completed slot read.
  bool pixStopHere(int step)
  {
    if (ops.liveCancelled()) return true;
    return opt.stopAt && step >= opt.stopAt ? !fail(step, StreamFailure::stopped) : false;
  }

  bool pixPllOn()
  {
    const uint64_t p = kCamCc + t_->pll;
    const uint32_t mode = ops.rd(p), opmode = ops.rd(p + kPllOpmode);
    if (pllRunning(mode, opmode)) {
      if ((ops.rd(p + kTaycanL) & 0xffffu) != (pix::kTfePllL & 0xffffu))
        return fail(kStepL3Pll, StreamFailure::pll, "pix: the TFE's PLL runs at another rate (someone else's)");
      ops.note("pix: the TFE's PLL found running at the reference's rate: used as it is");
      return true;
    }
    if (ops.rd(p + kTaycanUserCtl) & (1u << 25)) return fail(kStepL3Pll, StreamFailure::pll, "pix: the TFE's PLL in FSM vote mode");
    put(p + kTaycanL, pix::kTfePllL, "TFE PLL L_VAL: 0x25, CAL_L 0x44");
    put(p + kTaycanAlpha, pix::kTfePllAlpha, "TFE PLL ALPHA: 0x8777 (720.56 MHz)");
    put(p + kTaycanConfigCtl, kPll0ConfigCtl, "TFE PLL CONFIG_CTL");
    put(p + kTaycanConfigCtlU, kPll0ConfigCtlU, "TFE PLL CONFIG_CTL_U");
    put(p + kTaycanConfigCtlU1, kPll0ConfigCtlU1, "TFE PLL CONFIG_CTL_U1");
    put(p + kTaycanUserCtl, pix::kTfePllUserCtl, "TFE PLL USER_CTL: even /2");
    put(p + kTaycanUserCtlU, pix::kTfePllUserCtlU, "TFE PLL USER_CTL_U");
    put(p, ops.rd(p) & ~kPllOutctrl, "TFE PLL MODE: OUTCTRL off");
    put(p + kPllOpmode, 0, "TFE PLL OPMODE: standby");
    put(p, ops.rd(p) | kPllResetN, "TFE PLL MODE: RESET_N");
    u_.pixPll = true;
    put(p + kPllOpmode, 1, "TFE PLL OPMODE: run");
    if (!poll(p, kPllLockDet, kPllLockDet, kPllLockUs)) return fail(kStepL3Pll, StreamFailure::pll, "pix: the TFE's PLL: no LOCK_DET within 1.5 ms");
    put(p + kTaycanUserCtl, ops.rd(p + kTaycanUserCtl) | kPllOutputs, "TFE PLL USER_CTL: outputs on");
    put(p, ops.rd(p) | kPllOutctrl, "TFE PLL MODE: OUTCTRL");
    return true;
  }

  bool pixRcg(uint32_t off, uint32_t want, bool &changed, uint32_t &found, const char *what)
  {
    const uint64_t base = kCamCc + off;
    const uint32_t cfg = ops.rd(base + kRcgCfg);
    if ((cfg & kRcgCfgMask) == want) return true;
    changed = true;
    found = cfg;
    return rcgSet(base, want, what) || fail(kStepL3Clocks, StreamFailure::rcg, what);
  }

  bool pixClocksOn()
  {
    ops.step(kStepL3Clocks, "pix: the TFE's GDSC, its PLL (720.56 MHz), the TFE source (360.28 MHz), the full CSID's (400 MHz), ten branches");
    const uint64_t g = kCamCc + t_->gdsc;
    const uint32_t found = ops.rd(g);
    if (!(found & kGdscPwrOn)) {
      const uint32_t init = (found & ~(kGdscHwControl | kGdscSwOverride | kGdscWaitMask)) | kGdscWaitValues;
      u_.pixGdsc = true;
      u_.pixGdscFound = found;
      if (!put(g, init & ~kGdscCollapse, "TFE GDSCR: out of collapse")) return fail(kStepL3Clocks, StreamFailure::allowlist);
      if (!poll(g + kGdscCfg, kGdscCfgUpDone, kGdscCfgUpDone, kGdscPollUs) || !(ops.rd(g) & kGdscPwrOn))
        return fail(kStepL3Clocks, StreamFailure::branch, "pix: the TFE's GDSC did not power up");
      ops.udelay(1);
      put(g, ops.rd(g) | kGdscRetainFf, "TFE GDSCR: RETAIN_FF_ENABLE");
    }
    if (!pixPllOn()) return false;
    if (!pixRcg(pix::kCsidRcg, kRcgCfg400, u_.pixCsidRcg, u_.pixCsidRcgCfg, "csid: PLL0 main / 3") ||
        !pixRcg(t_->rcg, pix::kTfeRcgCfg, u_.pixRcg, u_.pixRcgCfg, "tfe: its PLL's even output"))
      return false;
    for (unsigned i = 0; i < kPixBranchCount; ++i) {
      const uint64_t cbcr = kCamCc + pixBranchOff(i);
      const uint32_t v = ops.rd(cbcr);
      if (branchEnabled(v) && branchRunning(v)) continue;
      u_.pixBranch[i] = true;
      if (!put(cbcr, v | kCbcrEnable, "pix branch")) return fail(kStepL3Clocks, StreamFailure::allowlist);
      if (poll(cbcr, kCbcrClkOff, 0, kBranchPollUs)) continue;
      if (i < kPixBranchOwn) return fail(kStepL3Clocks, StreamFailure::branch, "a pix branch did not start");
      ops.note("pix: branch %#x of another TFE did not start (%08x): not needed by this one", pixBranchOff(i), r_.lastValue);
    }
    ops.note("checkpoint step=304 sensor=%u pix gdsc=%08x pll-mode=%08x l=%08x tfe-rcg=%08x csid-rcg=%08x tfe=%08x bayer=%08x csid=%08x",
             rear_ ? 1 : 2, ops.rd(g), ops.rd(kCamCc + t_->pll), ops.rd(kCamCc + t_->pll + kTaycanL), ops.rd(kCamCc + t_->rcg + kRcgCfg),
             ops.rd(kCamCc + pix::kCsidRcg + kRcgCfg), ops.rd(kCamCc + t_->branch[0]), ops.rd(kCamCc + t_->branch[1]),
             ops.rd(kCamCc + pix::kCsidBranch));
    return !pixStopHere(kStepL3Clocks);
  }

  // In reverse. True when the TFE's main clock is confirmed off (or never ran): the DMA lease goes back only then.
  bool pixClocksOff()
  {
    bool mainOff = true;
    for (unsigned i = kPixBranchCount; i-- > 0;) {
      if (!u_.pixBranch[i]) continue;
      const uint64_t cbcr = kCamCc + pixBranchOff(i);
      put(cbcr, ops.rd(cbcr) & ~kCbcrEnable, "pix branch: off");
      if (i < kPixBranchOwn && !poll(cbcr, kCbcrClkOff, kCbcrClkOff, kBranchPollUs)) {
        ++r_.offWarnings;
        if (i == 2) mainOff = false;
      }
      u_.pixBranch[i] = false;
    }
    if (u_.pixRcg) {
      if (!rcgSet(kCamCc + t_->rcg, u_.pixRcgCfg & kRcgCfgMask, "tfe RCG CFG: as found")) ++r_.offWarnings;
      u_.pixRcg = false;
    }
    if (u_.pixCsidRcg) {
      if (!rcgSet(kCamCc + pix::kCsidRcg, u_.pixCsidRcgCfg & kRcgCfgMask, "csid RCG CFG: as found")) ++r_.offWarnings;
      u_.pixCsidRcg = false;
    }
    if (u_.pixPll) {
      const uint64_t p = kCamCc + t_->pll;
      put(p, ops.rd(p) & ~kPllOutctrl, "TFE PLL MODE: OUTCTRL off");
      put(p + kTaycanUserCtl, ops.rd(p + kTaycanUserCtl) & ~kPllOutputs, "TFE PLL USER_CTL: outputs off");
      put(p + kPllOpmode, 0, "TFE PLL OPMODE: standby");
      u_.pixPll = false;
    }
    if (u_.pixGdsc) {
      const uint64_t g = kCamCc + t_->gdsc;
      put(g, ops.rd(g) | kGdscCollapse, "TFE GDSCR: collapse");
      if (!poll(g + kGdscCfg, kGdscCfgDownDone, kGdscCfgDownDone, kGdscPollUs)) ++r_.offWarnings;
      else if (u_.pixGdscFound & kGdscCollapse) put(g, u_.pixGdscFound, "TFE GDSCR: as found (collapsed)");
      u_.pixGdsc = false;
    }
    return mainOff;
  }

  // The arena: as many NV12 slots as fit (five wanted) before the same 256 KiB guard the RAW frame has.
  bool pixLayout(FrameLayout &layout)
  {
    constexpr uint32_t limit = iova::kWindowEnd - kIovaWindowBase, guard = 256u << 10;
    if (!pix::plan(r_.width, r_.height, opt.pixWidth, opt.pixHeight, g_)) return false;
    const uint64_t want = uint64_t(pix::frameSlotBytes(g_)) * kPixSlotsWanted + guard;
    uint64_t arena = (want + kIovaBlockBytes - 1) & ~uint64_t(kIovaBlockBytes - 1);
    if (arena > limit) return false;
    const unsigned n = pix::frameSlots(g_, arena, guard);
    if (n < 3) return false;
    slots_.reset(n > kPixSlotsWanted ? kPixSlotsWanted : n);
    r_.pixSlots = slots_.count();
    layout = {g_.stride, g_.stride, uint32_t(arena - guard), uint32_t(arena)};
    return true;
  }

  void pixClear(uint32_t top, uint32_t buf, uint32_t rx, uint32_t ipp)
  {
    const uint64_t c = t_->csid;
    putQuiet(c + pix::kCsidTopClear, top);
    putQuiet(c + pix::kCsidBufClear, buf);
    putQuiet(c + pix::kCsidRxClear, rx);
    putQuiet(c + pix::kCsidIppClear, ipp);
    putQuiet(c + pix::kCsidIrqCmd, 1);
  }

  bool pixCsidReset()
  {
    const uint64_t c = t_->csid;
    put(c + pix::kCsidTopClear, pix::kCsidTopRstDone | pix::kCsidTopBufDone, "CSID TOP_IRQ_CLEAR: RST_DONE, BUF_DONE");
    put(c + pix::kCsidTopMask, pix::kCsidTopRstDone | pix::kCsidTopBufDone, "CSID TOP_IRQ_MASK: RST_DONE, BUF_DONE");
    put(c + pix::kCsidBufClear, pix::kCsidBufIppFd, "CSID BUF_DONE_IRQ_CLEAR: IPP FD");
    put(c + pix::kCsidBufMask, pix::kCsidBufIppFd, "CSID BUF_DONE_IRQ_MASK: IPP FD");
    put(c + pix::kCsidIrqCmd, 1, "CSID IRQ_CMD: clear");
    put(c + pix::kCsidRstCfg, kCsidRstValue, "CSID RST_CFG: mode, location");
    put(c + pix::kCsidRstCmd, kCsidRstCmdValue, "CSID RST_CMD: hardware and IRQ reset");
    bool reset = false;
    for (unsigned ms = 0; ms <= kCsidResetMs && !reset; ++ms) {
      reset = (ops.rd(c + pix::kCsidTopStatus) & pix::kCsidTopRstDone) != 0;
      if (!reset) ops.msleep(1);
    }
    if (!reset) return false;
    put(c + pix::kCsidTopClear, pix::kCsidTopRstDone, "CSID TOP_IRQ_CLEAR: RST_DONE");
    put(c + pix::kCsidIrqCmd, 1, "CSID IRQ_CMD: clear");
    return true;
  }

  // The next free slot's addresses into both write masters. False when no slot is free (the frame is then lost).
  bool pixArm()
  {
    const unsigned slot = slots_.arm();
    if (slot == pix::Slots::kNone) {
      ++r_.pixNoSlot;
      return false;
    }
    uint32_t y = 0, c = 0;
    if (!pix::frameAddr(g_, r_.busAddr, slot, y, c)) return fail(kStepL3Stream, StreamFailure::memory, "pix: a slot address");
    putQuiet(t_->tfe + pix::wm(pix::kWmFdY) + pix::kWmImageAddr, y);
    putQuiet(t_->tfe + pix::wm(pix::kWmFdC) + pix::kWmImageAddr, c);
    return true;
  }
  // The address update, then the register update (it also latches the image controls), each with the full CSID's SET.
  void pixCommit()
  {
    const uint64_t c = t_->csid;
    putQuiet(c + pix::kCsidAupCmd, pix::kCsidRupAupIpp);
    putQuiet(c + pix::kCsidRupAupSet, 1);
    putQuiet(c + pix::kCsidRupCmd, pix::kCsidRupAupIpp);
    putQuiet(c + pix::kCsidRupAupSet, 1);
    targetPending_ = true;
  }

  bool pixReceiver()
  {
    const uint64_t c = t_->csid, t = t_->tfe;
    ops.step(kStepL3CsidReset, "pix: the full CSID's reset (RST_DONE within 500 ms)");
    if (!pixCsidReset()) return fail(kStepL3CsidReset, StreamFailure::csidReset, "pix: the full CSID");
    ops.note("checkpoint step=308 sensor=%u pix csid-top=%08x", rear_ ? 1 : 2, ops.rd(c + pix::kCsidTopStatus));
    if (pixStopHere(kStepL3CsidReset)) return false;

    ops.step(kStepL3Wm, "pix: the TFE's image pipeline (black level, white balance, demosaic, colour transform, gamma, scalers, "
                        "crop) and write masters 7/8 (NV12, line mode); the first slot's addresses");
    ctl_ = pix::Controls{};
    ctl_.contrast = pix::kDefaultContrast;
    memcpy(ctl_.ccm, rear_ ? pix::kRearCcm : pix::kFrontCcm, sizeof ctl_.ccm);
    pix::linearTable(ctl_.contrast, lin_);
    const unsigned n = pix::start(g_, ctl_, words_);
    u_.pixWm = true;
    wmEver_ = true;
    for (unsigned i = 0; i < n; ++i)
      if (!putQuiet(t + words_[i].off, words_[i].val)) return fail(kStepL3Wm, StreamFailure::allowlist, "pix: a TFE word");
    if (!pixArm()) return fail(kStepL3Wm, StreamFailure::memory, "pix: no slot to arm");
    ops.note("pix: tfe%u program %u words: %ux%u -> scale %ux%u -> crop +%u+%u %ux%u NV12 stride %u; %u slots of %u bytes at bus %#llx",
             rear_ ? 0 : 1, n, g_.inW, g_.inH, g_.scaleW, g_.scaleH, g_.cropX, g_.cropY, g_.outW, g_.outH, g_.stride, slots_.count(),
             pix::frameSlotBytes(g_), (unsigned long long)r_.busAddr);
    ops.note("checkpoint step=309 sensor=%u pix wm7=%08x addr=%08x wm8=%08x addr=%08x demux=%08x wb-g=%08x cst-y=%08x mnds-y=%08x",
             rear_ ? 1 : 2, ops.rd(t + pix::wm(pix::kWmFdY)), ops.rd(t + pix::wm(pix::kWmFdY) + pix::kWmImageAddr),
             ops.rd(t + pix::wm(pix::kWmFdC)), ops.rd(t + pix::wm(pix::kWmFdC) + pix::kWmImageAddr), ops.rd(t + pix::kDemuxEn),
             ops.rd(t + pix::kWbGainG), ops.rd(t + pix::kCstRow0), ops.rd(t + pix::kMndsY + 0x6c));
    if (pixStopHere(kStepL3Wm)) return false;

    u_.pixCsid = true;
    ops.step(kStepL3Csid, "pix: the full CSID: RX (4 lanes, the PHY, lane map 3210), the IPP port (RAW10, the CFA order, context 0), "
                          "masks, one address update, register update x2, IPP start");
    const uint32_t bayer = rear_ ? pix::kRearBayerByFlip[opt.pixFlip & 3u] : uint32_t(kPianoCameraBGGR);
    put(c + pix::kCsidRxCfg0, csidRxCfg0(f_->lanes, f_->csiphy), "CSID RX_CFG0: lanes - 1, lane map, PHY + 1");
    put(c + pix::kCsidRxCfg1, 1, "CSID RX_CFG1: ECC correction");
    pix::Write ipp[pix::kCsidIppWrites];
    const unsigned m = pix::csidIpp(bayer, ipp);
    for (unsigned i = 0; i < m; ++i)
      if (!put(c + ipp[i].off, ipp[i].val, "CSID IPP")) return fail(kStepL3Csid, StreamFailure::allowlist, "pix: a CSID word");
    put(c + pix::kCsidIppMask, 0, "CSID IPP IRQ mask: 0");
    put(c + pix::kCsidIppClear, 0xffffffffu, "CSID IPP IRQ clear: all");
    put(c + pix::kCsidIrqCmd, 1, "CSID IRQ_CMD: clear");
    put(c + pix::kCsidTopMask, ops.rd(c + pix::kCsidTopMask) | pix::kCsidTopIpp, "CSID TOP_IRQ_MASK: + IPP");
    put(c + pix::kCsidRxMask, 0xffffffffu, "CSID CSI2 RX IRQ mask: all (polled; no interrupt is attached)");
    put(c + pix::kCsidIppMask, pix::kIppMask, "CSID IPP IRQ mask: SOF/EOF/RUP_DONE/errors (polled)");
    put(c + pix::kCsidIppCfg0, pix::ippCfg0(true), "CSID IPP CFG0: enable");
    // Exactly one target, as the RAW path: a repeated address update could let the hardware write the same slot twice.
    put(c + pix::kCsidAupCmd, pix::kCsidRupAupIpp, "CSID AUP: IPP");
    put(c + pix::kCsidRupAupSet, 1, "CSID RUP/AUP: SET");
    targetPending_ = true;
    for (unsigned k = 0; k < 2; ++k) {
      put(c + pix::kCsidRupCmd, pix::kCsidRupAupIpp, "CSID RUP: IPP");
      put(c + pix::kCsidRupAupSet, 1, "CSID RUP/AUP: SET");
    }
    put(c + pix::kCsidIppCtrl, 1, "CSID IPP CTRL: start");
    ops.note("checkpoint step=310 sensor=%u pix rx-cfg0=%08x ipp-cfg0=%08x camif=%08x ctrl=%08x bayer=%u flip=%u", rear_ ? 1 : 2,
             ops.rd(c + pix::kCsidRxCfg0), ops.rd(c + pix::kCsidIppCfg0), ops.rd(c + pix::kCsidIppCamifFrameCfg),
             ops.rd(c + pix::kCsidIppCtrl), bayer, rear_ ? opt.pixFlip & 3u : 0u);
    return !pixStopHere(kStepL3Csid);
  }

  // Both write masters off. True when both read back disabled.
  bool pixWmOff(bool quiet)
  {
    const uint64_t y = t_->tfe + pix::wm(pix::kWmFdY), c = t_->tfe + pix::wm(pix::kWmFdC);
    if (quiet) {
      putQuiet(y, 0);
      putQuiet(c, 0);
    } else {
      put(y, 0, "WM7 CFG: off");
      put(c, 0, "WM8 CFG: off");
    }
    return !((ops.rd(y) | ops.rd(c)) & pix::kWmEnable);
  }

  // One frame of the pixel path: the full CSID's four status words polled and cleared; true at a BUF_DONE of the IPP's FD group.
  bool waitPix()
  {
    const uint64_t c = t_->csid;
    for (;;) {
      if (ops.liveCancelled()) return false;
      if (!checkLiveDma(kStepL3Stream)) return false;
      ++r_.polls;
      const uint32_t top = ops.rd(c + pix::kCsidTopStatus), buf = ops.rd(c + pix::kCsidBufStatus),
                     rx = ops.rd(c + pix::kCsidRxStatus), ipp = ops.rd(c + pix::kCsidIppStatus);
      const uint64_t now = ops.nowUs(), at = now - t0_;
      if (afOn_ && r_.bufDone && !focus_.failed() && focus_.state != kPianoCameraFocusUnavailable) pumpFocus(now);
      r_.topOr |= top;
      r_.bufOr |= buf;
      r_.rxOr |= rx;
      r_.rdiOr |= ipp;
      if (rx && !r_.rxFirst) {
        r_.rxFirst = rx;
        r_.rxFirstUs = at;
      }
      if ((ipp & pix::kIppFatal) && !r_.pixErrFirst) {
        r_.pixErrFirst = ipp & pix::kIppFatal;
        r_.rdiErrFirstUs = at;
        ops.note("pix: first IPP error bits %08x at +%llu us (top %08x rx %08x)", r_.pixErrFirst, (unsigned long long)at, top, rx);
      }
      if (ipp & pix::kIppSof) {
        ++sequence_;
        sofTicks_ = ops.hostTicks();
        captureUs_ = now;
        if (r_.sof < StreamResult::kFrameLog) r_.sofUs[r_.sof] = at;
        ++r_.sof;
      }
      if (ipp & pix::kIppEof) ++r_.eof;
      if (ipp & pix::kIppRupDone) ++r_.rupDone;
      if (top | buf | rx | ipp) pixClear(top, buf, rx, ipp);
      if (buf & pix::kCsidBufIppFd) {
        if (now - last_ < opt.staleUs) {
          ++r_.staleBufDone;
        } else {
          if (!r_.firstFrameUs) {
            ops.note("checkpoint step=320 sensor=%u event=pix-first-done top=%08x buf=%08x rx=%08x ipp=%08x after-us=%llu", rear_ ? 1 : 2,
                     top, buf, rx, ipp, (unsigned long long)at);
            r_.firstFrameUs = at;
            readPhyStatus(r_.phyStatusFirst);
            r_.phyFirstRead = true;
          } else {
            r_.lastIntervalUs = now - last_;
          }
          targetPending_ = false;
          if (r_.bufDone < StreamResult::kFrameLog) r_.bufUs[r_.bufDone] = at;
          ++r_.bufDone;
          last_ = now;
          frameDeadline_ = now + uint64_t(opt.frameMs) * 1000;
          return true;
        }
      }
      if (now >= frameDeadline_) {
        ops.note("checkpoint step=320 sensor=%u event=pix-timeout top=%08x buf=%08x rx=%08x ipp=%08x seen top=%08x rx=%08x ipp=%08x "
                 "sof=%u eof=%u polls=%u",
                 rear_ ? 1 : 2, top, buf, rx, ipp, r_.topOr, r_.rxOr, r_.rdiOr, r_.sof, r_.eof, r_.polls);
        fail(kStepL3Stream, r_.bufDone ? StreamFailure::frameTimeout : StreamFailure::noFrame, "pix");
        return false;
      }
      ops.udelay(opt.pollUs);
    }
  }

  // Exposure (the sensor, then the TFE's digital gain) and grey-world white balance from a sparse sample of the frame, with the RAW
  // path's exposure rule fed the linearised luma. False while the mains-phase average is still collecting.
  bool pixControl(const uint8_t *frame, const ShutterGrid *grid, LiveAeMeter &meter)
  {
    const auto &f = xf();
    if (aeRetryReg_) {
      const bool exposure = aeRetryReg_ == f.eReg;
      if (s.sensorWrite(aeRetryReg_, exposure ? f.eBytes : f.gBytes, exposure ? r_.exposure : r_.gain)) {
        ++r_.aeWrites;
        aeRetryReg_ = 0;
        r_.aeVerdict = AeVerdict::none;
      }
      return true;
    }
    pix::Meter m;
    pix::meter(frame, frame + g_.yBytes, g_.stride, g_.outW, g_.outH, lin_, m, opt.frontPortrait && !rear_);
    if (!m.samples) return true;
    bool update = pix::whiteBalance(m, ctl_, opt.awbNeutral);
    AeStep sample;
    const uint64_t effective = uint64_t(r_.gain) * ctl_.digitalGain / pix::kGainUnity;
    sample.exposure = r_.exposure;
    sample.gain = effective ? uint32_t(effective) : 1;
    sample.samples = m.samples;
    sample.above = m.linearMean * (1023 - kRawBlack) / 1023;
    sample.p99 = kRawBlack + m.p99 * (1023 - kRawBlack) / 1023;
    sample.satPermille = m.brightPermille;
    const bool metered = meter.add(sample, grid && sample.exposure < grid->lines(1) ? 3 : 1);
    if (metered) {
      ++r_.aeCount;
      const uint64_t ev = uint64_t(sample.exposure) * sample.gain, next = aeLiveTarget(sample, opt.aeTarget);
      r_.aeVerdict = AeVerdict::converged;
      if (next != ev) {
        uint32_t e = r_.exposure, g = r_.gain;
        aeLiveSplit(f, eMax(), grid, next, e, g);
        uint64_t digital = next * pix::kGainUnity / (uint64_t(e) * g);
        digital = digital < pix::kGainUnity ? pix::kGainUnity : digital > 8 * pix::kGainUnity ? 8 * pix::kGainUnity : digital;
        const auto exposure = [&]() { return liveWrite(f.eReg, f.eBytes, e, r_.exposure); };
        const auto gain = [&]() { return liveWrite(f.gReg, f.gBytes, g, r_.gain); };
        const uint32_t e0 = r_.exposure, g0 = r_.gain;
        const bool ok = g < r_.gain ? gain() && exposure() : exposure() && gain();
        if (r_.exposure != e0 || r_.gain != g0) aeMovedFrame_ = r_.bufDone;
        if (!ok) {
          r_.aeVerdict = AeVerdict::failed;
        } else {
          if (uint32_t(digital) != ctl_.digitalGain) {
            ctl_.digitalGain = uint32_t(digital);
            aeMovedFrame_ = r_.bufDone;
            update = true;
          }
          if (next > ev && g == f.gMax && digital == 8 * pix::kGainUnity) r_.aeVerdict = sample.above < 4 ? AeVerdict::dark : AeVerdict::dim;
          if (next < ev && e == f.eMin && g == f.gMin) r_.aeVerdict = AeVerdict::bright;
        }
      }
      // What autofocus waits for: the meter asked for no change, or the controls are at an end of their range.
      aeSettled_ = next == ev || r_.aeVerdict == AeVerdict::dark || r_.aeVerdict == AeVerdict::dim || r_.aeVerdict == AeVerdict::bright;
    }
    if (update) {
      pix::Write w[pix::kUpdateWrites];
      const unsigned n = pix::update(ctl_, w);
      for (unsigned i = 0; i < n; ++i) putQuiet(t_->tfe + w[i].off, w[i].val);   // latched by the next register update
      ++r_.pixUpdates;
      r_.pixRed = ctl_.redGain;
      r_.pixBlue = ctl_.blueGain;
      r_.pixDigital = ctl_.digitalGain;
    }
    if (opt.liveDiagnostics || r_.aeCount == 1 || (metered && r_.aeCount % 100 == 0))
      ops.note("pix 3a sensor=%u n=%u luma=%u p99=%u bright-permille=%u e=%u g=%u dgain=%u wb-r=%u wb-b=%u rgb-samples=%u", rear_ ? 1 : 2,
               r_.aeCount, m.linearMean, m.p99, m.brightPermille, r_.exposure, r_.gain, ctl_.digitalGain, ctl_.redGain, ctl_.blueGain,
               m.rgbSamples);
    return metered;
  }

  void streamPix()
  {
    const auto grid = shutter50Hz(*mode_, rear_);
    const ShutterGrid *shutter = opt.ae50Hz ? &grid : nullptr;
    LiveAeMeter meter;
    unsigned nextControl = 3;
    ops.note("abi2 live %s pix %ux%u NV12 stride %u slots %u", f_->name, g_.outW, g_.outH, g_.stride, slots_.count());
    if (opt.frontPortrait && !rear_) ops.note("pix 3a sensor=2: portrait metering (exposure from the head-and-shoulders region alone)");
    afBegin();
    while (waitPix()) {
      // The completed slot is the armed one. Arm the next before reading this one: only register writes stand between this
      // BUF_DONE and the next frame's start.
      const unsigned done = slots_.complete();
      if (pixArm()) pixCommit();
      if (done == pix::Slots::kNone) {
        ++r_.pixUnarmed;
        continue;
      }
      if (!checkLiveDma(kStepL3Stream) || ops.liveCancelled()) break;
      const uint8_t *frame = d_.cpu + uint64_t(done) * pix::frameSlotBytes(g_);
      ops.cacheInvalidate(frame, g_.frameBytes);
      if (r_.bufDone <= 3 || (opt.liveDiagnostics && r_.bufDone <= 20)) {
        const uint8_t *uv = frame + g_.yBytes, *mid = frame + size_t(g_.outH / 2) * g_.stride + g_.outW / 2;
        ops.note("pix frame sensor=%u n=%u slot=%u seq=%llu y0=%02x%02x%02x%02x ymid=%02x%02x%02x%02x uv0=%02x%02x%02x%02x armed=%u",
                 rear_ ? 1 : 2, r_.bufDone, done, (unsigned long long)sequence_, frame[0], frame[1], frame[2], frame[3], mid[0], mid[1],
                 mid[2], mid[3], uv[0], uv[1], uv[2], uv[3], slots_.armed());
      }
      if (sofTicks_ && sequence_ > completedSequence_) {
        ops.livePix(frame, g_, r_, sequence_, sofTicks_, sequence_ - completedSequence_ - 1);
        completedSequence_ = sequence_;
      } else {
        ops.livePaced(1);
      }
      sofTicks_ = 0;
      if (afOn_) afFrame(frame);
      if (afOn_ && af_.searching()) {
        // A search compares sharpness between lens positions: exposure and white balance stay as they are until it ends.
        meter = {};
        nextControl = r_.bufDone + 1;
      } else if (aeOn() && r_.bufDone >= nextControl && s.sensorBusReady() && pixControl(frame, shutter, meter)) {
        nextControl = r_.bufDone + 3;
      }
      slots_.release(done);
      if (ops.liveCancelled()) break;
    }
    afEnd();
  }

  // ------------------------------------------------------------------------------- continuous autofocus (rear, pixel path)
  // The lens is the GT9764 the RAW path's manual control drives (Gt9764.h: its init, one DAC write per move, the settle rule,
  // the park at stop). Here every settled frame gives one sharpness sample to af::Continuous, whose answer is the next DAC code.
  void afBegin()
  {
    afOn_ = s.opt.rearFocus && pixOn();
    if (!afOn_) return;
    focus_.begin(s.focusPowered());
    ops.focusStatus(focus_.state, focus_.position);
    if (!s.focusPowered()) {
      ops.note("af: off for this stream: gt9764 unavailable (requires CCI0 M1 and verified VAF-before-VIO rails)");
      return;
    }
    af_.begin(0, kPianoCameraFocusMax);
    af_.setContinuous(ops.cafEnabled());
    afWaitUntil_ = kAfAeFrames;
    afNotes_ = 0;
    ops.note("af: continuous autofocus on sensor=1: centre third of the luma, %u steps over 0..%u, first search when exposure "
             "has settled (frame %u..%u); caf=%u (machdep.piano_camera_caf; 0 = focus once a start)", af::Continuous::kSteps,
             unsigned(kPianoCameraFocusMax), kAfStartFrame, kAfAeFrames, af_.continuous);
  }

  // The sample's scene luminance: the centre's mean luma made linear, with exposure, analogue and digital gain divided out (a
  // change of exposure does not change it, a change of the light does). 0 when unknown.
  uint32_t afSceneLuma(uint32_t mean) const
  {
    const uint64_t effective = uint64_t(r_.exposure) * r_.gain * ctl_.digitalGain / pix::kGainUnity;
    if (!effective || mean > 255) return 0;
    const uint64_t v = uint64_t(lin_.of[mean]) << 24;
    const uint64_t l = v / effective;
    return l > 0xffffffffu ? 0xffffffffu : l ? uint32_t(l) : 1;
  }

  void afFrame(const uint8_t *frame)
  {
    using State = af::Continuous::State;
    if (af_.state == State::off) return;
    if (focus_.failed() || focus_.state == kPianoCameraFocusUnavailable || focus_.state == kPianoCameraFocusOff) {
      ops.note("af: off for this stream: the actuator failed (state %u); the picture continues at its last position", focus_.state);
      af_.end();
      return;
    }
    pumpFocus(ops.nowUs());
    if (focus_.canRequest()) {
      // The administrator's control (piano-camera-grab --focus): a DAC code holds the lens there, `scan` returns to autofocus.
      const unsigned command = ops.takeFocusRequest();
      if (command <= kPianoCameraFocusMax) {
        af_.hold();
        focus_.request(command);
        ops.focusStatus(focus_.state, focus_.position);
        ops.note("af: held at the requested dac=%u", command);
      } else if (command == kPianoCameraFocusScan) {
        af_.restart();
        afWaitUntil_ = r_.bufDone + kAfAeFrames;
        ops.focusStatus(focus_.state, focus_.position);
        ops.note("af: a new search was requested");
      }
    }
    // The live switch (machdep.piano_camera_caf), read every frame.
    const bool caf = ops.cafEnabled();
    if (caf != af_.continuous) {
      af_.setContinuous(caf);
      ops.note("af caf=%u sensor=1 state=%s dac=%u: %s", caf, af::Continuous::name(af_.state), focus_.position,
               caf ? "continuous again (the scene is judged against the lock)" : "focus stays where it is (once a start or request)");
    }
    if (focus_.state != kPianoCameraFocusReady || focus_.position > kPianoCameraFocusMax || af_.state == State::held) return;
    if (af_.waiting() && (r_.bufDone < kAfStartFrame || (aeOn() && !aeSettled_ && r_.bufDone < afWaitUntil_))) return;
    uint32_t mean = 0;
    af::Sample sample;
    sample.sharp = af::sharpness(frame, g_.stride, g_.outW, g_.outH, &mean);
    sample.valid = mean >= af::kDarkMean;
    sample.luma = sample.valid ? afSceneLuma(mean) : 0;
    // Exposure holds focus: a frame within kAfAeLag frames of an exposure or gain write (the sensor applies it a frame or two
    // later), or while the exposure loop has not settled.
    sample.exposureMoving = aeOn() && (!aeSettled_ || r_.bufDone < aeMovedFrame_ + kAfAeLag);
    const uint32_t sharp = sample.sharp;
    const State before = af_.state;
    const unsigned scans = af_.scans, escalations = af_.escalations, recoveries = af_.recoveries, changes = af_.changes,
                   locks = af_.locks;
    const int next = af_.feed(sample, int(focus_.position));
    const bool noted = afNotes_ < kAfNotes || opt.liveDiagnostics;
    if (af_.changes != changes && noted) {
      ++afNotes_;
      ops.note("af change sensor=1 n=%u frame=%u reason=%s sharp=%u lock-sharp=%u luma=%u lock-luma=%u dac=%u backoff=%u",
               af_.changes, r_.bufDone, af::Continuous::reasonName(af_.reason), af_.filteredSharp, af_.lockSharp, af_.filteredLuma,
               af_.lockLuma, focus_.position, af_.backoff());
    }
    if (af_.recoveries != recoveries && noted) {
      ++afNotes_;
      ops.note("af recovered sensor=1 n=%u frame=%u sharp=%u lock-sharp=%u luma=%u dac=%u: as sharp as at the lock, no search",
               af_.recoveries, r_.bufDone, af_.filteredSharp, af_.lockSharp, af_.filteredLuma, focus_.position);
    }
    if (af_.scans != scans) {
      if (af_.escalations == escalations) afScanFrame_ = r_.bufDone;   // (an escalated search is timed from the short one's start)
      if (af_.escalations != escalations) {
        if (noted) {
          ++afNotes_;
          ops.note("af escalate sensor=1 scan=%u dac=%u sharp=%u best=%u floor=%u: the short search found no peak, full search",
                   af_.scans, focus_.position, sharp, af_.best, af_.floor);
        }
      } else if (before == State::locked || before == State::changed) {
        if (noted) {
          ++afNotes_;
          ops.note("af relock sensor=1 scan=%u kind=%s reason=%s dac=%u sharp=%u locked-sharp=%u luma=%u lock-luma=%u", af_.scans,
                   af::Continuous::kindName(af_.kind), af::Continuous::reasonName(af_.reason), focus_.position, af_.filteredSharp,
                   af_.lockSharp, af_.filteredLuma, af_.lockLuma);
        }
      }
    }
    const bool watching = before == State::changed || af_.state == State::changed || (before == State::locked && af_.state == State::locked);
    if ((af_.searching() || (before != af_.state && !watching)) && (af_.scans <= kAfLoggedScans || opt.liveDiagnostics))
      ops.note("af sample sensor=1 scan=%u n=%u frame=%u dac=%u sharp=%u state=%s next=%d", af_.scans, af_.samples, r_.bufDone,
               focus_.position, sharp, af::Continuous::name(af_.state), next);
    if (af_.locks != locks) {
      const unsigned frames = r_.bufDone - afScanFrame_;
      if (frames > r_.afLongestFrames) r_.afLongestFrames = frames;
      r_.afDac = focus_.position;
      r_.afSharp = sharp;
      if (af_.locks <= kAfNotes || opt.liveDiagnostics)
        ops.note("af lock sensor=1 scan=%u dac=%u sharp=%u best=%u floor=%u samples=%u frames=%u flat=%u e=%u g=%u kind=%s luma=%u",
                 af_.scans, focus_.position, sharp, af_.best, af_.floor, af_.samples, frames, af_.flat, r_.exposure, r_.gain,
                 af::Continuous::kindName(af_.kind), sample.luma);
    }
    if (next != af::kNone) {
      focus_.request(uint32_t(next));
      ops.focusStatus(focus_.state, focus_.position);
    }
    ops.afReport(af_.report(), focus_.position, r_.bufDone);
  }

  void afEnd()
  {
    if (!afOn_) return;
    r_.afState = af_.state;
    r_.afScans = af_.scans;
    r_.afLocks = af_.locks;
    r_.afRelocks = af_.relocks;
    r_.afFulls = af_.fulls;
    r_.afLocals = af_.locals;
    r_.afEscalations = af_.escalations;
    r_.afChanges = af_.changes;
    r_.afRecoveries = af_.recoveries;
    r_.afExposureHeld = af_.exposureHeld;
    ops.note("af stopped sensor=1 state=%s scans=%u locks=%u relocks=%u dac=%u lock-dac=%u lock-sharp=%u longest-frames=%u gt9764=%u "
             "full=%u local=%u esc=%u changes=%u recovered=%u held=%u caf=%u backoff=%u",
             af::Continuous::name(af_.state), af_.scans, af_.locks, af_.relocks, focus_.position, r_.afDac, r_.afSharp,
             r_.afLongestFrames, focus_.state, af_.fulls, af_.locals, af_.escalations, af_.changes, af_.recoveries, af_.exposureHeld,
             af_.continuous, af_.backoff());
    ops.afReport(af_.report(), focus_.position, r_.bufDone);
  }

  void pixStop()
  {
    ops.step(kStepL3Stop, "pix stop: write masters 7/8 and the IPP port off, sensor off, CSIPHY and the full CSID reset");
    const uint64_t c = t_->csid;
    if (u_.pixWm) {
      r_.wmStopped = pixWmOff(false);
      u_.pixWm = !r_.wmStopped;
      if (!r_.wmStopped) {
        quarantineDma();
        fail(kStepL3Stop, StreamFailure::refused, "pix: WM disable unconfirmed; resources quarantined");
        return;
      }
    } else {
      r_.wmStopped = true;
    }
    if (!checkLiveDma(kStepL3Stop)) return;
    if (u_.pixCsid) {
      put(c + pix::kCsidIppCtrl, 0, "CSID IPP CTRL: stop");
      put(c + pix::kCsidIppMask, 0, "CSID IPP IRQ mask: 0");
      put(c + pix::kCsidIppCfg0, ops.rd(c + pix::kCsidIppCfg0) & ~pix::kIppCfg0Enable, "CSID IPP CFG0: disable");
    }
    sensorAndPhyOff();
    if (u_.pixCsid) {
      for (unsigned ms = 0; ms < opt.lateMs; ++ms) {
        if (!checkLiveDma(kStepL3Stop)) return;
        const uint32_t buf = ops.rd(c + pix::kCsidBufStatus);
        if (buf & pix::kCsidBufIppFd) {
          ++r_.lateFrames;
          putQuiet(c + pix::kCsidBufClear, buf);
          putQuiet(c + pix::kCsidIrqCmd, 1);
        }
        ops.msleep(1);
      }
      if (!pixCsidReset()) {
        quarantineDma();
        fail(kStepL3Stop, StreamFailure::csidReset, "pix: receiver reset unconfirmed; resources quarantined");
        return;
      }
      u_.pixCsid = false;
      targetPending_ = false;
    }
    ops.note("checkpoint step=330 sensor=%u pix wm7=%08x wm8=%08x stopped=%u ipp-ctrl=%08x phy-ctrl5=%08x late=%u frames=%u sof=%u "
             "no-slot=%u unarmed=%u updates=%u wb-r=%u wb-b=%u dgain=%u ipp-err=%08x",
             rear_ ? 1 : 2, ops.rd(t_->tfe + pix::wm(pix::kWmFdY)), ops.rd(t_->tfe + pix::wm(pix::kWmFdC)), r_.wmStopped,
             ops.rd(c + pix::kCsidIppCtrl), ops.rd(ctrl(5)), r_.lateFrames, r_.bufDone, r_.sof, r_.pixNoSlot, r_.pixUnarmed,
             r_.pixUpdates, r_.pixRed, r_.pixBlue, r_.pixDigital, r_.pixErrFirst);
  }


  StreamResult r_;
  StreamUndo u_;
  const pix::TfeFacts *t_ = &pix::kTfe[0];
  pix::Geometry g_{};
  pix::Slots slots_;
  pix::Controls ctl_;
  pix::Linear lin_{};
  pix::Write words_[pix::kStartWrites];
  Dma d_;
  RoutePlan plan_;
  uint32_t rup_ = 0;
  bool wmEver_ = false;
  bool rear_ = true;
  const SensorFacts *f_ = &kSensors[0];
  Gt9764 focus_;
  // Continuous autofocus: no search before frame kAfStartFrame (as the reference: exposure first), none before exposure has
  // settled or kAfAeFrames have passed; the samples of the first kAfLoggedScans searches are logged one a line.
  // Continuous focus: a frame within kAfAeLag frames of an exposure write says nothing about focus; the change, recovery, relock,
  // escalation and lock lines are logged kAfNotes times a stream (every one with piano-camera-live-diagnostics=1).
  static constexpr unsigned kAfStartFrame = 15, kAfAeFrames = 90, kAfLoggedScans = 3, kAfAeLag = 4, kAfNotes = 40;
  af::Continuous af_;
  bool afOn_ = false, aeSettled_ = false;
  unsigned afWaitUntil_ = 0, afScanFrame_ = 0, afNotes_ = 0, aeMovedFrame_ = 0;
  const CameraTableMode *mode_ = nullptr;
  uint16_t aeRetryReg_ = 0;
  uint32_t aeStride_ = 0;
  uint64_t sofTicks_ = 0, captureUs_ = 0, sequence_ = 0, completedSequence_ = 0;
  bool liveGuardIntact_ = true;
  bool targetPending_ = false, quarantined_ = false;
  uint8_t guardBadValue_ = 0xa5;
  // faststart: the mode's longest sequential write (its first table word and length), read back by verifyBursts
  uint32_t verifyAt_ = 0;
  unsigned verifyRun_ = 0;
  // the stream's clock and its per-frame bookkeeping (waitFrame)
  uint64_t t0_ = 0, deadline_ = 0, frameDeadline_ = 0, last_ = 0;
  uint32_t rdiSince_ = 0, rxSince_ = 0;
  unsigned sofLogged_ = 0, eofLogged_ = 0;
};

}  // namespace pianocamera
