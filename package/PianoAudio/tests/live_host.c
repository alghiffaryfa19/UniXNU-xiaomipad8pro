// SPDX-License-Identifier: GPL-2.0-or-later
// Host tests of levels 8-10 (AudioLive.c) in simulated time, after the real session (AudioSession.c, levels 4-6 with keep) handed
// the hardware over, against models of the DSP (PRM clocks and votes, the APM's graphs, two maps, the speaker's shared memory
// endpoint playing one 10 ms buffer after another on its own clock, the capture endpoint filling one), the four amplifiers on
// their bus and reset lines, the VA macro's DMIC path, and both macOS devices' engine threads (5 ms periods on the host clock):
//   - the commands of each plan in order, never two plan commands in flight at once (over both plans), from the port set's ports;
//   - speaker safety at every amplifier write and every buffer the DSP plays: no amplifier powered up but while the bit clock and
//     both speaker graphs run, none unmuted before four periods of the stream came back, no unmuted gain above the level's cap
//     (160 at level 8, 231 at 9), no gain above 231 ever, no sample above the level's ceiling, no slot changed while the DSP has
//     it, (in the clean runs) no sound played while an amplifier is muted (the fades come first), the amplifiers down before a
//     speaker graph stops and held in reset at the end;
//   - a device that plays only silence never brings anything up; sound brings the path up within a few hundred ms; silence, a
//     stopped device and the master mute take it down after idle_ms; a sound within the hold keeps it up;
//   - the clocks: the device 200 ppm fast or slow against the DSP: single frames slip, no underrun, the ring never overflows;
//   - the master volume ramps (no step above AUDIO_VOLUME_STEP a period); level 9's ceiling and gain;
//   - a refused period, an amplifier whose status changes, a plan step refused or unanswered: that path off for the boot; late
//     periods: down and back, the third time off; quiet: down and back; a fatal report: no command any more, everything held;
//   - the Mic (level 10): the capture plan with the VA macro's DMIC path between the prepares and the starts (and undone after the
//     stops), the two channels mixed to mono after the first 100 ms, both paths at once.
//   cc -std=c11 -Wall -Wextra -Werror live_host.c ../AudioLive.c ../AudioSession.c ../AudioAmps.c ../Fs19xx.c ../AudioSha256.c \
//      ../AudioSequence.c ../PianoAudioReach.c ../PianoGpr.c ../AudioSafety.c ../AudioDspLink.c -lm && ./a.out
#include <math.h>
#include <stdarg.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../AudioLive.h"
#include "../AudioPower.h"
#include "../PianoGpr.h"
#include "synthetic_fsm.h"

static unsigned checks;
static void dump(void);
static void engine(void);
static void deliver(int to_live);
static unsigned g_status_read_us, g_status_fail_at, g_loaded_reads;
/* loaded reads g_status_fail_at .. +g_status_fail_n-1 fail on the bus (and set every amp's STATUS inject, when given); so does
 * g_status_fail_at2 (a later, separate failure) */
static unsigned g_status_fail_n = 1, g_status_fail_at2;
static uint16_t g_status_fail_inject;
static void (*g_recovery_poll_last_read)(void);
#define CHECK(x) do {if (!(x)) {dump(); fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1);} ++checks;} while (0)
static uint32_t le32(const uint8_t *p) {return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;}
static void put32(uint8_t *p, uint32_t v) {p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);}

#define DMA_PHYS 0x9da00000ull
#define H_SPK 0x55u
#define H_MIC 0x77u
#define MAX_PERIODS 20000

struct Answer {uint64_t due_us; uint32_t n; int read_slot, plan; uint8_t b[96];};
struct Amp {uint8_t address; int present, released; uint16_t reg[256]; uint16_t inject;};
struct World {
    uint64_t now_us;
    // ---- the DSP
    struct Answer q[1024];
    unsigned nq;
    char cmd[1024][40];
    unsigned ncmd, outstanding;
    const char *fail_match;           // matching commands after fail_after, up to fail_limit: refused or, with drop, lost
    unsigned fail_after;
    unsigned failures_injected, fail_limit;
    int drop;
    uint32_t fail_status;
    unsigned writes, write_dones, reads, read_dones;
    int write_error_at, drop_writes_from, drop_writes_until;   // WRITEs by count: refused with status 5; not answered in [from, until)
    int drop_reads_from, drop_reads_until;                     // READs by count never answered in [from, until) (a late Mic period)
    double dsp_ppm;                   // the DSP's clock against the host's
    uint64_t play_until_us, cap_until_us;
    unsigned queue_gaps, max_monitor_reads;
    int clock_on, vi_clock, va_votes, va_mclk, dev_started, str_started, mic_started, cap_started, mic_prepared, cap_prepared;
    int vote_on[4];                   // per hardware core: one owner (a second request of a held vote is a violation)
    unsigned prm_while_playing;       // duplex-hold1: PRM requests/releases of the VA clocks while the speaker stream graph runs
    int map_spk, map_mic;
    // the speaker-protection pair (AudioSpkProt.h)
    int vi_open, vi_started, prot_dev_open, re25_sets, oob_cfgs;
    unsigned vbat_sets, live_gets;
    struct Answer live_reply;
    // MIPLAY (AudioSpkProt.h): its graph's state, the driver's configuration and the monitor's pregain updates
    int str_open, mip_open, mip_started, mip_rotation;
    unsigned mip_cfgs, preg_sets;
    // mic-ns1 (AudioMicNs.h): the Endfire device-pp subgraph's state between the mic device and the capture stream
    int ns_open, ns_started;
    unsigned ns_opens, ns_mfc, ns_oob;
    int32_t mip_preg, preg_last;
    uint32_t vbat_uv;
    unsigned stream_dones;
    uint8_t slot_copy[AUDIO_SPK_SLOTS][AUDIO_SPK_PERIOD_BYTES];
    int slot_busy[AUDIO_SPK_SLOTS];
    int capture_short;
    uint64_t cap_bytes;
    uint64_t cap_k;                   // the capture signal's sample counter
    // ---- what was played
    uint64_t played_periods, sound_periods, first_sound_played_us;
    int32_t peak, period_peak[MAX_PERIODS];
    uint32_t period_at[MAX_PERIODS];
    unsigned nperiods;
    // ---- the amplifiers, the pins, the VA macro
    struct Amp amp[4];
    unsigned power_ups, unmutes, transfers, gain_cap, gain_writes;
    int pins_on, va_on, va_calls;
    // ---- the devices' engines
    int out_running, in_running, sound_on, strict;
    int16_t amplitude;
    double phase, engine_ppm;
    double next_out_us, next_in_us;
    int hal_replay;
    uint32_t hal_mode, hal_io, hal_next, hal_read;
    double hal_origin_us;
    uint32_t steady_periods, steady_sound;
    uint64_t first_sound_offered_us;
    int wake;
    unsigned wakes;
    uint64_t mic_frames, mic_ok, mic_bad;
    int16_t mic_peak;
    // ---- PianoPower's health
    AdgObservation o;
    int off;
    unsigned sends_after_off, send_calls;
    int queue_full_every;
    // ---- what went wrong
    unsigned violations;
    char violation[200];
    char lines[8000][240];
    unsigned nlines;
};
static struct World w;
static int16_t hal_ring[PIANO_AUDIO_RING_FRAMES * 2u];
static AudioLiveShared sh;
static int16_t g_out_ring[AUDIO_LIVE_RING * 2], g_in_ring[AUDIO_LIVE_MIC_RING * AUDIO_LIVE_MIC_MAX_CHANNELS];
static AudioSession session;
static AudioLive live;
static AudioLedger live_ledger;
static AudioDspGuard guard;
static uint8_t preset[4096];
static uint8_t g_dma[AUDIO_DMA_BYTES];   // the audio slice the kernel maps
static unsigned preset_bytes;
static uint32_t g_t0;                // the live paths' start (ms)
static double g_ppm;                 // the next run's device clock against the DSP's
static const char *g_fail;           // the next run's failing live command (refused, or lost with g_drop)
static int g_drop, g_queue_full;
static unsigned g_fail_limit = 1;
static int g_mic_clock;
/* mic-quad1: the scenario's quad capture (piano-audio-mic-quad=1): the model answers READs of the 3840-byte quad period
 * and fills four decimator channels; the engine validates the four-channel delivery (g_quad_ok / g_quad_bad). */
static int g_quad;
static unsigned g_quad_ok, g_quad_bad;
static uint32_t mic_period_bytes(void) {return g_quad ? AUDIO_MIC_PERIOD_BYTES_QUAD : AUDIO_MIC_PERIOD_BYTES;}
/* mic-dual1: the input simulator's channel count (1 the mono mix, 2 the DEC0/DEC1 pair, 4 the quad) and its tallies
 * (genuine decimator pairs; anything else a two-channel read must not see). g_dual_default is the scenario's
 * capture mode: 0 the explicit mono rollback (piano-audio-mic-dual=0) — every legacy contract scenario runs
 * it, so the rollback path stays regression-tested — and 1 the mic-array1 endfire-pair default. */
static unsigned g_in_channels = 1, g_dual_ok, g_dual_bad, g_dual_default;
static uint64_t g_mic_missing;
static unsigned g_wakes;
static int g_mark;
// speaker protection: the synthetic private files the session's ops carry, and the gauge's voltage
static uint8_t g_spk_file[8192], g_spk_re25[16];
static uint32_t g_spk_bytes, g_re25_bytes = 16, g_re25_q12[4] = {27000, 27500, 28000, 28500};
enum {BadLiveHeader = 1, ShortLiveHeader, EmptyLiveData};
static int g_spk, g_spk_files, g_live_header_bad;
// MIPLAY: the synthetic private file, the request
static uint8_t g_mip_file[8192];
static uint32_t g_mip_bytes;
static int g_miplay, g_mip_files;
#define SYN_PREG 0x00030001u
// mic-ns1: the synthetic private file (the NS enable in band, the 4 KiB Endfire model out of band), its entries for the DSP
// model's byte-for-byte decode, and the expected GRAPH_OPEN payload
static uint8_t g_ns_file[8192];
static uint32_t g_ns_file_bytes;
static struct {uint32_t iid, pid, size;} g_ns_entry[2];
static unsigned g_ns_entries;
static uint8_t g_ns_open_want[2048];
static uint32_t g_ns_open_bytes;
static int g_ns_on;
static MicNsState g_ns_state;
static uint32_t g_battery_uv = 4012000;
static uint32_t now_ms(void) {return (uint32_t)(w.now_us / 1000u);}
static uint32_t g_play_ahead_ms;   // duplex-age1: the producer stamps its sound this many ms after the worker's clock

/* Optional adapters for the standalone stress suites. */
static void (*fixture_engine)(void);
static void (*fixture_capture)(int16_t *, uint32_t);
static void (*fixture_write)(void);
static void (*fixture_played)(uint64_t, int32_t);
static int (*fixture_send)(const uint8_t *, uint32_t);
static void (*fixture_receive)(const uint8_t *, uint32_t);
static void (*fixture_poll)(void);
static void (*fixture_live_data)(unsigned, uint32_t *);
static void (*fixture_session_setup)(AudioSessionConfig *);

static void violate(const char *what)
{
    if (!w.violations++) snprintf(w.violation, sizeof w.violation, "%s (at %u ms)", what, now_ms());
}
static void dump(void)
{
    for (uint64_t n = live_ledger.written > AUDIO_LEDGER_CAP ? live_ledger.written - AUDIO_LEDGER_CAP : 0; n < live_ledger.written; ++n) {
        uint64_t e[AUDIO_LEDGER_WORDS];
        if (audio_ledger_get(&live_ledger, n, e))
            fprintf(stderr, "  ledger %llu event %llu ms %llu epoch %llu mode %llu want-out %llu fill %llu->%llu want/got %llu/%llu skips %llu\n",
                (unsigned long long)n, (unsigned long long)e[0], (unsigned long long)e[1], (unsigned long long)e[2], (unsigned long long)e[3],
                (unsigned long long)e[4], (unsigned long long)e[5], (unsigned long long)e[6], (unsigned long long)e[7], (unsigned long long)e[8], (unsigned long long)e[20]);
    }
    const unsigned from = w.nlines > 60 ? w.nlines - 60 : 0;
    for (unsigned i = from; i < w.nlines; ++i) fprintf(stderr, "  | %s\n", w.lines[i]);
    const unsigned c0 = w.ncmd > 60 ? w.ncmd - 60 : 0;
    for (unsigned i = c0; i < w.ncmd; ++i) fprintf(stderr, "  cmd %u: %s\n", i, w.cmd[i]);
    if (w.violations) fprintf(stderr, "  first violation: %s (%u in all)\n", w.violation, w.violations);
}
static void log_line(void *ctx, const char *fmt, ...)
{
    (void)ctx;
    va_list ap;
    va_start(ap, fmt);
    if (w.nlines < 8000) vsnprintf(w.lines[w.nlines++], sizeof w.lines[0], fmt, ap);
    va_end(ap);
    if (getenv("LIVE_LOG")) fprintf(stderr, "[%6u] %s\n", now_ms(), w.nlines ? w.lines[w.nlines - 1] : "");
}
static int logged(const char *needle)
{
    for (unsigned i = 0; i < w.nlines; ++i) if (strstr(w.lines[i], needle)) return 1;
    return 0;
}
static unsigned count_cmd(const char *line, unsigned from)
{
    unsigned n = 0;
    for (unsigned i = from; i < w.ncmd; ++i) n += !strcmp(w.cmd[i], line);
    return n;
}
static void note_cmd(const char *line) {if (w.ncmd < 1024) snprintf(w.cmd[w.ncmd++], sizeof w.cmd[0], "%s", line);}

// ------------------------------------------------------------------------------------------------------- the amplifiers
static int any_powered(void)
{
    for (int i = 0; i < 4; ++i) if (w.amp[i].released && !(w.amp[i].reg[FS19XX_REG_PWRCTRL] & FS19XX_PWRCTRL_PWDN)) return 1;
    return 0;
}
static int all_unmuted(void)
{
    for (int i = 0; i < 4; ++i)
        if (!w.amp[i].released || (w.amp[i].reg[FS19XX_REG_PWRCTRL] & FS19XX_PWRCTRL_PWDN) || (w.amp[i].reg[FS19XX_REG_DACCTRL] & FS19XX_DACCTRL_MUTE_BIT))
            return 0;
    return 1;
}
static int speaker_clock(void) {return w.clock_on || w.vi_clock;}
static void amp_defaults(struct Amp *a)
{
    memset(a->reg, 0, sizeof a->reg);
    a->reg[FS19XX_REG_DEVID] = FS19XX_DEVID; a->reg[FS19XX_REG_REVID] = 0x00b1; a->reg[FS19XX_REG_CHIPINI] = 0x0003;
    a->reg[FS19XX_REG_PWRCTRL] = FS19XX_PWRCTRL_PWDN; a->reg[FS19XX_REG_VOLCTRL] = 0xffc0;
    a->reg[FS19XX_REG_DACCTRL] = FS19XX_DACCTRL_MUTE; a->reg[FS19XX_REG_I2SCTRL] = 0x0003;
}
static void amp_derive(struct Amp *a)
{
    const int on = !(a->reg[FS19XX_REG_PWRCTRL] & FS19XX_PWRCTRL_PWDN) && a->reg[FS19XX_REG_SYSCTRL] == FS19XX_SYSCTRL_ON;
    const int clocked = speaker_clock() && w.dev_started;
    a->reg[FS19XX_REG_DIGSTAT] = on && clocked && a->reg[FS19XX_REG_DACCTRL] == FS19XX_DACCTRL_UNMUTE ? FS19XX_DIGSTAT_DACRUN : 0;
    a->reg[FS19XX_REG_STATUS] = (uint16_t)((clocked ? 0x0040 : 0) | (on && clocked ? 0x0002 : 0) | a->inject);
}
static struct Amp *amp_at(uint8_t address)
{
    for (int i = 0; i < 4; ++i) if (w.amp[i].address == address && w.amp[i].present && w.amp[i].released) return &w.amp[i];
    return 0;
}
static int transfer(void *ctx, uint8_t address, const uint8_t *out, uint32_t out_len, uint8_t *in, uint32_t in_len)
{
    (void)ctx;
    w.transfers++;
    w.now_us += 300;
    if (g_recovery_poll_last_read && in_len == 2 && live.late_recovery_poll && live.status_poll_active &&
        live.status_poll.next + 1u == AUDIO_AMPS * FS19XX_STATUS_FIELDS)
        g_recovery_poll_last_read();
    if (g_status_read_us && in_len == 2 && live.spk_state == LiveRunning && live.unmuted) {
        /* Engine and DSP clocks continue while the owner is on the bus. There
         * is no refill here: completed periods stay free until tick returns. */
        for (unsigned us = 0; us < g_status_read_us; us += 500) {
            w.now_us += 500;
            engine();
            deliver(1);
        }
        ++g_loaded_reads;
        if (g_status_fail_at && g_loaded_reads >= g_status_fail_at && g_loaded_reads < g_status_fail_at + g_status_fail_n) {
            if (g_status_fail_inject) for (int i = 0; i < 4; ++i) w.amp[i].inject = g_status_fail_inject;
            return -1;
        }
        if (g_loaded_reads == g_status_fail_at2) return -1;
    }
    struct Amp *a = amp_at(address);
    if (!a) return -1;
    amp_derive(a);
    if (out_len == 3 && !in_len) {
        const uint8_t reg = out[0];
        const uint16_t v = (uint16_t)(out[1] << 8 | out[2]);
        const int unmuted = !(a->reg[FS19XX_REG_DACCTRL] & FS19XX_DACCTRL_MUTE_BIT);
        // 2026-11-21: 243 (Android's) only while the protection pair's speaker graph is open; 231 otherwise; never above 243
        const int protection_up = w.prot_dev_open && w.vi_started;
        const unsigned cap_now = w.gain_cap == FS19XX_GAIN_CAP && protection_up ? FS19XX_GAIN_CAP_PROTECTED : w.gain_cap;
        if (reg == FS19XX_REG_VOLCTRL) w.gain_writes++;
        if (reg == FS19XX_REG_VOLCTRL && (v >> 8) > FS19XX_GAIN_HARD_LIMIT) violate("an amplifier gain above 243");
        if (reg == FS19XX_REG_VOLCTRL && (v >> 8) > FS19XX_GAIN_CAP && !protection_up) violate("an amplifier gain above 231 without the protection pair");
        if (reg == FS19XX_REG_VOLCTRL && unmuted && (v >> 8) > cap_now) violate("an unmuted amplifier's gain above the level's cap");
        if (reg == FS19XX_REG_DACCTRL && !(v & FS19XX_DACCTRL_MUTE_BIT) && (a->reg[FS19XX_REG_VOLCTRL] >> 8) > cap_now)
            violate("an amplifier unmuted at a gain above the level's cap");
        if (reg == FS19XX_REG_PWRCTRL && !(v & (FS19XX_PWRCTRL_PWDN | FS19XX_PWRCTRL_I2CR))) {
            w.power_ups++;
            if (!speaker_clock() || !w.dev_started || !w.str_started) violate("an amplifier powered up without the bit clock and both graphs");
            if (w.prot_dev_open && !w.vi_started) violate("an amplifier powered up on the protected graph without the V/I graph");
        }
        if (reg == FS19XX_REG_DACCTRL && !(v & FS19XX_DACCTRL_MUTE_BIT)) {
            w.unmutes++;
            if (w.stream_dones < AUDIO_UNMUTE_PERIODS) violate("an amplifier unmuted before four periods of the stream came back");
            if (a->reg[FS19XX_REG_PWRCTRL] & FS19XX_PWRCTRL_PWDN) violate("an amplifier unmuted while powered down");
        }
        if (reg == FS19XX_REG_PWRCTRL && (v & FS19XX_PWRCTRL_I2CR)) {amp_defaults(a); return -1;}
        a->reg[reg] = v;
        amp_derive(a);
        return 0;
    }
    if (out_len == 1 && in_len == 2) {
        in[0] = (uint8_t)(a->reg[out[0]] >> 8); in[1] = (uint8_t)a->reg[out[0]];
        return 0;
    }
    return -1;
}
static void sleep_us(void *ctx, uint32_t us) {(void)ctx; w.now_us += us;}
static const Fs19xxBus bus = {0, transfer, sleep_us};
static int reset_line(void *owner, unsigned slot, int release)
{
    (void)owner;
    if (slot >= 4) return -1;
    struct Amp *a = &w.amp[slot];
    if (release && !a->released) amp_defaults(a);
    if (!release) amp_defaults(a);
    a->released = release;
    return 0;
}

// ------------------------------------------------------------------------------------------------------------- the DSP
static struct Answer *queue(uint64_t due_us, const GprPacket *r, const uint32_t *words, unsigned n)
{
    CHECK(w.nq < 1024);
    struct Answer *a = &w.q[w.nq++];
    a->due_us = due_us;
    a->read_slot = -1;
    a->plan = 0;
    a->n = gpr_encode(a->b, sizeof a->b, r, words, 4 * n);
    CHECK(a->n);
    return a;
}

// An out-of-band payload: the command header names an address in the slice (the region mapped at DMA_PHYS). Two parameter areas,
// one per plan that stages before its first command names the payload: the speaker protection's and mic-ns1's own, each only with
// its plan's map handle (H_SPK / H_MIC) — a payload of one in the other's area cannot be named.
static const uint8_t *oob_payload(const GprPacket *p)
{
    const uint8_t *d = p->payload;
    if (p->payload_bytes != 16 || !le32(d + 8) || (p->opcode != AR_OP_GRAPH_OPEN && p->opcode != AR_OP_SET_CFG && p->opcode != AR_OP_GET_CFG))
        return 0;
    const uint64_t a = le32(d) | (uint64_t)le32(d + 4) << 32;
    const uint32_t lo = (uint32_t)a, bytes = le32(d + 12), handle = le32(d + 8);
    const int spk = lo >= DMA_PHYS + AUDIO_DMA_PARAM && bytes <= AUDIO_DMA_PARAM_BYTES && lo - DMA_PHYS <= AUDIO_DMA_PARAM + AUDIO_DMA_PARAM_BYTES - bytes;
    const int ns = lo >= DMA_PHYS + AUDIO_DMA_MIC_NS_PARAM && bytes <= AUDIO_DMA_MIC_NS_PARAM_BYTES &&
                   lo - DMA_PHYS <= AUDIO_DMA_MIC_NS_PARAM + AUDIO_DMA_MIC_NS_PARAM_BYTES - bytes;
    if (a >> 32 != 1 || a % 32 || spk == ns || (spk ? handle != H_SPK : handle != H_MIC)) {
        violate("an out-of-band payload outside its plan's parameter area or another map");
        return 0;
    }
    return g_dma + (lo - DMA_PHYS);
}

static void describe(const GprPacket *p, char *s, unsigned size)
{
    const uint8_t *d = p->payload;
    const uint8_t *o = oob_payload(p);
    if (o) {
        if (p->opcode == AR_OP_GRAPH_OPEN) snprintf(s, size, "OPEN %#x", le32(o + 20));
        else if (p->opcode == AR_OP_SET_CFG) snprintf(s, size, "CFG %#x %#x oob", le32(o), le32(o + 4));
        else snprintf(s, size, "GET %#x %#x", le32(o), le32(o + 4));
        return;
    }
    if (p->opcode == AR_OP_SET_CFG && le32(d + 16) == SPK_IID_SP_RX) {snprintf(s, size, "CFG 0x4046 %#x", le32(d + 20)); return;}
    switch (p->opcode) {
    case AR_OP_PRM_REQUEST:
        if (le32(d + 20) == 0x08001032u) snprintf(s, size, "PRM VOTE %u", le32(d + 32));
        else snprintf(s, size, "PRM REQ %#x %u", le32(d + 36), le32(d + 40));
        break;
    case AR_OP_PRM_RELEASE:
        if (le32(d + 20) == 0x08001032u) snprintf(s, size, "PRM UNVOTE %u", le32(d + 32));
        else snprintf(s, size, "PRM REL %#x", le32(d + 36));
        break;
    case AR_OP_GRAPH_OPEN: snprintf(s, size, "OPEN %#x", le32(d + 36)); break;
    case AR_OP_GRAPH_PREPARE: snprintf(s, size, "PREPARE %#x", le32(d + 36)); break;
    case AR_OP_GRAPH_START: snprintf(s, size, "START %#x", le32(d + 36)); break;
    case AR_OP_GRAPH_STOP: snprintf(s, size, "STOP %#x", le32(d + 36)); break;
    case AR_OP_GRAPH_CLOSE: snprintf(s, size, "CLOSE %#x", le32(d + 36)); break;
    case AR_OP_SET_CFG: snprintf(s, size, "CFG %#x", le32(d + 16)); break;
    case AR_OP_MEM_MAP: snprintf(s, size, "MAP %#x%08x", le32(d + 12), le32(d + 8)); break;
    case AR_OP_MEM_UNMAP: snprintf(s, size, "UNMAP %#x", le32(d)); break;
    default: snprintf(s, size, "OP %#x", p->opcode);
    }
}

static uint64_t dsp_period_us(void) {return (uint64_t)(10000.0 / (1.0 + w.dsp_ppm * 1e-6) + 0.5);}

static void dsp_write(const GprPacket *p)
{
    const uint8_t *d = p->payload;
    w.writes++;
    if (p->src_port != session.ports->data || p->dst_port != AR_IID_PLAY_SHMEM) violate("a WRITE from the wrong port");
    if (!w.str_started || !w.dev_started || !speaker_clock()) violate("a WRITE without the running graphs");
    const uint64_t address = le32(d) | (uint64_t)le32(d + 4) << 32;
    const uint64_t offset = (address & 0xffffffffu) - DMA_PHYS;
    const unsigned slot = (unsigned)(offset / AUDIO_SPK_PERIOD_BYTES);
    if (address >> 32 != 1 || offset % AUDIO_SPK_PERIOD_BYTES || slot >= AUDIO_SPK_SLOTS || le32(d + 8) != H_SPK || le32(d + 12) != AUDIO_SPK_PERIOD_BYTES) {
        violate("a WRITE of another buffer");
        return;
    }
    if (w.slot_busy[slot]) violate("a WRITE of a slot the DSP still has");
    w.slot_busy[slot] = 1;
    memcpy(w.slot_copy[slot], g_dma + offset, AUDIO_SPK_PERIOD_BYTES);
    if (fixture_write) fixture_write();
    const int k = (int)w.writes;
    if (k >= w.drop_writes_from && k < w.drop_writes_until) {w.slot_busy[slot] = 0; return;}   // never played, never answered
    GprPacket r = {.dst_domain = GPR_DOMAIN_APPS, .src_domain = GPR_DOMAIN_ADSP, .src_port = p->dst_port, .dst_port = p->src_port,
                   .token = p->token, .opcode = AR_OP_WRITE_DONE};
    const uint32_t words[4] = {le32(d), le32(d + 4), le32(d + 8), k == w.write_error_at ? 5u : 0u};
    if (g_status_read_us && live.unmuted && w.out_running && w.play_until_us < w.now_us) ++w.queue_gaps;
    uint64_t at = w.play_until_us > w.now_us ? w.play_until_us : w.now_us;
    at += dsp_period_us();
    w.play_until_us = at;
    struct Answer *a = queue(at, &r, words, 4);
    a->read_slot = -2 - (int)slot;   // a speaker slot to "play" at delivery
}

// The DSP plays a speaker slot when its WRITE_DONE is due.
static void play_slot(unsigned slot, uint64_t due_us)
{
    w.slot_busy[slot] = 0;
    const int16_t *pcm = (const int16_t *)(const void *)w.slot_copy[slot];
    // a slot the kernel changed while the DSP had it, but for zeros (a stop for trouble zeroes the buffer at once)
    const uint8_t *now = g_dma + slot * AUDIO_SPK_PERIOD_BYTES;
    if (memcmp(w.slot_copy[slot], now, AUDIO_SPK_PERIOD_BYTES)) {
        int zeros = 1;
        for (unsigned i = 0; i < AUDIO_SPK_PERIOD_BYTES; ++i) zeros &= !now[i];
        if (!zeros) violate("a slot changed while the DSP had it");
    }
    int32_t peak = 0;
    for (uint32_t i = 0; i < AUDIO_PERIOD_FRAMES * 4; ++i) {
        const int v = abs(pcm[i]);
        if (v > peak) peak = v;
    }
    if (fixture_played) fixture_played(due_us, peak);
    if (peak > live.cfg.ceiling) violate("a sample above the level's ceiling");
    if (peak > w.peak) w.peak = peak;
    if (w.nperiods < MAX_PERIODS) {w.period_at[w.nperiods] = now_ms() - g_t0; w.period_peak[w.nperiods++] = peak;}
    w.played_periods++;
    if (peak) {
        w.sound_periods++;
        if (!w.first_sound_played_us) w.first_sound_played_us = w.now_us;
        if (w.strict && !all_unmuted()) violate("sound played while an amplifier is muted (a fade was cut)");
    }
}

static void dsp_read(const GprPacket *p)
{
    const uint8_t *d = p->payload;
    w.reads++;
    if ((int)w.reads >= w.drop_reads_from && (int)w.reads < w.drop_reads_until) return;   // never answered: the period goes late
    if (p->payload_bytes != 32) violate("a READ with the wrong V2 payload size");
    if (p->src_port != session.ports->data || p->dst_port != AR_IID_CAP_SHMEM) violate("a READ from the wrong port");
    if (!w.mic_started || !w.cap_started || !w.va_mclk || w.va_votes != 2) violate("a READ without the running capture graphs");
    if (!w.va_on) violate("a READ without the VA macro's DMIC path");
    const uint64_t address = le32(d) | (uint64_t)le32(d + 4) << 32;
    const uint64_t offset = (address & 0xffffffffu) - DMA_PHYS - AUDIO_DMA_MIC;
    const uint32_t period_bytes = mic_period_bytes();
    const unsigned slot = (unsigned)(offset / period_bytes);
    if (address >> 32 != 1 || offset % period_bytes || slot >= AUDIO_MIC_SLOTS || le32(d + 8) != H_MIC || le32(d + 12) != period_bytes) {
        violate("a READ of another buffer");
        return;
    }
    GprPacket r = {.dst_domain = GPR_DOMAIN_APPS, .src_domain = GPR_DOMAIN_ADSP, .src_port = p->dst_port, .dst_port = p->src_port,
                   .token = p->token, .opcode = AR_OP_READ_DONE};
    const uint32_t short_bytes[] = {1920, 1916, 960, 0, 4, 576};
    const uint32_t bytes = g_mic_clock && w.reads == 1 ? 576 : w.capture_short ? short_bytes[w.reads % 6] : period_bytes;
    const uint32_t words[14] = {0, le32(d), le32(d + 4), H_MIC, bytes,
                                261034941u + 10000u * w.reads, 1, 0x80000000u, 1, 0, 0, 0, 0, 0};
    uint64_t at = w.cap_until_us > w.now_us ? w.cap_until_us : w.now_us;
    at += g_mic_clock && w.reads == 1 ? 30000 : dsp_period_us();
    w.cap_until_us = at;
    struct Answer *a = queue(at, &r, words, 14);
    a->read_slot = (int)slot;
}

