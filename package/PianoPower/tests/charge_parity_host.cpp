// charge_parity_host: the 20261130 charge-parity switches (PARITY.md), each against a charger model of its protocol.
// Build: c++ -std=c++20 -Wall -Wextra -Werror -I .. tests/charge_parity_host.cpp ChargePolicy.o ChargePumpSession.o -o charge_parity_host
// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "ChargePolicy.h"
#include "ChargePumpSession.h"
#include "ChargePump.h"
#include "ChargeLink.h"
#include "ChargePumpMca.h"
#include <algorithm>
#include <iostream>
#include <vector>
#include <cstdio>
#include <cstring>
#include <initializer_list>

static unsigned gChecks = 0, gFails = 0;
#define CHECK(expr, ...) do { ++gChecks; if (!(expr)) { ++gFails; std::printf("FAIL %s:%d: %s", __FILE__, __LINE__, #expr); \
        std::printf(" " __VA_ARGS__); std::printf("\n"); } } while (0)

// --------------------------------------------------------------------- the charger models
// A firmware model of one decide() call: writes are taken (read back on the next call), the model answers like
// PianoMca's cycle (ICL and enable read back, FCC does not, FV as 2 x mV - 3600). The source side is a field set.
struct Rig {
    PianoChargeConfig cfg{};
    PianoChargeInput in{};
    PianoChargeState st{};
    PianoChargePlan p{};
    uint64_t now = 0;
    // model state
    uint32_t icl_rb = 100, fv_raw = 0; int enable_rb = 1;
    uint32_t written_icl = 0, written_fcc = 0, written_fv = 0, written_volt_prop = 0, written_volt_value = 0;
    int written_enable = -1;

    Rig() {
        piano_charge_config_default(&cfg);
        piano_charge_init(&st);
        zero();
    }
    void zero() {
        memset(&in, 0, sizeof in);
        in.now_ms = now;
        in.generation = 1;
        in.type = PIANO_CHG_T_DCP;
        in.bus_mv = 5000;
        in.icl_ma = int(icl_rb);
        in.enable = enable_rb;
        in.tbat_c = 30;
        in.soc_max_pct = 50; in.soc_min_pct = 50;
        in.vbat_max_mv = 4000;
        in.t_warm_dc = 300; in.t_cool_dc = 300;
        in.ibat_ma = 500;
        in.gauge_ms = now;
        in.typec_source = 1; in.rp_ma = 0;
        in.t_ntc_dc = 300; in.t_chgr_dc = 300; in.t_conn1_dc = 300; in.t_conn2_dc = 300;
        in.safety = PIANO_CHG_SAFE_ALL;
        in.valid = PIANO_CHG_IN_BUS | PIANO_CHG_IN_TYPE | PIANO_CHG_IN_ICL | PIANO_CHG_IN_ENABLE | PIANO_CHG_IN_FV |
                   PIANO_CHG_IN_TBAT | PIANO_CHG_IN_GAUGES | PIANO_CHG_IN_TYPEC | PIANO_CHG_IN_NTC | PIANO_CHG_IN_CHGR |
                   PIANO_CHG_IN_CONN1 | PIANO_CHG_IN_CONN2 | PIANO_CHG_IN_IBUS;
        st.attach_ms = now;
        st.attached = 1;
        st.type = in.type;
    }
    void step() {
        in.now_ms = now;
        in.icl_ma = int(icl_rb);
        in.enable = enable_rb;
        in.fv_raw = fv_raw ? int(fv_raw) : int(in.fv_raw);
        piano_charge_decide(&cfg, &in, &st, &p);
        for (unsigned i = 0; i < p.writes; ++i) {
            const auto &w = p.write[i];
            CHECK(piano_charge_write_allowed(&cfg, w.property, w.value, w.bytes), "prop %#x value %u", w.property, w.value);
            switch (w.property) {
            case PIANO_CHG_ICL: written_icl = w.value; icl_rb = w.value; break;
            case PIANO_CHG_FCC: written_fcc = w.value; break;
            case PIANO_CHG_FV: written_fv = w.value; fv_raw = piano_charge_fv_raw(w.value); break;
            case PIANO_CHG_ENABLE: written_enable = int(w.value); enable_rb = int(w.value); break;
            case PIANO_CHG_PD_FIXED: case PIANO_CHG_QC_VOLT:
                written_volt_prop = w.property; written_volt_value = w.value;
                in.bus_mv = w.value >= 9000 ? 9000 : 5000;   // the source takes the contract
                break;
            default: break;
            }
            piano_charge_ack(&st, w.property, w.value, 0);
        }
        now += 5000;
    }
    void settle(unsigned n = 6) {for (unsigned i = 0; i < n; ++i) step();}
};

// A PPS/QC-capable pump source for the session model.
static PianoCpSys cpSys(uint32_t apdo_ma = 3000)
{
    PianoCpSys y{};
    y.now_ms = 20000;   // past the wake settle
    y.attach_seq = 1;
    y.attached = y.physical_sink = y.awake = 1;
    y.gauges_valid = y.cells_valid = 1;
    y.soc_pct = 50;
    y.vbat_max_mv = 4100; y.vbat_min_mv = 4050;
    y.ibat_a_ma = y.ibat_b_ma = 500;
    y.t_cool_dc = y.t_warm_dc = 300;
    y.conn_valid = 1; y.t_conn_dc = 300;
    y.bus_valid = 1; y.vbus_mv = 9000; y.ibus_ma = 1000;
    y.src_kind = PIANO_CPS_SRC_PPS;
    y.apdo_min_mv = 3300; y.apdo_max_mv = 11000; y.apdo_ma = apdo_ma;
    y.contract_valid = 1; y.contract_pps = 1; y.contract_mv = 9000; y.contract_ma = apdo_ma;
    return y;
}
static piano_cp_in cpDrv()
{
    piano_cp_in d{};
    d.now_ms = 20000;
    d.armed = d.present = d.ctrl2_valid = 1;
    d.mipps_done = 1; d.mipps_verified = 1; d.source_budget_ma = 6000;
    d.stat_valid = 1;
    return d;
}

// --------------------------------------------------------------------- the scenarios
static void jeitaRows()
{   // the stock rows as data (xiaomi_mca.c xiaomi_mca_jeita_ma), and the warm band still clamping when on
    CHECK(piano_charge_fcc_jeita(8000, 1, 2) == 880);
    CHECK(piano_charge_fcc_jeita(8000, 1, 7) == 1768);
    CHECK(piano_charge_fcc_jeita(8000, 1, 12) == 4520);
    CHECK(piano_charge_fcc_jeita(8000, 1, 17) == 7232);
    CHECK(piano_charge_fcc_jeita(8000, 1, 25) == 8000);
    CHECK(piano_charge_fcc_jeita(8000, 1, 48) == 4520);
    CHECK(piano_charge_fcc_jeita(8000, 0, 25) == 8000);   // no temperature: the current stands
    CHECK(piano_charge_fcc_band(8000, 1, 42) == 1000);
    CHECK(piano_charge_fcc_band(8000, 1, 45) == 500);
}

