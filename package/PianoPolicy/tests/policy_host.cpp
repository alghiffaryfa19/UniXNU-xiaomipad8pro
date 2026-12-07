// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of PianoPolicy's state machine (Policy.h): every combination of cover x power source x display x Low Power Mode x
// system sleep (absent, on without the cover-open wake, on with it) against the rules; then the sequences IOPMrootDomain,
// PianoThermal and PianoA830 are sent (start, close and open on battery and on power, plugging and unplugging with the cover
// closed, a boot with the cover closed, the PianoKeyboard conflict, the power key, gpio95 with its hold-off, Low Power Mode on and
// off, PianoThermal's passive trip around the shared GPU ceiling, PianoA830's own slot for us (client 1: no arbitration), a missing
// PianoThermal call), the display's messages in place of the 5 s tick (and its fallback), the profile through PianoThermal's
// Governor.h to its CPU caps, and machdep.piano_sleep's parse and its read resolved (EPERM: the boot arguments; ENOENT: absent).
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. policy_host.cpp -o /tmp/policy_host && /tmp/policy_host
#include "Policy.h"
#include "../../PianoA830/board/PianoGpuCeiling.h"
#include "../../PianoThermal/Governor.h"   // PianoThermal's profile modes and caps: the end-to-end check of 5.2
#include <cstdio>
#include <cstring>
#include <string>

using namespace pianopolicy;
static int failures, checks;
#define CHECK(c) do { ++checks; if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

// The actions as one string: "root:kIOPMEnableClamshell user gpu:342000 profile:1", in order.
static std::string str(const Actions &a)
{
  std::string s;
  for (unsigned i = 0; i < a.n; ++i) {
    if (!s.empty()) s += ' ';
    const Action &x = a.a[i];
    switch (x.kind) {
      case Kind::root: s += std::string("root:") + rootName(x.value); break;
      case Kind::userActive: s += "user"; break;
      case Kind::thermalProfile: s += "profile:" + std::to_string(x.value); break;
      case Kind::gpuCeiling: s += "gpu:" + std::to_string(x.value) + (x.client ? "@" + std::to_string(x.client) : ""); break;
      case Kind::displaySleep: s += "display"; break;
    }
  }
  return s;
}

static Config actLid()
{
  Config c;
  c.act = true;
  c.lid = true;
  return c;
}
static Inputs base()
{
  Inputs in;
  in.lid = Lid::open;
  in.attached = true;
  in.power = Power::battery;
  in.screen = Screen::on;
  in.sleepOn = true;
  in.wakeMask = kWakePowerKey | kWakeLid | kWakeKeyboard;
  in.thermal = Thermal::normal;
  return in;
}
// A step whose profile and GPU calls all succeed (the shell's answers), returning what was sent.
static std::string run(Engine &e, const Inputs &in, uint64_t now = 0)
{
  const Actions a = e.step(in, now);
  for (unsigned i = 0; i < a.n; ++i) {
    if (a.a[i].kind == Kind::thermalProfile) e.profileDone(a.a[i].value, Result::taken);
    if (a.a[i].kind == Kind::gpuCeiling) e.gpuDone(a.a[i].value, Result::taken, in.thermal, a.a[i].client);
  }
  return str(a);
}

// ------------------------------------------------------------------------------------------------------------- the table
static void table()
{
  const Lid lids[] = {Lid::unknown, Lid::open, Lid::closed};
  const Power powers[] = {Power::unknown, Power::battery, Power::external};
  const Screen screens[] = {Screen::unknown, Screen::on, Screen::off};
  for (int lidOn = 0; lidOn < 2; ++lidOn)
    for (Lid lid : lids)
      for (Power power : powers)
        for (Screen screen : screens)
          for (int lpm = 0; lpm < 2; ++lpm)
            for (int sleep = 0; sleep < 3; ++sleep)
              for (int seen = 0; seen < 2; ++seen)
                for (int attached = 0; attached < 2; ++attached)
                  for (int gpuNeeded = 0; gpuNeeded < 2; ++gpuNeeded) {
                    Config c = actLid();
                    c.lid = lidOn;
                    c.gpuNeeded = gpuNeeded;
                    Inputs in;
                    in.lid = lid;
                    in.power = power;
                    in.screen = screen;
                    in.lpm = lpm;
                    in.attached = attached;
                    in.sleepOn = sleep > 0;
                    in.wakeMask = kWakePowerKey | kWakeKeyboard | (sleep == 2 ? kWakeLid : 0);
                    const View v = view(c, in, seen);
                    // The cover: acted on only with the opt-in and a hall reading; sleeps only on battery with sleep, the
                    // cover-open wake and the cover seen open; every other case locks only.
                    if (!lidOn || lid == Lid::unknown) CHECK(v.close == Close::none);
                    else if (power == Power::battery && sleep == 2 && seen) CHECK(v.close == Close::sleep);
                    else CHECK(v.close == Close::lock);
                    CHECK(*v.closeWhy);
                    // The profile: Power Saver with Low Power Mode or off external power, Balanced on it without.
                    CHECK(v.profile == ((lpm || power != Power::external) ? Profile::saver : Profile::balanced));
                    CHECK(v.gpuKhz == (v.profile == Profile::saver && gpuNeeded ? 342000u : 0u));
                    // gpio95: only with the display off, the cover open and attached; the latch for a suspend only with the cover
                    // open and attached, system sleep on and its bit 16.
                    CHECK(v.keyboardWake == (screen == Screen::off && lid == Lid::open && attached));
                    CHECK(v.keyboardLatch == (lid == Lid::open && attached && sleep > 0));
                    // The power key: sleep with the display on or unknown, a display wake with it off, macOS's without sleep.
                    Engine e(c);
                    Actions out;
                    const char *why = "";
                    const Key k = e.powerKey(in, 200, out, &why);
                    if (!in.sleepOn) CHECK(k == Key::passThrough && out.n == 0);
                    else if (lid == Lid::closed) CHECK(k == Key::ignored && out.n == 0);   // 2026-11-29: nothing under a closed cover
                    else if (screen == Screen::off) CHECK(k == Key::wakeDisplay && str(out) == "user");
                    else CHECK(k == Key::sleep && str(out) == "root:kIOPMSleepNow");
                    Actions longPress;
                    CHECK(e.powerKey(in, 1500, longPress, &why) == Key::passThrough && longPress.n == 0);
                    // A first step never sleeps the system at once: no Enable together with a Closed unless the cover was open.
                    const std::string first = run(e, in);
                    if (lid == Lid::closed) CHECK(first.find("kIOPMEnableClamshell") == std::string::npos);
                  }
  // No keyboard wake, no latch without the cover's attach bit; none with the feature off.
  Config c = actLid();
  c.keyboard = false;
  Inputs in = base();
  in.screen = Screen::off;
  CHECK(!view(c, in, true).keyboardWake);
}

// ------------------------------------------------------------------------------------------------------------- sequences
static void coverOnBattery()
{
  Engine e(actLid());
  Inputs in = base();
  // Start, cover open, on battery: the AC adaptor gone, then clamshell sleep allowed, then the state.
  CHECK(run(e, in) == "root:kIOPMSetACAdaptorConnected (none) root:kIOPMEnableClamshell root:kIOPMClamshellOpened");
  CHECK(run(e, in) == "");
  // Close: IOPMrootDomain sleeps (clamshell sleep allowed).
  in.lid = Lid::closed;
  CHECK(run(e, in) == "root:kIOPMClamshellClosed");
  // Open after the wake: the state and a user-active request.
  in.lid = Lid::open;
  CHECK(run(e, in) == "root:kIOPMClamshellOpened user");
  // Plug in with the cover open: clamshell sleep refused before the adaptor shows.
  in.power = Power::external;
  CHECK(run(e, in) == "root:kIOPMDisableClamshell root:kIOPMSetACAdaptorConnected (connected)");
  // Close on power: the state only (lock, no sleep).
  in.lid = Lid::closed;
  CHECK(run(e, in) == "root:kIOPMClamshellClosed");
  CHECK(view(e.config(), in, e.seenOpen()).close == Close::lock);
  // Unplug with the cover closed: the adaptor gone, then clamshell sleep allowed: IOPMrootDomain re-evaluates and sleeps.
  in.power = Power::battery;
  CHECK(run(e, in) == "root:kIOPMSetACAdaptorConnected (none) root:kIOPMEnableClamshell");
  // Plug in while closed (a USB-C wake): refused first.
  in.power = Power::external;
  CHECK(run(e, in) == "root:kIOPMDisableClamshell root:kIOPMSetACAdaptorConnected (connected)");
  // The power source disappears: nothing about the adaptor; clamshell sleep refused (it already is).
  in.power = Power::unknown;
  CHECK(run(e, in) == "");
}

