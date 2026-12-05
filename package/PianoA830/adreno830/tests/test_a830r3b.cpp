/* SPDX-License-Identifier: MIT */
/* host-test: A830Dcvs.cpp A830PowerState.cpp A830Recovery.cpp platform/sm8750/Sm8750Tsens.c */
#include "../A830Bind.h"
#include <cstring>
#define main r3aRegressionMain
#include "test_a830qualification.cpp"
#undef main
static uint64_t snapshot(void *) {return qual.thermalSnapshot();}
static IOReturn lowVote(void *,bool drop) {
    CHECK(gEnv.locked && power.qualificationBlocked() && power.qualificationEffectiveCap()==1);
    return gOps.hit(drop?"dropLow":"confirmLow");
}
static IOReturn quiesce(void *) {CHECK(gEnv.locked);return gOps.hit("strictQuiesce");}
static void bootB(bool residency607=false) {
    A830RecoveryOps ops=gRecoveryOps;ops.qualificationLowVote=lowVote;ops.qualificationQuiesce=quiesce;
    ops.qualificationGxOff=[](void *) {return true;};
    dcvs=A830Dcvs{};boot(ops);qual=A830Qualification{};qual.init(&power,&recovery,true,halt,residency607);
    A830DcvsConfig c;c.qualification607=true;c.qualificationR3b=true;c.maxLevel=7;c.maxMhz=607;c.maxGiven=true;
    if(residency607)c.minMhz=607;
    c.initialLevel=1;c.initialBus=2;A830DcvsOps o=gDcvsOps;
    o.qualificationFault=voteFault;o.qualificationService=lease;o.qualificationSample=sample;o.qualificationThermal=snapshot;
    CHECK(dcvs.init(c,kTable,gIo,gPowerEnv,o,&power,&recovery,&tsens)==0);CHECK(dcvs.start()==0);
}
static void tickB(int deci=740,uint64_t dt=100000000,piano_gpu_temps b={}) {
    gEnv.now+=dt;raw=Sm8750TsensValidBit|uint32_t(deci);
    if(!b.version)b=board(uint32_t(gEnv.now/5000000000ull)+1);
    qual.tick(gEnv.now,gpu(),b,true);
}
static void openB(int deci=740) {
    tickB(deci);CHECK(!qual.ready() && !qual.arm());
    for(unsigned i=0;i<51;++i)tickB(deci);
    CHECK(qual.ready() && qual.arm());tickB(deci);CHECK(qual.high() && dcvs.ceiling()==3);
}
static void driveB(unsigned n=1,int deci=740) {
    for(unsigned i=0;i<n;++i) {
        tickB(deci);gHw.busyTicks+=A830_XO_HZ/10;dcvs.noteSubmit();dcvs.serviceTick(gEnv.now);
    }
}
/* gpu/daily4: the qualified ceiling at 660 (level 8) or 734 (level 9): the guard's ladder climbs to it when cool, its bus is
 * Sm8750's default (6 at 660, 8 at 734), a hot reading steps down from it one level per 500 ms, and no other top is accepted. */
static void bootTop(uint8_t top,uint32_t mhz) {
    A830RecoveryOps ops=gRecoveryOps;ops.qualificationLowVote=lowVote;ops.qualificationQuiesce=quiesce;
    ops.qualificationGxOff=[](void *) {return true;};
    dcvs=A830Dcvs{};boot(ops);qual=A830Qualification{};qual.init(&power,&recovery,true,halt,false);
    CHECK(qual.setTop(top) && qual.top()==top);
    A830DcvsConfig c;c.qualification607=true;c.qualificationR3b=true;c.maxLevel=top;c.maxMhz=mhz;c.maxGiven=true;
    c.initialLevel=1;c.initialBus=2;A830DcvsOps o=gDcvsOps;
    o.qualificationFault=voteFault;o.qualificationService=lease;o.qualificationSample=sample;o.qualificationThermal=snapshot;
    CHECK(dcvs.init(c,kTable,gIo,gPowerEnv,o,&power,&recovery,&tsens)==0);CHECK(dcvs.start()==0);
}
static void topLevels() {
    CHECK(A830Qualification::defaultBus(3)==3 && A830Qualification::defaultBus(7)==6 && A830Qualification::defaultBus(8)==6 &&
          A830Qualification::defaultBus(9)==8);
    {A830Qualification q;CHECK(q.top()==7 && !q.setTop(6) && !q.setTop(10) && q.top()==7);}
    const uint32_t mhz[2]={660,734};
    for(uint8_t top=8;top<=9;++top) {
        bootTop(top,mhz[top-8]);openB();
        driveB(130);
        CHECK(qual.thermal().step==top && dcvs.level()==top && power.qualificationCap()==top && !qual.reason());
        driveB(40);
        CHECK(qual.thermal().step==top && dcvs.level()==top);   /* never past it */
        tickB(849);CHECK(qual.thermal().step==top-1 && !qual.reason());
        driveB(5,849);CHECK(qual.thermal().step==top-2);
        driveB(80,740);CHECK(qual.thermal().step==top);        /* cool again (the filter first): back up, one level per 2 s */
    }
    /* the default stays 607 */
    bootB();openB();driveB(130);CHECK(qual.thermal().step==7 && dcvs.level()==7);
}
/* gpu/fullopp1 (private evidence notes 3.3): Android's thermal table in the guard and tops up to 14 on the
 * bin-2 table: the ladder climbs to 1100 MHz when cool; the virtual skin caps 1050 from 25 C (clear < 23) and 734 from 45 C (clear < 42);
 * no usable skin reading caps 734; XO caps 734 from 78 C (clear < 70) and exits at 90 C; silicon steps down from 95 C and exits at 100 C;
 * the board thermistors neither hold nor exit (gpu-daily3c latched at msm 65.4 C where Android caps at 1050). */
static const Adreno830Level kLevels14[14]={
    {160000,0x32,2,2,2,0,0},{222000,0x34,2,2,2,0,0},{342000,0x38,2,3,3,0,0},{389000,0x3c,2,4,6,0,0xc8285ffd},
    {443000,0x40,2,4,6,0,0xc02e5ffd},{525000,0x50,2,4,6,0,0xc02e5ffd},{607000,0x80,4,6,8,0,0xa82e5ffd},
    {660000,0x90,4,6,8,0,0x882c5ffd},{734000,0xc0,6,8,10,0,0xa82a5ffd},{832000,0xe0,7,10,10,0,0x882a5ffd},
    {900000,0x100,7,10,10,0,0x882a5ffd},{967000,0x140,11,11,11,0,0x882a5ffd},{1050000,0x1a0,11,11,11,0,0xa8295ffd},
    {1100000,0x1c0,11,11,11,0,0x88295ffd}};
