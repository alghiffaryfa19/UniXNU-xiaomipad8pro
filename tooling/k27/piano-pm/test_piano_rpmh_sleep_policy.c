// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of k27 0086's decisions (piano_rpmh_sleep_policy.h): the owner-registered sleep / wake table and its order in the
// two sets, every refusal of the gate (the arguments, the island, the layout, the solver, a busy ACTIVE TCS, a set armed by
// someone else, a full table, a write that does not read back), the flush itself on a model of DRV2's registers, the levels
// (ss3 only after a flush, cl5 after any refusal), and that nothing can play again after the wake.
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "piano_rpmh_sleep_policy.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); return 1; } checks++; } while (0)

static int checks;

/* DRV2's window as plain words, with the writes counted and logged; STUCK is a register that does not take writes. */
struct model {
	uint32_t word[PIANO_RSC_WINDOW / 4];
	uint32_t stuck;
	uint32_t writes, reads, pauses;
	uint32_t log[512];
	uint32_t logged;
};

static uint32_t
model_rd(void *ctx, uint32_t offset)
{
	struct model *m = ctx;
	assert((offset & 3) == 0 && offset < PIANO_RSC_WINDOW);
	m->reads++;
	return m->word[offset / 4];
}

static void
model_wr(void *ctx, uint32_t offset, uint32_t value)
{
	struct model *m = ctx;
	assert((offset & 3) == 0 && offset < PIANO_RSC_WINDOW);
	/* nothing but the sleep and wake TCSes is ever written: not the configuration, not an ACTIVE TCS, not the fast path */
	assert(offset >= piano_tcs_reg(PIANO_TCS_SLEEP, 0) && offset < piano_tcs_reg(PIANO_TCS_FAST, 0));
	m->writes++;
	if (m->logged < 512) {
		m->log[m->logged++] = offset;
	}
	if (offset != m->stuck) {
		m->word[offset / 4] = value;
	}
}

static void
model_pause(void *ctx)
{
	((struct model *)ctx)->pauses++;
}

/* The tablet's DRV2 as measured (id 0x30800, solver off) with 8 TCSes of 16 commands, every ACTIVE TCS idle. */
static void
model_init(struct model *m)
{
	memset(m, 0, sizeof(*m));
	m->stuck = UINT32_MAX;
	m->word[PIANO_RSC_ID / 4] = 0x30800;
	m->word[PIANO_RSC_SOLVER_CONFIG / 4] = 0x4010100;
	m->word[PIANO_RSC_PRNT_CHLD_CONFIG / 4] = (16u << 27) | (8u << 12) | (2u << 6) | 2u;
	m->word[PIANO_RSC_IRQ_ENABLE / 4] = 1;
	for (uint32_t tcs = 0; tcs < PIANO_TCS_DUMP_N; tcs++) {
		m->word[piano_tcs_reg(tcs, PIANO_TCS_STATUS) / 4] = 1;
	}
	m->word[piano_tcs_reg(1, PIANO_TCS_WAIT) / 4] = 3;   /* as the DSP's rail votes leave it: not busy */
}

static uint32_t
model_get(const struct model *m, uint32_t offset)
{
	return m->word[offset / 4];
}

static struct piano_rsc_io
model_io(struct model *m)
{
	return (struct piano_rsc_io){ m, model_rd, model_wr, model_pause };
}

static bool
sets_disarmed(const struct model *m)
{
	for (uint32_t tcs = PIANO_TCS_SLEEP; tcs < PIANO_TCS_FAST; tcs++) {
		if (model_get(m, piano_tcs_reg(tcs, PIANO_TCS_CMD_ENABLE)) != 0) {
			return false;
		}
	}
	return true;
}

static const struct piano_rpmh_gate gate_ok = {
	.mode = 1, .sleep_state = 3, .stale = false, .psci = true, .osi = true, .island_live = true, .island_now = true, .mapped = true,
};

