/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The effective charge surface (c17.3 args governance):
 * piano-power-cp-full left the boot line as a compiled default (class A), so a reader of the raw line can no
 * longer tell whether full charge is enabled — the v10-daily verify's boot-line grep FAILED on the first
 * governed boot (20261201-172229-verify, "full-charge argument missing or disabled") while the battery sat at
 * 100 % finishing charge. machdep.piano_power_charge prints the EFFECTIVE state with a source= tag per value
 * (arg = the boot line gave it, default = the compiled default decided): the verify reads this sysctl instead
 * of grepping the line. full_charge mirrors the pump session's gate (PianoPower.cpp: gCpSess->cfg.full_charge
 * = cpFull && !health): the full float only when the MCA pump is admitted and the 80 % health limit is off. */
#ifndef PIANO_CHARGE_STATE_H
#define PIANO_CHARGE_STATE_H

#include <stddef.h>
#ifdef KERNEL
#include <libkern/libkern.h>   // snprintf
#else
#include <stdio.h>
#endif

#define PIANO_CHARGE_FLOAT_FULL_MV 4480u   /* the cp-mca full-charge CV (the start note's normal float with cp-full) */
#define PIANO_CHARGE_FLOAT_BASE_MV 4400u   /* the buck contract's normal float (the "buck:" start note) */

static inline unsigned piano_charge_float_mv(int cpMca, int health, int cpFull)
{
  return (cpMca && !health && cpFull) ? PIANO_CHARGE_FLOAT_FULL_MV : PIANO_CHARGE_FLOAT_BASE_MV;
}

/* One line of key=value pairs so fields()-style readers parse it; source= names where the cp-full/health
 * VALUE came from, not the effectiveness (a full_charge=0 with source=default is the compiled default
 * answering, e.g. the pump not admitted). */
static inline int piano_charge_state_text(char *buf, unsigned cap, int healthGiven, unsigned health,
                                          int cpMca, int cpFull, int cpFullGiven)
{
  return snprintf(buf, cap, "health=%u health_source=%s full_charge=%u full_charge_source=%s float_mv=%u\n",
                  health ? 1u : 0u, healthGiven ? "arg" : "default",
                  (cpMca && cpFull && !health) ? 1u : 0u, cpFullGiven ? "arg" : "default",
                  piano_charge_float_mv(cpMca, health, cpFull));
}
#endif
