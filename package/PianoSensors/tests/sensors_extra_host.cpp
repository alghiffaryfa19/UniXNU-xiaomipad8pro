// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// Built as C++ by run-host-tests.py --only extra, with production C objects and
// ASan/UBSan. Synthetic protocol facts only; no device SUID or calibration data.
#include <array>
#include <cmath>
#include <vector>
#include <initializer_list>
#include <limits>
#include "../SensorsExtra.h"
#include "../SensorsStream.h"
#include "check.h"

using Bytes = std::vector<uint8_t>;

static Bytes vectorEvent(std::initializer_list<uint32_t> values, unsigned status = SX_HIGH, bool packed = false)
{
    uint8_t buf[256];
    SpbOut o;
    spb_out(&o, buf, sizeof buf);
    if (packed) {
        const auto mark = spb_open(&o, 1);
        for (auto bits : values) for (unsigned i = 0; i < 4; ++i) {
            // Deliberately write raw little-endian scalars, without nested tags.
            CHECK(o.len < o.cap);
            o.buf[o.len++] = uint8_t(bits >> (8 * i));
        }
        spb_close(&o, mark);
    } else {
        for (auto bits : values) spb_put_fixed32(&o, 1, bits);
    }
    spb_put_varint(&o, 2, status);
    CHECK(spb_done(&o));
    return {buf, buf + spb_done(&o)};
}

static Bytes proximity(uint64_t near, uint64_t adc = 123, uint64_t status = SX_HIGH)
{
    uint8_t buf[64];
    SpbOut o;
    spb_out(&o, buf, sizeof buf);
    spb_put_varint(&o, 1, near);
    spb_put_varint(&o, 2, adc);
    spb_put_varint(&o, 3, status);
    CHECK(spb_done(&o));
    return {buf, buf + spb_done(&o)};
}

static SxConfig enabled()
{
    SxConfig c;
    sx_defaults(&c);
    c.enabled = SX_ENABLE_GYRO | SX_ENABLE_MAG | SX_ENABLE_PROXIMITY;
    return c;
}

static int decode(const SxConfig &c, int kind, const Bytes &bytes, SxSample &sample, uint32_t id = 0)
{
    SscEvent e{ id ? id : uint32_t(kind == SX_PROXIMITY ? SSC_MSG_PROXIMITY_EVENT : SSC_MSG_SENSOR_EVENT),
                19200000, bytes.data(), uint32_t(bytes.size()) };
    return sx_decode(&c, kind, &e, &sample);
}

static void cleared(const SxSample &s)
{
    CHECK(!s.timestamp && !s.usable && !s.status && !s.near && !s.raw_adc);
    for (auto v : s.q16) CHECK(v == 0);
}

static void invalid(int kind, const Bytes &bytes)
{
    SxSample s;
    memset(&s, 0x5a, sizeof s);
    CHECK(decode(enabled(), kind, bytes, s) == SX_INVALID);
    cleared(s);
}

