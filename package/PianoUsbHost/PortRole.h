// SPDX-License-Identifier: GPL-2.0-or-later
// PianoUsbHost levels 3 and 4 (docs/drivers/usb-host.md H3/H4): what the port's witnesses say together, and the role switch between
// PianoDwc3's device mode and our host mode. Portable, no I/O (host tests in tests/ucsi_host.cpp).
//   witnesses  UCSI's GET_CONNECTOR_STATUS (UcsiClient.h: connected, partner type, power direction, the 2.x orientation bit), the
//              DSP's port notification (owner 0x800c: orientation and mux state), gpio61 (pmic-glink's orientation line, read at each
//              status as ucsi_glink reads it: high = reverse, meaningful only with a cable in), the PMIC's Type-C block when SPMI is
//              ours (not with PianoPower running: one observer channel serves one reader). The role is decideRole()'s
//              (UsbHostSurvey.h): UCSI's partner type first, a UFP (or a powered cable + UFP) -> host, a DFP -> device, nothing ->
//              device (the debug cable always finds PianoDwc3 armed).
//   switch     piano-usbhost-handoff=0: the decision is published and logged as "would switch", nothing is written).
//              On: host once the decision has read host for the debounce (1 s: a dock's data-role swap settles first), device at
//              once when it reads anything else (an unplug gives the port back to the debug cable without delay); a failed host
//              attempt is not repeated until the partner goes away.
#pragma once
#include "UsbHostSurvey.h"
#include "Ucsi.h"
#include "../include/PianoUsbcContract.h"
#include "../include/PianoUsbcArbiter.h"

