// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Leo Zhang.
// Host tests of the microphone tap's ABI (AudioTap.h), shared by the kext (writer) and the "Mic (noise reduced)" plug-in (reader):
// the header's offsets, the ring's wrap, a reader that keeps up, a reader that was lapped (refused), a reader whose copy the writer
// overtook while it copied (refused by the second load), the writer's metadata, — version 2 (mic-array1) — the stereo layout:
// the interleaved pair writer, its ring wrap and the layout switch a reader re-anchors on, and — version 3 (mic-quad1) — the quad
// layout (four interleaved samples per frame), its wrap and the flip back to mono; the layout flip's generation: a reader
// anchored on one layout is refused the other's samples and never written past its buffer (the pull's chunk, under ASan here).
//   cc -std=c11 -Wall -Wextra -Werror tap_host.c && ./a.out
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../AudioTap.h"

static unsigned checks;
#define CHECK(c) do {++checks; if (!(c)) {fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); exit(1);}} while (0)

static uint8_t mem[PIANO_TAP_BYTES] __attribute__((aligned(16)));

int main(void)
{
    CHECK(offsetof(PianoTapHeader, written) == 16 && offsetof(PianoTapHeader, run) == 24 && offsetof(PianoTapHeader, gain_q15) == 28);
    CHECK(offsetof(PianoTapHeader, muted) == 32 && offsetof(PianoTapHeader, clients) == 40 && offsetof(PianoTapHeader, periods) == 52);
    CHECK(offsetof(PianoTapHeader, channels) == 56);
    CHECK(PIANO_TAP_BYTES == 64u + 4u * 32768u && (PIANO_TAP_FRAMES & PIANO_TAP_MASK) == 0 && PIANO_TAP_SAMPLE_MASK == 4u * PIANO_TAP_MASK + 3u);
    PianoTapHeader *h = (PianoTapHeader *)(void *)mem;
    memset(mem, 0xa5, sizeof mem);
    audio_tap_init(h);
    CHECK(h->magic == PIANO_TAP_MAGIC && h->version == 3 && h->frames == 16384 && h->rate == 48000 && h->gain_q15 == 32767);
    CHECK(audio_tap_written(h) == 0 && !h->run && !h->muted && audio_tap_ring(h)[PIANO_TAP_FRAMES - 1] == 0);
    CHECK(audio_tap_channels(h) == 0u);   // the init leaves it unset; a reader treats anything but 2 as mono
    // a reader keeping up across three wraps: every frame once, in order
    int16_t period[480], pair[960], got[8192];
    uint64_t rd = 0, value = 0;
    uint32_t mismatches = 0;
    for (int p = 0; p < 3 * 16384 / 480 + 5; ++p) {
        for (int i = 0; i < 480; ++i) period[i] = (int16_t)((p * 480 + i) & 0x7fff);
        audio_tap_write(h, period, 480, 16000, p & 1, (uint32_t)p * 10);
        if (p % 3 == 2) {   // the reader every 30 ms
            const uint64_t wr = audio_tap_written(h);
            const uint32_t n = (uint32_t)(wr - rd);
            CHECK(n <= 2048 && audio_tap_read(h, rd, got, n, 1u, sizeof got / sizeof got[0]));
            for (uint32_t i = 0; i < n; ++i, ++value) mismatches += got[i] != (int16_t)(value & 0x7fff);
            rd = wr;
        }
    }
    CHECK(mismatches == 0 && rd > 3u * PIANO_TAP_FRAMES);
    CHECK(h->periods == 3 * 16384 / 480 + 5 && h->gain_q15 == 16000 && h->write_ms == (3 * 16384 / 480 + 4) * 10u);
    CHECK(h->muted == (uint32_t)((3 * 16384 / 480 + 4) & 1));
    CHECK(audio_tap_channels(h) == 1u);
    // a reader that fell more than a ring behind: its oldest frames are gone
    const uint64_t behind = audio_tap_written(h) - PIANO_TAP_FRAMES - 1;
    CHECK(!audio_tap_read(h, behind, got, 16, 1u, sizeof got / sizeof got[0]));
    // exactly a ring behind: still whole
    CHECK(audio_tap_read(h, audio_tap_written(h) - PIANO_TAP_FRAMES, got, 16, 1u, sizeof got / sizeof got[0]));
    // the writer overtakes a copy in progress: the second load refuses it
    const uint64_t from = audio_tap_written(h) - 100;
    CHECK(audio_tap_read(h, from, got, 100, 1u, sizeof got / sizeof got[0]));
    for (int p = 0; p < (int)(PIANO_TAP_FRAMES / 480) + 1; ++p) audio_tap_write(h, period, 480, 32767, 0, 0);
    CHECK(!audio_tap_read(h, from, got, 100, 1u, sizeof got / sizeof got[0]));
    // ---- mic-array1: the stereo layout (the endfire pair interleaved), across wraps and back
    CHECK(audio_tap_written(h) > PIANO_TAP_FRAMES);   // a wrapped cursor: the stereo indexing must hold across it
    uint64_t srd = audio_tap_written(h), svalue = 0;
    mismatches = 0;
    for (int p = 0; p < 2 * 16384 / 480 + 3; ++p) {
        for (int i = 0; i < 480; ++i) {
            pair[2 * i] = (int16_t)((svalue & 0x3fff) + 1);
            pair[2 * i + 1] = (int16_t)(-(int16_t)((svalue & 0x3fff) + 1));
            ++svalue;
        }
        audio_tap_write2(h, pair, 480, 16000, 0, (uint32_t)p * 10);
        if (p % 3 == 2) {
            const uint64_t wr = audio_tap_written(h);
            const uint32_t n = (uint32_t)(wr - srd);
            CHECK(n <= 2048 && audio_tap_read(h, srd, got, n, 2u, sizeof got / sizeof got[0]));
            CHECK(audio_tap_channels(h) == 2u);
            uint64_t v = svalue - n;
            for (uint32_t i = 0; i < n; ++i, ++v) {
                const int16_t s = (int16_t)((v & 0x3fff) + 1);
                mismatches += got[2 * i] != s || got[2 * i + 1] != (int16_t)-s;
            }
            srd = wr;
        }
    }
    CHECK(mismatches == 0 && srd > 2u * PIANO_TAP_FRAMES);
    // the layout flips back: the reader must re-anchor (its old cursor's indexing is void)
    audio_tap_write(h, period, 480, 32767, 0, 0);
    CHECK(audio_tap_channels(h) == 1u);
    CHECK(audio_tap_read(h, audio_tap_written(h) - 480, got, 480, 1u, sizeof got / sizeof got[0]));
    CHECK(!memcmp(got, period, sizeof period));
    // ---- the layout flip against a copying reader (the pull's chunk): a reader anchored on one layout never takes the other's
    // samples and never writes past its buffer; the bound frames * channels <= dst_cap_samples is enforced before the first
    // sample moves. tight is the pull's chunk[1024] exactly: the old bug wrote a stereo period's 2n samples into it.
    {
        int16_t tight[1024];
        for (int p = 0; p < 2; ++p) {   // a full 960-frame batch of the pair pending
            for (int i = 0; i < 480; ++i) {pair[2 * i] = 700; pair[2 * i + 1] = -700;}
            audio_tap_write2(h, pair, 480, 32767, 0, 0);
        }
        CHECK(audio_tap_channels(h) == 2u);
        const uint64_t sfrom = audio_tap_written(h) - 960;
        CHECK(audio_tap_read(h, sfrom, tight, 512, 2u, sizeof tight / sizeof tight[0]));   // the cap exactly: 512 * 2
        CHECK(tight[0] == 700 && tight[1] == -700 && tight[1022] == 700 && tight[1023] == -700);
        // the mono anchor against a stereo tap (the overflow's exact shape: n at the mono cap, the copy 2n): refused, untouched
        memset(tight, 0x55, sizeof tight);
        CHECK(!audio_tap_read(h, sfrom, tight, 1024, 1u, sizeof tight / sizeof tight[0]));
        CHECK(tight[0] == (int16_t)0x5555 && tight[511] == (int16_t)0x5555 && tight[1023] == (int16_t)0x5555);
        // the strict bound: one frame past the destination holds, either layout: refused before the copy
        CHECK(!audio_tap_read(h, sfrom, tight, 513, 2u, sizeof tight / sizeof tight[0]));
        CHECK(!audio_tap_read(h, sfrom, tight, 1025, 1u, sizeof tight / sizeof tight[0]));
        // a flip in flight (an odd generation): refused whatever the reader anchored on
        __atomic_store_n(&h->layout_gen, __atomic_load_n(&h->layout_gen, __ATOMIC_RELAXED) + 1u, __ATOMIC_RELAXED);
        CHECK(!audio_tap_read(h, sfrom, tight, 512, 2u, sizeof tight / sizeof tight[0]));
        CHECK(!audio_tap_read(h, sfrom, tight, 512, 1u, sizeof tight / sizeof tight[0]));
        __atomic_store_n(&h->layout_gen, __atomic_load_n(&h->layout_gen, __ATOMIC_RELAXED) + 1u, __ATOMIC_RELAXED);
        // the writer's flip through the real API moved the generation: the stereo anchor's next read refuses and the mono
        // anchor's first read is whole (a caller re-anchors on the 0, then takes the new layout)
        audio_tap_write(h, period, 480, 32767, 0, 0);
        CHECK(audio_tap_channels(h) == 1u);
        CHECK(!audio_tap_read(h, audio_tap_written(h) - 480, tight, 480, 2u, sizeof tight / sizeof tight[0]));
        CHECK(audio_tap_read(h, audio_tap_written(h) - 480, tight, 480, 1u, sizeof tight / sizeof tight[0]));
        CHECK(!memcmp(tight, period, sizeof period));
    }
    // ---- mic-quad1 (version 3): the quad layout, four interleaved samples per frame, across wraps and back to mono
    {
        int16_t quad[4 * 480];
        CHECK(audio_tap_channels(h) == 1u);   // the mono section left it there: the quad writer flips it
        uint64_t qrd = audio_tap_written(h), qvalue = 0;
        mismatches = 0;
        for (int p = 0; p < 2 * 16384 / 480 + 3; ++p) {
            for (int i = 0; i < 480; ++i) {
                quad[4 * i] = (int16_t)((qvalue & 0x1fff) + 1);
                quad[4 * i + 1] = (int16_t)-(int16_t)((qvalue & 0x1fff) + 1);
                quad[4 * i + 2] = (int16_t)(2 * ((qvalue & 0x1fff) + 1));
                quad[4 * i + 3] = (int16_t)-2 * (int16_t)((qvalue & 0x1fff) + 1);
                ++qvalue;
            }
            audio_tap_write4(h, quad, 480, 16000, 0, (uint32_t)p * 10);
            if (p % 3 == 2) {
                const uint64_t wr = audio_tap_written(h);
                const uint32_t n = (uint32_t)(wr - qrd);
                CHECK(n <= 2048 && audio_tap_read(h, qrd, got, n, 4u, sizeof got / sizeof got[0]));
                CHECK(audio_tap_channels(h) == 4u);
                uint64_t v = qvalue - n;
                for (uint32_t i = 0; i < n; ++i, ++v) {
                    const int16_t s = (int16_t)((v & 0x1fff) + 1);
                    mismatches += got[4 * i] != s || got[4 * i + 1] != (int16_t)-s ||
                                  got[4 * i + 2] != (int16_t)(2 * s) || got[4 * i + 3] != (int16_t)(-2 * s);
                }
                qrd = wr;
            }
        }
        CHECK(mismatches == 0 && qrd > 2u * PIANO_TAP_FRAMES);
        // a 3-channel request is refused; the bound holds at four (256 frames fill the 1024-sample chunk exactly)
        int16_t tight[1024];
        const uint64_t qfrom = audio_tap_written(h) - 960;
        CHECK(!audio_tap_read(h, qfrom, tight, 256, 3u, sizeof tight / sizeof tight[0]));
        CHECK(audio_tap_read(h, qfrom, tight, 256, 4u, sizeof tight / sizeof tight[0]));
        CHECK(tight[0] == (int16_t)((qvalue - 960 & 0x1fff) + 1));
        CHECK(!audio_tap_read(h, qfrom, tight, 257, 4u, sizeof tight / sizeof tight[0]));
        // the flip back to mono: the quad anchor is refused, the mono anchor is whole
        audio_tap_write(h, period, 480, 32767, 0, 0);
        CHECK(audio_tap_channels(h) == 1u);
        CHECK(!audio_tap_read(h, audio_tap_written(h) - 480, tight, 480, 4u, sizeof tight / sizeof tight[0]));
        CHECK(audio_tap_read(h, audio_tap_written(h) - 480, tight, 480, 1u, sizeof tight / sizeof tight[0]));
        CHECK(!memcmp(tight, period, sizeof period));
    }
    printf("PASS tap: %u checks\n", checks);
    return 0;
}
