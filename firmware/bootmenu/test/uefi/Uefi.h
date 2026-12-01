/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef PICKER_MOCK_UEFI_H
#define PICKER_MOCK_UEFI_H

#include <stddef.h>
#include <stdint.h>

#ifndef EFIAPI
#define EFIAPI
#endif

typedef uintptr_t UINTN;
typedef UINTN EFI_STATUS;
typedef void *EFI_HANDLE;
typedef void *EFI_EVENT;
typedef UINTN EFI_TPL;
typedef struct {
    uint32_t Data1;
    uint16_t Data2;
    uint16_t Data3;
    uint8_t Data4[8];
} EFI_GUID;
typedef uint64_t UINT64;
typedef uint32_t UINT32;
typedef uint16_t UINT16;
typedef uint8_t UINT8;
typedef uint16_t CHAR16;

#define EFI_SUCCESS 0
#define EFIERR(n) (((UINTN)1 << (sizeof(UINTN) * 8 - 1)) | (n))
#define EFI_UNSUPPORTED EFIERR(3)
#define EFI_NOT_READY EFIERR(6)
#define EFI_DEVICE_ERROR EFIERR(7)
#define EFI_OUT_OF_RESOURCES EFIERR(9)
#define EFI_NOT_FOUND EFIERR(14)
#define EFI_NOT_STARTED EFIERR(19)
#define EFI_ABORTED EFIERR(21)
#define EFI_COMPROMISED_DATA EFIERR(33)

#define EVT_NOTIFY_SIGNAL 0x00000200u
#define TPL_CALLBACK 8
#define TPL_NOTIFY 16

typedef enum {
    EfiReservedMemoryType,
    EfiLoaderCode,
    EfiLoaderData,
    EfiBootServicesCode,
    EfiBootServicesData
} EFI_MEMORY_TYPE;

typedef void (EFIAPI *EFI_EVENT_NOTIFY)(EFI_EVENT Event, void *Context);

#define SCAN_NULL 0x00
#define SCAN_UP 0x01
#define SCAN_DOWN 0x02
#define SCAN_RIGHT 0x03
#define SCAN_LEFT 0x04
#define SCAN_ESC 0x17

typedef struct {
    UINT16 ScanCode;
    CHAR16 UnicodeChar;
} EFI_INPUT_KEY;

typedef struct mock_text_input EFI_SIMPLE_TEXT_INPUT_PROTOCOL;
struct mock_text_input {
    EFI_STATUS (*ReadKeyStroke)(EFI_SIMPLE_TEXT_INPUT_PROTOCOL *, EFI_INPUT_KEY *);
};

typedef struct {
    EFI_SIMPLE_TEXT_INPUT_PROTOCOL *ConIn;
} EFI_SYSTEM_TABLE;

typedef enum { AllHandles, ByRegisterNotify, ByProtocol } EFI_LOCATE_SEARCH_TYPE;
typedef struct {
    EFI_TPL (*RaiseTPL)(EFI_TPL);
    void (*RestoreTPL)(EFI_TPL);
    EFI_STATUS (*Stall)(UINTN);
    EFI_STATUS (*HandleProtocol)(EFI_HANDLE, EFI_GUID *, void **);
    EFI_STATUS (*LocateHandleBuffer)(EFI_LOCATE_SEARCH_TYPE, EFI_GUID *, void *, UINTN *, EFI_HANDLE **);
    EFI_STATUS (*FreePool)(void *);
    EFI_STATUS (*LocateProtocol)(EFI_GUID *, void *, void **);
    EFI_STATUS (*AllocatePool)(EFI_MEMORY_TYPE, UINTN, void **);
    EFI_STATUS (*CreateEventEx)(UINT32, EFI_TPL, EFI_EVENT_NOTIFY, const void *, const EFI_GUID *, EFI_EVENT *);
    EFI_STATUS (*CloseEvent)(EFI_EVENT);
} EFI_BOOT_SERVICES;

static inline EFI_TPL mock_raise_tpl(EFI_TPL tpl)
{
    (void)tpl;
    return 4; /* TPL_APPLICATION */
}

static inline void mock_restore_tpl(EFI_TPL tpl)
{
    (void)tpl;
}

#endif
