// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of k27 0061/0062's piano_pm_policy.h (the decisions piano_pm.c takes without hardware): the idle state choice with
// its domains and latency holds, the PSCI and LLCC verdicts, the wake sources, the Type-C address, the wake calendar, and the
// stray interrupt of a suspend (masked at the distributor, enabled again once).
// tooling/k27/test-piano-pm.sh builds and runs it and checks that the patch carries this header byte for byte.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "piano_pm_policy.h"

static int failures;

#define CHECK(cond, ...) do { if (!(cond)) { failures++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); \
	printf("\n"); } } while (0)

/* Times in microseconds here: residency[l] = the table's min-residency. */
static uint64_t res_e[PIANO_PM_LEVELS], res_p[PIANO_PM_LEVELS];
static uint8_t none_disabled[PIANO_PM_LEVELS];

static struct piano_pm_pick
pick(const struct piano_pm_state *table, const uint64_t *res, int max, uint64_t idle_us)
{
	struct piano_pm_pick p;
	memset(&p, 0, sizeof(p));
	p.table = table;
	p.residency = res;
	p.disabled = none_disabled;
	p.max = max;
	p.now = 1000000;
	p.until = p.now + idle_us;
	p.latency_us = UINT32_MAX;
	p.cluster_mask = 0x3f;          /* cores 0-5 */
	p.all_mask = 0xff;
	p.idle = 0x01;                  /* only this CPU (cpu0) */
	p.cluster_until = p.all_until = p.until;
	p.ss3_ok = true;
	return p;
}

static void
test_cpu_state(void)
{
	struct piano_pm_pick p = pick(piano_pm_states_e, res_e, 1, 559);
	CHECK(piano_pm_pick_cpu(&p) == 0, "559 us < ret's 560 us min-residency: WFI");
	p = pick(piano_pm_states_e, res_e, 1, 560);
	CHECK(piano_pm_pick_cpu(&p) == 1, "560 us: ret");
	p = pick(piano_pm_states_p, res_p, 1, 600);
	CHECK(piano_pm_pick_cpu(&p) == 0, "a P core needs 686 us");
	p = pick(piano_pm_states_e, res_e, 0, 100000);
	CHECK(piano_pm_pick_cpu(&p) == 0, "level 0: always WFI");
	p = pick(piano_pm_states_e, res_e, 3, 100000);
	p.latency_us = 100;
	CHECK(piano_pm_pick_cpu(&p) == 0, "a 100 us hold excludes ret (129 us exit)");
	p.latency_us = 129;
	CHECK(piano_pm_pick_cpu(&p) == 1, "a 129 us hold allows ret");
	uint8_t disabled[PIANO_PM_LEVELS] = { 0, 1, 0, 0 };
	p = pick(piano_pm_states_e, res_e, 3, 100000);
	p.disabled = disabled;
	CHECK(piano_pm_pick_cpu(&p) == 0, "ret disabled: WFI");
	p = pick(piano_pm_states_e, res_e, 1, 100000);
	p.until = p.now - 1;
	CHECK(piano_pm_pick_cpu(&p) == 0, "a deadline already past: WFI");
	p.until = UINT64_MAX;
	CHECK(piano_pm_pick_cpu(&p) == 1, "no deadline at all: ret");
}

