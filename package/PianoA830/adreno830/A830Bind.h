/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Leo Zhang
 * gpu/throttle1 (private/host-checks/20261124-gpu-throttle/ANALYSIS.md): which limit sets the GPU's cap, for the LV line and
 * machdep.piano_gpu_state. The installed y12/y12c consoles said "cause=skin25" on 264 of 292 lines while Low Power Mode's 342 MHz
 * ceiling (an external slot) was the cap and the governor sat below it: the guard's own cause ignores every other ceiling. Portable.
 */
#ifndef A830_BIND_H
#define A830_BIND_H
#include <stdint.h>
#if defined(ADRENO830_MACOS) && !defined(ADRENO830_HOST_TEST)
#include <libkern/libkern.h>   /* snprintf */
#else
#include <stdio.h>
#endif
struct A830BindIn {
    uint8_t voted=0;        /* the acknowledged level */
    uint8_t cap=0;          /* the effective cap (A830Dcvs::ceiling: knob, thermal, external, boost cap, then the guard) */
    uint8_t top=14;         /* the qualified top */
    uint8_t guardCap=0;     /* the guard's ceiling (A830PowerState::qualificationCap) */
    uint8_t guardStep=14;   /* the guard's thermal cap before the permit clamp (its snapshot's cap) */
    uint8_t guardCause=0;   /* A830R3bThermal::Cause */
    bool latched=false;     /* the boot latch (<= 342 for the boot) or the low hold */
    bool opened=false;      /* the permit opened once (daily: armed itself) */
    bool high=false;        /* the permit is open now */
    uint8_t external=0;     /* the external ceiling slots' level (0 none) */
    const char *externalName="ceiling";   /* its holder: "lpm" (the power profile's slot), "thermal" (PianoThermal's passive), ... */
    uint8_t knob=14;        /* the knob / ACD-off ceiling */
    uint8_t boost=0;        /* a boost's cap (0 none) */
};
/* The name of the limit that holds the cap, in this order when several hold the same level: the guard's hard state, the permit
 * not yet open, an external slot, the guard's thermal table, the knob, a boost's cap; "top" when the cap is the qualified top. */
inline const char *a830BindName(const A830BindIn &in)
{
    static const char *const causes[]={"top","ladder","skin25","skin45","xo","skin-unknown","hard","skinband"};
    const uint8_t cap=in.cap;
    if(!cap)return "none";
    if(in.guardCap==cap || in.latched) {
        if(in.guardCause==6 || in.latched)return in.opened?"hard":"startup";
        if(!in.high && in.guardStep>cap)return in.opened?"hard":"permit";
    }
    if(in.external && in.external==cap)return in.externalName?in.externalName:"ceiling";
    if(in.guardCap==cap && in.guardStep==cap && cap<in.top)return causes[in.guardCause<=7?in.guardCause:0];
    if(in.knob==cap && cap<in.top)return "knob";
    if(in.boost && in.boost==cap)return "boostcap";
    return cap>=in.top?"top":"other";
}
/* "demand" when the governor votes below the cap (no limit binds), else the binding limit's name. */
inline const char *a830BindWhy(const A830BindIn &in) {return in.voted && in.voted<in.cap?"demand":a830BindName(in);}
/* gpu-nolatch: the inputs of the machdep.piano_gpu_limits line (the guard thread builds and publishes it once a second;
* A830Qualification.h carries the reason name). Header-only so the host tests drive the exact builder the kext runs. */
struct A830LimitLineIn {
    A830BindIn bind;          /* the limit side: a830BindName/a830BindWhy over the same fields the LV line uses */
    uint32_t reason=0;        /* A830QualReason of the latch (0 none) */
    uint32_t capMhz=0;        /* the cap in MHz (Adreno830FulloppMhz[cap]) */
    int32_t rawDeci=-400;     /* the live die reading */
    int32_t boardDeci=0;      /* the live board msm NTC */
    int32_t skinDeci=0;       /* the live virtual skin (0 unknown, fullopp only) */
    uint64_t sinceUs=0;       /* when the current cap episode began */
    int32_t peakDeci=-400;    /* the episode's peak die reading */
    uint64_t recheckUs=0;     /* the next re-evaluation instant (the dwell's end, the ladder's next up step, 0 now) */
    uint64_t leaseUs=0;       /* the guard lease's end (0 none) */
    uint64_t dwellUs=0;       /* the release dwell's start (0 idle) */
    uint64_t releasedUs=0;    /* the last release (0 none) */
    uint32_t trips=0;         /* incidents since boot */
    uint8_t skinOk=0;
};
inline size_t a830LimitLine(char *out,size_t size,const A830LimitLineIn &in)
{
    if(!out || !size)return 0;
    static const char *const reasons[]={"none","vote","gpuhot","boardhot","sensor","expired"};
    const char *const reason=reasons[in.reason<=5?in.reason:0];
    const char *const limit=a830BindName(in.bind),*const why=a830BindWhy(in.bind);
    const int n=snprintf(out,size,
        "limit=%s why=%s reason=%s latched=%u cap=%u cap_mhz=%u voted=%u since_us=%llu peak_dC=%d raw_dC=%d board_dC=%d "
        "skin_dC=%d skin_ok=%u recheck_us=%llu lease_us=%llu dwell_us=%llu released_us=%llu trips=%u",
        limit,why,reason,unsigned(in.bind.latched),unsigned(in.bind.cap),in.capMhz,unsigned(in.bind.voted),
        (unsigned long long)in.sinceUs,in.peakDeci,in.rawDeci,in.boardDeci,in.skinDeci,unsigned(in.skinOk),
        (unsigned long long)in.recheckUs,(unsigned long long)in.leaseUs,(unsigned long long)in.dwellUs,
        (unsigned long long)in.releasedUs,in.trips);
    return n>0?(size_t(n)<size?size_t(n):size-1):0;
}
#endif
