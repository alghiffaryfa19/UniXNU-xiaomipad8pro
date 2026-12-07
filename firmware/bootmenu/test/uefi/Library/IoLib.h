/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef PICKER_MOCK_IO_LIB_H
#define PICKER_MOCK_IO_LIB_H

#include <Uefi.h>

UINT32 MmioRead32(UINTN Address);
UINT32 MmioWrite32(UINTN Address, UINT32 Value);

#endif
