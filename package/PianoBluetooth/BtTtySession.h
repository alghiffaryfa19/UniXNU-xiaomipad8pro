/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef PIANO_BT_TTY_SESSION_H
#define PIANO_BT_TTY_SESSION_H

#include <stdbool.h>
#include <stdint.h>
#if KERNEL
#include <sys/errno.h>
#else
#include <errno.h>
#endif

typedef enum {
    kBtTtyWakeNone,
    kBtTtyWakePending,
    kBtTtyWakeFinished,
} BtTtyWake;

typedef enum {
    kBtTtyRunning,
    kBtTtySuspended,
    kBtTtyShuttingDown,
} BtTtyPower;

/* Access is serialized by the tty lock. The generation identifies an open
 * file, while attached says whether its HCI session still exists. */
typedef struct {
    uint64_t generation;
    uint64_t attached_at_ms;
    int boot;  /* -1 pending, 0 ready, else errno */
    bool open, attached, recover, fault_relaunched;
    /* Down for a plain system sleep: the open file is KEPT (attached and its
     * generation unchanged) and I/O blocks until the wake climb reports. The
     * controller resets underneath the same file, and bluetoothd re-initialises
     * it right after kIOMessageSystemWillPowerOn, which only works if its
     * first write succeeds on the very file it already holds. */
    bool held;
    BtTtyWake wake;
    BtTtyPower power;
} BtTtySession;

static inline int bt_tty_session_status(const BtTtySession *s, uint64_t generation)
{
    if (!s->open) return ENXIO;
    /* Held for a sleep: a caller that cannot wait sees EAGAIN, one that can
     * waits for the wake climb's result. Never an error while held. */
    if (s->held) return EAGAIN;
    return s->attached && s->generation == generation ? 0 : EIO;
}

/* Park the old receive loop until wake setup or fault teardown finishes.
 * ESTALE tells the matched daemon to reopen with a new HCI session. */
static inline int bt_tty_session_read_status(const BtTtySession *s, uint64_t generation, bool has_data)
{
    if (s->open && s->generation == generation) {
        if (s->held || s->wake == kBtTtyWakePending) return EAGAIN;
        if (s->wake == kBtTtyWakeFinished) return ESTALE;
    }
    const int status = bt_tty_session_status(s, generation);
    return !status && !has_data ? EAGAIN : status;
}

static inline bool bt_tty_session_read_ready(const BtTtySession *s, bool has_data)
{
    return bt_tty_session_read_status(s, s->generation, has_data) != EAGAIN;
}

static inline int bt_tty_session_attach(BtTtySession *s, uint64_t now_ms)
{
    if (s->boot) return s->boot < 0 ? EAGAIN : s->boot;
    s->attached = true;
    s->attached_at_ms = now_ms;
    return 0;
}

static inline void bt_tty_session_close(BtTtySession *s)
{
    if (s->attached) {
        /* A close can abandon an H4 frame in either direction. Hold any
         * new open until the worker has reinitialized the controller. */
        s->recover = true;
        s->boot = -1;
    }
    ++s->generation;
    s->open = s->attached = s->held = false;
    s->wake = kBtTtyWakeNone;
}

static inline bool bt_tty_session_take_recovery(BtTtySession *s)
{
    const bool recover = s->recover;
    s->recover = false;
    return recover;
}

static inline bool bt_tty_session_result(BtTtySession *s, int boot)
{
    if (s->power != kBtTtyRunning) return false;
    /* An acknowledgement of an already running controller can race a close. */
    if (!boot && s->recover) return false;
    if (s->held) {
        s->held = false;
        if (boot > 0) {
            /* The wake climb failed: retire the held file exactly as a sleep
             * retire did (EIO on write, ESTALE on read once this result is
             * seen), so the daemon's restart path stays the fallback. */
            s->attached = s->recover = false;
            s->wake = kBtTtyWakeFinished;
        }
        /* boot == 0: the controller is back underneath the SAME open file —
         * no retire, no ESTALE, no reopen; the held write proceeds. */
    } else {
        if (boot > 0) s->attached = s->recover = false;
        if (s->wake == kBtTtyWakePending) s->wake = kBtTtyWakeFinished;
    }
    s->boot = boot;
    return true;
}

/* The wake deadline passed with no climb result: retire the held file exactly
 * as a failed climb would. A late result lands as today's wake retire
 * (wake Pending until that result, then Finished with its reopen line). */
static inline bool bt_tty_session_hold_expire(BtTtySession *s, int error)
{
    if (!s->held) return false;
    s->held = false;
    s->attached = s->recover = false;
    s->wake = kBtTtyWakePending;
    s->boot = error;
    return true;
}

static inline bool bt_tty_session_off(BtTtySession *s, int error, BtTtyPower power)
{
    if (s->power == kBtTtyShuttingDown ||
        (power == kBtTtyRunning && s->power != kBtTtyRunning)) return false;
    if (power == kBtTtySuspended && s->open && s->attached) {
        /* A plain system sleep does NOT retire the open file: the wake climb
         * brings the controller back underneath the same generation. Shutdown,
         * restart, faults and files nobody attached still retire as before. */
        s->held = true;
        s->boot = error;
        s->power = power;
        return true;
    }
    const bool retire_reader = s->attached || s->wake != kBtTtyWakeNone;
    s->attached = s->recover = s->held = false;
    s->wake = kBtTtyWakeNone;
    if (retire_reader && power == kBtTtySuspended) s->wake = kBtTtyWakePending;
    s->boot = error;
    s->power = power;
    return true;
}

static inline bool bt_tty_session_fault(BtTtySession *s, int error, uint64_t now_ms)
{
    /* A controller that fails again during daemon startup gets one automatic
     * restart. Rearm after a replacement file has stayed attached for 30 s. */
    const bool relaunch = s->attached &&
        (!s->fault_relaunched || now_ms - s->attached_at_ms >= 30000);
    if (!bt_tty_session_off(s, error, kBtTtyRunning)) return false;
    if (relaunch) s->wake = kBtTtyWakePending;
    return true;
}

static inline bool bt_tty_session_fault_finished(BtTtySession *s)
{
    if (s->power != kBtTtyRunning || s->boot <= 0 || s->wake != kBtTtyWakePending) return false;
    s->fault_relaunched = true;
    s->wake = kBtTtyWakeFinished;
    return true;
}

static inline bool bt_tty_session_resume(BtTtySession *s)
{
    if (s->power != kBtTtySuspended) return false;
    s->power = kBtTtyRunning;
    s->boot = -1;
    return true;
}

#endif
