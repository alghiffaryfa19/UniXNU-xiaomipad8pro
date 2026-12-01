// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of PianoIR.cpp's GPI DMA lane (ANALYSIS-GPI 2026-12-01 §7/§9 groups 4-5): PianoIR.cpp compiled verbatim
// against the hostkit mocks (as setpower_host does) plus a simulated gpi_dma2 engine - a watcher pthread over the mock
// register pages that advances CHSTATEs on commands, consumes the queued TREs on a channel doorbell, delivers the
// XFER_COMPLETE event into the event ring and moves the event RP register, exactly the gpi.c behaviors the lane leans on
// (doorbell = new WP PA, event ptr = the DMA TRE's ring address, one-past-the-doorbell event write position).
//   case A (group 4, the kext side): the GPII survey red (all CHSTATEs nonzero) -> the survey-only refusal, and the
//           refused send writes NOTHING anywhere (no GCC votes, no SE register, no SMMU, no gpi-window store);
//   case B (group 5): bring-up with IF_DISABLE=1 takes the GPI path all the way (gpii 1, stream 0x436 bypassed, EV/CH
//           alloc + START read-backs, SE_GSI_EVENT_EN 0xf, DMA_MODE_EN 1) - asserting ZERO writes to any SE FIFO window,
//           M_CMD0, watermark or SE_DMA_* register and no SMMU store outside the 0x436 apply; a 16 KiB NEC send then
//           queues the exact §5 CONFIG0/GO/DMA TREs (read out of the ring by the simulator and compared), the staging
//           bytes match a locally wired copy, the completion arrives with the DMA TRE's ring address as ptr, and the
//           send reports mode 2; a second send advances the ring; thread teardown issues STOP + DE_ALLOC (once each) +
//           EV RESET + DE_ALLOC and clears SE_GSI_EVENT_EN;
//   case C (group 5, the R3 shape): a simulated engine that never completes ends the send bounded (-ETIMEDOUT, well
//           under the boot guard's window) with the clean teardown (one STOP + one DE_ALLOC, SE_GSI_EVENT_EN 0, gBusUp
//           false, the refusal in the state line) and every later send refusing -ENODEV;
//   case D (C175-EARLY-DEATH-RCA §7 fix 1, the DEFAULT-OFF gate): piano-ir-gpi ABSENT on the IF_DISABLE=1 engine -
//           gpiUp never runs, the bring-up completes on the c17.4b config-only shape, the state line carries
//           "disabled by default (set piano-ir-gpi=1 to opt in)", and a refused send writes NOTHING anywhere;
//   case E (RCA §7 fix 2, the life check): piano-ir-gpi=1 but GSI_HW_PARAM_0 reads 0 - gpiUp refuses BEFORE any
//           store (no survey/SMMU/ALLOCATE step runs), the reason lands in the state line, zero writes anywhere.
//   c++ -std=c++20 -I tests/hostkit -I .. -I ../../PianoTouch -I ../../PianoDwc3 -I ../../include
//       gpi_host.cpp geni_spi.host.o -o gpi_host   (GeniSpi.c compiled separately, same flags)
#include <atomic>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <vector>

#include <libkern/c++/OSMetaClass.h>
#include <libkern/libkern.h>
#include "GpiDma.h"
#include "IrEncoders.h"   // the NEC frame
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSBoolean.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/pwr_mgt/RootDomain.h>

static int failures, checks;
#define CHECK(c)                                            \
  do {                                                      \
    ++checks;                                               \
    if (!(c)) {                                             \
      ++failures;                                           \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
    }                                                       \
  } while (0)

extern "C" void bzero(void *p, size_t n) { memset(p, 0, n); }
extern "C" void bcopy(const void *s, void *d, size_t n) { memmove(d, s, n); }

// ----------------------------------------------------------------------------- the hostkit mock definitions
namespace {

int gMockMaps;

struct HostMap : IOMemoryMap {
  uint8_t *bytes = nullptr;
  bool own = true;
  explicit HostMap(uint64_t n) : bytes(static_cast<uint8_t *>(calloc(1, n))) { ++gMockMaps; }
  HostMap(uint8_t *aliased, uint64_t) : bytes(aliased), own(false) { ++gMockMaps; }   // the WC mapping aliases the block
  ~HostMap() override { if (own) std::free(bytes); }
  uint64_t getVirtualAddress() override { return reinterpret_cast<uint64_t>(bytes); }
};

struct HostDevice : IODeviceMemory {
  uint64_t length = 0;
  explicit HostDevice(uint64_t n) : length(n) {}
  IOMemoryMap *map(IOOptionBits) override { return new HostMap(length); }
};

struct HostBuffer : IOBufferMemoryDescriptor {
  uint8_t *bytes = nullptr;
  IOByteCount length = 0;
  explicit HostBuffer(IOByteCount n)
      : bytes(static_cast<uint8_t *>(aligned_alloc(0x4000, (size_t)((n + 0x3fff) & ~0x3fffull)))), length(n) {
    ++gMockMaps;
  }
  ~HostBuffer() override { std::free(bytes); }
  uint64_t getPhysicalSegment(IOByteCount, IOByteCount *contiguous, IOOptionBits) override {
    *contiguous = length;
    return reinterpret_cast<uint64_t>(bytes);   // the host's "physical" address is the buffer itself (page-aligned)
  }
  void *getBytesNoCopy() override { return bytes; }
  IOMemoryMap *createMappingInTask(task_t, IOOptionBits, IOOptionBits, uint64_t, uint64_t) override {
    return new HostMap(bytes, length);   // the write-combine mapping: the same memory, VA == PA on the host
  }
};

struct HostPlatform : IOPlatformExpert {};
HostPlatform gPlatform;

}  // namespace

