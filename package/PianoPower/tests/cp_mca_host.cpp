// SPDX-License-Identifier: BSD-2-Clause-Patent
// The 2026-11-28 01:30 transition. Use the production MCA codec, raw contract
// publisher, buck policy, MCA evidence and CP planner. The wire peer and pump
// observations are modeled here. cp_driver_host exercises the physical reads.
#include "ChargeLink.h"
#include "ChargeMipps.h"
#include "ChargePumpMca.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace pianopower;

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%d: %s\n", __LINE__, #x); std::abort(); } } while (0)

namespace {
constexpr uint32_t kBefore[2][3] = {{5000, 5000, 3000}, {9000, 9000, 3000}};
constexpr uint32_t kAfter[4][3] = {{3600, 10000, 5000}, {3600, 11000, 5000}, {5000, 5000, 3000}, {9000, 9000, 3000}};
constexpr uint32_t kVendor = 0x7301f441;
constexpr uint32_t kCurrents = (1u << PIANO_CHG_S_ICL) | (1u << PIANO_CHG_S_FCC);

struct Replay {
  PianoMca m{};
  PianoChargeContract contract{};
  ChargeLink buck;
  PianoCpConfig config{};
  PianoCpState state{};
  PianoCpPlan plan{};
  PianoCpSys sys{};
  piano_cp_in driver{};
  PianoMipps auth{};
  CpMcaObservation observation;
  CpMcaPpsAck ack;
  GaugeReading packs[2]{};
  piano_board_temps board{};
  uint64_t now = 20000, busReadMs = 0;
  uint32_t busMv = 4996, icl = 1500, fcc = 1500, buckCycle = 0;
  unsigned pdState = 2, enable = 1, soc = 50, attach = 1;
  int temp = 300, vbat = 3688;
  bool after = false, wet = false, dtpt = false, authCurrent = true, pending = false;

  explicit Replay(bool optIn) {
    piano_mca_init(&m, 1, 1);
    LinkOptions options;
    options.strictContract = options.health = true;
    options.kick = false;
    options.hv = 1;
    buck.configure(m, options);
    piano_mca_link(&m, 1);
    m.board_allowed = 1;
    m.board_done = 7;
    piano_mca_allow_cp(1, 1); // allowlist would accept a QC pulse if the planner misclassified the source
    piano_contract_init(&contract);
    piano_contract_link(&contract, 1);
    piano_contract_allow_firmware_pdos(&contract, 1);
    piano_cp_config_default(&config);
    piano_cp_init(&state);
    config.mca = optIn;
    config.qc3 = config.mipps = 1;
    state.was_awake = 1;
    driver.armed = driver.present = driver.ctrl2_valid = 1;
    board.version = PIANO_BOARD_TEMPS_VERSION;
    board.valid = 1u << PIANO_BOARD_TEMP_CONNECTOR;
    board.milli_c[PIANO_BOARD_TEMP_CONNECTOR] = 31000;

    cycle();
    publish(0x1304b12c);
    CHECK(contract.valid && contract.object == 1 && contract.mv == 5000);
    buckStep(false);
    auth.state = PIANO_MIPPS_RUNNING;
    publish(kVendor); // object 7 was observed before the authentication result
    CHECK(!contract.valid && m.pdos == 2);
    step();
    CHECK(state.state == PIANO_CPS_IDLE);
    auth.state = PIANO_MIPPS_DONE;
    auth.verified = auth.cleared = 1;
    after = true;
    for (unsigned i = 0; i < 2; ++i) {
      cycle();
      publish(kVendor);
      buckStep(false);
    }
    buckCycle = m.cycles;
    CHECK(!contract.valid && contract.last_error == PIANO_CONTRACT_NO_PDOS && !contract.offer_n);
    CHECK(contract.offer_rejects == 2 && contract.offer_withdrawals == 1 && m.pdos == 4);
    CHECK(!(buck.in.valid & PIANO_CHG_IN_CONTRACT) && (buck.in.valid & PIANO_CHG_IN_PD_UNMAPPED));
    CHECK(buck.in.rdo_object == 7 && icl == 1500 && buck.plan.icl_ma == 1500);
    CHECK(buck.plan.ladder == PIANO_CHG_LAD_5V);
  }

  void publish(uint32_t rdo) {
    contract.stage_connected = contract.stage_sink = contract.stage_pd = 1;
    contract.stage_rdo = rdo;
    contract.stage_pdos = 0;
    piano_contract_publish(&contract, now);
  }

