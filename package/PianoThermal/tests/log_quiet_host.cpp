// SPDX-License-Identifier: GPL-2.0-or-later
// c++ -std=c++20 -I../../include log_quiet_host.cpp -o /tmp/thermal-log && /tmp/thermal-log
#include "../ThermalLog.h"
#include <cassert>
#include <cstdio>
#include <string>
#include <vector>

using namespace pianothermal;
using Lines = std::vector<std::string>;

static Lines replay(bool verbose) {
  ThermalLog history;
  Lines lines;
  struct Sample { unsigned ms, sensor; State from, to; };
  using S = State;
  for (const auto &s : {Sample{0,1,S::normal,S::warm}, {50,1,S::warm,S::normal}, {990,1,S::normal,S::warm},
                        {1000,2,S::warm,S::normal}, {4999,1,S::warm,S::normal}, {5000,1,S::normal,S::warm},
                        {5500,1,S::warm,S::passive}, {5600,1,S::passive,S::critical}, {5800,1,S::critical,S::normal}}) {
    PolicyEvent event{};
    event.before=s.from; event.after=s.to; event.sensor=s.sensor; event.deci=850;
    unsigned suppressed;
    const bool show=history.transition(event,uint64_t(s.ms)*1000000,verbose,suppressed);
    char line[192];
    ThermalLog::format(line,event,s.ms/1000,suppressed);
    if (show) lines.emplace_back(line);
  }
  return lines;
}

int main() {
  const Lines loud = replay(true);
  assert((loud==Lines{
    "[0s] state normal -> warm: cpu0 s1 cpu-0-0-0 85.0 C", "[0s] state warm -> normal: cpu0 s1 cpu-0-0-0 85.0 C",
    "[0s] state normal -> warm: cpu0 s1 cpu-0-0-0 85.0 C", "[1s] state warm -> normal: cpu0 s2 cpu-0-0-1 85.0 C",
    "[4s] state warm -> normal: cpu0 s1 cpu-0-0-0 85.0 C", "[5s] state normal -> warm: cpu0 s1 cpu-0-0-0 85.0 C",
    "[5s] state warm -> PASSIVE: cpu0 s1 cpu-0-0-0 85.0 C", "[5s] state PASSIVE -> CRITICAL: cpu0 s1 cpu-0-0-0 85.0 C",
    "[5s] state CRITICAL -> normal: cpu0 s1 cpu-0-0-0 85.0 C"}));
  assert((replay(false)==Lines{loud[0],loud[3],loud[5]+" (3 flaps suppressed)",loud[6],loud[7],loud[8]}));
  BoardLog history;
  adc::Board board{};
  board.ch[0].valid=true; board.ch[0].last.milliC=31050;
  board.ch[1].pinHeld=true;
  char text[480];
  BoardLog::format(text,3,board);
  assert(std::string(text)=="[3s] board: batt 31.1 C, charger - (gpio12), conn off, conn2 off, msm off, quiet off, xo off, wifi off, display off, backlight off, flash off");
  auto changed=[&](){
    const auto held=BoardLog::format(text,3,board);
    return history.changed(adc::snapshotOf(board,5000),held,true);
  };
  assert(changed());
  board.ch[1].pinHeld=false; assert(changed() && !changed()); // unknown pin readback, display changes from gpio12 to off
  board.ch[1].pinHeld=true; assert(changed() && !changed());
  ++board.rounds; assert(changed()); // starting -> running
  ++board.ch[0].last.milliC; assert(!changed());
  board.ch[0].last.milliC=45000; assert(changed() && !changed());
  board.ch[0].valid=false; assert(changed() && !changed());
  board.ch[0].enabled=false; assert(changed() && !changed());
  puts("PASS thermal: 9 original transitions, 6 quiet, per-sensor count and 5 s boundary; board rungs, critical and recovery");
}