static int
test_layout_offsets(void)
{
	/* the offsets the tablet's console shows for TCS 1 (PianoPower's rail votes): WAIT_FOR_CMPL +0xfc0, CONTROL +0xfc4,
	 * CMD_ENABLE +0xfcc, command 0 MSGID +0xfd4 / ADDR +0xfd8 / DATA +0xfdc, command 1 MSGID +0xfec */
	CHECK(piano_tcs_reg(1, PIANO_TCS_WAIT) == 0xfc0);
	CHECK(piano_tcs_reg(1, PIANO_TCS_CONTROL) == 0xfc4);
	CHECK(piano_tcs_reg(1, PIANO_TCS_CMD_ENABLE) == 0xfcc);
	CHECK(piano_tcs_cmd_reg(1, PIANO_TCS_CMD_MSGID, 0) == 0xfd4);
	CHECK(piano_tcs_cmd_reg(1, PIANO_TCS_CMD_ADDR, 0) == 0xfd8);
	CHECK(piano_tcs_cmd_reg(1, PIANO_TCS_CMD_DATA, 0) == 0xfdc);
	CHECK(piano_tcs_cmd_reg(1, PIANO_TCS_CMD_MSGID, 1) == 0xfec);
	CHECK(PIANO_RSC_TCS_STRIDE == 0x2a0);   /* the stock device tree's tcs-distance */
	CHECK(PIANO_RSC_IRQ_ENABLE == 0xd00);
	/* the roles by the device trees' order: 3 ACTIVE, 2 SLEEP, 2 WAKE, then the fast path */
	CHECK(strcmp(piano_tcs_role(0), "active") == 0 && strcmp(piano_tcs_role(2), "active") == 0);
	CHECK(strcmp(piano_tcs_role(3), "sleep") == 0 && strcmp(piano_tcs_role(4), "sleep") == 0);
	CHECK(strcmp(piano_tcs_role(5), "wake") == 0 && strcmp(piano_tcs_role(6), "wake") == 0);
	CHECK(strcmp(piano_tcs_role(7), "fast-path") == 0);
	CHECK(piano_tcs_reg(3, PIANO_TCS_CMD_ENABLE) == 0xd00 + 3 * 0x2a0 + 0x2c);

	struct model m;
	model_init(&m);
	struct piano_rsc_io io = model_io(&m);
	struct piano_rsc_layout l;
	piano_rsc_layout_read(&io, &l);
	CHECK(l.major == 3 && l.minor == 8 && l.ntcs == 8 && l.ncmd == 16 && piano_rsc_layout_ok(&l));
	l.ntcs = 7;     /* Linux's device tree: no fast path */
	CHECK(piano_rsc_layout_ok(&l));
	l.ntcs = 6;     /* the second wake TCS would not exist */
	CHECK(!piano_rsc_layout_ok(&l));
	l.ntcs = 17;
	CHECK(!piano_rsc_layout_ok(&l));
	l.ntcs = 8;
	l.major = 2;    /* another register layout */
	CHECK(!piano_rsc_layout_ok(&l));
	l.major = 3;
	l.ncmd = 0;
	CHECK(!piano_rsc_layout_ok(&l));
	l.ncmd = 17;
	CHECK(!piano_rsc_layout_ok(&l));
	return 0;
}

static int
test_table(void)
{
	struct piano_rpmh_table t;
	memset(&t, 0, sizeof(t));
	piano_rpmh_table_reset(&t, 4);
	/* off, no sleep in progress, frozen */
	CHECK(piano_rpmh_vote_request(&t, false, PIANO_WINDOW_OPEN, "gpu", 0x50000, 0, 1) == PIANO_VOTE_OFF);
	CHECK(piano_rpmh_vote_request(&t, true, PIANO_WINDOW_CLOSED, "gpu", 0x50000, 0, 1) == PIANO_VOTE_NONE);
	CHECK(piano_rpmh_vote_request(&t, true, PIANO_WINDOW_SHUT, "gpu", 0x50000, 0, 1) == PIANO_VOTE_LATE);
	CHECK(t.count == 0 && t.refused == 3 && t.taken == 0);
	/* addresses and values */
	CHECK(piano_rpmh_vote_request(&t, true, PIANO_WINDOW_OPEN, "gpu", 0, 0, 1) == PIANO_VOTE_BAD);
	CHECK(piano_rpmh_vote_request(&t, true, PIANO_WINDOW_OPEN, "gpu", 0x50002, 0, 1) == PIANO_VOTE_BAD);     /* unaligned */
	CHECK(piano_rpmh_vote_request(&t, true, PIANO_WINDOW_OPEN, "gpu", 0x60000, 0, 1) == PIANO_VOTE_BAD);     /* no such slave */
	CHECK(piano_rpmh_vote_request(&t, true, PIANO_WINDOW_OPEN, "gpu", 0x30000, 0, 0x100) == PIANO_VOTE_BAD); /* an ARC level */
	CHECK(piano_rpmh_vote_request(&t, true, PIANO_WINDOW_OPEN, "gpu", 0x40000, 0x2000, 0) == PIANO_VOTE_BAD);
	CHECK(piano_rpmh_vote_request(&t, true, PIANO_WINDOW_OPEN, "gpu", 0x50000, 0x80000000u, 0) == PIANO_VOTE_BAD);
	CHECK(piano_rpmh_vote_request(&t, true, PIANO_WINDOW_OPEN, "gpu", 0x50000, 5, 5) == PIANO_VOTE_BAD);     /* asleep == awake */
	CHECK(t.count == 0 && t.refused == 10);
	/* taken, in registration order; the owner replaces its values, nobody else's */
	CHECK(piano_rpmh_vote_request(&t, true, PIANO_WINDOW_OPEN, "gpu", 0x50010, 0x40000000u, 0x60004005u) == PIANO_VOTE_TAKEN);
	CHECK(piano_rpmh_vote_request(&t, true, PIANO_WINDOW_OPEN, "gpu", 0x50020, 0x40000000u, 0x60004006u) == PIANO_VOTE_TAKEN);
	CHECK(piano_rpmh_vote_request(&t, true, PIANO_WINDOW_OPEN, "dpu", 0x30010, 0x10, 0x100 - 1) == PIANO_VOTE_TAKEN);
	CHECK(t.count == 3 && t.taken == 3);
	CHECK(piano_rpmh_vote_request(&t, true, PIANO_WINDOW_OPEN, "dpu", 0x50010, 0, 1) == PIANO_VOTE_OWNED);
	CHECK(piano_rpmh_vote_request(&t, true, PIANO_WINDOW_OPEN, "gpu", 0x50010, 0x40000000u, 0x60004007u) == PIANO_VOTE_TAKEN);
	CHECK(t.count == 3 && t.taken == 4 && t.refused == 11);
	CHECK(t.vote[0].addr == 0x50010 && t.vote[0].wake == 0x60004007u && strcmp(t.vote[0].owner, "gpu") == 0);
	CHECK(t.vote[1].addr == 0x50020 && t.vote[2].addr == 0x30010 && strcmp(t.vote[2].owner, "dpu") == 0);
	/* an owner's name: cut to 15 bytes, unprintable bytes replaced, NULL allowed; a cut name still matches itself */
	CHECK(piano_rpmh_vote_request(&t, true, PIANO_WINDOW_OPEN, "a-very-long-owner-name-indeed", 0x40010, 1, 2) == PIANO_VOTE_TAKEN);
	CHECK(strlen(t.vote[3].owner) == PIANO_RPMH_OWNER - 1);
	CHECK(piano_rpmh_vote_request(&t, true, PIANO_WINDOW_OPEN, "a-very-long-owner-name-indeed", 0x40010, 1, 3) == PIANO_VOTE_TAKEN);
	CHECK(t.count == 4 && t.vote[3].wake == 3);
	CHECK(piano_rpmh_vote_request(&t, true, PIANO_WINDOW_OPEN, NULL, 0x40020, 1, 2) == PIANO_VOTE_TAKEN);
	CHECK(strcmp(t.vote[4].owner, "?") == 0);
	CHECK(piano_rpmh_vote_request(&t, true, PIANO_WINDOW_OPEN, "bad\x01name", 0x40030, 1, 2) == PIANO_VOTE_TAKEN);
	CHECK(strcmp(t.vote[5].owner, "bad?name") == 0);
	/* full at 32 */
	for (uint32_t i = t.count; i < PIANO_RPMH_VOTES; i++) {
		CHECK(piano_rpmh_vote_request(&t, true, PIANO_WINDOW_OPEN, "fill", 0x41000 + 4 * i, 0, 1) == PIANO_VOTE_TAKEN);
	}
	CHECK(t.count == PIANO_RPMH_VOTES);
	CHECK(piano_rpmh_vote_request(&t, true, PIANO_WINDOW_OPEN, "fill", 0x42000, 0, 1) == PIANO_VOTE_FULL);
	CHECK(piano_rpmh_vote_request(&t, true, PIANO_WINDOW_OPEN, "gpu", 0x50020, 0x40000000u, 0x60004001u) == PIANO_VOTE_TAKEN);
	CHECK(t.count == PIANO_RPMH_VOTES);
	/* a new sleep starts empty; the boot's counters stay */
	const uint64_t taken = t.taken, refused = t.refused;
	piano_rpmh_table_reset(&t, 5);
	CHECK(t.count == 0 && t.attempt == 5 && t.taken == taken && t.refused == refused);
	/* the order in a set: 16 commands in the first TCS, then the second */
	uint32_t k = 9, c = 9;
	piano_rpmh_slot(0, 16, &k, &c);
	CHECK(k == 0 && c == 0);
	piano_rpmh_slot(15, 16, &k, &c);
	CHECK(k == 0 && c == 15);
	piano_rpmh_slot(16, 16, &k, &c);
	CHECK(k == 1 && c == 0);
	piano_rpmh_slot(31, 16, &k, &c);
	CHECK(k == 1 && c == 15);
	return 0;
}

