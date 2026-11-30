// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Host tests of level 4 (SensorsStream.c over PianoAuto's AutoStream.c and AutoLight.c, docs/drivers/sensors.md section 5c) against a
// simulated hub that reads every request as the hub would (QMI 0x20, TLV 0x01, sns_client_request_msg) and answers with the message
// shapes of the sensor client service (libqmi's SSC description, libssc's and Android's sns_client / sns_std_sensor messages, facts
// only): responses with the client id, reports 0x21 carrying sns_client_event_msg with sensor events 1025 (lux; m/s^2 vectors,
// packed and unpacked floats), the physical configuration event 768 and the error event 130. The hub also checks the client's rules
// (one request outstanding per client, no enable on a streaming client). Synthetic values only.
//   bytes     the enable (514 on change, 513 {sample_rate 10 Hz}, with batching) and the disable (10) byte for byte; a report byte for byte
//   inert     no consumer, no service, no sensor: nothing is sent (battery)
//   light     the first sample at once, smoothing, the hysteresis, lux rate limited, darkness; 20 display off/on cycles resume at the
//             room's level (Ubuntu v1.1.1), the first event before the answer, re-arm, a streaming light sensor at its lowest rate
//   accel     10 Hz while the cover is detached and the display on; the four edges, flat; cover, display and sleep teardown
//   amd       piano-sensors-amd=1: the on-change enable (514) with the display known off and the cover detached, one motion wake
//             per moving edge, the 3 s hold-off, the display-on/cover-attached gates, the SUID absent, amd=0 inert
//   gyro      piano-sensors-gyro-log=1: one burst at the lowest advertised rate, then "burst logged" and no stream for the boot
//   guard     no token no request, refusals, missing answers and error events told to the guard; a strike: nothing more, outputs at rest
//   sleep     disables before the sleep; a hub that does not answer: the port closed, a fresh client after the wake
//   service   a new generation and a new default sensor start over; the level-3 list feeding the streams end to end
//   log       the stream log's limiter
#include <math.h>
#include "check.h"
#include "../SensorsStream.h"
#include "../SensorsGuard.h"
#include "../SensorsPb.h"

static uint32_t fb(float f) {return float_bits(f);}
static void wr16(uint8_t *p, uint32_t v) {p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);}
static void wr32(uint8_t *p, uint32_t v) {for (unsigned i = 0; i < 4; ++i) p[i] = (uint8_t)(v >> (8 * i));}
static void wr64(uint8_t *p, uint64_t v) {wr32(p, (uint32_t)v); wr32(p + 4, (uint32_t)(v >> 32));}

static const SscSuid kLight = {0x1111222233334444ull, 0x5555666677778888ull};
static const SscSuid kAccel = {0x0123456789abcdefull, 0xfedcba9876543210ull};
static const SscSuid kAmd = {61, 62}, kGyro = {71, 72};
static const SscSuid kMag = {31, 32}, kProx = {41, 42};

// ---------------------------------------------------------------- the harness: the engine's ops
static SsEngine eng;
static uint64_t clock_ms;
static int allow = 1;
static uint32_t tokens_taken, results_ok, results_bad, publishes, leaves, closes[SS_TOTAL_STREAMS], trace_lines, motions;
static int allow_extra;
static int verbose;
static char last_trace[256];
static char accel_first_sample[256], accel_request[256];
static unsigned accel_first_samples, accel_requests_logged;
static SsOutputs out;
static int edges[64];
static unsigned edge_count;

static uint64_t op_now(void *c) {(void)c; return clock_ms;}
static int hub_take(int stream, const uint8_t *data, uint32_t length);
static int port_refuse[SS_TOTAL_STREAMS];
static int op_send(void *c, int stream, const uint8_t *data, uint32_t length)
{
    (void)c;
    if (port_refuse[stream]) return -1;
    return hub_take(stream, data, length);
}
static int op_may(void *c) {(void)c; if (allow) tokens_taken++; return allow;}
static int op_may_extra(void *c) {(void)c; return allow_extra;}
static void op_result(void *c, int ok) {(void)c; if (ok) results_ok++; else results_bad++;}
static void op_trace(void *c, const char *line)
{
    (void)c;
    trace_lines++;
    snprintf(last_trace, sizeof last_trace, "%s", line);
    if (!strncmp(line, "accel: first sample:", sizeof "accel: first sample:" - 1)) {
        ++accel_first_samples;
        snprintf(accel_first_sample, sizeof accel_first_sample, "%s", line);
    }
    if (!strncmp(line, "accel:", sizeof "accel:" - 1) && strstr(line, " request:")) {
        ++accel_requests_logged;
        snprintf(accel_request, sizeof accel_request, "%s", line);
    }
    if (verbose) printf("  [%6llu] %s\n", (unsigned long long)clock_ms, line);
}
static void op_publish(void *c, const SsOutputs *o)
{
    (void)c;
    CHECK(o->seq == out.seq + 1 && o->changed);            // the sequence moves with every change, by one
    out = *o;
    publishes++;
    if ((o->changed & SS_OUT_EDGE) && edge_count < 64) edges[edge_count++] = o->edge;
}
static void op_leave(void *c) {(void)c; leaves++;}
static void op_close(void *c, int stream) {(void)c; closes[stream]++;}
static void op_motion(void *c) {(void)c; motions++;}
static const SsOps kOps = {NULL, op_now, op_send, op_may, op_result, op_trace, op_publish, op_leave, op_close, op_may_extra, op_motion};

// ---------------------------------------------------------------- the simulated hub
typedef struct {
    int enabled;                 // the hub streams to this client
    int pending;                 // a request is waiting for its answer
    uint16_t txn;
    uint32_t msg;
    uint64_t answer_at, next_sample;
    uint32_t rate_bits;          // the 513 asked
    int64_t batch_us;            // -1 none
    int mute, refuse, silent, error_after, first_before, packed;
    uint32_t requests, enables, disables, overlapped, nested, samples, answered;
    uint64_t client;
    SscSuid suid;
} HubPort;
static HubPort hub[SS_TOTAL_STREAMS];
static float hub_lux = 300.0f;
static float amd_state;                 // the hub's amd reports this state: 0 stationary, nonzero moving
static float pose[3] = {9.81f, 0.0f, 0.0f};
static uint8_t last_req[SS_TOTAL_STREAMS][256];
static uint32_t last_req_length[SS_TOTAL_STREAMS];

typedef struct {
    uint16_t txn;
    SscSuid suid;
    uint32_t msg_id, processor, delivery;
    int has_payload, has_batching;
    uint32_t rate_bits;
    uint64_t batch_us;
    char lookup_type[32];
} Req;

// The request as the hub reads it: QMI 0x20 {TLV 0x01 u16 n + sns_client_request_msg}, no jumbo TLV 0x10; the message's four fields.
static Req parse_req(const uint8_t *data, uint32_t length)
{
    Req r;
    memset(&r, 0, sizeof r);
    SscQmi m;
    uint32_t size = 0;
    CHECK(!ssc_qmi_parse(data, length, &m) && m.type == SSC_QMI_REQUEST && m.message == SSC_QMI_REQ);
    const uint8_t *tlv = ssc_qmi_tlv(&m, 0x01, &size);
    CHECK(tlv && size >= 2 && (uint32_t)(tlv[0] | tlv[1] << 8) == size - 2 && !ssc_qmi_tlv(&m, 0x10, &size));
    r.txn = m.transaction;
    SpbIn in, sub;
    uint32_t field, wire;
    int seen = 0;
    spb_in(&in, tlv + 2, (uint32_t)(tlv[0] | tlv[1] << 8));
    while (spb_next(&in, &field, &wire) == 1) {
        const uint8_t *b = NULL;
        uint32_t bn = 0, v32 = 0;
        uint64_t v = 0;
        if (field == 1) {
            CHECK(!spb_bytes_value(&in, wire, &b, &bn));
            spb_in(&sub, b, bn);
            while (spb_next(&sub, &field, &wire) == 1) {
                CHECK(!spb_fixed64_value(&sub, wire, &v));
                if (field == 1) r.suid.low = v;
                else r.suid.high = v;
            }
            seen |= 1;
        } else if (field == 2) {
            CHECK(!spb_fixed32_value(&in, wire, &v32));
            r.msg_id = v32;
            seen |= 2;
        } else if (field == 3) {
            CHECK(!spb_bytes_value(&in, wire, &b, &bn));
            spb_in(&sub, b, bn);
            while (spb_next(&sub, &field, &wire) == 1) {
                CHECK(!spb_varint_value(&sub, wire, &v));
                if (field == 1) r.processor = (uint32_t)v;
                else r.delivery = (uint32_t)v;
            }
            seen |= 4;
        } else if (field == 4) {
            CHECK(!spb_bytes_value(&in, wire, &b, &bn));
            spb_in(&sub, b, bn);
            while (spb_next(&sub, &field, &wire) == 1) {
                const uint8_t *pb = NULL;
                uint32_t pn = 0;
                CHECK(!spb_bytes_value(&sub, wire, &pb, &pn));
                SpbIn q;
                spb_in(&q, pb, pn);
                if (field == 1) {          // batching {batch_period}
                    r.has_batching = 1;
                    CHECK(spb_next(&q, &field, &wire) == 1 && field == 1 && !spb_varint_value(&q, wire, &r.batch_us));
                } else if (field == 2) {   // payload: sns_std_sensor_config {sample_rate} (or a SUID request's, on the list port)
                    r.has_payload = 1;
                    if (spb_next(&q, &field, &wire) == 1 && field == 1) {
                        if (wire == SPB_I32) CHECK(!spb_fixed32_value(&q, wire, &r.rate_bits));
                        if (r.msg_id == SSC_MSG_SUID_REQ) {
                            CHECK(!spb_bytes_value(&q, wire, &pb, &pn) && pn < sizeof r.lookup_type);
                            memcpy(r.lookup_type, pb, pn);
                            for (unsigned expected = 2; expected <= 3; ++expected) {
                                CHECK(spb_next(&q, &field, &wire) == 1 && field == expected);
                                CHECK(!spb_varint_value(&q, wire, &v) && v == 1);
                            }
                            CHECK(spb_next(&q, &field, &wire) == 0);
                        }
                    }
                }
            }
            seen |= 8;
        } else {
            CHECK(!"an unknown field in the request");
        }
    }
    CHECK(seen == 15 && r.processor == SSC_PROC_APSS);   // every required field
    return r;
}

static int hub_take(int stream, const uint8_t *data, uint32_t length)
{
    HubPort *h = &hub[stream];
    CHECK(length <= sizeof last_req[0]);
    memcpy(last_req[stream], data, length);
    last_req_length[stream] = length;
    const Req r = parse_req(data, length);
    CHECK(r.delivery == (stream < SS_STREAMS ? SSC_DELIVERY_WAKEUP : SSC_DELIVERY_NO_WAKEUP));
    CHECK(ssc_suid_equal(&r.suid, stream == SS_LIGHT ? &kLight : &kAccel) || ssc_suid_equal(&r.suid, &h->suid));
    h->requests++;
    if (h->pending) h->overlapped++;                       // a second request before the first's answer: AutoStream forbids it
    if (r.msg_id == SSC_MSG_DISABLE_REQ) {
        h->disables++;
        CHECK(!r.has_payload && !r.has_batching);
    } else {
        CHECK(r.msg_id == SSC_MSG_ON_CHANGE_CONFIG || r.msg_id == SSC_MSG_SENSOR_CONFIG);
        CHECK(r.msg_id == SSC_MSG_SENSOR_CONFIG ? r.has_payload : !r.has_payload && !r.has_batching);
        h->enables++;
        if (h->enabled) h->nested++;                        // an enable on a streaming client, without its disable
        h->rate_bits = r.rate_bits;
        h->batch_us = r.has_batching ? (int64_t)r.batch_us : -1;
    }
    if (h->mute) return 0;                                  // queued, never answered
    h->pending = 1;
    h->txn = r.txn;
    h->msg = r.msg_id;
    h->answer_at = clock_ms + 20;
    return 0;
}

static void deliver(int stream, const uint8_t *data, uint32_t n) {ss_receive(&eng, stream, data, n);}

