// SPDX-License-Identifier: BSD-2-Clause-Patent
// The USB-C connector arbiter (package/include/PianoUsbcArbiter.h) and the board lease word (PianoUsbComboLease.h): epochs, PAN
// ownership, admission, the live switch store with its dead-man timer, and a two-holder model (the USB2 host loan and DP) driven
// through every ordering of the dock sequences of the C0 plan: attach, mux 0->1->2 / 0->1->3, HPD before or after the host, DP
// failure while the host runs, host end while DP runs, detach in every phase, flip, an old PAN, epoch loss, a power-role change,
// sleep. The invariant under test: a failure or end in one holder never revokes the other; only an epoch change ends both.
#include "PianoUsbcArbiter.h"
#include "PianoUsbComboLease.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using namespace pianousbc;

static unsigned gChecks, gFailures;
#define CHECK(x)                                                                \
  do {                                                                          \
    ++gChecks;                                                                  \
    if (!(x)) {                                                                 \
      if (++gFailures < 20) std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); \
    }                                                                           \
  } while (0)

enum Partner : uint8_t { kNone = 0, kDfp = 1, kUfp = 2, kCableUfp = 4 };

static PianoUsbcObservation sample(uint32_t generation, uint64_t now, bool connected, uint8_t partner = kUfp, bool provider = false,
                                   bool usb = true)
{
  PianoUsbcObservation s{};
  s.version = PIANO_USBC_OBSERVATION_VERSION;
  s.owned = s.ready = s.valid = 1;
  s.generation = generation;
  s.updated_ms = now;
  s.expires_ms = now + 15000;
  s.connector = 1;
  s.status_bytes = 16;
  uint32_t w = 0;
  if (connected) w |= 1u << 19 | uint32_t(partner) << 29 | (usb ? 1u << 21 : 0);
  if (connected && provider) w |= 1u << 20;
  std::memcpy(s.status, &w, 4);
  return s;
}

static std::array<uint8_t, 32> pan(uint8_t mux, uint8_t orientation = 0, uint8_t pin = 0, bool hpd = false, bool irq = false)
{
  std::array<uint8_t, 32> d{};
  const uint32_t owner = 0x800c, type = 1, op = 0x16u | (pin ? 0xff01u << 16 : 0);
  std::memcpy(d.data(), &owner, 4);
  std::memcpy(d.data() + 4, &type, 4);
  std::memcpy(d.data() + 8, &op, 4);
  d[12] = 0;
  d[13] = orientation;
  d[14] = mux;
  d[20] = uint8_t(pin | (hpd ? 0x40 : 0) | (irq ? 0x80 : 0));
  return d;
}

