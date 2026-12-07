// SPDX-License-Identifier: GPL-2.0-or-later
// PianoDpu B1b in the kernel (piano-dpu=2; docs/drivers/dpu.md sections 4.2, 6 and 8): DpuFlip.h's Hw (the MDSS/DPU block mapped
// once; the apps SMMU's page 0 and the DPU bank's page, stores only to that bank; the MDSS SPI 83 through ArmCpu with PianoIrq.h's
// storm guard; the table memory; the surfaces' wired pages and their cacheable aliases; level 3's test pattern), the boot arguments,
// the ladder on the survey's thread, the watch while a surface is on the panel, and the "PianoDpuFlip" platform function.
//   piano-dpu-flip=N      absent default 4 (the installed step); 1: the boot framebuffer's addresses flushed again, 3 times;
//                         2: + the boot framebuffer 64 rows
//                         lower for 2 s and back; 3: + the DPU's SMMU bank in place (identity + windows), a test pattern through
//                         window 0 for 2 s, the fault status after a minute, the bank back as found; 4: the bank in place and the
//                         flips served to NativeGopDisplay. 5 first shows the DMA4 test cursor. 0 clamps to 1 as before.
//   piano-dpu-irq=0       CTL_FLUSH polled every ~1 ms instead of the vsync interrupt (default 1)
//   piano-dpu-clean=N     0 never clean a surface's rows from the CPU caches, 1 (default) through a cacheable alias when one can be
//                         made, 2 refuse a surface without one
//   piano-dpu-clean-skip=1  use the strict WC-only policy. A verified backing gets one whole-backing clean through the DRAM aperture.
//                         absent default 1 at piano-dpu-flip=4; =0 keeps the full-clean control
//   piano-dpu-flush=MASK  the CTL_FLUSH bits of a flip (default 0: the pipes' own bits)
//   piano-dpu-underrun=0  an underrun does not revert (default 1)
//   piano-dpu-latch=MS    the latch timeout (default 50, 10..500)
//   piano-dpu-latch-2stage=1  use adaptive polling when the vsync IRQ is unavailable (default 1)
//   piano-dpu-clean-threads=N  the clean of a flip (the same DC CVAC over the same lines, then DSB) split over N threads, 1..8
//                         (absent default 4, the installed value; 0 clamps to 1: the flip's thread alone, as before); a band whose
//                         thread does not start is cleaned by the flip's;
//                         at piano-dpu-flip=4 also machdep.piano_dpu_clean_threads (root writes 1..8 at run time: one boot compares)
//   piano-dpu-flip-ring=1 at piano-dpu-flip=4: one record per latched new surface (time, INTF1 frame and line before the flush and
//                         after the latch, the latch wait) in a ring of 8192, read through machdep.piano_dpu_flip_ring (read only,
//                         any user: tooling/native/piano-frametime reads it for the panel-side present cadence); absent default 1
//                         (the installed value); =0: off, nothing allocated, no register read added to a flip
//   piano-dpu-cadence=S   a "cadence N:" line every S s of flips: latched-flip intervals, the clean, the latch wait (default 0: off)
//   piano-dpu-watch=S     the fault/underrun check while a surface is on the panel (default 10, 0 off; nothing wakes while the boot
//                         framebuffer is)
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOEventSource.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <libkern/libkern.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSString.h>
#include <kern/clock.h>
#include <kern/cpu_data.h>
#include <kern/thread.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/sysctl.h>
#include <vm/memory_types.h>
#include "DpuFlip.h"
#include "DpuFlipKernel.h"
#include "DpuDpKernel.h"
#include "../common/PianoIrq.h"

extern "C" task_t kernel_task;
extern "C" volatile int32_t piano_dpu_stage;
extern "C" uint64_t gPhysBase, gPhysSize;
extern "C" vm_offset_t phystokv_range(uint64_t pa, vm_size_t *length);
extern "C" boolean_t pmap_valid_page(ppnum_t pn);
extern "C" unsigned pmap_cache_attributes(ppnum_t pn);

class IOSurface;
#if PIANO_DPU_IOSURFACE_CACHE_MODE
uint32_t ioSurfaceCacheMode(const IOSurface *) __asm("__ZNK9IOSurface12getCacheModeEv");
#endif
uint32_t ioSurfaceUnlockSeed(const IOSurface *) __asm("__ZNK9IOSurface13getUnlockSeedEv");
IOMemoryDescriptor *ioSurfaceMemory(const IOSurface *) __asm("__ZNK9IOSurface19getMemoryDescriptorEv");

extern "C" bool native_adreno_display_lease_current(OSObject *,const PianoDpuDirectRequest *);

namespace pianodpu {
namespace {

using pianoirq::dsb;
using pianoirq::rd32;
using pianoirq::wr32;   // a store from a general register, never wzr (the trapped SMMU)

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  char line[640];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  IOLog("PianoDpu: %s\n", line);
}

void stage(int32_t value, const char *what)
{
  piano_dpu_stage = value;
  note("%s %d: %s", value < 0 ? "FAILED at stage" : "stage", value < 0 ? -value : value, what);
}

// The CPU caches over [p, p + n) cleaned to the point of coherency by VA (DC CVAC: what the DPU and the SMMU's walker read is in
// memory; a read-permission operation, so a read-only alias takes it), then DSB.
void cleanRange(const void *p, size_t n)
{
  uint64_t ctr;
  __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
  const uintptr_t line = uintptr_t(4) << ((ctr >> 16) & 15), end = reinterpret_cast<uintptr_t>(p) + n;
  for (uintptr_t a = reinterpret_cast<uintptr_t>(p) & ~(line - 1); a < end; a += line) __asm__ volatile("dc cvac, %0" ::"r"(a) : "memory");
  dsb();
}

// piano-dpu-clean-threads: band i (1..n-1) of a clean on its own kernel thread; the flip's thread cleans band 0 and waits for the
// others (DpuCadence.h cleanBand). Each band ends with its own DSB on its own CPU (cleanRange), before its completion is counted under
// gCleanLock; the flip's thread takes the lock after the count reached 0 and issues one more DSB before it programs the DPU. The bands
// cover every line of the range exactly once, so the result is the single thread's: every line of the range at the point of coherency.
constexpr unsigned kMaxCleanThreads = 8;
IOLock *gCleanLock = nullptr;
struct CleanBandWork {
  const uint8_t *p;
  size_t n;
  unsigned *pending;   // under gCleanLock
};
void cleanBandMain(void *arg, wait_result_t)
{
  CleanBandWork *w = static_cast<CleanBandWork *>(arg);
  cleanRange(w->p, w->n);
  unsigned *pending = w->pending;   // w lives on the waiting thread's stack: not touched after the count
  IOLockLock(gCleanLock);
  --*pending;
  IOLockWakeup(gCleanLock, (event_t)pending, false);
  IOLockUnlock(gCleanLock);
  thread_terminate(current_thread());
}
uint64_t gCleanSplits = 0, gCleanInline = 0;
uint32_t *gCleanThreadsLive[2] = {};   // the Hw's and the flipper's copies (the summary prints the flipper's)
int cleanThreadsSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  int value = gCleanThreadsLive[0] ? int(__atomic_load_n(gCleanThreadsLive[0], __ATOMIC_ACQUIRE)) : 1;
  const int err = sysctl_handle_int(oidp, &value, 0, req);
  if (err || !req->newptr) return err;
  if (value < 1) value = 1;
  if (value > int(kMaxCleanThreads)) value = int(kMaxCleanThreads);
  if (!gCleanLock) value = 1;
  for (uint32_t *p : gCleanThreadsLive)
    if (p) __atomic_store_n(p, uint32_t(value), __ATOMIC_RELEASE);
  note("clean threads now %d (machdep.piano_dpu_clean_threads)", value);
  return 0;
}
struct sysctl_oid gCleanThreadsOid;
bool gCleanThreadsRegistered = false;
// Registered once at piano-dpu-flip=4 for the boot (a kext of the collection is never unloaded).
void registerCleanThreadsSysctl(uint32_t *hw, uint32_t *cfg)
{
  gCleanThreadsLive[0] = hw;
  gCleanThreadsLive[1] = cfg;
  if (gCleanThreadsRegistered) return;
  bzero(&gCleanThreadsOid, sizeof gCleanThreadsOid);
  gCleanThreadsOid.oid_parent = &sysctl__machdep_children;
  gCleanThreadsOid.oid_number = OID_AUTO;
  gCleanThreadsOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gCleanThreadsOid.oid_name = "piano_dpu_clean_threads";
  gCleanThreadsOid.oid_handler = cleanThreadsSysctl;
  gCleanThreadsOid.oid_fmt = "I";
  gCleanThreadsOid.oid_descr = "PianoDpu flip clean threads (1..8)";
  gCleanThreadsOid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gCleanThreadsOid);
  gCleanThreadsRegistered = true;
}
void cleanSplit(const uint8_t *p, size_t n, unsigned threads)
{
  if (threads > kMaxCleanThreads) threads = kMaxCleanThreads;
  if (threads < 2 || !gCleanLock || n < (size_t(1) << 20)) {
    cleanRange(p, n);
    return;
  }
  uint64_t ctr;
  __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
  const uint64_t line = uint64_t(4) << ((ctr >> 16) & 15);
  // Bands of whole lines from the aligned start (the same lines cleanRange's loop visits).
  const uintptr_t start = reinterpret_cast<uintptr_t>(p) & ~(uintptr_t(line) - 1);
  const uint64_t bytes = reinterpret_cast<uintptr_t>(p) + n - start;
  CleanBandWork work[kMaxCleanThreads];
  unsigned pending = 0;   // under gCleanLock
  for (unsigned i = 1; i < threads; ++i) {
    const Band b = cleanBand(bytes, i, threads, line);
    work[i] = CleanBandWork{reinterpret_cast<const uint8_t *>(start + b.begin), size_t(b.end - b.begin), &pending};
    if (!work[i].n) continue;
    IOLockLock(gCleanLock);
    ++pending;
    IOLockUnlock(gCleanLock);
    thread_t t = nullptr;
    if (kernel_thread_start(cleanBandMain, &work[i], &t) == KERN_SUCCESS) {
      thread_deallocate(t);
    } else {
      IOLockLock(gCleanLock);
      --pending;
      IOLockUnlock(gCleanLock);
      ++gCleanInline;
      cleanRange(work[i].p, work[i].n);
    }
  }
  const Band b0 = cleanBand(bytes, 0, threads, line);
  cleanRange(reinterpret_cast<const uint8_t *>(start + b0.begin), size_t(b0.end - b0.begin));
  IOLockLock(gCleanLock);
  while (pending) IOLockSleep(gCleanLock, (event_t)&pending, THREAD_UNINT);
  IOLockUnlock(gCleanLock);
  dsb();
  ++gCleanSplits;
}