static int
test_gate(void)
{
	struct piano_rpmh_gate g = gate_ok;
	CHECK(piano_rpmh_gate(&g) == PIANO_FLUSH_OK);
	g.mode = 0;
	CHECK(piano_rpmh_gate(&g) == PIANO_FLUSH_OFF);
	g = gate_ok;
	g.stale = true;
	CHECK(piano_rpmh_gate(&g) == PIANO_FLUSH_STALE);
	g = gate_ok;
	g.sleep_state = 2;
	CHECK(piano_rpmh_gate(&g) == PIANO_FLUSH_STATE);
	g = gate_ok;
	g.psci = false;
	CHECK(piano_rpmh_gate(&g) == PIANO_FLUSH_PSCI);
	g = gate_ok;
	g.osi = false;      /* platform-coordinated mode: the system state would be a vote, not the last CPU's request */
	CHECK(piano_rpmh_gate(&g) == PIANO_FLUSH_PSCI);
	g = gate_ok;
	g.island_live = false;
	CHECK(piano_rpmh_gate(&g) == PIANO_FLUSH_ISLAND_ARG);
	g = gate_ok;
	g.island_now = false;
	CHECK(piano_rpmh_gate(&g) == PIANO_FLUSH_ISLAND);
	g = gate_ok;
	g.mapped = false;
	CHECK(piano_rpmh_gate(&g) == PIANO_FLUSH_UNMAPPED);
	g = gate_ok;
	g.mode = 2;
	CHECK(piano_rpmh_gate(&g) == PIANO_FLUSH_OK);

	/* the levels: off, everything as 0062 / 0064; on, the parked CPUs never above cl5 and the boot CPU at ss3 only after a
	 * flush; every refusal: cl5 at most, never deeper than the suspend's own level */
	for (int level = 0; level <= 3; level++) {
		CHECK(piano_rpmh_park_level(level, 0) == level);
		CHECK(piano_rpmh_loop_level(level, 0, PIANO_FLUSH_OFF) == level);
		CHECK(piano_rpmh_park_level(level, 1) == (level > 2 ? 2 : level));
		for (int reason = 1; reason < PIANO_FLUSH_REASONS; reason++) {
			CHECK(piano_rpmh_loop_level(level, 1, reason) == (level > 2 ? 2 : level));
			CHECK(piano_rpmh_loop_level(level, 2, reason) <= 2);
			CHECK(strcmp(piano_flush_name(reason), "unknown") != 0);
		}
	}
	CHECK(piano_rpmh_loop_level(3, 1, PIANO_FLUSH_OK) == 3);
	CHECK(piano_rpmh_park_level(3, 2) == 2);
	CHECK(strcmp(piano_flush_name(PIANO_FLUSH_REASONS), "unknown") == 0);
	return 0;
}

