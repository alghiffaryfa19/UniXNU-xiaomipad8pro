/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026 Leo Zhang. */
#pragma once
#include "ChargeContract.h"
#include "../include/PianoUsbcContract.h"

#define PIANO_USBC_NOTIFY_GRACE_MS 1000u

static inline uint64_t piano_usbc_observation_deadline(uint64_t start_ms, uint64_t duration_ms)
{
    return duration_ms > UINT64_MAX - start_ms ? UINT64_MAX : start_ms + duration_ms;
}

/* Called only by the command owner's worker, after serviceMca. An ACK's
 * MessageIn is never exposed as connector status. No commands are generated. */
static inline PianoUsbcObservation piano_usbc_observe(const PianoChargeContract *c,
                                                     int owned, int ready, uint64_t now_ms)
{
    PianoUsbcObservation s = {};
    s.version = PIANO_USBC_OBSERVATION_VERSION;
    s.owned = owned != 0;
    s.ready = owned && ready && c->linked && c->initialized && !c->quarantined;
    s.generation = c->generation; s.seq = c->seq;
    s.updated_ms = c->updated_ms;
    s.expires_ms = piano_usbc_observation_deadline(c->updated_ms, PIANO_CONTRACT_FRESH_MS);
    s.valid = s.ready && c->status_valid && !c->connector_event &&
              now_ms >= c->updated_ms && now_ms - c->updated_ms <= PIANO_CONTRACT_FRESH_MS;
    if (c->notify_pending) {
        // Only the read-only relay keeps the last committed status while CCI
        // distinguishes a command completion from a connector change.
        const uint64_t notify_deadline = piano_usbc_observation_deadline(c->notify_ms, PIANO_USBC_NOTIFY_GRACE_MS);
        if (notify_deadline < s.expires_ms) s.expires_ms = notify_deadline;
        s.valid = s.valid && now_ms >= c->notify_ms && now_ms - c->notify_ms <= PIANO_USBC_NOTIFY_GRACE_MS;
    }
    s.ucsi_version = c->version; s.connector = c->connector;
    if (s.valid) {
        s.status_bytes = c->status_bytes;
        for (unsigned i = 0; i != 16; ++i) s.status[i] = c->status_raw[i];
    }
    return s;
}

// Serialized by the relay lock. Keep the identity through temporary invalid
// samples so a committed detach or partner change can never resurrect a PAN.
class UsbcDpObservation {
 public:
    const PianoUsbcDpObservation &get() const { return sample_; }

    void revoke()
    {
        ++sample_.epoch;
        ++sample_.pending_epoch;
        sample_.ucsi.ready = sample_.ucsi.valid = 0;
        identity_ = 0;
    }

    void publish(PianoUsbcObservation s, uint64_t request, uint64_t committed)
    {
        const uint32_t identity = s.valid && s.status_bytes >= 9
            ? (uint32_t(s.status[3]) << 8 | s.status[2]) & 0xe018u : 0;
        const bool changed = identity_ && s.valid && identity != identity_;
        if (changed) ++sample_.pending_epoch;
        if (s.generation != sample_.ucsi.generation || (sample_.ucsi.ready && !s.ready) ||
            changed)
            ++sample_.epoch;
        if (s.valid) identity_ = identity & 8 ? identity : 0;  // connected, power direction and partner
        sample_.ucsi = s;
        sample_.status_request = request;
        sample_.committed_status_request = committed;
    }

 private:
    PianoUsbcDpObservation sample_{};
    uint32_t identity_ = 0;
};

// Under the receive-ring lock. A route edge blocks the live witness as soon
// as transport receives it, even while the charger worker is busy.
class UsbcDpPanGate {
 public:
    uint64_t receive(const uint8_t *data, uint32_t size, bool &changed)
    {
        changed = false;
        if (size < 13 || piano_contract_u32(data) != 0x800c || data[8] != 0x16 || data[12] != 0)
            return 0;
        uint32_t route = 0;
        if (size == 32 && piano_contract_u32(data + 4) == 1 &&
            piano_contract_u32(data + 8) == 0xff010016 && (data[20] & 0x40))
            route = uint32_t(data[13]) << 16 | uint32_t(data[14]) << 8 | (data[20] & 0x7f);
        if (route != route_) {
            route_ = route;
            ++sequence_;
            changed = pending_ = true;
        }
        return sequence_;
    }

    void delivered(uint64_t sequence) { if (sequence && sequence == sequence_) pending_ = false; }
    bool pending() const { return pending_; }

    void reset()
    {
        ++sequence_;
        route_ = 0;
        pending_ = false;
    }

 private:
    uint64_t sequence_ = 0;
    uint32_t route_ = 0;
    bool pending_ = false;
};