static void respond(int stream, uint16_t txn, int ok)
{
    uint8_t q[64];
    uint32_t n = 0;
    q[n++] = SSC_QMI_RESPONSE; q[n++] = (uint8_t)txn; q[n++] = (uint8_t)(txn >> 8); q[n++] = 0x20; q[n++] = 0; q[n++] = 18; q[n++] = 0;
    q[n++] = 0x02; q[n++] = 4; q[n++] = 0; q[n++] = ok ? 0 : 1; q[n++] = 0; q[n++] = ok ? 0 : 0x5a; q[n++] = 0;
    q[n++] = 0x10; q[n++] = 8; q[n++] = 0; wr64(q + n, hub[stream].client); n += 8;
    deliver(stream, q, n);
}

// A report 0x21 {TLV 0x01 client id, TLV 0x02 u16 n + sns_client_event_msg {suid, events {msg_id, timestamp, payload}...}}.
typedef struct {uint32_t msg_id; uint8_t payload[96]; uint32_t length;} HubEvent;
static uint32_t build_report(uint8_t ind[800], uint64_t client, const SscSuid *suid, const HubEvent *events, unsigned count,
                             const uint64_t *times, uint64_t ticks_per_unit)
{
    uint8_t body[700];
    SpbOut o;
    spb_out(&o, body, sizeof body);
    uint32_t mark = spb_open(&o, 1);
    spb_put_fixed64(&o, 1, suid->low);
    spb_put_fixed64(&o, 2, suid->high);
    spb_close(&o, mark);
    for (unsigned i = 0; i < count; ++i) {
        mark = spb_open(&o, 2);
        spb_put_fixed32(&o, 1, events[i].msg_id);
        const uint64_t ticks = times ? times[i] * ticks_per_unit : clock_ms * 19200ull;
        if (ticks) spb_put_fixed64(&o, 2, ticks);           // omit the field for a missing timestamp
        spb_put_bytes(&o, 3, events[i].payload, events[i].length);
        spb_close(&o, mark);
    }
    const uint32_t b = spb_done(&o);
    CHECK(b);
    uint32_t n = 0;
    const uint32_t tlvs = 11 + 5 + b;
    ind[n++] = SSC_QMI_INDICATION; ind[n++] = 0; ind[n++] = 0; ind[n++] = 0x21; ind[n++] = 0;
    ind[n++] = (uint8_t)tlvs; ind[n++] = (uint8_t)(tlvs >> 8);
    ind[n++] = 0x01; ind[n++] = 8; ind[n++] = 0; wr64(ind + n, client); n += 8;
    ind[n++] = 0x02; wr16(ind + n, b + 2); n += 2; wr16(ind + n, b); n += 2;
    memcpy(ind + n, body, b);
    n += b;
    return n;
}

static void report_timed(int stream, const SscSuid *suid, const HubEvent *events, unsigned count, const uint64_t *times,
                         uint64_t ticks_per_unit)
{
    uint8_t ind[800];
    const uint32_t n = build_report(ind, hub[stream].client, suid, events, count, times, ticks_per_unit);
    deliver(stream, ind, n);
}

static void report_at(int stream, const SscSuid *suid, const HubEvent *events, unsigned count, const uint64_t *sample_ms)
{
    report_timed(stream, suid, events, count, sample_ms, 19200);
}

static void report(int stream, const SscSuid *suid, const HubEvent *events, unsigned count)
{
    report_at(stream, suid, events, count, NULL);
}

// sns_std_sensor_event {data 1 (repeated float, packed or one tag per value), status 2}
static HubEvent sensor_event(const float *v, unsigned count, int status, int packed)
{
    HubEvent ev = {SSC_MSG_SENSOR_EVENT, {0}, 0};
    SpbOut o;
    spb_out(&o, ev.payload, sizeof ev.payload);
    if (packed) {
        uint8_t raw[64];
        for (unsigned i = 0; i < count; ++i) wr32(raw + 4 * i, fb(v[i]));
        spb_put_bytes(&o, 1, raw, 4 * count);
    } else {
        for (unsigned i = 0; i < count; ++i) spb_put_fixed32(&o, 1, fb(v[i]));
    }
    spb_put_varint(&o, 2, (uint64_t)status);
    ev.length = spb_done(&o);
    return ev;
}

// sns_std_sensor_physical_config_event {sample_rate 1, water_mark 2, range 3, resolution 4, operation_mode 5, active_current 6, dri 8}
static HubEvent physical_event(float rate)
{
    HubEvent ev = {SSC_MSG_PHYSICAL_CONFIG_EVENT, {0}, 0};
    SpbOut o;
    spb_out(&o, ev.payload, sizeof ev.payload);
    spb_put_fixed32(&o, 1, fb(rate));
    spb_put_varint(&o, 2, 1);
    spb_put_fixed32(&o, 3, fb(-78.4532f));
    spb_put_fixed32(&o, 3, fb(78.4532f));
    spb_put_fixed32(&o, 4, fb(0.0024f));
    spb_put_string(&o, 5, "NORMAL");
    spb_put_varint(&o, 6, 120);
    spb_put_varint(&o, 8, 1);
    ev.length = spb_done(&o);
    return ev;
}

static HubEvent error_event(int code)
{
    HubEvent ev = {SSC_MSG_ERROR_EVENT, {0}, 0};
    SpbOut o;
    spb_out(&o, ev.payload, sizeof ev.payload);
    spb_put_varint(&o, 1, (uint64_t)code);
    ev.length = spb_done(&o);
    return ev;
}

static void hub_sample(int stream)
{
    HubPort *h = &hub[stream];
    HubEvent ev;
    if (stream == SS_LIGHT) {
        const float v[2] = {hub_lux, hub_lux * 3.0f};       // lux and the raw count, as the ALS drivers send them
        ev = sensor_event(v, 2, 3, h->packed);
    } else if (stream == SS_AMD) {
        const float v[1] = {amd_state};                     // sns_amd's state: 0 stationary, 1 moving
        ev = sensor_event(v, 1, 3, h->packed);
    } else {
        ev = sensor_event(pose, 3, 3, h->packed);
    }
    h->samples++;
    report(stream, stream == SS_LIGHT ? &kLight : stream == SS_AMD ? &kAmd : &kAccel, &ev, 1);
}

static void hub_step(void)
{
    for (int i = 0; i < SS_STREAMS; ++i) {
        HubPort *h = &hub[i];
        if (h->pending && clock_ms >= h->answer_at) {
            const int enable = h->msg != SSC_MSG_DISABLE_REQ;
            h->pending = 0;
            if (enable && h->first_before && !h->silent && !h->refuse) {
                h->enabled = 1;
                hub_sample(i);                               // the first sample overtakes the answer
            }
            respond(i, h->txn, !h->refuse);
            h->answered++;
            if (h->refuse) continue;
            if (!enable) {
                h->enabled = 0;
                continue;
            }
            if (h->error_after) {
                h->error_after--;
                h->enabled = 0;
                const HubEvent ev = error_event(3);
                report(i, i == SS_LIGHT ? &kLight : &kAccel, &ev, 1);
                continue;
            }
            const int was = h->enabled;
            h->enabled = 1;
            if (i == SS_ACCEL) {
                const HubEvent ev = physical_event(12.5f);   // the driver's nearest rate at or above 10 Hz
                report(i, &kAccel, &ev, 1);
                h->next_sample = clock_ms + 80;
            } else if (!h->silent && !(h->first_before && was)) {
                hub_sample(i);                               // an on-change sensor reports its value on enable
            }
        }
        if (i == SS_ACCEL && h->enabled && clock_ms >= h->next_sample) {
            hub_sample(i);
            h->next_sample = clock_ms + 80;                  // 12.5 Hz
        }
    }
}

static void set_lux(float lux)
{
    hub_lux = lux;
    if (hub[SS_LIGHT].enabled) hub_sample(SS_LIGHT);        // on change
}

static void run(uint64_t ms)
{
    for (const uint64_t end = clock_ms + ms; clock_ms < end; clock_ms += 10) {
        hub_step();
        ss_tick(&eng);
    }
}

static SsConditions cond;

static void conditions(int light, int accel, int display, int lid, int attached)
{
    cond = (SsConditions){light, accel, display, lid, attached, 0};
    ss_conditions(&eng, &cond);
}

static void test_accel_gate_contract(void)
{
    SsConditions c = {1, 1, 1, 1, 0, 0};
    CHECK(ss_accel_wanted(&c));
    c.attached = 1; CHECK(!ss_accel_wanted(&c));
    CHECK(!strcmp(ss_accel_blocker(&c), "cover attached"));
    c.accel_with_cover = 1; CHECK(ss_accel_wanted(&c));
    c.display = 0; CHECK(!ss_accel_wanted(&c) && !strcmp(ss_accel_blocker(&c), "display off"));
    c.display = 1; c.accel_consumer = 0;
    CHECK(!ss_accel_wanted(&c) && !strcmp(ss_accel_blocker(&c), "no consumer"));
    c.accel_consumer = 1; c.accel_with_cover = 0;
    c.attached = 0; c.display = 0; CHECK(!ss_accel_wanted(&c));
    c.display = 1; c.accel_consumer = 0; CHECK(!ss_accel_wanted(&c));
    CHECK(!ss_accel_wanted(NULL));
}

static void fresh(const SsConfig *cfg)
{
    memset(hub, 0, sizeof hub);
    for (int i = 0; i < SS_TOTAL_STREAMS; ++i) hub[i].client = 0x7700 + (uint64_t)i;
    allow = allow_extra = 1;
    memset(port_refuse, 0, sizeof port_refuse);
    tokens_taken = results_ok = results_bad = publishes = leaves = trace_lines = motions = 0;
    accel_first_samples = accel_requests_logged = 0;
    memset(closes, 0, sizeof closes);
    memset(last_req_length, 0, sizeof last_req_length);
    memset(&out, 0, sizeof out);
    edge_count = 0;
    hub_lux = 300.0f;
    amd_state = 0.0f;
    pose[0] = 9.81f; pose[1] = 0; pose[2] = 0;
    clock_ms = 1000;
    ss_init(&eng, &kOps, cfg);
    out.target = -1;
    out.edge = PS_EDGE_NONE;
}

static void bring_up(int light_streams)
{
    ss_port_opened(&eng, SS_LIGHT);
    ss_port_opened(&eng, SS_ACCEL);
    ss_service(&eng, SS_LIGHT, 1, 1);
    ss_service(&eng, SS_ACCEL, 1, 1);
    const uint32_t rates[1] = {fb(1.0f)};
    ss_sensor(&eng, SS_LIGHT, 1, &kLight, light_streams ? SSC_STREAM_STREAMING : SSC_STREAM_ON_CHANGE, rates[0]);
    ss_sensor(&eng, SS_ACCEL, 1, &kAccel, SSC_STREAM_STREAMING, fb(12.5f));
}

static unsigned clean(void)
{
    unsigned bad = 0;
    for (int i = 0; i < SS_STREAMS; ++i) bad += hub[i].overlapped + hub[i].nested;
    return bad;
}