static void rapidReopenAndReclose()
{
  for (const Power power : {Power::battery, Power::external}) {
    for (const bool coalesced : {false, true}) {
      Config config = actLid();
      config.lidSleepAC = true;
      Engine e(config);
      Inputs in = base();
      in.power = power;
      e.step(in, 0);
      in.lid = Lid::closed;
      const Actions first = e.step(in, 1);
      CHECK(first.n == (power == Power::battery ? 1u : 2u));
      CHECK(first.n > 0 && first.a[0].value == kClamshellClosed);
      if (power == Power::external) CHECK(first.n > 1 && first.a[1].value == kLidSleepNow);
      ++in.lidOpens;
      if (!coalesced) {
        in.lid = Lid::open;
        CHECK(str(e.step(in, 2)) == "root:kIOPMClamshellOpened user");
      }
      in.lid = Lid::closed;
      const Actions second = e.step(in, 3);
      const unsigned closeIndex = coalesced ? 1 : 0;
      CHECK(second.n == first.n + closeIndex);
      if (coalesced) {
        CHECK(second.n > 1 && second.a[0].value == kClamshellOpened && second.a[1].kind == Kind::root);
      }
      CHECK(second.n > closeIndex && second.a[closeIndex].value == kClamshellClosed);
      if (power == Power::external) CHECK(second.n > closeIndex + 1 && second.a[closeIndex + 1].value == kLidSleepNow);
      CHECK(e.step(in, 4).n == 0);
    }
  }
}

static void bootClosed()
{
  // A boot with the cover closed on battery: lock only until the cover has been open once.
  Engine e(actLid());
  Inputs in = base();
  in.lid = Lid::closed;
  CHECK(run(e, in) == "root:kIOPMDisableClamshell root:kIOPMSetACAdaptorConnected (none) root:kIOPMClamshellClosed");
  in.lid = Lid::open;
  CHECK(run(e, in) == "root:kIOPMClamshellOpened user root:kIOPMEnableClamshell");
  in.lid = Lid::closed;
  CHECK(run(e, in) == "root:kIOPMClamshellClosed");
}

static void coverRecovery()
{
  Engine e(actLid());
  Inputs in = base();
  in.screen = Screen::on;
  run(e, in);
  in.lid = Lid::closed;
  CHECK(run(e, in) == "root:kIOPMClamshellClosed");
  // An aborted suspend with the cover still closed does not replay the close.
  CHECK(run(e, in) == "");
  in.lid = Lid::unknown;
  CHECK(run(e, in) == "root:kIOPMDisableClamshell");
  in.lid = Lid::open;
  in.screen = Screen::off;
  CHECK(run(e, in) == "root:kIOPMClamshellOpened user root:kIOPMEnableClamshell");
  CHECK(run(e, in) == "");
  const char *why = "";
  Actions a;
  CHECK(e.powerKey(in, kLongPressMs - 1, a, &why) == Key::wakeDisplay && a.n == 1);
  a.n = 0;
  CHECK(e.powerKey(in, kLongPressMs, a, &why) == Key::passThrough && a.n == 0);
  in.screen = Screen::on;
  CHECK(e.powerKey(in, kLongPressMs - 1, a, &why) == Key::sleep && a.n == 1 && a.a[0].value == kSleepNow);
  a.n = 0;
  CHECK(e.powerKey(in, kLongPressMs - 1, a, &why, true) == Key::wakeDisplay && str(a) == "user");
  a.n = 0;
  CHECK(e.powerKey(in, kLongPressMs, a, &why, true) == Key::passThrough && a.n == 0);

  // Keep clamshell sleep disabled through an unplug while disarmed, then re-arm as the cover opens.
  in.power = Power::external;
  in.lid = Lid::closed;
  CHECK(run(e, in) == "root:kIOPMDisableClamshell root:kIOPMSetACAdaptorConnected (connected) root:kIOPMClamshellClosed");
  in.lidSleepArmed = false;
  in.power = Power::battery;
  CHECK(run(e, in) == "root:kIOPMSetACAdaptorConnected (none)");
  in.lidSleepArmed = true;
  in.lid = Lid::open;
  CHECK(run(e, in) == "root:kIOPMClamshellOpened user root:kIOPMEnableClamshell");
  in.lid = Lid::closed;
  CHECK(run(e, in) == "root:kIOPMClamshellClosed");
  in.power = Power::external;
  CHECK(run(e, in) == "root:kIOPMDisableClamshell root:kIOPMSetACAdaptorConnected (connected)");
  in.power = Power::battery;
  in.lid = Lid::open;
  CHECK(run(e, in) == "root:kIOPMClamshellOpened user root:kIOPMSetACAdaptorConnected (none) root:kIOPMEnableClamshell");
}

static void noSleep()
{
  // Without system sleep, or without the cover-open wake, the cover locks only, on battery too.
  for (int which = 0; which < 2; ++which) {
    Engine e(actLid());
    Inputs in = base();
    if (which) in.wakeMask = kWakePowerKey;
    else in.sleepOn = false;
    CHECK(run(e, in) == "root:kIOPMDisableClamshell root:kIOPMSetACAdaptorConnected (none) root:kIOPMClamshellOpened");
    in.lid = Lid::closed;
    CHECK(run(e, in) == "root:kIOPMClamshellClosed");
  }
}

static void lidOff()
{
  // piano-policy-lid=0, the PianoKeyboard conflict, no hall: IOPMrootDomain is never told about the cover or the adaptor.
  for (int which = 0; which < 3; ++which) {
    Config c = actLid();
    if (which == 0) c.lid = false;
    if (which == 1) c.lidConflict = true;
    Engine e(c);
    Inputs in = base();
    if (which == 2) in.lid = Lid::unknown;
    CHECK(run(e, in).find("root:") == std::string::npos);
    in.lid = Lid::closed;
    if (which == 2) in.lid = Lid::unknown;
    in.power = Power::external;
    CHECK(run(e, in).find("root:") == std::string::npos);
  }
  // The hall appears later (PianoKeyboard published after PianoPolicy): from then on.
  Engine e(actLid());
  Inputs in = base();
  in.lid = Lid::unknown;
  CHECK(run(e, in) == "");
  in.lid = Lid::open;
  CHECK(run(e, in) == "root:kIOPMSetACAdaptorConnected (none) root:kIOPMEnableClamshell root:kIOPMClamshellOpened");
}

static void keyboard()
{
  Engine e(actLid());
  Inputs in = base();
  run(e, in, 0);
  Actions out;
  const char *why = "";
  // Display on: ignored.
  CHECK(!e.keyboardRise(in, 100, out, &why) && out.n == 0);
  // Display off at t = 1000: within the hold-off, then a wake once.
  in.screen = Screen::off;
  run(e, in, 1000);
  CHECK(!e.keyboardHoldoffPassed(in, 999) && !e.keyboardHoldoffPassed(in, 1999));
  CHECK(e.keyboardHoldoffPassed(in, 2000));
  CHECK(!e.keyboardRise(in, 1500, out, &why) && out.n == 0);
  CHECK(e.keyboardRise(in, 2000, out, &why) && str(out) == "user");
  Actions again;
  CHECK(!e.keyboardRise(in, 2500, again, &why) && again.n == 0);
  // Cover closed while off: never.
  in.lid = Lid::closed;
  run(e, in, 3000);
  Actions closed;
  CHECK(!e.keyboardRise(in, 9000, closed, &why) && closed.n == 0);
  // Detached: never.
  in.lid = Lid::open;
  in.attached = false;
  run(e, in, 10000);
  Actions detached;
  CHECK(!e.keyboardRise(in, 20000, detached, &why) && detached.n == 0);
  // Display on, then off again: a new period, a new wake after the hold-off.
  in.attached = true;
  in.screen = Screen::on;
  run(e, in, 21000);
  in.screen = Screen::off;
  run(e, in, 22000);
  Actions next;
  CHECK(e.keyboardRise(in, 23500, next, &why) && str(next) == "user");
  // A display-on and another display-off may share one worker kick.
  in.displayChanges += 2;
  CHECK(!e.keyboardHoldoffPassed(in, 24000));
  run(e, in, 24000);
  CHECK(!e.keyboardHoldoffPassed(in, 24999) && e.keyboardHoldoffPassed(in, 25000));
  Actions coalesced;
  CHECK(!e.keyboardRise(in, 24999, coalesced, &why, in.displayChanges) && coalesced.n == 0);
  CHECK(!e.keyboardRise(in, 25000, coalesced, &why, in.displayChanges - 2) && coalesced.n == 0);
  CHECK(e.keyboardRise(in, 25000, coalesced, &why, in.displayChanges) && str(coalesced) == "user");
  run(e, in, 26000);
  Actions repeat;
  CHECK(!e.keyboardRise(in, 26000, repeat, &why, in.displayChanges) && repeat.n == 0);
  // Display state unknown: never (nothing to time the hold-off by).
  Engine u(actLid());
  Inputs un = base();
  un.screen = Screen::unknown;
  run(u, un, 0);
  Actions unknown;
  CHECK(!u.keyboardRise(un, 99000, unknown, &why) && unknown.n == 0);
  // The tick: while a keyboard wake can come (attached, open, display state known) and the display sends no messages, every 5 s.
  CHECK(e.tickMs(in) == Engine::kTickMs);
  in.displayEvents = true;
  CHECK(e.tickMs(in) == 0);
  CHECK(u.tickMs(un) == 0);
}

