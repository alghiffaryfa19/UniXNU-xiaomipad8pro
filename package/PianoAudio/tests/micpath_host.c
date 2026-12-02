// SPDX-License-Identifier: GPL-2.0-or-later
// Host tests of the mic capture path's bookkeeping (AudioMicPath.h, mic-quad1's two P1 fixes), against a model of the
// kext glue that consumes it (AudioBoard.cpp's vaMic dispatch, map loops and vaUnmap): the one LPI mapping array holds
// the quad route's 8 pages (the first cut sized it at the VA route's 4 and wrote past it), an unwind releases exactly
// the pages mapped so far, and a capture's stop tears down the mode its start committed - a live micQuad sysctl flip
// while a capture runs must not re-route the stop through the other mode's handler (which finds its macro pages
// unmapped), in both directions (0->1 and 1->0).
//   cc -std=c11 -Wall -Wextra -Werror micpath_host.c && ./a.out
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../AudioMicPath.h"

static unsigned checks;
#define CHECK(x) do {if (!(x)) {fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1);} ++checks;} while (0)

static void testBudget(void)
{
    // the fix's headline: the array sized for both routes, the quad's 8 the high-water mark
    CHECK(AUDIO_MIC_LPI_PINS == 8);
    CHECK(AUDIO_TX_PINS == 8 && AUDIO_VA_PINS == 4);
    CHECK(AUDIO_MIC_LPI_PINS >= AUDIO_TX_PINS && AUDIO_MIC_LPI_PINS >= AUDIO_VA_PINS);
    struct AudioMicPath p = AUDIO_MIC_PATH_INIT;
    CHECK(p.active_quad == -1 && p.lpi_mapped == 0);
    // the map loop's gate: the eight pages tick in order, a ninth and a non-sequential tick are refused
    for (unsigned i = 0; i < AUDIO_MIC_LPI_PINS; ++i) CHECK(audio_mic_path_map_tick(&p, i) == 0);
    CHECK(p.lpi_mapped == AUDIO_MIC_LPI_PINS);
    CHECK(audio_mic_path_map_tick(&p, AUDIO_MIC_LPI_PINS) == -1);
    CHECK(audio_mic_path_map_tick(&p, 3) == -1);   // out of order on a fresh ledger
    CHECK(audio_mic_path_take_mapped(&p) == AUDIO_MIC_LPI_PINS);
    CHECK(audio_mic_path_take_mapped(&p) == 0);
}

// The kext glue's shape: a start maps the route's pages through the ledger, an unwind takes the ledger, a stop runs
// the latched mode's off handler (reading the pages it maps, the fault the old code hit) and then takes the ledger.
struct Model {
    struct AudioMicPath path;
    unsigned mapped[AUDIO_MIC_LPI_PINS];   // times mapped per slot
    unsigned released[AUDIO_MIC_LPI_PINS]; // times unmapped per slot
    int map_fail_at;                       // the slot whose map "fails" (-1: none)
    int quad_off, va_off;                  // which handler a stop routed through
    int quad_start, va_start;
    unsigned route_pages;                  // the pages the running route reads in its off handler
};

static void model_unwind(struct Model *m)
{
    const unsigned mapped = audio_mic_path_take_mapped(&m->path);
    for (unsigned i = 0; i < mapped; ++i) ++m->released[i];
}

static int model_start(struct Model *m, int live_quad, unsigned count)
{
    const int mode = audio_mic_path_begin(&m->path, live_quad);
    if (mode < 0) return -1;
    for (unsigned i = 0; i < count; ++i) {
        if (audio_mic_path_map_tick(&m->path, i)) { model_unwind(m); return -1; }
        if ((int)i == m->map_fail_at) { model_unwind(m); return -1; }   // the page's mapRegion "failed"
        ++m->mapped[i];
    }
    if (mode) ++m->quad_start; else ++m->va_start;   // the bring-up ran to its commit
    audio_mic_path_commit(&m->path, mode);
    return mode;
}

static int model_stop(struct Model *m)
{
    const int mode = audio_mic_path_stop(&m->path);
    if (mode < 0) return -1;
    // the off handler and the pin restore read the route's pages while they hold (the ledger still covers them)
    CHECK(m->path.lpi_mapped >= m->route_pages);
    if (mode) ++m->quad_off; else ++m->va_off;
    model_unwind(m);
    return mode;
}

static void model_reset(struct Model *m)
{
    memset(m, 0, sizeof *m);
    m->path = (struct AudioMicPath)AUDIO_MIC_PATH_INIT;
    m->map_fail_at = -1;
}