static void samples()
{
    auto c = enabled();
    SxSample s;
    for (int kind : {SX_GYRO, SX_MAG}) {
        for (bool packed : {false, true}) for (unsigned status = 0; status <= 3; ++status) {
            const auto data = vectorEvent({float_bits(1.25f), float_bits(-2.5f), float_bits(0.125f)}, status, packed);
            for (unsigned minimum : {SX_LOW, SX_MEDIUM, SX_HIGH}) {
                c.minimum_status = minimum;
                CHECK(decode(c, kind, data, s) == SX_OK);
                CHECK(s.timestamp == 19200000 && s.status == status && s.usable == (status >= minimum));
                CHECK(s.q16[0] == 81920 && s.q16[1] == -163840 && s.q16[2] == 8192);
                CHECK(s.near == 0 && s.raw_adc == 0);
            }
        }
        for (uint32_t bits : {0u, 0x80000000u, 1u, 0x80000001u, 0x007fffffu}) {
            CHECK(decode(c, kind, vectorEvent({bits, bits, bits}), s) == SX_OK);
            CHECK(s.q16[0] == 0 && s.q16[1] == 0 && s.q16[2] == 0);
        }
        // Round half a Q16 unit away from zero; identity retains angular/magnetic signs.
        CHECK(decode(c, kind, vectorEvent({float_bits(1.0f / 131072), float_bits(-1.0f / 131072), 0}), s) == SX_OK);
        CHECK(s.q16[0] == 1 && s.q16[1] == -1);
        const uint32_t limit = kind == SX_GYRO ? SX_GYRO_LIMIT_BITS : SX_MAG_LIMIT_BITS;
        const int32_t qlimit = (kind == SX_GYRO ? 40 : 5000) * 65536;
        CHECK(decode(c, kind, vectorEvent({limit, limit | 0x80000000u, 0}), s) == SX_OK);
        CHECK(s.q16[0] == qlimit && s.q16[1] == -qlimit);
        // Reject before conversion (the legacy general converter intentionally saturates).
        for (auto bits : {limit + 1, (limit + 1) | 0x80000000u, 0x7f7fffffu, 0xff7fffffu,
                          0x7f800000u, 0xff800000u, 0x7fc00000u, 0xffc00001u, 0x7f800001u}) {
            for (unsigned axis = 0; axis < 3; ++axis) {
                std::array<uint32_t, 3> values{};
                values[axis] = bits;
                invalid(kind, vectorEvent({values[0], values[1], values[2]}));
            }
        }
        for (auto status : {4u, 127u, 0xffffffffu}) invalid(kind, vectorEvent({0, 0, 0}, status));
        invalid(kind, vectorEvent({}));
        invalid(kind, vectorEvent({0, 0}));
        invalid(kind, vectorEvent({0, 0, 0, 0}));
        invalid(kind, vectorEvent({0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}));
    }
    for (unsigned near : {0u, 1u}) for (unsigned status = 0; status <= 3; ++status) {
        c.minimum_status = SX_LOW;
        CHECK(decode(c, SX_PROXIMITY, proximity(near, 0xffffffffu, status), s) == SX_OK);
        CHECK(s.near == near && s.raw_adc == 0xffffffffu && s.status == status && s.usable == (status != 0));
        for (auto v : s.q16) CHECK(v == 0);
    }
    CHECK(decode(c, SX_PROXIMITY, proximity(0, 0), s) == SX_OK && !s.near && !s.raw_adc);
    CHECK(decode(c, SX_PROXIMITY, proximity(1, 321), s, SSC_MSG_PROXIMITY_RECURRENT) == SX_OK && s.near && s.raw_adc == 321);
    for (auto status : {4u, 0xffffffffu}) invalid(SX_PROXIMITY, proximity(1, 123, status));
    invalid(SX_PROXIMITY, proximity(2));
    invalid(SX_PROXIMITY, proximity(UINT64_MAX));
    invalid(SX_PROXIMITY, proximity(1, uint64_t(1) << 32));
    invalid(SX_PROXIMITY, proximity(1, UINT64_MAX));
    invalid(SX_PROXIMITY, {0x08, 1, 0x18, 3}); // missing raw_adc is not zero ADC
    invalid(SX_PROXIMITY, {0x10, 0, 0x18, 3}); // missing near/far is not FAR
}

