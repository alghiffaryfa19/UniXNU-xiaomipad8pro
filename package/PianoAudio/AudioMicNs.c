/* SPDX-License-Identifier: GPL-2.0-or-later */
/* ADSP hardware Fluence on the capture path: see AudioMicNs.h. */
#include "AudioMicNs.h"
#include "AudioSession.h"
#include "PianoGpr.h"

#define PARAM_HEADER 16u
#define PARAM_SG_CONFIG 0x08001001u
#define PARAM_CONTAINER_CONFIG 0x08001000u
#define PARAM_MODULE_LIST 0x08001002u
#define PARAM_MODULE_PROP 0x08001003u
#define PARAM_MODULE_CONN 0x08001004u
#define PROP_SG_PERF 0x0800100Eu
#define PROP_SG_DIRECTION 0x0800100Fu
#define PROP_SG_SCENARIO 0x08001010u
#define PROP_SG_0x1374 0x08001374u         /* unnamed in the public API; the stock device-pp graph data's fourth property */
#define PROP_SG_0x1531 0x08001531u         /* unnamed in the public API; its fifth */
#define PROP_CONT_CAPS 0x08001011u
#define PROP_CONT_POS 0x08001012u
#define PROP_CONT_STACK 0x08001013u
#define PROP_CONT_DOMAIN 0x08001014u
#define PROP_CONT_HEAP 0x08001174u
#define PROP_CONT_PARENT 0x080010CBu
#define PROP_CONT_PEER_HEAP 0x0800124Du
#define PROP_PORT_INFO 0x08001015u
#define PERF_LOW_POWER 1u                  /* the stock ACDB's (record device-pp runs at the low-power mode) */
#define DIR_TX 1u
#define SCENARIO_ANY 0xffffffffu
#define CONTAINER_SC 0x0B001000u           /* the stock capability of this container */
#define POS_STOCK 3u                       /* the stock position (per stream and device, as the ACDB holds it) */
#define STACK_STOCK 0xC400u                /* the stock stack (50176) */
#define DOMAIN_ADSP 2u

typedef struct {uint8_t *p; uint32_t n, cap; int bad;} W;
static void put8(W *w, uint32_t v) {if (w->n + 1 > w->cap) {w->bad = 1; return;} w->p[w->n++] = (uint8_t)v;}
static void put16(W *w, uint32_t v) {put8(w, v); put8(w, v >> 8);}
static void put32(W *w, uint32_t v) {put16(w, v); put16(w, v >> 16);}
static void pad_to(W *w, uint32_t end) {while (!w->bad && w->n < end) put8(w, 0);}
static uint32_t align8(uint32_t v) {return (v + 7u) & ~7u;}
static uint32_t align32(uint32_t v) {return (v + 31u) & ~31u;}
static uint32_t le32(const uint8_t *p) {return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;}
static void set32(W *w, uint32_t at, uint32_t v)
{
    if (at + 4 <= w->n) {w->p[at] = (uint8_t)v; w->p[at + 1] = (uint8_t)(v >> 8); w->p[at + 2] = (uint8_t)(v >> 16); w->p[at + 3] = (uint8_t)(v >> 24);}
}
static void mem_zero(void *p, uint32_t n) {for (uint32_t i = 0; i < n; ++i) ((uint8_t *)p)[i] = 0;}
static int fail(const char **why, const char *text) {if (why) *why = text; return -1;}
/* A buffer (an out-of-band payload) or a GPR packet (capped at GPR_MAX_PACKET; size patched in at the end). */
static void buf_begin(W *w, uint8_t *buf, uint32_t cap) {w->p = buf; w->n = 0; w->cap = cap; w->bad = 0;}
static uint32_t pkt_begin(W *w, uint8_t *out, uint32_t cap, uint32_t port, uint32_t token, uint32_t opcode)
{
    buf_begin(w, out, cap < GPR_MAX_PACKET ? cap : GPR_MAX_PACKET);
    put32(w, 0); put32(w, GPR_DOMAIN_ADSP | GPR_DOMAIN_APPS << 8); put32(w, port); put32(w, AR_APM_IID); put32(w, token); put32(w, opcode);
    put32(w, 0); put32(w, 0); put32(w, 0); put32(w, 0);   /* the APM command header, its payload size patched by cmd_end */
    return 24;
}
static uint32_t pkt_finish(W *w)
{
    if (w->bad) return 0;
    set32(w, 0, (GPR_VERSION & 0xfu) | (GPR_HEADER_BYTES / 4) << 4 | w->n << 8);
    return w->n;
}
static void cmd_end(W *w, uint32_t at) {set32(w, at + 12, w->n - at - 16u);}
/* One parameter block as the stock graph services lay them out: the header with the data's exact size, the data, zeros to 8. */
static uint32_t blk_begin(W *w, uint32_t iid, uint32_t pid) {const uint32_t at = w->n; put32(w, iid); put32(w, pid); put32(w, 0); put32(w, 0); return at;}
static void blk_end(W *w, uint32_t at) {set32(w, at + 8, w->n - at - PARAM_HEADER); pad_to(w, at + align8(w->n - at));}