IOMemoryMap *mapIo(uint64_t pa, uint64_t bytes)
{
  IODeviceMemory *m = IODeviceMemory::withRange(pa, bytes);
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  return map;
}

uint64_t nowUs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000;
}

// K11 #6: the vsync clients (NativeGopDisplay's GOP vblank and DP head ticks, PianoDpuVblankFunction). A slot holds the
// client's provider-less IOInterruptEventSource (its owner keeps it alive and disarms before it leaves the work loop)
// and the TOP INTR vsync bits it asked for; the SPI 83 handler triggers it on each of its bits. Two slots: the panel's
// instance (INTF1) and the DP head's (INTF0) can be armed at once.
constexpr unsigned kVblankClients = 2;
struct VblankClient {
  IOInterruptEventSource *volatile source;
  volatile uint32_t bits;
  uint64_t *timestamp;
};
VblankClient gVblankClients[kVblankClients];

// Review 2026-12-02 F3: the IRQ-safe gate over this table, made on the first (dis)arm (thread context; the handler only ever
// reads it). An IOSimpleLock with the local interrupts off — the pattern of PianoWifi80211.h's gate and PianoA830.cpp's log
// lock: sound in the primary interrupt context (the handler) and in the caller's work-loop context (vblankFunction), and the
// section is a table store, a register RMW or interruptOccurred (PianoIrq.h: safe in this context), bounded and never slept in.
// The SPI 83 handler holds it across the load of an entry and the trigger of its source together, so the atomic loads alone
// are no longer the whole story: no (dis)arm tears a source down under a dispatch in flight, and a disarm returns only once
// no dispatch into this source remains — the owner's remove-from-work-loop and release then have nothing in flight to race.
// Lock order: the transaction lock outermost, the gate inside it (vblankFunction); the handler takes only the gate and never
// waits on the transaction lock, so the two cannot deadlock.
IOSimpleLock *volatile gVblankGate = nullptr;
IOSimpleLock *vblankGate()
{
  IOSimpleLock *gate = __atomic_load_n(&gVblankGate, __ATOMIC_ACQUIRE);
  if (gate) return gate;
  IOSimpleLock *fresh = IOSimpleLockAlloc();
  if (!fresh) return nullptr;
  if (__atomic_compare_exchange_n(&gVblankGate, &gate, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return fresh;
  IOSimpleLockFree(fresh);   // a loser: the winner's gate stands, and the CAS left it in `gate`
  return gate;
}

uint32_t vblankClientBits()
{
  uint32_t m = 0;
  for (auto &c : gVblankClients) m |= __atomic_load_n(&c.bits, __ATOMIC_ACQUIRE);
  return m;
}

// The clients whose bit is in `bits`, their sources triggered: the gate held (the handler, and the (dis)arm's ordering with
// it). Nothing is torn down while this runs and nothing can be until it returns — the (dis)arm waits on the same gate.
void fireVblankClients(uint32_t bits)
{
  for (auto &c : gVblankClients)
    if (IOInterruptEventSource *s = __atomic_load_n(&c.source, __ATOMIC_ACQUIRE))
      if (__atomic_load_n(&c.bits, __ATOMIC_ACQUIRE) & bits) {
        if (c.timestamp)
          __atomic_store_n(c.timestamp, mach_absolute_time(), __ATOMIC_RELEASE);
        s->interruptOccurred(nullptr, nullptr, 0);
      }
}

// A window owns the surface and wired backing. Only the legacy policy makes a copyback alias.
struct Cookie {
  OSObject *surface;
  IOMemoryDescriptor *memory;
  IOMemoryMap *alias;
  OSObject *producerLease;
  bool prepared;
  unsigned references = 1;   // window, plus any in-flight readouts
};

bool aperturePage(uint64_t pa)
{
  return page_size == 4096 && !(pa & 4095) && pa >= gPhysBase &&
         gPhysSize >= 4096 && pa - gPhysBase <= gPhysSize - 4096 &&
         pmap_valid_page(ppnum_t(pa >> 12));
}

// The 4 KiB pages of md (at most max); false with why when a segment is not 4 KiB aligned or there are too many.
bool listPages(IOMemoryDescriptor *md, uint64_t *pages, unsigned max, unsigned *count, const char **why)
{
  const uint64_t length = md->getLength();
  unsigned n = 0;
  for (uint64_t off = 0; off < length;) {
    const uint64_t remaining = length - off;
    IOByteCount seg = 0;
    const addr64_t pa = md->getPhysicalSegment(off, &seg, kIOMemoryMapperNone);
    if (!pa || !seg) {
      *why = "no physical segment";
      return false;
    }
    if ((pa & 0xfffu) || (seg < remaining && (seg & 0xfffu))) {
      *why = "a segment not 4 KiB aligned";
      return false;
    }
    const uint64_t span = seg < remaining ? seg : remaining;
    const uint64_t pageCount = 1 + (span - 1) / 4096;
    if (pageCount > max - n) {
      *why = "more pages than a window";
      return false;
    }
    const uint64_t lastPage = (pageCount - 1) * 4096;
    if (lastPage > UINT64_MAX - pa) {
      *why = "physical segment address overflow";
      return false;
    }
    for (uint64_t i = 0; i < pageCount; ++i) pages[n++] = pa + i * 4096;
    off += span;
  }
  *count = n;
  if (!n) *why = "empty";
  return n != 0;
}

// ------------------------------------------------------------------------------------------------------------- the Hw
class KernelHw {
 public:
  // The MDSS block (0xae00000) and the DPU behind it, one mapping: kMdss .. kMdp + kMdpBytes.
  uintptr_t mdss = 0;
  // The apps SMMU: page 0 (IDR0/IDR2) and the DPU bank's page (the only page ever stored to).
  uintptr_t smmu0 = 0, smmu1 = 0, bank = 0;
  uint32_t bankOff = 0;
  uint64_t stores = 0, smmuStores = 0, refusedStores = 0;
  uint32_t cleanPolicy = 1;   // piano-dpu-clean
  bool cleanSkip = false;
  uint32_t cleanThreads = 1;  // piano-dpu-clean-threads
  uint64_t readOnlyPrepares = 0;   // surfaces prepared kIODirectionOut because their own direction was refused
  // The vsync interrupt.
  pianoirq::SpiLine line{};
  pianoirq::Waiter waiter{};
  pianoirq::MissGuard miss = pianoirq::missGuard(3);
  volatile uint32_t sticky = 0;
  uint32_t seen = 0;
  bool attached = false;

  uint32_t rd(uint64_t pa)
  {
    if (!mdss || (pa & 3u) || pa < kMdss || pa > kMdp + kMdpBytes - 4) return 0xffffffffu;
    return rd32(mdss + uintptr_t(pa - kMdss));
  }
  void wr(uint64_t pa, uint32_t v)
  {
    if (!mdss || (pa & 3u) || pa < kMdp || pa > kMdp + kMdpBytes - 4) {   // MDSS top is read only here; nothing outside the DPU
      ++refusedStores;
      return;
    }
    wr32(mdss + uintptr_t(pa - kMdss), v);
    ++stores;
  }
  void barrier() { dsb(); }
  uint32_t smmuRd(uint32_t off)
  {
    if (off & 3u) return 0xffffffffu;
    if (smmu0 && off < 0x1000) return rd32(smmu0 + off);
    if (smmu1 && off >= 0x1000 && off < 0x2000) return rd32(smmu1 + off - 0x1000);
    if (bank && off >= bankOff && off - bankOff < 0x1000) return rd32(bank + (off - bankOff));
    return 0xffffffffu;
  }
  void smmuWr(uint32_t off, uint32_t v)
  {
    if (!bank || (off & 3u) || off < bankOff || off - bankOff >= 0x1000) {   // the route (SMR, S2CR, CBAR, CBA2R) and other banks: never
      ++refusedStores;
      return;
    }
    wr32(bank + (off - bankOff), v);
    dsb();
    ++smmuStores;
  }
  void smmuWr64(uint32_t off, uint64_t v)
  {
    if (!bank || (off != bankOff + smmu::kTlbival && off != bankOff + smmu::kTlbiipas2l)) {
      ++refusedStores;
      return;
    }
    const uintptr_t reg = bank + off - bankOff;
    __asm__ volatile("str %x0, [%1]" : : "r"(v), "r"(reg) : "memory");
    ++smmuStores;
  }
  uint64_t nowUs() { return pianodpu::nowUs(); }
  void delayUs(uint32_t us) { IODelay(us); }
  void sleepMs(uint32_t ms) { IOSleep(ms); }

  static void handler(void *context)
  {
    KernelHw *h = static_cast<KernelHw *>(context);
    const uint32_t bits = flip::serviceIrq([h](uint64_t pa) { return h->rd(pa); },
                                           [h](uint64_t pa, uint32_t v) { wr32(h->mdss + uintptr_t(pa - kMdss), v); });
    dsb();
    if (bits) {
      __atomic_fetch_or(&h->sticky, bits, __ATOMIC_RELEASE);
      h->waiter.kick();
      // K11 #6: an armed client's vsync bit triggers its source (its action runs on its work loop). Review 2026-12-02 F3: the
      // gate covers the load of an entry and the trigger together, so a (dis)arm cannot tear a source down under this
      // dispatch and waits for it to return; the gate is made on the first (dis)arm, in thread context, never allocated here.
      // No gate (the alloc failed) cannot have clients: arms are refused without it (fail-closed, Codex review 2026-12-02
      // P1 #4), so the table is empty here and there is no dispatch — the ungated fallback is gone.
      if (bits & vblankClientBits()) {
        if (IOSimpleLock *gate = __atomic_load_n(&gVblankGate, __ATOMIC_ACQUIRE)) {
          const IOInterruptState irq = IOSimpleLockLockDisableInterrupt(gate);
          fireVblankClients(bits);
          IOSimpleLockUnlockEnableInterrupt(gate, irq);
        }
      }
      return;
    }
    if (h->line.stray()) h->waiter.kick();   // a storm: the line is off at the GIC now, the waits poll
  }
  void attachIrq()
  {
    const uint32_t id = pianoirq::intid(flip::kSpiMdss);
    const IOReturn r = line.attach(id, false, &KernelHw::handler, this);
    const uint32_t rb = line.readback;
    attached = r == kIOReturnSuccess;
    note("vsync: SPI %u (INTID %u, level) %s (%#x): readback %#x (group 1 %u, enabled %u, edge %u, priority %#x), router %#llx; %s",
         flip::kSpiMdss, id, attached ? "attached" : "NOT attached", r, rb, rb & 1, (rb >> 1) & 1, (rb >> 2) & 1, (rb >> 8) & 0xff,
         (unsigned long long)line.router, attached ? "INTF1's vsync wakes a latch wait, enabled only while a flush is pending"
                                                   : "CTL_FLUSH polled instead");
  }
  bool irqLive() const { return attached && line.live() && !miss.dead; }
  uint32_t clientVsync() const { return vblankClientBits(); }   // the bits a PianoDpuVblank client owns (K11 #6)
  void irqMiss()
  {
    if (miss.dead) return;
    if (miss.miss())
      note("vsync: %u waits of 10 ms in a row with no interrupt (SPI 83 count %llu, %llu strays): polled from now on", miss.run,
           (unsigned long long)line.count(), (unsigned long long)line.strays);
  }
  void irqDelivered() { miss.delivered(); }
  uint64_t irqCount() const { return attached ? line.count() : 0; }
  uint32_t takeIrqBits() { return __atomic_exchange_n(&sticky, 0u, __ATOMIC_ACQ_REL); }
  void vsyncArm() { seen = waiter.now(); }
  bool waitVsync(uint32_t us)
  {
    if (!irqLive()) {
      IOSleep(1);
      return false;
    }
    const uint32_t ms = (us + 999) / 1000;
    const bool woke = waiter.wait(seen, ms ? ms : 1);
    seen = waiter.now();
    return woke;
  }

  void sleepLatchPollUs(uint32_t us)
  {
    if (assert_wait_timeout_with_leeway(reinterpret_cast<event_t>(this), THREAD_UNINT,
                                        TIMEOUT_URGENCY_SYS_CRITICAL | TIMEOUT_URGENCY_LEEWAY, us, 0,
                                        NSEC_PER_USEC) == THREAD_WAITING)
      thread_block(THREAD_CONTINUE_NULL);
  }

  void clean(const void *p, size_t n) { cleanRange(p, n); }

  // The tables: one physically contiguous, cacheable buffer (cleaned after every write), kept for the boot.
  IOBufferMemoryDescriptor *tableMemory = nullptr, *guardMemory = nullptr;
  bool contiguous(IOBufferMemoryDescriptor *&bmd, uint64_t bytes, uint64_t *pa)
  {
    if (!bmd)
      bmd = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous) |
                                                                          IOOptionBits(kIOMemoryMapperNone), bytes, 16384);
    if (!bmd) return false;
    IOByteCount length = 0;
    *pa = bmd->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
    return *pa && !(*pa & 0x3fffu) && length >= bytes && bmd->getBytesNoCopy();
  }
  bool allocTables(uint64_t **cpu, uint64_t *pa)
  {
    if (!contiguous(tableMemory, smmu::kTableBytes, pa)) return false;
    *cpu = static_cast<uint64_t *>(tableMemory->getBytesNoCopy());
    return true;
  }
  bool allocGuard(uint64_t *pa)
  {
    if (!contiguous(guardMemory, 16384, pa)) return false;
    bzero(guardMemory->getBytesNoCopy(), 16384);
    cleanRange(guardMemory->getBytesNoCopy(), 16384);
    return true;
  }

  uint64_t surfaceLength(const PianoDpuFlipRequest &r)
  {
    IOMemoryDescriptor *md = OSDynamicCast(IOMemoryDescriptor, static_cast<OSObject *>(r.memory));
    return md ? md->getLength() : 0;
  }
  bool surfaceMap(const PianoDpuFlipRequest &r, uint64_t *pages, unsigned max, unsigned *count, void **cookie, const char **why,
                  void *producerLease = nullptr, bool cursor = false)
  {
    IOMemoryDescriptor *md = OSDynamicCast(IOMemoryDescriptor, static_cast<OSObject *>(r.memory));
    OSObject *surface = static_cast<OSObject *>(r.surface);
    if (!md || !surface) {
      *why = "not an IOMemoryDescriptor";
      return false;
    }
    // The memory's own direction, read-only only when that is refused (PianoDpuFlipClient.h, pianoPrepareSurface): a first prepare of
    // kIODirectionOut would mark WindowServer's frame "prepared read only" while its window keeps it, and NativeGopDisplay's copy of
    // it could not be prepared any more (2026-11-15: black copies for the rest of the boot after the first flips).
    const PianoPrepared how = pianoPrepareSurface(
        [md](bool readOnly) { return md->prepare(readOnly ? kIODirectionOut : kIODirectionNone) == kIOReturnSuccess; });
    if (how == pianoPrepareNone) {
      *why = "prepare failed";
      return false;
    }
    if (!cursor && how == pianoPrepareReadOnly && readOnlyPrepares++ < 4)
      note("flip: a %llux%llu surface's memory could not be prepared with its own direction (prepared read-only elsewhere?): prepared "
           "read-only (%llu so far)", (unsigned long long)r.width, (unsigned long long)r.height, (unsigned long long)readOnlyPrepares);
    if (!listPages(md, pages, max, count, why)) {
      md->complete();
      return false;
    }
    Cookie *c = static_cast<Cookie *>(IOMallocZero(sizeof(Cookie)));
    if (!c) {
      md->complete();
      *why = "no memory";
      return false;
    }
    c->surface = surface;
    c->memory = md;
    c->prepared = true;
    c->references = 1;
    c->producerLease = static_cast<OSObject *>(producerLease);
    if (c->producerLease) c->producerLease->retain();
    if (!cursor && cleanPolicy && !cleanSkip && !producerLease) {
      c->alias = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly | kIOMapCopybackCache);
      if (!c->alias) {
        static bool told;
        if (!told) note("flip: a cacheable alias of a %llux%llu surface was refused (piano-dpu-clean=%u)", (unsigned long long)r.width,
                        (unsigned long long)r.height, cleanPolicy);
        told = true;
      }
    }
    surface->retain();
    md->retain();
    *cookie = c;
    return true;
  }
  bool surfaceClean(void *cookie, uint64_t offset, uint64_t bytes)
  {
    Cookie *c = static_cast<Cookie *>(cookie);
    if (!c->alias) return false;
    const uint64_t length = c->alias->getLength();
    if (offset > length || bytes > length - offset) return false;
    cleanSplit(reinterpret_cast<const uint8_t *>(c->alias->getVirtualAddress() + offset), size_t(bytes),
               __atomic_load_n(&cleanThreads, __ATOMIC_ACQUIRE));
    return true;
  }
  uint32_t surfaceCacheMode(void *cookie)
  {
#if PIANO_DPU_IOSURFACE_CACHE_MODE
    const Cookie *c = static_cast<Cookie *>(cookie);
    const auto *surface = c->surface->metaCast("IOSurface");
    return surface ? ioSurfaceCacheMode(reinterpret_cast<const IOSurface *>(surface)) : 0;
#else
    return 0;
#endif
  }
  flip::CleanPages surfaceAttributes(const uint64_t *pages, unsigned count)
  {
    return flip::cachePages(count, [&](unsigned i) { return pages[i] & smmu::kOutMask; },
                            [](uint64_t pa, unsigned &attr) {
                              if (!aperturePage(pa)) return false;
                              attr = pmap_cache_attributes(ppnum_t(pa >> 12));
                              return true;
                            }, VM_WIMG_MASK, VM_WIMG_WCOMB);
  }
  bool surfaceDirectClean(const uint64_t *ptes, unsigned count, uint64_t bytes, uint64_t offset = 0)
  {
    for (unsigned i = 0; i < count; ++i) {
      const uint64_t pa = ptes[i] & smmu::kOutMask;
      if (!aperturePage(pa)) return false;
      const unsigned mode = pmap_cache_attributes(ppnum_t(pa >> 12)) & VM_WIMG_MASK;
      if (mode != VM_WIMG_COPYBACK && mode != VM_WIMG_WCOMB) return false;
    }
    if (!surfaceCleanPhysical(ptes, offset, bytes)) return false;
    barrier();
    return true;
  }
  bool surfaceDirectProducer(const PianoDpuDirectRequest &r)
  {
    return native_adreno_display_lease_current(static_cast<OSObject *>(r.lease),&r);
  }
  bool surfaceDirectCurrent(const PianoDpuFlipRequest &r, uint32_t seed)
  {
    const auto *surface = static_cast<OSObject *>(r.surface)->metaCast("IOSurface");
    const auto *io = reinterpret_cast<const IOSurface *>(surface);
    return io && ioSurfaceMemory(io) == r.memory && ioSurfaceUnlockSeed(io) == seed;
  }
  bool surfaceBackingCurrent(const PianoDpuFlipRequest &r)
  {
    const auto *surface = static_cast<OSObject *>(r.surface)->metaCast("IOSurface");
    const auto *io = reinterpret_cast<const IOSurface *>(surface);
    return io && ioSurfaceMemory(io) == r.memory;
  }
  bool surfaceCleanPhysical(const uint64_t *ptes, uint64_t offset, uint64_t bytes)
  {
    if (offset > smmu::kSlotBytes || bytes > smmu::kSlotBytes - offset) return false;
    // Use the same wired pages the DPU sees. The DRAM aperture is used solely for maintenance.
    // Bound each contiguous run and finish its DSB on the issuing CPU.
    while (bytes) {
      const uint64_t index = offset >> 12, inPage = offset & 4095;
      const uint64_t page = ptes[index] & smmu::kOutMask;
      if (!aperturePage(page)) return false;
      vm_size_t run = bytes < 4096 - inPage ? bytes : 4096 - inPage;
      for (unsigned i = 1; i < 64 && run < bytes; ++i) {
        const uint64_t next = ptes[index + i] & smmu::kOutMask;
        if (next != page + uint64_t(i) * 4096 || !aperturePage(next)) break;
        run += bytes - run < 4096 ? bytes - run : 4096;
      }
      const vm_offset_t va = phystokv_range(page + inPage, &run);
      if (!va || !run || run > bytes || run > UINTPTR_MAX - va) return false;
      disable_preemption();
      cleanRange(reinterpret_cast<const void *>(va), run);
      enable_preemption();
      offset += run;
      bytes -= run;
    }
    return true;
  }
  void surfaceRelease(void *cookie)
  {
    Cookie *c = static_cast<Cookie *>(cookie);
    if (!c || __atomic_sub_fetch(&c->references, 1, __ATOMIC_ACQ_REL)) return;
    if (c->alias) c->alias->release();
    if (c->prepared) c->memory->complete();   // a complete's direction only carries its error/valid flags: none here
    c->memory->release();
    c->surface->release();
    if (c->producerLease) c->producerLease->release();
    IOFree(c, sizeof(Cookie));
  }

  // Level 3: 3200x2136 'BGRA' at row 12800, eight vertical bars (white yellow cyan green magenta red blue black, NativeGopDisplay's
  // native-gop-display-bars), a 16-pixel white border, a 256x256 black-and-white checker of 32-pixel squares at the top left inside it.
  bool testBuffer(uint64_t *pages, unsigned max, unsigned *count, void **cookie, bool cursor = false)
  {
    static const uint32_t bars[8] = {0xffffffff, 0xffffff00, 0xff00ffff, 0xff00ff00, 0xffff00ff, 0xffff0000, 0xff0000ff, 0xff000000};
    const uint32_t width = cursor ? 128 : kPanelWidth, height = cursor ? 128 : kPanelHeight;
    const uint64_t bytes = uint64_t(width) * height * 4;
    IOBufferMemoryDescriptor *b = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut, (bytes + 16383) & ~16383ull, 16384);
    if (!b) return false;
    uint32_t *px = static_cast<uint32_t *>(b->getBytesNoCopy());
    for (uint32_t y = 0; y < height; ++y)
      for (uint32_t x = 0; x < width; ++x) {
        uint32_t v = bars[x * 8 / width];
        if (cursor) {
          if (x >= 40 && x < 88 && y >= 40 && y < 88) v = 0; // transparent hole
          else v = ((x / 16 + y / 16) & 1) ? 0xff101010 : 0xffffffff;
        } else if (x < 16 || y < 16 || x >= width - 16 || y >= height - 16) v = 0xffffffff;
        else if (x < 16 + 256 && y < 16 + 256) v = (((x - 16) / 32 + (y - 16) / 32) & 1) ? 0xff000000 : 0xffffffff;
        px[size_t(y) * width + x] = v;
      }
    cleanRange(px, size_t(bytes));
    const char *why = nullptr;
    if (b->prepare(kIODirectionOut) != kIOReturnSuccess) {
      b->release();
      return false;
    }
    Cookie *c = static_cast<Cookie *>(IOMallocZero(sizeof(Cookie)));
    if (!c || !listPages(b, pages, max, count, &why)) {
      if (why) note("flip %u: the test buffer: %s", cursor ? 5u : 3u, why);
      if (c) IOFree(c, sizeof(Cookie));
      b->complete(kIODirectionOut);
      b->release();
      return false;
    }
    b->retain();   // as surface and as memory: two references, as surfaceRelease drops them
    *c = Cookie{b, b, nullptr, nullptr, true};
    *cookie = c;
    return true;
  }

  void note(const char *fmt, ...) __attribute__((format(printf, 2, 3)))
  {
    char text[640];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    IOLog("PianoDpu: %s\n", text);
  }
};