static void stockTable()
{
    {   // a float/OCP source at 5 V: the stock row 1000 mA (was 500), everything else equal
        Rig r;
        r.in.type = PIANO_CHG_T_FLOAT;
        r.settle();
        CHECK(r.written_icl == 500, "default FLOAT row 500, got %u", r.written_icl);
    }
    {   // v1.6.5's tables
        Rig r;
        r.cfg.stock_table = 1;
        r.in.type = PIANO_CHG_T_FLOAT;
        r.settle();
        CHECK(r.written_icl == 1000, "stock FLOAT row 1000, got %u", r.written_icl);
        CHECK(r.written_fcc == 1000, "the FLOAT charge row 1000, got %u", r.written_fcc);
    }
    {   // the JEITA rows feed the charge current: a DCP at 2500 full (class row) clamped by the rows
        Rig r;
        r.cfg.stock_table = 1;
        r.in.t_warm_dc = r.in.t_cool_dc = r.in.tbat_c = 120;   // 12 degC: the row 4520 is above the stage-A cap
        r.settle();
        CHECK(r.written_fcc == 1500, "the stage-A cap governs under the warmer rows, got %u", r.written_fcc);
        r.in.t_warm_dc = r.in.t_cool_dc = r.in.tbat_c = 500;   // 50 degC: the 4520 row, the warm band's 500 floor on top
        r.now += 30000; r.settle(4);
        CHECK(r.written_fcc == 500, "the warm band clamps the >= 48 degC row, got %u", r.written_fcc);
    }
    {   // the general hot stop: >= 55 degC stops charging (enable 0) without the health mode; release below 53
        Rig r;
        r.cfg.stock_table = 1;
        r.in.t_warm_dc = r.in.t_cool_dc = 555;
        r.settle(4);
        CHECK(r.written_enable == 0, "the stock hot stop writes enable 0, got %d", r.written_enable);
        r.in.t_warm_dc = r.in.t_cool_dc = r.in.tbat_c = 535;
        r.settle(2);
        CHECK(r.written_enable != 1, "still hot at 53.5 degC: no resume yet");
        r.in.t_warm_dc = r.in.t_cool_dc = 300;
        r.settle(8);
        CHECK(r.written_enable == 1, "released below 53 degC: enable 1, got %d", r.written_enable);
    }
    {   // the general cold stop: < -9 degC stops; release at >= -7 (the health mode's 0/2 is its own, unchanged)
        Rig r;
        r.cfg.stock_table = 1;
        r.in.t_cool_dc = r.in.t_warm_dc = -100;
        r.settle(4);
        CHECK(r.written_enable == 0, "the stock cold stop writes enable 0, got %d", r.written_enable);
        r.in.t_cool_dc = r.in.t_warm_dc = -60;
        r.settle(8);
        CHECK(r.written_enable == 1, "released at >= -7 degC, got %d", r.written_enable);
    }
    {   // the cold float 4500 mV while every sensor reads <= 16 degC, left at 18
        Rig r;
        r.cfg.stock_table = 1;
        r.in.t_warm_dc = r.in.t_cool_dc = r.in.tbat_c = 150;
        r.in.t_ntc_dc = 150; r.in.t_conn1_dc = r.in.t_conn2_dc = 150; r.in.t_chgr_dc = 150;
        r.settle(4);
        CHECK(r.written_fv == 4500, "the cold float 4500, got %u", r.written_fv);
        r.in.t_warm_dc = r.in.tbat_c = 180;
        r.settle(4);
        CHECK(r.written_fv == 4400, "left at 18 degC: the firmware's 4400 again, got %u", r.written_fv);
    }
    {   // default off: no cold float, no stops, the old FLOAT row
        Rig r;
        r.in.t_warm_dc = r.in.t_cool_dc = r.in.tbat_c = 150;
        r.settle(4);
        CHECK(r.written_fv == 0, "default: no float write, got %u", r.written_fv);
        CHECK(r.written_icl == 1500, "default DCP row, got %u", r.written_icl);
    }
}

static void qcRows()
{   // the stock QC rows and the ceiling (v1.6.5 xiaomi_mca_hv_limits, MCA_FCC_MAX_MA)
    CHECK(piano_charge_qc_icl_9v(PIANO_CHG_T_HVDCP) == 1200 && piano_charge_qc_fcc_9v(PIANO_CHG_T_HVDCP) == 2600);
    CHECK(piano_charge_qc_icl_9v(PIANO_CHG_T_HVDCP3_B) == 1600 && piano_charge_qc_fcc_9v(PIANO_CHG_T_HVDCP3_B) == 3600);
    CHECK(piano_charge_qc_fcc_9v(PIANO_CHG_T_HVDCP3P5) == 3600);
    PianoChargeConfig c;
    piano_charge_config_default(&c);
    c.strict_contract = 1; c.hv = 1; c.hv_caps = 1; c.qc = 1;
    CHECK(piano_charge_write_allowed(&c, PIANO_CHG_FCC, 3500, 4) && piano_charge_write_allowed(&c, PIANO_CHG_FCC, 3600, 4));
    CHECK(piano_charge_write_allowed(&c, PIANO_CHG_FCC, 4000, 4) && !piano_charge_write_allowed(&c, PIANO_CHG_FCC, 4001, 4));
    c.hv_caps = 0;
    CHECK(!piano_charge_write_allowed(&c, PIANO_CHG_FCC, 1600, 4), "the stage-A gate stays without hv-caps");
}

static void hvParity()
{   // a PD source with a fixed 9 V PDO: the ask on the first qualifying pass with the parity switch, not before the 15 s
    // wait otherwise; never mid-authentication in both
    const uint32_t pdos[2][3] = {{5000, 5000, 3000}, {9000, 9000, 3000}};
    auto pd = [&](Rig &r) {
        r.in.type = PIANO_CHG_T_PD;
        r.in.pdos = 2;
        memcpy(r.in.pdo, pdos, sizeof pdos);
        r.in.valid |= PIANO_CHG_IN_PDOS | PIANO_CHG_IN_VERIFY;
        r.in.verify = 0;
        r.cfg.hv = 1;
    };
    {   // default: no ask inside the 15 s attach wait
        Rig r;
        pd(r);
        r.settle(2);   // 10 s < 15 s
        CHECK(r.written_volt_prop != PIANO_CHG_PD_FIXED, "default: the ask waits 15 s after the attach");
        r.now += 10000;
        r.settle(2);
        CHECK(r.written_volt_prop == PIANO_CHG_PD_FIXED && r.written_volt_value == 9000, "then it asks");
    }
    {   // parity: the ask on the first qualifying pass
        Rig r;
        r.cfg.hv_parity = 1;
        pd(r);
        r.settle(2);
        CHECK(r.written_volt_prop == PIANO_CHG_PD_FIXED && r.written_volt_value == 9000,
              "parity: the ask on the first pass (prop %#x value %u)", r.written_volt_prop, r.written_volt_value);
    }
    {   // never mid-authentication (both)
        for (const unsigned parity : {0u, 1u}) {
            Rig r;
            r.cfg.hv_parity = parity;
            pd(r);
            r.in.verify = 1;
            r.settle(4);
            CHECK(r.written_volt_prop != PIANO_CHG_PD_FIXED, "verify busy: no ask (parity %u)", parity);
        }
    }
}