/* --------------------------------------------------------------------------------------------------------- the private file */
int mic_ns_iid(uint32_t iid)
{
    switch (iid) {
    case MIC_NS_IID_MFC_IN: case MIC_NS_IID_MFC_ECHO: case MIC_NS_IID_MUX: case MIC_NS_IID_LOG_A: case MIC_NS_IID_LOG_B:
    case MIC_NS_IID_LOG_C: case MIC_NS_IID_NS: case MIC_NS_IID_GAIN: case MIC_NS_IID_WNR: case MIC_NS_IID_HPF_A:
    case MIC_NS_IID_HPF_B: case MIC_NS_IID_HPF_C: case MIC_NS_IID_AGC: case MIC_NS_IID_SPLIT:
        return 1;
    default:
        return 0;
    }
}

int mic_ns_parse(MicNs *m, const uint8_t *file, uint32_t bytes, const char **why)
{
    m->have = 0; m->count = 0; m->bytes = 0;
    if (!file || bytes < 16) return fail(why, "mic-ns.bin: missing or shorter than its header");
    if (le32(file) != MIC_NS_MAGIC) return fail(why, "mic-ns.bin: not a PMNS file");
    if (le32(file + 4) != MIC_NS_VERSION) return fail(why, "mic-ns.bin: another version");
    const uint32_t count = le32(file + 8);
    if (!count || count > MIC_NS_MAX_ENTRIES || le32(file + 12)) return fail(why, "mic-ns.bin: bad entry count");
    uint32_t at = 16;
    int ns = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (bytes - at < 12) return fail(why, "mic-ns.bin: truncated entry");
        SpkParam *e = &m->e[i];
        e->iid = le32(file + at); e->pid = le32(file + at + 4); e->size = le32(file + at + 8);
        at += 12;
        if (!e->size || e->size > MIC_NS_MAX_PARAM || bytes - at < ((e->size + 3u) & ~3u)) return fail(why, "mic-ns.bin: bad parameter size");
        e->data = file + at;
        at += (e->size + 3u) & ~3u;
        if (!mic_ns_iid(e->iid)) return fail(why, "mic-ns.bin: a module that is not in the Endfire device-pp subgraph");
        if (e->iid == MIC_NS_IID_MFC_IN && e->pid == MIC_NS_PID_MFC_OUTPUT)
            return fail(why, "mic-ns.bin: the input MFC's output media format (the driver sends its own)");
        if (e->pid == MIC_NS_PID_PERSISTENT) return fail(why, "mic-ns.bin: a persistent parameter (the DSP serves it itself)");
        for (uint32_t k = 0; k < i; ++k)
            if (m->e[k].iid == e->iid && m->e[k].pid == e->pid) return fail(why, "mic-ns.bin: a parameter twice");
        ns |= e->iid == MIC_NS_IID_NS;
        m->bytes += e->size;
    }
    if (at != bytes) return fail(why, "mic-ns.bin: bytes after the last entry");
    if (!ns) return fail(why, "mic-ns.bin: no parameter of the Endfire NS 0x4180 (not the device-pp calibration)");
    m->count = count;
    m->have = 1;
    return 0;
}

