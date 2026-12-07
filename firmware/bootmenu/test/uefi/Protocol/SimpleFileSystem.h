/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef PICKER_MOCK_SIMPLE_FILE_SYSTEM_H
#define PICKER_MOCK_SIMPLE_FILE_SYSTEM_H

#include <Uefi.h>

#define EFI_FILE_MODE_READ 1

typedef struct mock_file EFI_FILE_PROTOCOL;
struct mock_file {
    EFI_STATUS (*Open)(EFI_FILE_PROTOCOL *, EFI_FILE_PROTOCOL **, CHAR16 *, UINT64, UINT64);
    EFI_STATUS (*Close)(EFI_FILE_PROTOCOL *);
    EFI_STATUS (*GetInfo)(EFI_FILE_PROTOCOL *, EFI_GUID *, UINTN *, void *);
    EFI_STATUS (*Read)(EFI_FILE_PROTOCOL *, UINTN *, void *);
};

typedef struct mock_fs EFI_SIMPLE_FILE_SYSTEM_PROTOCOL;
struct mock_fs {
    EFI_STATUS (*OpenVolume)(EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *, EFI_FILE_PROTOCOL **);
};

extern EFI_GUID gEfiSimpleFileSystemProtocolGuid;

#endif
