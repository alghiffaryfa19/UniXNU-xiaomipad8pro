// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of PianoBacklight's portable parts: BitI2c.h against a bit-level model of a KTZ8866 (address 0x11, register pointer with
// auto-increment, repeated-START reads, NACK for another address, clock stretching); Ktz8866.h's steps, levels and log limit; the
// Controller's register sequences on two register models (survey writes nothing; boot level; display off/on; steps and the floor;
// the lid; failures, retries and giving up; a missing IC; only 0x04/0x05/0x08 ever written, BL_EN bit 7 never, bits 5:0 kept); the
// whole stack (Controller over BitI2c over two bit-level ICs); PianoBacklightClient.h's KeyWatch.
//   c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. backlight_host.cpp -o /tmp/backlight_host && /tmp/backlight_host
#include "BitI2c.h"
#include "Ktz8866.h"
#include "Ktz8866Chip.h"
#include "NativeBrightness.h"
#include "PianoBacklightClient.h"
#include "../../include/PianoWakeFrameSync.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

using namespace pianobacklight;
using backlighttest::Chip;
using backlighttest::resetRegs;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static Chip gChip[2];
static unsigned gDelays;
static void cDelay(void *ctx, unsigned)
{
  ++gDelays;
  Chip *c = static_cast<Chip *>(ctx);
  if (c->holding && !--c->holding) { c->sclLow = false; c->update(); }
}

static void testI2c()
{
  Chip &c = gChip[0];
  resetRegs(c.reg);
  BitI2c bus;
  bus.configure(c.lines(cDelay), 5, 2000);
  uint8_t v = 0;
  const uint8_t id = kRegId;
  CHECK(bus.writeRead(kAddress, &id, 1, &v, 1) == I2c::ok && v == 0x21);
  CHECK(c.writes.empty());
  const uint8_t w[2] = {kRegBrtMsb, 0x73};
  CHECK(bus.write(kAddress, w, 2) == I2c::ok);
  CHECK(c.writes.size() == 1 && c.writes[0].first == kRegBrtMsb && c.writes[0].second == 0x73 && c.reg[kRegBrtMsb] == 0x73);
  // Auto-increment: two bytes read from 0x04.
  uint8_t two[2] = {};
  const uint8_t lsb = kRegBrtLsb;
  CHECK(bus.writeRead(kAddress, &lsb, 1, two, 2) == I2c::ok && two[0] == 0x07 && two[1] == 0x73);
  // Clock stretching after the address; nobody at 0x12.
  c.stretch = 30;
  CHECK(bus.writeRead(kAddress, &id, 1, &v, 1) == I2c::ok && v == 0x21);
  c.stretch = 0;
  CHECK(bus.write(0x12, w, 2) == I2c::nackAddress);
  CHECK(c.writes.size() == 1);
  CHECK(c.stops >= 5);
  // All bytes ACKed, but SCL never went high for STOP. Leave both lines released.
  c.writes.clear();
  c.holdAfterWrite = 10000;
  CHECK(bus.write(kAddress, w, 2) == I2c::stretchTimeout && c.writes.size() == 1);
  CHECK(c.mSda && c.mScl);
  c = Chip();
  resetRegs(c.reg);
  c.releaseSdaAfterClocks = 20;
  CHECK(bus.writeRead(kAddress, &id, 1, &v, 1) == I2c::busBusy && c.writes.empty());
  c.releaseSdaAfterClocks = 3;
  CHECK(bus.writeRead(kAddress, &id, 1, &v, 1) == I2c::ok && v == 0x21);
  CHECK(c.mSda && c.mScl && c.sda() && c.scl());
}

// ------------------------------------------------------------------------------------------------------------- steps, levels, log limit
static void testSteps()
{
  Steps s;
  s.build(128, false);
  const uint16_t expected[] = {128, 161, 203, 256, 322, 406, 512, 645, 812, 1024, 1290, 1625, 2047};
  CHECK(s.count() == sizeof expected / sizeof expected[0]);
  for (unsigned i = 0; i < s.count() && i < 13; ++i) CHECK(s.at(i) == expected[i]);
  for (unsigned i = 1; i < s.count(); ++i) CHECK(s.at(i) > s.at(i - 1));
  CHECK(s.up(128) == 161 && s.up(150) == 161 && s.up(1500) == 1625 && s.up(1625) == 2047 && s.up(2047) == 2047);
  CHECK(s.down(2047) == 1625 && s.down(1500) == 1290 && s.down(161) == 128 && s.down(128) == 128 && s.down(140) == 128);
  CHECK(s.down(100) == 100);   // under the floor (found so): "down" never raises it
  CHECK(s.up(100) == 128);
  s.build(64, false);
  CHECK(s.at(0) == 64 && s.at(1) == 81 && s.at(s.count() - 1) == 2047);
  s.build(128, true);
  CHECK(s.count() == 17 && s.at(0) == 128 && s.at(16) == 2047 && s.at(8) == 128 + (1919 * 8 + 8) / 16);
  CHECK(codeForPercent(45, 128) == 921 && codeForPercent(0, 128) == 128 && codeForPercent(100, 128) == 2047 && codeForPercent(250, 128) == 2047);
  CHECK(codeForPercent(3, 128) == 128);
  CHECK(codeForPercent(0, UINT16_MAX) == kFullScale);
  CHECK(queuedSteps(-19, -2) == -20 && queuedSteps(19, 2) == 20);
  CHECK(queuedSteps(-20, INT32_MIN) == -20 && queuedSteps(20, INT32_MAX) == 20);
  CHECK(queuedSteps(-20, INT64_MAX) == 20 && queuedSteps(20, INT64_MIN) == -20);
  CHECK(queuedSteps(4, -2) == 2);
  for (unsigned code = 0; code <= kFullScale; ++code)
    CHECK(codeOf(uint8_t((code & 7u) | 0xf8u), uint8_t(code >> 3)) == code);
  CHECK(percentOf(2047) == 100 && percentOf(921) == 45 && percentOf(0) == 0);
  CHECK(rampUs(0) == 512 && rampUs(1) == 1000 && rampUs(4) == 8000 && rampUs(15) == 16384000 && rampUs(0x10) == 512);
  CHECK(idIsKtz8866(0x21) && idIsKtz8866(0x20) && !idIsKtz8866(0xff) && !idIsKtz8866(0x00) && !idIsKtz8866(0x61));
  CHECK(enableValue(0x3f, true) == 0x7f && enableValue(0x7f, false) == 0x3f && enableValue(0xff, true) == 0x7f && enableValue(0x15, false) == 0x15);
  CHECK(writable(0x04) && writable(0x05) && writable(0x08) && !writable(0x09) && !writable(0x0f) && !writable(0x15) && !writable(0x02));

  LogLimit l(3, 1000);
  uint32_t d = 0;
  CHECK(l.allow(0, &d) && d == 0);
  CHECK(l.allow(10, &d) && l.allow(20, &d));
  CHECK(!l.allow(30, &d) && !l.allow(40, &d));
  CHECK(l.allow(1000, &d) && d == 2);
  CHECK(l.allow(1001, &d) && d == 0);
}

// ------------------------------------------------------------------------------------------------------------- register-level model
struct Model final : Ics {
  uint8_t reg[kIcs][kRegCount];
  bool present[kIcs] = {true, true};
  bool deaf[kIcs] = {false, false};   // writes acknowledged, not taken
  int failWrites[kIcs] = {0, 0};   // the next N writes of the IC are not acknowledged (-1: all)
  struct Access {
    unsigned ic;
    bool write;
    uint8_t reg, value;
    bool operator==(const Access &) const = default;
  };
  std::map<std::pair<unsigned, uint8_t>, std::vector<int>> readReplies;   // per-register overrides, -1 for NACK
  std::vector<Access> trace;
  std::vector<std::string> lines;
  bool inBurst = false;
  unsigned bursts = 0;
  uint64_t now = 0;
  Model() { resetRegs(reg[0]); resetRegs(reg[1]); }
  bool read(unsigned ic, uint8_t r, uint8_t *v) override
  {
    inBurst = true;
    if (!present[ic]) return false;
    *v = reg[ic][r];
    auto reply = readReplies.find({ic, r});
    if (reply != readReplies.end() && !reply->second.empty()) {
      const int next = reply->second.front();
      reply->second.erase(reply->second.begin());
      if (next < 0) return false;
      *v = uint8_t(next);
    }
    if (r == kRegFlag) reg[ic][r] = 0;   // cleared by the read
    trace.push_back({ic, false, r, *v});
    return true;
  }
  bool write(unsigned ic, uint8_t r, uint8_t v) override
  {
    inBurst = true;
    if (!present[ic]) return false;
    if (failWrites[ic]) {
      if (failWrites[ic] > 0) --failWrites[ic];
      return false;
    }
    trace.push_back({ic, true, r, v});
    if (deaf[ic]) return true;
    if (r == kRegEn && (v & kEnSoftReset)) resetRegs(reg[ic]);
    else reg[ic][r] = v;
    return true;
  }
  void done() override { if (inBurst) ++bursts; inBurst = false; }
  void log(const char *line) override { lines.push_back(line); if (std::getenv("BACKLIGHT_VERBOSE")) std::printf("  | %s\n", line); }
  uint64_t nowMs() override { return now += 5; }
  std::vector<Access> writes() const { std::vector<Access> w; for (const Access &a : trace) if (a.write) w.push_back(a); return w; }
  uint16_t code(unsigned ic) const { return codeOf(reg[ic][kRegBrtLsb], reg[ic][kRegBrtMsb]); }
  bool lit(unsigned ic) const { return reg[ic][kRegEn] & kEnBacklight; }
  void setFound(unsigned ic, uint16_t code, bool lit, uint8_t sinks = 0x3f)
  {
    reg[ic][kRegBrtLsb] = uint8_t(code & 7);
    reg[ic][kRegBrtMsb] = uint8_t(code >> 3);
    reg[ic][kRegEn] = uint8_t(sinks | (lit ? kEnBacklight : 0));
  }
  bool logged(const char *needle) const
  {
    for (const std::string &l : lines) if (l.find(needle) != std::string::npos) return true;
    return false;
  }
};

// Every write ever made: one of the three registers, BL_EN without bit 7, an MSB at or above the floor's.
static void checkWhitelist(const Model &m, uint16_t floor)
{
  for (const Model::Access &a : m.trace) {
    if (!a.write) continue;
    CHECK(writable(a.reg));
    if (a.reg == kRegEn) CHECK(!(a.value & kEnSoftReset) && (a.value & kEnSinks) == 0x3f);
    if (a.reg == kRegBrtMsb) CHECK(a.value >= (floor >> 3));
  }
}

static Config config(uint32_t percent = 45, bool force = false, bool lid = false)
{
  Config c;
  c.floor = 128;
  c.bootPercent = percent;
  c.bootForce = force;
  c.lidWatch = lid;
  return c;
}

static void testSurvey()
{
  Model m;
  m.setFound(0, 1500, true, 0x3f);
  m.setFound(1, 1500, true, 0x3f);
  m.reg[0][kRegFlag] = 0x02;
  Controller c(m);
  c.configure(config());
  CHECK(c.survey());
  CHECK(m.writes().empty());
  CHECK(m.bursts == 1 && !m.inBurst);
  CHECK(c.ic(0).foundCode == 1500 && c.ic(0).foundLit && c.ic(1).foundCode == 1500);
  CHECK(m.reg[0][kRegFlag] == 0x02);   // FLAG not read by default
  for (const Model::Access &a : m.trace) CHECK(a.reg != kRegFlag);
  CHECK(m.logged("survey primary: ID 0x21 (KTZ8866, device field 4)"));
  CHECK(m.logged("OVP 40.0 V") && m.logged("linear mapping") && m.logged("code 1500 (73 %"));
  CHECK(m.logged("full scale 30.0 mA per sink") && m.logged("ramps 0x14 0x44 (on 8000 us, off 8000 us)"));

  Model f;
  f.reg[1][kRegFlag] = 0x82;
  Controller cf(f);
  Config cfgFlags = config();
  cfgFlags.readFlags = true;
  cf.configure(cfgFlags);
  CHECK(cf.survey());
  CHECK(f.reg[1][kRegFlag] == 0 && f.logged("FLAG 0x82 LED short BL OVP (now cleared)"));

  // A missing secondary: survey false, start refused, nothing ever written whatever happens.
  Model g;
  g.present[1] = false;
  Controller cg(g);
  cg.configure(config());
  CHECK(!cg.survey());
  CHECK(!cg.start());
  CHECK(g.logged("control: OFF, the secondary did not answer"));
  cg.display(true, 1, 1);
  cg.display(false, 0, 1);
  cg.step(3, "test");
  cg.percent(80, "test");
  cg.retry();
  CHECK(g.writes().empty());
  // Something that is not a KTZ8866 at 0x11.
  Model h;
  h.reg[0][kRegId] = 0xff;
  Controller ch(h);
  ch.configure(config());
  CHECK(!ch.survey() && !ch.start() && h.writes().empty());
}