// Bug 2, 0->1: the VA capture runs, the sysctl flips to quad, the stop must still tear the VA route down.
static void testFlipVaToQuad(void)
{
    struct Model m;
    model_reset(&m);
    m.route_pages = AUDIO_VA_PINS;
    CHECK(model_start(&m, 0, AUDIO_VA_PINS) == 0);
    CHECK(m.va_start == 1 && m.path.active_quad == 0 && m.path.lpi_mapped == AUDIO_VA_PINS);
    for (unsigned i = 0; i < AUDIO_VA_PINS; ++i) CHECK(m.mapped[i] == 1 && !m.released[i]);
    // the sysctl flips mid-capture: no second start over the live mappings, whatever the live value
    CHECK(model_start(&m, 1, AUDIO_TX_PINS) == -1);
    CHECK(m.path.active_quad == 0 && m.path.lpi_mapped == AUDIO_VA_PINS && !m.quad_start && !m.quad_off);
    CHECK(model_start(&m, 0, AUDIO_VA_PINS) == -1);
    // the stop routes through the mode the capture started with, not the sysctl's quad
    CHECK(model_stop(&m) == 0);
    CHECK(m.va_off == 1 && !m.quad_off);
    for (unsigned i = 0; i < AUDIO_VA_PINS; ++i) CHECK(m.released[i] == 1);
    CHECK(m.path.active_quad == -1 && m.path.lpi_mapped == 0);
    CHECK(model_stop(&m) == -1);   // nothing running: a no-op, never a handler routed at nothing
    // idle again, the sysctl's stale quad does not leak into the next start's commit
    m.map_fail_at = 2;
    CHECK(model_start(&m, 1, AUDIO_TX_PINS) == -1);
    CHECK(m.path.active_quad == -1 && !m.path.lpi_mapped);
    m.map_fail_at = -1;
    CHECK(model_start(&m, 0, AUDIO_VA_PINS) == 0);
    CHECK(m.path.active_quad == 0);
    CHECK(model_stop(&m) == 0 && m.va_off == 2);
}

// Bug 2, 1->0: the quad capture runs, the sysctl flips back to VA, the stop must still tear the quad route down.
static void testFlipQuadToVa(void)
{
    struct Model m;
    model_reset(&m);
    m.route_pages = AUDIO_TX_PINS;
    CHECK(model_start(&m, 1, AUDIO_TX_PINS) == 1);
    CHECK(m.quad_start == 1 && m.path.active_quad == 1 && m.path.lpi_mapped == AUDIO_TX_PINS);
    // the quad route's 8 pages all mapped (the first cut's 4-slot array would have written past it at slot 4)
    for (unsigned i = 0; i < AUDIO_TX_PINS; ++i) CHECK(m.mapped[i] == 1 && !m.released[i]);
    CHECK(model_start(&m, 0, AUDIO_VA_PINS) == -1);   // the sysctl's flip does not start a second capture
    CHECK(m.path.active_quad == 1 && m.path.lpi_mapped == AUDIO_TX_PINS);
    CHECK(model_stop(&m) == 1);
    CHECK(m.quad_off == 1 && !m.va_off);
    for (unsigned i = 0; i < AUDIO_TX_PINS; ++i) CHECK(m.released[i] == 1);
    CHECK(m.path.active_quad == -1 && m.path.lpi_mapped == 0);
    CHECK(model_stop(&m) == -1);
}

// Bug 1's unwind half: a page whose map fails releases exactly the pages mapped so far and leaves nothing latched.
static void testUnwind(void)
{
    for (unsigned fail = 0; fail < AUDIO_TX_PINS; ++fail) {
        struct Model m;
        model_reset(&m);
        m.map_fail_at = (int)fail;
        CHECK(model_start(&m, 1, AUDIO_TX_PINS) == -1);
        CHECK(m.path.active_quad == -1 && m.path.lpi_mapped == 0);
        for (unsigned i = 0; i < AUDIO_TX_PINS; ++i) {
            CHECK(m.released[i] == (i <= fail));   // the failed slot releases as a no-op, the rest stay held
            CHECK(m.mapped[i] == (i < fail));      // and nothing that came up stayed mapped
        }
        CHECK(model_stop(&m) == -1);
        // and the ledger is clean for the next start
        m.map_fail_at = -1;
        CHECK(model_start(&m, 1, AUDIO_TX_PINS) == 1);
        CHECK(model_stop(&m) == 1);
    }
    // a route wider than the array is refused before any of its pages maps
    struct Model m;
    model_reset(&m);
    CHECK(audio_mic_path_map_tick(&m.path, AUDIO_MIC_LPI_PINS) == -1);
    CHECK(!m.path.lpi_mapped && m.path.active_quad == -1);
    // a begin with a dirty ledger (a crash that never unwound) does not start over it
    CHECK(audio_mic_path_map_tick(&m.path, 0) == 0);
    CHECK(audio_mic_path_begin(&m.path, 0) == -1);
    CHECK(audio_mic_path_take_mapped(&m.path) == 1);
    CHECK(audio_mic_path_begin(&m.path, 0) == 0);
    audio_mic_path_commit(&m.path, 0);
    CHECK(m.path.active_quad == 0);
}

int main(void)
{
    testBudget();
    testFlipVaToQuad();
    testFlipQuadToVa();
    testUnwind();
    printf("PASS micpath: %u checks\n", checks);
    return 0;
}
