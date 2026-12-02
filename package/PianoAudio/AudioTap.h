/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Leo Zhang. */
/* PianoAudio's microphone tap (docs/drivers/audio.md, "Mic (noise reduced)"): the raw Mic frames for the "Mic (noise reduced)"
 * AudioServerPlugIn (userland/piano-micns), which runs the dual-mic noise suppressor on them in the HAL's driver service. The live
 * thread writes each capture period (AudioLive.c capture_period: after the first 100 ms of zeros, before the Mic ring's drift slip
 * and before the Mic's digital level) into a ring in one shared allocation; the plug-in maps it read-only (PianoMicTapUserClient,
 * clientMemoryForType PIANO_TAP_MEMORY) and keeps its own read position. While at least one tap client is open the capture plan runs
 * as if the Mic device did (and goes down idle_ms after the last one closed and the Mic stopped). Only a process holding the audio
 * driver host entitlement (coreaudiod, its driver service) may open the tap: a recording app reaches these frames only through the
 * HAL, which enforces the microphone grant.
 *
 * The layout is the ABI between the kext and the plug-in (both include this file). One writer (the live thread), any number of
 * readers. The writer stores the frames, then publishes `written` with release semantics; a reader loads `written` (acquire), copies
 * frames [c, c + n) with c + n <= written, loads `written` again and keeps the copy only if written - c <= PIANO_TAP_FRAMES (nothing
 * it copied was overwritten meanwhile: audio_tap_valid). `run` changes when a capture run starts (a reader re-anchors its position);
 * `gain_q15` / `muted` are the Mic's own level and mute (AudioCapture.h's map), copied at every period: a reader applies them to its
 * output so that muting "Mic" mutes the processed device too. Portable C: host-tested in tests/tap_host.c and tests/live_host.c.
 *
 * Version 2 (the mic-array endfire work, 2026-12-02): the tap carries one or two channels per frame — 1 the legacy mono mix,
 * 2 the VA endfire pair DEC0 (DMIC0) + DEC1 (DMIC2) interleaved (mic-dual1), so "Mic (noise reduced)" can run the two-mic
 * spatial suppressor.
 * Version 3 (mic-quad1, 2026-12-02): 4 the TX macro's quad DEC0..3 <- DMIC0/2/4/6 interleaved (piano-audio-mic-quad=1), the
 * Android-parity record surface; the plug-in keeps processing the endfire pair (samples 0 and 1 of each frame). The header's
 * `channels` says which; the writer stores it (relaxed) before each period's `written` release,
 * and a reader that sees it change re-anchors (the ring's sample indexing changes with it: sample index = frame * channels).
 * The flip is guarded by `layout_gen`, a seqlock-style generation the writer bumps once before and once after a change: even
 * stable, odd a flip in flight, so a reader can prove the layout held before and after copying (audio_tap_read) and never takes
 * samples of a torn layout or past its buffer. */
#ifndef PIANO_AUDIO_TAP_H
#define PIANO_AUDIO_TAP_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define PIANO_TAP_MAGIC 0x50415450u            /* "PTAP" */
#define PIANO_TAP_VERSION 3u
#define PIANO_TAP_RATE 48000u
#define PIANO_TAP_FRAMES 16384u                /* 341 ms per channel of S16; a power of two */
#define PIANO_TAP_CHANNELS 4u                  /* the ring holds up to this many interleaved samples per frame */
#define PIANO_TAP_MASK (PIANO_TAP_FRAMES - 1u)
#define PIANO_TAP_SAMPLE_MASK (PIANO_TAP_FRAMES * PIANO_TAP_CHANNELS - 1u)
#define PIANO_TAP_HEADER_BYTES 64u
#define PIANO_TAP_BYTES (PIANO_TAP_HEADER_BYTES + PIANO_TAP_FRAMES * 2u * PIANO_TAP_CHANNELS)
#define PIANO_TAP_MEMORY 0u                     /* IOConnectMapMemory64 type: the header and the ring, read-only */
#define PIANO_TAP_SERVICE "piano-mic-tap"       /* the IOService's name (IOServiceNameMatching) */
#define PIANO_TAP_USER_CLIENT "PianoMicTapUserClient"   /* its user client's class (the plug-in's AudioServerPlugIn_IOKitUserClients) */
#define PIANO_TAP_ENTITLEMENT "com.apple.private.audio.driver-host"   /* coreaudiod's and both driver services' (27.3, fact) */