static const A830DcvsTable kTable14={kLevels14,14,kDdr,12};
static piano_skin_temps skinOf(int32_t virtualMilli,int32_t xoMilli=40000) {
    piano_skin_temps k={};k.version=PIANO_SKIN_TEMPS_VERSION;k.state=PIANO_BOARD_TEMPS_RUNNING;k.period_ms=5000;k.rounds=1;
    k.valid=(1u<<PIANO_SKIN_COUNT)-1u;k.milli_c[PIANO_SKIN_XO]=xoMilli;k.virtual_milli_c=virtualMilli;k.virtual_valid=1;k.virtual_used=31;
    return k;
}
static void bootFull(uint8_t top=14,uint32_t mhz=1100) {
    A830RecoveryOps ops=gRecoveryOps;ops.qualificationLowVote=lowVote;ops.qualificationQuiesce=quiesce;
    ops.qualificationGxOff=[](void *) {return true;};
    dcvs=A830Dcvs{};boot(ops);qual=A830Qualification{};qual.init(&power,&recovery,true,halt,false);
    qual.fullopp();CHECK(qual.isFullopp() && qual.setTop(top) && qual.top()==top);
    A830DcvsConfig c;c.qualification607=true;c.qualificationR3b=true;c.maxLevel=top;c.maxMhz=mhz;c.maxGiven=true;c.acd=true;
    c.sustainKhz=0;c.initialLevel=1;c.initialBus=2;A830DcvsOps o=gDcvsOps;
    o.qualificationFault=voteFault;o.qualificationService=lease;o.qualificationSample=sample;o.qualificationThermal=snapshot;
    CHECK(dcvs.init(c,kTable14,gIo,gPowerEnv,o,&power,&recovery,&tsens)==0);CHECK(dcvs.start()==0);
}
static void tickF(int deci,const piano_skin_temps *k,piano_gpu_temps b={}) {
    gEnv.now+=100000000;raw=Sm8750TsensValidBit|uint32_t(deci);
    if(!b.version)b=board(uint32_t(gEnv.now/5000000000ull)+1);
    qual.tick(gEnv.now,gpu(),b,true,false,k);
}
static void driveF(unsigned n,int deci,const piano_skin_temps *k) {
    for(unsigned i=0;i<n;++i) {tickF(deci,k);gHw.busyTicks+=A830_XO_HZ/10;dcvs.noteSubmit();dcvs.serviceTick(gEnv.now);}
}
static void androidProfile() {
    {A830Qualification q;CHECK(!q.setTop(10) && !q.setTop(14));q.fullopp();CHECK(q.setTop(14) && !q.setTop(15) && !q.setTop(6));}
    CHECK(A830Qualification::defaultBus(10)==10 && A830Qualification::defaultBus(12)==11 && A830Qualification::defaultBus(14)==11);
    const piano_skin_temps cool=skinOf(20000);
    bootFull();openB();
    driveF(240,740,&cool);   /* cool: the ladder climbs one level per 2 s from 342 to the top */
    CHECK(qual.thermal().step==14 && dcvs.level()==14 && power.qualificationCap()==14 && !qual.reason());
    CHECK(qual.thermal().cause==A830R3bThermal::CauseNone && qual.thermal().skinValid && !qual.thermal().skin25);
    /* the virtual skin: 25 C -> 1050 (GMU 13), held until below 23 C */
    piano_skin_temps k=skinOf(25000);driveF(3,740,&k);
    CHECK(qual.thermal().skinCap==13 && qual.thermal().cause==A830R3bThermal::CauseSkin25 && dcvs.level()==13 && !qual.reason());
    k=skinOf(23000);driveF(3,740,&k);CHECK(dcvs.level()==13);
    k=skinOf(22999);driveF(3,740,&k);CHECK(qual.thermal().skinCap==14 && dcvs.level()==14);
    /* 45 C -> 734 (GMU 9) until below 42 C, then the 25 C cap again */
    k=skinOf(45000);driveF(3,740,&k);CHECK(qual.thermal().skinCap==9 && qual.thermal().cause==A830R3bThermal::CauseSkin45 &&
                                           dcvs.level()==9 && !qual.reason());
    k=skinOf(42000);driveF(3,740,&k);CHECK(dcvs.level()==9);
    k=skinOf(41999);driveF(3,740,&k);CHECK(qual.thermal().skinCap==13 && dcvs.level()==13);
    /* no usable virtual reading: unknown, never cool -> 734 */
    driveF(3,740,nullptr);CHECK(qual.thermal().skinCap==9 && qual.thermal().cause==A830R3bThermal::CauseSkinUnknown && dcvs.level()==9);
    k=skinOf(20000);k.virtual_valid=0;driveF(3,740,&k);CHECK(qual.thermal().skinCap==9);
    k=skinOf(20000);k.version=PIANO_SKIN_TEMPS_VERSION+1;driveF(3,740,&k);CHECK(qual.thermal().skinCap==9 && !qual.reason());
    k=skinOf(20000);k.version=PIANO_SKIN_TEMPS_VERSION_1;driveF(3,740,&k);CHECK(qual.thermal().skinCap==9 && !qual.reason());
    /* XO: 78 C -> 734 until below 70 C */
    k=skinOf(20000,78000);driveF(3,740,&k);CHECK(qual.thermal().skinCap==9 && qual.thermal().cause==A830R3bThermal::CauseXo);
    k=skinOf(20000,70000);driveF(3,740,&k);CHECK(qual.thermal().skinCap==9);
    k=skinOf(20000,69999);driveF(3,740,&k);CHECK(qual.thermal().skinCap==14);
    driveF(30,740,&k);CHECK(dcvs.level()==14);
    /* the board thermistors alone: no hold, no exit (the R3b-607 line exits at msm 65 / quiet 40) */
    for(unsigned i=0;i<60;++i) {   /* 6 s of hot board rounds (fresh every 5 s, as PianoThermal's) */
        auto b=board(uint32_t((gEnv.now+100000000)/5000000000ull)+1);b.milli_c[0]=70000;b.milli_c[1]=45000;tickF(740,&cool,b);
    }
    CHECK(!qual.reason() && !qual.thermal().boardCap && power.qualificationCap()==14 && qual.ready());
    driveF(20,740,&cool);CHECK(dcvs.level()==14 && !qual.reason());
    /* silicon: below tj 95 C nothing; at 95 C one level down per 500 ms; up again once below 90 C */
    driveF(10,949,&cool);CHECK(qual.thermal().step==14 && !qual.reason());
    driveF(1,950,&cool);CHECK(qual.thermal().step==13 && !qual.reason());
    driveF(5,950,&cool);CHECK(qual.thermal().step==12);
    driveF(5,950,&cool);CHECK(qual.thermal().step==11 && dcvs.level()==11 && qual.thermal().cause==A830R3bThermal::CauseLadder);
    driveF(80,850,&cool);
    CHECK(qual.thermal().step==14 && dcvs.level()==14);   /* the filter falls under 90 C, then 2 s per level */
    /* exits: GPU raw 100 C */
    tickF(1000,&cool);CHECK(qual.reason()==A830QualGpuHot && power.qualificationCap()==1);
    bootFull();openB();driveF(240,740,&cool);CHECK(dcvs.level()==14);
    raw=Sm8750TsensValidBit|999;qual.sample(gEnv.now,gpu());CHECK(!qual.reason());
    raw=Sm8750TsensValidBit|1000;qual.sample(gEnv.now,gpu());CHECK(qual.reason()==A830QualGpuHot);
    /* XO 90 C, Android's shutdown trip: the guard exit */
    bootFull();openB();driveF(240,740,&cool);
    k=skinOf(20000,90000);tickF(740,&k);CHECK(qual.reason()==A830QualBoardHot && power.qualificationCap()==1);
    /* a lower top (fullopp with maxlevel 12 = 967 MHz) stops there */
    bootFull(12,967);openB();driveF(240,740,&cool);CHECK(qual.thermal().step==12 && dcvs.level()==12);
    /* without fullopp the same readings keep the R3b-607 rules (the board hold and exit) */
    bootB();openB();auto b=board(100);b.milli_c[0]=65000;tickB(740,100000000,b);CHECK(qual.reason()==A830QualBoardHot);
}
/* gpu/throttle1 (private evidence notes): the docked skin table, one GMU level per 2 C band; XO, no reading,
 * the die ladder and the exits as in Android's table. */
