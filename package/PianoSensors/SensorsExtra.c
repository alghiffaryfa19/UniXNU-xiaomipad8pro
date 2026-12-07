/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026, UniXNU contributors. All rights reserved. */
#include "SensorsExtra.h"

void sx_defaults(SxConfig *c)
{
    if (!c) return;
    c->enabled = 0;
    c->minimum_status = SX_LOW;
    sfx_axes_identity(&c->gyro_axes);
    sfx_axes_identity(&c->mag_axes);
}

const char *sx_data_type(int kind)
{
    switch (kind) {
    case SX_GYRO: return "gyro";
    case SX_MAG: return "mag";
    case SX_PROXIMITY: return "proximity";
    default: return 0;
    }
}

static int admission(const SxConfig *c, int kind)
{
    if (!c || kind < 0 || kind >= SX_KINDS || (c->enabled & ~7u) ||
        c->minimum_status < SX_LOW || c->minimum_status > SX_HIGH) return SX_INVALID;
    if (!(c->enabled & (1u << (unsigned)kind))) return SX_DISABLED;
    if (kind != SX_PROXIMITY && !sfx_axes_valid(kind == SX_GYRO ? &c->gyro_axes : &c->mag_axes)) return SX_INVALID;
    return SX_OK;
}

uint32_t sx_build_request(const SxConfig *c, int kind, const SscSuid *suid,
                          int enable, uint32_t rate, uint8_t *out, uint32_t cap)
{
    uint8_t payload[8];
    uint32_t n = 0, message = SSC_MSG_DISABLE_REQ;
    if (admission(c, kind) || !suid || !(suid->low | suid->high) || (enable != 0 && enable != 1)) return 0;
    if (enable) {
        if (kind == SX_PROXIMITY && !rate) {
            message = SSC_MSG_ON_CHANGE_CONFIG;
        } else {
            const uint32_t maximum = kind == SX_GYRO ? sfx_float_from_ratio(416, 1) : SX_MAG_MAX_RATE_BITS;
            if (rate < 0x3f800000u || rate > maximum) return 0;
            message = SSC_MSG_SENSOR_CONFIG;
            n = ssc_build_sensor_config(payload, sizeof payload, rate);
            if (!n) return 0;
        }
    }
    return ssc_build_request(out, cap, suid, message, SSC_DELIVERY_NO_WAKEUP, payload, n, -1);
}

/* Validate shape before the permissive legacy decoder. In particular, an invalid
 * known field must not be skipped and then hidden by a second valid field. Repeated
 * float chunks may mix packed/unpacked encodings. Proto2 singular duplicates are
 * deliberately refused at this strict boundary rather than using last-one-wins. */
static int shape(const uint8_t *p, uint32_t n, int proximity)
{
    SpbIn in;
    uint32_t field, wire;
    unsigned seen = 0;
    int r;
    if (n > SSC_QMI_MAX_PAYLOAD) return -1;
    spb_in(&in, p, n);
    while ((r = spb_next(&in, &field, &wire)) == 1) {
        if (field <= (proximity ? 3u : 2u)) {
            if (!proximity && field == 1) {
                if (wire != SPB_I32 && wire != SPB_LEN) return -1;
            } else {
                const unsigned bit = 1u << field;
                if (wire != SPB_VARINT || (seen & bit)) return -1;
                seen |= bit;
            }
        }
        if (spb_skip(&in, wire)) return -1;
    }
    return r < 0 || seen != (proximity ? 14u : 4u) ? -1 : 0;
}

int sx_decode(const SxConfig *c, int kind, const SscEvent *event, SxSample *out)
{
    SxSample sample = {0};
    int result;
    if (!out) return SX_INVALID;
    *out = sample;
    result = admission(c, kind);
    if (result) return result;
    if (!event) return SX_INVALID;
    const int proximity = kind == SX_PROXIMITY;
    if ((proximity ? event->msg_id != SSC_MSG_PROXIMITY_EVENT && event->msg_id != SSC_MSG_PROXIMITY_RECURRENT
                   : event->msg_id != SSC_MSG_SENSOR_EVENT) ||
        shape(event->payload, event->length, proximity)) return SX_INVALID;
    if (kind == SX_PROXIMITY) {
        SscProximityEvent ev;
        if (ssc_parse_proximity_event(event->payload, event->length, &ev) ||
            (ev.type != SSC_PROXIMITY_FAR && ev.type != SSC_PROXIMITY_NEAR) ||
            ev.raw_adc > 0xffffffffu || ev.status < SX_UNRELIABLE || ev.status > SX_HIGH) return SX_INVALID;
        sample.status = (unsigned)ev.status;
        sample.near = ev.type == SSC_PROXIMITY_NEAR;
        sample.raw_adc = (uint32_t)ev.raw_adc;
    } else {
        SscSensorEvent ev;
        int32_t converted[3];
        const uint32_t limit = kind == SX_GYRO ? SX_GYRO_LIMIT_BITS : SX_MAG_LIMIT_BITS;
        if (ssc_parse_sensor_event(event->payload, event->length, &ev) || ev.count != 3 || ev.more ||
            ev.status < SX_UNRELIABLE || ev.status > SX_HIGH) return SX_INVALID;
        for (unsigned i = 0; i < 3; ++i) {
            /* Absolute IEEE magnitude is ordered for finite floats. This rejects
             * NaN and either infinity as well as finite values above the ceiling. */
            if ((ev.data[i] & 0x7fffffffu) > limit) return SX_INVALID;
            converted[i] = sfx_fixed(ev.data[i]);
        }
        sfx_axes_apply(kind == SX_GYRO ? &c->gyro_axes : &c->mag_axes, converted, sample.q16);
        sample.status = (unsigned)ev.status;
    }
    sample.usable = sample.status >= c->minimum_status;
    sample.timestamp = event->timestamp;
    *out = sample;
    return SX_OK;
}

int32_t sx_heading_mdeg(const SxSample *mag)
{
    if (!mag || !mag->usable) return -1;
    const int64_t north = mag->q16[1], east = -(int64_t)mag->q16[0];
    /* The decoder caps each axis at 5000 uT. Check that bound here too before squaring. */
    const int64_t limit = 5000 * 65536;
    if (north > limit || north < -limit || east > limit || east < -limit ||
        north * north + east * east < INT64_C(65536) * 65536) return -1;

    /* CORDIC vectoring for atan2(east, north). Table is atan(2^-i) in microdegrees.
     * Scale up first so the divisions retain precision even at the 1 uT floor. */
    static const int32_t angle[] = {
        45000000, 26565051, 14036243, 7125016, 3576334, 1789911, 895174, 447614,
        223811, 111906, 55953, 27976, 13988, 6994, 3497, 1749, 874, 437, 219, 109, 55
    };
    int64_t x = north * 65536, y = east * 65536;
    int32_t azimuth = 0;
    if (x < 0) {
        x = -x;
        y = -y;
        azimuth = 180000000;
    }
    for (unsigned i = 0; y && i < sizeof angle / sizeof angle[0]; ++i) {
        const int direction = y > 0 ? 1 : -1;
        const int64_t divisor = INT64_C(1) << i;
        const int64_t next_x = x + direction * (y / divisor);
        y -= direction * (x / divisor);
        x = next_x;
        azimuth += direction * angle[i];
    }
    if (azimuth < 0) azimuth += 360000000;
    return ((azimuth + 500) / 1000) % 360000;
}
