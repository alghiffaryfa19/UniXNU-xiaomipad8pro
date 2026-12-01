// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
/*
 * piano (k27 0086, 0087): the DRV2 sleep / wake sets that osfmk/arm64/piano_pm.c writes at a suspend's freeze (piano-sleep-rpmh=1),
 * as plain inline C over a register callback so that it is host-tested (UniXNU-piano tooling/k27/piano-pm: this file byte for
 * byte, and test_piano_rpmh_sleep_policy.c). No kernel headers; the dumps use snprintf, which the includer declares (the
 * kernel's, or <stdio.h>).
 *
 * Why: 0062's suspend parks the CPUs and never powers the application processor subsystem down, and nothing writes the APPS
 * RSC's SLEEP / WAKE TCSes (DRV2's hardware solver is off), so every ACTIVE vote stays in force through any sleep: the AOP's
 * aosd / cxsd / ddr counters never move. As Linux's s2idle on this tablet does (rpmh-rsc, read as the specification): the
 * drivers hand in what each of their DRV2 resources shall be while asleep and after the wake; with every other CPU parked and
 * frozen, the last CPU writes those values into the SLEEP and WAKE TCSes and only then asks PSCI for the system state (ss3,
 * OS-initiated mode); the RSC hardware plays the sleep set when the CPU subsystem goes down and the wake set when it returns.
 *
 * 1. The table: at most 32 entries {address, sleep value, wake value, owner}, registered by a driver during its kOff or its
 *    PreSleep (IOPMrootDomain's callPlatformFunction("piano-rpmh-sleep-vote", owner, address, sleep, wake)), for the suspend
 *    in progress only: the window is 0064's (it opens when the root domain starts to take the drivers down and shuts at the
 *    freeze), and a new window starts with an empty table, so an entry is there only when its owner said so for this sleep.
 * 2. The gate: piano-sleep-state=3, PSCI CPU_SUSPEND in OS-initiated mode, piano-llcc-island-live=1 and the island slice
 *    reading reserved at that moment, the DRV2 window mapped, the RSC's layout as expected (version 3, the DRV's TCS count
 *    covering TCS 0-6, the hardware solver off, the sleep / wake TCSes not in AMC mode), no ACTIVE TCS busy, no SLEEP / WAKE
 *    TCS found armed by someone else (piano-sleep-rpmh=2 replaces such a set), the table fitting. Any of them failing: nothing
 *    is written, the CPUs go no deeper than the cluster state (cl5), and the reason is kept for one console line.
 * 3. The flush: both sets disarmed, each entry's command written into the sleep set and the wake set at the same position
 *    (registration order; 16 commands a TCS, the second TCS after the first), every write read back; the wake set armed before
 *    the sleep set, so a sleep set never exists without the set that undoes it. A write that does not read back disarms both.
 *    The wake set's commands ask for a response, the sleep set's do not (k27 0087, PIANO_RPMH_MSGID_*). A bus vote's commit
 *    bit is its owner's: entries of one clock domain (VCD) are registered one after the other, the last with the commit bit.
 * 4. After the wake both sets are disarmed again: a set written for one suspend can never play at another power-down of the
 *    CPU subsystem. A disarm that does not read back ends the flushes for the boot.
 *
 * The layout is this tablet's (data): the APPS RSC's DRV2 at 0x16520000 reads id 0x30800 (version 3.8) and idle ACTIVE TCSes
 * read STATUS 1, CONTROL 0, CMD_ENABLE 0 (measured natively); TCS registers from +0xd00, 672 bytes a TCS, 24 a command; by
 * the order of its device trees (the stock one and Linux's) TCS 0-2 are the ACTIVE ones, 3-4 SLEEP, 5-6 WAKE, and the stock
 * one adds a fast-path TCS 7 that nothing here touches. A WAIT_FOR_CMPL left set does not make an ACTIVE TCS busy (the DSP's
 * rail votes leave theirs).
 */
#ifndef PIANO_RPMH_SLEEP_POLICY_H
#define PIANO_RPMH_SLEEP_POLICY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "piano_s2idle_policy.h"        /* the suspend's window (PIANO_WINDOW_*), piano_cancel_copy */

/* ---- the RSC's registers: offsets from the DRV's base ---- */

