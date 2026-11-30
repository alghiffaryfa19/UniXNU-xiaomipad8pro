// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef PIANO_CHARGE_PUMP_MCA_H
#define PIANO_CHARGE_PUMP_MCA_H

#include "ChargeContract.h"
#include "ChargePumpSession.h"
#include "PianoBoardTemps.h"
#include "PianoMca.h"

namespace pianopower {

// A completed MCA cycle supplies capability and readback. The codec serializes writes
// between cycles, so a cycle after the ACK measures the setting made by that write.
struct CpMcaObservation {
  static constexpr uint64_t kFreshMs = 8000;
  uint64_t busMs = 0, sampledMs = 0, attachMs = 0;

  static bool boardFresh(const piano_board_temps &board, bool ok, uint32_t boardAge, unsigned i, bool mca)
  {
    if (!ok || i >= PIANO_BOARD_TEMP_COUNT || !(board.valid & (1u << i))) return false;
    if (mca && board.state != PIANO_BOARD_TEMPS_RUNNING) return false;
    const uint32_t maxAge = mca && board.period_ms >= 1000u && board.period_ms <= 10000u ?
                            board.period_ms + 2500u : 1500u;
    return uint64_t(board.age_ms[i]) + boardAge <= maxAge;
  }
  uint32_t cycle = 0, link = 0;
  uint32_t pdo[7][3] = {};
  unsigned count = 0;
  int32_t busMv = 0, iclMa = -1, buckMa = -1;
  bool verified = false;
  bool ready = false;

  void capture(const PianoMca &m, uint64_t now, uint64_t attach, uint64_t busReadMs)
  {
    cycle = m.cycles;
    link = m.links;
    attachMs = attach;
    sampledMs = now;
    busMs = piano_mca_has(&m, McaBusVoltage) ? busReadMs : 0;
    busMv = m.value[McaBusVoltage] / 1000;
    iclMa = piano_mca_has(&m, McaIcl) ? m.value[McaIcl] : -1;
    buckMa = piano_mca_has(&m, McaBusCurrent) ? m.value[McaBusCurrent] / 1000 : -1;
    verified = piano_mca_has(&m, McaPdVerified) && m.value[McaPdVerified] == 1;
    ready = piano_mca_has(&m, McaPdState) && m.value[McaPdState] == 2 &&
            piano_mca_has(&m, McaPdos) && m.pdos && piano_mca_has(&m, McaVerify) && !m.value[McaVerify];
    count = ready && m.pdos <= 7 ? m.pdos : 0;
    for (unsigned i = 0; i < count; ++i)
      for (unsigned j = 0; j < 3; ++j) pdo[i][j] = m.pdo[i][j];
  }

  bool current(const PianoCpSys &sys, uint32_t links, uint64_t attach) const
  {
    return (sys.attached || sys.physical_sink) && link == links && attachMs == attach && sampledMs &&
           sys.now_ms >= sampledMs && sys.now_ms - sampledMs <= kFreshMs;
  }

  bool covers(uint32_t mv, uint32_t ma) const
  {
    for (unsigned i = 0; i < count; ++i)
      if (pdo[i][0] < pdo[i][1] && mv >= pdo[i][0] && mv <= pdo[i][1] && ma <= pdo[i][2]) return true;
    return false;
  }