// ---------------------------------------------------------------- bytes
static void test_bytes(void)
{
    SsConfig cfg;
    ss_defaults(&cfg);
    fresh(&cfg);
    bring_up(0);
    conditions(1, 1, 1, 1, 0);
    ss_tick(&eng);
    // sns_client_request_msg as libssc builds it: suid 1 {low 1, high 2 fixed64}, msg_id 2 fixed32, susp_config 3 {client processor 1 =
    // APSS (1), delivery 2 = wakeup (0)}, request 4 {...}; in QMI 0x20's TLV 0x01 with its u16 length, no TLV 0x10
    uint8_t want[96];
    uint32_t w = 0;
    want[w++] = 0; want[w++] = 1; want[w++] = 0; want[w++] = 0x20; want[w++] = 0; want[w++] = 0; want[w++] = 0;   // header, length below
    want[w++] = 0x01; want[w++] = 0; want[w++] = 0; want[w++] = 0; want[w++] = 0;                                 // TLV 0x01, u16 n
    const uint32_t message = w;
    want[w++] = 0x0a; want[w++] = 18;
    want[w++] = 0x09; wr64(want + w, kLight.low); w += 8;
    want[w++] = 0x11; wr64(want + w, kLight.high); w += 8;
    want[w++] = 0x15; wr32(want + w, 514); w += 4;               // on-change config
    want[w++] = 0x1a; want[w++] = 4; want[w++] = 0x08; want[w++] = 1; want[w++] = 0x10; want[w++] = 0;
    want[w++] = 0x22; want[w++] = 0;                             // request {}: no payload
    wr16(want + 5, w - 7);
    wr16(want + 8, w - message + 2);
    wr16(want + 10, w - message);
    CHECK(same_bytes(last_req[SS_LIGHT], last_req_length[SS_LIGHT], want, w));
    // the accelerometer: 513, request {payload 2 = sns_std_sensor_config {sample_rate 1 = 10.0f}}
    w = 0;
    want[w++] = 0; want[w++] = 1; want[w++] = 0; want[w++] = 0x20; want[w++] = 0; want[w++] = 0; want[w++] = 0;
    want[w++] = 0x01; want[w++] = 0; want[w++] = 0; want[w++] = 0; want[w++] = 0;
    want[w++] = 0x0a; want[w++] = 18;
    want[w++] = 0x09; wr64(want + w, kAccel.low); w += 8;
    want[w++] = 0x11; wr64(want + w, kAccel.high); w += 8;
    want[w++] = 0x15; wr32(want + w, 513); w += 4;
    want[w++] = 0x1a; want[w++] = 4; want[w++] = 0x08; want[w++] = 1; want[w++] = 0x10; want[w++] = 0;
    want[w++] = 0x22; want[w++] = 7; want[w++] = 0x12; want[w++] = 5; want[w++] = 0x0d; wr32(want + w, 0x41200000u); w += 4;
    wr16(want + 5, w - 7);
    wr16(want + 8, w - message + 2);
    wr16(want + 10, w - message);
    CHECK(same_bytes(last_req[SS_ACCEL], last_req_length[SS_ACCEL], want, w));
    // the disable: 10, request {}; the next transaction
    run(100);
    conditions(1, 1, 0, 1, 0);
    ss_tick(&eng);
    w = 0;
    want[w++] = 0; want[w++] = 2; want[w++] = 0; want[w++] = 0x20; want[w++] = 0; want[w++] = 0; want[w++] = 0;
    want[w++] = 0x01; want[w++] = 0; want[w++] = 0; want[w++] = 0; want[w++] = 0;
    want[w++] = 0x0a; want[w++] = 18;
    want[w++] = 0x09; wr64(want + w, kLight.low); w += 8;
    want[w++] = 0x11; wr64(want + w, kLight.high); w += 8;
    want[w++] = 0x15; wr32(want + w, 10); w += 4;
    want[w++] = 0x1a; want[w++] = 4; want[w++] = 0x08; want[w++] = 1; want[w++] = 0x10; want[w++] = 0;
    want[w++] = 0x22; want[w++] = 0;
    wr16(want + 5, w - 7);
    wr16(want + 8, w - message + 2);
    wr16(want + 10, w - message);
    CHECK(same_bytes(last_req[SS_LIGHT], last_req_length[SS_LIGHT], want, w));
    // batching (piano-sensors-accel-batch=200): request {batching 1 {batch_period 1 = 200000 us}, payload 2}
    cfg.accel_batch_ms = 200;
    fresh(&cfg);
    bring_up(0);
    conditions(0, 1, 1, 1, 0);
    ss_tick(&eng);
    static const uint8_t request[] = {0x22, 13, 0x0a, 4, 0x08, 0xc0, 0x9a, 0x0c, 0x12, 5, 0x0d, 0x00, 0x00, 0x20, 0x41};
    CHECK(last_req_length[SS_ACCEL] == 12 + 31 + sizeof request);   // QMI 7 + TLV 3 + u16 2; suid 20, msg_id 5, susp_config 6
    CHECK(same_bytes(last_req[SS_ACCEL] + 43, sizeof request, request, sizeof request));
    CHECK(hub[SS_ACCEL].batch_us == 200000 && hub[SS_ACCEL].rate_bits == fb(10.0f) && hub[SS_LIGHT].requests == 0);
    // a report written byte for byte (QMI 0x21: TLV 0x01 u64 client id, TLV 0x02 u16 n + {suid, events {1025, timestamp, {data
    // 300.0f, status 3}}}), into the light's stream: its first target
    fresh(&cfg);
    bring_up(0);
    conditions(1, 0, 1, 1, 0);
    ss_tick(&eng);
    CHECK(hub[SS_LIGHT].pending);
    hub[SS_LIGHT].pending = 0;
    respond(SS_LIGHT, hub[SS_LIGHT].txn, 1);
    uint8_t ind[96];
    uint32_t n = 0;
    ind[n++] = 4; ind[n++] = 0; ind[n++] = 0; ind[n++] = 0x21; ind[n++] = 0; ind[n++] = 0; ind[n++] = 0;
    ind[n++] = 0x01; ind[n++] = 8; ind[n++] = 0; wr64(ind + n, 0x7700); n += 8;
    ind[n++] = 0x02; ind[n++] = 0; ind[n++] = 0; ind[n++] = 0; ind[n++] = 0;
    const uint32_t body = n;
    ind[n++] = 0x0a; ind[n++] = 18; ind[n++] = 0x09; wr64(ind + n, kLight.low); n += 8; ind[n++] = 0x11; wr64(ind + n, kLight.high); n += 8;
    ind[n++] = 0x12; ind[n++] = 5 + 9 + 2 + 7;
    ind[n++] = 0x0d; wr32(ind + n, 1025); n += 4;
    ind[n++] = 0x11; wr64(ind + n, 192000000ull); n += 8;
    ind[n++] = 0x1a; ind[n++] = 7; ind[n++] = 0x0d; wr32(ind + n, 0x43960000u); n += 4; ind[n++] = 0x10; ind[n++] = 3;   // 300.0f
    wr16(ind + 5, n - 7);
    wr16(ind + body - 4, n - body + 2);
    wr16(ind + body - 2, n - body);
    deliver(SS_LIGHT, ind, n);
    CHECK(out.target == 370 && out.lux == 300 && out.seq == 1 && (out.changed & (SS_OUT_TARGET | SS_OUT_LUX)) == (SS_OUT_TARGET | SS_OUT_LUX));
    printf("PASS bytes: 514, 513 {10 Hz}, batching and 10 as libssc's request messages; a report byte for byte\n");
}

// ---------------------------------------------------------------- inert
static void test_inert(void)
{
    SsConfig cfg;
    ss_defaults(&cfg);
    fresh(&cfg);
    conditions(1, 1, 1, 1, 0);                   // consumers, but no port, no service, no sensor
    run(5000);
    CHECK(hub[0].requests == 0 && hub[1].requests == 0 && tokens_taken == 0 && ss_deadline(&eng) == 0);
    ss_port_opened(&eng, SS_LIGHT);
    ss_port_opened(&eng, SS_ACCEL);
    ss_service(&eng, SS_LIGHT, 1, 1);
    ss_service(&eng, SS_ACCEL, 1, 1);
    run(5000);                                   // a service but no sensor yet: nothing, and no timer
    CHECK(hub[0].requests == 0 && hub[1].requests == 0 && tokens_taken == 0 && ss_deadline(&eng) == 0);
    bring_up(0);
    conditions(0, 0, 1, 1, 0);                   // the sensors, but nobody reads them: nothing (battery)
    run(10000);
    CHECK(hub[0].requests == 0 && hub[1].requests == 0 && tokens_taken == 0 && ss_deadline(&eng) == 0 && ss_idle(&eng));
    conditions(1, 1, 0, 1, 0);                   // the display off
    run(5000);
    conditions(1, 1, 1, 0, 1);                   // the lid closed (the light), the cover attached (the accelerometer)
    run(5000);
    CHECK(hub[0].requests == 0 && hub[1].requests == 0 && out.seq == 0);
    char line[300];
    ss_status(&eng, SS_LIGHT, line, sizeof line);
    CHECK(strstr(line, "off (lid closed)") && strstr(line, "on change"));
    ss_status(&eng, SS_ACCEL, line, sizeof line);
    CHECK(strstr(line, "off (cover attached)") && strstr(line, "10.000 Hz asked"));
    printf("PASS inert: no consumer, no service, no sensor, display off, lid closed, cover attached: nothing sent, no timer\n");
}

// ---------------------------------------------------------------- light
static void test_light(void)
{
    SsConfig cfg;
    ss_defaults(&cfg);
    cfg.accel_sample_time = 1;                 // ALS still follows the receive clock
    fresh(&cfg);
    bring_up(0);
    conditions(1, 0, 1, -1, 0);                  // a consumer, the display on, the lid unknown (open)
    run(100);
    CHECK(hub[SS_LIGHT].enables == 1 && hub[SS_ACCEL].requests == 0);
    CHECK(out.target == 370 && out.lux == 300 && out.seq == 1 && out.light_valid && !out.light_fault && results_ok == 1);   // the first sample at once: 300 lux -> 370
    // brighter: smoothed towards 574 (1000 lux) at most every 250 ms, rising
    set_lux(1000.0f);
    int32_t last = out.target;
    uint64_t last_at = 0;
    unsigned targets = 0;
    for (unsigned k = 0; k < 1000 && out.target != 574; ++k) {
        const uint64_t seq = out.seq;
        run(10);
        if (out.seq != seq && (out.changed & SS_OUT_TARGET)) {
            CHECK(out.target > last && (!last_at || clock_ms - last_at >= PS_ALS_PUBLISH_MS));
            last = out.target;
            last_at = clock_ms;
            targets++;
        }
    }
    CHECK(out.target == 574 && out.lux == 1000 && targets >= 3);
    run(5000);
    CHECK(ss_deadline(&eng) == 0);               // at rest: no timer
    // inside the hysteresis: no target; the lux moves at most every 250 ms
    const uint64_t seq = out.seq;
    set_lux(990.0f);
    CHECK(out.seq == seq + 1 && out.lux == 990 && out.changed == SS_OUT_LUX && out.target == 574);
    run(100);
    const HubEvent light = sensor_event((float[]){985.0f}, 1, 3, 1);
    const uint64_t old_ticks = 1;
    report_timed(SS_LIGHT, &kLight, &light, 1, &old_ticks, 1);
    CHECK(out.lux == 990 && ss_deadline(&eng) == clock_ms + 150);   // pending
    run(160);
    CHECK(out.lux == 985 && out.seq == seq + 2 && out.target == 574);
    // darkness is valid: 0 lux -> the curve's floor, slowly (4 s towards darker)
    set_lux(0.0f);
    run(30000);
    CHECK(out.target == 40 && out.lux == 0);
    CHECK(clean() == 0 && results_bad == 0);
    printf("PASS light: the first sample at once, smoothing at most every 250 ms, the hysteresis, lux rate limited, darkness\n");
}

static void test_light_cycles(void)
{
    SsConfig cfg;
    ss_defaults(&cfg);
    fresh(&cfg);
    bring_up(0);
    conditions(1, 0, 1, 1, 0);
    run(200);
    CHECK(out.target == 370);
    // 20 display sleep/wake cycles (Ubuntu v1.1.1's "light stops after off/on"): the room's level at once after each wake, never a
    // fade from the level before the sleep; samples while the display sleeps are not used
    static const float rooms[] = {0.0f, 5.0f, 20.0f, 100.0f, 400.0f, 1500.0f, 10000.0f, 50.0f, 200.0f, 3000.0f};
    for (unsigned cycle = 0; cycle < 20; ++cycle) {
        conditions(1, 0, 0, 1, 0);
        if (cycle % 3 == 1) conditions(1, 0, 1, 1, 0), conditions(1, 0, 0, 1, 0);   // a flicker while the disable goes out
        run(10);
        hub_sample(SS_LIGHT);                    // a late sample of the old session: dropped
        run(200);
        CHECK(!hub[SS_LIGHT].enabled && !out.light_valid);
        hub_lux = rooms[cycle % 10];
        run(5000);                               // asleep: nothing
        const uint64_t seq = out.seq;
        conditions(1, 0, 1, 1, 0);
        run(100);
        const uint32_t lux = (uint32_t)rooms[cycle % 10];
        CHECK(out.seq > seq && out.lux == lux && out.target == (int32_t)ps_als_curve_permille(lux));
        if (cycle % 4 == 3) {                    // the lid as well
            conditions(1, 0, 1, 0, 0);
            run(200);
            CHECK(!hub[SS_LIGHT].enabled && !out.light_valid);
            conditions(1, 0, 1, 1, 0);
            run(200);
            CHECK(hub[SS_LIGHT].enabled && out.target == (int32_t)ps_als_curve_permille(lux));
        }
    }
    CHECK(clean() == 0 && results_bad == 0 && eng.ch[SS_LIGHT].dropped >= 20 && eng.light.stream.sessions >= 21);
    CHECK(hub[SS_LIGHT].enables == hub[SS_LIGHT].disables + 1);
    // the first event before the enable's answer is the session's first; no re-arm follows
    fresh(&cfg);
    hub[SS_LIGHT].first_before = 1;
    bring_up(0);
    conditions(1, 0, 1, 1, 0);
    run(5000);
    CHECK(out.target == 370 && eng.light.stream.rearmed == 0 && hub[SS_LIGHT].enables == 1);
    // no first event at all: re-armed twice (disable, enable), then quiet until a sample comes
    fresh(&cfg);
    hub[SS_LIGHT].silent = 1;
    bring_up(0);
    conditions(1, 0, 1, 1, 0);
    run(12000);
    CHECK(eng.light.stream.rearmed == 2 && hub[SS_LIGHT].enables == 3 && hub[SS_LIGHT].disables == 2 && out.seq == 0);
    hub[SS_LIGHT].silent = 0;
    set_lux(400.0f);
    CHECK(out.target == 420 && clean() == 0);
    // a light sensor whose attributes say "streaming": 513 at its lowest advertised rate (1 Hz), samples used the same way
    fresh(&cfg);
    bring_up(1);
    conditions(1, 0, 1, 1, 0);
    run(100);
    CHECK(hub[SS_LIGHT].enables == 1 && hub[SS_LIGHT].rate_bits == fb(1.0f) && out.target == 370);
    printf("PASS light cycles: 20 display/lid off-on cycles resume at the room's level, late samples dropped, the first event before "
           "the answer, re-arm, a streaming light sensor at its lowest rate\n");
}

