/* SPDX-License-Identifier: MIT */
/* host-test: A830Dcvs.cpp A830PowerState.cpp A830Recovery.cpp platform/sm8750/Sm8750Tsens.c */
#define main originalQualificationTests
#include "test_a830qualification.cpp"
#undef main
#include "../../board/PianoGpuSysctl.h"
#include <cstring>

static void allPublisherPeriods()
{
    const auto die=gpu();
    constexpr uint64_t ms=1000000;
    for(unsigned seconds=5;seconds<=3600;++seconds) {
        A830R3bThermal monitor;
        auto b=board();
        b.period_ms=seconds*1000;
        monitor.tick(ms,die,b,true,true);
        CHECK(monitor.healthy);
        // Even a wedged API that keeps returning valid and a frozen age must expire.
        const uint64_t boundary=ms+2ull*b.period_ms*ms+A830R3bThermal::Period;
        monitor.tick(boundary-A830R3bThermal::Period,die,b,true,true);
        b.age_ms[0]=b.age_ms[1]=2*b.period_ms;
        monitor.tick(boundary,die,b,true,true);
        CHECK(monitor.healthy);
        monitor.tick(boundary+1,die,b,true,true);
        CHECK(!monitor.healthy && uint8_t(monitor.published())==1);
        for(unsigned i=0;i<2;++i) {
            b=board(2+i);b.period_ms=seconds*1000;
            b.age_ms[i]=2*b.period_ms+1;
            monitor.tick(boundary+2+i,die,b,true,true);
            CHECK(!monitor.healthy);
        }
    }
    // The ABI owns the cadence. Reject zero and widen before multiplying the 32-bit field.
    A830R3bThermal monitor;
    auto b=board();b.period_ms=0;
    monitor.tick(ms,die,b,true,true);CHECK(!monitor.healthy);
    b.period_ms=UINT32_MAX;b.age_ms[0]=b.age_ms[1]=UINT32_MAX;
    monitor.tick(2*ms,die,b,true,true);CHECK(monitor.healthy);
    const uint64_t edge=2*ms+uint64_t(b.period_ms)*2*ms+A830R3bThermal::Period;
    monitor.tick(edge-A830R3bThermal::Period,die,b,true,true);
    monitor.tick(edge,die,b,true,true);CHECK(monitor.healthy);
    monitor.tick(edge+1,die,b,true,true);CHECK(!monitor.healthy);
}

static void cadenceTransition(bool r3b)
{
    boot();qual=A830Qualification{};qual.init(&power,&recovery,r3b);
    if(r3b)qual.daily();
    const unsigned darkEnd=r3b?9200:200;
    auto b=board();unsigned round=0;
    uint64_t next=0,at=0;
    for(unsigned tick=0;tick<=darkEnd+400;++tick) {
        const uint64_t now=(tick+1)*100000000ull;
        gEnv.now=now;
        if(now>=next) {
            b=board(++round);
            b.period_ms=tick>=100 && tick<darkEnd?10000:5000;
            b.sample_us[0]=b.sample_us[1]=now/1000;
            at=now;next=at+uint64_t(b.period_ms)*1000000;
        }
        b.age_ms[0]=b.age_ms[1]=uint32_t((now-at)/1000000);
        qual.tick(now,gpu(),b,true);
        if(qual.ready() && !qual.high())qual.arm();
        if(tick>55)CHECK(qual.high() && !qual.reason());
    }
    // Return to the lit cadence and then stop publishing, including its age clock.
    b=board(++round);b.sample_us[0]=b.sample_us[1]=(gEnv.now+100000000)/1000;
    for(unsigned i=0;i<=102;++i) {
        gEnv.now+=100000000;qual.tick(gEnv.now,gpu(),b,true);
        if(i<=101)CHECK(qual.high() && !qual.reason());
    }
    CHECK(qual.reason()==A830QualSensor && power.qualificationLatched());
}

struct DarkReplay {
    static constexpr uint64_t ms=1'000'000;
    pianothermal::adc::Snapshot adc;
    bool dark=false;
    uint32_t legacy=0;

