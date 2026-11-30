// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoDpu B1e: the panel's light sleep with the display (docs/drivers/dpu.md §4.5), portable (tests/dpu_panel_host.cpp).
//
// Off (after PianoBacklight turned the backlight off on the same display-power change): DCS display-off (0x28), 20 ms, sleep-in
// (0x10), 100 ms, then stop INTF1 and hand off the CTL to INTF2 before stopping INTF2 (Ubuntu 1.4.0, K:1fead1793340).
// Reset the CTL only after both effective engines are quiescent. Keep the pixel resources bound through the slave's final frame
// and clear programmable fetch after both engines stop. The PHYs, panel reset and supplies retain the boot configuration.
// On: with both INTFs stopped, reset both DSI hosts to clear the old video FSM, send DCS sleep-out (0x11), 120 ms, display-on
// (0x29), 10 ms in command mode, then restore video. Restore fetch and the bonded route, latch the shared CTL flush, then start
// both INTFs and verify lockstep. The caller re-applies PCC and lights the backlight.
// 2026-11-29 (fullLatch): a restart after a CTL_SW_RESET flushes the whole pixel path the CTL drives (the active pipes' SSPP bits, each
// LM's bit with CTL_FLUSH_MASK_CTL, DSC with CTL_DSC_FLUSH) beside the INTFs, as msm's enable commit always does, and waits until it
// latched; the INTF-only flush left both mixers on their black background after every stopped-engine wake (y12s, m5obs3, m5ab1).
// While timing runs, DCS commands use vertical blanking (the DMA reads the
// controller's own command FIFO, so no buffer has to be reachable by the DSI's DMA through the SMMU), on both links, one trigger each
// (DSI0 then DSI1, back to back, as msm sends a bonded pair's commands). Per link, from msm's dsi_host.c (the video-mode transfer:
// command mode enabled beside video for the transfer, the DMA's low-power bit as the panel's MIPI_DSI_MODE_LPM asks, the done bit)
// and UniXNU-sm8750-common's PeripheralIO.h (BSD-2-Clause-Patent: the FIFO route on SM8750, its words and its restore):
//   - refuse unless CTRL has enable + video, TEST_PATTERN_GEN_CTRL is 0 (the FIFO free) and TRIG_CTRL's DMA trigger is software
//     (4); wait until STATUS0's command-DMA busy bit (1) is clear (20 ms);
//   - INTR_CTRL = its enables (odd bits) | 1 (the done bit is write-one-to-clear); CTRL |= command mode (bit 2);
//     TEST_PATTERN_GEN_CTRL = 0x30006 (CMD_DMA_TPG_EN, TPG_DMA_FIFO_MODE, pattern 3: the DMA FIFO); the packet's words into the
//     FIFO (+0x17c), an odd count padded with a zero word; CMD_DMA_CTRL: broadcast (31) and master (30) cleared, FROM_FRAME_BUFFER
//     (28) set, LOW_POWER (26) set for LP; the second DMA control word (+0x390) bit 1 cleared; DMA length = the packet's
//     bytes padded to a word multiple (msm's `(size + 3) & ~0x3`, the loader's 0x84);
//   - TRIG_DMA = 1 on DSI0 and DSI1; in video, when TRIG_CTRL's BLOCK_DMA_WITHIN_FRAME (bit 12) is clear the trigger waits for INTF1's line
//     counter in the front porch first; INTR_CTRL bit 0 on both within 50 ms;
//   - restore: INTR_CTRL enables | 1, TEST_PATTERN_GEN_CTRL = 0, +0x1ec pulsed 1 then 0 (PeripheralIO's FIFO reset; SunUEFI's
//     DSI timing DB mode word, idle here either way), CMD_DMA_CTRL, +0x390, the length and CTRL as found. A link whose DMA did not
//     finish still owns the command. A stopped-host wake can abort it with a controller reset before restoring those words.
// A DCS short write without a parameter: data type 0x05, header word = last-command flag (bit 31) | type << 16 | command.
// A long packet (bit 30 set): the word count in the same header (msm's in-memory command format, the layout the boot
// stages' own 132-byte PPS descriptor uses: last, long, data type 0x0A, word count 128, then the payload little-endian,
// padded with a zero word). The M5 grey wake replay (bit 4 of machdep.piano_dpu_panel, private M5-GREY.md/M5-GREY2.md):
// before 0x11 the committed on-command prefix is replayed — the order all three references and the table's own header
// send it, because the IC samples its configuration at sleep-out (data/panel/nt36532-on-command.tbl through
// PanelTables.h: the vendor pages, the page-10 DSC-enable block and the rate group of the live rate), then after 0x29 +
// 10 ms and before video the 128-byte PPS goes out as a DSI long packet of data type 0x0A on both bonded links — the
// panel-side decoder configuration Sleep In wipes and nothing native replays, packed by DpuDsc.h (our own VESA DSC
// implementation) from data/panel/nt36532-dsc.tbl.
#pragma once
#include "DpuPanelTrace.h"
#include "DpuDsc.h"

namespace pianodpu {
namespace panel {
using namespace slices;

constexpr uint8_t kDcsDisplayOff = 0x28, kDcsSleepIn = 0x10, kDcsSleepOut = 0x11, kDcsDisplayOn = 0x29;
constexpr uint32_t kCtrlEnable = 1u, kCtrlVideo = 1u << 1, kCtrlCommand = 1u << 2;
constexpr uint32_t kStatusDmaBusy = 1u << 1, kStatusVideoBusy = 1u << 3;
constexpr uint32_t kCtrlRun = kCtrlEnable | kCtrlVideo | kCtrlCommand;
constexpr uint32_t kIntDmaDone = 1u, kIntEnables = 0xa222aa02u;   // the odd (enable) bits PeripheralIO keeps; bit 0 = CMD_DMA_DONE
constexpr uint32_t kTpgFifo = 0x30006u;
constexpr uint32_t kDmaBroadcast = 1u << 31, kDmaMaster = 1u << 30, kDmaFromBuffer = 1u << 28, kDmaLowPower = 1u << 26;
constexpr uint32_t kTrigDmaMask = 7u, kTrigDmaSw = 4u, kTrigBlockDmaInFrame = 1u << 12;
constexpr uint32_t kDmaCtrl1Bit = 1u << 1;
constexpr uint32_t kDmaDoneTimeoutUs = 50000, kDmaBusyTimeoutUs = 20000, kEngineStopUs = 40000, kEngineStartUs = 50000;
constexpr uint32_t kPanelReplyTimeoutMs = 1500;
constexpr uint8_t kDsiDcsLongWrite = 0x39, kDsiPps = 0x0a;   // the long-write and picture-parameter-set data types
constexpr unsigned kMaxPacketWords = 34;   // the PPS: header word + 128 payload bytes + the odd word's pad

// Owned by the request lock. If a dispatched transition failed, the caller may still have a wake to complete.
struct RequestGate {
  bool ready = false;
  bool wakePending = false;
  bool fallback = false;

  void latchFallback()
  {
    ready = wakePending = false;
    fallback = true;
  }

  void sleepTimedOut(int &queued)
  {
    queued = -1;   // the worker takes and clears it under the same lock
    latchFallback();
  }

  bool undoLateSleep(int dispatched, bool asleep) const { return fallback && dispatched == 0 && asleep; }