static void dockedProfile() {
    const piano_skin_temps cool=skinOf(20000);
    bootFull();qual.thermal().skinTable=1;openB();
    driveF(240,740,&cool);CHECK(qual.thermal().step==14 && dcvs.level()==14 && qual.thermal().band==0);
    /* 25..34.9 C: no cap (Android's normal scene caps 1050 from 25 C) */
    piano_skin_temps k=skinOf(34999);driveF(3,740,&k);CHECK(qual.thermal().skinCap==14 && dcvs.level()==14);
    struct Row {int32_t milli;uint8_t cap;};
    static const Row up[]={{35000,13},{44999,13},{45000,12},{46999,12},{47000,11},{49000,10},{51000,9},{53000,7},{55000,6},{70000,6}};
    for(const Row &r:up) {
        k=skinOf(r.milli);driveF(3,740,&k);
        CHECK(qual.thermal().skinCap==r.cap && power.qualificationCap()==r.cap && dcvs.level()==r.cap && !qual.reason());
        if(r.cap<14)CHECK(qual.thermal().cause==A830R3bThermal::CauseSkinBand);
    }
    /* down: each band leaves only under its own clear point (2 C below its trigger) */
    static const Row down[]={{53000,6},{52999,7},{51000,7},{50999,9},{49000,9},{48999,10},{45000,11},{44999,12},{43000,12},
                             {42999,13},{33000,13},{32999,14}};
    for(const Row &r:down) {k=skinOf(r.milli);driveF(3,740,&k);CHECK(qual.thermal().skinCap==r.cap && dcvs.level()==r.cap);}
    /* a jump: 20 -> 50 C goes straight to its band (832), never through the floor */
    k=skinOf(50000);driveF(1,740,&k);CHECK(qual.thermal().skinCap==10 && qual.thermal().band==4);
    k=skinOf(20000);driveF(1,740,&k);CHECK(qual.thermal().skinCap==14 && qual.thermal().band==0);
    /* no usable reading: 734 at most; XO 78 C: 734 at most, cause xo */
    driveF(3,740,nullptr);CHECK(qual.thermal().skinCap==9 && qual.thermal().cause==A830R3bThermal::CauseSkinUnknown);
    k=skinOf(36000,78000);driveF(3,740,&k);CHECK(qual.thermal().skinCap==9 && qual.thermal().cause==A830R3bThermal::CauseXo);
    k=skinOf(54000,78000);driveF(3,740,&k);CHECK(qual.thermal().skinCap==7 && qual.thermal().cause==A830R3bThermal::CauseSkinBand);
    k=skinOf(20000,69999);driveF(3,740,&k);CHECK(qual.thermal().skinCap==14);
    driveF(30,740,&k);CHECK(dcvs.level()==14);
    /* the die ladder stays on top of a band: 95 C steps down below 1050 */
    k=skinOf(40000);driveF(3,740,&k);CHECK(dcvs.level()==13);
    driveF(11,950,&k);CHECK(qual.thermal().step<13 && dcvs.level()==qual.thermal().step && qual.thermal().cause==A830R3bThermal::CauseLadder);
    driveF(80,850,&k);CHECK(dcvs.level()==13);
    /* the exits are unchanged: GPU raw 100 C, XO 90 C */
    tickF(1000,&k);CHECK(qual.reason()==A830QualGpuHot && power.qualificationCap()==1);
    bootFull();qual.thermal().skinTable=1;openB();driveF(240,740,&cool);
    k=skinOf(20000,90000);tickF(740,&k);CHECK(qual.reason()==A830QualBoardHot && power.qualificationCap()==1);
    /* switching back at run time: Android's normal scene again (25 C -> 1050, 45 C -> 734) */
    bootFull();qual.thermal().skinTable=1;openB();driveF(240,740,&cool);
    k=skinOf(46000);driveF(3,740,&k);CHECK(dcvs.level()==12);
    qual.thermal().skinTable=0;driveF(3,740,&k);CHECK(qual.thermal().skinCap==9 && dcvs.level()==9 && qual.thermal().cause==A830R3bThermal::CauseSkin45);
    /* the effective-cap probe from the top shows 14 (it started at 7 and never showed more) */
    qual.thermal().skinTable=1;k=skinOf(20000);driveF(60,740,&k);
    CHECK(power.qualificationEffectiveCap(A830ExitContext::Guard,14)==14 && power.qualificationEffectiveCap(A830ExitContext::Guard)==7);
    k=skinOf(55000);driveF(3,740,&k);CHECK(dcvs.level()==6);
    qual.thermal().skinTable=0;
    driveF(3,740,nullptr);CHECK(dcvs.level()==6);
    k=skinOf(20000);k.valid&=~(1u<<PIANO_SKIN_XO);
    driveF(3,740,&k);CHECK(dcvs.level()==6);
    k=skinOf(20000);k.valid&=~(1u<<PIANO_SKIN_QUIET);
    qual.thermal().skinTable=1;
    driveF(3,740,&k);CHECK(dcvs.level()==6);
    qual.thermal().skinTable=0;
    k=skinOf(20000);driveF(60,740,&k);CHECK(dcvs.level()==14);
}
/* combined8 (the hardware safety envelope, docs/drivers/thermal.md section 16): the hardware safety envelope, skin table 2: no cap under
 * 42 C, the approach 42 / 43 / 44 / 44.5 C (1050 / 967 / 832 / 734), the touch-safety ceiling 45 C (734), the emergency rung 47 C (607),
 * clears 41/42/43/43.5/44/45 C; no reading 734; XO, the die ladder and the exits as in the other tables; the table follows
 * PianoThermal's skin policy (piano_skin_temps version 2). */