typedef struct {
    uint32_t magic, version, frames, rate;     /* +0 */
    uint64_t written;                          /* +16 frames written since the tap was made; ring index = written & PIANO_TAP_MASK */
    uint32_t run;                              /* +24 capture runs since the tap was made */
    uint32_t gain_q15;                         /* +28 the Mic's digital level (Q15, 32767 unity) at the last period */
    uint32_t muted;                            /* +32 the Mic is muted or faulted: deliver silence */
    uint32_t write_ms;                         /* +36 the live thread's clock at the last period */
    uint32_t clients;                          /* +40 tap user clients open now */
    uint32_t opens;                            /* +44 tap user clients opened since the tap was made */
    uint32_t refused;                          /* +48 opens refused (no entitlement) */
    uint32_t periods;                          /* +52 capture periods written */
    uint32_t channels;                         /* +56 samples per frame in the ring now: 1 the mono mix, 2 the interleaved pair,
                                                * 4 the quad DEC0..3 <- DMIC0/2/4/6 (mic-quad1) */
    uint32_t layout_gen;                       /* +60 the layout flip's generation (audio_tap_layout): even stable, odd flipping */
} PianoTapHeader;

#ifndef __cplusplus
_Static_assert(sizeof(PianoTapHeader) == PIANO_TAP_HEADER_BYTES, "the tap header is the ABI's 64 bytes");
#else
static_assert(sizeof(PianoTapHeader) == PIANO_TAP_HEADER_BYTES, "the tap header is the ABI's 64 bytes");
#endif

static inline int16_t *audio_tap_ring(PianoTapHeader *h) {return (int16_t *)(void *)((uint8_t *)h + PIANO_TAP_HEADER_BYTES);}
static inline const int16_t *audio_tap_ring_ro(const PianoTapHeader *h)
{
    return (const int16_t *)(const void *)((const uint8_t *)h + PIANO_TAP_HEADER_BYTES);
}

static inline void audio_tap_init(PianoTapHeader *h)
{
    uint8_t *p = (uint8_t *)h;
    for (uint32_t i = 0; i < PIANO_TAP_BYTES; ++i) p[i] = 0;
    h->magic = PIANO_TAP_MAGIC;
    h->version = PIANO_TAP_VERSION;
    h->frames = PIANO_TAP_FRAMES;
    h->rate = PIANO_TAP_RATE;
    h->gain_q15 = 32767u;
}

/* The layout flip (the single writer, mic-dual1 flipped live): a generation around `channels`, bumped once before and once after
 * the change, so a reader that loads it before and after a copy knows the layout held. Cheap when the layout is not changing. */
static inline void audio_tap_layout(PianoTapHeader *h, uint32_t channels)
{
    if (__atomic_load_n(&h->channels, __ATOMIC_RELAXED) == channels) return;
    const uint32_t gen = __atomic_load_n(&h->layout_gen, __ATOMIC_RELAXED) + 1u;
    __atomic_store_n(&h->layout_gen, gen, __ATOMIC_RELAXED);        /* odd: a flip is in flight */
    __atomic_store_n(&h->channels, channels, __ATOMIC_RELAXED);
    __atomic_store_n(&h->layout_gen, gen + 1u, __ATOMIC_RELAXED);   /* even again: the new layout is published */
}

/* The writer (the live thread): n mono frames (the mono mix), then the new count with release semantics. */
static inline void audio_tap_write(PianoTapHeader *h, const int16_t *mono, uint32_t n, uint32_t gain_q15, int muted, uint32_t now_ms)
{
    int16_t *ring = audio_tap_ring(h);
    const uint64_t w = __atomic_load_n(&h->written, __ATOMIC_RELAXED);
    audio_tap_layout(h, 1u);
    for (uint32_t i = 0; i < n; ++i) ring[(uint32_t)(w + i) & PIANO_TAP_MASK] = mono[i];
    __atomic_store_n(&h->gain_q15, gain_q15, __ATOMIC_RELAXED);
    __atomic_store_n(&h->muted, muted ? 1u : 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&h->write_ms, now_ms, __ATOMIC_RELAXED);
    __atomic_store_n(&h->periods, __atomic_load_n(&h->periods, __ATOMIC_RELAXED) + 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&h->written, w + n, __ATOMIC_RELEASE);
}

