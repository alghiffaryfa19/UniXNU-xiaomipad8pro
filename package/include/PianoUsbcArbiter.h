/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026 Leo Zhang. */
/* The USB-C connector arbiter (stage C0 of the dock concurrency plan): PianoPower, the sole UCSI owner and the receiver of every port
 * notification (PAN, owner 0x800c), publishes ONE connector plan per connector epoch, and the run-time switches of the port
 * (machdep.piano_usbc.*). The two functions that can share the port at once take their part of the board's one lease word
 * (PianoUsbComboLease.h) from it at run time:
 *   USB2HOST  PianoUsbHost's host loan on the DWC3 with UTMI as PIPE. It locks the QSCRATCH PIPE selection at UTMI and never touches
 *             the QMP or the DIO4485, so it coexists with 4-lane DP (pin C/E) and with a 2-lane DP route. It excludes a USB3 route
 *             (a SuperSpeed PIPE from the QMP).
 *   DP        PianoDp's DP4 (C/E, DP only on the QMP) or DP2 (D/F) lease. It writes DP_COM and the DIO4485 and only READS QSCRATCH.
 * The real exclusions stay hard and are not switches: device vs host on the one controller (ControllerLoan), USB3 vs DP4 on the QMP
 * (the lease word), sourcing vs sinking VBUS (the source permit).
 *
 * Failure isolation: a holder's failure marks only its own function "held" in the plan's epoch; it never bumps the epoch, so the other
 * holder's admission is unchanged. Only an epoch change (a committed detach or partner change, a DSP/charger generation change, a
 * channel loss) ends both.
 *
 * Epochs (the same model as the DP observation, UsbcObservation.h): the epoch changes on a new owner generation, on readiness lost,
 * and on a committed change of the connector identity (connected, power direction, partner type) while connected. A disconnected ->
 * connected commit stays in the epoch (a PAN that arrived just before the first connected status keeps belonging to it). A PAN belongs to
 * the epoch in which PianoPower's worker received it.
 *
 * Switches: each has a "set" bit. Unset = the consumer's boot-argument value, i.e. today's behaviour. -1 unsets. Writes and
 * machdep.piano_usbc.renew renew the dead-man timer; with lease_s > 0 and no renewal for lease_s seconds the FUNCTION switches (host,
 * sinkhost, source, drswap, dp) read 0 (off) and the safety switches fall back to their boot values; detach and a DFP partner already
 * force device mode on their own.
 *
 * Portable: no I/O, no locks (the kernel glue in PianoPower's PianoUsbcRelay.cpp serializes it under the relay lock). Host tests:
 * package/PianoPower/tests/arbiter_host.cpp. */