static void axes()
{
    auto c = enabled();
    // Exhaust every signed permutation, with independent gyro and mag maps.
    unsigned permutations = 0;
    for (uint8_t a = 0; a < 3; ++a) for (uint8_t b = 0; b < 3; ++b) for (uint8_t d = 0; d < 3; ++d) {
        if (a == b || a == d || b == d) continue;
        for (unsigned sign = 0; sign < 8; ++sign) {
            SfxAxes map{{a, b, d}, {uint8_t(sign & 1), uint8_t((sign >> 1) & 1), uint8_t((sign >> 2) & 1)}};
            for (int kind : {SX_GYRO, SX_MAG}) {
                sx_defaults(&c);
                c.enabled = 7;
                (kind == SX_GYRO ? c.gyro_axes : c.mag_axes) = map;
                SxSample s;
                CHECK(decode(c, kind, vectorEvent({float_bits(1), float_bits(2), float_bits(3)}), s) == SX_OK);
                for (unsigned i = 0; i < 3; ++i)
                    CHECK(s.q16[i] == (map.neg[i] ? -1 : 1) * (map.src[i] + 1) * 65536);
                CHECK(decode(c, kind == SX_GYRO ? SX_MAG : SX_GYRO,
                             vectorEvent({float_bits(1), float_bits(2), float_bits(3)}), s) == SX_OK);
                CHECK(s.q16[0] == 65536 && s.q16[1] == 131072 && s.q16[2] == 196608);
            }
            ++permutations;
        }
    }
    CHECK(permutations == 48);
    SxSample s;
    c.gyro_axes.src[1] = c.gyro_axes.src[0];
    CHECK(decode(c, SX_GYRO, vectorEvent({0, 0, 0}), s) == SX_INVALID);
    c = enabled();
    c.mag_axes.src[0] = 3;
    CHECK(decode(c, SX_MAG, vectorEvent({0, 0, 0}), s) == SX_INVALID);
    c = enabled();
    c.mag_axes.neg[0] = 2;
    CHECK(decode(c, SX_MAG, vectorEvent({0, 0, 0}), s) == SX_INVALID);
}

static void malformed()
{
    for (int kind : {SX_GYRO, SX_MAG, SX_PROXIMITY}) {
        const auto good = kind == SX_PROXIMITY ? proximity(1) : vectorEvent({0, 0, 0});
        // Every strict prefix is incomplete (status is required and last).
        for (size_t n = 0; n < good.size(); ++n) invalid(kind, Bytes(good.begin(), good.begin() + n));
        for (const Bytes &suffix : {Bytes{0}, Bytes{0x80}, Bytes{0x78, 0x80}, Bytes{0x7b}, Bytes{0x7c},
                                   Bytes{0x7e}, Bytes{0x7f}, Bytes{0x7a, 0x7f}, Bytes{0x79, 1}, Bytes{0x7d, 1}}) {
            auto bad = good;
            bad.insert(bad.end(), suffix.begin(), suffix.end());
            invalid(kind, bad);
        }
        // Overlong/overflowing tags and varints, including invalid byte ten.
        for (unsigned count : {10u, 11u}) {
            auto bad = good;
            bad.push_back(0x78);
            bad.insert(bad.end(), count, 0x80);
            invalid(kind, bad);
        }
        auto bad = good;
        bad.push_back(0x78);
        bad.insert(bad.end(), 9, 0xff);
        bad.push_back(2);
        invalid(kind, bad);
        bad = good;
        bad.insert(bad.end(), {0x80, 0x80, 0x80, 0x80, 0x10, 0}); // field number > 2^29-1
        invalid(kind, bad);
        // All supported unknown wire types remain forward-compatible.
        auto future = good;
        const Bytes unknown{0x78, 1, 0x79, 0, 0, 0, 0, 0, 0, 0, 0, 0x7a, 2, 1, 2, 0x7d, 0, 0, 0, 0};
        future.insert(future.end(), unknown.begin(), unknown.end());
        SxSample s;
        CHECK(decode(enabled(), kind, future, s) == SX_OK && s.usable);
        future.resize(SSC_QMI_MAX_PAYLOAD + 1);
        invalid(kind, future);
        // Known field with a wrong wire type, even if a valid occurrence follows.
        for (unsigned field = 1; field <= (kind == SX_PROXIMITY ? 3u : 2u); ++field) {
            bad = {uint8_t(field << 3 | (kind != SX_PROXIMITY && field == 1 ? SPB_VARINT : SPB_I32)), 0};
            if (bad[0] % 8 == SPB_I32) bad.insert(bad.end(), 3, 0);
            bad.insert(bad.end(), good.begin(), good.end());
            invalid(kind, bad);
            if (kind == SX_PROXIMITY || field == 2) {
                bad = good;
                bad.insert(bad.end(), {uint8_t(field << 3), 1});
                invalid(kind, bad);
            }
        }
    }
    // Misaligned packed floats and a negative sample status encoded as int32.
    invalid(SX_GYRO, {0x0a, 3, 0, 0, 0, 0x10, 3});
    auto negative = vectorEvent({0, 0, 0});
    negative.pop_back();
    negative.insert(negative.end(), 9, 0xff);
    negative.push_back(1);
    invalid(SX_MAG, negative);
    // Packed and unpacked pieces of the same repeated field may be mixed.
    SxSample s;
    CHECK(decode(enabled(), SX_GYRO,
                 {0x0d, 0, 0, 0x80, 0x3f, 0x0a, 8, 0, 0, 0, 0x40, 0, 0, 0x40, 0x40, 0x10, 2}, s) == SX_OK);
    CHECK(s.q16[0] == 65536 && s.q16[1] == 131072 && s.q16[2] == 196608 && s.status == SX_MEDIUM);
}