// The DSP's capture: a square wave of +-8000 on DEC0 and +-4000 on DEC1 (96 samples a cycle): the mono mix is +-6000;
// mic-quad1's quad period adds +-2000 on DMIC4 (channel 2) and +-1000 on DMIC6 (channel 3).
static int g_route_fixture;
static void fill_capture(unsigned slot, uint32_t bytes, uint32_t offset)
{
    const uint32_t period_bytes = mic_period_bytes();
    uint8_t *base = g_dma + AUDIO_DMA_MIC + slot * period_bytes;
    memset(base, 0x55, period_bytes); /* stale padding must not become PCM */
    int16_t *pcm = (int16_t *)(void *)(base + offset);
    w.cap_bytes += bytes;
    if (fixture_capture) {fixture_capture(pcm, bytes / 4); return;}
    if (g_quad) {
        for (uint32_t i = 0; i < bytes / 8; ++i, ++w.cap_k) {
            const int hi = w.cap_k % 96 < 48;
            pcm[4 * i] = (int16_t)(hi ? 8000 : -8000);
            pcm[4 * i + 1] = (int16_t)(hi ? 4000 : -4000);
            pcm[4 * i + 2] = (int16_t)(hi ? 2000 : -2000);
            pcm[4 * i + 3] = (int16_t)(hi ? 1000 : -1000);
        }
        return;
    }
    for (uint32_t i = 0; i < bytes / 4; ++i, ++w.cap_k) {
        const int hi = w.cap_k % 96 < 48;
        pcm[2 * i] = g_route_fixture ? (hi ? INT16_MAX : INT16_MIN) : (int16_t)(hi ? 8000 : -8000);
        pcm[2 * i + 1] = (int16_t)(hi ? 4000 : -4000);
    }
}

static int dsp_send(void *ctx, const uint8_t *b, uint32_t n)
{
    (void)ctx;
    w.send_calls++;
    if (w.queue_full_every && w.send_calls % (unsigned)w.queue_full_every == 0) return -1;
    if (fixture_send && fixture_send(b, n)) return -1;
    if (w.off) w.sends_after_off++;
    GprPacket p;
    CHECK(gpr_decode(b, n, &p) == GprOk && p.size == n && n <= GPR_MAX_PACKET);
    if (p.opcode == AR_OP_WRITE) {dsp_write(&p); return 0;}
    if (p.opcode == AR_OP_READ) {dsp_read(&p); return 0;}
    char line[40];
    describe(&p, line, sizeof line);
    note_cmd(line);
    if (w.outstanding) violate("two DSP commands in flight at once");
    const int prm = p.opcode == AR_OP_PRM_REQUEST || p.opcode == AR_OP_PRM_RELEASE;
    if (p.src_port != (prm ? session.ports->prm : session.ports->apm)) violate("a command from the wrong port");
    uint32_t status = 0;
    if (w.fail_match && w.failures_injected < w.fail_limit && w.ncmd > w.fail_after && !strcmp(line, w.fail_match)) {
        w.failures_injected++;
        if (w.drop) return 0;   // lost: no answer will come
        status = w.fail_status;
    }
    if (!status) {
        if (!strcmp(line, "PRM REQ 0x202 6144000")) {
            if (w.vi_clock) violate("a CPU bit-clock request while the V/I endpoint owns it");
            w.clock_on = 1;
        }
        if (!strcmp(line, "PRM REL 0x202")) {if (w.dev_started || w.str_started) violate("the bit clock released under running graphs"); w.clock_on = 0;}
        if (!strncmp(line, "PRM VOTE", 8)) {
            const unsigned v = (unsigned)atoi(line + 9) & 3u;
            if (w.vote_on[v]) violate("an LPASS vote requested while held (two owners)");
            w.vote_on[v] = 1;
            w.va_votes++;
        }
        if (!strncmp(line, "PRM UNVOTE", 10)) {
            const unsigned v = (unsigned)atoi(line + 11) & 3u;
            if (!w.vote_on[v]) violate("an LPASS vote released that is not held");
            if (w.va_mclk) violate("an LPASS vote released under the VA mclk");
            w.vote_on[v] = 0;
            w.va_votes--;
        }
        if (!strcmp(line, "PRM REQ 0x30c 19200000")) {
            if (w.va_mclk) violate("the VA mclk requested while held (two owners)");
            if (w.va_votes != 2) violate("the VA mclk requested without both votes");
            w.va_mclk = 1;
        }
        if (!strcmp(line, "PRM REL 0x30c")) {if (w.va_on) violate("the VA mclk released under the DMIC path"); w.va_mclk = 0;}
        if (w.str_started && (!strncmp(line, "PRM VOTE", 8) || !strncmp(line, "PRM UNVOTE", 10) || !strncmp(line, "PRM REQ 0x30c", 13) ||
                              !strcmp(line, "PRM REL 0x30c")))
            w.prm_while_playing++;
        if (!strcmp(line, "START 0x4005")) {if (!w.clock_on) violate("the device graph started without the bit clock"); w.dev_started = 1;}
        // the protection pair (round 2, Android's order): the speaker graph (SP_RX, SP_TX's control peer) opened before the V/I
        // graph; V/I started before the speaker graph and stopped after it
        if (!strcmp(line, "OPEN 0xb00000d5")) {if (!w.prot_dev_open) violate("the V/I graph opened before the speaker graph"); w.vi_open = 1;}
        if (!strcmp(line, "START 0xb00000d5")) {
            /* spk=3 omits the CPU vote. Model the endpoint's clock lifetime
             * at the acknowledged V/I START/STOP boundaries. */
            if (live.spk && (live.spk->plan.variant & SPK_VAR_ENDPOINT_CLOCK)) {
                if (w.clock_on || w.vi_clock) violate("two owners of the speaker bit clock");
                w.vi_clock = 1;
            }
            if (!speaker_clock() || !w.vi_open) violate("the V/I graph started without the bit clock");
            w.vi_started = 1;
        }
        if (!strcmp(line, "OPEN 0xb0000002")) w.prot_dev_open = 1;
        if (!strcmp(line, "START 0xb0000002")) {
            if (!speaker_clock() || !w.vi_started) violate("the protected speaker graph started without the clock or the V/I graph");
            if (!w.re25_sets) violate("the protected speaker graph started without Re25");
            w.dev_started = 1;
        }
        if (!strcmp(line, "STOP 0xb0000002")) {if (any_powered()) violate("a speaker graph stopped with an amplifier powered up"); w.dev_started = 0;}
        if (!strcmp(line, "STOP 0xb00000d5")) {
            if (w.dev_started || any_powered()) violate("the V/I graph stopped under the running speaker graph or amps");
            w.vi_started = w.vi_clock = 0;
        }
        if (!strcmp(line, "CLOSE 0xb0000002")) {if (w.vi_open) violate("the speaker graph closed before the V/I graph"); w.prot_dev_open = 0;}
        if (!strcmp(line, "CLOSE 0xb00000d5")) {if (w.vi_started) violate("the V/I graph closed while running"); w.vi_open = 0;}
        if (!strcmp(line, "CFG 0x4046 0x10001fa7")) {
            w.re25_sets++;
            if (le32(p.payload + 24) != 36 || le32(p.payload + 32) != 0x00040000u) violate("a Re25 that is not 36 bytes for four channels");
        }
        if (!strcmp(line, "CFG 0x4046 0x10001fb5")) {
            w.vbat_sets++; w.vbat_uv = le32(p.payload + 36);
            if (!w.dev_started || le32(p.payload + 32) != 1) violate("a battery voltage outside the running protected graph");
        }
        if (strstr(line, " oob") && p.opcode == AR_OP_SET_CFG) {
            // mic-ns1's model parameters stage in their own area; the speaker protection's stay in theirs (one decode per area)
            const uint64_t at = le32(p.payload) | (uint64_t)le32(p.payload + 4) << 32;
            if ((uint32_t)at >= DMA_PHYS + AUDIO_DMA_MIC_NS_PARAM) {
                const uint8_t *b = g_dma + ((uint32_t)at - DMA_PHYS);
                CHECK(le32(b + 8) + 16 <= le32(p.payload + 12) && le32(p.payload + 12) <= AUDIO_DMA_MIC_NS_PARAM_BYTES);
                int found = 0;
                for (unsigned i = 0; i < g_ns_entries; ++i)
                    if (le32(b) == g_ns_entry[i].iid && le32(b + 4) == g_ns_entry[i].pid && le32(b + 8) == g_ns_entry[i].size) {
                        found = 1;
                        for (uint32_t k = 0; k < g_ns_entry[i].size; ++k) CHECK(b[16 + k] == (uint8_t)(g_ns_entry[i].pid + k * 7));
                        break;
                    }
                CHECK(found);   // an out-of-band block of the staged mic-ns file, byte for byte
                w.ns_oob++;
            } else {
                w.oob_cfgs++;
            }
        }
        // mic-ns1: the Endfire device-pp opened out of band between the mic device and the capture stream: before the stream's
        // open and both prepares, started between the mic device and the capture, stopped and closed between them in reverse
        if (!strcmp(line, "OPEN 0xb000003c")) {
            if (w.ns_open || w.mic_prepared || w.cap_prepared) violate("the device-pp opened twice or after the prepares");
            CHECK(g_ns_open_bytes && g_ns_open_bytes <= AUDIO_DMA_MIC_NS_PARAM_BYTES);
            CHECK(!memcmp(g_dma + AUDIO_DMA_MIC_NS_PARAM, g_ns_open_want, g_ns_open_bytes));   // staged byte for byte, in its own area
            w.ns_open = 1;
            w.ns_opens++;
        }
        if (!strcmp(line, "CFG 0x417a")) {
            if (!w.ns_open || w.ns_started) violate("the device-pp's input MFC configured outside its open, unstarted graph");
            w.ns_mfc++;
        }
        if (!strcmp(line, "PREPARE 0xb000003c")) {
            if (!w.ns_open || !w.mic_prepared || w.cap_prepared || w.ns_started) violate("the device-pp prepared out of order");
        }
        if (!strcmp(line, "START 0xb000003c")) {
            if (!w.ns_open || !w.mic_started || w.cap_started) violate("the device-pp started out of order");
            w.ns_started = 1;
        }
        if (!strcmp(line, "STOP 0xb000003c")) {
            if (!w.ns_started || w.cap_started) violate("the device-pp stopped out of order");
            w.ns_started = 0;
        }
        if (!strcmp(line, "CLOSE 0xb000003c")) {
            if (!w.ns_open || w.ns_started || w.cap_prepared) violate("the device-pp closed out of order");
            w.ns_open = 0;
        }
        // MIPLAY: opened after the speaker graph and before the stream (which then links to SYNC 0x4375:6), started after the speaker
        // graph and before the stream, stopped and closed in reverse; the driver's configuration and the pregain only in its life
        if (!strcmp(line, "OPEN 0xb000019f")) {
            if (!w.prot_dev_open || w.str_open) violate("MIPLAY opened without the speaker graph or after the stream");
            w.mip_open = 1;
        }
        if (!strcmp(line, "START 0xb000019f")) {
            if (!w.dev_started || w.str_started || !w.mip_cfgs) violate("MIPLAY started out of order or unconfigured");
            w.mip_started = 1;
        }
        if (!strcmp(line, "STOP 0xb000019f")) {if (w.str_started) violate("MIPLAY stopped under the running stream"); w.mip_started = 0;}
        if (!strcmp(line, "CLOSE 0xb000019f")) {if (w.str_open || w.mip_started) violate("MIPLAY closed before the stream or running"); w.mip_open = 0;}
        if (!strcmp(line, "STOP 0xb0000002") && w.mip_started) violate("the speaker graph stopped under running MIPLAY");
        if (!strcmp(line, "CLOSE 0xb0000002") && w.mip_open) violate("the speaker graph closed under MIPLAY");
        if (!strcmp(line, "OPEN 0x4001")) {
            const uint32_t to = le32(b + n - 12), port = le32(b + n - 8);
            if (w.mip_open != (to == SPK_IID_MIP_SYNC && port == SPK_MIP_STREAM_PORT)) violate("the stream linked past MIPLAY or into it without it");
            w.str_open = 1;
        }
        if (!strcmp(line, "CLOSE 0x4001")) w.str_open = 0;
        if (p.opcode == AR_OP_SET_CFG && p.payload_bytes > 72 && le32(p.payload + 16) == SPK_IID_MIP_MFC_IN && le32(p.payload + 20) == 0x08001024 &&
            le32(p.payload + 24) == 12 && le32(p.payload + 52) == SPK_PID_CHMIXER) {
            if (!w.mip_open || w.mip_started) violate("MIPLAY's configuration outside its open, unstarted graph");
            if (le32(p.payload + 32) != 48000 || le32(p.payload + 36) != (24u | 2u << 16)) violate("MIPLAY's MFC not 48 kHz / 24 bit / 2 ch");
            w.mip_cfgs++;
            w.mip_rotation = (int)le32(p.payload + 16 + 32 + 56 + 16);
            w.mip_preg = p.payload_bytes > 16 + 32 + 56 + 24 ? (int32_t)le32(p.payload + 16 + 32 + 56 + 24 + 16) : 0;
        }
        if (p.opcode == AR_OP_SET_CFG && p.payload_bytes == 40 && le32(p.payload + 16) == SPK_IID_DAP && le32(p.payload + 20) == SYN_PREG) {
            if (!w.mip_started) violate("a pregain update outside running MIPLAY");
            w.preg_sets++;
            w.preg_last = (int32_t)le32(p.payload + 32);
        }
        if (!strcmp(line, "START 0x4001")) {
            if (w.mip_open && !w.mip_started) violate("the stream started before MIPLAY");
            w.str_started = 1; w.stream_dones = 0;
        }
        if (!strcmp(line, "STOP 0x4001") || !strcmp(line, "STOP 0x4005")) {
            if (any_powered()) violate("a speaker graph stopped with an amplifier powered up");
            if (line[10] == '1') w.str_started = 0; else w.dev_started = 0;
        }
        if (!strcmp(line, "PREPARE 0x4008")) w.mic_prepared = 1;
        if (!strcmp(line, "PREPARE 0x4003")) w.cap_prepared = 1;
        if (!strcmp(line, "START 0x4008")) w.mic_started = 1;
        if (!strcmp(line, "START 0x4003")) w.cap_started = 1;
        if (!strcmp(line, "STOP 0x4008")) w.mic_started = 0;
        if (!strcmp(line, "STOP 0x4003")) w.cap_started = 0;
        if (!strcmp(line, "CLOSE 0x4008")) {if (w.va_on) violate("the mic graph closed under the DMIC path"); w.mic_prepared = 0;}
        if (!strcmp(line, "CLOSE 0x4003")) w.cap_prepared = 0;
    }
    GprPacket r = {.dst_domain = GPR_DOMAIN_APPS, .src_domain = GPR_DOMAIN_ADSP, .src_port = p.dst_port, .dst_port = p.src_port,
                   .token = p.token};
    const uint64_t due = w.now_us + 1000;
    w.outstanding = 1;
    if (p.opcode == AR_OP_MEM_MAP && !status) {
        r.opcode = AR_OP_MEM_MAP_DONE;
        // three maps from DMA_PHYS exist: the speaker periods (0x8000), the protection region (0x10000) — both H_SPK — and
        // mic-ns1's slice map of the whole mapped slice (AUDIO_DMA_BYTES): H_MIC (payload: address lo/hi, then the bytes)
        const uint32_t h = le32(p.payload + 8) == (uint32_t)DMA_PHYS && le32(p.payload + 16) != AUDIO_DMA_BYTES ? H_SPK : H_MIC;
        if (h == H_SPK) w.map_spk++; else w.map_mic++;
        queue(due, &r, &h, 1)->plan = 1;
        return 0;
    }
    if (p.opcode == AR_OP_MEM_UNMAP && !status) {if (le32(p.payload) == H_SPK) w.map_spk--; else w.map_mic--;}
    if (p.opcode == AR_OP_GET_CFG && !status) {
        // the live data: the header kept, four channels {Re (Re25 + 2 %), temperature, 0, f0 Q8, Q, 0}
        uint8_t *o = (uint8_t *)(uintptr_t)oob_payload(&p);
        if (!o || !w.dev_started) violate("a live-data GET outside the running protected graph");
        else {
            if (le32(o) != SPK_IID_SP_RX || le32(o + 4) != SPK_PID_LIVE || le32(o + 8) != SPK_LIVE_BYTES) violate("a live-data GET of another header");
            for (unsigned c = 0; g_live_header_bad != EmptyLiveData && c < 4; ++c) {
                uint32_t words[6] = {g_re25_q12[c] * 102u / 100u, 31u + c, 0, (800u + 10u * c) * 256u, 3u + c, 0};
                if (fixture_live_data) fixture_live_data(c, words);
                for (unsigned k = 0; k < 6; ++k) for (unsigned b = 0; b < 4; ++b) o[16 + 24 * c + 4 * k + b] = (uint8_t)(words[k] >> (8 * b));
            }
            if (g_live_header_bad == BadLiveHeader) o[4] ^= 1;
            if (g_live_header_bad == ShortLiveHeader) o[8] = SPK_LIVE_BYTES - 24;
        }
        w.live_gets++;
        r.opcode = AR_OP_RSP_GET_CFG;
        const uint32_t ok = 0;
        struct Answer *reply = queue(due, &r, &ok, 1);
        reply->plan = 1;
        if (w.live_gets == 1) w.live_reply = *reply;
        return 0;
    }
    r.opcode = p.opcode == AR_OP_PRM_REQUEST ? AR_OP_PRM_REQUEST_DONE : p.opcode == AR_OP_PRM_RELEASE ? AR_OP_PRM_RELEASE_DONE : GPR_OP_BASIC_RESULT;
    const uint32_t words[2] = {p.opcode, status};
    queue(due, &r, words, 2)->plan = 1;
    return 0;
}

// ---------------------------------------------------------------------------------------------------- the owner's side
static void lpass_read(void *ctx) {(void)ctx;}
static uint32_t battery_uv(void *ctx) {(void)ctx; return g_battery_uv;}
static int tdm_pins(void *ctx, int on) {(void)ctx; w.pins_on = on; return 0;}
static int smmu(void *ctx) {(void)ctx; return 0;}
static void publish(void *ctx) {(void)ctx;}
static int g_va_fail_off;
static int va_mic(void *ctx, int on)
{
    (void)ctx;
    w.va_calls++;
    note_cmd(on ? "VA ON" : "VA OFF");
    if (w.va_votes != 2 || !w.va_mclk) violate("the VA macro touched without both votes and the mclk");
    if (on && (!w.mic_prepared || !w.cap_prepared || w.mic_started || w.cap_started)) violate("the DMIC path on outside prepared, not started graphs");
    if (!on && (w.mic_started || w.cap_started)) violate("the DMIC path off under running capture graphs");
    w.va_on = on;
    return !on && g_va_fail_off ? -1 : 0;
}

// ------------------------------------------------------------------------------------------------------ the engines
static void engine(void)
{
    const PianoAudioTiming *tp = piano_audio_timing_profile(w.hal_mode);
    const uint32_t period = w.hal_replay ? tp->periodFrames : 240u;
    const double out_period = (double)period * 1000000.0 / 48000.0 / (1.0 + w.engine_ppm * 1e-6);
    if (w.hal_replay && w.out_running) {
        const uint32_t now_frame = (uint32_t)((w.now_us - w.hal_origin_us) * 48000.0 / 1000000.0);
        while (w.hal_next <= now_frame) {
            const uint32_t first = w.hal_next + tp->safetyOffset + w.hal_io;
            for (uint32_t i = 0; i < w.hal_io; ++i) {
                const int16_t v = w.sound_on ? (int16_t)lrint(w.amplitude * sin(2 * M_PI * 1000.0 * (first+i) / 48000.0)) : 0;
                const uint32_t at = (first + i) % tp->ioBufferFrames;
                hal_ring[2u*at] = v;
                hal_ring[2u*at+1u] = (int16_t)-v;
            }
            w.hal_next += w.hal_io;
        }
    }
    if (w.out_running && w.now_us >= (uint64_t)w.next_out_us) {
        int16_t buf[PIANO_AUDIO_PERIOD_FRAMES * 2];
        for (unsigned i = 0; i < period; ++i) {
            const int16_t v = w.sound_on ? (int16_t)lrint(w.amplitude * sin(w.phase)) : 0;
            w.phase += 2 * M_PI * 1000.0 / 48000.0;
            buf[2 * i] = v;
            buf[2 * i + 1] = (int16_t)-v;
        }
        if (w.hal_replay) {
            piano_audio_copy_from_ring(buf, hal_ring, tp->ringFrames, w.hal_read, period, 2);
            piano_audio_zero_ring(hal_ring, tp->ringFrames, w.hal_read, period, 2);
            w.hal_read += period;
        }
        if (w.sound_on && w.amplitude && !w.first_sound_offered_us) w.first_sound_offered_us = w.now_us;
        int wake = 0;
        CHECK(audio_live_play(&sh, buf, period, now_ms() + g_play_ahead_ms, &wake) == period);
        if (wake) {
            w.wake = 1;
            w.wakes++;
            if (getenv("LIVE_WAKES")) fprintf(stderr, "wake at %u ms (speaker %s)\n", now_ms() - g_t0, audio_live_state(live.spk_state));
        }
        w.next_out_us += out_period;
    }
    if (w.in_running && w.now_us >= (uint64_t)w.next_in_us) {
        int16_t mono[480], quad[4 * 240];
        memset(mono, 0x55, sizeof mono);
        memset(quad, 0x55, sizeof quad);
        const uint32_t n = audio_live_capture(&sh, g_in_channels == 4 ? quad : mono, 240, g_in_channels);
        CHECK(n <= 240);
        if (g_in_channels == 4) {   /* mic-quad1: the quad DEC0..3 <- DMIC0/2/4/6 on their own channels; the settle zeros and
                                    * the transition frames validate as zeros, only real quads count (g_quad_ok / g_quad_bad). */
            for (uint32_t i = 0; i < n; ++i) {
                const int16_t a0 = quad[4 * i], a1 = quad[4 * i + 1], a2 = quad[4 * i + 2], a3 = quad[4 * i + 3];
                const int ok0 = a0 == 0 || a0 == 8000 || a0 == -8000;
                const int ok1 = a1 == 0 || a1 == 4000 || a1 == -4000;
                const int ok2 = a2 == 0 || a2 == 2000 || a2 == -2000;
                const int ok3 = a3 == 0 || a3 == 1000 || a3 == -1000;
                if (ok0 && ok1 && ok2 && ok3) {
                    w.mic_ok++;
                    if ((a0 == 8000 || a0 == -8000) && (a1 == 4000 || a1 == -4000) && (a2 == 2000 || a2 == -2000) &&
                        (a3 == 1000 || a3 == -1000)) g_quad_ok++;
                } else {
                    g_quad_bad++;
                    w.mic_bad++;
                }
                if (abs(a0) > w.mic_peak) w.mic_peak = abs(a0);
                if (abs(a3) > w.mic_peak) w.mic_peak = abs(a3);
            }
        } else if (g_in_channels == 2) {   /* mic-dual1: DEC0 on channel 0, DEC1 on channel 1; the settle zeros and the
                                    * duplicated mono pairs of the transition validate, only real pairs count.
                                    * The frame tallies mirror the mono reader's (mic_ok/mic_bad/mic_peak). */
            for (uint32_t i = 0; i < n; ++i) {
                const int16_t a0 = mono[2 * i], a1 = mono[2 * i + 1];
                const int ok0 = a0 == 0 || a0 == 6000 || a0 == -6000 || a0 == 8000 || a0 == -8000;
                const int ok1 = a1 == 0 || a1 == 6000 || a1 == -6000 || a1 == 4000 || a1 == -4000;
                if (ok0 && ok1) {
                    w.mic_ok++;
                    if ((a0 == 8000 || a0 == -8000) && (a1 == 4000 || a1 == -4000)) g_dual_ok++;
                } else {
                    g_dual_bad++;
                    w.mic_bad++;
                }
                if (abs(a0) > w.mic_peak) w.mic_peak = (int16_t)abs(a0);
                if (abs(a1) > w.mic_peak) w.mic_peak = (int16_t)abs(a1);
            }
        } else {
            for (uint32_t i = 0; i < n; ++i) {
                if (mono[i] == 6000 || mono[i] == -6000) w.mic_ok++;
                else if (mono[i]) w.mic_bad++;
                if (abs(mono[i]) > w.mic_peak) w.mic_peak = (int16_t)abs(mono[i]);
            }
        }
        w.mic_frames += n;
        w.next_in_us += 5000.0;
    }
}
static void device(int out, int in)
{
    if (out && !w.out_running) {
        w.next_out_us = (double)w.now_us;
        if (w.hal_replay) {
            memset(hal_ring, 0, sizeof hal_ring);
            w.hal_origin_us = (double)w.now_us;
            w.hal_read = w.hal_next = 0;
            w.next_out_us += piano_audio_timing_profile(w.hal_mode)->periodFrames * 1000000.0 / 48000.0;
        }
    }
    if (in && !w.in_running) w.next_in_us = (double)w.now_us;
    w.out_running = out;
    w.in_running = in;
    audio_live_running(&sh, out, in);
    w.wake = 1;
}

// ---------------------------------------------------------------------------------------------------- the runs
static int g_age_old;              // duplex-age1: the old unsigned sound-age test (A/B control)
struct Scenario {
    uint32_t level;
    unsigned gain;
    unsigned ceiling_db;              // 0: the level's default
    uint32_t idle_ms, end_ms;
    int ports, strict;
    void (*hook)(uint32_t t);         // ms since the live paths started
};

static void deliver(int to_live)
{
    for (unsigned i = 0; i < w.nq;) {
        /* Capture completions are drained by a polling host, not immediately
         * at the DSP timestamp. Change poll phase after startup; equal sample
         * clocks must not turn this into a permanent 100-frames/s drop. */
        if (to_live && g_mic_clock && w.q[i].read_slot >= 0) {
            const unsigned poll = now_ms() - g_t0 < 1500 ? 5000 : 25000;
            if (now_ms() % (poll / 1000u)) {++i; continue;}
        }
        if (w.q[i].due_us <= w.now_us) {
            struct Answer a = w.q[i];
            memmove(&w.q[i], &w.q[i + 1], (w.nq - i - 1) * sizeof w.q[0]);
            w.nq--;
            if (a.plan) w.outstanding = 0;
            if (a.n >= 24 && le32(a.b + 20) == AR_OP_WRITE_DONE) {w.write_dones++; if (w.str_started) w.stream_dones++;}
            if (a.read_slot <= -2) play_slot((unsigned)(-2 - a.read_slot), a.due_us);
            if (a.read_slot >= 0) {fill_capture((unsigned)a.read_slot, le32(a.b + 40), 0); w.read_dones++;}
            if (to_live && fixture_receive) fixture_receive(a.b, a.n);
            else if (to_live) audio_live_receive(&live, a.b, a.n, now_ms());
            else audio_session_receive(&session, a.b, a.n, now_ms());
            continue;
        }
        ++i;
    }
    if (to_live && fixture_poll) fixture_poll();
}

static void (*g_setup)(AudioLiveConfig *);
static int pm_expect_unsafe;
static int fixture_worker_poll;

static uint64_t fixture_now_us(void *ctx) {(void)ctx; return w.now_us;}
static uint32_t fixture_now_ms(void *ctx) {(void)ctx; return now_ms();}

