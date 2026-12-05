// SPDX-License-Identifier: BSD-2-Clause-Patent
// c++ -std=c++17 -I../../adreno830/platform/sm8750 test_log_quiet.cpp -o /tmp/gpu-log && /tmp/gpu-log
#include "../../adreno830/A830StatusLog.h"
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <string>
#include <vector>

using Lines = std::vector<std::string>;
static Lines archive, console;
static void note(bool show, const char *format, ...) {
    char text[960];
    va_list args;
    va_start(args, format);
    const int n = vsnprintf(text, sizeof text, format, args);
    va_end(args);
    assert(n >= 0 && size_t(n) < sizeof text);
    archive.emplace_back(text);
    if (show) console.emplace_back(text);
}

static Lines replay(bool verbose) {
    archive.clear(); console.clear();
    A830StatusLog log;
    A830R3bThermal thermal;
    A830LogPermit permit{};
    Sm8750TsensSample gpu{};
    piano_gpu_temps board{};
    uint64_t residency[15]{};
    uint32_t acks[15]{};
    for (unsigned i=0; i<7; ++i) {
        gpu.max_deci = i<2 ? 700+i : 804+i;
        gpu.raw[1]=20+i;
        gpu.valid=i<3?3:1;
        thermal.raw=gpu.max_deci;
        thermal.sequence=i;
        thermal.minValid=gpu.valid;
        permit.latched=i==4 || i==5;
        log.temperature(note,verbose,i,gpu,true,board,thermal,permit);
        log.thermal(note,verbose,i,thermal,6);
        log.counters(note,verbose,i,residency,acks,0);
    }
    return console;
}

int main() {
    const Lines loud = replay(true);
    assert(loud.size()==28 && loud==archive);
    assert(loud[0]=="R3a TEMP at-us=0 gpu-valid=03 gpu-max=700 gpu-raw=0,14,0,0,0,0,0,0 board-ok=1 state=0 valid=0 disabled=0 rounds=0 period=0 msm=0 quiet=0 age-ms=0,0 sample-us=0,0 ready=0 high=0 sticky=0 reason=0 opened-us=0 failed-us=0 inhibit=0");
    assert(loud[1]=="R3b THERM at-us=0 seq=0 reads=0 min-valid=3 gap-us=0 peaks=0,0,0,0,0,0,0,0 raw=700 filtered=0 trend=0 step=3 board-cap=0 effective=6 downs=0 ups=0 healthy=0");
    assert(loud[2]=="R3b RESF at-us=0 ms l7=0 l8=0 l9=0 l10=0 l11=0 l12=0 l13=0 l14=0");
    assert(loud[3]=="R3b ACKS at-us=0 a1=0 a2=0 a3=0 a4=0 a5=0 a6=0 a7=0 a8=0 a9=0 a10=0 a11=0 a12=0 a13=0 a14=0 fail=0");
    const Lines quiet = replay(false);
    assert(archive==loud);
    assert((quiet==Lines{loud[0],loud[1],loud[8],loud[9],loud[12],loud[13],loud[16],loud[20],loud[24]}));
    A830StatusLog log;
    A830R3bThermal t;
    unsigned level=1,cap=4;
    auto changed=[&](const char *bind,const char *why){ return log.levelChanged(level,cap,t,bind,why); };
    assert(changed("guard","warm") && !changed("guard","warm"));
    ++level; assert(changed("guard","warm"));
    ++cap; assert(changed("guard","warm"));
    ++t.cause; assert(changed("guard","warm"));
    assert(changed("thermal","warm") && changed("thermal","passive"));
    ++t.skinTable; assert(changed("thermal","passive"));
    ++t.sequence; ++t.raw; assert(!changed("thermal","passive"));
    puts("PASS GPU: 28 original records, 9 quiet, 28 archived; latch/recovery, rungs, validity and six LV fields");
}