static void envelopeProfile() {
    const piano_skin_temps cool=skinOf(20000);
    bootFull();qual.thermal().skinTable=2;openB();
    driveF(240,740,&cool);CHECK(qual.thermal().step==14 && dcvs.level()==14 && qual.thermal().envBand==0);
    /* up to 41.999 C: the whole table (the docked table caps 1050 from 35 C, Android's normal scene from 25 C) */
    piano_skin_temps k=skinOf(41999);driveF(3,740,&k);CHECK(qual.thermal().skinCap==14 && dcvs.level()==14 && qual.thermal().cause==A830R3bThermal::CauseNone);
    struct Row {int32_t milli;uint8_t cap;};
    static const Row up[]={{42000,13},{42999,13},{43000,12},{43999,12},{44000,10},{44499,10},{44500,9},{44999,9},{45000,9},
                           {46999,9},{47000,7},{60000,7}};
    for(const Row &r:up) {
        k=skinOf(r.milli);driveF(3,740,&k);
        CHECK(qual.thermal().skinCap==r.cap && power.qualificationCap()==r.cap && dcvs.level()==r.cap && !qual.reason());
        CHECK(qual.thermal().cause==A830R3bThermal::CauseSkinBand && qual.thermal().bandLevel()==r.cap);
        CHECK(qual.thermal().activeBand()==qual.thermal().envBand);
    }
    /* down: each rung leaves only under its own clear point (1 C below its trigger) */
    static const Row down[]={{45000,7},{44999,9},{44000,9},{43999,9},{43500,9},{43499,10},{43000,10},{42999,12},{42000,12},
                             {41999,13},{41000,13},{40999,14}};
    for(const Row &r:down) {k=skinOf(r.milli);driveF(3,740,&k);CHECK(qual.thermal().skinCap==r.cap && dcvs.level()==r.cap);}
    /* a jump: 20 -> 46 C goes straight to the ceiling rung, back at once */
    k=skinOf(46000);driveF(1,740,&k);CHECK(qual.thermal().skinCap==9 && qual.thermal().envBand==5);
    k=skinOf(20000);driveF(1,740,&k);CHECK(qual.thermal().skinCap==14 && qual.thermal().envBand==0);
    /* no usable reading: 734 at most (the ceiling rung), and never a release from a lower rung */
    driveF(3,740,nullptr);CHECK(qual.thermal().skinCap==9 && qual.thermal().cause==A830R3bThermal::CauseSkinUnknown && dcvs.level()==9);
    k=skinOf(20000);driveF(3,740,&k);CHECK(qual.thermal().skinCap==14 && dcvs.level()==14);
    k=skinOf(48000);driveF(3,740,&k);CHECK(qual.thermal().skinCap==7);
    driveF(3,740,nullptr);CHECK(qual.thermal().skinCap==7 && dcvs.level()==7);
    k=skinOf(20000);k.virtual_valid=0;driveF(3,740,&k);CHECK(qual.thermal().skinCap==7);
    k=skinOf(20000);driveF(3,740,&k);CHECK(qual.thermal().skinCap==14 && dcvs.level()==14);
    /* XO 78 C: 734 at most (cause xo); a rung under it wins (cause skinband) */
    k=skinOf(36000,78000);driveF(3,740,&k);CHECK(qual.thermal().skinCap==9 && qual.thermal().cause==A830R3bThermal::CauseXo);
    k=skinOf(47500,78000);driveF(3,740,&k);CHECK(qual.thermal().skinCap==7 && qual.thermal().cause==A830R3bThermal::CauseSkinBand);
    k=skinOf(20000,69999);driveF(3,740,&k);CHECK(qual.thermal().skinCap==14);
    driveF(30,740,&k);CHECK(dcvs.level()==14);
    /* the die ladder stays on top: 95 C steps down under the whole table */
    k=skinOf(40000);driveF(3,740,&k);CHECK(dcvs.level()==14);
    driveF(11,950,&k);CHECK(qual.thermal().step<14 && dcvs.level()==qual.thermal().step && qual.thermal().cause==A830R3bThermal::CauseLadder);
    driveF(80,850,&k);CHECK(dcvs.level()==14);
    /* and on top of a rung: at 44 C (832) 95 C still steps the ladder under it */
    k=skinOf(44000);driveF(3,740,&k);CHECK(dcvs.level()==10);
    driveF(25,950,&k);CHECK(qual.thermal().step<10 && dcvs.level()==qual.thermal().step && qual.thermal().cause==A830R3bThermal::CauseLadder);
    driveF(120,850,&k);CHECK(dcvs.level()==10);
    /* the exits are unchanged: GPU raw 100 C, XO 90 C */
    tickF(1000,&k);CHECK(qual.reason()==A830QualGpuHot && power.qualificationCap()==1);
    bootFull();qual.thermal().skinTable=2;openB();driveF(240,740,&cool);
    k=skinOf(20000,90000);tickF(740,&k);CHECK(qual.reason()==A830QualBoardHot && power.qualificationCap()==1);
    /* the table follows PianoThermal's skin policy: 1 the envelope whatever the board's table, 0 the board's; a round without a
     * reading (a failed call zeroes the structure) keeps the last policy; before any reading, a version-1 reading or another value:
     * the board's table */
    {
        A830R3bThermal t;
        t.selectTable(nullptr,1);CHECK(t.skinTable==1);t.selectTable(nullptr,0);CHECK(t.skinTable==0);
        piano_skin_temps p=skinOf(20000);p.skin_policy=1;
        t.selectTable(&p,1);CHECK(t.skinTable==2);t.selectTable(&p,0);CHECK(t.skinTable==2);
        const piano_skin_temps none={};
        t.selectTable(&none,0);CHECK(t.skinTable==2);t.selectTable(nullptr,1);CHECK(t.skinTable==2);
        p.skin_policy=0;t.selectTable(&p,1);CHECK(t.skinTable==1);t.selectTable(&p,0);CHECK(t.skinTable==0);
        t.selectTable(&none,1);CHECK(t.skinTable==1);
        p.skin_policy=7;t.selectTable(&p,1);CHECK(t.skinTable==1);
        p.skin_policy=1;p.version=PIANO_SKIN_TEMPS_VERSION_1;t.selectTable(&p,1);CHECK(t.skinTable==1);
        p.version=PIANO_SKIN_TEMPS_VERSION;t.selectTable(&p,3);CHECK(t.skinTable==2);
        p.skin_policy=0;t.selectTable(&p,3);CHECK(t.skinTable==0);   /* an unknown board table is Android's normal scene, as before */
    }
    /* switching at run time at 46 C: the envelope 734, the docked table 967, Android's normal scene 734, the envelope again */
    bootFull();openB();driveF(240,740,&cool);
    k=skinOf(46000);k.skin_policy=1;
    auto drive=[&](unsigned n,uint32_t board) {for(unsigned i=0;i<n;++i){qual.thermal().selectTable(&k,board);driveF(1,740,&k);}};
    drive(3,1);CHECK(qual.thermal().skinTable==2 && qual.thermal().skinCap==9 && dcvs.level()==9);
    k.skin_policy=0;drive(3,1);CHECK(qual.thermal().skinTable==1 && qual.thermal().skinCap==12 && dcvs.level()==12);
    drive(3,0);CHECK(qual.thermal().skinTable==0 && qual.thermal().skinCap==9 && dcvs.level()==9);
    k.skin_policy=1;drive(3,0);CHECK(qual.thermal().skinTable==2 && qual.thermal().skinCap==9 && dcvs.level()==9);
    /* the envelope's rung is tracked whatever the table: a switch at 44.6 C starts from it (734), not from the bottom */
    k=skinOf(20000);k.skin_policy=0;drive(3,1);CHECK(qual.thermal().skinCap==14 && qual.thermal().envBand==0);
    k=skinOf(44600);k.skin_policy=0;drive(3,1);CHECK(qual.thermal().skinTable==1 && qual.thermal().skinCap==13 && qual.thermal().envBand==4);
    k.skin_policy=1;drive(1,1);CHECK(qual.thermal().skinTable==2 && qual.thermal().skinCap==9);
}
/* gpu/throttle1: which limit holds the cap (the y12c consoles' "cause=skin25" under Low Power Mode's 342 MHz) */
static void bindNames() {
    auto eq=[](const char *a,const char *b) {return std::strcmp(a,b)==0;};
    A830BindIn in;in.top=14;in.opened=true;in.high=true;
    /* y12c: LPM's slot at 342 (level 3), the guard at 1050 (skin25), the governor at 222 */
    in.voted=2;in.cap=3;in.guardCap=13;in.guardStep=13;in.guardCause=A830R3bThermal::CauseSkin25;in.external=3;in.externalName="lpm";
    CHECK(eq(a830BindName(in),"lpm") && eq(a830BindWhy(in),"demand"));
    in.voted=3;CHECK(eq(a830BindWhy(in),"lpm"));
    /* LPM off: the guard's skin rule binds */
    in.external=0;in.cap=13;in.voted=13;CHECK(eq(a830BindName(in),"skin25") && eq(a830BindWhy(in),"skin25"));
    in.guardCause=A830R3bThermal::CauseSkinBand;in.cap=in.guardCap=in.guardStep=11;in.voted=11;CHECK(eq(a830BindWhy(in),"skinband"));
    in.guardCause=A830R3bThermal::CauseLadder;CHECK(eq(a830BindWhy(in),"ladder"));
    /* nothing binds: the top */
    in.guardCause=0;in.cap=in.guardCap=in.guardStep=14;in.voted=14;CHECK(eq(a830BindWhy(in),"top"));
    in.voted=5;CHECK(eq(a830BindWhy(in),"demand"));
    /* the first LV line of a boot: unhealthy before the first board round -> 160 MHz, "startup" (the gate read it as "hard") */
    A830BindIn st;st.voted=1;st.cap=1;st.guardCap=1;st.guardStep=1;st.guardCause=A830R3bThermal::CauseHard;
    CHECK(eq(a830BindWhy(st),"startup"));
    st.opened=true;CHECK(eq(a830BindWhy(st),"hard"));
    /* before the permit: the guard holds 342 while its own table would allow more */
    A830BindIn pm;pm.voted=3;pm.cap=3;pm.guardCap=3;pm.guardStep=14;CHECK(eq(a830BindWhy(pm),"permit"));
    /* the boot latch */
    pm.opened=true;pm.latched=true;CHECK(eq(a830BindWhy(pm),"hard"));
    /* PianoThermal's passive slot, the ACD-off knob, a boost's cap */
    A830BindIn o;o.opened=o.high=true;o.guardCap=o.guardStep=14;o.cap=1;o.voted=1;o.external=1;o.externalName="thermal";
    CHECK(eq(a830BindWhy(o),"thermal"));
    o.external=0;o.cap=9;o.voted=9;o.knob=9;CHECK(eq(a830BindWhy(o),"knob"));
    o.knob=14;o.boost=12;o.cap=12;o.voted=12;CHECK(eq(a830BindWhy(o),"boostcap"));
    A830BindIn z;CHECK(eq(a830BindName(z),"none"));
}
static void residencyBudget() {
    bootB(true);
    openB();
    const uint64_t opened=qual.openedAt();
    driveB(80);
    CHECK(dcvs.level()<=6 && !qual.reason());
    driveB(10);
    CHECK(dcvs.level()==7 && !qual.reason());
    driveB(6020);
    CHECK(qual.high() && dcvs.stats().residency607LongestNs>=600000000000ull);
    while(gEnv.now-opened<625000000000ull)driveB();
    CHECK(qual.reason()==A830QualExpired && !qual.high() && power.qualificationLatched());
    driveB(20);
    CHECK(dcvs.level()==3 && !recovery.lost());

    bootB(true);
    openB();
    driveB(90);
    auto hot=board(100);
    hot.milli_c[0]=65000;
    tickB(740,100000000,hot);
    CHECK(qual.reason()==A830QualBoardHot && power.qualificationCap()==1);
}
static void pureBoundaries() {
    for(int d:{799,800,849,850}) {
        bootB();openB();tickB(d);CHECK((qual.reason()==0)==(d<850));
        CHECK(qual.high()==(d<850));CHECK(qual.ready()==(d<800));
    }
    // The exact entry boundary is strict and hot samples between board rounds invalidate the two-round permit.
    bootB();tickB(800);for(unsigned i=0;i<60;++i)tickB(800);CHECK(!qual.ready() && !qual.arm());
    tickB(799);tickB(800);tickB(799);CHECK(!qual.ready());
    for(unsigned i=0;i<101;++i)tickB(799);CHECK(qual.ready());
    bootB();auto b=board(1);tickB(740,100000000,b);tickB(740,100000000,b);CHECK(!qual.ready());
    b=board(2);b.sample_us[1]=5000000;tickB(740,100000000,b);CHECK(!qual.ready());
    b=board(3);tickB(740,100000000,b);CHECK(qual.ready());
    b.age_ms[0]=b.age_ms[1]=10000;tickB(740,100000000,b);CHECK(qual.ready());
    b.age_ms[0]=10001;tickB(740,100000000,b);CHECK(!qual.ready());
    bootB();openB();auto s=gpu();s.valid=254;qual.tick(gEnv.now+100000000,s,board(4),true);
    CHECK(qual.reason()==A830QualSensor && !recovery.pending());
    for(int bad:{-401,1251}) {
        bootB();openB();auto s=gpu();s.deci[7]=bad;qual.tick(gEnv.now+100000000,s,board(4),true);
        CHECK(qual.reason() && !recovery.pending());if(bad==1251)CHECK(unsafe==1);
    }
    bootB();openB();gEnv.now+=250000000;qual.checkLease(gEnv.now);CHECK(!qual.reason());
    uint8_t l=7,bus=6;power.limitQualification(l,bus);CHECK(!qual.reason() && !power.qualificationLatched());
    ++gEnv.now;power.setTarget(11,10);CHECK(qual.reason()==A830QualSensor && !recovery.pending() && power.targetLevel()==1);
    CHECK(!power.qualificationBlocked() && gOps.gates.empty());
    bootB();openB();gEnv.now+=251000000;tickB();CHECK(qual.reason()==A830QualSensor && !qual.high());
    bootB();openB();gEnv.now+=251000000;CHECK(power.acquire()==0);power.release();CHECK(!recovery.pending());
    bootB();raw=Sm8750TsensValidBit|850;qual.sample(gEnv.now,gpu());
    CHECK(qual.reason()==A830QualGpuHot && !recovery.pending() && !power.qualificationBlocked());
    CHECK(recovery.runPending()==0);const auto recoveries=recovery.stats().recoveries;
    driveB(20,850);CHECK(recovery.stats().recoveries==recoveries && !recovery.lost() && dcvs.level()==1);
    bootB();openB();tickB(1050);CHECK(unsafe==1 && !recovery.pending());
    power.noteVoted(7,6);CHECK(qual.deadlineMissed(gEnv.now+5000000000ull));
    tickB(1050,100000000);CHECK(unsafe>=2); // independent of HFI/deadline/recovery state
}
static void stepsAndBoard() {
    bootB();openB();driveB(90);CHECK(qual.thermal().step==7 && dcvs.level()==7 && !qual.reason());
    // No 70/60 callback path remains in this explicit mode; 80..84.9 is soft only.
    raw=Sm8750TsensValidBit|800;qual.sample(gEnv.now,gpu());CHECK(!qual.reason());
    const uint64_t base=gEnv.now;tickB(849);CHECK(qual.thermal().step==6 && !qual.reason());
    driveB(3,849);CHECK(qual.thermal().step==6);driveB(2,849);CHECK(qual.thermal().step==5);
    driveB(20,849);CHECK(qual.thermal().step==3 && !qual.reason());
    // Lateness cannot catch up several downward windows; pure policy is used to avoid the separate lease exit.
    A830R3bThermal t;t.step=7;auto b=board(1);auto s=gpu();s.deci[0]=800;
    t.tick(base,s,b,true,true);CHECK(t.step==6);
    t.tick(base+2000000000,s,board(2),true,true);CHECK(t.step==6); // late => unhealthy
    t.tick(base+2100000000,s,board(3),true,true);CHECK(t.step==5);
    driveB(60,740);CHECK(qual.thermal().step>=4);
    // Cooling dwell must be continuous, including raw>=80 and board interruptions.
    bootB();openB();driveB(19);CHECK(qual.thermal().step==3);driveB(1,800);driveB(19);CHECK(qual.thermal().step==3);
    driveB(3);CHECK(qual.thermal().step==4);
    driveB(70);CHECK(qual.thermal().step==7);
    b=board(100);b.milli_c[1]=37000;tickB(740,100000000,b);CHECK(qual.thermal().boardCap && dcvs.ceiling()==3 && !qual.reason());
    power.setTarget(11,10);power.setWakeTargets(11,10,11,10);CHECK(power.targetLevel()==3);
    CHECK(power.enterSlumber(A830SlumberFull)==0 && power.wake(A830WakeTouch)==0 && power.votedLevel()<=3);
    b=board(101);b.milli_c[0]=60000;b.milli_c[1]=35000;tickB(740,100000000,b);CHECK(qual.thermal().boardCap);
    tickB(740,100000000,b);CHECK(qual.thermal().boardCap); // cached round cannot release
    b=board(102);b.milli_c[0]=60000;b.milli_c[1]=35000;tickB(740,100000000,b);CHECK(!qual.thermal().boardCap);
    b=board(103);b.milli_c[0]=62000;tickB(740,100000000,b);CHECK(qual.thermal().boardCap && dcvs.ceiling()==3);
    b=board(104);tickB(740,100000000,b);CHECK(qual.thermal().boardCap);
    b=board(105);b.milli_c[0]=60001;tickB(740,100000000,b);CHECK(qual.thermal().releaseRounds==0);
    b=board(106);tickB(740,100000000,b);CHECK(qual.thermal().boardCap);
    b=board(107);tickB(740,100000000,b);CHECK(!qual.thermal().boardCap);
#ifdef ADRENO830_MACOS
    adreno830_dcvs_set_ceiling(160000);power.setTarget(11,10);power.setWakeTargets(11,10,11,10);CHECK(power.targetLevel()==1);
    CHECK(power.enterSlumber(A830SlumberFull)==0 && power.wake(A830WakeTouch)==0 && power.votedLevel()==1);
    driveB();CHECK(dcvs.level()==1);adreno830_dcvs_set_ceiling(0);
#endif
    // Last-moment M9 capping reports the actually acknowledged level back through the real power bringUp handler.
    driveB(30);power.setTarget(11,10);
    CHECK(power.enterSlumber(A830SlumberFull)==0);
    gOps.during=[](const std::string &n) {if(n=="gmuStart") {
        CHECK(gOps.lastArgs.ackLevel && gOps.lastArgs.ackBus);
        *gOps.lastArgs.ackLevel=1;*gOps.lastArgs.ackBus=2;
    }};
    CHECK(power.wake(A830WakeTouch)==0 && power.votedLevel()==1 && power.votedBus()==2);
    gOps.during={};
    dcvs.park();power.setTarget(11,10);CHECK(power.targetLevel()==1);driveB();CHECK(dcvs.level()==1);
    // Board entry uses37/62, not the hard40/65 thresholds.
    for(unsigned ch=0;ch<2;++ch) {
        bootB();b=board(1);b.milli_c[ch]=ch?37000:62000;tickB(740,100000000,b);
        b.rounds=2;b.sample_us[0]+=5000000;b.sample_us[1]+=5000000;tickB(740,100000000,b);CHECK(!qual.ready());
        bootB();openB();b=board(100);b.milli_c[ch]=ch?40000:65000;tickB(740,100000000,b);
        CHECK(qual.reason()==A830QualBoardHot && power.qualificationLatched() && power.qualificationCap()==1);
    }
}
static void failuresB() {
    for(unsigned f=0;f<10;++f) {
        bootB();openB();auto b=board(100);auto s=gpu();
        if(f==0)b.valid=1;if(f==1)b.disabled=1;if(f==2)b.state=3;if(f==3)b.period_ms=0;
        if(f==4)b.age_ms[0]=10001;if(f==5)b.age_ms[1]=10001;if(f==6)b.sample_us[0]=0;
        if(f==7)b.milli_c[1]=-40001;if(f==8)b.milli_c[0]=125001;if(f==9)s.valid=0;
        gEnv.now+=100000000;qual.tick(gEnv.now,s,b,true);CHECK(qual.reason() && !recovery.pending());
    }
    // An absolute deadline cannot be extended by repeated healthy callbacks.
    bootB();openB();const uint64_t opened=qual.openedAt();
    while(gEnv.now-opened<602000000000ull)tickB();
    CHECK(qual.reason()==A830QualExpired && !qual.high() && !recovery.pending());

    bootB();openB();driveB(90);CHECK(dcvs.level()==7);
    gOps.fail["perfVote"]=kIOReturnTimeout;dcvs.forceQualificationVote();driveB();
    CHECK(qual.reason()==A830QualVote && power.qualificationLatched() && recovery.stats().recoveries==1 && !unsafe);
    CHECK(gOps.index("gate:1")<gOps.index("gmuForceOff") && gOps.index("gmuForceOff")<gOps.index("gmuStart"));
    CHECK(gOps.lastArgs.level==1 && gOps.lastArgs.bus==2 && !qual.arm());
    driveB(20);CHECK(dcvs.level()==3 && !dcvs.stats().votesStopped);
    tickB(850);CHECK(power.qualificationCap()==1);tickB(740);driveB(20);CHECK(dcvs.ceiling()==3);
    // A late successful vote while the independent guard already closed the gate cannot reopen high.
    bootB();openB();driveB(90);
    gOps.during=[](const std::string &n) {if(n=="perfVote")qual.fault(A830QualSensor,gEnv.now);};
    dcvs.forceQualificationVote();driveB();CHECK(power.qualificationLatched() && dcvs.ceiling()<=3);
    for(const char *fail:{"gmuForceOff","gmuStart","cpStart","secureResume"}) {
        bootB();openB();gOps.fail[fail]=kIOReturnIOError;qual.fault(A830QualVote,gEnv.now);
        CHECK(recovery.runPending()!=0 && recovery.lost());
        if(std::string(fail)=="gmuForceOff")CHECK(unsafe==1 && gOps.count("gmuStart")==0);
        else CHECK(recovery.safeOff());
    }
    bootB();openB();power.noteVoted(7,6);qual.fault(A830QualSensor,gEnv.now);gEnv.now+=5000000000ull;qual.tick(gEnv.now,gpu(),board(100),true);CHECK(unsafe==1);
}
/* gpu-nolatch (the private evidence notes + the owner's 12-01 directive: no sticky GPU locks, temperature
 * throttling with hysteresis is the only protection kept): EVERY latch reason releases after its cool-down dwell - the
 * hot reasons want the die strictly below 60 C and the exit's board source gone (the NTCs strictly under the 60/35 hold),
 * Sensor/Expired/Vote want only readings the live guard cannot immediately re-fault on; the release is gated on the low
 * transaction being confirmed and the recovery quiescent, needs 30 s of continuous cool rounds (one bad round restarts
 * it), and re-qualifies through the normal path (ladder restarted at 3, a fresh window, the permit re-opened the same
 * tick). A re-trip latches again from scratch (latchTrips counts the incidents). The lost GPU's revive (A830Recovery::
 * reviveTick, gpu-nolatch too) brings even a final loss back after its 60 s delay, and the qualification latch on top of
 * it releases through the same dwell. machdep.piano_gpu_limits' builder (A830Bind.h) names the limit, reason, since,
 * peak and next re-check. */