uint64_t IOMemoryMap::getVirtualAddress() { return 0; }
IODeviceMemory *IODeviceMemory::withRange(uint64_t, uint64_t length) {
  return new HostDevice(length);
}
IOMemoryMap *IODeviceMemory::map(IOOptionBits) { return nullptr; }

bool IOService::start(IOService *) { return true; }
void IOService::stop(IOService *) {}
void IOService::free() {}
IOService *IOService::probe(IOService *, SInt32 *) { return nullptr; }
IOReturn IOService::newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) { return kIOReturnUnsupported; }
IOReturn IOService::setPowerState(unsigned long, IOService *) { return kIOReturnUnsupported; }
IOBufferMemoryDescriptor *IOBufferMemoryDescriptor::inTaskWithOptions(task_t, IOOptionBits, IOByteCount length, IOByteCount) {
  return new HostBuffer(length);
}
void IOService::PMinit() {}
void IOService::PMstop() {}
IOReturn IOService::registerPowerDriver(IOService *, IOPMPowerState *, unsigned long) { return kIOReturnSuccess; }
IOReturn IOService::changePowerStateTo(unsigned long) { return kIOReturnSuccess; }
void IOService::registerService() {}
bool IOService::setProperty(const char *, unsigned long long, unsigned int) { return true; }
bool IOService::setProperty(const char *, const char *) { return true; }
OSBoolean *IOService::getProperty(const char *) const { return nullptr; }
IOService *IOService::getProvider() const { return nullptr; }
IOPlatformExpert *IOService::getPlatform() { return &gPlatform; }
void IOPlatformExpert::PMRegisterDevice(IOService *, IOService *) {}
OSDictionary *IOService::serviceMatching(const char *) { return nullptr; }
IOService *IOService::copyMatchingService(OSDictionary *) { return nullptr; }
IOService *IOService::getPMRootDomain() { return nullptr; }
IONotifier *IOService::addMatchingNotification(const void *, OSDictionary *, bool (*)(void *, void *, IOService *, IONotifier *), void *, void *) { return nullptr; }
IONotifier *IOService::registerInterest(const void *, IOServiceInterestHandler, void *, void *) { return nullptr; }
IOReturn IOService::callPlatformFunction(const char *, bool, void *, void *, void *, void *) { return kIOReturnUnsupported; }
void IOService::systemWillShutdown(IOOptionBits) {}

IOReturn IOUserClient::clientClose() { return kIOReturnSuccess; }
IOReturn IOUserClient::externalMethod(uint32_t, IOExternalMethodArguments *, IOExternalMethodDispatch *, OSObject *, void *) { return kIOReturnUnsupported; }
IOReturn IOUserClient::clientHasPrivilege(void *, int) { return kIOReturnSuccess; }
bool IOUserClient::attach(IOService *) { return true; }
bool IOUserClient::start(IOService *) { return true; }
void IOUserClient::detach(IOService *) {}
void IOUserClient::terminate() {}
bool IOUserClient::isInactive() { return false; }
void IOUserClient::free() {}
IOByteCount IOBufferMemoryDescriptor::getPhysicalSegment(IOByteCount, IOByteCount *, IOOptionBits) { return 0; }
void *IOBufferMemoryDescriptor::getBytesNoCopy() { return nullptr; }
IOMemoryMap *IOBufferMemoryDescriptor::createMappingInTask(task_t, IOOptionBits, IOOptionBits, uint64_t, uint64_t) { return nullptr; }
IOByteCount IOMemoryDescriptor::getLength() { return 0; }
IOReturn IOMemoryDescriptor::prepare(IODirection) { return kIOReturnSuccess; }    // ANALYSIS-5: this TU never runs the
IOReturn IOMemoryDescriptor::complete(IODirection) { return kIOReturnSuccess; }  // UC descriptor path (setpower case 7 does)
size_t IOMemoryDescriptor::readBytes(IOByteCount, void *, size_t) { return 0; }
size_t IOMemoryDescriptor::writeBytes(IOByteCount, const void *, size_t) { return 0; }

char gLogRing[8][512];
unsigned gLogIdx = 0;
bool logContains(const char *needle) {
  for (unsigned i = 0; i < 8; ++i)
    if (strstr(gLogRing[i], needle) != nullptr) return true;
  return false;
}
void IOLog(const char *format, ...) {
  va_list ap;
  va_start(ap, format);
  vsnprintf(gLogRing[gLogIdx % 8], 512, format, ap);   // the test asserts on recent lines (e.g. after a teardown unmapped)
  ++gLogIdx;
  vfprintf(stderr, format, ap);
  fputc('\n', stderr);
  va_end(ap);
}
// A real microsecond delay: the kext's bounded polls must leave the simulator's ticks (100 us) room to interleave,
// so a CHSTATE poll spans several ticks exactly as it would span hardware time on the tablet.
void IODelay(unsigned microseconds) { usleep(microseconds); }
void IOSleep(unsigned) {}
void *IOMallocData(size_t bytes) { return malloc(bytes); }
void IOFreeData(void *p, size_t) { free(p); }

struct IOLock {
  pthread_mutex_t mutex;
  pthread_cond_t cond;
};
IOLock *IOLockAlloc() {
  auto *l = new IOLock;
  pthread_mutex_init(&l->mutex, nullptr);
  pthread_cond_init(&l->cond, nullptr);
  return l;
}
void IOLockFree(IOLock *l) {
  if (!l) return;
  pthread_mutex_destroy(&l->mutex);
  pthread_cond_destroy(&l->cond);
  delete l;
}
void IOLockLock(IOLock *l) { if (l) pthread_mutex_lock(&l->mutex); }
void IOLockUnlock(IOLock *l) { if (l) pthread_mutex_unlock(&l->mutex); }
bool IOLockTryLock(IOLock *l) { return l && pthread_mutex_trylock(&l->mutex) == 0; }
wait_result_t IOLockSleep(IOLock *l, void *, int) { if (l) pthread_cond_wait(&l->cond, &l->mutex); return 0; }
void IOLockWakeup(IOLock *l, void *, bool) { if (l) pthread_cond_broadcast(&l->cond); }