static void testBootLevel()
{
  // Found high (1500 = 73 %): lowered to 45 % (921), LSB then MSB, primary then secondary; BL_EN already set: not written.
  Model m;
  m.setFound(0, 1500, true);
  m.setFound(1, 1500, true);
  Controller c(m);
  c.configure(config());
  c.survey();
  CHECK(c.start());
  auto w = m.writes();
  CHECK(w.size() == 4);
  if (w.size() == 4) {
    CHECK(w[0].ic == 0 && w[0].reg == kRegBrtLsb && w[0].value == (921 & 7));
    CHECK(w[1].ic == 0 && w[1].reg == kRegBrtMsb && w[1].value == (921 >> 3));
    CHECK(w[2].ic == 1 && w[2].reg == kRegBrtLsb && w[3].ic == 1 && w[3].reg == kRegBrtMsb);
  }
  CHECK(m.code(0) == 921 && m.code(1) == 921 && m.lit(0) && m.lit(1));
  CHECK(m.logged("boot level: found code 1500 (73 %), set 921 (45 %"));
  CHECK(m.logged("write primary: BL_BRT_LSB 0x04 = 0x01, BL_BRT_MSB 0x05 = 0x73: code 921 (45 %), was 1500; read back ok"));
  CHECK(!m.inBurst && !c.pending());
  checkWhitelist(m, 128);

  // Found moderate (600): kept, nothing written.
  Model k;
  k.setFound(0, 600, true);
  k.setFound(1, 600, true);
  Controller ck(k);
  ck.configure(config());
  ck.survey();
  CHECK(ck.start() && k.writes().empty() && ck.code() == 600);
  CHECK(k.logged("not above 921 (45 %): kept"));

  // piano-backlight-level=30 given: set even though lower... and higher.
  Model g;
  g.setFound(0, 300, true);
  g.setFound(1, 300, true);
  Controller cg(g);
  cg.configure(config(30, true));
  cg.survey();
  CHECK(cg.start() && g.code(0) == codeForPercent(30, 128) && g.code(1) == codeForPercent(30, 128));

  // piano-backlight-level=0: as found, even when high.
  Model a;
  a.setFound(0, 2047, true);
  a.setFound(1, 2047, true);
  Controller ca(a);
  ca.configure(config(0));
  ca.survey();
  CHECK(ca.start() && a.writes().empty() && a.logged("boot level: as found, code 2047"));

  // Different codes on the two ICs (both under the cap): both get the primary's.
  Model d;
  d.setFound(0, 700, true);
  d.setFound(1, 650, true);
  Controller cd(d);
  cd.configure(config());
  cd.survey();
  CHECK(cd.start() && d.code(1) == 700 && d.writes().size() == 2 && d.logged("the ICs hold different codes (700, 650)"));

  // Found dark (BL_EN clear): turned on, code first, then BL_EN (bits 5:0 kept).
  Model o;
  o.setFound(0, 800, false);
  o.setFound(1, 800, false);
  Controller co(o);
  co.configure(config());
  co.survey();
  CHECK(co.start() && o.lit(0) && o.lit(1) && o.reg[0][kRegEn] == 0x7f);
  auto wo = o.writes();
  CHECK(wo.size() == 2 && wo[0].reg == kRegEn && wo[0].value == 0x7f && wo[1].reg == kRegEn);
  CHECK(o.logged("found the backlight OFF"));
  checkWhitelist(o, 128);

  // Found code 0 with BL_EN set (the IC's own off): raised to the boot level.
  Model z;
  z.setFound(0, 0, true);
  z.setFound(1, 0, true);
  Controller cz(z);
  cz.configure(config());
  cz.survey();
  CHECK(cz.start() && z.code(0) == 921 && z.code(1) == 921);
}

static void testDisplayAndSteps()
{
  Model m;
  m.setFound(0, 812, true);
  m.setFound(1, 812, true);
  Controller c(m);
  c.configure(config());
  c.survey();
  CHECK(c.start() && m.writes().empty());
  // Off before the first on (boot): ignored.
  c.display(false, 0, 0);
  CHECK(m.writes().empty() && m.lit(0) && m.logged("before the first on: ignored"));
  c.display(true, 1, 1);
  CHECK(m.writes().empty());
  // Display sleep: BL_EN cleared on both (sinks kept), the code untouched.
  const size_t before = m.trace.size();
  c.display(false, 1, 0);
  auto w = m.writes();
  CHECK(w.size() == 2 && w[0].ic == 0 && w[0].reg == kRegEn && w[0].value == 0x3f && w[1].ic == 1 && w[1].value == 0x3f);
  CHECK(!m.lit(0) && !m.lit(1) && m.code(0) == 812 && m.code(1) == 812);
  CHECK(m.trace.size() - before == 6);   // per IC: read BL_EN, write it, read it back
  CHECK(m.logged("write primary: BL_EN 0x08 = 0x3f (was 0x7f): backlight OFF, sinks 0x3f kept; read back ok"));
  // A second off changes nothing.
  c.display(false, 1, 0);
  CHECK(m.writes().size() == 2);
  // A step while dark: remembered, not written.
  c.step(1, "test keys");
  CHECK(m.writes().size() == 2 && c.code() == 1024 && m.logged("(applied when the backlight is on again)"));
  // Wake: verify the new code on both ICs before enabling either.
  c.display(true, 1, 1);
  w = m.writes();
  CHECK(w.size() == 8);
  if (w.size() == 8) {
    CHECK(w[2].ic == 0 && w[2].reg == kRegBrtLsb && w[3].reg == kRegBrtMsb);
    CHECK(w[4].ic == 1 && w[4].reg == kRegBrtLsb && w[5].reg == kRegBrtMsb);
    CHECK(w[6].ic == 0 && w[6].reg == kRegEn && w[6].value == 0x7f);
    CHECK(w[7].ic == 1 && w[7].reg == kRegEn && w[7].value == 0x7f);
  }
  CHECK(m.lit(0) && m.lit(1) && m.code(0) == 1024 && m.code(1) == 1024);
  // Steps: up to full scale and no further, down to the floor and no further.
  for (int i = 0; i < 10; ++i) c.step(1, "test keys");
  CHECK(m.code(0) == 2047 && m.code(1) == 2047 && m.logged("(full scale)"));
  c.step(-20, "test keys");
  CHECK(m.code(0) == 128 && m.code(1) == 128);
  m.now += 20000;   // a new log window (the steps above used this one up)
  c.step(-1, "test keys");
  CHECK(m.code(0) == 128 && m.logged("(the floor)") && m.logged("write/step lines not logged)"));
  c.step(2, "test keys");
  CHECK(m.code(0) == 203);
  c.percent(100, "test");
  CHECK(m.code(0) == 2047 && m.code(1) == 2047);
  c.percent(1, "test");
  CHECK(m.code(0) == 128);
  CHECK(!m.inBurst);
  checkWhitelist(m, 128);
  // The log limit: many steps in a short time leave a count, not a flood.
  Model q;
  q.setFound(0, 812, true);
  q.setFound(1, 812, true);
  Controller cq(q);
  cq.configure(config());
  cq.survey();
  cq.start();
  const size_t lines = q.lines.size();
  for (int i = 0; i < 40; ++i) cq.step(i % 2 ? 1 : -1, "flood");
  CHECK(q.lines.size() - lines <= 24);
}

static void testLid()
{
  // Not watched: nothing written on a closed lid.
  Model m;
  m.setFound(0, 812, true);
  m.setFound(1, 812, true);
  Controller c(m);
  c.configure(config());
  c.survey();
  c.start();
  c.lid(0);
  CHECK(m.writes().empty() && m.logged("lid closed (not acted on: piano-backlight-lid=0)"));
  // Watched: closed -> off, open -> on; with the display off the open lid does not light it.
  Model n;
  n.setFound(0, 812, true);
  n.setFound(1, 812, true);
  Controller d(n);
  d.configure(config(45, false, true));
  d.survey();
  d.start();
  d.lid(1);
  CHECK(n.writes().empty());
  d.lid(0);
  CHECK(!n.lit(0) && !n.lit(1));
  d.lid(1);
  CHECK(n.lit(0) && n.lit(1));
  d.display(true, 1, 1);
  d.display(false, 1, 0);
  CHECK(!n.lit(0));
  d.lid(0);
  d.lid(1);
  CHECK(!n.lit(0) && !n.lit(1));
  d.display(true, 1, 1);
  CHECK(n.lit(0) && n.lit(1));
  d.lid(-1);   // unknown counts as open
  CHECK(n.lit(0));
  checkWhitelist(n, 128);
}

// A system sleep (setPowerState off / on, docs/power.md 4): dark whatever the display says, then back to what the display and the
// lid want; the code kept or the newest one; a failed off retried; nothing but BL_EN and the code ever written.
static void testResumeObservations()
{
  for (bool displayOn : {false, true}) {
    for (int hall : {0, 1}) {
      Model m;
      m.setFound(0, 812, true);
      m.setFound(1, 812, true);
      Controller c(m);
      c.configure(config(45, false, true));
      c.survey();
      CHECK(c.start());
      c.display(true, 1, 1);     // last periodic property read
      c.sleep(true);
      c.display(false, 0, 0);   // only the callout saw the down transition
      const size_t blankWrites = m.writes().size();
      CHECK(c.displayChanged(displayOn) == displayOn && c.displayWasOff());
      if (c.displayChanged(displayOn)) c.display(displayOn, 1, 1);
      c.lid(hall);
      c.manualCode(1200, "queued while asleep");
      CHECK(m.writes().size() == blankWrites && c.bothDark());
      c.sleep(false);
      CHECK(c.bothLit() == (displayOn && hall == 1));
      if (c.bothLit()) CHECK(m.code(0) == 1200 && m.code(1) == 1200);
      else CHECK(m.writes().size() == blankWrites);
      CHECK(!c.displayChanged(displayOn));
    }
  }
}

static void testSleep()
{
  Model m;
  m.setFound(0, 812, true);
  m.setFound(1, 812, true);
  Controller c(m);
  c.configure(config(45, false, true));
  c.survey();
  c.start();
  c.display(true, 1, 1);
  CHECK(m.lit(0) && m.lit(1));
  // off: BL_EN cleared on both, the code kept
  c.sleep(true);
  CHECK(!m.lit(0) && !m.lit(1) && m.code(0) == 812 && m.code(1) == 812 && c.asleep() && !c.pending());
  CHECK(m.logged("system sleep: the backlight off on both ICs (BL_EN cleared, the code kept; HWEN untouched)"));
  const size_t writes = m.writes().size();
  c.sleep(true);   // a second off: nothing
  CHECK(m.writes().size() == writes);
  // while asleep: the display path, a step and the lid light nothing (the step's code is kept for the wake)
  c.display(true, 1, 1);
  c.lid(1);
  c.step(1, "test keys");
  CHECK(!m.lit(0) && !m.lit(1) && m.writes().size() == writes && c.code() == 1024);
  // on: the newest code first, then BL_EN, on both
  c.sleep(false);
  CHECK(m.lit(0) && m.lit(1) && m.code(0) == 1024 && m.code(1) == 1024 && !c.asleep());
  CHECK(m.logged("system wake: the backlight as before the sleep"));
  // the display went off during the sleep (IOMFB's system power state): the wake leaves it dark until the display's on
  c.sleep(true);
  c.display(false, 0, 0);
  c.sleep(false);
  CHECK(!m.lit(0) && !m.lit(1) && m.logged("system wake: the backlight stays off (the display or the lid wants it so)"));
  c.display(true, 1, 1);
  CHECK(m.lit(0) && m.lit(1));
  // the lid closed during the sleep (piano-backlight-lid=1): dark after the wake too
  c.sleep(true);
  c.lid(0);
  c.sleep(false);
  CHECK(!m.lit(0) && !m.lit(1));
  c.lid(1);
  CHECK(m.lit(0) && m.lit(1));
  // an IC that refuses the off write: pending, a retry takes it (the kext retries twice before acknowledging)
  m.failWrites[1] = 1;
  c.sleep(true);
  CHECK(!m.lit(0) && m.lit(1) && c.pending());
  c.retry();
  CHECK(!m.lit(1) && !c.pending());
  c.sleep(false);
  CHECK(m.lit(0) && m.lit(1));
  // the wake before the first display on (a sleep during boot): the boot screen's rule holds, lit as found
  Model b;
  b.setFound(0, 812, true);
  b.setFound(1, 812, true);
  Controller cb(b);
  cb.configure(config());
  cb.survey();
  cb.start();
  cb.sleep(true);
  CHECK(!b.lit(0) && !b.lit(1));
  cb.display(false, 0, 0);   // before the first on: ignored
  cb.sleep(false);
  CHECK(b.lit(0) && b.lit(1));
  checkWhitelist(m, 128);
  checkWhitelist(b, 128);
  // not controlling (a missing IC): a sleep writes nothing
  Model x;
  x.present[1] = false;
  Controller cx(x);
  cx.configure(config());
  cx.survey();
  cx.start();
  cx.sleep(true);
  cx.sleep(false);
  CHECK(x.writes().empty());
}

