// SPDX-License-Identifier: BSD-2-Clause-Patent
// G3 (c17.5 charging coexistence, ANALYSIS.md §4/P7): the daily charging stack (piano-power-cp=1 + piano-power-mipps=1,
// cp-mca, the 80/75 health hold) around a reverse-VBUS source loan. The pump session stands down with the clean
// PIANO_CPS_EXIT_LOAN (never a fault strike, never a latch, no fault-retry delay), refuses to restart while the loan
// is live, and re-arms on its own once the loan is gone — with the 80% hold intact throughout.
//   c++ -std=c++20 -Wall -Wextra -Werror -I.. loan_settle_host.cpp ChargePumpSession.o -o loan_settle_host
#include "ChargePumpSession.h"
#include <algorithm>
#include <cstdio>
#include <cstring>

static unsigned checks, failures;
#define CHECK(x, ...) do { ++checks; if (!(x)) { ++failures; std::printf("FAIL line %u: %s\n", __LINE__, #x); } } while (0)

// The worker + pump + source model (the shape of cp_session_host.cpp's Bench, pared down to the loan cycle).
struct Bench {
  PianoCpConfig c{};
  PianoCpSys y{};
  piano_cp_in d{};
  PianoCpState s{};
  PianoCpPlan p{};
  uint64_t now = 1000000;
  uint32_t lastReqMv = 0;

  Bench() {
    piano_cp_config_default(&c);
    piano_cp_init(&s);
    c.mca = 1;      // the daily governed profile: piano-power-cp-mca=1
    c.mipps = 1;    // and piano-power-mipps=1 (the keys loaded: the session waits for d.mipps_done)
    healthy();
  }
  void healthy() {
    std::memset(&y, 0, sizeof y);
    y.attach_seq = 1; y.attached = 1; y.awake = 1;
    y.src_kind = PIANO_CPS_SRC_PPS; y.apdo_min_mv = 3300; y.apdo_max_mv = 11000; y.apdo_ma = 5000;
    y.contract_valid = 1; y.contract_pps = 0; y.contract_mv = 9000; y.contract_ma = 1600;
    y.bus_valid = 1; y.vbus_mv = 9000; y.ibus_ma = 1500;
    y.buck_icl_set_ma = 1600; y.buck_fcc_set_ma = 3000;
    y.gauges_valid = 1; y.cells_valid = 1; y.soc_pct = 40;
    y.vbat_max_mv = 3900; y.vbat_min_mv = 3890; y.ibat_a_ma = 600; y.ibat_b_ma = 600;
    y.t_cool_dc = 250; y.t_warm_dc = 260; y.conn_valid = 1; y.t_conn_dc = 300;
    std::memset(&d, 0, sizeof d);
    d.armed = 1; d.present = 1; d.mipps_done = 1; d.mipps_verified = 1;
    d.source_budget_ma = 5000; d.ctrl2_valid = 1; d.stat_valid = 1;   // the mca path's live-safety reads
  }
  // the pump carries ~7 mA per mV above 2 x VBAT + 280 mV on the bus
  void model() {
    if (d.switching) {
      const int32_t bus = lastReqMv ? (int32_t)lastReqMv - 60 : y.vbus_mv;
      int32_t ibus = 7 * (bus - (2 * y.vbat_max_mv + 280));
      if (ibus < 0) ibus = 0;
      d.adc.valid = (1u << PIANO_CP_ADC_IBUS) | (1u << PIANO_CP_ADC_VBUS) | (1u << PIANO_CP_ADC_TDIE) | (1u << PIANO_CP_ADC_VBAT);
      d.adc.ibus_ma = ibus; d.adc.vbus_mv = bus; d.adc.vbat_mv = y.vbat_max_mv;
      if (!d.adc.tdie_dc) d.adc.tdie_dc = 600;
      y.ibat_a_ma = y.ibat_b_ma = ibus * 95 / 100;
    }
  }
  void run() {
    y.now_ms = now;
    model();
    piano_cp_decide(&c, &y, &d, &s, &p);
    d.faults = 0;
    if (p.out.action == PIANO_CP_ACT_START) { d.switching = 1; d.busocp_ma = p.out.busocp_ma; }
    if (p.out.action == PIANO_CP_ACT_SET_BUSOCP) d.busocp_ma = p.out.busocp_ma;
    if (p.out.action == PIANO_CP_ACT_STOP) { d.switching = 0; d.stop_proven = 1; }   // the mca path's stop proof
    if (p.out.req_valid & PIANO_CP_REQ_PPS) {
      CHECK(piano_cp_write_allowed(&c, PIANO_CHG_PPS, p.pps_word, 4));
      y.pps_taken_word = p.pps_word; lastReqMv = p.out.pps_mv;
      y.contract_valid = 1; y.contract_pps = 1; y.contract_mv = p.out.pps_mv; y.contract_ma = p.out.pps_ma;
      y.vbus_mv = (int32_t)p.out.pps_mv - 60;
      y.pps_ack_ms = now; y.pps_bus_ms = now;
    }
    if (p.out.req_valid & PIANO_CP_REQ_BUCK) {
      y.buck_icl_set_ma = std::min<uint32_t>(y.buck_icl_set_ma, p.out.buck_icl_ma);
      y.buck_fcc_set_ma = std::min<uint32_t>(y.buck_fcc_set_ma, p.out.buck_fcc_ma);
      if (y.buck_icl_set_ma <= 500 && y.buck_fcc_set_ma && y.buck_fcc_set_ma <= 500) y.buck_readback = 1;   // the mca path's readback
    }
  }
  void tick(uint64_t ms) { now += ms; run(); }
  bool until(uint8_t state, uint64_t ms = 40000) {
    for (uint64_t t = 0; t < ms; t += 100) { tick(100); if (s.state == state) return true; }
    return false;
  }
  bool toCC() { run(); return until(PIANO_CPS_CC); }
};