static void run(const struct Scenario *sc)
{
    memset(&w, 0, sizeof w);
    const uint8_t addresses[4] = AUDIO_AMP_ADDRESSES;
    for (int i = 0; i < 4; ++i) {w.amp[i].address = addresses[i]; w.amp[i].present = 1; amp_defaults(&w.amp[i]);}
    w.write_error_at = -1;
    w.drop_writes_from = w.drop_writes_until = -1;
    w.drop_reads_from = w.drop_reads_until = -1;
    w.gain_cap = AUDIO_AMPS_TEST_GAIN;   // the session's levels 6 never power up anyway
    w.strict = sc->strict;
    w.o = (AdgObservation){1, 1, 0, 0, 3, ADG_CHARGER_UP, 1, 0, "", 1};
    adg_init(&guard, 0);
    CHECK(adg_observe(&guard, &w.o, 0) == AdgRun);
    // ---- levels 4-6 with keep: the session hands the hardware over
    AudioSessionConfig c;
    audio_session_defaults(&c);
    c.level = 6; c.dsp = 1; c.ports = sc->ports; c.preset_any = 1; c.mic = 1; c.silence_ms = 300; c.keep = 1;
    if (fixture_session_setup) fixture_session_setup(&c);
    AudioSessionOps ops;
    memset(&ops, 0, sizeof ops);
    ops.log = log_line; ops.send = dsp_send; ops.lpass_read = lpass_read;
    ops.amps = (AudioAmpsIo){0, &bus, reset_line, 0};
    ops.preset = preset; ops.preset_bytes = preset_bytes;
    ops.tdm_pins = tdm_pins; ops.smmu = smmu;
    uint8_t *dma = g_dma;
    memset(g_dma, 0, sizeof g_dma);
    ops.dma = dma; ops.dma_phys = DMA_PHYS; ops.dma_bytes = sizeof g_dma; ops.publish = publish;
    ops.va_mic = va_mic;
    if (fixture_worker_poll) ops.clock_us = fixture_now_us;
    if (g_spk_files) {
        ops.spk_params = g_spk_file; ops.spk_params_bytes = g_spk_bytes;
        ops.spk_re25 = g_spk_re25; ops.spk_re25_bytes = g_re25_bytes;
    } else {
        ops.spk_why = "not staged (test)";
    }
    if (g_mip_files) {ops.spk_dolby = g_mip_file; ops.spk_dolby_bytes = g_mip_bytes;}
    else ops.spk_dolby_why = "not staged (test)";
    if (g_ns_on) {ops.mic_ns = g_ns_file; ops.mic_ns_bytes = g_ns_file_bytes;}
    else ops.mic_ns_why = "not staged (test)";
    ops.battery_uv = battery_uv;
    audio_session_init(&session, &c, &ops, &guard);
    uint64_t next = 0;
    while (!session.finished && w.now_us < 60000000ull) {
        deliver(0);
        if (w.now_us >= next) {
            const uint32_t d = audio_session_tick(&session, &w.o, now_ms());
            next = w.now_us + (d ? d : 1) * 1000u;
        }
        w.now_us += 1000;
    }
    CHECK(session.finished && session.kept && !w.violations);
    CHECK(session.result[4] == AudioLevelPassed && session.result[5] == AudioLevelPassed && session.result[6] == AudioLevelPassed);
    for (int i = 0; i < 4; ++i) CHECK(w.amp[i].released && (w.amp[i].reg[FS19XX_REG_PWRCTRL] & FS19XX_PWRCTRL_PWDN));
    CHECK(w.pins_on && !w.clock_on && !w.va_votes && !w.va_mclk && !w.map_spk && !w.map_mic && w.nq == 0);
    // ---- levels 8-10
    w.gain_cap = sc->level >= 9 ? FS19XX_GAIN_CAP : AUDIO_AMPS_TEST_GAIN;
    w.engine_ppm = g_ppm;
    w.queue_full_every = g_queue_full;
    w.fail_match = g_fail; w.drop = g_drop; w.fail_status = 1; w.fail_after = w.ncmd; w.fail_limit = g_fail_limit;
    AudioLiveConfig lc;
    audio_live_defaults(&lc, sc->level);
    if (sc->gain) lc.gain = sc->gain;
    if (sc->ceiling_db) lc.ceiling = audio_ceiling_db(sc->ceiling_db);
    if (sc->idle_ms) lc.idle_ms = sc->idle_ms;
    static AudioLiveSpk spk_state;
    memset(&spk_state, 0, sizeof spk_state);
    lc.spk_prot = g_spk;
    lc.miplay = g_miplay;
    lc.age_old = g_age_old;
    lc.spk_state = &spk_state;
    if (g_ns_on) {
        memset(&g_ns_state, 0, sizeof g_ns_state);
        lc.mic_ns = 1;
        lc.mic_ns_state = &g_ns_state;
    }
    if (g_setup) g_setup(&lc);
    audio_live_shared_init(&sh, g_out_ring, g_in_ring, AUDIO_Q15_ONE);
    CHECK(sh.mic_dual == 1);   /* mic-array1: the governed default (the Ubuntu endfire pair) is on from the shared state's init */
    CHECK(audio_live_mic_dual_select(&sh, g_dual_default ? 1 : 0) == 0);   /* the scenario's mode: 1 the pair, 0 the mono rollback */
    CHECK(audio_live_init(&live, &lc, &session, &sh) == 0);
    memset(&live_ledger,0,sizeof live_ledger); live.ledger=&live_ledger;
    w.write_dones = w.stream_dones = 0;
    w.writes = 0;
    g_t0 = now_ms();
    next = 0;
    const uint64_t end = w.now_us + (uint64_t)sc->end_ms * 1000u;
    while (!live.finished && w.now_us < end) {
        if (!fixture_worker_poll) deliver(1);
        if (fixture_engine) fixture_engine();
        else engine();
        if (sc->hook) sc->hook(now_ms() - g_t0);
        if (getenv("LIVE_FILL") && w.now_us % 2000000u == 0)
            fprintf(stderr, "t %u ms: fill %u avg %d drops %u repeats %u played %llu\n", now_ms() - g_t0, audio_ring_fill(&sh.out),
                    live.spk_drift.avg / 64, live.drops, live.repeats, (unsigned long long)w.played_periods);
        if (w.now_us >= next || w.wake) {
            w.wake = 0;
            const uint64_t loop_start = w.now_us;
            const int amp_pending = live.splan.seq.local_pending || live.amp_transition.phase;
            if (fixture_worker_poll) deliver(1);
            const unsigned reads = g_loaded_reads;
            const uint32_t d = audio_live_tick(&live, &w.o, now_ms());
            if (g_loaded_reads - reads > w.max_monitor_reads) w.max_monitor_reads = g_loaded_reads - reads;
            const int amp_work = amp_pending || live.splan.seq.local_pending || live.amp_transition.phase;
            const uint64_t from = fixture_worker_poll && amp_work ? loop_start : w.now_us;
            next = from + (d ? d : 1) * 1000u;
        }
        w.now_us += fixture_worker_poll && w.now_us < next && next - w.now_us < 500 ? next - w.now_us : 500;
    }
    if (pm_expect_unsafe==2) {CHECK(live.sleep_safe && !any_powered() && w.map_spk==1); return;}
    if (pm_expect_unsafe) {
        CHECK(live.sleep_failed && audio_live_parked(&live)==-1);
        CHECK(audio_live_rearm(&live)==-1 && w.map_spk==1 && !live.finished);
        CHECK(live.splan.in_flight && live.splan.seq.state==ArSeqWaiting);
        CHECK(!w.violations && !any_powered());
        return; // reset the host world between tests; production retains this backing
    }
    // ---- the owner's stop, then the end state
    if (!live.finished) {
        w.strict = 0;   // the owner's stop powers the amplifiers down at once, whatever plays
        audio_live_abort(&live, 0, now_ms());
        const uint64_t stop = w.now_us + 60000000ull;
        while (!live.finished && w.now_us < stop) {
            deliver(1);
            if (w.now_us >= next) {
                const uint32_t d = audio_live_tick(&live, &w.o, now_ms());
                next = w.now_us + (d ? d : 1) * 1000u;
            }
            w.now_us += 500;
        }
    }
    CHECK(live.finished);
    for (int i = 0; i < 4; ++i) CHECK(!w.amp[i].released);
    CHECK(!w.pins_on);
    if (!w.off) CHECK(!w.va_on);
    for (unsigned i = 0; i < sizeof g_dma; ++i) {
        if (i < AUDIO_DMA_MIC ? live.splan.seq.mapping_uncertain : live.mplan.seq.mapping_uncertain) continue;
        if (g_dma[i]) {CHECK(!"the released buffer is not zeroed at the end"); break;}
    }
    if (!w.off) CHECK(!speaker_clock() && !w.va_votes && !w.va_mclk &&
                      (!w.map_spk || live.splan.seq.mapping_uncertain) && (!w.map_mic || live.mplan.seq.mapping_uncertain) &&
                      !w.dev_started && !w.str_started);
    if (!w.off) CHECK(!w.vi_open && !w.vi_started && !w.prot_dev_open && !w.mip_open && !w.mip_started && !w.str_open);
    g_setup = 0;
}

// The live paths' own commands (after the session's).
static unsigned live_from(void)
{
    for (unsigned i = 0; i < w.ncmd; ++i) if (!strcmp(w.cmd[i], "CLOSE 0x4008")) return i + 4;   // level 6's mic plan ends: mclk, votes
    return 0;
}
static const char *kSpkUp[] = {"PRM REQ 0x202 6144000", "OPEN 0x4005", "CFG 0x6050", "CFG 0x6051", "CFG 0x6052", "OPEN 0x4001", "CFG 0x6001",
                               "CFG 0x6002", "CFG 0x6004", "MAP 0x19da00000", "PREPARE 0x4005", "PREPARE 0x4001", "START 0x4005", "START 0x4001"};
static const char *kSpkDown[] = {"STOP 0x4001", "STOP 0x4005", "UNMAP 0x55", "CLOSE 0x4001", "CLOSE 0x4005", "PRM REL 0x202"};
static const char *kMicUp[] = {"PRM VOTE 1", "PRM VOTE 2", "PRM REQ 0x30c 19200000", "OPEN 0x4008", "CFG 0x6080", "CFG 0x6081", "OPEN 0x4003",
                               "CFG 0x6021", "CFG 0x6020", "MAP 0x19da10000", "PREPARE 0x4008", "PREPARE 0x4003", "VA ON", "START 0x4008",
                               "START 0x4003"};
static const char *kMicDown[] = {"STOP 0x4003", "STOP 0x4008", "VA OFF", "UNMAP 0x77", "CLOSE 0x4003", "CLOSE 0x4008", "PRM REL 0x30c",
                                 "PRM UNVOTE 2", "PRM UNVOTE 1"};
#define N(a) (sizeof a / sizeof a[0])
static unsigned expect(unsigned at, const char *const *want, unsigned n)
{
    for (unsigned i = 0; i < n; ++i) {
        if (at + i >= w.ncmd || strcmp(w.cmd[at + i], want[i])) {
            fprintf(stderr, "command %u: got \"%s\", want \"%s\"\n", at + i, at + i < w.ncmd ? w.cmd[at + i] : "(none)", want[i]);
            CHECK(0);
        }
    }
    return at + n;
}
static unsigned power_ups_after_session(void) {return w.power_ups;}   // the session's levels power nothing up

// ------------------------------------------------------------------------------------------------------------- the tests
// A device that runs from 500 ms, sound (full scale) from 1000 to 3000 ms, stopped at 9000.
static uint32_t replay_mode, replay_io;
static uint32_t replay_begin_periods, replay_begin_sound;
static void hal_burst(uint32_t t)
{
    if (t == 500) {
        w.hal_replay = 1; w.hal_mode = replay_mode; w.hal_io = replay_io;
        device(1, 0);
    }
    w.amplitude = 16000;
    w.sound_on = t >= 500 && t < 5000;
    if (t == 1500) { replay_begin_periods = (uint32_t)w.played_periods; replay_begin_sound = (uint32_t)w.sound_periods; }
    if (t == 4500) {
        w.steady_periods = (uint32_t)w.played_periods - replay_begin_periods;
        w.steady_sound = (uint32_t)w.sound_periods - replay_begin_sound;
    }
    if (t == 5500 && w.out_running) device(0, 0);
}
static void hal_transport_replay(void)
{
    const uint32_t callbacks[] = {64, 128, 256, 512};
    for (replay_mode = 0; replay_mode < 2; ++replay_mode) {
        for (unsigned i = 0; i < sizeof callbacks / sizeof callbacks[0]; ++i) {
            replay_io = callbacks[i];
            const struct Scenario sc = {9, 192, 1, 0, 9500, AudioPortsUbuntu, 1, hal_burst};
            run(&sc);
            CHECK(!w.violations && w.steady_periods >= 298 && w.steady_periods <= 302);
            CHECK(w.steady_sound == w.steady_periods);
            CHECK(live.drops == 0 && live.repeats == 0);
            printf("HAL -> AudioLive -> DSP replay: mode=%u callback=%u steady sound=%u/%u drops=%u repeats=%u\n",
                   replay_mode, replay_io, w.steady_sound, w.steady_periods, live.drops, live.repeats);
        }
    }
}

static void burst(uint32_t t)
{
    if (t == 500 && !w.out_running) device(1, 0);
    w.amplitude = 32767;
    w.sound_on = t >= 1000 && t < 3000;
    if (t == 9000 && w.out_running) device(0, 0);
}
static void testLevel8(int ports)
{
    const struct Scenario sc = {8, 0, 0, 0, 12000, ports, 1, burst};
    run(&sc);
    CHECK(!w.violations);
    unsigned at = expect(live_from(), kSpkUp, N(kSpkUp));
    at = expect(at, kSpkDown, N(kSpkDown));
    CHECK(at == w.ncmd && live.spk_starts == 1 && power_ups_after_session() == 4 && w.unmutes == 4);
    // up within 300 ms of the first sound; about 2 s of sound played at the level 8 ceiling (full scale lands on it)
    CHECK(w.first_sound_played_us > w.first_sound_offered_us && w.first_sound_played_us - w.first_sound_offered_us < 300000);
    CHECK(w.sound_periods > 170 && w.sound_periods < 205 && w.peak <= AUDIO_CEILING_TEST && w.peak > AUDIO_CEILING_TEST * 97 / 100);
    CHECK(live.underruns <= 1 && live.skipped <= 1 && live.drops == 0 && live.repeats == 0);   // equal clocks: nothing slips
    // down 3 s after the sound ended (no sound for idle_ms), the amplifiers powered down then, not held (the path comes back)
    CHECK(logged("live: speaker: no sound for 3000 ms") && logged("the amplifiers unmuted, the sound fades in"));
    CHECK(logged("duplex-obs1: window") && logged("duplex-obs1: speaker down") && !logged("DSP queue depth min 0, 0 ticks at 0, 0 at <= 1, largest gap between WRITE sends 0 ms"));
    CHECK(logged("live: level 8: the Speaker on the DSP: playing gain 160"));
}

// Two bursts 5 s apart (two starts) and two 1 s apart (one: the path stays up through the gap).
static void bursts(uint32_t t)
{
    if (t == 200 && !w.out_running) device(1, 0);
    w.amplitude = 16000;
    w.sound_on = (t >= 500 && t < 1500) || (t >= 7000 && t < 8000) || (t >= 9000 && t < 9500);
}
static void testRestart(void)
{
    const struct Scenario sc = {8, 0, 0, 0, 16000, AudioPortsUbuntu, 1, bursts};
    run(&sc);
    CHECK(!w.violations && live.spk_starts == 2 && count_cmd("START 0x4001", live_from()) == 2 && count_cmd("STOP 0x4001", live_from()) == 2);
    CHECK(w.power_ups == 8 && w.unmutes == 8);
}

// The device stops while sound plays: a fade, the amplifiers muted after it played, the hold; the device back within the hold:
// unmuted again on the same plan.
static void stop_and_back(uint32_t t)
{
    if (t == 100 && !w.out_running) device(1, 0);
    if (t == 2000 && w.out_running) device(0, 0);
    if (t == 3500 && !w.out_running) device(1, 0);
    if (t == 5000 && w.out_running) device(0, 0);
    w.amplitude = 20000;
    w.sound_on = 1;
}
static void testDeviceStopHold(void)
{
    const struct Scenario sc = {8, 0, 0, 0, 12000, AudioPortsUbuntu, 1, stop_and_back};
    run(&sc);
    CHECK(!w.violations && live.spk_starts == 1 && w.power_ups == 4 && w.unmutes == 8);
    CHECK(logged("the device stopped: faded to silence, the amplifiers muted"));
    // the fade: the periods' peaks fall over 20 ms, not at once
    unsigned falls = 0;
    for (unsigned i = 1; i < w.nperiods; ++i) if (w.period_peak[i - 1] > 1000 && w.period_peak[i] > 0 && w.period_peak[i] < w.period_peak[i - 1] / 2) falls++;
    CHECK(falls >= 1);
}

// A device that plays only silence brings nothing up.
static void silent(uint32_t t)
{
    if (t == 100 && !w.out_running) device(1, 1);
    w.sound_on = 0;
}
static void testSilentDevice(void)
{
    const struct Scenario sc = {8, 0, 0, 0, 20000, AudioPortsUbuntu, 1, silent};
    run(&sc);
    CHECK(!w.violations && live.spk_starts == 0 && w.ncmd == live_from() && w.writes == 0 && w.power_ups == 0);
}

// Level 9: gain 192, the ceiling -1 dBFS; the master volume halved and back, then muted and unmuted.
static void volume(uint32_t t)
{
    if (t == 100 && !w.out_running) device(1, 0);
    w.amplitude = 32767;
    w.sound_on = 1;
    if (t == 2000) {audio_live_control(&sh, 50, -1); w.wake = 1;}
    if (t == 3000) {audio_live_control(&sh, 100, -1); w.wake = 1;}
    if (t == 4000) {audio_live_control(&sh, -1, 1); w.wake = 1;}
    if (t == 7600 && g_mark == 0) {g_mark = 1; g_wakes = w.wakes;}            // the path is down (muted at 4 s, 3 s of hold)
    if (t == 8990 && g_mark == 1) {g_mark = 2; g_wakes = w.wakes - g_wakes;}  // (the hook runs twice a millisecond)
    if (t == 9000) {audio_live_control(&sh, -1, 0); w.wake = 1;}
}
static void testLevel9(void)
{
    g_mark = 0;
    const struct Scenario sc = {9, 192, 1, 0, 12000, AudioPortsUbuntu, 1, volume};
    run(&sc);
    CHECK(!w.violations && live.cfg.ceiling == AUDIO_CEILING_MAX && w.peak <= AUDIO_CEILING_MAX && w.peak > AUDIO_CEILING_MAX * 97 / 100);
    CHECK(logged("gain 192 (-23.6 dB)") && logged("muted: faded to silence"));
    CHECK(live.spk_starts == 2);   // muted at 4 s: down 3 s later; unmuted at 9 s: up again
    if (g_wakes > 1) fprintf(stderr, "wakes while muted and down: %u\n", g_wakes);
    CHECK(g_wakes <= 1);           // sound while muted and down wakes the live thread at most once, not every period
    // the ramp (1.9-3.9 s: the two volume changes, no fade): from one period to the next the level moves by at most the step
    unsigned big = 0;
    for (unsigned i = 1; i < w.nperiods; ++i) {
        if (w.period_at[i] < 1900 || w.period_at[i] > 3900) continue;
        const int32_t a = w.period_peak[i - 1], b = w.period_peak[i];
        if (a > 1000 && b > 1000 && abs(a - b) > (int32_t)((int64_t)AUDIO_CEILING_MAX * AUDIO_VOLUME_STEP / AUDIO_Q15_ONE) + 200) big++;
    }
    CHECK(big == 0);
    // half slider volume follows the shared -36 dB squared curve: about 35.5%
    // of the ceiling (the old -25 dB expectation belonged to the rejected
    // -50 dB/half-dB curve).
    int seen = 0;
    for (unsigned i = 0; i < w.nperiods; ++i) if (w.period_peak[i] > AUDIO_CEILING_MAX * 32 / 100 && w.period_peak[i] < AUDIO_CEILING_MAX * 38 / 100) seen = 1;
    CHECK(seen);
}

static unsigned zero_volume_stage;
static uint64_t zero_volume_missing;
static void zero_volume(uint32_t t)
{
    w.amplitude = 20000;
    w.sound_on = 1;
    if (zero_volume_stage == 0 && t >= 100) {
        audio_live_control(&sh, 0, -1);
        device(1, 1);
        zero_volume_stage++;
    }
    if (zero_volume_stage == 1 && t >= 1400) {
        CHECK(!live.spk_starts && !any_powered() && !speaker_clock() && !w.map_spk && !w.writes);
        CHECK(w.wakes <= 1 && live.mic_state == LiveRunning && sh.input_hal.delivered > 24000);
        audio_live_control(&sh, 1, -1);
        w.wake = 1;
        zero_volume_stage++;
    }
    if (zero_volume_stage == 2 && t >= 2300) {
        CHECK(live.spk_starts == 1 && live.unmuted && w.unmutes == 4 && w.sound_periods > 0);
        CHECK(live.gain_now == audio_volume_q15(1) && !sh.muted);
        audio_live_control(&sh, 0, -1);
        w.wake = 1;
        zero_volume_stage++;
    }
    if (zero_volume_stage == 3 && t >= 3700) {
        CHECK(live.spk_state == LiveDown && !any_powered() && !speaker_clock() && !w.map_spk);
        CHECK(live.spk_starts == 1 && w.unmutes == 4 && !sh.muted);
        zero_volume_missing = sh.input_hal.missing;
        zero_volume_stage++;
    }
    if (zero_volume_stage == 4 && t >= 4100) {
        CHECK(sh.input_hal.missing == zero_volume_missing);
        /* Raising the slider must still honor the independent mute. */
        audio_live_control(&sh, 1, 1);
        w.wake = 1;
        zero_volume_stage++;
    }
    if (zero_volume_stage == 5 && t >= 4400) {
        CHECK(live.spk_state == LiveDown && live.spk_starts == 1 && w.unmutes == 4 && sh.muted);
        audio_live_control(&sh, -1, 0);
        w.wake = 1;
        zero_volume_stage++;
    }
    if (zero_volume_stage == 6 && t >= 5300) {
        CHECK(live.spk_starts == 2 && live.unmuted && w.unmutes == 8 && !sh.muted);
        CHECK(live.mic_starts == 1 && sh.input_runs == 1 && sh.input_hal.delivered > 48000 && !w.mic_bad);
        zero_volume_stage++;
    }
}

static void testZeroVolume(unsigned gain)
{
    const struct Scenario sc = {10, gain, 1, 600, 5600, AudioPortsUbuntu, 1, zero_volume};
    zero_volume_stage = 0;
    fixture_worker_poll = 1;
    run(&sc);
    fixture_worker_poll = 0;
    CHECK(zero_volume_stage == 7 && !w.violations && logged("muted: faded to silence"));
}

static uint32_t zero_volume_resumed_at;

static void zero_volume_after_silence(uint32_t t)
{
    if (zero_volume_stage == 0 && t >= 100) {
        w.amplitude = 20000;
        w.sound_on = 1;
        device(1, 1);
        zero_volume_stage++;
    }
    if (zero_volume_stage == 1 && t >= 600) {
        CHECK(live.unmuted && live.mic_state == LiveRunning);
        w.sound_on = 0;
        zero_volume_stage++;
    }
    if (zero_volume_stage == 2 && live.spk_mode == SpkFading && live.hold_from_sound) {
        audio_live_control(&sh, 0, -1);
        w.sound_on = 1;
        w.wake = 1;
        zero_volume_resumed_at = t;
        zero_volume_missing = sh.input_hal.missing;
        zero_volume_stage++;
    }
    if (zero_volume_stage == 3 && t - zero_volume_resumed_at >= 1100) {
        CHECK(live.spk_state == LiveDown && !any_powered() && !speaker_clock() && !w.map_spk && !w.vi_open && !w.mip_open);
        CHECK(live.mic_state == LiveRunning && live.mic_starts == 1 && w.map_mic && w.va_on && w.va_votes && w.va_mclk);
        CHECK(sh.input_hal.missing == zero_volume_missing && w.unmutes == 4);
        zero_volume_stage++;
    }
}

static void testZeroVolumeAfterSilence(void)
{
    const struct Scenario sc = {10, 0, 1, 600, 3000, AudioPortsUbuntu, 1, zero_volume_after_silence};
    zero_volume_stage = 0;
    fixture_worker_poll = 1;
    run(&sc);
    fixture_worker_poll = 0;
    CHECK(zero_volume_stage == 4 && !w.violations);
}

static int zero_scrub_after_power;

static void zero_volume_scrub(uint32_t t)
{
    if (zero_volume_stage == 0 && t >= 100) {
        w.amplitude = 20000;
        w.sound_on = 1;
        audio_live_control(&sh, 0, 1);
        device(1, 1);
        zero_volume_stage++;
    }
    if (zero_volume_stage == 1 && t >= 400) {
        audio_live_control(&sh, -1, 0);
        w.sound_on = 0;
        w.wake = 1;
        zero_volume_stage++;
    }
    if (zero_volume_stage == 2 && t >= 1100) {
        CHECK(live.spk_state == LiveDown && !live.spk_starts && !speaker_clock());
        CHECK(live.mic_state == LiveRunning && sh.input_hal.delivered > 10000);
        zero_volume_missing = sh.input_hal.missing;
        audio_live_control(&sh, 100, -1);
        w.wake = 1;
        zero_volume_stage++;
    }
    if (zero_volume_stage == 3 && t >= 1200) {
        CHECK(live.spk_state == LiveDown && !live.spk_starts && !speaker_clock());
        w.sound_on = 1;
        zero_volume_stage++;
    }
    if (zero_volume_stage == 4 && live.spk_state == LiveStarting && w.map_spk &&
        (!zero_scrub_after_power || live.amp_transition.phase == AudioAmpsStartFinish)) {
        CHECK(!w.unmutes && any_powered() == zero_scrub_after_power);
        audio_live_control(&sh, 0, -1);
        w.wake = 1;
        zero_volume_resumed_at = t;
        zero_volume_stage++;
    }
    if (zero_volume_stage == 5 && t - zero_volume_resumed_at >= 400) {
        CHECK(live.spk_state == LiveDown && live.spk_starts == 1 && !any_powered() && !speaker_clock() && !w.map_spk);
        CHECK(w.power_ups == (unsigned)zero_scrub_after_power && !w.unmutes);
        CHECK(!w.vi_open && !w.mip_open && live.mic_state == LiveRunning && w.map_mic && w.va_on);
        audio_live_control(&sh, 100, -1);
        w.wake = 1;
        zero_volume_resumed_at = t;
        zero_volume_stage++;
    }
    if (zero_volume_stage == 6 && t - zero_volume_resumed_at >= 500) {
        CHECK(live.unmuted && live.spk_starts == 2 && w.unmutes == 4 && w.sound_periods);
        CHECK(live.mic_starts == 1 && sh.input_hal.missing == zero_volume_missing && !w.mic_bad);
        zero_volume_stage++;
    }
}

static void testZeroVolumeScrub(void)
{
    const struct Scenario sc = {10, 0, 1, 600, 2600, AudioPortsUbuntu, 1, zero_volume_scrub};
    fixture_worker_poll = 1;
    for (zero_scrub_after_power = 0; zero_scrub_after_power <= 1; ++zero_scrub_after_power) {
        zero_volume_stage = 0;
        run(&sc);
        CHECK(zero_volume_stage == 7 && !w.violations);
    }
    fixture_worker_poll = 0;
}

// Level 8 never takes level 9's gain or ceiling, whatever is asked.
static void testLevel8Caps(void)
{
    const struct Scenario sc = {8, 231, 1, 0, 5000, AudioPortsUbuntu, 1, burst};
    run(&sc);
    CHECK(!w.violations && live.cfg.gain == AUDIO_AMPS_TEST_GAIN && live.cfg.ceiling == AUDIO_CEILING_TEST && w.peak <= AUDIO_CEILING_TEST);
}

static void steady(uint32_t t);
static void gain_switch(uint32_t t)
{
    steady(t);
    if (t == 2000 && !g_mark) {
        g_mark = 1;
        CHECK(live.unmuted && audio_live_gain_select(&sh, 192) == 0);
        CHECK(audio_live_gain_select(&sh, 232) == -1 && audio_live_gain_select(&sh, 255) == -1 &&
              audio_live_gain_select(&sh, UINT32_MAX) == -1 && sh.amp_gain_requested == 192);
    }
    if (t == 3000 && g_mark == 1) {
        g_mark = 2;
        CHECK(live.cfg.gain == 192 && !live.gain_changing && live.unmuted);
        CHECK(audio_live_gain_select(&sh, 231) == 0);
    }
}

static void testGainSwitch(void)
{
    g_mark = 0;
    const struct Scenario sc = {9, 0, 1, 0, 7000, AudioPortsUbuntu, 1, gain_switch};
    run(&sc);
    CHECK(g_mark == 2 && !w.violations && live.cfg.gain == 231 && !live.gain_changing);
    CHECK(live.spk_starts == 1 && live.underruns == 0 && live.amp_bad == 0);
    CHECK(logged("applied gain 192 cap 231") && logged("applied gain 231 cap 231"));
    CHECK(logged("requested 192 gain 192 VOLCTRL 0xc0c0") && logged("requested 231 gain 231 VOLCTRL 0xe7c0"));
    CHECK(live.gain_reports > 0 && live.gain_reports <= 8);
}

// The clocks: the device 200 ppm fast, then slow, for 60 s of sound.
static void steady(uint32_t t)
{
    if (t == 100 && !w.out_running) device(1, 0);
    w.amplitude = 12000;
    w.sound_on = 1;
}
static void testDrift(double ppm)
{
    const struct Scenario sc = {8, 0, 0, 0, 62000, AudioPortsUbuntu, 1, steady};
    g_ppm = ppm;
    run(&sc);
    g_ppm = 0;
    CHECK(!w.violations && live.spk_starts == 1);
    // the drift less the band the average may wander before the first slip
    const double expect_slips = fabs(ppm) * 1e-6 * 48000.0 * 60.0 - AUDIO_LIVE_SLIP_BAND;
    const uint32_t slips = ppm > 0 ? live.drops : live.repeats;
    if (getenv("LIVE_DRIFT"))
        fprintf(stderr, "drift %+.0f ppm: offered %llu taken %llu dropped %llu, played %llu periods, drops %u repeats %u underruns %u skipped %u\n",
                ppm, (unsigned long long)sh.offered, (unsigned long long)sh.taken, (unsigned long long)sh.dropped,
                (unsigned long long)w.played_periods, live.drops, live.repeats, live.underruns, live.skipped);
    CHECK(slips > expect_slips * 0.6 && slips < expect_slips * 1.4 + 20 && (ppm > 0 ? live.repeats : live.drops) == 0);
    CHECK(live.underruns <= 1 && live.skipped <= 1);
}

// ---- faults
static int g_kind;
static uint32_t g_at;
static void fault(uint32_t t)
{
    steady(t);
    if (t == 1500 && g_kind == 1) w.write_error_at = (int)w.writes + 3;                        // a refused period
    if (t == 1500 && g_kind == 2) w.amp[1].inject = 0x0100;                                     // OTPDS on one amplifier
    if (t == 1500 && g_kind == 3) {w.drop_writes_from = (int)w.writes + 1; w.drop_writes_until = w.drop_writes_from + 4;}   // late
    if (t == 1500 && g_kind == 4) w.o.quiet = 1;
    if (t == 2500 && g_kind == 4) w.o.quiet = 0;
    if (t == 1500 && g_kind == 5) {w.o.fatal = 1; w.o.fatal_reports = 1; w.off = 1;}
    if (g_kind == 6 && (t == 1500 || t == 4000 || t == 6500)) {w.drop_writes_from = (int)w.writes + 1; w.drop_writes_until = w.drop_writes_from + 4;}
    (void)g_at;
}
static void testFaults(void)
{
    // a refused period: the amplifiers down at once, the plan undone, no restart in this boot
    g_kind = 1;
    struct Scenario sc = {8, 0, 0, 0, 8000, AudioPortsUbuntu, 0, fault};
    run(&sc);
    CHECK(!w.violations && live.spk_state == LiveOff && live.spk_starts == 1 && logged("WRITE_DONE refused") && logged("OFF for this boot"));
    CHECK(!any_powered());
    // an amplifier whose status changes while playing
    g_kind = 2;
    run(&sc);
    CHECK(!w.violations && live.spk_state == LiveOff && logged("flagged by the group check") && logged("stopped by amplifier status"));
    // late periods: down, back with the sound
    g_kind = 3;
    run(&sc);
    CHECK(!w.violations && live.spk_starts == 2 && live.late_stops == 1 && logged("STOPPED: late period"));
    // quiet: down, no new command while it lasts, back after
    g_kind = 4;
    run(&sc);
    CHECK(!w.violations && live.spk_starts == 2 && logged("STOPPED: PianoPower asked for quiet") && logged("quiet over"));
    // a fatal report: no command any more, everything held in reset, finished
    g_kind = 5;
    run(&sc);
    CHECK(!w.violations && w.sends_after_off == 0 && logged("guard OFF"));
    // three late stops: off
    g_kind = 6;
    sc.end_ms = 12000;
    run(&sc);
    CHECK(!w.violations && live.late_stops == 3 && live.spk_state == LiveOff && logged("3 late stops"));
    g_kind = 0;
}