  void fill(PianoCpSys &sys, const PianoChargeContract &contract, const PianoCpState &state,
            bool authCurrent, bool observationCurrent, bool fast = false, bool from9 = false) const
  {
    if (!observationCurrent || !ready || (!authCurrent && !fast)) return;
    const bool blocked = contract.notify_pending || contract.connector_event ||
                         !piano_contract_status_fresh(&contract, sys.now_ms);
    const bool sink = contract.status_valid && contract.connected && contract.sink && contract.pd;
    const bool unmapped = piano_contract_unmapped_object(&contract) != 0;
    const bool freshBus = busMs && sys.now_ms >= busMs && sys.now_ms - busMs <= kFreshMs;
    const bool entering = !state.mca_authority;
    const bool mapped = fast && sys.contract_valid;
    if (entering && (blocked || !sink || (!mapped && !(authCurrent && unmapped)) || !freshBus ||
        (from9 ? (!mapped || busMv < 8000 || busMv > 9600) : (busMv < 4500 || busMv >= 6000)))) return;
    if (!entering && !blocked && (!sink || (!authCurrent && !mapped && !state.mca_authority))) return;

    const uint32_t start = piano_cp_start_mv(sys.vbat_max_mv);
    const uint32_t low = state.req_word && !entering ? state.req_mv : start;
    const uint32_t floor = fast ? PIANO_CPS_MCA_APDO_MIN_MA : PIANO_CPS_APDO_MIN_MA;
    const uint32_t high = state.req_word && !entering ? state.req_mv : start + (fast ? 0 : PIANO_CPS_APDO_HEADROOM_MV);
    const uint32_t minMa = state.req_word && !entering && state.req_ma > floor ? state.req_ma : floor;
    if (!low || high > PIANO_CPS_REQ_MAX_MV) return;
    for (unsigned i = 0; i < count; ++i) {
      const uint32_t lo = pdo[i][0], hi = pdo[i][1];
      const uint32_t cap = authCurrent && verified ? PIANO_CP_BUDGET_VERIFIED_MA : PIANO_CP_BUDGET_STANDARD_MA;
      const uint32_t ma = pdo[i][2] < cap ? pdo[i][2] : cap;
      const uint32_t capped = hi < PIANO_CPS_REQ_MAX_MV ? hi : PIANO_CPS_REQ_MAX_MV;
      if (lo < 3300 || lo >= hi || hi > 21000 || lo > low || capped < high || ma < minMa ||
          ma > PIANO_CP_BUDGET_VERIFIED_MA) continue;
      if (sys.mca_ready && (fast ? (ma < sys.apdo_ma || (ma == sys.apdo_ma && capped <= sys.apdo_max_mv)) :
                                           (capped < sys.apdo_max_mv || (capped == sys.apdo_max_mv && ma <= sys.apdo_ma)))) continue;
      sys.mca_ready = 1;
      sys.src_kind = PIANO_CPS_SRC_PPS;
      sys.apdo_min_mv = lo;
      sys.apdo_max_mv = capped;
      sys.apdo_ma = ma;
    }
    sys.mca_entry = entering && sys.mca_ready;
    sys.mca_blocked = blocked;
    sys.bus_valid = freshBus;
    sys.vbus_mv = busMv;
    sys.pps_bus_ms = freshBus ? busMs : 0;
  }
};

// An ACK is specific to one transmitted write. Even an identical renewal word
// needs a new sequence and a completed readback cycle.
struct CpMcaPpsAck {
  uint32_t link = 0, attach = 0, sequence = 0, cycle = 0, word = 0;
  uint64_t atMs = 0;
  uint32_t lastLink = 0, lastAttach = 0, lastCycle = 0, lastWord = 0;
  uint64_t lastAtMs = 0;

  void queued(uint32_t links, uint32_t attachment, uint32_t value)
  {
    const bool keepLast = lastAtMs && lastLink == links && lastAttach == attachment;
    const uint32_t ll = keepLast ? lastLink : 0, la = keepLast ? lastAttach : 0,
                   lc = keepLast ? lastCycle : 0, lw = keepLast ? lastWord : 0;
    const uint64_t lt = keepLast ? lastAtMs : 0;
    *this = {};
    link = links;
    attach = attachment;
    word = value;
    lastLink = ll;
    lastAttach = la;
    lastCycle = lc;
    lastWord = lw;
    lastAtMs = lt;
  }

  bool matches(const PianoMca &m) const
  {
    return sequence && sequence == m.seq && link == m.links &&
           m.last_property == PIANO_MCA_PPS && m.last_value == word;
  }

  void acknowledge(const PianoMca &m, uint64_t now)
  {
    if (!matches(m) || m.last_result) return;
    cycle = m.cycles;
    atMs = now;
    lastLink = link;
    lastAttach = attach;
    lastCycle = cycle;
    lastWord = word;
    lastAtMs = now;
  }

