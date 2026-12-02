// SPDX-License-Identifier: GPL-2.0-or-later
// Host tests of mic-ns1's packets and plan (AudioMicNs.c) with a SYNTHETIC private file (no ACDB byte, no model byte):
//   - the private file: accepted as documented, refused for every malformation (magic, version, count, sizes, truncation,
//     trailing bytes, a module outside the Endfire device-pp subgraph, a parameter twice, the input MFC's output media format
//     the driver sends itself, a persistent parameter the DSP serves itself, no Endfire NS entry);
//   - the Endfire device-pp GRAPH_OPEN payload decoded block by block (subgraph 0xb000003c with its five properties including
//     the two unnamed stock ones, container 0xe0000048 with its seven, the fourteen modules in the ACDB's order with their
//     ports, the fourteen internal links and the two cross-graph ones: our mic LOG 0x6081:1 -> MFC 0x417a:2 and SPLITTER
//     0x46fb:1 -> capture LOG 0x6020:2), each block's exact size, 8-byte aligned;
//   - the driver's own input-MFC configuration byte for byte (SET_CFG, 48000 / 16 bit / 2 ch FL FR) and its refusals;
//   - the direct capture-stream open (AudioMicNs' plan opens the capture stream through the device-pp): the MIC_LOG link gone;
//   - the plan against a DSP model that reads every out-of-band payload from the parameter area: the order (the device-pp opened
//     between the mic device and the capture stream, the stream's open carrying no MIC_LOG link, prepared and started between
//     mic and capture), every file parameter sent exactly once (in band or out of band), the stop in exact reverse (the
//     device-pp stopped and closed between the stream and the device); a refusal at the device-pp OPEN and at its START (and at
//     the first PRM request) undoes exactly what was done, after which a fresh plan builds and runs (the Mic's fallback retry);
//   - the passthrough control: ar_mic_live_steps untouched by this module (the same fourteen steps, no device-pp among them);
//     the plan refused without a valid file; the duplex-hold prefixes of the device-pp plan, EXECUTED (skip 2 and skip 3 PRM
//     steps: every parameter still sent exactly once, no out-of-bounds chunk index — the held steps shift, the chunk table does not);
//   - the out-of-band payloads stage in the mic-ns area (AUDIO_DMA_MIC_NS_PARAM), disjoint from the speaker protection's
//     AUDIO_DMA_PARAM (a simultaneous speaker + Mic start must not overwrite the other's pending payload).
//   cc -std=c11 -Wall -Wextra -Werror micns_dsp_host.c ../AudioMicNs.c ../AudioSpkProt.c ../AudioSequence.c \
//        ../PianoAudioReach.c ../PianoGpr.c && ./a.out
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../AudioMicNs.h"
#include "../AudioSession.h"

static unsigned checks;
#define CHECK(x) do {if (!(x)) {fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1);} ++checks;} while (0)
static uint32_t le32(const uint8_t *p) {return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;}
static uint32_t le16(const uint8_t *p) {return (uint32_t)p[0] | (uint32_t)p[1] << 8;}
static void put32(uint8_t *p, uint32_t v) {p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);}
#define N(a) (sizeof a / sizeof a[0])

