/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef PICKER_MOCK_FILE_INFO_H
#define PICKER_MOCK_FILE_INFO_H

#include <Uefi.h>

#define EFI_FILE_DIRECTORY 0x10

typedef struct {
    UINT64 Size, FileSize, PhysicalSize, Attribute;
    CHAR16 FileName[1];
} EFI_FILE_INFO;

#define SIZE_OF_EFI_FILE_INFO offsetof(EFI_FILE_INFO, FileName)

extern EFI_GUID gEfiFileInfoGuid;

#endif
