/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Leo Zhang. */
/* "Mic (noise reduced)": the tap -> RNNoise -> FIFO core (MicNsCore.h). */
#include "MicNsCore.h"
#include <math.h>
#include <string.h>
#include "rnnoise.h"

#define FIFO_MASK (MICNS_FIFO - 1u)
_Static_assert((MICNS_FIFO & FIFO_MASK) == 0, "the FIFO is a power of two");
_Static_assert(MICNS_MAX_READ + MICNS_RESERVE + MICNS_EXCESS + 2u * MICNS_BLOCK <= MICNS_FIFO, "the FIFO holds the largest target");

static uint32_t fifo_fill(const MicNs *m) {return (uint32_t)(m->head - m->tail);}
/* The tap's layout, normalized (an unset or unknown field reads as the mono mix): 1 the mono mix, 2 the endfire pair,
 * 4 the quad (mic-quad1; the suppressor keeps its pair, samples 0 and 1 of each frame: DEC0/DMIC0, DEC1/DMIC2). */
static uint32_t tap_layout(const PianoTapHeader *tap)
{
    const uint32_t c = audio_tap_channels(tap);
    return c == 2u || c == 4u ? c : 1u;
}
static uint64_t now(const MicNs *m) {return m->ticks ? m->ticks() : 0;}

static void prime_state(DenoiseState *st)
{
    float in[MICNS_BLOCK] = {0}, out[MICNS_BLOCK];
    (void)rnnoise_process_frame(st, out, in);
}

static void new_state(MicNs *m)
{
    if (m->st) {rnnoise_destroy(m->st); m->st = 0;}
    if (m->bypass) return;
    m->st = rnnoise_create(0);
    if (m->st) prime_state(m->st);
}

int micns_init(MicNs *m, const PianoTapHeader *tap, int bypass, uint64_t (*ticks)(void))
{
    if (!m) return -1;
    memset(m, 0, sizeof *m);
    m->tap = tap;
    m->bypass = bypass;
    m->ticks = ticks;
    new_state(m);
    return bypass || m->st ? 0 : -1;
}

int micns_start(MicNs *m, const PianoTapHeader *tap)
{
    if (!m) return -1;
    m->tap = tap;
    new_state(m);
    m->anchored = m->primed = 0;
    m->head = m->tail = 0;
    m->block_fill = 0;
    m->avg = m->setpoint = 0;
    m->samples = 0;
    m->last = m->last1 = 0;
    m->channels = tap ? tap_layout(tap) : 1u;
    m->pick = 0;
    m->e0 = m->e1 = 0.0f;
    m->gain = 1.0f;
    m->lag = 0;
    memset(&m->s, 0, sizeof m->s);
    return m->bypass || m->st ? 0 : -1;
}

void micns_free(MicNs *m)
{
    if (!m) return;
    if (m->st) rnnoise_destroy(m->st);
    m->st = NULL;
    m->tap = NULL;
    m->anchored = m->primed = 0;
    m->head = m->tail = 0;
    m->block_fill = 0;
}

uint32_t micns_fill(const MicNs *m)
{
    if (!m || !m->tap || !m->anchored) return 0;
    const uint64_t raw = audio_tap_written(m->tap) - m->cursor;
    if (raw > PIANO_TAP_FRAMES) return 0;
    return (uint32_t)raw + m->block_fill + fifo_fill(m);
}

static void anchor(MicNs *m, uint64_t written)
{
    if (m->anchored && m->st) {
        /* A discontinuity discards the denoiser's history as well as the queued PCM. */
        rnnoise_reset(m->st);
        prime_state(m->st);
    }
    m->cursor = written;
    m->run = __atomic_load_n(&m->tap->run, __ATOMIC_ACQUIRE);
    m->channels = tap_layout(m->tap);
    m->anchored = 1;
    m->primed = 0;
    m->head = m->tail = 0;
    m->block_fill = 0;
    m->last = m->last1 = 0;
    m->pick = 0;
    m->e0 = m->e1 = 0.0f;
    m->gain = 1.0f;
    m->lag = 0;
    m->avg = m->setpoint = 0;
    m->samples = 0;
    m->s.anchors++;
}

