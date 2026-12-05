// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "../include/PianoLogVerbose.h"
#include "BatteryMap.h"
#include "ChargeLink.h"
#include "GaugeAlerts.h"

namespace pianopower {
struct ChargeLog {
  pianolog::Changes<7> fast, safety, reobserve, ps;
  pianolog::Changes<8> link, health;
  pianolog::Changes<17> contract;
  pianolog::Changes<2> pdo[7];
  pianolog::Changes<3> current;
  pianolog::Changes<1> boardValid;
  pianolog::Changes<5> packState[2];

  template<class Line>
  void buck(const PianoChargeState &s, const PianoChargePlan &p, const PianoChargeInput &x, const PianoChargeContract &c,
            const PianoChargeConfig &cfg, const PianoMca &mca, const GaugeAlerts &alerts, const GaugeReading (&pack)[2],
            const piano_board_temps *board, uint64_t now, uint64_t packMs, unsigned seq, unsigned revision,
            unsigned safetyValid, unsigned cpCtrl, bool inhibit, int path, int inMw, int batMw, bool applied,
            unsigned fvMv, bool fvValid, bool verbose, Line line) {
    const int rawType = piano_mca_has(&mca, McaType) ? mca.value[McaType] : -1;
    const unsigned pdoCount = piano_mca_has(&mca, McaPdos) ? unsigned(mca.pdos) : 0xffu;
    const int lpd = piano_mca_has(&mca, McaLpd) ? mca.value[McaLpd] : -1;
    const bool fallbackFault = p.fallback == PIANO_CHG_FALLBACK_SAFETY || p.fallback == PIANO_CHG_FALLBACK_GAUGE ||
                               p.fallback == PIANO_CHG_FALLBACK_READBACK || p.fallback == PIANO_CHG_FALLBACK_TIMEOUT ||
                               p.fallback == PIANO_CHG_FALLBACK_AUTH;
    const bool fastChange = fast.changed(path, s.hv, s.hv_pps, s.hv_qc, s.term_hot, s.fv_hold, p.fallback);
    line(verbose || fastChange || fallbackFault, "buck-fast: seq=%u path=%s hv=%u pps=%u qc=%u budget=%u icl=%u fcc=%u in=%d mW battery=%d mW fv=%u hot=%u hold=%u fallback=%u "
         "[PianoFastChargeV1]", seq, piano_charge_path_name(path), s.hv, s.hv_pps, s.hv_qc, s.hv_ma, p.icl_ma, p.fcc_ma, inMw,
         batMw, p.fv_mv ? p.fv_mv : 4400u, s.term_hot, s.fv_hold, p.fallback);
    const bool linkChange = link.changed(c.generation, mca.links, rawType, x.type, c.valid, c.connector, c.sink, c.pd);
    line(verbose || linkChange, "buck: seq=%u gen=%u link=%u raw=%d effective=%d valid=%u connector=%u sink=%u pd=%u", seq, c.generation,
         mca.links, rawType, x.type, c.valid, c.connector, c.sink, c.pd);
    const bool contractChange = contract.changed(c.generation, c.rdo, c.protocol, c.mv, c.ma, c.last_error,
         piano_contract_fresh(&c, now), piano_contract_status_fresh(&c, now), c.connected, c.sink, c.pd,
         c.stage, c.in_flight, c.quarantined, x.valid & PIANO_CHG_IN_PD_UNMAPPED, pdoCount, c.pdos);
    line(verbose || contractChange || c.last_error || c.quarantined, "buck-contract: gen=%u seq=%u rdo=%#x protocol=%u mv=%u ma=%u error=%d %s stage=%u inflight=%u quarantine=%u cci=%#x cmd=%#llx control=%#llx obj=%u unmapped=%u mca_pdos=%u",
         c.generation, c.seq, c.rdo, c.protocol, c.mv, c.ma, c.last_error,
         piano_contract_fresh(&c, now) ? "validated" : !piano_contract_status_fresh(&c, now) ? "status unknown/stale" :
         !c.connected ? "fresh disconnected status" : !c.sink ? "fresh source status" : !c.pd ? "fresh non-PD status" :
         c.last_error == PIANO_CONTRACT_NO_PDOS ? "fresh PD status/no source PDOs" : "fresh PD status/invalid RDO",
         c.stage, c.in_flight, c.quarantined, c.cci, c.command, c.control_readback, (c.rdo >> 28) & 15u,
         (x.valid & PIANO_CHG_IN_PD_UNMAPPED) ? 1u : 0u, pdoCount);
    for (unsigned i = 0; i < 7; ++i) {
      if (i >= c.pdos) { pdo[i].seen = false; continue; }
      const bool changed = pdo[i].changed(c.generation, c.source_pdo[i]);
      line(verbose || changed, "buck-pdo: gen=%u index=%u raw=%#x", c.generation, i + 1, c.source_pdo[i]);
    }
    const bool currentChange = current.changed(path, fvValid, x.valid & (PIANO_CHG_IN_BUS | PIANO_CHG_IN_IBUS | PIANO_CHG_IN_ICL));
    line(verbose || currentChange, "buck-current: seq=%u icl=%u/%u rb=%d fcc=%u/%u fcc_rb=unknown bus=%d/%d fv=%u/%d valid=%u", seq, p.icl_ma, s.icl_set,
         x.icl_ma, p.fcc_ma, s.fcc_set, x.bus_mv, x.ibus_ma, fvMv, x.fv_raw, fvValid);
    const bool healthChange = health.changed(cfg.limit, cfg.stop_pct, cfg.resume_pct, s.hold, p.charge, applied, p.why_off, inhibit);
    line(verbose || healthChange || p.why_off == PIANO_CHG_OFF_FAULT, "buck-health: seq=%u rev=%u enabled=%u stop=%u resume=%u hold=%u desired=%u pending=%u applied=%u reason=%u inhibit=%u",
         seq, revision, cfg.limit, cfg.stop_pct, cfg.resume_pct, s.hold, p.charge, !applied,
         applied, p.why_off, inhibit ? 1u : 0u);
    const bool safetyChange = safety.changed(safetyValid, cpCtrl, lpd, alerts.active(), mca.last_result, mca.timeouts, p.fallback);
    line(verbose || safetyChange || fallbackFault || alerts.active() || lpd > 0 || mca.last_result != 0, "buck-safety: seq=%u valid=%#x cp=%#x lpd=%d dtpt=%u ack=%#x/%u/%d timeout=%u fallback=%u", seq, safetyValid,
         cpCtrl, lpd,
         alerts.active(), mca.last_property, mca.last_value, mca.last_result, mca.timeouts, p.fallback);
    const bool alertChange = reobserve.changed(alerts.retried, alerts.retryValid, alerts.alarms, alerts.isc[0], alerts.isc[1],
                                              alerts.soa[0], alerts.soa[1]);
    line(verbose || alertChange || alerts.retried || alerts.active(), "buck-reobserve: PianoBuckReobserveV6 seq=%u uptime=%llu tried=%#x ok=%#x total=%u first=%u/%u/%u/%u final=%u/%u/%u/%u", seq, now,
         alerts.retried, alerts.retryValid, alerts.rereads, alerts.firstIsc[0], alerts.firstSoa[0], alerts.firstIsc[1], alerts.firstSoa[1],
         alerts.isc[0], alerts.soa[0], alerts.isc[1], alerts.soa[1]);
    const bool boardChange = boardValid.changed(board ? board->valid : 0);
    line(verbose || boardChange, "buck-board: seq=%u valid=%#x age=%u/%u/%u/%u", seq, board ? board->valid : 0,
         board ? board->age_ms[0] : ~0u, board ? board->age_ms[1] : ~0u,
         board ? board->age_ms[2] : ~0u, board ? board->age_ms[3] : ~0u);
    for (unsigned i = 0; i < 2; ++i) {
      const bool changed = packState[i].changed(pack[i].ok, alerts.isc[i], alerts.soa[i], pack[i].error, pack[i].failedCommand);
      const bool fault = pack[i].error != I2cResult::ok || pack[i].failedCommand || alerts.isc[i] >= 3 || alerts.soa[i];
      line(verbose || changed || fault, "buck-pack: seq=%u pack=%u valid=%u soc=%d ma=%d temp=%d isc=%u soa=%u age=%llu mv=%d error=%u failed=%#x",
         seq, i, pack[i].ok, pack[i].socPct, pack[i].currentMa, pack[i].tempDeciC, alerts.isc[i], alerts.soa[i], now - packMs,
         pack[i].voltageMv, unsigned(pack[i].error), pack[i].failedCommand);
    }
  }

  template<class Line> void battery(const BatteryValues &v, uint64_t t, bool verbose, Line line) {
    const bool changed = ps.changed(v.percent, v.clamped, v.external, v.charging, v.full, v.adapter, v.adapterPd);
    line(verbose || changed, "[%llus] ps: %u %%%s, %s, %u mV, %d mA (instant %d), %u/%u mAh (design %u), %u cycles, time remaining %u min%s%s", t,
         v.percent, v.clamped ? " (floor)" : "",
         v.external ? (v.charging ? "on power, charging" : v.full ? "on power, full" : "on power, not charging") : "on battery",
         v.voltageMv, v.amperageMa, v.instantMa, v.rawMah, v.fullMah, v.designMah, v.cycles, v.timeRemaining,
         v.timeRemaining == kTimeUnknown ? " (unknown)" : "",
         v.adapter ? (v.adapterPd ? " | adapter PD contract" : " | adapter Rp") : "");
  }
};
}