// ---------------------------------------------------------------- accel
static void hold_pose(float x, float y, float z, uint64_t ms)
{
    pose[0] = x; pose[1] = y; pose[2] = z;
    run(ms);
}

static void test_accel(int sample_time)
{
    SsConfig cfg;
    ss_defaults(&cfg);
    CHECK(cfg.accel_sample_time == 0);
    cfg.accel_sample_time = sample_time;
    fresh(&cfg);
    bring_up(0);
    conditions(0, 1, 1, 1, 0);                   // the agent reads the edge, the display is on, the cover detached
    run(100);
    CHECK(hub[SS_ACCEL].enables == 1 && hub[SS_ACCEL].rate_bits == fb(10.0f) && hub[SS_ACCEL].batch_us == -1 && hub[SS_LIGHT].requests == 0);
    CHECK(eng.ch[SS_ACCEL].hub_rate_milli == 12500);
    hold_pose(9.81f, 0, 0, 600);                 // docked pose (SSC +x up): the top edge
    CHECK(out.edge == PS_EDGE_TOP);
    hold_pose(0, 9.81f, 0, 600);
    CHECK(out.edge == PS_EDGE_LEFT);
    hub[SS_ACCEL].packed = 1;                    // floats packed as well
    hold_pose(-9.81f, 0, 0, 600);
    CHECK(out.edge == PS_EDGE_BOTTOM);
    hold_pose(0, -9.81f, 0, 600);
    CHECK(out.edge == PS_EDGE_RIGHT);
    hold_pose(0.3f, -0.2f, 9.8f, 600);           // flat on a table
    CHECK(out.edge == PS_EDGE_NONE);
    hold_pose(7.0f, 0.5f, 6.8f, 600);            // on its stand, tilted back
    CHECK(out.edge == PS_EDGE_TOP);
    static const int order[] = {PS_EDGE_TOP, PS_EDGE_LEFT, PS_EDGE_BOTTOM, PS_EDGE_RIGHT, PS_EDGE_NONE, PS_EDGE_TOP};
    CHECK(edge_count == 6 && !memcmp(edges, order, sizeof order));
    // the cover attached: disabled, the edge none; detached: a fresh session, the edge again after SensorsOrient's hold
    conditions(0, 1, 1, 1, 1);
    run(200);
    CHECK(!hub[SS_ACCEL].enabled && out.edge == PS_EDGE_NONE && eng.accel.state == PAS_OFF);
    const uint32_t samples = hub[SS_ACCEL].samples;
    run(5000);
    CHECK(hub[SS_ACCEL].samples == samples);     // nothing streams while attached
    conditions(0, 1, 1, 1, 0);
    hold_pose(0, 9.81f, 0, 600);
    CHECK(hub[SS_ACCEL].enables == 2 && out.edge == PS_EDGE_LEFT);
    // the display off, then the agent gone (piano-rotate=0): off each time
    conditions(0, 1, 0, 1, 0);
    run(200);
    CHECK(!hub[SS_ACCEL].enabled && out.edge == PS_EDGE_NONE);
    conditions(0, 1, 1, 1, 0);
    run(600);
    CHECK(hub[SS_ACCEL].enabled && out.edge == PS_EDGE_LEFT);
    conditions(0, 0, 1, 1, 0);
    run(200);
    CHECK(!hub[SS_ACCEL].enabled && out.edge == PS_EDGE_NONE && hub[SS_ACCEL].enables == hub[SS_ACCEL].disables);
    CHECK(clean() == 0 && results_bad == 0 && hub[SS_LIGHT].requests == 0);
    printf("PASS accel (%s time): 513 at 10 Hz (the hub's 12.5 Hz logged), four edges, flat, tilted, stream teardown\n",
           sample_time ? "sample" : "receive");
}

static void test_accel_sample_time(int sample_time)
{
    SsConfig cfg;
    ss_defaults(&cfg);
    cfg.accel_sample_time = sample_time;
    const float left[3] = {0, 9.81f, 0};
    const float top[3] = {9.81f, 0, 0};
    const HubEvent event = sensor_event(left, 3, 3, 1);
    const HubEvent top_event = sensor_event(top, 3, 3, 0);
    const HubEvent batch[] = {event, event, top_event, event};
    const uint64_t dense[] = {1100, 1300, 1300, 1350};   // 200 ms gap allowed at 10 Hz, then exact 250 ms dwell

    fresh(&cfg);
    bring_up(0);
    conditions(0, 1, 1, 1, 0);
    run(40);   // enable answered; no accelerometer sample delivered yet
    clock_ms = 1600;
    // The duplicate's conflicting vector at 1300 must not replace the candidate.
    report_at(SS_ACCEL, &kAccel, batch, 4, dense);
    CHECK(out.edge == (sample_time ? PS_EDGE_LEFT : PS_EDGE_NONE));
    char status[320];
    ss_status(&eng, SS_ACCEL, status, sizeof status);
    CHECK(!!strstr(status, "qtimer=") == sample_time);

    fresh(&cfg);
    bring_up(0);
    conditions(0, 1, 1, 1, 0);
    run(40);
    clock_ms = 1200;
    report_at(SS_ACCEL, &kAccel, &event, 1, dense);
    CHECK(out.edge == PS_EDGE_NONE);
    clock_ms = 1600;
    const uint64_t late = 1301;   // 201 ms: must restart the candidate, despite 400 ms of receive-time dwell
    report_at(SS_ACCEL, &kAccel, &event, 1, &late);
    CHECK(out.edge == (sample_time ? PS_EDGE_NONE : PS_EDGE_LEFT));
    if (!sample_time) return;

    const uint64_t discontinuities[] = {1301, 1401, 0, 1500, 1600, 1550, 1650, 1750, 1799, 1800};
    for (unsigned i = 0; i < sizeof discontinuities / sizeof discontinuities[0]; ++i) {
        const uint64_t tick_ms = discontinuities[i];
        report_at(SS_ACCEL, &kAccel, &event, 1, &tick_ms);
        CHECK(out.edge == (tick_ms == 1800 ? PS_EDGE_LEFT : PS_EDGE_NONE));
    }
    // A timestamp discontinuity clears only the candidate; it must not publish a new edge.
    const uint64_t seq = out.seq;
    const uint64_t after_gap = 2300;
    clock_ms = 2600;
    report_at(SS_ACCEL, &kAccel, &top_event, 1, &after_gap);
    CHECK(out.edge == PS_EDGE_LEFT && out.seq == seq);
    CHECK(clean() == 0 && results_bad == 0 && hub[SS_LIGHT].requests == 0);
    printf("PASS accel sample time: batched dwell, gap boundary, missing, duplicate and backwards timestamps\n");
}

static void test_accel_tick_boundaries(void)
{
    SsConfig cfg;
    ss_defaults(&cfg);
    cfg.accel_sample_time = 1;
    fresh(&cfg);
    bring_up(0);
    conditions(0, 1, 1, 1, 0);
    run(40);
    const HubEvent left = sensor_event((float[]){0, 9.81f, 0}, 3, 3, 1);
    const HubEvent top = sensor_event((float[]){9.81f, 0, 0}, 3, 3, 1);
    const uint64_t period = 1920000, hold = SNO_HOLD_MS * 19200ull;
    const uint64_t start = UINT64_MAX - 3 * period;
    const uint64_t before_wrap[] = {start, start + period, start + 2 * period, start + hold - 1, start + hold};
    for (unsigned i = 0; i < 5; ++i) {
        report_timed(SS_ACCEL, &kAccel, &left, 1, &before_wrap[i], 1);
        CHECK(out.edge == (i == 4 ? PS_EDGE_LEFT : PS_EDGE_NONE));
    }

    const uint64_t after_wrap[] = {UINT64_MAX, 1, 1 + period, 1 + 2 * period, hold, hold + 1};
    for (unsigned i = 0; i < 6; ++i) {
        report_timed(SS_ACCEL, &kAccel, &top, 1, &after_wrap[i], 1);
        CHECK(out.edge == (i == 5 ? PS_EDGE_TOP : PS_EDGE_LEFT));
    }
    printf("PASS accel tick boundaries: exact dwell at submillisecond phase and fresh dwell after counter wrap\n");
}

static void test_accel_wake_sample_time(void)
{
    SsConfig cfg;
    ss_defaults(&cfg);
    cfg.accel_sample_time = 1;
    const float left[3] = {0, 9.81f, 0};
    const float top[3] = {9.81f, 0, 0};
    const HubEvent portrait = sensor_event(left, 3, 3, 1);
    const HubEvent landscape = sensor_event(top, 3, 3, 1);
    const uint64_t starts[] = {1100, 4000000, 40};  // continuous, jump forward, and wrap/reset
    for (unsigned i = 0; i < sizeof starts / sizeof starts[0]; ++i) {
        fresh(&cfg);
        bring_up(0);
        conditions(0, 1, 1, 1, 0);
        run(40);
        const uint64_t before[] = {850, 950, 1050};
        for (unsigned k = 0; k < sizeof before / sizeof before[0]; ++k)
            report_at(SS_ACCEL, &kAccel, &portrait, 1, &before[k]);
        CHECK(out.edge == PS_EDGE_NONE);
        ss_sleep(&eng, 1);
        const uint64_t dropped = 1125;
        report_at(SS_ACCEL, &kAccel, &portrait, 1, &dropped);
        CHECK(out.edge == PS_EDGE_NONE && eng.ch[SS_ACCEL].dropped == 1);
        if (i != 0) run(40);                // complete the disable on the real suspend path
        clock_ms += 10000;                  // AP receive time never counts towards SSC dwell
        ss_sleep(&eng, 0);
        if (i != 0) run(40);
        CHECK(hub[SS_ACCEL].enables == (i == 0 ? 1u : 2u));
        const uint64_t after[] = {starts[i], starts[i] + 100, starts[i] + 200, starts[i] + 249, starts[i] + 250};
        for (unsigned k = 0; k < sizeof after / sizeof after[0]; ++k) {
            report_at(SS_ACCEL, &kAccel, &portrait, 1, &after[k]);
            CHECK(out.edge == (k == 4 ? PS_EDGE_LEFT : PS_EDGE_NONE));
        }
        conditions(0, 1, 1, 1, 1);            // accepted edge also expires when the cover briefly closes the gate
        CHECK(out.edge == PS_EDGE_NONE);
        conditions(0, 1, 1, 1, 0);
        for (unsigned k = 0; k < sizeof after / sizeof after[0]; ++k) {
            const uint64_t ticks_ms = after[k] + 350;
            report_at(SS_ACCEL, &kAccel, &portrait, 1, &ticks_ms);
            CHECK(out.edge == (k == 4 ? PS_EDGE_LEFT : PS_EDGE_NONE));
        }
        const uint64_t stale = starts[i] + 200;
        report_at(SS_ACCEL, &kAccel, &landscape, 1, &stale);
        CHECK(out.edge == PS_EDGE_LEFT && clean() == 0);
        const HubEvent error = error_event(3);
        report(SS_ACCEL, &kAccel, &error, 1);
        CHECK(out.edge == PS_EDGE_NONE && eng.last_accel_ticks == 0);
    }
    printf("PASS accel wake sample time: quick and full sleep, QTimer jump/reset, fresh dwell, same pose after cover bounce\n");
}