static void late_recovery_playing(uint32_t t)
{
    const uint32_t next_fault = 6000u + AUDIO_LIVE_LATE_RECOVERY_MS;
    steady(t);
    if (t >= 6000u && !g_mark) {
        g_mark = 1;
        const uint32_t offset = UINT32_MAX - live.pump.returned - 20u;
        live.pump.returned += offset;
        live.pump.sent += offset;
        live.status_polls = UINT32_MAX;
    }
    if (t == 8000u) CHECK(live.pump.returned < 500u && live.status_polls > 0 && live.status_polls < 5u);
    if (t == 5000u || t == AUDIO_LIVE_LATE_RECOVERY_MS)
        CHECK(live.spk_state == LiveRunning && live.spk_mode == SpkPlaying && live.late_stops == 2);
    if (t == next_fault)
        CHECK(live.spk_state == LiveRunning && live.spk_mode == SpkPlaying && live.late_stops == 0);
    if (t == next_fault + 1500u)
        CHECK(live.spk_state == LiveRunning && live.spk_mode == SpkPlaying && live.late_stops == 1);
    if (t == 1500u || t == 4000u || t == next_fault) {
        w.drop_writes_from = (int)w.writes + 1;
        w.drop_writes_until = w.drop_writes_from + AUDIO_LIVE_DEPTH;
    }
}

static void late_recovery_idle(uint32_t t)
{
    const uint32_t reopen = 9000u + AUDIO_LIVE_LATE_RECOVERY_MS;
    if (t == 100u || t == reopen) device(1, 0);
    if (t == 3000u) device(0, 0);
    w.amplitude = 12000;
    w.sound_on = w.out_running;
    if (t == reopen) CHECK(live.spk_state == LiveDown && live.late_stops == 1);
    if (t == 1500u || t == reopen + 1500u || t == reopen + 4000u) {
        w.drop_writes_from = (int)w.writes + 1;
        w.drop_writes_until = w.drop_writes_from + AUDIO_LIVE_DEPTH;
    }
}

static void late_recovery_warm_mute(uint32_t t)
{
    const uint32_t next_fault = 6000u + AUDIO_LIVE_LATE_RECOVERY_MS;
    steady(t);
    if (t == 36000u || t == 37000u) audio_live_control(&sh, -1, t == 36000u);
    if (t == 36500u) CHECK(live.spk_state == LiveRunning && live.spk_mode == SpkQuiet);
    if (t == next_fault)
        CHECK(live.spk_state == LiveRunning && live.spk_mode == SpkPlaying && live.spk_starts == 3 && live.late_stops == 2);
    if (t == 1500u || t == 4000u || t == next_fault) {
        w.drop_writes_from = (int)w.writes + 1;
        w.drop_writes_until = w.drop_writes_from + AUDIO_LIVE_DEPTH;
    }
}

enum {RecoverySilent, RecoveryZeroVolume, RecoveryShortSilence};
static int recovery_silence;
static void late_recovery_silence(uint32_t t)
{
    const uint32_t next_fault = 6000u + AUDIO_LIVE_LATE_RECOVERY_MS;
    uint32_t inject_at = next_fault;
    steady(t);
    if (recovery_silence == RecoveryZeroVolume) {
        if (t == 6000u) audio_live_control(&sh, 0, -1);
        if (t == next_fault) {
            CHECK(live.spk_state == LiveRunning && live.spk_mode == SpkQuiet && !live.unmuted && live.late_stops == 2);
            audio_live_control(&sh, 100, -1);
            w.wake = 1;
        }
        inject_at += 1000u;
    } else if (recovery_silence == RecoveryShortSilence) {
        w.sound_on = t < 36000u || t >= 36500u;
    } else {
        w.sound_on = t < 6000u || t >= next_fault;
    }
    if (t == inject_at)
        CHECK(live.spk_state == LiveRunning && live.spk_mode == SpkPlaying && live.late_stops == 2);
    if (t == 1500u || t == 4000u || t == inject_at) {
        w.drop_writes_from = (int)w.writes + 1;
        w.drop_writes_until = w.drop_writes_from + AUDIO_LIVE_DEPTH;
    }
}

enum {RecoveryPollMute, RecoveryPollZero, RecoveryPollOverdue};
static int recovery_poll_case;
static void late_recovery_poll_interrupt(void)
{
    g_recovery_poll_last_read = 0;
    if (recovery_poll_case == RecoveryPollMute) {
        /* Both requests land during one status slice. The final mute state
         * still looks unmuted when the owner gets back from the bus. */
        audio_live_control(&sh, -1, 1);
        audio_live_control(&sh, -1, 0);
    } else if (recovery_poll_case == RecoveryPollZero) {
        audio_live_control(&sh, 0, -1);
        audio_live_control(&sh, 100, -1);
    } else {
        /* An outstanding WRITE crosses its deadline during the last read. */
        CHECK(live.pump.in_flight);
        for (unsigned i = 0; i < w.nq; ++i)
            if (w.q[i].read_slot <= -2) w.q[i].due_us += 2u * AUDIO_LATE_MS * 1000u;
        w.now_us += (AUDIO_LATE_MS + 1u) * 1000u;
    }
}

static void late_recovery_poll_race(uint32_t t)
{
    steady(t);
    if (t >= 6000u && !g_mark) {
        CHECK(live.late_stops == 2 && live.spk_mode == SpkPlaying);
        g_mark = 1;
        /* The full-duration case checks the count. Put this sweep at its
         * boundary so the test can target the last register read. */
        live.late_clean_periods = AUDIO_LIVE_LATE_RECOVERY_MS * (AUDIO_RATE / 1000u) / AUDIO_PERIOD_FRAMES;
        live.ops.clock_ms = fixture_now_ms;
        g_recovery_poll_last_read = late_recovery_poll_interrupt;
    }
    if (t == 1500u || t == 4000u || (t == 8000u && recovery_poll_case != RecoveryPollOverdue)) {
        w.drop_writes_from = (int)w.writes + 1;
        w.drop_writes_until = w.drop_writes_from + AUDIO_LIVE_DEPTH;
    }
}

static void testLateRecovery(void)
{
    g_mark = 0;
    struct Scenario sc = {8, 0, 0, 0, 8000u + AUDIO_LIVE_LATE_RECOVERY_MS, AudioPortsUbuntu, 0, late_recovery_playing};
    run(&sc);
    CHECK(!w.violations && live.spk_starts == 4 && live.late_stops == 1);
    CHECK(logged("cleared 2 late stops after") && !logged("3 late stops: the speaker path is OFF for this boot"));

    sc.hook = late_recovery_idle;
    sc.end_ms = 15000u + AUDIO_LIVE_LATE_RECOVERY_MS;
    run(&sc);
    CHECK(!w.violations && live.late_stops == 3 && live.spk_state == LiveOff && !any_powered());
    CHECK(!logged("clean playback") && logged("3 late stops: the speaker path is OFF for this boot"));

    sc.level = 9;
    sc.hook = late_recovery_warm_mute;
    run(&sc);
    CHECK(!w.violations && live.late_stops == 3 && live.spk_state == LiveOff && !any_powered());
    CHECK(!logged("clean playback") && logged("3 late stops: the speaker path is OFF for this boot"));

    sc.idle_ms = AUDIO_LIVE_IDLE_MAX_MS;
    sc.hook = late_recovery_silence;
    for (recovery_silence = RecoverySilent; recovery_silence <= RecoveryShortSilence; ++recovery_silence) {
        run(&sc);
        CHECK(!w.violations && live.late_stops == 3 && live.spk_state == LiveOff && !any_powered());
        CHECK(!logged("clean playback") && logged("3 late stops: the speaker path is OFF for this boot"));
    }

    sc.idle_ms = 0;
    sc.end_ms = 10000;
    sc.hook = late_recovery_poll_race;
    for (recovery_poll_case = RecoveryPollMute; recovery_poll_case <= RecoveryPollOverdue; ++recovery_poll_case) {
        g_mark = 0;
        run(&sc);
        CHECK(g_mark && !g_recovery_poll_last_read && !w.violations);
        CHECK(live.late_stops == 3 && live.spk_state == LiveOff && !any_powered());
        CHECK(!logged("clean playback") && logged("3 late stops: the speaker path is OFF for this boot"));
    }
}

// A plan step refused or unanswered: the speaker path off, what was done undone, nothing powered up unless the plan was up.
static void testPlanFailures(void)
{
    for (unsigned k = 0; k < N(kSpkUp); ++k)
        for (int drop = 0; drop < 2; ++drop) {
            g_kind = 0;
            const struct Scenario sc = {8, 0, 0, 0, 6000, AudioPortsUbuntu, 0, steady};
            g_fail = kSpkUp[k];
            g_drop = drop;
            run(&sc);
            CHECK(!w.violations && live.spk_state == LiveOff && w.power_ups == 0);
            CHECK(logged("the speaker path is OFF for this boot"));
        }
    g_fail = 0;
    g_drop = 0;
}

// ---- level 10: the Mic, alone and with the speaker
static void mic_only(uint32_t t)
{
    if (t == 100 && !w.in_running) device(0, 1);
    if (t == 3000 && w.in_running) device(0, 0);
}
static void both(uint32_t t)
{
    if (t == 100) device(1, 1);
    w.amplitude = 10000;
    w.sound_on = t >= 100 && t < 4000;
    if (t == 4000) device(0, 0);
}
static void testMic(void)
{
    struct Scenario sc = {10, 0, 0, 0, 10000, AudioPortsUbuntu, 1, mic_only};
    run(&sc);
    CHECK(!w.violations && live.mic_starts == 1 && live.spk_starts == 0);
    unsigned at = expect(live_from(), kMicUp, N(kMicUp));
    at = expect(at, kMicDown, N(kMicDown));
    CHECK(at == w.ncmd && w.va_calls == 2);
    // 2.9 s of capture after the first 100 ms: the mono mix of the two channels, nothing else
    CHECK(w.mic_ok > 48000u * 25 / 10 && w.mic_bad == 0 && w.mic_peak == 6000);
    // both at once: one command at a time over both plans (the model flags two), each path's commands complete
    sc = (struct Scenario){10, 0, 0, 0, 10000, AudioPortsUbuntu, 1, both};
    run(&sc);
    CHECK(!w.violations && live.mic_starts == 1 && live.spk_starts == 1 && w.sound_periods > 300 && w.mic_ok > 48000u * 3);
    CHECK(count_cmd("VA ON", 0) == 1 && count_cmd("VA OFF", 0) == 1 && count_cmd("START 0x4003", 0) == 1 && count_cmd("STOP 0x4003", 0) == 1);
    // sheng's and SunUEFI's ports
    sc.ports = AudioPortsSheng;
    run(&sc);
    CHECK(!w.violations);
    sc.ports = AudioPortsSun;
    run(&sc);
    CHECK(!w.violations);
    // level 9 leaves the Mic silent (capture() gives nothing), no capture plan
    sc = (struct Scenario){9, 0, 0, 0, 5000, AudioPortsUbuntu, 1, mic_only};
    run(&sc);
    CHECK(!w.violations && live.mic_starts == 0 && w.mic_frames == 0);
}

// The microphone tap (AudioTap.h, "Mic (noise reduced)"): a tap client alone runs the capture plan; the Mic device can come and go
// under it; the tap gets the same mono frames, the Mic's mute as a flag (not in the samples); after the last client closed, the plan
// goes down idle_ms later; without a tap (sh.tap null) an open does nothing.
static uint8_t g_tap_mem[PIANO_TAP_BYTES] __attribute__((aligned(16)));
static PianoTapHeader *g_tap;
static uint64_t g_tap_read, g_tap_ok, g_tap_bad, g_tap_zero;
static uint32_t g_tap_last_run;
static int g_tap_step, g_tap_attach;
static uint64_t g_tap_closed_at;
static int load_want_in(void) {return __atomic_load_n(&sh.want_in, __ATOMIC_ACQUIRE);}
static void tap_drain(void)
{
    const uint64_t wr = audio_tap_written(g_tap);
    if (wr - g_tap_read > PIANO_TAP_FRAMES) {CHECK(!"the tap reader was lapped"); g_tap_read = wr;}
    static int16_t buf[2 * PIANO_TAP_FRAMES];
    const uint32_t n = (uint32_t)(wr - g_tap_read);
    /* mic-array1: the pair interleaved; mic-quad1: the quad (its endfire pair is samples 0 and 1); else the mono mix. */
    uint32_t channels = audio_tap_channels(g_tap);
    if (channels != 2u && channels != 4u) channels = 1u;
    /* The engine thread writes behind this drain: a flip landing before or inside the copy refuses the chunk (the layout's
     * generation moved, or `channels` changed) — re-anchor at the newest frame, the production reader's move, and drop the torn
     * batch's frames from the tallies. */
    if (!audio_tap_read(g_tap, g_tap_read, buf, n, channels, 2u * PIANO_TAP_FRAMES)) {
        g_tap_read = audio_tap_written(g_tap);
        return;
    }
    const int stereo = channels >= 2u;
    for (uint32_t i = 0; i < n; ++i) {
        const int16_t a0 = buf[stereo ? channels * i : i], a1 = stereo ? buf[channels * i + 1] : a0;
        const int ok0 = a0 == 6000 || a0 == -6000 || a0 == 8000 || a0 == -8000;
        const int ok1 = a1 == 6000 || a1 == -6000 || a1 == 4000 || a1 == -4000;
        if (a0 == 0 && (!stereo || a1 == 0)) g_tap_zero++;
        else if (ok0 && (!stereo || ok1)) g_tap_ok++;
        else g_tap_bad++;
    }
    g_tap_read = wr;
}
static void tap_hook(uint32_t t)
{
    if (t == 0 && g_quad) CHECK(audio_live_mic_quad_select(&sh, 1) == 0);   /* mic-quad1: the flag before the first Mic start */
    if (t == 0 && !sh.tap && g_tap_attach) {audio_tap_init(g_tap); sh.tap = g_tap;}
    if (t >= 100 && g_tap_step == 0) {
        g_tap_step = 1;
        CHECK(audio_live_tap_client(&sh, 1) == (sh.tap != 0));
        if (sh.tap) CHECK(g_tap->clients == 1 && g_tap->opens == 1);
        w.wake = 1;
    }
    if (!sh.tap) {
        if (t >= 3000 && g_tap_step == 1) {g_tap_step = 2; CHECK(live.mic_state == LiveDown && live.mic_starts == 0);}
        return;
    }
    if (t % 20 == 0) tap_drain();
    if (t >= 2000 && g_tap_step == 1) {   // the tap alone: the capture runs, no Mic device
        g_tap_step = 2;
        CHECK(live.mic_state == LiveRunning && live.mic_starts == 1 && !w.in_running && !load_want_in());
        CHECK(g_tap->run == 1 && g_tap_ok > 48000u && g_tap_bad == 0 && g_tap_zero >= 3840u);
        CHECK(g_tap->magic == PIANO_TAP_MAGIC && g_tap->version == PIANO_TAP_VERSION && g_tap->frames == PIANO_TAP_FRAMES &&
              g_tap->rate == 48000u && !g_tap->muted);
        CHECK(audio_tap_channels(g_tap) == (g_quad ? 4u : g_dual_default ? 2u : 1u));   /* the layout follows the capture mode */
        g_tap_last_run = g_tap->run;
        device(0, 1);   // the Mic device joins: one capture run for both
    }
    if (t >= 3000 && g_tap_step == 2) {g_tap_step = 3; audio_live_input_control(&sh, 50, 1);}   // the Mic muted
    if (t >= 3200 && g_tap_step == 3) {
        g_tap_step = 4;
        CHECK(g_tap->muted == 1 && g_tap->gain_q15 == (uint32_t)piano_audio_input_q15(50));
        const uint64_t ok = g_tap_ok;
        tap_drain();
        CHECK(g_tap_ok >= ok);   // the raw frames still flow; the reader applies the mute
        audio_live_input_control(&sh, 100, 0);
    }
    if (t >= 4000 && g_tap_step == 4) {
        g_tap_step = 5;
        CHECK(w.mic_ok > 48000u && live.mic_starts == 1 && g_tap->run == g_tap_last_run && !g_tap->muted);
        device(0, 0);   // the Mic device stops: the tap keeps the capture up
    }
    if (t >= 7500 && g_tap_step == 5) {   // longer than idle_ms after the Mic stopped
        g_tap_step = 6;
        CHECK(live.mic_state == LiveRunning && live.mic_starts == 1 && g_tap_bad == 0);
        CHECK(audio_live_tap_client(&sh, -1) == 0 && g_tap->clients == 0);
        g_tap_closed_at = audio_tap_written(g_tap);
        w.wake = 1;
    }
    if (t >= 9000 && g_tap_step == 6) {g_tap_step = 7; CHECK(live.mic_state == LiveRunning);}   // the hold: idle_ms after the close
    if (t >= 11500 && g_tap_step == 7) {
        g_tap_step = 8;
        CHECK(live.mic_state == LiveDown && !w.va_on && !w.map_mic);
        CHECK(audio_tap_written(g_tap) == g_tap_closed_at);   // nothing written with no client open
    }
}
static void testMicTap(void)
{
    g_tap = (PianoTapHeader *)(void *)g_tap_mem;
    g_tap_read = g_tap_ok = g_tap_bad = g_tap_zero = 0;
    g_tap_step = 0; g_tap_attach = 1;
    g_dual_default = 1;   /* mic-array1: the tap behind the default boot carries the endfire pair (tap_drain validates it) */
    g_in_channels = 2;    /* the device publishes 2 channels for a connection made with mic-dual1 on */
    struct Scenario sc = {10, 0, 0, 0, 13000, AudioPortsUbuntu, 1, tap_hook};
    run(&sc);
    CHECK(!w.violations && g_tap_step == 8 && live.mic_starts == 1 && live.spk_starts == 0);
    unsigned at = expect(live_from(), kMicUp, N(kMicUp));
    at = expect(at, kMicDown, N(kMicDown));
    CHECK(at == w.ncmd && w.va_calls == 2);
    CHECK(g_tap_ok > 48000u * 6u && g_tap_bad == 0 && g_tap->periods > 650u && g_tap->opens == 1 && !g_tap->refused);
    CHECK(audio_tap_channels(g_tap) == 2u);
    CHECK(audio_live_tap_client(&sh, -1) == 0);   // an unmatched close stays at zero
    // the explicit rollback (piano-audio-mic-route=4 piano-audio-mic-dual=0, the pre-mic-array1 boot): the mono mix tap
    g_dual_default = 0;
    g_in_channels = 1;
    g_tap_step = 0; g_tap_attach = 1;
    g_tap_read = g_tap_ok = g_tap_bad = g_tap_zero = 0;
    sc.end_ms = 13000;
    run(&sc);
    CHECK(!w.violations && g_tap_step == 8 && live.mic_starts == 1 && g_tap_bad == 0);
    CHECK(audio_tap_channels(g_tap) == 1u && g_tap_ok > 48000u * 6u);
    // no tap in this boot (piano-audio-tap=0, or no memory): an open holds nothing up
    g_tap_step = 0; g_tap_attach = 0;
    sc.end_ms = 4000;
    run(&sc);
    CHECK(!w.violations && g_tap_step == 2 && live.mic_starts == 0);
    sh.tap = 0;
}

/* mic-quad1 (piano-audio-mic-quad=1): the TX macro's quad surface — the same plan traffic on the RXTX TX0, READs of the
 * 3840-byte quad period, the four decimator channels delivered on their own HAL channels, the tap carrying the quad
 * layout for the pair-reading drain; then the default-off byte identity: the same run with the knob off uses the
 * two-channel period exactly (the pre-quad boot byte for byte). */
static void quad_boot(uint32_t t)
{
    if (t == 0) CHECK(audio_live_mic_quad_select(&sh, 1) == 0);   /* the boot arg's select, before the first Mic start */
    mic_only(t);
}
static void testMicQuad(void)
{
    g_quad = 1; g_quad_ok = g_quad_bad = 0; g_in_channels = 4;
    struct Scenario sc = {10, 0, 0, 0, 8000, AudioPortsUbuntu, 1, quad_boot};
    run(&sc);
    CHECK(!w.violations && live.mic_starts == 1 && w.mic_bad == 0 && g_quad_bad == 0 && g_quad_ok > 48000u * 2u);
    CHECK(w.va_calls == 2 && count_cmd("VA ON", 0) == 1 && count_cmd("VA OFF", 0) == 1);
    CHECK(w.read_dones > 0 && w.cap_bytes == w.read_dones * AUDIO_MIC_PERIOD_BYTES_QUAD);   // every READ the quad period
    // the quad tap: the live writer publishes the quad layout, the drain reads the endfire pair out of it
    g_tap = (PianoTapHeader *)(void *)g_tap_mem;
    g_tap_read = g_tap_ok = g_tap_bad = g_tap_zero = 0;
    g_tap_step = 0; g_tap_attach = 1;
    sc = (struct Scenario){10, 0, 0, 0, 13000, AudioPortsUbuntu, 1, tap_hook};
    run(&sc);
    CHECK(!w.violations && g_tap_step == 8 && live.mic_starts == 1 && g_tap_bad == 0);
    CHECK(audio_tap_channels(g_tap) == 4u && g_tap_ok > 48000u * 6u && g_tap->periods > 650u);
    CHECK(audio_live_tap_client(&sh, -1) == 0);
    sh.tap = 0;
    // default-off byte identity: the knob off runs today's VA path, its 1920-byte periods exactly
    g_quad = 0; g_in_channels = 2; g_dual_default = 1;
    g_dual_ok = g_dual_bad = 0;
    sc = (struct Scenario){10, 0, 0, 0, 8000, AudioPortsUbuntu, 1, mic_only};
    run(&sc);
    CHECK(!w.violations && live.mic_starts == 1 && w.mic_bad == 0 && g_dual_bad == 0 && g_dual_ok > 48000u);
    CHECK(w.read_dones > 0 && w.cap_bytes == w.read_dones * AUDIO_MIC_PERIOD_BYTES);   // every READ the stereo period
    g_in_channels = 1; g_dual_default = 0;
}

/* mic-array1: the default boot (no route token, no piano-audio-mic-dual) captures the endfire pair, the HAL device
 * publishes 2 channels, and the explicit mid-run rollback (machdep.piano_audio_mic_dual=0) returns to the mono mix
 * with no plan restart — the legacy delivery exactly. */
static void dual_default(uint32_t t)
{
    static int phase;
    if (t == 100 && !w.in_running) {
        device(0, 1);
        g_in_channels = 2;   /* a connection made with the default on */
        g_dual_ok = g_dual_bad = 0;
        phase = 0;
    }
    if (t >= 2000 && phase == 0) {   /* a tick may repeat: guarded phases, like the other hooks */
        phase = 1;
        CHECK(live.mic_state == LiveRunning && sh.mic_dual == 1 && w.mic_bad == 0 && g_dual_bad == 0);
        CHECK(g_dual_ok > 70000);   /* genuine DEC0/DEC1 pairs (+-8000, +-4000), not the duplicated mix */
        CHECK(audio_live_mic_dual_select(&sh, 0) == 0);   /* the rollback: the producer goes mono first ... */
    }
    if (t >= 4000 && phase == 1) {   /* ... and the two-channel reader follows (the transition pairs validate above) */
        phase = 2;
        CHECK(sh.mic_dual == 0 && w.mic_bad == 0 && g_dual_bad == 0);
        g_in_channels = 1;   /* a connection made before the flip reads channel 0 compacted */
        device(0, 0);
    }
}
static void testMicDualDefault(void)
{
    const struct Scenario sc = {10, 0, 0, 0, 6000, AudioPortsUbuntu, 1, dual_default};
    g_dual_default = 1;
    run(&sc);
    g_dual_default = 0;
    g_in_channels = 1;
    CHECK(!w.violations && w.mic_bad == 0 && g_dual_bad == 0 && live.mic_starts == 1 && sh.input_runs == 1);
    CHECK(sh.mic_dual == 0 && g_dual_ok > 70000 && w.mic_ok > 48000u);   /* pairs before the flip, the mix after */
}

static AudioMicWindow route_window;
static unsigned route_applies;

static void route_apply(int route, uint32_t generation)
{
    CHECK(!w.va_on && !w.va_votes && !w.va_mclk && !w.map_mic && !w.in_running);
    CHECK(generation == ++route_applies);
    CHECK(route == (generation == 1 ? 4 : -1));
}

static void route_config(AudioLiveConfig *c)
{
    c->mic_route = 4;
    c->mic_route_apply = route_apply;
}

static void mic_route_controls(uint32_t t)
{
    const AudioMicRouteStatus s = audio_live_mic_route_status(&sh);
    if (t == 100 && !w.out_running) {
        CHECK(s.requested == 4 && s.applied == 4 && s.generation == 1 && s.stopped && !s.diag_applied);
        CHECK(audio_live_mic_request(&sh, 0, 3) == EINVAL && audio_live_mic_request(&sh, 1, -1) == EINVAL);
        CHECK(audio_live_mic_record(&live, 1, &route_window) == EPERM && !audio_live_mic_window(&live));
        w.sound_on = 1;
        w.amplitude = 10000;
        device(1, 1);
        /* HAL started, even before the owner sends its first graph command. */
        CHECK(audio_live_mic_request(&sh, 0, -1) == EBUSY);
    }
    if (t == 500 && w.in_running) {
        CHECK(!s.stopped && live.mic_state == LiveRunning && w.va_on);
        CHECK(audio_live_mic_request(&sh, 0, -1) == EBUSY && audio_live_mic_request(&sh, 1, 1) == EBUSY);
        CHECK(audio_live_mic_record(&live, 1, &route_window) == EBUSY);
        CHECK(live.mic_pcm[2].clipped > 0 && live.mic_pcm[2].clipped == live.mic_pcm[0].clipped);
        CHECK(!live.mic_pcm[1].clipped && sh.input_hal.pcm.clipped > 0);
        CHECK(live.mic_settle && !audio_live_mic_window(&live));  /* opt-in even with an active recording */
        device(1, 0);
        CHECK(audio_live_mic_request(&sh, 0, -1) == EBUSY);
    }
    if (t == 4000 && s.stopped && s.requested == 4) {
        CHECK(live.mic_state == LiveDown && !w.va_on && !w.va_mclk && !w.va_votes && !w.map_mic);
        CHECK(live.spk_state == LiveRunning && w.sound_periods > 100);
        CHECK(audio_live_mic_request(&sh, 0, -1) == 0 && audio_live_mic_request(&sh, 1, 1) == 0);
        const AudioMicRouteStatus queued = audio_live_mic_route_status(&sh);
        CHECK(queued.requested == -1 && queued.applied == 4 && queued.diag_requested && !queued.diag_applied);
        CHECK(queued.generation == 1 && audio_live_mic_record(&live, 1, &route_window) == EBUSY);
        w.wake = 1;
    }
    if (t == 4100 && !w.in_running) {
        CHECK(s.stopped && s.generation == 2 && s.applied == -1 && s.diag_applied);
        CHECK(audio_live_mic_record(&live, 1, &route_window) == 0 && !audio_live_mic_window(&live));
        CHECK(audio_live_mic_route_status(&sh).armed);
        device(1, 1);
    }
    if (t == 12500 && w.in_running) {
        CHECK(live.mic_state == LiveRunning && live.spk_state == LiveRunning && w.va_on);
        CHECK(live.mic_pcm[2].peak == 18384 && !live.mic_pcm[2].clipped);
        CHECK(live.mic_pcm[0].clipped && !sh.input_hal.pcm.clipped);
        const AudioMicWindow *raw = audio_live_mic_window(&live);
        CHECK(raw == &route_window && raw->magic == AUDIO_MIC_DIAG_MAGIC);
        CHECK(raw->generation == 2 && raw->run == 2 && raw->route == -1);
        CHECK(raw->periods <= AUDIO_MIC_DIAG_PERIODS && raw->frames <= AUDIO_MIC_DIAG_FRAMES);
        CHECK(raw->frames > 7 * 48000u && raw->end_ms - raw->start_ms <= AUDIO_MIC_DIAG_MS + 10);
        CHECK(raw->period[0].arrival_ms - raw->start_ms >= AUDIO_LIVE_MIC_SETTLE_MS);
        CHECK(raw->pcm[1] == 4000 || raw->pcm[1] == -4000);
        CHECK(raw->pcm[0] == INT16_MAX || raw->pcm[0] == INT16_MIN);
        device(0, 0);
    }
    if (t == 16000 && s.recorded) {
        CHECK(s.stopped && audio_live_mic_record(&live, 0, &route_window) == 0);
        CHECK(!audio_live_mic_window(&live));
    }
}

static void testMicRoutes(void)
{
    const struct Scenario sc = {10, 160, 20, 0, 16500, AudioPortsUbuntu, 1, mic_route_controls};
    g_route_fixture = 1;
    g_setup = route_config;
    route_applies = 0;
    run(&sc);
    g_route_fixture = 0;
    CHECK(live.mic_starts == 2 && live.spk_starts == 1 && w.va_calls == 4 && !w.violations);
    CHECK(route_applies == 2 && logged("mic release: run 2 down 1 va 0"));
}

static void mic_route_start_race(uint32_t t)
{
    if (t == 100 && !w.in_running) {
        CHECK(audio_live_mic_request(&sh, 0, 4) == 0);
        device(0, 1);   // StartIO wins before the worker observes the request
    }
    if (t == 500 && w.in_running) {
        const AudioMicRouteStatus s = audio_live_mic_route_status(&sh);
        CHECK(s.requested == 4 && s.applied == -1 && s.generation == 1 && !s.stopped);
        CHECK(w.va_on && live.mic_state == LiveRunning && w.mic_peak == 6000);
        device(0, 0);
    }
    if (t == 4000) w.wake = 1;
    if (t == 4100) {
        const AudioMicRouteStatus s = audio_live_mic_route_status(&sh);
        if (g_va_fail_off) {
            CHECK(!s.stopped && s.applied == -1 && s.generation == 1 && live.mic_state == LiveOff);
            CHECK(audio_live_mic_request(&sh, 0, -1) == EBUSY && live.mplan.seq.undo_errors == 1);
        } else {
            CHECK(s.stopped && s.applied == 4 && s.generation == 2 && live.mic_state == LiveDown);
        }
    }
}