static void
test_domains(void)
{
	uint32_t param = 0;
	struct piano_pm_pick p = pick(piano_pm_states_e, res_e, 3, 100000);
	CHECK(piano_pm_pick_domain(&p, &param) == 1 && param == 0x4, "cluster not complete: ret (0x4), got param %#x", param);
	p.idle = 0x3f;
	CHECK(piano_pm_pick_domain(&p, &param) == 2 && param == 0x01000054, "cluster 0 complete: cl5, got %#x", param);
	p.idle = 0xff;
	CHECK(piano_pm_pick_domain(&p, &param) == 3 && param == 0x0200c354, "all CPUs idle: ss3, got %#x", param);
	p.ss3_ok = false;
	CHECK(piano_pm_pick_domain(&p, &param) == 2 && param == 0x01000054, "LLCC island not reserved: cl5 at most");
	p.ss3_ok = true;
	p.max = 2;
	CHECK(piano_pm_pick_domain(&p, &param) == 2, "level 2: cl5 at most");
	p.max = 3;
	p.latency_us = 2000;
	CHECK(piano_pm_pick_domain(&p, &param) == 2, "PianoTouch's 2000 us hold: cl5 (1983 us exit) but not ss3 (4400 us)");
	p.latency_us = 1500;
	CHECK(piano_pm_pick_domain(&p, &param) == 1 && param == 0x4, "a 1500 us hold: ret only");
	p.latency_us = UINT32_MAX;
	p.cluster_until = p.now + 9000;
	CHECK(piano_pm_pick_domain(&p, &param) == 1, "a cluster CPU due in 9 ms < cl5's 9144 us: ret");
	p.cluster_until = p.now + 9144;
	p.all_until = p.now + 10000;
	CHECK(piano_pm_pick_domain(&p, &param) == 2, "the system due in 10 ms < ss3's 10150 us: cl5");
	/* cluster 1 (the P cores 6-7) completing while cluster 0 is busy */
	p = pick(piano_pm_states_p, res_p, 3, 100000);
	p.cluster_mask = 0xc0;
	p.idle = 0xc0;
	CHECK(piano_pm_pick_domain(&p, &param) == 2 && param == 0x01000054, "cluster 1 complete, cluster 0 busy: cl5");
	uint8_t disabled[PIANO_PM_LEVELS] = { 0, 0, 1, 0 };
	p.disabled = disabled;
	p.idle = 0xff;
	CHECK(piano_pm_pick_domain(&p, &param) == 1, "cl5 disabled: no domain state at all");
}

static void
test_verdicts(void)
{
	CHECK(piano_pm_osi_supported(3), "FEATURES 3: OSI");
	CHECK(!piano_pm_osi_supported(2), "FEATURES 2: extended StateID only");
	CHECK(!piano_pm_osi_supported(-1), "NOT_SUPPORTED");
	CHECK(piano_pm_llcc_island_ok(0x7fffffff, 0), "the downstream table");
	CHECK(!piano_pm_llcc_island_ok(0, 0x7fffffff), "the upstream table: bonus ways only");
	CHECK(!piano_pm_llcc_island_ok(0x7fffffff, 0x1), "reserved and bonus");
	for (int l = 1; l < PIANO_PM_LEVELS; l++) {
		CHECK((piano_pm_states_e[l].param & PIANO_PM_POWER_DOWN) == 0 && (piano_pm_states_p[l].param & PIANO_PM_POWER_DOWN) == 0,
		    "level %d is a retention state", l);
		CHECK(piano_pm_states_e[l].exit_us + piano_pm_states_e[l].entry_us <= piano_pm_states_e[l].residency_us,
		    "level %d: entry + exit within its min-residency", l);
	}
}