static unsigned gLatchNotes;
static void latchNoteB(void *,uint64_t nowNs,uint64_t firedNs,int32_t peakDeci,uint32_t trips,uint32_t reason) {
    ++gLatchNotes;CHECK(firedNs && nowNs>firedNs && peakDeci>=740 && trips>=1 && reason);
    CHECK(A830Qualification::reasonName(reason)!=nullptr);
}
static void coolB(unsigned n,int32_t msm=59999,int32_t quiet=34999) {
    for(unsigned i=0;i<n;++i) {
        auto b=board(uint32_t((gEnv.now+100000000)/5000000000ull)+1);
        b.milli_c[0]=msm;b.milli_c[1]=quiet;
        tickB(590,100000000,b);   // 59.0 C: under the 60 C release line (the 740 default is cool for the ladder, not for the dwell)
    }
}
static void limitsLineB() {
    char buf[320];
    A830LimitLineIn in;in.reason=A830QualGpuHot;in.bind.latched=true;in.bind.cap=3;in.capMhz=342;in.bind.voted=3;
    in.sinceUs=1000;in.peakDeci=850;in.rawDeci=590;in.boardDeci=45;in.recheckUs=31000;in.dwellUs=1000;in.trips=1;
    const size_t n=a830LimitLine(buf,sizeof buf,in);
    CHECK(n && n<sizeof buf);
    CHECK(strstr(buf,"limit=") && strstr(buf,"why=") && strstr(buf,"reason=gpuhot") && strstr(buf,"latched=1"));
    CHECK(strstr(buf,"cap=3") && strstr(buf,"cap_mhz=342") && strstr(buf,"voted=3"));
    CHECK(strstr(buf,"since_us=1000") && strstr(buf,"peak_dC=850") && strstr(buf,"raw_dC=590") && strstr(buf,"board_dC=45"));
    CHECK(strstr(buf,"recheck_us=31000") && strstr(buf,"dwell_us=1000") && strstr(buf,"trips=1"));
    A830LimitLineIn free0;free0.bind.cap=7;free0.bind.voted=7;free0.capMhz=607;free0.releasedUs=42000;
    a830LimitLine(buf,sizeof buf,free0);
    CHECK(strstr(buf,"reason=none") && strstr(buf,"latched=0") && strstr(buf,"cap_mhz=607") && strstr(buf,"released_us=42000"));
}
static void gpuhotRelease() {
    limitsLineB();
    // (1) heat -> latch (+ the low transaction) -> cool 30 s -> release -> the ladder re-qualifies -> re-heat -> latch again
    gLatchNotes=0;
    bootB();openB();driveB(10);qual.latchNote(latchNoteB,nullptr);
    tickB(850);
    CHECK(qual.reason()==A830QualGpuHot && power.qualificationLatched() && power.qualificationCap()==1 && !qual.high());
    CHECK(qual.latchTrips()==1);
    CHECK(!recovery.pending() && power.guardLimit()==1);
    driveB(299,590);   // 29.8 s below 60 C: the dwell is not done, the latch holds
    CHECK(power.qualificationLatched() && qual.reason()==A830QualGpuHot && dcvs.ceiling()==1);
    driveB(2,590);     // the dwell completes at 30.0 s; the release and the permit's re-open land on that tick
    CHECK(!power.qualificationLatched() && !qual.reason() && gLatchNotes==1 && qual.latchTrips()==1);
    CHECK(qual.high() && qual.openedAt() && qual.latchReleasedAt()<=gEnv.now);
    CHECK(qual.thermal().step==3 && dcvs.ceiling()==3);   // the ladder restarted at the floor
    driveB(120);
    CHECK(qual.thermal().step==7 && dcvs.level()==7 && dcvs.ceiling()==7);   // the ladder's own climb
    tickB(850);
    CHECK(qual.reason()==A830QualGpuHot && power.qualificationLatched() && qual.latchTrips()==2 && gLatchNotes==1);
    CHECK(recovery.runPending()==0);
    driveB(302,590);   // cool again: the second release, the second note, the permit back
    CHECK(!power.qualificationLatched() && !qual.reason() && gLatchNotes==2 && qual.high());
    // (2) flapping: a hot dip inside the dwell restarts it and cannot shorten the 30 s
    bootB();openB();driveB(10);qual.latchNote(latchNoteB,nullptr);   // bootB rebuilt the object: the note re-registers
    tickB(850);CHECK(qual.reason()==A830QualGpuHot && power.qualificationLatched() && qual.latchTrips()==1);
    CHECK(recovery.runPending()==0);
    driveB(295,590);   // 29.4 s in
    tickB(850);    // one hot round: the dwell restarts (no new fault: the incident is the same one)
    CHECK(power.qualificationLatched() && qual.reason()==A830QualGpuHot && qual.latchTrips()==1);
    driveB(299,590);CHECK(power.qualificationLatched());   // 29.8 s after the dip: no release
    driveB(2,590);CHECK(!power.qualificationLatched() && !qual.reason() && qual.latchTrips()==1 && gLatchNotes==3);
    // (3) the board exit releases on its own dwell (the NTCs strictly under the 60/35 hold) and latches again
    bootB();openB();driveB(10);qual.latchNote(latchNoteB,nullptr);   // bootB rebuilt the object: the note re-registers
    auto b=board(uint32_t((gEnv.now+100000000)/5000000000ull)+1);b.milli_c[0]=65000;tickB(740,100000000,b);   // the board clock stays on gEnv.now (a fixed round would run coolB's samples backwards)
    CHECK(qual.reason()==A830QualBoardHot && power.qualificationLatched() && power.qualificationCap()==1 && qual.latchTrips()==1);
    CHECK(recovery.runPending()==0);
    coolB(40,60000,35000);   // at the hold's release line, not under it: 4 s gone without dwell
    CHECK(power.qualificationLatched() && qual.reason()==A830QualBoardHot);
    coolB(306);              // 30.6 s under it: released
    CHECK(!power.qualificationLatched() && !qual.reason() && gLatchNotes==4 && qual.high());
    b=board(uint32_t((gEnv.now+100000000)/5000000000ull)+1);b.milli_c[0]=65000;tickB(740,100000000,b);
    CHECK(qual.reason()==A830QualBoardHot && power.qualificationLatched() && qual.latchTrips()==2);   // re-heat latches again
    // (4) Sensor releases: the low transaction holds the conservative cap while the readings are bad, the dwell runs
    // only on readings the guard cannot re-fault on, and a re-trip latches again
    bootB();openB();driveB(10);qual.latchNote(latchNoteB,nullptr);
    qual.fault(A830QualSensor,gEnv.now);
    CHECK(qual.reason()==A830QualSensor && power.qualificationLatched() && qual.latchTrips()==1);
    CHECK(!recovery.pending() && power.guardLimit());
    auto bad=gpu();bad.valid=254;
    for(unsigned i=0;i<31;++i) {gEnv.now+=100000000;qual.tick(gEnv.now,bad,board(uint32_t(gEnv.now/5000000000ull)+1),true);}
    CHECK(power.qualificationLatched() && qual.reason()==A830QualSensor && dcvs.ceiling()==1);   // 3.1 s of invalid: the conservative published cap, no dwell
    for(unsigned i=0;i<300;++i) {gEnv.now+=100000000;qual.tick(gEnv.now,bad,board(uint32_t(gEnv.now/5000000000ull)+1),true);}
    CHECK(power.qualificationLatched() && qual.reason()==A830QualSensor);   // persistently invalid: the cap stays, the guard keeps retrying
    driveB(299,590);
    CHECK(power.qualificationLatched() && qual.reason()==A830QualSensor);   // 29.8 s of valid cool: not yet
    driveB(2,590);
    CHECK(!power.qualificationLatched() && !qual.reason() && gLatchNotes==5 && qual.high());   // released, permit re-opened
    CHECK(qual.thermal().step==3);
    driveB(120);CHECK(qual.thermal().step==7 && dcvs.level()==7);   // the ladder's own climb
    qual.fault(A830QualSensor,gEnv.now);
    CHECK(qual.reason()==A830QualSensor && power.qualificationLatched() && qual.latchTrips()==2);   // re-trip latches again
    CHECK(recovery.runPending()==0);
    // (5) Expired releases: the soaked permit ends, the dwell runs, the armed permit re-opens with a fresh window
    bootB();openB();const uint64_t opened=qual.openedAt();
    while(gEnv.now-opened<602000000000ull)tickB();
    CHECK(qual.reason()==A830QualExpired && power.qualificationLatched());
    CHECK(!recovery.pending() && power.guardLimit());
    driveB(310,590);
    CHECK(!power.qualificationLatched() && !qual.reason() && qual.high() && qual.openedAt()>opened);   // a fresh window
    // (6) Vote releases: the unacknowledged vote's low transaction confirms, the dwell runs, the ladder climbs again
    bootB();openB();driveB(90);qual.latchNote(latchNoteB,nullptr);
    gOps.fail["perfVote"]=kIOReturnTimeout;dcvs.forceQualificationVote();driveB();
    CHECK(qual.reason()==A830QualVote && power.qualificationLatched() && qual.latchTrips()==1);
    gOps.fail.erase("perfVote");
    CHECK(recovery.qualificationSafeLow());   // the low transaction confirmed inside the vote path's runPending
    driveB(310,590);
    CHECK(!power.qualificationLatched() && !qual.reason() && qual.high());
    driveB(120);CHECK(dcvs.level()==7);   // the ladder's own climb back
    // (7) even the lost GPU revives (gpu-nolatch: the hang guard's cap is no longer final), and the qualification latch
    // the strict loss left on top releases through the same dwell
    bootB();openB();driveB(10);qual.latchNote(latchNoteB,nullptr);
    recovery.declareLost(A830FaultGmu,0,kIOReturnTimeout);
    CHECK(recovery.lost() && recovery.stats().revives==0);
    CHECK(!recovery.reviveTick(gEnv.now));   // the delay gates: nothing before 60 s of loss
    CHECK(!recovery.reviveTick(gEnv.now+A830Recovery::ReviveDelayNs-1));
    driveB(605,590);   // crosses the delay: the service tick revives, the restart runs, the guard ticks on
    CHECK(!recovery.lost() && recovery.stats().revives==1 && recovery.stats().recoveries>=1);
    CHECK(qual.reason()==A830QualVote && power.qualificationLatched() && recovery.qualificationSafeLow());   // the strict loss's latch, now named
    driveB(310,590);
    CHECK(!power.qualificationLatched() && !qual.reason() && qual.high());   // the full round trip: lost -> revived -> unlatched -> permit back
    driveB(120);CHECK(dcvs.level()==7);
}
/* gpu-lease-resume (2026-11-30 c14-sleep-latch): a system sleep must not trip the qualification's one-way latch. The 250 ms
 * guard lease measures guard-thread liveness while the system RUNS: the GPU resume refreshes the heartbeat and the guard lease
 * before the gate opens (so no DCVS/wake/HFI path judges them stale), the permit window extends by the suspended duration, the
 * thermal rounds' timestamps shift, and a guard that stalls beyond the lease AFTER the wake still faults. */