  void fill(PianoCpSys &sys, const CpMcaObservation &observation, uint32_t attachment) const
  {
    sys.pps_taken_word = 0;
    sys.pps_ack_ms = 0;
    if (atMs && observation.link == link && attachment == attach && observation.cycle != cycle &&
        observation.busMs >= atMs) {
      sys.pps_taken_word = word;
      sys.pps_ack_ms = atMs;
      return;
    }
    if (lastAtMs && observation.link == lastLink && attachment == lastAttach && observation.cycle != lastCycle &&
        observation.busMs >= lastAtMs) {
      sys.pps_taken_word = lastWord;
      sys.pps_ack_ms = lastAtMs;
    }
  }
};

// The send-time verdict for one of the session's own words (PianoPower's filterCpWrites). 2026-12-01 (chgfast round 2, live-0040):
// the silent drop at the >5000 mA clause left the pump start-failing every ~13 s with the buck input at 0 and no note at all.
// Every refusal now names its false term; a PPS word above the 5000 mA standard budget whose ONLY failing term is the send-time
// auth is sent CLAMPED to 5000 mA (the 11-28 Run 5 word this adapter and cable took: 7960 mV / 5000 mA, set-start -> enabling
// in 0.75 s), never dropped in silence. A genuine held/safe/mcaSafe refusal still drops.
struct CpWordVerdict {
  uint32_t word = 0;        // the word to queue: the input, or the 5000 mA clamp
  bool send = false;
  bool clamped = false;
  char why[80] = {};        // a drop's false term: "held", "safe(...)" (the false sub-terms), "mcaSafe"; empty when sent
};

inline CpWordVerdict cp_word_gate(bool pps, uint32_t value, uint32_t reqMa, bool held, bool running, bool arm,
                                  bool adminStop, bool pause, bool safetyStop, bool healthHold, bool alerts, bool handover,
                                  bool shutdown, bool busOk, bool chgEn, bool lpdOk, bool mippsQuiet, bool mcaSafe,
                                  bool verified)
{
  CpWordVerdict v;
  v.word = value;
  auto put = [&v](const char *s) {
    unsigned n = 0;
    while (v.why[n]) ++n;
    if (n && n + 1 < sizeof v.why) v.why[n++] = ',';
    while (*s && n + 1 < sizeof v.why) v.why[n++] = *s++;
    v.why[n] = 0;
  };
  if (!held) {
    put("held");
    return v;
  }
  const struct { bool ok; const char *name; } safeTerms[] = {
    {running, "running"}, {arm, "cp-arm"}, {!adminStop, "admin-stop"}, {!pause, "pause"}, {!safetyStop, "safety-stop"},
    {!healthHold, "health-hold"}, {!alerts, "alerts"}, {!handover, "handover"}, {!shutdown, "shutdown"},
    {busOk, "bus>=4v"}, {chgEn, "charge-enable"}, {lpdOk, "lpd"}, {mippsQuiet, "mipps-quiet"},
  };
  for (const auto &t : safeTerms)
    if (!t.ok) put(t.name);
  if (v.why[0]) {   // safe=0: the false sub-terms, wrapped as safe(...)
    char inner[sizeof v.why] = {};
    for (unsigned i = 0; i < sizeof inner && v.why[i]; ++i) inner[i] = v.why[i];
    unsigned n = 0;
    v.why[n++] = 's'; v.why[n++] = 'a'; v.why[n++] = 'f'; v.why[n++] = 'e'; v.why[n++] = '(';
    for (unsigned i = 0; inner[i] && n + 1 < sizeof v.why; ++i) v.why[n++] = inner[i];
    if (n + 1 < sizeof v.why) v.why[n++] = ')';
    v.why[n] = 0;
    return v;
  }
  if (!mcaSafe) {
    put("mcaSafe");
    return v;
  }
  if (pps && reqMa > PIANO_CP_BUDGET_STANDARD_MA && !verified && (value & 0xffffu) * 50u > PIANO_CP_BUDGET_STANDARD_MA) {
    v.word = (value & 0xffff0000u) | (PIANO_CP_BUDGET_STANDARD_MA / 50u);
    v.send = true;
    v.clamped = true;
    return v;
  }
  v.send = true;
  return v;
}

// chgalign B2 (2026-12-01, round 3 item 2): the verified budget above the 5000 mA standard exists only on a PD_VERIFIED
// re-read from the firmware COMPLETED AFTER this session's start. The start (EV_START) re-arms the codec list and with it
// invalidates the cache the pre-start reads had filled; the observation (the last completed cycle) counts only once its
// sample is newer than the start, and only while it stays current on this attachment/service (8 s). Ubuntu re-reads
// PD_VERIFIED before every budget above 5 A (xiaomi_mca.c:4509-4528); a re-read that answers 0 ends the session
// (stop_reason's auth-lost), one that goes absent just drops the budget back and the renewal steps the word to 5000 mA.
inline bool cp_post_start_verified(uint64_t startMs, const CpMcaObservation &o, const PianoCpSys &sys, uint32_t links,
                                   uint64_t attach)
{
  return startMs && o.sampledMs > startMs && o.verified && o.current(sys, links, attach);
}

}  // namespace pianopower
#endif