uint64_t mach_absolute_time() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
}
int absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *nanoseconds) { *nanoseconds = abstime; return 0; }

// piano-ir=1 (and piano-ir-gpi=1) for the run()-driven cases; unset resets the boot arguments. gMockPianoIrGpiArg
// left false makes piano-ir-gpi ABSENT - the default-off gate's own shape (C175-EARLY-DEATH-RCA §7 fix 1).
static bool gMockPianoIrArg = false;
static bool gMockPianoIrGpiArg = false;
bool PE_parse_boot_argn(const char *name, void *buf, int size) {
  if (buf && size == int(sizeof(uint64_t))) {
    if (gMockPianoIrArg && name && strcmp(name, "piano-ir") == 0) {
      *static_cast<uint64_t *>(buf) = 1;
      return true;
    }
    if (gMockPianoIrGpiArg && name && strcmp(name, "piano-ir-gpi") == 0) {
      *static_cast<uint64_t *>(buf) = 1;
      return true;
    }
  }
  return false;
}

thread_t current_thread() { return nullptr; }
// start()'s worker is captured; each case runs it on a real pthread (run() itself executes over the mock pages).
static void (*gWorkerFn)(void *, wait_result_t) = nullptr;
static void *gWorkerArg = nullptr;
kern_return_t kernel_thread_start(void (*fn)(void *, wait_result_t), void *arg, thread_t *thread) {
  gWorkerFn = fn;
  gWorkerArg = arg;
  *thread = reinterpret_cast<thread_t>(0x1);
  return KERN_SUCCESS;
}
void thread_deallocate(thread_t) {}
void thread_set_thread_name(thread_t, const char *) {}
void thread_terminate(thread_t) {}

void sysctl_register_oid(struct sysctl_oid *) {}
struct sysctl_oid sysctl__machdep_children;

// ---------------------------------------------------------------------------------------------- the kext TU
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-parameter"
#include "../PianoIR.cpp"
#pragma clang diagnostic pop
using namespace pianoir;

// PianoA830's contribution: the GCC branch vote lock word (PianoIR.cpp's extern).
extern "C" volatile uint32_t sm8750_gcc_vote_owner = 0;