// (a) daily CP+MiPPS charging -> the loan is admitted -> a clean stand-down -> restore.
static void loanStandDown()
{
  Bench b;
  CHECK(b.toCC(), "the daily session charges (PPS pump, MiPPS done)");
  CHECK(b.p.owns_volt && !b.s.faults_this_attach);
  // the connector arbiter admits a reverse-VBUS source loan: charging stands down, settled off, no fault
  b.y.source_loan = 1;
  b.tick(100);
  CHECK((b.p.events & PIANO_CPS_EV_EXIT) && b.s.exit_reason == PIANO_CPS_EXIT_LOAN, "the loan exit is the clean LOAN");
  CHECK(b.s.state == PIANO_CPS_STOPPING && b.p.out.action == PIANO_CP_ACT_STOP, "the pump stops first");
  CHECK(!(b.p.events & PIANO_CPS_EV_LATCHED) && !b.s.faults_this_attach, "never a fault strike or a latch");
  b.tick(600);   // the stop proof + the 500 ms guard
  CHECK(b.s.state == PIANO_CPS_IDLE && !b.d.switching, "CHG_EN proven clear: the session is over");
  CHECK(b.p.handback && b.p.handback_prop == PIANO_CHG_PPS, "the raised word goes back to the buck's barrier");
  CHECK(b.s.retry_ms <= b.now, "no fault-retry delay: charging may re-arm at once after the loan");
  // while the loan is live: no restart, though every other start gate is healthy
  b.tick(1000);
  CHECK(b.s.state == PIANO_CPS_IDLE);
  CHECK(piano_cp_may_start(&b.c, &b.y, &b.d, &b.s) == 0, "no pump start while the source loan is admitted");
  // the loan is gone (detach, or the charger/Mac is back): charging re-arms without a reboot
  b.y.source_loan = 0;
  CHECK(b.until(PIANO_CPS_CC), "charging re-arms on its own after the loan");
  CHECK(!b.s.faults_this_attach);
}

// (a) the daily-conflict regression: repeated loans in one attach must never latch the pump (the old
// EXIT_SAFETY path latched it at 3 strikes, killing daily CP after a few host loans until replug).
static void loanNeverLatches()
{
  Bench b;
  for (unsigned round = 0; round < 6; ++round) {
    CHECK(b.toCC(), "round %u: charging", round);
    b.y.source_loan = 1;
    b.tick(100);
    CHECK(b.s.exit_reason == PIANO_CPS_EXIT_LOAN, "round %u: the loan exit", round);
    b.tick(600);
    CHECK(b.s.state == PIANO_CPS_IDLE && !b.s.faults_this_attach && b.s.state != PIANO_CPS_LATCHED,
          "round %u: no strike, no latch", round);
    b.tick(1000);
    CHECK(piano_cp_may_start(&b.c, &b.y, &b.d, &b.s) == 0, "round %u: still no start under the loan", round);
    b.y.source_loan = 0;
  }
  CHECK(b.toCC(), "charging still re-arms after six loans on one attach");
  CHECK(!b.s.faults_this_attach);
}

