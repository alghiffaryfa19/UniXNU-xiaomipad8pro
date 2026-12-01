/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "uefi_picker_disk_detect.h"

#include <Guid/FileSystemInfo.h>
#include <Guid/FileInfo.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/PartitionInfo.h>
#include <Protocol/SimpleFileSystem.h>
#include <stdint.h>

int uefi_picker_has_file(EFI_HANDLE volume, const CHAR16 *path)
{
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs;
    EFI_FILE_PROTOCOL *root, *file;
    union {
        EFI_FILE_INFO info;
        uint8_t buffer[SIZE_OF_EFI_FILE_INFO + 256 * sizeof(CHAR16)];
    } data;
    UINTN size = sizeof data;
    if (!volume || !path || *path != '\\' ||
        gBS->HandleProtocol(volume, &gEfiSimpleFileSystemProtocolGuid, (void **)&fs) != EFI_SUCCESS ||
        fs->OpenVolume(fs, &root) != EFI_SUCCESS)
        return 0;

    EFI_STATUS status = root->Open(root, &file, (CHAR16 *)path, EFI_FILE_MODE_READ, 0);
    root->Close(root);
    if (status != EFI_SUCCESS)
        return 0;

    status = file->GetInfo(file, &gEfiFileInfoGuid, &size, &data);
    file->Close(file);
    return status == EFI_SUCCESS && size >= SIZE_OF_EFI_FILE_INFO &&
           !(data.info.Attribute & EFI_FILE_DIRECTORY) && data.info.FileSize != 0;
}

int uefi_picker_has_macos(EFI_HANDLE volume, const CHAR16 *kernel)
{
    static const CHAR16 suffix[] = {'.', 'a', 'd', 't', 0};
    CHAR16 tree[1024];
    if (!uefi_picker_has_file(volume, kernel))
        return 0;

    size_t len = 0;
    for (; kernel[len]; ++len) {
        if (len == sizeof tree / sizeof tree[0] - sizeof suffix / sizeof suffix[0])
            return 0;
        tree[len] = kernel[len];
    }
    for (size_t i = 0; i < sizeof suffix / sizeof suffix[0]; ++i)
        tree[len + i] = suffix[i];
    return uefi_picker_has_file(volume, tree);
}

static const CHAR16 *ubuntu_loader_on_esp(EFI_HANDLE volume)
{
    static const CHAR16 *const paths[] = {
        u"\\EFI\\ubuntu\\grubaa64.efi",
        u"\\EFI\\ubuntu\\shimaa64.efi"
    };
    EFI_PARTITION_INFO_PROTOCOL *partition;
    if (gBS->HandleProtocol(volume, &gEfiPartitionInfoProtocolGuid, (void **)&partition) != EFI_SUCCESS ||
        partition->Type != PARTITION_TYPE_GPT || partition->System != 1)
        return NULL;

    for (size_t i = 0; i < sizeof paths / sizeof paths[0]; ++i) {
        if (uefi_picker_has_file(volume, paths[i]))
            return paths[i];
    }
    return NULL;
}

const CHAR16 *uefi_picker_find_ubuntu(EFI_HANDLE preferred, EFI_HANDLE *volume)
{
    *volume = NULL;
    EFI_HANDLE *handles;
    UINTN count;
    if (gBS->LocateHandleBuffer(ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL,
                                &count, &handles) != EFI_SUCCESS)
        return NULL;

    const CHAR16 *path = NULL;
    for (unsigned pass = 0; pass < 2 && !path; ++pass) {
        for (UINTN i = 0; i < count && !path; ++i) {
            if ((handles[i] == preferred) != (pass == 0))
                continue;
            path = ubuntu_loader_on_esp(handles[i]);
            if (path)
                *volume = handles[i];
        }
    }
    gBS->FreePool(handles);
    return path;
}

static const CHAR16 windows_loader[] =
    u"\\EFI\\Microsoft\\Boot\\bootmgfw.efi";

/* Windows boot media is found exactly the way the stock firmware and GRUB's
 * os-prober see it: a bootmgfw.efi in the standard tree, on any FAT volume
 * (Windows may own a dedicated ESP or share ours), with no partition-type
 * requirement beyond the firmware exposing the volume. */
static const CHAR16 *windows_loader_on_volume(EFI_HANDLE volume)
{
    return uefi_picker_has_file(volume, windows_loader) ? windows_loader : NULL;
}

const CHAR16 *uefi_picker_find_windows(EFI_HANDLE preferred, EFI_HANDLE *volume)
{
    *volume = NULL;
    EFI_HANDLE *handles;
    UINTN count;
    if (gBS->LocateHandleBuffer(ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL,
                                &count, &handles) != EFI_SUCCESS)
        return NULL;

    const CHAR16 *path = NULL;
    for (unsigned pass = 0; pass < 2 && !path; ++pass) {
        for (UINTN i = 0; i < count && !path; ++i) {
            if ((handles[i] == preferred) != (pass == 0))
                continue;
            path = windows_loader_on_volume(handles[i]);
            if (path)
                *volume = handles[i];
        }
    }
    gBS->FreePool(handles);
    return path;
}

static int label_equal(const CHAR16 *a, const CHAR16 *b)
{
    for (; *a || *b; ++a, ++b) {
        CHAR16 ca = *a, cb = *b;
        if (ca >= 'a' && ca <= 'z')
            ca = (CHAR16)(ca - 'a' + 'A');
        if (cb >= 'a' && cb <= 'z')
            cb = (CHAR16)(cb - 'a' + 'A');
        if (ca != cb)
            return 0;
    }
    return 1;
}

static int guid_equal(const UINT8 *a, const UINT8 *b)
{
    for (unsigned i = 0; i < 16; ++i) {
        if (a[i] != b[i])
            return 0;
    }
    return 1;
}

int uefi_picker_volume_match(EFI_HANDLE volume, const UINT8 *partguid, const CHAR16 *label)
{
    if (!volume || (!partguid && !label))
        return 0;

    if (partguid) {
        EFI_PARTITION_INFO_PROTOCOL *partition;
        if (gBS->HandleProtocol(volume, &gEfiPartitionInfoProtocolGuid, (void **)&partition) != EFI_SUCCESS ||
            partition->Type != PARTITION_TYPE_GPT ||
            !guid_equal(partguid, (const UINT8 *)&partition->Info.Gpt.UniquePartitionGUID))
            return 0;
    }

    if (label) {
        EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs;
        EFI_FILE_PROTOCOL *root;
        union {
            EFI_FILE_SYSTEM_INFO info;
            uint8_t buffer[SIZE_OF_EFI_FILE_SYSTEM_INFO + 256 * sizeof(CHAR16)];
        } data;
        UINTN size = sizeof data;
        if (gBS->HandleProtocol(volume, &gEfiSimpleFileSystemProtocolGuid, (void **)&fs) != EFI_SUCCESS ||
            fs->OpenVolume(fs, &root) != EFI_SUCCESS)
            return 0;
        EFI_STATUS status = root->GetInfo(root, &gEfiFileSystemInfoGuid, &size, &data);
        root->Close(root);
        if (status != EFI_SUCCESS || size < SIZE_OF_EFI_FILE_SYSTEM_INFO ||
            !label_equal(label, data.info.VolumeLabel))
            return 0;
    }
    return 1;
}