static void requests()
{
    auto c = enabled();
    const SscSuid suid{1, 2};
    uint8_t buf[128], expected[128];
    // Independent golden protocol vectors, not encoder/decoder round trips.
    const auto want = hex("0a12 090100000000000000 110200000000000000 1501020000 1a04 0801 1001 2207 1205 0d00002041",
                          expected, sizeof expected);
    for (int kind : {SX_GYRO, SX_MAG}) {
        auto n = sx_build_request(&c, kind, &suid, 1, float_bits(10), buf, sizeof buf);
        CHECK(same_bytes(buf, n, expected, want));
        for (uint32_t cap = 0; cap < n; ++cap) {
            std::array<uint8_t, 128> guarded;
            guarded.fill(0x5a);
            CHECK(!sx_build_request(&c, kind, &suid, 1, float_bits(10), guarded.data(), cap));
            for (size_t i = cap; i < guarded.size(); ++i) CHECK(guarded[i] == 0x5a);
        }
        for (uint32_t rate : {0u, 0x80000000u, float_bits(-1), float_bits(0.5f), float_bits(417),
                              0x7f800000u, 0xff800000u, 0x7fc00000u, 0x7f7fffffu})
            CHECK(!sx_build_request(&c, kind, &suid, 1, rate, buf, sizeof buf));
        const auto ceiling = float_bits(kind == SX_GYRO ? 416 : 100);
        CHECK(sx_build_request(&c, kind, &suid, 1, ceiling, buf, sizeof buf));
        CHECK(!sx_build_request(&c, kind, &suid, 1, ceiling + 1, buf, sizeof buf));
        CHECK(sx_build_request(&c, kind, &suid, 1, float_bits(1), buf, sizeof buf));
    }
    auto n = sx_build_request(&c, SX_PROXIMITY, &suid, 1, 0, buf, sizeof buf);
    auto w = hex("0a12 090100000000000000 110200000000000000 1502020000 1a04 0801 1001 2200", expected, sizeof expected);
    CHECK(same_bytes(buf, n, expected, w));
    CHECK(sx_build_request(&c, SX_PROXIMITY, &suid, 1, float_bits(1), buf, sizeof buf));
    for (int kind : {SX_GYRO, SX_MAG, SX_PROXIMITY}) {
        n = sx_build_request(&c, kind, &suid, 0, 0x7fc00000, buf, sizeof buf);
        w = hex("0a12 090100000000000000 110200000000000000 150a000000 1a04 0801 1001 2200", expected, sizeof expected);
        CHECK(same_bytes(buf, n, expected, w));
        CHECK(!sx_build_request(&c, kind, &suid, 2, 0, buf, sizeof buf));
        CHECK(!sx_build_request(&c, kind, nullptr, 0, 0, buf, sizeof buf));
        const SscSuid zero{};
        CHECK(!sx_build_request(&c, kind, &zero, 0, 0, buf, sizeof buf));
        CHECK(!sx_build_request(&c, kind, &suid, 0, 0, nullptr, 100));
    }
}

