/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "uefi_picker_glue.h"
#include "pogo_sm8750_backend.h"
#include "pogo_uefi_kb.h"

#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>

enum {
    POLL_US = 10000,
    REPAINT_NS = 33000000,
    CONFIRM_QUIET_NS = 600000000, /* UsbKbDxe starts repeating after 500 ms. */
    NS_PER_MS = 1000000
};

static int surface_from_gop(const EFI_GRAPHICS_OUTPUT_PROTOCOL *gop, struct picker_surface *surface)
{
    if (!gop || !gop->Mode || !gop->Mode->Info)
        return 0;

    const EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE *mode = gop->Mode;
    const EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info = mode->Info;
    if (info->PixelFormat != PixelBlueGreenRedReserved8BitPerColor ||
        !mode->FrameBufferBase || mode->FrameBufferBase > UINTPTR_MAX ||
        !mode->FrameBufferSize || mode->FrameBufferSize - 1 > UINTPTR_MAX - mode->FrameBufferBase ||
        !info->HorizontalResolution || info->HorizontalResolution > PICKER_MAX_DIMENSION ||
        !info->VerticalResolution || info->VerticalResolution > PICKER_MAX_DIMENSION ||
        info->PixelsPerScanLine < info->HorizontalResolution ||
        (uint64_t)info->PixelsPerScanLine * 4 > SIZE_MAX)
        return 0;

    surface->pixels = (uint8_t *)(uintptr_t)mode->FrameBufferBase;
    surface->bytes = mode->FrameBufferSize;
    surface->stride_bytes = (size_t)info->PixelsPerScanLine * 4;
    surface->width = (int)info->HorizontalResolution;
    surface->height = (int)info->VerticalResolution;
    return 1;
}

static EFI_STATUS read_picker_event(EFI_SIMPLE_TEXT_INPUT_PROTOCOL *input, struct pogo_uefi_kb *pogo,
                                    bool *pogo_first, bool *from_pogo, enum picker_event *event)
{
    struct pogo_uefi_key cover_key;
    if (pogo && *pogo_first && pogo_uefi_kb_read_key(pogo, &cover_key) == EFI_SUCCESS) {
        *from_pogo = true;
        *event = cover_key.event;
        *pogo_first = false;
        return EFI_SUCCESS;
    }
    if (input && input->ReadKeyStroke) {
        EFI_INPUT_KEY key;
        EFI_STATUS status = input->ReadKeyStroke(input, &key);
        if (status != EFI_SUCCESS && status != EFI_NOT_READY)
            return status;
        if (status == EFI_SUCCESS) {
            *event = picker_event_from_uefi_key(key.ScanCode, key.UnicodeChar);
            if (*event != PICKER_IGNORE) {
                *pogo_first = true;
                return EFI_SUCCESS;
            }
        }
    }
    if (pogo && !*pogo_first && pogo_uefi_kb_read_key(pogo, &cover_key) == EFI_SUCCESS) {
        *from_pogo = true;
        *event = cover_key.event;
    }
    return EFI_SUCCESS;
}

static EFI_STATUS run_picker(const EFI_GRAPHICS_OUTPUT_PROTOCOL *gop,
                             enum picker_item preferred, unsigned available_mask, unsigned option_actions,
                             uint32_t countdown_ms, enum picker_action *action,
                             struct pogo_uefi_kb *pogo)
{
    struct picker_surface surface;
    struct picker_state state;
    EFI_SIMPLE_TEXT_INPUT_PROTOCOL *input = gST->ConIn;

    *action = PICKER_NO_ACTION;
    if ((!pogo && (!input || !input->ReadKeyStroke)) || !surface_from_gop(gop, &surface))
        return EFI_UNSUPPORTED;
    picker_init(&state, preferred, available_mask, option_actions, countdown_ms);
    if (!picker_render(&surface, &state, NULL))
        return EFI_UNSUPPORTED;