static void
test_wake(void)
{
	struct piano_pm_wake b;
	/* power key up at entry: a press wakes */
	piano_pm_wake_arm(&b, PIANO_SRC_POWER, true, true, 0x00, true, 1, true, 0, false, 0);
	CHECK(b.src == PIANO_SRC_POWER, "power key armed, got %#x", b.src);
	CHECK(piano_pm_wake_check(&b, true, 0x00, 0, 0, false, 0) == 0, "nothing pressed");
	CHECK(piano_pm_wake_check(&b, false, 0x80, 0, 0, false, 0) == 0, "an unreadable sample is no press");
	CHECK(piano_pm_wake_check(&b, true, 0x80, 0, 0, false, 0) == PIANO_PM_WAKE_POWER_KEY, "press");
	/* held at entry (the press that asked for sleep): only a new press wakes */
	piano_pm_wake_arm(&b, PIANO_SRC_POWER, true, true, 0x80, true, 1, true, 0, false, 0);
	CHECK(piano_pm_wake_check(&b, true, 0x80, 0, 0, false, 0) == 0, "still held");
	CHECK(piano_pm_wake_check(&b, true, 0x00, 0, 0, false, 0) == 0, "released");
	CHECK(piano_pm_wake_check(&b, true, 0x80, 0, 0, false, 0) == PIANO_PM_WAKE_POWER_KEY, "pressed again");
	/* no PON APID: power and volume-down disarmed */
	piano_pm_wake_arm(&b, PIANO_SRC_POWER | PIANO_SRC_VOLUME_DOWN, false, false, 0, true, 1, true, 0, false, 0);
	CHECK(b.src == 0, "no PON: nothing armed, got %#x", b.src);
	/* A mapped observer with a transient baseline read failure stays eligible. */
	piano_pm_wake_arm(&b, PIANO_SRC_POWER | PIANO_SRC_VOLUME_DOWN, true, false, 0, true, 1, true, 0, false, 0);
	CHECK(!b.pon_known && b.src == (PIANO_SRC_POWER | PIANO_SRC_VOLUME_DOWN), "PON retries");
	CHECK(piano_pm_wake_check(&b, false, 0, 0, 0, false, 0) == 0 && !b.pon_known, "failure cannot prime PON");
	CHECK(piano_pm_wake_check(&b, true, 0xc0, 0, 0, false, 0) == 0 && b.pon_known, "first good sample is baseline");
	CHECK(piano_pm_wake_check(&b, true, 0xc0, 0, 0, false, 0) == 0, "both still held");
	CHECK(piano_pm_wake_check(&b, true, 0, 0, 0, false, 0) == 0, "release");
	CHECK(piano_pm_wake_check(&b, true, 0x80, 0, 0, false, 0) == PIANO_PM_WAKE_POWER_KEY, "fresh press wakes");
	/* volume-down only when asked for */
	piano_pm_wake_arm(&b, PIANO_SRC_POWER, true, true, 0, true, 1, true, 0, false, 0);
	CHECK(piano_pm_wake_check(&b, true, 0x40, 0, 0, false, 0) == 0, "volume-down not armed");
	piano_pm_wake_arm(&b, PIANO_SRC_POWER | PIANO_SRC_VOLUME_DOWN, true, true, 0, true, 1, true, 0, false, 0);
	CHECK(piano_pm_wake_check(&b, true, 0x40, 0, 0, false, 0) == PIANO_PM_WAKE_VOLUME_DOWN, "volume-down");
	/* the cover: armed only when closed at entry (hall low), wakes after two open readings */
	piano_pm_wake_arm(&b, PIANO_SRC_LID, true, true, 0, true, 1, true, 0, false, 0);
	CHECK(!(b.src & PIANO_SRC_LID), "cover open at entry: no cover wake");
	piano_pm_wake_arm(&b, PIANO_SRC_LID, true, true, 0, true, 0, true, 0, false, 0);
	CHECK(b.src & PIANO_SRC_LID, "cover closed at entry: armed");
	CHECK(piano_pm_wake_check(&b, true, 0, 1, 0, false, 0) == 0, "one open reading");
	CHECK(piano_pm_wake_check(&b, true, 0, 0, 0, false, 0) == 0, "closed again (a glitch)");
	CHECK(piano_pm_wake_check(&b, true, 0, 1, 0, false, 0) == 0, "open once more");
	CHECK(piano_pm_wake_check(&b, true, 0, 1, 0, false, 0) == PIANO_PM_WAKE_LID, "open twice in a row: wake");
	piano_pm_wake_arm(&b, PIANO_SRC_LID, true, true, 0, false, 0, true, 0, false, 0);
	CHECK(!(b.src & PIANO_SRC_LID), "no hall reading: no cover wake");
	/* the keyboard's status line: cover open, raw status armed by its owner */
	piano_pm_wake_arm(&b, PIANO_SRC_KEYBOARD, true, true, 0, true, 1, true, PIANO_TLMM_RAW_STATUS | 0x8, false, 0);
	CHECK(b.src & PIANO_SRC_KEYBOARD, "keyboard armed");
	CHECK(piano_pm_wake_check(&b, true, 0, 0, 0, false, 0) == 0, "no edge");
	CHECK(piano_pm_wake_check(&b, true, 0, 0, 1, false, 0) == PIANO_PM_WAKE_KEYBOARD, "a latched rising edge");
	piano_pm_wake_arm(&b, PIANO_SRC_KEYBOARD, true, true, 0, true, 0, true, PIANO_TLMM_RAW_STATUS, false, 0);
	CHECK(!(b.src & PIANO_SRC_KEYBOARD), "cover closed: no keyboard wake");
	piano_pm_wake_arm(&b, PIANO_SRC_KEYBOARD, true, true, 0, true, 1, true, 0, false, 0);
	CHECK(!(b.src & PIANO_SRC_KEYBOARD), "no raw status configured: no keyboard wake");
	piano_pm_wake_arm(&b, PIANO_SRC_KEYBOARD, true, true, 0, true, 1, true, PIANO_TLMM_RAW_STATUS, false, 0);
	CHECK(piano_pm_wake_check(&b, true, 0, 0, 1, false, 0) == PIANO_PM_WAKE_KEYBOARD, "an edge between arm and freeze wakes");
	/* USB-C: any change of the attach bit */
	piano_pm_wake_arm(&b, PIANO_SRC_USB, true, true, 0, true, 1, true, 0, true, 0x01);
	CHECK(b.src & PIANO_SRC_USB, "usb armed");
	CHECK(piano_pm_wake_check(&b, true, 0, 0, 0, true, 0x03) == 0, "still attached (CC bit changes nothing)");
	CHECK(piano_pm_wake_check(&b, true, 0, 0, 0, false, 0x00) == 0, "an unreadable sample is no change");
	CHECK(piano_pm_wake_check(&b, true, 0, 0, 0, true, 0x00) == PIANO_PM_WAKE_USB, "detached");
	piano_pm_wake_arm(&b, PIANO_SRC_USB, true, true, 0, true, 1, true, 0, false, 0);
	CHECK(!(b.src & PIANO_SRC_USB), "no Type-C reading: not armed");
}