static void testMicRoutePendingAndFailedRelease(void)
{
    const struct Scenario sc = {10, 160, 20, 0, 4500, AudioPortsUbuntu, 1, mic_route_start_race};
    for (g_va_fail_off = 0; g_va_fail_off < 2; ++g_va_fail_off) {
        run(&sc);
        CHECK(!w.violations && w.va_calls == 2 && logged("mic-route1: start request 4 applied -1 gen 1 run 1"));
    }
    g_va_fail_off = 0;
}

// A full queue every third send: everything still in order, nothing lost.
static void testQueueFull(void)
{
    g_queue_full = 3;
    const struct Scenario sc = {10, 0, 0, 0, 8000, AudioPortsUbuntu, 1, both};
    run(&sc);
    g_queue_full = 0;
    CHECK(!w.violations && live.queue_full > 0 && live.spk_starts == 1 && live.mic_starts == 1 && w.sound_periods > 300);
}

static void testLoadedMonitor(void)
{
    g_status_read_us = 4000;   /* explicit load, not an assumed hardware measurement */
    g_loaded_reads = 0;
    const struct Scenario sc = {9, 192, 1, 0, 6500, AudioPortsUbuntu, 1, burst};
    run(&sc);
    printf("loaded monitor: reads=%u polls=%u max-reads/tick=%u DSP-gaps=%u underruns=%u skips=%u\n",
           g_loaded_reads, live.status_polls, w.max_monitor_reads, w.queue_gaps, live.underruns, live.skipped);
    CHECK(!w.violations && live.status_polls >= 3 && w.max_monitor_reads == 1);
    CHECK(w.queue_gaps == 0 && live.underruns == 0);
    /* A deliberate backlog trim may now remove the larger startup lead when
     * this load catches up. It must retain this whole burst plus the reserve. */
    uint32_t skips = 0;
    for (uint64_t n = 0; n < live_ledger.written; ++n) {
        uint64_t e[AUDIO_LEDGER_WORDS];
        CHECK(audio_ledger_get(&live_ledger, n, e));
        if (e[20] == skips) continue;
        CHECK(e[0] == AlRefill && e[20] == ++skips && e[7] == e[8]);
        CHECK(e[6] >= AUDIO_LIVE_TARGET + (AUDIO_LIVE_DEPTH - e[15] - 1u) * AUDIO_PERIOD_FRAMES);
    }
    CHECK(skips == live.skipped);
    struct Scenario fault = sc;
    fault.strict = 0;   /* a safety fault mutes immediately, without waiting for the fade */
    /* One transient bus error on one status read (installed system 2026-11-29, uptime 1419.6 s): read again on the next tick,
     * the sweep completes, playback continues. */
    g_loaded_reads = 0;
    g_status_fail_at = 11;
    run(&sc);
    CHECK(!w.violations && live.spk_state != LiveOff && !live.amp_bad && !live.status_poll.failed && live.status_polls >= 3);
    CHECK(live.amp_retries == 1 && live.amp_retries_ok == 1 && !live.amp_retry);
    CHECK(logged("status read failed on the bus slot 1 field 4: retrying once") && logged("status read retried ok slot 1 field 4"));
    CHECK(!logged("STOPPED: amplifier status") && !logged("the speaker path is OFF for this boot"));
    /* Two separate transient errors (not consecutive): each retried, still playing. */
    g_loaded_reads = 0;
    g_status_fail_at = 11;
    g_status_fail_at2 = 40;
    run(&sc);
    CHECK(!w.violations && live.spk_state != LiveOff && !live.amp_bad && live.amp_retries == 2 && live.amp_retries_ok == 2);
    CHECK(!logged("the speaker path is OFF for this boot"));
    g_status_fail_at2 = 0;
    /* Two consecutive failed reads (the first and its retry): a partial group is never published and the path latches OFF. */
    g_loaded_reads = 0;
    g_status_fail_at = 11;
    g_status_fail_n = 2;
    run(&fault);
    CHECK(!w.violations && live.spk_state == LiveOff && live.status_poll.failed == 0x2 && live.status_polls == 0);
    CHECK(live.amp_retries == 1 && live.amp_retries_ok == 0);
    CHECK(logged("status read failed again slot 1 field 4") && logged("a status read failed (slots 0x2)"));
    CHECK(logged("STOPPED: amplifier status") && logged("the speaker path is OFF for this boot"));
    /* A persistent bus fault (every read fails): still latched after exactly one retry. */
    g_loaded_reads = 0;
    g_status_fail_n = 1000;
    run(&fault);
    CHECK(!w.violations && live.spk_state == LiveOff && live.status_poll.failed && live.amp_retries == 1 && live.status_polls == 0);
    CHECK(logged("the speaker path is OFF for this boot"));
    /* A real amplifier fault arriving in the retry window: the read fails on the bus while the amplifier flags OTPDS; the retry
     * reads fine, the sweep completes with the flagged STATUS and the group check still stops the speaker. */
    g_loaded_reads = 0;
    g_status_fail_n = 1;
    g_status_fail_inject = 0x0100;
    run(&fault);
    CHECK(!w.violations && live.spk_state == LiveOff && live.amp_retries == 1 && live.amp_retries_ok == 1 && live.amp_bad);
    CHECK(logged("status read retried ok slot 1 field 4") && logged("flagged by the group check") &&
          logged("stopped by amplifier status"));
    for (int i = 0; i < 4; ++i) w.amp[i].inject = 0;
    g_status_fail_inject = 0;
    g_status_fail_n = 1;
    g_status_read_us = g_status_fail_at = g_loaded_reads = 0;
}

static unsigned pm_cycle, pm_stage, pm_command, pm_park_at;
static void sleep_cycles(uint32_t t)
{
    if (!w.out_running) device(1, 1);
    w.sound_on=1; w.amplitude=12000;
    w.o.quiet=((t>=1500 && t<1700) || (t>=4000 && t<4200) || (t>=6500 && t<6700)) ? 1 : 0;
    if (!pm_stage && t>=1500+pm_cycle*2500) {
        pm_command=w.ncmd; pm_stage=1;
        audio_live_control(&sh,60,0);
        audio_live_sleep(&live,pm_cycle+1);
        audio_live_sleep(&live,99); /* repeated off does not change generation */
        CHECK(live.sleep_generation==pm_cycle+1);
    }
    if (pm_stage==1 && live.parked) {
        CHECK(audio_live_parked(&live)==1);
        CHECK(!w.clock_on && !w.map_spk && !w.map_mic && !w.va_on && !w.va_votes && !w.va_mclk);
        CHECK(!any_powered() && !w.pins_on && !live.pump.in_flight && !live.cap.in_flight);
        CHECK(sh.want_out && sh.want_in && sh.volume_q15==audio_volume_q15(60) && !sh.muted);
        unsigned si=0,mi=0;
        for (unsigned j=pm_command;j<w.ncmd;++j) {
            if(si<N(kSpkDown) && !strcmp(w.cmd[j],kSpkDown[si])) ++si;
            if(mi<N(kMicDown) && !strcmp(w.cmd[j],kMicDown[mi])) ++mi;
        }
        CHECK(si==N(kSpkDown) && mi==N(kMicDown));
        pm_stage=2; pm_park_at=t;
    }
    if (pm_stage==2 && t-pm_park_at>=100) {
        const unsigned sends=w.send_calls;
        CHECK(audio_live_rearm(&live)==0);
        CHECK(audio_live_rearm(&live)==-1);
        CHECK(w.send_calls==sends && !audio_ring_fill(&sh.out) && !audio_ring_fill(&sh.in));
        CHECK(!sh.have_sound && !sh.sound && sh.volume_q15==audio_volume_q15(60));
        CHECK(!live.finished && !live.off);
        pm_stage=3;
    }
    if (pm_stage==3 && live.spk_state==LiveRunning && live.mic_state==LiveRunning) {
        ++pm_cycle; pm_stage=pm_cycle==3 ? 4 : 0;
    }
}
static void testSleepCycles(void)
{
    pm_cycle=pm_stage=0;
    const struct Scenario sc={10,160,6,0,10000,AudioPortsUbuntu,0,sleep_cycles};
    run(&sc);
    CHECK(pm_cycle==3 && !w.violations && !live.sleep_failed);
    uint64_t words[AUDIO_LEDGER_WORDS], n=live.ledger->written;
    CHECK(n>0);
    CHECK(audio_ledger_get(live.ledger,n-1,words));
    CHECK(!audio_ledger_get(live.ledger,n,words));
}
static int pm_safe_seen;
static void fail_active_sleep(uint32_t t)
{
    if (!w.out_running) device(1,0);
    w.sound_on=1; w.amplitude=10000;
    if (!pm_safe_seen && t>=1500 && live.unmuted) {
        const unsigned commands=w.ncmd; const int map=w.map_spk;
        audio_live_sleep_fail(&live);
        audio_live_sleep_fail(&live);
        CHECK(!sh.accepting && !sh.capturing && !live.unmuted && !any_powered());
        CHECK(w.ncmd==commands && w.map_spk==map && map==1);
        CHECK(audio_live_parked(&live)==-1 && audio_live_rearm(&live)==-1);
        pm_safe_seen=1;
        live.finished=1; // host-only fixture cleanup must not undo retained ownership
    }
}
static void testFailSafeMute(void)
{
    const struct Scenario sc={9,160,6,0,2500,AudioPortsUbuntu,0,fail_active_sleep};
    pm_safe_seen=0; pm_expect_unsafe=2; run(&sc); pm_expect_unsafe=0;
    CHECK(pm_safe_seen);
}

static int pm_map_seen;
static void sleep_pending_map(uint32_t t)
{
    (void)t;
    if (!w.out_running) device(1,0);
    w.sound_on=1; w.amplitude=10000;
    if (!pm_map_seen && live.splan.in_flight && live.splan.seq.pending_opcode==AR_OP_MEM_MAP) {
        pm_map_seen=1;
        CHECK(live.splan.seq.state==ArSeqWaiting && w.map_spk==1);
        audio_live_sleep(&live,7);
        CHECK(live.splan.seq.state==ArSeqWaiting); // pending MAP is NOT aborted
        if (pm_expect_unsafe) w.nq=0; // DSP mapped; the answer is lost
    }
    if (live.parked) {
        CHECK(pm_map_seen && live.splan.seq.handle==H_SPK && w.map_spk==0);
        CHECK(count_cmd("UNMAP 0x55",live_from())==1);
    }
}
static void testSleepPendingMap(void)
{
    const struct Scenario sc={9,160,6,0,5000,AudioPortsUbuntu,0,sleep_pending_map};
    pm_map_seen=0; run(&sc); CHECK(pm_map_seen && live.parked);
    pm_map_seen=0; pm_expect_unsafe=1; run(&sc);
    CHECK(pm_map_seen && !count_cmd("UNMAP 0x55",live_from()));
    pm_expect_unsafe=0;
}
static void testLedgerOverflow(void)
{
    AudioLedger l;
    memset(&l, 0, sizeof l);
    uint64_t a[AUDIO_LEDGER_WORDS]={0},b[AUDIO_LEDGER_WORDS];
    for(unsigned n=0;n<AUDIO_LEDGER_CAP+7;++n) {a[0]=n; audio_ledger_put(&l,a);}
    CHECK(l.written==AUDIO_LEDGER_CAP+7 && !audio_ledger_get(&l,0,b));
    CHECK(audio_ledger_get(&l,7,b) && b[0]==7);
    CHECK(audio_ledger_get(&l,l.written-1,b) && b[0]==l.written-1);
}

static void epoch_starts(uint32_t t)
{
    w.hal_replay=1; w.hal_mode=0; w.hal_io=512; w.amplitude=16000;
    if(t==100 || t==2200 || t==2250 || t==4510) device(1,0);
    if(t==2000 || t==2230 || t==4500 || t==6500) device(0,0);
    w.sound_on=(t>=100 && t<2000) || (t>=2250 && t<4500) || (t>=4630 && t<6500);
    if(t==2225 || t==4625) CHECK(!live.unmuted); /* old sound/silent PCM cannot release the new epoch */
}
static void testEpochStarts(void)
{
    const struct Scenario sc={9,192,1,15000,7000,AudioPortsUbuntu,1,epoch_starts};
    run(&sc);
    CHECK(!w.violations && sh.epoch==4);
    unsigned primed=0, tail=0;
    for(uint64_t n=0;n<live_ledger.written;++n) {
        uint64_t e[AUDIO_LEDGER_WORDS]; CHECK(audio_ledger_get(&live_ledger,n,e));
        if(e[0]==AlPrime) {
            CHECK(e[2]!=2 && e[5]>=2880 && e[6]>=2880);
            ++primed;
        }
        if(e[0]==AlRefill && e[9]) {
            CHECK(!e[4] && (e[3]==SpkFading || e[3]==SpkMuting));
            ++tail;
        }
    }
    CHECK(primed==3 && tail>0); /* original raw U remains visible after StopIO */
    printf("PASS epoch starts: cold/warm/rapid restart, silent cancellation, active U=0; raw tail U=%u\n",tail);
}

static void testInputControlsAndWrap(void)
{
    const uint32_t callbacks[] = {64, 128, 256, 512, 1024};
    for (unsigned cb = 0; cb < N(callbacks); ++cb) {
        AudioLiveShared state;
        int16_t out[AUDIO_LIVE_RING * 2], fifo[AUDIO_LIVE_MIC_RING * 2];
        int16_t input[1024], got[1024], copied[1024], hal[PIANO_AUDIO_RING_FRAMES];
        audio_live_shared_init(&state, out, fifo, 12345);
        CHECK(state.input_q15 == 32767 && !state.input_muted);
        audio_live_running(&state, 0, 1);
        CHECK(state.input_runs == 1);
        audio_live_running(&state, 1, 1);
        CHECK(state.input_runs == 1);
        CHECK(audio_live_capture(&state, got, 64, 1) == 0 && state.input_hal.startup == 64);
        state.capturing = 1; state.input_primed = 1; /* controls test: already primed */
        const uint32_t count = callbacks[cb];
        for (uint32_t at = 0; at < 4 * PIANO_AUDIO_RING_FRAMES; at += count) {
            for (uint32_t i = 0; i < count; ++i) input[i] = (int16_t)((at + i) % 30001 - 15000);
            /* the mono producer of the default mode: the same sample in both channels */
            int16_t stereo[2048];
            for (uint32_t i = 0; i < count; ++i) {stereo[2 * i] = input[i]; stereo[2 * i + 1] = input[i];}
            CHECK(audio_ring_write(&state.in, stereo, count) == count);
            CHECK(audio_live_capture(&state, got, count, 1) == count);
            piano_audio_copy_to_ring(hal, PIANO_AUDIO_RING_FRAMES, at, got, count, 1);
            piano_audio_copy_from_ring(copied, hal, PIANO_AUDIO_RING_FRAMES, at, count, 1);
            CHECK(!memcmp(input, copied, count * sizeof *input));
        }
        CHECK(!state.in.underruns && !state.in.overruns);
        /* Level/mute take effect on data already queued, keep draining, and
         * preserve speaker state. Zero level is real silence, not a default. */
        const int levels[] = {100, 50, 0};
        for (unsigned j = 0; j < N(levels); ++j) {
            for (unsigned i = 0; i < 64; ++i) input[i] = i & 1 ? 32767 : -32768;
            int16_t stereo[128];
            for (uint32_t i = 0; i < 64; ++i) {stereo[2 * i] = input[i]; stereo[2 * i + 1] = input[i];}
            CHECK(audio_ring_write(&state.in, stereo, 64) == 64);
            audio_live_input_control(&state, levels[j], 0);
            CHECK(audio_live_capture(&state, got, 64, 1) == 64);
            for (unsigned i = 0; i < 64; ++i) CHECK(got[i] == (int16_t)((int32_t)input[i] * piano_audio_input_q15(levels[j]) / 32767));
        }
        CHECK(state.volume_q15 == 12345 && !state.muted);
        audio_live_input_control(&state, 50, 1);
        {
            int16_t stereo[128];
            for (uint32_t i = 0; i < 64; ++i) {stereo[2 * i] = input[i]; stereo[2 * i + 1] = input[i];}
            CHECK(audio_ring_write(&state.in, stereo, 64) == 64);
        }
        CHECK(audio_live_capture(&state, got, 64, 1) == 64 && !audio_ring_fill(&state.in));
        for (unsigned i = 0; i < 64; ++i) CHECK(!got[i]);
        CHECK(state.input_hal.muted == 64 && !state.input_hal.mute_nonzero);
        audio_live_input_control(&state, 101, 9);
        CHECK(state.input_q15 == piano_audio_input_q15(50) && state.input_muted == 1);
        audio_live_running(&state, 1, 0);
        audio_live_running(&state, 1, 1);
        CHECK(state.input_runs == 2 && state.input_q15 == piano_audio_input_q15(50) && state.input_muted == 1);
        CHECK(!state.input_hal.requested && !state.input_hal.pcm.frames);
        state.capturing = 0; state.input_fault = 1;
        CHECK(!audio_live_capture(&state, got, 64, 1) && state.input_hal.unavailable == 64 && !state.input_hal.startup);
    }
    for (int p = 1; p <= 100; ++p) {
        const double db = 20 * log10(piano_audio_input_q15(p) / 32767.0);
        CHECK(fabs(db - (-36 + .36 * p)) < .015);
    }
    /* mic-dual1: the ring carries two real channels, one delivery reads channel 0, the same level/mute
     * covers both channels, a short ring zero-fills across the chunk boundary, and the mode is a plain
     * content switch (no counters or geometry change). */
    {
        AudioLiveShared state;
        int16_t out[AUDIO_LIVE_RING * 2], fifo[AUDIO_LIVE_MIC_RING * 2];
        int16_t stereo[300 * 2], got[720 * 2];
        audio_live_shared_init(&state, out, fifo, 12345);
        CHECK(audio_live_mic_dual_select(&state, 2) == -1 && audio_live_mic_dual_select(&state, -1) == -1);
        CHECK(audio_live_mic_dual_select(&state, 1) == 0 && state.mic_dual == 1);
        CHECK(audio_live_capture(&state, got, 64, 0) == 0 && audio_live_capture(&state, got, 64, 3) == 0);
        audio_live_running(&state, 0, 1);
        state.capturing = 1; state.input_primed = 1;
        for (uint32_t i = 0; i < 300; ++i) {stereo[2 * i] = (int16_t)(8000 - i); stereo[2 * i + 1] = (int16_t)(-4000 + i);}
        CHECK(audio_ring_write(&state.in, stereo, 300) == 300);
        CHECK(audio_live_capture(&state, got, 240, 2) == 240);
        for (uint32_t i = 0; i < 240; ++i) CHECK(got[2 * i] == stereo[2 * i] && got[2 * i + 1] == stereo[2 * i + 1]);
        CHECK(audio_live_capture(&state, got, 60, 1) == 60);   /* a mono reader during dual takes DEC0 alone */
        for (uint32_t i = 0; i < 60; ++i) CHECK(got[i] == stereo[480 + 2 * i]);
        audio_live_input_control(&state, 50, 0);              /* one level over both channels */
        CHECK(audio_ring_write(&state.in, stereo, 240) == 240);
        CHECK(audio_live_capture(&state, got, 240, 2) == 240);
        const int32_t g = piano_audio_input_q15(50);
        for (uint32_t i = 0; i < 240; ++i) {
            CHECK(got[2 * i] == (int16_t)((int32_t)stereo[2 * i] * g / 32767));
            CHECK(got[2 * i + 1] == (int16_t)((int32_t)stereo[2 * i + 1] * g / 32767));
        }
        CHECK(state.input_hal.pcm.frames == 240 * 2 + 60 + 240 * 2);   /* delivered samples: 2-ch reads count both channels */
        audio_live_input_control(&state, -1, 1);
        CHECK(audio_ring_write(&state.in, stereo, 64) == 64);
        CHECK(audio_live_capture(&state, got, 64, 2) == 64);
        for (uint32_t i = 0; i < 128; ++i) CHECK(!got[i]);
        CHECK(state.input_hal.muted == 64 && !state.input_hal.mute_nonzero);
        audio_live_input_control(&state, 100, 0);
        CHECK(audio_ring_write(&state.in, stereo, 64) == 64);
        memset(got, 0x55, sizeof got);
        CHECK(audio_live_capture(&state, got, 720, 2) == 64);   /* 480 + 240 chunks; the empty tail zeros */
        for (uint32_t i = 0; i < 64; ++i) CHECK(got[2 * i] == stereo[2 * i] && got[2 * i + 1] == stereo[2 * i + 1]);
        for (uint32_t i = 64; i < 720; ++i) CHECK(!got[2 * i] && !got[2 * i + 1]);
        CHECK(state.in.underruns == 656);
        CHECK(audio_live_mic_dual_select(&state, 0) == 0);
        audio_live_running(&state, 0, 0);
    }
}
static void short_mic(uint32_t t)
{
    w.capture_short = 1;
    if (t == 100) device(0, 1);
    if (t == 3100) device(0, 0);
    /* Wait past idle and all release replies before a genuinely new plan. */
    if (t == 7000 && !w.in_running) {
        CHECK(live.mic_state == LiveDown && !w.va_on && !w.va_votes && !w.map_mic);
        CHECK(live.cap.returned_bytes == live.mic_frames * 4 && live.cap.returned_bytes == w.cap_bytes);
        CHECK(live.cap.short_returns && live.cap.zero_returns && !live.cap.errors);
        CHECK(live.mic_pcm[0].peak == 8000 && live.mic_pcm[1].peak == 4000 && live.mic_pcm[2].peak == 6000);
        CHECK(sh.input_hal.missing > 0); /* real short-period deficit is measured */
        w.cap_bytes = 0;
        device(0, 1);
    }
    if (t == 10000) device(0, 0);
}
static void testMicShortRestart(void)
{
    const struct Scenario sc = {10, 0, 0, 0, 14500, AudioPortsUbuntu, 1, short_mic};
    run(&sc);
    CHECK(!w.violations && live.mic_starts == 2 && sh.input_runs == 2 && w.mic_bad == 0);
    CHECK(live.cap.returned_bytes == w.cap_bytes && live.cap.returned_bytes == live.mic_frames * 4);
    CHECK(!live.cap.errors && count_cmd("VA ON", 0) == 2 && count_cmd("VA OFF", 0) == 2);
    CHECK(logged("mic release: run 2 down 1 va 0"));
}

/* mic-dual1: one capture run flips machdep.piano_audio_mic_dual mid-stream. The plan does not restart;
 * the two-channel reader is switched first (the duplicated mono pairs of the transition validate below),
 * the producer follows, and from then on the delivered periods carry the decimator pair — +-8000 (DEC0,
 * the model's DMIC0) on channel 0 and +-4000 (DEC1, DMIC2) on channel 1. */
static void dual_mic(uint32_t t)
{
    if (t == 100) {
        device(0, 1);
        g_in_channels = 1;
        g_dual_ok = g_dual_bad = 0;
    }
    if (t == 2000) {   /* the reader goes two-channel first; the flip restarts nothing */
        CHECK(live.mic_state == LiveRunning && sh.input_runs == 1 && live.mic_starts == 1);
        g_in_channels = 2;
    }
    if (t == 2400)   /* the producer follows once the reader is on the pair layout */
        CHECK(audio_live_mic_dual_select(&sh, 1) == 0);
    if (t == 6000) {
        CHECK(w.mic_bad == 0);
        device(0, 0);
    }
}
static void testMicDual(void)
{
    const struct Scenario sc = {10, 0, 0, 0, 10500, AudioPortsUbuntu, 1, dual_mic};
    run(&sc);
    CHECK(!w.violations && w.mic_bad == 0 && g_dual_bad == 0);
    CHECK(live.mic_starts == 1 && sh.input_runs == 1 && !live.cap.errors);
    CHECK(sh.mic_dual == 1 && g_dual_ok > 100000);   /* genuine DEC0/DEC1 pairs, not the duplicated mix */
    g_in_channels = 1;
}

static int g_mic_restarted_during_drain;
static void duplex_mic_restart(uint32_t t)
{
    if (t == 100 && !w.out_running) device(1, 1);
    w.amplitude = 20000;
    w.sound_on = 1;
    if (t == 2000 && w.in_running) device(1, 0);
    if (live.mic_ending && live.cap.in_flight && !w.in_running && !g_mic_restarted_during_drain) {
        CHECK(live.mic_state == LiveRunning && live.unmuted);
        g_mic_restarted_during_drain = 1;
        device(1, 1);
    }
}

static void testDuplexMicRestartDuringDrain(void)
{
    const struct Scenario sc = {10, 0, 0, 600, 5500, AudioPortsUbuntu, 1, duplex_mic_restart};
    g_mic_restarted_during_drain = 0;
    run(&sc);
    CHECK(g_mic_restarted_during_drain && !w.violations && w.mic_bad == 0);
    CHECK(sh.input_runs == 2 && sh.epoch == 1 && live.mic_starts == 1 && live.spk_starts == 1 && w.unmutes == 4);
    CHECK(sh.input_hal.delivered > PIANO_AUDIO_RATE && !sh.input_hal.missing && !live.cap.errors);
}

static unsigned mic_reopen_stage;
static uint32_t mic_reopen_down_at;
static uint32_t mic_reopen_last_tick;
enum {ReopenHal, ReopenTap, ReopenHold, ReopenCleared, ReopenUndoFailed, ReopenSetupFailed};
static int mic_reopen_case;

static void hold_three(AudioLiveConfig *c) {c->duplex_hold = 3;}

static void mic_reopen_during_release(uint32_t t)
{
    if (mic_reopen_stage == 0 && t >= 100) {
        if (mic_reopen_case == ReopenTap) {
            sh.tap = (PianoTapHeader *)(void *)g_tap_mem;
            audio_tap_init(sh.tap);
            CHECK(audio_live_tap_client(&sh, 1) == 1);
            w.wake = 1;
        } else device(0, 1);
        mic_reopen_stage++;
    }
    if (mic_reopen_stage == 1 && t >= 900) {
        CHECK(live.mic_state == LiveRunning && live.cap.returned >= 20);
        if (mic_reopen_case == ReopenTap) {
            CHECK(audio_live_tap_client(&sh, -1) == 0);
            w.wake = 1;
        } else device(0, 0);
        mic_reopen_stage++;
    }
    if (mic_reopen_stage == 2 && live.mic_state == LiveStopping && live.mplan.in_flight) {
        CHECK(!sh.capturing && w.map_mic);
        if (mic_reopen_case == ReopenTap) {
            CHECK(audio_live_tap_client(&sh, 1) == 1);
            w.wake = 1;
        } else device(0, 1);
        if (mic_reopen_case == ReopenUndoFailed || mic_reopen_case == ReopenSetupFailed) {
            w.fail_match = mic_reopen_case == ReopenUndoFailed ? "UNMAP 0x77" : "OPEN 0x4008";
            w.fail_limit = 1;
            w.fail_after = w.ncmd;
        }
        mic_reopen_stage++;
    }
    if (mic_reopen_stage == 3 && mic_reopen_case == ReopenCleared && sh.want_in &&
        live.mic_state == LiveStopping && live.mplan.seq.pending_opcode == AR_OP_MEM_UNMAP) device(0, 0);
    if ((mic_reopen_stage == 3 || mic_reopen_stage == 5) && live.mic_state == LiveOff) {
        CHECK(mic_reopen_case == ReopenUndoFailed || mic_reopen_case == ReopenSetupFailed);
        CHECK(w.failures_injected == 1 && w.map_mic == (mic_reopen_case == ReopenUndoFailed));
        CHECK(!w.va_on && !w.va_votes && !w.va_mclk && !w.wake);
        mic_reopen_down_at = t;
        mic_reopen_last_tick = live.now;
        mic_reopen_stage = 7;
    }
    if (mic_reopen_stage == 3 && live.mic_state == LiveDown) {
        CHECK(!w.map_mic && !w.va_on && !w.wake);
        if (mic_reopen_case != ReopenHold) CHECK(!w.va_votes && !w.va_mclk);
        mic_reopen_down_at = t;
        mic_reopen_last_tick = live.now;
        mic_reopen_stage = mic_reopen_case == ReopenCleared ? 7 : 4;
    }
    if (mic_reopen_stage == 4 && live.mic_state == LiveStarting) {
        if (mic_reopen_case == ReopenHold) CHECK(t - mic_reopen_down_at <= 40 && live.hold_starts == 2);
        else CHECK(t - mic_reopen_down_at <= 3);
        CHECK(live.mic_starts == 2);
        mic_reopen_stage++;
    }
    if (mic_reopen_stage == 5 && live.mic_state == LiveRunning && live.cap.returned >= 20) {
        CHECK(mic_reopen_case != ReopenSetupFailed);
        CHECK(t - mic_reopen_down_at < 500 && !live.cap.errors);
        if (mic_reopen_case == ReopenTap) CHECK(sh.tap->run == 2 && audio_tap_written(sh.tap) > 20000);
        else CHECK(sh.input_runs == 2 && sh.input_hal.delivered > 0 && !sh.input_hal.missing && !w.mic_bad);
        mic_reopen_stage++;
    }
    if (mic_reopen_stage == 7 && t - mic_reopen_down_at >= 50) {
        CHECK(live.now == mic_reopen_last_tick && !sh.capturing);
        if (mic_reopen_case == ReopenCleared) CHECK(!sh.want_in && live.mic_state == LiveDown && live.mic_starts == 1);
        else CHECK(sh.want_in && live.mic_state == LiveOff && live.mic_starts == (mic_reopen_case == ReopenSetupFailed ? 2u : 1u));
        mic_reopen_stage++;
    }
}