/* ------------------------------------------------------------------------------------------------------------- the graphs */
typedef struct {uint32_t module, iid, inputs, outputs;} Mod;
typedef struct {uint32_t from, from_port, to, to_port;} Link;

/* The stock ACDB's graph data for 0xb000003c (graph keys DEVICETX handset-mic, STREAMTX PCM record, instance 1, DEVICEPP_TX
 * Endfire): modules, their ports and links in the ACDB's order; the two cross-graph links appended (our mic device LOG into
 * the input MFC, the SPLITTER into our capture stream's LOG, named before the stream exists — as the stock control links are). */
static const Mod kMods[] = {
    {MIC_NS_MOD_MFC, MIC_NS_IID_MFC_IN, 1, 1}, {MIC_NS_MOD_MFC, MIC_NS_IID_MFC_ECHO, 1, 1}, {MIC_NS_MOD_MUX, MIC_NS_IID_MUX, 2, 2},
    {MIC_NS_MOD_LOG, MIC_NS_IID_LOG_A, 1, 1}, {MIC_NS_MOD_LOG, MIC_NS_IID_LOG_B, 1, 1}, {MIC_NS_MOD_LOG, MIC_NS_IID_LOG_C, 1, 1},
    {MIC_NS_MOD_NS, MIC_NS_IID_NS, 2, 1}, {MIC_NS_MOD_GAIN, MIC_NS_IID_GAIN, 1, 1}, {MIC_NS_MOD_WNR, MIC_NS_IID_WNR, 1, 1},
    {MIC_NS_MOD_HPF, MIC_NS_IID_HPF_A, 1, 1}, {MIC_NS_MOD_HPF, MIC_NS_IID_HPF_B, 1, 1}, {MIC_NS_MOD_HPF, MIC_NS_IID_HPF_C, 1, 1},
    {MIC_NS_MOD_AGC, MIC_NS_IID_AGC, 1, 1}, {MIC_NS_MOD_SPLITTER, MIC_NS_IID_SPLIT, 1, 3},
};
static const Link kLinks[] = {
    {MIC_NS_IID_MFC_ECHO, 1, MIC_NS_IID_MUX, 4}, {MIC_NS_IID_MUX, 1, MIC_NS_IID_LOG_A, 2}, {MIC_NS_IID_MUX, 3, MIC_NS_IID_LOG_B, 2},
    {MIC_NS_IID_LOG_A, 1, MIC_NS_IID_NS, 2}, {MIC_NS_IID_LOG_B, 1, MIC_NS_IID_NS, 4}, {MIC_NS_IID_MFC_IN, 1, MIC_NS_IID_HPF_A, 2},
    {MIC_NS_IID_HPF_A, 1, MIC_NS_IID_GAIN, 2}, {MIC_NS_IID_GAIN, 1, MIC_NS_IID_HPF_B, 2}, {MIC_NS_IID_HPF_B, 1, MIC_NS_IID_MUX, 2},
    {MIC_NS_IID_HPF_C, 1, MIC_NS_IID_WNR, 2}, {MIC_NS_IID_WNR, 1, MIC_NS_IID_AGC, 2}, {MIC_NS_IID_AGC, 1, MIC_NS_IID_LOG_C, 2},
    {MIC_NS_IID_NS, 1, MIC_NS_IID_HPF_C, 2}, {MIC_NS_IID_LOG_C, 1, MIC_NS_IID_SPLIT, 2},
    {AR_IID_MIC_LOG, 1, MIC_NS_IID_MFC_IN, 2},      /* our mic device graph's logger into the input MFC */
    {MIC_NS_IID_SPLIT, 1, AR_IID_CAP_LOG, 2},       /* the SPLITTER into our capture stream's logger (opened after this) */
};