#ifdef ADRENO830_MACOS
static void leaseAcrossSuspend() {
    A830PowerState::SuspendInfo info{};uint32_t wakeUs=0;
    // (1) permit open -> ticks -> suspend 30 s with no ticks -> resume -> a DCVS checkLease right after the resume: no fault, permit high
    bootB();openB();driveB(10);
    CHECK(qual.high() && !qual.reason() && !power.qualificationLatched());
    const uint64_t shutAt=gEnv.now;
    CHECK(power.suspend(1000000,&info)==kIOReturnSuccess && info.alreadyAsleep==false);
    gEnv.now+=30000000000ull;   // 30 s asleep: the guard cannot tick
    CHECK(power.resume(false,&wakeUs)==kIOReturnSuccess);   // the gate open (piano-gpu-suspend-wake=0): the clock did not move
    CHECK(qual.high() && !qual.reason() && !power.qualificationLatched());
    CHECK(qual.resumeRefreshes()==1 && qual.lastResumeAsleepNs()==gEnv.now-shutAt);
    lease(nullptr,gEnv.now);   // the DCVS service's checkLease, first thing after the resume
    CHECK(qual.high() && !qual.reason() && !power.qualificationLatched());
    uint8_t l=7,bus=6;power.limitQualification(l,bus);   // a capped vote on the republished lease cannot latch either
    CHECK(!qual.reason() && !power.qualificationLatched() && l<=7);
    // (2) after the resume, a stall beyond the lease still faults Sensor as before - through checkLease and through a tick
    gEnv.now+=251000000;
    qual.checkLease(gEnv.now);
    CHECK(qual.reason()==A830QualSensor && !qual.high() && power.qualificationLatched());
    bootB();openB();driveB(10);
    CHECK(power.suspend(1000000,&info)==kIOReturnSuccess);
    gEnv.now+=30000000000ull;
    CHECK(power.resume(true,&wakeUs)==kIOReturnSuccess);
    gEnv.now+=251000000;tickB();
    CHECK(qual.reason()==A830QualSensor && !qual.high() && power.qualificationLatched());
    // (3) after the resume an invalid sensor faults at once
    bootB();openB();driveB(10);
    CHECK(power.suspend(1000000,&info)==kIOReturnSuccess);
    gEnv.now+=30000000000ull;
    CHECK(power.resume(true,&wakeUs)==kIOReturnSuccess);
    CHECK(!qual.reason());
    auto bad=gpu();bad.valid=254;
    qual.tick(gEnv.now+100000000,bad,board(4),true);   // within the lease of the refreshed heartbeat: the invalid sensor exits
    CHECK(qual.reason()==A830QualSensor && !qual.high() && power.qualificationLatched());
    // (4) a 625 s residency window: suspend time does not count toward expiry, run time does
    bootB(true);openB();
    const uint64_t opened=qual.openedAt();
    driveB(3000);   // 300 s of run time under the open permit
    CHECK(qual.high() && !qual.reason());
    const uint64_t shut2=gEnv.now;
    CHECK(power.suspend(1000000,&info)==kIOReturnSuccess);
    gEnv.now+=1800000000000ull;   // 30 min asleep: without the refresh this alone would fault the window
    CHECK(power.resume(false,&wakeUs)==kIOReturnSuccess);   // gate open, the clock did not move: exact arithmetic below
    CHECK(qual.high() && !qual.reason());
    CHECK(qual.openedAt()==opened+(gEnv.now-shut2));   // the window extended by exactly the gate's shut duration
    CHECK(qual.resumeRefreshes()==1);
    driveB(10);CHECK(qual.high() && !qual.reason());   // only ~300 s of RUN time used of the 625 s
    while(gEnv.now-qual.openedAt()<625000000000ull)driveB();
    CHECK(qual.reason()==A830QualExpired && !qual.high() && power.qualificationLatched());   // run time expires it as before
}
/* LEASE-FIX2 (2026-11-30 c16t2): the daily line has no GPU suspend gate (piano-gpu-suspend absent), so fix 1's GPU resume refresh
 * never ran and the first post-wake checkLease read the stale heartbeat as a dead guard (qual607 7 -> 1035, frametime 19.66 Hz).
 * PianoA830 now joins the power tree whatever piano-gpu-suspend says: setPowerState(kOff) marks the system sleep (systemSleep),
 * setPowerState(kOn) refreshes the guard (systemWake, the resumeAfter hook) before the marker clears. The marker covers staleness,
 * expiry and the capped vote's lease exactly like a shut gate; with the gate too, the gate's own refresh consumes the sleep. */