static void pauseResume()
{   // the charge pause: charging off, the contract and the limits in force stay, it survives replug, release resumes
    {   // a DCP at its rows, then pause
        Rig r;
        r.settle(4);
        CHECK(r.written_enable == -1 && r.written_icl == 1500, "charging normally first");
        const uint32_t icl = r.written_icl, fcc = r.written_fcc;
        r.cfg.pause = 1;
        r.settle(2);
        CHECK(r.written_enable == 0, "pause writes enable 0");
        CHECK(r.p.icl_ma == icl && r.p.fcc_ma == fcc, "the limits stay (%u/%u vs %u/%u)", r.p.icl_ma, icl, r.p.fcc_ma, fcc);
        CHECK(r.p.bus_mv == 5000, "the contract stays at 5 V");
        CHECK(!r.p.charge, "plan.charge 0");
        r.settle(4);
        CHECK(r.written_enable == 0 && r.written_icl == icl, "no further writes while paused");
        // release: the normal policy re-enables and re-applies the rows
        r.cfg.pause = 0;
        r.settle(6);
        CHECK(r.written_enable == 1, "release re-enables, got %d", r.written_enable);
        CHECK(r.written_icl == icl && r.written_fcc == fcc, "the rows are back");
    }
    {   // pause at 9 V: the contract stays at 9 V (the charger powering the system at it)
        const uint32_t pdos[2][3] = {{5000, 5000, 3000}, {9000, 9000, 3000}};
        Rig r;
        r.in.type = PIANO_CHG_T_PD;
        r.in.pdos = 2;
        memcpy(r.in.pdo, pdos, sizeof pdos);
        r.in.valid |= PIANO_CHG_IN_PDOS | PIANO_CHG_IN_VERIFY;
        r.cfg.hv = 1;
        r.now += 20000;
        r.settle(10);
        CHECK(r.st.hv == PIANO_CHG_HV_ON, "at 9 V first (hv %d)", r.st.hv);
        CHECK(r.in.bus_mv == 9000, "the model took the 9 V contract");
        r.cfg.pause = 1;
        r.settle(2);
        CHECK(r.written_enable == 0, "paused");
        CHECK(r.p.bus_mv == 5000 || r.p.bus_mv == 9000, "no 5 V force in the plan (bus %d)", r.p.bus_mv);
        CHECK(!r.p.charge, "charge 0 while paused");
    }
}

static void awakeHold()
{   // the attach-based hold: any charger except an SDP/CDP computer port, charge or pause irrelevant; default off
    for (const auto t : {PIANO_CHG_T_DCP, PIANO_CHG_T_PD, PIANO_CHG_T_FLOAT}) {
        Rig r;
        r.cfg.awake = 1;
        r.in.type = t;
        r.settle(2);
        CHECK(r.p.hold_awake == 1, "awake=1 holds on type %d", int(t));
    }
    for (const auto t : {PIANO_CHG_T_SDP, PIANO_CHG_T_CDP}) {
        Rig r;
        r.cfg.awake = 1;
        r.in.type = t;
        r.settle(2);
        CHECK(r.p.hold_awake == 0, "awake=1 never holds a computer port (type %d)", int(t));
    }
    {   // default off: no hold without the health mode
        Rig r;
        r.in.type = PIANO_CHG_T_DCP;
        r.settle(2);
        CHECK(r.p.hold_awake == 0, "default: no hold");
    }
    {   // the pause keeps the hold (v1.6.5: the wake source follows the attachment)
        Rig r;
        r.cfg.awake = 1;
        r.in.type = PIANO_CHG_T_DCP;
        r.settle(2);
        r.cfg.pause = 1;
        r.settle(2);
        CHECK(r.p.hold_awake == 1, "paused: the hold stays");
    }
}

static void pumpParity()
{   // the session gates: entry TBAT 8..55, start vbat 4550, the APDO floor 1500, the taper end 3000 mA x 3 polls
    {   // a cool cell at 9 degC enters with the parity, not without
        PianoCpConfig c{};
        c.qc3 = 0; c.mipps = 1;
        for (const unsigned parity : {0u, 1u}) {
            c.parity = (uint8_t)parity;
            PianoCpState s{};
            piano_cp_init(&s);
            PianoCpSys y = cpSys();
            piano_cp_in d = cpDrv();
            y.t_cool_dc = 95;   // 9.5 degC
            CHECK(piano_cp_may_start(&c, &y, &d, &s) == (int)parity, "tbat 9.5 degC entry (parity %u)", parity);
        }
    }
    {   // a warm cell at 50 degC: refused without the parity, the stock exit bound applies with it
        PianoCpConfig c{};
        c.mipps = 1; c.parity = 1;
        PianoCpState s{};
        piano_cp_init(&s);
        PianoCpSys y = cpSys();
        piano_cp_in d = cpDrv();
        y.t_warm_dc = 500;   // 50 degC: under the stock 55, over the conservative 37/45
        CHECK(!piano_cp_may_start(&c, &y, &d, &s), "50 degC with a cell above 4060 mV");
        y.vbat_max_mv = 4060;
        CHECK(piano_cp_may_start(&c, &y, &d, &s) == 1, "50 degC enters with the parity");
        y.t_warm_dc = 550;
        CHECK(piano_cp_may_start(&c, &y, &d, &s) == 0, "the stock entry still ends at 55 degC");
        c.parity = 0;
        y.t_warm_dc = 400;   // 40 degC: over the conservative 37
        CHECK(piano_cp_may_start(&c, &y, &d, &s) == 0, "40 degC never enters without it");
    }
    {   // the APDO floor: a 1600 mA APDO is enough with the parity in the standard mode, not without
        PianoCpConfig c{};
        c.mipps = 1;
        for (const unsigned parity : {0u, 1u}) {
            c.parity = (uint8_t)parity;
            PianoCpState s{};
            piano_cp_init(&s);
            PianoCpSys y = cpSys(1600);
            piano_cp_in d = cpDrv();
            CHECK(piano_cp_may_start(&c, &y, &d, &s) == (int)parity, "APDO 1600 mA entry (parity %u)", parity);
        }
    }
    {   // the taper end: at the CV limit with 2900 mA measured, three polls end the session with the parity;
        // without it the target rule (2500) keeps it running
        for (const unsigned parity : {0u, 1u}) {
            PianoCpConfig c{};
            c.mipps = 1; c.mca = 1; c.fast = 1; c.full_charge = 1; c.parity = (uint8_t)parity;
            PianoCpState s{};
            piano_cp_init(&s);
            s.state = PIANO_CPS_CC;
            s.active_src = PIANO_CPS_SRC_PPS;
            s.active_attach = 1;   // the session runs on this attach
            s.mca_authority = 1;
            s.req_mv = 9000; s.req_ma = 3000; s.req_word = piano_charge_pps_word(9000, 3000);
            s.pps_confirmed_ms = 0;
            s.ibat_target_ma = 4000; s.ibus_target_ma = 2000;
            PianoCpSys y = cpSys();
            y.mca_ready = y.mca_entry = 1;
            y.buck_readback = 1; y.buck_icl_set_ma = 0; y.buck_fcc_set_ma = 500;   // the CV preconditions
            y.vbat_max_mv = 4470;   // at the 4473 - 10 mV CV hold
            if (parity) y.vbat_max_mv = 4540;  // the selected FFC profile ends at 4540
            PianoCpPlan plan{};
            int exit_poll = -1;
            for (unsigned i = 0; i < 16; ++i) {
                piano_cp_in d = cpDrv();
                d.now_ms = i * 500;
                d.switching = 1;
                d.stat_valid = 1;
                d.adc.valid = ~0u;
                d.adc.ibus_ma = 2900; d.adc.vbus_mv = 9000; d.adc.vbat_mv = 8800; d.adc.ibat_ma = 2900;
                d.adc.tdie_dc = 400;
                y.now_ms = d.now_ms;
                piano_cp_decide(&c, &y, &d, &s, &plan);
                if (s.exit_reason == PIANO_CPS_EXIT_TAPER) {exit_poll = int(i); break;}
                if (s.exit_reason) break;
            }
            // the stock end fires on the third 2900 mA poll (i=2); the conservative target rule only after the CV trim has
            // walked 4000 mA down to 2500 mA (i >= 7)
            if (parity) CHECK(exit_poll >= 0 && exit_poll <= 4, "the stock taper end at the third poll (exit %d)", exit_poll);
            else CHECK(exit_poll < 0 || exit_poll >= 7, "the target rule ends later (exit %d)", exit_poll);
        }
    }
}