#define PIANO_RSC_ID                0x000   /* major version [23:16], minor [15:8] */
#define PIANO_RSC_SOLVER_CONFIG     0x004
#define PIANO_RSC_SOLVER_HW         (1u << 24)
#define PIANO_RSC_PRNT_CHLD_CONFIG  0x00c   /* the TCS count of DRV n at [6n+5:6n], commands per TCS at [31:27] */
#define PIANO_RSC_DRV_ID            2
#define PIANO_RSC_TCS_BASE          0xd00
#define PIANO_RSC_IRQ_ENABLE        (PIANO_RSC_TCS_BASE + 0x00)
#define PIANO_RSC_IRQ_STATUS        (PIANO_RSC_TCS_BASE + 0x04)
#define PIANO_RSC_TCS_STRIDE        672
#define PIANO_RSC_CMD_STRIDE        24
#define PIANO_TCS_WAIT              0x20    /* per TCS */
#define PIANO_TCS_CONTROL           0x24
#define PIANO_TCS_STATUS            0x28
#define PIANO_TCS_CMD_ENABLE        0x2c
#define PIANO_TCS_CMD_MSGID         0x34    /* per command */
#define PIANO_TCS_CMD_ADDR          0x38
#define PIANO_TCS_CMD_DATA          0x3c
#define PIANO_TCS_CMD_STATUS        0x40

#define PIANO_TCS_ACTIVE            0       /* TCS 0..2 */
#define PIANO_TCS_ACTIVE_N          3
#define PIANO_TCS_SLEEP             3       /* TCS 3..4 */
#define PIANO_TCS_WAKE              5       /* TCS 5..6 */
#define PIANO_TCS_SET_N             2
#define PIANO_TCS_FAST              7       /* the stock device tree's fast-path TCS: read for the dump, never written */
#define PIANO_TCS_DUMP_N            8
#define PIANO_TCS_CMDS              16
#define PIANO_RSC_WINDOW            0x3000  /* what is mapped of the DRV: TCS 0..7 end at 0x2200 */

/* k27 0087: the command words of the two sets, as Linux's rpmh-rsc writes them (length 8 | write; rpmh.c send_single: "Wake sets
 * are always complete and sleep sets are not"; bcm-voter's default tcs_wait, AMC | WAKE, puts the response on a wake set's commit
 * commands too). A sleep set's commands need no response. A wake set's do (inferred from Linux's choice): the RSC then ends the
 * CPU subsystem's wake, and lets the CPUs run again, only once the AOP has taken every command of it, so nothing runs on a DDR
 * that a sleep set's bus votes (stage 2) let go to self-refresh before the wake set's votes are in force. 0086 wrote 0x10008
 * into both: the same as long as the sets are empty, as they were until a driver registered an entry. */
#define PIANO_RPMH_MSGID_SLEEP      0x00010008u /* write, no response */
#define PIANO_RPMH_MSGID_WAKE       0x00010108u /* write, response required (CMD_MSGID_RESP_REQ, bit 8) */
#define PIANO_RSC_SYNC_TRIES        100         /* read-backs of a write, a pause apart */

_Static_assert(PIANO_RSC_TCS_BASE + PIANO_TCS_DUMP_N * PIANO_RSC_TCS_STRIDE <= PIANO_RSC_WINDOW, "TCS 0..7 inside the window");
_Static_assert(PIANO_TCS_CMD_STATUS + 8 + (PIANO_TCS_CMDS - 1) * PIANO_RSC_CMD_STRIDE <= PIANO_RSC_TCS_STRIDE, "16 commands a TCS");
_Static_assert(PIANO_TCS_SLEEP == PIANO_TCS_ACTIVE + PIANO_TCS_ACTIVE_N && PIANO_TCS_WAKE == PIANO_TCS_SLEEP + PIANO_TCS_SET_N &&
    PIANO_TCS_FAST == PIANO_TCS_WAKE + PIANO_TCS_SET_N, "the device trees' order: ACTIVE, SLEEP, WAKE, fast path");

/* 32-bit register access at an offset inside the DRV's window; PAUSE (may be NULL) about 1 us between read-backs. */
struct piano_rsc_io {
	void *ctx;
	uint32_t (*rd)(void *ctx, uint32_t offset);
	void (*wr)(void *ctx, uint32_t offset, uint32_t value);
	void (*pause)(void *ctx);
};

static inline uint32_t
piano_tcs_reg(uint32_t tcs, uint32_t reg)
{
	return PIANO_RSC_TCS_BASE + PIANO_RSC_TCS_STRIDE * tcs + reg;
}

static inline uint32_t
piano_tcs_cmd_reg(uint32_t tcs, uint32_t reg, uint32_t cmd)
{
	return piano_tcs_reg(tcs, reg) + PIANO_RSC_CMD_STRIDE * cmd;
}

static inline const char *
piano_tcs_role(uint32_t tcs)
{
	return tcs < PIANO_TCS_SLEEP ? "active" : tcs < PIANO_TCS_WAKE ? "sleep" : tcs < PIANO_TCS_FAST ? "wake" : "fast-path";
}