static int
test_cluster_wakers(void)
{
	/* the tablet: CPUs 0-5 one cluster, 6-7 the other; the boot CPU is 0 and parks 1-7 */
	uint32_t cluster[8] = { 0x3f, 0x3f, 0x3f, 0x3f, 0x3f, 0x3f, 0xc0, 0xc0 };
	CHECK(piano_rpmh_cluster_wakers(0xfe, 0x3f, cluster, 8) == 0x40);   /* one CPU of the other cluster, none of the boot CPU's */
	CHECK(piano_rpmh_cluster_wakers(0xbe, 0x3f, cluster, 8) == 0x80);   /* CPU 6 not parked (offline): CPU 7 */
	CHECK(piano_rpmh_cluster_wakers(0x3e, 0x3f, cluster, 8) == 0);      /* the other cluster not parked at all */
	CHECK(piano_rpmh_cluster_wakers(0x7f, 0xc0, cluster, 8) == 0x01);   /* the boot CPU in the small cluster */
	CHECK(piano_rpmh_cluster_wakers(0, 0x3f, cluster, 8) == 0);
	/* three clusters, and a CPU whose cluster is not known (it never idled): skipped, the next of its cluster is taken */
	uint32_t three[8] = { 0x03, 0x03, 0, 0x1c, 0x1c, 0xe0, 0xe0, 0xe0 };
	CHECK(piano_rpmh_cluster_wakers(0xfe, 0x03, three, 8) == ((1u << 3) | (1u << 5)));
	three[5] = 0x1c;    /* a mask that does not hold its own CPU: not trusted */
	CHECK(piano_rpmh_cluster_wakers(0xfe, 0x03, three, 8) == ((1u << 3) | (1u << 6)));
	/* never more CPUs than the array has, never the boot cluster's */
	CHECK(piano_rpmh_cluster_wakers(0xffffffffu, 0x3f, cluster, 8) == 0x40);
	return 0;
}

static int
test_flush_empty(void)
{
	/* stage 1: no entry. The gate passes, both sets are disarmed (four writes of 0, read back), nothing else is written */
	struct model m;
	model_init(&m);
	struct piano_rsc_io io = model_io(&m);
	struct piano_rpmh_table t;
	memset(&t, 0, sizeof(t));
	struct piano_rpmh_flush f;
	memset(&f, 0, sizeof(f));
	CHECK(piano_rpmh_flush_check(&io, &t, 1, &f) == PIANO_FLUSH_OK);
	CHECK(m.writes == 0 && !f.wrote);          /* the pre-check reads only */
	memset(&f, 0, sizeof(f));
	CHECK(piano_rpmh_flush(&io, &t, 1, &f) == PIANO_FLUSH_OK);
	CHECK(f.reason == PIANO_FLUSH_OK && f.votes == 0 && f.wrote && f.writes == 4 && m.writes == 4);
	CHECK(m.log[0] == piano_tcs_reg(3, PIANO_TCS_CMD_ENABLE) && m.log[1] == piano_tcs_reg(4, PIANO_TCS_CMD_ENABLE));
	CHECK(m.log[2] == piano_tcs_reg(5, PIANO_TCS_CMD_ENABLE) && m.log[3] == piano_tcs_reg(6, PIANO_TCS_CMD_ENABLE));
	CHECK(sets_disarmed(&m));
	CHECK(piano_rpmh_loop_level(3, 1, f.reason) == 3);
	return 0;
}

