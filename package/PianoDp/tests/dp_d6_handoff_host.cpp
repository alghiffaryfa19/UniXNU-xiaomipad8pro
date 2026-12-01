// SPDX-License-Identifier: GPL-2.0-or-later
// Built by run-dp-host.sh against PianoPower's PAN codec and generated PHY tables.
// D6 handoff model. AUX, the work loop, scanout, and IOMFB callbacks are simulated.
// DpHotplug supplies the EDID, link training, IRQ recovery, and timing admission.
#include "DpHandoffModel.h"
#include "PianoMca.h"
#include "PortEvents.h"

namespace {
using namespace pianodp;
using namespace pianodp::test;

PianoUsbcObservation connector(uint16_t version, bool attached, bool reverse, unsigned generation = 1)
{
  PianoUsbcObservation observation{};
  observation.version = PIANO_USBC_OBSERVATION_VERSION;
  observation.owned = observation.ready = observation.valid = 1;
  observation.generation = generation;
  observation.expires_ms = 5000;
  observation.ucsi_version = version;
  observation.connector = 1;
  observation.status_bytes = 11;
  observation.status[2] = attached ? 0x49 : 0; // connected and partner's Alt Mode flag
  observation.status[10] = reverse ? 0x40 : 0; // UCSI 2.x orientation bit
  return observation;
}

void testPanHandoff()
{
  Handoff h;
  // Exercise the same enable, receive, fan-out and per-port ACK codec as PianoPower.
  // No UCSI writes, USB role changes or hardware are simulated by these calls.
  PianoMca mca;
  piano_mca_init(&mca, 0, 0);
  piano_mca_link(&mca, 1);
  uint8_t request[PIANO_MCA_PAN_REQUEST_BYTES];
  const auto reply = PanMessage{0x0c, 0x80, 0, 0, 1, 0, 0, 0, PIANO_MCA_PAN_WRITE};
  CHECK(piano_mca_pan_next(&mca, request) == sizeof request && request[12] == PIANO_MCA_PAN_ENABLE);
  CHECK(piano_mca_receive(&mca, reply.data(), sizeof request) == McaPanDone);
  const PianoPortClient client{[](void *context, const PianoPortEvent *event) {
    static_cast<Handoff *>(context)->receive(event->data, event->length);
  }};
  CHECK(piano_port_events(&client, &h) == 0);
  const auto deliver = [&](const PanMessage &wire) {
    CHECK(piano_mca_receive(&mca, wire.data(), wire.size()) == McaPanNotified);
    CHECK(piano_port_publish(wire.data(), wire.size()) == 1);
    CHECK(piano_mca_pan_next(&mca, request) == sizeof request && request[12] == PIANO_MCA_PAN_ACK && request[16] == wire[12]);
    CHECK(piano_mca_receive(&mca, reply.data(), sizeof request) == McaPanDone);
  };

  h.sinkEdid = makeEdid(kUhd60, {kCta});
  for (uint8_t pin : {3, 4, 5}) {
    for (uint8_t orientation : {0, 1}) {
      const bool reverse = orientation == 1;
      // 1.10 contributes attachment only. Its orientation byte is deliberately opposite.
      h.observe(pin == 3 ? connector(pianoucsi::kV1_1, true, !reverse) : connector(pianoucsi::kV2_0, true, reverse));
      auto wire = panMessage(true, false, pin, orientation);
      deliver(wire);
      h.advance(Handoff::kDebounceMs);
      const bool twoLanes = pin == 4;
      active(h, kDpHbr2Khz, twoLanes ? 2 : 4, twoLanes ? 1920 : 3840, twoLanes ? 1080 : 2160,
             twoLanes ? 148500000 : 594000000);
      const QmpRoute expected{uint8_t(twoLanes ? 2 : 4), uint8_t(twoLanes ? 0xf8 : 0xe0),
                             uint8_t((twoLanes ? 0x18 : 0) | (reverse ? 0x60 : 0)), uint8_t(twoLanes ? 3 : 2),
                             uint8_t(reverse ? 3 : 2), uint8_t(reverse ? 0x4c : 0x5c)};
      CHECK(h.qmpRoute == expected);

      wire[20] |= 0x80; // short HPD pulse, sampled HPD stays high
      deliver(wire);
      h.run();
      CHECK(h.port.lastIrq().linkHealthy && h.qmpRoute == expected && h.registrations == h.removals + 1);

      wire[14] = kMuxNone;
      wire[20] = 0x80; // safe state, including stray IRQ bit with HPD low
      deliver(wire);
      h.run();
      parked(h);
    }
  }
  CHECK(h.probes == 6 && h.phyAttempts == 6 && h.irqReads == 6 && h.teardowns == 6);
  CHECK(piano_port_seen() == 18);
  piano_port_reset_for_test();
}

void testRouteInvalidation()
{
  Handoff h;
  h.observe(connector(pianoucsi::kV2_0, true, true));
  CHECK(h.panel.submit(1));
  const Flip panelFlip = h.panel.begin();

  auto bad = panMessage(true, true, 3, 1);
  for (uint8_t mux : std::array<uint8_t, 5>{kMuxNone, kMuxUsb3, kMuxUsb3Dp, kMuxTunnel, 0xff}) {
    bad[14] = mux;
    h.receive(bad.data(), bad.size());
    h.advance(Handoff::kDebounceMs);
  }
  for (uint8_t pin : {0, 1, 2, 7}) h.signal(true, true, pin, 1);
  h.signal(true, true, 3, 0); // UCSI and PAN disagree
  h.signal(true, true, 3, 0xff); // UCSI cannot fill in an absent PAN orientation
  h.advance(Handoff::kDebounceMs);
  parked(h);
  CHECK(!h.probes && !h.irqReads && h.notices.empty());

  h.signal(true, false, 3, 1);
  h.advance(Handoff::kDebounceMs);
  active(h, kDpHbr2Khz, 4, 1920, 1080, 148500000);
  auto foreign = panMessage(false, true, 3, 1);
  h.receive(foreign.data(), foreign.size() - 1);
  h.receive(foreign.data(), foreign.size() + 1);
  foreign[12] = 1;
  h.receive(foreign.data(), foreign.size());
  h.run();
  CHECK(h.probes == 1 && !h.teardowns);

  h.observe(connector(pianoucsi::kV2_0, true, false));
  h.run();
  parked(h);
  h.observe(connector(pianoucsi::kV2_0, true, true));
  h.advance(Handoff::kDebounceMs);
  parked(h); // corroboration alone cannot replay the old PAN

  h.signal(true, false, 3, 1);
  h.advance(Handoff::kDebounceMs);
  h.observe(connector(pianoucsi::kV2_0, true, true, 2));
  h.run();
  parked(h); // a new PPM generation needs its own PAN
  h.observe(connector(pianoucsi::kV2_0, false, false, 2));
  h.signal(true, true, 3, 1);
  h.advance(Handoff::kDebounceMs);
  parked(h); // a fresh disconnect vetoes stale HPD high
  h.advance(5001); // the UCSI witness expired, even though its publisher is silent
  h.signal(true, false, 3, 1);
  h.advance(Handoff::kDebounceMs);
  active(h, kDpHbr2Khz, 4, 1920, 1080, 148500000);
  CHECK(h.probes == 3 && h.panel.present(panelFlip));
  auto replaced = panMessage(true, true, 3, 1);
  replaced[11] = 0; // header SVID changed, even though payload SVID and HPD stayed set
  h.receive(replaced.data(), replaced.size());
  h.run();
  parked(h);

  h.signal(true, false, 3, 1);
  h.advance(Handoff::kDebounceMs);
  active(h, kDpHbr2Khz, 4, 1920, 1080, 148500000);
  h.observe({}); // the PPM owner went away before a replacement is observed
  h.run();
  parked(h);
}

void testOrientationAndTrainingFallback()
{
  Handoff h;
  plug(h);
  CHECK(h.external.submit(1) && h.panel.submit(1));
  const Flip stale = h.external.begin();
  const Flip panelFlip = h.panel.begin();
  h.observe(connector(pianoucsi::kV1_1, true, false));
  h.signal(true, true); // queue IRQ on the old route
  h.signal(true, true, 3, 1); // same pin and high HPD, but the polarity changed
  CHECK(!h.vblank(stale));
  h.run();
  parked(h);
  CHECK(!h.irqReads && (h.external.completed.back() == Completion{stale, false}));

  h.maxTrainedRate = kDpHbrKhz; // HBR2 fails CR
  h.maxEqualizedRate = kDpRbrKhz; // HBR passes CR but fails EQ
  h.advance(Handoff::kDebounceMs - 1);
  CHECK(h.probes == 1);
  h.advance(1);
  active(h, kDpRbrKhz, 4, 1920, 1080, 148500000);
  CHECK(h.qmpRoute && h.qmpRoute->typec == 3 && h.qmpRoute->phyMode == 0x4c);
  // The sink advertised HBR3, but the piano cap applies before the first attempt.
  constexpr uint32_t rates[]{kDpHbr2Khz, kDpHbr2Khz, kDpHbrKhz, kDpRbrKhz};
  CHECK(h.phySelections.size() == std::size(rates));
  for (size_t i = 0; i < std::size(rates); ++i)
    CHECK(h.phySelections[i].rateKhz == rates[i] && h.phySelections[i].lanes == 4);
  CHECK(h.external.submit(stale.swap));
  CHECK(!h.vblank(stale) && h.vblank(h.external.begin()) && h.panel.present(panelFlip));

  h.signal(true, false, 5, 1); // another four-lane pin still invalidates the current stream
  h.run();
  parked(h);
  h.advance(Handoff::kDebounceMs);
  active(h, kDpRbrKhz, 4, 1920, 1080, 148500000);
  unplug(h);
  parked(h);
}

void testDebounceAndIrqStorm()
{
  Handoff h;
  const auto panel = h.panel.framebuffer;
  CHECK(h.panel.submit(1) && h.panel.submit(2));
  const Flip panelFlip = h.panel.begin();

  h.signal(true);
  h.advance(Handoff::kDebounceMs - 1);
  CHECK(!h.probes);
  unplug(h); // bounce just before the first deadline
  h.signal(true);
  for (unsigned i = 0; i < 1024; ++i) h.signal(true, true);
  h.advance(Handoff::kDebounceMs - 1);
  CHECK(!h.probes && !h.irqReads && h.notices.empty());
  h.advance(1);
  active(h, kDpHbr2Khz, 4, 1920, 1080, 148500000);
  CHECK(h.probes == 1 && h.phyAttempts == 1 && h.edidReads == 8);

  CHECK(h.external.submit(1) && h.external.submit(2) && h.external.submit(3));
  CHECK(h.vblank(h.external.begin())); // normal completion
  const Flip old = h.external.begin();
  const std::weak_ptr<Framebuffer> retired = h.external.framebuffer;
  for (unsigned turn = 1; turn <= 3; ++turn) {
    for (unsigned i = 0; i < 1024; ++i) h.signal(true, true);
    h.run();
    CHECK(h.irqReads == turn && h.probes == 1 && h.streamStarts == 1 && !h.teardowns);
    CHECK(h.external.pending == old && h.notices.size() == 1 && h.port.lastIrq().linkHealthy);
  }

  for (unsigned i = 0; i < 1024; ++i) h.signal(true, true);
  h.signal(false, true); // HPD-low wins over the queued IRQ and the in-flight external flip
  CHECK(!h.vblank(old));
  h.run();
  parked(h);
  CHECK(h.irqReads == 3 && h.teardowns == 1 && h.notices.size() == 2 && retired.expired());
  CHECK((h.notices.back() == Notice{old.generation, false, kPanelPath, false, false, false, 0}));
  CHECK((h.external.completed == std::vector<Completion>{
      {{old.generation, 1}, true}, {old, false}, {{old.generation, 3}, false}}));
  CHECK(!h.vblank(old) && !h.external.submit(4));
  CHECK(h.panel.framebuffer == panel && h.panel.pending == panelFlip && h.panel.completed.empty());
  CHECK(h.panel.present(panelFlip) && h.panel.present(h.panel.begin()) && panel->lastSwap == 2);

  for (unsigned i = 0; i < 1024; ++i) h.signal(false, true);
  h.run();
  CHECK(h.teardowns == 1 && h.notices.size() == 2 && h.external.completed.size() == 3);
  plug(h);
  CHECK(h.external.submit(old.swap));
  const Flip fresh = h.external.begin();
  CHECK(fresh.generation != old.generation && !h.vblank(old) && h.vblank(fresh));

  // A storm with lost alignment still services one IRQ and makes one fresh link.
  h.healthy = false;
  CHECK(h.external.submit(4));
  const Flip interrupted = h.external.begin();
  for (unsigned i = 0; i < 1024; ++i) h.signal(true, true);
  h.run();
  active(h, kDpHbr2Khz, 4, 1920, 1080, 148500000);
  CHECK(h.irqReads == 4 && h.probes == 3 && h.streamStarts == 3 && h.teardowns == 2);
  CHECK(h.notices.size() == 5 && h.notices[3].generation == interrupted.generation && !h.notices[3].connected);
  CHECK((h.external.completed.back() == Completion{interrupted, false}) && !h.vblank(interrupted));
  CHECK(h.panel.framebuffer == panel && panel->lastSwap == 2 && h.panel.completed.size() == 2);
  unplug(h);
  parked(h);
}

void testTrainingUnplugAndStreamRollback()
{
  for (Pattern phase : {Pattern::Tps1, Pattern::Tps2}) {
    Handoff h;
    CHECK(h.panel.submit(1));
    const Flip panelFlip = h.panel.begin();
    h.unplugDuring = phase;
    plug(h);
    parked(h);
    CHECK(h.probes == 1 && h.edidReads == 8 && h.phyAttempts == 1 && !h.streamStarts);
    CHECK(h.trainingReads == (phase == Pattern::Tps1 ? 0u : 1u) && h.blockedAux == 2);
    CHECK(h.teardowns == 1 && h.notices.empty() && h.external.completed.empty());
    CHECK(h.panel.present(panelFlip));
    plug(h);
    active(h, kDpHbr2Khz, 4, 1920, 1080, 148500000);
    unplug(h);
    parked(h);
  }

  Handoff h;
  constexpr DpuClaims busyIntf{kPanelPath.ctl, kBothPaths.intf, kPanelPath.dsc};
  h.claims = busyIntf; // another client owns INTF0
  plug(h);
  parked(h, Hotplug::StreamFailed, busyIntf);
  unplug(h);
  h.claims = kPanelPath;
  h.failStart = true; // failure after reserving CTL1 and INTF0
  plug(h);
  parked(h, Hotplug::StreamFailed);
  CHECK(h.streamStarts == 2 && h.teardowns == 2 && h.notices.empty() && !h.registrations);
  unplug(h);
  h.failStart = false;
  plug(h);
  active(h, kDpHbr2Khz, 4, 1920, 1080, 148500000);
  unplug(h);
  parked(h);
}

void testModeAdmission()
{
  Handoff h;
  h.sinkEdid = makeEdid(kUhd60, {kCta, displayId()});
  plug(h);
  active(h, kDpHbr2Khz, 4, 3840, 2160, 594000000);
  CHECK(h.port.modes().count == 5); // duplicate UHD60 DTD and VIC share a timing
  unplug(h);

  plug(h, 4); // pin D leaves two lanes for DP
  active(h, kDpHbr2Khz, 2, 2560, 1440, 241500000);
  CHECK(h.port.modes().count == 4 && h.port.modes().modes[0].pixelHz == 241500000);
  CHECK(h.port.modes().modes[1].pixelHz == 148500000 && h.port.modes().modes[2].refresh16_16 == (24u << 16));
  CHECK(h.selected == h.port.modes().modes[0] && h.port.modes().modes[3].refresh16_16 == (30u << 16));
  unplug(h);

  h.maxTrainedLanes = 2;
  h.maxTrainedRate = kDpHbrKhz;
  const unsigned attempts = h.phyAttempts;
  plug(h); // four lanes routed, but the sink trains at HBR on two lanes
  active(h, kDpHbrKhz, 2, 1920, 1080, 148500000);
  CHECK(h.phyAttempts == attempts + 5 && h.port.modes().count == 1);
  unplug(h);

  h.maxTrainedRate = kDpHbr2Khz;
  h.sinkEdid = makeEdid(kUhd60, {displayId(1)});
  plug(h, 4);
  active(h, kDpHbr2Khz, 2, 2560, 1440, 241500000);
  CHECK(h.port.modes().count == 1);
  unplug(h);

  const size_t notices = h.notices.size();
  const unsigned starts = h.streamStarts;
  h.sinkEdid = makeEdid(kUhd60);
  plug(h, 4);
  parked(h, Hotplug::NoMode); // preferred timing exceeds the actual budget, with no fallback
  unplug(h);
  h.maxTrainedLanes = 4;
  h.sinkEdid = makeEdid(kHd60, {kCta, displayId(2)});
  plug(h);
  parked(h, Hotplug::NoMode); // multi-tile: reject the entire SST publication, even the 1080p DTD
  CHECK(h.notices.size() == notices && h.streamStarts == starts);
}

void testSleepAndWake()
{
  using Sleep = Handoff::Sleep;
  Handoff h;
  const auto panel = h.panel.framebuffer;
  for (Sleep domain : {Sleep::Display, Sleep::System}) {
    h.sinkEdid = makeEdid(kHd60, {kCta});
    plug(h);
    active(h, kDpHbr2Khz, 4, 1920, 1080, 148500000); // admitted base DTD stays preferred over UHD
    CHECK(h.panel.submit(1) && h.external.submit(1) && h.external.submit(2));
    const Flip panelFlip = h.panel.begin();
    const Flip stale = h.external.begin();
    const std::weak_ptr<Framebuffer> retired = h.external.framebuffer;
    const size_t completions = h.external.completed.size();
    h.signal(true, true); // sleep must cancel the pending IRQ
    h.power(domain, true);
    parked(h);
    CHECK(retired.expired() && !h.vblank(stale));
    CHECK((h.notices.back() == Notice{stale.generation, false, kPanelPath, false, false, false, 0}));
    CHECK(h.external.completed.size() == completions + 2);
    CHECK((h.external.completed[completions] == Completion{stale, false}));
    CHECK((h.external.completed.back() == Completion{{stale.generation, 2}, false}));

    const unsigned probes = h.probes, reads = h.edidReads, teardowns = h.teardowns;
    const size_t notices = h.notices.size();
    h.power(Sleep::System, true);
    h.advance(5 * Handoff::kDebounceMs);
    CHECK(h.teardowns == teardowns && h.notices.size() == notices && !h.irqReads);
    if (domain == Sleep::Display) {
      h.power(Sleep::Display, false); // system sleep is still holding the link down
      h.advance(2 * Handoff::kDebounceMs);
      CHECK(h.probes == probes);
    }
    h.sinkEdid = makeEdid(kUhd60, {displayId()});
    h.signal(true, true, 4); // current pin assignment can change while asleep
    h.power(Sleep::System, false);
    h.advance(Handoff::kDebounceMs - 1);
    CHECK(h.probes == probes && h.edidReads == reads && h.notices.size() == notices);
    h.advance(1);
    active(h, kDpHbr2Khz, 2, 2560, 1440, 241500000);
    CHECK(h.probes == probes + 1 && h.edidReads == reads + 16 && !h.irqReads);
    CHECK(h.external.submit(stale.swap));
    const Flip fresh = h.external.begin();
    CHECK(fresh.generation != stale.generation && !h.vblank(stale) && h.vblank(fresh));
    CHECK(h.panel.framebuffer == panel && h.panel.present(panelFlip));
    unplug(h);
    parked(h);
  }

  h.signal(true);
  h.advance(Handoff::kDebounceMs - 1);
  h.power(Sleep::System, true); // sleep cancels a pending plug, too
  h.advance(1);
  h.signal(false, true);
  const unsigned probes = h.probes;
  h.power(Sleep::System, false);
  h.advance(2 * Handoff::kDebounceMs);
  parked(h);
  CHECK(h.probes == probes);

  plug(h);
  h.power(Sleep::Display, true);
  const size_t notices = h.notices.size();
  h.sinkEdid[127] ^= 1; // fresh EDID is corrupt, so the old mode must not reappear
  h.power(Sleep::Display, false);
  h.advance(Handoff::kDebounceMs);
  parked(h, Hotplug::BadEdid);
  CHECK(h.probes == probes + 2 && h.notices.size() == notices);
}
} // namespace

int main()
{
  testPanHandoff();
  testRouteInvalidation();
  testOrientationAndTrainingFallback();
  testDebounceAndIrqStorm();
  testTrainingUnplugAndStreamRollback();
  testModeAdmission();
  testSleepAndWake();
  std::puts("PianoDp D6 handoff host tests: passed");
}
