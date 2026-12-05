// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "PianoRscIrq.h"
#include "PianoRscHandoff.h"
#include "Sm8750Rpmh.h"
#include <kern/thread_call.h>
#include <sys/sysctl.h>

extern "C" IOReturn armcpu_spi_attach_masked(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                                             uint32_t *readback, uint64_t *router);
extern "C" volatile uint32_t sm8750_rpmh_drv2_owner;
extern "C" volatile uint32_t armcpu_gic_boot[8];
extern "C" {
uint32_t piano_rsc_irq_state = 0;
volatile uint32_t piano_rsc_irq_gen = 0;
}

namespace {

constexpr uint32_t kIntid = pianoirq::intid(5);
constexpr uint32_t kWord = 4 * (kIntid / 32), kBit = pianoirq::gicdBit(kIntid);
constexpr uint32_t kSetEnable = 0x100 + kWord, kClearEnable = 0x180 + kWord;
constexpr uint32_t kPending = 0x200 + kWord, kClearPending = 0x280 + kWord, kActive = 0x300 + kWord;
constexpr uint32_t kRwp = 1u << 31;
constexpr uint8_t kPriority = 0xa0;
constexpr uint32_t kDrv2Owner = 0x52736349;  // 'RscI'
constexpr uint32_t kLive = 1, kPolling = 2;

uint32_t gStarted, gExpected, gFallbacks, gDelivered, gReaped, gMaskedReadback;
struct sysctl_oid gDiagOid;

struct Line {
  uintptr_t rsc, gic;
  uint32_t enabledMask() const { return pianoirq::rd32(gic + kSetEnable) & kBit; }
  bool mask() const
  {
    pianoirq::wr32(gic + kClearEnable, kBit);
    pianoirq::dsb();
    for (unsigned i = 0; i < 64; ++i)
      if (!(pianoirq::rd32(gic) & kRwp) && !enabledMask()) return true;
    return false;
  }
  uint8_t setPriority(uint8_t value) const
  {
    auto *reg = reinterpret_cast<volatile uint8_t *>(gic + 0x400 + kIntid);
    *reg = value;
    pianoirq::dsb();
    return *reg;
  }
  void quarantine() const
  {
    // ArmCpu's maximum ICC_PMR excludes this SPI's lowest priority, even
    // if the distributor's enable bit fails to clear.
    setPriority(0xff);
  }
  bool verifyPriority() const
  {
    const uint32_t bootPmr = armcpu_gic_boot[5];
    return bootPmr > kPriority && setPriority(0xff) >= bootPmr && setPriority(kPriority) == kPriority;
  }
  bool unmask() const
  {
    pianoirq::wr32(gic + kSetEnable, kBit);
    pianoirq::dsb();
    return enabledMask();
  }
  bool tryTake() const
  {
    uint32_t unlocked = 0;
    return __atomic_compare_exchange_n(&sm8750_rpmh_drv2_owner, &unlocked, kDrv2Owner, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
  }
  void release() const { __atomic_store_n(&sm8750_rpmh_drv2_owner, 0, __ATOMIC_RELEASE); }
  bool publish() const
  {
    uint32_t pending = 0;
    return __atomic_compare_exchange_n(&piano_rsc_irq_state, &pending, kLive, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
  }
  bool inactive() const
  {
    for (unsigned i = 0; i < 64; ++i) {
      if (!(pianoirq::rd32(gic + kActive) & kBit)) return true;
      IODelay(1);
    }
    return false;
  }
  bool quiet() const
  {
    const uint32_t enabled = enable();
    if ((enabled & ~pianorsc::kActiveMask) || (status() & enabled)) return false;
    // Clear software pending only after the RSC source is clear. An
    // asserted level remains pending and fails this readback.
    pianoirq::wr32(gic + kClearPending, kBit);
    pianoirq::dsb();
    return !(pianoirq::rd32(gic + kPending) & kBit);
  }
  uint32_t enable() const { return pianoirq::rd32(rsc + Sm8750RpmhTcsBase); }
  uint32_t status() const { return pianoirq::rd32(rsc + Sm8750RpmhTcsBase + 4); }
  void ack(uint32_t bit) const
  {
    pianoirq::wr32(rsc + Sm8750RpmhTcsBase + 8, bit);
    pianoirq::dsb();
  }
  bool idle(unsigned tcs) const
  {
    // DRV version 3, checked at attach. WAIT_FOR_CMPL may remain set.
    const uintptr_t base = rsc + Sm8750RpmhTcsBase + tcs * Sm8750RpmhTcsStride;
    return pianoirq::rd32(base + 0x28) == 1 && !pianoirq::rd32(base + 0x24) && !pianoirq::rd32(base + 0x2c);
  }
  pianorsc::Handoff reap() const
  {
    const Sm8750RpmhIo io{
        reinterpret_cast<void *>(rsc),
        [](void *ctx, uint32_t off) { return pianoirq::rd32(reinterpret_cast<uintptr_t>(ctx) + off); },
        [](void *ctx, uint32_t off, uint32_t value) { pianoirq::wr32(reinterpret_cast<uintptr_t>(ctx) + off, value); },
        [](void *, uint32_t us) { IODelay(us); },
    };
    int reaped = 0;
    const int rc = Sm8750RpmhReapPendingLocked(&io, &reaped);
    if (reaped) {
      __atomic_add_fetch(&gReaped, 1, __ATOMIC_RELAXED);
      wake();
    }
    return rc == Sm8750RpmhOk ? pianorsc::Handoff::ready
                             : rc == Sm8750RpmhBusy ? pianorsc::Handoff::busy : pianorsc::Handoff::unsafe;
  }
  void wake() const { pianoirq::kick(&piano_rsc_irq_gen); }
  void delivered() const
  {
    __atomic_add_fetch(&gDelivered, 1, __ATOMIC_RELAXED);
    wake();
  }
  void fallback() const
  {
    if (__atomic_exchange_n(&piano_rsc_irq_state, kPolling, __ATOMIC_ACQ_REL) == kPolling) return;
    __atomic_add_fetch(&gFallbacks, 1, __ATOMIC_RELAXED);
    // Wake blocked readers without counting a fallback as a delivered vote.
    wake();
  }
};

Line gLine;

void handle(void *)
{
  const uint32_t expected = pianorsc::live() ? __atomic_load_n(&gExpected, __ATOMIC_ACQUIRE) : 0;
  pianorsc::deliver(gLine, expected);
}

IOReturn attach()
{
  gLine.rsc = pianoirq::mapDevice(0x16520000, 0x10000);
  gLine.gic = pianoirq::mapDevice(pianoirq::kGicd, pianoirq::kGicdBytes);
  if (!gLine.rsc || !gLine.gic) return kIOReturnNoMemory;
  const uint32_t major = (pianoirq::rd32(gLine.rsc) >> 16) & 0xff;
  const uint32_t ntcs = (pianoirq::rd32(gLine.rsc + 0xc) >> 12) & 0x3f;
  if (major != 3 || ntcs < pianorsc::kActiveTcs) return kIOReturnUnsupported;

  bool registered = false;
  for (unsigned i = 0; i < 200; ++i) {
    if (!registered) {
      uint32_t readback = 0;
      const IOReturn rc = armcpu_spi_attach_masked(kIntid, false, handle, nullptr, &readback, nullptr);
      if (rc == kIOReturnNotReady) { IOSleep(10); continue; }
      if (rc != kIOReturnSuccess) return rc;
      __atomic_store_n(&gMaskedReadback, readback, __ATOMIC_RELAXED);
      if (readback != (uint32_t(kPriority) << 8 | 1u) || !gLine.verifyPriority()) return kIOReturnIOError;
      registered = true;
    }

    const auto result = pianorsc::activate(gLine);
    if (result != pianorsc::Handoff::busy)
      return result == pianorsc::Handoff::ready ? kIOReturnSuccess : kIOReturnIOError;
    IOSleep(10);
  }
  return kIOReturnTimeout;
}

int diag(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  char buf[192];
  snprintf(buf, sizeof buf, "state=%u masked_readback=%#x generation=%u entries=%llu delivered=%u fallbacks=%u retained_reaped=%u",
           __atomic_load_n(&piano_rsc_irq_state, __ATOMIC_ACQUIRE), __atomic_load_n(&gMaskedReadback, __ATOMIC_RELAXED),
           pianorsc::now(), static_cast<unsigned long long>(pianorsc::entries()), __atomic_load_n(&gDelivered, __ATOMIC_RELAXED),
           __atomic_load_n(&gFallbacks, __ATOMIC_RELAXED),
           __atomic_load_n(&gReaped, __ATOMIC_RELAXED));
  return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}

void work(thread_call_param_t, thread_call_param_t)
{
  const IOReturn rc = attach();
  if (rc != kIOReturnSuccess) gLine.fallback();
  IOLog("piano-rsc: SPI 5 INTID 37 level %s (result %#x, masked readback %#x)\n",
        pianorsc::live() ? "attached" : "polling", rc, __atomic_load_n(&gMaskedReadback, __ATOMIC_RELAXED));
}

}  // namespace

extern "C" void piano_rsc_irq_start()
{
  if (__atomic_exchange_n(&gStarted, 1, __ATOMIC_RELAXED)) return;
  gDiagOid.oid_parent = &sysctl__machdep_children;
  gDiagOid.oid_number = OID_AUTO;
  gDiagOid.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gDiagOid.oid_name = "piano_rsc_irq";
  gDiagOid.oid_handler = diag;
  gDiagOid.oid_fmt = "A";
  gDiagOid.oid_descr = "DRV-2 TCS-done interrupt delivery";
  gDiagOid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gDiagOid);
  if (!pianoirq::bootArg(PIANO_RSC_IRQ_ARG, 1)) return;
  thread_call_t call = thread_call_allocate(work, nullptr);
  if (call) thread_call_enter(call);
  else gLine.fallback();
}

// These three calls run under the DRV-2 vote lock. The reader arms directly
// before triggering and disarms before clearing its TCS's IRQ_STATUS.
extern "C" bool piano_rsc_irq_arm(uint32_t bit)
{
  if (!pianorsc::live()) return false;
  if (gLine.mask() && gLine.inactive() && gLine.quiet()) {
    __atomic_store_n(&gExpected, bit, __ATOMIC_RELEASE);
    if (gLine.unmask()) return true;
  }
  if (!gLine.mask()) gLine.quarantine();
  gLine.fallback();
  return false;
}

extern "C" void piano_rsc_irq_disarm()
{
  if (!gLine.mask()) {
    gLine.quarantine();
    gLine.fallback();
  }
  // Finish any accepted interrupt before the owner clears the TCS latch.
  if (!gLine.inactive()) gLine.fallback();
  __atomic_store_n(&gExpected, 0, __ATOMIC_RELEASE);
}

extern "C" void piano_rsc_irq_finish(uint32_t completed)
{
  if (pianorsc::live()) pianorsc::verifyReclaim(gLine, completed);
}