    DarkReplay() {
        boot();raw=Sm8750TsensValidBit|420;
        qual=A830Qualification{};qual.init(&power,&recovery,true);qual.daily();qual.fullopp();
        CHECK(qual.setTop(14));
        adc.state=PIANO_BOARD_TEMPS_RUNNING;
        adc.darkPeriodMs=10000; // a cool ADC round is eligible for dark backoff
        for(const char *name:{"batt","quiet","charger","wifi","msm","xo"}) {
            const unsigned i=unsigned(pianothermal::adc::channelIndex(name));
            adc.validMask|=1u<<i;
            adc.milliC[i]=35000;
        }
    }

    void publish() {
        adc.carriedPeriodMs=adc.periodMs;
        adc.periodMs=dark?10000:5000;
        ++adc.rounds;
        for(unsigned i=0;i<pianothermal::adc::kChannelCount;++i)
            if(adc.validMask&(1u<<i))adc.atUs[i]=gEnv.now/1000-i*1400;
    }

    piano_gpu_temps boardTemps() const {
        piano_gpu_temps b{};b.version=PIANO_GPU_TEMPS_VERSION;
        CHECK(pianothermal::adc::fillGpuTemps(adc,gEnv.now/1000,&b,dark));
        return b;
    }

    void tick(const piano_gpu_temps &b) const {
        piano_skin_temps skin{};skin.version=PIANO_SKIN_TEMPS_VERSION;
        const uint32_t transition=pianothermal::adc::gpuTransitionPeriodMs(adc,dark);
        CHECK(pianothermal::adc::fillSkinTemps(adc,gEnv.now/1000,&skin,2,1,transition));
        qual.thermal().selectTable(&skin,1);
        qual.thermal().legacyBoardFreshness=__atomic_load_n(&legacy,__ATOMIC_ACQUIRE)!=0;
        qual.tick(gEnv.now,gpu(),b,true,false,&skin);
    }

    void elapse(unsigned durationMs,bool healthy=true) const {
        const uint64_t end=gEnv.now+durationMs*ms;
        const unsigned jitter[]={87,112,97,104};
        unsigned i=0;
        while(gEnv.now<end) {
            const uint64_t next=gEnv.now+jitter[i++%4]*ms;
            gEnv.now=next<end?next:end;
            tick(boardTemps());
            if(healthy)CHECK(qual.high() && !qual.latchTrips() && power.qualificationCap()==14);
        }
    }

    void warmup() {
        gEnv.now+=100*ms;
        publish();
        tick(boardTemps());
        for(unsigned round=0;round<6;++round) {
            elapse(5000,false);
            publish();
            tick(boardTemps());
        }
        CHECK(qual.high() && !qual.latchTrips() && power.qualificationCap()==14);
    }
};

static void darkEdgeAndIdle(bool replayIdle)
{
    DarkReplay r;r.warmup();
    // Dark arrives during the current 5 s wait. No next publication can advertise the 10 s cadence yet.
    r.elapse(4700);
    r.dark=true;
    r.elapse(5475); // 175 ms of scheduler/conversion jitter beyond the first dark deadline
    piano_gpu_temps v1{};
    v1.version=PIANO_GPU_TEMPS_VERSION_1;
    v1.transition_period_ms=UINT32_MAX;
    CHECK(pianothermal::adc::fillGpuTemps(r.adc,gEnv.now/1000,&v1,true));
    CHECK(v1.period_ms==5000 && !v1.valid && v1.transition_period_ms==UINT32_MAX);
    r.publish();r.tick(r.boardTemps());
    CHECK(qual.high() && !qual.latchTrips() && power.qualificationCap()==14);
    if(!replayIdle)return;

    constexpr unsigned total=15*60*1000;
    const unsigned intervals[]={9931,10072,10153,9844};
    unsigned elapsed=5475;
    for(unsigned i=0;elapsed<total;++i) {
        unsigned interval=intervals[i%4];
        if(interval>total-elapsed)interval=total-elapsed;
        r.elapse(interval);
        elapsed+=interval;
        r.publish();r.tick(r.boardTemps());
    }
    CHECK(power.qualificationCap()==14 && !qual.latchTrips());
}