/* The two-mic spatial stage, one block: returns the gain for this block's RNNoise output (the source channel is m->block when
 * pick != 2, else m->block1) and keeps the smoothed energies, the dead-mic fallback (pick) and the alignment current for the next
 * one. Bounded: one correlation pass over the block's interior per searched lag, no allocation. The mono tap never gets here. */
static float spatial_gain(MicNs *m)
{
    const float *x0 = m->block, *x1 = m->block1;
    const uint32_t n = MICNS_BLOCK, lags = MICNS_SPATIAL_LAGS, i0 = lags, interior = n - 2u * lags;
    double s0 = 0, s1 = 0;
    for (uint32_t i = 0; i < n; ++i) {s0 += (double)x0[i] * x0[i]; s1 += (double)x1[i] * x1[i];}
    m->e0 += ((float)(s0 / n) - m->e0) * (1.0f / 8.0f);
    m->e1 += ((float)(s1 / n) - m->e1) * (1.0f / 8.0f);
    /* one mic dead: its smoothed energy far below the other's (with hysteresis on the way back). RNNoise keeps the live one at
     * unity gain — the single-channel suppressor, exactly. */
    if (m->pick == 0) {
        if (m->e1 < m->e0 * (1.0f / 100.0f)) m->pick = 1;
        else if (m->e0 < m->e1 * (1.0f / 100.0f)) m->pick = 2;
    } else if (m->pick == 1 && m->e1 > m->e0 * (1.0f / 20.0f)) m->pick = 0;
    else if (m->pick == 2 && m->e0 > m->e1 * (1.0f / 20.0f)) m->pick = 0;
    if (m->pick != 0) {   /* the fallback: unity, the spatial counters rest */
        m->gain += (1.0f - m->gain) * 0.5f;
        m->s.solo++;
        return m->gain;
    }
    /* the endfire alignment: the lag +-lags maximizing the pair's positive correlation over the block's interior (the two DMICs
     * share one acoustic polarity, so the propagation lag shows a positive peak, and the Wiener step below assumes the aligned
     * pair sums — taking a negative peak would read speech as the residual and floor it). An all-zero or never-positive block
     * keeps the previous lag: the sum hypothesis then reads near-silence and the gain's own smoothing absorbs the rest. */
    double best = 0.0;
    int32_t chosen = m->lag;
    for (int32_t d = -(int32_t)lags; d <= (int32_t)lags; ++d) {
        double c = 0;
        for (uint32_t i = i0; i < i0 + interior; ++i) c += (double)x0[i] * x1[i - d];
        if (c > best) {best = c; chosen = d;}
    }
    m->lag = chosen;
    m->s.lag = (uint32_t)(chosen + (int32_t)lags);
    /* the coherent hypothesis (the pair aligned sums: speech on the array axis) against the residual one (the aligned difference:
     * diffuse noise stays, coherent cancels): the Wiener gain 1 - Pn/Pt */
    double pt = 0, pn = 0;
    for (uint32_t i = i0; i < i0 + interior; ++i) {
        const double a = (double)x0[i] + (double)x1[i - chosen], b = (double)x0[i] - (double)x1[i - chosen];
        pt += a * a;
        pn += b * b;
    }
    pt /= 4.0 * interior;
    pn /= 4.0 * interior;
    double raw = pt > 1.0 ? 1.0 - pn / pt : 1.0;   /* below the silence epsilon the gain stays at unity */
    if (raw < 0.0) raw = 0.0;
    if (raw > 1.0) raw = 1.0;
    /* fast release (speech returns at once), slow attack (suppression builds over about 100 ms): no pumping on speech onsets */
    const float target = raw < MICNS_SPATIAL_FLOOR ? MICNS_SPATIAL_FLOOR : (float)raw;
    m->gain += (target - m->gain) * (target > m->gain ? 0.5f : 0.125f);
    m->s.spatial++;
    return m->gain;
}