constinit KernelHw gHw;
constinit flip::Flipper<KernelHw> gFlipper(gHw);
IOLock *volatile gLock;
const OSSymbol *volatile gSymbol;
volatile bool gServing;            // step 4 ready: requests go to the engine (else refused without the lock)
bool gPanelPaused;                 // under gLock: no flips or watch while timing is stopped
IOInterruptEventSource *gScaleClient;  // under gLock, detached before the IOMFB work loop removes it
uint64_t gPanelEpoch;              // under gLock: invalidate readers across complete panel cycles
pianoirq::Waiter gWatch;           // the watch thread's wake-up: a surface came on the panel
IOService *gOwner;
constinit dp::DmaArena gDpArena;
IOBufferMemoryDescriptor *gDpTables;
IOBufferMemoryDescriptor *gDpFrames[dp::kSlotCount];
struct DpRoute {
  unsigned group;
  uint32_t smr, s2cr;
};
DpRoute gDpRoutes[2];

struct DpSmmuIo {
  uint32_t rd(uint32_t off) { return gHw.smmuRd(off); }
  void wr(uint32_t off, uint32_t v) { gHw.smmuWr(off, v); }
  void wr64(uint32_t off, uint64_t v) { gHw.smmuWr64(off, v); }
  void delayUs(unsigned us) { gHw.delayUs(us); }
  void barrier() { gHw.barrier(); }
  void clean(const void *p, size_t n) { gHw.clean(p, n); }
};