static void testFailures()
{
  // The secondary refuses one write: the primary goes dark, the secondary stays lit until a retry.
  Model m;
  m.setFound(0, 812, true);
  m.setFound(1, 812, true);
  Controller c(m);
  c.configure(config());
  c.survey();
  c.start();
  c.display(true, 1, 1);
  m.failWrites[1] = 1;
  c.display(false, 1, 0);
  CHECK(!m.lit(0) && m.lit(1) && c.pending());
  CHECK(m.logged("write secondary: BL_EN 0x08 = 0x3f (was 0x7f): backlight OFF, sinks 0x3f kept; WRITE FAILED"));
  c.retry();
  CHECK(!m.lit(1) && !c.pending());
  // A bus that stays dead: control stops after the error limit; no write afterwards.
  m.failWrites[1] = -1;
  c.display(true, 1, 1);
  for (int i = 0; i < 20; ++i) c.retry();
  CHECK(!c.controlling() && m.logged("control: OFF after 8 failed attempts in a row"));
  const size_t writes = m.writes().size();
  m.failWrites[1] = 0;
  c.display(false, 1, 0);
  c.step(1, "test");
  c.retry();
  CHECK(m.writes().size() == writes);
  // A read-back that differs (the IC acknowledged but did not take the code) counts as a failure and is retried.
  Model r;
  r.setFound(0, 812, true);
  r.setFound(1, 812, true);
  Controller cr(r);
  cr.configure(config(30, true));
  cr.survey();
  r.deaf[1] = true;
  cr.start();
  CHECK(r.code(0) == 812 && r.code(1) == 812 && cr.pending() && r.logged("READ BACK DIFFERS"));
  r.deaf[1] = false;
  cr.retry();
  CHECK(r.code(1) == codeForPercent(30, 128) && !cr.pending() && cr.controlling());
}

static void testPairRecovery()
{
  for (unsigned failing = 0; failing < kIcs; ++failing) {
    Model m;
    m.setFound(0, 812, true);
    m.setFound(1, 812, true);
    Controller c(m);
    CHECK(c.survey() && c.start());
    c.display(true, 1, 1);
    m.readReplies[{failing, kRegBrtMsb}] = {-1};  // the new code took, but we could not verify it
    c.manualCode(1600, "test");
    CHECK(c.pending() && m.lit(0) && m.lit(1) && m.code(0) == 812 && m.code(1) == 812);
    c.manualCode(812, "superseding request");
    CHECK(!c.pending() && m.code(0) == 812 && m.code(1) == 812);

    c.display(false, 1, 0);
    c.manualCode(1600, "while dark");
    m.failWrites[failing] = 1;
    c.display(true, 1, 1);
    CHECK(c.pending() && !m.lit(0) && !m.lit(1));
    c.retry();
    CHECK(!c.pending() && m.lit(0) && m.lit(1) && m.code(0) == 1600 && m.code(1) == 1600);

    m.readReplies[{failing, kRegEn}] = {kEnSinks | kEnBacklight, -1};  // off took before its readback failed
    c.sleep(true);
    CHECK(c.pending() && !c.bothDark() && !m.lit(0) && !m.lit(1));
    c.retry();
    CHECK(!c.pending() && c.bothDark());
    c.sleep(false);
    CHECK(c.bothLit());

    c.display(false, 1, 0);
    m.readReplies[{failing, kRegEn}] = {kEnSinks, -1};  // enable took, but its readback failed
    c.display(true, 1, 1);
    CHECK(c.pending() && !m.lit(0) && !m.lit(1));
    c.display(false, 1, 0);
    CHECK(!c.pending() && !m.lit(0) && !m.lit(1));

    m.failWrites[failing] = -1;
    c.display(true, 1, 1);
    for (int i = 0; i < 8; ++i) c.retry();
    CHECK(!c.controlling() && !m.lit(0) && !m.lit(1));
    checkWhitelist(m, 128);
  }

  Model m;
  m.setFound(0, 812, true);
  m.setFound(1, 812, true);
  Controller c(m);
  CHECK(c.survey() && c.start());
  c.display(true, 1, 1);
  m.present[1] = false;
  c.manualCode(1600, "silent secondary");
  for (int i = 0; i < 8; ++i) c.retry();
  CHECK(!c.controlling() && m.lit(0) && m.lit(1) && m.code(0) == 812 && m.code(1) == 812);
  m.present[1] = true;
  c.sleep(true);
  CHECK(c.bothDark() && !m.lit(0) && !m.lit(1));
}

// ------------------------------------------------------------------------------------------------------------- the whole stack
struct Wire final : Ics {
  BitI2c bus[2];
  bool muxed[2] = {false, false};
  unsigned restores = 0;
  std::vector<std::string> lines;
  uint64_t now = 0;
  Wire()
  {
    for (unsigned i = 0; i < 2; ++i) bus[i].configure(gChip[i].lines(cDelay), 5, 2000);
  }
  bool read(unsigned ic, uint8_t reg, uint8_t *v) override
  {
    muxed[ic] = true;
    return bus[ic].writeRead(kAddress, &reg, 1, v, 1) == I2c::ok;
  }
  bool write(unsigned ic, uint8_t reg, uint8_t v) override
  {
    muxed[ic] = true;
    const uint8_t b[2] = {reg, v};
    return bus[ic].write(kAddress, b, 2) == I2c::ok;
  }
  void done() override
  {
    for (bool &m : muxed) if (m) { m = false; ++restores; }
  }
  void log(const char *line) override { lines.push_back(line); }
  uint64_t nowMs() override { return now += 3; }
};

static void testStack()
{
  for (Chip &c : gChip) {
    c = Chip();
    resetRegs(c.reg);
    c.reg[kRegBrtLsb] = 1500 & 7;
    c.reg[kRegBrtMsb] = 1500 >> 3;
    c.reg[kRegEn] = 0x7f;
  }
  gChip[1].stretch = 3;   // the secondary stretches the clock after its address
  Wire w;
  Controller c(w);
  c.configure(config());
  CHECK(c.survey());
  CHECK(gChip[0].writes.empty() && gChip[1].writes.empty() && w.restores == 2);
  CHECK(c.start());
  CHECK(codeOf(gChip[0].reg[kRegBrtLsb], gChip[0].reg[kRegBrtMsb]) == 921 && codeOf(gChip[1].reg[kRegBrtLsb], gChip[1].reg[kRegBrtMsb]) == 921);
  c.display(true, 1, 1);
  c.display(false, 1, 0);
  CHECK(gChip[0].reg[kRegEn] == 0x3f && gChip[1].reg[kRegEn] == 0x3f);
  c.display(true, 1, 1);
  CHECK(gChip[0].reg[kRegEn] == 0x7f && gChip[1].reg[kRegEn] == 0x7f);
  c.step(-1, "stack");
  CHECK(codeOf(gChip[1].reg[kRegBrtLsb], gChip[1].reg[kRegBrtMsb]) == 812);
  gChip[1].nackWriteReg = kRegBrtMsb;
  c.manualCode(1601, "stack data NACK");
  CHECK(c.pending() && c.bothLit());
  for (const Chip &chip : gChip) CHECK(codeOf(chip.reg[kRegBrtLsb], chip.reg[kRegBrtMsb]) == 812);
  c.retry();
  CHECK(!c.pending());
  for (const Chip &chip : gChip) CHECK(codeOf(chip.reg[kRegBrtLsb], chip.reg[kRegBrtMsb]) == 1601);
  for (const Chip &chip : gChip)
    for (auto [reg, value] : chip.writes) {
      CHECK(writable(reg));
      if (reg == kRegEn) CHECK(!(value & kEnSoftReset));
    }
  CHECK(gChip[0].lastSda && gChip[0].lastScl && gChip[1].lastSda && gChip[1].lastScl);   // both buses idle
  CHECK(!w.muxed[0] && !w.muxed[1]);
}

// ------------------------------------------------------------------------------------------------------------- the producers' side
static void testKeys()
{
  KeyWatch k;
  CHECK(k.consumer(kUsageBrightnessUp) == 1);
  CHECK(k.consumer(kUsageBrightnessUp) == 0);   // the same report again: no second step
  CHECK(k.consumer(0) == 0);
  CHECK(k.consumer(kUsageBrightnessDown) == -1);
  CHECK(k.consumer(0xe9) == 0 && k.consumer(0) == 0);
  CHECK(k.consumer(kUsageBrightnessUp) == 1 && k.consumer(kUsageBrightnessDown) == -1);
  uint8_t r[9] = {5, 0, 0, 0, 0, 0, 0, 0, 0};
  CHECK(k.keyboard(r) == 0);
  r[3] = kUsageKey2;
  CHECK(k.keyboard(r) == 0);   // 2 without Right Ctrl
  r[1] = kModRightCtrl;
  CHECK(k.keyboard(r) == 1);   // the combo became true (Ctrl after the key counts too)
  CHECK(k.keyboard(r) == 0);
  r[3] = 0;
  CHECK(k.keyboard(r) == 0);
  r[4] = kUsageKey2;
  CHECK(k.keyboard(r) == 1);
  CHECK(k.keyboard(r) == 0);
  r[5] = kUsageKey1;
  CHECK(k.keyboard(r) == -1);
  r[4] = r[5] = 0;
  CHECK(k.keyboard(r) == 0);
  r[1] = 0x01;   // left Ctrl is not the combo
  r[3] = kUsageKey1;
  CHECK(k.keyboard(r) == 0);
}

// piano-backlight-auto=1 (Config::autoAllowed): ambient targets through PianoAuto's AmbientBacklight.h. Without it nothing changes.
static void testAmbient()
{
  using pianoauto::Ambient;
  {
    Model m;
    m.setFound(0, 812, true);
    m.setFound(1, 812, true);
    Controller c(m);
    c.configure(config());
    c.survey();
    CHECK(c.start());
    CHECK(!c.ambient(500, 400, "test light") && !c.automatic(true, "test") && m.writes().empty() && !c.ambientState().automatic());
    c.step(1, "test keys");
    CHECK(m.code(0) == 1024 && !m.logged("automatic"));
  }
  Model m;
  m.setFound(0, 812, true);
  m.setFound(1, 812, true);
  Config cf = config();
  cf.autoAllowed = true;
  Controller c(m);
  c.configure(cf);
  c.survey();
  CHECK(c.start());
  c.display(true, 1, 1);
  // The first target: automatic mode, the curve's code on both ICs, its writes not logged one by one.
  CHECK(c.ambient(370, 300, "test light") && c.ambientState().automatic());
  CHECK(m.code(0) == 757 && m.code(1) == 757 && m.logged("automatic brightness: on (test light): 300 lux, target 370 permille"));
  CHECK(!m.logged("code 757 (37 %)"));
  // The keys in automatic mode shift the curve by the ladder's step; the offset stays as the room changes.
  c.step(1, "test keys");
  CHECK(c.ambientState().offset() == 1 && m.code(0) == 954 && m.logged("in automatic mode: offset 0 -> 1, code 757 -> 954"));
  CHECK(c.ambient(500, 400, "test light") && m.code(0) == 1290 && m.code(1) == 1290);   // 1024 one step up: the ladder's 1290
  // Dark (display asleep): a target is kept, nothing written; the wake lights the newest.
  c.display(false, 1, 0);
  const size_t before = m.writes().size();
  CHECK(!c.ambient(240, 100, "test light") && m.writes().size() == before && !m.lit(0) &&
        !c.ambientState().valid() && c.ambientState().requested());
  c.display(true, 1, 1);
  CHECK(m.lit(0) && !c.autoActive());
  CHECK(c.ambient(240, 100, "fresh wake sample") && c.autoActive() &&
        m.code(0) == Ambient::shift(Ambient::codeForPermille(240, 128), 1, 128, false));
  // One summary line per 10 s while targets come (retry(), every second in the kext, flushes it).
  m.now += 11000;
  c.retry();
  CHECK(m.logged("ambient: 3 targets in "));
  // An explicit level: manual, targets only recorded; the property re-enters with the last target and the offset.
  c.percent(50, "setProperties");
  CHECK(!c.ambientState().automatic() && m.code(0) == codeForPercent(50, 128) &&
        m.logged("automatic brightness: off, a level was set by setProperties"));
  CHECK(c.ambient(800, 3000, "test light") && m.code(0) == codeForPercent(50, 128));
  CHECK(c.automatic(true, "setProperties") && !c.ambientState().automatic() && c.ambientState().requested());
  CHECK(c.ambient(800, 3000, "fresh auto sample") && c.autoActive() &&
        m.code(0) == Ambient::shift(Ambient::codeForPermille(800, 128), 1, 128, false));
  // -1: the sensor leaves, the code stays; the keys step the ladder again.
  const uint16_t kept = m.code(0);
  CHECK(c.ambient(-1, 0, "test light") && !c.ambientState().automatic() && c.autoFault() && c.ambientState().requested() && m.code(0) == kept &&
        m.logged("automatic brightness: off (test light left it)"));
  Steps ladder;
  ladder.build(128, false);
  c.step(1, "test keys");
  CHECK(m.code(0) == ladder.up(kept));
  CHECK(c.automatic(true, "fault retry") && !c.autoActive());
  c.ambient(900, 5000, "late fault sample");
  CHECK(!c.autoActive() && c.autoFault());
  CHECK(!m.inBurst);
  checkWhitelist(m, 128);
}

