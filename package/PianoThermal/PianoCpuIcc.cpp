// SPDX-License-Identifier: GPL-2.0-or-later
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <sys/errno.h>
#include "PianoCpuIcc.h"
#include "../PianoPower/CpuIcc.h"

namespace pianothermal::cpuBus {
namespace {

// linux-sm8750-piano sm8750.dtsi: aop-cmd-db@81c60000 and apps_rsc drv-2.
constexpr uint64_t kCmdDb = 0x81c60000, kDrv2 = 0x16520000;
constexpr uint32_t kDrv2Bytes = 0x10000;

IOLock *gLock;
IOMemoryMap *gRsc;
cpuicc::Path gPath;
bool gParked, gDraining, gInFlight, gUncertain;  // protected by gLock
Status gStatus;                                // also read independently by sysctl

IOMemoryMap *map(uint64_t base, uint32_t bytes)
{
  IODeviceMemory *memory = IODeviceMemory::withRange(base, bytes);
  IOMemoryMap *mapped = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (memory) memory->release();
  return mapped;
}

uint32_t read(void *context, uint32_t offset)
{
  const uintptr_t base = reinterpret_cast<uintptr_t>(context);
  uint32_t value;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(value) : "r"(base + offset) : "memory");
  return value;
}

void write(void *context, uint32_t offset, uint32_t value)
{
  const uintptr_t base = reinterpret_cast<uintptr_t>(context);
  __asm__ volatile("str %w0, [%1]" : : "r"(value), "r"(base + offset) : "memory");
  __builtin_arm_dsb(0xf);
}

void delay(void *, unsigned us)
{
  if (us >= 1000) IOSleep(us / 1000);
  else IODelay(us);
}

bool needsVote()
{
  return gUncertain || __atomic_load_n(&gStatus.requestedKBps, __ATOMIC_RELAXED) !=
                       __atomic_load_n(&gStatus.appliedKBps, __ATOMIC_RELAXED);
}

void run(void *, wait_result_t)
{
  thread_set_thread_name(current_thread(), "piano-cpu-icc");
  const Sm8750RpmhIo io{reinterpret_cast<void *>(uintptr_t(gRsc->getVirtualAddress())), read, write, delay};
  IOLockLock(gLock);
  for (;;) {
    while ((gParked && !gDraining) || !needsVote())
      IOLockSleep(gLock, &gStatus.requestedKBps, THREAD_UNINT);
    const uint32_t peak = __atomic_load_n(&gStatus.requestedKBps, __ATOMIC_RELAXED);
    gInFlight = true;
    IOLockUnlock(gLock);

    uint32_t maskVotes = 0;
    const auto vote = gPath.request(peak, maskVotes);
    Sm8750RpmhResult detail{};
    const int rc = Sm8750RpmhCpuIcc(&io, peak ? &vote : nullptr, maskVotes, &detail);

    IOLockLock(gLock);
    gInFlight = false;
    gUncertain = rc != 0;
    __atomic_store_n(&gStatus.error, rc, __ATOMIC_RELAXED);
    if (!rc) {
      if (__atomic_exchange_n(&gStatus.appliedKBps, peak, __ATOMIC_RELAXED) != peak)
        __atomic_fetch_add(&gStatus.changes, 1u, __ATOMIC_RELAXED);
    } else {
      __atomic_fetch_add(&gStatus.failures, 1u, __ATOMIC_RELAXED);
    }
    IOLockWakeup(gLock, &gInFlight, false);
    if (rc && needsVote() && (!gParked || gDraining)) {
      uint64_t until = 0;
      clock_interval_to_deadline(100, kMillisecondScale, &until);
      IOLockSleepDeadline(gLock, &gStatus.requestedKBps, until, THREAD_UNINT);
    }
  }
}

bool ready() { return __atomic_load_n(&gStatus.ready, __ATOMIC_ACQUIRE) != 0; }

}  // namespace

void start()
{
  IOMemoryMap *dbMap = map(kCmdDb, Sm8750CmdDbBytes);
  auto *db = static_cast<Sm8750CmdDb *>(IOMallocData(sizeof(Sm8750CmdDb)));
  int rc = db && dbMap ? 0 : -ENXIO;
  if (!rc) {
    const Sm8750RpmhIo dbIo{reinterpret_cast<void *>(uintptr_t(dbMap->getVirtualAddress())), read, nullptr, nullptr};
    rc = Sm8750CmdDbCopy(&dbIo, db);
    if (!rc) rc = gPath.discover(*db);
  }
  if (db) IOFreeData(db, sizeof(*db));
  if (dbMap) dbMap->release();
  if (!rc) {
    gRsc = map(kDrv2, kDrv2Bytes);
    gLock = IOLockAlloc();
    thread_t worker = nullptr;
    if (!gRsc || !gLock || kernel_thread_start(run, nullptr, &worker) != KERN_SUCCESS) {
      if (gRsc) gRsc->release();
      if (gLock) IOLockFree(gLock);
      rc = -ENXIO;
    } else {
      thread_deallocate(worker);
      __atomic_store_n(&gStatus.ready, 1u, __ATOMIC_RELEASE);
    }
  }
  __atomic_store_n(&gStatus.error, rc, __ATOMIC_RELAXED);
}

void request(uint32_t peak)
{
  if (!ready()) return;
  IOLockLock(gLock);
  if (!gParked && __atomic_load_n(&gStatus.requestedKBps, __ATOMIC_RELAXED) != peak) {
    __atomic_store_n(&gStatus.requestedKBps, peak, __ATOMIC_RELAXED);
    IOLockWakeup(gLock, &gStatus.requestedKBps, false);
  }
  IOLockUnlock(gLock);
}

void park()
{
  if (!ready()) return;
  IOLockLock(gLock);
  gParked = gDraining = true;
  __atomic_store_n(&gStatus.requestedKBps, 0u, __ATOMIC_RELAXED);
  IOLockWakeup(gLock, &gStatus.requestedKBps, false);
  uint64_t deadline = 0;
  clock_interval_to_deadline(200, kMillisecondScale, &deadline);
  while (gInFlight || needsVote()) {
    if (IOLockSleepDeadline(gLock, &gInFlight, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) {
      if (gInFlight || needsVote()) __atomic_fetch_add(&gStatus.parkFailures, 1u, __ATOMIC_RELAXED);
      break;
    }
  }
  gDraining = false;
  IOLockUnlock(gLock);
}

void resume()
{
  if (!ready()) return;
  IOLockLock(gLock);
  gParked = false;
  IOLockWakeup(gLock, &gStatus.requestedKBps, false);
  IOLockUnlock(gLock);
}

Status status()
{
  return {__atomic_load_n(&gStatus.ready, __ATOMIC_ACQUIRE),
          __atomic_load_n(&gStatus.requestedKBps, __ATOMIC_RELAXED),
          __atomic_load_n(&gStatus.appliedKBps, __ATOMIC_RELAXED),
          __atomic_load_n(&gStatus.changes, __ATOMIC_RELAXED),
          __atomic_load_n(&gStatus.failures, __ATOMIC_RELAXED),
          __atomic_load_n(&gStatus.parkFailures, __ATOMIC_RELAXED),
          __atomic_load_n(&gStatus.error, __ATOMIC_RELAXED)};
}

}  // namespace pianothermal::cpuBus