/* ---- the layout ---- */

struct piano_rsc_layout {
	uint32_t id, solver, config;        /* the three words as read */
	uint32_t major, minor, ntcs, ncmd;  /* the version, DRV2's TCS count, the commands per TCS */
};

static inline void
piano_rsc_layout_read(const struct piano_rsc_io *io, struct piano_rsc_layout *l)
{
	l->id = io->rd(io->ctx, PIANO_RSC_ID);
	l->solver = io->rd(io->ctx, PIANO_RSC_SOLVER_CONFIG);
	l->config = io->rd(io->ctx, PIANO_RSC_PRNT_CHLD_CONFIG);
	l->major = (l->id >> 16) & 0xff;
	l->minor = (l->id >> 8) & 0xff;
	l->ntcs = (l->config >> (6 * PIANO_RSC_DRV_ID)) & 0x3f;
	l->ncmd = (l->config >> 27) & 0x1f;
}

/* The layout the offsets above and the TCS roles are for: version 3, TCS 0..6 there (7 with Linux's device tree, 8 with the
 * stock one; more would be TCSes neither uses), 1..16 commands a TCS. */
static inline bool
piano_rsc_layout_ok(const struct piano_rsc_layout *l)
{
	return l->major == 3 && l->ntcs >= PIANO_TCS_WAKE + PIANO_TCS_SET_N && l->ntcs <= 16 && l->ncmd >= 1 &&
	       l->ncmd <= PIANO_TCS_CMDS;
}

/* An ACTIVE TCS that is not idle: the hardware says so (STATUS is 1 when idle), it is in AMC mode or triggered (a transfer in
 * flight, or one that timed out and was left), or it has commands armed. */
static inline bool
piano_tcs_busy(const struct piano_rsc_io *io, uint32_t tcs)
{
	return io->rd(io->ctx, piano_tcs_reg(tcs, PIANO_TCS_STATUS)) != 1 || io->rd(io->ctx, piano_tcs_reg(tcs, PIANO_TCS_CONTROL)) != 0 ||
	       io->rd(io->ctx, piano_tcs_reg(tcs, PIANO_TCS_CMD_ENABLE)) != 0;
}

/* ---- 1. the table ---- */

#define PIANO_RPMH_VOTES        32
#define PIANO_RPMH_OWNER        16

struct piano_rpmh_vote {
	uint32_t addr, sleep, wake;
	char     owner[PIANO_RPMH_OWNER];   /* printable, always terminated */
};

struct piano_rpmh_table {
	uint32_t attempt;                   /* the suspend the entries are for (its number in machdep.piano_sleep) */
	uint32_t count;
	struct piano_rpmh_vote vote[PIANO_RPMH_VOTES];
	uint64_t taken, refused;            /* requests this boot */
};

/* A request's answer (piano_rpmh_sleep_vote; IOPMrootDomain's "piano-rpmh-sleep-vote" maps them to IOReturns). */
#define PIANO_VOTE_TAKEN        0   /* in the table for this suspend (new, or its owner's values replaced) */
#define PIANO_VOTE_OFF          1   /* piano-sleep-rpmh is 0 (or no piano-sleep): nothing is kept */
#define PIANO_VOTE_NONE         2   /* no system sleep in progress */
#define PIANO_VOTE_LATE         3   /* the CPUs are frozen */
#define PIANO_VOTE_BAD          4   /* not an ARC / VRM / BCM address, a value outside what its accelerator takes, or sleep == wake */
#define PIANO_VOTE_FULL         5   /* 32 entries already */
#define PIANO_VOTE_OWNED        6   /* another owner registered this address */

/* What the RPMh accelerators take from the APPS DRV (as the drivers' ACTIVE votes are checked): an aligned address of the ARC
 * (slave 3: a level 0..255), VRM (4: below 0x2000) or BCM (5: bits 31 and 28 clear). */
static inline bool
piano_rpmh_value_ok(uint32_t addr, uint32_t value)
{
	switch (addr >> 16) {
	case 3:
		return value <= 0xff;
	case 4:
		return value < 0x2000;
	case 5:
		return (value & 0x90000000u) == 0;
	default:
		return false;
	}
}

static inline bool
piano_rpmh_vote_ok(uint32_t addr, uint32_t sleep, uint32_t wake)
{
	return addr != 0 && (addr & 3) == 0 && sleep != wake && piano_rpmh_value_ok(addr, sleep) && piano_rpmh_value_ok(addr, wake);
}

/* A new window (IOPMrootDomain: the drivers about to go down): the table empty, for suspend ATTEMPT. */
static inline void
piano_rpmh_table_reset(struct piano_rpmh_table *t, uint32_t attempt)
{
	t->attempt = attempt;
	t->count = 0;
}

