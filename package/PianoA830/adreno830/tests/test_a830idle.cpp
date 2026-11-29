/* SPDX-License-Identifier: MIT */
/* host-test: A830Dcvs.cpp A830PowerState.cpp A830Recovery.cpp platform/sm8750/Sm8750Tsens.c
 * UniXNU-piano: the GPU's idle policy (A830Idle.h, piano-gpu-idle). Both passes: the display scanout's DDR floor on piano's bus
 * table, the idle votes' state machine (down after the quiet time, up at the next submission or when the GPU is not quiet, a failure
 * ends them), which transitions get a line. ADRENO830_MACOS pass: the DCVS without its wake boost keeps an isolated frame, the login
 * screen's frames and a light 120 Hz desktop at the floor, its idle window stretches to 250 ms and the first submission still wakes the
 * service thread (16 ms windows again), the idle tick hook sees quiet and the newest submission, and a failed P1 slumber (entry or wake)
 * ends P1 for the boot. The idle rails' TCS: test_sm8750_rpmh. */
#include "A830PowerFakes.h"
#include "A830Idle.h"
#include "Sm8750GpuLevels.h"   /* gpu-votes-follow: the vote table per OPP of every bin */
#include <cstdio>

static void testScanoutLevel()
{
    uint32_t scanout=0;
    /* 3200x2136 x 4 bytes x 120 Hz = 3.28 GB/s; twice that is 6.56 GB/s: level 5 (6.67). */
    CHECK(A830IdleScanoutLevel(kDdr,12,3200,2136,4,120,2000,&scanout)==5 && scanout==3280896);
    CHECK(A830IdleScanoutLevel(kDdr,12,3200,2136,4,120,1000,nullptr)==3);        /* 5.29 GB/s holds the rate itself */
    CHECK(A830IdleScanoutLevel(kDdr,12,3200,2136,4,60,2000,nullptr)==3);         /* 60 Hz: 3.28 GB/s doubled */
    CHECK(A830IdleScanoutLevel(kDdr,12,7680,4320,4,120,2000,nullptr)==11);       /* more than the table: its top */
    CHECK(A830IdleScanoutLevel(nullptr,0,3200,2136,4,120,2000,nullptr)==0);
}

static void testVotes()
{
    constexpr uint64_t Ms=1000000;
    A830IdleVotes v;
    uint64_t next=0;
    const uint64_t t0=100*Ms;
    CHECK(v.step(t0+500*Ms,true,t0,1000,&next)==A830IdleKeep && next==t0+1000*Ms);
    CHECK(v.step(t0+999*Ms,false,t0,1000,&next)==A830IdleKeep && next==0);      /* work in flight: no deadline, no change */
    CHECK(v.step(t0,true,t0+5,1000,&next)==A830IdleKeep && next==t0+5+1000*Ms); /* stamped after now was read */
    CHECK(v.step(t0+1000*Ms,true,t0,1000,&next)==A830IdleDown);
    v.done(A830IdleDown,true,t0+1000*Ms,t0);
    CHECK(v.down && v.downs==1);
    CHECK(v.step(t0+60000*Ms,true,t0,1000,&next)==A830IdleKeep && next==0);     /* still quiet: held */
    CHECK(v.step(t0+60001*Ms,true,t0+60000*Ms,1000,&next)==A830IdleUp);         /* a submission */
    v.done(A830IdleUp,true,t0+60001*Ms,t0+60000*Ms);
    CHECK(!v.down && v.ups==1);
    CHECK(v.step(t0+61001*Ms,true,t0+60000*Ms,1000,&next)==A830IdleDown);
    v.done(A830IdleDown,true,t0+61001*Ms,t0+60000*Ms);
    CHECK(v.step(t0+61002*Ms,false,t0+60000*Ms,1000,&next)==A830IdleUp);        /* not quiet (a recovery): up */
    v.done(A830IdleUp,false,t0+61002*Ms,t0+60000*Ms);
    CHECK(v.blocked && v.down && v.failures==1);
    CHECK(v.step(t0+61003*Ms,true,t0+61003*Ms,1000,&next)==A830IdleUp);          /* recorded down: Up is tried again on activity */
    v.done(A830IdleUp,true,t0+61003*Ms,t0+61003*Ms);
    CHECK(!v.down && v.step(t0+90000*Ms,true,t0+61003*Ms,1000,&next)==A830IdleKeep);   /* blocked: never down again */
    A830IdleVotes w;
    CHECK(w.step(t0+1000*Ms,true,t0,1000,&next)==A830IdleDown);
    w.done(A830IdleDown,false,t0+1000*Ms,t0);
    CHECK(w.blocked && !w.down && w.step(t0+5000*Ms,true,t0,1000,&next)==A830IdleKeep);
    unsigned logged=0;
    for(uint32_t n=0;n<=1000;++n)logged+=A830IdleLogged(n)?1:0;
    CHECK(logged==8+3 && A830IdleLogged(10) && !A830IdleLogged(9) && !A830IdleLogged(0));   /* 1..8, 10, 100, 1000 */
}

/* gpu-votes-follow (A830Idle.h): the followed host votes for every GPU level of every bin of the PKX110 tree, with the display's floor
 * (level 5), the boot vote S5 left (level 11), the idle rails NOM_L1 (0x140) and no CPU input: never under what the level itself asks
 * (its bus-min, the MX its GX corner depends on), never above the boot vote; the table is printed for the record. Then the CPU step, an
 * asleep GPU, a lower top, kept rails. */