static void
test_typec_and_calendar(void)
{
	CHECK(piano_pm_charger_kind(0x02, 0x7f) && piano_pm_charger_kind(0x02, 0xa8) && piano_pm_charger_kind(0x02, 0xba), "kinds");
	CHECK(!piano_pm_charger_kind(0x02, 0x10) && !piano_pm_charger_kind(0x51, 0x7f), "not chargers");
	CHECK(piano_pm_typec_address(0x2600, 0x7f) == 0x2c00, "Type-C 0x600 above, got %#x", piano_pm_typec_address(0x2600, 0x7f));
	CHECK(piano_pm_typec_address(0x2600, 0xba) == 0x2f00, "SUBTYPE 0xba: 0x900 above, got %#x",
	    piano_pm_typec_address(0x2600, 0xba));
	unsigned long s;
	unsigned int us;
	piano_pm_add_slept(1000, 999999, 1000, &s, &us);
	CHECK(s == 1001 && us == 0, "a microsecond carries into the seconds: %lu.%06u", s, us);
	piano_pm_add_slept(1800000000UL, 250000, 3723500000000ULL, &s, &us);
	CHECK(s == 1800003723UL && us == 750000, "an hour, two minutes, 3.5 s: %lu.%06u", s, us);
	piano_pm_add_slept(5, 600000, 1600000000ULL, &s, &us);
	CHECK(s == 7 && us == 200000, "1.6 s onto .6: %lu.%06u", s, us);
}

/* ---- a peripheral interrupt pending in the suspend (0062's mask) ---- */

#define FAKE_VTIMER   27       /* the loop's poll clock */
#define FAKE_NONE     1023     /* nothing was pending */
#define FAKE_REASON_TIMER 6   /* piano_pm.h's PIANO_WAKE_TIMER */
#define FAKE_REASON_IRQ 7     /* piano_pm.h's PIANO_WAKE_IRQ: the loop's PIANO_PM_IRQ_WAKE and PIANO_PM_IRQ_LOST */

/* The distributor on the host: GICD_ISENABLER1..31 as bits, every write counted per INTID. STUCK: a write changes nothing.
 * DEAF: the distributor does not answer at all. */
struct fake_gic {
	uint32_t enabled[PIANO_IRQ_WORDS];
	uint32_t clears[1024], sets[1024];
	uint32_t writes;
	bool stuck, deaf;
};

/* GICD_ICENABLER and its read-back, as the kernel's callback answers. */
static bool
fake_mask(uint32_t id, void *ctx)
{
	struct fake_gic *g = ctx;
	const uint32_t w = (id - PIANO_INTID_SPI_FIRST) / 32, bit = 1u << (id % 32);
	g->writes++;
	if (!g->deaf && !g->stuck) {
		g->enabled[w] &= ~bit;
	}
	g->clears[id]++;
	return !g->deaf && (g->enabled[w] & bit) == 0;
}

/* GICD_ISENABLER<word + 1> and its read-back, as the kernel's callback answers. */
static bool
fake_enable(unsigned word, uint32_t bits, void *ctx)
{
	struct fake_gic *g = ctx;
	g->writes++;
	if (!g->deaf && !g->stuck) {
		g->enabled[word] |= bits;
	}
	for (uint32_t b = 0; b < 32; b++) {
		if ((bits & (1u << b)) != 0) {
			g->sets[PIANO_INTID_SPI_FIRST + 32 * word + b]++;
		}
	}
	return !g->deaf && (g->enabled[word] & bits) == bits;
}