// ------------------------------------------------------------------------------------------- the synthetic private file
struct E {uint32_t iid, pid, size; const uint8_t *fixed;};
static const uint8_t kOne[4] = {1, 0, 0, 0};
// The stock file's shape (ids and sizes as the extraction of the owner's ACDB prints), synthetic values everywhere.
static const struct E kStock[] = {
    {0x417a, 0x0800101f, 4, kOne}, {0x417a, 0x0800104d, 12, 0},
    {0x417b, 0x0800101f, 4, kOne}, {0x417b, 0x08001024, 8, 0}, {0x417b, 0x0800104d, 12, 0},
    {0x417c, 0x080014ea, 4, 0}, {0x417c, 0x08001a60, 4, kOne},
    {0x417d, 0x08001026, 4, kOne}, {0x417d, 0x08001031, 12, 0}, {0x417d, 0x08001313, 4, 0},
    {0x417e, 0x08001026, 4, kOne}, {0x417e, 0x08001031, 12, 0}, {0x417e, 0x08001313, 4, 0},
    {0x417f, 0x08001026, 4, kOne}, {0x417f, 0x08001031, 12, 0}, {0x417f, 0x08001313, 4, 0},
    {0x4180, 0x08001026, 4, kOne}, {0x4180, 0x0800106e, 248, 0}, {0x4180, 0x0800106f, 2956, 0}, {0x4180, 0x08001070, 52, 0},
    {0x4180, 0x08001071, 4096, 0}, {0x4180, 0x080010a6, 8, 0}, {0x4180, 0x080010a8, 4, kOne}, {0x4180, 0x080010aa, 64, 0},
    {0x4180, 0x080010ab, 20, 0}, {0x4180, 0x080010ac, 36, 0}, {0x4180, 0x080010b4, 220, 0}, {0x4180, 0x080010b9, 24, 0},
    {0x4180, 0x080011ca, 36, 0}, {0x4180, 0x080011cb, 36, 0}, {0x4180, 0x080011d7, 152, 0}, {0x4180, 0x080011d9, 32, 0},
    {0x4180, 0x080011df, 4, kOne},
    {0x43e7, 0x08001006, 4, 0}, {0x43e7, 0x08001026, 4, kOne},
    {0x43e8, 0x08001026, 4, kOne}, {0x43e8, 0x08001151, 36, 0},
    {0x43e9, 0x08001020, 16, 0}, {0x43e9, 0x08001021, 16, 0}, {0x43e9, 0x08001022, 40, 0}, {0x43e9, 0x08001026, 4, kOne},
    {0x43ea, 0x08001020, 16, 0}, {0x43ea, 0x08001021, 16, 0}, {0x43ea, 0x08001022, 40, 0}, {0x43ea, 0x08001026, 4, kOne},
    {0x43eb, 0x08001020, 16, 0}, {0x43eb, 0x08001021, 16, 0}, {0x43eb, 0x08001022, 40, 0}, {0x43eb, 0x08001026, 4, kOne},
    {0x43ec, 0x08001026, 4, kOne}, {0x43ec, 0x08001028, 128, 0}, {0x43ec, 0x08001029, 48, 0},
    {0x46fb, 0x0800103c, 4, 0}, {0x46fb, 0x080014fc, 4, 0},
};
_Static_assert(N(kStock) == 54, "the stock file's entry count");
static uint32_t stock_bytes(void)
{
    uint32_t sum = 0;
    for (unsigned i = 0; i < N(kStock); ++i) sum += kStock[i].size;
    return sum;
}
static uint8_t g_file[65536];
static uint32_t build(uint8_t *out, uint32_t capacity, const struct E *e, unsigned n, uint32_t magic, uint32_t version)
{
    uint32_t at = 16;
    CHECK(capacity >= at);
    put32(out, magic); put32(out + 4, version); put32(out + 8, n); put32(out + 12, 0);
    for (unsigned i = 0; i < n; ++i) {
        const uint32_t padded = (e[i].size + 3u) & ~3u;
        CHECK(at + 12 + padded <= capacity);
        put32(out + at, e[i].iid); put32(out + at + 4, e[i].pid); put32(out + at + 8, e[i].size);
        at += 12;
        for (uint32_t b = 0; b < e[i].size; ++b) out[at + b] = e[i].fixed ? e[i].fixed[b % 4] : (uint8_t)(i * 7 + b * 13);
        at += padded;
    }
    return at;
}
static MicNs g_ns;
static void make_ns(const struct E *e, unsigned n)
{
    const char *why = 0;
    const uint32_t bytes = build(g_file, sizeof g_file, e, n, MIC_NS_MAGIC, MIC_NS_VERSION);
    CHECK(mic_ns_parse(&g_ns, g_file, bytes, &why) == 0);
}

// ---------------------------------------------------------------- them blocks of an APM command's payload
static unsigned blocks(const uint8_t *d, uint32_t bytes, uint32_t *pid, uint32_t *at, uint32_t *size)
{
    unsigned n = 0;
    uint32_t o = 0;
    while (o < bytes) {
        CHECK(o + 16 <= bytes);
        pid[n] = le32(d + o + 4);
        at[n] = o;
        size[n] = le32(d + o + 8);
        CHECK(size[n] + 16 <= bytes - o);
        o += 16 + (size[n] + 7u & ~7u);
        ++n;
        CHECK(n < 32);
    }
    return n;
}
static void testFile(void)
{
    const char *why = "unchanged";
    make_ns(kStock, N(kStock));
    CHECK(g_ns.have && g_ns.count == N(kStock) && g_ns.bytes == stock_bytes());
    CHECK(g_ns.bytes == 8564);
    for (unsigned i = 0; i < g_ns.count; ++i) CHECK(g_ns.e[i].data >= g_file && g_ns.e[i].data < g_file + sizeof g_file);
    CHECK(mic_ns_iid(0x4180) && mic_ns_iid(0x46fb) && !mic_ns_iid(0x4181) && !mic_ns_iid(0x40af));
    struct {const struct E e[2]; unsigned n; uint32_t magic, version; const char *why;} bad[] = {
        {{{0x4180, 0x08001026, 4, kOne}}, 1, 0x534e4d51, 1, "not a PMNS file"},
        {{{0x4180, 0x08001026, 4, kOne}}, 1, MIC_NS_MAGIC, 2, "another version"},
        {{{0x4180, 0x08001026, 4, kOne}}, 1, MIC_NS_MAGIC, 1, "bad entry count"},          // header count patched below
        {{{0x417a, 0x0800101f, 4, kOne}}, 1, MIC_NS_MAGIC, 1, "no parameter of the Endfire"},
        {{{0x4190, 0x08001026, 4, kOne}}, 1, MIC_NS_MAGIC, 1, "not in the Endfire device-pp"},
        {{{MIC_NS_IID_MFC_IN, MIC_NS_PID_MFC_OUTPUT, 8, 0}}, 1, MIC_NS_MAGIC, 1, "output media format"},
        {{{0x4180, MIC_NS_PID_PERSISTENT, 86, 0}}, 1, MIC_NS_MAGIC, 1, "persistent parameter"},
        {{{0x4180, 0x08001026, 0, kOne}}, 1, MIC_NS_MAGIC, 1, "bad parameter size"},
    };
    for (unsigned t = 0; t < N(bad); ++t) {
        uint8_t f[4096];
        const uint32_t bytes = build(f, sizeof f, bad[t].e, bad[t].n, bad[t].magic, bad[t].version);
        if (t == 2) put32(f + 8, 0);
        CHECK(mic_ns_parse(&g_ns, f, bytes, &why) == -1 && why && strstr(why, bad[t].why));
    }
    // truncation, trailing bytes, a parameter twice, the reserved header word
    uint8_t f[65536];
    uint32_t bytes = build(f, sizeof f, kStock, N(kStock), MIC_NS_MAGIC, MIC_NS_VERSION);
    CHECK(mic_ns_parse(&g_ns, f, bytes - 4, &why) == -1 && strstr(why, "bad parameter size"));
    bytes += 4;   // four zero bytes after the last entry
    CHECK(mic_ns_parse(&g_ns, f, bytes, &why) == -1 && strstr(why, "bytes after the last entry"));
    bytes = build(f, sizeof f, kStock, N(kStock), MIC_NS_MAGIC, MIC_NS_VERSION);
    put32(f + 12, 1);
    CHECK(mic_ns_parse(&g_ns, f, bytes, &why) == -1 && strstr(why, "bad entry count"));
    struct E twice[2] = {{kStock[0].iid, kStock[0].pid, kStock[0].size, kStock[0].fixed}, {kStock[0].iid, kStock[0].pid, 4, kOne}};
    bytes = build(f, sizeof f, twice, 2, MIC_NS_MAGIC, MIC_NS_VERSION);
    CHECK(mic_ns_parse(&g_ns, f, bytes, &why) == -1 && strstr(why, "a parameter twice"));
    CHECK(mic_ns_parse(&g_ns, 0, 100, &why) == -1 && strstr(why, "missing"));
    printf("file: %u checks\n", checks);
}

