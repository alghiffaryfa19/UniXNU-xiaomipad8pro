// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-test mock of pexpert.h: PE_parse_boot_argn (no boot arguments on the host).
#pragma once
#include <libkern/c++/OSMetaClass.h>

bool PE_parse_boot_argn(const char *, void *, int);
