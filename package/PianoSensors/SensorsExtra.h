/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026, UniXNU contributors. All rights reserved. */
/* Opt-in SSC gyro, magnetic-field and physical proximity helpers. No I/O,
 * allocation, floating point or unit calibration constants. sx_defaults enables no sensor.
 * Wire facts are the same
 * sns_std_sensor/sns_proximity/sns_client schemas documented in SensorsSsc.h.
 * The caller owns discovery, SUID/session matching, timestamp ordering, the DSP
 * guard and stream teardown. These helpers do not establish hardware readiness. */
#ifndef SENSORS_EXTRA_H
#define SENSORS_EXTRA_H
#include "SensorsFixed.h"
#include "SensorsSsc.h"
#ifdef __cplusplus
extern "C" {
#endif

enum {SX_GYRO = 0, SX_MAG = 1, SX_PROXIMITY = 2, SX_KINDS = 3};
enum {SX_ENABLE_GYRO = 1, SX_ENABLE_MAG = 2, SX_ENABLE_PROXIMITY = 4};
enum {SX_UNRELIABLE = 0, SX_LOW = 1, SX_MEDIUM = 2, SX_HIGH = 3};
enum {SX_OK = 0, SX_INVALID = -1, SX_DISABLED = -2};
/* Conservative host safety ceilings, NOT measured full scales or calibration:
 * 40 rad/s (above 2000 degrees/s), 5000 uT. Values outside are rejected before
 * integer conversion; no NaN/Inf is allowed to become a plausible zero sample. */
#define SX_GYRO_LIMIT_BITS 0x42200000u
#define SX_MAG_LIMIT_BITS 0x459c4000u
#define SX_MAG_MAX_RATE_BITS 0x42c80000u  /* 100 Hz */

typedef struct {
    uint32_t enabled;                 /* SX_ENABLE_*; default 0 */
    unsigned minimum_status;          /* LOW..HIGH; default LOW; UNRELIABLE never usable */
    SfxAxes gyro_axes, mag_axes;      /* SSC device frame -> desired frame; default identity */
} SxConfig;
void sx_defaults(SxConfig *config);
const char *sx_data_type(int kind);    /* "gyro", "mag", "proximity"; null for an invalid kind */

/* sns_client_request_msg, reusing the existing bounded encoder. Returns length,
 * or 0 for disabled/invalid/full buffer. enable must be 0 or 1. Enable gyro/mag
 * with msg 513 + rate (IEEE float bits, 1..416 / 1..100 Hz); caller must also check
 * advertised attributes. Proximity uses msg 514 + empty request at rate 0 or
 * msg 513 at 1..100 Hz for a recurrent proximity SUID.
 * Disable uses msg 10, ignores rate. No batching, APSS/no-wakeup. The explicit
 * enabled bit is required even for disable; do not clear it before teardown. */
uint32_t sx_build_request(const SxConfig *config, int kind, const SscSuid *suid,
                          int enable, uint32_t rate_bits, uint8_t *out, uint32_t cap);

typedef struct {
    uint64_t timestamp;               /* unchanged SSC QTimer ticks, 19.2 MHz */
    unsigned status, usable;          /* retain LOW/MEDIUM/HIGH and decoded UNRELIABLE */
    int32_t q16[3];                   /* gyro: rad/s * 65536; mag: uT * 65536 */
    unsigned near;                   /* proximity only: binary, never centimetres */
    uint32_t raw_adc;                 /* proximity only: diagnostic counts, never distance */
} SxSample;
/* Strict sensor-specific payload boundary: exactly three floats for gyro/mag,
 * required status in 0..3, required proximity type/raw_adc/status, correct known
 * wire types and no duplicate singular fields. Unknown fields are skipped.
 * UNRELIABLE is decodable but unusable; minimum_status further gates usability.
 * Output is cleared on any failure. No effect on legacy ALS/accel parsers. */
int sx_decode(const SxConfig *config, int kind, const SscEvent *event, SxSample *out);
/* Level-device magnetic azimuth of +Y, clockwise from north, in [0, 360000)
 * millidegrees. Returns -1 for an unusable sample or under 1 uT in the XY plane. */
int32_t sx_heading_mdeg(const SxSample *mag);

#ifdef __cplusplus
}
#endif
#endif
