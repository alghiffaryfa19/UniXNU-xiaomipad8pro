// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// launch_verdict.h: the first-window state machine of piano-launch-probe (launchwatch), shared by the live CGWindowList poll and
// the replay mode the host tests use. Pure C, no allocation, no I/O.
//
// Why it exists (the release analysis): the 12-01 app smoke test counted a window only at
// CGWindowList layer <= 4 and only for the polled pid. FaceTime's first window sat at layer 8 (kCGModalPanelWindowLevel,
// 640x617) and was reported "windowless", Notes' foreground-but-windowless state looked like a hang. This machine records every
// window of the app's process with its layer class, so "no window" and "first window is a modal panel" are different verdicts,
// and "windowless" is only claimed after the whole timeout with the process alive.
//
// CG window levels (CGWindowLevel.h): normal 0, floating / torn-off menu 3, modal panel 8, utility 19, Dock 20, main menu 24,
// status 25, pop-up menu 101, overlay 102. An app's first window counts when its layer is 0..8 and it is at least min_w x min_h:
// 0..3 = "normal", 4..8 = "modal". Layers >= 9 (utility panels, input-method and status windows, menus) never count.
#pragma once

#include <stdint.h>
#include <string.h>

enum {
    LV_LAYER_NORMAL_MAX = 3,
    LV_LAYER_MODAL_MAX = 8,
};

typedef enum {
    LV_PENDING = 0,    // still polling
    LV_OK,             // a normal (layer 0..3) window appeared
    LV_MODAL_ONLY,     // only a modal-class (4..8) window appeared before the deadline
    LV_WINDOWLESS,     // the process lived to the deadline without a counted window
    LV_EXITED,         // the process went away before a counted window
    LV_NO_PROCESS,     // no process for the app appeared before the deadline
} LvVerdict;

typedef struct {
    double min_w, min_h;     // the size a window needs to count (200 x 200, the 12-01 rule)
    // state
    int pid;                 // 0 until found
    double t_pid;            // seconds after the launch; < 0 = not yet
    double t_first_any;      // first counted window of any class
    int first_layer;
    double first_w, first_h;
    double t_first_normal;   // first layer 0..3 window
    double t_first_modal;    // first layer 4..8 window
    int windows_seen;        // counted windows of the pid (each window id once)
    int gone;                // the pid disappeared
    double t_gone;
    LvVerdict verdict;
} LvState;

static inline void
lv_init(LvState *s, double min_w, double min_h)
{
    memset(s, 0, sizeof(*s));
    s->min_w = min_w;
    s->min_h = min_h;
    s->t_pid = s->t_first_any = s->t_first_normal = s->t_first_modal = s->t_gone = -1.0;
    s->first_layer = -1;
}

static inline const char *
lv_verdict_name(LvVerdict v)
{
    switch (v) {
    case LV_PENDING: return "pending";
    case LV_OK: return "ok";
    case LV_MODAL_ONLY: return "modal-only";
    case LV_WINDOWLESS: return "windowless";
    case LV_EXITED: return "exited";
    case LV_NO_PROCESS: return "no-process";
    }
    return "?";
}

// The layer class of a window: 'n' normal, 'm' modal, 0 = does not count.
static inline char
lv_layer_class(int layer)
{
    if (layer >= 0 && layer <= LV_LAYER_NORMAL_MAX) {
        return 'n';
    }
    if (layer > LV_LAYER_NORMAL_MAX && layer <= LV_LAYER_MODAL_MAX) {
        return 'm';
    }
    return 0;
}

// The app's process was found at t (only the first call counts).
static inline void
lv_pid(LvState *s, int pid, double t)
{
    if (s->pid == 0 && pid > 0) {
        s->pid = pid;
        s->t_pid = t;
    }
}

// A window of `pid` seen at t (called once per window id; `new_id` = first sighting of that id). Returns 1 when it counted.
static inline int
lv_window(LvState *s, int pid, int layer, double w, double h, int new_id, double t)
{
    char cls;
    if (s->verdict != LV_PENDING || s->pid == 0 || pid != s->pid) {
        return 0;
    }
    cls = lv_layer_class(layer);
    if (!cls || w < s->min_w || h < s->min_h) {
        return 0;
    }
    if (new_id) {
        s->windows_seen++;
    }
    if (s->t_first_any < 0) {
        s->t_first_any = t;
        s->first_layer = layer;
        s->first_w = w;
        s->first_h = h;
    }
    if (cls == 'n' && s->t_first_normal < 0) {
        s->t_first_normal = t;
        s->verdict = LV_OK;
    }
    if (cls == 'm' && s->t_first_modal < 0) {
        s->t_first_modal = t;
    }
    return 1;
}

// The pid is no longer alive at t.
static inline void
lv_gone(LvState *s, double t)
{
    if (s->pid != 0 && !s->gone) {
        s->gone = 1;
        s->t_gone = t;
        if (s->verdict == LV_PENDING) {
            s->verdict = s->t_first_any >= 0 ? LV_MODAL_ONLY : LV_EXITED;
        }
    }
}

// The deadline passed (or the poll was told to stop): fix the verdict.
static inline LvVerdict
lv_finish(LvState *s)
{
    if (s->verdict == LV_PENDING) {
        if (s->pid == 0) {
            s->verdict = LV_NO_PROCESS;
        } else if (s->t_first_modal >= 0) {
            s->verdict = LV_MODAL_ONLY;
        } else {
            s->verdict = LV_WINDOWLESS;
        }
    }
    return s->verdict;
}