/* piano_s2idle_loop on scripted readings: what piano_take_pending answered after each idle period and what the armed sources
 * read before it. The loop's own cases (the poll clock, an IPI, nothing) are passed over as the kernel counts them; a wake
 * reason returns at once. The restore after the loop is the caller's, as in piano_s2idle_enter before the parked CPUs go. */
struct fake_run {
	const uint32_t *pending;
	const uint8_t *pon;          /* PON INT_RT_STS at each poll (0x80: the power key down) */
	const uint32_t *hall;        /* gpio80 at each poll (1: the cover open) */
	int n;
};

static int
fake_loop(const struct fake_run *r, uint32_t sources, struct piano_pm_irq_mask *m, const struct piano_pm_irq_allow *a,
    struct fake_gic *g, uint32_t *last_irq)
{
	struct piano_pm_wake b;
	piano_pm_wake_arm(&b, sources, true, true, 0, true, 0, true, 0, false, 0);
	piano_pm_irq_mask_reset(m);
	for (int i = 0; i < r->n; i++) {
		const int wake = piano_pm_wake_check(&b, true, r->pon[i], r->hall ? r->hall[i] : 0, 0, false, 0);
		if (wake != 0) {
			return wake;
		}
		const uint32_t id = r->pending[i];
		if (id == FAKE_VTIMER || id >= 1020 || id < 16 || (id >= PIANO_INTID_IPI_FIRST && id <= PIANO_INTID_IPI_LAST)) {
			continue;
		}
		if (piano_pm_irq_take(m, a, id, fake_mask, g) != PIANO_PM_IRQ_KEPT) {
			*last_irq = id;
			return FAKE_REASON_IRQ;
		}
	}
	return FAKE_REASON_TIMER;   /* piano-sleep-max ran out */
}

static struct fake_gic
gic_with_every_line_enabled(void)
{
	struct fake_gic g;
	memset(&g, 0, sizeof(g));
	memset(g.enabled, 0xff, sizeof(g.enabled));
	return g;
}

static uint32_t
sum(const uint32_t *v, unsigned n)
{
	uint32_t s = 0;
	for (unsigned i = 0; i < n; i++) {
		s += v[i];
	}
	return s;
}