static uint32_t gFollowRows;
static void testFollowTable()
{
    const uint8_t floorLevel=5,top=11;const uint32_t nomL1=0x140;
    for(unsigned b=0;b<Sm8750DtGpuBinCount;++b) {
        const Sm8750GpuBin &bin=Sm8750DtGpuBins[b];
        for(unsigned i=0;i<bin.count;++i) {
            const Sm8750GpuLevel &l=bin.levels[i];
            const A830FollowNeed n=A830FollowNeedOf(uint8_t(i+1),l.vlvl,l.bus_min,floorLevel,top,nomL1,0,2400);
            /* no undervote: the DDR at least the level's bus-min and the display's floor; the host MX (NOM_L1 unless at the top) at
             * least the GX corner: below or at NOM_L1 the idle rails cover it, above it the rails are the top */
            CHECK(n.ddrLevel>=l.bus_min && n.ddrLevel>=floorLevel && n.ddrLevel<=top);
            CHECK(n.railsTop==(l.vlvl>nomL1));
            CHECK(n.railsTop || l.vlvl<=nomL1);
            CHECK(n.reason==(l.bus_min>floorLevel?A830FollowGpu:A830FollowDisplay));
            /* nothing above what is needed: the DDR exactly the higher of the two */
            CHECK(n.ddrLevel==(l.bus_min>floorLevel?l.bus_min:floorLevel));
            if(b==2)std::printf("  follow bin2 GMU level %2u %4u MHz GX %#5x bus-min %2u -> DDR level %2u (%5u MB/s), CX/MX %s\n",i+1,
                                l.khz/1000,l.vlvl,l.bus_min,n.ddrLevel,kDdr[n.ddrLevel]/1000,n.railsTop?"top":"NOM_L1 0x140");
            ++gFollowRows;
        }
    }
    /* The named points of the brief, bin 2 (1100 MHz, the daily line's ceiling): 832 MHz -> NOM_L1 and level 7, not the top */
    const Sm8750GpuLevel *l=Sm8750DtGpuBin2Levels;
    auto need=[&](unsigned index,uint32_t cpu=0,uint32_t step=2400,uint8_t topLevel=11) {
        return A830FollowNeedOf(uint8_t(index+1),l[index].vlvl,l[index].bus_min,5,topLevel,0x140,cpu,step);
    };
    CHECK(l[9].khz==832000 && need(9).ddrLevel==7 && !need(9).railsTop);
    CHECK(l[6].khz==607000 && need(6).ddrLevel==5 && !need(6).railsTop && need(6).reason==A830FollowDisplay);
    CHECK(l[8].khz==734000 && need(8).ddrLevel==6);
    CHECK(l[11].khz==967000 && need(11).ddrLevel==11 && !need(11).railsTop);   /* GX 0x140 = NOM_L1: the idle rails reach it */
    CHECK(l[12].khz==1050000 && need(12).ddrLevel==11 && need(12).railsTop);   /* GX 0x1a0: the top */
    CHECK(l[13].khz==1100000 && need(13).railsTop);
    /* The CPU step: below the threshold nothing; at it level 8 (above the GPU's 7); 800 MHz above it the top; 0 = no CPU input */
    CHECK(need(9,2399).ddrLevel==7 && need(9,2399).reason==A830FollowGpu);
    CHECK(need(9,2400).ddrLevel==8 && need(9,2400).reason==A830FollowCpu);
    CHECK(need(1,2400).ddrLevel==8 && !need(1,2400).railsTop);
    CHECK(need(9,3199).ddrLevel==8 && need(9,3200).ddrLevel==11 && need(9,3200).reason==A830FollowCpuTop && !need(9,3200).railsTop);
    CHECK(need(11,2400).ddrLevel==11 && need(11,2400).reason==A830FollowGpu);   /* the GPU already asks more than the step */
    CHECK(need(9,4000,0).ddrLevel==7);
    /* Never above the boot vote S5 left */
    CHECK(need(11,0,2400,9).ddrLevel==9 && need(9,3200,2400,9).ddrLevel==9 && need(9,0,2400,6).ddrLevel==6);
    /* The GPU asleep or recovering (level 0): the display's floor, the idle rails, whatever the level's numbers say */
    const A830FollowNeed asleep=A830FollowNeedOf(0,0x1c0,11,5,11,0x140,0,2400);
    CHECK(asleep.ddrLevel==5 && !asleep.railsTop && asleep.reason==A830FollowDisplay);
    /* piano-gpu-idle-rails=0 (keep the rails): always the top */
    CHECK(A830FollowNeedOf(2,0x34,2,5,11,0,0,2400).railsTop && A830FollowNeedOf(0,0,0,5,11,0,0,2400).railsTop);
    /* The CPU switch's values */
    CHECK(A830FollowCpuValid(0) && A830FollowCpuValid(1000) && A830FollowCpuValid(5000) && !A830FollowCpuValid(999) &&
          !A830FollowCpuValid(5001) && !A830FollowCpuValid(1));
}
/* The hold: raised at once, lowered only after the need stayed lower for the hold (to the highest need of that time), a need back at
 * the held value cancels a pending lowering, *next names the due time. */