static void prop(W *w, uint32_t id, uint32_t v) {put32(w, id); put32(w, 4); put32(w, v);}
static void prop2(W *w, uint32_t id, uint32_t a, uint32_t b) {put32(w, id); put32(w, 8); put32(w, a); put32(w, b);}

uint32_t mic_ns_open_payload(uint8_t *buf, uint32_t cap)
{
    W w;
    buf_begin(&w, buf, cap);
    uint32_t at = blk_begin(&w, AR_APM_IID, PARAM_SG_CONFIG);
    put32(&w, 1);
    put32(&w, MIC_NS_SG); put32(&w, 5);
    prop(&w, PROP_SG_PERF, PERF_LOW_POWER); prop(&w, PROP_SG_DIRECTION, DIR_TX); prop(&w, PROP_SG_SCENARIO, SCENARIO_ANY);
    prop2(&w, PROP_SG_0x1374, 0x100000u, 0x10u); prop(&w, PROP_SG_0x1531, 0x10u);
    blk_end(&w, at);
    at = blk_begin(&w, AR_APM_IID, PARAM_CONTAINER_CONFIG);
    put32(&w, 1);
    put32(&w, MIC_NS_CONT); put32(&w, 7);
    put32(&w, PROP_CONT_CAPS); put32(&w, 8); put32(&w, 1); put32(&w, CONTAINER_SC);
    prop(&w, PROP_CONT_POS, POS_STOCK); prop(&w, PROP_CONT_STACK, STACK_STOCK); prop(&w, PROP_CONT_DOMAIN, DOMAIN_ADSP);
    prop(&w, PROP_CONT_HEAP, 1); prop(&w, PROP_CONT_PARENT, 0xffffffffu); prop(&w, PROP_CONT_PEER_HEAP, 1);
    blk_end(&w, at);
    at = blk_begin(&w, AR_APM_IID, PARAM_MODULE_LIST);
    put32(&w, 1);                                     /* one container holds all fourteen modules */
    put32(&w, MIC_NS_SG); put32(&w, MIC_NS_CONT); put32(&w, (uint32_t)(sizeof kMods / sizeof kMods[0]));
    for (unsigned k = 0; k < sizeof kMods / sizeof kMods[0]; ++k) {put32(&w, kMods[k].module); put32(&w, kMods[k].iid);}
    blk_end(&w, at);
    at = blk_begin(&w, AR_APM_IID, PARAM_MODULE_PROP);
    put32(&w, (uint32_t)(sizeof kMods / sizeof kMods[0]));
    for (unsigned k = 0; k < sizeof kMods / sizeof kMods[0]; ++k) {
        put32(&w, kMods[k].iid); put32(&w, 1);
        put32(&w, PROP_PORT_INFO); put32(&w, 8); put32(&w, kMods[k].inputs); put32(&w, kMods[k].outputs);
    }
    blk_end(&w, at);
    at = blk_begin(&w, AR_APM_IID, PARAM_MODULE_CONN);
    put32(&w, (uint32_t)(sizeof kLinks / sizeof kLinks[0]));
    for (unsigned k = 0; k < sizeof kLinks / sizeof kLinks[0]; ++k)
        {put32(&w, kLinks[k].from); put32(&w, kLinks[k].from_port); put32(&w, kLinks[k].to); put32(&w, kLinks[k].to_port);}
    blk_end(&w, at);
    return w.bad ? 0 : w.n;
}

uint32_t mic_ns_mfc_config(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token, const ArFormat *f)
{
    if (!f || f->rate != 48000 || f->bits != 16 || f->channels != 2) return 0;   /* the VA DMIC0+DMIC2 capture */
    uint8_t map[4] = {0};
    (void)ar_channel_map(f->channels, map);
    W w;
    const uint32_t cmd = pkt_begin(&w, out, cap, port, token, AR_OP_SET_CFG);
    const uint32_t at = blk_begin(&w, MIC_NS_IID_MFC_IN, MIC_NS_PID_MFC_OUTPUT);
    put32(&w, f->rate); put16(&w, f->bits); put16(&w, f->channels);
    for (unsigned c = 0; c < f->channels; ++c) put16(&w, map[c]);
    blk_end(&w, at);
    cmd_end(&w, cmd);
    return pkt_finish(&w);
}