static inline bool
piano_rpmh_same_owner(const char *a, const char *b)
{
	for (size_t i = 0; i < PIANO_RPMH_OWNER; i++) {
		if (a[i] != b[i]) {
			return false;
		}
		if (a[i] == '\0') {
			return true;
		}
	}
	return true;
}

/* A driver's request. ENABLED: piano-sleep-rpmh is on; WINDOW: 0064's (PIANO_WINDOW_*). Entries keep their registration order;
 * the owner of an address may replace its values, nobody else's. */
static inline int
piano_rpmh_vote_request(struct piano_rpmh_table *t, bool enabled, uint32_t window, const char *owner, uint32_t addr,
    uint32_t sleep, uint32_t wake)
{
	char who[PIANO_RPMH_OWNER];
	int r = PIANO_VOTE_TAKEN;
	if (!enabled) {
		r = PIANO_VOTE_OFF;
	} else if (window != PIANO_WINDOW_OPEN) {
		r = window == PIANO_WINDOW_SHUT ? PIANO_VOTE_LATE : PIANO_VOTE_NONE;
	} else if (!piano_rpmh_vote_ok(addr, sleep, wake)) {
		r = PIANO_VOTE_BAD;
	}
	if (r != PIANO_VOTE_TAKEN) {
		t->refused++;
		return r;
	}
	piano_cancel_copy(who, sizeof(who), owner);
	for (uint32_t i = 0; i < t->count && i < PIANO_RPMH_VOTES; i++) {
		if (t->vote[i].addr != addr) {
			continue;
		}
		if (!piano_rpmh_same_owner(t->vote[i].owner, who)) {
			t->refused++;
			return PIANO_VOTE_OWNED;
		}
		t->vote[i].sleep = sleep;
		t->vote[i].wake = wake;
		t->taken++;
		return PIANO_VOTE_TAKEN;
	}
	if (t->count >= PIANO_RPMH_VOTES) {
		t->refused++;
		return PIANO_VOTE_FULL;
	}
	struct piano_rpmh_vote *v = &t->vote[t->count++];
	v->addr = addr;
	v->sleep = sleep;
	v->wake = wake;
	piano_cancel_copy(v->owner, sizeof(v->owner), who);
	t->taken++;
	return PIANO_VOTE_TAKEN;
}

/* Entry INDEX's place in a set with NCMD commands a TCS: the set's TCS (0 the first, 1 the second) and the command in it. */
static inline void
piano_rpmh_slot(uint32_t index, uint32_t ncmd, uint32_t *tcs, uint32_t *cmd)
{
	*tcs = index / ncmd;
	*cmd = index % ncmd;
}

/* ---- 2. the gate ---- */

#define PIANO_FLUSH_OK          0   /* both sets written and armed (empty ones: disarmed) */
#define PIANO_FLUSH_OFF         1   /* piano-sleep-rpmh is 0 */
#define PIANO_FLUSH_STALE       2   /* a disarm after an earlier wake did not read back: no flush any more this boot */
#define PIANO_FLUSH_STATE       3   /* piano-sleep-state is below 3 */
#define PIANO_FLUSH_PSCI        4   /* no CPU_SUSPEND, or not in OS-initiated mode */
#define PIANO_FLUSH_ISLAND_ARG  5   /* piano-llcc-island-live is not 1: the island is not read at the freeze */
#define PIANO_FLUSH_ISLAND      6   /* the LLCC island slice does not read reserved now */
#define PIANO_FLUSH_UNMAPPED    7   /* the DRV2 window did not map */
#define PIANO_FLUSH_LAYOUT      8   /* the RSC's version or TCS counts are not the expected ones, or a sleep / wake TCS is in AMC mode */
#define PIANO_FLUSH_SOLVER      9   /* the hardware solver is on: the sets are not the kernel's to write */
#define PIANO_FLUSH_BUSY        10  /* an ACTIVE TCS is busy */
#define PIANO_FLUSH_FOREIGN     11  /* a sleep / wake TCS has commands armed that this kernel did not write (mode 1) */
#define PIANO_FLUSH_FULL        12  /* more entries than the two TCSes of a set hold */
#define PIANO_FLUSH_WRITE       13  /* a register did not read back what was written: both sets disarmed */
#define PIANO_FLUSH_REASONS     14