bool dpBankFormatMatches(const smmu::BankPlan &plan, DpSmmuIo &io)
{
  return io.rd(smmu::cbarOffset(plan.bank)) == plan.cbar && io.rd(smmu::cba2rOffset(plan.bank)) == plan.cba2r;
}

bool reserveDpDma(const smmu::Tables &primary)
{
  DpSmmuIo io;
  uint64_t pa = 0;
  if (!dpBankFormatMatches(gFlipper.plan, io) || !gHw.contiguous(gDpTables, dp::kDmaTableBytes, &pa)) return false;
  return gDpArena.reserve(primary, static_cast<uint64_t *>(gDpTables->getBytesNoCopy()), pa, cleanRange);
}

// From sm8750.dtsi: MDSS has the SID 0x800 match with mask 0x2.
// Accept separate entries only if both SIDs resolve unambiguously to the
// same translating bank that primary B1b will use.
bool sharedMdssRoute(const SmmuSurvey &survey)
{
  if (survey.error || survey.more) return false;
  int bank = -1;
  const uint16_t streams[] = {kStreamDpu, uint16_t(kStreamDpu | 2u)};
  for (unsigned i = 0; i < 2; ++i) {
    const SmmuEntry *entry = nullptr;
    for (unsigned j = 0; j < survey.count; ++j) {
      const auto &candidate = survey.found[j];
      if (!smrCovers(candidate.smr, streams[i])) continue;
      if (entry) return false;
      entry = &candidate;
    }
    if (!entry || !entry->bank.read || ((entry->s2cr >> 16) & 3u)) return false;
    const int index = entry->s2cr & 0xffu;
    if (bank >= 0 && bank != index) return false;
    bank = index;
    gDpRoutes[i] = {entry->group, entry->smr, entry->s2cr};
  }
  return true;
}

// The external path can only use the exact bank configuration published by
// the primary owner. Reads and leaf edits share the primary transaction lock.
bool dpBankOwned(DpSmmuIo &io)
{
  if (!gFlipper.sharedContext || !gFlipper.smmuOn) return false;
  for (const auto &route : gDpRoutes)
    if (io.rd(smmu::smrOffset(route.group)) != route.smr || io.rd(smmu::s2crOffset(route.group)) != route.s2cr)
      return false;
  const auto &plan = gFlipper.plan;
  if (!dpBankFormatMatches(plan, io)) return false;
  const auto expected = smmu::wantRegs(plan, gFlipper.found, gFlipper.tables.pa);
  const auto live = smmu::readBank(io, plan.cb);
  return live.ttbr0lo == expected.ttbr0lo && live.ttbr0hi == expected.ttbr0hi && live.sctlr == expected.sctlr &&
         live.tcr == expected.tcr && live.tcr2 == expected.tcr2 && live.mair0 == expected.mair0 &&
         live.mair1 == expected.mair1;
}

bool dpBankHealthy(DpSmmuIo &io)
{
  return gFlipper.state == flip::State::ready && !gFlipper.quarantined() &&
         dpBankOwned(io) && !(io.rd(gFlipper.plan.cb + smmu::kFsr) & smmu::kFsrFaults);
}