namespace pianousbhost {

struct PortWitnesses {
  bool ucsiReady = false;            // the UCSI client is ready and its status valid
  uint16_t ucsiVersion = 0;
  pianoucsi::ConnectorStatus ucsi;
  bool panSeen = false;              // a port notification for port 0 since the generation began
  pianoucsi::PortNotification pan;
  bool gpioRead = false, gpioHigh = false;
  bool typecValid = false;
  TypecView typec;
};

// Use only the owner's committed snapshot; expired/invalid data cannot leave
// an old host-role witness armed. UCSI 1.x does not report orientation.
inline bool observePort(PortWitnesses &w, const PianoUsbcObservation &s, uint64_t now)
{
  w.ucsiReady = piano_usbc_observation_fresh(&s, now);
  w.ucsiVersion = s.ucsi_version;
  w.ucsi = w.ucsiReady ? pianoucsi::decodeStatus(s.status, s.status_bytes, s.ucsi_version)
                       : pianoucsi::ConnectorStatus();
  return w.ucsiReady;
}

struct PortView {
  RoleDecision role;
  bool known = false;                // some witness says whether a cable is in
  bool connected = false;
  int vbus = -1;                     // 1 we source VBUS (UCSI: provider; PMIC: source mode), 0 we sink, -1 unknown
  unsigned ucsiO = 0, panO = 0, gpioO = 0, pmicO = 0;   // each witness: 0 unknown, 1 normal, 2 reverse
  unsigned orientation = 0;          // the first known of UCSI (2.x), the port notification, gpio61, the PMIC
  bool orientationKnown = false, agree = true;
};

inline unsigned witness(int o) { return o == 0 ? 1 : o == 1 ? 2 : 0; }

inline PortView portView(const PortWitnesses &w)
{
  PortView v;
  RoleInput in;
  in.ucsiValid = w.ucsiReady && w.ucsi.valid;
  in.ucsiConnected = w.ucsi.connected;
  in.ucsiPartner = w.ucsi.partnerType;
  in.typecValid = w.typecValid;
  in.typec = w.typec;
  v.role = decideRole(in);
  if (in.ucsiValid) {
    v.known = true;
    v.connected = w.ucsi.connected;
    if (v.connected) v.vbus = w.ucsi.provider ? 1 : 0;
  } else if (w.typecValid) {
    v.known = true;
    v.connected = w.typec.attached;
    if (v.connected) v.vbus = w.typec.sourceMode ? 1 : 0;
  } else if (w.panSeen) {
    v.known = true;
    v.connected = w.pan.mux != pianoucsi::kMuxNone;
  }
  if (!v.connected) return v;
  v.ucsiO = in.ucsiValid ? witness(w.ucsi.orientation) : 0;
  v.panO = w.panSeen && w.pan.mux != pianoucsi::kMuxNone ? witness(pianoucsi::portOrientation(w.pan.orientation)) : 0;
  v.gpioO = w.gpioRead ? (w.gpioHigh ? 2 : 1) : 0;
  v.pmicO = w.typecValid && w.typec.attached ? w.typec.cc : 0;
  const unsigned seen[4] = {v.ucsiO, v.panO, v.gpioO, v.pmicO};
  for (unsigned s : seen) {
    if (!s) continue;
    if (!v.orientation) v.orientation = s;
    else if (s != v.orientation) v.agree = false;
  }
  v.orientationKnown = v.orientation != 0;
  return v;
}

// The real path's host gate (U1, the first real-device session; the port manager in PianoUsbHost.cpp): a fresh owner snapshot, a cable in, the decision host
// (UCSI: the partner is a UFP, or a powered cable + UFP) and a known power direction. By default only while we source VBUS (an OTG
// adapter, a bus-powered device: usb-host.md section 6.4); sinkHost (piano-usbhost-sinkhost=1) also while the partner powers the bus
// (a hub or dock with PD pass-through after its data-role swap, section 6.1). The Mac is a DFP: its decision is device either way.
inline bool hostGate(bool fresh, const PortView &v, bool sinkHost)
{
  if (!fresh || !v.known || !v.connected || v.role.role != Role::host) return false;
  return v.vbus == 1 || (sinkHost && v.vbus == 0);
}

// The command owner must have finished this generation's OTG board setup
// and armed its charging guard. These flags carry no electrical readback.
inline bool observedHostPowerReady(const PianoUsbcObservation &s, uint64_t now)
{
  constexpr uint32_t required = PIANO_USBC_HOST_OWN_BUS_GUARD | PIANO_USBC_HOST_BOARD_ACKED;
  return s.generation && piano_usbc_observation_fresh(&s, now) && (s.host_flags & required) == required;
}

// G3 (P7): a reverse-VBUS source loan may ask for or hold its permit only while PianoPower publishes the
// charging-settled flag: the daily CP/MiPPS stack has quiesced (no pump session holding the source, no MiPPS
// work in flight, no codec write pending) and the reverse gate may arm the boost. Without it the loan waits
// — charging keeps running until the settle completes, then the loan proceeds; nothing is ever refused.
inline bool sourcePowerSettled(const PianoUsbcObservation &s, uint64_t now)
{
  return piano_usbc_observation_fresh(&s, now) && (s.host_flags & PIANO_USBC_HOST_POWER_SETTLED) != 0;
}

// PAN is event-driven. Its own receipt time and generation bound how long a report
// can authorize host mode, even if the UCSI status continues to refresh.
constexpr uint64_t kPanFreshMs = 30000;
struct PanWitness {
  pianoucsi::PortNotification port;
  uint32_t generation = 0;
  uint64_t receivedMs = 0;
};

inline PanWitness receivePan(const uint8_t *data, uint32_t length, uint32_t generation, uint64_t now)
{
  using namespace pianoucsi;
  if (!data || length != 32 || get32(data + 4) != kTypeRequest) return {};
  const auto port = decodePort(data, length);
  if (!port.full || port.port != 0) return {};
  return {port, generation, now};
}

// A live loan's route. Stage C0 (G6): the mux is NOT part of it. A dock that enters DP after the USB start moves the PAN mux among
// USB3 / DP4 / USB3+DP2, which only re-plans the SS lanes; the UTMI host keeps its D+/D- pair. The route is the owner generation, the
// arbiter's connector epoch (a committed detach, partner or power-direction change bumps it), the power direction and the orientation.
struct HostRoute {
  uint32_t generation = 0;
  int vbus = -1;
  unsigned orientation = 0, mux = 0;   // mux: logged only
  uint64_t epoch = 0;                  // the arbiter's connector epoch (0: no plan)