static void testPolicy()
{
  PolicyStore store;
  PianoUsbcPolicy p = store.snapshot(0);
  for (unsigned sw = 0; sw != PIANO_USBC_SW_COUNT; ++sw) CHECK(policyGet(p, sw, 7) == 7);   // unset = the consumer's boot value
  PianoUsbcPolicy none{};                                                                   // no PianoPower: version 0
  CHECK(policyGet(none, PIANO_USBC_SW_HOST, 1) == 1);
  CHECK(!store.write(PIANO_USBC_SW_HOST, 2, 10) && !store.write(PIANO_USBC_SW_DP, 3, 10));
  CHECK(store.write(PIANO_USBC_SW_HOST, 3, 10) && store.write(PIANO_USBC_SW_DP, 4, 10) && store.write(PIANO_USBC_SW_LANES, 3, 10));
  CHECK(store.write(PIANO_USBC_SW_HOST_DEADLINE_S, 0, 10) && store.write(PIANO_USBC_SW_HOST_DEADLINE_S, 3601, 10));
  CHECK(store.write(PIANO_USBC_SW_STRICT, 2, 10) && store.write(PIANO_USBC_SW_COUNT, 0, 10));
  CHECK(!store.write(PIANO_USBC_SW_LANES, 4, 10) && !store.write(PIANO_USBC_SW_DIO_USB, 0, 10));
  p = store.snapshot(20);
  CHECK(policyGet(p, PIANO_USBC_SW_HOST, 0) == 2 && policyGet(p, PIANO_USBC_SW_DP, 0) == 3 && policyGet(p, PIANO_USBC_SW_LANES, 0) == 4);
  CHECK(policyGet(p, PIANO_USBC_SW_DIO_USB, 1) == 0 && policyGet(p, PIANO_USBC_SW_STRICT, 1) == 1);
  CHECK(!store.write(PIANO_USBC_SW_HOST, -1, 30));   // -1 unsets
  p = store.snapshot(30);
  CHECK(policyGet(p, PIANO_USBC_SW_HOST, 1) == 1 && !((p.set >> PIANO_USBC_SW_HOST) & 1u));
  // The dead-man timer: no renewal for lease_s seconds turns the function switches off; safety switches go back to boot values.
  CHECK(!store.write(PIANO_USBC_SW_HOST, 2, 1000) && !store.write(PIANO_USBC_SW_SINKHOST, 1, 1000) &&
        !store.write(PIANO_USBC_SW_SOURCE, 1, 1000) && !store.write(PIANO_USBC_SW_STRICT, 0, 1000) &&
        !store.write(PIANO_USBC_SW_LEASE_S, 60, 1000));
  CHECK(store.remaining(31000) == 30000);
  p = store.snapshot(61000);
  CHECK(!p.expired && policyGet(p, PIANO_USBC_SW_HOST, 0) == 2);
  const uint32_t serial = p.serial;
  p = store.snapshot(61001);
  CHECK(p.expired && p.serial == serial + 1 && store.remaining(61001) == 0);
  CHECK(policyGet(p, PIANO_USBC_SW_HOST, 1) == 0 && policyGet(p, PIANO_USBC_SW_DP, 3) == 0 && policyGet(p, PIANO_USBC_SW_SINKHOST, 1) == 0 &&
        policyGet(p, PIANO_USBC_SW_SOURCE, 1) == 0 && policyGet(p, PIANO_USBC_SW_DRSWAP, 1) == 0);
  CHECK(policyGet(p, PIANO_USBC_SW_STRICT, 1) == 1 && policyGet(p, PIANO_USBC_SW_DIO_USB, 1) == 1 &&
        policyGet(p, PIANO_USBC_SW_HOST_DEADLINE_S, 60) == 60);
  CHECK(store.snapshot(99999).expired);   // latched
  store.renew(100000);
  p = store.snapshot(100001);
  CHECK(!p.expired && policyGet(p, PIANO_USBC_SW_HOST, 0) == 2);
  store.reset(100002);
  p = store.snapshot(1000000);
  CHECK(!p.set && !p.expired && policyGet(p, PIANO_USBC_SW_HOST, 1) == 1);
  CHECK(!store.write(PIANO_USBC_SW_LEASE_S, 0, 5));   // 0: no timer
  CHECK(!store.snapshot(UINT64_MAX / 2).expired);
}

static void testLease()
{
  PianoUsbComboLease lease;
  CHECK(lease.claimUsb2Host() && !lease.claimUsb2Host() && lease.usb2HostHeld());
  CHECK(!lease.claimUsb3(false) && !lease.borrowUsb3ForDp(false));        // UTMI host excludes a SuperSpeed PIPE route
  CHECK(lease.claimDp(false, true) && lease.word() == (PianoUsbComboLease::kUsb2Host | PianoUsbComboLease::kDp));   // DP4 beside it
  CHECK(!lease.claimDp(false, false));
  lease.releaseUsb2Host();                                                   // the host ends: DP keeps its claim
  CHECK(lease.word() == PianoUsbComboLease::kDp && !lease.claimUsb3(false));
  CHECK(lease.claimUsb2Host());                                              // and a new loan joins the running DP
  lease.releaseDp();                                                         // DP ends: the host keeps its bit
  CHECK(lease.word() == PianoUsbComboLease::kUsb2Host);
  lease.releaseDp(true);
  CHECK(lease.word() == PianoUsbComboLease::kUsb2Host);
  lease.releaseUsb2Host();
  CHECK(!lease.word());
  // The USB3 rules are unchanged: DP2 pins the same-orientation route, DP4 refuses it, USB2HOST refuses it.
  CHECK(lease.claimUsb3(true) && !lease.claimUsb2Host() && !lease.claimDp(false, true) && !lease.claimDp(true, false));
  CHECK(lease.claimDp(true, true) && !lease.releaseUsb3(true) && !lease.claimUsb2Host());
  lease.releaseDp();
  CHECK(lease.releaseUsb3(true) && !lease.word());
  CHECK(lease.borrowUsb3ForDp(false) && lease.word() == (1u | PianoUsbComboLease::kDp) && !lease.claimUsb2Host());
  lease.releaseDp(true);
  CHECK(!lease.word());
}