static void test_accel_ten_sleep_cycles(void)
{
    SsConfig cfg;
    ss_defaults(&cfg);
    cfg.accel_sample_time = 1;
    fresh(&cfg);
    bring_up(0);
    conditions(0, 1, 1, 1, 0);
    const HubEvent portrait = sensor_event((float[]){0, 9.81f, 0}, 3, 3, 1);
    uint64_t first_ms = 1000;
    for (unsigned session = 1; session <= 11; ++session) {
        run(40);
        CHECK(eng.accel.sessions == session && hub[SS_ACCEL].enables == session);
        CHECK(accel_requests_logged == 2 * session - 1);
        char marker[112];
        snprintf(marker, sizeof marker, "action=enable msg=513 session=%u ", session);
        CHECK(strstr(accel_request, marker));

        // The QTimer values are independent of the simulated AP receive clock.
        const uint64_t sample_ms[] = {first_ms, first_ms + 100, first_ms + 200, first_ms + 249, first_ms + 250};
        for (unsigned i = 0; i < sizeof sample_ms / sizeof sample_ms[0]; ++i) {
            report_at(SS_ACCEL, &kAccel, &portrait, 1, &sample_ms[i]);
            CHECK(out.edge == (i == 4 ? PS_EDGE_LEFT : PS_EDGE_NONE));
        }
        CHECK(accel_first_samples == session);
        snprintf(marker, sizeof marker, "session=%u event=1025 qtimer=0x%llx", session, (unsigned long long)(first_ms * 19200));
        CHECK(strstr(accel_first_sample, marker));
        char status[320];
        ss_status(&eng, SS_ACCEL, status, sizeof status);
        snprintf(marker, sizeof marker, "qtimer=0x%llx sessions=%u ", (unsigned long long)(sample_ms[4] * 19200), session);
        CHECK(strstr(status, marker));
        if (session == 11) break;

        const uint64_t seq = out.seq;
        ss_sleep(&eng, 1);
        CHECK(out.edge == PS_EDGE_NONE && out.seq == seq + 1);
        snprintf(marker, sizeof marker, "accel: edge none seq=%llu", (unsigned long long)out.seq);
        CHECK(strstr(last_trace, marker));
        report_at(SS_ACCEL, &kAccel, &portrait, 1, &sample_ms[4]);
        CHECK(out.edge == PS_EDGE_NONE && eng.ch[SS_ACCEL].dropped == session);
        run(40);
        CHECK(ss_idle(&eng) && !hub[SS_ACCEL].enabled && hub[SS_ACCEL].disables == session);
        CHECK(accel_requests_logged == 2 * session);
        snprintf(marker, sizeof marker, "action=disable msg=10 session=%u ", session);
        CHECK(strstr(accel_request, marker));

        first_ms = session % 3 == 1 ? sample_ms[4] + 100 : session % 3 == 2 ? sample_ms[4] + 4000000 : 40;
        ss_sleep(&eng, 0);
        CHECK(out.edge == PS_EDGE_NONE && eng.last_accel_ticks == 0);
    }
    CHECK(out.seq == 21 && clean() == 0 && results_bad == 0 && closes[SS_ACCEL] == 0);
    CHECK(eng.ch[SS_ACCEL].requests == 21 && eng.ch[SS_ACCEL].responses == 21 && eng.ch[SS_ACCEL].samples == 55);
    CHECK(eng.ch[SS_ACCEL].log.budget_ms < SS_LOG_REFILL_MS);
    puts("PASS ten sleep cycles: each request and first QTimer logged, fresh edge after continuity, jumps and resets");
}

// ---------------------------------------------------------------- guard and strikes
static void test_accel_cover_acquisition(void)
{
    SsConfig cfg;
    ss_defaults(&cfg);
    fresh(&cfg);
    bring_up(0);
    conditions(0, 1, 1, 1, 1);
    run(600);
    CHECK(hub[SS_ACCEL].requests == 0);         // production cover gate remains the default
    cond.accel_with_cover = 1;
    ss_conditions(&eng, &cond);
    allow = 0;
    run(600);
    CHECK(hub[SS_ACCEL].requests == 0);         // diagnostic acquisition still requires a guard token
    allow = 1;
    hold_pose(0, 9.81f, 0, 600);
    CHECK(cond.attached == 1 && eng.cond.attached == 1 && eng.ch[SS_ACCEL].samples > 0);
    CHECK(hub[SS_ACCEL].enables == 1 && hub[SS_ACCEL].rate_bits == fb(10.0f) && out.edge == PS_EDGE_LEFT);
    ss_sleep(&eng, 1);
    run(200);
    CHECK(!hub[SS_ACCEL].enabled && out.edge == PS_EDGE_NONE && ss_idle(&eng));
    ss_sleep(&eng, 0);
    run(600);
    CHECK(hub[SS_ACCEL].enabled && out.edge == PS_EDGE_LEFT);
    cond.display = 0;
    ss_conditions(&eng, &cond);
    run(200);
    CHECK(!hub[SS_ACCEL].enabled && out.edge == PS_EDGE_NONE);
    cond.display = 1; cond.accel_consumer = 0;
    ss_conditions(&eng, &cond);
    run(600);
    CHECK(!hub[SS_ACCEL].enabled);
    cond.accel_consumer = 1;
    ss_conditions(&eng, &cond);
    run(600);
    CHECK(hub[SS_ACCEL].enabled);
    cond.accel_with_cover = 0;
    ss_conditions(&eng, &cond);
    run(200);
    CHECK(!hub[SS_ACCEL].enabled && out.edge == PS_EDGE_NONE);
    cond.accel_with_cover = 1;
    ss_conditions(&eng, &cond);
    run(600);
    ss_off(&eng);
    const uint32_t sent = hub[SS_ACCEL].requests, samples = eng.ch[SS_ACCEL].samples;
    run(600);
    CHECK(hub[SS_ACCEL].requests == sent && eng.ch[SS_ACCEL].samples == samples && out.edge == PS_EDGE_NONE);
    CHECK(clean() == 0 && results_bad == 0 && hub[SS_LIGHT].requests == 0);
    printf("PASS attached-cover bench acquisition: real cover retained, 513/1025/edge, default cover gate, guard, sleep, display, consumer and strike\n");
}

static void test_guard(void)
{
    SsConfig cfg;
    ss_defaults(&cfg);
    fresh(&cfg);
    bring_up(0);
    allow = 0;                                   // the guard says wait (settling, quiet, backoff): nothing goes
    conditions(1, 1, 1, 1, 0);
    run(5000);
    CHECK(hub[0].requests == 0 && hub[1].requests == 0 && ss_deadline(&eng) == clock_ms + 250);
    allow = 1;
    run(100);
    CHECK(hub[0].enables == 1 && hub[1].enables == 1 && tokens_taken == 2 && results_ok == 2);
    // the port refuses a request (PianoPower's queue full): a failure for the guard, asked again later
    conditions(1, 0, 1, 1, 0);
    port_refuse[SS_ACCEL] = 1;
    ss_tick(&eng);
    CHECK(results_bad == 1 && eng.ch[SS_ACCEL].refused_port == 1 && eng.accel.state == PAS_ON);
    port_refuse[SS_ACCEL] = 0;
    run(100);
    CHECK(!hub[SS_ACCEL].enabled && results_bad == 1);
    // the hub refuses the enable: told to the guard, the stream backs off and tries again
    hub[SS_ACCEL].refuse = 1;
    conditions(1, 1, 1, 1, 0);
    run(100);
    CHECK(results_bad == 2 && eng.accel.state == PAS_OFF && eng.accel.retry_at > clock_ms);
    hub[SS_ACCEL].refuse = 0;
    run(1500);
    CHECK(hub[SS_ACCEL].enabled && eng.accel.state == PAS_ON);
    // no answer: after 2 s a failure, the hub's state unknown: a disable first, then an enable
    conditions(1, 0, 1, 1, 0);
    hub[SS_ACCEL].mute = 1;
    run(2100);
    CHECK(results_bad == 3 && eng.ch[SS_ACCEL].timeouts == 1 && eng.accel.dirty);
    hub[SS_ACCEL].mute = 0;
    run(1200);
    CHECK(!eng.accel.dirty && eng.accel.state == PAS_OFF && !hub[SS_ACCEL].enabled);
    // an error event after the enable's answer: a failure, a disable first (after the backoff), then a fresh enable that streams
    hub[SS_LIGHT].error_after = 1;
    conditions(0, 0, 1, 1, 0);
    run(200);
    conditions(1, 0, 1, 1, 0);
    const uint32_t bad = results_bad, enables = hub[SS_LIGHT].enables;
    run(100);
    CHECK(results_bad == bad + 1 && eng.ch[SS_LIGHT].errors == 1 && eng.light.stream.dirty);
    run(1200);
    CHECK(hub[SS_LIGHT].enables == enables + 2 && hub[SS_LIGHT].enabled && eng.light.stream.state == PAS_ON && !eng.light.stream.dirty);
    CHECK(clean() == 0);
    // the hub refuses every enable: the stream fails for the boot; the light's consumer told to leave automatic mode once
    hub[SS_LIGHT].refuse = 1;
    ss_service(&eng, SS_LIGHT, 1, 2);            // a restart of the service: a fresh client, which the hub now refuses
    hub[SS_LIGHT].enabled = 0;
    run(70000);
    CHECK(eng.light.stream.state == PAS_FAILED && leaves == 1 && hub[SS_LIGHT].enables == enables + 2 + 6);
    run(70000);
    CHECK(hub[SS_LIGHT].enables == enables + 8 && leaves == 1);
    ss_service(&eng, SS_LIGHT, 1, 3);
    conditions(0, 0, 0, 0, 0);
    conditions(1, 0, 1, 1, 0);
    run(1000);
    CHECK(eng.light.stream.state == PAS_FAILED && out.light_fault && !out.light_valid && leaves == 1);
    // a strike: nothing more is sent, packets are ignored, the outputs at rest; the ports that carried a request are closed when the
    // glue says the DSP may still be told
    fresh(&cfg);
    bring_up(0);
    conditions(1, 1, 1, 1, 0);
    hold_pose(0, 9.81f, 0, 600);
    CHECK(out.edge == PS_EDGE_LEFT && out.target == 370 && hub[0].enabled && hub[1].enabled);
    const uint32_t sent = hub[0].requests + hub[1].requests, s0 = out.seq;
    ss_off(&eng);
    CHECK(out.edge == PS_EDGE_NONE && leaves == 1 && out.seq == s0 + 2 && !out.light_valid && out.light_fault);
    run(10000);
    set_lux(5000.0f);
    conditions(1, 1, 0, 1, 1);
    run(1000);
    CHECK(hub[0].requests + hub[1].requests == sent && out.seq == s0 + 2 && out.target == 370 && ss_deadline(&eng) == 0 && ss_idle(&eng));
    CHECK(eng.ch[SS_LIGHT].ignored > 0 && eng.ch[SS_ACCEL].ignored > 0);
    ss_close_all(&eng);
    CHECK(closes[SS_LIGHT] == 1 && closes[SS_ACCEL] == 1);
    ss_close_all(&eng);
    CHECK(closes[SS_LIGHT] == 1);
    // ... a stream that never sent anything keeps its port (nothing to forget at the hub); no target given: nobody to tell
    fresh(&cfg);
    bring_up(0);
    conditions(0, 1, 1, 1, 0);
    run(200);
    ss_off(&eng);
    ss_close_all(&eng);
    CHECK(closes[SS_LIGHT] == 0 && closes[SS_ACCEL] == 1 && leaves == 0);
    // ... and through the real guard: its tokens pace the requests (8 at once, then 4 per second)
    SgGuard g;
    sg_init(&g, NULL);
    SgDsp d = {1, 0, 0, SG_CHARGER_UP, 1, 1, NULL};
    sg_observe(&g, &d, 0);
    CHECK(sg_observe(&g, &d, g.cfg.settle_ms) == SG_RUN);
    unsigned granted = 0;
    for (unsigned k = 0; k < 40; ++k) granted += (unsigned)sg_may_request(&g, g.cfg.settle_ms);
    CHECK(granted == g.cfg.bucket);
    printf("PASS guard: no token no request, port and hub refusals, missing answers and error events told to the guard, failed for the "
           "boot with one leave, a strike: nothing more, outputs at rest, ports closed\n");
}

