// SPDX-License-Identifier: BSD-2-Clause-Patent
// Build: clang++ -std=c++20 -Wall -Wextra -Werror -Wno-c99-designator -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -D_Static_assert=static_assert -I.. -I../../include -x c++ power_buck_health_stress_host.cpp ../ChargePolicy.c ../PianoMca.c -o /tmp/power_buck_health_stress_host && /tmp/power_buck_health_stress_host
//
// Simulated time and synthetic firmware. Exercise the host policy, MCA wire
// codec and gauge I2C reads with the pump off. UCSI enters at the publication
// boundary of an agreeing connector-status pair.
#include "ChargeLink.h"
#include "gauge_model.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>

using namespace pianopower;

static const char *scenario;
static unsigned checks;
#define CHECK(expr) do { \
  ++checks; \
  if (!(expr)) {std::fprintf(stderr, "%s (line %d): %s\n", scenario, __LINE__, #expr); std::exit(1);} \
} while (0)

struct Adapter {
  const char *name;
  int type;
  unsigned hv, rpBits, initialMa;
};

constexpr Adapter sdp{"5 V SDP", PIANO_CHG_T_SDP, 0, 8, 500};
constexpr Adapter rp{"5 V 3 A Rp", PIANO_CHG_T_DCP, 0, 2, 3000};
constexpr Adapter fixed{"fixed PD 9 V", PIANO_CHG_T_PD, 1, 2, 2000};
constexpr Adapter pps{"PPS 9 V", PIANO_CHG_T_PPS, 2, 2, 2500};
constexpr Adapter qc2{"QC2 9 V", PIANO_CHG_T_HVDCP, 1, 2, 1200};
constexpr Adapter qc3{"QC3 9 V", PIANO_CHG_T_HVDCP3, 1, 2, 1600};

using Reply = std::array<uint8_t, PIANO_MCA_RESPONSE_BYTES>;
constexpr uint32_t fixed5Rdo = 0x1304b12cu;
constexpr uint32_t vendor5Rdo = 0x7301f441u;

struct Bench {
  Adapter adapter;
  ChargeLink link;
  PianoMca mca{};
  PianoChargeContract contract{};
  piano_board_temps board{};
  piano_skin_temps skin{};
  PortState port{};
  test::Gauge gauges[2];
  GaugeReading packs[2]{};
  uint32_t pdos[7][3] = {{5000, 5000, 3000}};
  uint64_t now = 1000, packSampleMs = 0;
  uint32_t rdo = fixed5Rdo, bus = 5000, icl = 100, fcc = 500, fv = 4400, enable = 1;
  unsigned ppsWrites = 0, raises = 0, withdrawals = 0, stops = 0, resumes = 0;
  unsigned maxIcl = 0, sourceLimit = 3000, aiclResult = 0, aiclReruns = 0;
  bool ignoreHvAicl = false, refuseHvAicl = false;
  bool aiclStatusReadable = true, aiclEnabled = false, aiclReportsCurrent = true, pdosReadable = true;
  bool connected = true, vendorFallback = false, expectHeld = false, cpOff = true;
  bool verifyBusy = false, pdVerified = false, typeVerified = false, exchangeCurrent = false;

  bool failedExchange = false;
  bool refusePps = false, refuseFixed = false;
  unsigned fixedAttempts = 0;

  explicit Bench(Adapter source, bool daily = false, bool mipps = false, bool pump = false) : adapter(source) {
    if (pd()) {
      pdos[1][0] = adapter.hv == 2 ? 3300 : 9000;
      pdos[1][1] = adapter.hv == 2 ? 11000 : 9000;
      pdos[1][2] = adapter.hv == 2 ? 5000 : adapter.initialMa;
    }
    piano_contract_init(&contract);
    piano_contract_link(&contract, 1);
    piano_contract_allow_firmware_pdos(&contract, 1);
    piano_mca_init(&mca, 1, adapter.hv != 0);
    mca.links = 1;
    mca.board_allowed = 1;
    mca.board_done = 7;
    LinkOptions options;
    options.strictContract = options.sourceMax = options.hvCaps = options.fvHot = true;
    options.health = !daily;
    options.stockTable = daily;
    options.mippsRequired = mipps;
    options.cpMca = options.cpFull = pump;
    options.hvOrder = daily;
    options.hv = adapter.hv;
    options.qc = piano_charge_is_qc(adapter.type);
    options.rp = true;
    options.rpMax = 3000;
    options.kick = false;
    link.configure(mca, options);
    CHECK(!link.healthRefused && !link.cfg.qc3);
    CHECK(!piano_mca_write_allowed_for(&mca, PIANO_MCA_QC_PULSE, 0x20, 4));
    CHECK(!piano_mca_write_allowed_for(&mca, PIANO_MCA_PPS, piano_charge_pps_word(9000, 3050), 4));

    board.version = PIANO_BOARD_TEMPS_VERSION;
    board.valid = 15;
    board.state = PIANO_BOARD_TEMPS_RUNNING;
    for (auto &t : board.milli_c) t = 30000;
    skin.version = PIANO_SKIN_TEMPS_VERSION;
    skin.virtual_valid = 1;
    skin.virtual_milli_c = 30000;
    port.ok = true;
    port.rpBits = uint8_t(adapter.rpBits);
    for (auto &g : gauges) test::fillGauge(g, 3900, 300, 60, 3000, 5000, 300, 0);
  }

  bool pd() const {return adapter.type == PIANO_CHG_T_PD || adapter.type == PIANO_CHG_T_PPS;}
  unsigned ibus() const {return aiclEnabled && aiclResult ? std::min(icl, aiclResult) : icl;}

  void soc(int a, int b) {
    gauges[0].regs[kGaugeSoc] = uint16_t(a);
    gauges[1].regs[kGaugeSoc] = uint16_t(b);
  }

  void sample() {
    for (unsigned i = 0; i < 2; ++i) {
      I2cBus busIo(gauges[i].io());
      packs[i] = readGauge(busIo);
      CHECK(gauges[i].sda() && gauges[i].scl());
    }
    packSampleMs = now;
  }

  void cable(bool attached) {
    connected = attached;
    bus = attached ? 5000 : 0;
    rdo = attached ? fixed5Rdo : 0;
    aiclEnabled = false;
    aiclResult = 0;
  }

  void reportVendor5V() {
    // cp-first2: a readable list with vSafe5V at slot 2 and an unmapped object-7 RDO.
    const uint32_t offer[][3] = {{12000, 12000, 3000}, {5000, 5000, 3000}, {15000, 15000, 2000}, {20000, 20000, 1500}};
    for (unsigned i = 0; i < 4; ++i)
      for (unsigned j = 0; j < 3; ++j) pdos[i][j] = offer[i][j];
    rdo = vendor5Rdo;
  }

  void publish() {
    if (contract.quarantined) return;
    piano_contract_offer_pdos(&contract, mca.pdo, mca.pdos, connected && pd());
    contract.stage_pdos = 0;
    contract.stage_connected = contract.stage_sink = connected;
    contract.stage_pd = connected && pd();
    contract.stage_rdo = contract.stage_pd ? rdo : 0;
    piano_contract_publish(&contract, now);
  }

  LinkOutcome decide() {
    port.sourceSeen = port.attached = connected;
    LinkView view;
    view.nowMs = now;
    view.chargerPdUp = view.safetyFresh = view.dtptValid = true;
    view.cpOff = cpOff;
    view.mippsBusy = verifyBusy;
    view.mippsCurrent = exchangeCurrent;
    view.mippsFailed = failedExchange;
    view.chargerPdUpMs = 1;
    view.contract = &contract;
    view.board = &board;
    view.skin = &skin;
    view.port = &port;
    view.packs = packs;
    view.packsFresh = packSampleMs && now - packSampleMs <= 45000;
    view.packsMs = packSampleMs;
    LinkOutcome outcome;
    link.step(mca, view, outcome);
    CHECK(!outcome.resync && !outcome.refused && !outcome.full);
    return outcome;
  }

  Reply request(uint8_t (&wire)[PIANO_MCA_REQUEST_BYTES], uint32_t opcode) {
    CHECK(piano_mca_next(&mca, wire) == sizeof wire);
    CHECK(piano_contract_u32(wire + 8) == opcode);
    Reply reply{};
    piano_contract_put32(reply.data(), PIANO_MCA_OWNER);
    piano_contract_put32(reply.data() + 4, PIANO_MCA_TYPE_REQUEST);
    piano_contract_put32(reply.data() + 8, opcode);
    piano_contract_put32(reply.data() + 12, piano_contract_u32(wire + 12));
    piano_contract_put32(reply.data() + 20, piano_contract_u32(wire + 16));
    return reply;
  }

  void readCycle() {
    if (mca.cursor >= McaFields) piano_mca_refresh(&mca);
    const uint32_t before = mca.cycles;
    for (unsigned i = 0; mca.cycles == before; ++i) {
      CHECK(i < McaFields);
      uint8_t wire[PIANO_MCA_REQUEST_BYTES];
      auto reply = request(wire, PIANO_MCA_OP_READ);
      uint8_t *payload = reply.data() + 24;
      uint32_t value = 0;
      const uint32_t property = piano_contract_u32(wire + 12);
      switch (property) {
        case PIANO_MCA_BUS_VOLTAGE: value = bus * 1000; break;
        case PIANO_MCA_BUS_CURRENT: value = ibus() * 1000; break;
        case PIANO_MCA_REAL_TYPE:
          value = connected ? (typeVerified ? PIANO_CHG_T_PD_VERIFY : adapter.type) : PIANO_CHG_T_UNKNOWN;
          break;
        case PIANO_MCA_ICL: value = icl; break;
        case PIANO_MCA_AICL_ENABLE: value = aiclEnabled && !(ignoreHvAicl && bus == 9000); break;
        case PIANO_MCA_AICL_STATUS:
          if (!aiclStatusReadable) piano_contract_put32(reply.data() + 16, 1);
          value = aiclResult;
          break;
        case PIANO_MCA_CHARGE_ENABLE: value = enable; break;
        case PIANO_MCA_TERM_VOLT: value = piano_charge_fv_raw(fv); break;
        case PIANO_MCA_PD_STATE: value = connected && pd() ? 2 : 0; break;
        case PIANO_MCA_PD_VERIFIED:
          CHECK((mca.cp_mca || mca.pd_mipps) && pd());
          value = pdVerified;
          break;
        case PIANO_MCA_PDOS:
          if (!pdosReadable) piano_contract_put32(reply.data() + 16, 1);
          else if (connected && pd()) {
            for (unsigned j = 0; j < 7; ++j)
              for (unsigned k = 0; k < 3; ++k)
                piano_contract_put32(payload + (j * 3 + k) * 4, pdos[j][k]);
            continueRead(reply, before);
            continue;
          }
          break;
        case PIANO_MCA_VERIFY: value = verifyBusy; break;
        case PIANO_MCA_LPD_STATUS: break;
        default: piano_contract_put32(reply.data() + 16, 1); break;
      }
      piano_contract_put32(payload, value);
      continueRead(reply, before);
    }
    publish();
  }

  void continueRead(const Reply &reply, uint32_t before) {
    const int rc = piano_mca_receive(&mca, reply.data(), reply.size());
    CHECK(rc == (mca.cycles == before ? McaAnswer : McaCycleDone));
  }

  Reply transmit() {
    CHECK(mca.queued && !mca.in_flight);
    if (link.cfg.mipps_required) CHECK(!link.checkPdAuth(mca, exchangeCurrent, failedExchange && !verifyBusy));
    const auto write = mca.queue[0];
    CHECK(piano_charge_write_allowed(&link.cfg, write.property, write.value, write.bytes));
    uint8_t wire[PIANO_MCA_REQUEST_BYTES];
    auto reply = request(wire, PIANO_MCA_OP_WRITE);
    link.sent(mca);
    const uint32_t value = piano_contract_u32(wire + 20);
    CHECK(piano_contract_u32(wire + 12) == write.property && value == write.value);
    if (expectHeld && enable) CHECK(write.property == PIANO_MCA_CHARGE_ENABLE && value == 0);
    switch (write.property) {
      case PIANO_MCA_ICL:
        icl = value;
        maxIcl = std::max(maxIcl, icl);
        break;
      case PIANO_MCA_AICL_ENABLE:
        CHECK(((!contract.valid && bus < 6000) || (link.cfg.stock_table && contract.valid && (bus < 6000 || bus == 9000))) && value == 1 && write.bytes == 1);
        if (refuseHvAicl && bus == 9000) piano_contract_put32(reply.data() + 16, 1);
        else aiclEnabled = true;
        break;
      case PIANO_MCA_RERUN_AICL:
        CHECK(((!contract.valid && bus < 6000) || (link.cfg.stock_table && contract.valid && (bus < 6000 || bus == 9000))) && aiclEnabled && value == 1 && write.bytes == 1);
        aiclResult = aiclReportsCurrent ? std::min(sourceLimit, icl) : 0;
        ++aiclReruns;
        break;
      case PIANO_CHG_ITERM: CHECK(link.cfg.cp_full); break;
      case PIANO_MCA_FCC: fcc = value; break;
      case PIANO_MCA_TERM_VOLT: fv = value; break;
      case PIANO_MCA_CHARGE_ENABLE:
        CHECK(!value || !expectHeld);
        enable = value;
        if (enable) ++resumes;
        else ++stops;
        break;
      case PIANO_MCA_PPS: {
        const uint32_t ma = (value & 0xffff) * 50;
        const auto offer = std::find_if(std::begin(pdos), std::end(pdos), [ma](const auto &pdo) {
          return pdo[0] < 9000 && pdo[1] >= 9000 && ma <= pdo[2];
        });
        CHECK(adapter.hv == 2 && value >> 16 == 450 && ma >= 500 && ma <= 3000 && offer != std::end(pdos));
        CHECK(link.plan.charge && !expectHeld && fv == (bus == 5000 && !link.cfg.cp_full ? 4400u : 4480u));
        if (bus == 5000) {checkBarrier(); ++raises;}
        CHECK(!link.cfg.mipps_required || ChargeLink::pdAuthenticated(mca, exchangeCurrent) || (failedExchange && !verifyBusy));
        ++ppsWrites;
        if (refusePps) {
          piano_contract_put32(reply.data() + 16, 1);
          break;
        }
        bus = 9000;
        rdo = uint32_t(offer - pdos + 1) << 28 | 450u << 9 | ma / 50;
        break;
      }
      case PIANO_MCA_PD_FIXED: case PIANO_MCA_QC_VOLT:
        CHECK(connected && (value == 5000 || value == 9000));
        checkBarrier();
        if (value == 9000) {
          CHECK(!link.cfg.mipps_required || ChargeLink::pdAuthenticated(mca, exchangeCurrent) || (failedExchange && !verifyBusy));
          CHECK(link.plan.charge && !expectHeld && fv == (link.cfg.cp_full ? 4480u : 4400u));
          ++fixedAttempts;
          if (refuseFixed) {
            piano_contract_put32(reply.data() + 16, 1);
            break;
          }
          ++raises;
        } else ++withdrawals;
        bus = value;
        rdo = fixed5Rdo;
        if (pd() && bus == 9000) {
          auto offer = std::find_if(std::begin(pdos), std::end(pdos), [](const auto &pdo) {
            return pdo[0] == 9000 && pdo[1] == 9000;
          });
          CHECK(offer != std::end(pdos));
          const auto object = uint32_t(offer - pdos + 1);
          rdo = object << 28 | ((*offer)[2] / 10) << 10 | (*offer)[2] / 10;
        }
        if (bus == 5000 && vendorFallback) reportVendor5V();
        break;
      default: CHECK(false);  // The buck has no SC8541, MiPPS or QC pulse writes.
    }
    return reply;
  }

  void checkBarrier() const {
    CHECK(icl <= 500 && fcc <= 500 && link.in.icl_ma <= 500);
  }

  void answer(const Reply &reply, bool late = false) {
    CHECK(piano_mca_receive(&mca, reply.data(), reply.size()) == (late ? McaLateWritten : McaWritten));
    link.answered(mca, now, late);
  }

  void drainWrites() {
    while (mca.queued) answer(transmit());
    if (bus == 9000) CHECK(icl <= 2500);
  }

  void tick(uint64_t elapsed = 5000) {
    now += elapsed;
    sample();
    readCycle();
    CHECK(decide().decided);
    drainWrites();
  }

  void ticks(unsigned count) {
    for (unsigned i = 0; i < count; ++i) tick();
  }

  void startCharging() {
    for (unsigned i = 0; i < 80; ++i) {
      tick(1000);
      if (icl == adapter.initialMa && (!adapter.hv || link.st.hv == PIANO_CHG_HV_ON)) break;
    }
    if (!enable || icl != adapter.initialMa || bus != (adapter.hv ? 9000u : 5000u))
      std::fprintf(stderr, "attach state: VBUS=%u ICL=%u/%u FCC=%u FV=%u enable=%u HV=%u fallback=%u\n",
                   bus, icl, adapter.initialMa, fcc, fv, enable, link.st.hv, link.plan.fallback);
    CHECK(enable && icl == adapter.initialMa && bus == (adapter.hv ? 9000u : 5000u));
  }

  void checkHeld() const {
    CHECK(link.st.hold && link.plan.why_off == PIANO_CHG_OFF_LIMIT && !link.plan.charge && !enable);
  }
};

static void healthStress(Adapter adapter) {
  scenario = adapter.name;
  Bench b(adapter);
  b.soc(79, 78);
  b.startCharging();

  // The higher pack is the one at 80%, even though the pack average is below it.
  b.soc(78, 80);
  b.expectHeld = true;
  b.tick(adapter.hv == 2 ? b.link.st.hv_asked_ms + 4000 - b.now : 1000);
  b.checkHeld();
  CHECK(b.stops == 1 && !b.resumes);

  // Over two hours of ordinary 5 s cycles for each source. Include the full
  // hold band, temperature transitions, and cable loss with a live inhibit.
  const unsigned raises = b.raises, ppsWrites = b.ppsWrites;
  for (unsigned i = 0; i < 1500; ++i) {
    b.soc(75, 79 - int(i % 4));
    if (i == 100 || i == 900) b.cable(false);
    if (i == 103 || i == 907) b.cable(true);
    if (i == 200) b.gauges[0].regs[kGaugeTemperature] = 2732 + 480;
    if (i == 300) b.gauges[0].regs[kGaugeTemperature] = 2732 + 550;
    if (i == 500) b.gauges[0].regs[kGaugeTemperature] = 2732 + 459;
    b.tick();
    b.checkHeld();
    CHECK(b.raises == raises && b.ppsWrites == ppsWrites && !b.resumes);
    if (i >= 10) CHECK(b.bus == (b.connected ? 5000u : 0u));
    if (i == 250 || i == 350) CHECK(b.fv == 4060);
    if (i == 501) CHECK(b.fv == 4400);
  }
  CHECK(b.withdrawals == (adapter.hv ? 1u : 0u));
  b.expectHeld = false;
  b.gauges[0].regs[kGaugeTemperature] = 2732 + 300;
  b.soc(74, 75);
  b.tick();
  CHECK(b.enable && !b.link.st.hold && b.resumes == 1);
  b.startCharging();

  b.soc(81, 76);
  b.expectHeld = true;
  b.tick(1000);
  b.checkHeld();
  CHECK(b.stops == 2);
}

static void detachedHealth() {
  scenario = "health inhibit without a cable";
  Bench b(sdp);
  b.cable(false);
  b.soc(79, 80);
  b.expectHeld = true;
  b.tick();
  b.checkHeld();
  CHECK(b.stops == 1);

  // Firmware can restore the enable bit while disconnected. Reassert the hold
  // after the normal readback threshold, before the next cable attach.
  b.enable = 1;
  b.soc(78, 77);
  b.ticks(2);
  b.checkHeld();
  CHECK(b.stops == 2);
  b.cable(true);
  b.tick();
  b.checkHeld();
  CHECK(!b.resumes);
}

static void ppsCadence() {
  scenario = "PPS 4 s cadence";
  Bench b(pps);
  b.startCharging();
  for (unsigned i = 0; i < 1800; ++i) {
    const uint64_t last = b.link.st.hv_asked_ms;
    const unsigned writes = b.ppsWrites;
    b.now = last + 3999;
    if (b.now - b.packSampleMs >= 30000) b.sample();
    b.readCycle();
    CHECK(b.decide().decided);
    b.drainWrites();
    CHECK(b.ppsWrites == writes);
    ++b.now;
    CHECK(b.decide().decided);
    b.drainWrites();
    CHECK(b.ppsWrites == writes + 1 && b.link.st.hv_asked_ms == b.now);
    CHECK(b.contract.protocol == PIANO_CONTRACT_PPS && b.contract.mv == 9000 && b.contract.ma == 3000);
    CHECK(b.bus == 9000 && b.icl == 2500 && b.enable && b.raises == 1 && !b.withdrawals);
  }
}

enum class PpsFault { silent, late, expired, apdoDrop };

static void ppsWithdrawal(PpsFault fault, const char *name) {
  scenario = name;
  Bench b(pps);
  b.startCharging();
  b.tick(0);  // Finish the current-limit readback before advancing to the worker deadline.
  const auto last = b.link.st.hv_asked_ms;
  b.now = last + 4000;
  if (fault == PpsFault::apdoDrop) {
    for (auto &field : b.pdos[1]) field = 0;
    b.vendorFallback = true;
    b.tick(0);
    CHECK(!b.contract.valid && b.ppsWrites == 1);
  } else {
    CHECK(b.decide().decided && b.mca.queued == 1 && b.mca.queue[0].property == PIANO_MCA_PPS);
    if (fault == PpsFault::expired) {
      // Stall the worker with an unsent refresh; the watchdog revokes it at 8 s.
      b.now = last + 7999;
      CHECK(!b.decide().decided && b.mca.queued == 1);
      ++b.now;
      CHECK(b.decide().decided);
      b.drainWrites();
      CHECK(b.ppsWrites == 1);
    } else {
      const auto reply = b.transmit();
      b.now += 3000;  // The owner's default MCA write timeout.
      b.link.timeout(b.mca);
      CHECK(b.mca.last_result == -60 && b.link.st.pps_failed);
      if (fault == PpsFault::late) {
        b.now = last + 8000;
        b.answer(reply, true);
        CHECK(b.mca.late_answers == 1 && b.link.st.pps_failed && b.link.st.hv_asked_ms == last);
      }
    }
  }
  const unsigned writes = b.ppsWrites;
  for (unsigned i = 0; i < 15; ++i) {
    b.tick(1000);
    CHECK(b.ppsWrites == writes && b.raises == 1);
    if (i >= 4) CHECK(b.bus == 5000 && b.icl > 100);
  }
  CHECK(b.withdrawals == 1 && b.link.st.hv == PIANO_CHG_HV_BLOCKED);
  CHECK(b.link.st.volt_set_prop == PIANO_CHG_PD_FIXED && b.link.st.volt_want_prop == PIANO_CHG_PD_FIXED);
  CHECK(b.enable);
  if (b.vendorFallback) {
    CHECK(b.contract.rdo == vendor5Rdo && b.mca.pdos == 4);
    CHECK((b.link.in.valid & PIANO_CHG_IN_PD_UNMAPPED) && b.link.in.rdo_object == 7);
  }
  b.ticks(60);
  CHECK(b.bus == 5000 && b.icl == (b.vendorFallback ? 1500u : 3000u));
  CHECK(b.ppsWrites == writes && b.withdrawals == 1);
}

static void gaugeRecovery() {
  scenario = "dual gauge glitch and NACK";
  Bench b(pps);
  b.soc(74, 76);
  auto &a = b.gauges[0];
  auto &other = b.gauges[1];
  // Corrupt voltage accompanied by an apparently good SOC from that pack.
  // Leave it broken past the 9 V entry delay to prove the gauges gate entry.
  a.regs[kGaugeVoltage] = 0xffff;
  b.ticks(5);
  CHECK(!b.packs[0].ok && b.packs[1].ok && !(b.link.in.valid & PIANO_CHG_IN_GAUGES));
  CHECK(!b.ppsWrites && b.bus == 5000);
  a.regs[kGaugeVoltage] = 3900;
  a.regs[kGaugeCurrent] = 0x7fff;
  b.tick();
  CHECK(!b.packs[0].ok && b.packs[1].ok && !(b.link.in.valid & PIANO_CHG_IN_GAUGES));
  CHECK(!b.ppsWrites && b.bus == 5000);
  a.replies[kGaugeVoltage] = {0xffff, 3900};
  a.replies[kGaugeCurrent] = {0x7fff, 300};
  other.replies[kGaugeSoc] = {0xffff, 76};
  other.replies[kGaugeAverageCurrent] = {0x8000, 300};
  other.nackReadNumber = other.reads + 2;
  other.nackOnce = true;
  b.tick();
  CHECK(b.packs[0].ok && b.packs[1].ok && !other.nackReadNumber);
  CHECK(b.packs[0].wordRereads == 2 && b.packs[1].wordRereads == 2);
  CHECK(b.link.in.vbat_max_mv == 3900 && b.link.in.ibat_ma == 600 && b.link.in.soc_max_pct == 76);
  CHECK(b.packs[1].averageMa == 300);
  b.startCharging();

  const unsigned resumes = b.resumes;
  b.soc(80, 79);
  b.expectHeld = true;
  b.tick(1000);
  b.checkHeld();
  const unsigned writes = b.ppsWrites;
  b.soc(76, 75);
  a.regs[kGaugeCurrent] = 0x7fff;
  other.present = false;
  b.tick();
  CHECK(!b.packs[0].ok && b.packs[1].error == I2cResult::nackAddress);
  CHECK(!(b.link.in.valid & PIANO_CHG_IN_GAUGES));
  b.checkHeld();
  CHECK(b.ppsWrites == writes);
  a.regs[kGaugeCurrent] = 300;
  other.present = true;
  b.tick();
  CHECK(b.link.in.soc_max_pct == 76 && b.link.in.ibat_ma == 600);
  b.checkHeld();
  b.expectHeld = false;
  b.soc(75, 74);
  b.tick();
  CHECK(b.enable && !b.link.st.hold && b.resumes == resumes + 1);
}

static void hotFloat() {
  scenario = "hot float hysteresis";
  Bench b(pps);
  b.startCharging();
  auto &warm = b.gauges[1];
  warm.regs[kGaugeVoltage] = 4055;
  const auto temperature = [&](int deciC) {
    warm.regs[kGaugeTemperature] = uint16_t(2732 + deciC);
    b.tick(1000);
  };
  temperature(479);
  CHECK(b.link.st.hv != PIANO_CHG_HV_ON && b.fv == 4400 && b.enable && !b.link.st.term_hot);
  temperature(480);
  CHECK(b.fv == 4060 && !b.enable && b.link.st.term_hot && b.link.st.fv_hold);
  CHECK(b.link.plan.why_off == PIANO_CHG_OFF_WARM_FV);
  warm.regs[kGaugeVoltage] = 3910;
  temperature(460);
  CHECK(b.fv == 4060 && !b.enable && b.link.st.fv_hold && b.bus == 5000);
  warm.regs[kGaugeVoltage] = 3909;
  temperature(460);
  CHECK(b.fv == 4060 && b.enable && !b.link.st.fv_hold);
  warm.regs[kGaugeVoltage] = 4055;
  temperature(460);
  CHECK(b.fv == 4060 && !b.enable && b.link.st.fv_hold);
  temperature(459);
  CHECK(b.fv == 4400 && b.enable && !b.link.st.term_hot && !b.link.st.fv_hold && b.bus == 5000);
  temperature(300);
  b.startCharging();
}

static void defaults() {
  scenario = "daily defaults";
  const LinkOptions options;
  CHECK(options.stopPct == 80 && options.resumePct == 75 && !options.qc3);
  PianoChargeConfig cfg{};
  piano_charge_config_default(&cfg);
  CHECK(cfg.stop_pct == 80 && cfg.resume_pct == 75);
  // Boot argument defaults belong to the kext translation unit.
  std::ifstream source("../PianoPower.cpp");
  CHECK(source.is_open());
  const std::string code{std::istreambuf_iterator<char>(source), std::istreambuf_iterator<char>()};
  for (const char *setting : {"gArgs.b4pd = bootArg(\"piano-power-b4pd\", 0) == 1;",
                              "gArgs.cp = bootArg(\"piano-power-cp\", chargeimage::defaults.cp) == 1;",
                              "gArgs.cpAuto = gArgs.cpMca && bootArg(\"piano-power-cp-auto\", chargeimage::defaults.cpAuto) == 1;",
                              "o.sourceMax = true;",
                              "gArgs.healthStop = bootArg(\"piano-power-health-stop\", 80);",
                              "gArgs.healthResume = bootArg(\"piano-power-health-resume\", 75);"})
    CHECK(code.find(setting) != std::string::npos);
}

static void androidPdCapture() {
  // Android all:30109–30231 for events. The fixed PDO list is Pad1 fallback's MCA read, since Android's perf
  // summary has no PDO payload. Mix in a test APDO to exercise fixed 9 V preference.
  scenario = "Android 5 V AICL and verification before fixed 9 V";
  Bench b({"5 V/3 A and 9 V/3 A PD", PIANO_CHG_T_PD, 1, 2, 3000}, true, true);
  b.pdos[2][0] = 3300;
  b.pdos[2][1] = 11000;
  b.pdos[2][2] = 3000;
  CHECK(b.icl == 100 && !b.mca.cp_mca && b.mca.pd_mipps);
  b.tick();
  CHECK(b.aiclEnabled && b.icl <= 500 && b.raises == 0);
  b.verifyBusy = true;
  b.ticks(3);
  CHECK(b.link.plan.ladder == PIANO_CHG_LAD_MIPPS && b.icl == 3000 && b.fcc == 3000 &&
        b.aiclReruns == 1 && b.aiclResult == 3000 && b.raises == 0);
  b.pdVerified = true;
  b.tick();
  CHECK(b.raises == 0);
  b.typeVerified = true;
  b.tick();  // VERIFY_PROCESS is still set.
  CHECK(b.raises == 0);
  b.verifyBusy = false;
  b.tick();  // Cached type/PD_VERIFIED without this attachment's exchange.
  CHECK(b.raises == 0 && b.link.plan.fallback == PIANO_CHG_FALLBACK_AUTH);
  b.exchangeCurrent = true;
  b.tick();  // 500 mA before the voltage write.
  CHECK(b.icl <= 500 && b.fcc <= 500 && b.raises == 0);

  b.now += 1000;
  b.sample();
  b.readCycle();
  CHECK(b.decide().decided && b.link.st.volt_want_prop == PIANO_CHG_PD_FIXED && b.link.st.volt_want_value == 9000);
  CHECK(b.mca.queued && b.link.checkPdAuth(b.mca, false));  // Cancel a queued raise if attach proof is withdrawn before send.
  b.exchangeCurrent = false;
  CHECK(b.decide().decided);
  b.drainWrites();
  CHECK(b.raises == 0 && b.bus == 5000);
  b.exchangeCurrent = true;
  b.ticks(6);
  CHECK(b.raises == 1 && b.bus == 9000 && b.link.in.contract_protocol == 1 &&
        b.link.plan.icl_why == PIANO_CHG_ICL_9V && b.icl == 1600 && b.fcc == 3200);

  scenario = "Android PPS source with a validated APDO at 9 V";
  Bench apdo(pps, true, true);
  apdo.exchangeCurrent = apdo.pdVerified = apdo.typeVerified = true;
  for (unsigned i = 0; i < 6; ++i) apdo.tick(1000);
  CHECK(apdo.ppsWrites && apdo.link.in.contract_protocol == 2 && apdo.link.plan.icl_why == PIANO_CHG_ICL_9V);
  CHECK(apdo.icl == 2500 && apdo.fcc == PIANO_CHG_FCC_HV_MAX);
  apdo.tick(1000);
  const unsigned scans = apdo.aiclReruns;
  CHECK(scans > 0);
  for (unsigned i = 0; i < 16; ++i) apdo.tick(1000);
  CHECK(apdo.aiclReruns == scans && apdo.icl == 2500);
}

static void stuckHvAicl() {
  scenario = "fixed 9 V AICL reads zero after the enable";
  for (bool refuse : {false, true}) {
    Bench b(fixed, true);
    b.ignoreHvAicl = true;
    b.refuseHvAicl = refuse;
    b.verifyBusy = true;
    b.ticks(4);
    CHECK(b.aiclEnabled && b.link.st.aicl_enabled && b.bus == 5000);
    b.verifyBusy = false;
    while (b.bus == 5000 && b.now < 60000) b.tick(500);
    CHECK(b.bus == 9000);
    b.tick(500);
    CHECK(b.icl < 1600);
    for (unsigned i = 0; i < 7; ++i) b.tick(500);
    if (refuse) CHECK(b.link.st.tries[PIANO_CHG_S_AICL] == 3 && b.icl == 1600);
    else CHECK(b.icl < 1600);
    for (unsigned i = 0; i < 14; ++i) b.tick(500);
    CHECK(b.bus == 9000 && b.icl == 1600 && b.fcc == 3200);
  }
}

static void vendorRdoAtFiveVolts() {
  scenario = "November 24 vendor objects outside the two fixed PDOs";
  for (const bool pump : {false, true}) {
    Bench b({"stock adapter", PIANO_CHG_T_PD, pump ? 2u : 1u, 2, 3000}, true, pump, pump);
    b.pdos[1][0] = b.pdos[1][1] = 9000;
    b.pdos[1][2] = 3000;
    b.pdosReadable = false;
    b.rdo = vendor5Rdo;
    b.ticks(4);
    CHECK(!b.contract.valid && !b.contract.offer_n && b.bus == 5000 && b.icl >= 500 && !b.raises);
    b.pdosReadable = true;
    for (const uint32_t rdo : {0x7301f441u, 0x53026e3cu}) {
      b.rdo = rdo;
      b.ticks(4);
      CHECK(!b.contract.valid && b.contract.rdo == rdo && b.link.in.rdo_object == (rdo >> 28));
      CHECK(b.icl >= 500 && b.icl <= 3000 && b.bus == 5000 && !b.raises && !b.ppsWrites);
    }
  }
}

static void sourceCeilings() {
  scenario = "3 A Rp classified as CDP, limited by firmware AICL";
  Bench limited({"3 A Rp CDP", PIANO_CHG_T_CDP, 0, 2, 3000});
  limited.sourceLimit = 1650;
  limited.tick();
  CHECK(limited.aiclEnabled && limited.icl == 900 && !limited.aiclReruns);
  limited.tick();
  CHECK(limited.icl == 3000 && !limited.aiclReruns);
  limited.tick();
  CHECK(limited.aiclReruns == 1 && limited.aiclResult == 1650);
  limited.bus = 4550;
  limited.ticks(6);
  CHECK(limited.icl == 3000 && limited.link.plan.ramp_used_ma == 1650);
  CHECK(limited.link.in.ibus_ma == 1650 && limited.fcc == 1500 && limited.aiclReruns == 1 && !limited.raises);
  limited.soc(80, 79);
  limited.expectHeld = true;
  limited.tick();
  limited.checkHeld();
  CHECK(limited.icl == 3000);

  scenario = "3 A Rp weak port with no pump proof";
  Bench weak({"3 A Rp CDP", PIANO_CHG_T_CDP, 0, 2, 3000}, true);
  weak.cpOff = false;
  weak.sourceLimit = 900;
  weak.ticks(4);
  weak.bus = 4550;
  weak.ticks(4);
  CHECK(weak.icl == 3000 && weak.link.plan.ramp_used_ma == 900 && weak.link.in.ibus_ma == 900 && weak.fcc == 3000);

  scenario = "daily buck tracks the battery ceiling above a CDP input vote";
  Bench daily({"default Rp CDP", PIANO_CHG_T_CDP, 0, 8, 900}, true);
  daily.ticks(6);
  CHECK(daily.icl == 900 && daily.fcc == 3000 && daily.aiclResult == 900);
  daily.gauges[0].regs[kGaugeTemperature] = 2732;
  daily.tick();
  CHECK(daily.icl == 900 && daily.fcc == 880);

  for (const Adapter source : {Adapter{"1.5 A Rp CDP", PIANO_CHG_T_CDP, 0, 4, 1500},
                               Adapter{"default Rp CDP", PIANO_CHG_T_CDP, 0, 8, 900},
                               Adapter{"default Rp DCP", PIANO_CHG_T_DCP, 0, 8, 1500}, sdp}) {
    scenario = source.name;
    Bench b(source);
    b.ticks(6);
    CHECK(b.icl == source.initialMa && b.maxIcl == source.initialMa && b.aiclResult == source.initialMa);
    CHECK(b.aiclReruns == 1 && !b.raises && b.fcc == 1500);
  }

  scenario = "3 A Rp without a cool connector reading";
  Bench unsensed({"3 A Rp CDP", PIANO_CHG_T_CDP, 0, 2, 3000});
  unsensed.board.valid &= ~((1u << PIANO_BOARD_TEMP_CONNECTOR) | (1u << PIANO_BOARD_TEMP_CONNECTOR2));
  unsensed.ticks(6);
  CHECK(unsensed.icl == 1500 && unsensed.maxIcl == 1500);
  unsensed.gauges[0].regs[kGaugeTemperature] = 2732 + 420;
  unsensed.tick();
  CHECK(unsensed.icl == 1500 && unsensed.fcc == 1000);

  scenario = "owner's 2 A Rp cap";
  Bench capped({"3 A Rp CDP", PIANO_CHG_T_CDP, 0, 2, 3000}, true);
  capped.link.cfg.rp_cap_ma = 2000;
  capped.ticks(6);
  CHECK(capped.icl == 2000 && capped.maxIcl == 2000 && capped.fcc == 3000);

  scenario = "fixed PD 9 V 2.22 A with higher-voltage offers";
  Bench pd({"9 V 2.22 A", PIANO_CHG_T_PD, 1, 2, 2220});
  pd.pdos[2][0] = pd.pdos[2][1] = 15000;
  pd.pdos[2][2] = 3000;
  pd.startCharging();
  CHECK(pd.link.in.contract_ma == 2220 && pd.icl == 2220 && pd.fcc == 4000);
  CHECK(pd.raises == 1 && !pd.ppsWrites && !pd.aiclEnabled);
  pd.board.milli_c[PIANO_BOARD_TEMP_CONNECTOR] = 51000;
  pd.tick();
  CHECK(pd.icl == 1600 && pd.fcc == 4000);
}

static void sourceSag() {
  for (bool readable : {false, true}) {
    scenario = readable ? "firmware AICL supplies no usable current" : "firmware AICL status unavailable";
    Bench b({"3 A Rp CDP", PIANO_CHG_T_CDP, 0, 2, 3000});
    b.aiclStatusReadable = readable;
    b.aiclReportsCurrent = false;
    b.ticks(7);
    CHECK(b.icl >= 900 && b.icl <= 1100);
    CHECK(b.maxIcl == (readable ? 3000u : b.icl));
    CHECK(b.aiclReruns == unsigned(readable));
    for (unsigned i = 0; i < 30 && !b.link.plan.ramp_back_why; ++i) {
      b.bus = b.icl > 1200 ? 4400 : 4700;
      b.tick();
    }
    CHECK(b.link.plan.ramp_back_why == PIANO_CHG_BACK_SAG && b.link.plan.ramp_back_from_ma == 1300);
    CHECK(b.icl == 1200 && b.fcc == 1500);
    b.bus = 4700;
    b.ticks(6);
    CHECK(b.icl == 1200 && b.aiclReruns == unsigned(readable));
  }

  scenario = "hardware AICL vote collapses VBUS with Rp still present";
  Bench b({"3 A Rp CDP", PIANO_CHG_T_CDP, 0, 2, 3000});
  b.ticks(4);
  CHECK(b.icl == 3000);
  b.bus = 3900;
  b.tick();
  CHECK(b.icl == 100 && b.link.st.attached);
  b.bus = 4700;
  b.ticks(4);
  CHECK(b.icl > 100 && b.icl < 900 && b.aiclReruns == 1);
}

static void stalePdTypecFallback() {
  for (const auto source : {Adapter{"stale PD with 3 A Rp", PIANO_CHG_T_PD, 1, 2, 3000},
                            Adapter{"stale PD with 1.5 A Rp", PIANO_CHG_T_PD, 1, 4, 1500},
                            Adapter{"stale PD with unknown Rp", PIANO_CHG_T_PD, 1, 0, 1500},
                            Adapter{"stale PD with default Rp", PIANO_CHG_T_PD, 1, 8, 500}}) {
    scenario = source.name;
    Bench b(source, true);
    b.pdosReadable = false;
    piano_contract_timeout(&b.contract, b.now);
    b.ticks(6);
    CHECK(b.contract.last_error == 8 && b.contract.quarantined && !b.contract.valid);
    CHECK(!piano_mca_has(&b.mca, McaPdos) && b.link.in.type == PIANO_CHG_T_PD);
    CHECK(b.icl == source.initialMa && b.maxIcl == source.initialMa && b.aiclReruns == 1);
    CHECK(b.bus == 5000 && b.link.st.attached && !b.raises && !b.ppsWrites);
    if (source.rpBits == 2) {
      b.bus = 4400;
      b.tick();
      CHECK(b.icl < 3000 && b.link.st.aicl_collapsed && b.link.st.ramp_fine);
      const unsigned backedOffMa = b.icl;
      b.tick();
      CHECK(b.icl <= backedOffMa);
    }
  }
}

// Exercise both completed authentication outcomes through the ordinary buck ladder.
static void pumpFallbackLadder(bool authenticated) {
  struct Case {bool refuseInitial, refuseFixed;};
  for (const Case mode : {Case{false, false}, Case{false, true}, Case{true, false}, Case{true, true}}) {
    scenario = authenticated ? "verified buck ladder" : "failed MiPPS, standard buck ladder";
    Bench b(pps, true, true, true);
    std::copy(std::begin(b.pdos[1]), std::end(b.pdos[1]), b.pdos[2]);
    b.pdos[1][0] = b.pdos[1][1] = 9000;
    b.pdos[1][2] = 3000;
    b.failedExchange = !authenticated;
    b.exchangeCurrent = b.pdVerified = b.typeVerified = authenticated;
    b.verifyBusy = true;
    b.ticks(3);
    CHECK(!b.ppsWrites && !b.fixedAttempts);
    b.verifyBusy = false;
    b.refuseFixed = mode.refuseFixed;
    if (!mode.refuseInitial) {
      for (unsigned i = 0; i < 50 && !(b.icl == 2500 && b.link.in.contract_protocol == 2); ++i) b.tick(500);
      CHECK(b.link.in.contract_protocol == 2 && b.icl == 2500 && b.ppsWrites && !b.fixedAttempts);
    }
    b.refusePps = true;  // firmware rejects the initial request or an active lease renewal
    for (unsigned i = 0; i < 200; ++i) b.tick(500);
    CHECK(b.link.st.pps_buck_refused && b.withdrawals && b.fixedAttempts);
    if (mode.refuseFixed) CHECK(b.bus == 5000 && b.icl >= 500 && b.link.st.hv == PIANO_CHG_HV_BLOCKED);
    else CHECK(b.bus == 9000 && b.link.in.contract_protocol == 1 && b.icl == 1600 && b.fcc == 3200);
    const auto attempts = b.ppsWrites;
    b.ticks(3);
    CHECK(b.ppsWrites == attempts);
    CHECK(bool(b.link.in.valid & PIANO_CHG_IN_PD_AUTH) == authenticated);
    b.cable(false);
    b.failedExchange = false;
    b.exchangeCurrent = b.pdVerified = b.typeVerified = false;
    b.ticks(4);
    b.cable(true);
    b.refusePps = false;
    b.ticks(4);
    CHECK(!b.link.st.pps_buck_refused && b.ppsWrites == attempts && b.bus == 5000);
    b.exchangeCurrent = b.pdVerified = b.typeVerified = true;
    for (unsigned i = 0; i < 30 && b.icl != 2500; ++i) b.tick(500);
    CHECK(b.ppsWrites > attempts && b.icl == 2500 && b.link.in.contract_protocol == 2);
  }
}
static void fixedOnlyAfterFailedMiPps() {
  scenario = "pump image, fixed-only third-party adapter";
  Bench b({"fixed PD", PIANO_CHG_T_PD, 2, 2, 3000}, true, true, true);
  b.pdos[1][0] = b.pdos[1][1] = 9000;
  b.pdos[1][2] = 3000;
  b.failedExchange = true;
  b.ticks(12);
  CHECK(!b.ppsWrites && b.fixedAttempts == 1 && b.bus == 9000 && b.icl == 1600);
}

int main() {
  fixedOnlyAfterFailedMiPps();
  pumpFallbackLadder(false);
  pumpFallbackLadder(true);
  defaults();
  androidPdCapture();
  stuckHvAicl();
  vendorRdoAtFiveVolts();
  sourceCeilings();
  sourceSag();
  stalePdTypecFallback();
  for (const auto &adapter : {sdp, rp, fixed, pps, qc2, qc3}) healthStress(adapter);
  detachedHealth();
  ppsCadence();
  ppsWithdrawal(PpsFault::silent, "MCA refresh reply missing");
  ppsWithdrawal(PpsFault::late, "MCA refresh reply late");
  ppsWithdrawal(PpsFault::expired, "MCA refresh queued past expiry");
  ppsWithdrawal(PpsFault::apdoDrop, "APDO loss and cp-first2 5 V recovery");
  gaugeRecovery();
  hotFloat();
  std::printf("power_buck_health_stress_host: %u checks passed\n", checks);
}
