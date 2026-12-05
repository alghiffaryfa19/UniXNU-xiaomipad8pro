// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included by run-charge-host.sh alongside the real C policy and MCA codec.
#include "../ChargeLog.h"
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <string>
#include <vector>

using namespace pianopower;
using Lines = std::vector<std::string>;

struct Output {
  Lines state, console;
  void operator()(bool show, const char *fmt, ...) __attribute__((format(printf, 3, 4))) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    assert(n >= 0 && size_t(n) < sizeof line);
    state.emplace_back(line);
    if (show) console.emplace_back(line);
  }
};

static std::vector<Output> replay(bool verbose) {
  ChargeLog log;
  PianoChargeState s{};
  PianoChargePlan p{};
  PianoChargeInput x{};
  PianoChargeContract c{};
  PianoChargeConfig cfg{};
  PianoMca mca{};
  GaugeAlerts alerts;
  GaugeReading packs[2];
  piano_board_temps board{};
  BatteryValues battery;
  battery.timeRemaining=7;
  c.pdos=1;
  c.source_pdo[0]=10;
  std::vector<Output> steps;
  for (unsigned i=0; i<8; ++i) {
    Output out;
    const int path=i>=2?PIANO_CHG_PATH_PD_5V:PIANO_CHG_PATH_NONE;
    if (i==3) { ++c.stage; ++s.hold; packs[1].ok=true; board.valid=1; }
    if (i==4) { battery.percent=1; battery.external=true; c.source_pdo[0]=11; }
    if (i==5 || i==6) {
      c.last_error=PIANO_CONTRACT_TIMEOUT;
      packs[0].error=I2cResult::refused;
      p.why_off=PIANO_CHG_OFF_FAULT;
      mca.last_result=-1;
    } else {
      c.last_error=0; packs[0].error=I2cResult::ok; p.why_off=0; mca.last_result=0;
    }
    c.seq=i;
    x.bus_mv=int(i);
    packs[0].currentMa=-int(i);
    battery.voltageMv=i;
    auto line=[&](bool show, const char *fmt, auto... args){out(show,fmt,args...);};
    log.buck(s,p,x,c,cfg,mca,alerts,packs,&board,i,0,i,0,0,0,false,path,int(i),-int(i),false,0,false,verbose,line);
    log.battery(battery,i,verbose,line);
    steps.push_back(out);
  }
  return steps;
}

int main() {
  const auto loud=replay(true), quiet=replay(false);
  const Lines baseline{
    "buck-fast: seq=0 path=none hv=0 pps=0 qc=0 budget=0 icl=0 fcc=0 in=0 mW battery=0 mW fv=4400 hot=0 hold=0 fallback=0 [PianoFastChargeV1]",
    "buck: seq=0 gen=0 link=0 raw=-1 effective=0 valid=0 connector=0 sink=0 pd=0",
    "buck-contract: gen=0 seq=0 rdo=0 protocol=0 mv=0 ma=0 error=0 status unknown/stale stage=0 inflight=0 quarantine=0 cci=0 cmd=0 control=0 obj=0 unmapped=0 mca_pdos=255",
    "buck-pdo: gen=0 index=1 raw=0xa",
    "buck-current: seq=0 icl=0/0 rb=0 fcc=0/0 fcc_rb=unknown bus=0/0 fv=0/0 valid=0",
    "buck-health: seq=0 rev=0 enabled=0 stop=0 resume=0 hold=0 desired=0 pending=1 applied=0 reason=0 inhibit=0",
    "buck-safety: seq=0 valid=0 cp=0 lpd=-1 dtpt=0 ack=0/0/0 timeout=0 fallback=0",
    "buck-reobserve: PianoBuckReobserveV6 seq=0 uptime=0 tried=0 ok=0 total=0 first=0/0/0/0 final=0/0/0/0",
    "buck-board: seq=0 valid=0 age=0/0/0/0",
    "buck-pack: seq=0 pack=0 valid=0 soc=0 ma=0 temp=0 isc=0 soa=0 age=0 mv=0 error=0 failed=0",
    "buck-pack: seq=0 pack=1 valid=0 soc=0 ma=0 temp=0 isc=0 soa=0 age=0 mv=0 error=0 failed=0",
    "[0s] ps: 0 %, on battery, 0 mV, 0 mA (instant 0), 0/0 mAh (design 0), 0 cycles, time remaining 7 min"
  };
  assert(loud[0].console==baseline);
  const std::vector<std::vector<unsigned>> wanted{
    {0,1,2,3,4,5,6,7,8,9,10,11}, {}, {0,4}, {2,5,8,10}, {3,11}, {2,5,6,9}, {2,5,6,9}, {2,5,6,9}
  };
  unsigned printed=0;
  for (unsigned i=0; i<wanted.size(); ++i) {
    assert(loud[i].state==loud[i].console && quiet[i].state==loud[i].state);
    Lines expected;
    for (auto j:wanted[i]) expected.push_back(loud[i].console[j]);
    assert(expected==quiet[i].console);
    printed+=expected.size();
  }
  printf("PASS power: 96 original records, %u quiet; repeated contract, MCA, charge and pack faults plus recovery\n",printed);
}
