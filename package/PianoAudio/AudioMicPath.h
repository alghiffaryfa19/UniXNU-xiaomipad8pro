/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Level 10, mic-quad1: the mic capture path's bookkeeping, shared by the kext's two routes (AudioBoard.cpp's VA
 * decimators and TX-macro quad) and host-tested standalone (tests/micpath_host.c):
 *  - the LPI mapping budget and ledger: both routes map their claimed TLMM pin pages into the one gLpi array - the VA
 *    route's up-to-AUDIO_VA_PINS (4) and the quad's AUDIO_TX_PINS (8) must both fit (the budget; the quad's first cut
 *    sized the array at AUDIO_VA_PINS and wrote past it), and every mapped page is ticked into the ledger so an error
 *    unwind or a teardown releases exactly the pages mapped so far, in order;
 *  - the active-mode latch: the sysctl's live micQuad selects a start and only a successful bring-up commits it; a
 *    running capture's stop tears down the mode it started with, never the sysctl's current value (a flip while a
 *    capture runs used to route the stop through the other mode's handler, whose macro pages that route never mapped). */
#ifndef PIANO_AUDIO_MICPATH_H
#define PIANO_AUDIO_MICPATH_H
#include <stdint.h>
#include "AudioVa.h"
#include "AudioTxMacro.h"
#ifdef __cplusplus
extern "C" {
#endif

/* The one LPI mapping array's size: the quad's 8 pins are the high-water mark (the VA route's 4 fit under it). */
#define AUDIO_MIC_LPI_PINS (AUDIO_VA_PINS > AUDIO_TX_PINS ? AUDIO_VA_PINS : AUDIO_TX_PINS)

struct AudioMicPath {
    int active_quad;      /* the mode the running capture started with (-1: idle) */
    unsigned lpi_mapped;  /* the running capture's LPI ledger: gLpi[0..lpi_mapped) hold its mappings */
};
#define AUDIO_MIC_PATH_INIT {-1, 0}

/* A start: the sysctl's live value picks the mode to bring up (still unlatched - only a successful bring-up commits
 * it). -1 when a capture is already running (a second start must not re-map over its live pages). */
static inline int audio_mic_path_begin(struct AudioMicPath *p, int live_quad)
{
    if (p->active_quad >= 0 || p->lpi_mapped) return -1;
    return live_quad ? 1 : 0;
}

/* The map loop's gate and ledger tick, issued ahead of each page's map: the pages map in order and only within the
 * budget (a route wider than the array is refused before any of its pages maps). 0 = map the page. The tick counts
 * the slot from here: a tick ahead of a failed map releases the slot as a no-op, a tick after it could leak it. */
static inline int audio_mic_path_map_tick(struct AudioMicPath *p, unsigned index)
{
    if (index >= AUDIO_MIC_LPI_PINS || p->lpi_mapped != index) return -1;
    ++p->lpi_mapped;
    return 0;
}

/* How many pages an unwind or a teardown releases (gLpi[0..n) exactly), with the ledger back to none. */
static inline unsigned audio_mic_path_take_mapped(struct AudioMicPath *p)
{
    const unsigned mapped = p->lpi_mapped;
    p->lpi_mapped = 0;
    return mapped;
}

/* A bring-up's success commits its mode as the running capture's teardown mode. */
static inline void audio_mic_path_commit(struct AudioMicPath *p, int mode)
{
    p->active_quad = mode ? 1 : 0;
}

/* A stop: the mode to tear down is the latched one, and the latch clears here regardless of what the rest of the
 * stop finds. -1 when nothing is running (the stop is a no-op). */
static inline int audio_mic_path_stop(struct AudioMicPath *p)
{
    const int mode = p->active_quad;
    p->active_quad = -1;
    return mode;
}

#ifdef __cplusplus
}
#endif
#endif