bool completeDpFrame(unsigned slot)
{
  auto *&memory = gDpFrames[slot];
  if (!memory) return true;
  if (memory->complete(kIODirectionOut) != kIOReturnSuccess) return false;
  memory->release();
  memory = nullptr;
  return true;
}

// The boot loader's table memory for the walk of a bank it translates (piano-dpu-smmu=3): pages mapped on demand, read only.
struct TablePage {
  uint64_t pa;
  IOMemoryMap *map;
};
TablePage gTablePages[16];
unsigned gTablePageCount;
uint64_t tableLoad64(uint64_t pa)
{
  if (pa & 7u) return 0;
  const uint64_t base = pa & ~0xfffull;
  uintptr_t va = 0;
  for (unsigned i = 0; i < gTablePageCount && !va; ++i)
    if (gTablePages[i].pa == base) va = uintptr_t(gTablePages[i].map->getVirtualAddress());
  if (!va && gTablePageCount < 16) {
    IOMemoryMap *map = mapIo(base, 0x1000);
    if (map) {
      gTablePages[gTablePageCount++] = {base, map};
      va = uintptr_t(map->getVirtualAddress());
    }
  }
  if (!va) return 0;
  return uint64_t(rd32(va + uintptr_t(pa & 0xfff))) | uint64_t(rd32(va + uintptr_t(pa & 0xfff) + 4)) << 32;
}

void publish(const char *what)
{
  if (!gOwner) return;
  OSString *s = OSString::withCString(what);
  if (s) {
    gOwner->setProperty("piano-dpu-b1b", s);
    s->release();
  }
}

}  // namespace

IOReturn scanoutRead(PianoDpuScanoutRequest *request, PianoDpuScanoutDiagnostics *diagnostics)
{
  if (!request || !request->read) return kIOReturnBadArgument;
  IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  if (!lock) return kIOReturnNotFound;   // no flip engine
  if (!IOLockTryLock(lock)) {
    if (diagnostics) diagnostics->busy = PianoDpuScanoutBusy::initialLock;
    return kIOReturnBusy;
  }
  if (gPanelPaused || gFlipper.needsNativeCopy() || flipPresentationQuarantined()) {
    IOLockUnlock(lock);
    return kIOReturnOffline;
  }

  const auto target = gFlipper.current;
  const auto state = gFlipper.state;
  const auto generation = [] { return gFlipper.st.flips + gFlipper.st.reshows + gFlipper.st.toBoot; };
  const auto sample = [] {
    const auto &t = gFlipper.current;
    const auto &st = gFlipper.st;
    return PianoDpuScanoutSample{true, t.surface, t.base, t.stride, uint32_t(gFlipper.state), st.flips, st.reshows, st.toBoot};
  };
  const uint64_t before = generation();
  const uint64_t panelEpoch = gPanelEpoch;
  if (diagnostics) diagnostics->before = sample();
  const int shown = gFlipper.slots.shown;
  Cookie *cookie = nullptr;
  uint64_t offset = 0;
  const bool settled = gFlipper.slots.pending < 0 && !gFlipper.directUncertain;
  if (settled && target.surface && state == flip::State::ready && unsigned(shown) < smmu::kSlots)
    cookie = static_cast<Cookie *>(gFlipper.slots.slot[shown].cookie);
  if (cookie) {
    offset = target.base - smmu::slotIova(unsigned(shown));
    __atomic_add_fetch(&cookie->references, 1, __ATOMIC_RELAXED);
  }
  const bool boot = settled && flip::sameTarget(target, flip::Target{});
  IOLockUnlock(lock);
  if (!cookie && !boot) return kIOReturnNotReadable;

  IOMemoryMap *map = cookie ? cookie->alias : nullptr;
  IOMemoryMap *temporary = nullptr;
  if (cookie && !map) {
    temporary = cookie->memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly);
    map = temporary;
  }
  request->error = request->read(request->context, cookie ? cookie->surface : nullptr, map, offset, target.stride);
  if (temporary) temporary->release();
  gHw.surfaceRelease(cookie);
  if (request->error) return kIOReturnSuccess;

  if (!IOLockTryLock(lock)) {
    if (diagnostics) diagnostics->busy = PianoDpuScanoutBusy::finalLock;
    return kIOReturnBusy;
  }
  const bool stable = !gPanelPaused && !gFlipper.needsNativeCopy() && panelEpoch == gPanelEpoch && !flipPresentationQuarantined() &&
                      gFlipper.slots.pending < 0 && !gFlipper.directUncertain && state == gFlipper.state &&
                      before == generation() && flip::sameTarget(target, gFlipper.current);
  if (diagnostics) {
    diagnostics->after = sample();
    if (!stable) diagnostics->busy = PianoDpuScanoutBusy::changed;
  }
  IOLockUnlock(lock);
  return stable ? kIOReturnSuccess : kIOReturnBusy;
}

// The flip and slice workers share CTL_FLUSH. Hold this lock from staging through the latch.
IOLock *flipTransactionLock()
{
  IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  if (lock) return lock;
  IOLock *fresh = IOLockAlloc();
  if (!fresh) return nullptr;
  if (__atomic_compare_exchange_n(&gLock, &lock, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return fresh;
  IOLockFree(fresh);
  return lock;
}

namespace dp {

IOReturn dpDmaHealth(bool wait)
{
  IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  if (!lock) return kIOReturnNotReady;
  if (wait) IOLockLock(lock);
  else if (!IOLockTryLock(lock)) return kIOReturnBusy;
  DpSmmuIo io;
  const bool healthy = dpBankHealthy(io);
  IOLockUnlock(lock);
  return healthy ? kIOReturnSuccess : kIOReturnOffline;
}

bool mapDpDma(unsigned slot, uint32_t bytes, void *&pixels)
{
  pixels = nullptr;
  if (slot >= kSlotCount || !bytes || bytes > kMaxPages * kDmaPage) return false;
  auto *lock = flipTransactionLock();
  if (!lock) return false;
  const unsigned pages = (bytes + kDmaPage - 1) / kDmaPage;
  const size_t listBytes = pages * sizeof(uint64_t);
  auto *list = static_cast<uint64_t *>(IOMallocData(listBytes));
  const IOOptionBits options = IOOptionBits(kIODirectionOut) | IOOptionBits(kIOMemoryMapperNone);
  auto *memory = list ? IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, options,
                                                                    pages * kDmaPage, kDmaPage) : nullptr;
  void *cpu = memory ? memory->getBytesNoCopy() : nullptr;
  const bool pinned = cpu && memory->prepare(kIODirectionOut) == kIOReturnSuccess;
  bool mapped = false;
  if (pinned) {
    unsigned count = 0;
    const char *why = nullptr;
    const bool listed = listPages(memory, list, pages, &count, &why);
    bzero(cpu, pages * kDmaPage);
    IOLockLock(lock);
    DpSmmuIo io;
    if (!gDpFrames[slot]) {
      gDpFrames[slot] = memory;
      memory = nullptr;
      const auto asid = smmu::installedAsid(gFlipper.found.ttbr0hi);
      mapped = listed && count == pages && dpBankHealthy(io) && gDpArena.map(slot, list, count, gFlipper.plan, asid, io);
      if (!mapped && !gDpArena.owns(slot)) completeDpFrame(slot);
    }
    IOLockUnlock(lock);
  }
  if (memory) {
    if (pinned) memory->complete(kIODirectionOut);
    memory->release();
  }
  if (list) IOFreeData(list, listBytes);
  if (mapped) pixels = cpu;
  return mapped;
}

bool retireDpDma(bool fetchRetired)
{
  IOLock *lock = flipTransactionLock();
  if (!lock || !fetchRetired) return false;
  IOLockLock(lock);
  DpSmmuIo io;
  bool mapped = false;
  for (unsigned slot = 0; slot < kSlotCount; ++slot) mapped |= gDpArena.owns(slot);
  const auto asid = smmu::installedAsid(gFlipper.found.ttbr0hi);
  bool ok = !mapped || (dpBankOwned(io) && gDpArena.retire(fetchRetired, gFlipper.plan, asid, io));
  if (ok)
    for (unsigned slot = 0; slot < kSlotCount; ++slot)
      ok &= completeDpFrame(slot);
  IOLockUnlock(lock);
  return ok;
}

void cleanDpDma(const void *p, size_t bytes) { cleanRange(p, bytes); }

}  // namespace dp

void flipInvalidateCleanEpochs()
{
  gFlipper.invalidateCleanEpochs();
  gFlipper.invalidateLatchAnchor();
}

void flipSetFramePeriodUs(uint32_t us)
{
  gFlipper.framePeriodUs = us;   // caller holds the flip transaction lock (the latch waits read it under it)
}

uint32_t flipPendingUnderruns(bool clear)
{
  const uint32_t bits = clear ? __atomic_fetch_and(&gHw.sticky, ~flip::kUnderrunBits, __ATOMIC_ACQ_REL)
                              : __atomic_load_n(&gHw.sticky, __ATOMIC_ACQUIRE);
  return bits & flip::kUnderrunBits;
}

bool flipDirectBusy()
{
  return gFlipper.directBusy();  // caller holds the flip transaction lock
}

bool flipPresentationQuarantined()
{
  return gFlipper.quarantined();
}

void flipQuarantinePresentation()
{
  gFlipper.quarantine();
}

bool flipClearCursor()
{
  return gFlipper.clearCursor();  // caller holds the flip transaction lock
}

bool flipPanelBegin(bool requireShadow)
{
  IOLock *lock = flipTransactionLock();
  if (!lock) return false;
  IOLockLock(lock);
  if (flipPresentationQuarantined() || gFlipper.needsNativeCopy() || (requireShadow && flipDirectBusy()) || !flipClearCursor()) {
    IOLockUnlock(lock);
    return false;
  }
  gPanelPaused = true;   // drain the current flip, then reject new ones while the panel worker runs
  ++gPanelEpoch;
  flipInvalidateCleanEpochs();
  IOLockUnlock(lock);
  return true;
}

void flipPanelEnd(bool paused)
{
  if (IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE)) {
    IOLockLock(lock);
    gPanelPaused = paused;
    IOLockUnlock(lock);
    gWatch.kick();
  }
}