static void testEpochsAndPan()
{
  Arbiter a;
  uint64_t now = 1000;
  CHECK(a.plan().version == PIANO_USBC_PLAN_VERSION && !a.plan().valid);
  a.ucsi(sample(3, now, false), now);
  const uint64_t empty = a.epoch();
  CHECK(a.plan().valid && !a.plan().connected && !a.plan().admitted);
  // A PAN that arrives before the first connected status stays in the epoch (disconnected -> connected does not bump).
  auto p1 = pan(1);
  CHECK(a.pan(p1.data(), 32, now += 5));
  now += 5; a.ucsi(sample(3, now, true, kUfp, false), now);
  CHECK(a.epoch() == empty && a.plan().pan && a.plan().mux == 1 && a.plan().connected && a.plan().data == 1 && a.plan().power == 2);
  CHECK(a.plan().admitted == PIANO_USBC_FN_USB2HOST);
  // Alt mode: mux 1 -> 2 (pin C, HPD) is a plan update in the same epoch: USB2 host stays admitted, DP joins.
  auto c = pan(2, 0, 3, true);
  CHECK(a.pan(c.data(), 32, now += 100));
  CHECK(a.epoch() == empty && a.plan().pin == 3 && a.plan().hpd && a.plan().admitted == (PIANO_USBC_FN_USB2HOST | PIANO_USBC_FN_DP));
  // Many UCSI refreshes and 10 minutes later: same epoch, same PAN (no age in the plan).
  for (int i = 0; i != 100; ++i) { now += 6000; a.ucsi(sample(3, now, true, kUfp, false), now); }
  CHECK(a.epoch() == empty && a.plan().pan && a.plan().admitted == (PIANO_USBC_FN_USB2HOST | PIANO_USBC_FN_DP));
  // Partner flags (alt mode) change: not part of the identity.
  auto alt = sample(3, now += 10, true, kUfp, false);
  alt.status[2] |= 1u << 6;   // bit 22, alt-mode flag
  a.ucsi(alt, now);
  CHECK(a.epoch() == empty);
  // Power-role change (the dock's charger pulled: we become the source): a new epoch ends both.
  now += 10; a.ucsi(sample(3, now, true, kUfp, true), now);
  const uint64_t swapped = a.epoch();
  CHECK(swapped == empty + 1 && !a.plan().pan && !(a.plan().admitted & PIANO_USBC_FN_DP) &&
        a.plan().admitted == PIANO_USBC_FN_USB2HOST && a.plan().power == 1);
  // Detach: a new epoch, nothing admitted.
  now += 10; a.ucsi(sample(3, now, false), now);
  CHECK(a.epoch() == swapped + 1 && !a.plan().admitted && !a.plan().connected);
  // The Mac (a DFP): never a host admission; data role device.
  now += 10; a.ucsi(sample(3, now, true, kDfp, false), now);
  CHECK(!(a.plan().admitted & PIANO_USBC_FN_USB2HOST) && a.plan().data == 2);
  const uint64_t mac = a.epoch();
  // Generation change and transport loss bump.
  now += 10; a.ucsi(sample(4, now, true, kDfp, false), now);
  CHECK(a.epoch() == mac + 1);
  a.revoke();
  CHECK(a.epoch() == mac + 2 && !a.plan().valid && !a.plan().admitted);
  // Stale or unowned samples are not valid, and do not resurrect a PAN.
  auto stale = sample(4, now, true, kUfp, false);
  a.ucsi(stale, now + 20000);
  CHECK(!a.plan().valid && !a.plan().admitted);
  // Malformed PANs are refused.
  auto bad = pan(1);
  CHECK(!a.pan(bad.data(), 31, now) && !a.pan(nullptr, 32, now));
  bad[12] = 1;
  CHECK(!a.pan(bad.data(), 32, now));
  bad = pan(1);
  bad[4] = 2;
  CHECK(!a.pan(bad.data(), 32, now));
  // Pins: A/B refused, D needs mux 3, lanes policy filters.
  Arbiter b;
  b.ucsi(sample(1, now, true, kCableUfp, false), now);
  auto pinA = pan(2, 0, 1, true);
  b.pan(pinA.data(), 32, now);
  CHECK(b.plan().admitted == PIANO_USBC_FN_USB2HOST);
  auto pinDwrongMux = pan(2, 0, 4, true);
  b.pan(pinDwrongMux.data(), 32, now);
  CHECK(!(b.plan().admitted & PIANO_USBC_FN_DP));
  auto pinD = pan(3, 1, 4, true);
  b.pan(pinD.data(), 32, now);
  CHECK(b.plan().admitted == (PIANO_USBC_FN_USB2HOST | PIANO_USBC_FN_DP) && b.plan().orientation == 1);
  PolicyStore store;
  store.write(PIANO_USBC_SW_LANES, 4, now);
  b.refresh(0, store.snapshot(now));
  CHECK(b.plan().admitted == PIANO_USBC_FN_USB2HOST);   // D/F excluded by lanes=4
  store.write(PIANO_USBC_SW_LANES, 2, now);
  b.refresh(0, store.snapshot(now));
  CHECK(b.plan().admitted & PIANO_USBC_FN_DP);
  auto noHpd = pan(3, 1, 4, false);
  b.pan(noHpd.data(), 32, now);
  CHECK(!(b.plan().admitted & PIANO_USBC_FN_DP));
  // A USB3 route in the lease word excludes the UTMI host and DP4 (not DP2).
  auto pinC = pan(2, 0, 3, true);
  b.pan(pinC.data(), 32, now);
  b.refresh(1, store.snapshot(now));
  store.write(PIANO_USBC_SW_LANES, 0, now);
  b.refresh(1, store.snapshot(now));
  CHECK(!b.plan().admitted);
  b.pan(pinD.data(), 32, now);
  CHECK(b.plan().admitted == PIANO_USBC_FN_DP);
  // Mux none / tunnel with a connected UFP: no host admission from a PAN that says no USB.
  auto tunnel = pan(4);
  b.refresh(0, store.snapshot(now));
  b.pan(tunnel.data(), 32, now);
  CHECK(!b.plan().admitted);
  // Holder reports: HELD marks the function until the epoch changes; a report for an old epoch is ignored.
  b.pan(pinC.data(), 32, now);
  const uint64_t e = b.epoch();
  b.report(PIANO_USBC_FN_DP, e, PIANO_USBC_HOLDER_HELD, 2);
  CHECK(b.plan().held == PIANO_USBC_FN_DP && b.plan().admitted == PIANO_USBC_FN_USB2HOST && b.plan().dp_state == PIANO_USBC_HOLDER_HELD);
  b.report(PIANO_USBC_FN_USB2HOST, e - 1, PIANO_USBC_HOLDER_HELD, 1);
  CHECK(!(b.plan().held & PIANO_USBC_FN_USB2HOST));
  b.report(PIANO_USBC_FN_USB2HOST, e, PIANO_USBC_HOLDER_RUNNING, 2);
  CHECK(b.plan().host_state == PIANO_USBC_HOLDER_RUNNING && b.plan().host_level == 2 && b.plan().held == PIANO_USBC_FN_DP);
  now += 1; b.ucsi(sample(1, now, false), now);
  CHECK(!b.plan().held && b.epoch() == e + 1);
  // The state line prints without overflow.
  char line[1024];
  size_t used = 0;
  auto print = [&](const char *fmt, auto... args) {
    if (used + 1 >= sizeof line) return;
    const int n = std::snprintf(line + used, sizeof line - used, fmt, args...);
    if (n > 0) used = std::min(sizeof line - 1, used + size_t(n));
  };
  stateLine(b.plan(), store.snapshot(now), now, store.remaining(now), print);
  CHECK(used > 200 && used < sizeof line - 1 && std::strstr(line, "lanes=0") && std::strstr(line, "host=boot"));
}

