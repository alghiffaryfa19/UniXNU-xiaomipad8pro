// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of PianoIR.cpp's setPowerState with a mocked map (hostkit/): the ab-0449 data-abort shape
// (host-checks/20261201-pianoir/ANALYSIS.md). PianoIR.cpp is compiled verbatim against the hostkit mocks; the
// rd32/wr32 inline asm reads and writes real host memory through the mocked GCC map, so a kOn that touches the
// bus through the null gGcc.va faults on the host exactly as it does on the tablet (SEGV on 0x52010).
//   case 1: kOn BEFORE run() maps (start() ran, the worker thread stubbed out): no bus access - kOn
//           acknowledges with gBusUp false, the votes untouched (the guard at PianoIR.cpp:857 and the guarded
//           releaseVotes of the failed path are the fix this test pins);
//   case 2: kOff before run() maps: pinsIdle and releaseVotes skipped through their own guards;
//   case 3: the GCC map present: kOn takes the votes (word = kVoteBits, the lock word back to 0), programs the
//           s7 RCG (the mock page holds XO 19.2 MHz's zeros) and turns gBusUp on with gSourceHz = 19200000;
//   case 4: kOff while mapped: releaseVotes runs and clears the vote bits (nothing stays on);
//   case 5: the map unmapped again (run()'s bail-unmap wake): kOn does not touch the bus, gBusUp false.
//   case 6: the FIFO-disabled engine (IF_DISABLE=1, the tablet's state): run() itself executes over the mock
//           register pages (the worker thread captured and joined on a pthread), brings up and surveys
//           config-only, and then leaves gBusUp false with the survey-only state line (ANALYSIS-3's guard:
//           a FIFO command on this engine wedges the machine, so sends refuse at the gBusUp gate); a transmit
//           returns -ENODEV having written NOTHING to any mapped page (the gate precedes every MMIO: no GCC
//           votes, no SE register, no pin write), and the state line still carries the refusal reason after
//           the refused send.
//   c++ -std=c++20 -I tests/hostkit -I .. -I ../../PianoTouch -I ../../PianoDwc3 -I ../../include
//       setpower_host.cpp geni_spi.host.o -o setpower_host   (GeniSpi.c compiled separately, same flags)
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
#include "IrEncoders.h"   // the NEC frame of case 6 (a C header, static inline: the kext itself does not encode)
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
  explicit HostMap(uint64_t n) : bytes(static_cast<uint8_t *>(calloc(1, n))) { ++gMockMaps; }
  ~HostMap() override { std::free(bytes); }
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
  explicit HostBuffer(IOByteCount n) : bytes(static_cast<uint8_t *>(calloc(1, n))), length(n) {}
  ~HostBuffer() override { std::free(bytes); }
  uint64_t getPhysicalSegment(IOByteCount, IOByteCount *contiguous, IOOptionBits) override {
    *contiguous = length;
    return reinterpret_cast<uint64_t>(bytes);
  }
  void *getBytesNoCopy() override { return bytes; }
};

struct HostPlatform : IOPlatformExpert {};
HostPlatform gPlatform;

}  // namespace