static void process_block(MicNs *m)
{
    float out[MICNS_BLOCK];
    const float *src = m->pick == 2 ? m->block1 : m->block;
    /* the spatial stage needs the pair (stereo, or the quad's samples 0 and 1) and the denoiser */
    const int stereo = (m->channels == 2u || m->channels == 4u) && m->st != 0;
    const float gain = stereo ? spatial_gain(m) : 1.0f;
    const uint64_t t0 = now(m);
    if (m->st) m->s.vad_sum += rnnoise_process_frame(m->st, out, src);
    else memcpy(out, src, sizeof out);
    if (m->ticks) {
        const uint64_t d = now(m) - t0;
        m->s.proc_ticks += d;
        if (d > m->s.proc_max_ticks) m->s.proc_max_ticks = d;
    }
    double in2 = 0, out2 = 0;
    if (fifo_fill(m) + MICNS_BLOCK > MICNS_FIFO) {m->tail += MICNS_BLOCK; m->s.excess++;}   /* never: the target fits; kept safe */
    for (uint32_t i = 0; i < MICNS_BLOCK; ++i) {
        if (!isfinite(out[i])) out[i] = 0.0f;
        out[i] *= gain;
        in2 += (double)src[i] * src[i];
        out2 += (double)out[i] * out[i];
        float v = out[i] * (1.0f / 32768.0f);
        m->fifo[(uint32_t)(m->head + i) & FIFO_MASK] = v > 1.0f ? 1.0f : v < -1.0f ? -1.0f : v;
    }
    m->s.in_squares += in2;
    m->s.out_squares += out2;
    m->head += MICNS_BLOCK;
    m->block_fill = 0;
    m->s.blocks++;
}

static void push(MicNs *m, int16_t a, int16_t b)
{
    m->block[m->block_fill] = (float)a;
    m->block1[m->block_fill] = (float)b;
    m->block_fill++;
    m->last = a;
    m->last1 = b;
    if (m->block_fill == MICNS_BLOCK) process_block(m);
}

/* Process the unread frames in one snapshot so a moving writer cannot prolong the read. The anchor's layout is fixed for the whole
 * pull: the chunk's frame capacity and the copy agree on it, and audio_tap_read refuses (and the pull re-anchors) when the writer
 * flipped the layout before or mid-copy — so no torn layout's samples are pushed and nothing is written past the chunk's end.
 * The quad layout (mic-quad1) pushes its first two samples per frame: the endfire pair the suppressor runs on. */
static int pull(MicNs *m)
{
    int16_t chunk[1024];
    const uint32_t channels = m->channels;   /* the anchor's layout: 1 the mono mix, 2 the pair, 4 the quad */
    const uint32_t frames = (uint32_t)(sizeof chunk / sizeof chunk[0]) / channels;
    uint64_t pending = audio_tap_written(m->tap) - m->cursor;
    while (pending) {
        const uint32_t n = pending > frames ? frames : (uint32_t)pending;
        if (!audio_tap_read(m->tap, m->cursor, chunk, n, channels, (uint32_t)(sizeof chunk / sizeof chunk[0]))) {
            m->s.lapped++;
            anchor(m, audio_tap_written(m->tap));
            return -1;
        }
        m->cursor += n;
        pending -= n;
        if (channels == 2u) for (uint32_t i = 0; i < n; ++i) push(m, chunk[2 * i], chunk[2 * i + 1]);
        else if (channels == 4u) for (uint32_t i = 0; i < n; ++i) push(m, chunk[4 * i], chunk[4 * i + 1]);
        else for (uint32_t i = 0; i < n; ++i) push(m, chunk[i], chunk[i]);
    }
    return 0;
}