static void testFollowHeld()
{
    constexpr uint64_t Ms=1000000,Hold=250*Ms;
    A830FollowHeld h;
    uint64_t next=0;
    CHECK(h.step(0,7,Hold,&next) && h.held==7 && !next);                  /* first: at once */
    CHECK(!h.step(10*Ms,7,Hold,&next) && !next);
    CHECK(h.step(20*Ms,11,Hold,&next) && h.held==11);                     /* up: at once */
    CHECK(!h.step(30*Ms,5,Hold,&next) && h.held==11 && next==30*Ms+Hold); /* down: pending */
    next=0;
    CHECK(!h.step(100*Ms,7,Hold,&next) && next==30*Ms+Hold);
    next=0;
    CHECK(!h.step(279*Ms,6,Hold,&next) && h.held==11);
    CHECK(h.step(280*Ms,5,Hold,&next) && h.held==7);                      /* the highest need of the hold: 7, not 5 */
    next=0;
    CHECK(!h.step(300*Ms,5,Hold,&next) && next==300*Ms+Hold);
    CHECK(!h.step(400*Ms,7,Hold,&next) && h.held==7 && !h.belowSince);    /* back at the held value: cancelled */
    CHECK(!h.step(500*Ms,5,Hold,nullptr) && !h.step(749*Ms,5,Hold,nullptr) && h.step(750*Ms,5,Hold,nullptr) && h.held==5);
    /* A raise in the middle of a pending lowering: at once, and the lowering starts over */
    A830FollowHeld g;
    g.step(0,8,Hold,nullptr);
    CHECK(!g.step(10*Ms,5,Hold,nullptr) && g.step(100*Ms,10,Hold,nullptr) && g.held==10 && !g.belowSince);
    CHECK(!g.step(200*Ms,5,Hold,nullptr) && !g.step(449*Ms,5,Hold,nullptr) && g.step(450*Ms,5,Hold,nullptr) && g.held==5);
    /* The rails as 0/1: the top at once, NOM_L1 after the hold */
    A830FollowHeld r;
    CHECK(r.step(0,0,Hold,nullptr) && r.step(1*Ms,1,Hold,nullptr) && r.held==1 && !r.step(2*Ms,0,Hold,nullptr) &&
          r.step(252*Ms,0,Hold,nullptr) && r.held==0);
    r.reset();
    CHECK(!r.have && r.step(300*Ms,1,Hold,nullptr) && r.held==1);
}

#ifdef ADRENO830_MACOS
static A830PowerState gPower;
static A830Recovery gRecovery;
static A830Dcvs gDcvs;
static unsigned gIdleTicks,gIdleQuiet;
static uint64_t gIdleLast;
static uint8_t gNotedLevel=0xff;
static unsigned gNotes;
static void noteLevel(void *,uint8_t level) {gNotedLevel=level;++gNotes;}
static uint64_t idleTick(void *,uint64_t,bool quiet,uint64_t lastSubmit)
{
    /* gpu-votes-follow: the level is noted right before each idle tick */
    CHECK(!gNotes || gNotedLevel!=0xff);
    ++gIdleTicks;
    gIdleQuiet+=quiet?1:0;
    gIdleLast=lastSubmit;
    return 0;
}
static constexpr uint64_t WindowNs=16000000ull;

static void boot(A830DcvsConfig config,const A830PowerConfig &power=A830PowerConfig{},bool hook=false)
{
    resetAll();
    CHECK(gPower.init(power,gIo,gPowerEnv,gPowerOps)==kIOReturnSuccess);
    CHECK(gRecovery.init(A830RecoveryConfig{},gIo,gPowerEnv,gPowerOps,gRecoveryOps,&gPower)==kIOReturnSuccess);
    gPower.start(config.initialLevel,config.initialBus);
    A830DcvsOps ops=gDcvsOps;
    if(hook) {ops.idleTick=idleTick;ops.noteLevel=noteLevel;}
    CHECK(gDcvs.init(config,kTable,gIo,gPowerEnv,ops,&gPower,&gRecovery,nullptr)==kIOReturnSuccess);
    CHECK(gDcvs.start()==kIOReturnSuccess);
    gIdleTicks=gIdleQuiet=0;gIdleLast=0;gNotedLevel=0xff;gNotes=0;
}

/* One window of `busy` permille; `submit` adds a submission (and retires it at once). Returns the next deadline. */
static uint64_t step(uint32_t busy,bool submit,uint64_t ns=WindowNs)
{
    gEnv.now+=ns;
    gHw.busyTicks+=uint64_t(A830_XO_HZ)*ns/1000000000ull*busy/1000;
    if(submit) {gDcvs.noteSubmit();++gOps.lastSubmitted;gOps.retired=gOps.lastSubmitted;}
    return gDcvs.serviceTick(gEnv.now);
}