#ifndef PIANO_USBC_ARBITER_H
#define PIANO_USBC_ARBITER_H
#include <stdint.h>
#include "PianoUsbcContract.h"
#ifdef __cplusplus
extern "C" {
#endif

#define PIANO_USBC_PLAN_VERSION 4u
#define PIANO_USBC_POLICY_VERSION 1u

/* functions (plan.admitted / plan.held bits) */
#define PIANO_USBC_FN_USB2HOST 1u
#define PIANO_USBC_FN_DP 2u

/* the live switches (machdep.piano_usbc.<name>) */
enum {
    PIANO_USBC_SW_HOST = 0,        /* 0 off, 1 bounded loan (host_deadline_s), 2 attach-scoped (until unplug/role/fault/release) */
    PIANO_USBC_SW_HOST_DEADLINE_S, /* 1..3600: the bounded loan's budget (piano-usbhost-back) */
    PIANO_USBC_SW_STRICT,          /* 0/1: the strict USB2 host gate (piano-usbhost-strict-gate) */
    PIANO_USBC_SW_SINKHOST,        /* 0/1: host also while the partner powers the bus (piano-usbhost-sinkhost) */
    PIANO_USBC_SW_REPEATER,        /* 0/1: eUSB2 repeater host clock force at loan entry (piano-usbhost-repeater) */
    PIANO_USBC_SW_SOURCE,          /* 0/1: reverse VBUS permit requests (needs piano-power-reverse-vbus=1 at boot) */
    PIANO_USBC_SW_DRSWAP,          /* 0/1: ask the PPM for the DFP data role when a powered dock reads DFP (broker: C1) */
    PIANO_USBC_SW_DP,              /* 0 off, 1 AUX+DPCD+EDID, 2 + link training, 3 + stream/scan-out */
    PIANO_USBC_SW_LANES,           /* 0 any pin, 4 C/E only, 2 D/F only (an admission policy: the PPM picks the pin) */
    PIANO_USBC_SW_DIO_USB,         /* 0/1: DIO4485 USB D+/D- switch kept ON in pin C/E (default 1) */
    PIANO_USBC_SW_LEASE_S,         /* 0 no dead-man timer, 1..3600 s */
    PIANO_USBC_SW_NOPAN,           /* 0/1: the strict USB2 host gate admits a no-PAN OTG UFP on the plan's epoch (piano-usbhost-nopan) */
    PIANO_USBC_SW_COUNT
};

typedef struct {
    uint32_t version;              /* PIANO_USBC_POLICY_VERSION */
    uint32_t serial;               /* bumps on every accepted write, renew or reset */
    uint32_t set;                  /* bit per switch: explicitly set */
    uint32_t expired;              /* the dead-man timer ran out */
    int32_t value[PIANO_USBC_SW_COUNT];
    uint64_t renewed_ms;           /* the last write or renew */
} PianoUsbcPolicy;

/* holder states reported into the plan (host_state / dp_state) */
enum {
    PIANO_USBC_HOLDER_OFF = 0,     /* switched off (live or structural) */
    PIANO_USBC_HOLDER_WAITING,     /* enabled, nothing to do on this connector */
    PIANO_USBC_HOLDER_REFUSED,     /* enabled, the plan or a witness refuses this connector (see the holder's log) */
    PIANO_USBC_HOLDER_RUNNING,     /* holds its lease */
    PIANO_USBC_HOLDER_HELD,        /* failed in this epoch and holds its claim (restore unverified) or stopped for the epoch */
    PIANO_USBC_HOLDER_STRUCTURAL   /* the boot structure lacks this function (the switch cannot enable it) */
};

typedef struct {
    uint32_t version;              /* PIANO_USBC_PLAN_VERSION */
    uint32_t seq;                  /* bumps on every plan change */
    uint32_t generation;           /* the owner generation of the UCSI sample */
    uint64_t epoch;
    uint64_t updated_ms;           /* the committed UCSI sample */
    uint64_t pan_ms;               /* the PAN's receipt (worker time) */
    uint8_t valid;                 /* a fresh, committed UCSI sample in this epoch */
    uint8_t connected;
    uint8_t partner;               /* UCSI partner type: 0 none, 1 DFP, 2 UFP, 3 cable, 4 cable+UFP, 5 debug, 6 audio */
    uint8_t power;                 /* 0 unknown, 1 we source VBUS, 2 we sink */
    uint8_t data;                  /* 0 unknown/none, 1 we are host (partner UFP), 2 we are device (partner DFP) */
    uint8_t usb_partner;           /* UCSI partner flag USB */
    uint8_t pan;                   /* a PAN of this epoch is known */
    uint8_t mux;                   /* PAN mux: 0 none, 1 USB3, 2 DP4, 3 USB3+DP2, 4 tunnel */
    uint8_t pin;                   /* DP pin assignment 1..6 = A..F, 0 none */
    uint8_t orientation;           /* PAN: 0 normal, 1 reverse, 2 none */
    uint8_t hpd, irq_hpd, dp_svid;
    uint8_t admitted;              /* functions the connector plan admits (before the holders' own switches and witnesses) */
    uint8_t held;                  /* functions held in this epoch */
    uint8_t host_state, host_level, dp_state, dp_level;
    uint8_t reserved[3];
    uint32_t lease;                /* the combo-lease word at publication */
    uint32_t policy_serial;
    uint32_t epochs, pans;         /* counters since boot */
} PianoUsbcPlan;

/* Implemented by PianoPower (PianoUsbcRelay.cpp). Thread context, never blocks. */
void piano_usbc_plan(PianoUsbcPlan *out);
void piano_usbc_policy(PianoUsbcPolicy *out);
/* A holder reports its state for the epoch it acted on (a report of an older epoch is ignored). HELD marks the function held until
 * the epoch changes. level = the holder's effective switch level. */
void piano_usbc_plan_report(uint32_t function, uint64_t epoch, uint32_t state, uint32_t level);

#ifdef __cplusplus
}

