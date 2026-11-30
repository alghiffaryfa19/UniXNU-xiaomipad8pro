// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-test mock of IOLocks.h: IOLock as a mutex + condvar (the host test TU provides the definitions).
#pragma once
#include <libkern/c++/OSMetaClass.h>

typedef struct IOLock IOLock;

IOLock *IOLockAlloc(void);
void IOLockFree(IOLock *);
void IOLockLock(IOLock *);
void IOLockUnlock(IOLock *);
bool IOLockTryLock(IOLock *);
wait_result_t IOLockSleep(IOLock *, void *event, int interlock);
void IOLockWakeup(IOLock *, void *event, bool one);