  int reply(const uint8_t *req, uint32_t result = 0, uint32_t sequenceOffset = 0) {
    uint8_t resp[PIANO_MCA_RESPONSE_BYTES]{};
    for (unsigned i = 0; i < 16; ++i) resp[i] = req[i];
    const uint32_t prop = piano_contract_u32(req + 12), op = piano_contract_u32(req + 8);
    piano_contract_put32(resp + 16, result);
    piano_contract_put32(resp + 20, piano_contract_u32(req + 16) + sequenceOffset);
    if (op == PIANO_MCA_OP_READ) {
      uint32_t value = 0;
      switch (prop) {
      case PIANO_MCA_PDOS:
        for (unsigned i = 0; i < (after ? 4u : 2u); ++i)
          for (unsigned j = 0; j < 3; ++j)
            piano_contract_put32(resp + 24 + 12 * i + 4 * j, after ? kAfter[i][j] : kBefore[i][j]);
        break;
      case PIANO_MCA_BUS_VOLTAGE: value = busMv * 1000; busReadMs = now; break;
      case PIANO_MCA_PD_STATE: value = pdState; break;
      case PIANO_MCA_REAL_TYPE: value = after ? PIANO_MCA_TYPE_PD_PPS : PIANO_MCA_TYPE_PD; break;
      case PIANO_MCA_CHARGE_ENABLE: value = enable; break;
      case PIANO_MCA_ICL: value = icl; break;
      case PIANO_MCA_LPD_STATUS: value = wet; break;
      case PIANO_MCA_TBAT: value = 30; break;
      case PIANO_MCA_TERM_VOLT: value = 5200; break;
      default: break;
      }
      if (prop != PIANO_MCA_PDOS) piano_contract_put32(resp + 24, value);
    }
    return piano_mca_receive(&m, resp, sizeof resp);
  }

  void cycle() {
    ++now;
    bool done = false;
    for (unsigned i = 0; i < McaFields; ++i) {
      uint8_t req[PIANO_MCA_REQUEST_BYTES]{};
      if (!piano_mca_next(&m, req)) {
        CHECK(i == 0);
        piano_mca_refresh(&m);
        CHECK(piano_mca_next(&m, req));
      }
      CHECK(piano_contract_u32(req + 8) == PIANO_MCA_OP_READ);
      if (reply(req) == McaCycleDone) {done = true; break;}
    }
    CHECK(done);
    observation.capture(m, now, buck.st.attach_ms, busReadMs);
    piano_contract_offer_pdos(&contract, m.pdo, m.pdos, pdState == 2);
  }

  void input(bool held) {
    for (auto &pack : packs) {
      pack.ok = true;
      pack.socPct = int(soc);
      pack.tempDeciC = temp;
      pack.voltageMv = vbat;
      pack.currentMa = 2000;
    }
    LinkView view;
    view.nowMs = now;
    view.contract = &contract;
    view.safetyFresh = view.dtptValid = view.packsFresh = true;
    view.cpOff = !held;
    view.dtpt = dtpt;
    view.packs = packs;
    view.packsMs = now;
    view.board = &board;
    if (held) {
      view.cpBuckIclMa = uint16_t(plan.out.buck_icl_ma);
      view.cpBuckFccMa = uint16_t(plan.out.buck_fcc_ma);
    }
    ChargeLink::fill(buck.in, m, view);
  }

  bool buckStep(bool held, bool apply = true) {
    input(held);
    piano_charge_decide(&buck.cfg, &buck.in, &buck.st, &buck.plan);
    bool fixed5 = false;
    for (unsigned i = 0; i < buck.plan.writes; ++i) {
      const auto &w = buck.plan.write[i];
      if (w.property == PIANO_MCA_ICL && apply) icl = w.value;
      if (w.property == PIANO_MCA_FCC && apply) fcc = w.value;
      if (w.property == PIANO_MCA_PD_FIXED) {
        CHECK(!held && w.value == 5000 && driver.stop_proven);
        fixed5 = true;
        busMv = 5000;
      }
      CHECK(w.property != PIANO_MCA_PPS && w.property != PIANO_MCA_QC_VOLT);
      if (apply) piano_charge_ack(&buck.st, w.property, w.value, 0);
    }
    return fixed5;
  }

  void step() {
    input(plan.owns_volt);
    piano_charge_cp_sys(&buck.cfg, &buck.in, &buck.st, &sys);
    sys.attach_seq = attach;
    sys.service_generation = m.links;
    sys.cells_valid = 1;
    sys.vbat_min_mv = vbat - 20;
    sys.ibat_a_ma = sys.ibat_b_ma = 2000;
    sys.volt_pending |= pending;
    sys.mipps_cleanup_pending = piano_mipps_cleanup_pending(&auth);
    piano_mipps_fill_cp_in(&auth, 1, &driver);
    const bool current = observation.current(sys, m.links, buck.st.attach_ms);
    observation.fill(sys, contract, state, authCurrent && auth.verified && auth.cleared && !sys.mipps_cleanup_pending, current);
    sys.buck_readback = current && observation.cycle != buckCycle && observation.iclMa >= 0 && observation.iclMa <= 500;
    if (current) ack.fill(sys, observation, attach);
    piano_cp_decide(&config, &sys, &driver, &state, &plan);
    CHECK(!(plan.out.req_valid & PIANO_CPS_REQ_QC_PULSE));
  }

  void startRequest() {
    step();
    CHECK(state.state == PIANO_CPS_BUCK_HOLD && !sys.contract_valid);
    CHECK(plan.out.req_valid & PIANO_CP_REQ_BUCK);
    CHECK(!buckStep(true, false) && buck.plan.icl_ma == 500 && buck.plan.fcc_ma == 500);
    step();
    CHECK(state.state == PIANO_CPS_BUCK_HOLD && (buck.st.pending & kCurrents));
    piano_charge_ack(&buck.st, PIANO_CHG_ICL, 500, 0);
    piano_charge_ack(&buck.st, PIANO_CHG_FCC, 500, 0);
    buckCycle = m.cycles;
    cycle();  // ACKed limits, but the charger still reads 1500 mA
    step();
    CHECK(state.state == PIANO_CPS_BUCK_HOLD && !sys.buck_readback);
    icl = fcc = 500;
    cycle();
    step();
    CHECK(state.state == PIANO_CPS_SET_START && !(plan.out.req_valid & PIANO_CP_REQ_PPS));
    ++now;
    step();
    CHECK((plan.out.req_valid & PIANO_CP_REQ_PPS) && plan.out.pps_mv == 7680 && plan.out.pps_ma == 5000);
  }