static void testOpen(void)
{
    uint8_t buf[2048];
    const uint32_t n = mic_ns_open_payload(buf, sizeof buf);
    CHECK(n > GPR_MAX_PACKET);   // out of band (one parameter area), like the stock opens
    static const uint32_t kPids[5] = {0x08001001, 0x08001000, 0x08001002, 0x08001003, 0x08001004};
    uint32_t pid[8], at[8], size[8];
    const unsigned nb = blocks(buf, n, pid, at, size);
    CHECK(nb == 5);
    for (unsigned b = 0; b < nb; ++b) {
        CHECK(pid[b] == kPids[b] && size[b] + 16 <= n - at[b]);
        CHECK(le32(buf + at[b]) == AR_APM_IID);
        // the size field is the exact data (the spk layout): the next block starts after it, zeros padded to 8
        const uint32_t end = at[b] + 16 + (size[b] + 7u & ~7u);
        CHECK(b + 1 == nb ? end == n : end == at[b + 1]);
    }
    // subgraph config: 0xb000003c, five properties (the stock ACDB's, the two unnamed included)
    const uint8_t *sg = buf + at[0] + 16;
    CHECK(le32(sg) == 1 && le32(sg + 4) == MIC_NS_SG && le32(sg + 8) == 5);
    CHECK(le32(sg + 12) == 0x0800100e && le32(sg + 16) == 4 && le32(sg + 20) == 1);                 // perf low power
    CHECK(le32(sg + 24) == 0x0800100f && le32(sg + 28) == 4 && le32(sg + 32) == 1);                 // direction TX
    CHECK(le32(sg + 36) == 0x08001010 && le32(sg + 40) == 4 && le32(sg + 44) == 0xffffffffu);       // scenario any
    CHECK(le32(sg + 48) == 0x08001374 && le32(sg + 52) == 8 && le32(sg + 56) == 0x100000 && le32(sg + 60) == 0x10);
    CHECK(le32(sg + 64) == 0x08001531 && le32(sg + 68) == 4 && le32(sg + 72) == 0x10);
    // container config: 0xe0000048, seven properties (capability SC, the stock position, stack, domain, heap, parent, peer heap)
    const uint8_t *co = buf + at[1] + 16;
    CHECK(le32(co) == 1 && le32(co + 4) == MIC_NS_CONT && le32(co + 8) == 7);
    CHECK(le32(co + 12) == 0x08001011 && le32(co + 16) == 8 && le32(co + 20) == 1 && le32(co + 24) == 0x0b001000);
    CHECK(le32(co + 28) == 0x08001012 && le32(co + 32) == 4 && le32(co + 36) == 3);
    CHECK(le32(co + 40) == 0x08001013 && le32(co + 44) == 4 && le32(co + 48) == 0xc400);
    CHECK(le32(co + 52) == 0x08001014 && le32(co + 56) == 4 && le32(co + 60) == 2);
    CHECK(le32(co + 64) == 0x08001174 && le32(co + 68) == 4 && le32(co + 72) == 1);
    CHECK(le32(co + 76) == 0x080010cb && le32(co + 80) == 4 && le32(co + 84) == 0xffffffffu);
    CHECK(le32(co + 88) == 0x0800124d && le32(co + 92) == 4 && le32(co + 96) == 1);
    // module list: one container, the fourteen instances in the ACDB's order
    static const uint32_t kMods[14][2] = {
        {0x07001015, 0x417a}, {0x07001015, 0x417b}, {0x07001028, 0x417c}, {0x0700101a, 0x417d}, {0x0700101a, 0x417e},
        {0x0700101a, 0x417f}, {0x07001033, 0x4180}, {0x07001002, 0x43e7}, {0x07001068, 0x43e8}, {0x07001014, 0x43e9},
        {0x07001014, 0x43ea}, {0x07001014, 0x43eb}, {0x07001017, 0x43ec}, {0x07001011, 0x46fb},
    };
    const uint8_t *ml = buf + at[2] + 16;
    CHECK(le32(ml) == 1 && le32(ml + 4) == MIC_NS_SG && le32(ml + 8) == MIC_NS_CONT && le32(ml + 12) == 14);
    for (unsigned k = 0; k < 14; ++k)
        CHECK(le32(ml + 16 + 8 * k) == kMods[k][0] && le32(ml + 16 + 8 * k + 4) == kMods[k][1]);
    // ports
    static const uint32_t kPorts[14][2] = {{1, 1}, {1, 1}, {2, 2}, {1, 1}, {1, 1}, {1, 1}, {2, 1}, {1, 1}, {1, 1}, {1, 1}, {1, 1}, {1, 1}, {1, 1}, {1, 3}};
    const uint8_t *mp = buf + at[3] + 16;
    CHECK(le32(mp) == 14);
    for (unsigned k = 0; k < 14; ++k) {
        const uint8_t *e = mp + 4 + 24 * k;
        CHECK(le32(e) == kMods[k][1] && le32(e + 4) == 1 && le32(e + 8) == 0x08001015 && le32(e + 12) == 8 &&
              le32(e + 16) == kPorts[k][0] && le32(e + 20) == kPorts[k][1]);
    }
    // links: the subgraph's fourteen in the ACDB's order, then the two cross-graph ones
    static const uint32_t kLinks[16][4] = {
        {0x417b, 1, 0x417c, 4}, {0x417c, 1, 0x417d, 2}, {0x417c, 3, 0x417e, 2}, {0x417d, 1, 0x4180, 2}, {0x417e, 1, 0x4180, 4},
        {0x417a, 1, 0x43e9, 2}, {0x43e9, 1, 0x43e7, 2}, {0x43e7, 1, 0x43ea, 2}, {0x43ea, 1, 0x417c, 2}, {0x43eb, 1, 0x43e8, 2},
        {0x43e8, 1, 0x43ec, 2}, {0x43ec, 1, 0x417f, 2}, {0x4180, 1, 0x43eb, 2}, {0x417f, 1, 0x46fb, 2},
        {AR_IID_MIC_LOG, 1, 0x417a, 2}, {0x46fb, 1, AR_IID_CAP_LOG, 2},
    };
    const uint8_t *mc = buf + at[4] + 16;
    CHECK(le32(mc) == 16);
    for (unsigned k = 0; k < 16; ++k)
        CHECK(le32(mc + 4 + 16 * k) == kLinks[k][0] && le32(mc + 4 + 16 * k + 4) == kLinks[k][1] &&
              le32(mc + 4 + 16 * k + 8) == kLinks[k][2] && le32(mc + 4 + 16 * k + 12) == kLinks[k][3]);
    CHECK(mic_ns_open_payload(buf, 64) == 0);   // does not fit
    printf("open payload: %u checks\n", checks);
}