// The driver never calls into the family under the DPU transaction lock.
// Posting its event source is ordered with detach by the same lock.
static void notifyScaleClient()
{
  if (gScaleClient)
    gScaleClient->interruptOccurred(nullptr, nullptr, 0);
}

IOReturn scaleRecoveryFunction(void *operation, void *eventSource)
{
  IOLock *lock = flipTransactionLock();
  if (!lock) return kIOReturnNoResources;
  IOLockLock(lock);
  auto *source = static_cast<IOInterruptEventSource *>(eventSource);
  IOReturn result = kIOReturnSuccess;
  switch (PianoDpuScaleRecovery(reinterpret_cast<uintptr_t>(operation))) {
  case PianoDpuScaleRecovery::attach:
    if (!source || (gScaleClient && gScaleClient != source)) {
      result = kIOReturnBadArgument;
    } else {
      gScaleClient = source;
      if (gFlipper.needsNativeCopy() || gFlipper.quarantined()) notifyScaleClient();
    }
    break;
  case PianoDpuScaleRecovery::detach:
    if (source == gScaleClient) gScaleClient = nullptr;
    break;
  case PianoDpuScaleRecovery::status:
    if (gFlipper.quarantined()) result = kIOReturnOffline;
    else if (gFlipper.needsNativeCopy()) result = kIOReturnNotReady;
    break;
  case PianoDpuScaleRecovery::complete:
    if (source != gScaleClient || !source) result = kIOReturnBadArgument;
    else if (gPanelPaused) result = kIOReturnBusy;
    else if (!gFlipper.finishNativeCopy()) {
      result = kIOReturnOffline;
      notifyScaleClient();
    }
    break;
  default:
    result = kIOReturnBadArgument;
    break;
  }
  IOLockUnlock(lock);
  return result;
}

bool flipFunction(const OSSymbol *name, void *request, void *handoff, IOReturn *result)
{
  const OSSymbol *ours = __atomic_load_n(&gSymbol, __ATOMIC_ACQUIRE);
  if (!name || !ours || !name->isEqualTo(ours)) return false;
  PianoDpuFlipRequest *r = static_cast<PianoDpuFlipRequest *>(request);
  *result = kIOReturnSuccess;
  const auto kind = reinterpret_cast<uintptr_t>(handoff);
  const bool direct = kind == kPianoDpuFlipDirect;
  const bool scale = kind == kPianoDpuScalePrepare || kind == kPianoDpuScalePresent;
  if (kind == kPianoDpuFlipCursor) {
    if (!r || r->size < sizeof(PianoDpuCursorRequest) || r->version != kPianoDpuCursorVersion) {
      *result = kIOReturnBadArgument;
      return true;
    }
    auto &cursor = *static_cast<PianoDpuCursorRequest *>(request);
    IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
    IOLockLock(lock);
    const bool before = gFlipper.watching();
    if (cursor.op == PianoDpuCursorOp::update && gPanelPaused)
      cursor.result = PianoDpuCursorResult::paused;
    else if (cursor.op != PianoDpuCursorOp::update || __atomic_load_n(&gServing, __ATOMIC_ACQUIRE))
      gFlipper.requestCursor(cursor);
    cursor.usingBoot = !gFlipper.quarantined() && !gFlipper.current.surface;
    const bool after = gFlipper.watching();
    if (gFlipper.state != flip::State::ready) __atomic_store_n(&gServing, false, __ATOMIC_RELEASE);
    if (gFlipper.quarantined()) {
      *result = kIOReturnOffline;
      notifyScaleClient();
    }
    IOLockUnlock(lock);
    if (after && !before) gWatch.kick();
    return true;
  }
  const uint32_t version = direct ? kPianoDpuDirectVersion : scale ? kPianoDpuScaleVersion : kPianoDpuFlipVersion;
  if (!r || r->size < (direct ? sizeof(PianoDpuDirectRequest) : sizeof(PianoDpuFlipRequest)) || r->version != version) {
    if (r && r->size >= sizeof(PianoDpuFlipRequest)) r->result = kPianoDpuFlipVersionMismatch;
    *result = kIOReturnBadArgument;
    return true;
  }
  const auto quarantined = [&] {
    r->result = kPianoDpuFlipIndeterminate;
    r->latchUs = r->workUs = 0;
    *result = kIOReturnOffline;
    return true;
  };
  if (flipPresentationQuarantined()) return quarantined();
  if (!__atomic_load_n(&gServing, __ATOMIC_ACQUIRE) && !gFlipper.needsNativeCopy()) {
    if (flipPresentationQuarantined()) return quarantined();
    r->result = r->surface || direct || scale ? kPianoDpuFlipOff : kPianoDpuFlipShown;
    r->latchUs = r->workUs = 0;
    return true;
  }
  IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  IOLockLock(lock);
  if (flipPresentationQuarantined()) {
    IOLockUnlock(lock);
    return quarantined();
  }
  if (gFlipper.needsNativeCopy()) {
    r->result = kPianoDpuFlipPaused;
    r->latchUs = r->workUs = 0;
    IOLockUnlock(lock);
    return true;
  }
  if (!__atomic_load_n(&gServing, __ATOMIC_ACQUIRE) || (scale && !gScaleClient)) {
    r->result = r->surface || direct || scale ? kPianoDpuFlipOff : kPianoDpuFlipShown;
    r->latchUs = r->workUs = 0;
    IOLockUnlock(lock);
    return true;
  }
  if (gPanelPaused) {
    r->result = kPianoDpuFlipPaused;
    r->latchUs = r->workUs = 0;
    IOLockUnlock(lock);
    return true;
  }
  const bool before = gFlipper.watching();
  if (direct)
    gFlipper.requestDirect(*static_cast<PianoDpuDirectRequest *>(request));
  else if (scale)
    gFlipper.requestScale(*r, kind == kPianoDpuScalePrepare);
  else
    gFlipper.request(*r, kind == kPianoDpuFlipProducerComplete);
  const bool after = gFlipper.watching();
  if (gFlipper.state != flip::State::ready) __atomic_store_n(&gServing, false, __ATOMIC_RELEASE);
  if (gFlipper.quarantined()) {
    *result = kIOReturnOffline;
    notifyScaleClient();
  }
  IOLockUnlock(lock);
  if (after && !before) gWatch.kick();
  return true;
}

// K11 #6: the vsync clients' (dis)arm (PianoDpuVblankFunction). The transaction lock around the INTR_EN writes keeps
// them ordered with the flipper's vsyncOn/vsyncOff; the caller's work loop may wait for a latch in flight (bounded by
// the latch timeout). False from the arm when the vsync interrupt is not live: the caller keeps its software timer.
bool vblankFunction(void *p1, void *p2, void *p3, IOReturn *result)
{
  auto *r = static_cast<PianoDpuVblankRequest *>(p1);
  if (!r || r->size < sizeof(PianoDpuVblankRequest) || r->version != kPianoDpuVblankVersion) {
    if (result) *result = kIOReturnBadArgument;
    return true;
  }
  if (result) *result = kIOReturnSuccess;
  r->outLive = gHw.irqLive() && __atomic_load_n(&gServing, __ATOMIC_ACQUIRE) ? 1u : 0u;
  auto *source = static_cast<IOInterruptEventSource *>(p2);
  if (r->arm && (!r->outLive || !source)) {
    if (result) *result = r->outLive ? kIOReturnBadArgument : kIOReturnOffline;
    return true;
  }
  IOLock *lock = flipTransactionLock();
  if (!lock) {   // no flip engine: nothing serves vsyncs
    r->outLive = 0;
    if (result) *result = kIOReturnOffline;
    return true;
  }
  IOLockLock(lock);
  // Review 2026-12-02 F3: the IRQ gate over the client table, taken inside the transaction lock (the handler holds it across
  // the load of an entry and the trigger and never waits on the transaction lock, so this order cannot deadlock). The table
  // mutation is then ordered with the dispatch: an arm publishes a whole entry the handler can trigger, and a disarm returns
  // only after any in-flight trigger of this source has finished — the owner's remove-from-work-loop and release (NativeGopDisplay's
  // stop) run after this call, with no dispatch left to race. Fail-closed (Codex review 2026-12-02 P1 #4): an arm without a
  // gate (the IOSimpleLockAlloc failed) is refused — a published client would leave every dispatch on the pre-fix ungated
  // shape, where disarm/release can race interruptOccurred. A disarm still runs: with arms refused, no client ever entered
  // the table, so the entries are all clear and there is no dispatch to wait for.
  IOSimpleLock *gate = vblankGate();
  if (!gate && r->arm) {
    r->outLive = 0;
    IOLockUnlock(lock);
    if (result) *result = kIOReturnNoResources;
    return true;
  }
  const IOInterruptState irq = gate ? IOSimpleLockLockDisableInterrupt(gate) : 0;
  if (r->arm) {
    int slot = -1;
    for (unsigned i = 0; i < kVblankClients && slot < 0; ++i)
      if (!gVblankClients[i].source && !gVblankClients[i].bits) slot = int(i);
    if (slot < 0) {
      if (gate) IOSimpleLockUnlockEnableInterrupt(gate, irq);
      IOLockUnlock(lock);
      if (result) *result = kIOReturnNoResources;
      return true;
    }
    const uint32_t bits = r->mask & (kPianoDpuVsyncIntf0 | kPianoDpuVsyncIntf1);
    gVblankClients[slot].source = source;   // the source first: a bit enabled before it fires into nothing
    gVblankClients[slot].timestamp = static_cast<uint64_t *>(p3);
    __atomic_store_n(&gVblankClients[slot].bits, bits, __ATOMIC_RELEASE);
    gFlipper.writeEn(gFlipper.intrEn | bits);
  } else {
    for (auto &c : gVblankClients)
      if (!source || c.source == source) {
        c.source = nullptr;
        c.timestamp = nullptr;
        __atomic_store_n(&c.bits, 0u, __ATOMIC_RELEASE);
      }
    const uint32_t armed = vblankClientBits();
    gFlipper.writeEn((gFlipper.intrEn & ~(kPianoDpuVsyncIntf0 | kPianoDpuVsyncIntf1)) | armed);   // a remaining client keeps its own bit
  }
  if (gate) IOSimpleLockUnlockEnableInterrupt(gate, irq);
  IOLockUnlock(lock);
  return true;
}