// PianoSensors' AMD motion wake ("piano-policy-motion-wake", Engine::motionWake; PianoSensors arms and rate-limits the stream):
// a user-active request with the display off and the cover detached, none with the display on, its state unknown, or the cover
// attached; decisions only (piano-policy=1): nothing.
static void motion()
{
  Engine e(actLid());
  Inputs in = base();
  in.screen = Screen::off;
  in.attached = false;
  Actions out;
  const char *why = "";
  CHECK(e.motionWake(in, out, &why) && str(out) == "user");
  in.screen = Screen::on;
  Actions on;
  CHECK(!e.motionWake(in, on, &why) && on.n == 0);
  in.screen = Screen::unknown;
  Actions dark;
  CHECK(!e.motionWake(in, dark, &why) && dark.n == 0);
  in.screen = Screen::off;
  in.attached = true;
  Actions attached;
  CHECK(!e.motionWake(in, attached, &why) && attached.n == 0);
  Config quiet = actLid();
  quiet.act = false;
  Engine q(quiet);
  in.attached = false;
  Actions quietOut;
  CHECK(!q.motionWake(in, quietOut, &why) && quietOut.n == 0);
}

// NativeGopDisplay's messages (docs/policy.md 5.6): with them the display is an event and nothing ticks for the keyboard; without
// them (an older KC: no piano-display-power-messages, no message seen) the 5 s tick of before; piano-policy-display-tick=1 forces it.
static void displayEventsTick()
{
  // The capability: the marker, or a message seen.
  CHECK(!displayEvents(false, 0));
  CHECK(displayEvents(true, 0) && displayEvents(false, 1) && displayEvents(true, 7));
  // Every combination: the keyboard's tick only where a keyboard wake could come and the display is not evented.
  const Lid lids[] = {Lid::unknown, Lid::open, Lid::closed};
  const Screen screens[] = {Screen::unknown, Screen::on, Screen::off};
  for (int kbd = 0; kbd < 2; ++kbd)
    for (int forced = 0; forced < 2; ++forced)
      for (Lid lid : lids)
        for (int attached = 0; attached < 2; ++attached)
          for (Screen screen : screens)
            for (int events = 0; events < 2; ++events) {
              Config c = actLid();
              c.keyboard = kbd;
              c.displayTick = forced;
              Engine e(c);
              Inputs in = base();
              in.lid = lid;
              in.attached = attached;
              in.screen = screen;
              in.displayEvents = events;
              run(e, in);
              const bool poll = kbd && attached && lid == Lid::open && screen != Screen::unknown && (forced || !events);
              CHECK((e.tickWhy(in) == Engine::Tick::displayPoll) == poll);
              CHECK(e.tickMs(in) == (poll ? Engine::kTickMs : 0u));
            }
  // Evented: the display goes off at t = 1000 (its message's turn), nothing runs until gpio95 rises: the hold-off is timed from the
  // change itself, exactly.
  Engine e(actLid());
  Inputs in = base();
  in.displayEvents = true;
  run(e, in, 0);
  CHECK(e.tickMs(in) == 0);
  in.screen = Screen::off;
  run(e, in, 1000);
  CHECK(e.tickMs(in) == 0);
  Actions out;
  const char *why = "";
  CHECK(!e.keyboardRise(in, 1999, out, &why) && out.n == 0);
  CHECK(e.keyboardRise(in, 2000, out, &why) && str(out) == "user");
  // Display on again (a message), then off: a new period.
  in.screen = Screen::on;
  run(e, in, 5000);
  in.screen = Screen::off;
  run(e, in, 6000);
  Actions next;
  CHECK(e.keyboardRise(in, 7000, next, &why) && str(next) == "user");
  CHECK(e.tickMs(in) == 0);
  // The fallback (no messages): the old tick while the cover is open and attached, none closed or detached.
  Engine f(actLid());
  Inputs fi = base();
  run(f, fi, 0);
  CHECK(f.tickWhy(fi) == Engine::Tick::displayPoll && f.tickMs(fi) == Engine::kTickMs);
  fi.lid = Lid::closed;
  run(f, fi, 100);
  CHECK(f.tickMs(fi) == 0);
  // A message seen later (an older marker-less display that does message): the tick stops from that turn.
  fi.lid = Lid::open;
  fi.displayEvents = displayEvents(false, 1);
  run(f, fi, 200);
  CHECK(f.tickMs(fi) == 0);
  // The GPU's shared-slot tick is not the display's: it stays with the display evented.
  Config g = actLid();
  g.gpuNeeded = true;
  g.thermalOwnsGpu = true;
  Engine s(g);
  Inputs si = base();
  si.displayEvents = true;
  run(s, si);
  CHECK(s.tickWhy(si) == Engine::Tick::gpuShared && s.tickMs(si) == Engine::kTickMs);
  si.gpuClients = 4;   // PianoA830 with slots: no tick at all
  run(s, si);
  CHECK(s.tickWhy(si) == Engine::Tick::none && s.tickMs(si) == 0);
}

static void profile()
{
  Config c = actLid();
  c.gpuNeeded = true;
  Engine e(c);
  Inputs in = base();
  in.power = Power::external;
  // On power without Low Power Mode: Balanced, nothing to send (PianoThermal by the power source, no ceiling at boot).
  std::string s = run(e, in);
  CHECK(s.find("profile:") == std::string::npos && s.find("gpu:") == std::string::npos);
  // Low Power Mode on: Power Saver on power too.
  in.lpm = true;
  CHECK(run(e, in) == "profile:1 gpu:342000");
  // Off again: back to PianoThermal's own choice, no ceiling.
  in.lpm = false;
  CHECK(run(e, in) == "profile:0 gpu:0");
  // On battery: PianoThermal's own choice already is Power Saver; the ceiling.
  in.power = Power::battery;
  s = run(e, in);
  CHECK(s.find("profile:") == std::string::npos && s.find("gpu:342000") != std::string::npos);
  // Without gpuNeeded (PianoA830's own maximum is 342 MHz): no GPU call ever.
  Engine q(actLid());
  Inputs b = base();
  CHECK(run(q, b).find("gpu:") == std::string::npos);
  b.lpm = true;
  CHECK(run(q, b).find("gpu:") == std::string::npos);
  // The profile part off: nothing.
  Config off = actLid();
  off.profile = false;
  off.gpuNeeded = true;
  Engine o(off);
  b.lpm = true;
  s = run(o, b);
  CHECK(s.find("profile:") == std::string::npos && s.find("gpu:") == std::string::npos);
}

// piano-policy-profile=2 (2026-11-22): Low Power Mode is the only switch: Balanced (PianoThermal profile 2) on battery and on power
// without it, Power Saver with it, the GPU ceiling only with it; PianoThermal's governor then caps by that profile, not the source.
static void lpmOnly()
{
  Config c = actLid();
  c.lpmOnly = true;
  c.gpuNeeded = true;
  Engine e(c);
  Inputs in = base();   // on battery
  CHECK(view(c, in, true).profile == Profile::balanced);
  std::string s = run(e, in);                // the first step tells PianoThermal Balanced, no GPU ceiling on battery
  CHECK(s.find("profile:2") != std::string::npos && s.find("gpu:") == std::string::npos);
  in.lpm = true;
  CHECK(view(c, in, true).profile == Profile::saver);
  CHECK(run(e, in) == "profile:1 gpu:342000");
  in.lpm = false;
  CHECK(run(e, in) == "profile:2 gpu:0");
  in.power = Power::external;
  CHECK(run(e, in).find("profile:") == std::string::npos);   // the source changes nothing
  in.power = Power::battery;
  CHECK(run(e, in).find("profile:") == std::string::npos);
  // PianoThermal's side: profile 2 = the external caps whatever the source; 1 = the battery caps.
  using pianothermal::PowerSource;
  CHECK(pianothermal::profilePower(PowerSource::battery, pianothermal::Profile(2)) == PowerSource::external);
  CHECK(pianothermal::profilePower(PowerSource::external, pianothermal::Profile(1)) == PowerSource::battery);
  // Without lpmOnly the old rule stays (on battery: Power Saver, nothing sent at boot).
  Engine old(actLid());
  CHECK(run(old, base()).find("profile:") == std::string::npos);
}