static void testMfc(void)
{
    uint8_t buf[GPR_MAX_PACKET];
    const ArFormat f = {48000, 16, 2};
    const uint32_t n = mic_ns_mfc_config(buf, sizeof buf, AR_PORT_APM, 0x1234, &f);
    CHECK(n == 24 + 16 + 16 + 16);   // GPR header, APM command header, one block: its header, the 12-byte body, zeros to 8... to 4
    GprPacket p;
    CHECK(gpr_decode(buf, n, &p) == GprOk && p.opcode == AR_OP_SET_CFG && p.token == 0x1234 && p.dst_port == AR_APM_IID);
    const uint8_t *d = p.payload;
    CHECK(le32(d + 12) == 32 && le32(d + 16) == MIC_NS_IID_MFC_IN && le32(d + 20) == MIC_NS_PID_MFC_OUTPUT && le32(d + 24) == 12);
    CHECK(le32(d + 32) == 48000 && le16(d + 36) == 16 && le16(d + 38) == 2 && le16(d + 40) == AR_CH_FL && le16(d + 42) == AR_CH_FR);
    const ArFormat bad[] = {{44100, 16, 2}, {48000, 32, 2}, {48000, 16, 4}};
    for (unsigned i = 0; i < N(bad); ++i) CHECK(mic_ns_mfc_config(buf, sizeof buf, AR_PORT_APM, 1, &bad[i]) == 0);
    CHECK(mic_ns_mfc_config(buf, 8, AR_PORT_APM, 1, &f) == 0);   // does not fit
    printf("mfc config: %u checks\n", checks);
}

static void testDirect(void)
{
    uint8_t a[GPR_MAX_PACKET], b[GPR_MAX_PACKET];
    const uint32_t na = ar_open_capture_stream(a, sizeof a, AR_PORT_APM, 1), nb = ar_open_capture_stream_direct(b, sizeof b, AR_PORT_APM, 1);
    CHECK(na == nb + 16);   // one 16-byte link fewer
    uint32_t pid[8], at[8], size[8];
    GprPacket p;
    CHECK(gpr_decode(b, nb, &p) == GprOk && p.opcode == AR_OP_GRAPH_OPEN);
    const unsigned n = blocks(p.payload + 16, p.payload_bytes - 16, pid, at, size);
    CHECK(n == 5);
    const uint8_t *ml = p.payload + 16 + at[2] + 16;
    CHECK(le32(ml + 12) == 5);                       // the same five modules
    const uint8_t *mc = p.payload + 16 + at[4] + 16;
    CHECK(le32(mc) == 4);                            // the MIC_LOG -> CAP_LOG link gone (the device-pp names it)
    CHECK(le32(mc + 4) == AR_IID_CAP_LOG && le32(mc + 4 + 4) == 1 && le32(mc + 4 + 8) == AR_IID_CAP_MFC && le32(mc + 4 + 12) == 2);
    for (unsigned k = 0; k < 4; ++k) CHECK(le32(mc + 4 + 16 * k) != AR_IID_MIC_LOG);
    CHECK(gpr_decode(a, na, &p) == GprOk);
    CHECK(le32(p.payload + 16 + at[4] + 16) == 5);   // the passthrough open still carries it
    printf("direct capture open: %u checks\n", checks);
}