static void testAmbientReadbackFault()
{
  Model m;
  Controller c(m);
  Config cfg = config();
  cfg.autoAllowed = true;
  cfg.errorLimit = 3;
  c.configure(cfg);
  CHECK(c.survey() && c.start());
  const uint16_t old = c.ic(1).code;
  const uint32_t good = c.ic(1).codeReadbacks;
  m.deaf[1] = true;
  c.ambient(800, 3000, "fault test");
  CHECK(c.ic(0).code == old && c.ic(0).codeReadbacks > 0);
  CHECK(c.ic(1).code == old && c.ic(1).codeReadbacks == good + 1 && c.ic(1).errors > 0);
  CHECK(!c.autoActive() && c.controlling());
  m.deaf[1] = false;
  c.retry();
  CHECK(c.autoActive() && c.ic(1).code == c.code() && c.ic(1).codeReadbacks == good + 2);
  m.deaf[1] = true;
  c.ambient(500, 400, "persistent fault");
  c.retry();
  c.retry();
  CHECK(!c.controlling() && c.autoFault() && !c.autoActive());
  CHECK(!c.automatic(true, "cannot restore control"));
  checkWhitelist(m, 128);
}

static void testAmbientSnapshots()
{
  Model m;
  Controller c(m);
  Config cfg = config();
  cfg.autoAllowed = true;
  c.configure(cfg);
  CHECK(c.survey() && c.start());
  c.display(true, 1, 1);
  CHECK(c.ambientSnapshot(1, 1, 500, 400) && c.autoActive());
  c.display(false, 1, 0);
  CHECK(c.bothDark() && !c.ambientState().valid());
  CHECK(!c.ambientSnapshot(2, 1, 500, 400));
  c.display(true, 1, 1);
  CHECK(c.bothLit() && !c.autoActive());
  CHECK(!c.ambientSnapshot(3, 1, 500, 400) && !c.autoActive());
  c.sleep(true);
  CHECK(!c.ambientSnapshot(4, 2, 500, 400) && !c.autoActive());
  c.sleep(false);
  CHECK(c.ambientSnapshot(4, 2, 500, 400) && c.autoActive());
  CHECK(!c.ambientSnapshot(3, 1, 900, 9000) && c.code() == 1024);
  CHECK(!c.ambientSnapshot(5, 2, 1001, UINT32_MAX) && c.code() == 1024);
}

struct NativePropertyRecord {
  std::map<std::string, std::vector<uint32_t>> ranges;
  std::map<std::string, uint32_t> numbers, scalars;
  std::map<std::string, std::vector<int32_t>> blobs;
  std::string name;
  bool range(const char *key, uint32_t min, uint32_t max, uint32_t value)
  {
    ranges[key] = {min, max, value};
    return true;
  }
  bool number(const char *key, uint32_t value) { numbers[key] = value; return true; }
  bool scalar(const char *key, uint32_t value) { scalars[key] = value; return true; }
  bool data(const char *key, const void *bytes, unsigned size)
  {
    CHECK(size % sizeof(int32_t) == 0);
    const auto *values = static_cast<const int32_t *>(bytes);
    blobs[key] = {values, values + size / sizeof(int32_t)};
    return true;
  }
  bool commit(const char *key) { name = key; return true; }
};

static void testNativeBrightness()
{
  for (const uint16_t floor : {32, 128, 921, 1024}) {
    const NativeBrightness adapter(floor);
    uint16_t code = 0;
    uint32_t prior = 0;
    for (uint16_t expected = floor; expected <= kFullScale; ++expected) {
      const uint32_t value = adapter.milliNits(expected);
      CHECK(value > prior);
      CHECK(adapter.decode((uint64_t(value) * 65536 + 500) / 1000, code) && code == expected);
      prior = value;
    }
    CHECK(prior == 500000);
    CHECK(!adapter.decode((adapter.minNits() << 16) - 1, code));
    CHECK(!adapter.decode((500u << 16) + 1, code));
    CHECK(!adapter.decode(uint32_t(-65536), code));
    CHECK(!adapter.decode((1ull << 32) | (500u << 16), code));
    NativePropertyRecord params, calibration;
    CHECK(adapter.parameters(params, 1400));
    CHECK(params.name == "IODisplayParameters" && params.ranges.size() == 2);
    CHECK((params.ranges.at("brightness") == std::vector<uint32_t>{floor, 2047, 1400}));
    CHECK((params.ranges.at("BrightnessMilliNits") ==
           std::vector<uint32_t>{1000 * adapter.minNits(), 500000, adapter.milliNits(1400)}));
    CHECK(adapter.calibration(calibration) && calibration.name == "backlight-calibration-parameters");
    const auto &samples = calibration.blobs.at("backlight-marketing-table");
    CHECK(samples.size() == 3 && samples[0] > 0 && samples[0] < samples[1] && samples[1] < samples[2]);
    CHECK(calibration.blobs.at("LmaxProduct").size() == 1 && calibration.blobs.at("LmaxProduct")[0] == samples[2]);
    CHECK(calibration.scalars.at("LminProduct") == adapter.minNits() && calibration.scalars.at("LmidProduct") == adapter.midNits());
    CHECK(calibration.numbers.size() == 6 && calibration.numbers.at("lMidPanel") == uint32_t(samples[1]));
  }
  CHECK(nativeWriter(false, true, "com.apple.WindowServer"));
  {   // 2026-11-20: WindowServer's stream: settle, follow, the user's move
    NativeIntent i;
    i.reset(1000);
    CHECK(i.classify(10 << 16, 1100) == NativeIntent::kFollow);    // the power-on ramp, inside the settle time
    CHECK(i.classify(140 << 16, 3000) == NativeIntent::kFollow);
    CHECK(i.classify(141 << 16, 6000) == NativeIntent::kFollow);   // < 2 % of the settled 140
    CHECK(i.classify(100 << 16, 6100) == NativeIntent::kUserMove);
    CHECK(i.classify(99 << 16, 6150) == NativeIntent::kFollow);    // the drag goes on from its new place
    CHECK(i.classify(60 << 16, 6200) == NativeIntent::kUserMove);
    i.reset(7000);
    CHECK(i.classify(140 << 16, 7100) == NativeIntent::kFollow);
    NativeIntent fresh;   // never reset: the first request starts the settle time
    CHECK(fresh.classify(50 << 16, 100000) == NativeIntent::kFollow);
    CHECK(fresh.classify(200 << 16, 101000) == NativeIntent::kFollow);
    CHECK(fresh.classify(100 << 16, 105000) == NativeIntent::kUserMove);
    {   // 2026-11-21 (SLIDER-INIT.md): an announced sync; CoreBrightness's commit of the panel's level is its echo, not a move
      NativeIntent s;
      s.reset(0);
      CHECK(s.classify(600 << 16, 100) == NativeIntent::kFollow);       // CoreBrightness's stale preference at boot (600 nits)
      CHECK(s.classify(600 << 16, 9000) == NativeIntent::kFollow);
      s.expect(26 << 16, 10000);                                        // the daemon gives it the automatic level, 26 nits
      CHECK(s.classify(26 << 16, 10030) == NativeIntent::kFollow);      // the echo: 600 -> 26 is not the user's move
      CHECK(s.syncs() == 1 && s.echoes() == 1 && s.missed() == 0);
      CHECK(s.classify(int64_t(26.3 * 65536), 11000) == NativeIntent::kFollow);   // the anchor moved to the echo
      CHECK(s.classify(80 << 16, 12000) == NativeIntent::kUserMove);   // the user's drag still counts after the window
      s.expect(10 << 16, 20000);                                        // a ramp to the echo: all follows, the window closes there
      CHECK(s.classify(60 << 16, 20010) == NativeIntent::kFollow);
      CHECK(s.classify(30 << 16, 20020) == NativeIntent::kFollow);
      CHECK(s.classify(int64_t(10.2 * 65536), 20030) == NativeIntent::kFollow && s.echoes() == 2);
      CHECK(s.classify(30 << 16, 20040) == NativeIntent::kUserMove);   // closed by the echo: a move again at once
      s.expect(50 << 16, 30000);                                        // no echo within the window
      CHECK(s.classify(50 << 16, 30000 + NativeIntent::kExpectMs) == NativeIntent::kUserMove);   // 30 -> 50 after the window
      CHECK(s.missed() == 1 && s.echoes() == 2 && s.syncs() == 3);
      s.expect(40 << 16, 40000);
      s.expect(41 << 16, 40100);                                        // replaced before its echo: the first one is missed
      CHECK(s.missed() == 2 && s.syncs() == 5);
      CHECK(s.classify(41 << 16, 40150) == NativeIntent::kFollow && s.echoes() == 3);
      NativeIntent cold;   // never reset: a sync before any request still makes its echo a follow
      cold.expect(5 << 16, 50000);
      CHECK(cold.classify(5 << 16, 50010) == NativeIntent::kFollow && cold.echoes() == 1);
      s.expect(80 << 16, 50000);
      s.cancelSync();   // a power boundary invalidates an outstanding announcement
      CHECK(s.classify(80 << 16, 50010) == NativeIntent::kUserMove && s.echoes() == 3 && s.missed() == 3);
      CHECK(std::strcmp(kNativeSync, "piano-backlight-sync") == 0);
    }
    {
      NativeIntent native;
      CHECK(native.classify(150 << 16, 0) == NativeIntent::kFollow);
      const auto move = native.classify(172 << 16, 9000);
      CHECK(move == NativeIntent::kUserMove);
      CHECK(streamChoice(move, true, false) == StreamChoice::automaticTrim);
      CHECK(streamChoice(move, true, true) == StreamChoice::follow);
      CHECK(streamChoice(NativeIntent::kFollow, true, false) == StreamChoice::follow);
      CHECK(streamChoice(move, false, true) == StreamChoice::manualLevel);
      native.moved(200 << 16);
      CHECK(native.classify(201 << 16, 30000) == NativeIntent::kFollow);
      Lease lease;
      CHECK(!lease.active(0));
      lease.set(120, 1000);
      CHECK(lease.active(120999) && !lease.active(121000));
      lease.set(0, 5000);
      CHECK(!lease.active(5000));
      lease.set(100000, 0);
      CHECK(lease.active(kManagedMaxS * 1000 - 1) && !lease.active(kManagedMaxS * 1000));
      CHECK(std::strcmp(kNativeManaged, "piano-backlight-managed") == 0 && std::strcmp(kNativeMoved, "piano-backlight-moved") == 0);
    }
    CHECK(std::strcmp(kNativeOverride, "force-brightness-control") == 0);
    auto bitsOf = [](double d) { uint64_t b; std::memcpy(&b, &d, 8); return b; };   // 2026-11-21: the swap record's double
    CHECK(nitsFixedFromDouble(bitsOf(13.3572)) == int32_t(13.3572 * 65536));
    CHECK(nitsFixedFromDouble(bitsOf(448.484)) == int32_t(448.484 * 65536));
    CHECK(nitsFixedFromDouble(bitsOf(600.0)) == 600 << 16 && nitsFixedFromDouble(bitsOf(0.5)) == 1 << 15);
    CHECK(nitsFixedFromDouble(bitsOf(0.0)) == 0 && nitsFixedFromDouble(bitsOf(-5.0)) == 0);
    CHECK(nitsFixedFromDouble(bitsOf(1e12)) == INT32_MAX && nitsFixedFromDouble(bitsOf(1e-12)) == 0);
    CHECK(nitsFixedFromDouble(0x7ff8000000000000ull) == 0 && nitsFixedFromDouble(0x7ff0000000000000ull) == 0);
  }
  CHECK(nativeWriter(true, false, nullptr));
  CHECK(!nativeWriter(false, false, "com.apple.WindowServer"));
  CHECK(!nativeWriter(false, true, "com.apple.WindowServer.other"));
  CHECK(!nativeWriter(false, true, nullptr));

  Model m;
  Controller ctl(m);
  Config cfg;
  cfg.autoAllowed = true;
  ctl.configure(cfg);
  CHECK(ctl.survey() && ctl.start());
  const NativeBrightness adapter(cfg.floor);
  ctl.ambient(450, 200, "test");
  CHECK(ctl.autoActive());
  uint16_t applied = 0;
  CHECK(adapter.applied(ctl, applied));
  const uint16_t previous = applied;
  m.deaf[1] = true;
  ctl.manualCode(1600, kNativeRequest);
  CHECK(!ctl.ambientState().requested());
  CHECK(ctl.ic(0).code == previous && ctl.ic(1).code == previous);
  CHECK(!adapter.applied(ctl, applied) && applied == previous);
  m.deaf[1] = false;
  ctl.retry();
  CHECK(adapter.applied(ctl, applied) && applied == 1600 && !ctl.autoActive());
  ctl.sleep(true);
  ctl.manualCode(1500, kNativeRequest);
  CHECK(!adapter.applied(ctl, applied) && applied == 1600);
  ctl.sleep(false);
  CHECK(adapter.applied(ctl, applied) && applied == 1500);
  ctl.automatic(true, "test");
  ctl.ambient(550, 500, "test");
  CHECK(ctl.autoActive() && adapter.applied(ctl, applied) && applied != 1500);
}