static void testDcvsFloor()
{
    A830DcvsConfig config;
    config.initialLevel=1;config.initialBus=2;
    config.wakeBoostKhz=0;config.idleWindowMs=250;
    boot(config);
    for(int i=0;i<10;++i)step(0,false);
    for(int i=0;i<10;++i)step(0,false,100000000ull);   /* quiet for a second */
    CHECK(gDcvs.level()==1);
    /* Idle at the floor: one window per 250 ms, not one per 16 ms (looks between them do not sample). */
    const uint32_t windows=gDcvs.stats().windows;
    for(int i=0;i<10;++i)step(0,false);
    CHECK(gDcvs.stats().windows<=windows+1);
    /* An isolated frame after idle: no wake boost, the floor stays (a light frame), and the submission woke the thread. */
    const unsigned wakes=gEnv.wakes;
    const uint64_t next=step(150,true,1000000ull);
    CHECK(gEnv.wakes==wakes+1 && next<=gEnv.now+WindowNs);   /* and the windows are 16 ms again */
    for(int i=0;i<4;++i)step(150,false);
    CHECK(gDcvs.level()==1 && gDcvs.stats().wakeBoosts>=1);
    /* A saturated load still climbs. */
    for(int i=0;i<4;++i)step(950,true);
    CHECK(gDcvs.level()>1);
    /* The design's wake boost, for comparison: the same isolated frame goes to 525 MHz. */
    A830DcvsConfig boosted;
    boosted.initialLevel=1;boosted.initialBus=2;
    boot(boosted);
    for(int i=0;i<10;++i)step(0,false,100000000ull);
    step(150,true,1000000ull);
    CHECK(gDcvs.level()>=gDcvs.levelAtLeast(525000));
    /* The login screen of 2026-11-11: about 10 frames a second of 2.5 ms of 342 MHz work, 5.3 ms at 160 MHz (a third of a window):
     * the floor throughout without the boost; with it, every frame above the floor. And a light 120 Hz desktop (a window dragged,
     * 2.5 ms of 342 MHz work every 8.3 ms frame: 64 % busy at 160 MHz, demand 137 MHz) stays at the floor too. */
    for(const bool boost:{false,true}) {
        boot(boost?boosted:config);
        for(int i=0;i<20;++i)step(0,false,100000000ull);
        unsigned above=0;
        for(int frame=0;frame<100;++frame) {
            step(330,true);
            above+=gDcvs.level()>1?1:0;
            for(int i=0;i<5;++i) {step(0,false);above+=gDcvs.level()>1?1:0;}
        }
        CHECK(boost?above>=100:above==0);
    }
    boot(config);
    for(int i=0;i<200;++i) {step(640,true);CHECK(gDcvs.level()==1);}
}

static void testIdleHook()
{
    A830DcvsConfig config;
    config.initialLevel=1;config.initialBus=2;
    boot(config,A830PowerConfig{},true);
    step(0,true);
    CHECK(gIdleTicks>=1 && gIdleQuiet>=1 && gIdleLast==gEnv.now);
    const unsigned quiet=gIdleQuiet;
    gOps.lastSubmitted+=1;   /* in flight */
    step(500,false);
    CHECK(gIdleQuiet==quiet);
    gOps.retired=gOps.lastSubmitted;
    step(0,false);
    CHECK(gIdleQuiet==quiet+1);
    /* gpu-votes-follow: the DCVS hands the hook its level before every idle tick; a saturated load climbs and the noted level with it
     * (the higher of the DCVS's and the acknowledged one) */
    CHECK(gNotes==gIdleTicks && gNotedLevel==gDcvs.level());
    for(int i=0;i<6;++i)step(950,true);
    CHECK(gDcvs.level()>1 && gNotedLevel>=gDcvs.level() && gNotedLevel>=gPower.votedLevel() && gNotes==gIdleTicks);
}

/* The external ceiling (adreno830_dcvs_set_ceiling: PianoThermal's passive trip, later Low Power Mode): it wakes the thread once per
 * change, holds the governor and every boost under it from the next tick, below the table means the lowest level, 0 gives the other
 * ceilings back, and one set before S10 holds from the first vote of the fixed mode. */
static void testCeiling()
{
    A830DcvsConfig config;
    config.initialLevel=1;config.initialBus=2;
    boot(config);
    for(int i=0;i<10;++i)step(950,true);
    CHECK(gDcvs.level()>=5 && gDcvs.externalCeiling()==0);
    const unsigned wakes=gEnv.wakes;
    adreno830_dcvs_set_ceiling(342000);
    adreno830_dcvs_set_ceiling(342000);
    CHECK(gEnv.wakes==wakes+1);
    step(950,true);
    CHECK(gDcvs.externalCeiling()==3 && gDcvs.ceiling()==3 && gDcvs.level()==3 && gOps.votes.back().first==3);
    for(int i=0;i<20;++i) {step(950,true);CHECK(gDcvs.level()<=3);}
    adreno830_dcvs_set_ceiling(1);
    step(950,true);
    CHECK(gDcvs.ceiling()==1 && gDcvs.level()==1);
    adreno830_dcvs_set_ceiling(0);
    for(int i=0;i<10;++i)step(950,true);
    CHECK(gDcvs.externalCeiling()==0 && gDcvs.level()>3);
    /* Fixed mode (pagani-gpu-dcvs=0, perf level 9), the ceiling set before the DCVS starts: the start's vote is under it. */
    adreno830_dcvs_set_ceiling(443000);
    A830DcvsConfig fixed;
    fixed.governor=false;fixed.fixedLevel=9;fixed.initialLevel=1;fixed.initialBus=2;
    boot(fixed);
    CHECK(!gOps.votes.empty() && gOps.votes[0].first==5 && gDcvs.externalCeiling()==5);
    step(0,false);
    CHECK(gDcvs.level()==5);
    adreno830_dcvs_set_ceiling(0);
    step(0,false);
    CHECK(gDcvs.level()==gDcvs.ceiling() && gDcvs.level()>5);
}