  bool matches(const HostRoute &other) const
  {
    return generation == other.generation && epoch == other.epoch && vbus == other.vbus && orientation == other.orientation;
  }
};

// The PAN the arbiter committed to the current connector epoch (PianoUsbcArbiter.h): the same generation, mux and orientation as
// this driver's own PAN witness. Such a PAN admits a host without the 30 s receipt age (G7): a dock that was plugged long before the
// host switch was turned on, or a host re-admitted on the same connection, need no fresh PAN (the DSP sends PANs only on changes).
inline bool planCommitsPan(const PianoUsbcPlan &plan, const PanWitness &pan, uint32_t generation)
{
  const unsigned orientation = pan.port.orientation <= 1 ? pan.port.orientation : 2;
  return plan.version == PIANO_USBC_PLAN_VERSION && plan.valid && plan.pan && plan.connected && generation &&
         plan.generation == generation && pan.generation == generation && plan.mux == pan.port.mux &&
         plan.orientation == orientation;
}

// The UTMI host's mux values: USB3 only, DP 4 lanes (pin C/E: the SS lanes go to DP, D+/D- stay), USB3 + DP 2 lanes (C0, G5).
inline bool hostMuxAllowed(uint8_t mux)
{
  using namespace pianoucsi;
  return mux == kMuxUsb3 || mux == kMuxDp4 || mux == kMuxUsb3Dp;
}

// The strict host gate. With a full PAN of this generation: exactly the old path (the mux from the PAN, the USB partner flag, the
// PAN's orientation plus one independent witness). Without any PAN (nopan, the USBHOST-GATE fix): this firmware sends PANs only on
// altmode events (USBHOST-GATE.md §2/§3), so a plain non-PD OTG UFP gets none — admit it on the arbiter's committed plan instead,
// which for the current epoch already means a UFP partner, a known power direction, no PAN of the epoch and no USB3 route holding
// the PIPE (PianoUsbcArbiter.h admit). The route carries the plan's epoch, so any committed detach, partner or power change ends
// the loan at once. A DFP, a debug or an audio accessory never passes (the plan does not admit USB2HOST for them, and the legacy
// role decision keeps them in device mode). gpio61 is required specifically: with UCSI 1.10 and the PMIC gone it is the only
// independent orientation witness left. noPanAdmit (optional) reports that this admission took the no-PAN branch.
inline bool strictHostGate(bool fresh, PortWitnesses w, bool sinkHost, const PanWitness &pan,
                           uint32_t generation, uint64_t now, uint64_t panAfter, HostRoute *route = nullptr,
                           bool loanActive = false, bool epochCommitted = false, uint64_t epoch = 0,
                           bool nopan = false, const PianoUsbcPlan *plan = nullptr, bool *noPanAdmit = nullptr)
{
  using namespace pianoucsi;
  uint64_t routeEpoch = epoch;
  uint8_t routeMux = 0;
  bool noPan = false;
  if (pan.port.full) {
    // PAN reports changes, so a quiet cable may outlive the admission age.
    // A live loan still requires the same connector epoch and fresh UCSI. A PAN the arbiter committed to this epoch needs no age.
    if (!generation || pan.generation != generation || pan.receivedMs < panAfter ||
        now < pan.receivedMs || (!loanActive && !epochCommitted && now - pan.receivedMs >= kPanFreshMs)) return false;
    if (!hostMuxAllowed(pan.port.mux)) return false;
    if (!w.ucsiReady || !w.ucsi.valid || !(w.ucsi.partnerFlags & kPartnerFlagUsb)) return false;
    w.pan = pan.port;
    w.panSeen = true;
    routeMux = pan.port.mux;
  } else {
    // The no-PAN branch: the driver holds no PAN of this generation (it never weakens a PAN path) and the switch asks for the
    // fallback. The arbiter's committed plan, version-current and of this generation, must admit USB2HOST for an epoch that has
    // truly never seen a PAN, and carry the USB data witness: the partner's USB flag, else the partner type itself (UFP or a
    // powered cable + UFP — the single witness Linux and Android host this plug on, ucsi_partner_change).
    if (!nopan || !plan || !generation || plan->version != PIANO_USBC_PLAN_VERSION || !plan->valid || !plan->connected ||
        plan->generation != generation || plan->epoch == 0 || plan->epoch != epoch || plan->pan ||
        !(plan->admitted & PIANO_USBC_FN_USB2HOST) ||
        (!plan->usb_partner && plan->partner != kPartnerUfp && plan->partner != kPartnerCableUfp))
      return false;
    routeEpoch = plan->epoch;
    noPan = true;
  }
  const PortView v = portView(w);
  if (!hostGate(fresh, v, sinkHost) || !v.orientationKnown || !v.agree) return false;
  if (pan.port.full) {
    if (!v.panO || !(v.gpioO || v.ucsiO || v.pmicO)) return false;
  } else if (!v.gpioO) {
    return false;  // no PAN: gpio61 is the one independent witness (UCSI 1.10 gives no orientation, the PMIC is PianoPower's)
  }
  if (route) *route = {generation, v.vbus, v.orientation, routeMux, routeEpoch};
  if (noPan && noPanAdmit) *noPanAdmit = true;
  return true;
}

inline const char *powerName(int vbus)
{
  return vbus == 1 ? "we source VBUS" : vbus == 0 ? "we sink (the partner powers the bus)" : "power direction unknown";
}

// ------------------------------------------------------------------------------------------------------------ the switch
enum class SwitchAction : uint8_t { none, toHost, toDevice };
inline const char *actionName(SwitchAction a)
{
  return a == SwitchAction::toHost ? "to host" : a == SwitchAction::toDevice ? "to device" : "none";
}

struct RoleSwitch {
  bool enabled = false;
  uint32_t debounceMs = 1000;
  Role current = Role::device;       // the controller's role as we left it (device: PianoDwc3's or the firmware's)
  Role wanted = Role::device;
  uint64_t wantedSince = 0;
  bool failedThisConnection = false; // a host attempt failed: not again until the partner goes away
  bool deferred = false;             // the device side asked us to wait (PianoDwc3 still starting): retry at deferUntil
  uint64_t deferUntil = 0;
  uint32_t toHost = 0, toDevice = 0, failures = 0, wouldSwitch = 0;

