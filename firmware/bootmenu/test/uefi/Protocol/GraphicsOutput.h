/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef PICKER_MOCK_GRAPHICS_OUTPUT_H
#define PICKER_MOCK_GRAPHICS_OUTPUT_H

#include <Uefi.h>

typedef enum {
    PixelRedGreenBlueReserved8BitPerColor, PixelBlueGreenRedReserved8BitPerColor,
    PixelBitMask, PixelBltOnly
} EFI_GRAPHICS_PIXEL_FORMAT;

typedef struct {
    UINT32 HorizontalResolution, VerticalResolution;
    EFI_GRAPHICS_PIXEL_FORMAT PixelFormat;
    UINT32 PixelsPerScanLine;
} EFI_GRAPHICS_OUTPUT_MODE_INFORMATION;

typedef struct {
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *Info;
    UINT64 FrameBufferBase;
    UINTN FrameBufferSize;
} EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE;

typedef struct {
    EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE *Mode;
} EFI_GRAPHICS_OUTPUT_PROTOCOL;

#endif