static int
test_flush_votes(void)
{
	struct model m;
	model_init(&m);
	struct piano_rsc_io io = model_io(&m);
	struct piano_rpmh_table t;
	memset(&t, 0, sizeof(t));
	piano_rpmh_table_reset(&t, 1);
	/* 18 entries: 16 in the first TCS of each set, 2 in the second, in registration order */
	for (uint32_t i = 0; i < 18; i++) {
		CHECK(piano_rpmh_vote_request(&t, true, PIANO_WINDOW_OPEN, i & 1 ? "dpu" : "gpu", 0x50000 + 4 * (i + 1), 0x1000 + i,
		    0x2000 + i) == PIANO_VOTE_TAKEN);
	}
	struct piano_rpmh_flush f;
	memset(&f, 0, sizeof(f));
	CHECK(piano_rpmh_flush(&io, &t, 1, &f) == PIANO_FLUSH_OK);
	CHECK(f.votes == 18 && f.wrote);
	CHECK(f.writes == 4 + 18 * 6 + 4 && m.writes == f.writes);
	for (uint32_t i = 0; i < 18; i++) {
		const uint32_t k = i / 16, c = i % 16;
		CHECK(model_get(&m, piano_tcs_cmd_reg(PIANO_TCS_SLEEP + k, PIANO_TCS_CMD_MSGID, c)) == 0x10008); /* no response */
		CHECK(model_get(&m, piano_tcs_cmd_reg(PIANO_TCS_SLEEP + k, PIANO_TCS_CMD_ADDR, c)) == 0x50000 + 4 * (i + 1));
		CHECK(model_get(&m, piano_tcs_cmd_reg(PIANO_TCS_SLEEP + k, PIANO_TCS_CMD_DATA, c)) == 0x1000 + i);
		CHECK(model_get(&m, piano_tcs_cmd_reg(PIANO_TCS_WAKE + k, PIANO_TCS_CMD_MSGID, c)) == 0x10108); /* response required (0087) */
		CHECK(model_get(&m, piano_tcs_cmd_reg(PIANO_TCS_WAKE + k, PIANO_TCS_CMD_ADDR, c)) == 0x50000 + 4 * (i + 1));
		CHECK(model_get(&m, piano_tcs_cmd_reg(PIANO_TCS_WAKE + k, PIANO_TCS_CMD_DATA, c)) == 0x2000 + i);
	}
	CHECK(model_get(&m, piano_tcs_reg(3, PIANO_TCS_CMD_ENABLE)) == 0xffff && model_get(&m, piano_tcs_reg(4, PIANO_TCS_CMD_ENABLE)) == 3);
	CHECK(model_get(&m, piano_tcs_reg(5, PIANO_TCS_CMD_ENABLE)) == 0xffff && model_get(&m, piano_tcs_reg(6, PIANO_TCS_CMD_ENABLE)) == 3);
	/* armed last, the wake set before the sleep set: the four final writes */
	CHECK(m.logged == f.writes);
	CHECK(m.log[m.logged - 4] == piano_tcs_reg(5, PIANO_TCS_CMD_ENABLE) && m.log[m.logged - 3] == piano_tcs_reg(6, PIANO_TCS_CMD_ENABLE));
	CHECK(m.log[m.logged - 2] == piano_tcs_reg(3, PIANO_TCS_CMD_ENABLE) && m.log[m.logged - 1] == piano_tcs_reg(4, PIANO_TCS_CMD_ENABLE));
	/* the ACTIVE TCSes, the fast path and the configuration words were not written (the model asserts it), nor AMC mode set */
	for (uint32_t tcs = PIANO_TCS_SLEEP; tcs < PIANO_TCS_FAST; tcs++) {
		CHECK(model_get(&m, piano_tcs_reg(tcs, PIANO_TCS_CONTROL)) == 0 && model_get(&m, piano_tcs_reg(tcs, PIANO_TCS_WAIT)) == 0);
	}

	/* no replay after the wake: both sets disarmed (the sleep set first), and they stay so for a suspend that registers nothing */
	struct piano_rpmh_flush d;
	memset(&d, 0, sizeof(d));
	const uint32_t before = m.logged;
	CHECK(piano_rpmh_sets_disarm(&io, &d));
	CHECK(d.writes == 4 && sets_disarmed(&m));
	CHECK(m.log[before] == piano_tcs_reg(3, PIANO_TCS_CMD_ENABLE) && m.log[before + 3] == piano_tcs_reg(6, PIANO_TCS_CMD_ENABLE));
	piano_rpmh_table_reset(&t, 2);
	memset(&f, 0, sizeof(f));
	CHECK(piano_rpmh_flush(&io, &t, 1, &f) == PIANO_FLUSH_OK);
	CHECK(f.votes == 0 && f.foreign == 0 && sets_disarmed(&m));   /* the old commands are still in the registers, unarmed */
	CHECK(model_get(&m, piano_tcs_cmd_reg(PIANO_TCS_SLEEP, PIANO_TCS_CMD_ADDR, 0)) == 0x50004);

	/* a second suspend with fewer entries arms only its own commands */
	piano_rpmh_table_reset(&t, 3);
	CHECK(piano_rpmh_vote_request(&t, true, PIANO_WINDOW_OPEN, "gpu", 0x30010, 0, 0x40) == PIANO_VOTE_TAKEN);
	memset(&f, 0, sizeof(f));
	CHECK(piano_rpmh_flush(&io, &t, 1, &f) == PIANO_FLUSH_OK);
	CHECK(model_get(&m, piano_tcs_reg(3, PIANO_TCS_CMD_ENABLE)) == 1 && model_get(&m, piano_tcs_reg(4, PIANO_TCS_CMD_ENABLE)) == 0);
	CHECK(model_get(&m, piano_tcs_reg(5, PIANO_TCS_CMD_ENABLE)) == 1 && model_get(&m, piano_tcs_reg(6, PIANO_TCS_CMD_ENABLE)) == 0);
	CHECK(model_get(&m, piano_tcs_cmd_reg(PIANO_TCS_SLEEP, PIANO_TCS_CMD_DATA, 0)) == 0);
	CHECK(model_get(&m, piano_tcs_cmd_reg(PIANO_TCS_WAKE, PIANO_TCS_CMD_DATA, 0)) == 0x40);
	return 0;
}