  // The decision of this moment (none: device mode stays armed, as device), whether a cable is in. Returns what to do now.
  SwitchAction step(Role decided, bool connected, uint64_t now)
  {
    const Role want = connected && decided == Role::host ? Role::host : Role::device;
    if (want != wanted) {
      wanted = want;
      wantedSince = now;
      deferred = false;
      if (want == Role::host && current == Role::device && !enabled) wouldSwitch++;
    }
    if (!connected) failedThisConnection = false;
    if (current == Role::host && wanted != Role::host) return SwitchAction::toDevice;
    if (current == Role::device && wanted == Role::host && enabled && !failedThisConnection && now - wantedSince >= debounceMs &&
        (!deferred || now >= deferUntil))
      return SwitchAction::toHost;
    return SwitchAction::none;
  }
  // The action's outcome. A host attempt that failed leaves the controller in device mode (the kext returned it).
  void done(SwitchAction a, bool ok)
  {
    deferred = false;
    if (a == SwitchAction::toHost) {
      if (ok) {
        current = Role::host;
        toHost++;
      } else {
        failedThisConnection = true;
        failures++;
      }
    } else if (a == SwitchAction::toDevice) {
      current = Role::device;
      toDevice++;
      if (!ok) failures++;
    }
  }
  // The device side is not ready to hand over yet: ask again later.
  void defer(uint64_t until)
  {
    deferred = true;
    deferUntil = until;
  }
  // When step() must run again on its own (the debounce's end, a deferred retry); 0 none.
  uint64_t deadline() const
  {
    if (!enabled || current != Role::device || wanted != Role::host || failedThisConnection) return 0;
    const uint64_t t = wantedSince + debounceMs;
    return deferred && deferUntil > t ? deferUntil : t;
  }
};

}  // namespace pianousbhost