static uint32_t gSinkCause;
static void sink(void *,uint8_t cause,uint64_t) {gSinkCause=cause;}
static void runPower(unsigned ms)
{
    const uint64_t end=gEnv.now+uint64_t(ms)*1000000;
    while(gEnv.now<end) {
        const uint64_t next=gPower.tick(gEnv.now);
        gEnv.now=next>gEnv.now && next<end?next:gEnv.now+1000000;
    }
}

static void testSlumberBlocked()
{
    A830PowerConfig power;power.slumber=A830SlumberFull;power.idleMs=1000;power.touchPrewake=false;
    resetAll();gSinkCause=0;
    CHECK(gPower.init(power,gIo,gPowerEnv,gPowerOps)==kIOReturnSuccess);
    gPower.setFaultSink(sink,nullptr);
    gPower.start(1,2);
    gOps.fail["rsccSleep"]=kIOReturnTimeout;
    runPower(1100);
    CHECK(gPower.phase()==A830PowerRecovering && gSinkCause==A830FaultSlumber && gPower.stats().slumberBlocked);
    gPower.lock();CHECK(gPower.beginRecovery()==kIOReturnSuccess);gPower.endRecovery(true,1,2);gPower.unlock();
    gOps.calls.clear();
    runPower(5000);
    CHECK(gPower.phase()==A830PowerActive && gPower.stats().entries==0 && gOps.calls.empty());
    /* A failed wake: the same. */
    resetAll();gSinkCause=0;
    CHECK(gPower.init(power,gIo,gPowerEnv,gPowerOps)==kIOReturnSuccess);
    gPower.setFaultSink(sink,nullptr);
    gPower.start(1,2);
    runPower(1100);
    CHECK(gPower.phase()==A830PowerSlumber && !gPower.stats().slumberBlocked);
    gOps.fail["gmuStart"]=kIOReturnTimeout;
    CHECK(gPower.acquire()!=kIOReturnSuccess);
    CHECK(gPower.phase()==A830PowerRecovering && gSinkCause==A830FaultWake && gPower.stats().slumberBlocked);
    gPower.lock();gPower.beginRecovery();gPower.endRecovery(true,1,2);gPower.unlock();
    const uint32_t entries=gPower.stats().entries;
    runPower(5000);
    CHECK(gPower.phase()==A830PowerActive && gPower.stats().entries==entries);
    /* Without a failure P1 sleeps and wakes again and again. */
    resetAll();
    CHECK(gPower.init(power,gIo,gPowerEnv,gPowerOps)==kIOReturnSuccess);
    gPower.setFaultSink(sink,nullptr);
    gPower.start(1,2);
    for(int i=0;i<3;++i) {
        runPower(1100);
        CHECK(gPower.phase()==A830PowerSlumber);
        CHECK(gPower.acquire()==kIOReturnSuccess);
        gPower.release();
    }
    CHECK(gPower.stats().entries==3 && gPower.stats().wakes==3 && !gPower.stats().slumberBlocked);
}

/* gpu-slumber (2026-11-29): mode 1's CX-keeping slumber as a run-time switch on a boot that configured no P1 (the daily line: P0). Off:
 * P0 as before however long the quiet. On: the CX-keeping slumber (S1..S9, no CX power-off) after the switch's quiet time, counted from
 * the newest activity; GX off or still on after S9 counted; a submission wakes it with the RSC wake and no CX restore (the recovery's
 * restart); a new quiet time at once; off while asleep leaves it asleep until the next submission and then no more; a failed entry ends
 * it for the boot; a boot-configured P1 is not changed by the switch; without the cycle operations the switch does nothing. */