// Energy Mode step E2 (docs/policy.md 12): macOS High Power Mode (machdep.piano_policy_hpm) -> PianoThermal's High Power profile
// (mode 3) whatever the power source and the profile rule, no GPU ceiling; only when PianoThermal publishes that it takes mode 3
// (piano-thermal-profiles), else Balanced; Low Power Mode wins when both read 1; Automatic (neither) keeps each rule's own choice.
static void highPowerMode()
{
  for (int rule = 0; rule < 2; ++rule)   // 0: by the power source (piano-policy-profile=1), 1: Low Power Mode the only switch (=2)
    for (int t3 = 0; t3 < 2; ++t3)
      for (Power power : {Power::unknown, Power::battery, Power::external})
        for (int lpm = 0; lpm < 2; ++lpm)
          for (int hpm = 0; hpm < 2; ++hpm)
            for (int gpuNeeded = 0; gpuNeeded < 2; ++gpuNeeded) {
              Config c = actLid();
              c.lpmOnly = rule == 1;
              c.gpuNeeded = gpuNeeded;
              Inputs in = base();
              in.power = power;
              in.lpm = lpm;
              in.hpm = hpm;
              in.thermalProfiles = t3 ? kThermalPerformance : thermalProfiles(-1);
              const View v = view(c, in, true);
              Engine e(c);
              const Actions a = e.step(in, 0);
              uint32_t mode = kThermalAuto;
              bool sent = false;
              for (unsigned i = 0; i < a.n; ++i)
                if (a.a[i].kind == Kind::thermalProfile) {
                  mode = a.a[i].value;
                  sent = true;
                  CHECK(pianothermal::profileValid(mode));
                }
              if (lpm) {
                CHECK(v.profile == Profile::saver && sent && mode == kThermalSaver);
                CHECK(v.gpuKhz == (gpuNeeded ? c.gpuKhz : 0));
              } else if (hpm && t3) {
                CHECK(v.profile == Profile::performance && sent && mode == kThermalPerformance);
                CHECK(v.gpuKhz == 0);
                CHECK(pianothermal::profilePower(pianothermal::PowerSource::battery, pianothermal::Profile(mode)) ==
                      pianothermal::PowerSource::external);
              } else if (hpm) {   // PianoThermal without mode 3: never sent, Balanced instead
                CHECK(v.profile == Profile::balanced && sent && mode == kThermalBalanced);
                CHECK(v.gpuKhz == 0);
              } else if (rule == 1) {
                CHECK(v.profile == Profile::balanced && sent && mode == kThermalBalanced);
              } else {   // Automatic by the power source: nothing sent at boot (PianoThermal starts by the source)
                CHECK(!sent);
                CHECK(v.profile == (power == Power::external ? Profile::balanced : Profile::saver));
              }
            }
  // The sequence of a day: Automatic -> High Power -> Low Power -> High Power -> Automatic (piano-policy-profile=2), each one call.
  // (base() has the cover open: the first step also tells the root domain the clamshell, so only the profile / GPU tokens count.)
  auto pg = [](const std::string &x) {
    std::string r;
    size_t at = 0;
    while ((at = x.find_first_not_of(' ', at)) != std::string::npos) {
      const size_t end = x.find(' ', at);
      const std::string t = x.substr(at, end == std::string::npos ? std::string::npos : end - at);
      if (t.rfind("profile:", 0) == 0 || t.rfind("gpu:", 0) == 0) r += (r.empty() ? "" : " ") + t;
      if (end == std::string::npos) break;
      at = end;
    }
    return r;
  };
  Config c = actLid();
  c.lpmOnly = true;
  c.gpuNeeded = true;
  Engine e(c);
  Inputs in = base();
  in.thermalProfiles = kThermalPerformance;
  CHECK(pg(run(e, in)) == "profile:2");
  in.hpm = true;
  CHECK(pg(run(e, in)) == "profile:3");
  in.hpm = false;
  in.lpm = true;
  CHECK(pg(run(e, in)) == "profile:1 gpu:342000");
  in.lpm = false;
  in.hpm = true;
  CHECK(pg(run(e, in)) == "profile:3 gpu:0");
  in.power = Power::external;
  CHECK(pg(run(e, in)).empty());   // the source changes nothing in High Power
  in.hpm = false;
  CHECK(pg(run(e, in)) == "profile:2");
  // A transient with both at 1: Low Power wins, and the GPU ceiling comes with it.
  in.lpm = in.hpm = true;
  CHECK(pg(run(e, in)) == "profile:1 gpu:342000");
  CHECK(std::string(profileName(Profile::performance)) == "High Power");
  // PianoThermal's mode 3 published only later (its service starts after ours): High Power is sent then.
  Engine late(c);
  Inputs l = base();
  l.hpm = true;
  CHECK(pg(run(late, l)) == "profile:2");
  l.thermalProfiles = kThermalPerformance;
  CHECK(pg(run(late, l)) == "profile:3");
}

static void energySnapshotTransitions()
{
  struct Mode {
    uint32_t flags, profile, gpuKhz;
  };
  const Mode modes[] = {
      {0, kThermalBalanced, 0}, {kEnergyLow, kThermalSaver, 342000}, {kEnergyHigh, kThermalPerformance, 0},
      {kEnergyMask, kThermalSaver, 342000},
  };
  Config c = actLid();
  c.lid = false;
  c.lpmOnly = true;
  c.gpuNeeded = true;
  c.thermalOwnsGpu = true;
  for (Power power : {Power::battery, Power::external}) {
    for (Thermal thermal : {Thermal::normal, Thermal::warm, Thermal::passive, Thermal::critical, Thermal::unknown}) {
      for (bool sensorFault : {false, true}) {
        const uint32_t protection = sensorFault || thermal >= Thermal::passive ? 160000 : 0;
        for (const Mode &before : modes) {
          for (const Mode &after : modes) {
            Engine e(c);
            Inputs in = base();
            in.power = power;
            in.thermal = thermal;
            in.thermalProfiles = kThermalPerformance;
            in.gpuClients = pianogpu::kCeilingClients;
            pianogpu::CeilingSlots slots;
            uint32_t profile = kThermalAuto;
            auto apply = [&](const Mode &mode, uint64_t ms) {
              in.setEnergyFlags(mode.flags);
              const Actions a = e.step(in, ms);
              CHECK(a.n <= 2);
              for (unsigned i = 0; i < a.n; ++i) {
                const Action &x = a.a[i];
                if (x.kind == Kind::thermalProfile) {
                  CHECK(x.value == mode.profile);
                  profile = x.value;
                  e.profileDone(x.value, Result::taken);
                } else {
                  CHECK(x.kind == Kind::gpuCeiling && x.client == pianogpu::kCeilingPolicy && x.value == mode.gpuKhz);
                  CHECK(slots.set(x.client, x.value, nullptr));
                  CHECK(x.client == kGpuClientPolicy && e.gpuDone(x.value, Result::taken, in.thermal, x.client).n == 0);
                }
              }
              CHECK(profile == mode.profile && slots.khz[pianogpu::kCeilingPolicy] == mode.gpuKhz);
            };
            apply(before, 0);
            // Policy and thermal can write concurrently on the real GPU. Check the result of both orderings.
            for (bool tripFirst : {false, true}) {
              if (tripFirst) CHECK(slots.set(pianogpu::kCeilingThermal, protection, nullptr));
              apply(after, 1);
              CHECK(slots.effective == (tripFirst && protection ? protection : after.gpuKhz));
              if (!tripFirst) CHECK(slots.set(pianogpu::kCeilingThermal, protection, nullptr));
              CHECK(slots.effective == (protection ? protection : after.gpuKhz));
              CHECK(slots.set(pianogpu::kCeilingThermal, 0, nullptr));
              CHECK(slots.effective == after.gpuKhz);
              apply(before, 2);
            }
          }
        }
      }
    }
  }
}

static void profileUnsupported()
{
  // PianoThermal without "piano-thermal-profile": asked once, then never again; a missing service is asked again.
  Engine e(actLid());
  Inputs in = base();
  in.power = Power::external;
  in.lpm = true;
  Actions a = e.step(in, 0);
  CHECK(str(a).find("profile:1") != std::string::npos);
  e.profileDone(1, Result::absent);
  a = e.step(in, 0);
  CHECK(str(a).find("profile:1") != std::string::npos);
  e.profileDone(1, Result::unsupported);
  CHECK(e.profileUnsupported());
  in.lpm = false;
  CHECK(str(e.step(in, 0)).find("profile:") == std::string::npos);
}

