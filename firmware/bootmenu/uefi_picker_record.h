/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * The pre-UEFI selector's decision record, read by the FD's picker. The contract is
 * firmware/selector/selector.c record() (read-only for us): the selector writes six u64s at SEL_RECORD when it hands off to the
 * UEFI payload (targets MACOS or UBUNTU); the picker prefers the OS the record names when the record is fresh, else the config
 * default. Plain C11 with byte-wise (alignment-free) reads, so it is host-testable and AArch64 general-regs-clean.
 */
#ifndef PIANO_UEFI_PICKER_RECORD_H
#define PIANO_UEFI_PICKER_RECORD_H

#include <stddef.h>
#include <stdint.h>

#include "apple_picker.h"

/* ---- contract with firmware/selector/selector.c record(); change both together. ----
 *
 * Address: the last page of the FD's Piano_Log reservation, 0xD7F00000 + 1 MiB (selector.c SEL_RECORD). Identity-mapped when
 * the FD reads it; written only on the UEFI path (the stock kernel owns that memory otherwise).
 */
#define UEFI_PICKER_RECORD_ADDRESS  0xD7FFF000u
#define UEFI_PICKER_RECORD_MAGIC    0x4C45535753504950ull  /* "PIPSWSEL", little endian */
#define UEFI_PICKER_RECORD_VERSION  1u
#define UEFI_PICKER_RECORD_FIELDS   6u
#define UEFI_PICKER_RECORD_BYTES    (UEFI_PICKER_RECORD_FIELDS * 8u)

/* Field indices (u64 slots) and their contents. */
enum uefi_picker_record_field {
    UEFI_REC_MAGIC = 0,     /* UEFI_PICKER_RECORD_MAGIC, written LAST */
    UEFI_REC_VERSION = 1,   /* 1 */
    UEFI_REC_FLAG_READ = 2, /* flag_ok << 8 | flag byte read at selector entry */
    UEFI_REC_TARGET = 3,    /* the decision, enum piano_target as u32: 2 macOS, 4 Ubuntu */
    UEFI_REC_KEYS = 4,      /* key_up | key_down << 1 */
    UEFI_REC_FLAG_NOW = 5   /* wrote << 32 | flag byte as it is NOW at handoff (low byte = freshness) */
};

/* Target values the record can name (enum piano_target from firmware/selector/bootflag.h). */
#define UEFI_PICKER_TARGET_MACOS   2u
#define UEFI_PICKER_TARGET_UBUNTU  4u

/*
 * The picker's preferred item from a decision record.
 *
 *   record        the 64 bytes at UEFI_PICKER_RECORD_ADDRESS (host tests feed byte arrays)
 *   len         how many bytes the caller actually has; must cover all six fields
 *   live_flag   the SDAM 0x7100[0x49] byte read now (PianoBootFlagRead in the FD)
 *   record_valid 1 when the record bytes and the live flag were both read; 0 makes the record stale
 *   config_default the DefaultIndex-derived preference, the fallback
 *
 * Fresh (magic + version match and the record's flag byte equals live_flag) means this boot's record and its target wins:
 * 2 -> PICKER_MACOS, 4 -> PICKER_UBUNTU. Anything else - stale (the FD was fastboot-booted without the selector), target
 * 0/1/3 or unknown, truncated or invalid - falls back to config_default.
 */
enum picker_item uefi_picker_preferred_from_record(const void *record, size_t len,
                                                   uint8_t live_flag, int record_valid,
                                                   enum picker_item config_default);

#endif