// ------------------------------------------------------------------------------------------------ the two-holder model
enum Event : uint8_t {
  kAttachUfpSink, kAttachUfpSource, kPanUsb, kPanDpC, kPanDpD, kPanDpCflip, kHostOn, kHostOff, kDpOn, kDpOff, kDpFail, kHostFail,
  kDetach, kRevoke, kPowerSwap, kOldPan, kSleep, kWake, kEventCount
};

struct Model {
  Arbiter arb;
  PolicyStore store;
  PianoUsbComboLease lease;
  uint64_t now = 1000;
  uint32_t generation = 1;
  bool connected = false, provider = false, asleep = false;
  struct Holder {
    bool running = false, held = false;
    uint64_t epoch = 0;
    uint8_t pin = 0;
  } host, dp;
  bool dpUsb3 = false;   // DP2 shares a USB3 route (none in C0: D/F waits for C2's "USB3 dark")
  std::vector<Event> trace;

  explicit Model()
  {
    store.write(PIANO_USBC_SW_HOST, 0, now);
    store.write(PIANO_USBC_SW_DP, 0, now);
    arb.ucsi(sample(generation, now, false), now);
  }
  void observe() { arb.ucsi(sample(generation, now, connected, kUfp, provider), now); }

  // Each holder acts only on its own lease bits and its own plan admission (what PianoUsbHost and PianoDp do).
  void hosts()
  {
    arb.refresh(lease.word(), store.snapshot(now));
    const PianoUsbcPolicy pol = store.snapshot(now);
    const auto &p = arb.plan();
    const bool want = policyGet(pol, PIANO_USBC_SW_HOST, 1) && !asleep;
    if (host.running && (p.epoch != host.epoch || !want || !(p.admitted & PIANO_USBC_FN_USB2HOST))) stopHost(false);
    if (host.held && p.epoch != host.epoch) {
      host.held = false;
      lease.releaseUsb2Host();   // the model's later reclaim (on the tablet a held controller stays held for the boot guard)
    }
    if (!host.running && !host.held && want && (p.admitted & PIANO_USBC_FN_USB2HOST)) {
      if (lease.claimUsb2Host()) {
        host.running = true;
        host.epoch = p.epoch;
        arb.report(PIANO_USBC_FN_USB2HOST, p.epoch, PIANO_USBC_HOLDER_RUNNING, 1);
      }
    }
    const bool wantDp = policyGet(pol, PIANO_USBC_SW_DP, 2) && !asleep;
    if (dp.running && (p.epoch != dp.epoch || !wantDp || !(p.admitted & PIANO_USBC_FN_DP) || p.pin != dp.pin)) stopDp(false);
    if (dp.held && p.epoch != dp.epoch) {
      dp.held = false;
      lease.releaseDp();   // a later verified restore returns the claim
    }
    if (!dp.running && !dp.held && wantDp && (p.admitted & PIANO_USBC_FN_DP)) {
      const bool four = pinLanes(p.pin) == 4;
      if (four ? lease.claimDp(false, p.orientation == 1) : (dpUsb3 && lease.claimDp(true, p.orientation == 1))) {
        dp.running = true;
        dp.epoch = p.epoch;
        dp.pin = p.pin;
        arb.report(PIANO_USBC_FN_DP, p.epoch, PIANO_USBC_HOLDER_RUNNING, 2);
      }
    }
  }
  void stopHost(bool failed)
  {
    host.running = false;
    host.held = failed;
    if (!failed) lease.releaseUsb2Host();   // a held controller keeps its bit (PIPE state unverified)
    arb.report(PIANO_USBC_FN_USB2HOST, host.epoch, failed ? PIANO_USBC_HOLDER_HELD : PIANO_USBC_HOLDER_OFF, 1);
  }
  void stopDp(bool failed)
  {
    dp.running = false;
    dp.held = failed;
    if (!failed) lease.releaseDp();          // a held restore keeps the claim
    arb.report(PIANO_USBC_FN_DP, dp.epoch, failed ? PIANO_USBC_HOLDER_HELD : PIANO_USBC_HOLDER_OFF, 2);
  }