static void testAndroidBrightness()
{
  CHECK(sizeof pa_sdr_points / sizeof pa_sdr_points[0] == 613);
  uint32_t crc = ~0u;
  for (const auto &pair : pa_sdr_points) {
    CHECK(pa_sdr_code_at_dbv(pair[0]) == pair[1]);
    for (uint16_t word : pair)
      for (unsigned i = 0; i < 16; ++i) {
        const uint32_t carry = (crc ^ word) & 1;
        crc = (crc >> 1) ^ (carry ? 0xedb88320u : 0);
        word >>= 1;
      }
  }
  CHECK(~crc == PA_SDR_MAP_CRC);
  for (uint16_t dbv = PA_SDR_MIN_DBV; dbv <= PA_SDR_MAX_DBV; ++dbv) {
    const uint16_t code = pa_sdr_code_at_dbv(dbv);
    CHECK(code >= PA_SDR_MIN_CODE && code <= PA_SDR_MAX_CODE);
    CHECK(code >= pa_sdr_code_at_dbv(dbv - 1));
    CHECK(pa_sdr_code(pa_sdr_fixed_for_code(code)) == code);
  }
  CHECK(pa_sdr_millinits(pa_sdr_fixed_for_code(347)) == 4492);  // DBV 15..16 midpoint
  CHECK(pa_sdr_fixed_for_code(1952) == 600u << 16);
  for (uint16_t floor = PA_SDR_MIN_CODE; floor <= 1024; ++floor) {
    const NativeBrightness adapter(floor, PA_SDR_MAX_CODE, true);
    const uint32_t min = adapter.milliNits(floor);
    uint16_t code = 0;
    CHECK(adapter.decode(uint32_t((uint64_t(min) << 16) / 1000), code) && code == floor);
  }
  for (uint16_t floor : {128, 921}) {
    const uint16_t lo = floor < PA_SDR_MIN_CODE ? uint16_t(PA_SDR_MIN_CODE) : floor;
    const NativeBrightness ref(lo, PA_SDR_MAX_CODE, true), control(lo, PA_SDR_MAX_CODE, false);
    CHECK(ref.minFixed() == control.minFixed());
    CHECK(ref.milliNits(lo) > (floor == 128 ? 2000u : 25000u));
    CHECK(ref.milliNits(lo) < (floor == 128 ? 2400u : 27000u));
    for (const auto &adapter : {ref, control}) {
      uint16_t code = 0;
      CHECK(!adapter.decode(adapter.minFixed() - 1, code));
      CHECK(adapter.decode(adapter.minFixed(), code) && code == lo);
      CHECK(adapter.decode(600u << 16, code) && code == PA_SDR_MAX_CODE);
      CHECK(!adapter.decode((600u << 16) + 1, code));
      NativePropertyRecord params, calibration;
      CHECK(adapter.parameters(params, 1500) && adapter.calibration(calibration));
      CHECK((params.ranges.at("brightness") == std::vector<uint32_t>{lo, PA_SDR_MAX_CODE, 1500}));
      CHECK((params.ranges.at("BrightnessMilliNits") ==
             std::vector<uint32_t>{adapter.milliNits(lo), 600000, adapter.milliNits(1500)}));
      const auto &samples = calibration.blobs.at("backlight-marketing-table");
      CHECK(uint32_t(samples[0]) == adapter.minFixed() && samples[2] == 600 << 16);
      CHECK((calibration.blobs.at("LmaxProduct") == std::vector<int32_t>{600 << 16}));
      CHECK(calibration.numbers.at("lMinPanel") == adapter.minFixed());
      for (uint16_t i = lo + 1; i <= PA_SDR_MAX_CODE; ++i)
        CHECK(adapter.milliNits(i) >= adapter.milliNits(i - 1));
    }
    uint16_t curved = 0, linear = 0;
    CHECK(ref.decode(100u << 16, curved) && control.decode(100u << 16, linear));
    CHECK(curved > 1300 && curved < 1400 && linear < curved);
  }
  for (unsigned mismatch = 0; mismatch < 5; ++mismatch) {
    Model model;
    for (unsigned i = 0; i < 2; ++i) {
      model.reg[i][kRegCfg1] &= ~(kCfg1LinearMap | kCfg1PwmEnable);
      model.setFound(i, 2047, true);
    }
    if (mismatch == 1) model.reg[1][kRegCfg1] |= kCfg1LinearMap;
    if (mismatch == 2) model.reg[0][kRegCfg1] |= kCfg1PwmEnable;
    if (mismatch == 3) model.reg[1][kRegEn] ^= 1;
    if (mismatch == 4) model.reg[1][kRegIfs] ^= 0x08;
    Controller ctl(model);
    Config cfg = config(0);
    cfg.android = cfg.autoAllowed = true;
    ctl.configure(cfg);
    CHECK(ctl.survey() && ctl.start());
    CHECK(ctl.floor() == (mismatch ? 128 : PA_SDR_MIN_CODE));
    CHECK(ctl.ceiling() == (mismatch ? 2047 : PA_SDR_MAX_CODE));
    CHECK(ctl.code() == ctl.ceiling());
    ctl.ambient(1000, 12000, "test");
    ctl.step(10, "test");
    CHECK(ctl.code() == ctl.ceiling());
    ctl.percent(100, "test");
    ctl.manualCode(2047, "test");
    CHECK(ctl.code() == ctl.ceiling());
    for (const auto &write : model.writes()) CHECK(writable(write.reg));
  }
}

static Model qualifiedPwmPair();

static void testAutoFloor()
{
  using pianoauto::Ambient;
  const uint16_t defaultFloor = pa_sdr_code(kDefaultAutoFloorNits << 16);
  const uint16_t shoulder = pa_sdr_code(97u << 16);
  constexpr uint32_t dark = 122;  // 0 lux in the reference curve
  for (uint16_t floor : {defaultFloor, uint16_t(0), uint16_t(1200), kFullScale}) {
    Model m = qualifiedPwmPair();
    Controller ctl(m);
    Config cfg = config(0);
    cfg.android = cfg.autoAllowed = true;
    cfg.autoFloor = floor;
    ctl.configure(cfg);
    CHECK(ctl.survey() && ctl.start());
    CHECK(ctl.floor() == PA_SDR_MIN_CODE && ctl.ceiling() == PA_SDR_MAX_CODE);
    ctl.display(true, 1, 1);
    const NativeBrightness adapter(ctl.floor(), ctl.ceiling(), true);
    const Ambient &ambient = ctl.ambientState();
    const uint16_t expectedFloor = floor == 0 ? PA_SDR_MIN_CODE : floor > ctl.ceiling() ? ctl.ceiling() : floor;
    CHECK(ambient.autoFloor() == expectedFloor);

    CHECK(ctl.ambient(dark, 0, "PianoSensors") && ctl.autoActive());
    CHECK(ambient.lastTarget() == int32_t(dark) && ambient.lastLux() == 0);
    CHECK(m.code(0) == ambient.baseCode() && m.code(1) == m.code(0));
    const uint16_t darkCode = ctl.code();
    if (floor == defaultFloor) CHECK(darkCode == 989 && adapter.milliNits(darkCode) == 32127);
    if (!floor) CHECK(darkCode == 250 && adapter.milliNits(darkCode) == 3319);  // restore the original curve
    if (floor == kFullScale) CHECK(darkCode == PA_SDR_MAX_CODE);

    uint16_t previous = 0;
    for (uint32_t p = 0; p <= 1000; ++p) {
      CHECK(ctl.ambient(int32_t(p), 0, "curve sweep") && ctl.autoActive());
      const uint16_t raw = Ambient::codeForPermille(p, ctl.floor());
      const uint16_t code = ctl.code();
      CHECK(code >= expectedFloor && code >= previous && (p ? code - previous <= 3 : code == expectedFloor));
      if (raw >= shoulder && raw >= expectedFloor)
        CHECK(code == (raw > ctl.ceiling() ? ctl.ceiling() : raw));
      previous = code;
    }
    CHECK(m.code(0) == PA_SDR_MAX_CODE && m.code(1) == PA_SDR_MAX_CODE);

    CHECK(ctl.ambient(dark, 0, "PianoSensors") && ctl.code() == darkCode);
    uint16_t minCode = 0;
    CHECK(adapter.milliNits(ctl.floor()) == 2293 && adapter.decode(adapter.minFixed(), minCode) && minCode == ctl.floor());
    CHECK(ctl.userLevel(minCode, "slider", true) && ctl.autoActive() && m.code(0) == minCode && m.code(1) == minCode);
    CHECK(ctl.ambient(dark, 0, "PianoSensors") && ctl.code() == minCode);
    ctl.display(false, 1, 0);
    CHECK(ctl.bothDark());
    ctl.display(true, 1, 1);
    CHECK(ctl.ambient(dark, 0, "PianoSensors") && ctl.autoActive() && ctl.code() == minCode);
    ctl.manualCode(ctl.ceiling(), "slider");
    CHECK(!ctl.autoActive() && m.code(0) == ctl.ceiling() && m.code(1) == ctl.ceiling());
    ctl.manualCode(minCode, "slider");
    CHECK(m.code(0) == minCode && m.code(1) == minCode);
  }
}