// -------------------------------------------------------------------------------------------------------- the DSP model
#define REGION_PHYS 0x10000000u
#define STREAM_ID 1u
#define HANDLE 0x55u
static uint8_t g_area[AUDIO_DMA_MIC_NS_PARAM_BYTES];
static MicNsState g_st;
static int g_va_calls;
static int va_on_stub(void *o) {(void)o; ++g_va_calls; return 0;}
static int va_off_stub(void *o) {(void)o; --g_va_calls; return 0;}

static uint8_t g_seen[N(kStock)];
static unsigned g_seen_sum, g_oob_ok, g_mfc_cfg, g_direct_open, g_area_checked;
static uint64_t g_dsp_base;

static void mark_seen(uint32_t iid, uint32_t pid, const uint8_t *data, uint32_t size)
{
    if (iid == MIC_NS_IID_MFC_IN && pid == MIC_NS_PID_MFC_OUTPUT) {
        CHECK(size == 12 && le32(data) == 48000 && le16(data + 4) == 16 && le16(data + 6) == 2);
        ++g_mfc_cfg;
        return;
    }
    int found = -1;
    for (unsigned i = 0; i < N(kStock); ++i)
        if (kStock[i].iid == iid && kStock[i].pid == pid) {found = (int)i; break;}
    CHECK(found >= 0);
    CHECK((unsigned)found < N(kStock) && size == kStock[found].size && !g_seen[found]);
    for (uint32_t b = 0; b < size; ++b)
        CHECK(data[b] == (kStock[found].fixed ? kStock[found].fixed[b % 4] : (uint8_t)(found * 7 + b * 13)));
    g_seen[found] = 1;
    ++g_seen_sum;
}

struct Dsp {int fail_at, timeout_at; uint32_t fail_status; unsigned commands;};
static uint32_t answer(const uint8_t *q, uint32_t n, uint8_t *out, uint32_t status)
{
    GprPacket p, r;
    CHECK(gpr_decode(q, n, &p) == GprOk);
    memset(&r, 0, sizeof r);
    r.dst_domain = p.src_domain; r.src_domain = p.dst_domain; r.src_port = p.dst_port; r.dst_port = p.src_port; r.token = p.token;
    uint32_t w[2] = {p.opcode, status};
    if (p.opcode == AR_OP_GRAPH_OPEN && !status && (le32(p.payload) || le32(p.payload + 4))) {
        // out of band: the payload lives in the mapped parameter area; the device-pp's open must be there byte for byte
        const uint64_t at = le32(p.payload) | (uint64_t)le32(p.payload + 4) << 32;
        const uint32_t handle = le32(p.payload + 8), bytes = le32(p.payload + 12);
        CHECK(at == g_dsp_base + AUDIO_DMA_MIC_NS_PARAM && handle == HANDLE);
        uint8_t want[2048];
        const uint32_t want_n = mic_ns_open_payload(want, sizeof want);
        CHECK(bytes == want_n && g_area_checked == 0 && !memcmp(g_area, want, want_n));
        ++g_area_checked;
    }
    if (p.opcode == AR_OP_SET_CFG && !status) {
        const uint8_t *d = p.payload;
        if (le32(d) || le32(d + 4)) {   // out of band: address + handle, then the size
            const uint64_t at = le32(d) | (uint64_t)le32(d + 4) << 32;
            const uint32_t bytes = le32(d + 12);
            CHECK(at > g_dsp_base + AUDIO_DMA_MIC_NS_PARAM && le32(d + 8) == HANDLE);
            uint32_t pids[64], ats[64], sizes[64];
            const uint32_t off = (uint32_t)(at - g_dsp_base - AUDIO_DMA_MIC_NS_PARAM);
            const unsigned nb = blocks(g_area + off, bytes, pids, ats, sizes);
            CHECK(nb == 1);
            mark_seen(le32(g_area + off + ats[0]), le32(g_area + off + ats[0] + 4), g_area + off + ats[0] + 16, sizes[0]);
            ++g_oob_ok;
        } else {
            uint32_t pids[64], ats[64], sizes[64];
            const unsigned nb = blocks(d + 16, p.payload_bytes - 16, pids, ats, sizes);
            CHECK(nb >= 1);
            // only the device-pp parameter batches are tracked (mark_seen takes the input MFC's own format too); the driver's
            // mic and capture configurations (0x6080, 0x6081, 0x6020..) are not device-pp parameters
            int ours = 1;
            for (unsigned b = 0; b < nb; ++b) ours &= mic_ns_iid(le32(d + 16 + ats[b])) != 0;
            if (ours)
                for (unsigned b = 0; b < nb; ++b)
                    mark_seen(le32(d + 16 + ats[b]), le32(d + 16 + ats[b] + 4), d + 16 + ats[b] + 16, sizes[b]);
        }
    }
    if (p.opcode == AR_OP_MEM_MAP && !status) {r.opcode = AR_OP_MEM_MAP_DONE; w[0] = HANDLE; return gpr_encode(out, GPR_MAX_PACKET, &r, w, 4);}
    if (p.opcode == AR_OP_PRM_REQUEST) r.opcode = AR_OP_PRM_REQUEST_DONE;
    else if (p.opcode == AR_OP_PRM_RELEASE) r.opcode = AR_OP_PRM_RELEASE_DONE;
    else r.opcode = GPR_OP_BASIC_RESULT;
    return gpr_encode(out, GPR_MAX_PACKET, &r, w, 8);
}