  template <class Log>
  bool admit(bool on, Log log) const
  {
    if (fallback) return false;
    if (ready || (on && wakePending)) return true;
    log(on ? "panel: wake refused: panel sleep unavailable" : "panel: sleep refused: panel sleep unavailable");
    return false;
  }
};

// The sleep commands always; with the replay on (bit 4), every command byte the committed on-command prefix starts
// a packet with (the vendor page selects and parameters of data/panel/nt36532-on-command.tbl). Without the bit no
// live path can send a vendor byte.
inline bool dcsAllowed(uint8_t c, bool replay = false)
{
  if (c == kDcsDisplayOff || c == kDcsSleepIn || c == kDcsSleepOut || c == kDcsDisplayOn) return true;
  if (!replay) return false;
  for (unsigned at = 0; at < paneltables::kOnCommandReplayBytes;) {
    const unsigned len = paneltables::kOnCommand[at++];
    if (len && paneltables::kOnCommand[at] == c) return true;
    at += len ? len : 2;   // a delay record: len 0 and two bytes
  }
  return false;
}
struct Packet {
  uint32_t words[kMaxPacketWords] = {0, 0};
  unsigned count = 0;
  uint32_t bytes = 0;
  uint32_t dmaBytes = 0;   // DMA_LENGTH: the packet's bytes padded to a word multiple (msm `(size + 3) & ~0x3`; the FIFO pair pad is not part of it)
};
inline Packet dcsShort(uint8_t command)
{
  Packet p;
  p.words[0] = 0x80000000u | (0x05u << 16) | command;
  p.words[1] = 0;   // the odd count's pad word
  p.count = 2;
  p.bytes = 4;
  p.dmaBytes = 4;
  return p;
}

struct Options {
  bool lowPower = true;   // the panel's MIPI_DSI_MODE_LPM (piano-dpu-panel-hs=1: high speed)
  bool engines = true;    // stop the timing engines (piano-dpu-panel-engines=0: DCS only)
  uint32_t displayOffMs = 20, sleepInMs = 100, sleepOutMs = 120, displayOnMs = 10;
  bool videoOnly = false; // clear CTRL.CMD_MODE_EN at the successful stopped-host wake handoff
  // 2026-11-29 (private M5-WAKE.md): every restart after a CTL_SW_RESET latches the whole pixel path (pipes, LMs + CTL_FLUSH_MASK_CTL,
  // DSC), as msm's enable commit does; false = the INTF-only flush of y12s..m5ab1 (the dark control, machdep.piano_dpu_panel bit 1)
  bool fullLatch = true;
  bool powerRead = false;      // DCS 0x0a (get power mode) on DSI0 before 0x11 and after 0x29 in the stopped command window (bit 2)
  bool videoDisplayOn = false; // 0x29 once more in video mode after the scan-out restart (bit 3)
  bool replay = false;         // the M5 grey wake replay (bit 4): the on-command before 0x11 (reference order), the PPS after 0x29
  unsigned rateHz = 0;         // with replay: the live rate's panel-side group replaces the table's boot-time B2/B3 bytes
};

struct LinkSaved {
  uint32_t ctrl = 0, dma = 0, dma1 = 0, length = 0, intr = 0, tpg = 0, trig = 0, status = 0, fifo = 0, ack = 0;
  uint32_t lane = 0, clocks = 0;
};
struct Sent {
  bool ok = false;
  const char *why = "";
  uint8_t command = 0;
  bool done[2] = {false, false};
  uint32_t doneUs = 0;          // trigger -> both done
  bool waitedBlanking = false;  // TRIG_CTRL had no BLOCK_DMA_WITHIN_FRAME: triggered in the front porch
  unsigned stores = 0, refused = 0;
  LinkSaved before[2];
  uint32_t ackAfter[2] = {0, 0}, fifoAfter[2] = {0, 0};
  uint32_t intrPoll[2] = {};
  unsigned ackBeforeMask = 0, ackAfterMask = 0;
  bool triggerAttempted = false;

