/*
 * piano (k27 0061, 0062): the decisions of osfmk/arm64/piano_pm.c that touch no hardware, as plain inline C so that they are
 * host-tested (UniXNU-piano tooling/k27/piano-pm: this file byte for byte, and test_piano_pm_policy.c). No kernel headers.
 */
#ifndef PIANO_PM_POLICY_H
#define PIANO_PM_POLICY_H

#include <stdbool.h>
#include <stdint.h>

#define PIANO_PM_LEVELS         4   /* 0 WFI, 1 ret (CPU), 2 cl5 (cluster), 3 ss3 (CPU subsystem) */

struct piano_pm_state {
	const char *name;
	uint32_t    param;              /* PSCI power_state, extended StateID format */
	uint32_t    entry_us, exit_us, residency_us;
};

/* piano's states (its Linux DT, idle-states and domain-idle-states): cores 0-5 (E) and cores 6-7 (P). */
static const struct piano_pm_state piano_pm_states_e[PIANO_PM_LEVELS] = {
	{ "wfi", 0, 0, 0, 0 },
	{ "ret", 0x00000004, 93, 129, 560 },
	{ "cl5", 0x01000054, 2150, 1983, 9144 },
	{ "ss3", 0x0200c354, 2800, 4400, 10150 },
};
static const struct piano_pm_state piano_pm_states_p[PIANO_PM_LEVELS] = {
	{ "wfi", 0, 0, 0, 0 },
	{ "ret", 0x00000004, 172, 130, 686 },
	{ "cl5", 0x01000054, 2150, 1983, 9144 },
	{ "ss3", 0x0200c354, 2800, 4400, 10150 },
};

#define PIANO_PM_POWER_DOWN     (1u << 30)  /* StateType in the extended format */

/* The inputs of one idle choice; times in one unit (the caller's), RESIDENCY per level in it. */
struct piano_pm_pick {
	const struct piano_pm_state *table;
	const uint64_t *residency;
	const uint8_t *disabled;
	int      max;                   /* the deepest level allowed */
	uint64_t now, until;            /* now, and this CPU's next deadline */
	uint32_t latency_us;            /* the tightest exit-latency hold (UINT32_MAX: none) */
	uint32_t idle;                  /* the CPUs in a PSCI state, this one included */
	uint32_t cluster_mask, all_mask;
	uint64_t cluster_until, all_until;   /* the earliest deadline of the cluster's CPUs, of all CPUs (when they are all idle) */
	bool     ss3_ok;                /* the LLCC island is reserved (or overridden) */
};

static inline bool
piano_pm_fits(uint64_t now, uint64_t until, uint64_t residency)
{
	return until > now && until - now >= residency;
}

/* Whether the CPU state (level 1) is worth entering: 1, else 0 (WFI). */
static inline int
piano_pm_pick_cpu(const struct piano_pm_pick *p)
{
	return p->max >= 1 && !p->disabled[1] && piano_pm_fits(p->now, p->until, p->residency[1]) &&
	       p->table[1].exit_us <= p->latency_us ? 1 : 0;
}

/* With the CPU state chosen: the deepest domain level (1..3) and its param, as Linux's OSI domain idle sends it (the domain's
 * param in place of the CPU's): a cluster's only when this CPU completes it, the system's only when all CPUs are idle. */
static inline int
piano_pm_pick_domain(const struct piano_pm_pick *p, uint32_t *param)
{
	*param = p->table[1].param;
	if (p->max < 2 || (p->idle & p->cluster_mask) != p->cluster_mask || p->disabled[2] || p->table[2].exit_us > p->latency_us ||
	    !piano_pm_fits(p->now, p->cluster_until, p->residency[2])) {
		return 1;
	}
	*param = p->table[2].param;
	if (p->max < 3 || !p->ss3_ok || (p->idle & p->all_mask) != p->all_mask || p->disabled[3] ||
	    p->table[3].exit_us > p->latency_us || !piano_pm_fits(p->now, p->all_until, p->residency[3])) {
		return 2;
	}
	*param = p->table[3].param;
	return 3;
}