uint64_t IOMemoryMap::getVirtualAddress() { return 0; }
IODeviceMemory *IODeviceMemory::withRange(uint64_t, uint64_t length) {
  return new HostDevice(length);   // kIOMapAnywhere: the mock map's own zero-filled buffer is the region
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
IOByteCount IOMemoryDescriptor::getLength() { return 0; }
size_t IOMemoryDescriptor::readBytes(IOByteCount, void *, size_t) { return 0; }
size_t IOMemoryDescriptor::writeBytes(IOByteCount, const void *, size_t) { return 0; }

void IOLog(const char *format, ...) {
  va_list ap;
  va_start(ap, format);
  vfprintf(stderr, format, ap);
  fputc('\n', stderr);
  va_end(ap);
}
void IODelay(unsigned) {}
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

// piano-ir=1 for the run()-driven case (case 6); unset for the rest (the kext's readArgs sees what this returns).
static bool gMockPianoIrArg = false;
bool PE_parse_boot_argn(const char *name, void *buf, int size) {
  if (gMockPianoIrArg && name && strcmp(name, "piano-ir") == 0 && buf && size == int(sizeof(uint64_t))) {
    *static_cast<uint64_t *>(buf) = 1;
    return true;
  }
  return false;
}

thread_t current_thread() { return nullptr; }
// start()'s worker is NOT started here: the function is captured, and case 6 runs it on a real pthread so the
// service's own run() (the guard's site) executes against the mock register pages.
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
int sysctl_out_mock(struct sysctl_req *, const void *, size_t) { return 0; }
struct sysctl_oid sysctl__machdep_children;

// ---------------------------------------------------------------------------------------------- the kext TU
// The kext TU compiles under its own recipe (build-native-kext.py, which drops -Wno-unused-parameter); the
// host flags keep every other warning an error.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-parameter"
#include "../PianoIR.cpp"
#pragma clang diagnostic pop
using namespace pianoir;

// PianoA830's contribution: the GCC branch vote lock word (PianoIR.cpp's extern).
extern "C" volatile uint32_t sm8750_gcc_vote_owner = 0;

namespace {

// The mock GCC page of the map the test maps (case 3): all zeros, i.e. votes clear, branches reading "on"
// (branchOn(0) is true - CLK_OFF clear), the s7 RCG at the XO 19.2 MHz setting.
uint32_t &voteWord() { return *reinterpret_cast<uint32_t *>(gGcc.va + kGccVote); }

PianoIR *startedService()
{
  auto *d = new PianoIR;
  if (!d->start(nullptr)) return nullptr;   // gLock allocated, powerJoined_, the worker stubbed: run() unmapped
  return d;
}

// A mapped page's bytes, for the zero-MMIO memcmp of case 6.
std::vector<uint8_t> snap(const void *p, size_t n)
{
  return std::vector<uint8_t>(static_cast<const uint8_t *>(p), static_cast<const uint8_t *>(p) + n);
}

}  // namespace

int main()
{
  // Case 1: kOn before run() maps. On the fixed kext: no bus access, acknowledged with gBusUp false and the
  // votes untouched. Pre-fix, this exact call faults on 0 + kGccVote (the ab-0449 abort).
  {
    PianoIR *d = startedService();
    CHECK(d != nullptr);
    IOReturn r = d->setPowerState(pianopower::kOn, nullptr);
    CHECK(r == pianopower::kAckNow);
    CHECK(!gBusUp);
    CHECK(gSourceHz == 0);
    CHECK(sm8750_gcc_vote_owner == 0);
    CHECK(piano_ir_stage == 0);
    d->free();   // the last release's free (IOLockFree): keeps the host run leak-clean
    delete d;
  }
  // Case 2: kOff before run() maps: the same guards keep pinsIdle and releaseVotes off the bus.
  {
    PianoIR *d = startedService();
    IOReturn r = d->setPowerState(pianopower::kOff, nullptr);
    CHECK(r == pianopower::kAckNow);
    CHECK(!gBusUp);
    CHECK(sm8750_gcc_vote_owner == 0);
    d->free();
    delete d;
  }
  // Case 3: the GCC map present: kOn brings the bus up (the votes, the s7 clock) - the working path unchanged.
  {
    PianoIR *d = startedService();
    CHECK(mapRegion(gGcc, kGcc, kGccBytes));
    CHECK(gGcc.va != 0);
    IOReturn r = d->setPowerState(pianopower::kOn, nullptr);
    CHECK(r == pianopower::kAckNow);
    CHECK(gBusUp);
    CHECK(gSourceHz == 19200000);
    CHECK((voteWord() & kVoteBits) == kVoteBits);
    CHECK(sm8750_gcc_vote_owner == 0);
    // Case 4: kOff while mapped: the votes are given back (nothing stays on), gBusUp off.
    r = d->setPowerState(pianopower::kOff, nullptr);
    CHECK(r == pianopower::kAckNow);
    CHECK(!gBusUp);
    CHECK(voteWord() == 0);
    unmapRegion(gGcc);
    d->free();
    delete d;
  }
  // Case 5: the map unmapped again (run()'s bail-unmap, PianoIR.cpp:736): the next wake's kOn must not touch
  // the bus through the now-null gGcc.va.
  {
    PianoIR *d = startedService();
    CHECK(mapRegion(gGcc, kGcc, kGccBytes));
    unmapRegion(gGcc);
    IOReturn r = d->setPowerState(pianopower::kOn, nullptr);
    CHECK(r == pianopower::kAckNow);
    CHECK(!gBusUp);
    CHECK(gSourceHz == 0);
    CHECK(sm8750_gcc_vote_owner == 0);
    d->free();
    delete d;
  }
  // Case 6: the FIFO-disabled engine (IF_DISABLE=1, the tablet's state): the service's own run() executes over
  // mock register pages, brings up config-only and leaves gBusUp false with the survey-only state line; a
  // transmit refuses -ENODEV with zero MMIO anywhere (the gBusUp gate precedes every access), and the reason
  // survives the refused send.
  {
    gMockPianoIrArg = true;
    readArgs();                                 // gArgs.level = 1: sends may be attempted (the decision gate passes)
    PianoIR *d = startedService();
    CHECK(d != nullptr);
    CHECK(gWorkerFn != nullptr);
    // The register pages, mapped before run() so the poked SE identity is what geniUp's read_info sees
    // (mapRegion is idempotent: run()/geniUp() reuse these maps). GCC zeros: votes clear, branches reading on,
    // the s7 RCG at XO 19.2 MHz. The SE reads as the tablet does: SPI firmware, IF_DISABLE=1, idle.
    CHECK(mapRegion(gGcc, kGcc, kGccBytes));
    for (unsigned p = 0; p < kPins; ++p)
      CHECK(mapRegion(gPin[p].page, kTlmm + uint64_t(kGpio[p]) * kTlmmStride, kTlmmStride));
    CHECK(mapRegion(gSe, kSe15, kSe15Bytes));
    wr32(gSe.va + 0x004, 0x300a0000u);                    // QUPV3_HW_VER_REG: major 3, minor 10
    wr32(gSe.va + 0x040, 0u);                             // SE_GENI_STATUS: idle
    wr32(gSe.va + 0x064, 1u);                             // GENI_IF_DISABLE_RO: the FIFO interface disabled
    wr32(gSe.va + 0x068, 0x00010100u);                    // GENI_FW_REVISION_RO: protocol 1 (SPI)
    wr32(gSe.va + 0xe24, (32u << 24) | (16u << 16));      // SE_HW_PARAM_0: 32-bit words, TX FIFO depth 16
    // run() on a real pthread (it ends sleeping on gStopping; the join below breaks it out)
    pthread_t th;
    CHECK(pthread_create(&th, nullptr, [](void *) -> void * { gWorkerFn(gWorkerArg, 0); return nullptr; }, nullptr) == 0);
    for (int ms = 0; ms < 10000 && piano_ir_stage != 4; ++ms) usleep(1000);
    CHECK(piano_ir_stage == 4);                 // bring-up completed: the survey ran, the engine is configured
    CHECK(gSpi.info.fifo_disabled == 1);        // the mock engine reads as the tablet does
    CHECK(!gBusUp);                             // THE GUARD: geniUp succeeded, IF_DISABLE=1, the bus stays down
    char state[256];
    stateLine(state, sizeof state);
    CHECK(strstr(state, "survey only") != nullptr && strstr(state, "GPI-DMA") != nullptr);
    CHECK(voteWord() == 0);                     // bring-up left no vote behind (geniUp's release, nothing stays on)
    // The refused send: valid NEC in, -ENODEV out, and not one write to any mapped page (no GCC votes, no SE
    // register - no M_CMD0, no FIFO word, no TRANS_LEN - no QUP, no SMMU, no pin).
    uint32_t nec[IR_NEC_ENTRIES];
    CHECK(ir_nec_frame(0x04, 0x08, nec) == IR_NEC_ENTRIES);
    const std::vector<std::vector<uint8_t>> before = {
        snap((const void *)gGcc.va, kGccBytes),  snap((const void *)gSe.va, kSe15Bytes),
        snap((const void *)gQup.va, kQup2Bytes), snap((const void *)gSmmu.va, kSmmuBytes),
        snap((const void *)pinVa(0), kTlmmStride), snap((const void *)pinVa(1), kTlmmStride),
        snap((const void *)pinVa(2), kTlmmStride), snap((const void *)pinVa(3), kTlmmStride)};
    PianoIrTxIn in;
    PianoIrTxOut out;
    memset(&in, 0, sizeof in);
    memset(&out, 0, sizeof out);
    in.count = IR_NEC_ENTRIES;
    memcpy(in.durationsUs, nec, sizeof nec);
    const int e = d->transmit(&in, &out);
    CHECK(e == -19 && out.err == -19);          // kErrNodev from transmitLocked's gBusUp gate
    CHECK(out.bytes == 0 && out.mode == 0);     // nothing ran
    CHECK(gTransmits == 1);                     // the attempt was counted
    CHECK(memcmp((const void *)gGcc.va, before[0].data(), kGccBytes) == 0);
    CHECK(memcmp((const void *)gSe.va, before[1].data(), kSe15Bytes) == 0);
    CHECK(memcmp((const void *)gQup.va, before[2].data(), kQup2Bytes) == 0);
    CHECK(memcmp((const void *)gSmmu.va, before[3].data(), kSmmuBytes) == 0);
    for (unsigned p = 0; p < kPins; ++p) CHECK(memcmp((const void *)pinVa(p), before[4 + p].data(), kTlmmStride) == 0);
    stateLine(state, sizeof state);
    CHECK(strstr(state, "survey only") != nullptr);   // the refusal reason survives the refused send
    // Break run() out of its sleep loop: PianoIR::thread tears down (the votes released, the maps gone).
    IOLockLock(gLock);
    gStopping = true;
    IOLockWakeup(gLock, &gStopping, false);
    IOLockUnlock(gLock);
    CHECK(pthread_join(th, nullptr) == 0);
    CHECK(!gBusUp);
    CHECK(gGcc.va == 0);                        // the worker's teardown unmapped (the mock pages are gone)
    d->stop(nullptr);                           // frees gFifoStaging (geniUp's allocation)
    d->free();
    delete d;
    gMockPianoIrArg = false;
    gWorkerFn = nullptr;
  }
  printf("PianoIR setPowerState host: %d checks, %d failures\n", checks, failures);
  return failures != 0;
}
