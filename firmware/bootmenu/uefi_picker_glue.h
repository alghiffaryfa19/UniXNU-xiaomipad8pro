/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef PIANO_UEFI_PICKER_GLUE_H
#define PIANO_UEFI_PICKER_GLUE_H

#include <Uefi.h>
#include <Protocol/GraphicsOutput.h>

#include "apple_picker.h"

struct pogo_uefi_kb;
struct pogo_sm8750_backend;

/* Run on the active linear BGRX mode at TPL_APPLICATION. The OS and
 * option masks come from the detected boot targets and parsed menu. EFI_ABORTED requests the full menu.
 * Callers dispatch the returned action through their existing boot path. */
EFI_STATUS uefi_picker_run(const EFI_GRAPHICS_OUTPUT_PROTOCOL *gop,
                           enum picker_item preferred, unsigned available_mask, unsigned option_actions,
                           uint32_t countdown_ms, enum picker_action *action);

/* Optional menu-owned Pogo backend, already started with exclusive ownership.
 * Polls it alongside ConIn, then quiesces it on every return. EFI_DEVICE_ERROR
 * with a failed Pogo stop blocks loader entry and leaves action unset. */
EFI_STATUS uefi_picker_run_with_pogo(const EFI_GRAPHICS_OUTPUT_PROTOCOL *gop,
                                     enum picker_item preferred, unsigned available_mask, unsigned option_actions,
                                     uint32_t countdown_ms, enum picker_action *action,
                                     struct pogo_uefi_kb *pogo);

/* Optional SM8750 session. Only an already-ready MCU can feed keys.
 * Retires prepared or partially prepared hardware on every exit. */
EFI_STATUS uefi_picker_run_with_sm8750(const EFI_GRAPHICS_OUTPUT_PROTOCOL *gop,
                                      enum picker_item preferred, unsigned available_mask, unsigned option_actions,
                                      uint32_t countdown_ms, enum picker_action *action,
                                      struct pogo_sm8750_backend *pogo);

#endif