uint32_t micns_read(MicNs *m, float *out, uint32_t n)
{
    if (!out || !n) return 0;
    if (!m) {
        memset(out, 0, n * sizeof *out);
        return 0;
    }
    const uint64_t t0 = now(m);
    m->s.reads++;
    uint32_t served = n > MICNS_MAX_READ ? MICNS_MAX_READ : n, got = 0;
    if (!m->tap) {
        memset(out, 0, n * sizeof *out);
        m->s.startup += n;
        return 0;
    }
    const uint64_t w = audio_tap_written(m->tap);
    const uint32_t run = __atomic_load_n(&m->tap->run, __ATOMIC_ACQUIRE);
    if (!m->anchored) anchor(m, w);
    else if (run != m->run) {m->s.runs++; anchor(m, w);}
    else if (tap_layout(m->tap) != m->channels) {m->s.changes++; anchor(m, w);}   /* mono mix <-> the pair: re-index */
    else if (w - m->cursor > PIANO_TAP_FRAMES - 2u * MICNS_BLOCK) {m->s.lapped++; anchor(m, w);}
    uint32_t total = micns_fill(m);
    const uint32_t target = served + MICNS_RESERVE;
    if (m->primed) {
        if (total > (uint32_t)(m->setpoint / 64) + MICNS_EXCESS) {   /* far over: drop the oldest unread frames down to the setpoint */
            const uint64_t raw = audio_tap_written(m->tap) - m->cursor;
            const uint64_t skip = total - (uint32_t)(m->setpoint / 64);
            m->cursor += skip < raw ? skip : raw;
            m->s.excess++;
            total = micns_fill(m);
        }
        /* the first MICNS_SETTLE reads learn where the fill settles (the DSP's batches make it sit below the priming point by up to
         * a batch); then the slow average is held there */
        int slip = 0;
        if (m->samples < MICNS_SETTLE) {
            m->avg += ((int32_t)total * 64 - m->avg) / (int32_t)(m->samples + 1);
            if (++m->samples == MICNS_SETTLE) m->setpoint = m->avg;
        } else {
            m->avg += ((int32_t)total * 64 - m->avg) / 64;
            slip = m->avg > m->setpoint + (int32_t)MICNS_BAND * 64 ? 1 : m->avg < m->setpoint - (int32_t)MICNS_BAND * 64 ? -1 : 0;
        }
        if (slip > 0 && audio_tap_written(m->tap) != m->cursor) {m->cursor++; m->s.drops++;}   /* the device reads slower: one less */
        if (pull(m) == 0 && slip < 0) {push(m, m->last, m->last1); m->s.repeats++;}          /* it reads faster: one repeated */
    } else {
        (void)pull(m);
        total = micns_fill(m);
        if (total >= target && fifo_fill(m) >= served) {
            const uint32_t over = total - target;   /* start at the target: the oldest processed frames beyond it go */
            const uint32_t trim = over < fifo_fill(m) - served ? over : fifo_fill(m) - served;
            m->tail += trim;
            m->primed = 1;
            m->s.prime_written = m->cursor;                      /* the newest frame taken; the FIFO's oldest is this far back */
            m->s.prime_target = m->block_fill + fifo_fill(m);
            m->setpoint = m->avg = (int32_t)target * 64;   /* refined over the first MICNS_SETTLE reads */
            m->samples = 0;
        }
    }
    if (m->primed) {
        const uint32_t have = fifo_fill(m);
        got = have < served ? have : served;
        const int muted = __atomic_load_n(&m->tap->muted, __ATOMIC_RELAXED) != 0;
        const float gain = (float)__atomic_load_n(&m->tap->gain_q15, __ATOMIC_RELAXED) * (1.0f / 32767.0f);
        for (uint32_t i = 0; i < got; ++i) {
            const float v = muted ? 0.0f : m->fifo[(uint32_t)(m->tail + i) & FIFO_MASK] * gain;
            out[i] = v;
            if (v != 0.0f && !m->s.first_sound) m->s.first_sound = m->s.delivered + i + 1;
        }
        m->tail += got;
        m->s.delivered += got;
        if (muted) m->s.muted += got;
        if (got < served) {m->s.missing += served - got; m->primed = 0;}   /* an underrun: prime again */
    } else {
        m->s.startup += served;
    }
    if (got < n) memset(out + got, 0, (n - got) * sizeof *out);
    if (n > served) m->s.missing += n - served;
    if (m->ticks) {
        const uint64_t d = now(m) - t0;
        m->s.read_ticks += d;
        if (d > m->s.read_max_ticks) m->s.read_max_ticks = d;
    }
    return got;
}
