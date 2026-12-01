/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef PICKER_MOCK_PARTITION_INFO_H
#define PICKER_MOCK_PARTITION_INFO_H

#include <Uefi.h>

#define PARTITION_TYPE_MBR 1
#define PARTITION_TYPE_GPT 2

typedef struct {
    EFI_GUID PartitionTypeGUID;
    EFI_GUID UniquePartitionGUID;
    UINT64 StartingLBA, EndingLBA;
    UINT64 Attributes;
    CHAR16 Name[36];
} EFI_PARTITION_ENTRY;

typedef struct {
    UINT32 Revision;
    UINT32 Type;
    uint8_t System;
    uint8_t Reserved[7];
    union {
        EFI_PARTITION_ENTRY Gpt;
    } Info;
} EFI_PARTITION_INFO_PROTOCOL;

extern EFI_GUID gEfiPartitionInfoProtocolGuid;

#endif
