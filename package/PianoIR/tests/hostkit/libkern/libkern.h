// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-test mock of libkern.h: the libc layer the portable headers assume (vsnprintf via stdio, bzero/bcopy).
#pragma once
#include <stdio.h>
#include <stdarg.h>
#include <string.h>

#ifndef BZERO_DECLARED
extern "C" void bzero(void *, size_t);
extern "C" void bcopy(const void *, void *, size_t);
#endif