/* One refusal: the model changed by SETUP, the reason expected, and nothing written. */
static int
refusal(void (*setup)(struct model *m), uint32_t mode, uint32_t votes, int want, struct piano_rpmh_flush *out)
{
	struct model m;
	model_init(&m);
	setup(&m);
	struct piano_rsc_io io = model_io(&m);
	struct piano_rpmh_table t;
	memset(&t, 0, sizeof(t));
	for (uint32_t i = 0; i < votes; i++) {
		CHECK(piano_rpmh_vote_request(&t, true, PIANO_WINDOW_OPEN, "gpu", 0x50000 + 4 * (i + 1), 0, 1) == PIANO_VOTE_TAKEN);
	}
	struct model before = m;
	struct piano_rpmh_flush f;
	memset(&f, 0, sizeof(f));
	CHECK(piano_rpmh_flush(&io, &t, mode, &f) == want);
	CHECK(f.reason == want && !f.wrote && f.writes == 0 && m.writes == 0);
	CHECK(memcmp(before.word, m.word, sizeof(m.word)) == 0);
	CHECK(piano_rpmh_loop_level(3, mode, f.reason) == 2);   /* cl5 */
	char line[240];
	CHECK(piano_rpmh_flush_describe(&f, line, sizeof(line)) > 0 && strstr(line, piano_flush_name(want)) == line);
	*out = f;
	return 0;
}

static void setup_busy_status(struct model *m)  { m->word[piano_tcs_reg(2, PIANO_TCS_STATUS) / 4] = 0; }
static void setup_busy_control(struct model *m) { m->word[piano_tcs_reg(0, PIANO_TCS_CONTROL) / 4] = 0x1010000; }
static void setup_busy_enable(struct model *m)  { m->word[piano_tcs_reg(1, PIANO_TCS_CMD_ENABLE) / 4] = 3; }
static void setup_version(struct model *m)      { m->word[PIANO_RSC_ID / 4] = 0x20700; }
static void setup_ntcs(struct model *m)         { m->word[PIANO_RSC_PRNT_CHLD_CONFIG / 4] = (16u << 27) | (6u << 12); }
static void setup_ncmd(struct model *m)         { m->word[PIANO_RSC_PRNT_CHLD_CONFIG / 4] = (8u << 12); }
static void setup_amc(struct model *m)          { m->word[piano_tcs_reg(5, PIANO_TCS_CONTROL) / 4] = 0x10000; }
static void setup_solver(struct model *m)       { m->word[PIANO_RSC_SOLVER_CONFIG / 4] = 0x5010100; }
static void setup_foreign(struct model *m)      { m->word[piano_tcs_reg(4, PIANO_TCS_CMD_ENABLE) / 4] = 0x7; }
static void setup_small(struct model *m)        { m->word[PIANO_RSC_PRNT_CHLD_CONFIG / 4] = (4u << 27) | (8u << 12); }
static void setup_none(struct model *m)         { (void)m; }

static int
test_refusals(void)
{
	struct piano_rpmh_flush f;
	/* a busy ACTIVE TCS: the hardware's status, a triggered or AMC-mode TCS (one that timed out and was left), commands armed */
	if (refusal(setup_busy_status, 1, 0, PIANO_FLUSH_BUSY, &f)) {
		return 1;
	}
	CHECK(f.busy == 4);
	if (refusal(setup_busy_control, 1, 2, PIANO_FLUSH_BUSY, &f)) {
		return 1;
	}
	CHECK(f.busy == 1);
	if (refusal(setup_busy_enable, 2, 0, PIANO_FLUSH_BUSY, &f)) {
		return 1;
	}
	CHECK(f.busy == 2);
	/* the layout: another version, too few TCSes, no commands, a sleep / wake TCS in AMC mode */
	if (refusal(setup_version, 1, 0, PIANO_FLUSH_LAYOUT, &f) || refusal(setup_ntcs, 1, 0, PIANO_FLUSH_LAYOUT, &f) ||
	    refusal(setup_ncmd, 1, 0, PIANO_FLUSH_LAYOUT, &f) || refusal(setup_amc, 2, 0, PIANO_FLUSH_LAYOUT, &f)) {
		return 1;
	}
	CHECK(f.amc == (1u << 5));
	/* the hardware solver */
	if (refusal(setup_solver, 1, 0, PIANO_FLUSH_SOLVER, &f)) {
		return 1;
	}
	/* a set armed by someone else: refused in mode 1 */
	if (refusal(setup_foreign, 1, 0, PIANO_FLUSH_FOREIGN, &f)) {
		return 1;
	}
	CHECK(f.foreign == (1u << 4) && f.found[4] == 7);
	/* more entries than a set holds (4 commands a TCS here: 8) */
	if (refusal(setup_small, 1, 9, PIANO_FLUSH_FULL, &f)) {
		return 1;
	}
	(void)setup_none;

	/* mode 2 replaces a set found armed: it is disarmed, then written */
	struct model m;
	model_init(&m);
	setup_foreign(&m);
	m.word[piano_tcs_cmd_reg(4, PIANO_TCS_CMD_ADDR, 0) / 4] = 0x30080;
	struct piano_rsc_io io = model_io(&m);
	struct piano_rpmh_table t;
	memset(&t, 0, sizeof(t));
	memset(&f, 0, sizeof(f));
	CHECK(piano_rpmh_flush(&io, &t, 2, &f) == PIANO_FLUSH_OK);
	CHECK(f.foreign == (1u << 4) && f.found[4] == 7 && f.wrote && sets_disarmed(&m));
	char line[240];
	piano_rpmh_flush_describe(&f, line, sizeof(line));
	CHECK(strstr(line, "a set found armed was replaced") != NULL);

	/* 8 entries fit 4 commands a TCS: the second TCS takes entries 4..7 */
	model_init(&m);
	setup_small(&m);
	io = model_io(&m);
	memset(&t, 0, sizeof(t));
	for (uint32_t i = 0; i < 8; i++) {
		CHECK(piano_rpmh_vote_request(&t, true, PIANO_WINDOW_OPEN, "gpu", 0x50000 + 4 * (i + 1), 0, 1) == PIANO_VOTE_TAKEN);
	}
	memset(&f, 0, sizeof(f));
	CHECK(piano_rpmh_flush(&io, &t, 1, &f) == PIANO_FLUSH_OK);
	CHECK(model_get(&m, piano_tcs_reg(3, PIANO_TCS_CMD_ENABLE)) == 0xf && model_get(&m, piano_tcs_reg(4, PIANO_TCS_CMD_ENABLE)) == 0xf);
	CHECK(model_get(&m, piano_tcs_cmd_reg(4, PIANO_TCS_CMD_ADDR, 0)) == 0x50000 + 4 * 5);
	return 0;
}

