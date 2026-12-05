/* SPDX-License-Identifier: MIT */
#pragma once
#include "A830R3bThermal.h"
#include "../../include/PianoLogVerbose.h"

struct A830LogPermit {
    bool ready, high, latched;
    uint32_t reason, inhibit;
    uint64_t openedUs, failedUs;
};

// The qualification ring takes every record. Only the IOLog copy is conditional.
struct A830StatusLog {
    typedef void (*Note)(bool, const char *, ...) __attribute__((format(printf,2,3)));
    pianolog::Changes<17> temp;
    pianolog::Changes<9> therm;
    pianolog::Changes<4> level;
    const char *lastBind="", *lastWhy="";

    static unsigned dieBand(int deci, const A830R3bThermal &t) {
        return (deci>=t.coolDeci)+(deci>=t.softDeci)+(deci>=t.hardDeci)+(deci>=1050);
    }
    void temperature(Note out,bool verbose,uint64_t us,const Sm8750TsensSample &gpu,bool ok,const piano_gpu_temps &board,
                     const A830R3bThermal &t,const A830LogPermit &q) {
        const bool tempChange=temp.changed(gpu.valid,ok,board.state,board.valid,board.disabled,dieBand(gpu.max_deci,t),
            t.step,t.boardCap,t.skinCap,t.activeBand(),t.cause,q.ready,q.high,q.latched,q.reason,q.inhibit,q.failedUs);
        out(verbose || tempChange || q.latched,"R3a TEMP at-us=%llu gpu-valid=%02x gpu-max=%d gpu-raw=%x,%x,%x,%x,%x,%x,%x,%x board-ok=%u state=%u valid=%x disabled=%x rounds=%u period=%u msm=%d quiet=%d age-ms=%llu,%llu sample-us=%llu,%llu ready=%u high=%u sticky=%u reason=%u opened-us=%llu failed-us=%llu inhibit=%u",
            us,gpu.valid,gpu.max_deci,gpu.raw[0],gpu.raw[1],gpu.raw[2],gpu.raw[3],gpu.raw[4],gpu.raw[5],gpu.raw[6],gpu.raw[7],
            ok,board.state,board.valid,board.disabled,board.rounds,board.period_ms,board.milli_c[0],board.milli_c[1],uint64_t(board.age_ms[0]),uint64_t(board.age_ms[1]),
            board.sample_us[0],board.sample_us[1],q.ready,q.high,q.latched,
            q.reason,q.openedUs,q.failedUs,q.inhibit);
    }
    void thermal(Note out,bool verbose,uint64_t us,const A830R3bThermal &t,unsigned effective) {
        const bool thermChange=therm.changed(t.minValid,t.healthy,t.skinValid,t.step,t.boardCap,t.activeBand(),effective,
            dieBand(t.raw,t),dieBand(t.filter16/16,t));
        out(verbose || thermChange,"R3b THERM at-us=%llu seq=%llu reads=%u min-valid=%x gap-us=%llu peaks=%d,%d,%d,%d,%d,%d,%d,%d raw=%d filtered=%d trend=%d step=%u board-cap=%u effective=%u downs=%u ups=%u healthy=%u",
            us,t.sequence,t.reads,t.minValid,t.maxGap/1000,t.peaks[0],t.peaks[1],t.peaks[2],t.peaks[3],t.peaks[4],t.peaks[5],t.peaks[6],t.peaks[7],
            t.raw,t.filter16/16,t.trend,t.step,t.boardCap,effective,t.downs,t.ups,t.healthy);
    }
    bool levelChanged(unsigned lv,unsigned cap,const A830R3bThermal &t,const char *bind,const char *why) {
        const bool changed=level.changed(lv,cap,t.cause,t.skinTable) || strcmp(lastBind,bind) || strcmp(lastWhy,why);
        lastBind=bind;lastWhy=why;  // static binding names from A830Bind.h
        return changed;
    }
    static void counters(Note out,bool verbose,uint64_t us,const uint64_t *residency,const uint32_t *acks,unsigned failures) {
        out(verbose,"R3b RESF at-us=%llu ms l7=%llu l8=%llu l9=%llu l10=%llu l11=%llu l12=%llu l13=%llu l14=%llu",us,
            residency[7]/1000000,residency[8]/1000000,residency[9]/1000000,
            residency[10]/1000000,residency[11]/1000000,residency[12]/1000000,
            residency[13]/1000000,residency[14]/1000000);
        out(verbose,"R3b ACKS at-us=%llu a1=%u a2=%u a3=%u a4=%u a5=%u a6=%u a7=%u a8=%u a9=%u a10=%u a11=%u a12=%u a13=%u a14=%u fail=%u",
            us,acks[1],acks[2],acks[3],acks[4],acks[5],acks[6],
            acks[7],acks[8],acks[9],acks[10],acks[11],acks[12],
            acks[13],acks[14],failures);
    }
};