static void litEdge()
{
    DarkReplay r;r.warmup();
    // After a long dark wait, the first 5 s publication keeps the prior 10 s budget for one interval.
    r.dark=true;r.publish();r.tick(r.boardTemps());
    r.elapse(9920);
    r.dark=false;
    r.elapse(147);
    r.publish();r.tick(r.boardTemps());
    // One missed primary round plus normal jitter must still fit the transition budget.
    r.elapse(10174);
    r.publish();r.tick(r.boardTemps());
    CHECK(qual.high() && !qual.latchTrips() && power.qualificationCap()==14);
    CHECK(r.boardTemps().transition_period_ms==0);
}

static void deadAtTransition(bool frozenAge)
{
    DarkReplay r;r.warmup();
    // The extended wait has already started when the display turns back on, before a new publication.
    r.dark=true;
    r.elapse(5200);
    r.adc.carriedPeriodMs=10000;
    r.dark=false;
    const auto frozen=r.boardTemps();
    const uint64_t last=gEnv.now-5200*DarkReplay::ms;
    const uint64_t source=r.adc.atUs[pianothermal::adc::channelIndex("quiet")]*1000;
    const uint64_t msm=r.adc.atUs[pianothermal::adc::channelIndex("msm")]*1000;
    const uint64_t older=source<msm?source:msm;
    // Effective age is rounded down to milliseconds. In the frozen API case, only the watchdog can detect the stall.
    const uint64_t expires=frozenAge?last+20100*DarkReplay::ms+1:older+20101*DarkReplay::ms;
    while(gEnv.now+100*DarkReplay::ms<expires) {
        gEnv.now+=100*DarkReplay::ms;
        r.tick(frozenAge?frozen:r.boardTemps());
        CHECK(qual.high() && !qual.latchTrips());
    }
    gEnv.now=expires-1;r.tick(frozenAge?frozen:r.boardTemps());
    CHECK(qual.high() && !qual.latchTrips());
    gEnv.now=expires;r.tick(frozenAge?frozen:r.boardTemps());
    CHECK(qual.reason()==A830QualSensor && qual.latchTrips()==1 && power.qualificationCap()==1);
}

static void liveLegacyBoardSysctl()
{
    DarkReplay r;r.warmup();
    r.dark=true;r.publish();r.tick(r.boardTemps());
    CHECK(qual.high() && !qual.latchTrips() && power.qualificationCap()==14);
    auto access=[&](bool write,bool root,int value,int &old,int error=0) {
        return pianogpu::legacyBoardSysctl(r.legacy,write,root,[&](int &transfer) {
            old=transfer;
            if(write)transfer=value;
            return error;
        });
    };
    int old=-1;
    CHECK(access(false,false,0,old)==0 && old==0);
    CHECK(access(true,false,1,old)==EPERM && r.legacy==0);
    CHECK(access(true,true,-1,old)==EINVAL && r.legacy==0);
    CHECK(access(true,true,2,old)==EINVAL && r.legacy==0);
    CHECK(access(true,true,1,old,EFAULT)==EFAULT && r.legacy==0);
    CHECK(access(true,true,1,old)==0 && old==0);
    CHECK(access(false,false,0,old)==0 && old==1);
    r.elapse(100,false);
    CHECK(qual.reason()==A830QualSensor && qual.latchTrips()==1 && power.qualificationCap()==1);
    CHECK(access(true,true,0,old)==0 && old==1);
    CHECK(access(false,false,0,old)==0 && old==0);
    for(unsigned i=0;i<6;++i) {
        r.elapse(10000,false);
        r.publish();r.tick(r.boardTemps());
    }
    CHECK(qual.high() && !qual.reason() && qual.latchTrips()==1 && power.qualificationCap()==14);
}