static void
test_stray_irq(void)
{
	struct piano_pm_irq_allow none, some;
	CHECK(piano_pm_irq_allow_parse(&none, NULL) == 0 && none.n == 0, "no piano-sleep-wake-irq: no interrupt wakes");
	struct piano_pm_irq_mask m;
	uint32_t last_irq = 0;

	/* Adreno's CX host line, pending at the first entry ("woke after 0.006 s by interrupt 112", pad2, 2026-12-06): masked */
	struct fake_gic g = gic_with_every_line_enabled();
	const uint32_t stray[] = { 112, FAKE_VTIMER, FAKE_VTIMER, FAKE_VTIMER };
	const uint8_t up[] = { 0, 0, 0, 0, 0, 0 };
	struct fake_run r = { stray, up, NULL, 4 };
	r.hall = NULL;
	int reason = fake_loop(&r, PIANO_SRC_POWER, &m, &none, &g, &last_irq);
	CHECK(reason == FAKE_REASON_TIMER && last_irq == 0, "a stray 112 no longer ends the suspend: the timer wakes (reason %d, irq %u)",
	    reason, last_irq);
	CHECK(g.clears[112] == 1 && m.count == 1 && piano_pm_irq_masked(&m, 112), "112 disabled at the distributor once and remembered");
	CHECK((g.enabled[2] & (1u << 16)) == 0, "the line stays disabled while the suspend lasts");
	CHECK(g.writes == 1, "one register write so far, got %u", g.writes);
	CHECK(piano_pm_irq_restore(&m, fake_enable, &g) == 0, "every masked line enabled again");
	CHECK(g.sets[112] == 1 && (g.enabled[2] & (1u << 16)) != 0, "112 enabled again before the parked CPUs are released, once");
	CHECK(m.count == 0 && g.writes == 2, "one ISENABLER write for the one line, got %u writes", g.writes);
	g.writes = 0;
	CHECK(piano_pm_irq_restore(&m, fake_enable, &g) == 0 && g.writes == 0 && g.sets[112] == 1, "a second restore writes nothing: "
	    "the set is used up (re-enabled exactly once)");

	/* on the allow-list, the same line is the wake (the course before the mask) */
	CHECK(piano_pm_irq_allow_parse(&some, "112") == 1, "piano-sleep-wake-irq=112");
	g = gic_with_every_line_enabled();
	r.pending = (const uint32_t[]){ 112, FAKE_VTIMER, FAKE_VTIMER };
	r.n = 3;
	reason = fake_loop(&r, PIANO_SRC_POWER, &m, &some, &g, &last_irq);
	CHECK(reason == FAKE_REASON_IRQ && last_irq == 112, "an allow-listed 112 is the wake (reason %d, irq %u)", reason, last_irq);
	CHECK(g.clears[112] == 0 && m.count == 0, "never masked");

	/* a wake line still wakes after a stray one: SPMI's keys (SPI 746) on the allow-list */
	CHECK(piano_pm_irq_allow_parse(&some, "778") == 1, "piano-sleep-wake-irq=778");
	g = gic_with_every_line_enabled();
	r.pending = (const uint32_t[]){ 112, FAKE_VTIMER, FAKE_NONE, 778 };
	r.n = 4;
	reason = fake_loop(&r, PIANO_SRC_POWER, &m, &some, &g, &last_irq);
	CHECK(reason == FAKE_REASON_IRQ && last_irq == 778, "the wake line ends the suspend (reason %d, irq %u)", reason, last_irq);
	CHECK(g.clears[112] == 1 && g.clears[778] == 0, "112 masked, 778 untouched");
	CHECK(piano_pm_irq_restore(&m, fake_enable, &g) == 0 && g.sets[112] == 1 && g.sets[778] == 0, "112 enabled again, 778 never touched");

	/* the polled wake sources still wake, past the stray lines */
	g = gic_with_every_line_enabled();
	r.pending = (const uint32_t[]){ 112, FAKE_VTIMER, FAKE_VTIMER };
	r.n = 3;
	r.pon = (const uint8_t[]){ 0, 0, 0x80 };
	reason = fake_loop(&r, PIANO_SRC_POWER, &m, &none, &g, &last_irq);
	CHECK(reason == PIANO_PM_WAKE_POWER_KEY, "the power key wakes after a stray line (reason %d)", reason);
	g = gic_with_every_line_enabled();
	r.pending = (const uint32_t[]){ 112, 261, FAKE_VTIMER, FAKE_VTIMER, FAKE_VTIMER };
	r.pon = up;
	r.hall = (const uint32_t[]){ 0, 0, 0, 1, 1 };
	r.n = 5;
	reason = fake_loop(&r, PIANO_SRC_LID, &m, &none, &g, &last_irq);
	CHECK(reason == PIANO_PM_WAKE_LID, "the cover opens after two stray lines (reason %d)", reason);
	CHECK(m.count == 2 && g.clears[112] == 1 && g.clears[261] == 1, "both masked once");
	CHECK(piano_pm_irq_restore(&m, fake_enable, &g) == 0 && g.sets[112] == 1 && g.sets[261] == 1, "both enabled again once");
	r.hall = NULL;

	/* what is never touched: the SGIs, the PPIs (the poll clock among them), the SPI-IPIs 1008-1015, the special INTIDs */
	g = gic_with_every_line_enabled();
	const uint32_t never[] = { 0, 1, 15, 16, 26, FAKE_VTIMER, 31, PIANO_INTID_IPI_FIRST, 1012, PIANO_INTID_IPI_LAST, 1020, 1021, 1023 };
	for (unsigned i = 0; i < sizeof(never) / sizeof(never[0]); i++) {
		CHECK(!piano_pm_irq_maskable(never[i]), "INTID %u is not maskable", never[i]);
		CHECK(piano_pm_irq_take(&m, &none, never[i], fake_mask, &g) == PIANO_PM_IRQ_WAKE && g.clears[never[i]] == 0,
		    "INTID %u pending is never masked: the wake", never[i]);
	}
	const uint32_t maskable[] = { 32, 33, 112, 261, 778, 1007, 1016, 1019 };
	for (unsigned i = 0; i < sizeof(maskable) / sizeof(maskable[0]); i++) {
		CHECK(piano_pm_irq_maskable(maskable[i]), "INTID %u is maskable", maskable[i]);
	}
	CHECK(m.count == 0 && g.writes == 0, "nothing written for the INTIDs that are never masked");

	/* a line already masked, found pending again (a write the distributor did not hold): tolerated twice, then the wake */
	g = gic_with_every_line_enabled();
	r.pending = (const uint32_t[]){ 112, 112, 112, FAKE_VTIMER };
	r.n = 4;
	reason = fake_loop(&r, PIANO_SRC_POWER, &m, &none, &g, &last_irq);
	CHECK(reason == FAKE_REASON_TIMER && g.clears[112] == 1 && m.count == 1, "pending twice more: still the suspend, masked once");
	g = gic_with_every_line_enabled();
	r.n = 4;
	r.pending = (const uint32_t[]){ 112, 112, 112, 112 };
	reason = fake_loop(&r, PIANO_SRC_POWER, &m, &none, &g, &last_irq);
	CHECK(reason == FAKE_REASON_IRQ && last_irq == 112, "pending a third time: the wake, not a loop that spins (reason %d)", reason);

	/* the distributor does not answer: the line cannot be quieted, the wake as before the mask, nothing to restore */
	g = gic_with_every_line_enabled();
	g.deaf = true;
	r.pending = (const uint32_t[]){ 112, FAKE_VTIMER };
	r.n = 2;
	reason = fake_loop(&r, PIANO_SRC_POWER, &m, &none, &g, &last_irq);
	CHECK(reason == FAKE_REASON_IRQ && last_irq == 112, "a mask that did not take: the wake (reason %d)", reason);
	CHECK(m.count == 0, "a line the distributor did not disable is not in the set");
	g.writes = 0;
	CHECK(piano_pm_irq_restore(&m, fake_enable, &g) == 0 && g.writes == 0, "nothing to enable again");

	/* a restore the distributor does not hold: said so, the set used up all the same */
	g = gic_with_every_line_enabled();
	r.pending = (const uint32_t[]){ 112, FAKE_VTIMER };
	r.n = 2;
	(void)fake_loop(&r, PIANO_SRC_POWER, &m, &none, &g, &last_irq);
	g.stuck = true;
	CHECK(piano_pm_irq_restore(&m, fake_enable, &g) == 1, "one line not enabled again");
	CHECK(g.sets[112] == 1 && m.count == 0, "the write went out once, the set is empty");
	g.writes = 0;
	CHECK(piano_pm_irq_restore(&m, fake_enable, &g) == 0 && g.writes == 0, "no second try from the same set");
	g = gic_with_every_line_enabled();
	r.pending = (const uint32_t[]){ 112, 120, 778 };
	r.n = 3;
	(void)fake_loop(&r, PIANO_SRC_POWER, &m, &none, &g, &last_irq);
	CHECK(m.count == 3, "112, 120 and 778 masked (two of them in one word)");
	g.stuck = true;
	CHECK(piano_pm_irq_restore(&m, fake_enable, &g) == 3, "the count is of lines, not of words");

	/* across the distributor's words: one write per word that has a masked line, each line once */
	g = gic_with_every_line_enabled();
	r.pending = (const uint32_t[]){ 32, 63, 64, 1019, FAKE_VTIMER };
	r.n = 5;
	reason = fake_loop(&r, PIANO_SRC_POWER, &m, &none, &g, &last_irq);
	CHECK(reason == FAKE_REASON_TIMER && m.count == 4, "four lines over four words");
	g.writes = 0;
	CHECK(piano_pm_irq_restore(&m, fake_enable, &g) == 0 && g.writes == 3, "words 0, 1 and 30 written: 32 and 63 share one, got %u writes",
	    g.writes);
	CHECK(g.sets[32] == 1 && g.sets[63] == 1 && g.sets[64] == 1 && g.sets[1019] == 1 && sum(g.sets, 1024) == 1 + 1 + 1 + 1,
	    "each enabled again exactly once, nothing else");

	/* the wake's line: the masked INTIDs in ascending order */
	uint32_t ids[PIANO_IRQ_LOG_MAX];
	g = gic_with_every_line_enabled();
	r.pending = (const uint32_t[]){ 1019, 112, 261, 112 };
	r.n = 4;
	(void)fake_loop(&r, PIANO_SRC_POWER, &m, &none, &g, &last_irq);
	CHECK(piano_pm_irq_list(&m, ids, PIANO_IRQ_LOG_MAX) == 3 && ids[0] == 112 && ids[1] == 261 && ids[2] == 1019,
	    "3 lines: 112, 261, 1019");
	CHECK(piano_pm_irq_list(&m, ids, 2) == 3 && ids[0] == 112 && ids[1] == 261, "2 named of 3");
	char line[96];
	(void)piano_pm_irq_list(&m, ids, PIANO_IRQ_LOG_MAX);
	piano_pm_irq_text(line, sizeof(line), ids, 1, 1);
	CHECK(!strcmp(line, "interrupt 112 masked for the sleep (1 line)"), "one line: '%s'", line);
	piano_pm_irq_text(line, sizeof(line), ids, 3, 3);
	CHECK(!strcmp(line, "interrupts 112, 261 and 1019 masked for the sleep (3 lines)"), "three lines: '%s'", line);
	piano_pm_irq_text(line, sizeof(line), ids, 2, 3);
	CHECK(!strcmp(line, "interrupts 112, 261 and 1 more masked for the sleep (3 lines)"), "one more than named: '%s'", line);
	ids[1] = 120;
	piano_pm_irq_text(line, sizeof(line), ids, 2, 2);
	CHECK(!strcmp(line, "interrupts 112 and 120 masked for the sleep (2 lines)"), "two lines: '%s'", line);
	char small[10];
	size_t n = piano_pm_irq_text(small, sizeof(small), ids, 2, 2);
	CHECK(n == sizeof(small) - 1 && strlen(small) == sizeof(small) - 1, "cut to the buffer: '%s'", small);
	CHECK(piano_pm_irq_text(small, 0, ids, 2, 2) == 0, "a zero-sized buffer is not touched");

	/* piano-sleep-wake-irq's list */
	struct piano_pm_irq_allow a;
	CHECK(piano_pm_irq_allow_parse(&a, "778") == 1 && a.id[0] == 778, "778");
	CHECK(piano_pm_irq_allow_parse(&a, "112,261,332") == 3 && a.id[1] == 261 && a.id[2] == 332, "three");
	CHECK(piano_pm_irq_allow_parse(&a, "112,112") == 1, "once");
	CHECK(piano_pm_irq_allow_parse(&a, "1008,1012,31,1020,1023,65536") == 0, "none of the INTIDs that are never masked");
	CHECK(piano_pm_irq_allow_parse(&a, "778,abc,261") == 1, "the first that is not an INTID ends the list");
	CHECK(piano_pm_irq_allow_parse(&a, "") == 0 && piano_pm_irq_allow_parse(&a, "12x") == 0 && piano_pm_irq_allow_parse(&a, " 778") == 0,
	    "nothing, not a number, a space");
	CHECK(piano_pm_irq_allow_parse(&a, "32,33,34,35,36,37,38,39,40,41") == PIANO_IRQ_ALLOW_MAX && a.id[7] == 39, "at most %u",
	    PIANO_IRQ_ALLOW_MAX);
	CHECK(piano_pm_irq_allow_parse(&a, "778,") == 1, "a trailing comma");
	CHECK(piano_pm_irq_wakes(&a, 778) && !piano_pm_irq_wakes(&a, 112), "the list answers");
	CHECK(piano_pm_irq_allow_parse(&a, "112x") == 0 && piano_pm_irq_allow_parse(&a, "112 261") == 0,
	    "a number that is not whole is no INTID");

	/* the set itself */
	piano_pm_irq_mask_reset(&m);
	CHECK(m.count == 0 && !piano_pm_irq_masked(&m, 32), "an empty set");
	piano_pm_irq_record(&m, 112);
	piano_pm_irq_record(&m, 112);
	CHECK(m.count == 1 && piano_pm_irq_masked(&m, 112) && !piano_pm_irq_masked(&m, 113) && !piano_pm_irq_masked(&m, 111),
	    "a line recorded twice is one, its neighbours are not in the set");
	CHECK(piano_pm_irq_list(&m, ids, PIANO_IRQ_LOG_MAX) == 1 && ids[0] == 112, "the one line of the set");
}

int
main(void)
{
	for (int l = 0; l < PIANO_PM_LEVELS; l++) {
		res_e[l] = piano_pm_states_e[l].residency_us;
		res_p[l] = piano_pm_states_p[l].residency_us;
	}
	test_cpu_state();
	test_domains();
	test_verdicts();
	test_wake();
	test_typec_and_calendar();
	test_stray_irq();
	if (failures) {
		printf("test_piano_pm_policy: %d failure(s)\n", failures);
		return 1;
	}
	printf("test_piano_pm_policy: all checks passed\n");
	return 0;
}