// mic-late1 (piano-audio-mic-late-recovery=1): Mic late stops far apart. Without the switch the third one latches the Mic OFF for
// the boot however long the capture ran cleanly in between (the speaker's old 83497f40 bug class); with it, 60 s of on-time
// READ_DONEs in one run expire them; three close together still latch it OFF either way.
static uint32_t g_mic_late_at[3];
static unsigned g_mic_late_seen;
static int g_mic_late_state = -1;   // the Mic's state shortly before the owner's stop
static void mic_late_drops(uint32_t t)
{
    if (t == 100) device(0, 1);
    if (t == 73500) g_mic_late_state = live.mic_state;
    for (unsigned i = 0; i < 3; ++i)
        if (t == g_mic_late_at[i]) {w.drop_reads_from = (int)w.reads + 1; w.drop_reads_until = w.drop_reads_from + AUDIO_LIVE_MIC_DEPTH;}
    if (live.mic_late_stops > g_mic_late_seen) g_mic_late_seen = live.mic_late_stops;
}
static void mic_late_on(AudioLiveConfig *c) {c->mic_late_recovery = 1;}
static void testMicLateRecovery(void)
{
    const struct Scenario sc = {10, 0, 0, 3000, 74000, AudioPortsUbuntu, 1, mic_late_drops};
    const uint32_t far[3] = {1500, 4000, 70000}, close3[3] = {1500, 4000, 30000};
    // the old behaviour (no switch): three stops an hour or a minute apart, the Mic OFF for the boot
    memcpy(g_mic_late_at, far, sizeof far); g_mic_late_seen = 0;
    run(&sc);
    CHECK(!w.violations && live.mic_late_stops == 3 && live.mic_state == LiveOff && g_mic_late_state == LiveOff && live.mic_starts == 3);
    CHECK(!logged("cleared 2 late stops"));   // (the owner's stop at the end logs "OFF for this boot" in every case: not a witness)
    // the switch: the two early stops expire after 60 s of clean capture, the third is the first again, the Mic keeps running
    memcpy(g_mic_late_at, far, sizeof far); g_mic_late_seen = 0;
    g_setup = mic_late_on;
    run(&sc);
    CHECK(!w.violations && g_mic_late_seen == 2 && live.mic_late_stops == 1 && live.mic_late_cleared == 2);
    CHECK(g_mic_late_state == LiveRunning && live.mic_starts == 4 && logged("cleared 2 late stops after 60000 ms of clean capture"));
    // the switch with three stops inside one minute: no credit earned, OFF as before
    memcpy(g_mic_late_at, close3, sizeof close3); g_mic_late_seen = 0;
    g_setup = mic_late_on;
    run(&sc);
    CHECK(!w.violations && live.mic_late_stops == 3 && live.mic_state == LiveOff && g_mic_late_state == LiveOff && !live.mic_late_cleared);
    memset(g_mic_late_at, 0, sizeof g_mic_late_at);
}

static void testMicReopenDuringRelease(void)
{
    const struct Scenario sc = {10, 0, 0, 600, 4200, AudioPortsUbuntu, 1, mic_reopen_during_release};
    for (mic_reopen_case = ReopenHal; mic_reopen_case <= ReopenSetupFailed; ++mic_reopen_case) {
        mic_reopen_stage = 0;
        if (mic_reopen_case == ReopenHold) g_setup = hold_three;
        run(&sc);
        CHECK(mic_reopen_stage == (mic_reopen_case >= ReopenCleared ? 8u : 6u) && !w.violations && !live.spk_starts);
    }
}

static void mic_clock(uint32_t t)
{
    if (t == 100) device(0, 1);
    if (t == 4000) g_mic_missing = sh.in.underruns;
    if (t == 59000 && w.in_running) {
        fprintf(stderr, "mic clock: ppm=%+.0f missing=%llu->%llu drops=%u repeats=%u fill=%u avg=%d target=%d\n",
                w.dsp_ppm, (unsigned long long)g_mic_missing, (unsigned long long)sh.in.underruns,
                live.mic_drops, live.mic_repeats, audio_ring_fill(&sh.in), live.mic_drift.avg/64, live.mic_drift.setpoint/64);
        CHECK(sh.in.underruns == g_mic_missing && !sh.in.overruns && !live.mic_full_frames);
        device(0, 0);
    }
    w.dsp_ppm = g_ppm;
}
static void testMicClock(void)
{
    const struct Scenario sc = {10, 0, 0, 3000, 63000, AudioPortsUbuntu, 1, mic_clock};
    g_mic_clock = 1;
    const int ppms[] = {0, -200, 200};
    for (unsigned i = 0; i < N(ppms); ++i) {
        g_ppm = ppms[i];
        run(&sc);
        CHECK(!w.violations && live.mic_starts == 1 && live.cap.in_flight == 0 && live.cap.errors == 0);
    }
    g_ppm = 0; g_mic_clock = 0;
}


// ---- speaker protection (AudioSpkProt.h): SYNTHETIC private files (no ACDB byte, no calibration value of any unit)
static void spk_files(void)
{
    static const struct {uint32_t iid, pid, size, v;} e[] = {
        {0x40ee, 0x11111601, 4, 1}, {0x45c2, 0x0800106a, 4, 1}, {0x4587, 0x08001026, 4, 1}, {0x4023, 0x0800106a, 4, 2},
        {0x4046, 0x11111611, 4, 1}, {0x4046, 0x10001fc2, 8, 0x5a}, {0x4046, 0x10001fb0, 6180, 0xa5}, {0x418e, 0x080014fc, 12, 0x11},
    };
    uint32_t at = 16;
    const uint32_t head[4] = {SPK_PARAMS_MAGIC, 1, N(e), 0};
    memcpy(g_spk_file, head, sizeof head);
    for (unsigned i = 0; i < N(e); ++i) {
        const uint32_t h[3] = {e[i].iid, e[i].pid, e[i].size};
        memcpy(g_spk_file + at, h, sizeof h);
        at += 12;
        for (uint32_t b = 0; b < e[i].size; ++b) g_spk_file[at + b] = e[i].size == 4 ? (uint8_t)(b ? 0 : e[i].v) : (uint8_t)(e[i].v ^ b);
        at += (e[i].size + 3u) & ~3u;
    }
    g_spk_bytes = at;
    memcpy(g_spk_re25, g_re25_q12, 16);
    g_re25_bytes = 16;
    g_spk_files = 1;
}
static void spk_reset(void) {g_spk = g_spk_files = g_live_header_bad = 0; g_battery_uv = 4012000; g_fail = 0; g_drop = 0; g_kind = 0; g_miplay = g_mip_files = 0;}

// mic-ns1: the synthetic private file (no ACDB byte, no model byte) and the expected device-pp GRAPH_OPEN payload
static void ns_files(void)
{
    static const struct {uint32_t iid, pid, size;} e[] = {{MIC_NS_IID_NS, 0x08001026u, 4}, {MIC_NS_IID_NS, 0x08001071u, 4096}};
    put32(g_ns_file, MIC_NS_MAGIC); put32(g_ns_file + 4, MIC_NS_VERSION); put32(g_ns_file + 8, N(e)); put32(g_ns_file + 12, 0);
    uint32_t at = 16;
    for (unsigned i = 0; i < N(e); ++i) {
        put32(g_ns_file + at, e[i].iid); put32(g_ns_file + at + 4, e[i].pid); put32(g_ns_file + at + 8, e[i].size);
        at += 12;
        for (uint32_t b = 0; b < e[i].size; ++b) g_ns_file[at + b] = (uint8_t)(e[i].pid + b * 7);
        at += (e[i].size + 3u) & ~3u;
    }
    g_ns_file_bytes = at;
    memcpy(g_ns_entry, e, sizeof e);
    g_ns_entries = N(e);
    g_ns_open_bytes = mic_ns_open_payload(g_ns_open_want, sizeof g_ns_open_want);
    CHECK(g_ns_open_bytes && g_ns_open_bytes <= AUDIO_DMA_MIC_NS_PARAM_BYTES);
}
static void ns_reset(void) {g_ns_on = 0; g_ns_entries = 0; g_ns_open_bytes = 0;}

// ---- mic-ns1 in the live world: the device-pp plan beside the speaker protection (disjoint staging), the fallback rules
static int g_ns_unclean_unwind;
static uint8_t g_spk_snap[AUDIO_DMA_PARAM_BYTES];
static int g_spk_snap_taken;
static void ns_content_checks(void)
{
    // the device-pp payloads staged in mic-ns1's own area (the open byte for byte at its start); the speaker protection's area
    // byte-identical to before the Mic staged — neither plan's pending payload can overwrite the other's
    CHECK(!memcmp(g_dma + AUDIO_DMA_MIC_NS_PARAM, g_ns_open_want, g_ns_open_bytes));
    CHECK(g_spk_snap_taken && !memcmp(g_spk_snap, g_dma + AUDIO_DMA_PARAM, AUDIO_DMA_PARAM_BYTES));
}
static void ns_duplex(uint32_t t)
{
    if (t == 100) device(1, 1);   // the speaker first: its protection staged and running before the Mic begins
    w.amplitude = 10000;
    w.sound_on = t >= 100;
    if (t == 1500 && live.spk_state == LiveRunning && live.prot_active && !g_spk_snap_taken) {
        memcpy(g_spk_snap, g_dma + AUDIO_DMA_PARAM, AUDIO_DMA_PARAM_BYTES);
        g_spk_snap_taken = 1;
    }
    if (t == 2000 && !w.in_running) device(0, 1);
    if (t == 7000 && live.mic_state == LiveRunning && live.ns_active) ns_content_checks();
    if (t == 8000 && w.in_running) device(0, 0);
}
static void testMicNsDuplex(void)
{
    spk_reset(); spk_files(); g_spk = 1;
    ns_reset(); ns_files(); g_ns_on = 1;
    const struct Scenario sc = {10, 0, 0, 0, 14000, AudioPortsUbuntu, 1, ns_duplex};
    run(&sc);
    ns_reset();
    spk_reset();
    g_spk_snap_taken = 0;
    CHECK(!w.violations && live.mic_starts == 1 && live.spk_starts == 1 && live.ns_starts == 1);
    CHECK(live.ns_active && !live.ns_failed && w.ns_opens == 1 && !w.ns_started && w.ns_mfc == 1 && w.ns_oob == 1);
    CHECK(w.mic_ok > 48000u * 5 && w.sound_periods > 300 && w.va_calls == 2);
    CHECK(count_cmd("OPEN 0xb000003c", live_from()) == 1 && count_cmd("START 0xb000003c", live_from()) == 1);
    CHECK(logged("this start opens the Endfire device-pp") && logged("capture through the Endfire device-pp"));
}
static void ns_fallback(uint32_t t)
{
    if (t == 100 && !w.in_running) device(0, 1);
    if (g_ns_unclean_unwind && !w.drop && live.mplan.seq.state == ArSeqUnwinding) {
        w.fail_match = "UNMAP 0x77";   // the undone plan's unmap is lost: undo errors and an uncertain mapping
        w.drop = 1;
    }
    if (t == 9000 && w.in_running) device(0, 0);
}
static void testMicNsFallback(void)
{
    ns_reset(); ns_files(); g_ns_on = 1;
    const struct Scenario sc = {10, 0, 0, 0, 10000, AudioPortsUbuntu, 1, ns_fallback};
    // 1. the clean unwind: the device-pp START refused, everything undone, the Mic retries on the direct passthrough at once
    g_fail = "START 0xb000003c";
    run(&sc);
    CHECK(!w.violations && live.ns_failed && live.ns_fallbacks == 1 && live.ns_starts == 1 && live.mic_starts == 2);
    CHECK(w.ns_opens == 1 && !w.ns_started && count_cmd("START 0x4003", live_from()) == 1 && count_cmd("START 0x4008", live_from()) == 2);
    CHECK(w.mic_ok > 48000u * 5 && w.va_calls == 4);   // the fallback capture ran; both plans' VA routes
    CHECK(logged("the Mic retries on the direct passthrough plan"));
    // 2. the unclean unwind (the undone plan's unmap lost): no passthrough retry on top of the uncertain ownership
    g_fail = "START 0xb000003c";
    g_fail_limit = 2;
    g_ns_unclean_unwind = 1;
    run(&sc);
    ns_reset();
    g_ns_unclean_unwind = 0;
    g_fail = 0;
    g_fail_limit = 1;
    CHECK(!w.violations && live.ns_failed && live.ns_fallbacks == 1 && live.mic_starts == 1);
    CHECK(live.mic_state == LiveOff && live.mplan.seq.undo_errors >= 1 && live.mplan.seq.mapping_uncertain);
    CHECK(count_cmd("START 0x4003", live_from()) == 0 && count_cmd("START 0x4008", live_from()) == 1 && !w.mic_ok);
    CHECK(sh.input_fault);
    CHECK(logged("no passthrough retry on top of the uncertain ownership"));
}

static const char *kProtUp[] = {"PRM REQ 0x202 6144000", "MAP 0x19da00000", "OPEN 0xb0000002", "CFG 0x4023", "CFG 0x4023",
                                "CFG 0x4046 0x10001fb0 oob", "CFG 0x4046 0x10001fa7", "OPEN 0x4001", "CFG 0x6001", "CFG 0x6002", "CFG 0x6004",
                                "OPEN 0xb00000d5", "CFG 0x45c2", "CFG 0x40ee", "PREPARE 0xb00000d5", "START 0xb00000d5",
                                "PREPARE 0xb0000002", "PREPARE 0x4001", "START 0xb0000002", "START 0x4001"};
static const char *kProtDown[] = {"STOP 0x4001", "STOP 0xb0000002", "STOP 0xb00000d5", "CLOSE 0xb00000d5", "CLOSE 0x4001", "CLOSE 0xb0000002",
                                  "UNMAP 0x55", "PRM REL 0x202"};
static unsigned monitor_rounds(unsigned *at)
{
    unsigned rounds = 0;
    while (*at + 1 < w.ncmd && !strcmp(w.cmd[*at], "CFG 0x4046 0x10001fb5") && !strcmp(w.cmd[*at + 1], "GET 0x4046 0x10001fab")) {*at += 2; ++rounds;}
    return rounds;
}
static unsigned find_cmd(const char *line, unsigned from)
{
    for (unsigned i = from; i < w.ncmd; ++i) if (!strcmp(w.cmd[i], line)) return i;
    return w.ncmd;
}

static void testProtection(void)
{
    spk_reset(); spk_files(); g_spk = 1;
    const struct Scenario sc = {9, 231, 1, 0, 12000, AudioPortsUbuntu, 1, burst};
    run(&sc);
    CHECK(!w.violations && live.prot_ready && live.prot_starts == 1 && live.spk_starts == 1 && !live.prot_fallbacks);
    unsigned at = expect(live_from(), kProtUp, N(kProtUp));
    // the monitor while the stream ran (about 5 s): the battery voltage then the live data, every 2 s, the first at once
    const unsigned rounds = monitor_rounds(&at);
    CHECK(rounds >= 2 && rounds <= 4 && w.vbat_sets == rounds && w.live_gets == rounds && w.vbat_uv == 4012000 && live.live_reads == rounds);
    at = expect(at, kProtDown, N(kProtDown));
    CHECK(at == w.ncmd && w.re25_sets == 1 && w.oob_cfgs == 1);
    // the sound played as on the passthrough graph: gain 231 at most, the ceiling, the fades, the amplifiers' order
    CHECK(w.sound_periods > 170 && w.sound_periods < 205 && w.peak <= AUDIO_CEILING_MAX && power_ups_after_session() == 4 && w.unmutes == 4);
    CHECK(logged("PianoSpeakerProtV1: ready: 8 ACDB parameters (6220 bytes)") && logged("PianoSpeakerProtV1: start 1: the stock protection pair"));
    CHECK(logged("PianoSpeakerProtV1: up: SP_RX protects") && logged("PianoSpeakerProtV1 live ch0 slot 0 r0 6.723 ohm (102.0% of Re25) f0 800 Hz q 3 t 31"));
    CHECK(logged("PianoSpeakerProtV1 live ch3 slot 3 r0 7.097 ohm (102.0% of Re25) f0 830 Hz q 6 t 34") && logged("vbat 4012000 uV"));
    CHECK(live.live_data.f0[0] == 800u * 256u && live.live_data.re[3] == 28500u * 102u / 100u);
    CHECK(logged("live: plan speaker-protection: 21 steps") && !logged("live: plan speaker-protection monitor"));   // the monitor is quiet
    // level 10: the Mic alongside, one command at a time over the three plans (the model flags two in flight)
    const struct Scenario sc10 = {10, 0, 0, 0, 10000, AudioPortsUbuntu, 1, both};
    run(&sc10);
    CHECK(!w.violations && live.prot_starts == 1 && live.mic_starts == 1 && w.live_gets >= 1 && w.mic_ok > 48000u * 3);
    // sheng's and SunUEFI's ports
    struct Scenario ports = sc;
    ports.ports = AudioPortsSheng; run(&ports); CHECK(!w.violations && live.prot_starts == 1 && w.live_gets >= 2);
    ports.ports = AudioPortsSun; run(&ports); CHECK(!w.violations && live.prot_starts == 1 && w.live_gets >= 2);
    // no battery voltage from the gauge: none sent, the live data still read
    g_battery_uv = 0;
    run(&sc);
    CHECK(!w.violations && w.vbat_sets == 0 && w.live_gets >= 2 && logged("no battery voltage from PianoPower's gauge") && !live.prot_fallbacks);
    spk_reset();
}

// A protection plan step refused or unanswered: everything it did undone, then the passthrough plan in the same boot, which plays.
static void testProtPlanFallback(void)
{
    for (unsigned k = 0; k < N(kProtUp); ++k)
        for (int drop = 0; drop < 2; ++drop) {
            spk_reset(); spk_files(); g_spk = 1;
            if (drop && !strncmp(kProtUp[k], "MAP ", 4)) continue; // tested with a real map and a lost handle below
            g_fail = kProtUp[k]; g_drop = drop;
            const struct Scenario sc = {9, 0, 1, 0, 9000, AudioPortsUbuntu, 0, steady};
            run(&sc);
            CHECK(!w.violations && live.prot_starts == 1 && live.prot_fallbacks == 1 && live.prot_failed && !logged("the plan failed at"));
            CHECK(logged("PianoSpeakerProtV1: FALLBACK to passthrough") && logged("everything it did is undone"));
            const unsigned open = find_cmd("OPEN 0x4005", live_from());
            CHECK(open < w.ncmd && open > 0 && count_cmd("START 0xb0000002", live_from()) == (k >= N(kProtUp) - 2 ? 1u : 0u));
            expect(open - 1, kSpkUp, N(kSpkUp));
            CHECK(w.sound_periods > 300 && w.power_ups == 4 && live.spk_starts == 2);
        }
    spk_reset();
}

// While the pair runs: a monitor command refused or lost, live data under another header, a refused or late period: the pair
// undone, the passthrough graph back in the same boot; an amplifier fault stays what it was (off for the boot).
static void testProtRunningFallback(void)
{
    static const struct {const char *fail; int drop, kind, header;} cases[] = {
        {"GET 0x4046 0x10001fab", 0, 0, 0}, {"GET 0x4046 0x10001fab", 1, 0, 0}, {"CFG 0x4046 0x10001fb5", 0, 0, 0},
        {"CFG 0x4046 0x10001fb5", 1, 0, 0}, {0, 0, 0, 1}, {0, 0, 1, 0}, {0, 0, 3, 0},
    };
    for (unsigned i = 0; i < N(cases); ++i) {
        spk_reset(); spk_files(); g_spk = 1;
        g_fail = cases[i].fail; g_drop = cases[i].drop; g_kind = cases[i].kind; g_live_header_bad = cases[i].header;
        const struct Scenario sc = {9, 0, 1, 0, 9000, AudioPortsUbuntu, 0, cases[i].kind ? fault : steady};
        run(&sc);
        CHECK(!w.violations && live.prot_starts == 1 && live.prot_fallbacks == 1 && live.prot_failed && live.spk_starts == 2);
        CHECK(!logged("the speaker path is OFF for this boot") || logged("stopped by the owner"));   // only the owner's stop at the end
        CHECK(logged("PianoSpeakerProtV1: FALLBACK to passthrough") && logged("the pair is undone"));
        if (cases[i].fail || cases[i].header) CHECK(logged("PianoSpeakerProtV1: monitor:"));
        if (cases[i].header) CHECK(logged("live data under another header") && logged("the answer's header is not the live data's"));
        if (cases[i].kind == 1) CHECK(logged("WRITE_DONE refused") && logged("a refused period or command"));
        if (cases[i].kind == 3) CHECK(logged("a late period") && live.late_stops == 0);
        // the pair's down order, then the passthrough plan, which plays
        const unsigned open = find_cmd("OPEN 0x4005", live_from());
        CHECK(open < w.ncmd && count_cmd("CLOSE 0xb00000d5", live_from()) == 1 && find_cmd("CLOSE 0xb00000d5", live_from()) < open);
        expect(open - 1, kSpkUp, N(kSpkUp));
        CHECK(w.sound_periods > 250);
    }
    // an amplifier whose status changes on the pair: off for the boot as on the passthrough graph (a safety stop, not the DSP's)
    spk_reset(); spk_files(); g_spk = 1; g_kind = 2;
    const struct Scenario sc = {9, 0, 1, 0, 8000, AudioPortsUbuntu, 0, fault};
    run(&sc);
    CHECK(!w.violations && live.spk_state == LiveOff && !live.prot_fallbacks && logged("stopped by amplifier status") && !any_powered());
    spk_reset();
}

// ---- MIPLAY (AudioSpkProt.h): a SYNTHETIC private file (made-up DAP parameter ids and values; no ACDB or Dolby byte)
static void mip_files(void)
{
    static const struct {uint32_t iid, pid, size;} e[] = {
        {0x4026, 0x08001026, 4}, {0x4351, 0x0800101f, 40}, {0x4351, 0x08001024, 8}, {0x4373, 0x08001016, 4}, {0x4377, 0x08001024, 16},
        {0x411f, 0x08001026, 4}, {0x411f, 0x00030002, 2488}, {0x411f, 0x00030003, 408}, {0x411f, SYN_PREG, 4}, {0x411f, 0x00030004, 200},
        {0x411f, 0x00030005, 8}, {0x411f, 0x00030006, 4}, {0x4bc4, 0x1000a150, 4}, {0x41d9, 0x1000ad01, 6}, {0x4bdf, 0x10014003, 704},
    };
    uint32_t at = 16;
    const uint32_t head[4] = {SPK_MIP_MAGIC, 1, N(e), SYN_PREG};
    memcpy(g_mip_file, head, sizeof head);
    for (unsigned i = 0; i < N(e); ++i) {
        const uint32_t h[3] = {e[i].iid, e[i].pid, e[i].size};
        memcpy(g_mip_file + at, h, sizeof h);
        at += 12;
        for (uint32_t b = 0; b < e[i].size; ++b) g_mip_file[at + b] = (uint8_t)(i * 13 + b);
        for (uint32_t b = e[i].size; b < ((e[i].size + 3u) & ~3u); ++b) g_mip_file[at + b] = 0;
        at += (e[i].size + 3u) & ~3u;
    }
    g_mip_bytes = at;
    g_mip_files = 1;
}

static void testProtectedZeroVolume(void)
{
    spk_reset(); spk_files(); mip_files(); g_spk = 3; g_miplay = 1;
    testZeroVolume(FS19XX_GAIN_CAP_PROTECTED);
    CHECK(live.prot_starts == 2 && live.mip_starts == 2 && !live.prot_fallbacks && !live.mip_fallbacks);
    CHECK(!w.vi_open && !w.prot_dev_open && !w.mip_open && !speaker_clock());
    testZeroVolumeAfterSilence();
    testZeroVolumeScrub();
    CHECK(live.prot_starts == 2 && live.mip_starts == 2 && !live.prot_fallbacks && !live.mip_fallbacks);
    spk_reset();
}
// The MIPLAY start's commands after the speaker graph's Re25 up to its open, and from the stream's open to the stream's start.
static const char *kMipStream[] = {"OPEN 0x4001", "CFG 0x6001", "CFG 0x6002", "CFG 0x6004", "OPEN 0xb00000d5", "CFG 0x45c2", "CFG 0x40ee",
                                   "PREPARE 0xb00000d5", "START 0xb00000d5", "PREPARE 0xb0000002", "PREPARE 0xb000019f", "PREPARE 0x4001",
                                   "START 0xb0000002", "START 0xb000019f", "START 0x4001"};
static const char *kMipDown[] = {"STOP 0x4001", "STOP 0xb000019f", "STOP 0xb0000002", "STOP 0xb00000d5", "CLOSE 0xb00000d5", "CLOSE 0x4001",
                                 "CLOSE 0xb000019f", "CLOSE 0xb0000002", "UNMAP 0x55", "PRM REL 0x202"};
// A start with MIPLAY from at: the protection plan's head, MIPLAY's open, its parameters and the driver's configuration (last), the
// stream and the rest. Returns the index after the stream's start.
static unsigned expect_mip_start(unsigned at)
{
    at = expect(at, kProtUp, 7);   // to Re25
    at = expect(at, (const char *const[]){"OPEN 0xb000019f"}, 1);
    const unsigned cfgs = live.spk->plan.mip_chunks + 1;
    for (unsigned i = 0; i < cfgs; ++i) CHECK(at + i < w.ncmd && !strncmp(w.cmd[at + i], "CFG 0x4", 7));
    CHECK(!strcmp(w.cmd[at + cfgs - 1], "CFG 0x4351"));   // the driver's own configuration last
    return expect(at + cfgs, kMipStream, N(kMipStream));
}

static void testMiplay(void)
{
    spk_reset(); spk_files(); mip_files(); g_spk = 1; g_miplay = 1;
    const struct Scenario sc = {9, 231, 1, 0, 12000, AudioPortsUbuntu, 1, burst};
    run(&sc);
    CHECK(!w.violations && live.prot_starts == 1 && live.mip_ready && live.mip_starts == 1 && !live.mip_fallbacks && !live.prot_fallbacks);
    unsigned at = expect_mip_start(live_from());
    const unsigned rounds = monitor_rounds(&at);
    CHECK(rounds >= 2 && w.preg_sets == 0);   // the pregain fixed: no update
    at = expect(at, kMipDown, N(kMipDown));
    CHECK(at == w.ncmd && w.mip_cfgs == 1 && w.mip_rotation == 1 && w.mip_preg == 0 && w.oob_cfgs == 3);
    CHECK(w.sound_periods > 170 && w.sound_periods < 205 && w.peak <= AUDIO_CEILING_MAX && power_ups_after_session() == 4);
    CHECK(logged("PianoMiplayV1: ready: 15 parameters (3902 bytes) of MIPLAY 0xb000019f, 7 of them the Dolby DAP's; request 1 (perf 1, "
                 "pregain fixed 0 dB, rotation 1 (Android's)"));
    CHECK(logged("PianoMiplayV1: speaker start 1: MIPLAY ON (request 1: perf 1, pregain fixed 0 dB, rotation 1 (Android's)): Dolby DAP 0x411f "
                 "in MIPLAY 0xb000019f between the stream and MFC 0x4032; 15 parameters (7 of the DAP)"));
    CHECK(logged("PianoMiplayV1: up: the Dolby DAP runs in MIPLAY 0xb000019f") && logged("PianoSpeakerProtV1: up: SP_RX protects"));
    // off by default with the file there: the protection plan exactly as before
    spk_reset(); spk_files(); mip_files(); g_spk = 1;
    run(&sc);
    at = expect(live_from(), kProtUp, N(kProtUp));
    CHECK(!w.violations && live.mip_ready && !live.mip_starts && !w.mip_cfgs && logged("PianoMiplayV1: speaker start 1: MIPLAY off (request 0)"));
    // asked for without the file: the protection plan without MIPLAY
    spk_reset(); spk_files(); g_spk = 1; g_miplay = 1;
    run(&sc);
    expect(live_from(), kProtUp, N(kProtUp));
    CHECK(!w.violations && !live.mip_ready && logged("PianoMiplayV1: OFF: not staged (test); the protection plan runs without MIPLAY"));
    CHECK(logged("PianoMiplayV1: speaker start 1: MIPLAY off (request 1 asked for: not staged (test))"));
    // asked for without protection: passthrough, MIPLAY off
    spk_reset(); spk_files(); mip_files(); g_miplay = 2;
    run(&sc);
    expect(live_from(), kSpkUp, N(kSpkUp));
    CHECK(!w.violations && !live.mip_starts && logged("MIPLAY off (request 2 asked for: MIPLAY runs only inside the protection plan"));
    // perf 2, rotation 3 (+16 x 4) on another clock variant (piano-audio-spk=5): the same order (the model has no endpoint clock)
    spk_reset(); spk_files(); mip_files(); g_spk = 5; g_miplay = 2 + 64;
    run(&sc);
    CHECK(!w.violations && live.mip_starts == 1 && w.mip_rotation == 3 && count_cmd("START 0xb000019f", live_from()) == 1);
    CHECK(logged("PianoSpeakerProtV1: variant 5") && logged("MIPLAY ON (request 66: perf 2, pregain fixed 0 dB, rotation 3)"));
    expect_mip_start(live_from());
    // a damaged file: refused at init, the protection plan without MIPLAY
    spk_reset(); spk_files(); mip_files(); g_spk = 1; g_miplay = 1; g_mip_file[16] = 0x12;   // the first entry's instance: not MIPLAY's
    run(&sc);
    expect(live_from(), kProtUp, N(kProtUp));
    CHECK(!w.violations && !live.mip_ready && logged("PianoMiplayV1: OFF: spk-dolby.bin: a module that is not in the MIPLAY graph"));
    CHECK(audio_live_miplay_select(&sh, 3) == -1 && audio_live_miplay_select(&sh, 8) == -1 && audio_live_miplay_select(&sh, 0) == 0);
    // machdep.piano_audio_miplay_rot (AudioDsp.cpp miplayRotControl, CTLFLAG_ANYBODY): the rotation-only update the user-session
    // agent writes. 0..3 only; the perf and pregain bits of the request in force are kept; MIPLAY off is never turned on.
    int request = -2;
    CHECK(audio_live_miplay_rotation_request(1, -1, &request) == EINVAL && audio_live_miplay_rotation_request(1, 4, &request) == EINVAL &&
          request == -2);   // refused before anything is proposed
    CHECK(audio_live_miplay_rotation_request(-1, 1, &request) == EPERM && audio_live_miplay_rotation_request(3, 1, &request) == EPERM &&
          audio_live_miplay_rotation_request(1 | 8, 1, &request) == EPERM && audio_live_miplay_rotation_request(128, 1, &request) == EPERM);
    // the bits across every rotation and every valid spelling (with and without a rotation field in force)
    for (int perf = 1; perf <= 2; ++perf)
        for (int preg = 0; preg <= 4; preg += 4)
            for (int k = 0; k <= 4; ++k) {   // the rotation field in force: empty (Android's 1) or r = k - 1
                const int current = perf | preg | (16 * k);
                for (int rotation = 0; rotation <= 3; ++rotation) {
                    CHECK(audio_live_miplay_rotation_request(current, rotation, &request) == 0);
                    CHECK(request == ((current & 7) | (16 * (rotation + 1))) && (request & 3) == perf && (request & 4) == preg);
                    CHECK(spk_miplay_valid(request) && spk_miplay_rotation((uint32_t)request) == (unsigned)rotation);
                }
            }
    request = -2;
    CHECK(audio_live_miplay_rotation_request(0, 1, &request) == EPERM && request == -2);   // refused before anything is proposed
    // the select against the live request: applies, is idempotent (no new generation), and never enables MIPLAY
    audio_live_miplay_select(&sh, 1);
    const uint32_t gen = sh.miplay_gen;
    CHECK(audio_live_miplay_rotation_select(&sh, -1) == EINVAL && audio_live_miplay_rotation_select(&sh, 4) == EINVAL && sh.miplay == 1 &&
          sh.miplay_gen == gen);
    CHECK(audio_live_miplay_rotation_select(&sh, 1) == 0 && sh.miplay == 1 && sh.miplay_gen == gen);   // Android's 1 already in force
    CHECK(audio_live_miplay_rotation_select(&sh, 2) == 0 && sh.miplay == 49 && sh.miplay_gen == gen + 1);
    CHECK(audio_live_miplay_rotation_select(&sh, 2) == 0 && sh.miplay == 49 && sh.miplay_gen == gen + 1);   // idempotent
    CHECK(audio_live_miplay_rotation_select(&sh, 0) == 0 && sh.miplay == 17 && sh.miplay_gen == gen + 2);   // 49 in force: perf kept only
    audio_live_miplay_select(&sh, 2 + 4);   // perf 2, pregain tracked, rotation field empty (this select bumps the gen too)
    CHECK(audio_live_miplay_rotation_select(&sh, 3) == 0 && sh.miplay == (2 | 4 | 64) && sh.miplay_gen == gen + 4);
    CHECK(audio_live_miplay_select(&sh, 0) == 0);   // MIPLAY off
    for (int rotation = 0; rotation <= 3; ++rotation)
        CHECK(audio_live_miplay_rotation_select(&sh, rotation) == EPERM && sh.miplay == 0 && sh.miplay_gen == gen + 5);
    spk_reset();
}

