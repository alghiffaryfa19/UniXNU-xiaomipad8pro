// SPDX-License-Identifier: BSD-2-Clause-Patent
// Build: clang++ -std=c++20 -Wall -Wextra -Werror -Wno-c99-designator -g -fsanitize=address,undefined -fno-sanitize-recover=all -D_Static_assert=static_assert -I.. -I../../include -x c++ pps_buck_hv2_audit_host.cpp ../ChargePolicy.c ../PianoMca.c -o /tmp/pps_buck_hv2_audit_host && /tmp/pps_buck_hv2_audit_host
//
// Synthetic MCA samples and source responses. Exercise the real buck policy,
// transport queue, ACK parser, UCSI revocation and thermal snapshot exporter.
#include "ChargeLink.h"
#include "../../PianoThermal/BoardTemps.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using namespace pianopower;
namespace adc = pianothermal::adc;

static const char *scenario;
#define CHECK(expr) do { \
  if (!(expr)) {std::fprintf(stderr, "%s (line %d): %s\n", scenario, __LINE__, #expr); std::exit(1);} \
} while (0)

constexpr uint32_t fixedRdo(unsigned object, unsigned ma) {return object << 28 | ma / 10 << 10 | ma / 10;}
constexpr uint32_t ppsRdo(unsigned object, unsigned mv, unsigned ma) {return object << 28 | mv / 20 << 9 | ma / 50;}
constexpr unsigned adcPeriodMs = 5000;
constexpr unsigned lowerIcl = 500;
struct Write {uint32_t property, value;};
using Reply = std::array<uint8_t, PIANO_MCA_RESPONSE_BYTES>;

struct Bench {
  ChargeLink link;
  PianoMca mca{};
  PianoChargeContract contract{};
  GaugeReading packs[2]{};
  PortState port{};
  adc::Snapshot adc{};
  piano_board_temps board{};
  piano_skin_temps skin{};
  uint64_t now = 1000, adcAgeMs = 0;
  uint32_t bus = 5000, icl = 500, fcc = 500, enable = 1, fv = 4400, rdo = fixedRdo(1, 3000);
  int fwTemp = 30;
  bool pd = true, connected = true, cpOff = true, dtpt = false, wet = false, packsFresh = true;
  std::vector<Write> sent;

  explicit Bench(unsigned mode = 2) {
    piano_mca_init(&mca, 1, mode != 0);
    mca.links = 1;
    mca.board_allowed = 1;
    mca.board_done = 7;
    LinkOptions o;
    o.strictContract = o.health = o.hvCaps = o.hvOrder = o.ownBus = true;
    o.hv = mode;
    o.kick = false;
    link.configure(mca, o);
    CHECK(link.cfg.stop_pct == 80 && link.cfg.resume_pct == 75);
    piano_contract_init(&contract);
    piano_contract_link(&contract, 1);
    piano_contract_allow_firmware_pdos(&contract, 1);
    contract.initialized = 1;
    contract.version = 0x0110;
    contract.stage = PianoContractIdle;
    mca.pdos = 3;
    const uint32_t offer[][3] = {{5000, 5000, 3000}, {9000, 9000, 2000}, {3300, 11000, 3000}};
    std::memcpy(mca.pdo, offer, sizeof offer);
    for (auto &g : packs) {
      g.ok = true; g.socPct = 60; g.tempDeciC = 300; g.voltageMv = 3900; g.currentMa = 300;
    }
    adc.state = PIANO_BOARD_TEMPS_RUNNING;
    adc.periodMs = adcPeriodMs;
    adc.validMask = (1u << adc::kChannelCount) - 1;
    for (auto &t : adc.milliC) t = 30000;
    port.ok = port.sourceSeen = true;
    board.version = PIANO_BOARD_TEMPS_VERSION;
    skin.version = PIANO_SKIN_TEMPS_VERSION;
  }

  void publish() {
    CHECK(!contract.quarantined && !contract.notify_pending);
    piano_contract_offer_pdos(&contract, mca.pdo, mca.pdos, connected && port.sourceSeen && pd);
    contract.stage_pdos = 0;
    contract.stage_connected = connected;
    contract.stage_sink = port.sourceSeen;
    contract.stage_pd = connected && pd;
    contract.stage_rdo = contract.stage_pd ? rdo : 0;
    piano_contract_publish(&contract, now);
  }

  void boardTemp(piano_board_temp_index role, int32_t milliC) {
    const int channel = adc::roleIndex(adc::Role(role));
    CHECK(channel >= 0);
    adc.milliC[channel] = milliC;
  }

  void receiveContract(const uint8_t *data, size_t size, int expected) {
    CHECK(link.receiveContract(mca, contract, now, data, uint32_t(size)) == expected);
  }

  void notify() {
    uint8_t frame[24]{};
    piano_contract_put32(frame, PIANO_CONTRACT_OWNER);
    piano_contract_put32(frame + 8, PIANO_CONTRACT_NOTIFY);
    receiveContract(frame, sizeof frame, 1);
    CHECK(contract.notify_pending && !piano_contract_fresh(&contract, now));
  }

  void readCci(uint32_t cci) {
    uint8_t request[PIANO_CONTRACT_REQUEST_MAX], reply[64]{};
    CHECK(piano_contract_next(&contract, now, request) == 12);
    CHECK(piano_contract_u32(request + 8) == PIANO_CONTRACT_READ);
    piano_contract_put32(reply, PIANO_CONTRACT_OWNER);
    piano_contract_put32(reply + 4, 1);
    piano_contract_put32(reply + 8, PIANO_CONTRACT_READ);
    reply[12] = 0x10;
    reply[13] = 1;
    piano_contract_put32(reply + 16, cci);
    receiveContract(reply, sizeof reply, 2);
  }

  void sampleMca() {
    // Supply one completed read snapshot. The wire model below handles writes
    // and skips the individual reads that the post-write MCA refresh starts.
    PianoMca idle{};
    piano_mca_init(&idle, 1, 1);
    mca.cursor = idle.cursor;
    mca.refresh_wanted = 0;
    ++mca.cycles;
    auto put = [&](unsigned field, int32_t value) {mca.valid |= 1u << field; mca.value[field] = value;};
    put(McaBusVoltage, int32_t(bus * 1000));
    put(McaType, !connected ? PIANO_CHG_T_UNKNOWN : pd ? PIANO_CHG_T_PPS : PIANO_CHG_T_SDP);
    put(McaLpd, wet);
    put(McaVerify, 0);
    put(McaPdos, mca.pdos);
    put(McaPdState, connected && pd ? 2 : 0);
    put(McaTbat, fwTemp);
    put(McaIcl, int32_t(icl));
    put(McaChargeEnable, int32_t(enable));
    put(McaTermVolt, int32_t(piano_charge_fv_raw(fv)));
  }

  void decide(bool sample = true) {
    link.checkContract(mca, contract, now);
    link.checkOwnBus(mca, &contract, &port, now);
    if (sample) sampleMca();
    for (auto &ts : adc.atUs) ts = now > adcAgeMs ? (now - adcAgeMs) * 1000 : 0;
    CHECK(adc::fillBoardTemps(adc, now * 1000, &board) >= 0);
    CHECK(adc::fillSkinTemps(adc, now * 1000, &skin));
    LinkView v;
    v.nowMs = now;
    v.chargerPdUp = v.safetyFresh = v.dtptValid = true;
    v.chargerPdUpMs = 1;
    v.cpOff = cpOff; v.dtpt = dtpt;
    v.packs = packs; v.packsFresh = packsFresh; v.packsMs = now;
    v.contract = &contract; v.port = &port; v.board = &board; v.skin = &skin;
    LinkOutcome o;
    link.step(mca, v, o);
    CHECK(!o.resync && !o.refused && !o.full);
  }

  bool queued(uint32_t prop, uint32_t value) const {
    for (unsigned i = mca.sent_write ? 1 : 0; i < mca.queued; ++i)
      if (mca.queue[i].property == prop && mca.queue[i].value == value) return true;
    return false;
  }

  size_t count(uint32_t prop, uint32_t value, size_t first = 0) const {
    size_t n = 0;
    for (size_t i = first; i < sent.size(); ++i)
      if (sent[i].property == prop && sent[i].value == value) ++n;
    return n;
  }

  Reply transmit() {
    uint8_t wire[PIANO_MCA_REQUEST_BYTES];
    CHECK(piano_mca_next(&mca, wire) == sizeof wire);
    CHECK(piano_contract_u32(wire + 8) == PIANO_MCA_OP_WRITE);
    link.sent(mca);
    const uint32_t prop = piano_contract_u32(wire + 12), val = piano_contract_u32(wire + 20);
    CHECK(piano_charge_write_allowed(&link.cfg, prop, val, mca.queue[0].bytes));
    CHECK(!mca.aux);
    sent.push_back({prop, val});
    switch (prop) {
    case PIANO_MCA_PPS: {
      CHECK(cpOff && port.sourceSeen && piano_contract_fresh(&contract, now) && !link.st.hold);
      const uint32_t ma = (val & 0xffff) * 50;
      const unsigned object = link.st.ladder_obj;
      CHECK(val >> 16 == 450 && ma >= 500 && ma <= 3000);
      CHECK(object && object <= mca.pdos && ma <= mca.pdo[object - 1][2]);
      if (bus < 6000) CHECK(icl <= lowerIcl && fcc <= 500);
      bus = 9000;
      rdo = ppsRdo(object, bus, ma);
      break;
    }
    case PIANO_MCA_PD_FIXED:
      CHECK(cpOff && port.sourceSeen && icl <= lowerIcl && fcc <= 500);
      CHECK(val == 5000 || val == 9000);
      bus = val;
      rdo = bus == 5000 ? fixedRdo(1, 3000) : fixedRdo(2, 2000);
      break;
    case PIANO_MCA_ICL: icl = val; break;
    case PIANO_MCA_FCC: fcc = val; break;
    case PIANO_MCA_TERM_VOLT: fv = val; break;
    case PIANO_MCA_CHARGE_ENABLE: CHECK(!val || !link.st.hold); enable = val; break;
    default: CHECK(false);  // No CP register/control, QC pulse or MiPPS command.
    }
    Reply reply{};
    std::memcpy(reply.data(), wire, 16);
    piano_contract_put32(reply.data() + 20, piano_contract_u32(wire + 16));
    return reply;
  }

  void answer(const Reply &reply, bool late = false) {
    CHECK(piano_mca_receive(&mca, reply.data(), reply.size()) == (late ? McaLateWritten : McaWritten));
    link.answered(mca, now, late);
  }
  void drain() {
    for (unsigned i = 0; mca.queued && i < sizeof mca.queue / sizeof mca.queue[0]; ++i) answer(transmit());
    CHECK(!mca.queued);
  }
  void cycle(unsigned ms = 1000) {
    now += ms;
    publish();
    link.requestDecision();
    decide();
    drain();
  }
  void run(unsigned cycles) {for (unsigned i = 0; i < cycles; ++i) cycle();}
  void on(uint32_t ma = 2500) {
    for (unsigned i = 0; i < 30 && (link.st.hv != PIANO_CHG_HV_ON || icl != ma); ++i) cycle();
    if (link.st.hv != PIANO_CHG_HV_ON || bus != 9000 || icl != ma)
      std::fprintf(stderr, "HV=%u VBUS=%u ICL=%u expected=%u derate=%u sag=%u\n",
                   link.st.hv, bus, icl, ma, link.st.hv_derate_steps, link.st.pd_hv_sag);
    CHECK(link.st.hv == PIANO_CHG_HV_ON && bus == 9000 && icl == ma);
    CHECK(!link.st.hold && enable);
    decide();
    CHECK(!mca.queued);
  }
  void queueRenew(bool poll = true) {
    now = link.st.hv_asked_ms + 4000;
    if (poll) publish();
    decide(false);
    CHECK(queued(PIANO_MCA_PPS, link.st.volt_want_value));
  }
  void assertNoVoltage(size_t first) const {
    for (size_t i = first; i < sent.size(); ++i)
      CHECK(sent[i].property != PIANO_MCA_PPS && sent[i].property != PIANO_MCA_PD_FIXED);
  }
  void withdraw() {
    const size_t first = sent.size();
    CHECK(link.st.volt_want_prop == PIANO_MCA_PD_FIXED && link.st.volt_want_value == 5000);
    for (unsigned i = mca.sent_write ? 1 : 0; i < mca.queued; ++i)
      CHECK(mca.queue[i].property != PIANO_MCA_PPS);
    for (unsigned i = 0; i < 5 && bus != 5000; ++i) {
      drain();
      now += 200;
      decide();
    }
    CHECK(bus == 5000 && count(PIANO_MCA_PD_FIXED, 5000, first) == 1);
  }
};

static void notification() {
  scenario = "pending notification revokes a queued PPS refresh";
  Bench b;
  b.on();
  b.queueRenew();
  b.notify();
  b.decide(false);
  b.withdraw();

  scenario = "coalesced notification and CCI read revoke the old PPS refresh";
  Bench rapid;
  rapid.on();
  rapid.queueRenew();
  rapid.notify();
  rapid.readCci(0);
  CHECK(!rapid.contract.notify_pending && piano_contract_fresh(&rapid.contract, rapid.now));
  rapid.decide(false);
  rapid.withdraw();

  scenario = "in-flight PPS ACK after notification cannot renew the session";
  Bench active;
  active.on();
  active.queueRenew();
  const uint64_t previous = active.link.st.hv_asked_ms;
  const auto reply = active.transmit();
  active.notify();
  active.decide(false);
  CHECK(active.mca.sent_write && active.mca.queue[0].property == PIANO_MCA_PPS);
  active.answer(reply);
  CHECK(active.link.st.hv_asked_ms == previous);
  active.withdraw();
}

static void ownBusBeforeSend() {
  scenario = "PMIC sees sourced VBUS while a 5 V withdrawal is queued";
  Bench b;
  b.link.cfg.own_bus = 0;  // the HV profile provides the guard even during mode changes
  b.on();
  b.queueRenew();
  b.notify();
  b.decide(false);
  b.drain();  // the lower currents, then their readback permits the 5 V write
  b.decide();
  CHECK(b.queued(PIANO_MCA_PD_FIXED, 5000));
  b.link.cfg.hv = 0;
  b.port.sourceSeen = false;
  b.port.sinkSeen = true;
  b.bus = 5000;  // our own boost is now sourcing the port
  // UCSI still has no fresh status. No new charger cycle has completed.
  b.decide(false);
  CHECK(b.link.plan.own_bus && !b.link.st.attached && !b.mca.queued);
  const size_t first = b.sent.size();
  b.readCci(0);
  b.run(20);
  b.assertNoVoltage(first);

  scenario = "fresh UCSI provider status cancels PPS after a role change";
  Bench provider;
  provider.on();
  provider.queueRenew();
  provider.port.sourceSeen = false;
  provider.bus = 5000;
  provider.publish();
  provider.decide(false);
  CHECK(provider.link.plan.own_bus && !provider.link.st.attached);
  const size_t roleChange = provider.sent.size();
  provider.drain();
  provider.run(20);
  provider.assertNoVoltage(roleChange);
}

static void bounds() {
  struct Range {uint32_t lo, hi, sourceMa, expected;};
  for (const Range r : {Range{3300, 11000, 3000, 3000}, {9000, 11000, 2379, 2350},
                        {3300, 9000, 500, 500}, {3300, 8999, 2500, 0}, {9100, 11000, 2500, 0},
                        {3200, 11000, 2500, 0}, {3300, 11100, 2500, 0},
                        {3300, 11000, 499, 0}, {9000, 9000, 2500, 0}}) {
    scenario = "9 V APDO range and advertised current";
    Bench b;
    b.link.cfg.hv_order = 0;  // isolate APDO refusal from the fixed-object fallback
    b.mca.pdo[1][0] = r.lo; b.mca.pdo[1][1] = r.hi; b.mca.pdo[1][2] = r.sourceMa;
    b.mca.pdos = 2;
    if (r.expected) {
      b.on(r.expected > 2500 ? 2500 : r.expected);
      CHECK(b.count(PIANO_MCA_PPS, piano_charge_pps_word(9000, r.expected)) == 1);
    } else {
      b.run(24);
      CHECK(b.bus == 5000 && !b.link.in.pps9_ma);
    }
  }

  scenario = "strongest eligible APDO at its advertised object position";
  Bench b;
  b.mca.pdos = 5;
  b.mca.pdo[3][0] = 3300; b.mca.pdo[3][1] = 11000; b.mca.pdo[3][2] = 4000;
  b.mca.pdo[4][0] = 3300; b.mca.pdo[4][1] = 12000; b.mca.pdo[4][2] = 5000;
  b.on();
  CHECK(b.contract.object == 4 && b.contract.ma == 3000 && b.contract.source_ma == 4000);

  scenario = "unmapped vendor RDO has only the 5 V row";
  Bench vendor;
  vendor.rdo = 0x7301f441u;
  vendor.run(25);
  CHECK(vendor.contract.last_error == PIANO_CONTRACT_RDO && !vendor.contract.valid);
  CHECK(vendor.link.in.valid & PIANO_CHG_IN_PD_UNMAPPED);
  CHECK(vendor.bus == 5000 && vendor.icl == 1500);
  vendor.assertNoVoltage(0);

  scenario = "changed firmware offer revokes PPS before UCSI publishes it";
  Bench changed;
  changed.on();
  changed.queueRenew();
  changed.mca.pdo[2][2] = 2000;
  piano_contract_offer_pdos(&changed.contract, changed.mca.pdo, changed.mca.pdos, 1);
  CHECK(piano_contract_fresh(&changed.contract, changed.now) && changed.contract.source_ma == 3000);
  changed.decide();
  changed.withdraw();

  for (uint32_t rdo : {ppsRdo(3, 9020, 2500), ppsRdo(3, 11200, 2500), ppsRdo(3, 9000, 3050),
                       ppsRdo(2, 9000, 2500), ppsRdo(7, 9000, 2500)}) {
    scenario = "PPS RDO voltage, current and object mismatch";
    Bench mismatch;
    mismatch.on();
    mismatch.queueRenew();
    mismatch.rdo = rdo;
    mismatch.publish();
    mismatch.decide();
    mismatch.withdraw();
  }
}

static void controls() {
  scenario = "mode 1 fixed-first control with both objects at 9 V";
  Bench fixed(1);
  fixed.on(2000);
  CHECK(fixed.count(PIANO_MCA_PD_FIXED, 9000) == 1 && !fixed.link.st.hv_pps);
  fixed.notify();
  fixed.decide(false);
  CHECK(!fixed.mca.queued && fixed.link.st.hv == PIANO_CHG_HV_ON && fixed.link.plan.icl_ma == 2000);
  fixed.readCci(0);

  scenario = "mode 2 fixed-only PD control";
  Bench fixedOnly;
  fixedOnly.mca.pdos = 2;
  fixedOnly.on(2000);
  CHECK(fixedOnly.count(PIANO_MCA_PD_FIXED, 9000) == 1 && !fixedOnly.link.st.hv_pps);

  scenario = "USB 5 V control in the default profile";
  Bench usb(1);
  usb.pd = false;
  usb.mca.pdos = 0;
  usb.run(24);
  CHECK(usb.bus == 5000 && usb.icl == 500);
  usb.assertNoVoltage(0);
}

static void contractLoss() {
  scenario = "UCSI freshness expires with a renewal waiting";
  Bench stale;
  stale.on();
  for (unsigned i = 0; i < 3; ++i) {
    stale.queueRenew(i == 0);
    stale.drain();
    stale.decide();
  }
  stale.queueRenew(false);
  stale.now = stale.contract.updated_ms + PIANO_CONTRACT_FRESH_MS;
  stale.decide(false);
  CHECK(piano_contract_fresh(&stale.contract, stale.now));
  CHECK(stale.queued(PIANO_MCA_PPS, piano_charge_pps_word(9000, 3000)));
  ++stale.now;
  CHECK(!piano_charge_pps_expired(&stale.link.st, stale.now));
  stale.decide(false);
  stale.withdraw();

  scenario = "connector event revokes before the next status/PDO pair";
  Bench change;
  change.on();
  change.queueRenew();
  const uint32_t gen = change.contract.generation;
  change.notify();
  change.readCci(2);  // CCI connector 1
  CHECK(change.contract.connector_event && change.contract.generation != gen && !change.contract.valid);
  change.decide(false);
  change.withdraw();

  scenario = "a timed-out UCSI command quarantines and revokes the queued refresh";
  Bench timeout;
  timeout.on();
  timeout.queueRenew();
  uint8_t request[PIANO_CONTRACT_REQUEST_MAX];
  piano_contract_refresh(&timeout.contract);
  CHECK(piano_contract_next(&timeout.contract, timeout.now, request) == 64);
  timeout.now += 1500;
  CHECK(!piano_contract_next(&timeout.contract, timeout.now, request));
  CHECK(timeout.contract.quarantined && timeout.contract.timeout_layer == 1);
  timeout.decide(false);
  timeout.withdraw();
  CHECK(piano_contract_recover_detach(&timeout.contract));
  CHECK(!timeout.contract.valid && timeout.contract.stage == PianoContractProbe);
}

static void healthHold() {
  scenario = "80/75 hold cancels refresh, disables first and survives replug and heating";
  Bench b;
  b.on();
  b.queueRenew();
  b.packs[1].socPct = 80;
  b.decide();
  CHECK(b.link.st.hold && !b.link.plan.charge);
  CHECK(b.mca.queue[0].property == PIANO_MCA_CHARGE_ENABLE && b.mca.queue[0].value == 0);
  b.withdraw();
  CHECK(!b.enable);
  const size_t first = b.sent.size();
  b.packs[1].socPct = 76;
  b.connected = b.port.sourceSeen = false;
  b.bus = 0;
  b.run(2);
  CHECK(!b.link.st.attached && b.link.st.hold && !b.enable);
  b.connected = b.port.sourceSeen = true;
  b.bus = 5000;
  b.rdo = fixedRdo(1, 3000);
  b.enable = 1;  // firmware restores its default enable on replug
  b.cycle();
  CHECK(b.link.st.hold && !b.enable);
  b.packs[0].tempDeciC = 551;
  b.run(4);
  CHECK(b.link.st.hot && b.link.st.hold && !b.enable);
  b.packs[0].tempDeciC = 300;
  b.packsFresh = false;
  b.run(5);
  CHECK(b.link.st.hold && !b.enable);
  b.packsFresh = true;
  b.packs[1].socPct = 79;
  b.run(20);
  CHECK(!b.link.st.hot && b.link.st.hold && !b.enable);
  b.assertNoVoltage(first);
  CHECK(!b.count(PIANO_MCA_CHARGE_ENABLE, 1, first));
  b.packs[1].socPct = 75;
  b.on();
  CHECK(b.count(PIANO_MCA_CHARGE_ENABLE, 1, first) == 1);
}

static void keepalive() {
  scenario = "refresh and ACK deadlines with deterministic transport jitter";
  Bench b;
  b.on();
  uint32_t timing = 0x42775323;
  for (unsigned i = 0; i < 128; ++i) {
    timing = timing * 1664525u + 1013904223u;
    const uint64_t old = b.link.st.hv_asked_ms;
    b.now = old + 3999;
    CHECK(!piano_charge_pps_due(&b.link.st, b.now));
    b.decide(false);
    CHECK(!b.mca.queued);
    b.queueRenew();
    auto reply = b.transmit();
    b.now += timing % 3000;
    b.answer(reply);
    CHECK(b.link.st.hv_asked_ms == old + 4000 && !piano_charge_pps_expired(&b.link.st, b.now));
    b.decide();
    CHECK(b.bus == 9000 && b.icl == 2500 && b.link.st.hv == PIANO_CHG_HV_ON);
  }
  CHECK(b.count(PIANO_MCA_PPS, piano_charge_pps_word(9000, 3000)) == 129);

  for (unsigned failure = 0; failure < 4; ++failure) {
    scenario = "PPS unsent expiry, ACK timeout, late ACK or firmware refusal";
    Bench lost;
    lost.on();
    lost.queueRenew();
    const uint64_t deadline = lost.link.st.hv_asked_ms + 8000;
    if (failure) {
      Reply reply = lost.transmit();
      if (failure == 1) {
        lost.now += 3000; // default MCA write timeout, earlier than the PPS watchdog
        lost.link.timeout(lost.mca);
        lost.answer(reply, true);
      } else {
        if (failure == 2) lost.now = deadline;
        else piano_contract_put32(reply.data() + 16, 1);
        lost.answer(reply);
      }
      lost.decide();
    } else {
      lost.now = deadline - 1;
      CHECK(!piano_charge_pps_expired(&lost.link.st, lost.now));
      ++lost.now;
      CHECK(piano_charge_pps_expired(&lost.link.st, lost.now));
      lost.decide(false);
    }
    CHECK(lost.link.st.hv == PIANO_CHG_HV_BLOCKED && lost.link.plan.fallback == PIANO_CHG_FALLBACK_TIMEOUT);
    lost.withdraw();
    const size_t first = lost.sent.size();
    lost.run(20);
    lost.assertNoVoltage(first);
  }
}

static void thermals() {
  scenario = "skin at 42 C keeps the source budget and 44 C latches withdrawal";
  Bench skin;
  skin.link.cfg.hv_order = 0;
  skin.on();
  skin.queueRenew();
  for (auto &t : skin.adc.milliC) t = 42843;
  skin.decide();
  CHECK(skin.skin.virtual_milli_c == 42000 && !skin.link.st.pps_skin_hot && skin.icl == 2500);
  skin.drain();
  skin.queueRenew();
  for (auto &t : skin.adc.milliC) t = 44963;
  skin.decide();
  CHECK(skin.skin.virtual_milli_c == 44000 && skin.link.st.pps_skin_hot);
  skin.withdraw();
  const size_t first = skin.sent.size();
  skin.adcAgeMs = 2 * adcPeriodMs + 1;
  skin.run(18);
  CHECK(!skin.skin.virtual_valid && skin.link.st.pps_skin_hot);
  skin.assertNoVoltage(first);
  skin.adcAgeMs = 0;
  for (auto &t : skin.adc.milliC) t = 42841;
  skin.on();  // skin proxy is now just below 42 C
  CHECK(!skin.link.st.pps_skin_hot);

  for (auto role : {PIANO_BOARD_TEMP_CONNECTOR, PIANO_BOARD_TEMP_CONNECTOR2, PIANO_BOARD_TEMP_CHARGER}) {
    scenario = "connector and charger thresholds, hard hold and stale ADC";
    Bench hot;
    hot.link.cfg.hv_order = 0;
    const bool charger = role == PIANO_BOARD_TEMP_CHARGER;
    hot.on();
    hot.queueRenew();
    hot.boardTemp(role, charger ? 75000 : 50000);
    hot.decide();
    hot.withdraw();
    hot.on(1600);
    hot.queueRenew();
    hot.boardTemp(role, charger ? 85000 : 60000);
    hot.decide();
    CHECK(charger ? hot.link.st.chgr_hot : hot.link.st.conn_hot);
    hot.withdraw();
    const size_t first = hot.sent.size();
    hot.adcAgeMs = 3 * adcPeriodMs + 1;
    hot.run(20);
    CHECK(!hot.board.valid && (charger ? hot.link.st.chgr_hot : hot.link.st.conn_hot));
    CHECK(hot.icl <= (charger ? 500 : 100));
    hot.assertNoVoltage(first);
    hot.adcAgeMs = 0;
    hot.boardTemp(role, charger ? 74999 : 49999);
    hot.on();
    CHECK(!hot.link.st.chgr_hot && !hot.link.st.conn_hot);
  }

  for (unsigned age : {2 * adcPeriodMs + 1, 3 * adcPeriodMs + 1}) {
    scenario = "stale exported ADC samples revoke the 3 A PPS request";
    Bench stale;
    stale.on();
    stale.run(18);  // give the ADC clock room for an aged, nonzero timestamp
    stale.queueRenew();
    stale.adcAgeMs = age;
    stale.decide();
    CHECK(!stale.skin.virtual_valid);
    CHECK(bool(stale.board.valid) == (age <= 3 * adcPeriodMs));
    stale.withdraw();
    stale.on(1600);  // fresh pack telemetry suffices for the lower row
  }

  for (unsigned source = 0; source < 5; ++source) {
    scenario = "pack, NTC, MCA battery temperature or missing pack telemetry withdraws PPS";
    Bench hot;
    hot.on();
    hot.queueRenew();
    switch (source) {
    case 0: hot.packs[0].tempDeciC = 460; break;
    case 1: hot.packs[1].tempDeciC = 149; break;
    case 2: hot.boardTemp(PIANO_BOARD_TEMP_BATTERY, 55000); break;
    case 3: hot.fwTemp = 55; break;
    case 4: hot.packsFresh = false; break;
    }
    hot.decide();
    hot.withdraw();
    CHECK(hot.link.st.hot == (source == 2 || source == 3));
    CHECK(hot.enable == (source != 2 && source != 3 && source != 4));
  }
}

static void isolation() {
  scenario = "buck codec rejects pump-range, QC pulse and MiPPS writes";
  Bench b;
  for (uint32_t word : {piano_charge_pps_word(11000, 2500), piano_charge_pps_word(9000, 3050),
                        piano_charge_pps_word(5000, 1500), piano_charge_pps_word(9000, 450)}) {
    CHECK(!piano_charge_write_allowed(&b.link.cfg, PIANO_CHG_PPS, word, 4));
    CHECK(piano_mca_queue(&b.mca, PIANO_MCA_PPS, word, 4) == -1);
  }
  const uint8_t verify[] = {1, 0, 0, 0};
  CHECK(piano_mca_queue(&b.mca, PIANO_MCA_VERIFY, 1, 4) == -1);
  CHECK(piano_mca_aux_request(&b.mca, 1, PIANO_MCA_VERIFY, verify, sizeof verify) == -1);
  CHECK(piano_mca_queue(&b.mca, PIANO_MCA_QC_PULSE, 0x20, 4) == -1);

  scenario = "unproven CP-off defers both raise and withdrawal";
  b.cpOff = false;
  b.run(25);
  b.assertNoVoltage(0);
  b.cpOff = true;
  b.on();
  b.queueRenew();
  b.cpOff = false;
  b.decide();
  CHECK(b.link.st.volt_want_prop == PIANO_MCA_PD_FIXED);
  const size_t first = b.sent.size();
  b.drain();
  b.run(3);
  b.assertNoVoltage(first);
  b.cpOff = true;
  b.decide();
  b.withdraw();

  for (bool wet : {false, true}) {
    scenario = "LPD or DTPT alert withdraws PPS and inhibits charging";
    Bench fault;
    fault.on();
    fault.queueRenew();
    fault.wet = wet;
    fault.dtpt = !wet;
    fault.decide();
    fault.withdraw();
    CHECK(!fault.enable && fault.link.plan.why_off == PIANO_CHG_OFF_FAULT);
  }
}

int main() {
  bounds();
  controls();
  notification();
  contractLoss();
  healthHold();
  keepalive();
  thermals();
  ownBusBeforeSend();
  isolation();
}