static inline const char *
piano_flush_name(int reason)
{
	switch (reason) {
	case PIANO_FLUSH_OK:            return "flushed";
	case PIANO_FLUSH_OFF:           return "off";
	case PIANO_FLUSH_STALE:         return "stale-set";
	case PIANO_FLUSH_STATE:         return "sleep-state";
	case PIANO_FLUSH_PSCI:          return "psci";
	case PIANO_FLUSH_ISLAND_ARG:    return "island-not-live";
	case PIANO_FLUSH_ISLAND:        return "island-not-reserved";
	case PIANO_FLUSH_UNMAPPED:      return "unmapped";
	case PIANO_FLUSH_LAYOUT:        return "layout";
	case PIANO_FLUSH_SOLVER:        return "solver";
	case PIANO_FLUSH_BUSY:          return "busy-tcs";
	case PIANO_FLUSH_FOREIGN:       return "foreign-set";
	case PIANO_FLUSH_FULL:          return "full";
	case PIANO_FLUSH_WRITE:         return "write";
	default:                        return "unknown";
	}
}

/* What the suspend knows without the RSC's registers. */
struct piano_rpmh_gate {
	uint32_t mode;              /* piano-sleep-rpmh: 0 off, 1 on, 2 on and a set found armed is replaced */
	uint32_t sleep_state;       /* piano-sleep-state */
	bool     stale;
	bool     psci, osi;         /* CPU_SUSPEND there; OS-initiated mode in force */
	bool     island_live;       /* piano-llcc-island-live=1 */
	bool     island_now;        /* the slice read at this decision: reserved (the override piano-llcc-island-ok does not count) */
	bool     mapped;
};

static inline int
piano_rpmh_gate(const struct piano_rpmh_gate *g)
{
	if (g->mode == 0) {
		return PIANO_FLUSH_OFF;
	}
	if (g->stale) {
		return PIANO_FLUSH_STALE;
	}
	if (g->sleep_state < 3) {
		return PIANO_FLUSH_STATE;
	}
	if (!g->psci || !g->osi) {
		return PIANO_FLUSH_PSCI;
	}
	if (!g->island_live) {
		return PIANO_FLUSH_ISLAND_ARG;
	}
	if (!g->island_now) {
		return PIANO_FLUSH_ISLAND;
	}
	if (!g->mapped) {
		return PIANO_FLUSH_UNMAPPED;
	}
	return PIANO_FLUSH_OK;
}

/* The levels of a suspend whose own level (0062 / 0064) is LEVEL. With the sets in the kernel's hands the parked CPUs never
 * ask for more than their cluster's state: the system state is the boot CPU's to ask, after the flush. */
static inline int
piano_rpmh_park_level(int level, uint32_t mode)
{
	return mode != 0 && level > 2 ? 2 : level;
}

/* The boot CPU's level in the loop: ss3 only with the sets flushed; any refusal: cl5 at most. Mode 0: LEVEL, as before. */
static inline int
piano_rpmh_loop_level(int level, uint32_t mode, int reason)
{
	if (mode == 0) {
		return level;
	}
	if (reason == PIANO_FLUSH_OK) {
		return 3;
	}
	return level > 2 ? 2 : level;
}

/*
 * After a flush, before the boot CPU asks for the system state: one parked CPU of every cluster the boot CPU is not in is woken
 * once more, so that it asks for its cluster's state again. Why: in OS-initiated mode a cluster's state is granted only to the
 * CPU that is really the last of its cluster to suspend. While the CPUs park, the one that completes its cluster by the idle
 * mask can still be ahead of another that is on its way into its own state: it is DENIED, falls back to its CPU state, and
 * nobody is left to ask (a parked CPU's timer is masked; Linux's idle loop simply comes round again). Woken at the freeze's
 * end, with every other CPU of its cluster suspended for certain, it is the last and asks again. The system state wants every
 * cluster down first, as Linux's power domains order it. WANT: the parked CPUs; BOOT_CLUSTER: the boot CPU's cluster (its state
 * is part of ss3's own request); CLUSTER[cpu]: each CPU's cluster mask (0: not known, that CPU is skipped). Returns the CPUs.
 */
static inline uint32_t
piano_rpmh_cluster_wakers(uint32_t want, uint32_t boot_cluster, const uint32_t *cluster, unsigned ncpu)
{
	uint32_t left = want & ~boot_cluster, wakers = 0;
	for (unsigned cpu = 0; cpu < ncpu && cpu < 32; cpu++) {
		const uint32_t bit = 1u << cpu;
		if ((left & bit) == 0) {
			continue;
		}
		left &= ~bit;
		if (cluster[cpu] == 0 || (cluster[cpu] & bit) == 0) {
			continue;
		}
		wakers |= bit;
		left &= ~cluster[cpu];
	}
	return wakers;
}

/* ---- 3. the flush ---- */