namespace pianousbc {

constexpr unsigned kFunctionSwitches = (1u << PIANO_USBC_SW_HOST) | (1u << PIANO_USBC_SW_SINKHOST) | (1u << PIANO_USBC_SW_SOURCE) |
                                       (1u << PIANO_USBC_SW_DRSWAP) | (1u << PIANO_USBC_SW_DP);

inline const char *switchName(unsigned sw)
{
    static const char *const names[PIANO_USBC_SW_COUNT] = {"host", "host_deadline_s", "strict", "sinkhost", "repeater", "source",
                                                           "drswap", "dp", "lanes", "dio_usb", "lease_s", "nopan"};
    return sw < PIANO_USBC_SW_COUNT ? names[sw] : "?";
}

inline bool switchValid(unsigned sw, int32_t v)
{
    switch (sw) {
        case PIANO_USBC_SW_HOST: return v >= 0 && v <= 2;
        case PIANO_USBC_SW_HOST_DEADLINE_S: return v >= 1 && v <= 3600;
        case PIANO_USBC_SW_DP: return v >= 0 && v <= 3;
        case PIANO_USBC_SW_LANES: return v == 0 || v == 2 || v == 4;
        case PIANO_USBC_SW_LEASE_S: return v >= 0 && v <= 3600;
        case PIANO_USBC_SW_STRICT: case PIANO_USBC_SW_SINKHOST: case PIANO_USBC_SW_REPEATER: case PIANO_USBC_SW_SOURCE:
        case PIANO_USBC_SW_DRSWAP: case PIANO_USBC_SW_DIO_USB: case PIANO_USBC_SW_NOPAN: return v == 0 || v == 1;
        default: return false;
    }
}

// What a consumer reads: the set value, else its own boot default; after the dead-man ran out the function switches read 0.
inline int32_t policyGet(const PianoUsbcPolicy &p, unsigned sw, int32_t bootDefault)
{
    if (p.version != PIANO_USBC_POLICY_VERSION || sw >= PIANO_USBC_SW_COUNT) return bootDefault;
    if (p.expired) return (kFunctionSwitches >> sw) & 1u ? 0 : bootDefault;
    return (p.set >> sw) & 1u ? p.value[sw] : bootDefault;
}

class PolicyStore {
 public:
    PolicyStore() { p_.version = PIANO_USBC_POLICY_VERSION; }

    // 0 accepted, -1 out of range. -1 unsets.
    int write(unsigned sw, int32_t v, uint64_t now)
    {
        if (sw >= PIANO_USBC_SW_COUNT) return -1;
        if (v == -1) p_.set &= ~(1u << sw);
        else if (!switchValid(sw, v)) return -1;
        else {
            p_.set |= 1u << sw;
            p_.value[sw] = v;
        }
        renew(now);
        return 0;
    }
    void renew(uint64_t now)
    {
        p_.renewed_ms = now;
        p_.expired = 0;
        ++p_.serial;
    }
    void reset(uint64_t now)
    {
        p_.set = 0;
        for (auto &v : p_.value) v = 0;
        renew(now);
    }
    // The dead-man check; latched until the next write/renew.
    PianoUsbcPolicy snapshot(uint64_t now)
    {
        const bool timer = ((p_.set >> PIANO_USBC_SW_LEASE_S) & 1u) && p_.value[PIANO_USBC_SW_LEASE_S] > 0;
        if (timer && !p_.expired && now >= p_.renewed_ms &&
            now - p_.renewed_ms > uint64_t(p_.value[PIANO_USBC_SW_LEASE_S]) * 1000u) {
            p_.expired = 1;
            ++p_.serial;
        }
        return p_;
    }
    // Remaining dead-man time in ms (0: no timer or expired).
    uint64_t remaining(uint64_t now) const
    {
        if (!((p_.set >> PIANO_USBC_SW_LEASE_S) & 1u) || p_.value[PIANO_USBC_SW_LEASE_S] <= 0 || p_.expired) return 0;
        const uint64_t end = p_.renewed_ms + uint64_t(p_.value[PIANO_USBC_SW_LEASE_S]) * 1000u;
        return end > now ? end - now : 0;
    }

