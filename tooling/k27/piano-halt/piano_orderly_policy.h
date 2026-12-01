/*
 * piano (k27 0080): the boot guard's (0063) decision on the orderly reboot(2) path (osfmk/arm64/machine_routines.c,
 * piano_boot_guard_orderly), as plain inline C so that it is host-tested (UniXNU-piano tooling/k27/piano-halt: this file byte
 * for byte, and test_piano_orderly_policy.c). The claim is 0069's restart word (piano_halt_policy.h).
 */
#ifndef PIANO_ORDERLY_POLICY_H
#define PIANO_ORDERLY_POLICY_H

#include <stdbool.h>
#include <stdint.h>
#include "piano_halt_policy.h"

enum piano_orderly_action {
	PIANO_ORDERLY_NONE = 0,         /* the guard is not armed (off, deferred, not native, decided): nothing, no line */
	PIANO_ORDERLY_NORMAL,           /* write the restart reason normal */
	PIANO_ORDERLY_PANIC,            /* RB_PANIC: the reboot panics, the reason stays */
	PIANO_ORDERLY_OFF,              /* piano-boot-guard-orderly=0: the course before */
	PIANO_ORDERLY_KEEP,             /* piano-reset-to=bootloader keeps bootloader */
	PIANO_ORDERLY_NO_MILESTONE,     /* the milestone's exec (launchd) not seen yet */
};

/* ARMED: the guard holds bootloader until its health decision. NEED_EXEC: health waits for the milestone's exec (MILESTONE_NS its
 * uptime, 0 not seen); without one (piano-boot-guard-exec=none) the reboot(2) call itself is userland's proof. */
static inline enum piano_orderly_action
piano_orderly_decide(bool armed, bool enabled, bool keep_reason, bool need_exec, uint64_t milestone_ns, bool panic)
{
	if (!armed) {
		return PIANO_ORDERLY_NONE;
	}
	if (panic) {
		return PIANO_ORDERLY_PANIC;
	}
	if (!enabled) {
		return PIANO_ORDERLY_OFF;
	}
	if (keep_reason) {
		return PIANO_ORDERLY_KEEP;
	}
	if (need_exec && milestone_ns == 0) {
		return PIANO_ORDERLY_NO_MILESTONE;
	}
	return PIANO_ORDERLY_NORMAL;
}

/* The orderly write is claimed as the guard's own is (from 0 only): false when a restart has begun (PianoDwc3's "reset fastboot",
 * PEHaltRestart) or a guard write is in flight; then the reason is left alone. After the write, release marks the restart begun
 * before it leaves the claim, so neither the health decision nor a later caller writes after it. */
static inline bool
piano_orderly_claim(uint32_t *word)
{
	return piano_restart_guard_enter(word);
}

static inline void
piano_orderly_release(uint32_t *word)
{
	(void)piano_restart_mark(word);
	piano_restart_guard_leave(word);
}

#endif /* PIANO_ORDERLY_POLICY_H */