struct piano_rpmh_flush {
	int      reason;                    /* PIANO_FLUSH_* */
	struct piano_rsc_layout layout;
	uint32_t busy;                      /* the ACTIVE TCSes that are busy (a bit per TCS) */
	uint32_t amc;                       /* the sleep / wake TCSes whose CONTROL is not 0 */
	uint32_t foreign;                   /* the sleep / wake TCSes found with commands armed */
	uint32_t found[PIANO_TCS_DUMP_N];   /* their CMD_ENABLE as found */
	uint32_t votes;                     /* the entries written into each set */
	uint32_t writes;                    /* register writes done */
	bool     wrote;                     /* a set was touched: both are disarmed after the wake */
	uint32_t bad_reg, bad_seen, bad_want;   /* the write that did not read back */
};

/* Write, then read until it reads back. */
static inline bool
piano_rsc_wr_sync(const struct piano_rsc_io *io, uint32_t reg, uint32_t value, struct piano_rpmh_flush *f)
{
	uint32_t seen = 0;
	io->wr(io->ctx, reg, value);
	f->writes++;
	for (int i = 0; i < PIANO_RSC_SYNC_TRIES; i++) {
		seen = io->rd(io->ctx, reg);
		if (seen == value) {
			return true;
		}
		if (io->pause != NULL) {
			io->pause(io->ctx);
		}
	}
	f->bad_reg = reg;
	f->bad_seen = seen;
	f->bad_want = value;
	return false;
}

/* The RSC's part of the gate; reads only. F starts zeroed. */
static inline int
piano_rpmh_flush_check(const struct piano_rsc_io *io, const struct piano_rpmh_table *t, uint32_t mode, struct piano_rpmh_flush *f)
{
	piano_rsc_layout_read(io, &f->layout);
	if (!piano_rsc_layout_ok(&f->layout)) {
		return f->reason = PIANO_FLUSH_LAYOUT;
	}
	if (f->layout.solver & PIANO_RSC_SOLVER_HW) {
		return f->reason = PIANO_FLUSH_SOLVER;
	}
	for (uint32_t tcs = PIANO_TCS_SLEEP; tcs < PIANO_TCS_FAST; tcs++) {
		if (io->rd(io->ctx, piano_tcs_reg(tcs, PIANO_TCS_CONTROL)) != 0) {
			f->amc |= 1u << tcs;
		}
		f->found[tcs] = io->rd(io->ctx, piano_tcs_reg(tcs, PIANO_TCS_CMD_ENABLE));
		if (f->found[tcs] != 0) {
			f->foreign |= 1u << tcs;
		}
	}
	if (f->amc != 0) {
		return f->reason = PIANO_FLUSH_LAYOUT;
	}
	for (uint32_t tcs = PIANO_TCS_ACTIVE; tcs < PIANO_TCS_SLEEP; tcs++) {
		if (piano_tcs_busy(io, tcs)) {
			f->busy |= 1u << tcs;
		}
	}
	if (f->busy != 0) {
		return f->reason = PIANO_FLUSH_BUSY;
	}
	if (f->foreign != 0 && mode != 2) {
		return f->reason = PIANO_FLUSH_FOREIGN;
	}
	if (t->count > PIANO_RPMH_VOTES || t->count > PIANO_TCS_SET_N * f->layout.ncmd) {
		return f->reason = PIANO_FLUSH_FULL;
	}
	return f->reason = PIANO_FLUSH_OK;
}

/* Both sets disarmed (the sleep set first). False when a write did not read back (the others are still tried). */
static inline bool
piano_rpmh_sets_disarm(const struct piano_rsc_io *io, struct piano_rpmh_flush *f)
{
	bool ok = true;
	for (uint32_t tcs = PIANO_TCS_SLEEP; tcs < PIANO_TCS_FAST; tcs++) {
		ok = piano_rsc_wr_sync(io, piano_tcs_reg(tcs, PIANO_TCS_CMD_ENABLE), 0, f) && ok;
	}
	return ok;
}