/* The stereo writer (mic-dual1): n interleaved frames (DEC0, DEC1), same semantics. */
static inline void audio_tap_write2(PianoTapHeader *h, const int16_t *pair, uint32_t n, uint32_t gain_q15, int muted, uint32_t now_ms)
{
    int16_t *ring = audio_tap_ring(h);
    const uint64_t w = __atomic_load_n(&h->written, __ATOMIC_RELAXED);
    audio_tap_layout(h, 2u);
    for (uint32_t i = 0; i < 2u * n; ++i) ring[(uint32_t)(2u * w + i) & PIANO_TAP_SAMPLE_MASK] = pair[i];
    __atomic_store_n(&h->gain_q15, gain_q15, __ATOMIC_RELAXED);
    __atomic_store_n(&h->muted, muted ? 1u : 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&h->write_ms, now_ms, __ATOMIC_RELAXED);
    __atomic_store_n(&h->periods, __atomic_load_n(&h->periods, __ATOMIC_RELAXED) + 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&h->written, w + n, __ATOMIC_RELEASE);
}

/* The quad writer (mic-quad1): n interleaved frames (DEC0..3 <- DMIC0/2/4/6), same semantics. */
static inline void audio_tap_write4(PianoTapHeader *h, const int16_t *quad, uint32_t n, uint32_t gain_q15, int muted, uint32_t now_ms)
{
    int16_t *ring = audio_tap_ring(h);
    const uint64_t w = __atomic_load_n(&h->written, __ATOMIC_RELAXED);
    audio_tap_layout(h, 4u);
    for (uint32_t i = 0; i < 4u * n; ++i) ring[(uint32_t)(4u * w + i) & PIANO_TAP_SAMPLE_MASK] = quad[i];
    __atomic_store_n(&h->gain_q15, gain_q15, __ATOMIC_RELAXED);
    __atomic_store_n(&h->muted, muted ? 1u : 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&h->write_ms, now_ms, __ATOMIC_RELAXED);
    __atomic_store_n(&h->periods, __atomic_load_n(&h->periods, __ATOMIC_RELAXED) + 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&h->written, w + n, __ATOMIC_RELEASE);
}

static inline uint64_t audio_tap_written(const PianoTapHeader *h) {return __atomic_load_n(&h->written, __ATOMIC_ACQUIRE);}
static inline uint32_t audio_tap_channels(const PianoTapHeader *h) {return __atomic_load_n(&h->channels, __ATOMIC_ACQUIRE);}

/* A reader: copies frames [from, from + n) in the layout `channels` the caller anchored on (the caller has
 * from + n <= the written count it loaded) into out, never writing past dst_cap_samples — the bound n * channels <=
 * dst_cap_samples is enforced before the first sample moves. The copy runs only when the layout generation is stable and names
 * `channels`, and is kept only if the written count still covers it (nothing it copied was overwritten meanwhile: audio_tap_valid)
 * and the layout held to the end: a flip before or mid-copy (the generation moved or went odd, or `channels` changed) refuses the
 * whole chunk, so no torn layout's frames are ever taken and nothing is written out of bounds. 1 whole and in one layout, 0 the
 * caller re-anchors. */
static inline int audio_tap_read(const PianoTapHeader *h, uint64_t from, int16_t *out, uint32_t n,
                                 uint32_t channels, uint32_t dst_cap_samples)
{
    if ((channels != 1u && channels != 2u && channels != 4u) || n > dst_cap_samples / channels) return 0;
    const uint32_t gen = __atomic_load_n(&h->layout_gen, __ATOMIC_ACQUIRE);
    if ((gen & 1u) || __atomic_load_n(&h->channels, __ATOMIC_ACQUIRE) != channels) return 0;
    const int16_t *ring = audio_tap_ring_ro(h);
    if (channels == 1u)
        for (uint32_t i = 0; i < n; ++i) out[i] = ring[(uint32_t)(from + i) & PIANO_TAP_MASK];
    else
        for (uint32_t i = 0; i < channels * n; ++i) out[i] = ring[(uint32_t)(channels * from + i) & PIANO_TAP_SAMPLE_MASK];
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    const int whole = audio_tap_written(h) - from <= PIANO_TAP_FRAMES;
    const int held = __atomic_load_n(&h->layout_gen, __ATOMIC_ACQUIRE) == gen &&
                     __atomic_load_n(&h->channels, __ATOMIC_ACQUIRE) == channels;
    return whole && held;
}

#ifdef __cplusplus
}
#endif
#endif