namespace {

// A mapped page's bytes, for the zero-MMIO memcmp.
std::vector<uint8_t> snap(const void *p, size_t n)
{
  return std::vector<uint8_t>(static_cast<const uint8_t *>(p), static_cast<const uint8_t *>(p) + n);
}

// ----------------------------------------------------------------------------- the simulated gpi_dma2 engine
// A watcher pthread over the mock register pages: it advances CHSTATEs on ALLOCATE/START/STOP/RESET commands (the
// CNTXT_0 state nibble is engine-owned: the sim re-asserts its state after the kext rewrites the context word),
// latches the ring bases from the contexts, and on a channel doorbell walks the queued TREs and delivers one
// XFER_COMPLETE event per DMA TRE - written one element past the recycle doorbell address (the initial grant
// base+len-16 therefore lands at the ring base), with the RP register moved to the next write position.
struct GpiSim {
  uint32_t evState = 0, chState = 0;
  uint64_t evBase = 0, chBase = 0, chEngineRp = 0, evWp = 0;
  uint32_t lastChDb = 0, lastEvDb = 0;
  bool rpSeeded = false;
  bool completeSends = true;   // false: the engine stalls (case C, the R3 shape)
  unsigned evCmds[16] = {}, chCmds[16] = {}, treSeen[256] = {};
  uint64_t lastDmaPa = 0, lastDmaRingAddr = 0;
  uint32_t lastDmaLen = 0;
  uint8_t stageCopy[256] = {};
  void reset()
  {
    evState = chState = 0;
    evBase = chBase = chEngineRp = evWp = 0;
    lastChDb = lastEvDb = 0;
    rpSeeded = false;
    completeSends = true;
    memset(evCmds, 0, sizeof evCmds);
    memset(chCmds, 0, sizeof chCmds);
    memset(treSeen, 0, sizeof treSeen);
    lastDmaPa = lastDmaRingAddr = 0;
    lastDmaLen = 0;
    memset(stageCopy, 0, sizeof stageCopy);
  }
};
GpiSim gSim;
std::atomic<bool> gSimRun{false};

uint32_t simRd(uint32_t off) { return *reinterpret_cast<volatile uint32_t *>(gGpi.va + (off - kGpiEeOffset)); }
void simWr(uint32_t off, uint32_t v) { *reinterpret_cast<volatile uint32_t *>(gGpi.va + (off - kGpiEeOffset)) = v; }
// The command registers are write-only on hardware (they read 0): the simulator holds them at a sentinel when idle,
// so any kext write - including ALLOCATE, whose word is 0 - is seen exactly once, then consumed back to the sentinel.
constexpr uint32_t kCmdSentinel = 0x5a5a0000u;

void gpiSimTick()
{
  if (!gGpi.va || gGpii == ~0u) return;
  const uint32_t evCtx = pianogpi::evCntxt0(gGpii), chCtx = pianogpi::chCntxt0(gGpii, 0);
  // A virgin register reads 0, which is also ALLOCATE's word: the first tick may process that spurious ALLOC once -
  // harmless (it only pre-sets the allocated state); every real kext write lands on the sentinel and is seen exactly once.
  auto patchState = [&](uint32_t ctx, uint32_t want) {
    const uint32_t v = simRd(ctx);
    if (((v >> 20) & 0xfu) != want) simWr(ctx, (v & ~(0xfu << 20)) | (want << 20));
  };
  // the ring bases latch when both halves are programmed (host addresses never have a zero half)
  if (!gSim.evBase) {
    const uint32_t lsb = simRd(evCtx + pianogpi::cRingBaseLsb), msb = simRd(evCtx + pianogpi::cRingBaseMsb);
    if (lsb && msb) gSim.evBase = lsb | (uint64_t(msb) << 32);
  }
  if (!gSim.chBase) {
    const uint32_t lsb = simRd(chCtx + pianogpi::cRingBaseLsb), msb = simRd(chCtx + pianogpi::cRingBaseMsb);
    if (lsb && msb) gSim.chBase = lsb | (uint64_t(msb) << 32);
  }
  if (gSim.evBase && !gSim.rpSeeded) {
    gSim.rpSeeded = true;   // the engine's event write pointer starts at the ring base (the zero page would read 0)
    simWr(evCtx + pianogpi::cRingRpLsb, uint32_t(gSim.evBase));
  }
  const uint32_t evc = simRd(pianogpi::evCmd(gGpii));
  if (evc != kCmdSentinel) {
    simWr(pianogpi::evCmd(gGpii), kCmdSentinel);   // the hardware consumed the command
    const uint32_t op = evc >> 24;
    if (op < 16) ++gSim.evCmds[op];
    if (op == pianogpi::chAlloc) gSim.evState = pianogpi::stateAllocated;
    if (op == pianogpi::chReset) gSim.evState = pianogpi::stateNotAllocated;
  }
  const uint32_t chc = simRd(pianogpi::chCmd(gGpii));
  if (chc != kCmdSentinel) {
    simWr(pianogpi::chCmd(gGpii), kCmdSentinel);
    const uint32_t op = chc >> 24;
    if (op < 16) ++gSim.chCmds[op];
    if (op == pianogpi::chAlloc) gSim.chState = pianogpi::stateAllocated;
    if (op == pianogpi::chStart) {
      gSim.chState = pianogpi::stateStarted;
      gSim.chEngineRp = gSim.chBase;
    }
    if (op == pianogpi::chStop) gSim.chState = pianogpi::stateStopped;
    if (op == pianogpi::chReset) {
      gSim.chState = pianogpi::stateNotAllocated;
      gSim.chEngineRp = gSim.chBase;
    }
  }
  // the engine-owned state nibbles must reflect the processed commands immediately (the kext polls them before it
  // programs any ring context)
  patchState(evCtx, gSim.evState);
  patchState(chCtx, gSim.chState);
  if (!gSim.evBase && !gSim.chBase)
    return;   // nothing else can advance before the kext programmed the rings
  const uint32_t evdb = simRd(pianogpi::evDoorbell(gGpii));
  if (evdb != gSim.lastEvDb) {
    gSim.lastEvDb = evdb;
    if (gSim.evBase) {
      const uint64_t db = (gSim.evBase & 0xffffffff00000000ull) | evdb;
      gSim.evWp = db + pianogpi::kElBytes >= gSim.evBase + pianogpi::kEvRingBytes ? gSim.evBase : db + pianogpi::kElBytes;
    }
  }
  const uint32_t chdb = simRd(pianogpi::chDoorbell(gGpii, 0));
  if (chdb != gSim.lastChDb) {
    gSim.lastChDb = chdb;
    if (gSim.chState == pianogpi::stateStarted && gSim.chBase && gSim.evBase) {
      const uint64_t wp = (gSim.chBase & 0xffffffff00000000ull) | chdb;
      auto *ring = reinterpret_cast<uint8_t *>(gSim.chBase);
      while (gSim.chEngineRp != wp) {
        pianogpi::Tre t;
        memcpy(&t, ring + (gSim.chEngineRp - gSim.chBase), sizeof t);
        ++gSim.treSeen[(t.d[3] >> 16) & 0xff];
        const bool wasDma = ((t.d[3] >> 16) & 0xff) == pianogpi::typeDma;
        if (wasDma) {
          gSim.lastDmaRingAddr = gSim.chEngineRp;
          gSim.lastDmaPa = t.d[0] | (uint64_t(t.d[1]) << 32);
          gSim.lastDmaLen = t.d[2] & pianogpi::dmaLen;
          const uint32_t take = gSim.lastDmaLen < sizeof gSim.stageCopy ? gSim.lastDmaLen : sizeof gSim.stageCopy;
          memcpy(gSim.stageCopy, reinterpret_cast<void *>(gSim.lastDmaPa), take);
          if (gSim.completeSends) {
            pianogpi::Event e = {};
            e.ptr = gSim.lastDmaRingAddr;
            e.length = gSim.lastDmaLen;
            e.code = pianogpi::tceEot;
            e.status = 0;
            e.type = pianogpi::evTypeXferComplete;
            e.chid = 0;
            memcpy(reinterpret_cast<uint8_t *>(gSim.evBase) + (gSim.evWp - gSim.evBase), &e, sizeof e);
            gSim.evWp = gSim.evWp + pianogpi::kElBytes >= gSim.evBase + pianogpi::kEvRingBytes ? gSim.evBase
                                                                                               : gSim.evWp + pianogpi::kElBytes;
            simWr(evCtx + pianogpi::cRingRpLsb, uint32_t(gSim.evWp));
          }
        }
        gSim.chEngineRp = gSim.chEngineRp - gSim.chBase + pianogpi::kElBytes >= pianogpi::kChRingBytes
                              ? gSim.chBase
                              : gSim.chEngineRp + pianogpi::kElBytes;
      }
    }
  }
}

void *gpiSimThread(void *)
{
  while (gSimRun.load(std::memory_order_relaxed)) {
    gpiSimTick();
    usleep(100);
  }
  return nullptr;
}

// Wait until the simulator has observed `want` in its lastEvDb (it ticks every ~100 us behind the kext's threads).
void waitEvDb(uint32_t want)
{
  for (int ms = 0; ms < 2000 && gSim.lastEvDb != want; ++ms) usleep(1000);
}
void simSettle() { usleep(30000); }   // let the simulator consume whatever the kext just wrote (teardown commands)

// One booted service: start() with the worker captured, the mock pages mapped and poked, run() on a pthread.
struct Boot {
  PianoIR *d = nullptr;
  pthread_t th = {};
  bool joined = false;
  bool start(bool redGpiSurvey, bool deadGpiWindow = false)
  {
    readArgs();   // piano-ir=1 (gMockPianoIrArg is the caller's)
    d = new PianoIR;
    if (!d->start(nullptr)) return false;
    CHECK(mapRegion(gGcc, kGcc, kGccBytes));
    for (unsigned p = 0; p < kPins; ++p)
      CHECK(mapRegion(gPin[p].page, kTlmm + uint64_t(kGpio[p]) * kTlmmStride, kTlmmStride));
    CHECK(mapRegion(gSe, kSe15, kSe15Bytes));
    CHECK(mapRegion(gQup, kQup2, kQup2Bytes));
    CHECK(mapRegion(gSmmu, kSmmu, kSmmuBytes));
    CHECK(mapRegion(gGpi, kGpi2, kGpi2Bytes));
    // the QUP2 vote word as the board reads it at PianoIR start (ANALYSIS-4): the owners' wrapper bits 0-3 + bit 7
    // held, PianoIR's s7 bit 17 clear until bring-up votes - the vote-own geniClocks refuses a word without the
    // owners' bits (it adds ONLY kOwnVoteBits; a zero word would refuse run() before the survey)
    wr32(gGcc.va + kGccVote, 0x00f1009fu);
    // the SE identity as the tablet reads: SPI firmware, IF_DISABLE=1, idle, 32-bit words, QUP v3 (oversampling 1)
    wr32(gSe.va + 0x004, 0x300a0000u);
    wr32(gSe.va + 0x040, 0u);
    wr32(gSe.va + 0x064, 1u);
    wr32(gSe.va + 0x068, 0x00010100u);
    wr32(gSe.va + 0xe24, (32u << 24) | (16u << 16));
    // the apps SMMU as a working MMU-500: stage 1 + 8 groups, 2 pages + 8 banks, AArch64
    wr32(gSmmu.va + 0x20, (1u << 30) | 8u);
    wr32(gSmmu.va + 0x24, 8u);
    wr32(gSmmu.va + 0x28, 1u << 12);
    // a red survey: every masked GPII already claimed (group 4's refusal shape)
    if (redGpiSurvey)
      for (uint32_t n = 1; n <= 4; ++n)
        for (uint32_t k = 0; k < 2; ++k) simWr(pianogpi::chCntxt0(n, k), pianogpi::stateStarted << 20);
    // the engine's topology word (gpiUp's read-only life check): a live window reads nonzero; deadGpiWindow keeps
    // the zero page (the orphaned-window refusal shape)
    if (!deadGpiWindow) simWr(pianogpi::kHwParam0, 0x30);
    gSim.reset();
    piano_ir_stage = 0;
    CHECK(pthread_create(&th, nullptr, [](void *) -> void * { gWorkerFn(gWorkerArg, 0); return nullptr; }, nullptr) == 0);
    for (int ms = 0; ms < 10000 && piano_ir_stage != 4; ++ms) usleep(1000);
    if (piano_ir_stage != 4) return false;
    // stage 4 is also set before run() finalizes gBusUp/gState: wait for the final readiness string
    char st[256];
    for (int ms = 0; ms < 2000; ++ms) {
      stateLine(st, sizeof st);
      if (strstr(st, "ready") != nullptr) return true;
      usleep(1000);
    }
    return false;
  }
  void sendNec(PianoIrTxOut &out)
  {
    uint32_t nec[IR_NEC_ENTRIES];
    CHECK(ir_nec_frame(0x04, 0x08, nec) == IR_NEC_ENTRIES);
    PianoIrTxIn in;
    memset(&in, 0, sizeof in);
    in.count = IR_NEC_ENTRIES;
    memcpy(in.durationsUs, nec, sizeof nec);
    memset(&out, 0, sizeof out);
    const int e = d->transmit(&in, &out);
    CHECK(e == out.err);
  }
  void stopRun()
  {
    IOLockLock(gLock);
    gStopping = true;
    IOLockWakeup(gLock, &gStopping, false);
    IOLockUnlock(gLock);
    CHECK(pthread_join(th, nullptr) == 0);
    joined = true;
  }
  void finish()
  {
    if (!joined) stopRun();
    d->stop(nullptr);
    d->free();
    delete d;
  }
};

}  // namespace

