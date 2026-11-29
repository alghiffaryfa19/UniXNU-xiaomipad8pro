// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// charge/pd1: the Ubuntu port's buck fast-charge set in the strict session (piano-power-hv-order, -hv-caps, -qc, -fv-hot; the
// firmware source list piano-power-pdo-mca underneath). The message sequence driven end to end against synthetic chargers: binary
// GLINK/UCSI replies of this tablet's UCSI 1.1 PPM (bmOptionalFeatures 0), the charger firmware's decoded list (0x21011 triplets
// per MCA cycle), its answers to every planned write (taken, or refused), and the bus voltage it then reports. The model answers;
// it never assigns contract-valid bits. Every planned write must pass both allowlists (the policy's and the codec's), every raise
// must follow the reduced-current barrier, and the daily options (all off) must plan exactly what they planned before.
#include "ChargeContract.h"
#include "ChargeLink.h"
#include "GaugeAlerts.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <vector>
using namespace pianopower;

static unsigned checks, failures;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; std::printf("FAIL line %u: %s\n", __LINE__, #x); } } while (0)

static uint32_t fixedRdo(unsigned object, unsigned ma) {return object << 28 | ma / 10 << 10 | ma / 10;}
static uint32_t ppsRdo(unsigned object, unsigned mv, unsigned ma) {return object << 28 | (mv / 20) << 9 | ma / 50;}
static uint64_t key(uint32_t property, uint32_t value) {return uint64_t(property) << 32 | value;}

struct Options {unsigned hv = 1; bool order = false, caps = false, qc = false, fvHot = false, warmFcc = true;
                // the installed daily profile: no 80/75 limit (OWNER-1720), the MCA pump options on (fast buck rows)
                bool installed = false;
                bool canon = false;         // piano-power-pdo-canon
                bool stockTable = false;};   // piano-power-stock-table

// One charger: its firmware list (what 0x21011 holds at SNK_Ready), whether it is a PD source, the firmware type it gets, and how
// it answers voltage requests (the bus it then shows; 0: it ignores the request).
struct Charger {
  uint32_t fw[7][3] = {};
  unsigned n = 0;
  bool pd = true;
  int32_t type = PIANO_CHG_T_PD;
  unsigned fixed9Object = 0, ppsObject = 0, fixed9RdoMa = 0;
  uint32_t nineVoltBus = 9000;   // the bus after a 9 V request (a broken source: 10.2 V, or 7.0 V)
};

static Charger xiaomi67() {   // an original-adapter-like list: PD 5/9/12/15/20 V and a 3.3-11 V APDO (6.1 A, read as 5 A)
  Charger c;
  const uint32_t l[6][3] = {{5000, 5000, 3000}, {9000, 9000, 3000}, {12000, 12000, 2250}, {15000, 15000, 1800},
                            {20000, 20000, 1350}, {3300, 11000, 5000}};
  for (unsigned i = 0; i < 6; ++i) for (unsigned k = 0; k < 3; ++k) c.fw[i][k] = l[i][k];
  c.n = 6; c.fixed9Object = 2; c.ppsObject = 6; c.fixed9RdoMa = 3000; c.type = PIANO_CHG_T_PPS;
  return c;
}
static Charger ppsBank() {    // a power bank with vSafe5V and one 5-11 V APDO only (no fixed 9 V)
  Charger c;
  const uint32_t l[2][3] = {{5000, 5000, 3000}, {5000, 11000, 3000}};
  for (unsigned i = 0; i < 2; ++i) for (unsigned k = 0; k < 3; ++k) c.fw[i][k] = l[i][k];
  c.n = 2; c.ppsObject = 2; c.type = PIANO_CHG_T_PPS;
  return c;
}
static Charger fixedOnly() {  // a plain PD 18 W charger: 5 V 3 A, 9 V 2 A
  Charger c;
  const uint32_t l[2][3] = {{5000, 5000, 3000}, {9000, 9000, 2000}};
  for (unsigned i = 0; i < 2; ++i) for (unsigned k = 0; k < 3; ++k) c.fw[i][k] = l[i][k];
  c.n = 2; c.fixed9Object = 2; c.fixed9RdoMa = 2000;
  return c;
}
static Charger qc(int32_t type) {Charger c; c.pd = false; c.type = type; return c;}

// Fast-charge analysis (11-30): a third-party 65 W PD 3.0 charger (5/9/15/20 V fixed, PPS 3.3-11 V 5 A at wire object 5) as the charger
// firmware may decode it into 0x21011. Wire order (fixed first, vSafe5V first) is what our validator assumes; the only APDO-bearing
// list ever captured on this tablet (the Xiaomi adapter after MiPPS, 11-28) came APDO-first with the fixed objects above
// 9 V left out, so the wire object positions of the RDO (5 V: 1, 9 V: 2, PPS: 5) do not index that list.
static Charger thirdParty65(int layout) {
  Charger c;
  const uint32_t wire[5][3] = {{5000, 5000, 3000}, {9000, 9000, 3000}, {15000, 15000, 3000}, {20000, 20000, 3250}, {3300, 11000, 5000}};
  const uint32_t filtered[3][3] = {{5000, 5000, 3000}, {9000, 9000, 3000}, {3300, 11000, 5000}};
  const uint32_t apdoFirst[3][3] = {{3300, 11000, 5000}, {5000, 5000, 3000}, {9000, 9000, 3000}};
  const uint32_t (*l)[3] = layout == 0 ? wire : layout == 1 ? filtered : apdoFirst;
  c.n = layout == 0 ? 5 : 3;
  for (unsigned i = 0; i < c.n; ++i) for (unsigned k = 0; k < 3; ++k) c.fw[i][k] = l[i][k];
  c.fixed9Object = 2; c.ppsObject = 5; c.fixed9RdoMa = 1600; c.type = PIANO_CHG_T_PPS;   // 1600: the RDO seen on 11-24
  return c;
}

struct Bench {
  PianoChargeContract contract{};
  PianoMca m{};
  ChargeLink link;
  GaugeReading packs[2]{};
  piano_board_temps board{};
  piano_skin_temps skin{};
  PortState port{};
  GaugeAlerts alerts;
  Charger ch;
  Options opt;
  uint64_t now = 1000, control = 0;
  uint32_t rdo = fixedRdo(1, 3000), bus = 5000, icl = 100, fcc = 500, enable = 1, fv = 4400;
  bool connected = true, fwReady = true, ignoreFixed5 = false, cpOff = true;
  int measuredIbusMa = 0;
  unsigned overridePpsMa = 0, overridePpsMv = 0;
  unsigned raises = 0, barrierFails = 0;
  std::set<uint64_t> refuse;            // writes the firmware refuses (retcode -1)
  std::vector<PianoChargeWrite> writes;

  Bench(const Charger &c, const Options &o) : ch(c), opt(o) {
    piano_contract_init(&contract);
    piano_contract_allow_firmware_pdos(&contract, true);
    piano_contract_allow_canon(&contract, o.canon);
    piano_contract_link(&contract, 1);
    piano_mca_init(&m, 1, o.hv != 0); m.links = 1; m.board_allowed = 1; m.board_done = 7;
    LinkOptions lo; lo.strictContract = true; lo.health = !o.installed; lo.hv = o.hv; lo.kick = false;
    lo.cpMca = lo.cpFull = o.installed;
    if (o.installed) {lo.rp = lo.ramp = true; lo.rpMax = 3000;}   // piano-power-rp=1 -ramp=1 -rp-max=3000
    port.ok = port.attached = port.sourceSeen = true; port.cc = 1; port.rpBits = 0x2;   // a 3.0 A Rp (every PD charger)
    lo.hvOrder = o.order; lo.hvCaps = o.caps; lo.qc = o.qc; lo.fvHot = o.fvHot; lo.warmFcc = o.warmFcc;
    lo.stockTable = o.stockTable;
    link.configure(m, lo);
    alerts.sampled(0x1e);
    skin.version = PIANO_SKIN_TEMPS_VERSION; skin.virtual_valid = 1; skin.virtual_milli_c = 30000;
    board.version = PIANO_BOARD_TEMPS_VERSION; board.valid = 15; board.state = PIANO_BOARD_TEMPS_RUNNING;
    for (unsigned i = 0; i < 4; ++i) board.milli_c[i] = 30000;
    for (auto &g : packs) {g.ok = true; g.socPct = 40; g.tempDeciC = 300; g.voltageMv = 3900; g.currentMa = 300;}
  }
  void mcaCycle() {piano_contract_offer_pdos(&contract, ch.fw, fwReady && ch.pd ? ch.n : 0, fwReady && ch.pd);}
  LinkView view() {
    auto put = [&](int field, int32_t value) {m.valid |= 1u << field; m.value[field] = value;};
    put(McaBusVoltage, int32_t(bus * 1000)); put(McaBusCurrent, measuredIbusMa * 1000);
    put(McaType, ch.type); put(McaIcl, int32_t(icl)); put(McaChargeEnable, int32_t(enable));
    put(McaTermVolt, int32_t(2 * fv - 3600)); put(McaVerify, 0); put(McaTbat, packs[0].tempDeciC / 10);
    put(McaPdState, fwReady && ch.pd ? 2 : 1); put(McaLpd, 0);
    if (opt.installed && fwReady && ch.pd) {   // ChargeLink also reads the cycle's own 0x21011 list, as on the tablet
      put(McaPdos, int32_t(ch.n)); m.pdos = uint8_t(ch.n);
      for (unsigned i = 0; i < 7; ++i) for (unsigned k = 0; k < 3; ++k) m.pdo[i][k] = i < ch.n ? ch.fw[i][k] : 0;
    }
    LinkView v; v.nowMs = now; v.chargerPdUp = true; v.chargerPdUpMs = 1;
    v.contract = &contract; v.safetyFresh = true; v.cpOff = cpOff; v.dtptValid = alerts.complete(); v.dtpt = alerts.active();
    v.packs = packs; v.packsFresh = true; v.packsMs = now; v.board = &board; v.skin = &skin;
    if (opt.installed) v.port = &port;
    return v;
  }
  bool raise(const PianoChargeWrite &w) const {
    return (w.property == PIANO_CHG_PD_FIXED && w.value == 9000) || (w.property == PIANO_CHG_PPS && bus < 6000) ||
           (w.property == PIANO_CHG_QC_VOLT && w.value == 9000);
  }
  void decide() {
    ChargeLink::fill(link.in, m, view(), false, m.pd_buck || opt.hv == 2);
    piano_charge_decide(&link.cfg, &link.in, &link.st, &link.plan);
    for (unsigned i = 0; i < link.plan.writes; ++i) {
      const auto w = link.plan.write[i];
      CHECK(piano_charge_write_allowed(&link.cfg, w.property, w.value, w.bytes));
      CHECK(piano_mca_write_allowed_for(&m, w.property, w.value, w.bytes));
      if (raise(w)) {
        // the barrier: reduced currents acknowledged and the input limit read back before any raise, from 5 V
        const bool ok = link.st.icl_set && link.st.icl_set <= 500 && link.st.fcc_set && link.st.fcc_set <= 500 &&
                        link.in.icl_ma >= 0 && link.in.icl_ma <= 500 && bus < 6000;
        CHECK(ok);
        if (!ok) {++barrierFails; if (getenv("FC_DEBUG")) std::printf("  raise %#x=%u icl_set=%u fcc_set=%u in.icl=%d bus=%u hv=%u\n", w.property, w.value, link.st.icl_set, link.st.fcc_set, link.in.icl_ma, bus, link.st.hv);}
        if (w.property != PIANO_CHG_QC_VOLT) CHECK(contract.valid && contract.mv == 5000);
        else CHECK(!contract.valid && !contract.pd && piano_charge_is_qc(ch.type));
        ++raises;
      }
      writes.push_back(w);
      if (refuse.count(key(w.property, w.value))) {piano_charge_ack(&link.st, w.property, w.value, -1); continue;}
      switch (w.property) {
      case PIANO_CHG_ICL: icl = w.value; break;
      case PIANO_CHG_FCC: fcc = w.value; break;
      case PIANO_CHG_FV: fv = w.value; break;
      case PIANO_CHG_ENABLE: enable = w.value; for (auto &g : packs) g.currentMa = enable ? 300 : 0; break;
      case PIANO_CHG_PD_FIXED:
        if (w.value == 9000 && ch.fixed9Object) {bus = ch.nineVoltBus; rdo = fixedRdo(ch.fixed9Object, ch.fixed9RdoMa);}
        else if (w.value == 5000 && !ignoreFixed5) {bus = 5000; rdo = fixedRdo(1, 3000);}
        break;
      case PIANO_CHG_PPS:
        if (ch.ppsObject) {bus = (w.value >> 16) * 20 == 9000 ? ch.nineVoltBus : 5000;
                           rdo = ppsRdo(ch.ppsObject, overridePpsMv ? overridePpsMv : (w.value >> 16) * 20,
                                        overridePpsMa ? overridePpsMa : (w.value & 0xffff) * 50);}
        break;
      case PIANO_CHG_QC_VOLT: if (!ch.pd) bus = w.value == 9000 ? ch.nineVoltBus : 5000; break;
      case PIANO_CHG_ITERM: case PIANO_CHG_AICL_ENABLE: case PIANO_CHG_RERUN_AICL: case PIANO_CHG_RESTART_AICL:
        CHECK(opt.installed); break;   // the fast-buck profile's termination and AICL votes (taken, no model)
      default: CHECK(false);
      }
      piano_charge_ack(&link.st, w.property, w.value, 0);
    }
    if (opt.installed) {CHECK(icl <= 3000 && fcc <= 4000 && (bus < 6000 || opt.caps)); return;}   // the fast-buck bounds
    if (bus < 6000) CHECK(icl <= 1600 && fcc <= 1500);
    else if (!opt.caps) CHECK(icl <= 1600 && fcc <= 1500);
    else if (!ch.pd) CHECK(icl <= 1600 && fcc <= (link.st.hv_qc ? 3600u : std::max(2 * icl, 500u)));
    else CHECK(icl <= 2500 && fcc <= 4000);   // 20261130 parity: the stock PD 9 V row min(2 * ICL, 4000)
    CHECK(fv == 4400 || ((opt.fvHot || opt.caps) && fv == 4060) || (opt.caps && ch.pd && fv == 4480));
  }
  int wire() {
    uint8_t request[PIANO_CONTRACT_REQUEST_MAX];
    const auto n = piano_contract_next(&contract, now, request);
    if (!n) {now += 200; return 0;}
    const auto op = piano_contract_u32(request + 8);
    uint8_t response[544] = {};
    piano_contract_put32(response, PIANO_CONTRACT_OWNER); piano_contract_put32(response + 4, 1); piano_contract_put32(response + 8, op);
    uint32_t length = 16;
    if (op == PIANO_CONTRACT_WRITE) {
      control = piano_contract_u32(request + 20) | (uint64_t(piano_contract_u32(request + 24)) << 32);
    } else {
      length = 64; response[12] = 0x10; response[13] = 1;   // UCSI 1.1, bmOptionalFeatures 0
      uint32_t cci = 0; uint8_t *msg = response + 28;
      if (contract.stage != PianoContractProbe) {
        const unsigned command = control & 255;
        cci = command == 1 ? 1u << 27 : command == 4 ? 1u << 29 : 1u << 31;
        if (command == 6) {cci |= 16u << 8; piano_contract_put32(msg, 0x4046); msg[4] = 1; msg[5] = 0;}
        else if (command == 0x12) {
          cci |= 9u << 8;
          piano_contract_put32(msg, (connected ? 1u << 19 : 0) | (ch.pd && connected ? 3u : 1u) << 16);
          piano_contract_put32(msg + 4, ch.pd && connected ? rdo : 0);
        }
      }
      piano_contract_put32(response + 16, cci);
    }
    now += 20;
    return piano_contract_receive(&contract, now, response, length);
  }
  void observe() {
    const auto seq = contract.seq;
    piano_contract_refresh(&contract);
    for (unsigned i = 0; i < 200 && contract.seq == seq && !contract.quarantined; ++i)
      if (wire() < 0) break;
  }
  void tick() {now += 5000; mcaCycle(); observe(); decide();}
  void ticks(unsigned n) {for (unsigned i = 0; i < n; ++i) tick();}
  bool untilOn(unsigned n = 16) {for (unsigned i = 0; i < n && link.st.hv != PIANO_CHG_HV_ON; ++i) tick(); return link.st.hv == PIANO_CHG_HV_ON;}
  bool wrote(uint32_t property, uint32_t value, size_t after = 0) const {
    for (size_t i = after; i < writes.size(); ++i) if (writes[i].property == property && writes[i].value == value) return true;
    return false;
  }
  size_t count(uint32_t property, size_t after = 0) const {
    size_t k = 0;
    for (size_t i = after; i < writes.size(); ++i) if (writes[i].property == property) ++k;
    return k;
  }
  int path() const {return piano_charge_path(&link.st, &link.plan, &link.in);}
};

// The daily options (all new ones off): exactly the stage A behaviour of power/pd-hv1, and mode 0 never leaves 5 V.
static void dailyUnchanged() {
  {
    Options o; o.hv = 0;
    for (const Charger &c : {xiaomi67(), fixedOnly(), ppsBank(), qc(PIANO_CHG_T_HVDCP3)}) {
      Bench b(c, o); b.ticks(20);
      CHECK(!b.raises && b.bus == 5000 && !b.count(PIANO_CHG_FV) && !b.count(PIANO_CHG_QC_VOLT) && b.fcc <= 1500);
      CHECK(b.path() == (c.pd ? PIANO_CHG_PATH_PD_5V : PIANO_CHG_PATH_USB_5V));
    }
  }
  Options o;   // mode 1, nothing new
  Bench b(xiaomi67(), o);
  CHECK(b.untilOn() && b.bus == 9000 && b.raises == 1 && b.wrote(PIANO_CHG_PD_FIXED, 9000));
  b.ticks(2);
  CHECK(b.icl == 1600 && b.fcc == 1500 && b.path() == PIANO_CHG_PATH_PD_9V);
  // mode 1 on a PPS-only bank and mode 2 on a fixed-only charger: no 9 V object of the mode's own kind, no request (as before)
  Bench p(ppsBank(), o); p.ticks(16);
  CHECK(!p.raises && p.bus == 5000 && p.link.plan.fallback == PIANO_CHG_FALLBACK_SOURCE);
  Options two; two.hv = 2;
  Bench f(fixedOnly(), two); f.ticks(16);
  CHECK(!f.raises && f.bus == 5000);
  Options invalid; invalid.hv = 3;
  Bench bad(ppsBank(), invalid); bad.ticks(16);
  CHECK(bad.link.cfg.hv == 0 && !bad.count(PIANO_CHG_PPS) && bad.bus == 5000);
  // a QC charger without piano-power-qc: no 0x2011 at all
  Bench q(qc(PIANO_CHG_T_HVDCP3), o); q.ticks(16);
  CHECK(!q.count(PIANO_CHG_QC_VOLT) && q.bus == 5000 && q.icl <= 1600 && q.fcc <= 1500);
}

// piano-power-hv-order: the other object when the mode's own is missing; the mode's own when both exist.
static void order() {
  Options o; o.order = true;
  Bench p(ppsBank(), o);
  CHECK(p.untilOn() && p.raises == 1 && p.wrote(PIANO_CHG_PPS, piano_charge_pps_word(9000, 1600)));
  CHECK(p.contract.protocol == PIANO_CONTRACT_PPS && p.contract.mv == 9000 && p.path() == PIANO_CHG_PATH_PPS_9V);
  Options two; two.hv = 2; two.order = true;
  Bench f(fixedOnly(), two);
  CHECK(f.untilOn() && f.wrote(PIANO_CHG_PD_FIXED, 9000) && !f.count(PIANO_CHG_PPS) && f.path() == PIANO_CHG_PATH_PD_9V);
  Bench x1(xiaomi67(), o);
  CHECK(x1.untilOn() && x1.wrote(PIANO_CHG_PD_FIXED, 9000) && !x1.count(PIANO_CHG_PPS));
  Bench x2(xiaomi67(), two);
  CHECK(x2.untilOn() && x2.wrote(PIANO_CHG_PPS, piano_charge_pps_word(9000, 1600)) && !x2.wrote(PIANO_CHG_PD_FIXED, 9000));
  // the offer changes under the session (the APDO goes): back to 5 V through vSafe5V, never to the other object at 9 V directly
  const auto start = p.writes.size();
  p.ch.n = 1; p.ticks(6);
  CHECK(p.wrote(PIANO_CHG_PD_FIXED, 5000, start) && p.bus == 5000 && p.icl <= 1600);
}

// The strict 9 V profile separates the input budget and the battery's CC vote.
static void caps() {
  Options o; o.caps = true;
  Bench b(xiaomi67(), o);
  CHECK(b.untilOn()); b.ticks(2);
  CHECK(b.bus == 9000 && b.icl == 2500 && b.link.st.hv_ma == 2500 && b.fcc == 4000 && b.link.plan.icl_why == PIANO_CHG_ICL_9V);
  Bench recorded(xiaomi67(), o);
  recorded.ch.fixed9RdoMa = 1600;
  CHECK(recorded.untilOn());
  CHECK(recorded.contract.source_ma == 3000 && recorded.contract.ma == 1600 && recorded.link.st.hv_ma == 1600);
  CHECK(recorded.icl == 1600);
  // the object bounds the input: 9 V 2 A charger -> 2000 in, the stock row min(2 * ICL, 3600) is the CC vote (20261130 parity)
  Bench f(fixedOnly(), o);
  CHECK(f.untilOn()); f.ticks(2);
  CHECK(f.icl == 2000 && f.fcc == 4000);
  // without a connector reading, or with one at 50 C or more: the input falls to 1600; the stock row min(2 * ICL, 3600) -> 3200
  // (20261130 parity; the battery CC was a flat 3500 before)
  Bench n(xiaomi67(), o);
  n.board.valid &= ~((1u << PIANO_BOARD_TEMP_CONNECTOR) | (1u << PIANO_BOARD_TEMP_CONNECTOR2));
  CHECK(n.untilOn()); n.ticks(2);
  CHECK(n.bus == 9000 && n.icl == 1600 && n.fcc == 3200);
  Bench w(xiaomi67(), o);
  CHECK(w.untilOn()); w.ticks(2); CHECK(w.icl == 2500);
  w.board.milli_c[PIANO_BOARD_TEMP_CONNECTOR] = 51000; w.ticks(2);
  CHECK(w.bus == 9000 && w.icl == 1600 && w.fcc == 3200);
  w.board.milli_c[PIANO_BOARD_TEMP_CONNECTOR] = 30000; w.ticks(2);
  CHECK(w.icl == 2500 && w.fcc == 4000);
  Options pps = o; pps.hv = 2;
  Bench p(xiaomi67(), pps);
  CHECK(p.untilOn()); p.ticks(2);
  CHECK(p.contract.protocol == PIANO_CONTRACT_PPS && p.icl == 2500 && p.fcc == 4000);
  Bench q(ppsBank(), pps); q.ch.fw[1][2] = 2000;   // a 2 A APDO: the request, the RDO and the input follow it
  CHECK(q.untilOn()); q.ticks(2);
  CHECK(q.wrote(PIANO_CHG_PPS, piano_charge_pps_word(9000, 2000)) && q.icl == 2000 && q.fcc == 4000);
  // the charger thermistor at 85 C: input 500 at most, the charge current at most twice that
  p.board.milli_c[PIANO_BOARD_TEMP_CHARGER] = 86000; p.ticks(2);
  CHECK(p.icl <= 500 && p.fcc <= 1000);
  p.board.milli_c[PIANO_BOARD_TEMP_CHARGER] = 30000; p.ticks(7);
  CHECK(p.icl == 2500 && p.fcc == 4000);
  // a pack at 46 C: 5 V again (the 45 C rule), the currents back to stage A
  const auto start = p.writes.size();
  for (auto &g : p.packs) g.tempDeciC = 460;
  p.ticks(6);
  CHECK(p.wrote(PIANO_CHG_PD_FIXED, 5000, start) && p.bus == 5000 && p.fcc <= 1500 && p.icl <= 1600);
  for (auto &g : p.packs) g.tempDeciC = 300;
  // the 80 % stop from 9 V with the caps: 5 V, charging off; 75 % resumes, 9 V again through the barrier
  Bench h(xiaomi67(), pps);
  CHECK(h.untilOn()); h.ticks(1);
  for (auto &g : h.packs) g.socPct = 80;
  h.ticks(6);
  CHECK(!h.enable && h.bus == 5000 && h.link.st.hold && h.fcc <= 1500);
  CHECK(h.link.cfg.limit && h.link.cfg.stop_pct == 80 && h.link.cfg.resume_pct == 75);
  for (auto &g : h.packs) g.socPct = 76; h.ticks(4);
  CHECK(!h.enable);   // the hysteresis: still held above 75 %
  for (auto &g : h.packs) g.socPct = 75;
  const auto raises = h.raises;
  CHECK(h.untilOn(20) && h.enable && h.raises == raises + 1);
  // the firmware refuses the raised charge current: never above stage A unless taken, the input stays as it is
  Bench r(xiaomi67(), pps); r.refuse.insert(key(PIANO_CHG_FCC, 3500)); r.refuse.insert(key(PIANO_CHG_FCC, 3600));
  r.refuse.insert(key(PIANO_CHG_FCC, 4000));
  CHECK(r.untilOn()); r.ticks(6);
  CHECK(r.fcc <= 1500 && r.icl == 2500);
}

static Options ppsOptions() {
  Options o;
  o.hv = 2;
  o.order = o.caps = true;
  return o;
}

static void ppsBounds() {
  for (const auto &range : {Charger{.fw = {{5000, 5000, 3000}, {3300, 9000, 5000}}, .n = 2, .ppsObject = 2},
                            Charger{.fw = {{5000, 5000, 3000}, {9000, 11000, 2379}}, .n = 2, .ppsObject = 2}}) {
    Bench b(range, ppsOptions());
    const uint32_t ma = range.fw[1][2] >= 3000 ? 3000 : 2350;
    CHECK(b.untilOn() && b.contract.mv == 9000 && b.contract.ma == ma);
    CHECK(b.wrote(PIANO_CHG_PPS, piano_charge_pps_word(9000, ma)) && b.icl == std::min(ma, 2500u));
  }
  for (unsigned lo : {3300u, 9100u}) {
    Bench b(ppsBank(), ppsOptions());
    b.ch.fw[1][0] = lo;
    b.ch.fw[1][1] = lo == 3300 ? 8999 : 11000;
    b.ticks(12);
    CHECK(b.bus == 5000 && !b.count(PIANO_CHG_PPS));
  }
  Bench multi(ppsBank(), ppsOptions());
  multi.ch.n = 3; multi.ch.fw[2][0] = 3300; multi.ch.fw[2][1] = 21000; multi.ch.fw[2][2] = 1000;
  CHECK(multi.untilOn() && multi.contract.object == 2 && multi.contract.ma == 3000);
  multi.ch.fw[1][2] = 2000;    // old 3 A RDO becomes invalid
  const auto loss = multi.writes.size();
  multi.ticks(6);
  CHECK(multi.bus == 5000 && !multi.count(PIANO_CHG_PPS, loss));
  for (unsigned ma : {2500u, 3000u, 3050u}) {
    const auto word = piano_charge_pps_word(9000, ma);
    CHECK(piano_charge_write_allowed(&multi.link.cfg, PIANO_CHG_PPS, word, 4) == (ma <= 3000));
    CHECK(piano_mca_write_allowed_for(&multi.m, PIANO_MCA_PPS, word, 4) == (ma <= 3000));
  }
  // Test the actual returned current and voltage independently of the MCA acknowledgement.
  for (bool overCurrent : {false, true}) {
    Bench b(ppsBank(), ppsOptions());
    if (overCurrent) {
      b.ch.fw[1][2] = 5000;
      b.overridePpsMa = 3050;  // legal against the APDO but above the requested current
    }
    else b.overridePpsMv = 9020;
    CHECK(!b.untilOn() && b.bus == 5000 && b.link.st.hv == PIANO_CHG_HV_BLOCKED);
    CHECK(b.wrote(PIANO_CHG_PD_FIXED, 5000) && b.icl <= 1500);
  }
}

static void ppsRefresh() {
  Bench b(ppsBank(), ppsOptions());
  CHECK(b.untilOn());
  const auto word = piano_charge_pps_word(9000, 3000);
  auto last = b.link.st.hv_asked_ms;
  auto writes = b.writes.size();
  b.now = last + 3999; b.decide();
  CHECK(!b.count(PIANO_CHG_PPS, writes));
  b.now = last + 4000; b.decide();
  CHECK(b.wrote(PIANO_CHG_PPS, word, writes) && b.icl == 2500);
  b.ticks(20);
  CHECK(b.count(PIANO_CHG_PPS, writes) >= 20 && b.bus == 9000 && b.icl == 2500 && b.raises == 1);
  // At the worker deadline, queue via ChargeLink even with no new MCA cycle.
  last = b.link.st.hv_asked_ms;
  LinkOutcome out;
  b.now = last + 4000;
  b.link.step(b.m, b.view(), out);
  CHECK(out.decided && out.queued == 1 && b.m.queue[0].property == PIANO_MCA_PPS);
  // A stall across the deadline must revoke the buffered write before it can reach GLINK.
  b.now = last + 8000;
  b.link.step(b.m, b.view(), out);
  uint8_t request[PIANO_MCA_REQUEST_BYTES];
  const unsigned n = piano_mca_next(&b.m, request);
  CHECK(!n || piano_contract_u32(request + 12) != PIANO_MCA_PPS);
  CHECK(b.link.st.hv == PIANO_CHG_HV_BLOCKED && b.link.plan.icl_ma <= 500);

  for (bool late : {false, true}) {
    Bench r(ppsBank(), ppsOptions());
    CHECK(r.untilOn());
    r.now = r.link.st.hv_asked_ms + 4000;
    if (late) {
      const auto before = r.link.st.hv_asked_ms;
      r.link.step(r.m, r.view(), out);
      CHECK(piano_mca_next(&r.m, request) == PIANO_MCA_REQUEST_BYTES && piano_contract_u32(request + 12) == PIANO_MCA_PPS);
      r.m.last_property = PIANO_MCA_PPS; r.m.last_value = word; r.m.last_result = 0;
      r.now = before + 8000;
      r.link.answered(r.m, r.now);
      CHECK(r.link.st.hv_asked_ms == before && r.link.st.pps_failed);
    } else {
      r.refuse.insert(key(PIANO_CHG_PPS, word));
      r.decide();
    }
    const auto failedAt = r.writes.size();
    r.ticks(6);
    CHECK(r.link.st.hv == PIANO_CHG_HV_BLOCKED && r.bus == 5000 && !r.count(PIANO_CHG_PPS, failedAt));
    CHECK(r.wrote(PIANO_CHG_PD_FIXED, 5000, failedAt));
  }
  Bench reject(ppsBank(), ppsOptions());
  reject.refuse.insert(key(PIANO_CHG_PPS, word));
  CHECK(!reject.untilOn() && reject.count(PIANO_CHG_PPS) == 1 &&
        reject.wrote(PIANO_CHG_PD_FIXED, 5000) && reject.link.st.hv == PIANO_CHG_HV_BLOCKED);
  Bench stalled(ppsBank(), ppsOptions());
  stalled.ch.nineVoltBus = 5000;
  CHECK(!stalled.untilOn() && stalled.count(PIANO_CHG_PPS) == 1 &&
        stalled.wrote(PIANO_CHG_PD_FIXED, 5000) && stalled.link.st.hv == PIANO_CHG_HV_BLOCKED);
  Bench stuck(ppsBank(), ppsOptions());
  CHECK(stuck.untilOn());
  stuck.ignoreFixed5 = true;
  stuck.refuse.insert(key(PIANO_CHG_PPS, word));
  stuck.ticks(10);
  CHECK(stuck.bus == 9000 && stuck.icl <= 500 && stuck.link.st.hv == PIANO_CHG_HV_BLOCKED);
  CHECK(stuck.count(PIANO_CHG_PD_FIXED) == 3);  // ACK without voltage readback gets bounded retries
  stuck.ticks(5);
  CHECK(stuck.count(PIANO_CHG_PD_FIXED) == 3);
}

static void ppsLifecycle() {
  Bench b(ppsBank(), ppsOptions());
  CHECK(b.untilOn());
  const auto word = piano_charge_pps_word(9000, 3000);
  CHECK(!piano_mca_write_allowed_for(&b.m, PIANO_MCA_PPS, piano_charge_pps_word(10000, 3000), 4));
  CHECK(!piano_mca_write_allowed_for(&b.m, PIANO_MCA_PPS, piano_charge_pps_word(9000, 5000), 4));
  CHECK(piano_mca_queue(&b.m, 0x21002, 1, 4) == -1);   // MiPPS verify needs its separate auxiliary channel
  auto start = b.writes.size();
  b.bus = 5000; b.rdo = fixedRdo(1, 3000);    // source reset without a physical detach
  b.ticks(8);
  CHECK(b.link.st.hv == PIANO_CHG_HV_BLOCKED && !b.count(PIANO_CHG_PPS, start) && b.bus == 5000);
  b.ch.type = PIANO_CHG_T_UNKNOWN; b.fwReady = false; b.tick();
  CHECK(b.link.st.type == PIANO_CHG_T_UNKNOWN);
  b.ch.type = PIANO_CHG_T_PPS; b.fwReady = true; b.ticks(8);
  CHECK(b.link.st.hv == PIANO_CHG_HV_BLOCKED && !b.count(PIANO_CHG_PPS, start));
  b.bus = 0; b.connected = false; b.tick();
  CHECK(!b.link.st.attached && !b.link.st.volt_want_prop && !b.link.st.ladder_obj && b.icl == 100);
  b.ticks(4);
  b.bus = 5000; b.connected = true;
  CHECK(b.untilOn());
  b.ch = qc(PIANO_CHG_T_DCP); b.bus = 0; b.connected = false; b.tick();
  b.bus = 5000; b.connected = true; start = b.writes.size(); b.ticks(10);
  CHECK(!b.count(PIANO_CHG_PPS, start) && b.path() == PIANO_CHG_PATH_USB_5V);

  Bench sleep(ppsBank(), ppsOptions());
  CHECK(sleep.untilOn());
  sleep.now = sleep.link.st.hv_asked_ms + 4000;
  LinkOutcome out;
  sleep.link.step(sleep.m, sleep.view(), out);
  CHECK(out.queued == 1);
  LinkView v = sleep.view(); v.willSleep = true;
  sleep.link.step(sleep.m, v, out);
  CHECK(!out.handoverReady && sleep.link.st.volt_want_prop == PIANO_CHG_PD_FIXED &&
        sleep.link.st.volt_want_value == 5000 && !piano_charge_pps_due(&sleep.link.st, sleep.now + 60000));
  for (unsigned i = 0; i < sleep.m.queued; ++i) CHECK(sleep.m.queue[i].property != PIANO_MCA_PPS);
  v.willSleep = false; v.wakes = 1;
  sleep.link.step(sleep.m, v, out);
  CHECK(out.resync && sleep.link.st.hv != PIANO_CHG_HV_ON && !sleep.link.st.pps_acked &&
        sleep.link.st.volt_want_prop != PIANO_CHG_PPS);

  Bench noHealth(ppsBank(), ppsOptions());
  noHealth.link.cfg.limit = 0; noHealth.link.syncPpsOption(noHealth.m);
  CHECK(!noHealth.untilOn() && !noHealth.count(PIANO_CHG_PPS));
  CHECK(!piano_mca_write_allowed_for(&noHealth.m, PIANO_MCA_PPS, word, 4));
  noHealth.link.cfg.limit = 1; noHealth.link.cfg.resume_pct = 76; noHealth.link.syncPpsOption(noHealth.m);
  CHECK(!noHealth.untilOn() && !noHealth.count(PIANO_CHG_PPS));

  const auto generation = sleep.contract.generation;
  piano_contract_timeout(&sleep.contract, sleep.now);
  CHECK(sleep.contract.quarantined && !piano_contract_fresh(&sleep.contract, sleep.now));
  CHECK(piano_contract_recover_detach(&sleep.contract) && sleep.contract.generation > generation &&
        !sleep.contract.offer_n && !sleep.contract.rdo);
  CHECK(!piano_contract_recover_detach(&sleep.contract));
}

static void ppsThermals() {
  Bench b(ppsBank(), ppsOptions());
  CHECK(b.untilOn() && b.icl == 2500);
  auto start = b.writes.size();
  b.skin.virtual_milli_c = 42400; b.ticks(4);
  CHECK(b.icl == 2500);
  b.skin.virtual_milli_c = 42500; b.tick();
  CHECK(b.icl == 2500);  // first warm sample
  b.tick(); CHECK(b.icl == 2500);
  b.tick(); CHECK(b.icl == 2250);
  b.skin.virtual_milli_c = 43000; b.tick(); CHECK(b.icl == 2000);
  b.skin.virtual_milli_c = 43500; b.tick(); CHECK(b.icl == 1750);
  CHECK(b.link.st.hv_ma == 3000 && b.contract.ma == 3000 && b.fcc == 3500);
  for (int temp : {43400, 43500, 43300, 43500}) {
    b.skin.virtual_milli_c = temp; b.tick(); CHECK(b.icl == 1750);
  }
  b.skin.virtual_milli_c = 43200;
  b.tick(); CHECK(b.icl == 1750);
  b.tick(); CHECK(b.icl == 1750);
  b.tick(); CHECK(b.icl == 2000);
  CHECK(!b.wrote(PIANO_CHG_PD_FIXED, 5000, start));
  b.skin.virtual_milli_c = 44000; start = b.writes.size(); b.ticks(8);
  CHECK(b.bus == 5000 && b.link.st.pps_skin_hot && b.wrote(PIANO_CHG_PD_FIXED, 5000, start));
  b.skin.virtual_valid = 0; b.ticks(6);
  CHECK(b.bus == 5000 && b.link.st.pps_skin_hot);
  b.skin.virtual_valid = 1; b.skin.virtual_milli_c = 41999;
  CHECK(b.untilOn());
  b.ticks(10); CHECK(b.icl == 2500);
  b.board.milli_c[PIANO_BOARD_TEMP_CHARGER] = 75000; start = b.writes.size(); b.ticks(12);
  CHECK(b.wrote(PIANO_CHG_PD_FIXED, 5000, start));
  CHECK(b.wrote(PIANO_CHG_PPS, piano_charge_pps_word(9000, 1600), start) && b.icl == 1600);
}

static void batteryDrivenBudget() {
  for (unsigned mode : {1u, 2u}) {
    auto opt = ppsOptions();
    opt.hv = mode;
    for (int busDraw : {0, 2800}) {
      Bench b(xiaomi67(), opt);
      b.measuredIbusMa = busDraw;
      b.tick();
      CHECK(!b.raises && b.icl <= 500 && b.fcc <= 500);
      b.tick();
      CHECK(b.raises == 1 && b.link.st.hv_ma == (mode == 1 ? 2500u : 3000u) && b.icl <= 500);
      b.tick();
      CHECK(b.link.st.hv == PIANO_CHG_HV_ON && b.icl == 2500 && b.fcc == 4000 && b.fv == 4480);
      CHECK((mode == 1 && b.wrote(PIANO_CHG_PD_FIXED, 9000)) ||
            (mode == 2 && b.wrote(PIANO_CHG_PPS, piano_charge_pps_word(9000, 3000))));
      CHECK(!b.wrote(PIANO_CHG_ICL, 1600) && !b.wrote(PIANO_CHG_ICL, 3000));
      // The PMIC stays in CV at the requested float as measured current falls.
      for (auto &pack : b.packs) {
        pack.socPct = 79;
        pack.voltageMv = 4480;
        pack.currentMa = 100;
      }
      b.tick();
      CHECK(b.enable && b.fv == 4480 && b.fcc == 4000 && b.icl == 2500);
      CHECK(!piano_mca_write_allowed_for(&b.m, PIANO_MCA_TERM_VOLT, 4540, 4));
    }
  }
  for (uint32_t mv : {12000u, 15000u, 20000u}) {
    for (bool pps : {false, true}) {
      const Charger offer{.fw = {{5000, 5000, 3000}, {pps ? 3300u : mv, mv, 3000}}, .n = 2};
      Bench b(offer, ppsOptions());
      b.ticks(6);
      CHECK(b.bus == 5000 && b.link.st.hv_ma == 0 && b.raises == 0 && b.fv == 4400);
      CHECK(!b.count(PIANO_CHG_PD_FIXED) && !b.count(PIANO_CHG_PPS));
      CHECK(!piano_charge_write_allowed(&b.link.cfg, PIANO_CHG_PD_FIXED, mv, 4));
      CHECK(!piano_mca_write_allowed_for(&b.m, PIANO_MCA_PD_FIXED, mv, 4));
      const auto word = piano_charge_pps_word(mv, 3000);
      CHECK(!piano_charge_write_allowed(&b.link.cfg, PIANO_CHG_PPS, word, 4));
      CHECK(!piano_mca_write_allowed_for(&b.m, PIANO_MCA_PPS, word, 4));
    }
  }
  // the cell derate at 9 V; with the warm band (piano-power-warm-fcc, default 1, 2026-11-29 thermal envelope) the charge current is
  // also at its 500 mA floor from 45 C, without it (warmFcc false) it stays at the row's 3500 mA as before
  for (bool warm : {true, false}) {
    Options fixed; fixed.caps = true; fixed.warmFcc = warm;
    Bench w(xiaomi67(), fixed);
    CHECK(w.untilOn());
    w.ticks(8);   // the raise window: the stock row min(2 * ICL, 4000) is in force (20261130 parity)
    CHECK(w.fcc == 4000);
    w.packs[1].tempDeciC = 455;
    w.tick(); CHECK(w.icl == 2500);
    w.tick(); CHECK(w.icl == 2500);
    for (unsigned expect : {2250u, 2000u, 1750u, 1500u}) {
      w.tick();
      const unsigned row = expect >= 2000 ? 4000u : expect == 1750 ? 3500u : 3000u;   // min(2 * ICL, 4000)
      CHECK(w.icl == expect && w.fcc == (warm ? 500u : row) && w.link.st.hv_ma == 2500);
    }
  }
  Options fixed; fixed.caps = true;
  Bench hot(xiaomi67(), fixed);
  CHECK(hot.untilOn());
  hot.packs[1].tempDeciC = 455;
  hot.ticks(6);
  hot.packs[1].tempDeciC = 460;
  hot.tick();
  CHECK(hot.icl <= 500 && hot.fv == 4400 && hot.link.st.hv != PIANO_CHG_HV_ON);
  hot.ticks(2);
  CHECK(hot.bus == 5000);
  hot.refuse.insert(key(PIANO_CHG_FV, 4060));
  hot.packs[1].tempDeciC = 480;   // even with fv-hot disabled and the cell below the voltage hold
  hot.tick();
  CHECK(!hot.enable && hot.fv == 4400 && hot.wrote(PIANO_CHG_FV, 4060));
  hot.refuse.clear();
  hot.tick(); hot.tick();
  CHECK(hot.enable && hot.fv == 4060);
  hot.packs[1].tempDeciC = 460; hot.tick();
  CHECK(hot.fv == 4060 && hot.bus == 5000);
  hot.packs[1].tempDeciC = 550;
  hot.tick();
  CHECK(!hot.enable && hot.link.st.hot);

  Bench cp(xiaomi67(), fixed);
  CHECK(cp.untilOn());
  cp.cpOff = false;
  cp.ticks(2);
  CHECK(cp.icl <= 500 && cp.bus == 9000 && !cp.wrote(PIANO_CHG_PD_FIXED, 5000));
  cp.cpOff = true;
  cp.tick();
  CHECK(cp.bus == 5000);

  for (unsigned collapse : {0u, 5000u, 7900u, 9700u}) {
    Bench sag(xiaomi67(), fixed);
    CHECK(sag.untilOn());
    const auto first = sag.writes.size();
    sag.bus = collapse;
    if (collapse == 0) sag.connected = false;
    if (collapse == 5000) sag.rdo = fixedRdo(1, 3000);
    sag.tick();
    CHECK(sag.link.st.pd_hv_sag && sag.fv == 4400);
    if (!sag.connected) {
      sag.connected = true; sag.bus = 5000; sag.rdo = fixedRdo(1, 3000);
    }
    sag.ticks(12);
    CHECK(sag.bus == 5000 && !sag.wrote(PIANO_CHG_PD_FIXED, 9000, first));
    sag.bus = 0; sag.connected = false; sag.ticks(5);
    sag.connected = true; sag.bus = 5000; sag.rdo = fixedRdo(1, 3000);
    CHECK(sag.untilOn());
  }
}

// piano-power-qc: QC2/QC3 through 0x2011 behind the barrier, 5 V on any loss.
static void qcPath() {
  Options o; o.qc = true;
  Bench b(qc(PIANO_CHG_T_HVDCP3), o);
  b.ticks(1);
  CHECK((b.link.in.valid & PIANO_CHG_IN_NONPD) && !(b.link.in.valid & PIANO_CHG_IN_CONTRACT));
  CHECK(b.untilOn() && b.raises == 1 && b.wrote(PIANO_CHG_QC_VOLT, 9000) && b.bus == 9000);
  b.ticks(2);
  CHECK(b.icl == 1600 && b.fcc == 1500 && b.path() == PIANO_CHG_PATH_QC_9V);
  Options oc = o; oc.caps = true;
  Bench c(qc(PIANO_CHG_T_HVDCP3_B), oc);
  CHECK(c.untilOn()); c.ticks(2);
  CHECK(c.icl == 1600 && c.fcc == 3600);   // 20261130 parity: the stock QC3 row 3600 (MCA_FCC_MAX_MA), not 2 x ICL
  Bench c2(qc(PIANO_CHG_T_HVDCP), oc);
  CHECK(c2.untilOn()); c2.ticks(2);
  CHECK(c2.icl == 1200 && c2.fcc == 2600);  // 20261130 parity: the stock QC2 row 2600, not 2 x ICL
  // the source drops to 5 V by itself: 0x2011 = 5000, blocked until a detach
  auto start = b.writes.size();
  b.bus = 5000; b.ticks(4);
  CHECK(b.wrote(PIANO_CHG_QC_VOLT, 5000, start) && b.link.st.hv == PIANO_CHG_HV_BLOCKED && b.icl <= 1600 && b.fcc <= 1500);
  const auto raises = b.raises; b.ticks(10);
  CHECK(b.raises == raises);
  b.connected = false; b.bus = 0; b.ticks(2);
  b.connected = true; b.bus = 5000;   // physical UCSI detach and replug
  CHECK(b.untilOn(20) && b.raises == raises + 1);
  // a bounded inhibit (the 80 % stop's vote): 5 V and charging off; lifted: asked again after the pause
  start = b.writes.size();
  CHECK(!piano_charge_config_transaction(&b.link.cfg, 1, 80, 75, 1, 1));
  b.ticks(4);
  CHECK(!b.enable && b.bus == 5000 && b.wrote(PIANO_CHG_QC_VOLT, 5000, start));
  CHECK(!piano_charge_config_transaction(&b.link.cfg, 1, 80, 75, 1, 0));
  CHECK(b.untilOn(20) && b.enable);
  // mode 0: 5 V and no request any more
  start = b.writes.size();
  CHECK(!piano_charge_config_transaction(&b.link.cfg, 1, 80, 75, 0, 0));
  b.ticks(10);
  CHECK(b.bus == 5000 && b.wrote(PIANO_CHG_QC_VOLT, 5000, start) && !b.wrote(PIANO_CHG_QC_VOLT, 9000, start));
  // the firmware refuses 9 V: the session waits at the barrier's currents, then 5 V and blocked
  Bench r(qc(PIANO_CHG_T_HVDCP3), o); r.refuse.insert(key(PIANO_CHG_QC_VOLT, 9000));
  r.ticks(16);
  CHECK(r.bus == 5000 && r.link.st.hv != PIANO_CHG_HV_ON && r.icl <= 1600 && r.fcc <= 1500);
  // a source that answers with 10.2 V: never taken as 9 V, back to 5 V
  Charger hi = qc(PIANO_CHG_T_HVDCP3); hi.nineVoltBus = 10200;
  Bench v(hi, o); v.ticks(14);
  CHECK(v.link.st.hv == PIANO_CHG_HV_BLOCKED && v.wrote(PIANO_CHG_QC_VOLT, 5000) && v.bus == 5000);
  // a hot pack: no request
  Bench t(qc(PIANO_CHG_T_HVDCP3), o);
  for (auto &g : t.packs) g.tempDeciC = 460;
  t.ticks(16);
  CHECK(!t.raises && t.bus == 5000);
  // a PD charger the firmware calls HVDCP3: the UCSI status says PD, so no QC request (the PD session decides)
  Charger pdqc = fixedOnly(); pdqc.type = PIANO_CHG_T_HVDCP3;
  Bench d(pdqc, o); d.ticks(16);
  CHECK(!d.count(PIANO_CHG_QC_VOLT));
}

// The other safety fallbacks of the PD session with the options on: a bus out of window after the request, a lost contract.
static void pdFallbacks() {
  Options o; o.order = o.caps = true;
  Charger hi = xiaomi67(); hi.nineVoltBus = 10200;
  Bench v(hi, o); v.ticks(14);
  CHECK(v.link.st.hv != PIANO_CHG_HV_ON && v.wrote(PIANO_CHG_PD_FIXED, 5000) && v.icl <= 1600 && v.fcc <= 1500);
  Charger lo = xiaomi67(); lo.nineVoltBus = 7000;
  Bench w(lo, o); w.ticks(14);
  CHECK(w.link.st.hv != PIANO_CHG_HV_ON && w.wrote(PIANO_CHG_PD_FIXED, 5000));
  Bench b(xiaomi67(), o);
  CHECK(b.untilOn()); b.ticks(1);
  const auto start = b.writes.size();
  b.fwReady = false; b.ticks(5);   // the firmware leaves SNK_Ready: the list is withdrawn, the contract goes
  CHECK(b.wrote(PIANO_CHG_PD_FIXED, 5000, start) && b.bus == 5000 && b.icl <= 500);
}

// piano-power-fv-hot: 4060 mV from 48 C, the warm hold at that float, 4400 again below 46 C; the 80/75 limit unchanged.
static void warmFloat() {
  Options o; o.hv = 0; o.fvHot = true;
  Bench b(fixedOnly(), o);
  b.ticks(4);
  CHECK(!b.count(PIANO_CHG_FV) && b.fv == 4400);
  for (auto &g : b.packs) {g.tempDeciC = 485; g.voltageMv = 4000;}
  b.ticks(3);
  CHECK(b.fv == 4060 && b.link.st.term_hot && !b.link.st.fv_hold && b.enable);
  for (auto &g : b.packs) g.voltageMv = 4080;   // above the warm float: held
  b.ticks(2);
  CHECK(b.link.st.fv_hold && !b.enable && b.link.plan.why_off == PIANO_CHG_OFF_WARM_FV);
  for (auto &g : b.packs) g.tempDeciC = 470;   // 47 C: still the warm row (hysteresis to 46)
  b.ticks(2);
  CHECK(b.fv == 4060 && !b.enable);
  for (auto &g : b.packs) g.tempDeciC = 455;
  b.ticks(3);
  CHECK(b.fv == 4400 && !b.link.st.term_hot && !b.link.st.fv_hold && b.enable);
  CHECK(b.link.cfg.limit && b.link.cfg.stop_pct == 80 && b.link.cfg.resume_pct == 75);
  // the 80 % stop wins over a warm release: still held at 80 %
  for (auto &g : b.packs) {g.socPct = 80; g.tempDeciC = 300;}
  b.ticks(3);
  CHECK(!b.enable && b.link.plan.why_off == PIANO_CHG_OFF_LIMIT);
  // without the option the float is never written, whatever the temperature
  Options n; n.hv = 0;
  Bench d(fixedOnly(), n);
  for (auto &g : d.packs) {g.tempDeciC = 500; g.voltageMv = 4200;}
  d.ticks(6);
  CHECK(!d.count(PIANO_CHG_FV) && d.fv == 4400);
  // with 9 V on and the pack warming through 46 to 48 C: 5 V first (45 C), then the warm float
  Options h; h.caps = h.fvHot = true;
  Bench w(xiaomi67(), h);
  CHECK(w.untilOn());
  for (auto &g : w.packs) g.tempDeciC = 490;
  w.ticks(6);
  CHECK(w.bus == 5000 && w.fv == 4060 && w.fcc <= 1500);
}

// The codec side: the fast rows and the warm float only with their options.
static void codec() {
  PianoMca m{};
  piano_mca_init(&m, 1, 1); piano_mca_use_external_policy(&m, 1, 1, 0);
  CHECK(!piano_mca_write_allowed_for(&m, PIANO_MCA_FCC, 3000, 4) && piano_mca_write_allowed_for(&m, PIANO_MCA_FCC, 1500, 4));
  CHECK(!piano_mca_write_allowed_for(&m, PIANO_MCA_TERM_VOLT, 4060, 4) && !piano_mca_write_allowed_for(&m, PIANO_MCA_TERM_VOLT, 4400, 4));
  CHECK(!piano_mca_write_allowed_for(&m, PIANO_MCA_QC_VOLT, 9000, 4));
  piano_mca_allow_fast(&m, 1, 1); piano_mca_use_external_policy(&m, 1, 1, 1);
  CHECK(piano_mca_write_allowed_for(&m, PIANO_MCA_FCC, 3600, 4) && piano_mca_write_allowed_for(&m, PIANO_MCA_FCC, 4000, 4) &&
        !piano_mca_write_allowed_for(&m, PIANO_MCA_FCC, 4001, 4));
  CHECK(piano_mca_write_allowed_for(&m, PIANO_MCA_TERM_VOLT, 4060, 4) && piano_mca_write_allowed_for(&m, PIANO_MCA_TERM_VOLT, 4400, 4));
  CHECK(!piano_mca_write_allowed_for(&m, PIANO_MCA_TERM_VOLT, 4480, 4) && !piano_mca_write_allowed_for(&m, PIANO_MCA_TERM_VOLT, 4060, 1));
  CHECK(piano_mca_write_allowed_for(&m, PIANO_MCA_QC_VOLT, 9000, 4) && !piano_mca_write_allowed_for(&m, PIANO_MCA_QC_VOLT, 12000, 4));
  PianoMca off{};
  piano_mca_init(&off, 0, 1); piano_mca_use_external_policy(&off, 1, 1, 1); piano_mca_allow_fast(&off, 1, 1);
  CHECK(!off.fcc_fast && !off.fv_hot);   // reads only: nothing admitted
  // the policy's own allowlist follows the options
  PianoChargeConfig c; piano_charge_config_default(&c); c.strict_contract = 1; c.hv = 1;
  CHECK(!piano_charge_write_allowed(&c, PIANO_CHG_FCC, 1600, 4) && !piano_charge_write_allowed(&c, PIANO_CHG_ICL, 2500, 4));
  CHECK(!piano_charge_write_allowed(&c, PIANO_CHG_PPS, piano_charge_pps_word(9000, 1600), 4));
  CHECK(!piano_charge_write_allowed(&c, PIANO_CHG_QC_VOLT, 9000, 4) && !piano_charge_write_allowed(&c, PIANO_CHG_FV, 4060, 4));
  c.hv_caps = c.hv_order = c.qc = c.fv_hot = c.limit = 1;
  CHECK(piano_charge_write_allowed(&c, PIANO_CHG_FCC, 3600, 4) && piano_charge_write_allowed(&c, PIANO_CHG_FCC, 4000, 4) &&
        !piano_charge_write_allowed(&c, PIANO_CHG_FCC, 4001, 4));
  CHECK(piano_charge_write_allowed(&c, PIANO_CHG_ICL, 3000, 4) && !piano_charge_write_allowed(&c, PIANO_CHG_ICL, 3001, 4));
  CHECK(piano_charge_write_allowed(&c, PIANO_CHG_PPS, piano_charge_pps_word(9000, 1600), 4));
  CHECK(!piano_charge_write_allowed(&c, PIANO_CHG_PPS, piano_charge_pps_word(11000, 3000), 4));
  CHECK(piano_charge_write_allowed(&c, PIANO_CHG_QC_VOLT, 9000, 4) && piano_charge_write_allowed(&c, PIANO_CHG_FV, 4060, 4));
  CHECK(piano_charge_write_allowed(&c, PIANO_CHG_FV, 4480, 4));
  CHECK(!piano_charge_write_allowed(&c, PIANO_CHG_FV, 4481, 4));
  CHECK(piano_charge_qc_icl_9v(PIANO_CHG_T_HVDCP) == 1200 && piano_charge_qc_icl_9v(PIANO_CHG_T_HVDCP3P5) == 1600 &&
        !piano_charge_qc_icl_9v(PIANO_CHG_T_PD) && piano_charge_qc_fcc_9v(PIANO_CHG_T_HVDCP) == 2600);
}

// Fast-charge analysis (11-30): what the installed profile does with each firmware list layout of the same charger (a characterization of
// the current strict contract path, not a wish): wire order and filtered fixed-first reach 9 V on the fixed object; an APDO-first
// list is refused as a whole (ChargeContract.h piano_contract_firmware_pdos: vSafe5V first, fixed before APDOs), so no contract is
// ever valid, no voltage request is planned and the session stays at 5 V. Flip these expectations only with the MCA-authority
// fixed-9 V change named in the analysis (its Fix-image gate), never by sorting the list.
static void firmwareListOrder() {
  for (int canon = 0; canon < 2; ++canon)
  for (int layout = 0; layout < 3; ++layout) {
    Options o; o.order = o.caps = o.qc = o.fvHot = o.installed = true; o.canon = canon;
    Bench b(thirdParty65(layout), o);
    const bool on = b.untilOn(24);
    b.ticks(2);
    if (getenv("FC_DEBUG"))
      std::printf("  canon %d layout %d: on=%d bus=%u icl=%u fcc=%u valid=%u err=%u rejects=%u path=%d fallback=%u ladder=%u raises=%u\n",
                  canon, layout, on, b.bus, b.icl, b.fcc, b.contract.valid, b.contract.last_error, b.contract.offer_rejects, b.path(),
                  b.link.plan.fallback, b.link.st.ladder, b.raises);
    if (layout < 2 || canon) {
      CHECK(on && b.bus == 9000 && b.wrote(PIANO_CHG_PD_FIXED, 9000) && b.contract.valid && b.contract.mv == 9000);
      CHECK(b.path() == PIANO_CHG_PATH_PD_9V && b.icl == 1600);   // the firmware's 1600 mA RDO bounds the fixed 9 V budget
      CHECK(b.contract.offer_canon == (layout == 2));                // a source-order list never takes the canonical reading
      CHECK(!b.count(PIANO_CHG_PPS) && b.contract.protocol == PIANO_CONTRACT_FIXED);
    } else {
      // today's installed behaviour: the list is refused, no contract, the PD unmapped 5 V row (1500 mA), never 9 V
      CHECK(!on && !b.raises && b.bus == 5000 && !b.contract.valid && b.contract.offer_rejects > 0);
      CHECK(!b.count(PIANO_CHG_PD_FIXED) && !b.count(PIANO_CHG_PPS));
      CHECK(b.icl == 1500 && b.path() == PIANO_CHG_PATH_PD_5V);
    }
  }
  // canonical reading, a wrong suffix assumption (the firmware left out a fixed object below 9 V, so 9 V is wire object 3): the
  // 9 V RDO decodes past the two-object table, the session never confirms 9 V and goes back to 5 V (fail closed)
  {
    Options o; o.order = o.caps = o.qc = o.fvHot = o.installed = o.canon = true;
    Charger c = thirdParty65(2); c.fixed9Object = 3;
    Bench b(c, o);
    const bool on = b.untilOn(24);
    b.ticks(4);
    CHECK(!on && b.link.st.hv != PIANO_CHG_HV_ON && b.wrote(PIANO_CHG_PD_FIXED, 9000) && b.wrote(PIANO_CHG_PD_FIXED, 5000));
    CHECK(b.bus == 5000 && b.icl <= 3000 && b.contract.valid && b.contract.mv == 5000);   // the 5 V contract row stays
    if (getenv("FC_DEBUG")) std::printf("  canon wrong-object: on=%d bus=%u icl=%u hv=%u valid=%u\n", on, b.bus, b.icl, b.link.st.hv,
                                        b.contract.valid);
  }
  // the live switch (machdep.piano_power_pdo_canon): off mid-session withdraws the offer it took; the session leaves 9 V
  {
    Options o; o.order = o.caps = o.qc = o.fvHot = o.installed = o.canon = true;
    Bench b(thirdParty65(2), o);
    CHECK(b.untilOn(24) && b.contract.offer_canon);
    const auto start = b.writes.size();
    piano_contract_allow_canon(&b.contract, 0);
    CHECK(!b.contract.offer_n && !b.contract.offer_canon && b.contract.offer_withdrawals == 1);
    b.ticks(6);
    CHECK(b.link.st.hv != PIANO_CHG_HV_ON && b.wrote(PIANO_CHG_PD_FIXED, 5000, start) && b.bus == 5000 && !b.contract.valid);
    CHECK(b.icl <= 1500);
    if (getenv("FC_DEBUG")) std::printf("  canon live off: hv=%u bus=%u icl=%u valid=%u\n", b.link.st.hv, b.bus, b.icl, b.contract.valid);
  }
  // canonical reading, fail-closed cases: no vSafe5V, a fixed object below 5 V, a repeated voltage, an unencodable triplet
  {
    uint32_t out[7];
    const uint32_t noSafe[2][3] = {{3300, 11000, 3000}, {9000, 9000, 3000}};
    const uint32_t low[3][3] = {{3300, 11000, 3000}, {5000, 5000, 3000}, {3300, 3300, 2000}};
    const uint32_t twice[3][3] = {{3300, 11000, 3000}, {9000, 9000, 3000}, {9000, 9000, 2000}};
    const uint32_t bad[3][3] = {{3300, 11000, 3000}, {5000, 5000, 3000}, {9000, 9000, 7000}};
    const uint32_t ok[4][3] = {{3600, 10000, 5000}, {3600, 11000, 5000}, {5000, 5000, 3000}, {9000, 9000, 3000}};   // 11-28 capture
    CHECK(!piano_contract_firmware_canon(noSafe, 2, out) && !piano_contract_firmware_canon(low, 3, out));
    CHECK(!piano_contract_firmware_canon(twice, 3, out) && !piano_contract_firmware_canon(bad, 3, out));
    CHECK(!piano_contract_firmware_pdos(ok, 4, out) && piano_contract_firmware_canon(ok, 4, out) == 2);
    CHECK(out[0] == piano_contract_firmware_pdo_word(5000, 5000, 3000) && out[1] == piano_contract_firmware_pdo_word(9000, 9000, 3000));
    CHECK(!out[2] && !out[6]);
  }
  // the Xiaomi adapter after MiPPS (11-28 capture: that 4-tuple list, RDO object 7 a PPS-format vendor object at 5 V): the
  // canonical reading leaves it unmapped (object 7 is past the two fixed objects), so the bounded 5 V row and the pump's own MCA
  // path stay exactly as on Run 5; only a fixed request after the pump hands back can validate (objects 1 and 2)
  for (int canon = 0; canon < 2; ++canon) {
    Options o; o.order = o.caps = o.qc = o.fvHot = o.installed = true; o.canon = canon;
    Charger x;
    const uint32_t l[4][3] = {{3600, 10000, 5000}, {3600, 11000, 5000}, {5000, 5000, 3000}, {9000, 9000, 3000}};
    for (unsigned i = 0; i < 4; ++i) for (unsigned k = 0; k < 3; ++k) x.fw[i][k] = l[i][k];
    x.n = 4; x.fixed9Object = 2; x.fixed9RdoMa = 1600; x.type = PIANO_CHG_T_PPS;
    Bench b(x, o);
    b.rdo = 0x7301f441u;
    b.ticks(10);
    CHECK(!b.contract.valid && b.contract.last_error == (canon ? PIANO_CONTRACT_RDO : PIANO_CONTRACT_NO_PDOS) && b.bus == 5000 && !b.raises);
    CHECK(b.icl == 1500 && b.link.st.ladder == PIANO_CHG_LAD_5V);
    CHECK(b.contract.offer_canon == canon);
    if (getenv("FC_DEBUG")) std::printf("  post-auth canon %d: icl=%u ladder=%u valid=%u\n", canon, b.icl, b.link.st.ladder, b.contract.valid);
    // the pump's hand-back: fixed 5 V on object 1 (ChargePumpSession's withdrawal); with the canonical reading this is a contract
    b.rdo = fixedRdo(1, 3000);
    const bool on = b.untilOn(24);
    b.ticks(2);
    if (getenv("FC_DEBUG")) std::printf("  post-auth canon %d after 5 V: on=%d bus=%u icl=%u valid=%u mv=%u\n", canon, on, b.bus, b.icl,
                                        b.contract.valid, b.contract.mv);
    if (canon) CHECK(on && b.bus == 9000 && b.contract.valid && b.contract.mv == 9000 && b.icl == 1600);
    else CHECK(!on && b.bus == 5000 && !b.contract.valid && b.icl == 1500);
  }
}

// chgalign round 3 item 4 (2026-12-01): cfg.stock_table's PD 5 V row follows the source's 5 V PDO up to 3000 mA (the
// daily profile's codec bound; Ubuntu's 5 V input ceiling), so the bounded 5 V fallback of a source whose contract never
// validates no longer sits at the stage-A 1500 on a 5 V / 3 A adapter. Off, every value is today's.
static void stockTable5v() {
  for (int stock = 0; stock < 2; ++stock) {
    Options o; o.order = o.caps = o.qc = o.fvHot = o.installed = o.canon = true; o.stockTable = stock != 0;
    Charger x;
    const uint32_t l[4][3] = {{3600, 10000, 5000}, {3600, 11000, 5000}, {5000, 5000, 3000}, {9000, 9000, 3000}};
    for (unsigned i = 0; i < 4; ++i) for (unsigned k = 0; k < 3; ++k) x.fw[i][k] = l[i][k];
    x.n = 4; x.fixed9Object = 2; x.fixed9RdoMa = 1600; x.type = PIANO_CHG_T_PPS;
    Bench b(x, o);
    b.rdo = 0x7301f441u;   // the vendor object: the contract never validates, the bounded 5 V row governs
    b.ticks(10);
    CHECK(!b.contract.valid && b.bus == 5000 && !b.raises && b.path() == PIANO_CHG_PATH_PD_5V);
    CHECK(b.icl == (stock ? 3000u : 1500u));
    if (getenv("FC_DEBUG")) std::printf("  stock-table %d: icl=%u ladder=%u\n", stock, b.icl, b.link.st.ladder);
  }
  // a 5 V / 2 A source: the row takes the PDO's 2000 mA under stock_table (a lower offer stands)
  {
    Options o; o.order = o.caps = o.qc = o.fvHot = o.installed = true; o.stockTable = true;
    Charger x;
    const uint32_t l[3][3] = {{3600, 10000, 5000}, {5000, 5000, 2000}, {9000, 9000, 2000}};
    for (unsigned i = 0; i < 3; ++i) for (unsigned k = 0; k < 3; ++k) x.fw[i][k] = l[i][k];
    x.n = 3; x.type = PIANO_CHG_T_PPS;
    Bench b(x, o);
    b.rdo = 0x7301f441u;   // the same unmapped vendor object: the bounded 5 V row governs
    b.ticks(10);
    CHECK(!b.contract.valid && b.bus == 5000 && !b.raises && b.path() == PIANO_CHG_PATH_PD_5V);
    CHECK(b.icl == 2000);
    if (getenv("FC_DEBUG")) std::printf("  stock-table 2 A: icl=%u valid=%u\n", b.icl, b.contract.valid);
  }
}

int main() {
  dailyUnchanged();
  order();
  caps();
  ppsBounds();
  ppsRefresh();
  ppsLifecycle();
  ppsThermals();
  batteryDrivenBudget();
  qcPath();
  pdFallbacks();
  warmFloat();
  codec();
  firmwareListOrder();
  stockTable5v();
  std::printf("fast charge (charge/pd1): %u checks / %u failures\n", checks, failures);
  return failures ? 1 : 0;
}