/* ------------------------------------------------------------------------------------------------------------- the plan */
static const MicNsPlan *planp(const ArSeq *s) {return (const MicNsPlan *)s->context;}

uint64_t ar_mic_ns_address(const MicNsPlan *p, uint32_t offset)
{
    uint64_t base;
    if (ar_dsp_address(p->dma_phys, p->mic.stream_id, &base)) return 0;
    return base + AUDIO_DMA_MIC_NS_PARAM + offset;
}

/* the three PRM steps of ar_va_steps (AudioSequence.c), voted by this plan unless a duplex hold holds them */
static uint32_t macro_on(const ArSeq *s, uint8_t *o, uint32_t c, uint32_t t) {return ar_prm_vote(o, c, s->prm_port, t, AR_HW_MACRO, 1);}
static uint32_t macro_off(const ArSeq *s, uint8_t *o, uint32_t c, uint32_t t) {return ar_prm_vote(o, c, s->prm_port, t, AR_HW_MACRO, 0);}
static uint32_t dcodec_on(const ArSeq *s, uint8_t *o, uint32_t c, uint32_t t) {return ar_prm_vote(o, c, s->prm_port, t, AR_HW_DCODEC, 1);}
static uint32_t dcodec_off(const ArSeq *s, uint8_t *o, uint32_t c, uint32_t t) {return ar_prm_vote(o, c, s->prm_port, t, AR_HW_DCODEC, 0);}
static uint32_t mclk_on(const ArSeq *s, uint8_t *o, uint32_t c, uint32_t t) {return ar_prm_clock(o, c, s->prm_port, t, AR_CLK_TX_CORE_MCLK, AR_VA_MCLK_HZ);}
static uint32_t mclk_off(const ArSeq *s, uint8_t *o, uint32_t c, uint32_t t) {return ar_prm_clock(o, c, s->prm_port, t, AR_CLK_TX_CORE_MCLK, 0);}
/* the whole audio slice in one map (the sequence has one map handle: the capture pump's): the speaker's periods, the parameter
 * area and the mic's periods */