  void apply(Event e)
  {
    trace.push_back(e);
    now += 250;
    const bool hostBefore = host.running, dpBefore = dp.running;
    const uint64_t epochBefore = arb.epoch();
    switch (e) {
      case kAttachUfpSink: case kAttachUfpSource:
        if (connected) return;
        connected = true;
        provider = e == kAttachUfpSource;
        observe();
        break;
      case kPanUsb: { auto d = pan(1); arb.pan(d.data(), 32, now); break; }
      case kPanDpC: { auto d = pan(2, 0, 3, true); arb.pan(d.data(), 32, now); break; }
      case kPanDpD: { auto d = pan(3, 0, 4, true); arb.pan(d.data(), 32, now); break; }
      case kPanDpCflip: {   // a flip is an unplug and a plug the other way round
        connected = false;
        observe();
        connected = true;
        observe();
        auto d = pan(2, 1, 3, true);
        arb.pan(d.data(), 32, now);
        break;
      }
      case kHostOn: store.write(PIANO_USBC_SW_HOST, 2, now); break;
      case kHostOff: store.write(PIANO_USBC_SW_HOST, 0, now); break;
      case kDpOn: store.write(PIANO_USBC_SW_DP, 3, now); break;
      case kDpOff: store.write(PIANO_USBC_SW_DP, 0, now); break;
      case kDpFail: if (dp.running) stopDp(true); break;
      case kHostFail: if (host.running) stopHost(true); break;
      case kDetach: connected = false; observe(); break;
      case kRevoke: arb.revoke(); ++generation; observe(); break;
      case kPowerSwap: if (connected) { provider = !provider; observe(); } break;
      case kOldPan: for (int i = 0; i != 20; ++i) { now += 60000; observe(); } break;   // 20 minutes of quiet refreshes
      case kSleep: asleep = true; break;
      case kWake: asleep = false; observe(); break;
      default: break;
    }
    const bool epochChanged = arb.epoch() != epochBefore;
    // The failure of one holder, or a switch of one function, never changes the epoch and never ends the other holder.
    if (e == kDpFail || e == kDpOff || e == kDpOn) CHECK(!epochChanged);
    if (e == kHostFail || e == kHostOff || e == kHostOn) CHECK(!epochChanged);
    if (e == kPanUsb || e == kPanDpC || e == kPanDpD || e == kOldPan) CHECK(!epochChanged);   // PANs re-plan, never end
    hosts();
    if (e == kDpFail || e == kDpOff) CHECK(host.running == hostBefore || !hostBefore);
    if ((e == kDpFail || e == kDpOff) && hostBefore) CHECK(host.running);
    if ((e == kHostFail || e == kHostOff) && dpBefore) CHECK(dp.running);
    if ((e == kPanDpC || e == kPanDpD || e == kPanUsb || e == kOldPan) && hostBefore) CHECK(host.running);
    // Only an epoch change (or the holder's own switch or sleep) ends a running holder.
    if (hostBefore && !host.running) CHECK(epochChanged || e == kHostFail || e == kHostOff || e == kSleep);
    if (dpBefore && !dp.running) CHECK(epochChanged || e == kDpFail || e == kDpOff || e == kSleep ||
                                       e == kPanUsb || e == kPanDpD);   // a PAN that leaves DP or picks D/F re-plans DP only
    // Single ownership and no cross-writes: each bit belongs to exactly one holder.
    CHECK(bool(lease.word() & PianoUsbComboLease::kUsb2Host) == (host.running || host.held));
    CHECK(bool(lease.word() & PianoUsbComboLease::kDp) == (dp.running || dp.held));
    CHECK(!(lease.word() & PianoUsbComboLease::kUsb3Mask));
    // After a detach nothing runs.
    if (!connected) CHECK(!host.running && !dp.running);
    // A running holder always runs in the current epoch.
    if (host.running) CHECK(host.epoch == arb.epoch());
    if (dp.running) CHECK(dp.epoch == arb.epoch());
  }
};