static void submitOne() {++gOps.lastSubmitted;gOps.retired=gOps.lastSubmitted;}
static void testLiveSlumber()
{
    A830PowerConfig power;power.touchPrewake=false;
    resetAll();gSinkCause=0;
    CHECK(gPower.init(power,gIo,gPowerEnv,gPowerOps)==kIOReturnSuccess);
    gPower.setFaultSink(sink,nullptr);
    gPower.start(2,2);
    CHECK(gPower.liveSlumberMs()==0);
    runPower(5000);
    CHECK(gPower.phase()==A830PowerActive && gPower.stats().entries==0 && gOps.calls.empty() && gHw.log.empty());   /* off */
    gPower.setLiveSlumber(1000);
    CHECK(gPower.liveSlumberMs()==1000);
    submitOne();
    runPower(900);
    CHECK(gPower.phase()==A830PowerActive && gOps.calls.empty());   /* the quiet counts from the newest submission */
    gHw.at(A830PowerWinGmu,M(A8XX_GMUCX_GFX_PWR_CLK_STATUS))=A8XX_GMUCX_GFX_PWR_CLK_STATUS_GX_OFF;
    runPower(200);
    CHECK(gPower.phase()==A830PowerSlumber && gPower.cxOn() && !gPower.cxLost() && gPower.rsccSlept());
    const std::vector<std::string> entry={"oobSet","irq:01:off","oobClear","hfi:33:ffff0002:00000002","rsccSleep","irq:27:off"};
    CHECK(gOps.calls==entry && gOps.count("cxPowerOff")==0);
    CHECK(gPower.stats().entries==1 && gPower.stats().gxOffSeen==1 && gPower.stats().gxStillOn==0);
    CHECK(gHw.readAny(A830PowerWinGmu,M(A8XX_GMUCX_GFX_PWR_CLK_STATUS)));
    CHECK(!gPower.accessBegin(false));   /* asleep: short readers refused */
    /* A submission: the recovery's restart (RSC wake, no CX power-on, no SMMU/timer restore, no firmware reload). */
    gOps.calls.clear();
    CHECK(gPower.acquire()==kIOReturnSuccess && gPower.phase()==A830PowerActive);
    const std::vector<std::string> wake={"gmuStart","cpStart","secureResume","irq:3f:on"};
    CHECK(gOps.calls==wake && gOps.lastArgs.rsccWake && !gOps.lastArgs.cxLost && gPower.stats().wakes==1);
    gPower.release();
    /* GX still on after the next entry: counted, nothing else changes. */
    gHw.at(A830PowerWinGmu,M(A8XX_GMUCX_GFX_PWR_CLK_STATUS))=0;
    runPower(1100);
    CHECK(gPower.phase()==A830PowerSlumber && gPower.stats().entries==2 && gPower.stats().gxStillOn==1);
    CHECK(gPower.acquire()==kIOReturnSuccess);
    gPower.release();
    /* A new quiet time takes effect at the next look. */
    gPower.setLiveSlumber(3000);
    runPower(1100);
    CHECK(gPower.phase()==A830PowerActive && gPower.stats().entries==2);
    runPower(2000);
    CHECK(gPower.phase()==A830PowerSlumber && gPower.stats().entries==3);
    /* Off while asleep: it stays asleep (no wake for the switch), the next submission wakes it, then P0. */
    gPower.setLiveSlumber(0);
    runPower(3000);
    CHECK(gPower.phase()==A830PowerSlumber && gPower.stats().wakes==2);
    CHECK(gPower.acquire()==kIOReturnSuccess && gPower.phase()==A830PowerActive && gPower.stats().wakes==3);
    gPower.release();
    gOps.calls.clear();
    runPower(10000);
    CHECK(gPower.phase()==A830PowerActive && gPower.stats().entries==3 && gOps.calls.empty() && !gPower.stats().slumberBlocked);
    /* A failed entry under the switch: the recovery takes the GPU, P1 off for the boot although the switch stays on. */
    gPower.setLiveSlumber(1000);
    gOps.fail["rsccSleep"]=kIOReturnTimeout;
    submitOne();
    runPower(1100);
    CHECK(gPower.phase()==A830PowerRecovering && gSinkCause==A830FaultSlumber && gPower.stats().slumberBlocked &&
          gPower.stats().failures==1);
    gPower.lock();CHECK(gPower.beginRecovery()==kIOReturnSuccess);gPower.endRecovery(true,1,2);gPower.unlock();
    gOps.calls.clear();
    runPower(5000);
    CHECK(gPower.phase()==A830PowerActive && gPower.stats().entries==3 && gOps.calls.empty() && gPower.liveSlumberMs()==1000);
    /* A failed wake under the switch: the same. */
    resetAll();gSinkCause=0;
    CHECK(gPower.init(power,gIo,gPowerEnv,gPowerOps)==kIOReturnSuccess);
    gPower.setFaultSink(sink,nullptr);
    gPower.start(2,2);
    gPower.setLiveSlumber(500);
    runPower(600);
    CHECK(gPower.phase()==A830PowerSlumber);
    gOps.fail["gmuStart"]=kIOReturnTimeout;
    CHECK(gPower.acquire()!=kIOReturnSuccess);
    CHECK(gPower.phase()==A830PowerRecovering && gSinkCause==A830FaultWake && gPower.stats().slumberBlocked);
    /* init clears the switch (a fresh boot). */
    resetAll();
    CHECK(gPower.init(power,gIo,gPowerEnv,gPowerOps)==kIOReturnSuccess && gPower.liveSlumberMs()==0);
    /* A boot-configured P1 is the boot's: the switch changes neither its mode nor its quiet time. */
    A830PowerConfig full;full.slumber=A830SlumberFull;full.idleMs=250;full.touchPrewake=false;
    resetAll();
    CHECK(gPower.init(full,gIo,gPowerEnv,gPowerOps)==kIOReturnSuccess);
    gPower.setFaultSink(sink,nullptr);
    gPower.start(2,2);
    gPower.setLiveSlumber(5000);
    runPower(300);
    CHECK(gPower.phase()==A830PowerSlumber && gOps.count("cxPowerOff")==1 && !gPower.cxOn());
    /* Without the cycle operations (a P0 boot may bind none): the switch does nothing. */
    A830PowerOps ops=gPowerOps;ops.gmuStart=nullptr;ops.rsccSleep=nullptr;
    resetAll();
    CHECK(gPower.init(power,gIo,gPowerEnv,ops)==kIOReturnSuccess);
    gPower.start(2,2);
    gPower.setLiveSlumber(1000);
    runPower(5000);
    CHECK(gPower.phase()==A830PowerActive && gOps.calls.empty() && gPower.stats().entries==0);
}
#endif

/* gpu-slumber: the switch's values (both passes): 0 off, 1 = piano-gpu-idle-ms (clamped to 100..60000), 100..60000 itself, the rest
 * refused (the out value untouched on a refusal). */