// 2026-11-22 (AUTO-BRIGHT.md): the owner's hands-on on the installed v13.1y3 (14:44-14:48). Automatic mode at 27 lux (651 permille,
// code 1333 = 91.7 nits); at 14:47:32 Low Power Mode's eco factor took CoreBrightness from 91.575 to 64.103 nits, which the daemon
// reported as a move, and automatic mode ended until the next display power-on, so covering the sensor did nothing. Now each reported
// level keeps automatic mode and becomes the curve's trim: the panel shows it at once, and a darker or brighter room still moves it.
static void testUserLevel()
{
  using pianoauto::Ambient;
  Model m = qualifiedPwmPair();
  Controller c(m);
  Config cf = config(0);
  cf.floor = PA_SDR_MIN_CODE;
  cf.android = cf.autoAllowed = true;
  c.configure(cf);
  CHECK(c.survey() && c.start() && c.ceiling() == PA_SDR_MAX_CODE && c.exponential() && c.floor() == PA_SDR_MIN_CODE);
  c.display(true, 1, 1);
  CHECK(c.ambient(651, 27, "PianoSensors") && c.autoActive() && m.code(0) == 1333 && m.code(1) == 1333);
  const NativeBrightness adapter(c.floor(), c.ceiling(), true);
  auto codeOfNits = [&](double nits) {
    uint16_t code = 0;
    CHECK(adapter.decode(uint32_t(nits * 65536), code));
    return code;
  };
  auto expected = [&](uint32_t permille) {
    return Ambient::trimmed(Ambient::codeForPermille(permille, PA_SDR_MIN_CODE), c.ambientState().trim(), PA_SDR_MIN_CODE, true,
                            PA_SDR_MAX_CODE);
  };
  // the 14:47:32 report (Low Power Mode): automatic mode stays, the panel at the reported level, the trim below the curve
  const uint16_t eco = codeOfNits(64.103);
  CHECK(eco < 1333 && eco > 1100);
  CHECK(c.userLevel(eco, "piano-brightness-sync", true));
  CHECK(c.autoActive() && c.ambientState().requested() && m.code(0) == eco && m.code(1) == eco);
  CHECK(c.ambientState().trim() == int(eco) - 1333 && m.logged("automatic mode stays"));
  // covering the sensor (a darker room's target): the panel goes darker with the trim kept; uncovered: back to the user's level
  CHECK(c.ambient(450, 3, "PianoSensors") && c.autoActive() && m.code(0) == expected(450) && m.code(0) < eco);
  CHECK(c.ambient(651, 27, "PianoSensors") && m.code(0) == eco);
  // Low Power Mode off: CoreBrightness back at 91.575 nits, reported again: the trim back near zero
  CHECK(c.userLevel(codeOfNits(91.575), "piano-brightness-sync", true) && c.autoActive());
  CHECK(c.ambientState().trim() >= -2 && c.ambientState().trim() <= 2);
  // the slider to full in the dim room: full now, full in daylight, full again when the room is dim again
  CHECK(c.userLevel(PA_SDR_MAX_CODE, "piano-brightness-sync", true) && m.code(0) == PA_SDR_MAX_CODE && c.ambientState().trim() == 1952 - 1333);
  CHECK(c.ambient(1000, 11165, "PianoSensors") && m.code(0) == PA_SDR_MAX_CODE);
  CHECK(c.ambient(651, 27, "PianoSensors") && m.code(0) == PA_SDR_MAX_CODE);
  CHECK(c.ambient(200, 1, "PianoSensors") && m.code(0) == expected(200) && m.code(0) < PA_SDR_MAX_CODE);
  // a darker preference: the slider at 20 nits; the display off/on keeps it (the first fresh target gets the trim)
  const uint16_t dim = codeOfNits(20.0);
  CHECK(c.userLevel(dim, "piano-brightness-sync", true) && m.code(0) == dim && c.autoActive());
  const int trim = c.ambientState().trim();
  c.display(false, 1, 0);
  CHECK(!m.lit(0) && c.ambientState().requested() && !c.ambientState().valid());
  c.display(true, 1, 1);
  CHECK(c.ambient(651, 27, "fresh wake sample") && c.autoActive() && c.ambientState().trim() == trim && m.code(0) == expected(651));
  // a level before the session's first target (right after a power-on): shown at once, its trim taken at the next target
  c.display(false, 1, 0);
  c.display(true, 1, 1);
  CHECK(c.userLevel(900, "piano-brightness-sync", true) && m.code(0) == 900 && c.ambientState().pendingLevel() == 900);
  CHECK(m.logged("its trim at the next target"));
  CHECK(c.ambient(651, 27, "fresh wake sample") && c.autoActive() && m.code(0) == 900 && c.ambientState().trim() == 900 - 1333);
  CHECK(c.ambientState().pendingLevel() == 0);
  // the user's word: piano-backlight-auto=0 makes a reported level the manual level (the trim kept for later); =1 resumes with it
  CHECK(c.automatic(false, "setProperties") && !c.ambientState().requested());
  CHECK(!c.userLevel(1500, "piano-brightness-sync", true) && m.code(0) == 1500 && c.ambientState().trim() == 900 - 1333);
  CHECK(c.ambient(651, 27, "PianoSensors") && m.code(0) == 1500);                           // manual: targets only recorded
  CHECK(c.automatic(true, "setProperties") && c.ambient(651, 27, "fresh auto sample") && c.autoActive() && m.code(0) == 900);
  // a latched sensor fault: no trim (the level is the manual one)
  c.invalidateAmbient(true);
  CHECK(!c.userLevel(1200, "piano-brightness-sync", true) && m.code(0) == 1200 && c.ambientState().trim() == 900 - 1333);
  CHECK(!m.inBurst);
  checkWhitelist(m, PA_SDR_MIN_CODE);
  // the linear mapping: the trim is a ratio
  Model l;
  l.setFound(0, 812, true);
  l.setFound(1, 812, true);
  Controller lc(l);
  Config lf = config();
  lf.autoAllowed = true;
  lc.configure(lf);
  CHECK(lc.survey() && lc.start() && !lc.exponential());
  lc.display(true, 1, 1);
  CHECK(lc.ambient(500, 400, "test light") && l.code(0) == 1024);
  CHECK(lc.userLevel(512, "piano-brightness-sync", true) && l.code(0) == 512 && lc.ambientState().trim() == -512 && lc.autoActive());
  CHECK(lc.ambient(1000, 10000, "test light") && l.code(0) == 1024);                         // half of full scale
  CHECK(lc.ambient(250, 50, "test light") && l.code(0) == 256);
  CHECK(lc.ambient(1000, UINT32_MAX, "test light"));
  CHECK(lc.userLevel(1001, "slider", true) && l.code(0) == 1001 && lc.autoActive());
  lc.display(false, 1, 0);
  lc.step(1, "keys during display sleep");
  CHECK(!lc.ambientState().valid() && lc.ambientState().requested() && !l.lit(0));
  lc.display(true, 1, 1);
  CHECK(lc.ambient(500, 400, "fresh wake sample") && lc.autoActive());
  CHECK(lc.ambientState().offset() == 1 && l.code(0) > 501 && l.code(0) == l.code(1));

  Ambient narrow;
  narrow.configure(true, 32, false, 20);
  CHECK(narrow.target(0, 0) && narrow.adjust(kFullScale) && narrow.code() == kFullScale);
  CHECK(narrow.target(INT32_MAX, UINT32_MAX) && narrow.adjust(32) && narrow.code() == 32);
  CHECK(narrow.step(INT32_MIN) && narrow.code() == 32);
  CHECK(narrow.step(INT32_MAX) && narrow.code() >= 32 && narrow.code() <= kFullScale && narrow.automatic());
  checkWhitelist(l, 128);
}

// 2026-12-02 (RCA Part B): the boot default must land on the readable band of the live Android scale (75 % = code 1535,
// ~172 nits; the perceptual-mid 45 % read only ~26 declared nits), and a restored CoreBrightness preference arriving
// before this session's first valid ALS target and without real ownership (the stream's trim, not the daemon's report)
// must not overwrite it: it is held as the pending trim, taken at the first target. A daemon-reported move (real
// ownership) still shows at once, and the manual path is untouched.
static void testBootDefaultAndRestoreGuard()
{
  // The Config's own default (75): a found level above it (the qualified pair's full-scale leftover) is lowered onto the
  // readable band; a found 1390 below it is kept (the found rule is unchanged). The default itself is the new value.
  Model m = qualifiedPwmPair();
  Controller c(m);
  Config cf;
  cf.android = cf.autoAllowed = true;
  CHECK(cf.bootPercent == 75);
  c.configure(cf);
  CHECK(c.survey() && c.start());
  const uint16_t boot = codeForPercent(75, PA_SDR_MIN_CODE);
  CHECK(boot == 1535 && c.code() == boot && m.code(0) == boot && m.code(1) == boot);
  CHECK(m.logged("boot level: found code 2047 (100 %), set 1535 (75 %, piano-backlight-level default"));
  const NativeBrightness adapter(c.floor(), c.ceiling(), true);
  const uint32_t bootMillinits = adapter.milliNits(boot);
  CHECK(bootMillinits >= 150000 && bootMillinits <= 200000);   // the readable band (~172 nits)

  Model k = qualifiedPwmPair();
  k.setFound(0, 1390, true);
  k.setFound(1, 1390, true);
  Controller ck(k);
  ck.configure(cf);
  CHECK(ck.survey() && ck.start() && ck.code() == 1390);
  CHECK(adapter.milliNits(1390) >= 90000);   // the U-Boot leftover kept: ~109 nits, readable, not the old ~26

  c.display(true, 1, 1);
  // The stale low restore (~3.9 nits via the swap, classified a user move) before any ALS target and without the daemon:
  // held — the boot level stays on the panel, the level is the pending trim, nothing is written.
  const unsigned transactions = m.trace.size();
  uint16_t dim = 0;
  CHECK(adapter.decode(4u << 16, dim) && dim < boot);
  CHECK(c.userLevel(dim, "brightness-nits", false) && c.ambientState().requested());
  CHECK(c.code() == boot && m.code(0) == boot && m.code(1) == boot);
  CHECK(c.ambientState().pendingLevel() == dim);
  CHECK(m.trace.size() == transactions && m.logged("pending as its trim at the first target"));

  // A daemon-reported move before any target is real ownership: shown at once (the trim retaken at the next target).
  CHECK(c.userLevel(900, "piano-brightness-sync", true) && m.code(0) == 900 && c.ambientState().pendingLevel() == 900);
  CHECK(m.logged("its trim at the next target"));
  CHECK(!m.inBurst);
  checkWhitelist(m, PA_SDR_MIN_CODE);
}

static void setPwm(Model &m, unsigned ic, uint16_t duty) {
  m.reg[ic][kRegPwmLsb] = uint8_t(duty);
  m.reg[ic][kRegPwmMsb] = uint8_t(0xf8 | (duty >> 8));   // reserved high bits are outside PWM2DIG
}

static Model qualifiedPwmPair()
{
  Model m;
  for (unsigned i = 0; i < kIcs; ++i) {
    m.reg[i][kRegCfg1] = 0x53;
    m.reg[i][kRegIfs] = 0xd9;
    m.setFound(i, 2047, false);
    setPwm(m, i, 2047);
  }
  return m;
}

static void testPwmContract()
{
  for (uint16_t floor : {128, 921}) {
    Model m = qualifiedPwmPair();
    Controller ctl(m);
    Config cfg = config(0);
    cfg.floor = floor;
    cfg.android = cfg.autoAllowed = true;
    ctl.configure(cfg);
    CHECK(ctl.survey() && m.writes().empty());
    m.trace.clear();
    CHECK(ctl.start() && ctl.floor() == (floor == 128 ? 178 : 921) && ctl.ceiling() == 1952);
    CHECK(m.code(0) == 1952 && m.code(1) == 1952 && !ctl.pending());
    CHECK(m.reg[0][kRegCfg1] == 0x53 && m.reg[1][kRegCfg1] == 0x53);
    CHECK(m.logged("ic=primary cfg1=53 pwm_raw=07ff duty_permille=1000 stable=1 valid=1 context=boot"));
    CHECK(m.logged("ic=secondary cfg1=53 pwm_raw=07ff duty_permille=1000 stable=1 valid=1 context=boot"));
    CHECK(m.logged("contract=exp-pwm-full supported=1 reason=ok context=boot"));
    for (unsigned i = 0; i < kIcs; ++i) {
      const std::vector<Model::Access> expected = {
        {i, true, kRegBrtLsb, 0}, {i, true, kRegBrtMsb, 244}, {i, true, kRegEn, 0x7f},
      };
      std::vector<Model::Access> writes;
      for (const auto &w : m.writes())
        if (w.ic == i) writes.push_back(w);
      CHECK(writes == expected);
      CHECK(ctl.ic(i).codeReadbacks == 1 && ctl.ic(i).enableReadbacks == 1);
      unsigned pairs = 0;
      for (size_t r = 0; r + 1 < m.trace.size(); ++r) {
        const auto &a = m.trace[r];
        if (a.ic != i || a.write || a.reg != kRegPwmLsb) continue;
        const auto &b = m.trace[r + 1];
        CHECK(b.ic == i && !b.write && b.reg == kRegPwmMsb);
        ++pairs;
      }
      CHECK(pairs >= 2);
    }
    checkWhitelist(m, ctl.floor());

    // The same bounded-schema gate and snapshot used by serve() and publishState().
    const NativeBrightness schema(ctl.floor(), ctl.ceiling());
    const uint32_t revision = schema.initialRevision();
    NativePropertyRecord snapshot;
    CHECK(publishAmbientSnapshot(snapshot, ctl, revision, true));
    CHECK(snapshot.name == pianoauto::kPropertyAmbientSnapshot);
    CHECK((snapshot.numbers == std::map<std::string, uint32_t>{
      {"curve", 1}, {"revision", 1}, {"floor", ctl.floor()}, {"target", uint32_t(-1)}, {"lux", 0}, {"valid", 0}, {"fault", 0},
    }));
    NativeBrightness reference(ctl.floor(), ctl.ceiling(), true);
    uint16_t code = 0;
    CHECK(revision == 1 && schema.maxFixed() == 600u << 16);
    const pianoauto::AmbientVersion sample{1, snapshot.numbers["revision"], snapshot.numbers["curve"]};
    CHECK(sample.newer(revision, 1, 0));
    CHECK(!sample.newer(revision + 1, 1, 0) && !sample.newer(revision, 0, 0) && !sample.newer(revision, 1, 1));
    CHECK(ctl.ambient(1000, 12000, "fresh reference ALS") && ctl.autoActive() && ctl.code() == 1952);
    CHECK(publishAmbientSnapshot(snapshot, ctl, revision, true));
    CHECK(snapshot.numbers["target"] == 1000 && snapshot.numbers["lux"] == 12000 && snapshot.numbers["valid"] == 1);
    CHECK(reference.decode(100u << 16, code) && code == pa_sdr_code(100u << 16));
    ctl.manualCode(code, kNativeRequest);
    CHECK(!ctl.ambientState().requested() && !ctl.autoActive());
    CHECK(m.logged("contract=exp-pwm-full supported=1 reason=ok context=apply"));
    CHECK(ctl.automatic(true, "test") && !ctl.autoActive());
    CHECK(ctl.ambient(800, 3000, "fresh reference ALS") && ctl.autoActive());
    ctl.sleep(true);
    CHECK(!ctl.autoActive() && !ctl.ambientState().valid());
    setPwm(m, 1, 2046);
    ctl.sleep(false);
    CHECK(m.logged("contract=exp-pwm-full supported=0 reason=pwm-not-full context=wake"));
    CHECK(!ctl.pwmQualified());
    CHECK(ctl.floor() == (floor == 128 ? 178 : 921) && ctl.ceiling() == 1952);
    m.readReplies[{0, kRegPwmMsb}] = {-1};
    ctl.percent(75, "test");
    CHECK(m.logged("contract=exp-pwm-full supported=0 reason=pwm-read context=apply"));
    CHECK(!ctl.pwmQualified());
    setPwm(m, 1, 2047);
    ctl.percent(76, "test");
    CHECK(m.lines.back().find("contract=exp-pwm-full supported=1 reason=ok context=apply") != std::string::npos);
    CHECK(ctl.pwmQualified());
    m.reg[1][kRegCfg1] = 0x57;
    ctl.percent(76, "same code");
    CHECK(!ctl.pwmQualified() && m.logged("supported=0 reason=mode context=apply"));
    CHECK(m.reg[1][kRegCfg1] == 0x57 && ctl.ceiling() == 1952);
    m.reg[1][kRegCfg1] = 0x53;
    ctl.display(true, 1, 1);
    ctl.display(false, 1, 0);
    ctl.sleep(true);
    ctl.sleep(false);
    CHECK(!m.logged("supported=1 reason=ok context=wake"));
    ctl.display(true, 1, 1);
    CHECK(ctl.pwmQualified() && m.logged("supported=1 reason=ok context=wake"));
    CHECK(!m.inBurst);
    for (const auto &line : m.lines)
      if (line.find("PianoBacklightPWMV1") == 0)
        CHECK(line.size() + sizeof("PianoBacklight: \n") < 200);
  }
}