static int
test_write_failures(void)
{
	/* a register that does not read back: at every write position of a 3-entry flush the result is "write", both sets end
	 * disarmed (unless the stuck register is a CMD_ENABLE itself, which then still reads what it read before), and the level
	 * is cl5 */
	struct model probe;
	model_init(&probe);
	struct piano_rsc_io io = model_io(&probe);
	struct piano_rpmh_table t;
	memset(&t, 0, sizeof(t));
	for (uint32_t i = 0; i < 3; i++) {
		CHECK(piano_rpmh_vote_request(&t, true, PIANO_WINDOW_OPEN, "gpu", 0x50000 + 4 * (i + 1), 0x10 + i, 0x20 + i) ==
		    PIANO_VOTE_TAKEN);
	}
	struct piano_rpmh_flush f;
	memset(&f, 0, sizeof(f));
	CHECK(piano_rpmh_flush(&io, &t, 1, &f) == PIANO_FLUSH_OK);
	const uint32_t total = probe.logged;
	CHECK(total == 4 + 3 * 6 + 2);
	for (uint32_t at = 0; at < total; at++) {
		struct model m;
		model_init(&m);
		m.stuck = probe.log[at];
		io = model_io(&m);
		memset(&f, 0, sizeof(f));
		const bool enable = (m.stuck - PIANO_RSC_TCS_BASE) % PIANO_RSC_TCS_STRIDE == PIANO_TCS_CMD_ENABLE;
		const int r = piano_rpmh_flush(&io, &t, 1, &f);
		if (enable && at < 4) {
			/* a CMD_ENABLE that is 0 and cannot be written: the disarm's write of 0 reads back, the failure shows when the
			 * set is armed; one that is not used by 3 entries (the second TCS of a set) never fails */
			const bool second = m.stuck == piano_tcs_reg(4, PIANO_TCS_CMD_ENABLE) || m.stuck == piano_tcs_reg(6, PIANO_TCS_CMD_ENABLE);
			CHECK(r == (second ? PIANO_FLUSH_OK : PIANO_FLUSH_WRITE));
			if (second) {
				continue;
			}
		} else {
			CHECK(r == PIANO_FLUSH_WRITE);
		}
		CHECK(f.reason == PIANO_FLUSH_WRITE && f.wrote && f.bad_reg == m.stuck && f.votes == 0);
		CHECK(sets_disarmed(&m));
		CHECK(m.pauses >= PIANO_RSC_SYNC_TRIES);
		CHECK(piano_rpmh_loop_level(3, 1, f.reason) == 2);
		char line[240];
		piano_rpmh_flush_describe(&f, line, sizeof(line));
		CHECK(strstr(line, "write: +") == line && strstr(line, "both sets disarmed") != NULL);
	}

	/* a set armed by someone else that cannot be disarmed (mode 2): "write", and the disarm reports failure, which the
	 * kernel turns into "no further flush this boot" */
	struct model m;
	model_init(&m);
	setup_foreign(&m);
	m.stuck = piano_tcs_reg(4, PIANO_TCS_CMD_ENABLE);
	io = model_io(&m);
	memset(&t, 0, sizeof(t));
	memset(&f, 0, sizeof(f));
	CHECK(piano_rpmh_flush(&io, &t, 2, &f) == PIANO_FLUSH_WRITE);
	CHECK(f.wrote && f.bad_reg == m.stuck && f.bad_seen == 7 && f.bad_want == 0);
	struct piano_rpmh_flush d;
	memset(&d, 0, sizeof(d));
	CHECK(!piano_rpmh_sets_disarm(&io, &d) && d.bad_reg == m.stuck && d.writes == 4);
	struct piano_rpmh_gate g = gate_ok;
	g.stale = true;
	CHECK(piano_rpmh_gate(&g) == PIANO_FLUSH_STALE);
	return 0;
}