static void thermalSharedSlot()
{
  Config c = actLid();
  c.gpuNeeded = true;
  c.thermalOwnsGpu = true;
  Engine e(c);
  Inputs in = base();
  CHECK(run(e, in).find("gpu:342000") != std::string::npos);
  CHECK(e.gpuWritten() == 342000);
  CHECK(e.tickMs(in) == Engine::kTickMs);
  // PianoThermal goes passive (its 160 MHz in the slot): not written over, and a change to Balanced does not clear it.
  in.thermal = Thermal::passive;
  CHECK(run(e, in).find("gpu:") == std::string::npos);
  CHECK(e.gpuHeld());
  in.power = Power::external;
  CHECK(run(e, in).find("gpu:") == std::string::npos);
  in.power = Power::battery;
  // Back below passive (PianoThermal cleared the slot): ours again.
  in.thermal = Thermal::warm;
  CHECK(run(e, in).find("gpu:342000") != std::string::npos);
  // The race: passive came between the read and the write: PianoThermal's ceiling put back.
  Engine r(c);
  Inputs ri = base();
  Actions a = r.step(ri, 0);
  CHECK(str(a).find("gpu:342000") != std::string::npos);
  const Actions back = r.gpuDone(342000, Result::taken, Thermal::passive);
  CHECK(str(back) == "gpu:160000");
  r.gpuRestored(160000, Result::taken);
  CHECK(r.gpuHeld() && r.gpuWritten() == 160000);
  ri.thermal = Thermal::passive;
  CHECK(str(r.step(ri, 0)).find("gpu:") == std::string::npos);
  ri.thermal = Thermal::normal;
  CHECK(str(r.step(ri, 0)).find("gpu:342000") != std::string::npos);
  // PianoA830 not there yet: asked again at the next step.
  Engine m(c);
  Inputs mi = base();
  Actions first = m.step(mi, 0);
  CHECK(str(first).find("gpu:342000") != std::string::npos);
  m.gpuDone(342000, Result::absent, Thermal::normal);
  CHECK(str(m.step(mi, 0)).find("gpu:342000") != std::string::npos);
  // Thermal tick without the keyboard: 5 s while our ceiling is in the slot.
  Config nk = c;
  nk.keyboard = false;
  Engine t(nk);
  Inputs ti = base();
  run(t, ti);
  CHECK(t.tickMs(ti) == Engine::kTickMs);
  Config nt = nk;
  nt.thermalOwnsGpu = false;
  Engine t2(nt);
  run(t2, ti);
  CHECK(t2.tickMs(ti) == 0);
}

static void ownGpuSlot()
{
  // PianoA830 with its slots (piano-gpu-ceiling-clients = 4, docs/policy.md 5.3): client 1, nothing of the interim arbitration.
  Config c = actLid();
  c.gpuNeeded = true;
  c.thermalOwnsGpu = true;
  c.keyboard = false;   // the keyboard's own tick out of the way
  Engine e(c);
  Inputs in = base();
  in.gpuClients = 4;
  CHECK(run(e, in) == "root:kIOPMSetACAdaptorConnected (none) root:kIOPMEnableClamshell root:kIOPMClamshellOpened gpu:342000@1");
  CHECK(e.gpuOwnSlot() && e.gpuWritten() == 342000 && !e.gpuHeld());
  CHECK(e.tickMs(in) == 0);   // no 5 s tick for the GPU
  // PianoThermal passive (the shell no longer reads the breadcrumb; even a stale one is ignored): Balanced clears our slot, Power
  // Saver writes it again, never held.
  in.thermal = Thermal::passive;
  in.power = Power::external;
  CHECK(run(e, in).find("gpu:0@1") != std::string::npos && !e.gpuHeld());
  in.power = Power::battery;
  CHECK(run(e, in).find("gpu:342000@1") != std::string::npos && !e.gpuHeld());
  CHECK(e.tickMs(in) == 0);
  // No put-back after a write, whatever the breadcrumb says.
  Engine r(c);
  Inputs ri = base();
  ri.gpuClients = 4;
  Actions a = r.step(ri, 0);
  CHECK(str(a).find("gpu:342000@1") != std::string::npos);
  CHECK(r.gpuDone(342000, Result::taken, Thermal::passive, kGpuClientPolicy).n == 0);
  CHECK(r.gpuWritten() == 342000 && !r.gpuHeld());
  // A PianoA830 with no slots property (or one slot): the shared slot and the old arbitration, param2 null.
  for (uint32_t clients : {0u, 1u}) {
    Engine o(c);
    Inputs oi = base();
    oi.gpuClients = clients;
    CHECK(run(o, oi).find("gpu:342000") != std::string::npos);
    CHECK(run(o, oi).find("@") == std::string::npos);
    CHECK(!o.gpuOwnSlot() && o.tickMs(oi) == Engine::kTickMs);
    oi.thermal = Thermal::passive;
    CHECK(run(o, oi).find("gpu:") == std::string::npos && o.gpuHeld());
  }
  // PianoA830 published between the inputs (no service yet) and the call: the shell found the slots on the service it called and
  // wrote client 1; from then on our own slot (no put-back now, no tick, client 1 for the next writes).
  Engine m(c);
  Inputs mi = base();
  Actions first = m.step(mi, 0);
  CHECK(str(first).find("gpu:342000") != std::string::npos && str(first).find("@") == std::string::npos);
  CHECK(m.gpuDone(342000, Result::taken, Thermal::passive, kGpuClientPolicy).n == 0);
  CHECK(m.gpuOwnSlot() && m.gpuWritten() == 342000 && !m.gpuHeld() && m.tickMs(mi) == 0);
  mi.power = Power::external;
  CHECK(str(m.step(mi, 0)).find("gpu:0@1") != std::string::npos);
  // Seen once, for the boot: an input without the property later does not bring the shared path back.
  Engine l(c);
  Inputs li = base();
  li.gpuClients = 4;
  run(l, li);
  li.gpuClients = 0;
  li.power = Power::external;
  CHECK(run(l, li).find("gpu:0@1") != std::string::npos && l.gpuOwnSlot());
  // Seen before any write (PianoA830 published first, the shared path had held for PianoThermal): the hold is dropped.
  Engine h(c);
  Inputs hi = base();
  hi.thermal = Thermal::passive;
  CHECK(run(h, hi).find("gpu:") == std::string::npos && h.gpuHeld());
  hi.gpuClients = 4;
  CHECK(run(h, hi).find("gpu:342000@1") != std::string::npos && !h.gpuHeld());
  // Not acting (level 1): the same decisions, the client named.
  Config obs = c;
  obs.act = false;
  Engine ob(obs);
  Inputs oi = base();
  oi.gpuClients = 4;
  CHECK(run(ob, oi).find("gpu:342000@1") != std::string::npos);
}

// The power profile reaching PianoThermal's CPU caps (docs/policy.md 5.2): what PianoPolicy sends, through PianoThermal's own
// Governor.h (profilePower, the source the governor is handed), gives the battery caps exactly when PianoPolicy decided Power Saver
// and the external-power caps exactly when it decided Balanced. PianoThermal measures the same ExternalConnected (unknown = battery).
static void profileReachesThermal()
{
  static_assert(kThermalAuto == uint32_t(pianothermal::Profile::bySource) && kThermalSaver == uint32_t(pianothermal::Profile::saver),
                "PianoPolicy's profile modes are PianoThermal's");
  CHECK(pianothermal::profileValid(kThermalAuto) && pianothermal::profileValid(kThermalSaver));
  const Power powers[] = {Power::unknown, Power::battery, Power::external};
  for (int act = 0; act < 2; ++act)
    for (Power start : powers)
      for (Power power : powers)
        for (int lpm0 = 0; lpm0 < 2; ++lpm0)
          for (int lpm = 0; lpm < 2; ++lpm) {
            Config c = actLid();
            c.act = act;
            Engine e(c);
            uint32_t mode = kThermalAuto;   // PianoThermal's at boot
            auto turn = [&](Power p, bool l) {
              Inputs in = base();
              in.power = p;
              in.lpm = l;
              const Actions a = e.step(in, 0);
              for (unsigned i = 0; i < a.n; ++i)
                if (a.a[i].kind == Kind::thermalProfile) {
                  CHECK(pianothermal::profileValid(a.a[i].value));
                  mode = a.a[i].value;
                  e.profileDone(a.a[i].value, Result::taken);
                }
              const pianothermal::PowerSource measured = p == Power::external ? pianothermal::PowerSource::external
                                                       : p == Power::battery ? pianothermal::PowerSource::battery
                                                                             : pianothermal::PowerSource::unknown;
              const pianothermal::PowerSource handed = pianothermal::profilePower(measured, pianothermal::Profile(mode));
              const View v = view(c, in, true);
              // PianoThermal's ceilings: external caps (Balanced) only for an external source; battery and unknown: Power Saver's.
              CHECK((handed == pianothermal::PowerSource::external) == (v.profile != Profile::saver));
            };
            turn(start, lpm0);
            turn(power, lpm);
          }
  // Without PianoThermal's call (unsupported: piano-cpufreq < 2): never asked again, the caps by the power source.
  Engine u(actLid());
  Inputs in = base();
  in.lpm = true;
  in.power = Power::external;
  Actions a = u.step(in, 0);
  CHECK(str(a).find("profile:1") != std::string::npos);
  u.profileDone(1, Result::unsupported);
  in.lpm = false;
  CHECK(str(u.step(in, 0)).find("profile:") == std::string::npos);
  in.lpm = true;
  CHECK(str(u.step(in, 0)).find("profile:") == std::string::npos);
}