// The slices' waitEdge (DpuSlices.h waitFrameEdge, DpuModeSwitch.h waitPosition): one wait of the vsync wake instead of
// the 50/100 us spins, with the vsync enabled for it and the clients' bits kept on the enable-off. The caller holds the
// flip transaction lock (the slices' mode transactions do; the INTR_EN writes then cannot race an arm/disarm). During a
// panel transaction (gPanelPaused: the lock is deliberately free there, exclusion by the pause) the enable writes would
// be unlocked RMWs against vblankFunction's — those paths keep their spins. False: no live line or a panel transaction.
bool flipVsyncWait(uint32_t us)
{
  if (!gHw.irqLive() || gPanelPaused) return false;
  IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  if (!lock) return false;
  gFlipper.vsyncOn();
  const bool woke = gHw.waitVsync(us);
  gFlipper.vsyncOff();
  return woke;
}

bool flipStatsSnapshot(flip::Stats &stats, flip::CleanQualification &clean, flip::CursorSnapshot *cursor)
{
  IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  if (!lock) return false;
  IOLockLock(lock);
  stats = gFlipper.st;
  if (gFlipper.cfg.cleanSkip) {
    clean.policy = !gFlipper.cfg.forceFullClean;
    clean.serving = gFlipper.state == flip::State::ready && !flipPresentationQuarantined();
    clean.pendingUnderruns = flipPendingUnderruns(false);
  }
  if (cursor && gFlipper.plan.ok && gHw.bank) {
    const uint32_t cb = gFlipper.plan.cb;
    cursor->haveBank = true;
    cursor->bank = gFlipper.plan.bank;
    cursor->sctlr = gHw.smmuRd(cb + smmu::kSctlr);
    cursor->ttbrLo = gHw.smmuRd(cb + smmu::kTtbr0Lo);
    cursor->ttbrHi = gHw.smmuRd(cb + smmu::kTtbr0Hi);
    cursor->fsr = gHw.smmuRd(cb + smmu::kFsr);
    if (!gPanelPaused && !flipPresentationQuarantined() && gFlipper.path.ok && gFlipper.path.ctl == 0) {
      cursor->haveMixers = true;
      const uint64_t ctl = kMdp + kCtlBase;
      cursor->pipeActive = gHw.rd(ctl + kCtlPipeActive);
      cursor->fetchActive = gHw.rd(ctl + kCtlFetchActive);
      for (unsigned side = 0; side < 2; ++side) {
        const uint64_t lm = kMdp + kLmBase + side * kLmStride;
        const auto stage = [&](unsigned index) {
          const auto reg = lm + lmStage(index);
          return overlay::BlendStage{gHw.rd(reg + kLmFgSrcSel), gHw.rd(reg + kLmBlendOp), gHw.rd(reg + kLmConstAlpha)};
        };
        cursor->base[side] = stage(overlay::kCursorStage - 1);
        cursor->cursor[side] = stage(overlay::kCursorStage);
      }
    }
  }
  IOLockUnlock(lock);
  return true;
}

bool flipScalerSnapshot(scaler::Snapshot &sample)
{
  IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  if (!lock || !__atomic_load_n(&gServing, __ATOMIC_ACQUIRE) || !IOLockTryLock(lock)) return false;
  const bool safe = gFlipper.cfg.scaler && !gPanelPaused && !flipPresentationQuarantined() &&
                    gFlipper.path.count == 2 && gFlipper.path.pipe[0].pipe == 0 && gFlipper.path.pipe[1].pipe == 1;
  if (safe) {
    sample.active = gFlipper.current.scale.scaled();
    sample.stride = gFlipper.current.stride;
    for (unsigned side = 0; side < 2; ++side) {
      const auto rd = [&](uint32_t off) { return gHw.rd(kMdp + kPipes[side].base + off); };
      sample.pipe[side] = {rd(kSrcSize), rd(kSrcXy), rd(kOutSize), rd(kOutXy),
                           rd(scaler::kMode), rd(scaler::kStepX), rd(scaler::kStepY), rd(scaler::kPreload)};
    }
  }
  IOLockUnlock(lock);
  return safe;
}

namespace {

int cleanSkipSysctl(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;
  IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  IOLockLock(lock);
  int value = !gFlipper.cfg.forceFullClean;
  IOLockUnlock(lock);
  const int err = sysctl_handle_int(oid, &value, 0, req);
  if (err || !req->newptr) return err;
  if (value != 0 && value != 1) return EINVAL;
  IOLockLock(lock);
  gFlipper.cfg.forceFullClean = !value;
  ++gFlipper.st.cleanPolicyWrites;
  // Restart epoch qualification even for a slot that is idle during the control.
  flipInvalidateCleanEpochs();
  IOLockUnlock(lock);
  return 0;
}

// piano-dpu-flip-ring: the ring's newest records behind a header (DpuFlipRing.h), as many as the caller's buffer holds. The copy
// is made under the readers' lock into a second buffer; the flip thread never waits for a reader.
IOLock *gRingLock = nullptr;
flipring::Entry *gRingCopy = nullptr;
int flipRingSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  using namespace flipring;
  if (req->newptr) return EPERM;   // read only
  if (!gRingLock || !gRingCopy) return ENODEV;
  if (!req->oldptr) return SYSCTL_OUT(req, gRingCopy, sizeof(Header) + size_t(kCapacity) * sizeof(Entry));   // the size asked
  if (req->oldlen < sizeof(Header)) return ENOMEM;
  uint64_t max = (req->oldlen - sizeof(Header)) / sizeof(Entry);
  if (max > kCapacity) max = kCapacity;
  IOLockLock(gRingLock);
  uint64_t first = 0, seen = 0;
  const uint32_t n = gFlipper.ring.snapshot(gRingCopy, uint32_t(max), &first, &seen);
  const Header h = header(gFlipper.ring.capacity, n, first, seen, nowUs(), __atomic_load_n(&gFlipper.ring.lines, __ATOMIC_RELAXED), 0);
  int err = SYSCTL_OUT(req, &h, sizeof h);
  if (!err && n) err = SYSCTL_OUT(req, gRingCopy, size_t(n) * sizeof(Entry));
  IOLockUnlock(gRingLock);
  return err;
}

void registerFlipRing()
{
  using namespace flipring;
  static struct sysctl_oid oid;
  static bool registered = false;
  if (registered) return;
  const size_t bytes = size_t(kCapacity) * sizeof(Entry);
  auto *slots = static_cast<Entry *>(IOMallocData(bytes));
  gRingCopy = static_cast<Entry *>(IOMallocData(bytes));
  gRingLock = IOLockAlloc();
  if (!slots || !gRingCopy || !gRingLock) {
    note("flip ring: no memory: machdep.piano_dpu_flip_ring not registered");
    return;   // kept for the boot either way: the ring stays off
  }
  bzero(slots, bytes);
  bzero(gRingCopy, bytes);
  gFlipper.ring.capacity = kCapacity;
  gFlipper.ring.slots = slots;   // on from here: the next latched new surface is record 0
  oid.oid_parent = &sysctl__machdep_children;
  oid.oid_number = OID_AUTO;
  oid.oid_kind = int(CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
  oid.oid_name = "piano_dpu_flip_ring";
  oid.oid_handler = flipRingSysctl;
  oid.oid_fmt = "S,piano_dpu_flip_ring";
  oid.oid_descr = "PianoDpu: the latched new-surface flips' times and INTF1 counters (read only)";
  oid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&oid);
  registered = true;
  note("flip ring: piano-dpu-flip-ring=1: machdep.piano_dpu_flip_ring registered (%u records of %u bytes, read only)", kCapacity,
       unsigned(sizeof(Entry)));
}

void registerCleanSkipSysctl()
{
  static struct sysctl_oid oid;
  oid.oid_parent = &sysctl__machdep_children;
  oid.oid_number = OID_AUTO;
  oid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  oid.oid_name = "piano_dpu_clean_skip";
  oid.oid_handler = cleanSkipSysctl;
  oid.oid_fmt = "I";
  oid.oid_descr = "PianoDpu WC-clean policy (0 full clean, 1 conditional)";
  oid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&oid);
}

}  // namespace