/* PSCI_FEATURES(CPU_SUSPEND): bit 1 extended StateID format, bit 0 OS-initiated mode. */
static inline bool
piano_pm_osi_supported(int64_t features)
{
	return features >= 0 && (features & 1) != 0;
}

/* The LLCC ISLAND1 slice (SCID 12) as CX collapse needs it: reserved ways 0x7fffffff, no bonus ways. */
static inline bool
piano_pm_llcc_island_ok(uint32_t reserved_ways, uint32_t bonus_ways)
{
	return reserved_ways == 0x7fffffffu && bonus_ways == 0;
}

/* ---- k27 0062: the wake sources ---- */

#define PIANO_SRC_POWER         0x01
#define PIANO_SRC_LID           0x02
#define PIANO_SRC_USB           0x04
#define PIANO_SRC_VOLUME_DOWN   0x08
#define PIANO_SRC_KEYBOARD      0x10

#define PIANO_PON_KPDPWR        0x80    /* PMK8550 PON INT_RT_STS: the power key */
#define PIANO_PON_RESIN         0x40    /* volume-down */
#define PIANO_TLMM_RAW_STATUS   0x10    /* INTR_CFG: edges latched into INTR_STATUS */

/* What each source read before the suspend. */
struct piano_pm_wake {
	uint32_t src;                   /* the sources armed */
	bool     pon_known, power_down, volume_down, usb_attached;
	uint32_t open_samples;
};

/* Arm the wanted sources from their first readings (an *_ok false: that source did not read). The cover wakes by opening only
 * (armed when it reads closed: the hall line low); the keyboard's status line only with the cover open and its owner latching
 * rising edges (raw status), after clearing the previous epoch's latch; USB on any attach change. */
static inline void
piano_pm_wake_arm(struct piano_pm_wake *b, uint32_t wanted, bool pon_present, bool pon_ok, uint8_t pon, bool hall_ok, uint32_t hall_io,
    bool kbd_ok, uint32_t kbd_cfg, bool usb_ok, uint8_t typec_misc)
{
	b->src = wanted;
	b->open_samples = 0;
	b->pon_known = pon_ok;
	b->power_down = pon_ok && (pon & PIANO_PON_KPDPWR) != 0;
	b->volume_down = pon_ok && (pon & PIANO_PON_RESIN) != 0;
	b->usb_attached = usb_ok && (typec_misc & 1) != 0;
	if (!pon_present) {
		b->src &= ~(uint32_t)(PIANO_SRC_POWER | PIANO_SRC_VOLUME_DOWN);
	}
	bool closed = hall_ok && (hall_io & 1) == 0;
	if (!closed) {
		b->src &= ~(uint32_t)PIANO_SRC_LID;
	}
	if (!hall_ok || closed || !kbd_ok || (kbd_cfg & PIANO_TLMM_RAW_STATUS) == 0) {
		b->src &= ~(uint32_t)PIANO_SRC_KEYBOARD;
	}
	if (!usb_ok) {
		b->src &= ~(uint32_t)PIANO_SRC_USB;
	}
}

#define PIANO_PM_WAKE_POWER_KEY    2
#define PIANO_PM_WAKE_LID          3
#define PIANO_PM_WAKE_USB          4
#define PIANO_PM_WAKE_VOLUME_DOWN  5
#define PIANO_PM_WAKE_KEYBOARD     8

/* One poll's readings of the armed sources (the others are not read and their values ignored): a wake reason, else 0. The power
 * key and volume-down wake on their press (released -> pressed), the cover after two open readings in a row. */
