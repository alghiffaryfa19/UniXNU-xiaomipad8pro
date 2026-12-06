/* SPDX-License-Identifier: MIT */
/* gpu-thermal-latch (2026-12-06, pad1 round 5: the desktop composed at 26-28 Hz with the GPU at 160 MHz after ~5 h of uptime;
 * a reboot gave 101.5 Hz). The R3b daily guard - the path the daily preset (piano-gpu-r3b=1, piano-gpu-daily=1) runs - treated a
 * single gpuss zone that stopped reporting VALID as "the GPU sensors are unhealthy": hard cap level 1 (160 MHz) every round and,
 * with the permit open, a Sensor latch that only healthy (all eight VALID) readings release - so for the rest of the boot.
 * Replayed here exactly as Adreno830Start.cpp's qualificationThread runs it (read the eight sensors, Sm8750TsensZonesFilter,
 * A830Qualification::sample, ::tick, then the DCVS service tick, whose R3b sampleThermal only takes the guard's snapshot):
 *  1. the old rule, raw samples: one zone dead while the others read 40-50 C latches Sensor and holds 160 MHz for 10 minutes;
 *  2. the filter: the same trace never caps at 160 MHz, not inside the 2 s staleness bound (the zone's last value is held) and
 *     not after it (the zone is excluded); the GPU stays at its top under load for 60 minutes; the episode is counted;
 *  3. a real hot reading on a live zone (85 C, the R3b-607 guard exit) still latches at 160 MHz with the dead zone excluded, and
 *     the latch releases after the 30 s dwell below 60 C;
 *  4. a zone that vanished hot is held while the live zones read hot, and dropped once they cool;
 *  5. fewer than 4 live zones, or no zone at all, is still "no usable reading": 160 MHz (and the Sensor latch);
 *  6. a zone that comes back is counted as a recovery and joins again.
 * host-test: A830Dcvs.cpp A830PowerState.cpp A830Recovery.cpp platform/sm8750/Sm8750Tsens.c */
#define main qualificationMain
#include "test_a830qualification.cpp"
#undef main

static uint32_t gZoneStatus[9];   /* TM_Sn_STATUS per sensor n = 1..8 */
static uint32_t zoneRead(void *,uint32_t offset)
{
    const uint32_t n=(offset-Sm8750TsensStatusBase)/Sm8750TsensStatusStride;
    return n>=1 && n<=8?gZoneStatus[n]:0;
}
static Sm8750TsensIo zoneIo={nullptr,zoneRead};
static void zonesAt(int deci) {for(unsigned n=1;n<=8;++n)gZoneStatus[n]=Sm8750TsensValidBit|(uint32_t(deci-int(n)*10)&0xfffu);}
static void zoneDead(unsigned n) {gZoneStatus[n]&=~uint32_t(Sm8750TsensValidBit);}
static void zoneAt(unsigned n,int deci) {gZoneStatus[n]=Sm8750TsensValidBit|(uint32_t(deci)&0xfffu);}

static Sm8750TsensZones gGuard;
static bool gFilter=true;
static uint64_t snapshotZ(void *) {return qual.thermalSnapshot();}
static void voteFaultZ(void *,uint8_t,uint8_t,IOReturn) {qual.fault(A830QualVote,gEnv.now);if(qual.isDaily())recovery.report(A830FaultHfi,0);}
static void bootZ() {
    A830RecoveryOps ops=gRecoveryOps;
    ops.qualificationLowVote=[](void *,bool drop) {return gOps.hit(drop?"dropLow":"confirmLow");};
    ops.qualificationQuiesce=[](void *) {return gOps.hit("strictQuiesce");};
    ops.qualificationGxOff=[](void *) {return true;};
    dcvs=A830Dcvs{};boot(ops);qual=A830Qualification{};qual.init(&power,&recovery,true,halt,false);qual.daily();
    A830DcvsConfig c;c.qualification607=true;c.qualificationR3b=true;c.maxLevel=7;c.maxMhz=607;c.maxGiven=true;
    c.initialLevel=1;c.initialBus=2;A830DcvsOps o=gDcvsOps;
    o.qualificationFault=voteFaultZ;o.qualificationService=lease;o.qualificationSample=sample;o.qualificationThermal=snapshotZ;
    CHECK(dcvs.init(c,kTable,gIo,gPowerEnv,o,&power,&recovery,&zoneIo)==0);CHECK(dcvs.start()==0);
    Sm8750TsensZonesInit(&gGuard);zonesAt(500);
}
/* One 100 ms guard round as qualificationThread runs it, then one DCVS window (busy or idle). */
static void round(bool busy=true) {
    gEnv.now+=100000000ull;
    Sm8750TsensSample raw={},z={};Sm8750TsensReadGpu(&zoneIo,&raw);
    if(gFilter)Sm8750TsensZonesFilter(&gGuard,gEnv.now,&raw,&z);else z=raw;
    qual.sample(gEnv.now,z,A830ExitContext::Guard);
    qual.tick(gEnv.now,z,board(uint32_t(gEnv.now/5000000000ull)+1),true);
    if(busy) {gHw.busyTicks+=A830_XO_HZ/10;dcvs.noteSubmit();}
    dcvs.serviceTick(gEnv.now);
}
static void openDaily() {
    for(unsigned i=0;i<200 && !qual.high();++i)round(false);
    CHECK(qual.high());
    for(unsigned i=0;i<100;++i)round();
    CHECK(dcvs.level()==7 && !qual.reason());
}
static unsigned checks;
#define EXPECT(cond) do {++checks;CHECK(cond);} while(0)