// (a) the loan wins over a MiPPS drain and over the safety prohibit (it is not a fault), and the 80% health
// hold stays in force around loans: it ends a session by itself and keeps refusing a restart afterwards.
static void loanVsCleanupAndHealth()
{
  {
    Bench b;
    CHECK(b.toCC());
    b.y.source_loan = 1;
    b.y.mipps_cleanup_pending = 1;   // MiPPS is writing its 0x21002 = 0 cleanup as the loan arrives
    b.y.safety_stop = 1;
    b.tick(100);
    CHECK(b.s.exit_reason == PIANO_CPS_EXIT_LOAN, "the loan exit wins while MiPPS drains (not CONTRACT, not SAFETY)");
    b.tick(600);
    CHECK(b.s.state == PIANO_CPS_IDLE && !b.s.faults_this_attach);
  }
  {
    Bench b;
    CHECK(b.toCC());
    b.y.health_hold = 1;   // the SMC 80% stop is in force (reached by charging, not by the loan)
    b.tick(100);
    CHECK(b.s.exit_reason == PIANO_CPS_EXIT_HEALTH, "the health hold ends a charging session by itself");
    b.tick(700);
    CHECK(b.s.state == PIANO_CPS_IDLE);
    CHECK(piano_cp_may_start(&b.c, &b.y, &b.d, &b.s) == 0, "the hold refuses a restart");
    // a loan arriving while the hold ends a running session: the loan exit wins (clean), and the hold still refuses afterwards
    b.y.health_hold = 0;
    CHECK(b.until(PIANO_CPS_CC), "charging again");
    b.y.health_hold = 1;
    b.y.source_loan = 1;
    b.tick(100);
    CHECK(b.s.exit_reason == PIANO_CPS_EXIT_LOAN, "the loan exit wins over the hold (a loan is not a fault)");
    CHECK(!b.s.faults_this_attach);
    b.tick(600);
    CHECK(b.s.state == PIANO_CPS_IDLE);
    b.y.source_loan = 0;
    b.tick(600);
    CHECK(b.s.state == PIANO_CPS_IDLE);
    CHECK(piano_cp_may_start(&b.c, &b.y, &b.d, &b.s) == 0, "the 80% hold is intact after the loan (never lifted)");
  }
  // an idle session under a loan never starts; the moment it lifts, the normal start gates decide again
  {
    Bench b;
    b.y.source_loan = 1;
    b.run();
    bool started = false;
    for (int i = 0; i < 300; ++i) { b.tick(100); if (b.s.state != PIANO_CPS_IDLE && b.s.state != PIANO_CPS_LATCHED) started = true; }
    CHECK(!started, "no session under the loan");
    CHECK(piano_cp_may_start(&b.c, &b.y, &b.d, &b.s) == 0);
    b.y.source_loan = 0;
    CHECK(b.until(PIANO_CPS_BUCK_HOLD, 12000), "the loan lifted: the normal start path runs");
  }
}