static void mutations()
{
    // Deterministic mutations of both valid wire formats, plus arbitrary bounded
    // byte strings. Successful decodes must still satisfy the public invariants.
    uint32_t state = 0x5eed1234u;
    const auto random = [&state]() {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        return state;
    };
    auto c = enabled();
    for (unsigned trial = 0; trial < 12000; ++trial) {
        const int kind = int(random() % SX_KINDS);
        auto bytes = kind == SX_PROXIMITY ? proximity(1) : vectorEvent({float_bits(1), float_bits(-2), 0}, SX_HIGH, trial & 1);
        if (trial % 3 == 0) {
            bytes.resize(random() % 100);
            for (auto &b : bytes) b = uint8_t(random());
        } else if (trial % 3 == 1) {
            bytes[random() % bytes.size()] ^= uint8_t(1u << (random() % 8));
        } else {
            bytes.resize(random() % (bytes.size() + 1));
        }
        SxSample s;
        const auto result = decode(c, kind, bytes, s);
        if (result == SX_OK) {
            CHECK(s.status <= SX_HIGH && s.usable == (s.status >= SX_LOW));
            if (kind == SX_PROXIMITY) CHECK(s.near <= 1);
            else {
                const auto bound = (kind == SX_GYRO ? 40 : 5000) * 65536;
                for (auto value : s.q16) CHECK(value >= -bound && value <= bound);
            }
        } else {
            CHECK(result == SX_INVALID);
            cleared(s);
        }
    }
}

static void transport()
{
    auto c = enabled();
    const SscSuid suid{1, 2};
    for (int kind : {SX_GYRO, SX_MAG, SX_PROXIMITY}) {
        uint8_t request[128], frame[256];
        auto n = sx_build_request(&c, kind, &suid, 1, kind == SX_PROXIMITY ? 0 : float_bits(10), request, sizeof request);
        auto framed = ssc_build_qmi_request(frame, sizeof frame, 7, request, n, -1);
        SscQmi qmi;
        CHECK(ssc_qmi_parse(frame, framed, &qmi) == 0 && qmi.message == SSC_QMI_REQ && qmi.transaction == 7);
        uint32_t tlvSize;
        const auto tlv = ssc_qmi_tlv(&qmi, 1, &tlvSize);
        CHECK(tlv && tlvSize == n + 2 && tlv[0] == n && tlv[1] == 0 && !memcmp(tlv + 2, request, n));

        const auto payload = kind == SX_PROXIMITY ? proximity(1) : vectorEvent({float_bits(1), 0, 0}, SX_MEDIUM, true);
        SpbOut o;
        spb_out(&o, frame + 12, sizeof frame - 12);
        const auto sensor = spb_open(&o, 1);
        spb_put_fixed64(&o, 1, suid.low);
        spb_put_fixed64(&o, 2, suid.high);
        spb_close(&o, sensor);
        const auto event = spb_open(&o, 2);
        spb_put_fixed32(&o, 1, kind == SX_PROXIMITY ? SSC_MSG_PROXIMITY_EVENT : SSC_MSG_SENSOR_EVENT);
        spb_put_fixed64(&o, 2, 19200000);
        spb_put_bytes(&o, 3, payload.data(), uint32_t(payload.size()));
        spb_close(&o, event);
        n = spb_done(&o);
        CHECK(n && n < 250);
        const uint8_t header[]{SSC_QMI_INDICATION, 0, 0, SSC_QMI_REPORT, 0, uint8_t(n + 5), 0,
                               2, uint8_t(n + 2), 0, uint8_t(n), 0};
        memcpy(frame, header, sizeof header);
        framed = n + 12;
        CHECK(ssc_qmi_parse(frame, framed, &qmi) == 0);
        const uint8_t *message;
        int hasClient;
        uint64_t client;
        CHECK(ssc_qmi_report(&qmi, &hasClient, &client, &message, &n) == 0 && !hasClient);
        SscEvents events;
        CHECK(ssc_events_open(&events, message, n) == 0 && ssc_suid_equal(&suid, &events.suid));
        SscEvent ev;
        CHECK(ssc_events_next(&events, &ev) == 1);
        SxSample sample;
        CHECK(sx_decode(&c, kind, &ev, &sample) == SX_OK && sample.usable && sample.timestamp == 19200000);
        CHECK(ssc_events_next(&events, &ev) == 0);
        for (uint32_t size = 0; size < framed; ++size) CHECK(ssc_qmi_parse(frame, size, &qmi) == -1);
    }
}

