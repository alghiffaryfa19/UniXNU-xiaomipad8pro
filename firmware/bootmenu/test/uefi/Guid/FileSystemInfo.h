/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef PICKER_MOCK_FILE_SYSTEM_INFO_H
#define PICKER_MOCK_FILE_SYSTEM_INFO_H

#include <Uefi.h>

typedef struct {
    UINT64 Size;
    uint8_t ReadOnly;
    UINT64 VolumeSize, FreeSpace;
    UINT32 BlockSize;
    CHAR16 VolumeLabel[1];
} EFI_FILE_SYSTEM_INFO;

#define SIZE_OF_EFI_FILE_SYSTEM_INFO offsetof(EFI_FILE_SYSTEM_INFO, VolumeLabel)

extern EFI_GUID gEfiFileSystemInfoGuid;

#endif