// Private reference logs are read by replay-android-charge.py. The capture has both
// gauges, but lacks APDO descriptors, command ACKs and SC8541 die/ADC telemetry.
struct GaugePair {
    int ms, line, ui, mv, dc;
    struct Cell {int ua, soc, mv, dc;} a, b;
    void apply(PianoCpSys &y) const {
        y.soc_pct = std::max(a.soc, b.soc);
        y.vbat_max_mv = std::max(a.mv, b.mv);
        y.vbat_min_mv = std::min(a.mv, b.mv);
        y.ibat_a_ma = -a.ua / 1000;
        y.ibat_b_ma = -b.ua / 1000;
        y.t_warm_dc = std::max(a.dc, b.dc);
        y.t_cool_dc = std::min(a.dc, b.dc);
    }
};
struct AndroidTrace {
    int verified = 0, type = 0, enableMs = 0;
    unsigned jeitaRows = 0, preauth = 0;
    GaugePair entry{};
    std::vector<GaugePair> samples;
    std::vector<std::pair<unsigned, unsigned>> votes;
    bool read() {
        std::string tag;
        unsigned enables = 0, thermal = 0, perf = 0, counters = 0;
        int perfPeak = 0;
        while (std::cin >> tag) {
            if (tag == "preauth") {
                int pd = 0, uv = 0, ua = 0;
                std::cin >> pd >> uv >> ua;
                CHECK(!verified && pd == PIANO_CHG_T_PD && ua / 1000 == 397 && uv / 1000 == 8969);
                Rig buck;
                buck.cfg.hv = 2;
                buck.cfg.strict_contract = buck.cfg.stock_table = buck.cfg.hv_caps = 1;
                buck.cfg.cp_mca = buck.cfg.mipps_required = 1;
                buck.in.type = pd;
                buck.in.bus_mv = uv / 1000;
                buck.in.ibus_ma = ua / 1000;
                buck.in.valid |= PIANO_CHG_IN_VERIFY;
                for (int i = 0; i < 3; ++i) {
                    buck.step();
                    CHECK(!buck.written_volt_prop ||
                          (buck.written_volt_prop == PIANO_CHG_PD_FIXED && buck.written_volt_value == 5000));
                }
                CHECK(buck.st.volt_want_prop == PIANO_CHG_PD_FIXED && buck.st.volt_want_value == 5000);
                ++preauth;
            } else if (tag == "jeita") {
                int lo = 0, hi = 0, cap = 0;
                std::cin >> lo >> hi >> cap;
                const int temp = std::clamp(lo, -1, 55);
                PianoChargeCpInput in{};
                in.parity = in.full_charge = in.soc_valid = in.verified = in.t_valid = in.running = 1;
                in.soc_max_pct = 22;
                in.vbat_min_mv = in.vbat_max_mv = 4100;
                in.vbus_mv = 9000; in.apdo_ma = 6000;
                in.t_warm_c = in.t_cool_c = temp;
                PianoChargeCpState st{};
                CHECK(temp < hi && int(piano_charge_cp_ibat_ma(&in, &st)) == std::min(cap, 12000),
                      "Android JEITA [%d, %d) cap %d", lo, hi, cap);
                ++jeitaRows;
            } else if (tag == "verified") {CHECK(!type && !enables); std::cin >> verified;}
            else if (tag == "type") {CHECK(verified == 1 && !enables); std::cin >> type;}
            else if (tag == "enable") {std::cin >> enableMs; CHECK(type == 12 && enableMs > entry.ms && !enables); ++enables;}
            else if (tag == "entry" || tag == "fg") {
                GaugePair g{};
                std::cin >> g.ms >> g.line >> g.ui >> g.mv >> g.dc
                         >> g.a.ua >> g.a.soc >> g.a.mv >> g.a.dc >> g.b.ua >> g.b.soc >> g.b.mv >> g.b.dc;
                if (tag == "entry") {CHECK(!enables); entry = g;}
                else {CHECK(enables == 1); samples.push_back(g);}
            } else if (tag == "vote") {
                unsigned fcc = 0, icl = 0;
                std::cin >> fcc >> icl;
                CHECK(enables == 1);
                votes.emplace_back(fcc, icl);
            } else if (tag == "thermal") {
                int level = 0, dc = 0;
                std::cin >> level >> dc;
                const int sequence[] = {0, 1, 1, 2, 2, 5, 5, 5, 4};
                CHECK(thermal < 9 && sequence[thermal] == level);
                const unsigned wiredMa[] = {12400, 10500, 10500, 9000, 9000, 6200, 6200, 6200, 7000};
                CHECK(thermal < 9 && piano_cp_wired_limit(level) == wiredMa[thermal]);
                CHECK(piano_charge_fcc_jeita(8000, 1, dc / 10) == 8000);
                ++thermal;
            } else if (tag == "perf" || tag == "counter") {
                int ma = 0, soc = 35, dc = 340;
                if (tag == "perf") {
                    int ua = 0;
                    std::cin >> soc >> dc >> ua;
                    ma = -ua / 1000;
                    perfPeak = std::max(perfPeak, ma);
                    ++perf;
                } else {std::cin >> ma; ++counters; CHECK(ma == 6024);}
                PianoChargeCpInput in{};
                in.parity = in.full_charge = in.soc_valid = in.verified = in.t_valid = in.running = 1;
                in.soc_max_pct = soc;
                in.t_warm_c = in.t_cool_c = dc / 10;
                in.ibat_ma = ma;
                // These later perf windows supply current only. Isolate it on the
                // same plateau row using the most recent logcat voltage and APDO.
                if (samples.empty()) return false;
                in.vbat_max_mv = std::max(samples.back().a.mv, samples.back().b.mv);
                in.vbat_min_mv = std::min(samples.back().a.mv, samples.back().b.mv);
                in.vbus_mv = 9000; in.apdo_ma = 6000;
                PianoChargeCpState st{};
                CHECK(ma > 0 && int(piano_charge_cp_ibat_ma(&in, &st)) >= ma);
            } else return false;
            if (!std::cin) return false;
        }
        return jeitaRows == 7 && preauth == 1 && verified == 1 && type == 12 && enables == 1 && votes.size() == 4 && samples.size() == 614 &&
               thermal == 9 && perf == 30 && counters == 1 && perfPeak == 11004;
    }
};