/* The gate's RSC part, then the two sets from the table. Call with nothing else able to run (the freeze). F starts zeroed. */
static inline int
piano_rpmh_flush(const struct piano_rsc_io *io, const struct piano_rpmh_table *t, uint32_t mode, struct piano_rpmh_flush *f)
{
	if (piano_rpmh_flush_check(io, t, mode, f) != PIANO_FLUSH_OK) {
		return f->reason;
	}
	uint32_t mask[PIANO_TCS_SET_N] = { 0, 0 };
	f->wrote = true;
	bool ok = piano_rpmh_sets_disarm(io, f);
	for (uint32_t i = 0; ok && i < t->count; i++) {
		const struct piano_rpmh_vote *v = &t->vote[i];
		uint32_t k = 0, c = 0;
		piano_rpmh_slot(i, f->layout.ncmd, &k, &c);
		for (int set = 0; ok && set < 2; set++) {
			const uint32_t tcs = (set == 0 ? PIANO_TCS_SLEEP : PIANO_TCS_WAKE) + k;
			ok = piano_rsc_wr_sync(io, piano_tcs_cmd_reg(tcs, PIANO_TCS_CMD_MSGID, c),
			         set == 0 ? PIANO_RPMH_MSGID_SLEEP : PIANO_RPMH_MSGID_WAKE, f) &&
			    piano_rsc_wr_sync(io, piano_tcs_cmd_reg(tcs, PIANO_TCS_CMD_ADDR, c), v->addr, f) &&
			    piano_rsc_wr_sync(io, piano_tcs_cmd_reg(tcs, PIANO_TCS_CMD_DATA, c), set == 0 ? v->sleep : v->wake, f);
		}
		mask[k] |= 1u << c;
	}
	/* armed last, the wake set before the sleep set */
	for (uint32_t k = 0; ok && k < PIANO_TCS_SET_N; k++) {
		if (mask[k] != 0) {
			ok = piano_rsc_wr_sync(io, piano_tcs_reg(PIANO_TCS_WAKE + k, PIANO_TCS_CMD_ENABLE), mask[k], f);
		}
	}
	for (uint32_t k = 0; ok && k < PIANO_TCS_SET_N; k++) {
		if (mask[k] != 0) {
			ok = piano_rsc_wr_sync(io, piano_tcs_reg(PIANO_TCS_SLEEP + k, PIANO_TCS_CMD_ENABLE), mask[k], f);
		}
	}
	if (!ok) {
		const uint32_t reg = f->bad_reg, seen = f->bad_seen, want = f->bad_want;
		(void)piano_rpmh_sets_disarm(io, f);
		f->bad_reg = reg;       /* the first failure is the one reported */
		f->bad_seen = seen;
		f->bad_want = want;
		return f->reason = PIANO_FLUSH_WRITE;
	}
	f->votes = t->count;
	return f->reason = PIANO_FLUSH_OK;
}

/* One line (no newline) for the console and machdep.piano_rpmh_tcs: what a flush or its pre-check found. */
static inline size_t
piano_rpmh_flush_describe(const struct piano_rpmh_flush *f, char *buf, size_t len)
{
	int n;
	switch (f->reason) {
	case PIANO_FLUSH_OK:
		n = snprintf(buf, len, "%s: %u votes in sleep TCS 3-4 and wake TCS 5-6 (DRV2 %u.%u, %u TCSes, %u commands each%s%s)",
		    piano_flush_name(f->reason), f->votes, f->layout.major, f->layout.minor, f->layout.ntcs, f->layout.ncmd,
		    f->foreign ? "; a set found armed was replaced" : "", f->wrote ? "" : "; checked only, nothing written");
		break;
	case PIANO_FLUSH_LAYOUT:
		n = snprintf(buf, len, "%s: id %#x, config %#x (%u TCSes, %u commands each), sleep / wake TCSes in AMC mode %#x",
		    piano_flush_name(f->reason), f->layout.id, f->layout.config, f->layout.ntcs, f->layout.ncmd, f->amc);
		break;
	case PIANO_FLUSH_SOLVER:
		n = snprintf(buf, len, "%s: solver config %#x (hardware solver on)", piano_flush_name(f->reason), f->layout.solver);
		break;
	case PIANO_FLUSH_BUSY:
		n = snprintf(buf, len, "%s: ACTIVE TCS mask %#x", piano_flush_name(f->reason), f->busy);
		break;
	case PIANO_FLUSH_FOREIGN:
		n = snprintf(buf, len, "%s: TCS mask %#x, CMD_ENABLE of TCS 3-6 %#x %#x %#x %#x", piano_flush_name(f->reason), f->foreign,
		    f->found[3], f->found[4], f->found[5], f->found[6]);
		break;
	case PIANO_FLUSH_WRITE:
		n = snprintf(buf, len, "%s: +%#x reads %#x, written %#x; both sets disarmed", piano_flush_name(f->reason), f->bad_reg,
		    f->bad_seen, f->bad_want);
		break;
	default:
		n = snprintf(buf, len, "%s", piano_flush_name(f->reason));
		break;
	}
	return n < 0 ? 0 : (size_t)n < len ? (size_t)n : len > 0 ? len - 1 : 0;
}

/* ---- the read-only dumps (machdep.piano_rpmh_tcs) ---- */

/* The room left after N of LEN bytes are used. */
static inline size_t
piano_dump_room(size_t n, size_t len)
{
	return n < len ? len - n : 0;
}