static inline int
piano_pm_wake_check(struct piano_pm_wake *b, bool pon_ok, uint8_t pon, uint32_t hall_io, uint32_t kbd_status, bool usb_ok,
    uint8_t typec_misc)
{
	if ((b->src & (PIANO_SRC_POWER | PIANO_SRC_VOLUME_DOWN)) && pon_ok) {
		bool power = (pon & PIANO_PON_KPDPWR) != 0, volume = (pon & PIANO_PON_RESIN) != 0;
		int r = 0;
		if (b->pon_known && (b->src & PIANO_SRC_POWER) && power && !b->power_down) {
			r = PIANO_PM_WAKE_POWER_KEY;
		} else if (b->pon_known && (b->src & PIANO_SRC_VOLUME_DOWN) && volume && !b->volume_down) {
			r = PIANO_PM_WAKE_VOLUME_DOWN;
		}
		b->pon_known = true;
		b->power_down = power;
		b->volume_down = volume;
		if (r != 0) {
			return r;
		}
	}
	if (b->src & PIANO_SRC_LID) {
		if (hall_io & 1) {
			if (++b->open_samples >= 2) {
				return PIANO_PM_WAKE_LID;
			}
		} else {
			b->open_samples = 0;
		}
	}
	if ((b->src & PIANO_SRC_KEYBOARD) && (kbd_status & 1)) {
		return PIANO_PM_WAKE_KEYBOARD;
	}
	if ((b->src & PIANO_SRC_USB) && usb_ok && ((typec_misc & 1) != 0) != b->usb_attached) {
		return PIANO_PM_WAKE_USB;
	}
	return 0;
}

/* The charger PMIC (SID 7): a charger block is TYPE 0x02 with SUBTYPE 0x7f, 0xa8 or 0xba; its Type-C block is 0x600 above it,
 * 0x900 for SUBTYPE 0xba..0xc4 (UniXNU-piano package/PianoPower/ChargerPmic.h). */
static inline bool
piano_pm_charger_kind(uint8_t type, uint8_t subtype)
{
	return type == 0x02 && (subtype == 0x7f || subtype == 0xa8 || subtype == 0xba);
}

static inline uint16_t
piano_pm_typec_address(uint16_t charger, uint8_t subtype)
{
	return (uint16_t)(charger + (subtype >= 0xba && subtype <= 0xc4 ? 0x300 : 0) + 0x600);
}

/* The wall time at wake: the calendar (which did not count the suspend) plus the time suspended. */
static inline void
piano_pm_add_slept(unsigned long secs, unsigned int usecs, uint64_t slept_ns, unsigned long *out_secs, unsigned int *out_usecs)
{
	uint64_t total_us = (uint64_t)usecs + (slept_ns / 1000) % 1000000;
	*out_secs = secs + (unsigned long)(slept_ns / 1000000000ULL) + (unsigned long)(total_us / 1000000);
	*out_usecs = (unsigned int)(total_us % 1000000);
}

/* ---- k27 0062: a peripheral interrupt pending in the suspend ----
 *
 * Linux's s2idle disables every non-wake IRQ for the suspend (suspend_device_irqs: a stray one never ends the sleep). The loop
 * does the same at the distributor: a peripheral SPI that is pending in the suspend is disabled (GICD_ICENABLER), remembered, and
 * the polls go on; before the parked CPUs are released the remembered lines are enabled again (GICD_ISENABLER), so each handler
 * takes its interrupt after a real wake. Only piano-sleep-wake-irq's INTIDs still end the suspend (PIANO_WAKE_IRQ): every wake
 * source is polled (the power key, the cover, the keyboard, USB-C) or is the timer. The SGIs, the PPIs, ArmCpu's SPI-IPIs (INTIDs
 * 1008-1015) and the special INTIDs are never touched. */

#define PIANO_INTID_SPI_FIRST    32     /* SGIs 0-15 and the PPIs 16-31 are the CPUs' own */
#define PIANO_INTID_LAST         1019   /* 1020-1023: the special INTIDs */
#define PIANO_INTID_IPI_FIRST    1008   /* ArmCpu's armcpu-spi-ipi: INTID 1008 + core (8 cores) */
#define PIANO_INTID_IPI_LAST     1015
#define PIANO_IRQ_ALLOW_MAX      8      /* piano-sleep-wake-irq: at most this many INTIDs */
#define PIANO_IRQ_WORDS          31     /* GICD_ISENABLER1..31 hold INTIDs 32..1023: 32 lines a word */
#define PIANO_IRQ_AGAIN_MAX      2      /* a line already masked, found pending again: this often is tolerated, then it is the wake */
#define PIANO_IRQ_LOG_MAX        8      /* the masked INTIDs the wake's line names */