static void releaseInSlumber(bool darkBackoff)
{
    boot();qual=A830Qualification{};qual.init(&power,&recovery,true);qual.daily();qual.fullopp();
    CHECK(qual.setTop(14));
    auto s=gpu();auto b=board();
    piano_skin_temps skin{};
    skin.version=PIANO_SKIN_TEMPS_VERSION;skin.state=PIANO_BOARD_TEMPS_RUNNING;
    skin.valid=(1u<<PIANO_SKIN_COUNT)-1;skin.virtual_valid=1;skin.virtual_used=31;
    skin.virtual_milli_c=20000;skin.milli_c[PIANO_SKIN_XO]=40000;
    unsigned lastRoundTick=0;
    auto tick=[&](unsigned i) {
        gEnv.now+=100000000;
        if(!i || (i-lastRoundTick)*100>=b.period_ms) {
            ++b.rounds;b.sample_us[0]=b.sample_us[1]=gEnv.now/1000;lastRoundTick=i;
        }
        b.age_ms[0]=b.age_ms[1]=(i-lastRoundTick)*100;
        qual.tick(gEnv.now,s,b,true,false,&skin);
    };
    for(unsigned i=0;i<301;++i)tick(i);
    CHECK(qual.high() && power.qualificationCap()==14);
    CHECK(power.enterSlumber(A830SlumberFull)==kIOReturnSuccess);
    const unsigned restarts=gOps.count("gmuStart");
    if(darkBackoff)b.period_ms=10000;
    b.valid=0;tick(301);
    CHECK(qual.reason()==A830QualSensor);
    if(darkBackoff)CHECK(recovery.runPending()==kIOReturnSuccess); // idle power worker ran
    for(unsigned i=302;i<650;++i)tick(i);
    CHECK(!qual.latchDwellSinceNs() && power.qualificationCap()==1);
    b.valid=3;tick(650);
    const uint64_t cleared=gEnv.now;
    for(unsigned i=651;i<950;++i)tick(i);
    CHECK(power.qualificationLatched() && qual.latchDwellSinceNs()==cleared);
    tick(950);
    CHECK(!power.qualificationLatched() && !qual.reason() && qual.latchReleasedAt()==cleared+30000000000ull);
    CHECK(qual.high() && power.qualificationCap()==3);
    for(unsigned i=951;i<=1171;++i) {
        tick(i);
        CHECK(power.qualificationCap()==3+(i-951)/20);
    }
    CHECK(power.phase()==A830PowerSlumber && gOps.count("gmuStart")==restarts && power.qualificationCap()==14);
}

// A legacy wake or vote can notice the expired lease before the heartbeat.
static void legacyLeaseBeforeHeartbeat()
{
    boot();openPermit();
    gEnv.now+=3000000000ull;
    uint8_t level=7,bus=6;
    power.limitQualification(level,bus);
    CHECK(level==1 && bus==2 && power.qualificationLatched());
    qual.tick(gEnv.now,gpu(),board(3),true);
    CHECK(qual.reason()==A830QualSensor && !power.qualificationBlocked() && !recovery.pending());
}

int main(int argc,char **argv)
{
    if(argc==1 || !std::strcmp(argv[1],"periods"))allPublisherPeriods();
    if(argc==1 || !std::strcmp(argv[1],"transition")) {cadenceTransition(true);cadenceTransition(false);}
    if(argc==1 || !std::strcmp(argv[1],"dark-edge"))darkEdgeAndIdle(false);
    if(argc==1 || !std::strcmp(argv[1],"dark-idle"))darkEdgeAndIdle(true);
    if(argc==1 || !std::strcmp(argv[1],"lit-edge"))litEdge();
    if(argc==1 || !std::strcmp(argv[1],"dead-transition")) {deadAtTransition(false);deadAtTransition(true);}
    if(argc==1 || !std::strcmp(argv[1],"sysctl-ab"))liveLegacyBoardSysctl();
    if(argc==1 || !std::strcmp(argv[1],"release")) {releaseInSlumber(false);releaseInSlumber(true);}
    if(argc==1 || !std::strcmp(argv[1],"legacy-lease"))legacyLeaseBeforeHeartbeat();
    std::printf("PASS: cadence edges, 15-minute dark replay, dead publisher, live legacy A/B and guard recovery (%u checks)\n",gChecks);
}