  unsigned dmaDoneMask() const
  {
    return triggerAttempted ? unsigned(done[0]) | (unsigned(done[1]) << 1) : 0;
  }
};

template <class Io, class Write>
void restoreDcsLink(Io &io, unsigned l, const LinkSaved &k, bool clearFifo, Write wr)
{
  wr(dsiReg(l, kDsiIntrCtrl), (k.intr & kIntEnables) | kIntDmaDone);
  wr(dsiReg(l, kDsiTpgCtrl), 0);
  if (clearFifo) {
    wr(dsiReg(l, kDsiShadow[2]), 1);
    io.delayUs(1);
    wr(dsiReg(l, kDsiShadow[2]), 0);
  }
  wr(dsiReg(l, kDsiCmdDmaCtrl), k.dma);
  wr(dsiReg(l, kDsiDmaCtrl1), k.dma1);
  wr(dsiReg(l, kDsiDmaLength), k.length);
  wr(dsiReg(l, kDsiCtrl), k.ctrl);
}

// A short packet's FIFO header word (msm dsi_cmd_dma_add: last 31, long 30, BTA 29, the data type, then the two data bytes).
inline Packet shortPacket(uint8_t type, uint8_t data0, uint8_t data1, bool bta = false)
{
  Packet p;
  p.words[0] = 0x80000000u | (bta ? 1u << 29 : 0u) | uint32_t(type) << 16 | uint32_t(data1) << 8 | data0;
  p.words[1] = 0;
  p.count = 2;
  p.bytes = 4;
  p.dmaBytes = 4;
  return p;
}

// A long packet (a DCS long write, data type 0x39, or the DSC PPS, 0x0A): the header word with the payload's byte
// count little-endian in bits 15:0 (msm's dsi_cmd_dma_add and the boot loader's own PPS descriptor `80 00 0a c0`:
// last, long, type 0x0A, WC 128), then the payload little-endian, padded with a zero word to an even FIFO word
// count. The payload's first byte of a DCS write is the command.
inline Packet longPacket(uint8_t type, const uint8_t *payload, unsigned len)
{
  Packet p;
  p.words[0] = 0x80000000u | (1u << 30) | uint32_t(type) << 16 | uint32_t(len & 0xffff);
  for (unsigned i = 0; i < len; ++i) p.words[1 + i / 4] |= uint32_t(payload[i]) << (8 * (i % 4));
  p.bytes = 4 + len;
  p.dmaBytes = (p.bytes + 3) & ~3u;
  p.count = (p.bytes + 3) / 4;
  p.count += p.count & 1u;   // the FIFO takes words in pairs
  return p;
}
// A DCS write with parameters from an on-command record (the record's bytes: the command first).
inline Packet dcsWrite(const uint8_t *record, unsigned len)
{
  if (len == 1) return dcsShort(record[0]);
  return longPacket(kDsiDcsLongWrite, record, len);
}
// The DSC PPS as the panel expects it: data type 0x0A, the 128 payload bytes, no DCS command byte.
inline Packet ppsPacket(const uint8_t (&pps)[dsc::kPpsBytes])
{
  return longPacket(kDsiPps, pps, unsigned(dsc::kPpsBytes));
}
constexpr uint8_t kDsiSetMaxReturn = 0x37, kDsiDcsRead = 0x06, kDcsGetPowerMode = 0x0a, kDsiRxDcsShort1 = 0x21, kDsiRxAckErr = 0x02;

// One packet through the command FIFO of the links named in `links` (bit 0 DSI0, bit 1 DSI1), triggered DSI0 then DSI1.
template <class Io>
Sent sendPacket(Io &io, const Packet &pk, uint8_t command, const Options &o, bool commandOnly, unsigned links = 3u)
{
  Sent s;
  s.command = command;
  auto wr = [&](uint64_t pa, uint32_t v) {
    ++s.stores;
    if (!io.wr(pa, v)) ++s.refused;
  };
  auto used = [links](unsigned l) { return ((links >> l) & 1u) != 0; };
  if (!(links & 3u)) {
    s.why = "no link named";
    return s;
  }
  for (unsigned l = 0; l < 2; ++l) {
    if (!used(l)) continue;
    LinkSaved &k = s.before[l];
    k.ctrl = io.rd(dsiReg(l, kDsiCtrl));
    k.dma = io.rd(dsiReg(l, kDsiCmdDmaCtrl));
    k.dma1 = io.rd(dsiReg(l, kDsiDmaCtrl1));
    k.length = io.rd(dsiReg(l, kDsiDmaLength));
    k.intr = io.rd(dsiReg(l, kDsiIntrCtrl));
    k.tpg = io.rd(dsiReg(l, kDsiTpgCtrl));
    k.trig = io.rd(dsiReg(l, kDsiTrigCtrl));
    k.fifo = io.rd(dsiReg(l, kDsiFifoStatus));
    k.ack = io.rd(dsiReg(l, kDsiAckErr));
    k.lane = io.rd(dsiReg(l, kDsiLaneStatus));
    k.clocks = io.rd(dsiReg(l, kDsiClkStatus));
    s.ackBeforeMask |= 1u << l;
    if (commandOnly && (k.ctrl & kCtrlRun) != (kCtrlEnable | kCtrlCommand)) s.why = "a DSI host is not in command-only mode";
    else if (!commandOnly && (k.ctrl & (kCtrlEnable | kCtrlVideo)) != (kCtrlEnable | kCtrlVideo)) s.why = "a DSI controller is not enabled in video mode";
    else if (k.tpg) s.why = "a DSI controller's test-pattern / command FIFO is in use";
    else if ((k.trig & kTrigDmaMask) != kTrigDmaSw) s.why = "a DSI controller's command DMA is not software-triggered (TRIG_CTRL)";
    if (*s.why) return s;
  }
  const uint64_t busyStart = io.nowUs();
  const uint32_t busy = kStatusDmaBusy | (commandOnly ? kStatusVideoBusy : 0);
  for (unsigned l = 0; l < 2; ++l)
    while (used(l) && ((s.before[l].status = io.rd(dsiReg(l, kDsiStatus0))) & busy)) {
      if (io.nowUs() - busyStart >= kDmaBusyTimeoutUs) {
        s.why = "a DSI host stayed busy for 20 ms (nothing written)";
        return s;
      }
      io.delayUs(100);
    }
  for (unsigned l = 0; l < 2; ++l) {
    if (!used(l)) continue;
    const LinkSaved &k = s.before[l];
    wr(dsiReg(l, kDsiIntrCtrl), (k.intr & kIntEnables) | kIntDmaDone);
    wr(dsiReg(l, kDsiCtrl), k.ctrl | kCtrlCommand);
    wr(dsiReg(l, kDsiTpgCtrl), kTpgFifo);
    for (unsigned w = 0; w < pk.count; ++w) wr(dsiReg(l, kDsiTpgFifo), pk.words[w]);
    wr(dsiReg(l, kDsiCmdDmaCtrl), (k.dma & ~(kDmaBroadcast | kDmaMaster | kDmaLowPower)) | kDmaFromBuffer | (o.lowPower ? kDmaLowPower : 0));
    wr(dsiReg(l, kDsiDmaCtrl1), k.dma1 & ~kDmaCtrl1Bit);
    wr(dsiReg(l, kDsiDmaLength), pk.dmaBytes);
  }
  if (s.refused) {
    s.why = "the store guard refused a store";
    return s;
  }
  // Without the hardware's block, trigger in the front porch (INTF1's lines 2242 .. vtotal - 8).
  bool blockAll = true;
  for (unsigned l = 0; l < 2; ++l)
    if (used(l)) blockAll &= (s.before[l].trig & kTrigBlockDmaInFrame) != 0;
  if (!commandOnly && !blockAll) {
    const uint32_t ht = io.rd(intfReg(1, kIntfHsyncCtl)) >> 16;
    const uint32_t vt = ht ? io.rd(intfReg(1, kIntfVsyncPeriod)) / ht : 0;
    s.waitedBlanking = true;
    if (vt <= kVActiveEnd + 16 || !waitLines(io, kVActiveEnd + 2, vt - 8, vt, kDmaDoneTimeoutUs)) {
      s.why = "INTF1's line counter never reached the front porch";
      // nothing triggered: restore below as after a finished transfer
      for (unsigned l = 0; l < 2; ++l) s.done[l] = used(l);
    }
  }
  for (unsigned l = 0; l < 2; ++l)
    if (!used(l)) s.done[l] = true;   // not ours this time: nothing to wait for or restore (masked out of dmaDoneMask below)
  const uint64_t t0 = io.nowUs();
  if (!*s.why) {
    s.triggerAttempted = true;
    const uintptr_t irq = commandOnly ? 0 : io.irqOff();
    if (used(0)) wr(dsiReg(0, kDsiTrigDma), 1);
    if (used(1)) wr(dsiReg(1, kDsiTrigDma), 1);
    if (!commandOnly) io.irqRestore(irq);
    for (;;) {
      for (unsigned l = 0; l < 2; ++l) {
        if (s.done[l]) continue;
        s.intrPoll[l] = io.rd(dsiReg(l, kDsiIntrCtrl));
        s.done[l] = (s.intrPoll[l] & kIntDmaDone) != 0;
      }
      if (s.done[0] && s.done[1]) break;
      if (io.nowUs() - t0 >= kDmaDoneTimeoutUs) break;
      io.sleepMs(1);
    }
    s.doneUs = uint32_t(io.nowUs() - t0);
  }
  for (unsigned l = 0; l < 2; ++l) {
    if (!used(l) || !s.done[l]) continue;   // still the engine's: not touched
    restoreDcsLink(io, l, s.before[l], true, wr);
    s.ackAfter[l] = io.rd(dsiReg(l, kDsiAckErr));
    s.fifoAfter[l] = io.rd(dsiReg(l, kDsiFifoStatus));
    s.ackAfterMask |= 1u << l;
  }
  if (s.triggerAttempted)
    for (unsigned l = 0; l < 2; ++l)
      if (!used(l)) s.done[l] = false;   // dmaDoneMask reports the links that sent
  if (*s.why) return s;
  const bool missing0 = used(0) && !s.done[0], missing1 = used(1) && !s.done[1];
  if (missing0 || missing1) s.why = missing0 ? "DSI0's command DMA did not finish within 50 ms" : "DSI1's command DMA did not finish within 50 ms";
  else if (s.refused) s.why = "the store guard refused a store";
  else {
    s.ok = true;
    s.why = "ok";
  }
  return s;
}

template <class Io>
Sent sendDcs(Io &io, uint8_t command, const Options &o, bool commandOnly = false)
{
  if (!dcsAllowed(command)) {
    Sent s;
    s.command = command;
    s.why = "not one of the sleep commands (0x28 0x10 0x11 0x29)";
    return s;
  }
  return sendPacket(io, dcsShort(command), command, o, commandOnly);
}

// The M5 grey wake replay (bit 4): the on-command prefix (data/panel/nt36532-on-command.tbl, PanelTables.h) one
// record at a time through both links, in the stopped command window, delays honored — the vendor pages, the
// page-10 DSC-enable block and the rate group the live rate names. The bytes are the committed hardware data, and
// the guard is dcsAllowed widened only while the replay is on. A record that does not finish leaves the replay
// stopped (its FIFO still owns the link; the caller takes it back with the stopped hosts' reset, as it does for a
// hung wake DCS).
struct Replay {
  bool attempted = false;
  unsigned sent = 0, wanted = 0;
  int failedAt = -1;   // the first record that did not go out (-1: all of them did)
  Sent fail;           // that transfer, when there was one
  bool ok() const { return attempted && failedAt < 0; }
};

template <class Io>
Replay sendOnCommand(Io &io, const Options &o, bool commandOnly)
{
  Replay rp;
  rp.attempted = true;
  rp.wanted = paneltables::kOnCommandReplayWrites;
  unsigned at = 0, index = 0;
  uint8_t payload[kMaxPacketWords * 4];
  while (at < paneltables::kOnCommandReplayBytes) {
    const unsigned len = paneltables::kOnCommand[at++];
    if (!len) {   // a delay in milliseconds, high byte first
      io.sleepMs(unsigned(paneltables::kOnCommand[at]) << 8 | paneltables::kOnCommand[at + 1]);
      at += 2;
      continue;
    }
    if (len > sizeof payload) {
      rp.failedAt = int(index);
      rp.fail.why = "a record longer than the packet buffer";
      return rp;
    }
    for (unsigned i = 0; i < len; ++i) payload[i] = paneltables::kOnCommand[at + i];
    // The live rate's group replaces the table's boot-time (120 Hz) B2/B3 bytes when the caller sets a rate.
    if (o.rateHz && len == 2 && (payload[0] == 0xb2 || payload[0] == 0xb3))
      for (const Mode &m : kModes)
        if (m.hz == o.rateHz) payload[1] = payload[0] == 0xb2 ? m.b2 : m.b3;
    if (!dcsAllowed(payload[0], true)) {
      rp.failedAt = int(index);
      rp.fail.why = "a record outside the widened dcsAllowed";
      return rp;
    }
    const Sent s = sendPacket(io, dcsWrite(payload, len), payload[0], o, commandOnly);
    ++index;
    if (!s.ok) {
      rp.failedAt = int(index - 1);
      rp.fail = s;
      return rp;
    }
    ++rp.sent;
    at += len;
  }
  return rp;
}

// DCS get_power_mode (0x0a) on DSI0, in the stopped command window only (observation): the maximum return size (1) first, the reply
// registers cleared, then the read with the BTA flag; the reply is a DCS short read response (0x21) whose byte is the power mode
// (MIPI DCS: bit 7 booster on, 4 sleep out, 3 normal mode, 2 display on; 0x9c awake and on, 0x08 asleep and off). An unfinished
// transfer is left to the caller (it owns the stopped hosts' reset).
struct PowerRead {
  bool attempted = false, ok = false, hung = false;
  const char *why = "not read";
  uint32_t raw = 0, us = 0;
  uint8_t type = 0, mode = 0;
  Sent last;   // the failing transfer (its saved words), when one did not finish
};
template <class Io>
PowerRead readPowerMode(Io &io, int ctl, const Options &o)
{
  PowerRead r;
  r.attempted = true;
  Sent size = sendPacket(io, shortPacket(kDsiSetMaxReturn, 1, 0), kDsiSetMaxReturn, o, true, 1u);
  if (!size.ok) {
    r.why = size.why;
    r.hung = size.triggerAttempted && !size.done[0];
    r.last = size;
    return r;
  }
  if (!io.wr(dsiReg(0, kDsiRdbkCtrl), 1, ctl) || !io.wr(dsiReg(0, kDsiRdbkCtrl), 0, ctl)) {
    r.why = "the store guard refused the reply clear";
    return r;
  }
  Sent read = sendPacket(io, shortPacket(kDsiDcsRead, kDcsGetPowerMode, 0, true), kDcsGetPowerMode, o, true, 1u);
  r.us = read.doneUs;
  if (!read.ok) {
    r.why = read.why;
    r.hung = read.triggerAttempted && !read.done[0];
    r.last = read;
    return r;
  }
  r.raw = io.rd(dsiReg(0, kDsiRdbkData0));
  r.type = uint8_t(r.raw >> 24);
  r.mode = uint8_t(r.raw >> 16);
  r.ok = r.type == kDsiRxDcsShort1;
  r.why = r.ok ? "ok" : r.type == kDsiRxAckErr ? "the panel answered with an acknowledge and error report" : "no DCS short read response";
  return r;
}

// The display-off gate (piano-dark-idle integration): the panel sleeps with the display only when machdep.piano_dpu_panel bit 0 and
// piano-dark-idle's display bit are both on, and only from a rate whose frame fits the stop's 40 ms waits. nullptr: sleep.
inline const char *panelSleepDecline(unsigned mode, uint32_t darkMask, unsigned hz)
{
  if (!(mode & 1u)) return "machdep.piano_dpu_panel bit 0 is clear";
  if (!(darkMask & 1u)) return "piano-dark-idle bit 0 is clear (machdep.piano_dark_idle)";
  if (hz && hz < 30) return "the scan-out is below 30 Hz (the stop waits 40 ms for a frame)";
  return nullptr;
}

// --------------------------------------------------------------------------------------------------------- the engines
struct Engines {
  bool ok = false;
  const char *why = "";
  int32_t us[2] = {-1, -1};   // stop/start time per INTF (index 0 = INTF1)
  uint32_t status[2] = {0, 0};
  Rate rate;                   // after a start
  int32_t latchUs = -1;
  PixelLatch latch;            // the pixel path flushed with the route (fullLatch): bits beyond INTF's, the DSC encoders
  int32_t pixelUs = -1;        // after the enables: every flushed bit latched (us), -1 not waited / not latched
  unsigned stores = 0, refused = 0;
};

struct Fetch {
  uint32_t config[2] = {};
  uint32_t start[2] = {};
};

template <class Io>
bool programFetch(Io &io, const Fetch &fetch, bool enable, Engines &e)
{
  auto wr = [&](uint64_t pa, uint32_t v) {
    ++e.stores;
    if (!io.wr(pa, v)) ++e.refused;
  };
  for (unsigned i = 0; i < 2; ++i) {
    if (!(fetch.config[i] & kIntfConfigProgFetch)) continue;
    const uint32_t config = enable ? fetch.config[i] : fetch.config[i] & ~kIntfConfigProgFetch;
    if (enable) wr(intfReg(i + 1, kIntfProgFetch), fetch.start[i]);
    wr(intfReg(i + 1, kIntfConfig), config);
    if (io.rd(intfReg(i + 1, kIntfConfig)) != config ||
        (enable && io.rd(intfReg(i + 1, kIntfProgFetch)) != fetch.start[i])) return false;
  }
  return !e.refused;
}
// Stop one engine. With INTF1 selected as shared master, its final frame
// must also retire on INTF2 before the CTL can be reset.
template <class Io>
int32_t stopEngine(Io &io, unsigned intf, Engines &e, const Trace &trace)
{
  if (intf < 1 || intf > 2) return -1;
  ++e.stores;
  if (!io.wr(intfReg(intf, kIntfEn), 0)) {
    ++e.refused;
    return -1;
  }
  const uint64_t t0 = io.nowUs();
  for (;;) {
    const uint64_t pa = intfReg(intf, kIntfStatus);
    const uint32_t st = e.status[intf - 1] = io.rd(pa);
    PollRead slave;
    if (intf == 1) slave = {intfReg(2, kIntfStatus), e.status[1] = io.rd(intfReg(2, kIntfStatus))};
    const bool stopped = !((st | slave.value) & kIntfStatusOn) && io.rd(intfReg(intf, kIntfEn)) == 0;
    const uint64_t elapsed = io.nowUs() - t0;
    if (stopped || elapsed >= kEngineStopUs) {
      trace.sample(io, {pa, st}, slave);
      return stopped && elapsed <= INT32_MAX ? int32_t(elapsed) : -1;
    }
    trace.pause(io, 1000, true, {pa, st}, slave);
  }
}

template <class Io>
bool timingQuiescent(Io &io)
{
  uint32_t frame[2], line[2];
  for (unsigned i = 1; i <= 2; ++i) {
    if (io.rd(intfReg(i, kIntfStatus)) & kIntfStatusOn) return false;
    frame[i - 1] = io.rd(intfReg(i, kIntfFrameCount));
    line[i - 1] = io.rd(intfReg(i, kIntfLineCount));
    if (frame[i - 1] == UINT32_MAX || line[i - 1] == UINT32_MAX) return false;
  }
  io.delayUs(100);
  for (unsigned i = 1; i <= 2; ++i)
    if ((io.rd(intfReg(i, kIntfStatus)) & kIntfStatusOn) ||
        io.rd(intfReg(i, kIntfFrameCount)) != frame[i - 1] ||
        io.rd(intfReg(i, kIntfLineCount)) != line[i - 1]) return false;
  return true;
}

template <class Io>
bool panelStore(Io &io, const LivePath &p, uint32_t offset, uint32_t value, Engines &e)
{
  ++e.stores;
  if (io.wr(ctlReg(unsigned(p.ctl), offset), value, p.ctl)) return true;
  ++e.refused;
  return false;
}

template <class Io>
bool resetPanelCtl(Io &io, const LivePath &p, Engines &e, Trace &trace)
{
  const unsigned ctl = unsigned(p.ctl);
  const uint64_t reset = ctlReg(ctl, kCtlSwReset);
  trace.boundary(io, TraceStep::ctlReset);
  if (io.rd(ctlReg(ctl, kCtlFlush)) || (io.rd(reset) & 1u) || !timingQuiescent(io) ||
      !panelStore(io, p, kCtlSwReset, 1, e)) return false;
  const uint64_t start = io.nowUs();
  do {
    if (!(io.rd(reset) & 1u)) {
      trace.sample(io);
      return io.rd(ctlReg(ctl, kCtlTop)) == p.ctlTop && (io.rd(ctlReg(ctl, kCtlLayerActive)) & 0xffu) == p.lms;
    }
    trace.pause(io, 50, false);
  } while (io.nowUs() - start < 2000);  // the reference CTL soft reset bound
  trace.sample(io);
  return false;
}

// The route, its INTF flush and START. latch (the wake, fullLatch): the DSC encoders' flush word first and the pixel path's bits with
// INTF's in the same CTL_FLUSH (msm trigger_flush_v1's order). START latches INTF's bit with both engines stopped; the others may
// wait for the first frame start (startEngines waits for them after the enables).
template <class Io>
int32_t submitPanelRoute(Io &io, const LivePath &p, uint32_t active, uint32_t master, Engines &e, Trace &trace,
                         const PixelLatch &latch = PixelLatch())
{
  const unsigned ctl = unsigned(p.ctl);
  const uint64_t flush = ctlReg(ctl, kCtlFlush), intfFlush = ctlReg(ctl, kCtlIntfFlush);
  const uint32_t word = kFlushIntf | latch.flush;
  if (!panelStore(io, p, kCtlIntfActive, active, e) || !panelStore(io, p, kCtlIntfMaster, master, e) ||
      io.rd(ctlReg(ctl, kCtlIntfActive)) != active || io.rd(ctlReg(ctl, kCtlIntfMaster)) != master) return -1;
  if (latch.dscFlush && (!panelStore(io, p, kCtlDscFlush, latch.dscFlush, e) || io.rd(ctlReg(ctl, kCtlDscFlush)) != latch.dscFlush))
    return -1;
  if (!panelStore(io, p, kCtlIntfFlush, kIntfFlushDsi, e) || !panelStore(io, p, kCtlFlush, word, e) ||
      io.rd(intfFlush) != kIntfFlushDsi || io.rd(flush) != word) return -1;
  trace.sample(io);
  if (!panelStore(io, p, kCtlStart, 1, e)) return -1;
  const int32_t latched = waitFlush(io, ctl, latch.flush ? kFlushIntf : UINT32_MAX, kEngineStopUs, trace);
  if (latched < 0 || io.rd(ctlReg(ctl, kCtlIntfActive)) != active || io.rd(ctlReg(ctl, kCtlIntfMaster)) != master) return -1;
  return latched;
}

// Both on again: the CTL's INTF flush first, then INTF1 and INTF2 with nothing in between; running and in lockstep. After a failed
// stop one engine may still run: INTF2 alone is started at INTF1's frame start (its line counter wrapping), so the halves stay in
// phase; INTF1 alone (INTF2 running) cannot be aligned that way and is reported.
// fullLatch: the restart flushes the whole pixel path the CTL drives (pixelLatch, read after the CTL reset), not only the INTFs, and
// waits after the enables until every bit latched; a path that does not latch is a failed wake (no backlight on a black panel).
constexpr uint32_t kPixelLatchUs = 60000;   // three 60 Hz frames: the first frame start latches the flush
template <class Io>
Engines startEngines(Io &io, const LivePath &p, const Fetch &fetch, Trace &trace, bool traceWakeHosts = false, bool fullLatch = false)
{
  Engines e;
  const unsigned ctl = unsigned(p.ctl);
  const uint32_t active = io.rd(ctlReg(ctl, kCtlIntfActive)), master = io.rd(ctlReg(ctl, kCtlIntfMaster));
  const bool handedOff = active == kDsiIntfSlave && master == 0;
  if ((!handedOff && (active != p.intfActive || master != p.intfMaster)) || io.rd(ctlReg(ctl, kCtlTop)) != p.ctlTop ||
      (io.rd(ctlReg(ctl, kCtlSwReset)) & 1u) || io.rd(ctlReg(ctl, kCtlFlush))) {
    e.why = "the shared CTL is not ready to restart";
    return e;
  }
  if (handedOff && (io.rd(intfReg(1, kIntfEn)) || io.rd(intfReg(2, kIntfEn)) || !resetPanelCtl(io, p, e, trace))) {
    e.why = "could not reset the stopped CTL for the bonded wake";
    return e;
  }
  trace.boundary(io, TraceStep::fetchOn);
  if (!programFetch(io, fetch, true, e)) {
    e.why = "could not restore programmable fetch";
    return e;
  }
  auto wr = [&](uint64_t pa, uint32_t v) {
    ++e.stores;
    if (!io.wr(pa, v)) ++e.refused;
  };
  if (fullLatch) {
    e.latch = pixelLatch(io, ctl);
    if (!e.latch.flush) {
      e.why = "the CTL names no mixer to latch (CTL_LAYER_ACTIVE)";
      return e;
    }
  }
  if (handedOff) {
    trace.boundary(io, TraceStep::routeOn);
    e.latchUs = submitPanelRoute(io, p, p.intfActive, p.intfMaster, e, trace, e.latch);
    if (e.latchUs < 0) {
      e.why = "the bonded wake route did not flush";
      return e;
    }
    if (traceWakeHosts) trace.hostBoundary(io, TraceStep::afterRoute);
  } else {
    if (e.latch.dscFlush) panelStore(io, p, kCtlDscFlush, e.latch.dscFlush, e);
    wr(ctlReg(ctl, kCtlIntfFlush), kIntfFlushDsi);
    wr(ctlReg(ctl, kCtlFlush), kFlushIntf | e.latch.flush);
    if (e.refused) {
      e.why = "the store guard refused the INTF wake flush";
      return e;
    }
  }
  trace.boundary(io, TraceStep::enable);
  const bool on1 = io.rd(intfReg(1, kIntfStatus)) & kIntfStatusOn, on2 = io.rd(intfReg(2, kIntfStatus)) & kIntfStatusOn;
  if ((!on1 && on2) || (handedOff && on1)) {
    e.why = "a timing engine is running outside the bonded wake sequence";
    return e;
  }
  const char *phase = nullptr;
  if (on1 && !on2) {
    const unsigned vt = p.link[0].vtotal ? p.link[0].vtotal : kVtotal120;
    const uint64_t alignTimeoutUs = 3ull * vt * kLineNs / 1000;
    trace.step = TraceStep::align;
    if (alignTimeoutUs > UINT32_MAX || !waitLines(io, 0, 2, vt, uint32_t(alignTimeoutUs), kLineNs, trace))
      phase = "INTF1's line counter did not wrap: INTF2 started out of phase";
    const uintptr_t irq = io.irqOff();
    wr(intfReg(2, kIntfEn), 1);
    io.irqRestore(irq);
    trace.sample(io);   // review-y12o 29a9ce72: record the line at the actual enable store
  } else if (!on1 && !on2) {
    const uintptr_t irq = io.irqOff();
    wr(intfReg(1, kIntfEn), 1);
    wr(intfReg(2, kIntfEn), 1);
    io.irqRestore(irq);
  } else {   // both still run (a stop that did not happen): cancel a pending EN = 0
    for (unsigned i = 1; i <= 2; ++i)
      if (!(io.rd(intfReg(i, kIntfEn)) & 1u)) wr(intfReg(i, kIntfEn), 1);
  }
  const uint64_t t0 = io.nowUs();
  trace.step = TraceStep::start;
  bool on = false;
  while (!on && io.nowUs() - t0 < kEngineStartUs) {
    on = true;
    for (unsigned i = 0; i < 2; ++i) {
      e.status[i] = io.rd(intfReg(i + 1, kIntfStatus));
      on &= (e.status[i] & kIntfStatusOn) != 0;
    }
    const PollRead a{intfReg(1, kIntfStatus), e.status[0]}, b{intfReg(2, kIntfStatus), e.status[1]};
    if (on) {
      e.us[0] = e.us[1] = int32_t(io.nowUs() - t0);
      trace.sample(io, a, b);
    } else {
      trace.pause(io, 1000, true, a, b);
    }
  }
  if (!handedOff) {
    trace.step = TraceStep::flush;
    e.latchUs = waitFlush(io, ctl, kFlushIntf, 60000, trace);
  }
  if (on && e.latch.flush) {   // the rest of the pixel path latches at the first frame start at the latest
    trace.step = TraceStep::pixelLatch;
    e.pixelUs = waitFlush(io, ctl, kFlushIntf | e.latch.flush, kPixelLatchUs, trace);
  }
  if (on) {
    trace.step = TraceStep::rate;
    e.rate = measureRate(io, 100, trace);
  }
  if (e.refused) e.why = "the store guard refused a store";
  else if (!on) e.why = "a timing engine did not report running within 50 ms";
  else if (e.latchUs < 0) e.why = "the INTF wake flush did not latch";
  else if (e.latch.flush && e.pixelUs < 0) e.why = "the pixel path (pipes, mixers, DSC) did not latch after the restart";
  else if (io.rd(intfReg(1, kIntfEn)) != 1 || io.rd(intfReg(2, kIntfEn)) != 1) e.why = "both INTF enable requests did not read back";
  else if (!e.rate.milliHz) e.why = "the frame counter did not move after the start";
  else if (!e.rate.lockstep) e.why = "INTF2 does not count INTF1's frames (the halves are out of step)";
  else if (phase) e.why = phase;
  else {
    e.ok = true;
    e.why = "ok";
  }
  return e;
}

// ----------------------------------------------------------------------------------------------------- off and on
struct Result {
  bool ok = false;
  const char *why = "";
  unsigned step = 0;         // the step reached (failed in, when !ok)
  bool restored = false;     // a failure undone: the panel shows again
  bool safeAwake = false;    // refusal before DCS reached either panel link
  bool scanoutRestored = false; // bonded video can run even if the panel did not accept wake
  bool enginesStopped = false;
  Fetch fetch;
  Sent dcs[2];               // the two commands of the sequence
  PowerRead power[2];        // wake with powerRead: DCS 0x0a before 0x11 and after 0x29 (observation)
  Sent videoDisplayOn;       // wake with videoDisplayOn: 0x29 again in video mode after the restart
  Replay replay;             // wake with replay: the on-command prefix after 0x11, before 0x29
  Sent pps;                  // wake with replay: the 128-byte PPS (DSI long packet 0x0A) after 0x29, before video
  uint32_t dsiBeforeReset[2] = {};
  Engines engines;
  uint64_t tUs[6] = {};      // when each step started (relative to the call)
  uint32_t stores = 0, refused = 0;
};

struct DsiHost {
  uint32_t ctrl, clocks;
};

template <class Io>
bool resetDsiHosts(Io &io, int ctl, const DsiHost (&saved)[2], Trace &trace)
{
  trace.boundary(io, TraceStep::dsiReset);
  if (io.rd(intfReg(1, kIntfEn)) || io.rd(intfReg(2, kIntfEn)) || !timingQuiescent(io)) return false;
  bool ok = true;
  for (unsigned l = 0; l < 2; ++l)
    ok &= io.wr(dsiReg(l, kDsiCtrl), saved[l].ctrl & ~kCtrlRun);
  for (unsigned l = 0; l < 2; ++l) {
    const uint32_t clocks = saved[l].clocks | kDsiResetClocks;
    ok &= io.wr(dsiReg(l, kDsiClkCtrl), clocks, ctl);
    ok &= io.rd(dsiReg(l, kDsiClkCtrl)) == clocks && io.rd(dsiReg(l, kDsiCtrl)) == (saved[l].ctrl & ~kCtrlRun);
  }
  if (ok) {
    for (unsigned l = 0; l < 2; ++l) {
      ok &= io.wr(dsiReg(l, kDsiSwReset), 1, ctl);
      io.delayUs(1);
      ok &= io.wr(dsiReg(l, kDsiSwReset), 0, ctl);
      ok &= io.rd(dsiReg(l, kDsiSwReset)) == 0;
      ok &= !(io.rd(dsiReg(l, kDsiStatus0)) & (kStatusDmaBusy | kStatusVideoBusy));
    }
  }
  for (unsigned l = 0; l < 2; ++l) {
    ok &= io.wr(dsiReg(l, kDsiClkCtrl), saved[l].clocks, ctl);
    ok &= io.rd(dsiReg(l, kDsiClkCtrl)) == saved[l].clocks;
  }
  trace.sample(io);
  return ok;
}

template <class Io>
bool setDsiMode(Io &io, const DsiHost (&saved)[2], bool commandOnly, bool videoOnly = false)
{
  bool ok = true;
  for (unsigned l = 0; l < 2; ++l) {
    const uint32_t ctrl = commandOnly ? (saved[l].ctrl & ~kCtrlVideo) | kCtrlCommand
                                      : saved[l].ctrl & ~(videoOnly ? kCtrlCommand : 0u);
    ok &= io.wr(dsiReg(l, kDsiCtrl), ctrl);
    ok &= io.rd(dsiReg(l, kDsiCtrl)) == ctrl;
  }
  return ok;
}

// Undo after a failed off: engines (if any stopped) on, sleep-out, display-on.
template <class Io>
void undoOff(Io &io, const LivePath &p, const Options &o, Result &r, bool sleeping, Trace &trace)
{
  trace.boundary(io, TraceStep::undo);
  if (r.step >= 3) {
    const Engines e = startEngines(io, p, r.fetch, trace, false, o.fullLatch);
    r.stores += e.stores;
    r.refused += e.refused;
    if (!e.ok) return;
    r.enginesStopped = false;
  }
  if (sleeping) {
    trace.boundary(io, TraceStep::sleepOut);
    const Sent s = sendDcs(io, kDcsSleepOut, o);
    if (!s.ok) return;
    io.sleepMs(o.sleepOutMs);
  }
  trace.boundary(io, TraceStep::displayOn);
  r.restored = sendDcs(io, kDcsDisplayOn, o).ok;
  if (r.restored) io.sleepMs(o.displayOnMs);
}

template <class Io>
Result panelOff(Io &io, const LivePath &p, const Options &o, TraceRing *ring = nullptr)
{
  Result r;
  Trace trace{ring, unsigned(p.ctl)};
  const uint64_t t0 = io.nowUs();
  auto finish = [&](const char *why) {
    r.why = why;
    trace.boundary(io, TraceStep::end);
    return r;
  };
  if (o.engines) {
    const unsigned ctl = unsigned(p.ctl);
    if (!p.ok || p.intfActive != kIntfFlushDsi || p.intfMaster != kDsiIntfMaster) {
      r.safeAwake = true;
      return finish("INTF1 is not the master of the validated two-link CTL");
    }
    trace.boundary(io, TraceStep::drain);
    Frames edge;
    if (waitFlush(io, ctl, UINT32_MAX, kEngineStopUs, trace) < 0 || !waitFrameEdge(io, kEngineStopUs, &edge, trace)) {
      r.safeAwake = true;
      return finish("the master did not drain a frame with no pending CTL flush");
    }
  }
  r.step = 1;
  r.tUs[0] = io.nowUs() - t0;
  trace.boundary(io, TraceStep::displayOff);
  r.dcs[0] = sendDcs(io, kDcsDisplayOff, o);
  trace.boundary(io, TraceStep::displayOffDone);
  if (!r.dcs[0].ok) {
    r.safeAwake = !r.dcs[0].stores ||
                  (r.dcs[0].waitedBlanking && r.dcs[0].done[0] && r.dcs[0].done[1] && !r.dcs[0].refused);
    return finish(r.dcs[0].why);
  }
  io.sleepMs(o.displayOffMs);
  r.step = 2;
  r.tUs[1] = io.nowUs() - t0;
  trace.boundary(io, TraceStep::sleepIn);
  r.dcs[1] = sendDcs(io, kDcsSleepIn, o);
  trace.boundary(io, TraceStep::sleepInDone);
  if (!r.dcs[1].ok) {
    if (!r.dcs[1].stores || (r.dcs[1].done[0] && r.dcs[1].done[1] && !r.dcs[1].refused))
      undoOff(io, p, o, r, !r.dcs[1].waitedBlanking && r.dcs[1].stores, trace);
    return finish(r.dcs[1].why);
  }
  io.sleepMs(o.sleepInMs);
  if (!o.engines) {
    r.ok = true;
    return finish("ok (DCS only: the timing engines keep running)");
  }
  r.step = 3;
  r.tUs[2] = io.nowUs() - t0;
  trace.boundary(io, TraceStep::stopMaster);
  for (unsigned i = 0; i < 2; ++i) {
    r.fetch.config[i] = io.rd(intfReg(i + 1, kIntfConfig));
    r.fetch.start[i] = io.rd(intfReg(i + 1, kIntfProgFetch));
  }
  r.engines.us[0] = stopEngine(io, 1, r.engines, trace);
  if (r.engines.us[0] < 0) {
    undoOff(io, p, o, r, true, trace);
    return finish(r.engines.refused ? "the store guard refused a store" : "the master did not stop both timing engines within 40 ms");
  }
  r.step = 4;
  r.tUs[3] = io.nowUs() - t0;
  if (!resetPanelCtl(io, p, r.engines, trace)) {
    undoOff(io, p, o, r, true, trace);
    return finish("could not reset the stopped CTL for the slave handoff");
  }
  trace.boundary(io, TraceStep::handoff);
  r.engines.latchUs = submitPanelRoute(io, p, kDsiIntfSlave, 0, r.engines, trace);
  if (r.engines.latchUs < 0) {
    undoOff(io, p, o, r, true, trace);
    return finish("the slave handoff did not flush");
  }
  trace.boundary(io, TraceStep::stopSlave);
  r.engines.us[1] = stopEngine(io, 2, r.engines, trace);
  if (r.engines.us[1] < 0 || io.rd(intfReg(1, kIntfEn)) != 0 || !timingQuiescent(io)) {
    undoOff(io, p, o, r, true, trace);
    return finish(r.engines.refused ? "the store guard refused a store" : "INTF2 did not quiesce after the handoff");
  }
  // Keep prefetch active for the last scanned frame. The wake flush latches
  // the restored configuration before the first complete frame is sent.
  r.step = 5;
  trace.boundary(io, TraceStep::fetchOff);
  if (!programFetch(io, r.fetch, false, r.engines)) {
    undoOff(io, p, o, r, true, trace);
    return finish("could not disable programmable fetch");
  }
  r.tUs[4] = io.nowUs() - t0;
  r.enginesStopped = true;
  r.ok = true;
  return finish("ok");
}

template <class Io>
Result panelOn(Io &io, const LivePath &p, const Options &o, bool enginesStopped, const Fetch &fetch, TraceRing *ring = nullptr)
{
  Result r;
  Trace trace{ring, unsigned(p.ctl)};
  const uint64_t t0 = io.nowUs();
  auto finish = [&](const char *why) {
    r.why = why;
    trace.boundary(io, TraceStep::end);
    return r;
  };
  r.step = 1;
  DsiHost saved[2] = {};
  if (enginesStopped) {
    if (!p.ok || p.intfActive != kIntfFlushDsi || p.intfMaster != kDsiIntfMaster)
      return finish("the saved bonded video path is unavailable");
    for (unsigned l = 0; l < 2; ++l) {
      saved[l] = {io.rd(dsiReg(l, kDsiCtrl)), io.rd(dsiReg(l, kDsiClkCtrl))};
      r.dsiBeforeReset[l] = io.rd(dsiReg(l, kDsiStatus0));
      if (saved[l].ctrl != p.link[l].dsiCtrl || saved[l].clocks == UINT32_MAX ||
          io.rd(dsiReg(l, kDsiTpgCtrl)) || (r.dsiBeforeReset[l] & kStatusDmaBusy))
        return finish("the retained DSI host configuration changed");
    }
    if (!resetDsiHosts(io, p.ctl, saved, trace))
      return finish("the stopped DSI hosts did not reset");
    if (!setDsiMode(io, saved, true)) {
      if (setDsiMode(io, saved, false)) {
        r.engines = startEngines(io, p, fetch, trace);
        r.scanoutRestored = r.engines.ok;
      }
      return finish("the DSI hosts did not enter the stopped command window");
    }
  }

  // The panel's own answer (powerRead): a read that does not finish owns DSI0's FIFO; the stopped hosts' reset takes it back and the
  // wake goes on (the read is an observation, never a gate of the wake).
  bool readClean = true;
  auto powerRead = [&](PowerRead &out) {
    trace.boundary(io, TraceStep::powerRead);
    out = readPowerMode(io, p.ctl, o);
    if (!out.hung) return;
    bool clean = resetDsiHosts(io, p.ctl, saved, trace);
    if (clean) {
      auto wr = [&](uint64_t addr, uint32_t value) { clean &= io.wr(addr, value); };
      restoreDcsLink(io, 0, out.last.before[0], false, wr);
      clean = clean && setDsiMode(io, saved, true);
    }
    readClean &= clean;
  };
  if (enginesStopped && o.powerRead) powerRead(r.power[0]);
  if (!readClean) return finish("the DSI hosts did not come back after an unfinished power-mode read");

  // The M5 grey wake replay (bit 4): the panel's on-command prefix BEFORE 0x11, the order every reference sends it in
  // (piano_init_sequence, the stock DT block qcom,mdss_dsi_p81_35_02_0b_dualdsi_dsc_vid, the loader's DSIInitSequence,
  // our own table header; M5-GREY2.md) — everything the IC's own configuration consists of that Sleep In wipes (vendor
  // pages, page-10 DSC enable, rate group): the IC samples that configuration at sleep-out, so pages written after 0x11
  // land after the sample and the decoder stays off (the grey). In the stopped command window when the engines stopped,
  // else in the front porch as the wake's own DCS. A replay that stops short leaves the PPS out too: the panel would
  // keep a half-loaded configuration.
  if (o.replay) {
    trace.boundary(io, TraceStep::onCommand);
    r.replay = sendOnCommand(io, o, enginesStopped);
    if (!r.replay.ok() && enginesStopped && r.replay.fail.stores) {
      // A hung record owns its FIFO: the stopped hosts' reset takes it back, as for a hung wake DCS.
      bool clean = resetDsiHosts(io, p.ctl, saved, trace);
      if (clean) {
        auto wr = [&](uint64_t addr, uint32_t value) { clean &= io.wr(addr, value); };
        for (unsigned l = 0; l < 2; ++l) restoreDcsLink(io, l, r.replay.fail.before[l], false, wr);
        clean = clean && setDsiMode(io, saved, true);
      }
      if (!clean) return finish("the DSI hosts did not come back after a replay record");
    }
  }

  r.step = 2;
  r.tUs[1] = io.nowUs() - t0;
  trace.boundary(io, TraceStep::sleepOut);
  r.dcs[0] = sendDcs(io, kDcsSleepOut, o, enginesStopped);
  if (r.dcs[0].ok) {
    io.sleepMs(o.sleepOutMs);
    r.step = 3;
    r.tUs[2] = io.nowUs() - t0;
    trace.boundary(io, TraceStep::displayOn);
    r.dcs[1] = sendDcs(io, kDcsDisplayOn, o, enginesStopped);
    if (r.dcs[1].ok) {
      if (enginesStopped) trace.hostBoundary(io, TraceStep::after29);
      io.sleepMs(o.displayOnMs);
      if (enginesStopped && o.powerRead) powerRead(r.power[1]);
    }
  }
  const Sent &last = r.dcs[r.step - 2];
  r.tUs[3] = io.nowUs() - t0;
  // The PPS (replay, bit 4): the 128-byte picture parameter set after 0x29 + 10 ms and before video timing, on both
  // links, while the panel is awake and — with the engines stopped — the hosts are still in the stopped command
  // window: the decoder configuration Sleep In wipes and the boot stages send once at boot (M5-GREY.md). A hung
  // packet is taken back by the stopped hosts' reset; the wake then stands without the PPS and reports it.
  if (last.ok && o.replay && r.replay.ok()) {
    trace.boundary(io, TraceStep::ppsDone);
    const dsc::Pps pps = dsc::pack();
    r.pps = sendPacket(io, ppsPacket(pps.b), kDsiPps, o, enginesStopped);
    if (!r.pps.ok && r.pps.stores && enginesStopped) {
      bool ppsClean = resetDsiHosts(io, p.ctl, saved, trace);
      if (ppsClean) {
        auto wr = [&](uint64_t addr, uint32_t value) { ppsClean &= io.wr(addr, value); };
        for (unsigned l = 0; l < 2; ++l) restoreDcsLink(io, l, r.pps.before[l], false, wr);
      }
      if (!ppsClean) return finish("the DSI hosts did not come back after the PPS");
    }
  }
  if (enginesStopped) {
    // An unfinished transfer owns its FIFO. Abort it before restoring the DMA words and re-enabling video.
    bool clean = true;
    if (!last.ok && last.stores) {
      clean = resetDsiHosts(io, p.ctl, saved, trace);
      if (clean) {
        auto wr = [&](uint64_t addr, uint32_t value) { clean &= io.wr(addr, value); };
        for (unsigned l = 0; l < 2; ++l)
          restoreDcsLink(io, l, last.before[l], false, wr);
      }
    }
    if (!clean || !readClean || !setDsiMode(io, saved, false, last.ok && o.videoOnly))
      return finish("could not restore the DSI hosts after wake DCS");
    if (last.ok) trace.hostBoundary(io, TraceStep::afterMode);
    r.engines = startEngines(io, p, fetch, trace, last.ok, o.fullLatch);
    r.scanoutRestored = r.engines.ok;
    if (!r.engines.ok && last.ok) {
      r.step = 4;
      return finish(r.engines.why);
    }
    if (last.ok) trace.hostBoundary(io, TraceStep::afterEnable);
    // videoDisplayOn: the display-on command once more through the video-mode transfer that lit y12o's rollback (front porch, both
    // links); 0x29 on a panel that is already on changes nothing. Its failure is reported, the wake stands.
    if (last.ok && r.engines.ok && o.videoDisplayOn) {
      trace.boundary(io, TraceStep::displayOn);
      r.videoDisplayOn = sendDcs(io, kDcsDisplayOn, o, false);
    }
  }
  if (!last.ok) return finish(last.why);
  r.scanoutRestored = true;
  r.ok = true;
  return finish("ok");
}

}  // namespace panel
}  // namespace pianodpu