static int
test_dumps(void)
{
	struct model m;
	model_init(&m);
	/* what a boot chain might have left: a command in the first sleep TCS, armed; an ACTIVE TCS with an old, unarmed command */
	m.word[piano_tcs_reg(3, PIANO_TCS_CMD_ENABLE) / 4] = 1;
	m.word[piano_tcs_cmd_reg(3, PIANO_TCS_CMD_MSGID, 0) / 4] = 0x10008;
	m.word[piano_tcs_cmd_reg(3, PIANO_TCS_CMD_ADDR, 0) / 4] = 0x30080;
	m.word[piano_tcs_cmd_reg(3, PIANO_TCS_CMD_DATA, 0) / 4] = 0x30;
	m.word[piano_tcs_cmd_reg(1, PIANO_TCS_CMD_MSGID, 1) / 4] = 0x10108;
	m.word[piano_tcs_cmd_reg(1, PIANO_TCS_CMD_ADDR, 1) / 4] = 0x30040;
	m.word[piano_tcs_cmd_reg(1, PIANO_TCS_CMD_DATA, 1) / 4] = 4;
	m.word[piano_tcs_cmd_reg(1, PIANO_TCS_CMD_STATUS, 1) / 4] = 0x10101;
	struct piano_rsc_io io = model_io(&m);
	char buf[8192];
	size_t n = piano_rsc_dump(&io, buf, sizeof(buf));
	CHECK(n == strlen(buf) && n < sizeof(buf) - 1 && m.writes == 0);
	CHECK(strstr(buf, "drv2 id 0x30800 (version 3.8), solver config 0x4010100 (hardware solver off), config 0x80008082: 8 TCSes, "
	    "16 commands each; irq enable 0x1, status 0; layout ok\n") == buf);
	CHECK(strstr(buf, "tcs0 active: status 0x1, control 0, wait 0, enable 0 (idle)\n") != NULL);
	CHECK(strstr(buf, "tcs1 active: status 0x1, control 0, wait 0x3, enable 0 (idle)\n") != NULL);
	CHECK(strstr(buf, "  tcs1 cmd1 msgid 0x10108 addr 0x30040 data 0x4 status 0x10101\n") != NULL);
	CHECK(strstr(buf, "tcs3 sleep: status 0x1, control 0, wait 0, enable 0x1 (armed)\n") != NULL);
	CHECK(strstr(buf, "  tcs3 cmd0 armed msgid 0x10008 addr 0x30080 data 0x30 status 0\n") != NULL);
	CHECK(strstr(buf, "tcs4 sleep: status 0x1, control 0, wait 0, enable 0\n") != NULL);
	CHECK(strstr(buf, "tcs6 wake: ") != NULL && strstr(buf, "tcs7 fast-path: ") != NULL && strstr(buf, "tcs8") == NULL);
	/* a short buffer: cut, terminated, the length returned is what is there */
	char small[100];
	n = piano_rsc_dump(&io, small, sizeof(small));
	CHECK(n == sizeof(small) - 1 && strlen(small) == n);
	/* another version: the configuration line only */
	m.word[PIANO_RSC_ID / 4] = 0x20700;
	n = piano_rsc_dump(&io, buf, sizeof(buf));
	CHECK(strstr(buf, "layout NOT the expected one\n") != NULL && strstr(buf, "tcs0") == NULL && n == strlen(buf));

	struct piano_rpmh_table t;
	memset(&t, 0, sizeof(t));
	piano_rpmh_table_reset(&t, 7);
	n = piano_rpmh_table_dump(&t, buf, sizeof(buf));
	CHECK(strcmp(buf, "sleep votes: 0 for suspend 7 (requests this boot: 0 taken, 0 refused)\n") == 0 && n == strlen(buf));
	CHECK(piano_rpmh_vote_request(&t, true, PIANO_WINDOW_OPEN, "PianoA830", 0x50010, 0x40000000u, 0x60004005u) == PIANO_VOTE_TAKEN);
	n = piano_rpmh_table_dump(&t, buf, sizeof(buf));
	CHECK(strstr(buf, "sleep votes: 1 for suspend 7 (requests this boot: 1 taken, 0 refused)\n") == buf);
	CHECK(strstr(buf, "  vote0 PianoA830 addr 0x50010 sleep 0x40000000 wake 0x60004005\n") != NULL && n == strlen(buf));

	struct piano_rpmh_flush f;
	memset(&f, 0, sizeof(f));
	model_init(&m);
	piano_rpmh_table_reset(&t, 8);
	CHECK(piano_rpmh_flush_check(&io, &t, 1, &f) == PIANO_FLUSH_OK);
	piano_rpmh_flush_describe(&f, buf, sizeof(buf));
	CHECK(strcmp(buf, "flushed: 0 votes in sleep TCS 3-4 and wake TCS 5-6 (DRV2 3.8, 8 TCSes, 16 commands each; checked only, "
	    "nothing written)") == 0);
	memset(&f, 0, sizeof(f));
	CHECK(piano_rpmh_flush(&io, &t, 1, &f) == PIANO_FLUSH_OK);
	piano_rpmh_flush_describe(&f, buf, sizeof(buf));
	CHECK(strcmp(buf, "flushed: 0 votes in sleep TCS 3-4 and wake TCS 5-6 (DRV2 3.8, 8 TCSes, 16 commands each)") == 0);
	memset(&f, 0, sizeof(f));
	f.reason = PIANO_FLUSH_ISLAND;
	piano_rpmh_flush_describe(&f, buf, sizeof(buf));
	CHECK(strcmp(buf, "island-not-reserved") == 0);
	return 0;
}

int
main(void)
{
	if (test_layout_offsets() || test_table() || test_gate() || test_cluster_wakers() || test_flush_empty() || test_flush_votes() || test_refusals() ||
	    test_write_failures() || test_dumps()) {
		return 1;
	}
	printf("test_piano_rpmh_sleep_policy: %d checks OK\n", checks);
	return 0;
}