 private:
    PianoUsbcPolicy p_{};
};

// The lease word's bits (PianoUsbComboLease.h): USB3 normal 1, reverse 2, DP 4, USB2HOST 8.
constexpr uint32_t kLeaseUsb3 = 3, kLeaseDp = 4, kLeaseUsb2Host = 8;

inline bool pinSupported(uint8_t pin) { return pin >= 3 && pin <= 6; }        // C, D, E, F
inline unsigned pinLanes(uint8_t pin) { return pin == 3 || pin == 5 ? 4 : pin == 4 || pin == 6 ? 2 : 0; }
inline bool lanesAllowed(int32_t lanes, uint8_t pin) { return !lanes || unsigned(lanes) == pinLanes(pin); }

// The connector-level admission (before each holder's own switch, boot structure and witnesses).
inline uint8_t admit(const PianoUsbcPlan &p, int32_t lanes)
{
    uint8_t a = 0;
    if (!p.valid || !p.connected) return 0;
    // USB2 host on UTMI: a UFP partner with a known power direction; with a PAN of this epoch only mux USB3, DP4 or USB3+DP2
    // (mux 2 removes only the SS lanes). Not while a USB3 route holds the PIPE.
    const bool ufp = p.partner == 2 || p.partner == 4;
    if (ufp && p.power && (!p.pan || (p.mux >= 1 && p.mux <= 3)) && !(p.lease & kLeaseUsb3)) a |= PIANO_USBC_FN_USB2HOST;
    // DP: a DP PAN of this epoch with HPD, a supported pin that matches its mux, the lanes policy; DP4 never beside a USB3 route.
    const bool four = pinLanes(p.pin) == 4;
    if (p.pan && p.dp_svid && p.hpd && p.orientation <= 1 && pinSupported(p.pin) && p.mux == (four ? 2 : 3) &&
        lanesAllowed(lanes, p.pin) && !(four && (p.lease & kLeaseUsb3)))
        a |= PIANO_USBC_FN_DP;
    return uint8_t(a & ~p.held);
}

// The arbiter core. One instance, serialized by its caller.
class Arbiter {
 public:
    Arbiter() { plan_.version = PIANO_USBC_PLAN_VERSION; }

    const PianoUsbcPlan &plan() const { return plan_; }
    uint64_t epoch() const { return plan_.epoch; }

    // Every committed owner snapshot (piano_usbc_observe's), each worker pass.
    void ucsi(const PianoUsbcObservation &s, uint64_t now)
    {
        const bool fresh = piano_usbc_observation_fresh(&s, now);
        const uint32_t identity = fresh ? ((uint32_t(s.status[3]) << 8 | s.status[2]) & 0xe018u) : 0;
        bool bump = s.generation != plan_.generation || (ready_ && !s.ready);
        if (identity_ && fresh && identity != identity_) bump = true;
        if (bump) newEpoch();
        ready_ = s.ready != 0;
        if (fresh) identity_ = identity & 8 ? identity : 0;
        PianoUsbcPlan n = plan_;
        n.generation = s.generation;
        n.valid = fresh;
        if (fresh) {
            const auto st = pianoucsi_status(s);
            n.updated_ms = s.updated_ms;
            n.connected = st.connected;
            n.partner = st.connected ? st.partner : 0;
            n.usb_partner = st.connected && st.usb;
            n.power = st.connected ? (st.provider ? 1 : 2) : 0;
            n.data = !st.connected ? 0 : (st.partner == 2 || st.partner == 4) ? 1 : st.partner == 1 ? 2 : 0;
        } else {
            n.connected = n.partner = n.usb_partner = n.power = n.data = 0;
        }
        commit(n);
    }