// ---------------------------------------------------------------- sleep
static void test_sleep(void)
{
    SsConfig cfg;
    ss_defaults(&cfg);
    fresh(&cfg);
    bring_up(0);
    conditions(1, 1, 1, 1, 0);
    hold_pose(9.81f, 0, 0, 600);
    CHECK(hub[0].enabled && hub[1].enabled && !ss_idle(&eng));
    // the system goes to sleep: both disabled, idle before the glue's wait ends; nothing closed
    ss_sleep(&eng, 1);
    run(100);
    CHECK(ss_idle(&eng) && !hub[0].enabled && !hub[1].enabled && out.edge == PS_EDGE_NONE);
    ss_force_off(&eng);
    CHECK(closes[0] == 0 && closes[1] == 0);
    conditions(1, 1, 1, 1, 0);                   // the conditions as before, still asleep: nothing
    run(1000);
    CHECK(!hub[0].enabled && !hub[1].enabled);
    ss_sleep(&eng, 0);                           // the wake: fresh sessions, the room's level at once
    hub_lux = 50.0f;
    run(100);
    CHECK(hub[0].enabled && hub[1].enabled && out.target == (int32_t)ps_als_curve_permille(50) && clean() == 0);
    // a hub that does not answer the disables: the wait ends, the ports are closed (the hub forgets the clients), new ones after the wake
    hub[0].mute = hub[1].mute = 1;
    ss_sleep(&eng, 1);
    run(800);
    CHECK(!ss_idle(&eng));
    ss_force_off(&eng);
    CHECK(closes[0] == 1 && closes[1] == 1 && !eng.ch[0].open && !eng.ch[1].open && ss_idle(&eng));
    hub[0].mute = hub[1].mute = 0;
    hub[0].enabled = hub[1].enabled = 0;         // the hub dropped the gone clients' requests
    hub[0].pending = hub[1].pending = 0;
    ss_sleep(&eng, 0);
    run(1000);
    CHECK(hub[0].enables == 2 && hub[1].enables == 2);   // nothing on a closed port
    for (int i = 0; i < SS_STREAMS; ++i) {       // the glue opens new ports
        ss_port_opened(&eng, i);
        ss_service(&eng, i, 1, 1);
    }
    run(700);
    CHECK(hub[0].enabled && hub[1].enabled && out.edge == PS_EDGE_TOP && clean() == 0);
    printf("PASS sleep: disables before the sleep, idle in time; unanswered: ports closed, fresh clients after the wake\n");
}

// ---------------------------------------------------------------- service, the level-3 list end to end
static ScClient list;
static uint8_t list_req[300];
static uint32_t list_req_length, list_sent;
static uint64_t list_now(void *c) {(void)c; return clock_ms;}
static int list_send(void *c, const uint8_t *d, uint32_t n) {(void)c; memcpy(list_req, d, n); list_req_length = n; list_sent++; return 0;}
static int list_may(void *c) {(void)c; return 1;}
static void list_result(void *c, int ok) {(void)c; (void)ok;}
static void list_trace(void *c, const char *l) {(void)c; (void)l;}
static void list_changed(void *c) {(void)c;}

static void list_report(const SscSuid *suid, uint32_t msg_id, const uint8_t *payload, uint32_t length)
{
    HubEvent ev = {msg_id, {0}, length};
    CHECK(length <= sizeof ev.payload);
    memcpy(ev.payload, payload, length);
    uint8_t body[400], ind[500];
    SpbOut o;
    spb_out(&o, body, sizeof body);
    uint32_t mark = spb_open(&o, 1);
    spb_put_fixed64(&o, 1, suid->low);
    spb_put_fixed64(&o, 2, suid->high);
    spb_close(&o, mark);
    mark = spb_open(&o, 2);
    spb_put_fixed32(&o, 1, ev.msg_id);
    spb_put_fixed64(&o, 2, 1);
    spb_put_bytes(&o, 3, ev.payload, ev.length);
    spb_close(&o, mark);
    const uint32_t b = spb_done(&o);
    uint32_t n = 0;
    const uint32_t tlvs = 11 + 5 + b;
    ind[n++] = SSC_QMI_INDICATION; ind[n++] = 0; ind[n++] = 0; ind[n++] = 0x21; ind[n++] = 0;
    ind[n++] = (uint8_t)tlvs; ind[n++] = (uint8_t)(tlvs >> 8);
    ind[n++] = 0x01; ind[n++] = 8; ind[n++] = 0; wr64(ind + n, 0x42); n += 8;
    ind[n++] = 0x02; wr16(ind + n, b + 2); n += 2; wr16(ind + n, b); n += 2;
    memcpy(ind + n, body, b);
    n += b;
    sc_receive(&list, ind, n);
}

// The list port's hub: every lookup and attribute request answered (light on change, accel streaming with its rates).
static void list_serve(void)
{
    for (unsigned r = 0; r < 100 && !sc_settled(&list); ++r) {
        const uint32_t before = list_sent;
        sc_tick(&list);
        if (list_sent == before) {clock_ms += 250; continue;}
        const Req q = parse_req(list_req, list_req_length);
        CHECK(q.delivery == SSC_DELIVERY_WAKEUP);
        uint8_t resp[32];
        uint32_t n = 0;
        resp[n++] = SSC_QMI_RESPONSE; resp[n++] = (uint8_t)q.txn; resp[n++] = (uint8_t)(q.txn >> 8); resp[n++] = 0x20; resp[n++] = 0;
        resp[n++] = 7; resp[n++] = 0;
        resp[n++] = 0x02; resp[n++] = 4; resp[n++] = 0; resp[n++] = 0; resp[n++] = 0; resp[n++] = 0; resp[n++] = 0;
        sc_receive(&list, resp, n);
        uint8_t p[300];
        SpbOut o;
        spb_out(&o, p, sizeof p);
        if (q.msg_id == SSC_MSG_SUID_REQ) {
            // which type: the request's payload names it (as SensorsClient.c asks: registry, accel, gyro, mag, ambient_light,
            // proximity, amd)
            const char *type = q.lookup_type;
            CHECK(ssc_suid_equal(&q.suid, &ssc_suid_lookup) && !strcmp(type, sc_type_name[list.pending_type]));
            spb_put_string(&o, 1, type);
            const SscSuid *s = !strcmp(type, "accel") ? &kAccel : !strcmp(type, "ambient_light") ? &kLight
                             : !strcmp(type, "gyro") ? &kGyro : !strcmp(type, "amd") ? &kAmd
                             : !strcmp(type, "mag") ? &kMag : !strcmp(type, "proximity") ? &kProx : NULL;
            if (s) {
                const uint32_t m = spb_open(&o, 2);
                spb_put_fixed64(&o, 1, s->low);
                spb_put_fixed64(&o, 2, s->high);
                spb_close(&o, m);
            }
            list_report(&ssc_suid_lookup, SSC_MSG_SUID_EVENT, p, spb_done(&o));
        } else {
            const int streaming = ssc_suid_equal(&q.suid, &kAccel) || ssc_suid_equal(&q.suid, &kMag) || ssc_suid_equal(&q.suid, &kGyro);
            uint32_t a = spb_open(&o, 1);                 // stream type: 0 streaming, 1 on change (sfixed64)
            spb_put_varint(&o, 1, SSC_ATTR_STREAM_TYPE);
            uint32_t v = spb_open(&o, 2), one = spb_open(&o, 1);
            spb_put_fixed64(&o, 4, streaming ? SSC_STREAM_STREAMING : SSC_STREAM_ON_CHANGE);
            spb_close(&o, one);
            spb_close(&o, v);
            spb_close(&o, a);
            a = spb_open(&o, 1);                          // rates: 26, 12.5, 52 Hz (the lowest is not the first)
            spb_put_varint(&o, 1, SSC_ATTR_RATES);
            v = spb_open(&o, 2);
            const float rates[] = {26.0f, 12.5f, 52.0f};
            for (unsigned k = 0; k < 3; ++k) {
                one = spb_open(&o, 1);
                spb_put_fixed32(&o, 3, fb(rates[k]));
                spb_close(&o, one);
            }
            spb_close(&o, v);
            spb_close(&o, a);
            list_report(&q.suid, SSC_MSG_ATTR_EVENT, p, spb_done(&o));
        }
        clock_ms += 10;
    }
}

static void test_service(void)
{
    SsConfig cfg;
    ss_defaults(&cfg);
    fresh(&cfg);
    // the level-3 list finds both sensors; the streams take them only once their attributes are read
    static const ScOps lops = {NULL, list_now, list_send, list_may, list_result, list_trace, list_changed};
    sc_init(&list, &lops);
    sc_service(&list, 1, 1);
    ss_port_opened(&eng, SS_LIGHT);
    ss_port_opened(&eng, SS_ACCEL);
    ss_service(&eng, SS_LIGHT, 1, 1);
    ss_service(&eng, SS_ACCEL, 1, 1);
    conditions(1, 1, 1, 1, 0);
    ss_from_list(&eng, &list);
    run(1000);
    CHECK(hub[0].requests == 0 && hub[1].requests == 0);
    list_serve();
    CHECK(sc_settled(&list) && list.sensor[SC_ACCEL].attrs.stream_type == 0 && list.sensor[SC_LIGHT].attrs.stream_type == 1);
    ss_from_list(&eng, &list);
    CHECK(eng.ch[SS_LIGHT].found && eng.ch[SS_LIGHT].on_change && eng.ch[SS_ACCEL].found && eng.ch[SS_ACCEL].rate_bits == fb(10.0f));
    run(700);
    CHECK(hub[0].enabled && hub[1].enabled && out.target == 370 && out.edge == PS_EDGE_TOP);
    ss_from_list(&eng, &list);                   // the same list again: nothing changes
    run(100);
    CHECK(hub[0].enables == 1 && hub[1].enables == 1);
    // the service moves (a new generation: the hub forgot everything): fresh enables
    hub[0].enabled = hub[1].enabled = 0;
    ss_service(&eng, SS_LIGHT, 1, 2);
    ss_service(&eng, SS_ACCEL, 1, 2);
    CHECK(out.edge == PS_EDGE_NONE);
    run(700);
    CHECK(hub[0].enables == 2 && hub[1].enables == 2 && hub[0].disables == 0 && out.edge == PS_EDGE_TOP && clean() == 0);
    // the service goes: nothing is sent, the edge none; it comes back: fresh
    ss_service(&eng, SS_ACCEL, 0, 3);
    hub[1].enabled = 0;
    run(1000);
    CHECK(hub[1].requests == 2 && out.edge == PS_EDGE_NONE);
    ss_service(&eng, SS_ACCEL, 1, 4);
    run(700);
    CHECK(hub[1].enables == 3 && out.edge == PS_EDGE_TOP);
    // a new default sensor while streaming: the old client's port is closed (its request goes with it), a new port starts clean
    const SscSuid other = {0x99, 0x98};
    ss_sensor(&eng, SS_ACCEL, 1, &other, SSC_STREAM_STREAMING, 0);
    CHECK(closes[SS_ACCEL] == 1 && !eng.ch[SS_ACCEL].open);
    hub[1].enabled = 0;
    hub[1].suid = other;
    ss_port_opened(&eng, SS_ACCEL);
    ss_service(&eng, SS_ACCEL, 1, 5);
    run(100);
    CHECK(hub[1].enables == 4 && ssc_suid_equal(&eng.ch[SS_ACCEL].suid, &other));
    // malformed and stray input is counted, never trusted
    static const uint8_t junk[] = {4, 1, 0, 0x21, 0, 3, 0, 0x02, 9, 0};
    const uint32_t m0 = eng.ch[SS_ACCEL].malformed, u0 = eng.ch[SS_ACCEL].unexpected;
    ss_receive(&eng, SS_ACCEL, junk, sizeof junk);
    ss_receive(&eng, SS_ACCEL, junk, 3);
    respond(SS_ACCEL, 0x7777, 1);                // an answer to no request of ours
    const HubEvent ev = sensor_event(pose, 2, 3, 0);
    report(SS_ACCEL, &other, &ev, 1);            // two floats: not an acceleration
    report(SS_ACCEL, &kLight, &ev, 1);           // another sensor's report on this client
    CHECK(eng.ch[SS_ACCEL].malformed >= m0 + 3 && eng.ch[SS_ACCEL].unexpected >= u0 + 2);
    ss_receive(&eng, 7, junk, sizeof junk);      // no such stream
    // an unavailable sensor (attributes: available false) is not taken: its stream restarts without a sensor (nothing is sent, its
    // port stays); the list's accel, kAccel again, replaces "other" while it streams: that client's port is closed as above
    list.sensor[SC_LIGHT].attrs.available = 0;
    const uint32_t light_sent = hub[SS_LIGHT].requests;
    ss_from_list(&eng, &list);
    run(1000);
    CHECK(!eng.ch[SS_LIGHT].found && closes[SS_LIGHT] == 0 && closes[SS_ACCEL] == 2 && hub[SS_LIGHT].requests == light_sent);
    printf("PASS service: the level-3 list feeding both streams, generations, the service gone and back, a new default sensor, an "
           "unavailable one, junk\n");
}

