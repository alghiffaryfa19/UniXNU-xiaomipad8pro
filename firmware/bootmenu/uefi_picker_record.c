/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "uefi_picker_record.h"

/* Little-endian u64 from eight bytes, no alignment and no aliasing assumptions. */
static uint64_t rd64(const uint8_t *p)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < 8; ++i)
        v |= (uint64_t)p[i] << (8u * i);
    return v;
}

enum picker_item uefi_picker_preferred_from_record(const void *record, size_t len,
                                                   uint8_t live_flag, int record_valid,
                                                   enum picker_item config_default)
{
    const uint8_t *bytes = (const uint8_t *)record;

    if (!record_valid || (bytes == NULL) || (len < UEFI_PICKER_RECORD_BYTES))
        return config_default;
    if (rd64(bytes + 8 * UEFI_REC_MAGIC) != UEFI_PICKER_RECORD_MAGIC)
        return config_default;
    if (rd64(bytes + 8 * UEFI_REC_VERSION) != UEFI_PICKER_RECORD_VERSION)
        return config_default;
    if ((rd64(bytes + 8 * UEFI_REC_FLAG_NOW) & 0xFFu) != live_flag)
        return config_default; /* not this boot's record: the FD was fastboot-booted without the selector */

    switch ((unsigned)(rd64(bytes + 8 * UEFI_REC_TARGET) & 0xFFFFFFFFu)) {
    case UEFI_PICKER_TARGET_MACOS:
        return PICKER_MACOS;
    case UEFI_PICKER_TARGET_UBUNTU:
        return PICKER_UBUNTU;
    default: /* STOCK, ANDROID, FASTBOOT, unknown: the selector did not hand the picker a preference */
        return config_default;
    }
}