static char g_lines[80][96];
static unsigned g_lines_n;
static void note(const char *s) {if (g_lines_n < N(g_lines)) snprintf(g_lines[g_lines_n++], sizeof g_lines[0], "%s", s);}
static void drive(ArSeq *s, struct Dsp *d)
{
    uint8_t pkt[GPR_MAX_PACKET], rsp[GPR_MAX_PACKET];
    for (unsigned guard = 0; guard < 200; ++guard) {
        const uint32_t n = ar_seq_next(s, pkt, sizeof pkt);
        if (!n) return;
        char line[96];
        if (s->pending_undo) snprintf(line, sizeof line, "undo %s", ar_seq_step_name(s, (int)s->undo_next));
        else snprintf(line, sizeof line, "%s", ar_seq_step_name(s, (int)s->done));
        note(line);
        const int k = (int)d->commands++;
        if (k == d->timeout_at) {ar_seq_timeout(s); continue;}
        const uint32_t m = answer(pkt, n, rsp, k == d->fail_at ? d->fail_status : 0);
        CHECK(ar_seq_receive(s, rsp, m) != ArSeqIgnored);
    }
    CHECK(0);
}

static MicNsPlan g_p;
static int make_plan(void)
{
    const char *why = 0;
    memset(&g_st, 0, sizeof g_st);
    g_st.ns = g_ns;   // the parsed file, as audio_live_init keeps it in the owner's MicNsState
    memset(&g_p, 0, sizeof g_p);
    g_p.ns = &g_st.ns;
    ar_mic_defaults(&g_p.mic);
    g_p.mic.buffer_phys = REGION_PHYS + AUDIO_DMA_MIC;
    g_p.mic.buffer_bytes = AUDIO_MIC_SLOTS * AUDIO_MIC_PERIOD_BYTES;
    g_p.mic.owner = &g_st;
    g_p.mic.va_on = va_on_stub;
    g_p.mic.va_off = va_off_stub;
    g_p.dma_phys = REGION_PHYS;
    g_p.dma_bytes = AUDIO_DMA_BYTES;
    memset(g_area, 0xcc, sizeof g_area);
    return ar_mic_ns_plan_init(&g_p, g_area, sizeof g_area, &why);
}

static void reset_seen(void)
{
    memset(g_seen, 0, sizeof g_seen);
    g_seen_sum = g_oob_ok = g_mfc_cfg = g_direct_open = g_area_checked = 0;
    g_va_calls = 0;
    g_lines_n = 0;
}
static uint64_t dsp_base(void)
{
    uint64_t base;
    CHECK(!ar_dsp_address(REGION_PHYS, STREAM_ID, &base));
    return base;
}

// The plan's forward names in order; the chunk steps expand to their in-band/out-of-band ones.
static void expected_up(char names[][128], unsigned *count)
{
    unsigned n = 0;
    snprintf(names[n++], 128, "LPASS macro vote");
    snprintf(names[n++], 128, "LPASS digital codec vote");
    snprintf(names[n++], 128, "VA macro mclk 19.2 MHz (TX core mclk)");
    snprintf(names[n++], 128, "map the audio slice (periods, parameter area, capture periods)");
    snprintf(names[n++], 128, "open mic device graph");
    snprintf(names[n++], 128, "mic device VA TX0 codec DMA");
    snprintf(names[n++], 128, "mic device logger");
    snprintf(names[n++], 128, "open Endfire device-pp graph b000003c (out of band)");
    for (unsigned k = 0; k < g_p.chunks; ++k)
        snprintf(names[n++], 128, "%s", g_p.chunk[k].oob ? "device-pp parameter (out of band)" : "device-pp parameters (in band)");
    snprintf(names[n++], 128, "device-pp: input MFC 0x417a out 48 kHz / 16 bit / FL FR");
    snprintf(names[n++], 128, "open capture stream graph (through the device-pp)");
    snprintf(names[n++], 128, "capture MFC, converter and encoder");
    snprintf(names[n++], 128, "capture logger");
    snprintf(names[n++], 128, "prepare mic device");
    snprintf(names[n++], 128, "prepare device-pp");
    snprintf(names[n++], 128, "prepare capture");
    snprintf(names[n++], 128, "VA macro DMIC route into DEC0/DEC1");
    snprintf(names[n++], 128, "start mic device");
    snprintf(names[n++], 128, "start device-pp");
    snprintf(names[n++], 128, "start capture");
    *count = n;
}