static void isolation()
{
    SxConfig c;
    sx_defaults(&c);
    CHECK(c.enabled == 0 && c.minimum_status == SX_LOW);
    CHECK(!strcmp(sx_data_type(SX_GYRO), "gyro") && !strcmp(sx_data_type(SX_MAG), "mag") &&
          !strcmp(sx_data_type(SX_PROXIMITY), "proximity") && !sx_data_type(-1) && !sx_data_type(3));
    const auto data = vectorEvent({0, 0, 0});
    SxSample s;
    const SscSuid suid{1, 2};
    uint8_t buf[128];
    for (int kind : {SX_GYRO, SX_MAG, SX_PROXIMITY}) {
        CHECK(decode(c, kind, data, s) == SX_DISABLED);
        cleared(s);
        CHECK(!sx_build_request(&c, kind, &suid, 1, 0, buf, sizeof buf));
        c.enabled = 1u << kind;
        CHECK(decode(c, (kind + 1) % SX_KINDS, data, s) == SX_DISABLED);
        c.enabled = 0;
    }
    for (unsigned minimum : {0u, 4u, 0xffffffffu}) {
        c = enabled();
        c.minimum_status = minimum;
        CHECK(decode(c, SX_GYRO, data, s) == SX_INVALID);
    }
    c = enabled();
    c.enabled |= 8;
    CHECK(decode(c, SX_GYRO, data, s) == SX_INVALID);
    c = enabled();
    for (int kind : {-1, 3, 32, std::numeric_limits<int>::min()}) CHECK(decode(c, kind, data, s) == SX_INVALID);
    CHECK(decode(c, SX_GYRO, data, s, SSC_MSG_PHYSICAL_CONFIG_EVENT) == SX_INVALID);
    CHECK(decode(c, SX_PROXIMITY, data, s, SSC_MSG_SENSOR_EVENT) == SX_INVALID);
    CHECK(sx_decode(nullptr, SX_GYRO, nullptr, &s) == SX_INVALID);
    CHECK(sx_decode(&c, SX_GYRO, nullptr, &s) == SX_INVALID);
    CHECK(sx_decode(&c, SX_GYRO, nullptr, nullptr) == SX_INVALID);
    SscEvent nullPayload{SSC_MSG_SENSOR_EVENT, 1, nullptr, 12};
    CHECK(sx_decode(&c, SX_GYRO, &nullPayload, &s) == SX_INVALID);
    sx_defaults(nullptr);

    // Default live engine still has exactly ALS + accel (the AMD and gyro-log streams are opt-in and off);
    // extra helpers neither mutate its policy nor publish anything through it. Existing suite exercises
    // actual ALS/rotation enable/disable and samples under ASan/UBSan as well.
    static_assert(SS_LIGHT == 0 && SS_ACCEL == 1 && SS_AMD == 2 && SS_STREAMS == 3 && SS_GYRO == SS_STREAMS);
    SsConfig before, after;
    ss_defaults(&before);
    for (unsigned i = 0; i < 100; ++i) {
        CHECK(decode(c, SX_GYRO, data, s) == SX_OK);
        CHECK(sx_build_request(&c, SX_MAG, &suid, 1, float_bits(10), buf, sizeof buf));
    }
    ss_defaults(&after);
    CHECK(before.accel_hz == SS_ACCEL_HZ && after.accel_hz == before.accel_hz && !after.accel_sample_time);
    CHECK(after.accel_batch_ms == before.accel_batch_ms && !memcmp(&before.axes, &after.axes, sizeof before.axes));
    CHECK(!after.extra && !after.amd && !after.gyro_log);
    // The permissive legacy decoder retains last-one-wins and missing-status
    // semantics, so adding this boundary cannot change the daily parser contract.
    auto legacy = data;
    legacy.insert(legacy.end(), {0x10, 1});
    SscSensorEvent ev;
    CHECK(ssc_parse_sensor_event(legacy.data(), uint32_t(legacy.size()), &ev) == 0 && ev.status == SX_LOW);
    invalid(SX_GYRO, legacy);
    legacy.resize(15);
    CHECK(ssc_parse_sensor_event(legacy.data(), uint32_t(legacy.size()), &ev) == 0 && ev.status == -1);
}