static void observe()
{
  // Level 1: the same decisions (the shell logs them as "would"), the power key always macOS's.
  Config c = actLid();
  c.act = false;
  Engine e(c);
  Inputs in = base();
  CHECK(run(e, in) == "root:kIOPMSetACAdaptorConnected (none) root:kIOPMEnableClamshell root:kIOPMClamshellOpened");
  Actions out;
  const char *why = "";
  CHECK(e.powerKey(in, 100, out, &why) == Key::passThrough && out.n == 0);
}

static void parse()
{
  bool on = false;
  uint32_t mask = 0;
  parseSleep("on; state 1, poll 100 ms, wake mask 0x13, max 0 s; suspends 0 (aborted 0)", &on, &mask);
  CHECK(on && mask == 0x13);
  parseSleep("off; state 1, poll 100 ms, wake mask 0x1, max 0 s", &on, &mask);
  CHECK(!on && mask == 1);
  parseSleep("not built\n", &on, &mask);
  CHECK(!on && mask == 0);
  parseSleep(nullptr, &on, &mask);
  CHECK(!on && mask == 0);
  parseSleep("on; wake mask 0X1f", &on, &mask);
  CHECK(on && mask == 0x1f);
  parseSleep("on; wake mask 0x100000002", &on, &mask);
  CHECK(on && mask == 0);
  parseSleep("on; wake mask 0x2unexpected", &on, &mask);
  CHECK(on && mask == 0);
}

// machdep.piano_sleep's read resolved (2026-11-12, queue5 P10: every 0062-0064 kernel answered EPERM, the OID without CTLFLAG_KERN,
// and PianoPolicy took it for "absent": no sleep on close).
static void resolve()
{
  bool on = true;
  uint32_t mask = 99;
  // The kernel's string wins over the boot arguments.
  CHECK(resolveSleep(0, "on; state 1, poll 100 ms, wake mask 0x3, max 0 s", 0, 0x13, &on, &mask) == SleepSource::kernel);
  CHECK(on && mask == 0x3);
  CHECK(resolveSleep(0, "off; state 1, poll 100 ms, wake mask 0x1, max 0 s", 1, 0x13, &on, &mask) == SleepSource::kernel);
  CHECK(!on && mask == 1);
  // EPERM: the OID exists; the state is the kernel's rule from the boot arguments.
  CHECK(resolveSleep(kErrPerm, "", 1, 0x13, &on, &mask) == SleepSource::bootArgs);
  CHECK(on && mask == 0x13);
  CHECK(resolveSleep(kErrPerm, "", 1, kWakePowerKey, &on, &mask) == SleepSource::bootArgs);   // piano-sleep-wake not given
  CHECK(on && mask == kWakePowerKey);
  CHECK(resolveSleep(kErrPerm, "", 0, 0x13, &on, &mask) == SleepSource::bootArgs);           // no piano-sleep: off, 0062's mask
  CHECK(!on && mask == kWakePowerKey);
  CHECK(resolveSleep(kErrPerm, "", 2, 0x13, &on, &mask) == SleepSource::bootArgs);           // 0062 takes only piano-sleep=1
  CHECK(!on);
  // ENOENT: a kernel before 0062. Anything else: unreadable. Neither is a system sleep, whatever the boot arguments say.
  on = true;
  CHECK(resolveSleep(kErrNoEnt, "", 1, 0x13, &on, &mask) == SleepSource::absent);
  CHECK(!on && mask == 0);
  on = true;
  CHECK(resolveSleep(22, "", 1, 0x13, &on, &mask) == SleepSource::unreadable);
  CHECK(!on && mask == 0);
  // The tablet's case end to end: the cover-open wake is armed by the boot arguments, so closing on battery sleeps.
  Config c;
  c.act = true;
  c.lid = true;
  Inputs in;
  in.lid = Lid::closed;
  in.attached = true;
  in.power = Power::battery;
  in.screen = Screen::on;
  CHECK(resolveSleep(kErrPerm, "", 1, kWakePowerKey | kWakeLid, &in.sleepOn, &in.wakeMask) == SleepSource::bootArgs);
  CHECK(view(c, in, true).close == Close::sleep);
  CHECK(resolveSleep(kErrNoEnt, "", 1, kWakePowerKey | kWakeLid, &in.sleepOn, &in.wakeMask) == SleepSource::absent);
  CHECK(view(c, in, true).close == Close::lock);
}

static void acDemandSleep()
{
  Config c = actLid(); c.profile = false; c.lidSleepAC = true;
  for (Power power : {Power::unknown, Power::battery, Power::external})
    for (bool armed : {false, true})
      for (bool on : {false, true}) for (bool wake : {false, true}) for (bool seen : {false, true}) {
        Inputs in = base(); in.power = power; in.lidSleepArmed = armed; in.sleepOn = on; in.wakeMask = wake ? kWakeLid : 0;
        CHECK((view(c, in, seen).close == Close::sleep) == (power != Power::unknown && armed && on && wake && seen));
      }
  Engine e(c); Inputs in = base(); in.power = Power::external;
  in.lidSleepArmed=false; CHECK(view(c,in,true).close==Close::lock);
  in.lidSleepArmed=true;
  CHECK(run(e, in).find("kIOPMSleepNow") == std::string::npos);
  in.lid = Lid::closed;
  const auto close = run(e, in);
  CHECK(close.find("kIOPMClamshellClosed") < close.find("kIOPMSleepNow"));
  CHECK(run(e, in).empty());
  in.lid = Lid::open; run(e, in); in.lid = Lid::closed;
  CHECK(run(e, in).find("kIOPMSleepNow") != std::string::npos);
  c.lidConflict = true; Engine conflict(c); in.lid = Lid::open; run(conflict, in); in.lid = Lid::closed;
  CHECK(run(conflict, in).empty());
}

// machdep.piano_policy_lid_sleep_ac: the runtime switch overrides the boot argument either way, on one boot. The daily choice
// (Ubuntu v1.4.0's: on a charger the cover locks only, charging goes on; on battery it sleeps) and the opt-in, back and forth.
static void acRuntimeSwitch()
{
  Config c = actLid(); c.profile = false;   // piano-policy-lid-sleep-ac absent (0)
  Engine e(c);
  Inputs in = base(); in.power = Power::external;
  CHECK(lidSleepAC(c, in) == false);
  in.lidSleepAC = 0;
  CHECK(run(e, in) == "root:kIOPMDisableClamshell root:kIOPMSetACAdaptorConnected (connected) root:kIOPMClamshellOpened");
  in.lid = Lid::closed;
  CHECK(run(e, in) == "root:kIOPMClamshellClosed");
  CHECK(view(c, in, true).close == Close::lock && std::strcmp(view(c, in, true).closeWhy, "on external power: lock only") == 0);
  in.lid = Lid::open;
  CHECK(run(e, in) == "root:kIOPMClamshellOpened user");
  // Opted in at run time with the cover open: clamshell sleep allowed, no demand yet; the close then demands one sleep.
  in.lidSleepAC = 1;
  CHECK(run(e, in) == "root:kIOPMEnableClamshell");
  in.lid = Lid::closed;
  CHECK(run(e, in) == "root:kIOPMClamshellClosed root:kIOPMSleepNow");
  CHECK(run(e, in).empty());
  // Back off while closed: clamshell sleep refused again, no further demand.
  in.lidSleepAC = 0;
  CHECK(run(e, in) == "root:kIOPMDisableClamshell");
  // The disarm still wins over the opt-in; and on battery the switch changes nothing.
  in.lidSleepAC = 1; in.lidSleepArmed = false;
  CHECK(view(c, in, true).close == Close::lock);
  in.lidSleepArmed = true; in.power = Power::battery;
  for (int ac : {-1, 0, 1}) { in.lidSleepAC = ac; CHECK(view(c, in, true).close == Close::sleep); }
  // -1 (not read): the boot argument's value.
  Config on = c; on.lidSleepAC = true; Inputs x = base(); x.power = Power::external;
  CHECK(lidSleepAC(on, x) && view(on, x, true).close == Close::sleep);
  x.lidSleepAC = 0;
  CHECK(!lidSleepAC(on, x) && view(on, x, true).close == Close::lock);
}