static void testPwmRefusal()
{
  // Each refusal must leave the same register writes, applied codes and published schema as Android mode disabled.
  auto check = [](Model m, uint16_t floor, const char *reason, const char *receipt = nullptr) {
    Model legacy = m;
    Controller actual(m), expected(legacy);
    Config cfg = config(0, false, true);
    cfg.floor = floor;
    cfg.autoAllowed = true;
    expected.configure(cfg);
    cfg.android = true;
    actual.configure(cfg);
    for (Controller *ctl : {&actual, &expected}) {
      CHECK(ctl->survey());
      CHECK(ctl->start() && ctl->floor() == floor && ctl->ceiling() == 2047);
      ctl->step(-2, "test");
      ctl->ambient(450, 400, "test");
      ctl->step(1, "test");
      ctl->lid(0);
      ctl->percent(35, "test");
      ctl->lid(1);
      ctl->sleep(true);
      ctl->sleep(false);
    }
    const NativeBrightness fallback(actual.floor(), actual.ceiling()), old(expected.floor(), expected.ceiling());
    NativePropertyRecord a, b, ca, cb, snapshot;
    CHECK(fallback.initialRevision() == 0 && fallback.maxFixed() == 500u << 16);
    CHECK(!publishAmbientSnapshot(snapshot, actual, fallback.initialRevision(), true) && snapshot.numbers.empty());
    CHECK(fallback.parameters(a, actual.code()) && old.parameters(b, expected.code()));
    CHECK(fallback.calibration(ca) && old.calibration(cb));
    CHECK(a.name == b.name && a.ranges == b.ranges && ca.name == cb.name);
    CHECK(ca.numbers == cb.numbers && ca.blobs == cb.blobs && ca.scalars == cb.scalars);
    CHECK(m.writes() == legacy.writes() && std::memcmp(m.reg, legacy.reg, sizeof m.reg) == 0);
    CHECK(actual.errors() == expected.errors() && !m.inBurst);
    CHECK(m.logged(reason));
    if (receipt) CHECK(m.logged(receipt));
  };
  for (uint16_t floor : {128, 921}) {
    Model m = qualifiedPwmPair();
    setPwm(m, 0, 2046);
    check(m, floor, "supported=0 reason=pwm-not-full context=boot", "pwm_raw=07fe duty_permille=999 stable=1 valid=1");
    setPwm(m, 1, 2046);
    check(m, floor, "supported=0 reason=pwm-not-full context=boot");
    setPwm(m, 0, 0);
    setPwm(m, 1, 0);
    check(m, floor, "supported=0 reason=pwm-not-full context=boot", "pwm_raw=0000 duty_permille=0 stable=1 valid=1");
    m = qualifiedPwmPair();
    m.readReplies[{0, kRegPwmLsb}] = {0xff, 0xfe, 0xff};   // survey full, fresh pair changes
    check(m, floor, "supported=0 reason=pwm-unstable context=boot", "stable=0 valid=1 context=boot");
    m = qualifiedPwmPair();
    m.readReplies[{1, kRegPwmMsb}] = {0xff, 0xff, -1};   // survey and first sample succeed
    check(m, floor, "supported=0 reason=pwm-read context=boot", "stable=0 valid=0 context=boot");
    m = qualifiedPwmPair();
    m.readReplies[{1, kRegCfg1}] = {0x53, 0x57};   // fresh check supersedes the survey
    check(m, floor, "supported=0 reason=mode context=boot");
    for (uint8_t wrongMode : {0x52, 0x57, 0x5b, 0x73}) {
      m = qualifiedPwmPair();
      m.reg[1][kRegCfg1] = wrongMode;
      check(m, floor, "supported=0 reason=mode context=boot");
    }
    for (uint8_t reg : {kRegEn, kRegIfs, kRegOpt2}) {
      m = qualifiedPwmPair();
      m.reg[1][reg] ^= 1;
      check(m, floor, "supported=0 reason=current context=boot");
    }
    m = qualifiedPwmPair();
    m.reg[0][kRegIfs] = m.reg[1][kRegIfs] = 0xf9;
    check(m, floor, "supported=0 reason=current context=boot");
  }
  Model m = qualifiedPwmPair();
  for (unsigned i = 0; i < kIcs; ++i) {
    m.reg[i][kRegCfg1] = 0x52;
    setPwm(m, i, 0);
  }
  Controller ctl(m);
  Config cfg = config(0);
  cfg.android = true;
  ctl.configure(cfg);
  CHECK(ctl.survey() && ctl.start() && ctl.ceiling() == 1952);
  CHECK(m.logged("contract=exp-pwm-off supported=1 reason=ok context=boot"));

  Model unavailable = qualifiedPwmPair();
  unavailable.readReplies[{1, kRegPwmMsb}] = {-1, -1, -1};
  Controller fallback(unavailable);
  fallback.configure(cfg);
  CHECK(fallback.survey() && fallback.start() && fallback.ceiling() == 2047 && fallback.floor() == 128);
  CHECK(unavailable.logged("supported=0 reason=pwm-read context=boot"));
  CHECK(unavailable.code(0) == 2047 && unavailable.code(1) == 2047 && !fallback.pending());
  checkWhitelist(unavailable, fallback.floor());
}