static uint32_t slice_map(const ArSeq *s, uint8_t *o, uint32_t c, uint32_t t)
{
    const MicNsPlan *p = planp(s);
    uint64_t address;
    if (p->dma_phys % 4096u || p->dma_bytes < AUDIO_DMA_MIC_NS_PARAM + AUDIO_DMA_MIC_NS_PARAM_BYTES ||
        ar_dsp_address(p->dma_phys, p->mic.stream_id, &address)) return 0;
    return ar_map(o, c, s->port, t, address, p->dma_bytes);
}
static uint32_t slice_unmap(const ArSeq *s, uint8_t *o, uint32_t c, uint32_t t) {return s->handle ? ar_unmap(o, c, s->port, t, s->handle) : 0;}
#define GRAPH_CMD(name, op, sg) static uint32_t name(const ArSeq *s, uint8_t *o, uint32_t c, uint32_t t) {return ar_graph_command(o, c, s->port, t, op, sg);}
GRAPH_CMD(close_mic, AR_OP_GRAPH_CLOSE, AR_SG_MIC)
GRAPH_CMD(close_cap, AR_OP_GRAPH_CLOSE, AR_SG_CAPTURE)
GRAPH_CMD(close_ns, AR_OP_GRAPH_CLOSE, MIC_NS_SG)
GRAPH_CMD(prep_mic, AR_OP_GRAPH_PREPARE, AR_SG_MIC)
GRAPH_CMD(prep_cap, AR_OP_GRAPH_PREPARE, AR_SG_CAPTURE)
GRAPH_CMD(prep_ns, AR_OP_GRAPH_PREPARE, MIC_NS_SG)
GRAPH_CMD(start_mic, AR_OP_GRAPH_START, AR_SG_MIC)
GRAPH_CMD(start_cap, AR_OP_GRAPH_START, AR_SG_CAPTURE)
GRAPH_CMD(start_ns, AR_OP_GRAPH_START, MIC_NS_SG)
GRAPH_CMD(stop_mic, AR_OP_GRAPH_STOP, AR_SG_MIC)
GRAPH_CMD(stop_cap, AR_OP_GRAPH_STOP, AR_SG_CAPTURE)
GRAPH_CMD(stop_ns, AR_OP_GRAPH_STOP, MIC_NS_SG)
static uint32_t open_mic(const ArSeq *s, uint8_t *o, uint32_t c, uint32_t t) {return ar_open_mic_device(o, c, s->port, t);}
static uint32_t mic_dev(const ArSeq *s, uint8_t *o, uint32_t c, uint32_t t)
{
    return ar_config_mic_device(o, c, s->port, t, &planp(s)->mic.device, planp(s)->mic.channel_mask);
}
static uint32_t mic_log(const ArSeq *s, uint8_t *o, uint32_t c, uint32_t t) {return ar_config_mic_logger(o, c, s->port, t);}
/* the capture stream linked through the device-pp: its open payload carries no MIC_LOG link (the SPLITTER 0x46fb feeds its LOG) */
static uint32_t open_cap_direct(const ArSeq *s, uint8_t *o, uint32_t c, uint32_t t) {return ar_open_capture_stream_direct(o, c, s->port, t);}
static uint32_t cap_cfg(const ArSeq *s, uint8_t *o, uint32_t c, uint32_t t) {return ar_config_capture_stream(o, c, s->port, t, &planp(s)->mic.stream);}
static uint32_t cap_log(const ArSeq *s, uint8_t *o, uint32_t c, uint32_t t) {return ar_config_capture_logger(o, c, s->port, t);}
static uint32_t open_ns(const ArSeq *s, uint8_t *o, uint32_t c, uint32_t t)
{
    const MicNsPlan *p = planp(s);
    return spk_oob(o, c, s->port, t, AR_OP_GRAPH_OPEN, ar_mic_ns_address(p, p->open_offset), s->handle, p->open_bytes);
}
static uint32_t ns_mfc(const ArSeq *s, uint8_t *o, uint32_t c, uint32_t t)
{
    return mic_ns_mfc_config(o, c, s->port, t, &planp(s)->mic.device);
}
/* a parameter chunk: in band (a batch of the file's entries) or out of band (the mapped parameter area). A duplex-hold plan runs
 * this plan's steps from p->steps + skip on (ar_mic_ns_steps_held): the sequence's done counts that shifted array, while
 * step_chunk indexes the full plan — translated through the running array's offset, bounds-checked before every index. */
static uint32_t ns_chunk(const ArSeq *s, uint8_t *o, uint32_t c, uint32_t t)
{
    const MicNsPlan *p = planp(s);
    if (!p->ns || s->steps < p->steps || s->steps >= p->steps + p->step_count) return 0;
    const unsigned base = (unsigned)(s->steps - p->steps);
    if (s->done >= p->step_count || base + s->done >= p->step_count) return 0;
    const int8_t which = p->step_chunk[base + s->done];
    if (which < 0 || (unsigned)which >= p->chunks || (unsigned)which >= MIC_NS_MAX_CHUNKS) return 0;
    const SpkChunk *k = &p->chunk[which];
    if (k->oob) return spk_oob(o, c, s->port, t, AR_OP_SET_CFG, ar_mic_ns_address(p, k->offset), s->handle, k->bytes);
    return spk_set_entries(o, c, s->port, t, p->ns->e, p->ns->count, p->order, k->first, k->count);
}
static int va_on_l(const ArSeq *s) {const MicNsPlan *p = planp(s); return p->mic.va_on ? p->mic.va_on(p->mic.owner) : 0;}
static int va_off_l(const ArSeq *s) {const MicNsPlan *p = planp(s); return p->mic.va_off ? p->mic.va_off(p->mic.owner) : 0;}