#define PIANO_PM_IRQ_KEPT        0      /* masked (it was already): the loop polls on */
#define PIANO_PM_IRQ_WAKE        1      /* on the allow-list, or never masked: the loop returns PIANO_WAKE_IRQ */
#define PIANO_PM_IRQ_LOST        2      /* the distributor did not mask it: PIANO_WAKE_IRQ, as before the mask */

/* piano-sleep-wake-irq=INTID[,INTID...]: the peripheral interrupts that still end a suspend. */
struct piano_pm_irq_allow {
	uint32_t id[PIANO_IRQ_ALLOW_MAX];
	uint32_t n;
};

/* One suspend's masked lines (the boot CPU's alone, from the freeze to the release). */
struct piano_pm_irq_mask {
	uint32_t lines[PIANO_IRQ_WORDS];     /* lines[w] bit b: INTID 32 * (w + 1) + b is disabled for this suspend */
	uint32_t count;                      /* the INTIDs in lines */
	uint32_t again;                      /* a line already masked, found pending again: the times */
};

/* An INTID the loop may mask: a peripheral's (32..1019) that is not one of the SPI-IPIs. */
static inline bool
piano_pm_irq_maskable(uint32_t id)
{
	return id >= PIANO_INTID_SPI_FIRST && id <= PIANO_INTID_LAST &&
	       !(id >= PIANO_INTID_IPI_FIRST && id <= PIANO_INTID_IPI_LAST);
}

static inline bool
piano_pm_irq_wakes(const struct piano_pm_irq_allow *a, uint32_t id)
{
	for (uint32_t i = 0; i < a->n; i++) {
		if (a->id[i] == id) {
			return true;
		}
	}
	return false;
}

/* The argument's list: its decimal INTIDs, each maskable and once, at most PIANO_IRQ_ALLOW_MAX; the first that is not ends the
 * list. How many were taken. */
static inline uint32_t
piano_pm_irq_allow_parse(struct piano_pm_irq_allow *a, const char *arg)
{
	a->n = 0;
	while (arg != NULL && *arg != '\0' && a->n < PIANO_IRQ_ALLOW_MAX) {
		uint32_t id = 0;
		unsigned digits = 0;
		while (*arg >= '0' && *arg <= '9' && digits < 5) {
			id = id * 10 + (uint32_t)(*arg - '0');
			arg++;
			digits++;
		}
		if (digits == 0 || (*arg != '\0' && *arg != ',') || !piano_pm_irq_maskable(id) || piano_pm_irq_wakes(a, id)) {
			break;
		}
		a->id[a->n++] = id;
		if (*arg == ',') {
			arg++;
		}
	}
	return a->n;
}

static inline void
piano_pm_irq_mask_reset(struct piano_pm_irq_mask *m)
{
	for (unsigned w = 0; w < PIANO_IRQ_WORDS; w++) {
		m->lines[w] = 0;
	}
	m->count = 0;
	m->again = 0;
}

static inline bool
piano_pm_irq_masked(const struct piano_pm_irq_mask *m, uint32_t id)
{
	return (m->lines[(id - PIANO_INTID_SPI_FIRST) / 32] & (1u << (id % 32))) != 0;
}

static inline void
piano_pm_irq_record(struct piano_pm_irq_mask *m, uint32_t id)
{
	const uint32_t w = (id - PIANO_INTID_SPI_FIRST) / 32, bit = 1u << (id % 32);
	if ((m->lines[w] & bit) == 0) {
		m->lines[w] |= bit;
		m->count++;
	}
}

/* A peripheral's INTID is pending in the suspend (the poll timer, the IPIs and the special INTIDs never come here). MASK
 * disables one INTID at the distributor and answers whether it did. PIANO_PM_IRQ_KEPT: the line is disabled for this suspend,
 * the loop polls on. PIANO_PM_IRQ_WAKE: piano-sleep-wake-irq has it, or it is not one to mask. PIANO_PM_IRQ_LOST: the
 * distributor did not disable it, or a line it disabled is pending once too often: it would wake the loop for good, so the
 * loop returns PIANO_WAKE_IRQ as it did before the mask. */