static void pumpCapture(const AndroidTrace *trace = nullptr)
{
    PianoCpConfig cfg{};
    cfg.mca = cfg.fast = cfg.full_charge = cfg.parity = cfg.mipps = cfg.require_auth = 1;
    PianoCpState st{};
    PianoCpSys y = cpSys(6000);
    piano_cp_in d = cpDrv();
    y.vbat_min_mv = 3450;
    y.vbat_max_mv = 3728;
    y.contract_mv = y.vbus_mv = 5000;
    y.contract_pps = 0;
    y.mca_ready = y.mca_entry = y.verify_idle = y.pd_authenticated = 1;
    y.buck_icl_set_ma = 3000;
    y.buck_fcc_set_ma = 3000;
    y.buck_readback = 1;
    const auto start = [&] {return piano_cp_may_start(&cfg, &y, &d, &st) != 0;};
    CHECK(start(), "authenticated 5 V with an APDO");
    d.armed = 0;
    CHECK(!start(), "an unarmed pump cannot start");
    d.armed = 1;
    y.verify_idle = 0;
    CHECK(!start(), "VERIFY_PROCESS holds CP");
    y.verify_idle = 1;
    y.pd_authenticated = 0;
    CHECK(!start(), "type and firmware verification must agree");
    y.pd_authenticated = 1;
    y.soc_pct = 91;
    CHECK(!start(), "SOC 91 is the first refused value");
    y.soc_pct = 90;
    y.vbat_min_mv = 3449;
    CHECK(!start(), "cell under 3450 mV");
    y.vbat_min_mv = 3450;
    y.vbat_max_mv = 4550;
    CHECK(start(), "4550 mV is the inclusive entry limit");
    y.vbat_max_mv++;
    CHECK(!start(), "cell over 4550 mV");
    y.vbat_max_mv = 3728;
    y.ibat_b_ma = -7000;
    CHECK(!start(), "absolute OCP boundary");
    y.ibat_b_ma = 500;
    y.t_cool_dc = 79;
    CHECK(!start(), "below cell zone 8");
    y.t_cool_dc = 80;
    y.t_warm_dc = 549;
    CHECK(start(), "8.0 and 54.9 C are within the entry window");
    y.t_warm_dc = 550;
    CHECK(!start(), "cell at 55.0 C");
    y.t_cool_dc = 285;
    y.t_warm_dc = 297;
    y.soc_pct = 1;
    y.apdo_ma = 1499;
    CHECK(!start(), "APDO below 1500 mA");
    y.apdo_ma = 1500;
    CHECK(start(), "APDO at the reference floor");
    y.apdo_ma = 6000;

    y.ibat_a_ma = 6400; y.ibat_b_ma = 6001;
    CHECK(!start(), "combined overcurrent at entry");
    y.ibat_a_ma = y.ibat_b_ma = 500;
    y.src_kind = PIANO_CPS_SRC_QC35;
    CHECK(!start(), "authenticated profile admits only PPS");
    y.src_kind = PIANO_CPS_SRC_PPS;
    PianoMca m{};
    pianopower::CpMcaObservation observation;
    pianopower::CpMcaPpsAck response;
    if (trace) {
        trace->entry.apply(y);
        m.valid = 1u << McaPdVerified | 1u << McaType | 1u << McaVerify;
        m.value[McaType] = PIANO_CHG_T_PD;
        m.value[McaPdVerified] = trace->verified;
        const auto refreshProof = [&](bool exchanged) {
            y.pd_authenticated = pianopower::ChargeLink::pdAuthenticated(m, exchanged);
            PianoCpState trial = st;
            PianoCpPlan proposed{};
            piano_cp_decide(&cfg, &y, &d, &trial, &proposed);
            if (!y.pd_authenticated) CHECK(!proposed.pps_word && proposed.out.action != PIANO_CP_ACT_START && !start());
        };
        refreshProof(true); // firmware verified; attached source still type 10
        m.value[McaType] = trace->type;
        refreshProof(false); // stale proof from a previous attachment
        refreshProof(true);
        // The Android logs omit the source table. Pair the Nov 24 vendor-object
        // RDO with an explicit 6 A APDO fixture, as the production MCA adapter does.
        m.links = y.service_generation = 1;
        m.cycles = 1;
        m.valid |= 1u << McaPdState | 1u << McaBusVoltage | 1u << McaPdos;
        m.value[McaPdState] = 2;
        m.value[McaBusVoltage] = 5000000;
        const uint32_t offers[][3] = {{5000,5000,3000}, {9000,9000,3000}, {3300,11000,6000}};
        m.pdos = 3;
        std::memcpy(m.pdo, offers, sizeof offers);
        PianoChargeContract contract{};
        piano_contract_init(&contract);
        piano_contract_link(&contract, 1);
        piano_contract_allow_firmware_pdos(&contract, 1);
        piano_contract_offer_pdos(&contract, offers, 3, true);
        contract.stage_connected = contract.stage_sink = contract.stage_pd = 1;
        contract.stage_rdo = 0x7301f441u;
        piano_contract_publish(&contract, y.now_ms);
        CHECK(!contract.valid && piano_contract_unmapped_object(&contract) == 7);
        observation.capture(m, y.now_ms, 1, y.now_ms);
        y.mca_entry = y.mca_ready = y.contract_valid = 0;
        y.apdo_ma = 0;
        y.src_kind = PIANO_CPS_SRC_NONE;
        const bool fresh = observation.current(y, m.links, 1);
        observation.fill(y, contract, st, y.pd_authenticated, fresh, true);
        CHECK(fresh && y.mca_entry && y.mca_ready && y.apdo_ma == 6000);
        CHECK(start() && y.vbus_mv == 5000);
    }
    const unsigned startMv = trace ? 7240 : 7760;
    PianoCpPlan plan{};
    st.was_awake = 1;
    const auto poll = [&](unsigned delay = 100) {
        y.now_ms += delay;
        d.now_ms = y.now_ms;
        piano_cp_decide(&cfg, &y, &d, &st, &plan);
    };
    const auto acknowledgePps = [&] {
        y.vbus_mv = d.adc.vbus_mv = int32_t(st.req_mv);
        y.pps_bus_ms = y.now_ms;
        if (trace) {
            CHECK(observation.covers(st.req_mv, st.req_ma));
            response.queued(m.links, y.attach_seq, st.req_word);
            response.sequence = ++m.seq;
            m.last_property = PIANO_MCA_PPS;
            m.last_value = st.req_word;
            response.acknowledge(m, y.now_ms);
            m.value[McaBusVoltage] = y.vbus_mv * 1000;
            ++m.cycles;
            observation.capture(m, y.now_ms, 1, y.pps_bus_ms);
            response.fill(y, observation, y.attach_seq);
            CHECK(y.pps_taken_word == st.req_word && y.pps_ack_ms == y.now_ms);
        } else {
            y.pps_taken_word = st.req_word;
            y.pps_ack_ms = y.now_ms;
        }
    };
    poll();
    CHECK(st.state == PIANO_CPS_BUCK_HOLD && plan.out.action == PIANO_CP_ACT_SET_BUSOCP &&
          plan.out.buck_icl_ma == 0 && !plan.pps_word, "BUSOCP and buck pause precede PPS");
    poll();
    CHECK(st.state == PIANO_CPS_BUCK_HOLD && !plan.pps_word, "wait for buck readback");
    y.buck_icl_set_ma = 0;
    y.buck_fcc_set_ma = 500;
    poll();
    poll();
    CHECK(st.state == PIANO_CPS_SET_START && plan.out.pps_mv == startMv && plan.out.buck_icl_ma == 0,
          "PPS/APDO starts at the rounded 2 * VBAT + 300 mV with zero buck input");
    poll();
    CHECK(plan.out.action != PIANO_CP_ACT_START, "PPS ACK and bus read precede CHG_EN");
    acknowledgePps();
    poll();
    poll();
    CHECK(plan.out.action == PIANO_CP_ACT_START && plan.out.busocp_ma == st.busocp_ma, "enable after confirmed PPS");
    d.switching = 1;
    d.adc.valid = ~0u;
    d.adc.tdie_dc = 400;
    d.adc.ibus_ma = 500;
    poll();
    poll(300);
    CHECK(plan.out.pps_mv == startMv + 40, "opening adds 40 mV while IBUS is below 600 mA");
    acknowledgePps();
    d.adc.ibus_ma = 601;
    poll(200);
    CHECK(st.state == PIANO_CPS_CC, "opening ends above 600 mA");

    d.post_start_verified = 1;
    if (!trace) {
        const unsigned fcc[] = {1000, 2000, 3000, 4000};
        const unsigned icl[] = {500, 1500, 2000, 2500};
        for (unsigned i = 0; i < 4; ++i) {
            poll(500);
            CHECK(plan.out.buck_icl_ma == icl[i] && plan.out.buck_fcc_ma == fcc[i],
                  "parallel votes %u/%u, expected %u/%u", plan.out.buck_fcc_ma, plan.out.buck_icl_ma, fcc[i], icl[i]);
            y.buck_icl_set_ma = plan.out.buck_icl_ma;
            y.buck_fcc_set_ma = plan.out.buck_fcc_ma;
            if (plan.pps_word) acknowledgePps();
        }
        CHECK(plan.ibat_target_ma >= 11800 && plan.ibat_target_ma <= 12400);
    } else {
        int last = trace->enableMs, plateau = 0, peak = 0;
        std::vector<std::pair<unsigned, unsigned>> decisions;
        const auto advance = [&](unsigned elapsed) {
            poll(elapsed);
            if (plan.pps_word) acknowledgePps();
            if (plan.out.buck_icl_ma && (decisions.empty() || decisions.back().second != plan.out.buck_icl_ma)) {
                decisions.emplace_back(plan.out.buck_fcc_ma, plan.out.buck_icl_ma);
            }
            y.buck_icl_set_ma = plan.out.buck_icl_ma;
            y.buck_fcc_set_ma = plan.out.buck_fcc_ma;
        };
        for (const auto &g : trace->samples) {
            // Advance through the recorded intervals, including PPS keepalives
            // between gauge samples. Model adapter responses and pump ADC.
            int elapsed = g.ms - last;
            CHECK(elapsed >= 0 && elapsed < 10000);
            while (elapsed > 500) {
                advance(500);
                elapsed -= 500;
            }
            g.apply(y);
            d.adc.ibus_ma = int(st.ibus_target_ma);
            advance(unsigned(std::max(elapsed, 1)));
            CHECK(st.state == PIANO_CPS_CC && !plan.exit_reason, "logcat-all:%d, exit %s", g.line, piano_cp_exit_name(plan.exit_reason));
            const int mw = (g.a.mv * y.ibat_a_ma + g.b.mv * y.ibat_b_ma) / 1000;
            if (g.line == 30840 || g.line == 30862 || g.line == 102072) {
                CHECK(decisions == trace->votes);
                CHECK(mw >= 44000 && mw <= 50000 && plan.ibat_target_ma >= 11800 && plan.ibat_target_ma <= 12400);
                ++plateau;
                std::printf("logcat-all:%d battery %d mW, %d mA, target %u mA\n", g.line, mw,
                            y.ibat_a_ma + y.ibat_b_ma, plan.ibat_target_ma);
            }
            peak = std::max(peak, mw);
            last = g.ms;
        }
        CHECK(decisions == trace->votes);
        CHECK(peak >= 49900 && peak < 50000 && plateau == 3);
        std::printf("Android replay: 5 V auth, APDO %u mV, switching, 4 votes, %zu gauge pairs, peak %d mW\n",
                    startMv, trace->samples.size(), peak);
    }
    // Inject each running fault into a fresh copy of the same verified CC
    // session. The driver is still switching, so the first action must stop it.
    const auto stop = [&](int reason, const auto &alter) {
        auto input = y;
        auto driver = d;
        auto state = st;
        PianoCpPlan stopped{};
        alter(input, driver, state);
        piano_cp_decide(&cfg, &input, &driver, &state, &stopped);
        CHECK(stopped.exit_reason == reason && stopped.out.action == PIANO_CP_ACT_STOP && !stopped.pps_word,
              "expected %s, got %s", piano_cp_exit_name(reason), piano_cp_exit_name(stopped.exit_reason));
    };
    stop(PIANO_CPS_EXIT_DETACH, [](auto &x, auto &, auto &) {x.attached = 0;});
    stop(PIANO_CPS_EXIT_SLEEP, [](auto &x, auto &, auto &) {x.sleep_pending = 1;});
    stop(PIANO_CPS_EXIT_DISARM, [](auto &, auto &d, auto &) {d.armed = 0;});
    stop(PIANO_CPS_EXIT_HEALTH, [](auto &x, auto &, auto &) {x.health_hold = 1;});
    stop(PIANO_CPS_EXIT_GAUGE, [](auto &x, auto &, auto &) {x.cells_valid = 0;});
    stop(PIANO_CPS_EXIT_GAUGE, [](auto &, auto &d, auto &) {d.adc.valid = 0;});
    stop(PIANO_CPS_EXIT_TAPER, [](auto &x, auto &, auto &) {x.vbat_max_mv = 4551;});
    stop(PIANO_CPS_EXIT_TAPER, [](auto &x, auto &, auto &) {x.t_warm_dc = 480; x.vbat_max_mv = 4100;});
    stop(PIANO_CPS_EXIT_TAPER, [](auto &x, auto &, auto &) {x.vbat_min_mv = 3449;});
    stop(PIANO_CPS_EXIT_TAPER, [](auto &x, auto &, auto &) {x.soc_pct = 95; x.vbat_max_mv = 4481;});
    stop(PIANO_CPS_EXIT_TAPER, [](auto &x, auto &, auto &) {
        x.t_cool_dc = 120; x.t_warm_dc = 180; x.vbat_max_mv = 4481;
    });
    stop(PIANO_CPS_EXIT_TAPER, [](auto &x, auto &, auto &) {
        x.t_cool_dc = 120; x.t_warm_dc = 160; x.vbat_max_mv = 4501;
    });
    stop(PIANO_CPS_EXIT_TBAT, [](auto &x, auto &, auto &) {x.t_warm_dc = 550;});
    stop(PIANO_CPS_EXIT_TBAT, [](auto &x, auto &, auto &) {x.t_cool_dc = 79;});
    stop(PIANO_CPS_EXIT_CONN, [](auto &x, auto &, auto &) {x.t_conn_dc = 500;});
    stop(PIANO_CPS_EXIT_CONN, [](auto &x, auto &, auto &) {x.conn_valid = 0;});
    stop(PIANO_CPS_EXIT_CONTRACT, [](auto &x, auto &, auto &) {x.mca_ready = 0;});
    stop(PIANO_CPS_EXIT_LOAN, [](auto &x, auto &, auto &) {x.source_loan = 1;});
    stop(PIANO_CPS_EXIT_PUMP_FAULT, [](auto &, auto &d, auto &) {d.faults = PIANO_CP_FAULT_HW;});
    stop(PIANO_CPS_EXIT_TDIE, [](auto &, auto &d, auto &) {d.adc.tdie_dc = 1250;});
    stop(PIANO_CPS_EXIT_CELL_OCP, [](auto &x, auto &, auto &) {x.ibat_b_ma = 7000;});
    stop(PIANO_CPS_EXIT_BUS_HIGH, [](auto &, auto &d, auto &) {d.adc.vbus_mv = PIANO_CPS_REQ_MAX_MV;});
    stop(PIANO_CPS_EXIT_WATCHDOG, [](auto &, auto &d, auto &) {d.faults = PIANO_CP_FAULT_KICK_LATE;});
    stop(PIANO_CPS_EXIT_ERRORS, [](auto &, auto &, auto &s) {s.errors = PIANO_CPS_ERRORS_MAX;});
    stop(PIANO_CPS_EXIT_LOST, [](auto &, auto &d, auto &) {d.lost = 1;});
    stop(PIANO_CPS_EXIT_SAFETY, [](auto &x, auto &, auto &) {x.safety_stop = 1;});
    stop(PIANO_CPS_EXIT_I2C, [](auto &, auto &d, auto &) {d.faults = PIANO_CP_FAULT_BUS;});
    stop(PIANO_CPS_EXIT_AUTH_LOST, [](auto &x, auto &, auto &) {x.verify_idle = 0;});
    stop(PIANO_CPS_EXIT_AUTH_LOST, [](auto &x, auto &, auto &) {x.pd_authenticated = 0;});
    stop(PIANO_CPS_EXIT_AUTH_LOST, [](auto &, auto &d, auto &) {d.mipps_verified = 0;});
    stop(PIANO_CPS_EXIT_IBAT_HIGH, [](auto &x, auto &, auto &) {x.ibat_a_ma = 6200; x.ibat_b_ma = 6201;});
    if (!trace) {
        auto input = y;
        auto driver = d;
        auto state = st;
        PianoCpPlan vote{};
        input.ibat_a_ma = input.ibat_b_ma = 500;
        input.skin_valid = 1;
        const auto thermal = [&](int skin, int conn, unsigned expected) {
            input.t_skin_dc = skin;
            input.t_conn_dc = conn;
            state.next_ms = input.now_ms;
            piano_cp_decide(&cfg, &input, &driver, &state, &vote);
            CHECK(vote.ibat_target_ma == expected && vote.state == PIANO_CPS_CC,
                  "skin %d, connector %d: target %u vs %u", skin, conn, vote.ibat_target_ma, expected);
        };
        thermal(350, 300, 10500);
        thermal(370, 300, 9000);
        thermal(390, 300, 4400);
        thermal(380, 300, 4400);
        thermal(370, 300, 9000);
        thermal(400, 300, 3600);
        thermal(440, 300, 2000);
        thermal(310, 450, 10500);
        thermal(310, 480, 6200);
        input.t_skin_dc = 450;
        piano_cp_decide(&cfg, &input, &driver, &state, &vote);
        CHECK(vote.out.action == PIANO_CP_ACT_STOP && vote.exit_reason == PIANO_CPS_EXIT_SAFETY);

        // Each episode goes through admission, a guard stop, the 5 s retry and
        // recovery. A fresh attach releases the three-strike guard lockout.
        for (int reason : {PIANO_CPS_EXIT_TBAT, PIANO_CPS_EXIT_CONN, PIANO_CPS_EXIT_IBAT_HIGH, PIANO_CPS_EXIT_SAFETY}) {
            input = cpSys(6000);
            input.mca_entry = input.mca_ready = input.verify_idle = input.pd_authenticated = 1;
            input.contract_mv = input.vbus_mv = 5000;
            input.vbat_max_mv = 3900; input.vbat_min_mv = 3850;
            input.contract_pps = 0;
            driver = cpDrv();
            piano_cp_init(&state);
            const auto guardPoll = [&] {
                input.now_ms += 6000;
                piano_cp_decide(&cfg, &input, &driver, &state, &vote);
            };
            guardPoll();
            for (int strike = 1; strike <= 3; ++strike) {
                guardPoll();
                CHECK(vote.state == PIANO_CPS_BUCK_HOLD);
                input.t_warm_dc = reason == PIANO_CPS_EXIT_TBAT ? 550 : 300;
                input.t_conn_dc = reason == PIANO_CPS_EXIT_CONN ? 500 : 300;
                input.ibat_a_ma = input.ibat_b_ma = reason == PIANO_CPS_EXIT_IBAT_HIGH ? 6201 : 500;
                input.safety_stop = reason == PIANO_CPS_EXIT_SAFETY;
                guardPoll();
                CHECK(vote.exit_reason == reason);
                input.safety_stop = 0;
                input.t_warm_dc = reason == PIANO_CPS_EXIT_TBAT ? 540 : 300;
                input.t_conn_dc = reason == PIANO_CPS_EXIT_CONN || reason == PIANO_CPS_EXIT_SAFETY ? 490 : 300;
                input.ibat_a_ma = input.ibat_b_ma = reason == PIANO_CPS_EXIT_IBAT_HIGH ? 6100 : 500;
                guardPoll();
                CHECK(vote.state == (strike < 3 ? PIANO_CPS_IDLE : PIANO_CPS_LATCHED),
                      "%s near-limit restart after stop %d", piano_cp_exit_name(reason), strike);
                input.t_conn_dc = input.t_warm_dc = 300;
                input.ibat_a_ma = input.ibat_b_ma = 500;
            }
            guardPoll();
            CHECK(vote.state == PIANO_CPS_LATCHED);
            ++input.attach_seq;
            guardPoll();
            CHECK(vote.state == PIANO_CPS_BUCK_HOLD);
        }
    }
    // Low IBUS alone asks for a rise. Probe the gauge trim around the 12 A FFC target.
    for (const int delta : {-400, -399, 0, 1}) {
        auto input = y;
        auto driver = d;
        auto state = st;
        PianoCpPlan vote{};
        state.next_ms = input.now_ms;
        input.ibat_a_ma = 6000;
        input.ibat_b_ma = 6000 + delta;
        driver.adc.ibus_ma = 700;
        piano_cp_decide(&cfg, &input, &driver, &state, &vote);
        CHECK(vote.ibat_target_ma == 12000 && !vote.exit_reason);
        const int direction = (state.req_mv > st.req_mv) - (state.req_mv < st.req_mv);
        CHECK(direction == (delta <= -400 ? 1 : delta > 0 ? -1 : 0),
              "IBAT offset %d mA: PPS direction %d", delta, direction);
    }
    // Measured per-pack sums, all:30840,30862,102072. The APDO budget still limits the target to 2 * 6000.
    for (const int total : {11817, 11894, 12125, 12400}) {
        y.ibat_a_ma = total / 2;
        y.ibat_b_ma = total - y.ibat_a_ma;
        poll(500);
        CHECK(st.state == PIANO_CPS_CC, "no battery-current stop at %d mA", total);
        if (plan.pps_word) acknowledgePps();
    }
    y.ibat_b_ma++;
    const PianoCpState running = st;
    poll(500);
    CHECK(plan.exit_reason == PIANO_CPS_EXIT_IBAT_HIGH, "combined 12401 mA stops the session");
    st = running;
    y.ibat_a_ma = y.ibat_b_ma = 500;
    d.adc.tdie_dc = 1200;
    const auto prev_bus = st.ibus_target_ma;
    poll(500);
    CHECK(plan.ibus_target_ma == prev_bus - 200, "120 C reduces the bus limit by 200 mA");
    st.derate_ma = 1050;
    poll(500);
    CHECK(plan.ibus_target_ma == 1000, "die derate floors at 1000 mA");
    d.adc.tdie_dc = 1249;
    poll(500);
    CHECK(st.state == PIANO_CPS_CC, "124.9 C stays in the derated range");
    d.adc.tdie_dc = 1250;
    poll(500);
    CHECK(plan.exit_reason == PIANO_CPS_EXIT_TDIE, "125 C stage stop");
}