static void heading()
{
    struct Bearing { int x, y, mdeg; };
    const Bearing bearings[] = {{0, 10, 0}, {-10, 10, 45000}, {-10, 0, 90000}, {-10, -10, 135000},
                                {0, -10, 180000}, {10, -10, 225000}, {10, 0, 270000}, {10, 10, 315000}};
    auto c = enabled();
    SxSample s;
    for (const auto &b : bearings) {
        const auto data = vectorEvent({float_bits(float(b.x)), float_bits(float(b.y)), float_bits(40)});
        CHECK(decode(c, SX_MAG, data, s) == SX_OK && sx_heading_mdeg(&s) == b.mdeg);
    }
    CHECK(sx_heading_mdeg(nullptr) == -1);
    CHECK(decode(c, SX_MAG, vectorEvent({0, 0, float_bits(100)}), s) == SX_OK && sx_heading_mdeg(&s) == -1);
    CHECK(decode(c, SX_MAG, vectorEvent({float_bits(0.5f), float_bits(0.5f), 0}), s) == SX_OK && sx_heading_mdeg(&s) == -1);
    CHECK(decode(c, SX_MAG, vectorEvent({0, float_bits(1), 0}), s) == SX_OK && sx_heading_mdeg(&s) == 0);
    CHECK(decode(c, SX_MAG, vectorEvent({0, float_bits(100), 0}, SX_UNRELIABLE), s) == SX_OK && sx_heading_mdeg(&s) == -1);
    s.usable = 1;
    s.q16[0] = INT32_MIN;
    CHECK(sx_heading_mdeg(&s) == -1);
    for (int x = -5000; x <= 5000; x += 103) for (int y = -5000; y <= 5000; y += 107) {
        s.q16[0] = x * 65536;
        s.q16[1] = y * 65536;
        const auto got = sx_heading_mdeg(&s);
        const double reference = std::atan2(-double(x), double(y)) * (180000 / std::acos(-1.0));
        CHECK(got >= 0 && got < 360000 && std::abs(std::remainder(got - reference, 360000.0)) < 1.0);
    }
}

int main()
{
    samples();
    axes();
    malformed();
    requests();
    mutations();
    transport();
    isolation();
    heading();
    printf("PASS SSC extra sensors: %u checks (strict payloads, accuracy, Q16, axes, requests, QMI, default isolation)\n", checks);
}