static inline int
piano_pm_irq_take(struct piano_pm_irq_mask *m, const struct piano_pm_irq_allow *a, uint32_t id,
    bool (*mask_fn)(uint32_t id, void *ctx), void *ctx)
{
	if (piano_pm_irq_wakes(a, id) || !piano_pm_irq_maskable(id)) {
		return PIANO_PM_IRQ_WAKE;
	}
	if (piano_pm_irq_masked(m, id)) {
		return ++m->again > PIANO_IRQ_AGAIN_MAX ? PIANO_PM_IRQ_LOST : PIANO_PM_IRQ_KEPT;
	}
	if (!mask_fn(id, ctx)) {
		return PIANO_PM_IRQ_LOST;
	}
	piano_pm_irq_record(m, id);
	return PIANO_PM_IRQ_KEPT;
}

/* Before the parked CPUs are released: every line this suspend masked is enabled again, each once (ENABLE writes one
 * GICD_ISENABLER word: WORD 0 is INTIDs 32..63, and answers whether its bits are set); the set is empty afterwards, whatever
 * became of it. The number of INTIDs not enabled again (0: all of them were). */
static inline uint32_t
piano_pm_irq_restore(struct piano_pm_irq_mask *m, bool (*enable)(unsigned word, uint32_t bits, void *ctx), void *ctx)
{
	uint32_t lost = 0;
	for (unsigned w = 0; w < PIANO_IRQ_WORDS; w++) {
		const uint32_t bits = m->lines[w];
		m->lines[w] = 0;
		if (bits != 0 && !enable(w, bits, ctx)) {
			lost += (uint32_t)__builtin_popcount(bits);
		}
	}
	m->count = 0;
	return lost;
}

/* The masked INTIDs in ascending order, at most MAX of them: how many there are altogether. (Before the restore.) */
static inline uint32_t
piano_pm_irq_list(const struct piano_pm_irq_mask *m, uint32_t *out, uint32_t max)
{
	uint32_t n = 0;
	for (unsigned w = 0; w < PIANO_IRQ_WORDS && n < max; w++) {
		for (uint32_t b = 0; b < 32 && n < max; b++) {
			if ((m->lines[w] & (1u << b)) != 0) {
				out[n++] = PIANO_INTID_SPI_FIRST + 32 * w + b;
			}
		}
	}
	return m->count;
}

/* The wake's line: "interrupt 112 masked for the sleep (1 line)", "interrupts 112, 261 and 778 masked for the sleep (3 lines)";
 * with fewer named than there are, "... and 5 more". The includer declares snprintf (the kernel's misc_protos, the host's stdio). */
static inline size_t
piano_pm_irq_text(char *buf, size_t len, const uint32_t *ids, uint32_t named, uint32_t total)
{
	size_t n = 0;
#define PIANO_PM_IRQ_PUT(...) do { \
	if (n < len) { \
		int k_ = snprintf(buf + n, len - n, __VA_ARGS__); \
		if (k_ > 0) { \
			n += (size_t)k_; \
		} \
	} \
} while (0)
	PIANO_PM_IRQ_PUT("%s %u", total == 1 ? "interrupt" : "interrupts", ids[0]);
	for (uint32_t i = 1; i < named && i < total; i++) {
		PIANO_PM_IRQ_PUT("%s %u", i + 1 == total ? " and" : ",", ids[i]);
	}
	if (named < total) {
		PIANO_PM_IRQ_PUT(" and %u more", total - named);
	}
	PIANO_PM_IRQ_PUT(" masked for the sleep (%u line%s)", total, total == 1 ? "" : "s");
#undef PIANO_PM_IRQ_PUT
	return n < len ? n : len == 0 ? 0 : len - 1;
}

#endif /* PIANO_PM_POLICY_H */
