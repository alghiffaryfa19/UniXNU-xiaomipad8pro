// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stdint.h>

/* The device lock serializes all operations on the engine's client leases. */
struct PianoAudioIoClient {
    bool started = false;
    bool closed = false;
};

struct PianoAudioIoClients {
    uint32_t count = 0;

    void acquire(PianoAudioIoClient &client) {
        if (!client.started && !client.closed) {
            client.started = true;
            ++count;
        }
    }

    // True when the caller has released the last lease.
    bool release(PianoAudioIoClient &client, bool close) {
        client.closed |= close;
        if (!client.started) return false;
        client.started = false;
        return --count == 0;
    }
};
