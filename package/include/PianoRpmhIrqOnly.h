// SPDX-License-Identifier: BSD-2-Clause-Patent
// The RPMh AMC write completion rule shared by every apps DRV-2 user (GH6 a): a transaction completes when the TCS's own
// IRQ_STATUS bit sets — the Linux rpmh-rsc rule (tcs_tx_done) — and never on CMD_STATUS, whose COMPLETED word can be left
// over from an earlier request (our copies clear a stale IRQ bit before the trigger but never a stale CMD_STATUS). The
// boot argument piano-rpmh-irq-only (default 1; each kext reads it once at start) keeps the old rule for a live A/B on
// hardware at 0: the IRQ bit OR every command's CMD_STATUS completed. The GPU copy (Sm8750Rpmh.c) arms the TCS's IRQ bit
// and polls it under 1, and keeps its own old poll (STATUS idle plus every CMD_STATUS completed, IRQ masked) under 0.
// The host tests of all five copies run the rule through pianoRpmhDone.
#ifndef PIANO_RPMH_IRQ_ONLY_H
#define PIANO_RPMH_IRQ_ONLY_H

#include <stdint.h>

#define PIANO_RPMH_IRQ_ONLY_ARG "piano-rpmh-irq-only"

// `irqOnly` is the boot argument's value; `irqStatusBit` the TCS's own IRQ_STATUS bit; `allCmdStatus` the AND of every
// command's CMD_STATUS; `cmdCompletedBit` the completed bit (1u << 16).
static inline uint32_t pianoRpmhDone(uint32_t irqOnly, uint32_t irqStatusBit, uint32_t allCmdStatus, uint32_t cmdCompletedBit)
{
  return irqStatusBit || (!irqOnly && allCmdStatus == cmdCompletedBit);
}

#endif