static inline size_t
piano_dump_used(size_t n, int more, size_t len)
{
	if (more > 0) {
		n += (size_t)more;
	}
	return n < len ? n : len > 0 ? len - 1 : 0;
}

/* DRV2 as it is now: the three configuration words, the interrupt words, and per TCS its registers and every command that is
 * armed or has an address. Reads only. */
static inline size_t
piano_rsc_dump(const struct piano_rsc_io *io, char *buf, size_t len)
{
	struct piano_rsc_layout l;
	size_t n = 0;
	piano_rsc_layout_read(io, &l);
	n = piano_dump_used(n, snprintf(buf + n, piano_dump_room(n, len), "drv2 id %#x (version %u.%u), solver config %#x (hardware "
	    "solver %s), config %#x: %u TCSes, %u commands each; irq enable %#x, status %#x; layout %s\n", l.id, l.major, l.minor,
	    l.solver, (l.solver & PIANO_RSC_SOLVER_HW) ? "on" : "off", l.config, l.ntcs, l.ncmd, io->rd(io->ctx, PIANO_RSC_IRQ_ENABLE),
	    io->rd(io->ctx, PIANO_RSC_IRQ_STATUS), piano_rsc_layout_ok(&l) ? "ok" : "NOT the expected one"), len);
	if (l.major != 3) {
		return n;       /* the TCS offsets are version 3's */
	}
	const uint32_t ntcs = l.ntcs < PIANO_TCS_DUMP_N ? l.ntcs : PIANO_TCS_DUMP_N;
	const uint32_t ncmd = l.ncmd < PIANO_TCS_CMDS ? l.ncmd : PIANO_TCS_CMDS;
	for (uint32_t tcs = 0; tcs < ntcs; tcs++) {
		const uint32_t enable = io->rd(io->ctx, piano_tcs_reg(tcs, PIANO_TCS_CMD_ENABLE));
		n = piano_dump_used(n, snprintf(buf + n, piano_dump_room(n, len), "tcs%u %s: status %#x, control %#x, wait %#x, enable %#x%s\n",
		    tcs, piano_tcs_role(tcs), io->rd(io->ctx, piano_tcs_reg(tcs, PIANO_TCS_STATUS)),
		    io->rd(io->ctx, piano_tcs_reg(tcs, PIANO_TCS_CONTROL)), io->rd(io->ctx, piano_tcs_reg(tcs, PIANO_TCS_WAIT)), enable,
		    tcs < PIANO_TCS_SLEEP ? (piano_tcs_busy(io, tcs) ? " (busy)" : " (idle)") : enable ? " (armed)" : ""), len);
		for (uint32_t c = 0; c < ncmd; c++) {
			const uint32_t addr = io->rd(io->ctx, piano_tcs_cmd_reg(tcs, PIANO_TCS_CMD_ADDR, c));
			if (addr == 0 && (enable & (1u << c)) == 0) {
				continue;
			}
			n = piano_dump_used(n, snprintf(buf + n, piano_dump_room(n, len), "  tcs%u cmd%u%s msgid %#x addr %#x data %#x status %#x\n",
			    tcs, c, (enable & (1u << c)) ? " armed" : "", io->rd(io->ctx, piano_tcs_cmd_reg(tcs, PIANO_TCS_CMD_MSGID, c)), addr,
			    io->rd(io->ctx, piano_tcs_cmd_reg(tcs, PIANO_TCS_CMD_DATA, c)),
			    io->rd(io->ctx, piano_tcs_cmd_reg(tcs, PIANO_TCS_CMD_STATUS, c))), len);
		}
	}
	return n;
}

/* The table as registered for its suspend. */
static inline size_t
piano_rpmh_table_dump(const struct piano_rpmh_table *t, char *buf, size_t len)
{
	size_t n = 0;
	const uint32_t count = t->count < PIANO_RPMH_VOTES ? t->count : PIANO_RPMH_VOTES;
	n = piano_dump_used(n, snprintf(buf + n, piano_dump_room(n, len), "sleep votes: %u for suspend %u (requests this boot: %llu taken, "
	    "%llu refused)\n", count, t->attempt, (unsigned long long)t->taken, (unsigned long long)t->refused), len);
	for (uint32_t i = 0; i < count; i++) {
		n = piano_dump_used(n, snprintf(buf + n, piano_dump_room(n, len), "  vote%u %.15s addr %#x sleep %#x wake %#x\n", i,
		    t->vote[i].owner, t->vote[i].addr, t->vote[i].sleep, t->vote[i].wake), len);
	}
	return n;
}

#endif /* PIANO_RPMH_SLEEP_POLICY_H */