// piano-brightness-hbm=1 and piano-brightness-floor (2026-11-30, the gap-brightness study's ONE changes A and C's arg
// form): the tier's nits mapping, the gate's entry/exit by lux, hold time and temperature, the controller's ceiling and
// write bounds, the slider's unchanged SDR top, and the floor argument's schema (178 = stock's 2-nit lowest lit code).
static void testHbm()
{
  using pianoauto::HbmGate;
  using pianoauto::HbmConfig;
  // The tier's nits: strictly increasing 1953..2047, the linear 600..800 round trip, the SDR side untouched.
  CHECK(pa_hbm_millinits(PA_HBM_MIN_CODE) == 600000 && pa_hbm_millinits(PA_HBM_MAX_CODE) == 800000);
  uint32_t prior = 0;
  for (uint16_t code = uint16_t(PA_HBM_MIN_CODE + 1); code < PA_HBM_MAX_CODE; ++code) {
    const uint32_t milli = pa_hbm_millinits(code);
    CHECK(milli > prior && milli > 600000 && milli < 800000);
    CHECK(pa_hbm_code_for_fixed(pa_hbm_fixed_for_code(code)) == code);
    CHECK(pa_hbm_code_for_fixed((uint64_t(milli) * 65536 + 500) / 1000) == code);
    prior = milli;
  }
  CHECK(pa_hbm_fixed_for_code(PA_SDR_MAX_CODE) == 600u << 16 && pa_hbm_fixed_for_code(PA_HBM_MAX_CODE) == 800u << 16);
  CHECK(pa_hbm_code_for_fixed(600u << 16) == PA_SDR_MAX_CODE && pa_hbm_code_for_fixed(800u << 16) == PA_HBM_MAX_CODE);
  CHECK(pa_hbm_code_for_fixed((600u << 16) - 1) == PA_SDR_MAX_CODE);

  // The gate: fake time, entry by lux with a working guard, the 60 s minimum hold, hysteresis, the 1800 s hold,
  // the 600 s rest and a re-entry, the thermal guard, a lost reading, the auto path left.
  {
    HbmGate g;
    g.configure(true, HbmConfig{});
    HbmGate off;
    off.configure(false);
    CHECK(!off.target(20000, true, false, 1000) && !off.open());
    CHECK(!g.target(12000, false, false, 1000) && !g.open());      // no guard reading: no entry (conservative)
    CHECK(!g.target(12000, true, true, 1500) && !g.open());        // 45 C: blocked
    CHECK(g.target(12000, true, false, 2000) && g.open());         // 28 C: entered
    CHECK(g.entries() == 1);
    CHECK(g.target(8000, true, false, 3000) && g.open());          // between exit 5000 and enter 10000: kept
    CHECK(g.target(4999, true, false, 30000) && g.open());         // inside the 60 s minimum hold: the dip is kept
    CHECK(!g.target(4999, true, false, 62000));                    // past the minimum: the lux exit
    CHECK(!g.open() && g.lastExit() == HbmGate::Exit::lux && g.exits(HbmGate::Exit::lux) == 1);
    CHECK(!g.target(6000, true, false, 62000) && !g.open());       // between exit and enter: stays closed
    CHECK(g.target(12000, true, false, 63000) && g.entries() == 2);
    CHECK(!g.thermal(28000, true, 63000 + PA_HBM_HOLD_MS));        // the hold's timeout (the poll re-evaluates)
    CHECK(!g.open() && g.lastExit() == HbmGate::Exit::timeout && g.exits(HbmGate::Exit::timeout) == 1);
    CHECK(!g.target(12000, true, false, 63000 + PA_HBM_HOLD_MS + 1000) && !g.open());   // still resting
    CHECK(!g.thermal(28000, true, 63000 + PA_HBM_HOLD_MS + PA_HBM_REST_MS - 2000) && !g.open());
    CHECK(!g.target(8000, true, false, 63000 + PA_HBM_HOLD_MS + PA_HBM_REST_MS - 1000) && !g.open());  // a dimmer target: kept
    CHECK(!g.thermal(28000, true, 63000 + PA_HBM_HOLD_MS + PA_HBM_REST_MS) && !g.open());              // rest over, 8000 lux: no re-entry
    CHECK(g.target(12000, true, false, 63000 + PA_HBM_HOLD_MS + PA_HBM_REST_MS + 500) && g.entries() == 3);  // bright: in
    CHECK(!g.thermal(40000, true, 63000 + PA_HBM_HOLD_MS + PA_HBM_REST_MS + 1000));     // the guard: 40 C exits
    CHECK(!g.open() && g.lastExit() == HbmGate::Exit::thermal && g.exits(HbmGate::Exit::thermal) == 1);
    CHECK(!g.target(12000, true, true, 63000 + PA_HBM_HOLD_MS + PA_HBM_REST_MS + 2000) && !g.open());   // hot: blocked
    CHECK(g.target(12000, true, false, 63000 + PA_HBM_HOLD_MS + PA_HBM_REST_MS + 3000) && g.entries() == 4);
    CHECK(!g.thermal(0, false, 63000 + PA_HBM_HOLD_MS + PA_HBM_REST_MS + 4000) && !g.open());           // reading lost
    CHECK(g.lastExit() == HbmGate::Exit::thermal);
    CHECK(g.target(12000, true, false, 63000 + PA_HBM_HOLD_MS + PA_HBM_REST_MS + 5000) && g.open());
    g.close();                                                     // the automatic path left
    CHECK(!g.open() && g.lastExit() == HbmGate::Exit::autoPath && g.exits(HbmGate::Exit::autoPath) == 1);
    CHECK(g.exits(HbmGate::Exit::lux) == 1 && g.exits(HbmGate::Exit::timeout) == 1);
    CHECK(!g.thermal(28000, true, 63000 + PA_HBM_HOLD_MS + PA_HBM_REST_MS + 6000) && !g.open());        // no session
    HbmGate tuned;
    tuned.configure(true, HbmConfig{30000, 20000, 100000, 50000, 10000, 45000});   // the owner's stock-strict variant
    CHECK(tuned.target(30000, true, false, 0) && tuned.open());
    CHECK(tuned.target(20000, true, false, 9000) && tuned.open());
    CHECK(!tuned.target(19999, true, false, 20000) && tuned.exits(HbmGate::Exit::lux) == 1);
  }

  // The controller, args off: bright light keeps the SDR ceiling and the log silent (the map byte-identical).
  {
    Model m = qualifiedPwmPair();
    Controller c(m);
    Config cfg = config(0);
    cfg.android = cfg.autoAllowed = true;
    c.configure(cfg);
    CHECK(c.survey() && c.start() && c.ceiling() == PA_SDR_MAX_CODE && !c.hbmArmed());
    c.display(true, 1, 1);
    c.thermal(28000, true);                                        // a no-op when the tier is not armed
    CHECK(c.ambient(1000, 20000, "PianoSensors") && c.autoActive());
    CHECK(c.code() == PA_SDR_MAX_CODE && m.code(0) == PA_SDR_MAX_CODE && !m.logged("HBM:"));
    CHECK(c.hbmGate().entries() == 0);
    checkWhitelist(m, c.floor());
  }

  // The controller, the tier on: entry at 20000 lux to code 2047 = 800000 millinits; exits by lux, hold and guard;
  // the slider's top and a percent level stay at the SDR ceiling.
  {
    Model m = qualifiedPwmPair();
    Controller c(m);
    Config cfg = config(0);
    cfg.android = cfg.autoAllowed = true;
    cfg.hbm = true;
    c.configure(cfg);
    CHECK(c.survey() && c.start() && c.hbmArmed() && !c.hbmOpen());
    CHECK(m.logged("HBM tier: armed, codes 1953..2047 above the 600-nit SDR ceiling"));
    c.display(true, 1, 1);
    CHECK(c.ambient(1000, 20000, "PianoSensors"));                 // no guard reading yet: no entry
    CHECK(c.code() == PA_SDR_MAX_CODE && !c.hbmOpen() && !m.logged("HBM: entered"));
    c.thermal(28000, true);                                        // the poll alone does not enter
    CHECK(!c.hbmOpen());
    CHECK(c.ambient(1000, 20000, "PianoSensors") && c.hbmOpen());
    CHECK(c.code() == PA_HBM_MAX_CODE && m.code(0) == PA_HBM_MAX_CODE && m.code(1) == PA_HBM_MAX_CODE);
    CHECK(m.logged("HBM: entered at 20000 lux (>= 10000): code 1952 -> 2047 (800000 millinits"));
    CHECK(pa_hbm_millinits(c.code()) == 800000);
    // hysteresis: 8000 lux (>= exit 5000) keeps the tier at a code the SDR ceiling would have clamped
    CHECK(c.ambient(957, 8000, "PianoSensors") && c.hbmOpen() && c.code() == 1959 && m.code(0) == 1959);
    CHECK(pa_hbm_millinits(1959) > 600000);
    // the lux exit (past the 60 s minimum hold): the code comes back to the SDR ceiling of the same target
    m.now += PA_HBM_MIN_HOLD_MS;
    CHECK(c.ambient(957, 4000, "PianoSensors") && !c.hbmOpen() && c.code() == PA_SDR_MAX_CODE);
    CHECK(m.logged("HBM: exited (lux): code 1959 -> 1952"));
    CHECK(c.ambient(957, 6000, "PianoSensors") && !c.hbmOpen() && c.code() == PA_SDR_MAX_CODE);   // still closed
    CHECK(c.ambient(1000, 12000, "PianoSensors") && c.hbmOpen() && c.code() == PA_HBM_MAX_CODE);  // bright: in again
    // the hold's timeout: 1800 s, then a rest, no re-entry at 8000 lux, then a re-entry at 12000
    m.now += PA_HBM_HOLD_MS;
    c.thermal(28000, true);
    CHECK(!c.hbmOpen() && c.code() == PA_SDR_MAX_CODE);
    CHECK(m.logged("HBM: exited (timeout)") && c.hbmGate().exits(HbmGate::Exit::timeout) == 1);
    m.now += PA_HBM_REST_MS;
    c.thermal(28000, true);                                        // rest over, still 12000 lux: the poll re-enters
    CHECK(c.hbmOpen() && c.code() == PA_HBM_MAX_CODE);
    CHECK(c.ambient(957, 6000, "PianoSensors") && c.hbmOpen() && c.code() == 1959);   // the hold goes on at 6000
    m.now += PA_HBM_MIN_HOLD_MS;
    CHECK(c.ambient(957, 4000, "PianoSensors") && !c.hbmOpen() && c.code() == PA_SDR_MAX_CODE);
    CHECK(c.ambient(1000, 12000, "PianoSensors") && c.hbmOpen() && c.code() == PA_HBM_MAX_CODE);
    // the thermal guard: 40.000 C exits at once and blocks; below it the next bright target enters again
    c.thermal(40000, true);
    CHECK(!c.hbmOpen() && c.code() == PA_SDR_MAX_CODE);
    CHECK(m.logged("HBM: exited (thermal)") && c.hbmGate().exits(HbmGate::Exit::thermal) == 1);
    CHECK(c.ambient(1000, 12000, "PianoSensors") && !c.hbmOpen() && c.code() == PA_SDR_MAX_CODE);   // hot: blocked
    c.thermal(39990, true);
    CHECK(c.ambient(1000, 12000, "PianoSensors") && c.hbmOpen() && c.code() == PA_HBM_MAX_CODE);
    c.thermal(0, false);                                           // the reading lost: out at once
    CHECK(!c.hbmOpen() && c.code() == PA_SDR_MAX_CODE);
    CHECK(c.ambient(1000, 12000, "PianoSensors") && !c.hbmOpen()); // no reading: no entry
    // the user's slider at its top (600 nits): the panel drops to the SDR ceiling, the gate stays open
    c.thermal(28000, true);
    CHECK(c.ambient(1000, 12000, "PianoSensors") && c.hbmOpen() && c.code() == PA_HBM_MAX_CODE);
    CHECK(c.userLevel(PA_SDR_MAX_CODE, "piano-brightness-sync", true) && c.hbmOpen() && m.code(0) == PA_SDR_MAX_CODE);
    CHECK(c.ambient(1000, 20000, "PianoSensors") && c.hbmOpen() && c.code() == PA_SDR_MAX_CODE);   // the trim keeps it
    // a percent level leaves automatic mode and the tier; a manual target does not re-arm it
    c.percent(100, "test");
    CHECK(!c.hbmOpen() && m.code(0) == PA_SDR_MAX_CODE && m.logged("HBM: exited (auto)"));
    CHECK(c.ambient(1000, 12000, "PianoSensors") && !c.hbmOpen() && c.hbmGate().entries() == 6);
    // re-requesting automatic mode: the next bright target arms the tier again
    CHECK(c.automatic(true, "setProperties"));
    CHECK(c.ambient(1000, 12000, "PianoSensors") && c.autoActive() && c.hbmOpen() && c.hbmGate().entries() == 7);
    // a fault of the sensor: the tier closes too
    CHECK(c.ambient(-1, 0, "test light") && !c.hbmOpen());
    CHECK(!m.inBurst);
    checkWhitelist(m, c.floor());
  }

  // The tier requested without the automatic path, and without the Android SDR scale: not armed.
  {
    Model m = qualifiedPwmPair();
    Controller c(m);
    Config cfg = config(0);
    cfg.android = true;
    cfg.hbm = true;
    c.configure(cfg);
    CHECK(c.survey() && c.start() && !c.hbmArmed() && m.logged("HBM tier: not armed (piano-backlight-auto=1 is not set"));
    Model u;
    u.setFound(0, 812, true);
    u.setFound(1, 812, true);
    Controller cu(u);
    Config cfu = config(0);
    cfu.autoAllowed = cfu.hbm = true;
    cu.configure(cfu);
    CHECK(cu.survey() && cu.start() && !cu.hbmArmed() && u.logged("HBM tier: not armed (the Android SDR scale is not live"));
  }

  // The floor argument's schema: 178 (stock's lowest lit code, 2 nits) at the native API and on the controller.
  {
    const NativeBrightness adapter(PA_SDR_MIN_CODE, PA_SDR_MAX_CODE, true);
    CHECK(adapter.minNits() == 2 && adapter.minFixed() == pa_sdr_floor_fixed(PA_SDR_MIN_CODE));
    uint16_t code = 0;
    CHECK(adapter.decode(adapter.minFixed(), code) && code == PA_SDR_MIN_CODE);
    CHECK(adapter.decode(uint32_t((uint64_t(adapter.milliNits(PA_SDR_MIN_CODE)) << 16) / 1000), code) && code == PA_SDR_MIN_CODE);
    Model m = qualifiedPwmPair();
    Controller c(m);
    Config cfg = config(0);
    cfg.floor = PA_SDR_MIN_CODE;
    cfg.android = cfg.autoAllowed = true;
    c.configure(cfg);
    CHECK(c.survey() && c.start() && c.floor() == PA_SDR_MIN_CODE && c.ceiling() == PA_SDR_MAX_CODE);
    c.display(true, 1, 1);
    CHECK(c.ambient(122, 0, "PianoSensors") && c.autoActive());
    CHECK(adapter.milliNits(c.code()) >= adapter.milliNits(PA_SDR_MIN_CODE));
    checkWhitelist(m, c.floor());
  }
}

static void testFrameSyncWake()
{
  using pianowakeframe::Release;
  using pianowakeframe::release;
  Model m;
  m.setFound(0, 812, true);
  m.setFound(1, 812, true);
  Controller c(m);
  c.configure(config(0));
  CHECK(c.survey() && c.start());
  c.display(true, 1, 1);
  c.sleep(true);
  CHECK(c.bothDark());
  CHECK(release(100, 1600, 110, 99) == Release::wait);
  CHECK(release(100, 1600, 110, 100) == Release::wait);
  c.manualCode(1024, "new brightness while waiting");
  CHECK(c.bothDark());
  CHECK(release(100, 1600, 125, 123) == Release::frame);
  c.sleep(false);
  CHECK(m.lit(0) && m.lit(1) && m.code(0) == 1024 && m.code(1) == 1024);

  c.sleep(true);
  CHECK(release(1800, 3300, 3299, 123) == Release::wait);
  CHECK(release(1800, 3300, 3300, 0) == Release::timeout);
  c.display(false, 0, 0);
  c.sleep(false);
  CHECK(c.bothDark());
}

int main()
{
  testI2c();
  testSteps();
  testSurvey();
  testBootLevel();
  testDisplayAndSteps();
  testLid();
  testSleep();
  testResumeObservations();
  testFailures();
  testPairRecovery();
  testStack();
  testKeys();
  testAmbient();
  testAmbientReadbackFault();
  testAmbientSnapshots();
  testNativeBrightness();
  testAndroidBrightness();
  testAutoFloor();
  testUserLevel();
  testBootDefaultAndRestoreGuard();
  testHbm();
  testPwmContract();
  testPwmRefusal();
  if (failures) {
    std::printf("backlight_host: %d FAILED\n", failures);
    return 1;
  }
  std::printf("backlight_host: all passed (%u I2C waits)\n", gDelays);
  testFrameSyncWake();
  if (!failures) std::puts("backlight_host: frame gate and fallback passed");
  return failures ? 1 : 0;
}
