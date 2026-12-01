/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef PIANO_UEFI_PICKER_DISK_DETECT_H
#define PIANO_UEFI_PICKER_DISK_DETECT_H

#include <Uefi.h>

/* Probe a nonempty regular file on the parsed entry's volume without reading it. */
int uefi_picker_has_file(EFI_HANDLE volume, const CHAR16 *path);
int uefi_picker_has_macos(EFI_HANDLE volume, const CHAR16 *kernel);

/* Find a standard ARM64 Ubuntu loader on a GPT ESP, preferring the config
 * volume. The returned path is static and the output volume is cleared on miss. */
const CHAR16 *uefi_picker_find_ubuntu(EFI_HANDLE preferred, EFI_HANDLE *volume);

/* Find the Windows Boot Manager on any FAT volume the firmware exposes
 * (a dedicated ESP or one shared with us), preferring the config volume.
 * The returned path is static and the output volume is cleared on miss. */
const CHAR16 *uefi_picker_find_windows(EFI_HANDLE preferred, EFI_HANDLE *volume);

/* TRUE when volume satisfies every given specifier: partguid is the 16 GPT
 * unique-partition GUID bytes in memory order, label the case-insensitive
 * FAT volume label. NULL never matches as a specifier (skip it). */
int uefi_picker_volume_match(EFI_HANDLE volume, const UINT8 *partguid, const CHAR16 *label);

#endif