static void acDemandEpochs()
{
  Config c = actLid(); c.profile = false;
  Engine e(c);
  Inputs in = base();
  in.power = Power::external;
  in.lid = Lid::closed;
  in.lidSleepAC = 1;
  CHECK(run(e, in) == "root:kIOPMDisableClamshell root:kIOPMSetACAdaptorConnected (connected) root:kIOPMClamshellClosed");
  in.lidSleepArmed = false;
  in.lid = Lid::open;
  CHECK(run(e, in) == "root:kIOPMClamshellOpened user");
  in.lid = Lid::closed;
  CHECK(run(e, in) == "root:kIOPMClamshellClosed");
  in.lidSleepArmed = true;
  CHECK(run(e, in) == "root:kIOPMEnableClamshell root:kIOPMSleepNow");
  CHECK(run(e, in).empty());

  in.power = Power::unknown;
  CHECK(run(e, in) == "root:kIOPMDisableClamshell");
  in.power = Power::external;
  CHECK(run(e, in) == "root:kIOPMEnableClamshell root:kIOPMSleepNow");
  in.lid = Lid::unknown;
  CHECK(run(e, in) == "root:kIOPMDisableClamshell");
  in.lid = Lid::open;
  in.power = Power::battery;
  CHECK(run(e, in) == "root:kIOPMClamshellOpened user root:kIOPMSetACAdaptorConnected (none) root:kIOPMEnableClamshell");
  in.lid = Lid::closed;
  in.power = Power::external;
  CHECK(run(e, in) == "root:kIOPMSetACAdaptorConnected (connected) root:kIOPMClamshellClosed root:kIOPMSleepNow");
  CHECK(run(e, in).empty());
  in.lidSleepArmed = false;
  CHECK(run(e, in) == "root:kIOPMDisableClamshell");
  in.lidSleepAC = 0;
  in.lidSleepArmed = true;
  CHECK(run(e, in).empty());
}

// ------------------------------------------------------------------------------------------------------ 2026-11-29: the settings
// piano-power-settings (docs/policy.md section 13): the cover close on battery and on power, and the power key's short press, are
// live choices. The kernel defaults are today's behaviour (a battery close sleeps, an AC close locks, a press sleeps).

// The close rule, written out once more from the table of the settings (not from view()): the oracle.
static Close closeOracle(const Config &c, const Inputs &in, bool seenOpen)
{
  if (!c.lid || c.lidConflict || in.lid == Lid::unknown) return Close::none;
  if (in.power == Power::unknown) return Close::lock;
  const bool sleepChoice = in.power == Power::external ? (in.lidSleepAC < 0 ? c.lidSleepAC : in.lidSleepAC != 0)
                                                       : (in.lidSleepBattery < 0 ? c.lidSleepBattery : in.lidSleepBattery != 0);
  if (!sleepChoice) return Close::lock;
  return in.lidSleepArmed && in.sleepOn && (in.wakeMask & kWakeLid) && seenOpen ? Close::sleep : Close::lock;
}

// Every setting x cover x power source x boot default x safety gate x system sleep x seen-open.
static void settingsClose()
{
  unsigned n = 0, sleeps = 0, locks = 0;
  for (int lidOn = 0; lidOn < 2; ++lidOn)
    for (int conflict = 0; conflict < 2; ++conflict)
      for (Lid lid : {Lid::unknown, Lid::open, Lid::closed})
        for (Power power : {Power::unknown, Power::battery, Power::external})
          for (int batt : {-1, 0, 1}) for (int ac : {-1, 0, 1})
            for (int bootBatt = 0; bootBatt < 2; ++bootBatt) for (int bootAc = 0; bootAc < 2; ++bootAc)
              for (int armed = 0; armed < 2; ++armed) for (int sleep = 0; sleep < 3; ++sleep) for (int seen = 0; seen < 2; ++seen) {
                Config c = actLid();
                c.lid = lidOn; c.lidConflict = conflict; c.lidSleepBattery = bootBatt; c.lidSleepAC = bootAc;
                Inputs in = base();
                in.lid = lid; in.power = power; in.lidSleepBattery = batt; in.lidSleepAC = ac; in.lidSleepArmed = armed;
                in.sleepOn = sleep > 0; in.wakeMask = kWakePowerKey | (sleep == 2 ? kWakeLid : 0);
                const View v = view(c, in, seen);
                const Close want = closeOracle(c, in, seen);
                CHECK(v.close == want);
                CHECK(*v.closeWhy);
                ++n; sleeps += want == Close::sleep; locks += want == Close::lock;
              }
  CHECK(n == 2 * 2 * 3 * 3 * 3 * 3 * 2 * 2 * 2 * 3 * 2 && sleeps > 0 && locks > 0);
  // The defaults are today's rule: the kernel's own values change nothing against a build without the settings.
  Config today = actLid();
  CHECK(today.lidSleepBattery && !today.lidSleepAC && !today.powerKeyDisplayOff);
  Inputs in = base();
  in.lid = Lid::closed;
  in.power = Power::battery;
  CHECK(view(today, in, true).close == Close::sleep && std::strcmp(view(today, in, true).closeWhy, "on battery: sleep") == 0);
  in.power = Power::external;
  CHECK(view(today, in, true).close == Close::lock && std::strcmp(view(today, in, true).closeWhy, "on external power: lock only") == 0);
  // The reason named for the new branch, and the order of reasons (the power source first, then the choice, then the gates).
  in.power = Power::battery;
  in.lidSleepBattery = 0;
  CHECK(view(today, in, true).close == Close::lock &&
        std::strcmp(view(today, in, true).closeWhy, "on battery: display off only (piano-power-settings)") == 0);
  in.power = Power::unknown;
  CHECK(std::strcmp(view(today, in, true).closeWhy, "power source unknown (piano-power-ps=1 publishes it): lock only") == 0);
  in.power = Power::battery;
  in.lidSleepBattery = 1; in.lidSleepArmed = false;
  CHECK(std::strcmp(view(today, in, true).closeWhy, "lid sleep not armed: physical observation pending") == 0);
  // The name list for the status line.
  CHECK(std::strcmp(sleepChoiceName(true), "sleep") == 0 && std::strcmp(sleepChoiceName(false), "display off") == 0);
}

// The power key's short press: every setting x cover x display x startedDark x system sleep x hold time x boot switches.
static void settingsPowerKey()
{
  unsigned n = 0;
  for (int act = 0; act < 2; ++act) for (int powerKey = 0; powerKey < 2; ++powerKey)
    for (int action : {-1, 0, 1}) for (int bootAction = 0; bootAction < 2; ++bootAction)
      for (Lid lid : {Lid::unknown, Lid::open, Lid::closed}) for (Screen screen : {Screen::unknown, Screen::on, Screen::off})
        for (int dark = 0; dark < 2; ++dark) for (int sleep = 0; sleep < 2; ++sleep)
          for (uint32_t held : {1u, 200u, kLongPressMs - 1, kLongPressMs, 5000u}) {
            Config c = actLid();
            c.act = act; c.powerKey = powerKey; c.powerKeyDisplayOff = bootAction;
            Inputs in = base();
            in.lid = lid; in.screen = screen; in.sleepOn = sleep; in.powerKeyAction = action;
            const bool displayOff = action < 0 ? bootAction != 0 : action != 0;
            Engine e(c);
            Actions out;
            const char *why = "";
            const Key k = e.powerKey(in, held, out, &why, dark);
            CHECK(*why);
            ++n;
            if (!act || !powerKey || held >= kLongPressMs || !sleep) { CHECK(k == Key::passThrough && out.n == 0); continue; }
            if (lid == Lid::closed) { CHECK(k == Key::ignored && out.n == 0); continue; }
            if (dark || screen == Screen::off) { CHECK(k == Key::wakeDisplay && str(out) == "user"); continue; }
            if (displayOff) CHECK(k == Key::displayOff && str(out) == "display");
            else CHECK(k == Key::sleep && str(out) == "root:kIOPMSleepNow");
          }
  CHECK(n == 2 * 2 * 3 * 2 * 3 * 3 * 2 * 2 * 5);
}