    // A port notification (owner 0x800c, opcode 0x16, 32 bytes), as the worker receives it.
    bool pan(const uint8_t *d, uint32_t length, uint64_t now)
    {
        if (!d || length != 32 || le32(d) != 0x800cu || le32(d + 4) != 1 || (le32(d + 8) & 0xffu) != 0x16u || d[12] != 0) return false;
        PianoUsbcPlan n = plan_;
        n.pan = 1;
        n.pan_ms = now;
        n.orientation = d[13] <= 1 ? d[13] : 2;
        n.mux = d[14];
        const uint16_t svid = uint16_t(le32(d + 8) >> 16);
        n.dp_svid = svid == 0xff01u;
        n.pin = n.dp_svid ? uint8_t(d[20] & 0x3f) : 0;
        n.hpd = n.dp_svid && (d[20] & 0x40);
        n.irq_hpd = n.dp_svid && (d[20] & 0x80);
        ++n.pans;
        commit(n);
        return true;
    }

    // Transport loss (channel down, ring overflow, charger generation restart): both functions end.
    void revoke()
    {
        newEpoch();
        ready_ = false;
        identity_ = 0;
        PianoUsbcPlan n = plan_;
        n.valid = n.connected = n.partner = n.usb_partner = n.power = n.data = 0;
        commit(n);
    }

    void report(uint32_t function, uint64_t epoch, uint32_t state, uint32_t level)
    {
        if (epoch != plan_.epoch && state != PIANO_USBC_HOLDER_OFF && state != PIANO_USBC_HOLDER_STRUCTURAL) return;
        PianoUsbcPlan n = plan_;
        const uint8_t s = uint8_t(state), l = uint8_t(level);
        if (function == PIANO_USBC_FN_USB2HOST) { n.host_state = s; n.host_level = l; }
        else if (function == PIANO_USBC_FN_DP) { n.dp_state = s; n.dp_level = l; }
        else return;
        if (epoch == plan_.epoch) {
            if (state == PIANO_USBC_HOLDER_HELD) n.held = uint8_t(n.held | function);
            else if (state == PIANO_USBC_HOLDER_RUNNING || state == PIANO_USBC_HOLDER_OFF) n.held = uint8_t(n.held & ~function);
        }
        commit(n);
    }

    // The lease word and the policy change the admission without changing the epoch.
    void refresh(uint32_t lease, const PianoUsbcPolicy &policy)
    {
        PianoUsbcPlan n = plan_;
        n.lease = lease;
        n.policy_serial = policy.serial;
        lanes_ = policyGet(policy, PIANO_USBC_SW_LANES, 0);
        commit(n);
    }

 private:
    struct Status {
        bool connected = false, provider = false, usb = false;
        uint8_t partner = 0;
    };
    // GET_CONNECTOR_STATUS fields (UCSI 1.x/2.x, the same offsets as Ucsi.h decodeStatus): connected bit 19, provider 20, partner
    // flags 21..28 (USB = bit 21), partner type 29..31.
    static Status pianoucsi_status(const PianoUsbcObservation &s)
    {
        Status st;
        if (s.status_bytes < 9) return st;
        const uint32_t w = uint32_t(s.status[0]) | uint32_t(s.status[1]) << 8 | uint32_t(s.status[2]) << 16 | uint32_t(s.status[3]) << 24;
        st.connected = (w >> 19) & 1u;
        st.provider = (w >> 20) & 1u;
        st.usb = (w >> 21) & 1u;
        st.partner = uint8_t((w >> 29) & 7u);
        return st;
    }
    static uint32_t le32(const uint8_t *p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }

    void newEpoch()
    {
        ++plan_.epoch;
        ++plan_.epochs;
        ++plan_.seq;
        // A new epoch forgets the PAN and every holder's held mark.
        plan_.pan = plan_.mux = plan_.pin = plan_.hpd = plan_.irq_hpd = plan_.dp_svid = 0;
        plan_.orientation = 2;
        plan_.held = 0;
    }

    void commit(PianoUsbcPlan n)
    {
        n.admitted = admit(n, lanes_);
        if (differs(n, plan_)) {
            n.seq = plan_.seq + 1;
            plan_ = n;
        }
    }
    static bool differs(const PianoUsbcPlan &a, const PianoUsbcPlan &b)
    {
        const uint8_t *x = reinterpret_cast<const uint8_t *>(&a), *y = reinterpret_cast<const uint8_t *>(&b);
        for (unsigned i = 0; i != sizeof a; ++i)
            if (x[i] != y[i]) return true;
        return false;
    }

    PianoUsbcPlan plan_{};
    uint32_t identity_ = 0;
    bool ready_ = false;
    int32_t lanes_ = 0;
};

// The one-line state (machdep.piano_usbc.state), printed in pieces through print (printf-like).
template <class Print>
inline void stateLine(const PianoUsbcPlan &p, const PianoUsbcPolicy &pol, uint64_t now, uint64_t remainingMs, Print print)
{
    static const char *const holder[] = {"off", "waiting", "refused", "running", "held", "structural-off"};
    static const char *const mux[] = {"none", "usb3", "dp4", "usb3+dp2", "tunnel"};
    auto hs = [&](uint8_t s) { return s < 6 ? holder[s] : "?"; };
    print("plan v%u seq %u gen %u epoch %llu valid %u age-ms %llu | connected %u partner %u (%s) power %s data %s usb %u | "
          "pan %u mux %u (%s) pin %c orientation %s hpd %u irq %u | admitted%s%s held%s%s | lease %#x%s%s%s | "
          "host %s/%u dp %s/%u | epochs %u pans %u",
          p.version, p.seq, p.generation, (unsigned long long)p.epoch, p.valid,
          (unsigned long long)(p.valid && now >= p.updated_ms ? now - p.updated_ms : 0),
          p.connected, p.partner,
          p.partner == 1 ? "DFP" : p.partner == 2 ? "UFP" : p.partner == 4 ? "cable+UFP" : p.partner == 3 ? "cable" : p.partner ? "other" : "none",
          p.power == 1 ? "source" : p.power == 2 ? "sink" : "-", p.data == 1 ? "host" : p.data == 2 ? "device" : "-", p.usb_partner,
          p.pan, p.mux, p.mux < 5 ? mux[p.mux] : "?", p.pin ? char('A' + p.pin - 1) : '-',
          p.orientation == 0 ? "normal" : p.orientation == 1 ? "reverse" : "none", p.hpd, p.irq_hpd,
          p.admitted & PIANO_USBC_FN_USB2HOST ? " usb2host" : "", p.admitted & PIANO_USBC_FN_DP ? " dp" : "",
          p.held & PIANO_USBC_FN_USB2HOST ? " usb2host" : "", p.held & PIANO_USBC_FN_DP ? " dp" : "",
          p.lease, p.lease & kLeaseUsb2Host ? " usb2host" : "", p.lease & kLeaseDp ? ((p.lease & kLeaseUsb3) ? " dp2" : " dp4") : "",
          (p.lease & kLeaseUsb3) ? " usb3" : "",
          hs(p.host_state), p.host_level, hs(p.dp_state), p.dp_level, p.epochs, p.pans);
    print(" | policy serial %u%s dead-man %llu ms |", pol.serial, pol.expired ? " EXPIRED" : "", (unsigned long long)remainingMs);
    for (unsigned sw = 0; sw != PIANO_USBC_SW_COUNT; ++sw) {
        if ((pol.set >> sw) & 1u) print(" %s=%d", switchName(sw), int(pol.value[sw]));
        else print(" %s=boot", switchName(sw));
    }
}

}  // namespace pianousbc
#endif
#endif