static HubEvent proximity_event(unsigned near, uint32_t adc, unsigned status)
{
    HubEvent ev = {SSC_MSG_PROXIMITY_EVENT, {0}, 0};
    SpbOut o;
    spb_out(&o, ev.payload, sizeof ev.payload);
    spb_put_varint(&o, 1, near);
    spb_put_varint(&o, 2, adc);
    spb_put_varint(&o, 3, status);
    ev.length = spb_done(&o);
    return ev;
}

static void extra_open(int stream, const SscSuid *suid, uint32_t generation)
{
    hub[stream].suid = *suid;
    ss_port_opened(&eng, stream);
    ss_service(&eng, stream, 1, generation);
}

static void test_extra_streams(void)
{
    const float field[] = {-30.0f, 30.0f, -50.0f};
    const HubEvent magnetic = sensor_event(field, 3, SX_HIGH, 1), near = proximity_event(1, 933, SX_HIGH);
    static const ScOps lops = {NULL, list_now, list_send, list_may, list_result, list_trace, list_changed};
    SsConfig cfg;
    ss_defaults(&cfg);
    CHECK(cfg.extra == 0);
    for (int opt = 0; opt <= 2; ++opt) {
        cfg.extra = opt;
        fresh(&cfg);
        sc_init(&list, &lops);
        sc_service(&list, 1, 1);
        list_serve();
        CHECK(sc_settled(&list) && ssc_suid_equal(&list.sensor[SC_MAG].suid, &kMag) &&
              ssc_suid_equal(&list.sensor[SC_PROX].suid, &kProx));
        CHECK(list.sensor[SC_MAG].attr == SC_ATTR_READ && list.sensor[SC_PROX].attr == SC_ATTR_READ);

        extra_open(SS_MAG, &kMag, 1);
        extra_open(SS_PROX, &kProx, 1);
        bring_up(0);
        conditions(1, 1, 1, 1, 0);
        ss_from_list(&eng, &list);
        if (opt == 1) {
            // A default alias must never put an optional subscription on the ALS SUID.
            list.sensor[SC_MAG].suid = kLight;
            ss_from_list(&eng, &list);
            CHECK(!eng.ch[SS_MAG].found && eng.ch[SS_PROX].found);
            list.sensor[SC_MAG].suid = kMag;
            ss_from_list(&eng, &list);
        }
        allow_extra = 0;
        run(600);
        CHECK(hub[SS_MAG].requests == 0 && hub[SS_PROX].requests == 0 && tokens_taken == 2 && results_ok == 2);
        CHECK(out.lux == 300 && out.target == 370 && out.edge == PS_EDGE_TOP);
        allow_extra = 1;
        ss_tick(&eng);
        if (opt != 1) {
            report(SS_MAG, &kMag, &magnetic, 1);
            report(SS_PROX, &kProx, &near, 1);
            CHECK(!ss_enabled(&eng, SS_MAG) && !ss_enabled(&eng, SS_PROX));
            CHECK(!eng.ch[SS_MAG].open && !eng.ch[SS_PROX].open && !eng.ch[SS_MAG].reports && !eng.ch[SS_PROX].reports);
            CHECK(!ss_extra_sample(&eng, SS_MAG) && !ss_extra_sample(&eng, SS_PROX));
            CHECK(!hub[SS_MAG].requests && !hub[SS_PROX].requests);
            continue;
        }
        const SsOutputs base = out;
        const Req mag = parse_req(last_req[SS_MAG], last_req_length[SS_MAG]);
        const Req prox = parse_req(last_req[SS_PROX], last_req_length[SS_PROX]);
        CHECK(mag.msg_id == SSC_MSG_SENSOR_CONFIG && mag.rate_bits == fb(12.5f) && ssc_suid_equal(&mag.suid, &kMag));
        CHECK(prox.msg_id == SSC_MSG_ON_CHANGE_CONFIG && !prox.has_payload && ssc_suid_equal(&prox.suid, &kProx));
        CHECK(!mag.has_batching && !prox.has_batching);

        report(SS_MAG, &kMag, &magnetic, 1);       // the first indication can lead the response
        report(SS_PROX, &kProx, &near, 1);
        CHECK(!ss_extra_sample(&eng, SS_MAG) && !ss_extra_sample(&eng, SS_PROX));
        hub[SS_MAG].pending = hub[SS_PROX].pending = 0;
        respond(SS_MAG, mag.txn, 1);
        respond(SS_PROX, prox.txn, 1);
        const SsExtra *m = ss_extra_sample(&eng, SS_MAG), *p = ss_extra_sample(&eng, SS_PROX);
        CHECK(m && m->sample.status == SX_HIGH && m->sample.usable && m->sample.q16[0] == -30 * 65536 &&
              m->sample.q16[2] == -50 * 65536 && m->heading_mdeg == 45000);
        CHECK(p && p->sample.status == SX_HIGH && p->sample.near && p->sample.raw_adc == 933);

        // Truncation at every QMI byte and malformed protobuf within a complete QMI frame.
        for (int i = SS_MAG; i <= SS_PROX; ++i) {
            const SscSuid *suid = i == SS_MAG ? &kMag : &kProx;
            const HubEvent good = i == SS_MAG ? magnetic : near;
            const uint64_t times[] = {clock_ms + 1, clock_ms + 2}, no_time[] = {0};
            uint8_t frame[800];
            uint32_t n = build_report(frame, hub[i].client, suid, &good, 1, times, 19200);
            const uint32_t bad = eng.ch[i].malformed, samples_before = eng.ch[i].samples;
            for (uint32_t cut = 0; cut < n; ++cut) deliver(i, frame, cut);
            CHECK(eng.ch[i].malformed == bad + n);
            // Keep the QMI lengths consistent while cutting the final protobuf event short.
            const uint32_t event_tlv = SSC_QMI_HEADER + 11;   // after the client-ID TLV
            const uint32_t protobuf = event_tlv + 5;
            wr16(frame + 5, n - 1 - SSC_QMI_HEADER);
            wr16(frame + event_tlv + 1, n - 1 - event_tlv - 3);
            wr16(frame + event_tlv + 3, n - 1 - protobuf);
            deliver(i, frame, n - 1);
            HubEvent batch[] = {good, good};
            batch[1].payload[batch[1].length++] = 0x80;     // unterminated tag in the payload
            report_at(i, suid, batch, 2, times);
            report_at(i, suid, &good, 1, no_time);
            CHECK(eng.ch[i].malformed == bad + n + 3 && eng.ch[i].samples == samples_before);
            n = build_report(frame, hub[i].client + 1, suid, &good, 1, times, 19200);
            deliver(i, frame, n);
            report_at(i, &kLight, &good, 1, times);
            report(i, suid, &good, 1);                     // same timestamp or older
            CHECK(eng.ch[i].unexpected == 2 && eng.ch[i].dropped == 1 && eng.ch[i].samples == samples_before);
            HubEvent calibration = {SSC_MSG_CAL_EVENT, {0xff}, 1};
            report_at(i, suid, &calibration, 1, times);    // coefficients have no publication path
            CHECK(eng.ch[i].other == 1 && eng.ch[i].samples == samples_before);
        }

        for (unsigned status = SX_UNRELIABLE; status <= SX_HIGH; ++status) {
            ++clock_ms;
            const HubEvent mag_status = sensor_event(field, 3, (int)status, 0);
            const HubEvent far = proximity_event(0, UINT32_MAX, status);
            report(SS_MAG, &kMag, &mag_status, 1);
            report(SS_PROX, &kProx, &far, 1);
            m = ss_extra_sample(&eng, SS_MAG); p = ss_extra_sample(&eng, SS_PROX);
            CHECK(m && m->sample.status == status && m->sample.usable == (status != 0) &&
                  m->heading_mdeg == (status ? 45000 : -1));
            CHECK(p && p->sample.status == status && p->sample.usable == (status != 0) && !p->sample.near &&
                  p->sample.raw_adc == UINT32_MAX);
        }
        CHECK(eng.ch[SS_MAG].unreliable == 1 && eng.ch[SS_PROX].unreliable == 1);

        ss_service(&eng, SS_PROX, 1, 2);
        CHECK(!ss_extra_sample(&eng, SS_PROX) && ss_extra_sample(&eng, SS_MAG));
        clock_ms += 250;
        ss_tick(&eng);
        CHECK(hub[SS_PROX].enables == 2);
        hub[SS_PROX].pending = 0;
        respond(SS_PROX, hub[SS_PROX].txn, 1);
        const HubEvent error = error_event(1);
        report(SS_MAG, &kMag, &error, 1);
        CHECK(!ss_extra_sample(&eng, SS_MAG) && !results_bad && results_ok == 2 && tokens_taken == 2 && !leaves);
        CHECK(out.seq == base.seq && out.edge == base.edge && out.lux == base.lux && out.target == base.target);

        // Repeated extra transport failures retire only that channel, even after an earlier success.
        port_refuse[SS_MAG] = 1;
        run(2500);
        CHECK(closes[SS_MAG] == 1 && !ss_can_open(&eng, SS_MAG) && ss_can_open(&eng, SS_PROX));
        CHECK(!results_bad && tokens_taken == 2 && out.seq == base.seq && !leaves);

        ss_sleep(&eng, 1);
        CHECK(!ss_extra_sample(&eng, SS_PROX));
        hub[SS_PROX].mute = 1;
        run(100);
        CHECK(ss_idle(&eng) && !closes[SS_PROX]);          // an unresponsive extra cannot hold the base sleep acknowledgement
        ss_force_extra_off(&eng);
        CHECK(closes[SS_PROX] == 1 && !closes[SS_LIGHT] && !closes[SS_ACCEL]);

        // A replacement SUID negotiates from the new attributes and starts a new timestamp session.
        const SscSuid replacement = {51, 52};
        list.sensor[SC_PROX].suid = replacement;
        list.sensor[SC_PROX].attrs.stream_type = SSC_STREAM_STREAMING;
        ss_from_list(&eng, &list);
        ss_sleep(&eng, 0);
        hub[SS_PROX].mute = 0;
        extra_open(SS_PROX, &replacement, 3);
        clock_ms += 250;
        ss_tick(&eng);
        const Req recurrent = parse_req(last_req[SS_PROX], last_req_length[SS_PROX]);
        CHECK(recurrent.msg_id == SSC_MSG_SENSOR_CONFIG && recurrent.rate_bits == fb(12.5f) &&
              ssc_suid_equal(&recurrent.suid, &replacement));
        hub[SS_PROX].pending = 0;
        respond(SS_PROX, recurrent.txn, 1);
        report(SS_PROX, &replacement, &near, 1);
        CHECK(!ss_extra_sample(&eng, SS_PROX));            // event 769 belongs to the on-change mode
        HubEvent reading = near;
        reading.msg_id = SSC_MSG_PROXIMITY_RECURRENT;
        const uint64_t first[] = {1};
        report_at(SS_PROX, &replacement, &reading, 1, first);
        CHECK(ss_extra_sample(&eng, SS_PROX) && ss_extra_sample(&eng, SS_PROX)->sample.timestamp == 19200);
        ss_off(&eng);
        CHECK(!ss_extra_sample(&eng, SS_PROX));
    }
    printf("PASS extra streams: SUID discovery, opt-in, strict reports, status, independent failures and sleep\n");
}