// (b) weekly review 2026-12-02 #1: a genuine hardware fault in the same decision as a loan is evaluated before
// the clean LOAN exit, so finish() records the fault strike, the terminal latch and the fault retry delay — the
// driver faults are consumed through takeFaults() either way, and an unconditional loan exit would swallow them.
// A loan-only shutdown (no fault present) stays completely strike-free (loanStandDown above).
static void loanNeverMasksFaults()
{
  // the watchdog: KICK_LATE with the loan live, a one-fault latch -> WATCHDOG, strike, latch (not a clean LOAN)
  {
    Bench b;
    b.c.latch_faults = 1;   // one fault exit ends the pump for this attach
    CHECK(b.toCC(), "the session charges");
    b.y.source_loan = 1;
    b.d.faults = PIANO_CP_FAULT_KICK_LATE;
    b.tick(100);
    CHECK(b.s.exit_reason == PIANO_CPS_EXIT_WATCHDOG, "the loan does not mask the watchdog");
    CHECK(b.s.state == PIANO_CPS_STOPPING && b.p.out.action == PIANO_CP_ACT_STOP, "the pump stops first");
    b.tick(600);   // the stop proof + the 500 ms guard: finish() strikes and latches
    CHECK(b.s.faults_this_attach == 1, "the fault strike is recorded");
    CHECK((b.p.events & PIANO_CPS_EV_LATCHED) && b.s.state == PIANO_CPS_LATCHED, "the terminal latch is recorded");
  }
  // the daily profile's own latch (LATCH_MCA_DEFAULT: 5 strikes/attach): every loan+fault round strikes; the
  // fifth latches; the fault retry delay is in force (not the loan's 0), and a plain loan in between never adds one
  {
    Bench b;
    CHECK(b.toCC());
    for (unsigned round = 0; round < 5; ++round) {
      b.y.source_loan = 1;
      b.d.faults = PIANO_CP_FAULT_KICK_LATE;
      b.tick(100);
      CHECK(b.s.exit_reason == PIANO_CPS_EXIT_WATCHDOG, "round %u: the watchdog wins over the loan", round);
      b.tick(600);   // the stop proof + the guard: finish() strikes
      CHECK(b.s.faults_this_attach == round + 1, "round %u: the strike is recorded", round);
      if (round < 4) {
        CHECK(b.s.state == PIANO_CPS_IDLE && b.s.retry_ms > b.now, "round %u: the fault retry delay is in force", round);
        b.y.source_loan = 0;
        CHECK(b.until(PIANO_CPS_CC), "round %u: charging re-arms after its fault retry", round);
      } else {
        CHECK((b.p.events & PIANO_CPS_EV_LATCHED) && b.s.state == PIANO_CPS_LATCHED, "the fifth strike latches");
      }
    }
    // once latched, a further loan-only poll changes nothing (the session is over for this attach)
    b.y.source_loan = 1;
    b.tick(100);
    CHECK(b.s.state == PIANO_CPS_LATCHED && b.s.faults_this_attach == 5);
  }
  // cell OCP: the gauges' absolute limit with the loan live -> CELL_OCP, not LOAN (decided directly: the bench's
  // bus model would overwrite the pack currents on its own)
  {
    Bench b;
    CHECK(b.toCC());
    b.y.source_loan = 1;
    b.y.ibat_a_ma = b.y.ibat_b_ma = PIANO_CPS_CELL_OCP_MA;
    b.y.now_ms = b.now;
    piano_cp_decide(&b.c, &b.y, &b.d, &b.s, &b.p);
    CHECK(b.s.exit_reason == PIANO_CPS_EXIT_CELL_OCP, "the loan does not mask the cell overcurrent");
    if (b.p.out.action == PIANO_CP_ACT_STOP) { b.d.switching = 0; b.d.stop_proven = 1; }
    b.tick(600);   // the stop proof + the guard: the strike is recorded
    CHECK(b.s.faults_this_attach == 1 && b.s.state != PIANO_CPS_LATCHED, "the strike, not yet the latch (1 of 5)");
    CHECK(b.s.retry_ms > b.now, "the fault retry delay is in force");
  }
  // bus high: the pump's own VBUS above 2 x VBAT + 2000 with the loan live -> BUS_HIGH, not LOAN
  {
    Bench b;
    CHECK(b.toCC());
    b.y.source_loan = 1;
    b.d.adc.valid |= 1u << PIANO_CP_ADC_VBUS;
    b.d.adc.vbus_mv = 2 * b.y.vbat_max_mv + 2000 + 1;
    b.y.now_ms = b.now;
    piano_cp_decide(&b.c, &b.y, &b.d, &b.s, &b.p);
    CHECK(b.s.exit_reason == PIANO_CPS_EXIT_BUS_HIGH, "the loan does not mask the bus overvoltage");
    if (b.p.out.action == PIANO_CP_ACT_STOP) { b.d.switching = 0; b.d.stop_proven = 1; }
    b.tick(600);
    CHECK(b.s.faults_this_attach == 1 && b.s.retry_ms > b.now, "the strike and the fault retry delay");
  }
  // and the clean loan is still the exit when only prohibitions stand beside it (no fault anywhere)
  {
    Bench b;
    CHECK(b.toCC());
    b.y.source_loan = 1;
    b.y.mipps_cleanup_pending = 1;
    b.y.health_hold = 1;
    b.tick(100);
    CHECK(b.s.exit_reason == PIANO_CPS_EXIT_LOAN, "the loan exit wins over the hold and the drain (not faults)");
    b.tick(600);
    CHECK(b.s.state == PIANO_CPS_IDLE && !b.s.faults_this_attach, "completely strike-free");
    CHECK(b.s.retry_ms <= b.now, "no fault-retry delay");
  }
}

int main()
{
  loanStandDown();
  loanNeverLatches();
  loanVsCleanupAndHealth();
  loanNeverMasksFaults();
  std::printf("%u checks, %u failures\n", checks, failures);
  return failures ? 1 : 0;
}