// Any step of a start with MIPLAY refused or unanswered: all of it undone, then the protection plan without MIPLAY (not the
// passthrough graph), which plays; a new request clears the fallback.
static void testMiplayPlanFallback(void)
{
    spk_reset(); spk_files(); mip_files(); g_spk = 1; g_miplay = 1;
    const struct Scenario sc = {9, 0, 1, 0, 9000, AudioPortsUbuntu, 0, steady};
    run(&sc);
    CHECK(!w.violations && live.mip_starts == 1);
    // the start's DSP commands (a refused WRITE and the monitor elsewhere)
    static char lines[96][40];
    unsigned n = 0;
    for (unsigned i = live_from(); i < w.ncmd && n < 96; ++i) {
        if (!strcmp(w.cmd[i], "CFG 0x4046 0x10001fb5") || !strncmp(w.cmd[i], "GET", 3)) break;
        int dup = 0;
        for (unsigned k = 0; k < n; ++k) dup |= !strcmp(lines[k], w.cmd[i]);
        if (!dup) snprintf(lines[n++], sizeof lines[0], "%s", w.cmd[i]);
    }
    CHECK(n > 20 && !strcmp(lines[n - 1], "START 0x4001"));
    for (unsigned k = 0; k < n; ++k)
        for (int drop = 0; drop < 2; ++drop) {
            spk_reset(); spk_files(); mip_files(); g_spk = 1; g_miplay = 1;
            if (drop && !strncmp(lines[k], "MAP ", 4)) continue;
            g_fail = lines[k]; g_drop = drop;
            run(&sc);
            if (w.violations || live.mip_fallbacks != 1 || live.prot_starts != 2 || live.prot_fallbacks)
                fprintf(stderr, "MIPLAY fallback at %s (drop %d): violations %u, %s\n", lines[k], drop, w.violations, w.violation);
            CHECK(!w.violations && live.mip_fallbacks == 1 && live.mip_failed && live.prot_starts == 2 && !live.prot_fallbacks && !live.prot_failed);
            CHECK(logged("PianoMiplayV1: FALLBACK to the protection plan without MIPLAY") && logged("everything it did is undone"));
            CHECK(logged("PianoMiplayV1: speaker start 2: MIPLAY off (request 1 asked for: a MIPLAY fallback of this boot"));
            // the second start is the protection plan as before, and plays
            unsigned second = live_from() + 1;
            while (second < w.ncmd && strcmp(w.cmd[second], kProtUp[0])) ++second;
            expect(second, kProtUp, N(kProtUp));
            CHECK(count_cmd("START 0xb000019f", second) == 0 && w.sound_periods > 250 && live.spk_starts == 2);
        }
    spk_reset();
}

// While a start with MIPLAY runs: a refused period, a monitor command refused, live data under another header, a late period: all
// undone, then the protection plan without MIPLAY. Live data that stay wrong (the header case: the model keeps answering so) fail the
// protection plan too: then its own fallback, the passthrough graph (the second level).
static void testMiplayRunningFallback(void)
{
    static const struct {const char *fail; int kind, header;} cases[] = {{0, 1, 0}, {"GET 0x4046 0x10001fab", 0, 0}, {0, 0, 1}, {0, 3, 0}};
    for (unsigned i = 0; i < N(cases); ++i) {
        const unsigned levels = cases[i].header ? 2u : 1u;
        spk_reset(); spk_files(); mip_files(); g_spk = 1; g_miplay = 1;
        g_fail = cases[i].fail; g_kind = cases[i].kind; g_live_header_bad = cases[i].header;
        const struct Scenario sc = {9, 0, 1, 0, 9000, AudioPortsUbuntu, 0, cases[i].kind ? fault : steady};
        run(&sc);
        CHECK(!w.violations && live.mip_fallbacks == 1 && live.prot_starts == 2 && live.prot_fallbacks == levels - 1 && live.spk_starts == 1 + levels);
        if (levels == 2) CHECK(logged("PianoSpeakerProtV1: FALLBACK to passthrough") && count_cmd("START 0x4005", live_from()) == 1);
        CHECK(logged("PianoMiplayV1: FALLBACK to the protection plan without MIPLAY") && logged("on the protection pair with MIPLAY"));
        const unsigned down = find_cmd("STOP 0xb000019f", live_from());
        CHECK(down < w.ncmd && find_cmd("CLOSE 0xb000019f", down) < w.ncmd && count_cmd("START 0xb000019f", live_from()) == 1);
        CHECK(w.sound_periods > 200 && live.late_stops == 0);
    }
    spk_reset();
}

// The pregain following the volume (request 5): the start carries the volume's pregain, the monitor sends the new one after a change.
static int g_preg_fail;
static void preg_volume(uint32_t t)
{
    steady(t);
    if (t == 2400 && g_preg_fail) {w.fail_match = "CFG 0x411f"; w.fail_after = w.ncmd; w.failures_injected = 0;}   // the monitor's, not the plan's
    if (t == 2500) {audio_live_control(&sh, 50, -1); w.wake = 1;}
}
static void testMiplayPregain(void)
{
    spk_reset(); spk_files(); mip_files(); g_spk = 1; g_miplay = 5;
    const struct Scenario sc = {9, 0, 1, 0, 9000, AudioPortsUbuntu, 0, preg_volume};
    run(&sc);
    CHECK(!w.violations && live.mip_starts == 1 && w.mip_preg == 0 && w.preg_sets == 1);
    CHECK(w.preg_last == spk_preg_q4(audio_volume_q15(50)) && w.preg_last < -100 && live.preg_sent == w.preg_last && live.preg_updates == 1);
    char want[96];
    snprintf(want, sizeof want, "PianoMiplayV1: pregain %d/16 dB (the master volume) to the DAP", w.preg_last);
    CHECK(logged(want) && logged("its pregain follows the master volume") && !live.mip_fallbacks);
    // a refused pregain: a monitor error, MIPLAY's fallback
    spk_reset(); spk_files(); mip_files(); g_spk = 1; g_miplay = 5; g_preg_fail = 1;
    run(&sc);
    g_preg_fail = 0;
    CHECK(!w.violations && live.mip_fallbacks == 1 && live.prot_starts == 2 && !live.prot_fallbacks && logged("Dolby pregain to the DAP (MIPLAY)"));
    CHECK(logged("PianoMiplayV1: FALLBACK to the protection plan without MIPLAY: a monitor command refused or unanswered"));
    spk_reset();
}

// The run-time switch while the speaker is down: MIPLAY from the next start; after a fallback a new request clears it.
static void mip_switch(uint32_t t)
{
    if (t == 200 && !w.out_running) device(1, 0);
    w.amplitude = 16000;
    w.sound_on = (t >= 500 && t < 1500) || (t >= 7000 && t < 8000);
    if (t == 6000 && g_mark == 0) {g_mark = 1; CHECK(live.spk_state == LiveDown && audio_live_miplay_select(&sh, 1) == 0);}
}
static void testMiplaySwitch(void)
{
    spk_reset(); spk_files(); mip_files(); g_spk = 1; g_mark = 0;
    const struct Scenario sc = {9, 0, 1, 0, 12000, AudioPortsUbuntu, 1, mip_switch};
    run(&sc);
    CHECK(!w.violations && g_mark == 1 && live.spk_starts == 2 && live.prot_starts == 2 && live.mip_starts == 1);
    CHECK(logged("speaker start 1: MIPLAY off (request 0)") && logged("speaker start 2: MIPLAY ON (request 1"));
    // a MIPLAY fallback at the first start, then a new request: the second start has MIPLAY again
    spk_reset(); spk_files(); mip_files(); g_spk = 1; g_miplay = 1; g_mark = 0; g_fail = "OPEN 0xb000019f";
    run(&sc);
    CHECK(!w.violations && live.mip_fallbacks == 1 && live.mip_starts == 2 && !live.mip_failed && logged("a new request: the MIPLAY fallback"));
    CHECK(count_cmd("START 0xb000019f", live_from()) == 1);
    spk_reset();
}

// Sleep with MIPLAY up: undone in order and parked; after the wake MIPLAY comes back.
static unsigned mip_stage;
static void mip_sleep(uint32_t t)
{
    if (!w.out_running) device(1, 0);
    w.sound_on = 1; w.amplitude = 12000;
    if (mip_stage == 0 && t >= 3000 && live.spk_state == LiveRunning) {mip_stage = 1; g_mark = (int)w.ncmd; audio_live_sleep(&live, 1);}
    if (mip_stage == 1 && live.parked) {
        CHECK(audio_live_parked(&live) == 1 && !w.mip_open && !w.mip_started && !w.prot_dev_open && !w.map_spk && !any_powered());
        unsigned at = (unsigned)g_mark;
        while (at < w.ncmd && strcmp(w.cmd[at], kMipDown[0])) ++at;
        CHECK(expect(at, kMipDown, N(kMipDown)) == w.ncmd);
        CHECK(audio_live_rearm(&live) == 0);
        mip_stage = 2;
    }
    if (mip_stage == 2 && live.spk_state == LiveRunning && live.mip_active) mip_stage = 3;
}
static void testMiplaySleep(void)
{
    spk_reset(); spk_files(); mip_files(); g_spk = 1; g_miplay = 1; mip_stage = 0;
    const struct Scenario sc = {9, 0, 1, 0, 10000, AudioPortsUbuntu, 0, mip_sleep};
    run(&sc);
    CHECK(!w.violations && mip_stage == 3 && live.mip_starts == 2 && !live.mip_fallbacks && !live.sleep_failed);
    spk_reset();
}

// The private files: missing or mismatched, the speaker plays through the passthrough graph from the start; the boot argument off.
static void testProtFiles(void)
{
    const struct Scenario sc = {9, 0, 1, 0, 6000, AudioPortsUbuntu, 1, burst};
    spk_reset(); g_spk = 1;   // asked for, no files
    run(&sc);
    CHECK(!w.violations && !live.prot_ready && !live.prot_starts && logged("PianoSpeakerProtV1: OFF: not staged (test); the speaker plays"));
    CHECK(logged("PianoSpeakerProtV1: asked for, but not staged (test): the passthrough graph"));
    expect(live_from(), kSpkUp, N(kSpkUp));
    spk_reset(); spk_files(); g_spk = 1; g_spk_file[0] ^= 1;   // not a PSPK file
    run(&sc);
    CHECK(!w.violations && !live.prot_ready && logged("OFF: spk-prot.bin: not a PSPK file") && count_cmd("OPEN 0x4005", live_from()) == 1);
    spk_reset(); spk_files(); g_spk = 1; g_re25_bytes = 15;
    run(&sc);
    CHECK(!w.violations && !live.prot_ready && logged("OFF: spk-re25.bin: missing or not 16 bytes") && count_cmd("OPEN 0x4005", live_from()) == 1);
    spk_reset(); spk_files(); g_spk = 1; g_spk_file[16 + 12 + 4 + 12] = 2;   // the V/I source's lane is not lane 0
    run(&sc);
    CHECK(!w.violations && !live.prot_ready && logged("format or lane that is not the driver's"));
    spk_reset(); spk_files();   // the files there, the boot argument off: ready, not used
    run(&sc);
    CHECK(!w.violations && live.prot_ready && !live.prot_starts && logged("off (piano-audio-spk=0") && count_cmd("OPEN 0x4005", live_from()) == 1);
    CHECK(!logged("PianoSpeakerProtV1: asked for"));
    CHECK(audio_live_spk_select(&sh, 2) == -1 && audio_live_spk_select(&sh, -1) == -1);
    spk_reset();
}

// The run-time switch while the speaker is down: on for the first start, off for the second; after a fallback a new request
// clears it.
static void spk_switch(uint32_t t)
{
    if (t == 200 && !w.out_running) device(1, 0);
    w.amplitude = 16000;
    w.sound_on = (t >= 500 && t < 1500) || (t >= 7000 && t < 8000);
    if (t == 100 && g_mark == 0) {g_mark = 1; CHECK(audio_live_spk_select(&sh, 1) == 0);}
    if (t == 6000 && g_mark == 1) {g_mark = 2; CHECK(live.spk_state == LiveDown && audio_live_spk_select(&sh, g_kind) == 0);}
}
static void testProtSwitch(void)
{
    spk_reset(); spk_files(); g_mark = 0; g_kind = 0;
    const struct Scenario sc = {9, 0, 1, 0, 12000, AudioPortsUbuntu, 1, spk_switch};
    run(&sc);
    CHECK(!w.violations && g_mark == 2 && live.spk_starts == 2 && live.prot_starts == 1);
    CHECK(count_cmd("START 0xb0000002", live_from()) == 1 && count_cmd("START 0x4005", live_from()) == 1);
    CHECK(find_cmd("START 0xb0000002", live_from()) < find_cmd("START 0x4005", live_from()));
    // a fallback at the first start (the speaker graph refused), then a new request: the second start is protected again
    spk_reset(); spk_files(); g_mark = 0; g_kind = 1; g_fail = "OPEN 0xb0000002";
    run(&sc);
    CHECK(!w.violations && g_mark == 2 && live.prot_fallbacks == 1 && live.prot_starts == 2 && !live.prot_failed);
    CHECK(count_cmd("START 0xb0000002", live_from()) == 1 && count_cmd("START 0x4005", live_from()) == 1 && logged("a new request: the fallback"));
    CHECK(find_cmd("START 0x4005", live_from()) < find_cmd("START 0xb0000002", live_from()));
    spk_reset();
}

// Sleep with the pair up: the monitor stops, the pair is undone in order, parked; after the wake the pair comes back.
static unsigned prot_stage;
static void prot_sleep(uint32_t t)
{
    if (!w.out_running) device(1, 0);
    w.sound_on = 1; w.amplitude = 12000;
    if (prot_stage == 0 && t >= 3000 && live.spk_state == LiveRunning) {prot_stage = 1; g_mark = (int)w.ncmd; audio_live_sleep(&live, 1);}
    if (prot_stage == 1 && live.parked) {
        CHECK(audio_live_parked(&live) == 1 && !w.vi_open && !w.vi_started && !w.prot_dev_open && !w.map_spk && !w.clock_on && !any_powered());
        unsigned at = (unsigned)g_mark;
        while (at < w.ncmd && strcmp(w.cmd[at], kProtDown[0])) ++at;   // a monitor command in flight may come first
        CHECK(expect(at, kProtDown, N(kProtDown)) == w.ncmd);
        CHECK(audio_live_rearm(&live) == 0);
        prot_stage = 2;
    }
    if (prot_stage == 2 && live.spk_state == LiveRunning && live.prot_active) prot_stage = 3;
}
static void testProtSleep(void)
{
    spk_reset(); spk_files(); g_spk = 1; prot_stage = 0;
    const struct Scenario sc = {9, 0, 1, 0, 10000, AudioPortsUbuntu, 0, prot_sleep};
    run(&sc);
    CHECK(!w.violations && prot_stage == 3 && live.prot_starts == 2 && !live.prot_fallbacks && !live.sleep_failed);
    spk_reset();
}

// 2026-11-21: gain 243 (Android's) only under protection: the pair plays at 243, the passthrough graph at 231 for the same request,
// and a fallback while playing at 243 comes back on the passthrough graph at 231 (the simulator's rules: no VOLCTRL above 231
// unless the protected speaker graph is open, never above 243).
static void testProtectedGain(void)
{
    spk_reset(); spk_files(); g_spk = 1;
    const struct Scenario sc = {9, 243, 1, 0, 9000, AudioPortsUbuntu, 1, burst};
    run(&sc);
    CHECK(!w.violations && live.prot_starts == 1 && !live.prot_fallbacks && logged("powered up MUTED, gain 243 (-4.5 dB)"));
    CHECK(logged("gain cap 243") && !logged("powered up MUTED, gain 231"));
    spk_reset();   // passthrough, the same request: 231
    run(&sc);
    CHECK(!w.violations && live.prot_starts == 0 && logged("powered up MUTED, gain 231 (-9.0 dB)") && !logged("powered up MUTED, gain 243"));
    spk_reset(); spk_files(); g_spk = 1;   // a monitor command refused while playing at 243: the passthrough graph at 231
    g_fail = "GET 0x4046 0x10001fab";
    const struct Scenario sf = {9, 243, 1, 0, 9000, AudioPortsUbuntu, 0, steady};
    run(&sf);
    CHECK(!w.violations && live.prot_fallbacks == 1 && logged("powered up MUTED, gain 243") && logged("powered up MUTED, gain 231"));
    CHECK(audio_live_gain_select(&sh, 243) == 0 && audio_live_gain_select(&sh, 244) == -1 && audio_live_gain_select(&sh, 255) == -1);
    spk_reset();
}

// ---- duplex-hold1 (2026-11-21, private DUPLEX-VOTES.txt): the A/B switch that holds the VA clocks from before the first path to
// both down. Off: unchanged (a Mic start or stop while the speaker plays requests or releases the two votes and the mclk); 3: no
// PRM request or release of them while the speaker stream runs; 1: only the mclk moves then. One owner per vote in every case.
static int g_hold;
static void hold_config(AudioLiveConfig *c) {c->duplex_hold = g_hold;}
static const char *kHoldUp[] = {"PRM VOTE 1", "PRM VOTE 2", "PRM REQ 0x30c 19200000"};
static const char *kHoldDown[] = {"PRM REL 0x30c", "PRM UNVOTE 2", "PRM UNVOTE 1"};
// B: the speaker plays from 100 ms; the Mic starts at 2000 while it plays and stops at 5000 (its graph down at 8000, the speaker
// still playing); the sound ends at 9000, the device stops at 9500 (the speaker down at about 12000)
static void dx_b(uint32_t t)
{
    if (t == 100) device(1, 0);
    if (t == 2000) device(1, 1);
    if (t == 5000) device(1, 0);
    if (t == 9500) device(0, 0);
    w.amplitude = 12000;
    w.sound_on = t >= 100 && t < 9000;
}
// C: the Mic first (100 ms), the speaker from 1000; the Mic stops at 4000 (down at 7000 while the speaker plays)
static void dx_c(uint32_t t)
{
    if (t == 100) device(0, 1);
    if (t == 1000) device(1, 1);
    if (t == 4000) device(1, 0);
    if (t == 9500) device(0, 0);
    w.amplitude = 12000;
    w.sound_on = t >= 1000 && t < 9000;
}
// The request comes while a Mic run holds its own votes: not applied to the speaker's start; the next Mic start (the speaker
// playing) brings the hold up, then everything is released once both are down.
static void dx_late(uint32_t t)
{
    if (t == 100) device(0, 1);
    if (t == 1000) CHECK(audio_live_hold_select(&sh, 3) == 0 && live.mic_state == LiveRunning && !live.mic_held);
    if (t == 1500) device(1, 1);
    if (t == 3000) device(1, 0);
    if (t == 7000) device(1, 1);
    if (t == 9000) device(1, 0);
    if (t == 9500) device(0, 0);
    w.amplitude = 12000;
    w.sound_on = t >= 1500 && t < 9000;
}
static void testDuplexHold(void)
{
    CHECK(audio_live_hold_select(&sh, 2) == -1 && audio_live_hold_select(&sh, 4) == -1 && audio_live_hold_select(&sh, -1) == -1 &&
          audio_live_hold_select(&sh, 7) == -1);
    struct Scenario sc = {10, 0, 0, 0, 16000, AudioPortsUbuntu, 1, dx_b};
    // off (the control): the Mic's three requests at its start and three releases at its end, all while the speaker plays
    g_hold = 0; g_setup = hold_config;
    run(&sc);
    CHECK(!w.violations && live.spk_starts == 1 && live.mic_starts == 1 && live.hold_starts == 0 && w.prm_while_playing == 6);
    CHECK(logged("duplex-hold1: speaker start 1: hold 0 (requested 0, Mic down): off"));
    CHECK(logged("duplex-hold1: Mic start 1: hold 0, speaker running: the votes and the mclk requested by this plan"));
    // 3 from the boot argument: the votes and the mclk before the speaker's TDM clock, none while it plays, released after both
    g_hold = 3; g_setup = hold_config;
    run(&sc);
    CHECK(!w.violations && live.spk_starts == 1 && live.mic_starts == 1 && live.hold_starts == 1 && w.prm_while_playing == 0);
    unsigned at = expect(live_from(), kHoldUp, N(kHoldUp));
    at = expect(at, kSpkUp, N(kSpkUp));
    CHECK(count_cmd("PRM VOTE 1", live_from()) == 1 && count_cmd("PRM REQ 0x30c 19200000", live_from()) == 1);
    CHECK(count_cmd("VA ON", 0) == 1 && count_cmd("VA OFF", 0) == 1 && count_cmd("START 0x4003", 0) == 1 && count_cmd("STOP 0x4003", 0) == 1);
    CHECK(find_cmd("PRM REL 0x202", at) < find_cmd("PRM REL 0x30c", at) && expect(w.ncmd - N(kHoldDown), kHoldDown, N(kHoldDown)) == w.ncmd);
    CHECK(logged("duplex-hold1: hold 3 up before the speaker starts (hold start 1)") && logged("is down (the votes come before its TDM clock)"));
    CHECK(logged("duplex-hold1: speaker start 1: hold 3 (requested 3, Mic down): the VA clocks are held"));
    CHECK(logged("duplex-hold1: Mic start 1: hold 3, speaker running: no PRM request"));
    CHECK(logged("duplex-hold1: both paths down: the held clocks released (hold 3)") && w.mic_ok > 48000u * 2);
    // 1: the votes held, the Mic's plan requests and releases only the mclk (twice while the speaker plays)
    g_hold = 1; g_setup = hold_config;
    run(&sc);
    CHECK(!w.violations && live.hold_starts == 1 && w.prm_while_playing == 2 && count_cmd("PRM VOTE 1", live_from()) == 1);
    at = expect(live_from(), kHoldUp, 2);
    CHECK(!strcmp(w.cmd[at], "PRM REQ 0x202 6144000") && find_cmd("PRM REQ 0x30c 19200000", at) > find_cmd("START 0x4001", at));
    CHECK(!strcmp(w.cmd[w.ncmd - 1], "PRM UNVOTE 1") && !strcmp(w.cmd[w.ncmd - 2], "PRM UNVOTE 2") && logged("Mic start 1: hold 1, speaker running: the mclk requested"));
    // the owner's stop with both paths and the hold up: the paths undone first, the hold last, nothing left held
    g_hold = 3; g_setup = hold_config;
    sc.end_ms = 4000;
    run(&sc);
    CHECK(!w.violations && live.finished && expect(w.ncmd - N(kHoldDown), kHoldDown, N(kHoldDown)) == w.ncmd);
    CHECK(find_cmd("CLOSE 0x4008", live_from()) < w.ncmd - N(kHoldDown) && find_cmd("PRM REL 0x202", live_from()) < w.ncmd - N(kHoldDown));
    sc.end_ms = 16000;
    // C (the Mic first) with 3: the hold, then the Mic's plan without PRM steps; the speaker joins; the Mic's end while it plays
    // releases nothing
    g_hold = 3; g_setup = hold_config;
    sc.hook = dx_c;
    run(&sc);
    CHECK(!w.violations && live.hold_starts == 1 && w.prm_while_playing == 0 && live.mic_starts == 1 && live.spk_starts == 1);
    at = expect(live_from(), kHoldUp, N(kHoldUp));
    CHECK(!strcmp(w.cmd[at], "OPEN 0x4008") && logged("hold 3 up before the Mic starts") && logged("(requested 3, Mic running on the hold)"));
    CHECK(expect(w.ncmd - N(kHoldDown), kHoldDown, N(kHoldDown)) == w.ncmd);
    // the request while a Mic run holds its own votes: not applied (one owner), then up at the next Mic start
    g_hold = 0; g_setup = hold_config;
    sc.hook = dx_late;
    run(&sc);
    CHECK(!w.violations && live.mic_starts == 2 && live.spk_starts == 1 && live.hold_starts == 1);
    CHECK(logged("speaker start 1: hold 0 (requested 3, Mic running): not applied: a Mic run started before the request"));
    CHECK(logged("hold 3 up before the Mic starts (hold start 1): the LPASS macro and digital codec votes, then the VA mclk 19.2 MHz; the speaker plays"));
    CHECK(logged("Mic start 2: hold 3, speaker running: no PRM request") && expect(w.ncmd - N(kHoldDown), kHoldDown, N(kHoldDown)) == w.ncmd);
    // the hold refused: no hold for this boot's request, both paths start as without it (the Mic's plan with its own votes)
    g_hold = 3; g_setup = hold_config; g_fail = "PRM VOTE 2";
    sc.hook = dx_b;
    run(&sc);
    g_fail = 0;
    CHECK(!w.violations && live.hold_failures == 1 && live.hold_failed == 1 && live.spk_starts == 1 && live.mic_starts == 1);
    CHECK(logged("duplex-hold1: the hold plan failed at LPASS digital codec vote") && logged("hold 0 (requested 3, Mic down): not applied: a hold plan failed"));
    CHECK(!strcmp(w.cmd[live_from()], "PRM VOTE 1") && !strcmp(w.cmd[live_from() + 1], "PRM VOTE 2") && !strcmp(w.cmd[live_from() + 2], "PRM UNVOTE 1"));
    CHECK(!strcmp(w.cmd[live_from() + 3], "PRM REQ 0x202 6144000") && w.prm_while_playing == 6);
    // level 9 (no Mic path): inert, the speaker plan exactly as without it
    g_hold = 3; g_setup = hold_config;
    sc = (struct Scenario){9, 0, 0, 0, 12000, AudioPortsUbuntu, 1, burst};
    run(&sc);
    CHECK(!w.violations && live.hold_starts == 0 && logged("no Mic path at this level: inert") && logged("not applied: no Mic path at this level"));
    at = expect(live_from(), kSpkUp, N(kSpkUp));
    CHECK(expect(at, kSpkDown, N(kSpkDown)) == w.ncmd);
    g_hold = 0;
}
// Sleep and wake with the hold up: parked with nothing held, the hold back first after the wake (testSleepCycles' checks).
static void testHoldSleep(void)
{
    pm_cycle = pm_stage = 0;
    g_setup = hold_three;
    const struct Scenario sc = {10, 160, 6, 0, 10000, AudioPortsUbuntu, 0, sleep_cycles};
    run(&sc);
    CHECK(pm_cycle == 3 && !w.violations && !live.sleep_failed && live.hold_starts == 4 && !live.hold_failures && w.prm_while_playing == 0);
}

// duplex-age1 (private DUPLEX-R3.md): the engine thread stamps sound_at with its own clock, up to a few ms after the worker's tick
// read now. The old unsigned age wrapped and faded a playing speaker out and in; the signed age keeps it playing.
static void testSoundAge(void)
{
    const struct Scenario sc = {9, 231, 1, 0, 6000, AudioPortsUbuntu, 1, steady};
    g_play_ahead_ms = 2; g_age_old = 1;
    run(&sc);
    CHECK(!w.violations && live.ahead_total > 0 && live.fades_silent_total > 0 && logged("duplex-age1 OLD unsigned"));
    g_age_old = 0;
    run(&sc);
    CHECK(!w.violations && live.ahead_total > 0 && live.fades_silent_total == 0 && logged("duplex-age1 signed"));
    CHECK(audio_live_age_select(&sh, 0) == 0 && audio_live_age_select(&sh, 1) == 0 && audio_live_age_select(&sh, 2) == -1);
    g_play_ahead_ms = 0;
    run(&sc);   // the producer on the worker's clock: nothing ahead, nothing faded
    CHECK(!w.violations && live.ahead_total == 0 && live.fades_silent_total == 0);
}

