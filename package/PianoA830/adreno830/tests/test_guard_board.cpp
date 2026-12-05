/* SPDX-License-Identifier: MIT */
/* host-test: A830Dcvs.cpp A830PowerState.cpp A830Recovery.cpp platform/sm8750/Sm8750Tsens.c */
#define main originalQualificationTests
#include "test_a830qualification.cpp"
#undef main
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
    if(argc==1 || !std::strcmp(argv[1],"release")) {releaseInSlumber(false);releaseInSlumber(true);}
    if(argc==1 || !std::strcmp(argv[1],"legacy-lease"))legacyLeaseBeforeHeartbeat();
    std::printf("PASS: published periods, lit/dark/lit, stopped publisher, idle dwell and recovery ladder (%u checks)\n",gChecks);
}
