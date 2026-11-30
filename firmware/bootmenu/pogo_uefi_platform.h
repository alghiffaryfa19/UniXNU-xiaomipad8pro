/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef PIANO_POGO_UEFI_PLATFORM_H
#define PIANO_POGO_UEFI_PLATFORM_H

#include <Uefi.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "pogo_sm8750_backend.h"

enum {
    POGO_UEFI_CLOCK_COUNT = 5,
    POGO_UEFI_RAIL_VOTES = 6,
    POGO_UEFI_FW_MIN_BYTES = 0x8004,
    POGO_UEFI_FW_MAX_BYTES = 256u * 1024u,
    POGO_UEFI_PREPARE_TIMEOUT_US = 4000000u
};

/* Runtime ESP path for the stock WN8030 MCU firmware (never embedded in git/FD). */
#define POGO_UEFI_FW_ESP_PATH u"\\EFI\\UniXNU\\firmware\\PianoKeyboard\\MCU_Upgrade.bin"

struct pogo_uefi_vote {
    uint32_t address;
    uint32_t before;
    uint32_t after;
    bool changed;
};

enum pogo_uefi_prep_status {
    POGO_UEFI_PREP_READY,       /* Backend is READY and safe to pass to uefi_picker_run_with_sm8750. */
    POGO_UEFI_PREP_FALLBACK,    /* Unavailable / missing FW or protocol, hardware clean -> ConIn-only. */
    POGO_UEFI_PREP_STOP_FAILED  /* Partial bring-up could not cleanly restore hardware -> block boot. */
};

struct pogo_uefi_platform_ctx {
    void *clock;
    UINTN clock_ids[POGO_UEFI_CLOCK_COUNT];
    uint32_t clock_held;
    uint32_t source_hz;
    void *rpmh;
    void *power_handle;
    struct pogo_uefi_vote votes[POGO_UEFI_RAIL_VOTES];
    unsigned vote_count;
    uint64_t start_ticks;
};

struct pogo_uefi_session {
    struct pogo_sm8750_backend backend;
    struct pogo_uefi_platform_ctx ctx;
    EFI_EVENT ebs_event;
    bool ebs_registered;
    bool ebs_sealed;
    const char *reason;
};

/* Load MCU_Upgrade.bin from preferred_volume (or any GPT ESP if absent there).
 * Returns an AllocatePool(EfiBootServicesData) buffer on success; caller frees with gBS->FreePool. */
bool pogo_uefi_load_firmware(EFI_HANDLE preferred_volume, uint8_t **data, size_t *bytes);

/* Prepare a static-lifetime SM8750 Pogo session before entering the graphical picker.
 * Discovers Clock/RPMh/CmdDb protocols, loads ESP firmware, runs a bounded
 * pogo_sm8750_step() loop, and frees the firmware buffer before returning.
 * Registers a single ExitBootServices notification on `session`.
 * On FALLBACK, any partial hardware state has already been stopped cleanly. */
enum pogo_uefi_prep_status pogo_uefi_session_prepare(struct pogo_uefi_session *session,
                                                     EFI_HANDLE preferred_volume);

/* Retire hardware if active. Safe to call repeatedly. A degraded stop (soft
 * verification terms only) returns true with reason "stop-degraded"; only a
 * hard containment failure returns false with reason "stop-failed". */
bool pogo_uefi_session_stop(struct pogo_uefi_session *session);

/* Terms the last stop could not verify (enum pogo_sm8750_stop_terms). */
uint32_t pogo_uefi_session_stop_terms(const struct pogo_uefi_session *session);

/* Stop hardware (if active) and close the ExitBootServices event before image exit. */
void pogo_uefi_session_shutdown(struct pogo_uefi_session *session);

#endif