static void testPlan(void)
{
    make_ns(kStock, N(kStock));
    CHECK(make_plan() == 0);
    g_dsp_base = dsp_base();
    CHECK(g_p.step_count == g_p.chunks + 19 && g_p.chunks == 9 && g_p.oob_chunks == 2);   // the stock file's 54 entries: 7 in-band batches, 2 models out of band
    CHECK(g_p.open_offset == 0 && g_p.open_bytes && g_p.staged <= AUDIO_DMA_MIC_NS_PARAM_BYTES);
    CHECK(g_p.chunk[0].oob == 0 && g_p.chunk[g_p.chunks - 1].first < N(kStock));
    CHECK(ar_mic_ns_address(&g_p, 0) == g_dsp_base + AUDIO_DMA_MIC_NS_PARAM);   // mic-ns1's own area, never the speaker protection's
    CHECK(g_dsp_base + AUDIO_DMA_MIC_NS_PARAM >= g_dsp_base + AUDIO_DMA_PARAM + AUDIO_DMA_PARAM_BYTES);   // disjoint from it
    char names[48][128];
    unsigned want;
    expected_up(names, &want);
    CHECK(want == g_p.step_count);
    for (unsigned i = 0; i < want; ++i) CHECK(g_p.steps[i].name && !strcmp(g_p.steps[i].name, names[i]));
    // the VA route step is a local action: no packet, no line; the packets are the other steps, in order
    char lines[48][128];
    unsigned lines_want = 0;
    for (unsigned i = 0; i < want; ++i)
        if (!g_p.steps[i].local) snprintf(lines[lines_want++], 128, "%s", names[i]);
    CHECK(lines_want == want - 1);
    ArSeq s;
    reset_seen();
    ar_seq_init(&s, g_p.steps, g_p.step_count, AR_PORT_APM, AR_PORT_PRM, 0x8000, &g_p);
    struct Dsp d = {-1, -1, 0, 0};
    drive(&s, &d);
    CHECK(s.state == ArSeqUp && s.handle == HANDLE && g_seen_sum == N(kStock) && g_mfc_cfg == 1 && g_area_checked == 1 &&
          g_oob_ok == 2 && g_va_calls == 1);
    CHECK(g_lines_n == lines_want);
    for (unsigned i = 0; i < lines_want; ++i) CHECK(!strcmp(g_lines[i], lines[i]));
    // the stop: undone in exact reverse; the device-pp stopped and closed between the stream and the device
    char undo_lines[48][128];
    unsigned undo_want = 0;
    for (int i = (int)want - 1; i >= 0; --i)
        if (g_p.steps[i].undo) snprintf(undo_lines[undo_want++], 128, "undo %s", g_p.steps[i].name);
    const unsigned up_at = g_lines_n;
    ar_seq_stop(&s);
    drive(&s, &d);
    CHECK(s.state == ArSeqDown && g_lines_n == up_at + undo_want);
    for (unsigned i = 0; i < undo_want; ++i) CHECK(!strcmp(g_lines[up_at + i], undo_lines[i]));
    CHECK(g_va_calls == 0);   // the VA route's local undone too
    printf("plan up/down: %u checks\n", checks);
}

// The duplex-hold prefixes of the device-pp plan, EXECUTED (a held plan's steps start at steps + skip: its sequence's step index
// is into the shifted array while the chunk table indexes the full plan — regression for the chunk[-1] read of the held plans).
static void testHeld(void)
{
    make_ns(kStock, N(kStock));
    CHECK(make_plan() == 0);
    g_dsp_base = dsp_base();
    const unsigned masks[2] = {AR_HOLD_VOTES, AR_HOLD_VOTES | AR_HOLD_MCLK};
    for (unsigned m = 0; m < N(masks); ++m) {
        const unsigned mask = masks[m];
        unsigned count;
        const ArStep *steps = ar_mic_ns_steps_held(&g_p, mask, &count);
        CHECK(steps && count == g_p.step_count - (mask == AR_HOLD_VOTES ? 2u : 3u));
        ArSeq s;
        reset_seen();
        ar_seq_init(&s, steps, count, AR_PORT_APM, AR_PORT_PRM, 0x8000, &g_p);
        struct Dsp d = {-1, -1, 0, 0};
        drive(&s, &d);
        CHECK(s.state == ArSeqUp && s.handle == HANDLE && s.undo_errors == 0);
        // every file parameter arrived exactly once (in band or out of band), the MFC's format, both models out of band
        CHECK(g_seen_sum == N(kStock) && g_mfc_cfg == 1 && g_oob_ok == 2 && g_area_checked == 1 && g_va_calls == 1);
        // and the held plan stops clean again (the undo of a held plan indexes the full plan's steps in reverse)
        ar_seq_stop(&s);
        drive(&s, &d);
        CHECK(s.state == ArSeqDown && s.undo_errors == 0 && g_va_calls == 0);
    }
    CHECK(!ar_mic_ns_steps_held(&g_p, 4, &(unsigned){0}));
    printf("held plans: %u checks\n", checks);
}