static int add(MicNsPlan *p, const char *name, ArBuild build, uint32_t opcode, int answer, ArLocal local, ArBuild undo,
               uint32_t undo_opcode, int undo_answer, ArLocal undo_local, int prm, int chunk)
{
    if (p->step_count >= MIC_NS_MAX_STEPS) return -1;
    ArStep *st = &p->steps[p->step_count];
    st->name = name; st->build = build; st->opcode = opcode; st->answer = answer; st->local = local;
    st->undo = undo; st->undo_opcode = undo_opcode; st->undo_answer = undo_answer; st->undo_local = undo_local; st->prm = prm;
    p->step_chunk[p->step_count++] = (int8_t)chunk;
    return 0;
}
#define CMD(p, name, build, op) add(p, name, build, op, ArBasicResult, 0, 0, 0, 0, 0, 0, -1)
#define CMD_UNDO(p, name, build, op, undo, uop) add(p, name, build, op, ArBasicResult, 0, undo, uop, ArBasicResult, 0, 0, -1)

int ar_mic_ns_plan_init(MicNsPlan *p, uint8_t *area, uint32_t area_bytes, const char **why)
{
    uint64_t address;
    if (!p->ns || !p->ns->have) return fail(why, "the private file is not valid");
    if (!area || area_bytes < AUDIO_DMA_MIC_NS_PARAM_BYTES) return fail(why, "no parameter area");
    if (p->mic.buffer_phys % 4096u || p->dma_phys % 4096u ||
        (uint64_t)p->dma_phys + AUDIO_DMA_MIC_NS_PARAM + AUDIO_DMA_MIC_NS_PARAM_BYTES > 0x100000000ull ||
        ar_dsp_address(p->dma_phys, p->mic.stream_id, &address)) return fail(why, "the slice is not DSP-addressable");
    mem_zero(p->chunk, sizeof p->chunk);
    p->chunks = p->oob_chunks = p->staged = 0;
    p->step_count = 0;
    for (unsigned i = 0; i < p->ns->count; ++i) p->order[i] = (uint8_t)i;   /* the file's order (the ACDB's) */
    /* the order: the file's (the ACDB's); the parameter area holds the open, then every out-of-band parameter */
    p->open_offset = 0;
    p->open_bytes = mic_ns_open_payload(area + p->open_offset, area_bytes - p->open_offset);
    if (!p->open_bytes) return fail(why, "the device-pp open does not fit the parameter area");
    uint32_t at = align32(p->open_offset + p->open_bytes);
    uint32_t sum = 0;
    for (unsigned i = 0; i < p->ns->count; ++i) {
        const SpkParam *e = &p->ns->e[i];
        const uint32_t block = PARAM_HEADER + align8(e->size);
        SpkChunk *last = p->chunks ? &p->chunk[p->chunks - 1] : 0;
        if (block <= SPK_INBAND_MAX && last && !last->oob && sum + block <= SPK_INBAND_MAX) {
            last->count++;
            sum += block;
            continue;
        }
        if (p->chunks >= MIC_NS_MAX_CHUNKS) return fail(why, "too many parameter chunks");
        SpkChunk *k = &p->chunk[p->chunks++];
        k->graph = 4;
        k->first = (uint16_t)i; k->count = 1;
        if (block > SPK_INBAND_MAX) {
            k->oob = 1;
            k->offset = at;
            k->bytes = at < area_bytes ? spk_param_block(area + at, area_bytes - at, e->iid, e->pid, e->data, e->size) : 0;
            if (!k->bytes) return fail(why, "the out-of-band parameters do not fit the parameter area");
            at = align32(at + k->bytes);
            p->oob_chunks++;
        }
        sum = block;
    }
    p->staged = at;
    /* the steps: the capture plan's shape with the device-pp chain between the mic device and the capture stream */
    int r = 0;
    r |= add(p, "LPASS macro vote", macro_on, AR_OP_PRM_REQUEST, ArPrmDone, 0, macro_off, AR_OP_PRM_RELEASE, ArPrmDone, 0, 1, -1);
    r |= add(p, "LPASS digital codec vote", dcodec_on, AR_OP_PRM_REQUEST, ArPrmDone, 0, dcodec_off, AR_OP_PRM_RELEASE, ArPrmDone, 0, 1, -1);
    r |= add(p, "VA macro mclk 19.2 MHz (TX core mclk)", mclk_on, AR_OP_PRM_REQUEST, ArPrmDone, 0, mclk_off, AR_OP_PRM_RELEASE,
             ArPrmDone, 0, 1, -1);
    r |= add(p, "map the audio slice (periods, parameter area, capture periods)", slice_map, AR_OP_MEM_MAP, ArMapped, 0,
             slice_unmap, AR_OP_MEM_UNMAP, ArBasicResult, 0, 0, -1);
    r |= CMD_UNDO(p, "open mic device graph", open_mic, AR_OP_GRAPH_OPEN, close_mic, AR_OP_GRAPH_CLOSE);
    r |= CMD(p, "mic device VA TX0 codec DMA", mic_dev, AR_OP_SET_CFG);
    r |= CMD(p, "mic device logger", mic_log, AR_OP_SET_CFG);
    r |= CMD_UNDO(p, "open Endfire device-pp graph b000003c (out of band)", open_ns, AR_OP_GRAPH_OPEN, close_ns, AR_OP_GRAPH_CLOSE);
    for (unsigned k = 0; k < p->chunks; ++k)
        r |= add(p, p->chunk[k].oob ? "device-pp parameter (out of band)" : "device-pp parameters (in band)", ns_chunk,
                 AR_OP_SET_CFG, ArBasicResult, 0, 0, 0, 0, 0, 0, (int)k);
    r |= CMD(p, "device-pp: input MFC 0x417a out 48 kHz / 16 bit / FL FR", ns_mfc, AR_OP_SET_CFG);
    r |= CMD_UNDO(p, "open capture stream graph (through the device-pp)", open_cap_direct, AR_OP_GRAPH_OPEN, close_cap,
                  AR_OP_GRAPH_CLOSE);
    r |= CMD(p, "capture MFC, converter and encoder", cap_cfg, AR_OP_SET_CFG);
    r |= CMD(p, "capture logger", cap_log, AR_OP_SET_CFG);
    r |= CMD(p, "prepare mic device", prep_mic, AR_OP_GRAPH_PREPARE);
    r |= CMD(p, "prepare device-pp", prep_ns, AR_OP_GRAPH_PREPARE);
    r |= CMD(p, "prepare capture", prep_cap, AR_OP_GRAPH_PREPARE);
    r |= add(p, "VA macro DMIC route into DEC0/DEC1", 0, 0, 0, va_on_l, 0, 0, 0, va_off_l, 0, -1);
    r |= CMD_UNDO(p, "start mic device", start_mic, AR_OP_GRAPH_START, stop_mic, AR_OP_GRAPH_STOP);
    r |= CMD_UNDO(p, "start device-pp", start_ns, AR_OP_GRAPH_START, stop_ns, AR_OP_GRAPH_STOP);
    r |= CMD_UNDO(p, "start capture", start_cap, AR_OP_GRAPH_START, stop_cap, AR_OP_GRAPH_STOP);
    if (r) return fail(why, "too many steps");
    return 0;
}

/* kMicNs's steps start with the same three PRM steps as ar_mic_live_steps: a held prefix is skipped, the rest unchanged */
const ArStep *ar_mic_ns_steps_held(MicNsPlan *p, unsigned mask, unsigned *count)
{
    if (!ar_hold_valid((int)mask)) {*count = 0; return 0;}
    const unsigned skip = mask == AR_HOLD_VOTES ? 2u : mask == (AR_HOLD_VOTES | AR_HOLD_MCLK) ? 3u : 0u;
    *count = p->step_count - skip;
    return p->steps + skip;
}