  void send(uint32_t result = 0) {
    uint8_t req[PIANO_MCA_REQUEST_BYTES]{};
    CHECK(piano_mca_queue(&m, PIANO_MCA_PPS, plan.pps_word, 4) == 0);
    ack.queued(m.links, attach, plan.pps_word);
    CHECK(piano_mca_next(&m, req) && piano_contract_u32(req + 12) == 0x21017 &&
          piano_contract_u32(req + 20) == plan.pps_word);
    ack.sequence = m.seq;
    CHECK(reply(req, 0, 1) == McaIgnored);
    CHECK(!ack.atMs);
    CHECK(reply(req, result) == McaWritten);
    ack.acknowledge(m, ++now);
    CHECK(bool(ack.atMs) == !result);
  }

  void running() {
    startRequest();
    send();
    step();
    CHECK(!sys.pps_taken_word && state.state == PIANO_CPS_SET_START);
    busMv = 7680 - 501;
    cycle();
    step();
    CHECK(state.state == PIANO_CPS_SET_START);
    busMv = 7680 + 301;
    cycle();
    step();
    CHECK(state.state == PIANO_CPS_SET_START);
    busMv = 7680;
    cycle();
    contract.notify_pending = 1;
    step();
    CHECK(state.state == PIANO_CPS_SET_START && plan.out.action == PIANO_CP_ACT_NONE);
    contract.notify_pending = 0;
    step();
    CHECK(state.state == PIANO_CPS_ENABLING && plan.mca_authority && !contract.valid);
    step();
    CHECK(plan.out.action == PIANO_CP_ACT_START);
    driver.switching = 1;
    driver.ctrl2_valid = 0;
    step();
    CHECK(state.state == PIANO_CPS_ENABLING);
    driver.ctrl2_valid = driver.stat_valid = 1;
    driver.adc.valid = (1u << PIANO_CP_ADC_IBUS) | (1u << PIANO_CP_ADC_VBUS) | (1u << PIANO_CP_ADC_TDIE);
    driver.adc.vbus_mv = 7680;
    driver.adc.tdie_dc = 400;
    driver.adc.ibus_ma = 5000;
    step();
    CHECK(state.state == PIANO_CPS_OPENING);
    now += 300;
    step();
    CHECK(state.state == PIANO_CPS_CC && plan.owns_volt);
  }
};

void lifecycle() {
  Replay daily(false);
  daily.step();
  CHECK(daily.state.state == PIANO_CPS_IDLE && !daily.plan.mca_authority && !daily.sys.contract_valid);

  Replay b(true);
  b.running();
  b.driver.adc.ibus_ma = PIANO_CPS_STAGE_IBUS_MA;
  const uint64_t firstAck = b.ack.atMs;
  const uint32_t word = b.state.req_word;
  b.now = firstAck + PIANO_CPS_PPS_REFRESH_MS - 1;
  b.step();
  CHECK(!(b.plan.out.req_valid & PIANO_CP_REQ_PPS) && b.plan.ibus_target_ma == PIANO_CPS_STAGE_IBUS_MA && b.plan.ibat_target_ma == 10000);
  b.now++;
  b.step();
  CHECK((b.plan.out.req_valid & PIANO_CP_REQ_PPS) && b.plan.pps_word == word);
  b.send();
  b.cycle();
  b.step();
  CHECK(b.state.pps_confirmed_ms == b.ack.atMs && b.ack.atMs > firstAck);
  PianoCpSys other = b.sys;
  b.ack.fill(other, b.observation, b.attach + 1);
  CHECK(!other.pps_taken_word && !other.pps_ack_ms);
  auto stale = b.observation;
  stale.busMs = b.ack.atMs - 1;
  b.ack.fill(other, stale, b.attach);
  CHECK(!other.pps_taken_word && !other.pps_ack_ms);
  stale = b.observation;
  ++stale.link;
  b.ack.fill(other, stale, b.attach);
  CHECK(!other.pps_taken_word && !other.pps_ack_ms);

  b.vbat = 4350;  // 4387 mV normal CV, with its 40 mV entry margin
  PianoCpSys cv = b.sys;
  cv.vbat_max_mv = b.vbat;
  b.driver.adc.ibus_ma = int32_t(piano_cp_ibat_target(&b.config, &cv, &b.driver, &b.state, 1, 7680) / 2);
  b.now += 800;
  b.step();
  CHECK(b.state.state == PIANO_CPS_CV);
  b.driver.adc.ibus_ma = PIANO_CPS_STAGE_IBUS_MA;
  b.now = b.ack.atMs + PIANO_CPS_PPS_REFRESH_MS;
  b.step();
  CHECK(b.state.state == PIANO_CPS_CV && (b.plan.out.req_valid & PIANO_CP_REQ_PPS) && b.plan.pps_word == word);
  b.send();
  b.cycle();
  b.step();
  b.driver.armed = 0;
  b.step();
  CHECK(b.state.state == PIANO_CPS_STOPPING && b.plan.exit_reason == PIANO_CPS_EXIT_DISARM && !b.plan.handback);
  b.driver.switching = 0;
  b.now += 499;
  b.step();
  CHECK(b.plan.owns_volt && !b.plan.handback && !b.buckStep(true));
  b.now++;
  b.driver.stop_proven = 1;
  b.step();
  CHECK(b.plan.handback && !b.plan.owns_volt && !b.plan.mca_authority && b.plan.handback_prop == PIANO_CHG_PPS);
  piano_charge_cp_handback(&b.buck.st, b.plan.handback_prop, b.plan.handback_value, b.now);
  CHECK(!b.buckStep(false)); // the raw-unmapped buck first lowers its transition ICL
  b.cycle();
  CHECK(b.buckStep(false) && b.busMv == 5000);
  b.cycle();
  b.buckStep(false);
  CHECK(!b.buck.st.contract_mode_change && !b.buck.st.contract_transition && !b.contract.valid && b.icl == 1500);
}

void gatesAndStops() {
  for (unsigned test = 0; test < 13; ++test) {
    Replay b(true);
    switch (test) {
    case 0: b.driver.armed = 0; break;
    case 1: b.temp = 420; break;
    case 2: b.soc = 77; break;
    case 3: b.wet = true; b.cycle(); break;
    case 4: b.dtpt = true; break;
    case 5: b.buck.cfg.admin_stop = 1; break;
    case 6: b.enable = 0; b.cycle(); break;
    case 7: b.authCurrent = false; break;
    case 8: b.auth.cleared = 0; break;
    case 9: b.contract.notify_pending = 1; break;
    case 10: b.now += CpMcaObservation::kFreshMs + 1; break;
    case 11: b.pdState = 1; b.cycle(); break;
    case 12: b.observation.pdo[0][1] = b.observation.pdo[1][1] = 8200; break;
    }
    b.step();
    CHECK(b.state.state == PIANO_CPS_IDLE);
  }
  for (unsigned test = 0; test < 9; ++test) {
    Replay b(true);
    b.running();
    unsigned why = PIANO_CPS_EXIT_SAFETY;
    switch (test) {
    case 0: b.wet = true; b.cycle(); break;
    case 1: b.dtpt = true; break;
    case 2: b.buck.cfg.admin_stop = 1; break;
    case 3: b.enable = 0; b.cycle(); break;
    case 4: b.soc = 80; why = PIANO_CPS_EXIT_HEALTH; break;
    case 5: b.temp = 450; why = PIANO_CPS_EXIT_TBAT; break;
    case 6: b.driver.faults = PIANO_CP_FAULT_HW; why = PIANO_CPS_EXIT_PUMP_FAULT; break;
    case 7: ++b.attach; why = PIANO_CPS_EXIT_DETACH; break;
    case 8: piano_mca_link(&b.m, 1); why = PIANO_CPS_EXIT_DETACH; break;
    }
    b.step();
    CHECK(b.state.state == PIANO_CPS_STOPPING && b.plan.exit_reason == why && b.plan.out.action == PIANO_CP_ACT_STOP);
    b.driver.switching = 0;
    b.driver.ctrl2_valid = 0;
    b.driver.faults |= PIANO_CP_FAULT_STOP_STUCK;
    b.now += 2100;
    b.step();
    CHECK(b.plan.owns_volt && !b.plan.handback && !b.plan.sleep_ready && b.plan.exit_reason == PIANO_CPS_EXIT_STUCK);
    b.driver.ctrl2_valid = b.driver.stop_proven = 1;
    b.driver.faults = 0;
    b.step();
    CHECK(bool(b.plan.handback) == (test < 7) && b.state.state == PIANO_CPS_LATCHED);
  }

  Replay none(true);
  none.startRequest();
  none.state.active_src = PIANO_CPS_SRC_NONE;
  none.step();
  CHECK(none.plan.exit_reason == PIANO_CPS_EXIT_CONTRACT && !(none.plan.out.req_valid & PIANO_CP_REQ_PPS));
  CHECK(none.plan.owns_volt && !none.plan.handback && none.state.state == PIANO_CPS_STOPPING);
}

void failedRenewal() {
  Replay b(true);
  b.running();
  const uint64_t ok = b.ack.atMs;
  b.now = ok + PIANO_CPS_PPS_REFRESH_MS;
  b.step();
  CHECK(b.plan.out.req_valid & PIANO_CP_REQ_PPS);
  b.send(1);
  b.cycle();
  b.now = ok + PIANO_CPS_PPS_REFRESH_MS + 2000;
  b.step();
  CHECK((b.plan.out.req_valid & PIANO_CP_REQ_PPS) && b.state.pps_confirmed_ms == ok);
  b.send(1);
  b.cycle();
  b.now = ok + PIANO_CPS_PPS_EXPIRE_MS;
  b.step();
  CHECK(b.plan.exit_reason == PIANO_CPS_EXIT_CONTRACT && b.state.state == PIANO_CPS_STOPPING && !b.plan.handback);
}
void boardFreshness() {
  piano_board_temps b{};
  b.version = PIANO_BOARD_TEMPS_VERSION;
  b.state = PIANO_BOARD_TEMPS_RUNNING;
  b.valid = (1u << PIANO_BOARD_TEMP_CONNECTOR) | (1u << PIANO_BOARD_TEMP_CONNECTOR2);
  b.period_ms = 5000;
  b.age_ms[PIANO_BOARD_TEMP_CONNECTOR] = 3280;
  b.age_ms[PIANO_BOARD_TEMP_CONNECTOR2] = 5200;
  CHECK(CpMcaObservation::boardFresh(b, true, 300, PIANO_BOARD_TEMP_CONNECTOR, true));
  CHECK(CpMcaObservation::boardFresh(b, true, 700, PIANO_BOARD_TEMP_CONNECTOR2, true));
  CHECK(!CpMcaObservation::boardFresh(b, true, 300, PIANO_BOARD_TEMP_CONNECTOR, false));
  b.age_ms[PIANO_BOARD_TEMP_CONNECTOR] = 7501;
  CHECK(!CpMcaObservation::boardFresh(b, true, 0, PIANO_BOARD_TEMP_CONNECTOR, true));
  b.age_ms[PIANO_BOARD_TEMP_CONNECTOR] = 2000;
  b.period_ms = 30000;
  CHECK(!CpMcaObservation::boardFresh(b, true, 0, PIANO_BOARD_TEMP_CONNECTOR, true));
  b.period_ms = 5000;
  b.state = PIANO_BOARD_TEMPS_STOPPED;
  CHECK(!CpMcaObservation::boardFresh(b, true, 0, PIANO_BOARD_TEMP_CONNECTOR, true));
  b.state = PIANO_BOARD_TEMPS_RUNNING;
  CHECK(!CpMcaObservation::boardFresh(b, false, 0, PIANO_BOARD_TEMP_CONNECTOR, true));
}
void busOcpTracksLiveCurrent() {
  Replay b(true);
  b.running();
  b.driver.adc.ibus_ma = 4200;
  b.temp = 440;  // 44.0 C derates target to 4500 mA (2250 mA bus) while live ibus is still 4200 mA
  b.now += 800;
  b.step();
  CHECK(b.state.state == PIANO_CPS_CC);
  CHECK(b.plan.ibus_target_ma == 2250);
  // BUSOCP must stay above live 4200 mA + 1000 mA margin (= 5000 mA), NEVER slashed to 3250 mA!
  CHECK(b.state.busocp_ma >= 5000);
  // Once PPS steps down and live ibus follows to 2200 mA, BUSOCP lowers safely to 3250 mA
  b.driver.adc.ibus_ma = 2200;
  b.now += 800;
  b.step();
  CHECK(b.state.busocp_ma == 3250);
}
void consecutiveStepDownRenewsLease() {
  Replay b(true);
  b.running();
  const uint64_t startAck = b.ack.atMs;
  b.driver.adc.ibus_ma = 4600;
  b.temp = 425;  // 42.5 C derates target to 8000 mA (4000 mA bus) -> consecutive 700 ms step-downs
  for (unsigned i = 0; i < 14; ++i) {
    b.now += 750;
    b.step();
    CHECK(b.state.state == PIANO_CPS_CC);
    if (b.plan.out.req_valid & PIANO_CP_REQ_PPS) {
      b.send(0);
      // Simulate a newer step-down being queued BEFORE the previous step-down's MCA cycle completes:
      // queued() must preserve lastAtMs/lastWord so the next completed cycle still refreshes pps_confirmed_ms.
      if (i % 2 == 1) {
        b.ack.queued(b.m.links, b.attach, b.state.req_word - (1u << 16));
        b.busMv = int32_t(b.state.req_mv) - 600;
        b.cycle();
      } else {
        b.busMv = int32_t(b.state.req_mv) - 600;
        b.cycle();
      }
    }
  }
  CHECK(b.state.state == PIANO_CPS_CC);
  CHECK(b.now >= startAck + PIANO_CPS_PPS_EXPIRE_MS + 1000);
  CHECK(b.state.pps_confirmed_ms > startAck);
}
void aggressiveRetryAndRamp() {
  // OWNER-0450: prompt 3 s wake settle, 5 s fallback retry, 15 s transient-fault retry up to 5 faults/attach,
  // while LOST/STUCK still latch immediately and hard thermal/OCP exits remain intact.
  Replay b(true);
  b.running();
  const uint64_t t0 = b.now;
  // Transient HW fault -> stops cleanly and retries after 15 s (not 60 s), staying unlatched for up to 4 transient faults
  for (unsigned attempt = 0; attempt < 4; ++attempt) {
    b.driver.faults = PIANO_CP_FAULT_HW;
    b.step();
    CHECK(b.state.state == PIANO_CPS_STOPPING && b.plan.exit_reason == PIANO_CPS_EXIT_PUMP_FAULT);
    b.driver.switching = 0;
    b.driver.stop_proven = 1;
    b.driver.faults = 0;
    b.now += PIANO_CP_GUARD_MS + 10;
    b.step();
    CHECK(b.state.state == PIANO_CPS_IDLE && !b.plan.latched);
    CHECK(b.state.retry_ms == b.now + 15000);
    // Complete guarded 5 V handback so contract_transition clears and bus is back at 5 V
    b.busMv = 5000;
    b.buck.st.hv = PIANO_CHG_HV_OFF;
    b.buck.st.contract_transition = 0;
    b.buck.st.contract_mode_change = 0;
    b.contract.updated_ms = b.now;
    // Must not restart before 15 s
    b.now += 14000;
    b.contract.updated_ms = b.now;
    b.cycle();
    b.step();
    CHECK(b.state.state == PIANO_CPS_IDLE);
    // Restarts cleanly at 15 s!
    b.now += 1100;
    b.contract.updated_ms = b.now;
    b.cycle();
    b.step();
    CHECK(b.state.state == PIANO_CPS_BUCK_HOLD);
    b.icl = b.fcc = 500;
    piano_charge_ack(&b.buck.st, PIANO_CHG_ICL, 500, 0);
    piano_charge_ack(&b.buck.st, PIANO_CHG_FCC, 500, 0);
    b.buckCycle = b.m.cycles;
    b.cycle();
    b.step();
    CHECK(b.state.state == PIANO_CPS_SET_START);
    b.now += 10;
    b.step();
    b.send(0);
    b.busMv = 7680;
    b.cycle();
    b.step();
    b.step();
    b.driver.switching = 1;
    b.step();
    b.now += 350;
    b.driver.adc.ibus_ma = 800;
    b.step();
    CHECK(b.state.state == PIANO_CPS_CC);
  }
  // 5th transient fault latches for the attach
  b.driver.faults = PIANO_CP_FAULT_HW;
  b.step();
  b.driver.switching = 0;
  b.driver.stop_proven = 1;
  b.driver.faults = 0;
  b.now += PIANO_CP_GUARD_MS + 10;
  b.step();
  CHECK(b.state.state == PIANO_CPS_LATCHED && b.plan.latched);
  CHECK(b.now > t0);
}
// chgfast ONE change (2026-12-01): the send-time verdict of the session's own word. A PPS word above the 5000 mA budget whose
// only failing term is the auth is sent clamped to 5000 mA (the Run 5 word), never dropped in silence; a genuine held/safe/
// mcaSafe refusal still drops and names its term.
void wordGate()
{
  const uint32_t run5ish = (7960u / 20) << 16 | 6000u / 50;   // 7960 mV / 6000 mA: tonight's ask, at the verified budget
  // (i) the auth alone not current: sent, clamped to 5000 mA, same voltage
  {
    const CpWordVerdict v = cp_word_gate(true, run5ish, 6000, true, true, true, false, false, false, false, false, false,
                                         false, true, true, true, true, true, false);
    CHECK(v.send && v.clamped);
    CHECK(v.word == ((7960u / 20) << 16 | 5000u / 50));
    CHECK(!v.why[0]);
  }
  // the auth current: the 6000 mA word goes out as asked, unclamped
  {
    const CpWordVerdict v = cp_word_gate(true, run5ish, 6000, true, true, true, false, false, false, false, false, false,
                                         false, true, true, true, true, true, true);
    CHECK(v.send && !v.clamped && v.word == run5ish);
  }
  // a word at or below 5000 mA with the auth not current: sent unclamped (the original clause could not have dropped it either)
  {
    const uint32_t word = (8100u / 20) << 16 | 5000u / 50;
    const CpWordVerdict v = cp_word_gate(true, word, 6000, true, true, true, false, false, false, false, false, false,
                                         false, true, true, true, true, true, false);
    CHECK(v.send && !v.clamped && v.word == word);
  }
  // (ii) a genuine safety false drops, naming the term
  {
    const CpWordVerdict v = cp_word_gate(true, run5ish, 6000, false, true, true, false, false, false, false, false, false,
                                         false, true, true, true, true, true, true);
    CHECK(!v.send && !v.clamped && !std::strcmp(v.why, "held"));
  }
  {
    const CpWordVerdict v = cp_word_gate(true, run5ish, 6000, true, true, true, false, false, true, false, false, false,
                                         false, true, true, true, true, true, true);
    CHECK(!v.send && !std::strcmp(v.why, "safe(safety-stop)"));
  }
  {
    const CpWordVerdict v = cp_word_gate(true, run5ish, 6000, true, false, true, false, false, false, false, false, false,
                                         false, true, false, false, true, true, true);
    CHECK(!v.send && !std::strcmp(v.why, "safe(running,charge-enable,lpd)"));
  }
  {
    const CpWordVerdict v = cp_word_gate(true, run5ish, 6000, true, true, true, false, false, false, false, false, false,
                                         false, true, true, true, true, false, true);
    CHECK(!v.send && !std::strcmp(v.why, "mcaSafe"));
  }
  // a QC pulse never clamps: with every gate but the auth holding it goes out
  {
    const CpWordVerdict v = cp_word_gate(false, PIANO_CHG_QC_UP, 6000, true, true, true, false, false, false, false, false,
                                         false, false, true, true, true, true, true, false);
    CHECK(v.send && !v.clamped && v.word == PIANO_CHG_QC_UP);
  }
}
// chgalign round 3 item 2 (2026-12-01): the 6 A budget exists only on a PD_VERIFIED re-read from the firmware completed
// after THIS session's start. The pre-start cache does not count (the start re-arms the codec list), a 0/absent re-read
// and a stale or foreign attachment all end it.
void postStartVerified()
{
  PianoCpSys sys{};
  sys.now_ms = 100000;
  sys.attached = 1;
  CpMcaObservation o;
  o.sampledMs = 99000;   // before the start: the cache the start invalidated
  o.link = 1;
  o.attachMs = 1;
  CHECK(!cp_post_start_verified(0, o, sys, 1, 1));          // no start known
  CHECK(!cp_post_start_verified(99500, o, sys, 1, 1));      // sampled before the start
  o.sampledMs = 100000;                                     // == the start is still not after it
  CHECK(!cp_post_start_verified(100000, o, sys, 1, 1));
  o.verified = true;                                        // the re-read answered 1, after the start, current
  CHECK(cp_post_start_verified(99500, o, sys, 1, 1));
  o.verified = false;                                       // the re-read answered 0 / its read went absent
  CHECK(!cp_post_start_verified(99500, o, sys, 1, 1));
  o.verified = true;
  o.sampledMs = 100000 - CpMcaObservation::kFreshMs - 1;    // past the freshness
  CHECK(!cp_post_start_verified(o.sampledMs - 1, o, sys, 1, 1));
  o.sampledMs = 100000;
  CHECK(!cp_post_start_verified(99500, o, sys, 2, 1));      // another service generation
  CHECK(!cp_post_start_verified(99500, o, sys, 1, 2));      // another attachment
  sys.attached = 0; sys.physical_sink = 0;
  CHECK(!cp_post_start_verified(99500, o, sys, 1, 1));      // nothing attached
}
// chg-events (2026-12-01): a type-2 "changed" notification that lands mid-cycle restarts the cycle at the next answer boundary
// (PianoMca.c piano_mca_receive, after advance()), so the bus (field 0, the policy's attach term) is re-read at once instead
// of after the whole pass-through; before, piano_mca_refresh only set refresh_wanted and finish() honored it at the cycle end.
void notificationRestartsAtAnswerBoundary() {
  Replay b(true);
  uint8_t req[PIANO_MCA_REQUEST_BYTES]{};
  uint8_t notify[16]{};
  piano_contract_put32(notify, PIANO_MCA_OWNER);
  piano_contract_put32(notify + 4, PIANO_MCA_TYPE_NOTIFY);
  const uint32_t cycles = b.m.cycles, notes = b.m.notifications;
  // Read PD state and source PDOs immediately after the bus and source type,
  // before the rest of the cycle can delay a new contract.
  piano_mca_refresh(&b.m);
  const uint32_t head[] = {PIANO_MCA_BUS_VOLTAGE, PIANO_MCA_BUS_CURRENT, PIANO_MCA_REAL_TYPE,
                           PIANO_MCA_PD_STATE, PIANO_MCA_PDOS};
  for (uint32_t prop : head) {
    CHECK(piano_mca_next(&b.m, req) && piano_contract_u32(req + 8) == PIANO_MCA_OP_READ && piano_contract_u32(req + 12) == prop);
    CHECK(b.reply(req) == McaAnswer);
  }
  CHECK(b.m.cursor == McaIcl && b.m.cycles == cycles && !b.m.refresh_wanted && !b.m.queued);
  // the notification mid-cycle: taken (McaNotified), remembered, the cursor untouched and the cycle count unchanged
  CHECK(piano_mca_receive(&b.m, notify, sizeof notify) == McaNotified && b.m.notifications == notes + 1);
  CHECK(b.m.refresh_wanted && b.m.cursor == McaIcl && b.m.cycles == cycles);
  // ONE more read answer, the field in flight: the restart lands at this boundary (refresh_wanted spent, back at field 0)
  CHECK(piano_mca_next(&b.m, req) && piano_contract_u32(req + 12) == PIANO_MCA_ICL);
  CHECK(b.reply(req) == McaAnswer && !b.m.refresh_wanted && b.m.cursor == McaBusVoltage && b.m.cycles == cycles);
  // the next request is the bus again (field 0), not the old next field (the battery temperature)
  CHECK(piano_mca_next(&b.m, req) && piano_contract_u32(req + 8) == PIANO_MCA_OP_READ && piano_contract_u32(req + 12) == PIANO_MCA_BUS_VOLTAGE);
  CHECK(b.reply(req) == McaAnswer && piano_mca_has(&b.m, McaBusVoltage) && b.m.cursor == McaBusCurrent);
  // the restarted cycle ends as a normal one: one completed pass-through counts (cycles + 1), then the codec is idle
  int r = McaAnswer;
  unsigned answers = 0;
  while (r != McaCycleDone && answers < McaFields) {
    CHECK(piano_mca_next(&b.m, req) && piano_contract_u32(req + 8) == PIANO_MCA_OP_READ);
    r = b.reply(req);
    CHECK(r == McaAnswer || r == McaCycleDone);
    ++answers;
  }
  CHECK(r == McaCycleDone && answers && answers < McaFields && b.m.cycles == cycles + 1 && b.m.cursor == 0xffu);   // 0xff: NO_CYCLE
  CHECK(!piano_mca_next(&b.m, req));
  // the !queued guard: a write queued mid-cycle keeps drop_write()'s write-then-readback order (the writes go first, the
  // remembered refresh follows their last answer), so the notification is honored neither at the boundary nor at the cycle's end
  piano_mca_refresh(&b.m);
  CHECK(piano_mca_next(&b.m, req) && piano_contract_u32(req + 12) == PIANO_MCA_BUS_VOLTAGE && b.reply(req) == McaAnswer);
  CHECK(piano_mca_queue(&b.m, PIANO_MCA_ICL, 1500, 4) == 0 && b.m.queued == 1);
  CHECK(piano_mca_receive(&b.m, notify, sizeof notify) == McaNotified && b.m.refresh_wanted && b.m.cursor == McaBusCurrent);
  CHECK(piano_mca_next(&b.m, req) && piano_contract_u32(req + 12) == PIANO_MCA_BUS_CURRENT);
  CHECK(b.reply(req) == McaAnswer && b.m.refresh_wanted && b.m.cursor == McaType);   // deferred: not restarted at the boundary
  r = McaAnswer;
  answers = 0;
  while (r != McaCycleDone && answers < McaFields) {
    CHECK(piano_mca_next(&b.m, req) && piano_contract_u32(req + 8) == PIANO_MCA_OP_READ);
    r = b.reply(req);
    ++answers;
  }
  CHECK(r == McaCycleDone && b.m.cycles == cycles + 2 && b.m.refresh_wanted && b.m.queued == 1);   // still remembered: the write is owed
  // the write goes out first, and its answer releases the refresh: the bus is re-read right after it
  CHECK(piano_mca_next(&b.m, req) && piano_contract_u32(req + 8) == PIANO_MCA_OP_WRITE && piano_contract_u32(req + 12) == PIANO_MCA_ICL);
  CHECK(b.reply(req) == McaWritten && !b.m.queued && !b.m.refresh_wanted && b.m.cursor == McaBusVoltage);
  CHECK(piano_mca_next(&b.m, req) && piano_contract_u32(req + 12) == PIANO_MCA_BUS_VOLTAGE);
}
// chg-events (2026-12-01): the answer-boundary restart is capped at two in a row, so a firmware that notifies between every
// answer cannot pin the cycle at field 0: the third notification goes back to the old wait-for-the-cycle-end path, the cycle
// completes (cycles counts, the 5 s sweep's decisions and the cp capture keep their pacing), and the counter resets.
void notificationStormStillCompletesCycles() {
  Replay b(true);
  uint8_t req[PIANO_MCA_REQUEST_BYTES]{};
  uint8_t notify[16]{};
  piano_contract_put32(notify, PIANO_MCA_OWNER);
  piano_contract_put32(notify + 4, PIANO_MCA_TYPE_NOTIFY);
  const uint32_t cycles = b.m.cycles;
  piano_mca_refresh(&b.m);
  // two restarts in a row land (the bus is re-read each time), a notification before every answer
  CHECK(piano_mca_next(&b.m, req) && piano_contract_u32(req + 12) == PIANO_MCA_BUS_VOLTAGE);
  CHECK(piano_mca_receive(&b.m, notify, sizeof notify) == McaNotified);
  CHECK(b.reply(req) == McaAnswer && b.m.refresh_restarts == 1 && b.m.cursor == McaBusVoltage && !b.m.refresh_wanted);
  CHECK(piano_mca_next(&b.m, req) && piano_contract_u32(req + 12) == PIANO_MCA_BUS_VOLTAGE);
  CHECK(piano_mca_receive(&b.m, notify, sizeof notify) == McaNotified);
  CHECK(b.reply(req) == McaAnswer && b.m.refresh_restarts == 2 && b.m.cursor == McaBusVoltage);
  // the third notify is capped: remembered only, the cycle continues past the bus
  CHECK(piano_mca_next(&b.m, req) && piano_contract_u32(req + 12) == PIANO_MCA_BUS_VOLTAGE);
  CHECK(piano_mca_receive(&b.m, notify, sizeof notify) == McaNotified);
  CHECK(b.reply(req) == McaAnswer && b.m.refresh_restarts == 2 && b.m.refresh_wanted && b.m.cursor == McaBusCurrent);
  // the storm keeps up before every answer and the cycle still completes; its end consumes the remembered refresh (queued 0)
  int r = McaAnswer;
  unsigned answers = 0;
  while (r != McaCycleDone && answers < 3 * McaFields) {
    CHECK(piano_mca_receive(&b.m, notify, sizeof notify) == McaNotified);
    CHECK(piano_mca_next(&b.m, req) && piano_contract_u32(req + 8) == PIANO_MCA_OP_READ);
    r = b.reply(req);
    CHECK(r == McaAnswer || r == McaCycleDone);
    ++answers;
  }
  CHECK(r == McaCycleDone && b.m.cycles == cycles + 1 && b.m.refresh_restarts == 0 && !b.m.refresh_wanted && b.m.queued == 0);
  // the storm's last notify is consumed by finish()'s own restart (the fallback path), so the bus is re-read once more
  CHECK(piano_mca_next(&b.m, req) && piano_contract_u32(req + 8) == PIANO_MCA_OP_READ && piano_contract_u32(req + 12) == PIANO_MCA_BUS_VOLTAGE);
}
}  // namespace

int main()
{
  lifecycle();
  gatesAndStops();
  failedRenewal();
  boardFreshness();
  busOcpTracksLiveCurrent();
  consecutiveStepDownRenewsLease();
  aggressiveRetryAndRamp();
  wordGate();
  postStartVerified();
  notificationRestartsAtAnswerBoundary();
  notificationStormStillCompletesCycles();
  std::puts("cp_mca_host: captured object 7, physical-proof gates, scoped PPS renewal, guarded 5 V return, the chgfast word gate, the post-start verified re-read, the mid-cycle notification restart and its storm cap passed");
}