static void testP1Values()
{
    uint32_t ms=77;
    CHECK(A830IdleP1Ms(0,1000,&ms)==0 && ms==0);
    CHECK(A830IdleP1Ms(1,1000,&ms)==0 && ms==1000);
    CHECK(A830IdleP1Ms(1,50,&ms)==0 && ms==100 && A830IdleP1Ms(1,90000,&ms)==0 && ms==60000);
    CHECK(A830IdleP1Ms(100,1000,&ms)==0 && ms==100 && A830IdleP1Ms(60000,1000,&ms)==0 && ms==60000);
    CHECK(A830IdleP1Ms(250,1000,&ms)==0 && ms==250);
    ms=77;
    CHECK(A830IdleP1Ms(2,1000,&ms)==-1 && A830IdleP1Ms(99,1000,&ms)==-1 && A830IdleP1Ms(60001,1000,&ms)==-1 &&
          A830IdleP1Ms(0xffffffffu,1000,&ms)==-1 && ms==77);
    CHECK(A830IdleP1Ms(1,1000,nullptr)==0);
}

/* UniXNU-piano (idle-power): mode 1's run-time switch. The mask in force per mode, and what the tick does with step's answer. */
static void testLiveVotes()
{
    CHECK(A830IdleVotesMask(0,3)==0 && A830IdleVotesMask(1,0)==0 && A830IdleVotesMask(1,1)==A830IdleVotesRails &&
          A830IdleVotesMask(1,2)==A830IdleVotesDdr && A830IdleVotesMask(1,0xff)==A830IdleVotesAll);
    CHECK(A830IdleVotesMask(2,0)==A830IdleVotesAll && A830IdleVotesMask(2,1)==A830IdleVotesAll);   /* mode 2: its own, whole */
    bool again=true;
    /* Off and up: step's Down is not taken, Keep stays. */
    CHECK(A830IdleLiveAction(A830IdleDown,false,0,0,&again)==A830IdleKeep && !again);
    CHECK(A830IdleLiveAction(A830IdleKeep,false,0,0,&again)==A830IdleKeep && !again);
    /* On: step decides. */
    CHECK(A830IdleLiveAction(A830IdleDown,false,3,0,&again)==A830IdleDown && !again);
    CHECK(A830IdleLiveAction(A830IdleKeep,true,3,3,&again)==A830IdleKeep && !again);
    CHECK(A830IdleLiveAction(A830IdleUp,true,1,1,&again)==A830IdleUp && !again);
    /* Switched off under votes that are down: back up although step keeps, and no further look. */
    CHECK(A830IdleLiveAction(A830IdleKeep,true,0,3,&again)==A830IdleUp && !again);
    /* The mask changed under votes that are down: up, then at once again for the new mask. */
    again=false;
    CHECK(A830IdleLiveAction(A830IdleKeep,true,1,3,&again)==A830IdleUp && again);
    again=false;
    CHECK(A830IdleLiveAction(A830IdleUp,true,2,1,&again)==A830IdleUp && again);
    CHECK(A830IdleLiveAction(A830IdleKeep,true,0,1,nullptr)==A830IdleUp);
    /* The whole sequence against the state machine: on at t0+5 s of quiet -> Down at the first look; off -> Up; on again -> Down. */
    const uint64_t Ms=1000000ull,t0=7000000000ull;
    A830IdleVotes v;
    uint64_t next=0;
    uint32_t applied=0;
    A830IdleAction a=A830IdleLiveAction(v.step(t0+5000*Ms,true,t0,1000,&next),v.down,0,applied,&again);
    CHECK(a==A830IdleKeep && !v.down);
    a=A830IdleLiveAction(v.step(t0+5250*Ms,true,t0,1000,&next),v.down,A830IdleVotesRails,applied,&again);
    CHECK(a==A830IdleDown);
    v.done(a,true,t0+5250*Ms,t0);applied=A830IdleVotesRails;
    a=A830IdleLiveAction(v.step(t0+6000*Ms,true,t0,1000,&next),v.down,0,applied,&again);
    CHECK(a==A830IdleUp && !again);
    v.done(a,true,t0+6000*Ms,t0);applied=0;
    CHECK(!v.down && v.downs==1 && v.ups==1 && !v.blocked);
    a=A830IdleLiveAction(v.step(t0+6250*Ms,true,t0,1000,&next),v.down,A830IdleVotesAll,applied,&again);
    CHECK(a==A830IdleDown);
}

/* piano-dark-idle bit 1 (A830Idle.h): the display-off mode's settings in force, the DDR floor it follows and when the held vote moves,
 * the service thread's parked deadline. */