// A display-off request: served when the display follows, a system sleep after kDisplayFallbackMs when it does not, once.
static void settingsDisplayRequest()
{
  Config c = actLid(); c.profile = false; c.powerKeyDisplayOff = true;
  Inputs in = base();
  in.screen = Screen::on; in.displayChanges = 10;
  {  // served: the display goes off within the window
    Engine e(c);
    Actions a;
    const char *why = "";
    CHECK(e.powerKey(in, 200, a, &why) == Key::displayOff && str(a) == "display");
    CHECK(!e.displayPending() && e.displayDeadlineMs(1000) == 0);
    e.displayRequested(1000, in.displayChanges);
    CHECK(e.displayPending() && e.displayRequests() == 1);
    CHECK(e.displayDeadlineMs(1000) == kDisplayFallbackMs && e.displayDeadlineMs(1500) == kDisplayFallbackMs - 500 &&
          e.displayDeadlineMs(3000) == 1 && e.displayDeadlineMs(9000) == 1);
    Actions none;
    CHECK(!e.displayCheck(in, 1000, none) && none.n == 0 && e.displayPending());
    Inputs off = in; off.screen = Screen::off; off.displayChanges = 11;
    CHECK(!e.displayCheck(off, 1400, none) && none.n == 0 && !e.displayPending() && e.displayFollowed() == 1);
    // Nothing later: the answered request does not fall back.
    CHECK(!e.displayCheck(in, 9000, none) && none.n == 0 && e.displayFellBack() == 0);
  }
  {  // not served: still on one ms before the window ends, then exactly one kIOPMSleepNow
    Engine e(c);
    e.displayRequested(5000, in.displayChanges);
    Actions a;
    CHECK(!e.displayCheck(in, 5000 + kDisplayFallbackMs - 1, a) && a.n == 0 && e.displayPending());
    CHECK(e.displayCheck(in, 5000 + kDisplayFallbackMs, a) && str(a) == "root:kIOPMSleepNow" &&
          std::strcmp(a.a[0].why, "display-off request not served: sleep instead") == 0);
    CHECK(!e.displayPending() && e.displayFellBack() == 1 && e.displayDeadlineMs(99999) == 0);
    Actions b;
    CHECK(!e.displayCheck(in, 20000, b) && b.n == 0);
  }
  {  // a second request while pending keeps the first's time; the count still rises
    Engine e(c);
    e.displayRequested(100, in.displayChanges);
    e.displayRequested(900, in.displayChanges);
    Actions a;
    CHECK(e.displayRequests() == 2 && e.displayCheck(in, 100 + kDisplayFallbackMs, a) && a.n == 1);
  }
  {  // the cover closes during the window: the cover's rule has the display; nothing falls back
    Engine e(c);
    e.displayRequested(0, in.displayChanges);
    Inputs closed = in; closed.lid = Lid::closed;
    Actions a;
    CHECK(!e.displayCheck(closed, kDisplayFallbackMs + 500, a) && a.n == 0 && !e.displayPending() && e.displayFellBack() == 0);
  }
  {  // a display change message with the display still reading on (a quick off-on) also ends the wait
    Engine e(c);
    e.displayRequested(0, in.displayChanges);
    Inputs moved = in; moved.displayChanges = in.displayChanges + 2;
    Actions a;
    CHECK(!e.displayCheck(moved, kDisplayFallbackMs + 1, a) && a.n == 0 && !e.displayPending());
  }
  {  // an unknown display state is not "off": the request falls back too
    Engine e(c);
    Inputs unknown = in; unknown.screen = Screen::unknown;
    e.displayRequested(0, in.displayChanges);
    Actions a;
    CHECK(e.displayCheck(unknown, kDisplayFallbackMs, a) && a.n == 1);
  }
  {  // a clock that moved back (a wake) cannot underflow the window
    Engine e(c);
    e.displayRequested(10000, in.displayChanges);
    Actions a;
    CHECK(!e.displayCheck(in, 5, a) && a.n == 0 && e.displayDeadlineMs(5) == kDisplayFallbackMs);
  }
  // Level 1 and powerkey=0 never produce the request.
  Config obs = c; obs.act = false;
  Engine e1(obs);
  Actions a;
  const char *why = "";
  CHECK(e1.powerKey(in, 200, a, &why) == Key::passThrough && a.n == 0);
  Config off = c; off.powerKey = false;
  Engine e2(off);
  CHECK(e2.powerKey(in, 200, a, &why) == Key::passThrough && a.n == 0 && std::strcmp(why, "piano-policy-powerkey=0") == 0);
}

// The settings across a sequence: battery display off and AC sleep together (the unplug and plug of a closed cover), the live
// switch of the battery choice while closed, and the shell's sequence for a battery display-off close.
static void settingsSequences()
{
  {  // Battery: display off. The close is the AC lock-only sequence (Disable, battery, Closed); the root domain never sleeps.
    Config c = actLid(); c.profile = false;
    Engine e(c);
    Inputs in = base();
    in.lidSleepBattery = 0;
    in.lidSleepAC = 0;
    CHECK(run(e, in) == "root:kIOPMDisableClamshell root:kIOPMSetACAdaptorConnected (none) root:kIOPMClamshellOpened");
    in.lid = Lid::closed;
    CHECK(run(e, in) == "root:kIOPMClamshellClosed");
    CHECK(run(e, in).empty());
    // The choice flips to sleep while closed: sleep allowed again at once (the root domain sleeps on the next evaluation).
    in.lidSleepBattery = 1;
    CHECK(run(e, in) == "root:kIOPMEnableClamshell");
    in.lidSleepBattery = 0;
    CHECK(run(e, in) == "root:kIOPMDisableClamshell");
    // Open again: the cover wakes the display.
    in.lid = Lid::open;
    CHECK(run(e, in) == "root:kIOPMClamshellOpened user");
  }
  {  // Mixed choices with the cover closed: battery display off, power sleep (opt-in). Plug in: one demand sleep; unplug: lock only.
    Config c = actLid(); c.profile = false;
    Engine e(c);
    Inputs in = base();
    in.lidSleepBattery = 0;
    in.lidSleepAC = 1;
    in.power = Power::battery;
    in.lid = Lid::open;
    run(e, in);
    in.lid = Lid::closed;
    CHECK(run(e, in) == "root:kIOPMClamshellClosed");
    in.power = Power::external;
    CHECK(run(e, in) == "root:kIOPMSetACAdaptorConnected (connected) root:kIOPMEnableClamshell root:kIOPMSleepNow");
    CHECK(run(e, in).empty());
    in.power = Power::battery;
    CHECK(run(e, in) == "root:kIOPMDisableClamshell root:kIOPMSetACAdaptorConnected (none)");
    in.power = Power::external;
    CHECK(run(e, in) == "root:kIOPMSetACAdaptorConnected (connected) root:kIOPMEnableClamshell root:kIOPMSleepNow");
  }
  {  // The reverse mix: battery sleep (today), power display off. Unplug with the cover closed: the root domain may sleep.
    Config c = actLid(); c.profile = false;
    Engine e(c);
    Inputs in = base();
    in.lidSleepBattery = 1;
    in.lidSleepAC = 0;
    in.power = Power::external;
    in.lid = Lid::closed;
    CHECK(run(e, in) == "root:kIOPMDisableClamshell root:kIOPMSetACAdaptorConnected (connected) root:kIOPMClamshellClosed");
    in.power = Power::battery;
    const std::string unplug = run(e, in);
    CHECK(unplug.find("kIOPMEnableClamshell") == std::string::npos);   // never seen open since boot: still lock only (today's rule)
    in.lid = Lid::open;
    run(e, in);
    in.lid = Lid::closed;
    in.power = Power::external;
    run(e, in);
    in.power = Power::battery;
    CHECK(run(e, in) == "root:kIOPMSetACAdaptorConnected (none) root:kIOPMEnableClamshell");
  }
  {  // The kernel defaults against the rule before the settings existed: the same sequences, byte for byte.
    Config c = actLid(); c.profile = false;
    Config d = c;
    d.lidSleepBattery = true;
    d.powerKeyDisplayOff = false;
    Engine a(c), b(d);
    Inputs in = base();
    for (Power p : {Power::battery, Power::external, Power::battery})
      for (Lid l : {Lid::open, Lid::closed, Lid::open, Lid::closed}) {
        in.power = p; in.lid = l;
        CHECK(run(a, in) == run(b, in));
      }
    Inputs x = in;
    x.lidSleepBattery = 1; x.lidSleepAC = 0; x.powerKeyAction = 0;   // the sysctls at their defaults equal the unread (-1) state
    Engine f(c), g(c);
    for (Power p : {Power::battery, Power::external, Power::battery})
      for (Lid l : {Lid::open, Lid::closed, Lid::open, Lid::closed}) {
        in.power = p; in.lid = l; x.power = p; x.lid = l;
        CHECK(run(f, in) == run(g, x));
      }
  }
}

int main()
{
  table();
  rapidReopenAndReclose();
  acDemandSleep();
  acRuntimeSwitch();
  acDemandEpochs();
  coverOnBattery();
  coverRecovery();
  bootClosed();
  noSleep();
  lidOff();
  keyboard();
  motion();
  displayEventsTick();
  profile();
  lpmOnly();
  highPowerMode();
  energySnapshotTransitions();
  profileUnsupported();
  thermalSharedSlot();
  ownGpuSlot();
  profileReachesThermal();
  observe();
  parse();
  resolve();
  settingsClose();
  settingsPowerKey();
  settingsDisplayRequest();
  settingsSequences();
  if (failures) {
    std::printf("policy_host: %d of %d checks FAILED\n", failures, checks);
    return 1;
  }
  std::printf("policy_host: all %d checks passed\n", checks);
  return 0;
}