    /* Piano uses ArmArchTimerLib with an increasing 64-bit counter. Start the
     * countdown after the initial frame, then charge rendering and polling time. */
    uint64_t start = GetPerformanceCounter();
    uint64_t last_tick = 0, last_confirm = 0;
    int confirm_guard = 0;
    bool pogo_first = false;
    for (;;) {
        enum picker_event event = PICKER_IGNORE;
        bool from_pogo = false;
        EFI_TPL tpl = gBS->RaiseTPL(TPL_CALLBACK);
        if (pogo && pogo->state != POGO_UEFI_RUNNING) {
            gBS->RestoreTPL(tpl);
            return EFI_ABORTED;
        }
        if (pogo)
            pogo_uefi_kb_poll(pogo, GetTimeInNanoSecond(GetPerformanceCounter() - start) / NS_PER_MS);
        EFI_STATUS status = read_picker_event(input, pogo, &pogo_first, &from_pogo, &event);
        gBS->RestoreTPL(tpl);
        if (status != EFI_SUCCESS)
            return status;

        uint64_t now = GetTimeInNanoSecond(GetPerformanceCounter() - start);
        struct picker_state before = state;
        if (event == PICKER_BACK && !state.in_options)
            return EFI_ABORTED;

        if (event == PICKER_CONFIRM && !from_pogo) {
            if (confirm_guard && now - last_confirm < CONFIRM_QUIET_NS)
                event = PICKER_IGNORE;
            last_confirm = now;
        } else if (event != PICKER_IGNORE && event != PICKER_CONFIRM) {
            confirm_guard = 0;
        }

        if (event != PICKER_IGNORE) {
            *action = picker_handle(&state, event, 0);
            if (!before.in_options && state.in_options && !from_pogo)
                confirm_guard = 1;
        } else if (state.remaining_ms) {
            uint64_t elapsed = now - last_tick;
            uint64_t until_boot = (uint64_t)state.remaining_ms * NS_PER_MS;
            if (elapsed >= until_boot) {
                *action = picker_handle(&state, PICKER_TICK, state.remaining_ms);
            } else if (elapsed >= REPAINT_NS) {
                uint32_t ms = (uint32_t)(elapsed / NS_PER_MS);
                last_tick += (uint64_t)ms * NS_PER_MS;
                *action = picker_handle(&state, PICKER_TICK, ms);
            }
        }

        if (*action != PICKER_NO_ACTION)
            return EFI_SUCCESS;

        struct picker_rect dirty = picker_dirty(&surface, &before, &state);
        if (dirty.width)
            picker_render(&surface, &state, &dirty);

        status = gBS->Stall(POLL_US);
        if (status != EFI_SUCCESS)
            return status;
    }
}

EFI_STATUS uefi_picker_run_with_pogo(const EFI_GRAPHICS_OUTPUT_PROTOCOL *gop,
                                     enum picker_item preferred, unsigned available_mask, unsigned option_actions,
                                     uint32_t countdown_ms, enum picker_action *action,
                                     struct pogo_uefi_kb *pogo)
{
    if (pogo && pogo->state != POGO_UEFI_RUNNING) {
        *action = PICKER_NO_ACTION;
        return EFI_DEVICE_ERROR;
    }
    EFI_STATUS status = run_picker(gop, preferred, available_mask, option_actions, countdown_ms, action, pogo);
    if (pogo && !pogo_uefi_kb_quiesce(pogo)) {
        *action = PICKER_NO_ACTION;
        return EFI_DEVICE_ERROR;
    }
    return status;
}

EFI_STATUS uefi_picker_run(const EFI_GRAPHICS_OUTPUT_PROTOCOL *gop,
                           enum picker_item preferred, unsigned available_mask, unsigned option_actions,
                           uint32_t countdown_ms, enum picker_action *action)
{
    return uefi_picker_run_with_pogo(gop, preferred, available_mask, option_actions, countdown_ms, action, NULL);
}

EFI_STATUS uefi_picker_run_with_sm8750(const EFI_GRAPHICS_OUTPUT_PROTOCOL *gop,
                                      enum picker_item preferred, unsigned available_mask, unsigned option_actions,
                                      uint32_t countdown_ms, enum picker_action *action,
                                      struct pogo_sm8750_backend *pogo)
{
    if (pogo && (pogo->sealed || pogo->state == POGO_SM8750_STOP_FAILED)) {
        *action = PICKER_NO_ACTION;
        return EFI_DEVICE_ERROR;
    }
    struct pogo_uefi_kb *keyboard = pogo ? pogo_sm8750_keyboard(pogo) : NULL;
    EFI_STATUS status = run_picker(gop, preferred, available_mask, option_actions, countdown_ms, action, keyboard);
    EFI_TPL tpl = gBS->RaiseTPL(TPL_CALLBACK);
    bool stopped = !pogo || pogo_sm8750_stop(pogo);
    gBS->RestoreTPL(tpl);
    if (!stopped) {
        *action = PICKER_NO_ACTION;
        return EFI_DEVICE_ERROR;
    }
    return status;
}