static void pumpThermalReplay()
{
    PianoChargeCpInput in{};
    in.parity = in.full_charge = in.soc_valid = in.verified = in.t_valid = in.running = 1;
    in.soc_max_pct = 22;
    in.vbat_min_mv = 4117;
    in.vbat_max_mv = 4120;
    in.vbus_mv = 8842;
    in.apdo_ma = 6000;
    in.ibat_ma = 12125;
    in.cell_ma_max = 6208;
    in.t_cool_c = 30;
    // Each value is paired with the battery temperature read in the same Android HAL loop, all:102444–197890.
    static const struct {int level = 0, dc = 0;} samples[] = {
        {0, 327}, {1, 326}, {1, 329}, {2, 331}, {2, 336}, {5, 342}, {5, 356}, {5, 361}, {4, 346},
    };
    PianoChargeCpState st{};
    for (const auto &sample : samples) {
        in.t_warm_c = sample.dc / 10;
        CHECK(piano_charge_cp_ibat_ma(&in, &st) == 12000,
              "Android wired level %d at %d tenths: battery remains in FFC", sample.level, sample.dc);
    }
    in.t_warm_c = 47;
    CHECK(piano_charge_cp_ibat_ma(&in, &st) == 12000, "47 C remains in FFC");
    in.t_warm_c = 48;
    CHECK(piano_charge_cp_ibat_ma(&in, &st) == 4520, "48 C warm JEITA tier");
    in.t_warm_c = 46;
    CHECK(piano_charge_cp_ibat_ma(&in, &st) == 4520, "the warm tier holds through 46 C");
    in.t_warm_c = 55;
    CHECK(piano_charge_cp_ibat_ma(&in, &st) == 0, "55 C is a battery-temperature stop");
    in.t_warm_c = 30;
    in.t_cool_c = 8;
    CHECK(piano_charge_cp_ibat_ma(&in, &st) == 4520, "8 C cold JEITA tier");
    in.t_cool_c = 13;
    CHECK(piano_charge_cp_ibat_ma(&in, &st) == 7232, "13 C cool JEITA tier");
    in.t_cool_c = 18;
    in.vbat_max_mv = 4144;
    CHECK(piano_charge_cp_ibat_ma(&in, &st) == 10650, "FFC first stage skips directly at 4144 mV");
    in.vbat_max_mv = 4300;
    CHECK(piano_charge_cp_ibat_ma(&in, &st) == 10650, "second stage waits for current taper");
    in.ibat_ma = 9040;
    CHECK(piano_charge_cp_ibat_ma(&in, &st) == 9040, "second stage releases at 9040 mA");
    in.vbat_max_mv = 4475;
    in.ibat_ma = 7230;
    CHECK(piano_charge_cp_ibat_ma(&in, &st) == 7230, "last FFC stage");
}

int main(int argc, char **argv)
{
    if (argc > 1) {
        AndroidTrace trace;
        if (argc != 2 || std::strcmp(argv[1], "--capture") || !trace.read()) return 2;
        pumpCapture(&trace);
        std::printf("capture replay: %u checks, %u failures\n", gChecks, gFails);
        return gFails ? 1 : 0;
    }
    jeitaRows();
    stockTable();
    qcRows();
    hvParity();
    pauseResume();
    awakeHold();
    pumpParity();
    pumpCapture();
    pumpThermalReplay();
    std::printf("charge parity (20261130): %u checks, %u failures\n", gChecks, gFails);
    return gFails ? 1 : 0;
}