// spk-probe1: the protection pair up without sound for a while, amplifiers down (or up muted),
// the monitor read, the path down at the end; refused without the configuration's switch or without protection; real sound takes over.
static uint32_t g_probe_req, g_probe_at, g_probe_mute_at, g_probe_snd_from, g_probe_snd_to, g_probe_dev_at;
static uint32_t g_probe_sleep_at;
static int g_probe_rc, g_probe_text_ok, g_probe_down_after;
static char g_probe_text[480];
static void probe_setup(AudioLiveConfig *c) {c->spk_probe = 1;}
static void probe_hook(uint32_t t)
{
    if (g_probe_mute_at && t == g_probe_mute_at) audio_live_control(&sh, -1, 1);
    if (g_probe_dev_at && t == g_probe_dev_at && !w.out_running) device(1, 0);
    if (g_probe_sleep_at && t == g_probe_sleep_at) audio_live_sleep(&live, 1);
    w.amplitude = 20000;
    w.sound_on = g_probe_snd_to && t >= g_probe_snd_from && t < g_probe_snd_to;
    if (t == g_probe_at && g_probe_rc == -2) g_probe_rc = audio_live_spk_probe(&sh, g_probe_req);
    if (t == g_probe_at + 5000) {
        AudioLiveSpkStatus status;
        audio_live_spk_status(&live, &status);
        audio_live_spk_live_text(&status, now_ms(), g_probe_text, sizeof g_probe_text);
        g_probe_text_ok = strstr(g_probe_text, "amp0 r0-permille 1020 f0 800 q 3 t-dC 0 ok") &&
                          strstr(g_probe_text, "why running") && strstr(g_probe_text, "prot active");
    }
    if (t == 11500) g_probe_down_after = live.spk_state == LiveDown && !w.prot_dev_open && !w.vi_open && !any_powered();
}
static void probe_reset(void)
{
    g_probe_req = 6; g_probe_at = 1000; g_probe_mute_at = g_probe_snd_from = g_probe_snd_to = g_probe_dev_at = 0;
    g_probe_sleep_at = 0;
    g_probe_rc = -2; g_probe_text_ok = g_probe_down_after = 0; g_probe_text[0] = 0;
}
static void testSpkProbe(void)
{
    const struct Scenario sc = {9, 0, 0, 0, 12000, AudioPortsUbuntu, 1, probe_hook};
    // the request's range
    audio_live_shared_init(&sh, g_out_ring, g_in_ring, AUDIO_Q15_ONE);
    CHECK(audio_live_spk_probe(&sh, 0) == EINVAL && audio_live_spk_probe(&sh, 31) == EINVAL && audio_live_spk_probe(&sh, 100) == EINVAL);
    CHECK(audio_live_spk_probe(&sh, 131) == EINVAL && audio_live_spk_probe(&sh, UINT32_MAX) == EINVAL);
    CHECK(audio_live_spk_probe(&sh, 1) == 0 && audio_live_spk_probe(&sh, 130) == EBUSY);
    // A: no device, no sound, amplifiers down: the pair up, the monitor read, nothing powered, nothing played, down at the end
    spk_reset(); spk_files(); g_spk = 1; probe_reset(); g_setup = probe_setup;
    run(&sc);
    CHECK(g_probe_rc == 0 && !w.violations && live.prot_starts == 1 && live.spk_starts == 1 && !live.prot_fallbacks && live.probe_runs == 1);
    CHECK(power_ups_after_session() == 0 && w.unmutes == 0 && w.sound_periods == 0 && live.probe_up == 1);
    unsigned at = expect(live_from(), kProtUp, N(kProtUp));
    const unsigned rounds = monitor_rounds(&at);
    CHECK(rounds >= 2 && rounds <= 4 && live.probe_reads == rounds && live.live_reads == rounds);
    at = expect(at, kProtDown, N(kProtDown));
    CHECK(at == w.ncmd && logged("spk-probe1: probe 1: the protection pair for 6 s without sound, amplifiers left powered down (speaker down)"));
    CHECK(logged("spk-probe1: amplifiers left powered down") && logged("spk-probe1: probe 1 over: done: the pair came up and the monitor read"));
    CHECK(logged("PianoSpeakerProtV1 live ch3 slot 3 r0 7.097 ohm (102.0% of Re25)"));
    if (!g_probe_text_ok) fprintf(stderr, "spk_live text: %s\n", g_probe_text);
    CHECK(g_probe_text_ok && g_probe_down_after && !live.probing && !live.probe_noamps);
    {   // the text after the run: the outcome and four amplifiers, relative values only (no ohms)
        char t[480];
        AudioLiveSpkStatus status;
        audio_live_spk_status(&live, &status);
        audio_live_spk_live_text(&status, now_ms(), t, sizeof t);
        CHECK(strstr(t, "probe enabled requests 1 runs 1 refused 0 until-ms 0 reads ") && strstr(t, "why done: the pair came up and the monitor read"));
        CHECK(strstr(t, "; amp3 r0-permille 1020 f0 830 q 6 t-dC 0 ok") && !strstr(t, "ohm"));
        char small[24];
        CHECK(audio_live_spk_live_text(&status, now_ms(), small, sizeof small) == sizeof small - 1 && small[sizeof small - 1] == 0);
    }
    // B: the default configuration refuses the request and starts nothing.
    spk_reset(); spk_files(); g_spk = 1; probe_reset();
    run(&sc);
    CHECK(g_probe_rc == 0 && !w.violations && live.spk_starts == 0 && live.probe_refused == 1 && !live.probe_runs);
    CHECK(logged("spk-probe1: request 6 refused: not enabled (piano-audio-spk-probe=1)"));
    // C: protection not asked for: refused
    spk_reset(); spk_files(); g_spk = 0; probe_reset(); g_setup = probe_setup;
    run(&sc);
    CHECK(!w.violations && live.spk_starts == 0 && logged("refused: protection not asked for"));
    // D: a muted device offers PCM throughout a probe with amps powered. The deadline overrides the 30 s playback idle timer.
    struct Scenario slow_idle = sc;
    slow_idle.idle_ms = 30000;
    spk_reset(); spk_files(); g_spk = 1; probe_reset(); g_probe_req = 106; g_setup = probe_setup;
    g_probe_mute_at = 100; g_probe_dev_at = 200; g_probe_snd_from = 300; g_probe_snd_to = 12000;
    run(&slow_idle);
    CHECK(!w.violations && live.prot_starts == 1 && live.spk_starts == 1 && power_ups_after_session() == 4 && w.unmutes == 0);
    CHECK(w.sound_periods == 0 && live.probe_reads >= 2 && logged("amplifiers powered up and held MUTED") && g_probe_down_after);
    // E: real sound during the amplifier-less probe: that start ends, the path comes back with the amplifiers and plays
    spk_reset(); spk_files(); g_spk = 1; probe_reset(); g_probe_req = 8; g_probe_at = 500; g_probe_dev_at = 2000;
    g_probe_snd_from = 2500; g_probe_snd_to = 5000; g_setup = probe_setup;
    run(&sc);
    CHECK(!w.violations && live.spk_starts == 2 && live.prot_starts == 2 && !live.prot_fallbacks && power_ups_after_session() == 4);
    CHECK(w.unmutes == 4 && w.sound_periods > 50 && logged("spk-probe1: probe 1 over: ended: real sound took over"));
    CHECK(logged("spk-probe1: sound during the amplifier-less probe"));
    // F: an existing playback run keeps ownership of the path.
    spk_reset(); spk_files(); g_spk = 1; probe_reset(); g_setup = probe_setup;
    g_probe_dev_at = 500; g_probe_snd_from = 800; g_probe_snd_to = 6000; g_probe_at = 2500;
    run(&sc);
    CHECK(!w.violations && live.probe_refused == 1 && live.probe_runs == 0 && live.spk_starts == 1);
    CHECK(w.sound_periods > 300 && logged("refused: the speaker path is busy"));
    // G: a failed probe unwinds. A normal playback start owns any passthrough fallback.
    const char *failures[] = {"OPEN 0xb0000002", "GET 0x4046 0x10001fab"};
    for (unsigned i = 0; i < N(failures); ++i) {
        spk_reset(); spk_files(); g_spk = 1; probe_reset(); g_setup = probe_setup;
        g_fail = failures[i];
        run(&sc);
        CHECK(!w.violations && live.prot_fallbacks == 1 && live.spk_starts == 1 && !live.probing);
        CHECK(find_cmd("OPEN 0x4005", live_from()) == w.ncmd && g_probe_down_after && logged("ended: protection unavailable"));
    }
    // H: sleep cancels an active probe and the path parks.
    spk_reset(); spk_files(); g_spk = 1; probe_reset(); g_setup = probe_setup;
    g_probe_sleep_at = 3000;
    run(&sc);
    CHECK(!w.violations && live.parked && !live.probing && g_probe_down_after);
    CHECK(logged("cancelled: the system sleeps"));
    spk_reset(); g_setup = 0;
}

static void probe_reentry(uint32_t t)
{
    probe_hook(t);
    if (t == g_probe_at) CHECK(audio_live_spk_probe(&sh, 130) == EBUSY);
    if (t == 5000) {
        CHECK(live.probing && !any_powered());
        CHECK(audio_live_spk_probe(&sh, 130) == EBUSY);
    }
}

static void testProbeReentry(void)
{
    const struct Scenario sc = {9, 0, 0, 0, 12000, AudioPortsUbuntu, 1, probe_reentry};
    spk_reset(); spk_files(); g_spk = 1; probe_reset(); g_setup = probe_setup;
    run(&sc);
    CHECK(!w.violations && live.probe_runs == 1 && g_probe_down_after && live.probe_reads >= 2);
    CHECK(power_ups_after_session() == 0 && !w.unmutes && !w.sound_periods);
    spk_reset();
}

static void probe_abort_pending_map(uint32_t t)
{
    probe_hook(t);
    if (!live.aborting && live.splan.in_flight && live.splan.seq.pending_opcode == AR_OP_MEM_MAP)
        audio_live_abort(&live, 0, now_ms());
}

static void testProbeAbortPendingMap(void)
{
    const struct Scenario sc = {9, 0, 0, 0, 12000, AudioPortsUbuntu, 1, probe_abort_pending_map};
    spk_reset(); spk_files(); g_spk = 1; probe_reset(); g_setup = probe_setup;
    g_probe_req = 106;
    run(&sc);
    CHECK(!w.violations && live.probe_runs == 1 && !live.probing && !live.timeouts);
    CHECK(count_cmd("UNMAP 0x55", live_from()) == 1 && power_ups_after_session() == 0);
    CHECK(!w.unmutes && !w.sound_periods && logged("cancelled: the audio worker stopped"));
    CHECK(audio_live_spk_probe(&sh, 30) == ENXIO);
    spk_reset();
}

static unsigned g_old_monitor_injected;
static void probe_old_monitor_reply(uint32_t t)
{
    probe_hook(t);
    if (!g_old_monitor_injected && w.live_gets == 2 && live.xplan.in_flight) {
        CHECK(live.live_reads == 1 && w.live_reply.n > 0);
        audio_live_receive(&live, w.live_reply.b, w.live_reply.n, now_ms());
        CHECK(live.xplan.in_flight && live.live_reads == 1);
        g_old_monitor_injected = 1;
    }
}

static void testProbeOldMonitorReply(void)
{
    const struct Scenario sc = {9, 0, 0, 0, 12000, AudioPortsUbuntu, 1, probe_old_monitor_reply};
    spk_reset(); spk_files(); mip_files(); g_spk = g_miplay = 1; probe_reset(); g_setup = probe_setup;
    g_old_monitor_injected = 0;
    run(&sc);
    CHECK(g_old_monitor_injected && live.mip_starts == 1 && !live.mip_fallbacks && !live.prot_fallbacks);
    CHECK(live.live_reads == w.live_gets && live.probe_reads >= 2 && g_probe_down_after);
    CHECK(!w.violations && !power_ups_after_session() && !w.sound_periods);
    spk_reset();
}

static void testProbeMalformedLiveData(void)
{
    const struct Scenario sc = {9, 0, 0, 0, 12000, AudioPortsUbuntu, 1, probe_hook};
    for (int bad = ShortLiveHeader; bad <= EmptyLiveData; ++bad) {
        spk_reset(); spk_files(); mip_files(); g_spk = g_miplay = 1; probe_reset(); g_setup = probe_setup;
        g_live_header_bad = bad;
        run(&sc);
        CHECK(!w.violations && live.mip_fallbacks == 1 && live.prot_fallbacks == 1 && live.spk_starts == 2);
        CHECK(live.live_reads == 0 && live.probe_reads == 0 && !live.probing && g_probe_down_after);
        CHECK(!power_ups_after_session() && !w.sound_periods && !w.unmutes && count_cmd("OPEN 0x4005", live_from()) == 0);
        CHECK(logged(bad == EmptyLiveData ? "an empty live-data reply" : "live data under another header"));
    }
    spk_reset();
}

static void testSpkLiveBounds(void)
{
    AudioLiveSpkStatus status = {.live_reads = 1, .live_at = UINT32_MAX - 10, .enabled = 1};
    for (unsigned c = 0; c < 4; ++c) status.re25[c] = 10000;
    status.live_data = (SpkLive){
        .re = {7000, 15000, 10000, UINT32_MAX},
        .temp = {4096, (uint32_t)-4096, 0, (uint32_t)INT32_MIN},
        .f0 = {200 * 256, 2000 * 256, 2000 * 256 + 1, 0},
        .q = {3, 4, 5, UINT32_MAX},
    };
    char line[640];
    audio_live_spk_live_text(&status, 5, line, sizeof line);
    CHECK(strstr(line, "age-ms 16"));
    CHECK(strstr(line, "amp0 r0-permille 700 f0 200 q 3 t-dC 10 ok"));
    CHECK(strstr(line, "amp1 r0-permille 1500 f0 2000 q 4 t-dC -10 ok"));
    CHECK(strstr(line, "amp2 r0-permille 1000 f0 2000 q 5 t-dC 0 check"));
    CHECK(strstr(line, "amp3 r0-permille 429496729 f0 0 q 4294967295 t-dC -5242880 check"));
    status.live_data.f0[2] = 200 * 256;
    status.live_data.re[2] = 15001;
    audio_live_spk_live_text(&status, 5, line, sizeof line);
    CHECK(strstr(line, "amp2 r0-permille 1500 f0 200 q 5 t-dC 0 check"));
}

static unsigned lost_map_reply;
static void drop_live_map(const uint8_t *packet, uint32_t size)
{
    ArAnswer answer;
    if (ar_parse(packet, size, &answer) == ArMapped && live.splan.in_flight &&
        answer.token == live.splan.seq.pending_token) {
        ++lost_map_reply;
        return;
    }
    audio_live_receive(&live, packet, size, now_ms());
}

static void testLostMapRetainsBacking(void)
{
    spk_reset(); spk_files(); mip_files(); g_spk = 3; g_miplay = 1;
    lost_map_reply = 0;
    fixture_receive = drop_live_map;
    const struct Scenario sc = {9, 243, 1, 15000, 3200, AudioPortsUbuntu, 1, steady};
    run(&sc);
    fixture_receive = 0;
    CHECK(!w.violations && lost_map_reply == 1 && w.map_spk && !speaker_clock());
    CHECK(live.spk_state == LiveOff && live.splan.seq.mapping_uncertain && live.timeouts == 1);
    CHECK(!live.mip_fallbacks && !live.prot_fallbacks && !w.power_ups);
    CHECK(count_cmd("MAP 0x19da00000", live_from()) == 1 && !count_cmd("UNMAP 0x55", live_from()));
    CHECK(g_dma[AUDIO_DMA_PARAM] != 0);  // retain OOB data in the still-owned map
    spk_reset();
}

static int refuse_commands(const uint8_t *packet, uint32_t size)
{
    GprPacket p;
    CHECK(gpr_decode(packet, size, &p) == GprOk);
    return now_ms() >= g_t0 && g_t0 && p.opcode != AR_OP_WRITE && p.opcode != AR_OP_READ;
}

static void testQueueStall(void)
{
    g_t0 = 0;
    fixture_send = refuse_commands;
    const struct Scenario sc = {10, 243, 1, 15000, 4500, AudioPortsUbuntu, 1, both};
    run(&sc);
    fixture_send = 0;
    CHECK(!w.violations && live.queue_full && !live.timeouts);
    CHECK(live.spk_state == LiveOff && live.mic_state == LiveOff);
    CHECK(live.splan.seq.error == ArSeqErrUnsent && live.mplan.seq.error == ArSeqErrUnsent);
    CHECK(!live.splan.seq.mapping_uncertain && !live.mplan.seq.mapping_uncertain);
    CHECK(w.ncmd == live_from() && logged("enqueue expired"));
}

static void abort_with_lost_monitor(uint32_t t)
{
    steady(t);
    if (live.xplan.in_flight && live.xplan.seq.pending_opcode == AR_OP_GET_CFG && w.failures_injected && !live.aborting)
        audio_live_abort(&live, 0, now_ms());
}

static void testLostMonitorDuringStop(void)
{
    spk_reset(); spk_files(); mip_files(); g_spk = 3; g_miplay = 1;
    g_fail = "GET 0x4046 0x10001fab"; g_drop = 1;
    const struct Scenario sc = {9, 243, 1, 15000, 4500, AudioPortsUbuntu, 0, abort_with_lost_monitor};
    run(&sc);
    CHECK(!w.violations && live.finished && live.timeouts == 1 && !live.xplan.in_flight);
    CHECK(!any_powered() && !w.map_spk && !speaker_clock() && !w.mip_open && !w.vi_open);
    CHECK(count_cmd("UNMAP 0x55", live_from()) == 1);
    spk_reset();
}

static unsigned recovered_sleep;
static void sleep_after_monitor_recovery(uint32_t t)
{
    steady(t);
    if (!recovered_sleep && live.mip_fallbacks && live.unmuted) {
        CHECK(live.timeouts == 1 && live.prot_active && !live.mip_active);
        w.strict = 1; // the recovered path must drain normally
        audio_live_sleep(&live, 1);
        recovered_sleep = 1;
    }
    if (recovered_sleep == 1 && live.parked) {
        CHECK(audio_live_parked(&live) == 1 && !any_powered() && !w.map_spk && !speaker_clock());
        recovered_sleep = 2;
    }
}

static void testSleepAfterMonitorRecovery(void)
{
    spk_reset(); spk_files(); mip_files(); g_spk = 3; g_miplay = 1;
    g_fail = "GET 0x4046 0x10001fab"; g_drop = 1;
    recovered_sleep = 0;
    const struct Scenario sc = {9, 243, 1, 15000, 5200, AudioPortsUbuntu, 0, sleep_after_monitor_recovery};
    run(&sc);
    CHECK(!w.violations && recovered_sleep == 2 && !live.sleep_failed && live.timeouts == 1);
    spk_reset();
}

static unsigned daily_stage, daily_parked_at;
static void daily_config(AudioLiveConfig *c)
{
    c->mic_route = 4;
}

static void daily_sleep_idle(uint32_t t)
{
    if (!t && !w.in_running) device(1, 1);
    w.sound_on = 1; w.amplitude = INT16_MAX;
    if (daily_stage == 0 && t == 1200) {
        CHECK(live.mip_active && live.unmuted && live.cap.returned);
        audio_live_control(&sh, 9, 1);
        daily_stage = 1;
    }
    if (daily_stage == 1 && t >= 1200 && t < 1300) {
        audio_live_control(&sh, (int)(t % 101), (int)(t % 2));
        if (t >= 1298) audio_live_control(&sh, 12, 1);
    }
    if (daily_stage == 1 && t > 1300 && live.spk_state == LiveDown) {
        CHECK(t >= 15000 && live.mic_state == LiveRunning && w.map_mic && w.va_on);
        CHECK(!any_powered() && !w.map_spk && !speaker_clock() && !w.mip_open);
        audio_live_control(&sh, 33, 0);
        daily_stage = 2;
    }
    if (daily_stage == 2 && live.unmuted && live.mip_active) {
        CHECK(live.mip_starts == 2);
        for (unsigned i = 0; i < AUDIO_AMPS; ++i) CHECK(live.amps->amp[i].gain == 243);
        audio_live_sleep(&live, 1);
        daily_stage = 3;
    }
    if (daily_stage == 3) {
        audio_live_control(&sh, (int)(t % 101), (int)(t % 2));
        if (live.parked) {
            CHECK(!w.map_spk && !w.map_mic && !w.va_on && !w.va_votes && !w.va_mclk && !speaker_clock());
            CHECK(!any_powered() && !w.mip_open && !w.vi_open && sh.want_in && sh.want_out);
            daily_parked_at = t;
            daily_stage = 4;
        }
    }
    if (daily_stage == 4 && t - daily_parked_at == 100) {
        audio_live_control(&sh, 69, 0);
        CHECK(audio_live_rearm(&live) == 0);
        daily_stage = 5;
    }
    if (daily_stage == 5 && live.unmuted && live.cap.returned && live.gain_now == audio_volume_q15(69)) {
        CHECK(live.mip_request == 1 && live.mip_starts == 3 && live.preg_sent == 0 && live.mic_route == 4);
        for (unsigned i = 0; i < AUDIO_AMPS; ++i) CHECK(live.amps->amp[i].gain == 243);
        daily_stage = 6;
    }
}

static void testDailySleepAndIdle(void)
{
    spk_reset(); spk_files(); mip_files(); g_spk = 3; g_miplay = 1;
    daily_stage = daily_parked_at = 0;
    g_setup = daily_config;
    const struct Scenario sc = {10, 243, 1, 15000, 21500, AudioPortsUbuntu, 0, daily_sleep_idle};
    run(&sc);
    CHECK(daily_stage == 6 && !w.violations && !live.sleep_failed && !live.mip_fallbacks && !live.prot_fallbacks);
    CHECK(live.peak <= AUDIO_CEILING_MAX && !live.chain.clamped && live.mic_starts == 2);
    spk_reset();
}

static struct Answer retired_read;
static unsigned late_read_replayed;
static void replay_retired_read(const uint8_t *packet, uint32_t size)
{
    ArAnswer answer;
    if (ar_parse(packet, size, &answer) == ArReadDone) {
        if (live.mic_starts == 1 && !retired_read.n) {
            CHECK(size <= sizeof retired_read.b);
            memcpy(retired_read.b, packet, size);
            retired_read.n = size;
        } else if (live.mic_starts == 2 && !late_read_replayed) {
            ArAnswer old;
            CHECK(ar_parse(retired_read.b, retired_read.n, &old) == ArReadDone);
            CHECK(old.address == answer.address && old.handle == answer.handle && old.token != answer.token);
            const unsigned in_flight = live.cap.in_flight;
            audio_live_receive(&live, retired_read.b, retired_read.n, now_ms());
            CHECK(live.cap.in_flight == in_flight && !live.cap.errors && !live.cap_error);
            late_read_replayed = 1;
        }
    }
    audio_live_receive(&live, packet, size, now_ms());
}

static void abruptly_reopen_mic(uint32_t t)
{
    if (t == 100 || t == 3800) device(0, 1);
    if (t == 2200) device(0, 0);
}

static void testRetiredCaptureCompletion(void)
{
    retired_read.n = late_read_replayed = 0;
    fixture_receive = replay_retired_read;
    const struct Scenario sc = {10, 243, 1, 600, 6200, AudioPortsUbuntu, 1, abruptly_reopen_mic};
    run(&sc);
    fixture_receive = 0;
    CHECK(late_read_replayed && live.mic_starts == 2 && !w.violations && !live.cap_error && !live.cap.errors);
    CHECK(sh.input_hal.delivered > PIANO_AUDIO_RATE && !sh.input_hal.missing);
    CHECK(count_cmd("UNMAP 0x77", live_from()) == 2);
}

static void pd_restart(uint32_t t)
{
    both(t);
    if (t == 1200) {
        CHECK(live.mic_state == LiveRunning && live.spk_state == LiveRunning && live.unmuted);
        ++w.o.charger_generation;
        w.off = 1;
    }
}

static void testPdrDuringDuplex(void)
{
    const struct Scenario sc = {10, 243, 1, 15000, 2500, AudioPortsUbuntu, 1, pd_restart};
    run(&sc);
    CHECK(!w.violations && live.finished && live.off && guard.reason == AdgReasonCharger);
    CHECK(!sh.accepting && !sh.capturing && sh.input_fault && !any_powered() && !w.sends_after_off);
    CHECK(live.splan.seq.mapping_uncertain && live.mplan.seq.mapping_uncertain);
    CHECK(audio_live_parked(&live) == -1 && audio_live_rearm(&live) == -1);
}

static unsigned mic_sleep_stage;
static void mic_start_close_and_sleep(uint32_t t)
{
    if (mic_sleep_stage == 0 && t >= 100) {
        device(0, 1);
        mic_sleep_stage = 1;
    }
    if (mic_sleep_stage == 1 && live.mplan.in_flight && live.mplan.seq.pending_opcode == AR_OP_MEM_MAP) {
        CHECK(w.map_mic && live.mic_state == LiveStarting);
        device(0, 0);
        mic_sleep_stage = 2;
    }
    if (mic_sleep_stage == 2 && live.mic_state == LiveDown) {
        CHECK(!w.map_mic && !w.va_on && !w.va_votes && !w.va_mclk);
        CHECK(!live.cap.sent && count_cmd("UNMAP 0x77", live_from()) == 1);
        device(0, 1);
        mic_sleep_stage = 3;
    }
    if (mic_sleep_stage == 3 && sh.input_hal.delivered >= 48000) {
        audio_live_sleep(&live, 1);
        mic_sleep_stage = 4;
    }
    if (mic_sleep_stage == 4 && live.parked) {
        CHECK(audio_live_parked(&live) == 1 && sh.want_in && !sh.want_out);
        CHECK(!w.map_mic && !w.va_on && !w.va_votes && !w.va_mclk);
        CHECK(audio_live_rearm(&live) == 0);
        mic_sleep_stage = 5;
    }
    if (mic_sleep_stage == 5 && live.mic_state == LiveRunning && live.cap.returned >= 20) {
        CHECK(sh.input_runs == 2 && sh.input_primed && !sh.input_hal.missing);
        mic_sleep_stage = 6;
    }
}

static void testMicOnlySleepAndStartCancellation(void)
{
    mic_sleep_stage = 0;
    g_setup = daily_config;
    const struct Scenario sc = {10, 243, 1, 15000, 4200, AudioPortsUbuntu, 1, mic_start_close_and_sleep};
    run(&sc);
    CHECK(!w.violations && !live.sleep_failed && mic_sleep_stage == 6);
    CHECK(live.mic_starts == 3 && !live.spk_starts && count_cmd("UNMAP 0x77", live_from()) == 3);
}

static void testOwnerSleepCadence(void)
{
    const uint32_t idle = AUDIO_LIVE_IDLE_TICK_MS;
    CHECK(piano_audio_owner_delay(idle, 0, 0, 0) == idle);
    CHECK(piano_audio_owner_delay(idle, 1, 0, 1) == 5);  /* drain */
    CHECK(piano_audio_owner_delay(idle, 1, 0, 0) == 5);  /* no clean park */
    CHECK(piano_audio_owner_delay(idle, 1, 1, 0) == idle);
    CHECK(piano_audio_owner_delay(idle, 1, 1, 1) == 5);  /* wake pending on ADSP */
    CHECK(piano_audio_owner_delay(2, 1, 0, 1) == 2);     /* in-flight plan */
    CHECK(piano_audio_owner_delay(5, 0, 0, 0) == 5);     /* running streams */
    CHECK(piano_audio_owner_delay(0, 1, 0, 1) == 0);     /* owner exiting */
}

static void testWarmCaptureBoundary(void)
{
    AudioLiveShared shared;
    audio_live_shared_init(&shared, g_out_ring, g_in_ring, AUDIO_Q15_ONE);
    audio_live_running(&shared, 0, 1);
    shared.capturing = 1;
    for (unsigned i = 0; i < AUDIO_LIVE_MIC_RING * 2; ++i) g_in_ring[i] = 141;
    shared.in.head = AUDIO_LIVE_MIC_RING;
    audio_live_running(&shared, 0, 0);
    audio_live_running(&shared, 0, 1);
    int16_t fresh[PIANO_AUDIO_LEGACY_PERIOD_FRAMES];
    CHECK(!audio_live_capture(&shared, fresh, 0, 1));
    CHECK(!audio_live_capture(&shared, fresh, PIANO_AUDIO_LEGACY_PERIOD_FRAMES, 1));
    CHECK(shared.input_hal.startup == PIANO_AUDIO_LEGACY_PERIOD_FRAMES && !audio_ring_fill(&shared.in));
    audio_live_running(&shared, 0, 0);
}

int main(void)
{
    preset_bytes = sfsm_build(preset, sizeof preset, 0);
    CHECK(preset_bytes > 100);
    hal_transport_replay();
    CHECK(audio_volume_q15(100) == AUDIO_Q15_ONE && audio_volume_q15(0) == 0 && audio_volume_q15(98) == 32713);
    CHECK(audio_ceiling_db(1) == AUDIO_CEILING_MAX && audio_ceiling_db(20) == 3277 && audio_ceiling_db(0) == AUDIO_CEILING_TEST);
    CHECK(audio_ceiling_db(6) == 16422 && audio_ceiling_db(41) == AUDIO_CEILING_TEST);
    testLevel8(AudioPortsUbuntu);
    testLevel8(AudioPortsSheng);
    testLevel8(AudioPortsSun);
    testRestart();
    testDeviceStopHold();
    testSilentDevice();
    testLevel9();
    testZeroVolume(192);
    testZeroVolumeAfterSilence();
    testZeroVolumeScrub();
    testProtectedZeroVolume();
    testLevel8Caps();
    testGainSwitch();
    testDrift(200);
    testDrift(-200);
    testFaults();
    testLateRecovery();
    testPlanFailures();
    testMicClock();
    testMic();
    testMicNsDuplex();
    testMicNsFallback();
    testMicRoutes();
    testMicTap();
    testMicQuad();
    testMicRoutePendingAndFailedRelease();
    testInputControlsAndWrap();
    testMicShortRestart();
    testMicDual();
    testMicDualDefault();
    testDuplexMicRestartDuringDrain();
    testMicReopenDuringRelease();
    testMicLateRecovery();
    testQueueFull();
    testQueueStall();
    testWarmCaptureBoundary();
    testMicOnlySleepAndStartCancellation();
    testOwnerSleepCadence();
    testRetiredCaptureCompletion();
    testPdrDuringDuplex();
    testLoadedMonitor();
    testSleepCycles();
    testSleepPendingMap();
    testFailSafeMute();
    testLedgerOverflow();
    testEpochStarts();
    testProtection();
    testSpkProbe();
    testProbeReentry();
    testProbeAbortPendingMap();
    testProbeOldMonitorReply();
    testProbeMalformedLiveData();
    testSpkLiveBounds();
    testProtPlanFallback();
    testProtRunningFallback();
    testProtFiles();
    testProtSwitch();
    testProtSleep();
    testProtectedGain();
    testMiplay();
    testMiplayPlanFallback();
    testMiplayRunningFallback();
    testMiplayPregain();
    testMiplaySwitch();
    testMiplaySleep();
    testDailySleepAndIdle();
    testLostMapRetainsBacking();
    testLostMonitorDuringStop();
    testSleepAfterMonitorRecovery();
    testSoundAge();
    testDuplexHold();
    testHoldSleep();
    printf("PASS live: %u checks\n", checks);
    return 0;
}