int main() {
    /* 1. the old rule (raw samples): zone 5 dead, zones at 40-50 C -> Sensor latch, 160 MHz for 10 minutes */
    gFilter=false;bootZ();openDaily();
    zoneDead(5);round();
    EXPECT(qual.reason()==A830QualSensor && power.qualificationLatched());
    unsigned at160=0;
    for(unsigned i=0;i<6000;++i) {round();at160+=dcvs.level()==1;}
    EXPECT(at160==6000 && power.qualificationLatched() && qual.reason()==A830QualSensor);
    /* 2. the filter: the same trace never reaches the 160 MHz cap, inside or past the 2 s bound; 60 minutes at the top */
    gFilter=true;bootZ();openDaily();
    zoneDead(5);
    unsigned capped=0,top=0;
    for(unsigned i=0;i<36000;++i) {
        round();
        capped+=power.qualificationCap()==1 || dcvs.level()==1;
        top+=dcvs.level()==7;
        if(i==10) EXPECT(!(gGuard.excluded&0x10) && (gGuard.missing&0x10));   // 1 s: still held at its last value
        if(i==30) EXPECT(gGuard.excluded==0x10);                                // 3 s: past the bound, "no data"
    }
    EXPECT(capped==0 && top>=35990);
    EXPECT(!qual.reason() && !power.qualificationLatched() && qual.latchTrips()==0 && qual.high());
    EXPECT(gGuard.episodes==1 && gGuard.exclusions==1 && gGuard.recoveries==0 && gGuard.held_rounds>=19);
    /* 3. a real hot reading on a live zone still latches (85 C: the R3b-607 guard exit) with zone 5 excluded */
    zoneAt(3,860);round();
    EXPECT(qual.reason()==A830QualGpuHot && power.qualificationLatched() && power.qualificationCap()==1);
    for(unsigned i=0;i<50;++i)round();
    EXPECT(dcvs.level()==1);
    zoneAt(3,650);   // 65 C: below the exit, above the 60 C release line - still latched
    for(unsigned i=0;i<400;++i)round();
    EXPECT(power.qualificationLatched() && dcvs.level()==1);
    zonesAt(550);zoneDead(5);   // below 60 C on every live zone: released after the 30 s dwell, the dead zone stays excluded
    for(unsigned i=0;i<305;++i)round();
    EXPECT(!power.qualificationLatched() && !qual.reason() && gGuard.excluded==0x10);
    for(unsigned i=0;i<150;++i)round();
    EXPECT(dcvs.level()==7);
    /* 4. a zone that vanishes hot is held while the live zones read hot (here at 82 C: the soft ladder steps down), and dropped
     * once they cool */
    bootZ();openDaily();
    zonesAt(840);round();
    zoneDead(2);
    for(unsigned i=0;i<100;++i)round();   // 10 s: far past the bound, the GPU still hot
    EXPECT(!(gGuard.excluded&0x2) && (gGuard.missing&0x2) && !power.qualificationLatched());
    {Sm8750TsensSample raw={},z={};Sm8750TsensReadGpu(&zoneIo,&raw);Sm8750TsensZones probe=gGuard;
     Sm8750TsensZonesFilter(&probe,gEnv.now+1,&raw,&z);EXPECT((z.valid&0x2) && z.deci[1]==820 && Sm8750TsensZonesUsable(&z));}
    zonesAt(500);zoneDead(2);round();
    EXPECT(gGuard.excluded==0x2);
    /* 6. the zone comes back: a recovery, no longer excluded */
    zonesAt(500);round();
    EXPECT(gGuard.excluded==0 && gGuard.missing==0 && gGuard.recoveries==1);
    for(unsigned i=0;i<100;++i)round();
    EXPECT(dcvs.level()==7 && !qual.reason());
    /* 5. fewer than 4 live zones: still no usable reading -> Sensor latch, 160 MHz while it lasts; back after the dwell */
    for(unsigned n=1;n<=5;++n)zoneDead(n);
    for(unsigned i=0;i<100;++i)round();
    EXPECT(gGuard.excluded==0x1f && qual.reason()==A830QualSensor && dcvs.level()==1);
    zonesAt(500);
    for(unsigned i=0;i<305;++i)round();
    EXPECT(!power.qualificationLatched() && !qual.reason());
    /* no zone at all: the old immediate rule (nothing held) */
    for(unsigned i=0;i<150;++i)round();
    EXPECT(dcvs.level()==7);
    for(unsigned n=1;n<=8;++n)zoneDead(n);
    round();
    EXPECT(qual.reason()==A830QualSensor && power.qualificationCap()==1);
    /* review P0: 5 zones die while the GPU is warm (84 C): their held values must not satisfy the quorum - with 3 live zones the
     * guard is unhealthy (Sensor latch, 160 MHz) even past the bound, where the hot values stay held for the temperature checks */
    bootZ();openDaily();
    zonesAt(840);round();
    for(unsigned n=1;n<=5;++n)zoneDead(n);
    for(unsigned i=0;i<100;++i)round();
    EXPECT(gGuard.excluded==0 && (gGuard.missing&0x1f)==0x1f);   // held (hot), not excluded
    EXPECT(qual.reason()==A830QualSensor && power.qualificationLatched() && dcvs.level()==1);
    {Sm8750TsensSample raw={},z={};Sm8750TsensReadGpu(&zoneIo,&raw);Sm8750TsensZones probe=gGuard;
     Sm8750TsensZonesFilter(&probe,gEnv.now+1,&raw,&z);EXPECT(z.valid==0xff && z.held==0x1f && !Sm8750TsensZonesUsable(&z));}
    /* review P1: a zone lost hot (84 C) is excluded once the live zones cool; when they warm to 65 C later it must NOT come back
     * with its stale 84 C (the soft ladder at 80 C would step down on a dead value) */
    bootZ();openDaily();
    zonesAt(840);round();zoneDead(2);round();
    zonesAt(500);zoneDead(2);
    for(unsigned i=0;i<30;++i)round();
    EXPECT(gGuard.excluded==0x2);
    zonesAt(700);zoneDead(2);
    for(unsigned i=0;i<100;++i)round();
    {Sm8750TsensSample raw={},z={};Sm8750TsensReadGpu(&zoneIo,&raw);Sm8750TsensZones probe=gGuard;
     Sm8750TsensZonesFilter(&probe,gEnv.now+1,&raw,&z);EXPECT(gGuard.excluded==0x2 && !(z.valid&0x2) && z.max_deci<840);}
    EXPECT(qual.thermal().raw<800 && !qual.reason());
    /* a zone that never read since boot: pending (held at 160 MHz) for the bound only, then excluded */
    bootZ();zoneDead(7);
    for(unsigned i=0;i<15;++i)round(false);
    EXPECT(!qual.high() && (qual.thermalSnapshot()&255)==1);
    openDaily();
    EXPECT(gGuard.excluded==0x40);
    std::printf("PASS: gpu-thermal-latch: one dead gpuss zone latched the R3b daily guard at 160 MHz for 10 min on raw samples; "
                "per-zone filter: no 160 MHz over 60 min (held 2 s, then excluded), 85 C still latches and releases below 60 C, "
                "a zone lost hot held while the GPU reads hot, quorum 4 LIVE zones (held values never count), an excluded zone never returns with a stale value, all-lost holds 160 MHz, recovery counted (%u checks)\n",
                checks);
    return 0;
}