void flipRun(IOService *owner, const Survey &s, const SmmuSurvey &m, uint32_t smmuLevel, bool reserveDp, uint32_t measuredFramePeriodUs)
{
  using pianoirq::bootArg;
  gOwner = owner;
  flip::Config &cfg = gFlipper.cfg;
  cfg.level = bootArg("piano-dpu-flip", 4);   // the installed step; explicit 0 still clamps to 1
  if (cfg.level < 1) cfg.level = 1;
  if (cfg.level > 5) cfg.level = 5;
  if (cfg.level == 5 && bootArg(kPianoDpuCursorSwitch, 1) != 1) cfg.level = 4;
  cfg.irq = bootArg("piano-dpu-irq", 1) != 0;
  cfg.clean = bootArg("piano-dpu-clean", 1);
  if (cfg.clean > 2) cfg.clean = 2;
  cfg.cleanSkip = flip::readCleanSkip(cfg.level >= 4 ? 4 : cfg.level, bootArg);
  cfg.scaler = pianoDpuScalerEnabled(bootArg("piano-dpu-scaler", 1));
  char refresh[16] = {};
  const bool autonomousRefresh = PE_parse_boot_arg_str("piano-dpu-refresh", refresh, sizeof refresh) && !strcmp(refresh, "auto");
  const bool hardwarePair = bootArg("native-gop-display-builtin", 1) != 1 && bootArg("piano-dpu-dyn-refresh", 0) == 1;
  cfg.directScanout = pianoDpuDirectEnabled(bootArg("piano-dpu-direct-scanout", kPianoDpuDirectDefault), autonomousRefresh,
                                           hardwarePair, bootArg("piano-dp-stream", 0));
  cfg.dpHoldsPipe = dp::dpScanoutHoldsPipe;
  cfg.flush = bootArg("piano-dpu-flush", 0);
  cfg.underrun = bootArg("piano-dpu-underrun", 1) != 0;
  cfg.latchMs = bootArg("piano-dpu-latch", 50);
  if (cfg.latchMs < 10) cfg.latchMs = 10;
  if (cfg.latchMs > 500) cfg.latchMs = 500;
  cfg.latch2Stage = bootArg("piano-dpu-latch-2stage", 1) == 1;
  cfg.watchS = bootArg("piano-dpu-watch", 10);
  if (cfg.watchS > 3600) cfg.watchS = 3600;
  cfg.cleanThreads = bootArg("piano-dpu-clean-threads", 4);   // the installed value; explicit 0 still clamps to 1
  if (cfg.cleanThreads < 1) cfg.cleanThreads = 1;
  if (cfg.cleanThreads > kMaxCleanThreads) cfg.cleanThreads = kMaxCleanThreads;
  if ((cfg.cleanThreads > 1 || cfg.level >= 4) && !gCleanLock) gCleanLock = IOLockAlloc();   // the sysctl may raise it
  if (!gCleanLock) cfg.cleanThreads = 1;
  cfg.cadenceS = bootArg("piano-dpu-cadence", 0);
  if (cfg.cadenceS > 3600) cfg.cadenceS = 3600;
  gHw.cleanPolicy = cfg.clean;
  gHw.cleanSkip = cfg.cleanSkip;
  gHw.cleanThreads = cfg.cleanThreads;
  if (cfg.level >= 4) registerCleanThreadsSysctl(&gHw.cleanThreads, &cfg.cleanThreads);
  if (cfg.level >= 4 && bootArg("piano-dpu-flip-ring", 1) == 1) registerFlipRing();   // installed; explicit 0 still keeps it off
  stage(6, "B1b: zero-copy flips (docs/drivers/dpu.md section 8)");
  note("B1b: piano-dpu-flip=%u irq=%u clean=%u flush=%#x underrun=%u latch=%u ms watch=%u s smmu=%u clean-threads=%u cadence=%u s", cfg.level,
       cfg.irq, cfg.clean, cfg.flush, cfg.underrun, cfg.latchMs, cfg.watchS, smmuLevel,
       __atomic_load_n(&cfg.cleanThreads, __ATOMIC_ACQUIRE), cfg.cadenceS);
  IOMemoryMap *mdss = mapIo(kMdss, kMdp + kMdpBytes - kMdss);
  if (!mdss) {
    stage(-6, "B1b: the MDSS/DPU block does not map");
    publish("failed: no mapping");
    return;
  }
  gHw.mdss = uintptr_t(mdss->getVirtualAddress());
  // The SMMU pages: page 0, and the bank the survey found for stream 0x800 (its page is the only one ever stored to).
  bool identity = false;
  const SmmuEntry *e = nullptr;
  for (unsigned i = 0; i < m.count && !e; ++i)
    if (smrCovers(m.found[i].smr, kStreamDpu)) e = &m.found[i];
  if (cfg.level >= 3 && e && !m.error && ((e->s2cr >> 16) & 3u) == 0 && (e->s2cr & 0xffu) < m.banks) {
    IOMemoryMap *p0 = mapIo(kSmmu, 0x1000);
    gHw.bankOff = (m.pages + (e->s2cr & 0xffu)) * 4096;
    IOMemoryMap *pb = gHw.bankOff + 0x1000 <= kSmmuBytes ? mapIo(kSmmu + gHw.bankOff, 0x1000) : nullptr;
    if (!p0 || !pb) {
      stage(-6, "B1b: the SMMU's page 0 or the DPU bank's page does not map");
      publish("failed: SMMU pages");
      return;
    }
    gHw.smmu0 = uintptr_t(p0->getVirtualAddress());
    gHw.bank = uintptr_t(pb->getVirtualAddress());
    if (route(m) == Route::bankOn) {
      if (smmuLevel >= 3) {
        unsigned walks = 0;
        uint64_t bad = 0;
        identity = flip::splashIdentity(e->bank, tableLoad64, &walks, &bad);
        if (identity) note("B1b: the boot loader's tables map the boot framebuffer to itself (%u walks)", walks);
        else note("B1b: the boot loader's tables do NOT map the boot framebuffer to itself (first at iova %#llx, %u walks)", (unsigned long long)bad, walks);
      } else {
        note("B1b: the DPU's bank translates (the boot loader's tables): piano-dpu-smmu=3 walks them before it is taken over");
      }
    }
  }
  IOLock *lock = flipTransactionLock();
  const OSSymbol *symbol = OSSymbol::withCStringNoCopy(kPianoDpuFlipFunction);
  if (!lock || !symbol) {
    stage(-6, "B1b: no lock");
    publish("failed: no lock");
    return;
  }
  __atomic_store_n(&gSymbol, symbol, __ATOMIC_RELEASE);
  if (cfg.cleanSkip) {
    registerCleanSkipSysctl();
    note("piano-dpu-clean-skip=1: strict WC policy; machdep.piano_dpu_clean_skip selects the full-clean control");
  }
  gFlipper.pages = static_cast<uint64_t *>(IOMalloc(smmu::kSlotPages * sizeof(uint64_t)));   // kept for the boot
  stage(7, cfg.level == 1 ? "B1b step 1: the boot framebuffer's addresses flushed again"
           : cfg.level == 2 ? "B1b step 2: the boot framebuffer shifted by 64 rows and back"
           : cfg.level == 3 ? "B1b step 3: the DPU's SMMU bank in place and a test pattern"
                            : "B1b step 4: the DPU's SMMU bank in place and flips for NativeGopDisplay");
  IOLockLock(lock);
  if (flipPresentationQuarantined()) {
    IOLockUnlock(lock);
    return;
  }
  if (reserveDp && sharedMdssRoute(m)) {
    auto *page = mapIo(kSmmu + 0x1000, 0x1000);
    if (page) gHw.smmu1 = uintptr_t(page->getVirtualAddress());
  }
  gFlipper.measuredFramePeriodUs = measuredFramePeriodUs;
  const bool ok = gFlipper.ladder(s, m, identity, reserveDp && gHw.smmu1 ? reserveDpDma : nullptr) &&
                  (cfg.level < 5 || gFlipper.cursorProbe());
  const bool ready = gFlipper.state == flip::State::ready;
  DpSmmuIo dpIo;
  const bool dpReady = reserveDp && dpBankHealthy(dpIo);
  IOLockUnlock(lock);
  if (reserveDp) owner->setProperty("piano-dpu-dp-arena", dpReady ? "ready" : "unavailable");
  note("B1b: %llu DPU stores, %llu SMMU stores (all to bank page %#x), %llu refused stores", (unsigned long long)gHw.stores,
       (unsigned long long)gHw.smmuStores, gHw.bankOff, (unsigned long long)gHw.refusedStores);
  char what[160];
  snprintf(what, sizeof what, "step %u %s%s%s", cfg.level, ok ? (ready ? "serving" : "passed") : "failed", gFlipper.failure ? ": " : "",
           gFlipper.failure ? gFlipper.failure : "");
  publish(what);
  if (!ok) {
    stage(-7, "B1b: a step failed (the lines above say which); the boot framebuffer stays");
    return;
  }
  stage(8, ready ? "B1b: serving" : "B1b: done");
  if (!ready) return;
  owner->setProperty("piano-dpu-scaler", cfg.scaler ? 1ULL : 0ULL, 32);
  if (cfg.latch2Stage) owner->setProperty("piano-dpu-latch-2stage", 1ULL, 32);
  __atomic_store_n(&gServing, true, __ATOMIC_RELEASE);
  if (dpReady) dp::dpPanelReady();
  // The watch: every piano-dpu-watch s while a surface is on the panel, else asleep until one is (an idle desktop on the boot
  // framebuffer wakes nothing here).
  for (;;) {
    const uint32_t seen = gWatch.now();   // before the look: a surface shown after it wakes the wait below
    IOLockLock(lock);
    if (!gPanelPaused) gFlipper.watch();
    const bool watching = !gPanelPaused && gFlipper.watching();
    const bool failed = gFlipper.state == flip::State::failed;
    if (failed) __atomic_store_n(&gServing, false, __ATOMIC_RELEASE);
    if (gFlipper.needsNativeCopy() || gFlipper.quarantined()) notifyScaleClient();
    IOLockUnlock(lock);
    if (failed) {
      IOLockLock(lock);
      gFlipper.summary(true);
      IOLockUnlock(lock);
      snprintf(what, sizeof what, "off for the boot: %s", gFlipper.failure ? gFlipper.failure : "?");
      publish(what);
      stage(-8, "B1b: off for the boot (copies); the revert lines above say why");
      return;
    }
    gWatch.wait(seen, watching ? cfg.watchS * 1000 : 3600u * 1000);
  }
}

}  // namespace pianodpu