static void leaseAcrossSystemSleep() {
    A830PowerState::SuspendInfo info{};uint32_t wakeUs=0;
    // (1) the daily case, no gate: permit open -> mark -> 30 s no ticks -> a DCVS checkLease and a tick BEFORE the wake: no fault;
    // the wake refreshes (one refresh, the marker's full duration), and everything after it sees a fresh heartbeat
    bootB();openB();driveB(10);
    CHECK(qual.high() && !qual.reason() && !power.qualificationLatched());
    const uint64_t sleptAt=gEnv.now;
    power.systemSleep();   // the board's kOff (PianoA830::setPowerState, before anything else)
    gEnv.now+=30000000000ull;
    lease(nullptr,gEnv.now);   // the DCVS service's checkLease, thawed before the board's kOn ran
    tickB();                   // the guard tick, same window: waits at its raw exit
    CHECK(qual.high() && !qual.reason() && !power.qualificationLatched());
    power.systemWake();        // the board's kOn: the refresh first, then the marker clears
    CHECK(qual.high() && !qual.reason() && !power.qualificationLatched());
    CHECK(qual.resumeRefreshes()==1 && qual.lastResumeAsleepNs()==gEnv.now-sleptAt);
    lease(nullptr,gEnv.now);   // the first check after the refresh
    CHECK(qual.high() && !qual.reason() && !power.qualificationLatched());
    uint8_t l=7,bus=6;power.limitQualification(l,bus);   // a capped vote against the republished lease cannot latch either
    CHECK(!qual.reason() && !power.qualificationLatched() && l<=7);
    // (2) the race window: checks at increasing now between the mark and the wake all decline; after the wake a stall beyond the
    // lease of RUN time still faults Sensor - the latch stays real
    bootB();openB();driveB(10);
    power.systemSleep();
    gEnv.now+=30000000000ull;
    qual.checkLease(gEnv.now);qual.checkLease(gEnv.now+250000000);qual.checkLease(gEnv.now+2500000000ull);
    CHECK(qual.high() && !qual.reason() && !power.qualificationLatched());
    power.systemWake();
    CHECK(qual.high() && !qual.reason() && qual.resumeRefreshes()==1);
    gEnv.now+=251000000;
    qual.checkLease(gEnv.now);
    CHECK(qual.reason()==A830QualSensor && !qual.high() && power.qualificationLatched());
    // (3) a 625 s residency window: 30 min asleep does not count toward expiry (extended by exactly the asleep duration), run time does
    bootB(true);openB();
    const uint64_t opened=qual.openedAt();
    driveB(3000);   // 300 s of run time under the open permit
    CHECK(qual.high() && !qual.reason());
    const uint64_t slept2=gEnv.now;
    power.systemSleep();
    gEnv.now+=1800000000000ull;
    power.systemWake();
    CHECK(qual.high() && !qual.reason());
    CHECK(qual.openedAt()==opened+(gEnv.now-slept2));   // the window extended by exactly the asleep duration
    CHECK(qual.resumeRefreshes()==1);
    driveB(10);
    CHECK(qual.high() && !qual.reason());
    while(gEnv.now-qual.openedAt()<625000000000ull)driveB();
    CHECK(qual.reason()==A830QualExpired && !qual.high() && power.qualificationLatched());
    // (4) gate coexistence (the l2s2 line): the board marks at kOff before the gate shuts, the gate's own refresh (resume()) consumes
    // the sleep, the marker adds nothing: one refresh per sleep, one "qual: resume after" line, the marker still covers the wake route
    bootB(true);openB();
    const uint64_t opened3=qual.openedAt();
    driveB(3000);CHECK(qual.high() && !qual.reason());
    power.systemSleep();   // PianoA830's kOff, before suspendGpu() runs
    const uint64_t shut3=gEnv.now;
    CHECK(power.suspend(1000000,&info)==kIOReturnSuccess);   // the gate shuts a moment later
    gEnv.now+=1800000000000ull;   // 30 min asleep
    CHECK(power.resume(false,&wakeUs)==kIOReturnSuccess);   // the gate's refresh, before the gate opens
    CHECK(qual.resumeRefreshes()==1 && qual.lastResumeAsleepNs()==gEnv.now-shut3);   // the gate's window, exactly once
    CHECK(power.systemSleeping());   // the marker still set: the wake route's checks between the gate open and the board's kOn decline
    lease(nullptr,gEnv.now);
    CHECK(qual.high() && !qual.reason());
    power.systemWake();              // the board's kOn: the marker clears; its pass heals nothing (the gate consumed the sleep)
    CHECK(!power.systemSleeping());
    CHECK(qual.resumeRefreshes()==1);   // one refresh per sleep, one "qual: resume after" line
    CHECK(qual.openedAt()==opened3+(gEnv.now-shut3));
    lease(nullptr,gEnv.now);
    CHECK(qual.high() && !qual.reason() && !power.qualificationLatched());
    // (5) gpu-lease3 (private evidence notes): the tablet sequence. PianoThermal parks across the sleep, so its
    // board record is still the pre-sleep round at the guard's first post-wake tick (valid=0, the age counting the sleep,
    // 32417 ms observed on c17t-2315, which latched Sensor on exactly that). With the grace: no latch, the permit stays high,
    // the ceiling is the reversible published cap (1), and PianoThermal's first fresh round hands the verdict back to the contract.
    bootB();openB();driveB(10);
    CHECK(qual.high() && !qual.reason() && !power.qualificationLatched());
    power.systemSleep();
    gEnv.now+=30000000000ull;
    power.systemWake();
    CHECK(qual.resumeRefreshes()==1 && qual.lastResumeAsleepNs()==30000000000ull);
    auto stale=board(uint32_t(gEnv.now/5000000000ull)+1);
    stale.valid=0;stale.age_ms[0]=stale.age_ms[1]=32417;   // the pre-sleep round, the age clock never stopped
    tickB(740,100000000,stale);                            // the guard's first post-wake tick (+13 ms on the tablet)
    CHECK(qual.high() && !qual.reason() && !power.qualificationLatched());
    CHECK(!qual.thermal().healthy && power.qualificationCap()==1);   // the published cap's reversible drop, not the latch's
    tickB(740,100000000,stale);
    CHECK(qual.high() && !qual.reason() && !power.qualificationLatched());
    tickB();   // PianoThermal's first fresh post-wake round
    CHECK(qual.thermal().healthy && qual.high() && !qual.reason() && !power.qualificationLatched());
    // (6) gpu-lease3: the bound stays real. The same wake with a board record that never goes fresh: the grace suppresses only
    // the Sensor fault inside 15 s, and the tick past the bound latches exactly as before (reason 4, sticky).
    bootB();openB();driveB(10);
    power.systemSleep();
    gEnv.now+=30000000000ull;
    power.systemWake();
    auto dead=board(uint32_t(gEnv.now/5000000000ull)+1);
    dead.valid=0;dead.age_ms[0]=dead.age_ms[1]=32417;
    for(unsigned i=0;i<149;++i) {gEnv.now+=100000000;qual.tick(gEnv.now,gpu(),dead,true);}   // ticks to 14.9 s after the wake, inside the bound
    CHECK(qual.high() && !qual.reason() && !power.qualificationLatched());
    gEnv.now+=100000000;qual.tick(gEnv.now,gpu(),dead,true);   // the bound expired: the dead poller latches
    CHECK(qual.reason()==A830QualSensor && !qual.high() && power.qualificationLatched());
}
#endif   /* ADRENO830_MACOS */
#ifndef A830_R3B_ENTRY
#define A830_R3B_ENTRY main
#endif
int A830_R3B_ENTRY() {
    bootB();openB();qual.thermal().legacyBoardFreshness=true;
    auto slow=board(10);slow.period_ms=10000;
    tickB(450,100000000,slow);
    CHECK(qual.reason()==A830QualSensor && !power.qualificationBlocked());
    pureBoundaries();topLevels();androidProfile();dockedProfile();envelopeProfile();bindNames();stepsAndBoard();failuresB();gpuhotRelease();residencyBudget();
#ifdef ADRENO830_MACOS
    leaseAcrossSuspend();
    leaseAcrossSystemSleep();
#endif
    std::printf("PASS: R3b real policy/DCVS/power/recovery boundaries, thermal/board dwell, stale250/251, strict off/low M9/late ACK, independent105 halt, external/boost/wake/park, lease across suspend and across the board's sleep marker, the post-wake board grace and its 15 s bound, gpu-nolatch: every latch reason's 30 s cool-down release (re-latch, dwell restarts, the limits line) and the lost GPU's revive (%u checks)\n",gChecks);
    return 0;
}