// ---------------------------------------------------------------- amd (raise to wake) and the gyro log
static void amd_bring_up(void)
{
    hub[SS_AMD].suid = kAmd;
    ss_port_opened(&eng, SS_AMD);
    ss_service(&eng, SS_AMD, 1, 1);
    ss_sensor(&eng, SS_AMD, 1, &kAmd, SSC_STREAM_ON_CHANGE, 0);
    run(100);                                              // the hub answers the 514 and reports its state (stationary)
}

static void test_amd_gate_contract(void)
{
    SsConditions c = {0, 0, 0, -1, 0, 0};
    CHECK(ss_amd_wanted(&c) && !ss_amd_blocker(&c));
    c.display = 1;
    CHECK(!ss_amd_wanted(&c) && !strcmp(ss_amd_blocker(&c), "display not off"));
    c.display = -1;                                        // unknown: never armed (no wake on a guess)
    CHECK(!ss_amd_wanted(&c));
    c.display = 0;
    c.attached = 1;
    CHECK(!ss_amd_wanted(&c) && !strcmp(ss_amd_blocker(&c), "cover attached"));
    CHECK(!ss_amd_wanted(NULL));
}

static void test_amd(void)
{
    SsConfig cfg;
    ss_defaults(&cfg);
    CHECK(cfg.amd == 0 && cfg.gyro_log == 0);
    test_amd_gate_contract();

    // the SUID absent (amd=1): no request is made on its port, the rest of the stack unchanged
    cfg.amd = 1;
    fresh(&cfg);
    bring_up(0);
    conditions(0, 0, 0, -1, 0);
    hub[SS_AMD].suid = kAmd;
    ss_port_opened(&eng, SS_AMD);
    ss_service(&eng, SS_AMD, 1, 1);
    ss_sensor(&eng, SS_AMD, 0, NULL, -1, 0);               // the list: no amd sensor
    run(5000);
    CHECK(hub[SS_AMD].requests == 0 && !eng.ch[SS_AMD].found && motions == 0 && out.seq == 0);
    CHECK(hub[SS_LIGHT].enables == 0 && hub[SS_ACCEL].requests == 0);   // the other streams still off (no consumers)

    // armed (the display known off, the cover detached): the enable is 514 on change, wakeup delivery; a moving edge wakes
    fresh(&cfg);
    bring_up(0);
    conditions(0, 0, 0, -1, 0);
    amd_bring_up();
    CHECK(hub[SS_AMD].enables == 1 && hub[SS_AMD].disables == 0 && motions == 0);
    hub_sample(SS_AMD);                                    // the on-change sensor reports its state: stationary
    CHECK(motions == 0 && eng.amd_state == 0 && eng.amd_wakes == 0);
    amd_state = 1.0f;
    hub_sample(SS_AMD);                                    // lifted: moving
    CHECK(motions == 1 && eng.amd_wakes == 1);
    hub_sample(SS_AMD);                                    // still moving (a repeated state): no new edge, no wake
    CHECK(motions == 1);
    amd_state = 0.0f;
    hub_sample(SS_AMD);
    CHECK(motions == 1 && eng.amd_state == 0);
    run(SS_AMD_WAKE_MS - 500);                             // inside the hold-off
    amd_state = 1.0f;
    hub_sample(SS_AMD);
    CHECK(motions == 1);                                   // rate-limited
    run(600);                                              // past 3 s since the wake
    hub_sample(SS_AMD);                                    // the same moving state: still no new edge
    CHECK(motions == 1 && eng.amd_state == 1);
    amd_state = 0.0f;
    hub_sample(SS_AMD);
    amd_state = 1.0f;
    hub_sample(SS_AMD);                                    // a fresh moving edge: wakes
    CHECK(motions == 2 && eng.amd_wakes == 2);
    char line[320];
    ss_status(&eng, SS_AMD, line, sizeof line);
    CHECK(strstr(line, "motion=moving") && strstr(line, "wakes=2") && strstr(line, "on change"));

    // the display comes on: the stream is disabled, a late moving report wakes nobody; the cover attached: not armed at all
    conditions(0, 0, 1, -1, 0);
    run(100);
    CHECK(hub[SS_AMD].disables == 1 && !eng.amd.want);
    hub_sample(SS_AMD);
    CHECK(motions == 2);
    conditions(0, 0, 0, -1, 1);
    run(100);
    CHECK(!eng.amd.want && eng.ch[SS_AMD].why && !strcmp(eng.ch[SS_AMD].why, "cover attached"));
    hub_sample(SS_AMD);
    CHECK(motions == 2);
    conditions(0, 0, 0, -1, 0);                            // detached again: fresh enable
    amd_state = 0.0f;
    run(3000);                                             // the hold-off from the last wake is over
    CHECK(eng.amd.want && hub[SS_AMD].enables == 2);
    amd_state = 1.0f;
    hub_sample(SS_AMD);
    CHECK(motions == 3);

    // a system sleep holds it; the guard's strike ends it (nothing more sent, no wake)
    amd_state = 0.0f;
    ss_sleep(&eng, 1);
    CHECK(!eng.amd.want);
    run(100);                                              // the disable goes out
    CHECK(hub[SS_AMD].disables == 2);
    ss_sleep(&eng, 0);
    CHECK(eng.amd.want);
    run(100);                                              // the fresh enable; the hub reports stationary
    ss_off(&eng);
    hub_sample(SS_AMD);                                    // ignored after the strike
    CHECK(motions == 3 && hub[SS_AMD].disables == 2);
    CHECK(clean() == 0 && results_bad == 0);

    // amd=0 (every argument at its default): the port is refused, no request is ever made, no wake, byte-identical (the bytes
    // suite's light/accel vectors cover the wire unchanged)
    cfg.amd = 0;
    fresh(&cfg);
    bring_up(0);
    conditions(0, 0, 0, -1, 0);
    ss_port_opened(&eng, SS_AMD);
    ss_service(&eng, SS_AMD, 1, 1);
    ss_sensor(&eng, SS_AMD, 1, &kAmd, SSC_STREAM_ON_CHANGE, 0);
    run(5000);
    CHECK(!ss_enabled(&eng, SS_AMD) && !eng.ch[SS_AMD].open && hub[SS_AMD].requests == 0 && motions == 0 && ss_idle(&eng));
    printf("PASS amd: 514 on change armed with the display off and the cover detached, one wake per moving edge (3 s hold-off), "
           "the gates, sleep, the guard, absent SUID and amd=0 inert\n");
}

static void test_gyro_log(void)
{
    // piano-sensors-gyro-log=1: the list's gyro at its lowest advertised rate, one burst of SS_GYRO_LOG_SAMPLES samples, the first
    // sample and the burst logged, then "burst logged": no stream kept for the rest of the boot
    SsConfig cfg;
    ss_defaults(&cfg);
    cfg.gyro_log = 1;
    fresh(&cfg);
    static const ScOps lops = {NULL, list_now, list_send, list_may, list_result, list_trace, list_changed};
    sc_init(&list, &lops);
    sc_service(&list, 1, 1);
    list_serve();
    CHECK(sc_settled(&list) && list.sensor[SC_GYRO].found == 1 && list.sensor[SC_GYRO].attrs.stream_type == SSC_STREAM_STREAMING);
    hub[SS_GYRO].suid = kGyro;
    ss_port_opened(&eng, SS_GYRO);
    ss_service(&eng, SS_GYRO, 1, 1);
    conditions(1, 0, 1, 1, 0);
    bring_up(0);
    ss_from_list(&eng, &list);
    run(100);
    CHECK(eng.ch[SS_GYRO].found && eng.ch[SS_GYRO].rate_bits == fb(12.5f));
    const Req gyro_req = parse_req(last_req[SS_GYRO], last_req_length[SS_GYRO]);
    CHECK(gyro_req.msg_id == SSC_MSG_SENSOR_CONFIG && gyro_req.rate_bits == fb(12.5f) && gyro_req.delivery == SSC_DELIVERY_NO_WAKEUP &&
          ssc_suid_equal(&gyro_req.suid, &kGyro) && !gyro_req.has_batching);
    hub[SS_GYRO].pending = 0;
    respond(SS_GYRO, gyro_req.txn, 1);
    const float spin[] = {0.5f, -0.25f, 1.0f};
    const HubEvent reading = sensor_event(spin, 3, SX_HIGH, 1);
    for (unsigned k = 0; k < SS_GYRO_LOG_SAMPLES; ++k) {
        clock_ms += 80;
        report(SS_GYRO, &kGyro, &reading, 1);
    }
    CHECK(eng.gyro_logged == 1 && eng.gyro_first_logged == 1 && motions == 0);
    CHECK(strstr(last_trace, "burst logged (10 samples)"));
    run(200);
    hub[SS_GYRO].pending = 0;
    respond(SS_GYRO, hub[SS_GYRO].txn, 1);                 // the burst's disable (extras answer their own)
    CHECK(hub[SS_GYRO].disables == 1);
    report(SS_GYRO, &kGyro, &reading, 1);                  // a late sample: kept off, nothing re-enabled
    run(5000);
    CHECK(hub[SS_GYRO].requests == 2 && eng.gyro_logged == 1 && !ss_extra_sample(&eng, SS_GYRO));
    char line[320];
    ss_status(&eng, SS_GYRO, line, sizeof line);
    CHECK(strstr(line, "burst logged"));
    // gyro_log=0 (the default): inert
    cfg.gyro_log = 0;
    fresh(&cfg);
    conditions(1, 0, 1, 1, 0);
    ss_port_opened(&eng, SS_GYRO);
    ss_service(&eng, SS_GYRO, 1, 1);
    run(5000);
    CHECK(!ss_enabled(&eng, SS_GYRO) && !eng.ch[SS_GYRO].open && hub[SS_GYRO].requests == 0);
    CHECK(clean() == 0 && results_bad == 0);
    printf("PASS gyro log: one burst of %u samples at the lowest rate, the first sample and the burst logged, the stream off for "
           "the boot, gyro_log=0 inert\n", (unsigned)SS_GYRO_LOG_SAMPLES);
}

// ---------------------------------------------------------------- the log's limiter
static void test_log(void)
{
    SsConfig cfg;
    ss_defaults(&cfg);
    fresh(&cfg);
    bring_up(0);
    conditions(1, 0, 1, 1, 0);
    run(100);
    trace_lines = 0;
    for (unsigned k = 0; k < 40; ++k) {          // 40 quick display off/on cycles: 160 transitions and first samples in 40 s
        conditions(1, 0, 0, 1, 0);
        run(500);
        conditions(1, 0, 1, 1, 0);
        run(500);
    }
    CHECK(trace_lines >= 1 && trace_lines <= SS_LOG_BURST + 40000 / SS_LOG_REFILL_MS + 1);
    CHECK(strstr(last_trace, "lines left out") || strstr(last_trace, "line left out"));
    run(SS_LOG_BURST * SS_LOG_REFILL_MS);        // the budget refills
    trace_lines = 0;
    conditions(1, 0, 0, 1, 0);
    run(500);
    CHECK(trace_lines >= 1 && strstr(last_trace, "light: off (display off)"));
    char line[300];
    ss_status(&eng, SS_LIGHT, line, sizeof line);
    CHECK(strstr(line, "off (display off)") && strstr(line, "sessions=41") && strstr(line, "samples"));
    printf("PASS log: a burst of %u lines, then one per %u s, the lines left out counted; the status line complete\n", SS_LOG_BURST,
           SS_LOG_REFILL_MS / 1000);
}

int main(int argc, char **argv)
{
    verbose = argc > 1 && !strcmp(argv[1], "-v");
    test_bytes();
    test_inert();
    test_light();
    test_light_cycles();
    test_accel_gate_contract();
    test_accel(0);
    test_accel(1);
    test_accel_sample_time(0);
    test_accel_sample_time(1);
    test_accel_tick_boundaries();
    test_accel_wake_sample_time();
    test_accel_ten_sleep_cycles();
    test_accel_cover_acquisition();
    test_amd();
    test_gyro_log();
    test_guard();
    test_sleep();
    test_service();
    test_extra_streams();
    test_log();
    printf("PASS PianoSensors stream tests: %u checks\n", checks);
    return 0;
}