static void dump(const Model &m)
{
  static const char *const names[] = {"attach-sink", "attach-source", "pan-usb", "pan-dp-C", "pan-dp-D", "flip-C", "host-on", "host-off",
                                      "dp-on", "dp-off", "dp-fail", "host-fail", "detach", "revoke", "power-swap", "old-pan",
                                      "sleep", "wake"};
  for (Event e : m.trace) std::fprintf(stderr, " %s", names[e]);
  std::fprintf(stderr, "\n");
}

static void testHolders()
{
  // The plan's dock sequence (CONCURRENT.md section 4 A2): PD dock, mux 0 -> 1 -> 2, host and DP on, isolation both ways.
  {
    Model m;
    for (Event e : {kAttachUfpSink, kPanUsb, kHostOn}) m.apply(e);
    CHECK(m.host.running && !m.dp.running);
    m.apply(kPanDpC);   // the dock enters DP after the USB start: the host survives
    CHECK(m.host.running);
    m.apply(kDpOn);
    CHECK(m.host.running && m.dp.running && m.lease.word() == (PianoUsbComboLease::kUsb2Host | PianoUsbComboLease::kDp));
    m.apply(kDpOff);    // A4: dp=0, the host stays
    CHECK(m.host.running && !m.dp.running);
    m.apply(kDpOn);
    CHECK(m.dp.running);
    m.apply(kHostOff);  // A4: release, DP stays
    CHECK(!m.host.running && m.dp.running);
    m.apply(kHostOn);
    CHECK(m.host.running && m.dp.running);
    m.apply(kDpFail);   // a DP failure (held restore) never ends the host
    CHECK(m.host.running && !m.dp.running && m.dp.held && (m.arb.plan().held & PIANO_USBC_FN_DP));
    m.apply(kHostFail); // a host failure (held controller) never ends... nothing else runs here
    CHECK(!m.host.running && m.host.held);
    const uint64_t before = m.arb.epoch();
    m.apply(kPowerSwap); // A7: the charger pulled: a new epoch ends both and clears the held marks; the host is re-admitted in it,
                         // DP waits for a PAN of the new epoch
    CHECK(m.arb.epoch() == before + 1 && m.host.running && m.host.epoch == before + 1 && !m.dp.running && !m.arb.plan().held);
    m.apply(kDetach);
    CHECK(!m.lease.word());
  }
  // Pin D (b'): DP2 needs a USB3 route (C2 "USB3 dark" is not in C0): DP is refused, the host runs.
  {
    Model m;
    for (Event e : {kAttachUfpSink, kPanUsb, kHostOn, kDpOn, kPanDpD}) m.apply(e);
    CHECK(m.host.running && !m.dp.running && (m.arb.plan().admitted & PIANO_USBC_FN_DP));
  }
  // A dock plugged long before host=1: the old PAN still admits (epoch-committed).
  {
    Model m;
    for (Event e : {kAttachUfpSink, kPanUsb, kOldPan, kHostOn}) m.apply(e);
    CHECK(m.host.running);
  }
  // HPD before the host starts, then host.
  {
    Model m;
    for (Event e : {kAttachUfpSink, kPanDpC, kDpOn, kHostOn}) m.apply(e);
    CHECK(m.host.running && m.dp.running);
  }
  // Every ordering of a pool of eight events after the attach (40320 orderings each, two pools), all invariants checked per step.
  const std::array<std::array<Event, 8>, 3> pools = {{
      {kPanUsb, kPanDpC, kHostOn, kDpOn, kDpFail, kHostOff, kDetach, kOldPan},
      {kPanUsb, kPanDpCflip, kHostOn, kDpOn, kHostFail, kDpOff, kPowerSwap, kRevoke},
      {kPanDpC, kPanDpD, kHostOn, kDpOn, kSleep, kWake, kDpFail, kHostFail},
  }};
  for (auto pool : pools) {
    std::sort(pool.begin(), pool.end());
    unsigned runs = 0;
    do {
      Model m;
      m.apply(kAttachUfpSink);
      const unsigned before = gFailures;
      for (Event e : pool) m.apply(e);
      m.apply(kDetach);
      CHECK(!m.host.running && !m.dp.running);
      if (gFailures != before && gFailures < 25) dump(m);
      ++runs;
    } while (std::next_permutation(pool.begin(), pool.end()));
    CHECK(runs == 40320);
  }
}

int main()
{
  testPolicy();
  testLease();
  testEpochsAndPan();
  testHolders();
  std::printf("arbiter_host: %u checks, %u failures\n", gChecks, gFailures);
  return gFailures ? 1 : 0;
}