static void testDarkPolicy()
{
    CHECK(A830DarkSlumber(true,true,0)==A830DarkSlumberMs && A830DarkSlumber(true,true,5000)==A830DarkSlumberMs);
    CHECK(A830DarkSlumber(true,false,0)==0 && A830DarkSlumber(false,true,250)==250 && A830DarkSlumber(false,true,0)==0);
    CHECK(A830DarkVotesMask(true,0)==A830IdleVotesDdr && A830DarkVotesMask(true,1)==A830IdleVotesAll && A830DarkVotesMask(false,1)==1);
    CHECK(A830DarkVotesMask(true,7)==A830IdleVotesAll && A830DarkVotesMask(false,0)==0);
    const uint8_t l10=A830IdleScanoutLevel(kDdr,12,3200,2136,4,10,2000,nullptr);
    CHECK(l10<5);   /* 10 Hz: 0.27 GB/s doubled */
    CHECK(A830DarkDdrLevel(true,5,l10,10)==l10 && A830DarkDdrLevel(false,5,l10,10)==5);
    CHECK(A830DarkDdrLevel(true,5,0xff,0)==5 && A830DarkDdrLevel(true,5,5,120)==5 && A830DarkDdrLevel(true,5,7,144)==5);
    const uint32_t lit=kDdr[5],dark=kDdr[l10];
    CHECK(A830DarkDdrMove(lit,dark,lit) && A830DarkDdrMove(dark,lit,lit));      /* down while dark, back up at lit */
    CHECK(!A830DarkDdrMove(kDdr[11],dark,lit));   /* the DCVS's own vote (above the lit floor): never touched */
    CHECK(!A830DarkDdrMove(lit,lit,lit) && !A830DarkDdrMove(lit,0,lit) && !A830DarkDdrMove(dark,kDdr[8],lit));
    const uint64_t s=1000000000ull,now=10*s,next=now+s;
    CHECK(A830DarkParkDeadline(false,true,true,now,next,0)==next);
    CHECK(A830DarkParkDeadline(true,false,true,now,next,0)==next && A830DarkParkDeadline(true,true,false,now,next,0)==next);
    CHECK(A830DarkParkDeadline(true,true,true,now,next,0)==now+60*s);
    CHECK(A830DarkParkDeadline(true,true,true,now,next,now+5*s)==now+5*s);       /* an idle-votes deadline before it */
    CHECK(A830DarkParkDeadline(true,true,true,now,next,now+500000000ull)==next);  /* never earlier than the tick's own */
    CHECK(A830DarkParkDeadline(true,true,true,now,now+90*s,0)==now+90*s);
}
#ifdef ADRENO830_MACOS
/* The DCVS service thread with the park on: its 1 s status look while lit-slumbering; parked (60 s) while dark-slumbering; a submission
 * (the GPU awake) ends it; off again: the 1 s look. */
static void testDarkPark()
{
    A830DcvsConfig config;
    config.initialLevel=1;config.initialBus=2;config.wakeBoostKhz=0;config.idleWindowMs=250;
    A830PowerConfig power;power.touchPrewake=false;
    boot(config,power);
    gPower.setLiveSlumber(A830DarkSlumberMs);
    for(int i=0;i<100 && gPower.phase()!=A830PowerSlumber;++i)step(0,false,10000000ull);
    CHECK(gPower.phase()==A830PowerSlumber);
    uint64_t next=step(0,false,1000000ull);
    CHECK(next<=gEnv.now+1000000000ull && gDcvs.darkParks()==0);
    gDcvs.setDarkPark(true);
    next=step(0,false,1000000ull);
    CHECK(next>=gEnv.now+60000000000ull && gDcvs.darkParks()==1);
    CHECK(gPower.acquire()==kIOReturnSuccess);
    gPower.release();
    next=step(0,true,1000000ull);
    CHECK(gPower.phase()==A830PowerActive && next<gEnv.now+2000000000ull);
    gDcvs.setDarkPark(false);
    for(int i=0;i<100 && gPower.phase()!=A830PowerSlumber;++i)step(0,false,10000000ull);
    CHECK(gPower.phase()==A830PowerSlumber);
    next=step(0,false,1000000ull);
    CHECK(next<=gEnv.now+1000000000ull && gDcvs.darkParks()==1);
    gPower.setLiveSlumber(0);
}
#endif

int main()
{
    adreno830_profile_value=A830ProfileDesign;
    resetAll();
    testScanoutLevel();
    testVotes();
    testLiveVotes();
    testP1Values();
    testFollowTable();
    testFollowHeld();
    testDarkPolicy();
#ifdef ADRENO830_MACOS
    testDarkPark();
    testDcvsFloor();
    testIdleHook();
    testCeiling();
    testSlumberBlocked();
    testLiveSlumber();
    std::printf("PASS: GPU idle policy: the scanout's DDR floor (level 5 for 3200x2136 at 120 Hz), the idle votes' state machine and "
                "its lines; DCVS without the wake boost (an isolated frame, the login screen and a light 120 Hz desktop at the floor), "
                "the idle window and its wake, the idle tick hook, the external ceiling (one wake per change, the next tick, the lowest "
                "level below the table, cleared by 0, before S10 in fixed mode), a failed P1 slumber or wake ends P1 for the boot; "
                "mode 1's CX-keeping slumber switch (off = P0, S1..S9 after its quiet time, GX off/on counted, the RSC-wake restart, a "
                "new time at once, off while asleep, a failure ends it, a boot P1 unchanged); the followed host votes: no undervote at any of the %u levels of the 6 bins, the CPU step, the hold, the level noted before each idle tick (%u checks)\n",gFollowRows,gChecks);
#else
    std::printf("PASS: GPU idle policy helpers: the scanout's DDR floor, the idle votes' state machine and its lines, the slumber switch's values, "
                "the followed host votes (%u levels, the CPU step, the hold) (%u checks)\n",gFollowRows,gChecks);
#endif
    return 0;
}