int main()
{
  pthread_t sim;
  gSimRun.store(true);
  CHECK(pthread_create(&sim, nullptr, gpiSimThread, nullptr) == 0);

  // ---- case A: the red GPII survey -> the survey-only refusal; the refused send writes NOTHING anywhere.
  {
    gMockPianoIrArg = true;
    gMockPianoIrGpiArg = true;   // the opt-in: the red-survey refusal is the shape under test
    Boot boot;
    CHECK(boot.start(true));
    CHECK(!gBusUp && !gGpiUp && gGpii == ~0u);   // the claim is back: no free GPII, nothing written
    char state[256];
    stateLine(state, sizeof state);
    CHECK(strstr(state, "survey only") != nullptr && strstr(state, "no free GPII") != nullptr);
    const std::vector<std::vector<uint8_t>> before = {
        snap((const void *)gGcc.va, kGccBytes),    snap((const void *)gSe.va, kSe15Bytes),
        snap((const void *)gQup.va, kQup2Bytes),   snap((const void *)gSmmu.va, kSmmuBytes),
        snap((const void *)gGpi.va, kGpi2Bytes),   snap((const void *)pinVa(0), kTlmmStride),
        snap((const void *)pinVa(1), kTlmmStride), snap((const void *)pinVa(2), kTlmmStride),
        snap((const void *)pinVa(3), kTlmmStride)};
    PianoIrTxOut out;
    boot.sendNec(out);
    CHECK(out.err == -19 && out.mode == 0 && out.bytes == 0);   // -ENODEV at the gBusUp gate
    CHECK(gTransmits == 1);
    CHECK(memcmp((const void *)gGcc.va, before[0].data(), kGccBytes) == 0);
    CHECK(memcmp((const void *)gSe.va, before[1].data(), kSe15Bytes) == 0);
    CHECK(memcmp((const void *)gQup.va, before[2].data(), kQup2Bytes) == 0);
    CHECK(memcmp((const void *)gSmmu.va, before[3].data(), kSmmuBytes) == 0);
    CHECK(memcmp((const void *)gGpi.va, before[4].data(), kGpi2Bytes) == 0);   // not one gpi-window store
    for (unsigned p = 0; p < kPins; ++p) CHECK(memcmp((const void *)pinVa(p), before[5 + p].data(), kTlmmStride) == 0);
    boot.finish();
    gMockPianoIrArg = false;
    gMockPianoIrGpiArg = false;
  }

  // ---- case B: the mock-GPI full sequence - bring-up, two sends, teardown.
  {
    gMockPianoIrArg = true;
    gMockPianoIrGpiArg = true;   // the GPI opt-in: the lane under test
    Boot boot;
    CHECK(boot.start(false));
    CHECK(gBusUp && gGpiUp && gGpii == 1);   // the GPI lane came up: the survey green, every read-back taken
    char state[256];
    stateLine(state, sizeof state);
    CHECK(strstr(state, "GPI DMA, gpii 1, stream 0x436 bypass") != nullptr);
    // the SE side: the GPI switch exactly per qcom-geni-se.c:431-449, the clock divider 10 from set_clock
    auto se = [&](uint32_t off) { return rd32(gSe.va + off); };
    CHECK(se(SE_GSI_EVENT_EN) == 0xf);
    CHECK(se(SE_GENI_DMA_MODE_EN) == 1);
    CHECK(se(SE_IRQ_EN) == 0);
    CHECK((se(GENI_SER_M_CLK_CFG) & GENI_SER_CLK_EN) && ((se(GENI_SER_M_CLK_CFG) >> GENI_CLK_DIV_SHIFT) & GENI_CLK_DIV_MAX) == 10);
    CHECK((se(SE_GENI_M_IRQ_EN) & (GENI_M_CMD_DONE | GENI_M_TX_FIFO_WATERMARK | GENI_M_RX_FIFO_WATERMARK | GENI_M_RX_FIFO_LAST)) == 0);
    // the wedge vectors stayed cold: no M_CMD0, no TRANS_LEN, no FIFO window word, no watermark, no SE-DMA arm register
    CHECK(se(0x600) == 0 && se(0x26c) == 0 && se(0x700) == 0 && se(0x80c) == 0);   // no M_CMD0/TRANS_LEN/FIFO word/TX watermark
    CHECK(se(0x810) == 13u && se(0x814) == 14u);   // init's geni_se_init RX watermark config (depth 16), untouched after
    for (uint32_t off: {0xc30u, 0xc34u, 0xc38u, 0xc3cu, 0xc4cu, 0xd30u, 0xd34u, 0xd38u, 0xd3cu, 0xd4cu}) CHECK(se(off) == 0);
    // the SMMU: exactly the 0x436 bypass (slot 0 -> bank 6), nothing else written
    auto sm = [&](uint32_t off) { return rd32(gSmmu.va + off); };
    CHECK(sm(0x800) == (0x80000000u | kGpi2Stream));
    CHECK((sm(0xc00) & 0xff) == 6);
    CHECK(sm((2 + 6) * 4096) == 0 && sm(0x1800 + 4 * 6) == 1 && sm(0x1000 + 4 * 6) == 0x10000);
    for (unsigned i = 1; i < 8; ++i) CHECK(sm(0x800 + 4 * i) == 0);
    // the gpi window: the contexts programmed, the scratch carrying seid 7, the channel started
    auto gp = [&](uint32_t off) { return simRd(off); };
    CHECK((gp(pianogpi::evCntxt0(1)) & pianogpi::ev0ChType) == 0x2u);
    CHECK(((gp(pianogpi::chCntxt0(1, 0)) >> 20) & 0xfu) == pianogpi::stateStarted);
    CHECK((gp(pianogpi::chCntxt0(1, 0)) & (pianogpi::c0Dir | pianogpi::c0Proto)) == (pianogpi::c0Dir | 0x2u));
    CHECK(gp(pianogpi::chScratch0(1, 0)) == pianogpi::scratch0(1, 1, kSe15GpiSeid));
    CHECK(gp(pianogpi::chQos(1, 0)) == 1);
    CHECK(gSim.evCmds[pianogpi::chAlloc] >= 1 && gSim.chCmds[pianogpi::chAlloc] >= 1 && gSim.chCmds[pianogpi::chStart] == 1);
    CHECK(gSim.lastEvDb == uint32_t(gEvPa + pianogpi::kEvRingBytes - pianogpi::kElBytes));   // the initial grant
    // the wire the send must produce (the same pipeline transmitLocked uses)
    uint32_t nec[IR_NEC_ENTRIES];
    CHECK(ir_nec_frame(0x04, 0x08, nec) == IR_NEC_ENTRIES);
    IrStream st;
    CHECK(irStreamBuild(nec, IR_NEC_ENTRIES, 0, 0, &st) == 0);
    IrSegment segs[kMaxSegments];
    unsigned nSegs = 0;
    CHECK(irSplitSegments(st, segs, kMaxSegments, &nSegs) == 0 && nSegs == 1);
    uint32_t words[kMaxSegmentBytes / 4u];
    const int synth = irSynthSegment(st, segs[0], words, kMaxSegmentBytes / 4u);
    uint8_t wire[kMaxSegmentBytes];
    irWireBytes(words, unsigned(synth) / 4u, wire);
    // send 1: the burst queues the exact §5 TREs, the completion completes, the mode is 2
    PianoIrTxOut out;
    boot.sendNec(out);
    CHECK(out.err == 0 && out.mode == kPianoIrModeDma && out.bytes == unsigned(synth) && out.cmdDone == 1);
    CHECK(gSim.treSeen[pianogpi::typeConfig0] == 1 && gSim.treSeen[pianogpi::typeGo] == 1 && gSim.treSeen[pianogpi::typeDma] == 1);
    CHECK(gSim.lastDmaLen == unsigned(synth));
    CHECK(memcmp(gSim.stageCopy, wire, sizeof gSim.stageCopy) == 0);
    CHECK(gSim.lastDmaRingAddr == gChPa + 2 * pianogpi::kElBytes);   // the event pointed at the DMA TRE
    CHECK(gChWp == pianogpi::kBurstTres * pianogpi::kElBytes);
    waitEvDb(uint32_t(gEvPa));
    CHECK(gSim.lastEvDb == uint32_t(gEvPa));   // the recycle doorbell: the consumed element's slot
    stateLine(state, sizeof state);
    CHECK(strstr(state, "sends 1") != nullptr && strstr(state, "mode 2") != nullptr);
    // send 2: the ring advanced, the lane stays up
    PianoIrTxOut out2;
    boot.sendNec(out2);
    CHECK(out2.err == 0 && out2.mode == kPianoIrModeDma && out2.bytes == unsigned(synth));
    CHECK(gSim.treSeen[pianogpi::typeDma] == 2 && gSim.lastDmaRingAddr == gChPa + 5 * pianogpi::kElBytes);
    CHECK(gChWp == 2 * pianogpi::kBurstTres * pianogpi::kElBytes);
    CHECK(gBusUp && gGpiUp);
    // teardown: STOP + DE_ALLOC once each, EV RESET + DE_ALLOC, SE_GSI_EVENT_EN 0, everything unmapped
    boot.stopRun();
    simSettle();   // the simulator consumes the teardown commands while the kext's STOP poll waits, and just after
    CHECK(logContains("SE_GSI_EVENT_EN 00000000"));   // the teardown cleared it (the SE page is unmapped by now)
    CHECK(gSim.chCmds[pianogpi::chStop] == 1 && gSim.chCmds[pianogpi::chDealloc] == 1);
    CHECK(gSim.evCmds[pianogpi::chReset] == 1);
    CHECK(!gBusUp && !gGpiUp && gGpii == ~0u && gGpi.va == 0 && gGpiBlock == nullptr);
    boot.finish();
    gMockPianoIrArg = false;
    gMockPianoIrGpiArg = false;
  }

  // ---- case C: the engine never completes -> bounded -ETIMEDOUT, the clean teardown, later sends refuse.
  {
    gMockPianoIrArg = true;
    gMockPianoIrGpiArg = true;   // the opt-in again (case B's reset cleared it)
    Boot boot;
    CHECK(boot.start(false));
    CHECK(gBusUp && gGpiUp);
    gSim.completeSends = false;
    const uint64_t t0 = mach_absolute_time();
    PianoIrTxOut out;
    boot.sendNec(out);
    const uint64_t ms = (mach_absolute_time() - t0) / 1000000;
    CHECK(out.err == kErrTimeout);   // bounded: the poll limit is ~0.25 s of counted polls, never a hang
    CHECK(ms < 3000);
    CHECK(!gBusUp && !gGpiUp && gGpii == ~0u);
    simSettle();
    CHECK(gSim.chCmds[pianogpi::chStop] == 1 && gSim.chCmds[pianogpi::chDealloc] == 1);   // one STOP + one DE_ALLOC
    CHECK(gSim.evCmds[pianogpi::chReset] == 1);   // EV DE_ALLOC is unobservable: the kext unmaps the window microseconds
                                                  // after writing it, inside the same thread continuation
    CHECK(rd32(gSe.va + SE_GSI_EVENT_EN) == 0);
    char state[256];
    stateLine(state, sizeof state);
    CHECK(strstr(state, "timed out") != nullptr);
    PianoIrTxOut out2;
    boot.sendNec(out2);
    CHECK(out2.err == -19 && out2.mode == 0);   // every later send refuses -ENODEV
    boot.finish();
    gMockPianoIrArg = false;
    gMockPianoIrGpiArg = false;
  }

  // ---- case D: the DEFAULT-OFF gate (C175-EARLY-DEATH-RCA §7 fix 1) - piano-ir=1 but piano-ir-gpi ABSENT on the
  // IF_DISABLE=1 engine: the bring-up completes on the c17.4b-proven config-only shape, gpiUp() never runs (the
  // window is not even touched: the mock pages stay zero), gBusUp stays down and a refused send writes NOTHING
  // anywhere - the pad2 early-death instruction (the first gpi-window store) is unreachable by default.
  {
    gMockPianoIrArg = true;   // gMockPianoIrGpiArg stays false: piano-ir-gpi absent, the default
    Boot boot;
    CHECK(boot.start(false));
    CHECK(!gGpiUp && gGpii == ~0u && !gBusUp);   // no GPI claim, no lane, the send gate closed
    char state[256];
    stateLine(state, sizeof state);
    CHECK(strstr(state, "survey only") != nullptr);
    CHECK(strstr(state, "disabled by default (set piano-ir-gpi=1 to opt in)") != nullptr);
    // the refused send: valid NEC in, -ENODEV out, and not one write to any mapped page (no GCC votes, no SE
    // register, no QUP, no SMMU, no pin, and not one gpi-window store - the window never mapped by the kext)
    uint32_t nec[IR_NEC_ENTRIES];
    CHECK(ir_nec_frame(0x04, 0x08, nec) == IR_NEC_ENTRIES);
    const std::vector<std::vector<uint8_t>> before = {
        snap((const void *)gGcc.va, kGccBytes),    snap((const void *)gSe.va, kSe15Bytes),
        snap((const void *)gQup.va, kQup2Bytes),   snap((const void *)gSmmu.va, kSmmuBytes),
        snap((const void *)gGpi.va, kGpi2Bytes),   snap((const void *)pinVa(0), kTlmmStride),
        snap((const void *)pinVa(1), kTlmmStride), snap((const void *)pinVa(2), kTlmmStride),
        snap((const void *)pinVa(3), kTlmmStride)};
    PianoIrTxOut out;
    boot.sendNec(out);
    CHECK(out.err == -19 && out.mode == 0 && out.bytes == 0);   // -ENODEV at the gBusUp gate
    CHECK(gTransmits == 1);
    CHECK(memcmp((const void *)gGcc.va, before[0].data(), kGccBytes) == 0);
    CHECK(memcmp((const void *)gSe.va, before[1].data(), kSe15Bytes) == 0);
    CHECK(memcmp((const void *)gQup.va, before[2].data(), kQup2Bytes) == 0);
    CHECK(memcmp((const void *)gSmmu.va, before[3].data(), kSmmuBytes) == 0);
    CHECK(memcmp((const void *)gGpi.va, before[4].data(), kGpi2Bytes) == 0);   // the zeroed window, untouched
    for (unsigned p = 0; p < kPins; ++p) CHECK(memcmp((const void *)pinVa(p), before[5 + p].data(), kTlmmStride) == 0);
    boot.finish();
    gMockPianoIrArg = false;
  }

  // ---- case E: the opted-in lane refuses a DEAD window before storing anything (C175-EARLY-DEATH-RCA §7 fix 2):
  // piano-ir-gpi=1 but GSI_HW_PARAM_0 reads 0 (the mock pages stay zero) - gpiUp() refuses at the read-only life
  // check, BEFORE the survey/SMMU/ALLOCATE steps: not one write anywhere, and the refusal reason is the state line.
  {
    gMockPianoIrArg = true;
    gMockPianoIrGpiArg = true;
    Boot boot;
    CHECK(boot.start(false, true));   // deadGpiWindow: kHwParam0 stays 0
    CHECK(!gGpiUp && gGpii == ~0u && !gBusUp);
    char state[256];
    stateLine(state, sizeof state);
    CHECK(strstr(state, "survey only") != nullptr && strstr(state, "GPI bring-up refused") != nullptr);
    CHECK(strstr(state, "GSI_HW_PARAM_0 reads 0") != nullptr);
    uint32_t nec[IR_NEC_ENTRIES];
    CHECK(ir_nec_frame(0x04, 0x08, nec) == IR_NEC_ENTRIES);
    const std::vector<std::vector<uint8_t>> before = {
        snap((const void *)gGcc.va, kGccBytes),    snap((const void *)gSe.va, kSe15Bytes),
        snap((const void *)gQup.va, kQup2Bytes),   snap((const void *)gSmmu.va, kSmmuBytes),
        snap((const void *)gGpi.va, kGpi2Bytes),   snap((const void *)pinVa(0), kTlmmStride),
        snap((const void *)pinVa(1), kTlmmStride), snap((const void *)pinVa(2), kTlmmStride),
        snap((const void *)pinVa(3), kTlmmStride)};
    PianoIrTxOut out;
    boot.sendNec(out);
    CHECK(out.err == -19 && out.mode == 0 && out.bytes == 0);
    CHECK(gTransmits == 1);
    CHECK(memcmp((const void *)gGcc.va, before[0].data(), kGccBytes) == 0);
    CHECK(memcmp((const void *)gSe.va, before[1].data(), kSe15Bytes) == 0);
    CHECK(memcmp((const void *)gQup.va, before[2].data(), kQup2Bytes) == 0);
    CHECK(memcmp((const void *)gSmmu.va, before[3].data(), kSmmuBytes) == 0);
    CHECK(memcmp((const void *)gGpi.va, before[4].data(), kGpi2Bytes) == 0);   // not one gpi-window store
    for (unsigned p = 0; p < kPins; ++p) CHECK(memcmp((const void *)pinVa(p), before[5 + p].data(), kTlmmStride) == 0);
    boot.finish();
    gMockPianoIrArg = false;
    gMockPianoIrGpiArg = false;
  }

  gSimRun.store(false);
  pthread_join(sim, nullptr);
  printf("PianoIR GPI host tests: %d checks, %d failures\n", checks, failures);
  return failures != 0;
}
