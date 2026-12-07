// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Called only by the PM worker. Hardware work stays on the live owner. */
int piano_audio_power_request(int sleep);
void piano_audio_power_ready(void);
/* Park/reanchor existing HAL readers without changing client running intent,
 * UIDs, controls, mappings or services. Bounded and safe with StopIO/StartIO. */
int piano_audio_devices_power(int sleep);
void piano_audio_producer_trace(uint32_t frames, uint32_t late_us, uint64_t sample, uint64_t host, uint64_t write_end);

/* PM requests wake the owner. Poll quickly while draining or while a wake
 * request is waiting for ADSP readiness, then use the normal idle cadence. */
static inline uint32_t piano_audio_owner_delay(uint32_t delay, int sleeping, int parked, int request_pending)
{
    return sleeping && (!parked || request_pending) && delay > 5 ? 5 : delay;
}
#ifdef __cplusplus
}
#endif