// The steps [0, fail) done before the refusal at `fail`: the undone ones are those of them that have an undo, in reverse.
static void testFail(int fail)
{
    make_ns(kStock, N(kStock));
    CHECK(make_plan() == 0);
    g_dsp_base = dsp_base();
    // the failed command is the plan's (fail+1)th packet; the failed STEP is that command's (a local step produces none)
    unsigned cmds = 0, step = 0;
    for (; step < g_p.step_count; ++step) {
        cmds += g_p.steps[step].build != 0;
        if (cmds == (unsigned)fail + 1) break;
    }
    CHECK(step < g_p.step_count);
    ArSeq s;
    reset_seen();
    ar_seq_init(&s, g_p.steps, g_p.step_count, AR_PORT_APM, AR_PORT_PRM, 0x8000, &g_p);
    struct Dsp d = {fail, -1, 0x1, 0};
    drive(&s, &d);
    CHECK(s.state == ArSeqFailed && s.failed_step == (int)step);
    // every undone line is "undo <name>" of the steps undone, in reverse order
    unsigned undone = 0, undo_total = 0;
    for (int i = (int)step - 1; i >= 0; --i) undo_total += g_p.steps[i].undo != 0;
    CHECK(g_lines_n >= undo_total);
    const unsigned first_undo = g_lines_n - undo_total;
    for (int i = (int)step - 1; i >= 0; --i) {
        const ArStep *st = &g_p.steps[i];
        if (!st->undo) continue;
        char want_line[128];
        snprintf(want_line, sizeof want_line, "undo %s", st->name);
        if (strcmp(g_lines[first_undo + undone], want_line))
            fprintf(stderr, "fail %d undone %u got [%s] want [%s] lines %u\n", fail, undone, g_lines[first_undo + undone],
                    want_line, g_lines_n);
        CHECK(!strcmp(g_lines[first_undo + undone], want_line));
        ++undone;
    }
    // a fresh plan builds and runs after the failure (the Mic's fallback retry re-inits the same state struct)
    reset_seen();
    CHECK(make_plan() == 0);
    ar_seq_init(&s, g_p.steps, g_p.step_count, AR_PORT_APM, AR_PORT_PRM, 0x9000, &g_p);
    struct Dsp ok = {-1, -1, 0, 0};
    drive(&s, &ok);
    CHECK(s.state == ArSeqUp && g_seen_sum == N(kStock) && g_va_calls == 1);
    printf("fail at %d: %u checks\n", fail, checks);
}

static void testPassthrough(void)
{
    unsigned count, prepared;
    const ArStep *steps = ar_mic_live_steps(&count);
    static const char *const kNames[] = {
        "LPASS macro vote", "LPASS digital codec vote", "VA macro mclk 19.2 MHz (TX core mclk)",
        "open mic device graph", "mic device VA TX0 codec DMA", "mic device logger",
        "open capture stream graph", "capture MFC, converter and encoder", "capture logger", "map the capture buffer",
        "prepare mic device", "prepare capture", "VA macro DMIC route into DEC0/DEC1", "start mic device", "start capture",
    };
    CHECK(count == N(kNames) && count == 15);
    for (unsigned i = 0; i < count; ++i) CHECK(steps[i].name && !strcmp(steps[i].name, kNames[i]));
    for (unsigned i = 0; i < count; ++i) CHECK(!strstr(steps[i].name, "device-pp"));   // untouched by mic-ns1
    (void)ar_mic_steps(&count, &prepared);
    CHECK(count == 14 && prepared == 12);   // the level-6 prefix of the same passthrough plan
    // the held prefixes still work
    unsigned held, live_count = 15;
    const ArStep *h = ar_mic_live_steps_held(AR_HOLD_VOTES, &held);
    CHECK(h == steps + 2 && held == live_count - 2);   // the two votes skipped, the mclk this plan's own
    h = ar_mic_live_steps_held(AR_HOLD_VOTES | AR_HOLD_MCLK, &held);
    CHECK(h == steps + 3 && held == live_count - 3);
    CHECK(!ar_mic_live_steps_held(4, &held) && !held);
    // the device-pp plan without a valid file, and the held prefixes of a built one
    const char *why = 0;
    memset(&g_st, 0, sizeof g_st);
    g_p.ns = &g_st.ns;
    g_st.ns.have = 0;
    CHECK(ar_mic_ns_plan_init(&g_p, g_area, sizeof g_area, &why) == -1 && why && strstr(why, "not valid"));
    make_ns(kStock, N(kStock));
    CHECK(make_plan() == 0);
    unsigned ncnt;
    const ArStep *ns = ar_mic_ns_steps_held(&g_p, AR_HOLD_VOTES, &ncnt);
    CHECK(ns == g_p.steps + 2 && ncnt == g_p.step_count - 2 && !strcmp(ns[0].name, "VA macro mclk 19.2 MHz (TX core mclk)"));
    ns = ar_mic_ns_steps_held(&g_p, AR_HOLD_VOTES | AR_HOLD_MCLK, &ncnt);
    CHECK(ns == g_p.steps + 3 && ncnt == g_p.step_count - 3);
    CHECK(!ar_mic_ns_steps_held(&g_p, 4, &ncnt) && !ncnt);
    CHECK(MIC_NS_MAX_STEPS <= AR_SEQ_TOKEN_SPAN / 2u);   // one token range per attempt, like every plan of AudioLive
    printf("passthrough control: %u checks\n", checks);
}

int main(void)
{
    testFile();
    testOpen();
    testMfc();
    testDirect();
    testPlan();
    testHeld();
    testFail(7);    // the device-pp GRAPH_OPEN refused
    unsigned start_ns = 0;
    for (unsigned i = 0; i < g_p.step_count && strcmp(g_p.steps[i].name, "start device-pp"); ++i)
        start_ns += g_p.steps[i].build != 0;   // locals produce no packet, the DSP counts commands
    testFail((int)start_ns);        // its START refused
    testFail(0);                    // the first PRM request refused
    testPassthrough();
    printf("PASS micns_dsp_host: %u checks\n", checks);
    return 0;
}
