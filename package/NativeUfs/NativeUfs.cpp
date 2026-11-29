// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native sheng SM8550 UFS bring-up. Default-off: no MMIO is touched unless
// native-ufs-probe=1 is present. This is a register probe, not a storage driver.
#include <IOKit/IOService.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <libkern/crypto/sha2.h>
#include <vm/vm_kern.h>
#include <vm/vm_map.h>
/* Newer XNU keeps the kernel memory and map protection interfaces in these headers. */
#if __has_include(<vm/vm_kern_xnu.h>)
#include <vm/vm_kern_xnu.h>
#endif
#include <mach/mach_vm.h>
#include <sys/param.h>
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK   // UniXNU-piano: the development build needs neither
#include "verified_root.h"
#include "VerifiedBlockPolicy.h"
#endif
extern "C" {
extern const struct vr_crypto vr_xnu_crypto;
extern const uint8_t verified_root_key[];
}
#endif
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSIterator.h>
#include <IOKit/IOBSD.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSString.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <kern/debug.h>
#include <sys/kauth.h>
#include <sys/sysctl.h>
#include <stdarg.h>
#include <PianoPowerContract.h>   // UniXNU-piano: native-ufs-suspend=1 (RootPower.h)
#include <PianoDiskIdentity.h>    // UniXNU-piano: the windows as internal UFS disks to diskutil (piano-disk-identity)
#include "GccUfs.h"
#include "RootDiagnostics.h"
#include "TransferPoll.h"
#include "CompletionIrq.h"           // UniXNU-piano: native-ufs-irq=1
#include "CpuQos.h"                  // UniXNU-piano: the CPU latency hold while commands are waited for (ufs-qos)
#include <kern/thread_call.h>
// NATIVE_UFS_CPU_QOS: tooling/k27/build-native-ufs.sh sets it to 1 when the kernel the KC links exports piano_cpuidle_latency_hold
// (k27 0061); the KC linker takes no weak imports, so without it the hold is not compiled in (PianoTouch's rule).
#ifndef NATIVE_UFS_CPU_QOS
#define NATIVE_UFS_CPU_QOS 0
#endif
// UniXNU-piano 2026-11-29 (ufs-ahit): the link recovery of RootRecover.h (the SM8750 link commands it needs live in RootQueue.h).
#if defined(NATIVE_UFS_SM8750) && NATIVE_UFS_SM8750
#define NATIVE_UFS_RECOVER 1
#endif
#include "../common/PianoIrq.h"      // ArmCpu's SPI attach with the storm guard (SpiLine), the wake-up word (kick)
#include "SmmuTakeover.h"
#include "StoreWindow.h"

SYSCTL_DECL (_machdep);

void nativeUfsRegisterEsp (uint64_t first, uint64_t blocks);
void nativeUfsUnregisterEsp ();

static UfsRootDiagnostics gRootDiagnostic;
// UniXNU-piano: every bring-up stage also goes to the console (the native-run log mailbox), so a stall shows where it is.
static inline void rootStage (const char *stage)
{
  gRootDiagnostic.stage = stage;
  IOLog ("NativeUfs: stage %s\n", stage);
}

static bool gRootDiagnosticEnabled;
static void rootDiagnosticFailure (const char *reason);

extern "C" {
// Optional passive observer; absent in ordinary builds. It may run while a
// window lock is held, so its contract forbids blocking or transport access.
#if defined(NATIVE_UFS_SOURCE_API) && NATIVE_UFS_SOURCE_API
// The source runtime archive carries a weak no-op definition; a weak
// reference here would become an unresolved pointer-auth import instead.
void boot_progress_poll (void);
#else
void boot_progress_poll (void) __attribute__((weak));
#endif
volatile uint32_t native_ufs_probe_calls = 0;
volatile uint32_t native_ufs_matched = 0;
volatile uint32_t native_ufs_probe_requested = 0;
volatile uint32_t native_ufs_mapped = 0;
volatile uint32_t native_ufs_status = 0;
// Root start: 1 entered, 2 host up, 3 layout found; the last soft-failure reason (a static string), for the boot page.
volatile uint32_t native_ufs_root_step = 0;
const char *volatile native_ufs_root_failure = nullptr;
volatile uint32_t native_ufs_cap = 0;
volatile uint32_t native_ufs_version = 0;
volatile uint32_t native_ufs_hcs = 0;
volatile uint32_t native_ufs_hce = 0;
volatile uint32_t native_ufs_utrl_ready = 0;
volatile uint32_t native_ufs_uic_status = 0;
volatile uint32_t native_ufs_uic_result = 0;
}

// UniXNU-piano: outside NATIVE_VERIFIED_BLOCK, the read path uses these in both builds.
// Time spent hashing/verifying and reading from the UFS transport, in generic-timer ticks (diagnostic only).
volatile uint64_t native_ufs_verify_ticks = 0, native_ufs_read_ticks = 0;
static inline uint64_t timerTicks (void) {uint64_t v; __asm__ volatile ("isb\n\tmrs %0, cntpct_el0" : "=r" (v)); return v;}

class NativeUfs : public IOService {
  OSDeclareDefaultStructors (NativeUfs)
  OSSharedPtr<IOMemoryMap> fMap;
  OSSharedPtr<IOBufferMemoryDescriptor> fCmdDesc;
  void inspect (void);
  void adoptAndRead (unsigned level);
  void dumpFirmwareList (void);
  void inspectSmmu (void);
  void inspectContextBanks (void);
  bool startRoot (IOService *provider);
  void finishRootStart (uint64_t espFirst, uint64_t espBlocks, StoreWindow shared);
  static bool waitSet (uintptr_t base, unsigned offset, uint32_t mask, unsigned loops);
  UfsAtomicField<bool, true> fPowerJoined;   // in the power tree for shutdown (and optionally system sleep)
  bool fPowerSeenOn = false;   // the first setPowerState(on) came (an off before it is no system sleep)
  void joinPower (void);
  bool fResetPublished = false;
  IONotifier *fStorePublished = nullptr;
  static bool orderShutdown (void *, void *, IOService *, IONotifier *);
public:
  IOService *probe (IOService *provider, SInt32 *score) override;
  bool start (IOService *provider) override;
  void stop (IOService *provider) override;
  void systemWillShutdown (IOOptionBits message) override;
  IOReturn callPlatformFunction (const OSSymbol *, bool, void *, void *, void *, void *) override;
  IOReturn setPowerState (unsigned long state, IOService *device) override;
  void cancelSleep (void);   // UniXNU-piano: native-ufs-suspend-cancel=1 (RootPower.h ufsCancelWanted)
};

OSDefineMetaClassAndStructors (NativeUfs, IOService)

static uint32_t read32 (uintptr_t base, unsigned offset)
{
  return *reinterpret_cast<volatile uint32_t *> (base + offset);
}

static void write32 (uintptr_t base, unsigned offset, uint32_t value)
{
  *reinterpret_cast<volatile uint32_t *> (base + offset) = value;
}

static bool contains (const char *data, size_t length, const char *needle)
{
  size_t wanted = 0;
  while (needle[wanted]) {
    wanted++;
  }
  for (size_t at = 0; at + wanted <= length; at++) {
    size_t index = 0;
    while (index < wanted && data[at + index] == needle[index]) {
      index++;
    }
    if (index == wanted) {
      return true;
    }
  }
  return false;
}

IOService *NativeUfs::probe (IOService *provider, SInt32 *score)
{
  native_ufs_probe_calls = native_ufs_probe_calls + 1;
  if (OSDynamicCast (IOPlatformExpertDevice, provider)) {
    // Second personality (KernelConfigTables: IOMatchCategory NativeUfsRoot): attaches to the
    // root device, which starts before the platform expert publishes IOResources, so the
    // hardware probes run before the original AMFI (whose start panics without a PMGR).
    native_ufs_matched = 1;
    if (score) {
      *score = 500;
    }
    return this;
  }
  OSObject *property = provider->getProperty ("compatible");
  OSData *data = OSDynamicCast (OSData, property);
  OSString *string = OSDynamicCast (OSString, property);
  bool match = false;
  if (data) {
    const char *text = static_cast<const char *> (data->getBytesNoCopy ());
    match = text && contains (text, data->getLength (), "qcom,sm8550-ufshc");
  } else if (string) {
    const char *text = string->getCStringNoCopy ();
    match = text && contains (text, string->getLength (), "qcom,sm8550-ufshc");
  }
  if (!match) {
    return nullptr;
  }
  native_ufs_matched = 1;
  if (score) {
    *score = 1000;
  }
  return this;
}

bool NativeUfs::waitSet (uintptr_t base, unsigned offset, uint32_t mask, unsigned loops)
{
  for (unsigned index = 0; index < loops; index++) {
    if ((read32 (base, offset) & mask) == mask) {
      return true;
    }
    IODelay (1);
  }
  return false;
}

// Read-only inspection (native-ufs-probe=2): reports what firmware left behind.
// The physical windows are the sheng board DT's own GCC (0x100000) and UFS host
// (0x1d84000, 0x3000) ranges. The controller is read only if the GCC says its
// GDSC is powered and the AXI/AHB branches are running; nothing is written.
static uintptr_t mapPhys (uint64_t phys, uint64_t length, OSSharedPtr<IOMemoryMap> &keep)
{
  IODeviceMemory *memory = IODeviceMemory::withRange (phys, length);
  if (!memory) {
    return 0;
  }
  keep = OSSharedPtr<IOMemoryMap> (memory->map (kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
  memory->release ();
  return keep ? static_cast<uintptr_t> (keep->getVirtualAddress ()) : 0;
}

void NativeUfs::inspect (void)
{
  OSSharedPtr<IOMemoryMap> gccMap, memPhyMap, hcMap;
  uintptr_t gcc = mapPhys (GCC_BASE + 0x77000, 0x1000, gccMap);
  uintptr_t memPhy = mapPhys (GCC_BASE + 0x9e000, 0x1000, memPhyMap);
  if (!gcc || !memPhy) {
    panic ("NATIVE_UFS inspect: GCC map failed gcc=%p memphy=%p", (void *) gcc, (void *) memPhy);
  }
  uint32_t gdsc = read32 (gcc, GCC_UFS_PHY_GDSCR - 0x77000);
  uint32_t axi = read32 (gcc, GCC_UFS_PHY_AXI_ENABLE - 0x77000);
  uint32_t ahb = read32 (gcc, GCC_UFS_PHY_AHB_ENABLE - 0x77000);
  uint32_t unipro = read32 (gcc, GCC_UFS_PHY_UNIPRO_CORE_ENABLE - 0x77000);
  uint32_t txs = read32 (gcc, GCC_UFS_PHY_TX_SYMBOL0_ENABLE - 0x77000);
  uint32_t rxs = read32 (gcc, GCC_UFS_PHY_RX_SYMBOL0_ENABLE - 0x77000);
  uint32_t aux = read32 (gcc, GCC_UFS_PHY_PHY_AUX_ENABLE - 0x77000);
  uint32_t memGdsc = read32 (memPhy, 0);
  // GDSCR bit31 PWR_ON; CBCR bit31 CLK_OFF.
  bool powered = (gdsc & 0x80000000U) != 0;
  // Hardware 2026-10-17: AXI running, AHB enabled but CLK_OFF (bit31). With bit1 (HW gating)
  // set the branch wakes on access, so enable bits, not CLK_OFF, gate the read-only probe.
  bool busClocks = !(axi & 0x80000000U) && (ahb & 0x1U) && (axi & 0x1U);
  uint32_t cap = 0, ver = 0, hcs = 0, hce = 0, utrlba = 0, is = 0;
  unsigned readHc = 0;
  if (powered && busClocks) {
    uintptr_t hc = mapPhys (UFS_HC_BASE, UFS_HC_SIZE, hcMap);
    if (hc) {
      cap = read32 (hc, 0x00);
      ver = read32 (hc, 0x08);
      is = read32 (hc, 0x20);
      hcs = read32 (hc, 0x30);
      hce = read32 (hc, 0x34);
      utrlba = read32 (hc, 0x50);
      readHc = 1;
    }
  }
  panic ("NATIVE_UFS inspect\n"
         "gdsc=%08x memphygdsc=%08x\n"
         "axi=%08x ahb=%08x unipro=%08x\n"
         "txsym=%08x rxsym=%08x aux=%08x\n"
         "hc_read=%u cap=%08x ver=%08x\n"
         "is=%08x hcs=%08x hce=%08x utrlba=%08x",
         gdsc, memGdsc, axi, ahb, unipro, txs, rxs, aux, readHc, cap, ver, is, hcs, hce, utrlba);
}

// Adopt the controller the firmware left running (native-ufs-probe=3) and issue
// read-only SCSI commands through one UTP transfer request slot. Nothing is written
// to the storage. The controller is not reset and the link is not restarted; the
// firmware's request list is stopped (refused if a request is outstanding) and replaced
// by ours. Interrupts stay masked and completion is polled.
namespace {
struct UfsResult {
  uint32_t ocs;      // UTRD overall command status; 0xf = never completed
  uint32_t response; // UPIU response byte
  uint32_t scsi;     // SCSI status byte
  uint32_t sense;    // sense key<<16 | ASC<<8 | ASCQ from the response UPIU's autosense data
  uint32_t senseLen; // sense data length reported by the device
  uint32_t seg;      // UPIU data segment length
};

static void be32 (uint8_t *at, uint32_t value)
{
  at[0] = static_cast<uint8_t> (value >> 24);
  at[1] = static_cast<uint8_t> (value >> 16);
  at[2] = static_cast<uint8_t> (value >> 8);
  at[3] = static_cast<uint8_t> (value);
}

static uint32_t getBe32 (const uint8_t *at)
{
  return (uint32_t (at[0]) << 24) | (uint32_t (at[1]) << 16) | (uint32_t (at[2]) << 8) | at[3];
}
}

static void cacheClean (const void *start, size_t length)
{
  uintptr_t address = reinterpret_cast<uintptr_t> (start) & ~uintptr_t (63);
  uintptr_t end = reinterpret_cast<uintptr_t> (start) + length;
  for (; address < end; address += 64) {
    __asm__ volatile ("dc cvac, %0" :: "r" (address) : "memory");
  }
  __asm__ volatile ("dsb sy" ::: "memory");
}

static void cacheCleanInvalidate (const void *start, size_t length)
{
  uintptr_t address = reinterpret_cast<uintptr_t> (start) & ~uintptr_t (63);
  uintptr_t end = reinterpret_cast<uintptr_t> (start) + length;
  for (; address < end; address += 64) {
    __asm__ volatile ("dc civac, %0" :: "r" (address) : "memory");
  }
  __asm__ volatile ("dsb sy" ::: "memory");
}

// The region is mapped as device memory: only aligned element-sized stores are allowed
// (bzero's block zeroing faulted on hardware, 2026-10-17).
static void zero32 (void *start, size_t length)
{
  volatile uint32_t *word = static_cast<volatile uint32_t *> (start);
  for (size_t index = 0; index < length / 4; index++) {
    word[index] = 0;
  }
}


// Give the UFS stream a pass-through mapping the way Linux does on this firmware.
// Hardware 2026-10-17: after hand-off apps_smmu has sCR0 = 0x002f0406 (USFCFG=1, unmatched
// streams fault), no stream-match entry for the UFS host (ID 0x60, `iommus = <&apps_smmu 0x60
// 0x0>` in the board DT), a TYPE=BYPASS S2CR reads back as FAULT, and sCR0 writes are ignored.
// Linux (drivers/iommu/arm/arm-smmu/arm-smmu-qcom.c, qcom_smmu_cfg_probe + qcom_smmu_write_s2cr,
// "bypass_quirk") meets exactly this: it reserves the LAST context bank (num_context_banks-1),
// writes SCTLR=0 (stage 1 disabled) and CBAR.TYPE=S1_TRANS_S2_BYPASS there, and maps a bypass
// stream as S2CR TYPE=TRANSLATE with CBNDX = that bank. S2CR is written before SMR
// (arm_smmu_write_sme). ARM IHI 0062D.c table 3-1 additionally requires VA64=1
// for inputs above 32 bits even with SCTLR.M=0. Storage DMA path only; this
// is physical pass-through, not a page-table or Adreno 4 KiB qualification.
extern "C" volatile uint32_t native_ufs_extra_stream;
extern "C" uint8_t *native_ufs_extra_va;
extern "C" volatile uint32_t native_ufs_extra_uncached;
extern "C" volatile uint32_t native_ufs_extra_iova, native_ufs_extra_bytes;
extern "C" volatile uint32_t native_ufs_extra_atos[8];
extern "C" volatile uint32_t native_ufs_dpu_smmu[24];
extern "C" volatile uint32_t native_ufs_dpu_state;
extern "C" volatile uint32_t native_ufs_dpu_check[8];
// The display bank's stage 1 table: L1, then L2 for the first GiB, then kDpuSlots * kDpuSlotTables L3 tables (one per 2 MiB of a slot).
constexpr uint32_t kDpuWindow = 0x10000000U, kDpuSlots = 4, kDpuSlotBytes = 32U << 20, kDpuSlotTables = kDpuSlotBytes >> 21;
static uint64_t *gDpuTables;
static uintptr_t gDpuCb;
static IOLock *gDpuLock;
static uintptr_t gDpuLiveCb;
// FSR fault bits (TF .. UUT, SS, MULTI); 0x600 is the format field.
constexpr uint32_t kDpuFaults = 0xc00001feU;
static void dpuClean (const void *start, size_t length)
{
  for (size_t off = 0; off < length; off += 64)
    __asm__ volatile ("dc civac, %0" :: "r" (static_cast<const uint8_t *> (start) + off) : "memory");
  __asm__ volatile ("dsb sy" ::: "memory");
}
static bool dpuTlbFlush (uintptr_t cb)
{
  write32 (cb, 0x618, 0); write32 (cb, 0x7f0, 0);   // TLBIALL, TLBSYNC
  __asm__ volatile ("dsb sy" ::: "memory");
  for (unsigned spin = 0; spin < 100000; ++spin) if (!(read32 (cb, 0x7f4) & 1)) return true;
  return false;
}
static void dpuEnable (uintptr_t smmu, uintptr_t cb, uint32_t bank, uint32_t oldSctlr)
{
  (void) smmu;
  const size_t bytes = (2 + kDpuSlots * kDpuSlotTables) * 4096;
  IOBufferMemoryDescriptor *tables = IOBufferMemoryDescriptor::inTaskWithOptions (
    kernel_task, static_cast<IOOptionBits> (kIODirectionInOut) | static_cast<IOOptionBits> (kIOMemoryPhysicallyContiguous) |
    static_cast<IOOptionBits> (kIOMemoryMapperNone), bytes, 4096);
  gDpuLock = IOLockAlloc ();
  if (!tables || !gDpuLock) {native_ufs_dpu_state = 0xdead0002U; return;}
  uint64_t *l1 = static_cast<uint64_t *> (tables->getBytesNoCopy ()), *l2 = l1 + 512;
  const uint64_t pa = tables->getPhysicalSegment (0, nullptr, kIOMemoryMapperNone);
  bzero (l1, bytes);
  // Normal non-cacheable (attribute 0 = 0x44), not shareable, access flag, readable and writable at both privilege levels.
  const uint64_t attrs = (1ULL << 10) | (1ULL << 6);
  // i564: the first fetch faulted at once with FSYNR0 level 0, so the walk may start at level 0 although T0SZ 32 means level 1. One table
  // serves every level: [0] points back at itself (level 0 -> level 1, level 1 -> level 2 for the window), [2] and [3] are the 1 GiB
  // blocks, [128 + t] the window's level 3 tables. The second page stays unused.
  (void) l2;
  l1[0] = pa | 3;
  l1[2] = 0x80000000ULL | attrs | 1;
  l1[3] = 0xc0000000ULL | attrs | 1;
  for (uint32_t t = 0; t < kDpuSlots * kDpuSlotTables; ++t) l1[(kDpuWindow >> 21) + t] = (pa + (2 + t) * 4096ULL) | 3;
  dpuClean (l1, bytes);
  const uint32_t old[5] = {read32 (cb, 0x20), read32 (cb, 0x24), read32 (cb, 0x10), read32 (cb, 0x30), read32 (cb, 0x38)};
  gDpuLiveCb = cb;
  write32 (cb, 0x20, static_cast<uint32_t> (pa)); write32 (cb, 0x24, static_cast<uint32_t> (pa >> 32));
  // TCR2 (PASIZE bits 2:0, SEP bits 17:15): 48-bit output and SEP 7 (the sign extension comes from the upstream address, as arm-smmu's AArch64 contexts set it). SEP 0 takes
  // IA[31] as the sign bit, so every address with bit 31 set but zero above it (the display's own framebuffer at 0xb90f7500: i564, and the
  // first fetch of every earlier try) is out of TTBR0's range and faults at level 0.
  write32 (cb, 0x10, 5U | (7U << 15));
  write32 (cb, 0x30, 32U | (1U << 23));               // T0SZ 32, non-cacheable walks, 4 KiB granule, no TTBR1
  write32 (cb, 0x38, 0x44);                           // MAIR attribute 0: normal non-cacheable
  __asm__ volatile ("dsb sy" ::: "memory");
  volatile uint32_t *c = native_ufs_dpu_check;
  c[0] = read32 (cb, 0x20); c[1] = read32 (cb, 0x30); c[2] = read32 (cb, 0x58);
  const auto undo = [&] (uint32_t why) {
    write32 (cb, 0x0, oldSctlr);
    __asm__ volatile ("dsb sy; isb" ::: "memory");
    write32 (cb, 0x20, old[0]); write32 (cb, 0x24, old[1]); write32 (cb, 0x10, old[2]); write32 (cb, 0x30, old[3]); write32 (cb, 0x38, old[4]);
    const uint32_t fsr = read32 (cb, 0x58);
    if (fsr & (1U << 30)) write32 (cb, 0x8, 1);        // RESUME: terminate a stalled transaction
    if (fsr & kDpuFaults) write32 (cb, 0x58, fsr);     // write one to clear
    dpuTlbFlush (cb);
    native_ufs_dpu_state = why;
  };
  if (c[0] != static_cast<uint32_t> (pa) || c[1] != (32U | (1U << 23))) {undo (0xdead0003U); return;}   // the bank ignores our writes
  if (!dpuTlbFlush (cb)) {undo (0xdead0004U); return;}
  write32 (cb, 0x0, 1U | (1U << 5) | (1U << 6));      // SCTLR: M, CFRE, CFIE; a fault terminates instead of stalling the display
  __asm__ volatile ("dsb sy; isb" ::: "memory");
  // No check translation here (i563: IDR0 bit 26 ATOSNS, the SMMU has no ATOS), so watch the display's own fetches for 50 ms (6 frames
  // at 120 Hz) and turn translation off again at the first fault.
  uint32_t fsr = 0, us = 0;
  for (; us < 50000; us += 500) {
    fsr = read32 (cb, 0x58);
    if (fsr & kDpuFaults) break;
    IODelay (500);
  }
  c[3] = fsr; c[7] = us;
  if (fsr & kDpuFaults) {
    c[4] = read32 (cb, 0x60); c[5] = read32 (cb, 0x64); c[6] = read32 (cb, 0x68);
    undo (0xdead0005U); return;
  }
  gDpuTables = l1; gDpuCb = cb;
  native_ufs_dpu_state = 0x80000000U | bank;
}
static uintptr_t gExtraSmmu, gExtraCb;
static unsigned gExtraBank;

static void smmuBypassStream (uint16_t stream, OSSharedPtr<IOMemoryMap> &keep, uint32_t *report,
                              uint64_t dma, uint64_t bytes)
{
  uintptr_t smmu = mapPhys (0x15000000ULL, kUfsSmmuMapBytes, keep);   // UniXNU-piano: SM8750 window from the SoC layer
  if (!smmu) {
    panic ("NATIVE_UFS smmu: map failed");
  }
#if defined(NATIVE_UFS_SM8750) && NATIVE_UFS_SM8750
  // UniXNU-piano: piano's firmware leaves SID 0x60's exact entry (mask 0) on translation bank 1 (s2cr 1, 2026-11-11); the planner
  // accepts only PKX110's bank 0 (s2cr 0) for it. Present piano's entry as that one, so it is redirected to the bypass bank the same way.
  auto planRead = [smmu, stream](unsigned offset) {
    uint32_t value = read32 (smmu, offset);
    if (stream == 0x60 && offset >= 0xc00 && offset < 0xe00 && (value & ~0xffU) == 0 &&
        read32 (smmu, 0x800 + (offset - 0xc00)) == 0x80000060U) {
      static bool logged;
      if (!logged && value) {
        const unsigned pages = 1U << (((read32 (smmu, 0x24) >> 28) & 7) + 1);
        IOLog ("NativeUfs: SID 0x60 found on bank %u (sctlr %x cbar %x cba2r %x); redirecting it\n", value, read32 (smmu, (pages + value) * 4096),
               read32 (smmu, 0x1000 + 4 * value), read32 (smmu, 0x1800 + 4 * value));
        logged = true;
      }
      return 0U;
    }
    return value;
  };
  UfsSmmuPlan plan = planUfsSmmu (stream, dma, bytes, planRead);
#else
  UfsSmmuPlan plan = planUfsSmmu (stream, dma, bytes, [smmu](unsigned offset) { return read32 (smmu, offset); });
#endif
  gRootDiagnostic.smmuId1 = read32 (smmu, 0x24);
  gRootDiagnostic.smmuId2 = read32 (smmu, 0x28);
  gRootDiagnostic.smmuSlot = plan.slot;
  if (plan.error) {
    rootStage ("SMMU planning");
    IOLog ("NativeUfs: SMMU plan for stream %#x: %s (slot %u smr %x s2cr %x idr0 %x idr1 %x)\n", stream, plan.error, plan.slot,
           plan.smr, plan.s2cr, read32 (smmu, 0x20), read32 (smmu, 0x24));
    gRootDiagnostic.result = static_cast<uint32_t> (kIOReturnNotReady);
    gRootDiagnostic.smr = plan.smr; gRootDiagnostic.s2cr = plan.s2cr;
    rootDiagnosticFailure (plan.error);
    panic ("NATIVE_UFS smmu: %s slot=%u smr=%x s2cr=%x", plan.error, plan.slot, plan.smr, plan.s2cr);
  }
  unsigned bank = plan.bank, index = plan.slot;
  uintptr_t cb = smmu + (plan.pages + bank) * 4096;
  const char *failure = configureUfsSmmu (plan, stream,
    [smmu](unsigned offset) { return read32 (smmu, offset); },
    [smmu](unsigned offset, uint32_t value) {
      write32 (smmu, offset, value);
      __asm__ volatile ("dsb sy" ::: "memory");
    });
#if defined(NATIVE_UFS_SM8750) && NATIVE_UFS_SM8750
  // UniXNU-piano (from the SM8750 UniXNU ports): the bypass entry takes effect only after a global TLB sync.
  if (!failure) {
    uint64_t deadline;
    uint32_t tlbStatus = 0;
    clock_interval_to_deadline (100, kMillisecondScale, &deadline);
    if (!syncUfsSmmu (
        [smmu](unsigned offset) { return read32 (smmu, offset); },
        [smmu](unsigned offset, uint32_t value) {
          write32 (smmu, offset, value);
          __asm__ volatile ("dsb sy" ::: "memory");
        }, [&]() { return mach_absolute_time () >= deadline; }, tlbStatus))
      failure = "SMMU TLB sync timeout";
  }
#endif
  uint32_t smr = read32 (smmu, 0x800 + 4 * index), s2cr = read32 (smmu, 0xc00 + 4 * index);
  uint32_t cbar = read32 (smmu, 0x1000 + 4 * bank), sctlr = read32 (cb, 0x0);
  IOLog ("NativeUfs: SMMU stream %#x -> slot %u bank %u: smr %x s2cr %x cbar %x sctlr %x%s%s\n", stream, index, bank, smr, s2cr, cbar, sctlr,
         failure ? ": " : "", failure ? failure : "");
  gRootDiagnostic.smr = smr; gRootDiagnostic.s2cr = s2cr;
  gRootDiagnostic.cbar = cbar; gRootDiagnostic.sctlr = sctlr;
  gRootDiagnostic.smmuId2 = read32 (smmu, 0x28);
  gRootDiagnostic.cba2r = read32 (smmu, 0x1800 + 4 * bank);
  if (failure) {
    rootStage ("SMMU readback");
    gRootDiagnostic.result = static_cast<uint32_t> (kIOReturnNotReady);
    rootDiagnosticFailure (failure);
    panic ("NATIVE_UFS smmu: %s idx=%u bank=%u cba2r=%x", failure, index, bank,
           gRootDiagnostic.cba2r.load ());
  }
  report[0] = index | (bank << 16);
  report[1] = cbar;
  report[2] = sctlr;
}

void NativeUfs::adoptAndRead (unsigned level)
{
  OSSharedPtr<IOMemoryMap> hcMap;
  uintptr_t hc = mapPhys (UFS_HC_BASE, UFS_HC_SIZE, hcMap);
  if (!hc) {
    panic ("NATIVE_UFS adopt: controller map failed");
  }
  // The controller's own request list is the one region its DMA is known to reach
  // (hardware 2026-10-17: a kernel-allocated buffer at 0xf080f000 reset the system when the
  // first command was issued, and nothing below 0xc8000000 is allocatable). The firmware
  // zeroed it; use 16 KiB from UTRLBA as ordinary cached memory (the DT marks the host
  // dma-coherent). Test instrument only: the kernel may also own these pages.
  uint64_t fwList = (uint64_t (read32 (hc, 0x54)) << 32) | read32 (hc, 0x50);
  if (!fwList || (fwList & 0xfff)) {
    panic ("NATIVE_UFS adopt: no usable firmware list base=%llx", fwList);
  }
  IOMemoryDescriptor *region = IOMemoryDescriptor::withPhysicalAddress (fwList, 16384, kIODirectionInOut);
  OSSharedPtr<IOMemoryMap> regionMap;
  if (region) {
    regionMap = OSSharedPtr<IOMemoryMap> (region->map (kIOMapAnywhere), OSNoRetain);
    region->release ();
  }
  if (!regionMap) {
    panic ("NATIVE_UFS adopt: firmware list map failed base=%llx", fwList);
  }
  uint8_t *virt = reinterpret_cast<uint8_t *> (regionMap->getVirtualAddress ());
  uint64_t phys = fwList;
  zero32 (virt, 16384);
  cacheClean (virt, 16384);
  // Layout: [0,4096) request list (slot 0 used), [4096,5120) command + response UPIU +
  // PRDT, [8192,16384) data.
  const uint32_t ucdOffset = 4096, rspOffset = 512, prdtOffset = 1024, dataOffset = 8192;
  uint32_t hcsBefore = read32 (hc, 0x30);
  uint32_t doorbellBefore = read32 (hc, 0x58);
  if (doorbellBefore != 0 || read32 (hc, 0x78) != 0) {
    panic ("NATIVE_UFS adopt: firmware request outstanding doorbell=%08x hcs=%08x", doorbellBefore, hcsBefore);
  }
  OSSharedPtr<IOMemoryMap> smmuMap;
  uint32_t smmuReport[3] = { 0, 0, 0 };
  write32 (hc, 0x24, 0);            // mask interrupts
  write32 (hc, 0x60, 0);            // stop the firmware's request list
  __asm__ volatile ("dsb sy" ::: "memory");
  unsigned stopLoops = 10000;
  while ((read32 (hc, 0x60) & 1) && stopLoops--) IODelay (10);
  if (read32 (hc, 0x60) & 1) panic ("NATIVE_UFS adopt: request list did not stop");
  smmuBypassStream (0x60, smmuMap, smmuReport, phys, 16384);
  write32 (hc, 0x50, static_cast<uint32_t> (phys));
  write32 (hc, 0x54, static_cast<uint32_t> (phys >> 32));
  write32 (hc, 0x20, 0xffffffffU);  // clear stale status
  write32 (hc, 0x60, 1);
  if (!waitSet (hc, 0x30, 0x2, 100000)) {
    panic ("NATIVE_UFS adopt: request list not ready hcs=%08x", read32 (hc, 0x30));
  }
  if (level == 3) {
    panic ("NATIVE_UFS adopt: list replaced\n"
           "phys=%llx hcs=%08x->%08x\n"
           "is=%08x db=%08x rsr=%08x ba=%08x bau=%08x ie=%08x",
           phys, hcsBefore, read32 (hc, 0x30), read32 (hc, 0x20), read32 (hc, 0x58),
           read32 (hc, 0x60), read32 (hc, 0x50), read32 (hc, 0x54), read32 (hc, 0x24));
  }

  auto command = [&] (uint8_t lun, const uint8_t *cdb, unsigned cdbLength, bool toHost, uint32_t length) -> UfsResult {
    uint8_t *utrd = virt;
    uint8_t *ucd = virt + ucdOffset;
    zero32 (utrd, 32);
    zero32 (ucd, 1024 + 16);
    zero32 (virt + dataOffset, 8192);
    ucd[0] = 0x01;                  // COMMAND UPIU
    ucd[1] = toHost ? 0x40 : 0x00;  // flags: read
    ucd[2] = lun;
    ucd[3] = 0;                     // task tag
    be32 (ucd + 12, length);        // expected data transfer length
    for (unsigned index = 0; index < cdbLength; index++) {
      ucd[16 + index] = cdb[index];
    }
    uint64_t ucdPhys = phys + ucdOffset;
    uint32_t direction = length ? (toHost ? 2U : 1U) : 0U;
    *reinterpret_cast<uint32_t *> (utrd + 0) = 0x10000000U | (direction << 25);
    *reinterpret_cast<uint32_t *> (utrd + 8) = 0x0fU;     // OCS: not completed
    *reinterpret_cast<uint32_t *> (utrd + 16) = static_cast<uint32_t> (ucdPhys);
    *reinterpret_cast<uint32_t *> (utrd + 20) = static_cast<uint32_t> (ucdPhys >> 32);
    *reinterpret_cast<uint32_t *> (utrd + 24) = (512U >> 2) | ((rspOffset >> 2) << 16);   // response length | offset (dwords)
    uint32_t prdEntries = length ? 1U : 0U;
    *reinterpret_cast<uint32_t *> (utrd + 28) = prdEntries | ((prdtOffset >> 2) << 16);
    if (length) {
      uint64_t dataPhys = phys + dataOffset;
      uint8_t *prd = ucd + prdtOffset;
      *reinterpret_cast<uint32_t *> (prd + 0) = static_cast<uint32_t> (dataPhys);
      *reinterpret_cast<uint32_t *> (prd + 4) = static_cast<uint32_t> (dataPhys >> 32);
      *reinterpret_cast<uint32_t *> (prd + 12) = length - 1;
    }
    cacheClean (virt, 16384);
    write32 (hc, 0x20, 0xffffffffU);
    write32 (hc, 0x58, 1);          // ring slot 0
    UfsResult result = { 0xf, 0xff, 0xff, 0, 0, 0 };
    bool done = false;
    for (unsigned loops = 0; loops < 100000; loops++) {
      if (!(read32 (hc, 0x58) & 1)) {
        done = true;
        break;
      }
      IODelay (1);
    }
    cacheCleanInvalidate (virt, 16384);
    if (!done) {
      return result;
    }
    result.ocs = *reinterpret_cast<volatile uint32_t *> (utrd + 8) & 0xff;
    const uint8_t *rsp = ucd + rspOffset;
    result.response = rsp[6];
    result.scsi = rsp[7];
    // Response UPIU: 12-byte header, residual count, 16 reserved bytes, then the data segment
    // (2-byte sense length + sense data) at offset 32.
    result.seg = (uint32_t (rsp[10]) << 8) | rsp[11];
    result.senseLen = (uint32_t (rsp[32]) << 8) | rsp[33];
    result.sense = ((rsp[36] & 0xfU) << 16) | (uint32_t (rsp[46]) << 8) | rsp[47];
    return result;
  };

  // NOP OUT (kind 0) and Query read requests (kind 1: opcode 0x05 READ FLAG, 0x03 READ ATTRIBUTE).
  // Read-only: no data segment, no state change on the device. Returns the UPIU response byte and
  // the 32-bit value field (attributes) or flag byte via *value; ocs 0xf means no completion.
  auto query = [&] (unsigned kind, uint8_t opcode, uint8_t idn, uint32_t *value, uint32_t *respByte) -> uint32_t {
    uint8_t *utrd = virt;
    uint8_t *ucd = virt + ucdOffset;
    zero32 (utrd, 32);
    zero32 (ucd, 1024 + 16);
    if (kind == 0) {
      ucd[0] = 0x00;                // NOP OUT
    } else {
      ucd[0] = 0x16;                // QUERY REQUEST
      ucd[5] = 0x01;                // query function (header dword 1, byte 1): standard read request
      ucd[12] = opcode;
      ucd[13] = idn;
    }
    ucd[3] = 1;                     // task tag
    uint64_t ucdPhys = phys + ucdOffset;
    *reinterpret_cast<uint32_t *> (utrd + 0) = 0x10000000U;
    *reinterpret_cast<uint32_t *> (utrd + 8) = 0x0fU;
    *reinterpret_cast<uint32_t *> (utrd + 16) = static_cast<uint32_t> (ucdPhys);
    *reinterpret_cast<uint32_t *> (utrd + 20) = static_cast<uint32_t> (ucdPhys >> 32);
    *reinterpret_cast<uint32_t *> (utrd + 24) = (512U >> 2) | ((rspOffset >> 2) << 16);
    *reinterpret_cast<uint32_t *> (utrd + 28) = (prdtOffset >> 2) << 16;
    cacheClean (virt, 16384);
    write32 (hc, 0x20, 0xffffffffU);
    write32 (hc, 0x58, 1);
    bool done = false;
    for (unsigned loops = 0; loops < 100000; loops++) {
      if (!(read32 (hc, 0x58) & 1)) {
        done = true;
        break;
      }
      IODelay (1);
    }
    cacheCleanInvalidate (virt, 16384);
    if (!done) {
      return 0xf;
    }
    const uint8_t *rsp = ucd + rspOffset;
    *respByte = (uint32_t (rsp[0]) << 8) | rsp[6];     // response type << 8 | query/NOP response
    *value = getBe32 (rsp + 20);
    return *reinterpret_cast<volatile uint32_t *> (utrd + 8) & 0xff;
  };
  // Device state before waking it. Hardware 2026-10-17: NOP OUT answers, fDeviceInit = 0 (done),
  // bCurrentPowerMode = 0x33 (UFS-PowerDown) and every LU returns NOT READY. Linux resumes the
  // device with START STOP UNIT (power condition ACTIVE) to the UFS Device well-known LU 0xD0
  // (ufshcd_set_dev_pwr_mode); no user data is touched.
  uint32_t powerBefore = 0, powerAfter = 0, queryResp = 0, ignoredValue = 0;
  uint32_t wakeStatus = 0xee;
  if (level == 5 || level == 9) {
    query (1, 0x03, 0x02, &powerBefore, &queryResp);     // READ ATTRIBUTE bCurrentPowerMode
    uint8_t ssu[6] = { 0x1b, 0, 0, 0, 0x10, 0 };          // START STOP UNIT, power condition ACTIVE
    UfsResult w = command (0xd0, ssu, 6, false, 0);
    wakeStatus = (w.ocs << 16) | (w.response << 8) | w.scsi;
    for (unsigned settle = 0; settle < 50; settle++) {
      IODelay (1000);
    }
    query (1, 0x03, 0x02, &powerAfter, &queryResp);
    (void) ignoredValue;
  }
  if (level == 4) {
    uint8_t tur0[6] = { 0, 0, 0, 0, 0, 0 };
    UfsResult t = command (0, tur0, 6, false, 0);
    const uint8_t *rsp0 = virt + ucdOffset + rspOffset;
    panic ("NATIVE_UFS adopt: TEST UNIT READY lun0\n"
           "ocs=%x resp=%02x scsi=%02x\n"
           "phys=%llx hcs=%08x->%08x smmu idx/bank=%08x cbar=%08x\n"
           "is=%08x db=%08x rsr=%08x\n"
           "rsp=%08x %08x",
           t.ocs, t.response, t.scsi, phys, hcsBefore, read32 (hc, 0x30), smmuReport[0], smmuReport[1],
           read32 (hc, 0x20), read32 (hc, 0x58), read32 (hc, 0x60), getBe32 (rsp0), getBe32 (rsp0 + 4));
  }
  uint32_t hcsAfter = 0;
  const unsigned maxLun = 6;
  uint32_t status[maxLun], last[maxLun], blockSize[maxLun], senseOf[maxLun];
  for (unsigned lun = 0; lun < maxLun; lun++) {
    status[lun] = 0xee; last[lun] = 0; blockSize[lun] = 0; senseOf[lun] = 0;
    uint8_t tur[6] = { 0x00, 0, 0, 0, 0, 0 };
    UfsResult r = { 0xf, 0xff, 0xff, 0, 0, 0 };
    for (unsigned attempt = 0; attempt < 3; attempt++) {
      r = command (static_cast<uint8_t> (lun), tur, 6, false, 0);
      if (lun == 0 && attempt == 0 && r.ocs == 0xf) {
        // Never completed: stop here and report instead of waiting out every command.
        const uint8_t *rsp = virt + ucdOffset + rspOffset;
        panic ("NATIVE_UFS adopt: first command did not complete\n"
               "phys=%llx hcs=%08x->%08x\n"
               "is=%08x db=%08x rsr=%08x ba=%08x\n"
               "utrd2=%08x rsp=%08x %08x",
               phys, hcsBefore, read32 (hc, 0x30),
               read32 (hc, 0x20), read32 (hc, 0x58), read32 (hc, 0x60), read32 (hc, 0x50),
               *reinterpret_cast<volatile uint32_t *> (virt + 8), getBe32 (rsp), getBe32 (rsp + 4));
      }
      if (r.ocs == 0 && r.scsi == 0) {
        break;
      }
    }
    uint8_t cap[10] = { 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    r = command (static_cast<uint8_t> (lun), cap, 10, true, 8);
    status[lun] = (r.ocs << 16) | (r.response << 8) | r.scsi;
    senseOf[lun] = r.sense;
    if (r.ocs == 0 && r.scsi == 0) {
      last[lun] = getBe32 (virt + dataOffset);
      blockSize[lun] = getBe32 (virt + dataOffset + 4);
    }
  }
  if (level == 9) {
    // Read-only GPT survey of LUN 0 (4096-byte blocks): header fields and CRCs for before/after
    // comparison, then every non-empty entry among the first 64. Nothing is written.
    if (blockSize[0] != 4096) {
      panic ("NATIVE_UFS gpt: unexpected LUN0 block size %08x", blockSize[0]);
    }
    uint8_t rd[10] = { 0x28, 0, 0, 0, 0, 1, 0, 0, 1, 0 };
    UfsResult h = command (0, rd, 10, true, 4096);
    if (h.ocs != 0 || h.scsi != 0) {
      panic ("NATIVE_UFS gpt: header read failed ocs=%x resp=%x scsi=%x", h.ocs, h.response, h.scsi);
    }
    const uint8_t *hdr = virt + dataOffset;
    auto le32 = [] (const uint8_t *at) -> uint32_t {
      return uint32_t (at[0]) | (uint32_t (at[1]) << 8) | (uint32_t (at[2]) << 16) | (uint32_t (at[3]) << 24);
    };
    auto le64 = [&] (const uint8_t *at) -> uint64_t {
      return uint64_t (le32 (at)) | (uint64_t (le32 (at + 4)) << 32);
    };
    uint32_t sig0 = le32 (hdr), sig1 = le32 (hdr + 4), hdrCrc = le32 (hdr + 16), entCrc = le32 (hdr + 88);
    uint64_t curLba = le64 (hdr + 24), bakLba = le64 (hdr + 32), firstUsable = le64 (hdr + 40), lastUsable = le64 (hdr + 48);
    uint64_t entLba = le64 (hdr + 72);
    uint32_t entCount = le32 (hdr + 80), entSize = le32 (hdr + 84);
    uint32_t guid0 = le32 (hdr + 56), guid1 = le32 (hdr + 60), guid2 = le32 (hdr + 64), guid3 = le32 (hdr + 68);
    if (sig0 != 0x20494645U || sig1 != 0x54524150U || entSize != 128 || entLba > 64) {
      panic ("NATIVE_UFS gpt: unexpected header sig=%08x %08x esz=%u elba=%llx", sig0, sig1, entSize, entLba);
    }
    uint32_t shown = entCount > 64 ? 64 : entCount;
    uint32_t blocks = (shown * 128 + 4095) / 4096;
    uint8_t rd2[10] = { 0x28, 0, 0, 0, 0, uint8_t (entLba), 0, 0, uint8_t (blocks), 0 };
    UfsResult e = command (0, rd2, 10, true, blocks * 4096);
    if (e.ocs != 0 || e.scsi != 0) {
      panic ("NATIVE_UFS gpt: entries read failed ocs=%x scsi=%x", e.ocs, e.scsi);
    }
    const uint8_t *ents = virt + dataOffset;
    static char text[3400];
    int used = snprintf (text, sizeof (text),
                         "NATIVE_UFS gpt LUN0 hdr crc=%08x ents crc=%08x cnt=%u\n"
                         "cur=%llx backup=%llx usable=%llx..%llx elba=%llx\n"
                         "disk guid %08x %08x %08x %08x last=%08x\n",
                         hdrCrc, entCrc, entCount, curLba, bakLba, firstUsable, lastUsable, entLba,
                         guid0, guid1, guid2, guid3, last[0]);
    unsigned column = 0, listed = 0;
    for (uint32_t index = 0; index < shown && used >= 0 && used < int (sizeof (text)) - 80; index++) {
      const uint8_t *entry = ents + index * 128;
      bool empty = true;
      for (unsigned b = 0; b < 16; b++) {
        if (entry[b]) { empty = false; break; }
      }
      if (empty) {
        continue;
      }
      char name[14];
      for (unsigned c = 0; c < 13; c++) {
        uint8_t lo = entry[56 + 2 * c], hi = entry[57 + 2 * c];
        name[c] = (hi == 0 && lo >= 32 && lo < 127) ? char (lo) : (lo ? '?' : 0);
        if (!name[c]) { name[c] = 0; break; }
      }
      name[13] = 0;
      used += snprintf (text + used, sizeof (text) - static_cast<size_t> (used), "%u:%s %llx-%llx%s", index, name,
                        le64 (entry + 32), le64 (entry + 40), (++column % 3) ? "  " : "\n");
      listed++;
    }
    if (used >= 0 && static_cast<size_t> (used) < sizeof (text))
      snprintf (text + used, sizeof (text) - static_cast<size_t> (used), "\nlisted=%u", listed);
    panic ("%s", text);
  }
  // INQUIRY of LUN 0: vendor/product bytes 8..23.
  uint8_t inquiry[6] = { 0x12, 0, 0, 0, 36, 0 };
  UfsResult inq = command (0, inquiry, 6, true, 36);
  uint32_t inqWord[4] = { 0, 0, 0, 0 };
  for (unsigned index = 0; index < 4; index++) {
    inqWord[index] = getBe32 (virt + dataOffset + 8 + index * 4);
  }
  // LBA 1 of LUN 0 holds the GPT header when the block size is 4096 (or 512).
  uint32_t gptStatus = 0xee, sig0 = 0, sig1 = 0;
  if (blockSize[0] >= 512 && blockSize[0] <= 4096) {
    uint8_t read10[10] = { 0x28, 0, 0, 0, 0, 1, 0, 0, 1, 0 };
    UfsResult g = command (0, read10, 10, true, blockSize[0]);
    gptStatus = (g.ocs << 16) | (g.response << 8) | g.scsi;
    if (g.ocs == 0 && g.scsi == 0) {
      sig0 = *reinterpret_cast<uint32_t *> (virt + dataOffset);
      sig1 = *reinterpret_cast<uint32_t *> (virt + dataOffset + 4);
    }
  }
  hcsAfter = read32 (hc, 0x30);
  panic ("NATIVE_UFS adopt+read\n"
         "hcs %08x->%08x pwr %08x->%08x ssu=%06x\n"
         "L0 st=%06x last=%08x bs=%08x sns=%06x\n"
         "L1 st=%06x last=%08x bs=%08x sns=%06x\n"
         "L2 st=%06x last=%08x bs=%08x sns=%06x\n"
         "L3 st=%06x last=%08x bs=%08x sns=%06x\n"
         "L4 st=%06x last=%08x bs=%08x sns=%06x\n"
         "L5 st=%06x last=%08x bs=%08x sns=%06x\n"
         "inq st=%06x %08x %08x %08x %08x\n"
         "inq sns=%06x slen=%x seg=%x\n"
         "rsp0 %08x %08x %08x %08x\n"
         "rsp8 %08x %08x %08x %08x\n"
         "gpt st=%06x sig=%08x %08x",
         hcsBefore, hcsAfter, powerBefore, powerAfter, wakeStatus,
         status[0], last[0], blockSize[0], senseOf[0], status[1], last[1], blockSize[1], senseOf[1],
         status[2], last[2], blockSize[2], senseOf[2], status[3], last[3], blockSize[3], senseOf[3],
         status[4], last[4], blockSize[4], senseOf[4], status[5], last[5], blockSize[5], senseOf[5],
         (inq.ocs << 16) | (inq.response << 8) | inq.scsi, inqWord[0], inqWord[1], inqWord[2], inqWord[3],
         inq.sense, inq.senseLen, inq.seg,
         getBe32 (virt + ucdOffset + rspOffset), getBe32 (virt + ucdOffset + rspOffset + 4),
         getBe32 (virt + ucdOffset + rspOffset + 8), getBe32 (virt + ucdOffset + rspOffset + 12),
         getBe32 (virt + ucdOffset + rspOffset + 32), getBe32 (virt + ucdOffset + rspOffset + 36),
         getBe32 (virt + ucdOffset + rspOffset + 40), getBe32 (virt + ucdOffset + rspOffset + 44),
         gptStatus, sig0, sig1);
}

// Read-only dump of the request list the firmware left (native-ufs-probe=6): shows where
// the firmware placed its descriptors, to compare with an allocation the controller's DMA
// is known to reach. Nothing is written and no register is touched except reads.
static uint32_t dumpWord (const volatile uint32_t *base, unsigned index)
{
  return base[index];
}

void NativeUfs::dumpFirmwareList (void)
{
  OSSharedPtr<IOMemoryMap> hcMap, listMap, ucdMap;
  uintptr_t hc = mapPhys (UFS_HC_BASE, UFS_HC_SIZE, hcMap);
  if (!hc) {
    panic ("NATIVE_UFS dump: controller map failed");
  }
  uint64_t listPhys = (uint64_t (read32 (hc, 0x54)) << 32) | read32 (hc, 0x50);
  uint32_t db = read32 (hc, 0x58), rsr = read32 (hc, 0x60), hcs = read32 (hc, 0x30);
  IOMemoryDescriptor *listDesc = IOMemoryDescriptor::withPhysicalAddress (listPhys, 4096, kIODirectionIn);
  if (!listDesc) {
    panic ("NATIVE_UFS dump: list descriptor failed phys=%llx", listPhys);
  }
  listMap = OSSharedPtr<IOMemoryMap> (listDesc->map (kIOMapAnywhere), OSNoRetain);
  listDesc->release ();
  if (!listMap) {
    panic ("NATIVE_UFS dump: list map failed phys=%llx", listPhys);
  }
  const volatile uint32_t *utrd = reinterpret_cast<const volatile uint32_t *> (listMap->getVirtualAddress ());
  uint64_t ucdPhys = (uint64_t (dumpWord (utrd, 5)) << 32) | dumpWord (utrd, 4);
  uint32_t ucd0 = 0, ucd1 = 0, ucd2 = 0, ucd3 = 0;
  if (ucdPhys) {
    IOMemoryDescriptor *ucdDesc = IOMemoryDescriptor::withPhysicalAddress (ucdPhys, 4096, kIODirectionIn);
    if (ucdDesc) {
      ucdMap = OSSharedPtr<IOMemoryMap> (ucdDesc->map (kIOMapAnywhere), OSNoRetain);
      ucdDesc->release ();
      if (ucdMap) {
        const volatile uint32_t *ucd = reinterpret_cast<const volatile uint32_t *> (ucdMap->getVirtualAddress ());
        ucd0 = dumpWord (ucd, 0); ucd1 = dumpWord (ucd, 1); ucd2 = dumpWord (ucd, 2); ucd3 = dumpWord (ucd, 3);
      }
    }
  }
  panic ("NATIVE_UFS dump: firmware list\n"
         "list=%llx hcs=%08x db=%08x rsr=%08x\n"
         "utrd0 %08x %08x %08x %08x\n"
         "utrd0 %08x %08x %08x %08x\n"
         "utrd1 %08x %08x %08x %08x\n"
         "ucd=%llx %08x %08x %08x %08x",
         listPhys, hcs, db, rsr,
         dumpWord (utrd, 0), dumpWord (utrd, 1), dumpWord (utrd, 2), dumpWord (utrd, 3),
         dumpWord (utrd, 4), dumpWord (utrd, 5), dumpWord (utrd, 6), dumpWord (utrd, 7),
         dumpWord (utrd, 8), dumpWord (utrd, 9), dumpWord (utrd, 10), dumpWord (utrd, 11),
         ucdPhys, ucd0, ucd1, ucd2, ucd3);
}

// Read-only dump of the apps SMMU (apps_smmu@15000000) global register space and the stream
// match entry for the UFS stream ID 0x60 (native-ufs-probe=7). SMMUv2 layout: sCR0 0x0,
// IDR0 0x20, sGFSR 0x48, SMR(n) 0x800+4n, S2CR(n) 0xc00+4n. Nothing is written.
void NativeUfs::inspectSmmu (void)
{
  OSSharedPtr<IOMemoryMap> map;
  uintptr_t smmu = mapPhys (0x15000000ULL, 0x1000, map);
  if (!smmu) {
    panic ("NATIVE_UFS smmu: map failed");
  }
  uint32_t scr0 = read32 (smmu, 0x00), idr0 = read32 (smmu, 0x20), idr1 = read32 (smmu, 0x24);
  uint32_t gfsr = read32 (smmu, 0x48);
  unsigned count = idr0 & 0xff;
  if (count > 128) {
    count = 128;
  }
  unsigned match = 0xffff, valid = 0, typeCount[4] = { 0, 0, 0, 0 };
  uint32_t matchSmr = 0, matchS2cr = 0;
  for (unsigned index = 0; index < count; index++) {
    uint32_t smr = read32 (smmu, 0x800 + 4 * index);
    uint32_t s2cr = read32 (smmu, 0xc00 + 4 * index);
    if (smr & 0x80000000U) {
      valid++;
      typeCount[(s2cr >> 16) & 3]++;
      uint32_t mask = (smr >> 16) & 0x7fff;
      if (match == 0xffff && (((smr ^ 0x60U) & 0x7fffU) & ~mask) == 0) {
        match = index;
        matchSmr = smr;
        matchS2cr = s2cr;
      }
    }
  }
  panic ("NATIVE_UFS smmu\n"
         "scr0=%08x idr0=%08x idr1=%08x gfsr=%08x\n"
         "nsmr=%u valid=%u types t0=%u t1=%u t2=%u\n"
         "sid0x60 match=%x smr=%08x s2cr=%08x",
         scr0, idr0, idr1, gfsr, count, valid, typeCount[0], typeCount[1], typeCount[2],
         match, matchSmr, matchS2cr);
}

// Read-only context-bank survey (native-ufs-probe=8): CBAR/CBA2R in gr1 and SCTLR/TTBR0 in the
// context banks, to find a bank the hypervisor leaves to us. Nothing is written.
void NativeUfs::inspectContextBanks (void)
{
  OSSharedPtr<IOMemoryMap> map;
  uintptr_t smmu = mapPhys (0x15000000ULL, 0xd0000, map);
  if (!smmu) {
    panic ("NATIVE_UFS cb: map failed");
  }
  uint32_t idr1 = read32 (smmu, 0x24);
  unsigned numCb = idr1 & 0xff;
  unsigned globalPages = 1U << (((idr1 >> 28) & 7) + 1);
  if (globalPages > 128 || numCb > 128 || (globalPages + numCb) * 0x1000 > 0xd0000) {
    panic ("NATIVE_UFS cb: unexpected geometry idr1=%08x", idr1);
  }
  unsigned cbarZero = 0, sctlrZero = 0, mSet = 0, bothZero = 0;
  uint32_t firstZero = 0xffff;
  for (unsigned index = 0; index < numCb; index++) {
    uint32_t cbar = read32 (smmu, 0x1000 + 4 * index);
    uint32_t sctlr = read32 (smmu + (globalPages + index) * 0x1000, 0x0);
    cbarZero += cbar == 0;
    sctlrZero += sctlr == 0;
    mSet += (sctlr & 1) != 0;
    if (cbar == 0 && sctlr == 0) {
      bothZero++;
      if (firstZero == 0xffff) {
        firstZero = index;
      }
    }
  }
  uintptr_t cb0 = smmu + globalPages * 0x1000, cb1 = cb0 + 0x1000, cbLast = cb0 + (numCb - 1) * 0x1000;
  panic ("NATIVE_UFS cb survey\n"
         "ncb=%u pages=%u cbar0=%u sctlr0=%u msset=%u both0=%u first0=%x\n"
         "cbar[0]=%08x cbar[1]=%08x cbar[%u]=%08x\n"
         "sctlr[0]=%08x sctlr[1]=%08x sctlr[last]=%08x\n"
         "cba2r[0]=%08x cba2r[1]=%08x",
         numCb, globalPages, cbarZero, sctlrZero, mSet, bothZero, firstZero,
         read32 (smmu, 0x1000), read32 (smmu, 0x1004), numCb - 1, read32 (smmu, 0x1000 + 4 * (numCb - 1)),
         read32 (cb0, 0), read32 (cb1, 0), read32 (cbLast, 0),
         read32 (smmu, 0x1800), read32 (smmu, 0x1804));
}

// ======================================================================================
// Root media: the live controller as a read-only block device.
//
// One shared host serves every block device: up to kSlots commands in flight, each in its own request slot
// (RootTransportLayout.h), polled (interrupts stay masked) unless native-ufs-irq=1 (CompletionIrq.h). The DMA region is ordinary cached, physically contiguous kernel memory with
// explicit cache maintenance around each command (the stream is mapped through the reserved
// apps_smmu bypass context bank by smmuBypassStream, so physical addresses are used as-is).
// Nothing here writes to the storage: only INQUIRY-class and READ(10) commands are built, plus
// the single START STOP UNIT that wakes the device from the power-down the firmware left.
// ======================================================================================
namespace {
#include "RootTransportLayout.h"

struct UfsHost {
  OSSharedPtr<IOMemoryMap> hcMap, smmuMap;
  uintptr_t hc;
  IOBufferMemoryDescriptor *dma;
  uint8_t *virt;
  uint64_t phys;
  uint32_t dmaBytes;
  IOLock *lock;   // the command slot pool's (RootCommands.h)
  UfsAtomicField<bool, true> ready;
  UfsAtomicField<bool, true> poisoned = false;
  uintptr_t smmu = 0, cb = 0;
};
UfsHost gHost = { OSSharedPtr<IOMemoryMap> (), OSSharedPtr<IOMemoryMap> (), 0, nullptr, nullptr, 0, 0, nullptr, false };
// Command slots in use (1 to kSlots), for the log.
extern "C" volatile uint32_t native_ufs_slots = 0;

static IOReturn recordTransport (IOReturn result, uint32_t ocs)
{
  gRootDiagnostic.result = static_cast<uint32_t> (result);
  gRootDiagnostic.ocs = ocs;
  if (result != kIOReturnSuccess && gRootDiagnosticEnabled) {
    // Read only the already mapped HC's status/registers used by this driver.
    gRootDiagnostic.hcs = read32 (gHost.hc, 0x30);
    gRootDiagnostic.hce = read32 (gHost.hc, 0x34);
    gRootDiagnostic.doorbell = read32 (gHost.hc, 0x58);
    gRootDiagnostic.interrupt = read32 (gHost.hc, 0x20);
    gRootDiagnostic.list = uint64_t (read32 (gHost.hc, 0x50)) |
                          (uint64_t (read32 (gHost.hc, 0x54)) << 32);
    gRootDiagnostic.runStop = read32 (gHost.hc, 0x60);
    gRootDiagnostic.ahit = read32 (gHost.hc, 0x18);
    for (unsigned i = 0; i < 5; ++i) gRootDiagnostic.uic[i] = read32 (gHost.hc, 0x38 + 4 * i);
    if (gHost.smmu && gHost.cb) {
      gRootDiagnostic.gfsr = read32 (gHost.smmu, 0x48);
      gRootDiagnostic.gsyn = read32 (gHost.smmu, 0x54);
      gRootDiagnostic.fsr = read32 (gHost.cb, 0x58);
      gRootDiagnostic.fsyn = read32 (gHost.cb, 0x68);
      gRootDiagnostic.far = uint64_t (read32 (gHost.cb, 0x60)) |
                            (uint64_t (read32 (gHost.cb, 0x64)) << 32);
    }
  }
  return result;
}

static void cacheCivac (const void *start, size_t length)
{
  uintptr_t address = reinterpret_cast<uintptr_t> (start) & ~uintptr_t (63);
  uintptr_t end = reinterpret_cast<uintptr_t> (start) + length;
  for (; address < end; address += 64) {
    __asm__ volatile ("dc civac, %0" :: "r" (address) : "memory");
  }
  __asm__ volatile ("dsb sy" ::: "memory");
}

// Device-owned cache lines must not be written back over DMA results. All
// callers use complete 64-byte lines from the dedicated page-aligned buffer.
static void cacheInvalidate (const void *start, size_t length)
{
  __asm__ volatile ("dsb sy" ::: "memory");
  uintptr_t address = reinterpret_cast<uintptr_t> (start);
  for (uintptr_t end = address + length; address < end; address += 64) {
    __asm__ volatile ("dc ivac, %0" :: "r" (address) : "memory");
  }
  __asm__ volatile ("dsb sy" ::: "memory");
}

static void hostWrite (unsigned offset, uint32_t value)
{
  __asm__ volatile ("dsb sy" ::: "memory");
  write32 (gHost.hc, offset, value);
  __asm__ volatile ("dsb sy" ::: "memory");
}

// The UIC command completion (IS.UCCS) by event when the completion interrupt is on (k11-ufs-irq, CompletionIrq.h): the
// waiter sleeps until the handler announces the command (RootQueue.h's hostLinkCommand and native_ufs_dme_get below),
// the bounded poll otherwise. Defined with the completion interrupt; RootQueue.h only calls it.
static uint32_t hostUicSeen (void);
static bool hostWaitUic (uint32_t seen, unsigned timeoutMs);

#include "RootQueue.h"

// Completion interrupt hooks of RootCommands.h; defined after it.
static uint32_t hostCompletionCount (unsigned slot);
static bool hostInterruptMode (void);
static bool hostIrqIssue (uint32_t bit);
static void hostIrqQuiesce (bool quiesce);
static void hostWaitCompletion (unsigned slot, uint32_t seen, uint64_t started, uint32_t bytes, uint64_t *slept);
static void hostWaitBegin (void);
static void hostWaitEnd (uint32_t bytes, uint64_t waited, uint64_t slept);
static void hostQosQuiesce (void);
static uint64_t hostDmaAddress (const void *va);
// native-ufs-perf=1's accounting (defined with the completion wait below).
static uint64_t hostPerfNow (void);
static void hostPerfSpan (unsigned kind, uint64_t start, uint64_t bytes);
static void hostPerfDepth (int delta);
#include "RootCommands.h"
#include "RootDevice.h"

#if defined(NATIVE_UFS_SM8750) && NATIVE_UFS_SM8750
// UniXNU-piano: the power contract's UFS side (RootPower.h: native-ufs-suspend=1, native-ufs-ahit=MS) and its port.
static uint64_t hostPowerMicros (uint64_t ticks)
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds (ticks, &ns);
  return ns / 1000;
}
static void hostPowerLog (const char *format, ...) __attribute__((format(printf, 1, 2)));
static void hostPowerLog (const char *format, ...)
{
  char line[400];
  va_list ap;
  va_start (ap, format);
  vsnprintf (line, sizeof (line), format, ap);
  va_end (ap);
  IOLog ("NativeUfs: %s\n", line);
}
// The root disk cannot come back: say so on the console first (the mailbox keeps it), then a panic rather than a system that hangs on
// its next file access.
static void hostPowerPanic (const char *text)
{
  IOLog ("NativeUfs: %s\n", text);
  IOSleep (200);
  panic ("NativeUfs: %s", text);
}
// RootQueue.h's aggregation notices (ufs-iacr): the fallback for this boot is a boot-log line, never a refused takeover.
static void hostIacrNotice (const char *detail)
{
  hostPowerLog ("interrupt aggregation: %s", detail);
}
#include "RootPower.h"
// ufs-ahit: RootRecover.h's port (the interrupt and the CPU latency hold are defined below; the lock is allocated at the bring-up).
static IOLock *gRecoverLock = nullptr;
static uintptr_t hostRecoverSelf (void) { return reinterpret_cast<uintptr_t> (current_thread ()); }
static bool hostRecoverCanBlock (void) { return !gHostPanic && ml_get_interrupts_enabled () && preemption_enabled (); }
static void hostRecoverIrq (bool restore);
static void hostRecoverAhitChanged (uint64_t idleUs);
#include "RootRecover.h"
#include "RootShutdown.h"
#endif

// ---- Completion interrupt (UniXNU-piano, native-ufs-irq=1; CompletionIrq.h) ---------------------------------------------------------
// The controller's interrupt (GIC SPI 265, level high; the DT's ufs@1d84000) through ArmCpu's armcpu_spi_attach (PianoIrq.h's
// SpiLine: one handler per INTID, no detach and no mask in this kernel, so the source is masked with IE and a storm at the
// distributor). IE = UTRCS | UCCS and the fatal bits, as UFSHCI's legacy doorbell mode under Linux ufshcd; interrupt aggregation stays off
// unless native-ufs-iacr=1 (RootQueue.h, strictly opt-in). The handler acknowledges UTRCS and wakes the waiters of the commands whose doorbell bits cleared (UCCS it
// acknowledges and announces to the UIC command's waiter, hostWaitUic: DME_GET and the link commands sleep on the same line
// instead of yield-spinning, k11-ufs-irq); a waiter polls
// for its spin budget (native-ufs-irq-spin=US, machdep.native_ufs_irq_spin) and then sleeps until its entry is announced or a
// timeout (1..8 ms), and always rechecks its own doorbell bit and OCS. Without the switch (native-ufs-irq=0, the A/B
// fallback) nothing is attached, no entry carries the
// I bit, IE stays 0 and every wait is the 2 us poll as before. Also polled whatever the switch says: the bring-up before the proof,
// the panic path, a caller that cannot block, a system sleep's link commands, and everything after a refused attach, a failed
// proof, kUfsIrqMissLimit lost interrupts in a row, a storm or a fatal status.
constexpr uint32_t kUfsSpi = 265;
static UfsIrqCore gIrq = {};
static pianoirq::SpiLine gIrqLine = {};
static IOLock *gIrqLock = nullptr;   // one ufsIrqApply at a time (the live switch, a sleep, the start)
static bool gIrqTried = false, gIrqSysctls = false;
static uint32_t gIrqReported = kUfsIrqNever;
// The UIC command's announce count (k11-ufs-irq): the handler kicks it on every acknowledged UCCS (HostIrqPort's
// uicDone, pianoirq::kick); a waiter holds the count read before its command (hostUicSeen) and a bump ends its sleep.
static volatile uint32_t gUicGen = 0;
static uint32_t hostUicSeen (void) { return __atomic_load_n (&gUicGen, __ATOMIC_ACQUIRE); }

static uint32_t hostCompletionCount (unsigned slot) { return __atomic_load_n (&gSlotGen[slot], __ATOMIC_ACQUIRE); }
static bool hostInterruptMode (void) { return ufsIrqOn (gIrq) && !gHostPanic; }
static bool hostIrqIssue (uint32_t bit)
{
  if (!ufsIrqArmed (gIrq)) return false;
  ufsIrqBeforeDoorbell (gIrq, bit);
  return true;
}

// ---- Read path switches (UniXNU-piano, 2026-11-14, the boot-time lane) --------------------------------------------------------------
// The 27.3 boot reads about 2.4 GB from the root windows between launchd's exec and dyld's shared cache (bt1: 60-80 MB/s, about 600
// copies of up to 128 KiB a second). Every switch is off by default, which is the read path as it was: each window read runs in the
// caller's thread through one of four 128 KiB bounces, one command at a time, its wait a 2 us IODelay spin.
//   native-ufs-perf=1        per-second timing lines with native-ufs-iolog (it starts the iolog for 120 s when absent): requests,
//                            their sizes and queue depth, the commands' slot wait, cache clean, device, invalidate and copy times; the
//                            link's gear and lanes once after the bring-up. Observation only.
//   native-ufs-async=N       N read worker threads (1..31): a window read is queued and the caller goes on; each worker serves one read
//                            at a time with its own bounce, so up to N commands are on the device at once. A full request pool serves
//                            the read in the caller's thread as before. Writes never go through the workers.
//   native-ufs-bounce=KiB    each window's bounces this big (128..1024; physically contiguous, DMA-reachable, else 128 KiB as before):
//                            one command of up to 1 MiB per bounce instead of 128 KiB.
//   native-ufs-maxio=KiB     publish IOMaximumByteCountRead / IOMaximumBlockCountRead on each window (64..16384), so the layers above
//                            size their reads to it. Absent: no property, as before. Read side only.
//   native-ufs-nap=US        a read worker whose command has run longer than native-ufs-nap-spin=US (default 30) sleeps US
//                            microseconds between polls (1..1000) instead of spinning. Only the workers; every other caller spins.
//   native-ufs-direct=1      a window read whose start and length are whole device blocks and whose buffer is whole, reachable pages is
//                            read by DMA straight into those pages (one command per 1 MiB, the pages cleaned before and invalidated
//                            after by physical address), no bounce and no copy; any other read goes through a bounce as before.
//                            Development (unverified) builds only: a verified window must check a snapshot the client cannot touch.
//   native-ufs-fast=1        async 8, bounce 1024, maxio 1024, nap 25 (each explicit switch above wins; not direct).
static bool gPerf = false;
static unsigned gReadWorkers = 0;
static uint32_t gBounceBytes = kDataMax, gMaxIoBytes = 0, gNapUs = 0, gNapSpinUs = 30;
static UfsAtomicField<uint32_t> gSpinUs = 200;
static uint64_t gNapSpinTicks = 0;
static constexpr unsigned kReadWorkersMax = 31;   // UniXNU-piano 2026-11-29 (ufs-slots): was 16
static thread_t gReadThread[kReadWorkersMax];
static unsigned gReadThreads = 0;
static bool hostIsReadWorker (void)
{
  const thread_t self = current_thread ();
  for (unsigned i = 0; i < gReadThreads; ++i) if (gReadThread[i] == self) return true;
  return false;
}

// native-ufs-perf=1: sums of spans (count, time, bytes, longest) per kind, the request size histogram, and the time-weighted depth of
// the requests in the windows and of the commands on the device (from which the busy share of each second).
enum : unsigned { kUfsPerfRequest = kUfsPerfCommandKinds, kUfsPerfQueue, kUfsPerfCopy, kUfsPerfBounceWait, kUfsPerfDirect, kUfsPerfFlush,
                  kUfsPerfKinds };
struct UfsPerfSum { uint64_t count, ticks, bytes, maxTicks; };
static UfsPerfSum gPerfSum[kUfsPerfKinds];
static constexpr unsigned kPerfSizeBuckets = 10;   // <=4K, 8K, 16K, 32K, 64K, 128K, 256K, 512K, 1M, more
static uint64_t gPerfSize[kPerfSizeBuckets], gPerfUnaligned = 0;
struct UfsPerfDepth { uint32_t now, max; uint64_t last, area, busy; };
static UfsPerfDepth gPerfRequests = {}, gPerfCommands = {};
static IOSimpleLock *gPerfLock = nullptr;

static uint64_t hostPerfNow (void) { return gPerf ? mach_absolute_time () : 0; }
static void hostPerfSpan (unsigned kind, uint64_t start, uint64_t bytes)
{
  if (!start || kind >= kUfsPerfKinds) return;
  const uint64_t spent = mach_absolute_time () - start;
  UfsPerfSum &sum = gPerfSum[kind];
  __atomic_fetch_add (&sum.count, 1, __ATOMIC_RELAXED);
  __atomic_fetch_add (&sum.ticks, spent, __ATOMIC_RELAXED);
  __atomic_fetch_add (&sum.bytes, bytes, __ATOMIC_RELAXED);
  uint64_t seen = __atomic_load_n (&sum.maxTicks, __ATOMIC_RELAXED);
  while (spent > seen && !__atomic_compare_exchange_n (&sum.maxTicks, &seen, spent, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) { }
}
static void perfDepth (UfsPerfDepth &depth, int delta)
{
  if (!gPerf || !gPerfLock || gHostPanic) return;
  const uint64_t now = mach_absolute_time ();
  IOSimpleLockLock (gPerfLock);
  if (depth.last && now > depth.last) {
    depth.area += (now - depth.last) * depth.now;
    if (depth.now) depth.busy += now - depth.last;
  }
  depth.last = now;
  if (delta > 0) ++depth.now;
  else if (depth.now) --depth.now;
  if (depth.now > depth.max) depth.max = depth.now;
  IOSimpleLockUnlock (gPerfLock);
}
static void hostPerfDepth (int delta) { perfDepth (gPerfCommands, delta); }

struct HostIrqPort {
  uint64_t started;
  // The handler's side.
  uint32_t status () { return read32 (gHost.hc, 0x20); }
  void ack (uint32_t bits) { hostWrite (0x20, bits); }
  // ufs-iacr (RootQueue.h): Linux ufshcd_reset_intr_aggr's word, before the handler reads the doorbell; nothing without
  // aggregation active (native-ufs-iacr=1 AND the controller took the parameters: writing it after a fallback would
  // re-enable IAEN with stale parameters).
  void aggrReset () { if (gUfsIacrActive) hostWrite (0x4c, kUfsIacrResetWord); }
  uint32_t doorbell () { return read32 (gHost.hc, 0x58); }
  void enable (uint32_t ie) { hostWrite (0x24, ie); }
  uint64_t now () { return mach_absolute_time (); }
  void completed (unsigned entry)
  {
    const int slot = gEntrySlot[entry];
    if (slot >= 0) pianoirq::kick (&gSlotGen[slot]);
  }
  void uicDone () { pianoirq::kick (&gUicGen); }
  bool stray () { return gIrqLine.stray (); }
  // The waiter's side.
  bool canBlock () { return !gHostPanic && ml_get_interrupts_enabled () && preemption_enabled (); }
  uint64_t spinTicks ()
  {
    uint64_t ticks = 0;
    nanoseconds_to_absolutetime (uint64_t (gSpinUs.load ()) * 1000, &ticks);
    return ticks;
  }
  uint64_t micros (uint64_t ticks)
  {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds (ticks, &ns);
    return ns / 1000;
  }
  void spin ()
  {
    // native-ufs-nap=US: a read worker past its spin budget sleeps between polls (a timed wait without leeway; nothing wakes it
    // early, the next poll comes after US microseconds). Never in a panic, with interrupts masked, or in any other thread.
    if (gNapUs && !gHostPanic && mach_absolute_time () - started >= gNapSpinTicks && ml_get_interrupts_enabled () &&
        preemption_enabled () && hostIsReadWorker ()) {
      assert_wait_timeout_with_leeway ((event_t) &gNapUs, THREAD_UNINT, TIMEOUT_URGENCY_SYS_CRITICAL | TIMEOUT_URGENCY_LEEWAY, gNapUs, 0,
                                       NSEC_PER_USEC);
      thread_block (THREAD_CONTINUE_NULL);
      return;
    }
    IODelay (2);
  }
  bool finished (unsigned entry)
  {
    const int index = gEntrySlot[entry];
    if (index < 0 || (read32 (gHost.hc, 0x58) & (1U << entry))) return false;
    HardwareTransferPort command = { gSlotGeom[index], 0 };
    return command.completedOcs () != 15;
  }
  // auto's lead (ufs-qos): a precise timed wait on the slot's completion count (the interrupt's kick ends it early).
  void nap (unsigned entry, uint32_t seen, uint64_t ticks)
  {
    const int slot = gEntrySlot[entry];
    if (slot < 0) return;
    uint64_t ns = 0;
    absolutetime_to_nanoseconds (ticks, &ns);
    if (!ns) return;
    assert_wait_timeout_with_leeway ((event_t) (uintptr_t) &gSlotGen[slot], THREAD_UNINT,
                                     TIMEOUT_URGENCY_SYS_CRITICAL | TIMEOUT_URGENCY_LEEWAY, static_cast<uint32_t> (ns), 0, 1);
    if (hostCompletionCount (static_cast<unsigned> (slot)) != seen) {
      clear_wait (current_thread (), THREAD_AWAKENED);
      return;
    }
    thread_block (THREAD_CONTINUE_NULL);
  }
  bool block (unsigned entry, uint32_t seen, uint32_t us)
  {
    const int slot = gEntrySlot[entry];
    if (slot < 0) { IODelay (2); return false; }
    assert_wait_timeout ((event_t) (uintptr_t) &gSlotGen[slot], THREAD_UNINT, us, NSEC_PER_USEC);
    if (hostCompletionCount (static_cast<unsigned> (slot)) != seen) {
      clear_wait (current_thread (), THREAD_AWAKENED);
      return true;
    }
    thread_block (THREAD_CONTINUE_NULL);
    return hostCompletionCount (static_cast<unsigned> (slot)) != seen;
  }
};

// The UIC command's completion (IS.UCCS; k11-ufs-irq): `seen` is the announce count read before the command was issued
// (hostUicSeen; one UIC command at a time under the host lock, so the first announce after it is this command's — the
// handler may acknowledge and announce between the issue and this call). With the mode on and the thread able to sleep:
// assert_wait on the announce count (the handler's uicDone kick ends it at once), in slices to the same bounded deadline
// as the poll of before (a command whose interrupt never came is found then, the UIC command's own checks decide as
// always). Otherwise the yield-spin of hostWaitRegister: early boot, the panic path, a system sleep's quiesced mode, and
// everything after a refused attach, a failed proof, lost interrupts, a storm or a fatal status. The register keeps its
// bit where the mode never acknowledged it, so both ends find the completion.
static bool hostWaitUic (uint32_t seen, unsigned timeoutMs)
{
  uint64_t deadline;
  clock_interval_to_deadline (timeoutMs, kMillisecondScale, &deadline);
  for (;;) {
    if ((read32 (gHost.hc, 0x20) & (1U << 10)) || hostUicSeen () != seen) return true;
    if (mach_absolute_time () >= deadline) return false;
    if (!ufsIrqOn (gIrq) || gHostPanic || !ml_get_interrupts_enabled () || !preemption_enabled ()) {
#if defined(NATIVE_UFS_SM8750) && NATIVE_UFS_SM8750
      // Early boot has no scheduler wakeup guarantee for IODelay.
#if defined(__aarch64__)
      __asm__ volatile ("yield");
#endif
#else
      IODelay (10);
#endif
      continue;
    }
    const uint64_t left = deadline - mach_absolute_time ();
    uint64_t ns = 0;
    absolutetime_to_nanoseconds (left, &ns);
    uint32_t us = static_cast<uint32_t> (ns / 1000 + 1);   // CompletionIrq.h's nap cap: the announce ends the slice early
    if (us > kUfsIrqNapMaxUs) us = kUfsIrqNapMaxUs;
    assert_wait_timeout ((event_t) &gUicGen, THREAD_UNINT, us, NSEC_PER_USEC);
    if (hostUicSeen () != seen) {
      clear_wait (current_thread (), THREAD_AWAKENED);
      continue;
    }
    thread_block (THREAD_CONTINUE_NULL);
  }
}

static void hostWaitCompletion (unsigned slot, uint32_t seen, uint64_t started, uint32_t bytes, uint64_t *slept)
{
  HostIrqPort port = { started };
  ufsIrqWait (port, gIrq, gSlotGeom[slot].entry, seen, started, bytes, slept,
              hostCommandsWaited ());
  // The handler cannot log: the first waiter after the mode went off for good says why (once per cause).
  if (ufsIrqArmed (gIrq) && !gHostPanic && port.canBlock ()) {
    const uint32_t state = ufsIrqState (gIrq);
    if (state >= kUfsIrqLost && __atomic_exchange_n (&gIrqReported, state, __ATOMIC_ACQ_REL) != state)
      IOLog ("NativeUfs: irq: completion interrupt OFF (%s): %llu entries, %llu strays, %llu misses; every wait polls again%s\n",
             ufsIrqStateName (state), (unsigned long long) ufsIrqRead (gIrq.stats.entries),
             (unsigned long long) ufsIrqRead (gIrq.stats.strays), (unsigned long long) ufsIrqRead (gIrq.stats.misses),
             state == kUfsIrqLost ? " (sysctl machdep.native_ufs_irq=1 tries again)" : "");
  }
}

static void hostInterrupt (void *)
{
  HostIrqPort port = { 0 };
  ufsIrqService (port, gIrq, &gOutstanding);
}

// A system sleep (RootPower.h): the source masked before the link goes into Hibern8 and unmasked when the queue is released.
static void hostIrqQuiesce (bool quiesce)
{
  if (quiesce) hostQosQuiesce ();   // ufs-qos: no latency hold across a system sleep
  if (!ufsIrqArmed (gIrq) || !gIrqLock) return;
  IOLockLock (gIrqLock);
  __atomic_store_n (&gIrq.quiesced, quiesce, __ATOMIC_RELEASE);
  HostIrqPort port = { 0 };
  ufsIrqApply (port, gIrq);
  IOLockUnlock (gIrqLock);
}

#if defined(NATIVE_UFS_RECOVER) && NATIVE_UFS_RECOVER
// ufs-ahit (RootRecover.h): the source masked for a link recovery; afterwards back, and a fatal state the handler recorded for the
// error just recovered is forgiven (the mode comes back on as before the error).
static void hostRecoverIrq (bool restore)
{
  if (restore) {
    uint32_t fatal = kUfsIrqFatal;
    __atomic_compare_exchange_n (&gIrq.failed, &fatal, 0U, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
  }
  hostIrqQuiesce (!restore);
}
#endif

// Zero copy (RootCommands.h): a kernel page's physical address, if the storage stream can reach it (gDmaLimit, from the SMMU's
// bypass width and the controller's 64-bit addressing, set at bring-up; 0 until then, so no zero copy).
static uint64_t gDmaLimit = 0;
static uint64_t hostDmaAddress (const void *va)
{
  const uint64_t address = ml_vtophys (reinterpret_cast<vm_offset_t> (va));
  return address && address < gDmaLimit && gDmaLimit - address >= 4096 ? address : 0;
}
// native-ufs-direct: clean and invalidate physical pages to the point of coherency (the kernel's own routine for incoherent I/O, by the
// physical aperture or a CPU window per page). `remaining` 0 always: a larger one would let it flush the whole cache by set/way.
extern "C" void dcache_incoherent_io_flush64 (addr64_t pa, unsigned int count, unsigned int remaining, unsigned int *res);
static void hostFlushPhys (const UfsPrd *prd, unsigned prds)
{
  const uint64_t start = hostPerfNow ();
  uint64_t bytes = 0;
  for (unsigned i = 0; i < prds; ++i) {
    unsigned int result = 0;
    dcache_incoherent_io_flush64 (prd[i].addr, prd[i].bytes, 0, &result);
    bytes += prd[i].bytes;
  }
  __asm__ volatile ("dsb sy" ::: "memory");
  hostPerfSpan (kUfsPerfFlush, start, bytes);
}
extern "C" void native_ufs_set_zero_copy (int on) { gZeroCopy = on != 0; }
extern "C" void native_ufs_set_spin (uint32_t us) { gSpinUs = us; }

// machdep.native_ufs_irq (0/1: the live switch; 1 also retries after lost interrupts), machdep.native_ufs_irq_spin (the spin budget
// in microseconds, 0..100000) and machdep.native_ufs_irq_stats (CompletionIrq.h's counters). Registered only with native-ufs-irq=1
// and a proven line.
static struct sysctl_oid gIrqOid, gIrqSpinOid, gIrqStatsOid, gAutoBytesOid, gAutoInflightOid, gAutoLeadOid, gAutoAloneOid;
static int irqSwitchSysctl (struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  int value = __atomic_load_n (&gIrq.wanted, __ATOMIC_ACQUIRE) ? 1 : 0;
  const int error = sysctl_handle_int (oid, &value, 0, req);
  if (error || !req->newptr) return error;
  if (value != 0 && value != 1) return EINVAL;
  IOLockLock (gIrqLock);
  __atomic_store_n (&gIrq.wanted, value == 1, __ATOMIC_RELEASE);
  if (value == 1 && __atomic_exchange_n (&gIrq.lost, false, __ATOMIC_ACQ_REL)) __atomic_store_n (&gIrqReported, uint32_t (kUfsIrqNever), __ATOMIC_RELEASE);
  HostIrqPort port = { 0 };
  const bool on = ufsIrqApply (port, gIrq);
  IOLockUnlock (gIrqLock);
  IOLog ("NativeUfs: irq: machdep.native_ufs_irq=%d: completion by %s (%s)\n", value, on ? "interrupt" : "polling",
         ufsIrqStateName (ufsIrqState (gIrq)));
  return 0;
}
// UniXNU-piano 2026-11-29 (ufs-slots): -1 = auto (CompletionIrq.h ufsIrqAutoBudget), 0..100000 a fixed budget in microseconds.
static uint64_t irqTicks (uint32_t us)
{
  uint64_t ticks = 0;
  nanoseconds_to_absolutetime (uint64_t (us) * 1000, &ticks);
  return ticks;
}
// ufs-qos: auto's knobs (boot native-ufs-irq-auto-bytes / -inflight / -lead, live machdep.native_ufs_irq_auto_*).
static uint32_t gAutoBytes = kUfsIrqSmallBytes, gAutoInflight = kUfsIrqAutoInflight, gAutoLeadUs = 0, gAutoAloneBytes = kUfsIrqAloneBytes;
static void irqAutoApply (void)
{
  __atomic_store_n (&gIrq.autoCapTicks, irqTicks (kUfsIrqAutoSpinMaxUs), __ATOMIC_RELAXED);
  __atomic_store_n (&gIrq.autoInitTicks, irqTicks (kUfsIrqAutoInitUs), __ATOMIC_RELAXED);
  __atomic_store_n (&gIrq.autoMarginTicks, irqTicks (kUfsIrqAutoMarginUs), __ATOMIC_RELAXED);
  __atomic_store_n (&gIrq.autoLeadTicks, irqTicks (gAutoLeadUs), __ATOMIC_RELAXED);
  __atomic_store_n (&gIrq.autoBytes, gAutoBytes, __ATOMIC_RELAXED);
  __atomic_store_n (&gIrq.autoInflight, gAutoInflight, __ATOMIC_RELAXED);
  __atomic_store_n (&gIrq.autoAloneCapTicks, irqTicks (kUfsIrqAutoAloneMaxUs), __ATOMIC_RELAXED);
  __atomic_store_n (&gIrq.autoAloneInitTicks, irqTicks (kUfsIrqAutoAloneInitUs), __ATOMIC_RELAXED);
  __atomic_store_n (&gIrq.autoAloneBytes, gAutoAloneBytes, __ATOMIC_RELAXED);
}
static void irqSpinSet (int value)
{
  if (value < 0) {
    irqAutoApply ();
    __atomic_store_n (&gIrq.autoSpin, true, __ATOMIC_RELEASE);
    return;
  }
  gSpinUs = static_cast<uint32_t> (value);
  __atomic_store_n (&gIrq.autoSpin, false, __ATOMIC_RELEASE);
}
static int irqSpinSysctl (struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  int value = __atomic_load_n (&gIrq.autoSpin, __ATOMIC_ACQUIRE) ? -1 : static_cast<int> (gSpinUs.load ());
  const int error = sysctl_handle_int (oid, &value, 0, req);
  if (error || !req->newptr) return error;
  if (value < -1 || value > 100000) return EINVAL;
  irqSpinSet (value);
  return 0;
}
static int irqAutoSysctl (struct sysctl_oid *oid, void *arg1, int arg2, struct sysctl_req *req)
{
  uint32_t *knob = static_cast<uint32_t *> (arg1);
  int value = static_cast<int> (*knob);
  const int error = sysctl_handle_int (oid, &value, 0, req);
  if (error || !req->newptr) return error;
  // bytes, in flight, lead us, alone bytes (0 = no alone class)
  const int lo = arg2 == 0 ? 512 : 0, hi = arg2 == 0 ? 1048576 : arg2 == 1 ? 31 : arg2 == 2 ? 1000 : 1048576;
  if (value < lo || value > hi) return EINVAL;
  *knob = static_cast<uint32_t> (value);
  irqAutoApply ();
  return 0;
}

// ---- The CPU latency hold while commands are waited for (ufs-qos; CpuQos.h) ---------------------------------------------------------
//   native-ufs-cpu-qos=US        the exit-latency limit while I/O is waited for (default 44, Android's ufs-qcom vote; 0 off). Any value
//                                below ret's 129 us leaves only WFI. Only while the completion waits can sleep (the interrupt on).
//   native-ufs-cpu-qos-linger=MS how long after the last wait the hold stays (default 10)
// Live: machdep.native_ufs_cpu_qos (us, 0 off), machdep.native_ufs_cpu_qos_linger (ms). Counters in machdep.native_ufs_slots_stats.
static UfsQos gQos;
static IOSimpleLock *gQosLock = nullptr;
static thread_call_t gQosCall = nullptr;
static bool gQosAvailable = NATIVE_UFS_CPU_QOS != 0;
struct HostQosPort {
  uint64_t now () { return mach_absolute_time (); }
  uint64_t ticks (uint32_t us) { return irqTicks (us); }
  int hold (uint32_t us)
  {
#if NATIVE_UFS_CPU_QOS
    return piano_cpuidle_latency_hold (us);
#else
    (void) us;
    return -1;
#endif
  }
  void release (int handle)
  {
#if NATIVE_UFS_CPU_QOS
    piano_cpuidle_latency_release (handle);
#else
    (void) handle;
#endif
  }
  bool wanted () { return ufsIrqOn (gIrq) && !gHostPanic; }
  void arm (uint64_t delay) { if (gQosCall) thread_call_enter_delayed (gQosCall, mach_absolute_time () + delay); }
  void lock () { IOSimpleLockLock (gQosLock); }
  void unlock () { IOSimpleLockUnlock (gQosLock); }
};
static void qosTimer (thread_call_param_t, thread_call_param_t)
{
  HostQosPort port;
  ufsQosTimer (port, gQos);
}
static void hostQosQuiesce (void)
{
  if (!gQosLock) return;
  HostQosPort port;
  ufsQosQuiesce (port, gQos);
}
static void hostWaitBegin (void)
{
  if (!gQosLock || gHostPanic) return;
  HostQosPort port;
  ufsQosBegin (port, gQos);
}
static void hostWaitEnd (uint32_t bytes, uint64_t waited, uint64_t slept)
{
  ufsIrqObserve (gIrq, bytes, waited, slept, hostCommandsWaited ());
  if (!gQosLock || gHostPanic) return;
  HostQosPort port;
  ufsQosEnd (port, gQos);
}
// At the bring-up (before the first command waits): the lock, the timer, the boot arguments.
static void hostQosStart (void)
{
  uint32_t us = 44, ms = 10;
  PE_parse_boot_argn ("native-ufs-cpu-qos", &us, sizeof (us));
  PE_parse_boot_argn ("native-ufs-cpu-qos-linger", &ms, sizeof (ms));
  if (!gQosAvailable || !(gQosLock = IOSimpleLockAlloc ())) { gQosLock = nullptr; return; }
  if (!(gQosCall = thread_call_allocate (qosTimer, nullptr))) { IOSimpleLockFree (gQosLock); gQosLock = nullptr; return; }
  gQos.limitUs = us <= 100000 ? us : 100000;
  gQos.lingerUs = (ms >= 1 && ms <= 10000 ? ms : 10) * 1000;
}
#if defined(NATIVE_UFS_RECOVER) && NATIVE_UFS_RECOVER
// ufs-ahit: the hold's linger never outlasts the auto-hibernate idle time (CpuQos.h lingerCapUs).
static void hostRecoverAhitChanged (uint64_t idleUs)
{
  __atomic_store_n (&gQos.lingerCapUs, idleUs > 0 && idleUs < 10000000 ? static_cast<uint32_t> (idleUs) : 0U, __ATOMIC_RELAXED);
}
#endif
static int qosSysctl (struct sysctl_oid *oid, void *, int arg2, struct sysctl_req *req)
{
  int value = arg2 ? static_cast<int> (gQos.lingerUs / 1000) : static_cast<int> (gQos.limitUs);
  const int error = sysctl_handle_int (oid, &value, 0, req);
  if (error || !req->newptr) return error;
  if (!gQosLock) return ENOTSUP;
  if (arg2 ? (value < 1 || value > 10000) : (value < 0 || value > 100000)) return EINVAL;
  HostQosPort port;
  if (arg2) ufsQosSet (port, gQos, gQos.limitUs, static_cast<uint32_t> (value) * 1000);
  else ufsQosSet (port, gQos, static_cast<uint32_t> (value), 0);
  return 0;
}

static int irqStatsSysctl (struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  char line[1024];
  HostIrqPort port = { 0 };
  ufsIrqFormat (gIrq, line, sizeof (line), gSpinUs.load (), gIrqLine.count (), __atomic_load_n (&gIrqLine.strays, __ATOMIC_RELAXED),
                [&] (uint64_t ticks) { return port.micros (ticks); });
  return SYSCTL_OUT (req, line, strlen (line) + 1);
}
static void irqSysctls (bool on)
{
  if (on == gIrqSysctls) return;
  gIrqSysctls = on;
  if (!on) {
    sysctl_unregister_oid (&gIrqOid);
    sysctl_unregister_oid (&gIrqSpinOid);
    sysctl_unregister_oid (&gAutoBytesOid);
    sysctl_unregister_oid (&gAutoInflightOid);
    sysctl_unregister_oid (&gAutoLeadOid);
    sysctl_unregister_oid (&gAutoAloneOid);
    sysctl_unregister_oid (&gIrqStatsOid);
    return;
  }
  // The handler and parent are assigned at run time (arm64e pointer authentication), as XblLogSnapshot.h's.
  const auto install = [] (struct sysctl_oid &oid, const char *name, uint32_t kind, const char *fmt,
                           int (*handler) (struct sysctl_oid *, void *, int, struct sysctl_req *)) {
    oid.oid_parent = &sysctl__machdep_children;
    oid.oid_number = OID_AUTO;
    oid.oid_kind = static_cast<int> (kind | CTLFLAG_LOCKED | CTLFLAG_OID2);
    oid.oid_name = name;
    oid.oid_handler = handler;
    oid.oid_fmt = fmt;
    oid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid (&oid);
  };
  install (gIrqOid, "native_ufs_irq", CTLTYPE_INT | CTLFLAG_RW, "I", irqSwitchSysctl);
  install (gIrqSpinOid, "native_ufs_irq_spin", CTLTYPE_INT | CTLFLAG_RW, "I", irqSpinSysctl);
  const auto knob = [&install] (struct sysctl_oid &oid, const char *name, uint32_t *value, int which) {
    oid.oid_arg1 = value;
    oid.oid_arg2 = which;
    install (oid, name, CTLTYPE_INT | CTLFLAG_RW, "I", irqAutoSysctl);
  };
  knob (gAutoBytesOid, "native_ufs_irq_auto_bytes", &gAutoBytes, 0);
  knob (gAutoInflightOid, "native_ufs_irq_auto_inflight", &gAutoInflight, 1);
  knob (gAutoLeadOid, "native_ufs_irq_auto_lead", &gAutoLeadUs, 2);
  knob (gAutoAloneOid, "native_ufs_irq_auto_alone", &gAutoAloneBytes, 3);
  install (gIrqStatsOid, "native_ufs_irq_stats", CTLTYPE_STRING | CTLFLAG_RD, "A", irqStatsSysctl);
}

// Once, when the transport is up (the LUN answered): native-ufs-irq=1 attaches the line, turns the mode on and proves it with one
// TEST UNIT READY whose completion the handler must acknowledge. Refused or unproven: IE 0 again, no entry carries the I bit, the
// line disabled at the distributor, and completion stays polled exactly as without the switch.
static void hostEnableInterrupt (void)
{
  // Args governance 2026-12-01: absent native-ufs-irq is the installed 1 (completion by interrupt); an explicit =0
  // (or any other value) keeps the polled path, as before.
  uint32_t want = 1, spin = 0;
  if (gIrqTried || (PE_parse_boot_argn ("native-ufs-irq", &want, sizeof (want)) && want != 1)) return;
  gIrqTried = true;
  // UniXNU-piano 2026-11-29 (ufs-defaults): the default is auto (CompletionIrq.h: only small or alone commands spin, to their measured
  // service time; the tablet's combined12 bench: auto + the CPU hold kept every QD1 row of spin 200 and won QD8/QD32 at a third less
  // CPU; spin 0 lost QD1 by a quarter). native-ufs-irq-spin=US a fixed budget (0: always sleep), native-ufs-irq-spin=auto as default.
  // The word is read as a string first: PE_parse_boot_argn would copy "auto" into the number's bytes.
  uint32_t knob = 0;
  if (PE_parse_boot_argn ("native-ufs-irq-auto-bytes", &knob, sizeof (knob)) && knob >= 512 && knob <= 1048576) gAutoBytes = knob;
  if (PE_parse_boot_argn ("native-ufs-irq-auto-inflight", &knob, sizeof (knob)) && knob <= 31) gAutoInflight = knob;
  if (PE_parse_boot_argn ("native-ufs-irq-auto-lead", &knob, sizeof (knob)) && knob <= 1000) gAutoLeadUs = knob;
  if (PE_parse_boot_argn ("native-ufs-irq-auto-alone", &knob, sizeof (knob)) && knob <= 1048576) gAutoAloneBytes = knob;
  char spinWord[12] = {};
  if (PE_parse_boot_arg_str ("native-ufs-irq-spin", spinWord, sizeof (spinWord)) && !strcmp (spinWord, "auto")) irqSpinSet (-1);
  else if (PE_parse_boot_argn ("native-ufs-irq-spin", &spin, sizeof (spin))) irqSpinSet (spin <= 100000 ? int (spin) : 100000);
  else irqSpinSet (-1);
  if (!(gIrqLock = IOLockAlloc ())) return;
  const uint32_t id = pianoirq::intid (kUfsSpi);
  const IOReturn attached = gIrqLine.attach (id, false, hostInterrupt, nullptr);
  if (attached != kIOReturnSuccess) {
    IOLog ("NativeUfs: irq: native-ufs-irq=1: SPI %u (INTID %u) attach refused (0x%x): completion stays polled\n", kUfsSpi, id, attached);
    return;
  }
  HostIrqPort port = { 0 };
  IOLockLock (gIrqLock);
  __atomic_store_n (&gIrq.wanted, true, __ATOMIC_RELEASE);
  __atomic_store_n (&gIrq.armed, true, __ATOMIC_RELEASE);
  ufsIrqApply (port, gIrq);
  IOLockUnlock (gIrqLock);
  const bool proven = ufsIrqProve (gIrq, [] {
    uint8_t tur[6] = { 0, 0, 0, 0, 0, 0 };
    uint32_t scsi = 0;
    return hostScsi (0, tur, 6, false, 0, 200000, &scsi) == kIOReturnSuccess;
  }, [] { IOSleep (1); }, 20);
  if (!proven) {
    IOLockLock (gIrqLock);
    __atomic_store_n (&gIrq.armed, false, __ATOMIC_RELEASE);
    ufsIrqApply (port, gIrq);
    IOLockUnlock (gIrqLock);
    gIrqLine.disable ();
    IOLog ("NativeUfs: irq: native-ufs-irq=1: SPI %u (INTID %u) attached (readback 0x%x, router 0x%llx) but NOT delivered: %llu "
           "entries, %llu acknowledged, IS %08x IE %08x after a TEST UNIT READY: line disabled, completion stays polled\n", kUfsSpi, id,
           gIrqLine.readback, (unsigned long long) gIrqLine.router, (unsigned long long) ufsIrqRead (gIrq.stats.entries),
           (unsigned long long) ufsIrqRead (gIrq.stats.acks), read32 (gHost.hc, 0x20), read32 (gHost.hc, 0x24));
    return;
  }
  irqSysctls (true);
  IOLog ("NativeUfs: irq: native-ufs-irq=1: completion by interrupt: SPI %u (INTID %u, level) attached (readback 0x%x, router "
         "0x%llx), IE %08x, proven by a TEST UNIT READY (%llu entries, %llu acknowledged); a wait polls %s%u us, then sleeps "
         "(machdep.native_ufs_irq, _irq_spin, _irq_stats)\n", kUfsSpi, id, gIrqLine.readback, (unsigned long long) gIrqLine.router,
         read32 (gHost.hc, 0x24), (unsigned long long) ufsIrqRead (gIrq.stats.entries),
         (unsigned long long) ufsIrqRead (gIrq.stats.acks), gIrq.autoSpin ? "auto: small reads up to " : "",
         gIrq.autoSpin ? kUfsIrqAutoSpinMaxUs : gSpinUs.load ());
}
// The kext stops: the source masked and the line disabled (ArmCpu has no detach).
static void hostIrqStop (void)
{
  if (!gIrqLock) return;
  irqSysctls (false);
  if (ufsIrqArmed (gIrq)) {
    IOLockLock (gIrqLock);
    __atomic_store_n (&gIrq.wanted, false, __ATOMIC_RELEASE);
    HostIrqPort port = { 0 };
    ufsIrqApply (port, gIrq);
    IOLockUnlock (gIrqLock);
    gIrqLine.disable ();
  }
}

// ---- Command slots: limit, reserve and counters (UniXNU-piano 2026-11-29, ufs-slots; RootCommands.h) ------------------------------
// The pool holds every slot but the panic's: 31 with the request list on its own page (list mode 2), 15 in region A, fewer on a smaller
// DMA region. What may cap the commands in flight below that is the device's queue (native-ufs-qd=1 reads it), the store above
// (NativeRamBlock's stages) and the callers' own concurrency; nothing here waits by spinning (a taker without a free slot sleeps on the
// pool lock until a giver hands it one, in arrival order).
//   native-ufs-qd=1             read the device descriptor's bQueueDepth and LUN 0's bLUQueueDepth at the bring-up (RootDevice.h) and
//                               cap the data slots at that depth less one when it is smaller than the pool; one console line.
//                               Absent: no descriptor read, the pool as before.
//   native-ufs-slots=N          at most N data slots held at once (1..the pool; default the pool). Live: machdep.native_ufs_slots_limit
//                               (a write also restarts the peak of machdep.native_ufs_slots_stats).
//   native-ufs-slot-reserve=N   free slots an extra command of a request that already has one in flight (data-store-split's lanes)
//                               leaves for the others (0..16, default 4). Live: machdep.native_ufs_slot_reserve.
// machdep.native_ufs_slots_stats: the pool (slots, limit, reserve, the queue depths read), slots held now and at most, takes, the takes
// that slept for a slot and their time, lanes refused for the reserve, the slots held after each take in buckets
// (1/2/3-4/5-8/9-12/13-16/17-20/21-24/25-28/29-31), the completion waits' polled and slept time, busy retries, the interrupt mode, and
// the time of the read (t_us) for per-second rates.
static UfsQueueDepth gQueueDepth = {};
static bool gQueueDepthRead = false, gSlotSysctls = false;
static unsigned gSlotBootLimit = 0, gNutrs = 0;   // gNutrs: CAP.NUTRS, read once at the bring-up (a sysctl never reads MMIO)
static struct sysctl_oid gSlotLimitOid, gSlotReserveOid, gSlotStatsOid, gQosLimitOid, gQosLingerOid;

static void hostSlotPolicyBoot (void)
{
  uint32_t reserve = 4, limit = 0;
  gNutrs = (read32 (gHost.hc, 0x00) & 0x1f) + 1;
  PE_parse_boot_argn ("native-ufs-slot-reserve", &reserve, sizeof (reserve));
  gSlotReserve = reserve <= 16 ? reserve : 16;
  if (PE_parse_boot_argn ("native-ufs-slots", &limit, sizeof (limit)) && limit) gSlotBootLimit = hostSlotLimitSet (limit);
}

// startRoot, after the state reads (slot 0, nothing else in flight).
static void hostQueueDepthBoot (void)
{
  // Args governance 2026-12-01: absent native-ufs-qd is the installed 1 (the boot-time queue-depth read);
  // an explicit =0 (or any other value) skips it, as before.
  uint32_t want = 1;
  if (PE_parse_boot_argn ("native-ufs-qd", &want, sizeof (want)) && want != 1) return;
  hostQueueDepth (static_cast<unsigned> (__builtin_popcount (gSlotPool)), &gQueueDepth);
  gQueueDepthRead = true;
  const unsigned wanted = gSlotBootLimit && gSlotBootLimit < gQueueDepth.limit ? gSlotBootLimit : gQueueDepth.limit;
  const unsigned limit = hostSlotLimitSet (wanted);
  char line[320];
  hostQueueDepthLine (gQueueDepth, line, sizeof (line));
  IOLog ("NativeUfs: %s; limit %u (native-ufs-qd=1)\n", line, limit);
}

static uint64_t hostMicros (uint64_t ticks)
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds (ticks, &ns);
  return ns / 1000;
}

static int slotLimitSysctl (struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  int value = static_cast<int> (__atomic_load_n (&gSlotLimit, __ATOMIC_RELAXED));
  const int error = sysctl_handle_int (oid, &value, 0, req);
  if (error || !req->newptr) return error;
  if (value < 1 || value > __builtin_popcount (gSlotPool)) return EINVAL;
  hostSlotLimitSet (static_cast<unsigned> (value));
  IOLockLock (gSlotLock);
  gSlotsPeak = gSlotsBusy;
  IOLockUnlock (gSlotLock);
  return 0;
}
static int slotReserveSysctl (struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  int value = static_cast<int> (__atomic_load_n (&gSlotReserve, __ATOMIC_RELAXED));
  const int error = sysctl_handle_int (oid, &value, 0, req);
  if (error || !req->newptr) return error;
  if (value < 0 || value > 16) return EINVAL;
  IOLockLock (gSlotLock);
  gSlotReserve = static_cast<unsigned> (value);
  IOLockUnlock (gSlotLock);
  return 0;
}
static int slotStatsSysctl (struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  UfsSlotTakeStats take;
  uint32_t busy, peak, taken;
  uint64_t waits;
  unsigned limit, reserve, pool;
  IOLockLock (gSlotLock);
  take = gSlotTakeStats;
  busy = gSlotsBusy; peak = gSlotsPeak; taken = gSlotTaken; waits = gSlotWaits;
  limit = gSlotLimit; reserve = gSlotReserve; pool = static_cast<unsigned> (__builtin_popcount (gSlotPool));
  IOLockUnlock (gSlotLock);
  char depth[48], lu[16];
  if (!gQueueDepthRead) snprintf (depth, sizeof (depth), "unread");
  else snprintf (depth, sizeof (depth), "%d", gQueueDepth.device);
  snprintf (lu, sizeof (lu), "%d", gQueueDepthRead ? gQueueDepth.lu : -1);
  char line[1024];
  const uint64_t *h = take.inflight;
  snprintf (line, sizeof (line), "slots=%u pool=%u limit=%u reserve=%u nutrs=%u dev_qd=%s lu_qd=%s busy=%u held=%08x peak=%u "
            "takes=%llu waits=%llu wait_us=%llu spare_refused=%llu inflight=%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu "
            "cmd_waits=%llu spin_us=%llu sleep_us=%llu retries=%llu retry_us=%llu irq=%s t_us=%llu "
            "qos=%s qos_us=%u qos_linger_ms=%u qos_held=%d qos_holds=%llu qos_releases=%llu qos_held_ms=%llu",
            gSlotCount, pool, limit, reserve, gNutrs, depth, lu, busy, taken, peak,
            (unsigned long long) take.takes, (unsigned long long) waits, (unsigned long long) hostMicros (take.waitTicks),
            (unsigned long long) take.spareRefused, (unsigned long long) h[0], (unsigned long long) h[1], (unsigned long long) h[2],
            (unsigned long long) h[3], (unsigned long long) h[4], (unsigned long long) h[5], (unsigned long long) h[6],
            (unsigned long long) h[7], (unsigned long long) h[8], (unsigned long long) h[9],
            (unsigned long long) __atomic_load_n (&gWaitStats.commands, __ATOMIC_RELAXED),
            (unsigned long long) hostMicros (__atomic_load_n (&gWaitStats.spinTicks, __ATOMIC_RELAXED)),
            (unsigned long long) hostMicros (__atomic_load_n (&gWaitStats.sleepTicks, __ATOMIC_RELAXED)),
            (unsigned long long) __atomic_load_n (&gWaitStats.retries, __ATOMIC_RELAXED),
            (unsigned long long) __atomic_load_n (&gWaitStats.retryUs, __ATOMIC_RELAXED),
            ufsIrqStateName (ufsIrqState (gIrq)), (unsigned long long) hostMicros (mach_absolute_time ()),
            gQosLock ? "on" : gQosAvailable ? "off" : "none", gQos.limitUs, gQos.lingerUs / 1000,
            __atomic_load_n (&gQos.handle, __ATOMIC_RELAXED) >= 0 ? 1 : 0, (unsigned long long) gQos.holds,
            (unsigned long long) gQos.releases,
            (unsigned long long) (hostMicros (gQos.heldTicks +
              (__atomic_load_n (&gQos.handle, __ATOMIC_RELAXED) >= 0 ? mach_absolute_time () - gQos.since : 0)) / 1000));
  return SYSCTL_OUT (req, line, strlen (line) + 1);
}
static void slotSysctls (void)
{
  if (gSlotSysctls || !gSlotLock) return;
  gSlotSysctls = true;
  const auto install = [] (struct sysctl_oid &oid, const char *name, uint32_t kind, const char *fmt,
                           int (*handler) (struct sysctl_oid *, void *, int, struct sysctl_req *)) {
    oid.oid_parent = &sysctl__machdep_children;
    oid.oid_number = OID_AUTO;
    oid.oid_kind = static_cast<int> (kind | CTLFLAG_LOCKED | CTLFLAG_OID2);
    oid.oid_name = name;
    oid.oid_handler = handler;
    oid.oid_fmt = fmt;
    oid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid (&oid);
  };
  install (gSlotLimitOid, "native_ufs_slots_limit", CTLTYPE_INT | CTLFLAG_RW, "I", slotLimitSysctl);
  install (gSlotReserveOid, "native_ufs_slot_reserve", CTLTYPE_INT | CTLFLAG_RW, "I", slotReserveSysctl);
  install (gSlotStatsOid, "native_ufs_slots_stats", CTLTYPE_STRING | CTLFLAG_RD, "A", slotStatsSysctl);
  // ufs-qos: the CPU latency hold's live switches (registered only when the kernel has the hold)
  if (gQosLock) {
    gQosLimitOid.oid_arg2 = 0;
    gQosLingerOid.oid_arg2 = 1;
    install (gQosLimitOid, "native_ufs_cpu_qos", CTLTYPE_INT | CTLFLAG_RW, "I", qosSysctl);
    install (gQosLingerOid, "native_ufs_cpu_qos_linger", CTLTYPE_INT | CTLFLAG_RW, "I", qosSysctl);
  }
}
static void slotSysctlsStop (void)
{
  if (!gSlotSysctls) return;
  gSlotSysctls = false;
  sysctl_unregister_oid (&gSlotLimitOid);
  sysctl_unregister_oid (&gSlotReserveOid);
  sysctl_unregister_oid (&gSlotStatsOid);
  if (gQosLock) {
    sysctl_unregister_oid (&gQosLimitOid);
    sysctl_unregister_oid (&gQosLingerOid);
    hostQosQuiesce ();
  }
}

// ---- Auto-hibernate and link recovery, live (UniXNU-piano 2026-11-29, ufs-ahit; RootRecover.h) ---------------------------------------
//   machdep.native_ufs_ahit          0 off (default), else the idle time in ms before the controller takes the link into Hibern8
//                                    (1..100000; rounded up to its 1/10/100 ms step). On: the snapshot for a host reset first, recovery
//                                    armed. Off: the doorbells held while AHIT goes to 0 and a hibernated link is brought out.
//   machdep.native_ufs_recover       0 none (a fault quarantines the transport, as before), 1 link tier, 2 + host reset (default),
//                                    3 as 2 also without auto-hibernate. Modes 1-2 arm only once auto-hibernate went on.
//   machdep.native_ufs_recover_test  write 1: the link tier now, 2: a host reset now (nothing in flight; the queue is held up to 1 s)
//   machdep.native_ufs_ah8_clk       1: UFS_AH8_CFG's hardware clock control (the controller gates its clocks in Hibern8), 0 as the boot
//                                    firmware left it
//   machdep.native_ufs_ahit_stats    the state line (RootRecover.h hostRecoverFormat), with TX lane 0's FSM read now (1 = HIBERN8)
#if defined(NATIVE_UFS_RECOVER) && NATIVE_UFS_RECOVER
extern "C" int native_ufs_dme_get (uint32_t attribute, uint32_t selector, uint32_t *value);
static struct sysctl_oid gAhitOid, gRecoverOid, gRecoverTestOid, gAh8ClkOid, gAhitStatsOid;
static bool gRecoverSysctls = false;
static int ahitSysctl (struct sysctl_oid *oid, void *, int arg2, struct sysctl_req *req)
{
  int value = arg2 == 0 ? static_cast<int> (ufsAhitMicros (gPower.ahitRuntime) / 1000) : arg2 == 1 ? static_cast<int> (gRecover.mode)
            : arg2 == 2 ? 0 : static_cast<int> (gAh8Clk);
  const int error = sysctl_handle_int (oid, &value, 0, req);
  if (error || !req->newptr) return error;
  if (value < 0) return EINVAL;
  switch (arg2) {
  case 0: return hostAhitSet (static_cast<uint32_t> (value));
  case 1:
    if (value > int (kRecoverAlways)) return EINVAL;
    if (value == int (kRecoverAlways)) hostRecoverSnapshot ();
    __atomic_store_n (&gRecover.mode, static_cast<uint32_t> (value), __ATOMIC_RELAXED);
    IOLog ("NativeUfs: recover: machdep.native_ufs_recover=%d (%s)\n", value, hostRecoverArmed () ? "armed" : "not armed");
    return 0;
  case 2: return hostRecoverTest (static_cast<uint32_t> (value));
  default: return hostAh8ClockSet (static_cast<uint32_t> (value));
  }
}
static int ahitStatsSysctl (struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  uint32_t tx = 0xffffffffU;
  if (!native_ufs_dme_get (0x41, 0, &tx)) tx = 0xffffffffU;
  char line[1024];
  hostRecoverFormat (line, sizeof (line), tx, [] (uint64_t ticks) { return hostMicros (ticks); });
  return SYSCTL_OUT (req, line, strlen (line) + 1);
}
static void recoverSysctls (void)
{
  if (gRecoverSysctls || !gHost.ready) return;
  gRecoverSysctls = true;
  const auto install = [] (struct sysctl_oid &oid, const char *name, uint32_t kind, const char *fmt, int arg2,
                           int (*handler) (struct sysctl_oid *, void *, int, struct sysctl_req *)) {
    oid.oid_parent = &sysctl__machdep_children;
    oid.oid_number = OID_AUTO;
    oid.oid_kind = static_cast<int> (kind | CTLFLAG_LOCKED | CTLFLAG_OID2);
    oid.oid_name = name;
    oid.oid_handler = handler;
    oid.oid_fmt = fmt;
    oid.oid_arg2 = arg2;
    oid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid (&oid);
  };
  install (gAhitOid, "native_ufs_ahit", CTLTYPE_INT | CTLFLAG_RW, "I", 0, ahitSysctl);
  install (gRecoverOid, "native_ufs_recover", CTLTYPE_INT | CTLFLAG_RW, "I", 1, ahitSysctl);
  install (gRecoverTestOid, "native_ufs_recover_test", CTLTYPE_INT | CTLFLAG_RW, "I", 2, ahitSysctl);
  install (gAh8ClkOid, "native_ufs_ah8_clk", CTLTYPE_INT | CTLFLAG_RW, "I", 3, ahitSysctl);
  install (gAhitStatsOid, "native_ufs_ahit_stats", CTLTYPE_STRING | CTLFLAG_RD, "A", 0, ahitStatsSysctl);
}
static void recoverSysctlsStop (void)
{
  if (!gRecoverSysctls) return;
  gRecoverSysctls = false;
  sysctl_unregister_oid (&gAhitOid);
  sysctl_unregister_oid (&gRecoverOid);
  sysctl_unregister_oid (&gRecoverTestOid);
  sysctl_unregister_oid (&gAh8ClkOid);
  sysctl_unregister_oid (&gAhitStatsOid);
}
#else
static void recoverSysctls (void) {}
static void recoverSysctlsStop (void) {}
#endif

// UniXNU-piano 2026-11-29 (ufs-slots): 1 while completion waits sleep on the proven interrupt (NativeRamBlock opens its deeper store
// depth only then: with polled completion every waiting command keeps a core busy).
extern "C" int native_ufs_irq_active (void) { return ufsIrqOn (gIrq) ? 1 : 0; }

// The request list on a write-combined page of its own (RootTransportLayout.h): every entry serves a slot, and region A's slots use
// entries 0..n-1. With 32 entries and region A's 16 slots, region B adds slots 16..31. Any refusal (allocation, address beyond the
// stream's bypass width or 32 bits without 64-bit addressing, mapping) keeps region A's list and entries 0, 2, ...
static OSSharedPtr<IOMemoryMap> gListMap;
static IOBufferMemoryDescriptor *gListDma, *gRegionB;
extern "C" volatile uint32_t native_ufs_list_mode = 0;   // 0 list in region A (entry 2s), 1 own write-combined page, 2 also region B
static bool hostReachable (uint64_t phys, uint64_t bytes, bool wide)
{
  if (!wide && phys + bytes > 0x100000000ULL) return false;
  if (!gHost.smmu) return false;
  const uint32_t idr2 = read32 (gHost.smmu, 0x28);
  for (unsigned shift = 0; shift <= 8; shift += 4) {
    const unsigned bits = ufsSmmuAddressBits ((idr2 >> shift) & 15);
    if (!bits || phys >= (1ULL << bits) || bytes > (1ULL << bits) - phys) return false;
  }
  return true;
}
static IOBufferMemoryDescriptor *hostContiguous (uint32_t bytes, IOOptionBits cache, bool wide, uint8_t **virt, uint64_t *phys)
{
  IOBufferMemoryDescriptor *dma = IOBufferMemoryDescriptor::inTaskWithOptions (
    kernel_task, static_cast<IOOptionBits> (kIODirectionInOut) | static_cast<IOOptionBits> (kIOMemoryPhysicallyContiguous) |
    static_cast<IOOptionBits> (kIOMemoryMapperNone) | cache, bytes, 4096);
  if (!dma) return nullptr;
  IOByteCount contiguous = 0;
  *virt = static_cast<uint8_t *> (dma->getBytesNoCopy ());
  *phys = dma->getPhysicalSegment (0, &contiguous, kIOMemoryMapperNone);
  if (!*virt || !*phys || (*phys & 4095) || contiguous < bytes || !hostReachable (*phys, bytes, wide)) {
    dma->release ();
    return nullptr;
  }
  bzero (*virt, bytes);
  cacheCivac (*virt, bytes);
  return dma;
}
static void hostSlotsUpgrade (unsigned regionSlots, unsigned entries, bool wide)
{
  if (gListDma || regionSlots < 2 || entries < regionSlots) return;
  uint8_t *cached = nullptr; uint64_t listPhys = 0;
  IOBufferMemoryDescriptor *list = hostContiguous (4096, kIOMapWriteCombineCache, wide, &cached, &listPhys);
  if (!list) return;
  OSSharedPtr<IOMemoryMap> map (list->createMappingInTask (kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache), OSNoRetain);
  uint8_t *listVirt = map ? reinterpret_cast<uint8_t *> (map->getVirtualAddress ()) : nullptr;
  if (!listVirt) { list->release (); return; }
  for (unsigned i = 0; i < 4096; ++i) listVirt[i] = 0;
  __asm__ volatile ("dsb sy" ::: "memory");
  gListDma = list; gListMap = map; gUtrlPhys = listPhys;
  for (unsigned e = 0; e < 32; ++e) gEntrySlot[e] = -1;
  for (unsigned s = 0; s < regionSlots; ++s)
    hostSlotGeometry (s, listVirt + 32 * s, s, gHost.virt + ufsSlotUcdOffset (s), gHost.phys + ufsSlotUcdOffset (s),
                      gHost.virt + ufsSlotDataOffset (s), gHost.phys + ufsSlotDataOffset (s));
  gListUncached = true;
  unsigned total = regionSlots;
  native_ufs_list_mode = 1;
  uint8_t *b = nullptr; uint64_t bPhys = 0;
  if (regionSlots == kRegionSlots && entries >= kSlots && (gRegionB = hostContiguous (kRegionBBytes, 0, wide, &b, &bPhys))) {
    for (unsigned k = 0; k < kRegionSlots; ++k)
      hostSlotGeometry (kRegionSlots + k, listVirt + 32 * (kRegionSlots + k), kRegionSlots + k, b + k * kUcdStride,
                        bPhys + k * kUcdStride, b + kRegionBDataOffset + k * kDataMax, bPhys + kRegionBDataOffset + k * kDataMax);
    total = kSlots;
    native_ufs_list_mode = 2;
  }
  hostSlotsInit (total, gHost.lock);
  native_ufs_slots = gSlotCount;
}

// Bring the live controller up for reading: map, SMMU pass-through for the UFS stream, take over
// the request list, wake the device from UFS-PowerDown and wait for LUN 0 to be ready.
// `why` receives a short reason on failure.
static bool hostBringUp (const char **why)
{
  if (gHost.poisoned) {
    *why = "transport quarantined";
    return false;
  }
  if (gHost.ready) {
    return true;
  }
#if defined(NATIVE_UFS_SM8750) && NATIVE_UFS_SM8750
  // UniXNU-piano: never touch the controller with its power domain or bus clocks off (a stalled bus access hangs the CPU).
  {
    rootStage ("GCC power and clocks");
    OSSharedPtr<IOMemoryMap> gccMap;
    uintptr_t gcc = mapPhys (GCC_BASE + 0x77000, 0x1000, gccMap);
    if (!gcc) {
      *why = "GCC map";
      return false;
    }
    uint32_t gdsc = read32 (gcc, GCC_UFS_PHY_GDSCR - 0x77000), axi = read32 (gcc, GCC_UFS_PHY_AXI_ENABLE - 0x77000);
    uint32_t ahb = read32 (gcc, GCC_UFS_PHY_AHB_ENABLE - 0x77000), aggre = read32 (gcc, GCC_AGGRE_UFS_PHY_AXI_ENABLE - 0x77000);
    IOLog ("NativeUfs: GCC gdsc=%08x axi=%08x ahb=%08x aggre=%08x\n", gdsc, axi, ahb, aggre);
    if (!ufsBusClocksOn (gdsc, axi, ahb, aggre)) {
      *why = "UFS power/clocks off after the firmware; cold initialization required";
      return false;
    }
  }
#endif
  rootStage ("controller map");
  gHost.hc = mapPhys (UFS_HC_BASE, UFS_HC_SIZE, gHost.hcMap);
  if (!gHost.hc) {
    *why = "controller map";
    return false;
  }
  IOLog ("NativeUfs: HC cap=%08x ver=%08x hcs=%08x hce=%08x is=%08x\n", read32 (gHost.hc, 0x00), read32 (gHost.hc, 0x08),
         read32 (gHost.hc, 0x30), read32 (gHost.hc, 0x34), read32 (gHost.hc, 0x20));
  if (gRootDiagnosticEnabled) {
    gRootDiagnostic.cap = read32 (gHost.hc, 0x00);
    gRootDiagnostic.version = read32 (gHost.hc, 0x08);
    gRootDiagnostic.hcs = read32 (gHost.hc, 0x30);
    gRootDiagnostic.hce = read32 (gHost.hc, 0x34);
  }
  rootStage ("DMA allocation");
  // All kSlots command slots when the region is physically contiguous and addressable, else slot 0's original layout alone. The
  // request list must also have entries for them (CAP.NUTRS, entries 0, 2, ...).
  const bool wide = read32 (gHost.hc, 0) & 0x01000000;
  const unsigned entries = (read32 (gHost.hc, 0) & 0x1f) + 1;
  unsigned slots = (entries + 1) / 2 < kRegionSlots ? (entries + 1) / 2 : kRegionSlots;
  gHost.lock = IOLockAlloc ();
  // Smaller regions keep the same layout for their first slots: 16, then 8, then 1.
  const uint32_t sizes[3] = { uint32_t (kDmaBytes), uint32_t (kDmaBytesEightSlots), uint32_t (kDmaBytesOneSlot) };
  const unsigned counts[3] = { kRegionSlots, 8, 1 };
  for (unsigned attempt = 0; attempt < 3 && !gHost.virt; ++attempt) {
    const uint32_t bytes = sizes[attempt];
    if (counts[attempt] > slots && counts[attempt] > 1) continue;
    IOLog ("NativeUfs: DMA attempt %u: %u bytes (slots %u, wide %d)\n", attempt, bytes, slots, wide);
    IOBufferMemoryDescriptor *dma = IOBufferMemoryDescriptor::inTaskWithOptions (
      kernel_task, static_cast<IOOptionBits> (kIODirectionInOut) | static_cast<IOOptionBits> (kIOMemoryPhysicallyContiguous) |
      static_cast<IOOptionBits> (kIOMemoryMapperNone),
      bytes, 4096);
    if (!dma) continue;
    uint8_t *virt = static_cast<uint8_t *> (dma->getBytesNoCopy ());
    IOByteCount contiguous = 0;
    uint64_t phys = dma->getPhysicalSegment (0, &contiguous, kIOMemoryMapperNone);
    IOLog ("NativeUfs: DMA virt=%p phys=%llx contiguous=%llx\n", virt, (unsigned long long) phys, (unsigned long long) contiguous);
    gRootDiagnostic.dma = phys;
    gRootDiagnostic.contiguous = contiguous;
    if (!virt || !phys || (phys & 4095) || contiguous < bytes || (!wide && phys + bytes > 0x100000000ULL)) {
      dma->release ();
      continue;
    }
    gHost.dma = dma; gHost.virt = virt; gHost.phys = phys; gHost.dmaBytes = bytes;
  }
  if (!gHost.virt || !gHost.lock) {
    *why = !gHost.lock ? "dma buffer" : "DMA address/contiguity";
    return false;
  }
  const unsigned regionSlots = gHost.dmaBytes == kDmaBytes ? slots : gHost.dmaBytes == kDmaBytesEightSlots ? (slots < 8 ? slots : 8) : 1;
  IOLog ("NativeUfs: DMA region %u bytes, %u slots\n", gHost.dmaBytes, regionSlots);
  hostSlotGeometryRegionA (regionSlots);
  hostSlotsInit (regionSlots, gHost.lock);
  native_ufs_slots = gSlotCount;
  IOLog ("NativeUfs: slots initialised (%u)\n", gSlotCount);
  bzero (gHost.virt, gHost.dmaBytes);
  IOLog ("NativeUfs: DMA region cleared\n");
  cacheCivac (gHost.virt, gHost.dmaBytes);
  IOLog ("NativeUfs: DMA region cleaned to PoC\n");
  uint32_t report[3] = { 0, 0, 0 };
  rootStage ("SMMU and request list");
  hostLogInheritedLists (false);   // combined13: where the firmware's UFS command lists live (every boot)
  if (!hostStopQueue (why)) return false;
  hostLogInheritedLists (true);
  smmuBypassStream (0x60, gHost.smmuMap, report, gHost.phys, gHost.dmaBytes);
  gHost.smmu = gHost.smmuMap->getVirtualAddress ();
  // The board's WiFi endpoint (wifi=2 or more) needs a pass-through stream of its own, set up here with the same code and at the same moment as the
  // storage stream: the registers of the stream matching group are not safe to touch from another thread later (a read of the first one never returned).
  uint32_t wifi = 0;
  if (PE_parse_boot_argn ("wifi", &wifi, sizeof (wifi)) && wifi >= 2) {
    static OSSharedPtr<IOMemoryMap> extraMap;   // kept: the fault registers are read from it later
    uint32_t extraReport[3] = { 0, 0, 0 };
    smmuBypassStream (0x1401, extraMap, extraReport, 0x9c900000ULL, 8ULL << 20);
    // The endpoint only produces 32-bit addresses and the memory here is above 4 GiB: give its context bank a stage 1 table (4 KiB granule,
    // 32-bit input, L1 -> L2 with 2 MiB blocks) that maps kExtraIova upward onto one contiguous buffer. Own bank only: refused when it is the storage's.
    // Mainline ath12k owns firmware memory, CE, DP refill and monitor rings.
    // The former 48 MiB window exhausted before HTC startup on WCN7850.
    constexpr uint32_t kExtraIova = 0x10000000U, kExtraBlocks = 64, kBlock = 2U << 20;
    IOBufferMemoryDescriptor *buffer = IOBufferMemoryDescriptor::inTaskWithOptions (
      kernel_task, static_cast<IOOptionBits> (kIODirectionInOut) | static_cast<IOOptionBits> (kIOMemoryPhysicallyContiguous) |
      static_cast<IOOptionBits> (kIOMemoryMapperNone) , (kExtraBlocks + 1) * kBlock, kBlock);
    IOBufferMemoryDescriptor *tables = IOBufferMemoryDescriptor::inTaskWithOptions (
      kernel_task, static_cast<IOOptionBits> (kIODirectionInOut) | static_cast<IOOptionBits> (kIOMemoryPhysicallyContiguous) |
      static_cast<IOOptionBits> (kIOMemoryMapperNone), 8192, 4096);
    if (buffer && tables && (extraReport[0] >> 16) != (report[0] >> 16)) {
      uint8_t *bva = static_cast<uint8_t *> (buffer->getBytesNoCopy ());
      uint64_t bpa = buffer->getPhysicalSegment (0, nullptr, kIOMemoryMapperNone);
      uint64_t shift = (kBlock - (bpa & (kBlock - 1))) & (kBlock - 1);
      bva += shift; bpa += shift;
      bzero (buffer->getBytesNoCopy (), (kExtraBlocks + 1) * kBlock);
      uint64_t *l1 = static_cast<uint64_t *> (tables->getBytesNoCopy ());
      uint64_t *l2 = l1 + 512;
      bzero (l1, 8192);
      const uint64_t tablesPa = tables->getPhysicalSegment (0, nullptr, kIOMemoryMapperNone);
      l1[0] = (tablesPa + 4096) | 3;
      uint32_t attr = 0;
      PE_parse_boot_argn ("wifi-attr", &attr, sizeof (attr));   // 1: normal non-cacheable, non-shareable memory for the endpoint's accesses
      const uint64_t share = attr == 1 ? 0 : (3ULL << 8);
      for (uint32_t i = 0; i < kExtraBlocks; ++i)
        l2[(kExtraIova >> 21) + i] = (bpa + i * kBlock) | (1ULL << 11) | (1ULL << 10) | share | (1ULL << 6) | 1;   // block, non-global, AF, inner shareable, readable and writable by unprivileged requesters, attribute index 0
      for (uint32_t off = 0; off < 8192; off += 64) __asm__ volatile ("dc civac, %0" :: "r" (reinterpret_cast<uint8_t *> (l1) + off) : "memory");
      __asm__ volatile ("dsb sy" ::: "memory");
      uintptr_t smmuBase = extraMap->getVirtualAddress ();
      unsigned pages = 1U << (((read32 (smmuBase, 0x24) >> 28) & 7) + 1);
      uintptr_t cb = smmuBase + (pages + (extraReport[0] >> 16)) * 4096;
      write32 (cb, 0x0, 0);                               // stage 1 off while the table is set
      write32 (cb, 0x20, static_cast<uint32_t> (tablesPa)); write32 (cb, 0x24, static_cast<uint32_t> (tablesPa >> 32));
      write32 (cb, 0x10, 5);                              // TCR2: 48-bit output
      write32 (cb, 0x30, 32U | (1U << 23));               // T0SZ 32, non-cacheable walks, 4 KiB granule, no TTBR1
      write32 (cb, 0x38, attr == 1 ? 0x44 : 0xff);        // MAIR attribute 0: write-back (or non-cacheable)
      write32 (cb, 0x618, 0); write32 (cb, 0x7f0, 0);     // TLB invalidate all, sync
      __asm__ volatile ("dsb sy" ::: "memory");
      write32 (cb, 0x0, 1U | (1U << 5) | (1U << 6));      // SCTLR: M, CFRE, CFIE
      __asm__ volatile ("dsb sy; isb" ::: "memory");
      gExtraSmmu = smmuBase; gExtraCb = cb; gExtraBank = extraReport[0] >> 16;
      // Ask the context bank to translate every page of the window (stage 1, privileged read): count the pages that fault or land elsewhere than the table says.
      {
        uint32_t tested = 0, faults = 0, wrong = 0, first = 0;
        for (uint64_t iova = kExtraIova; iova < kExtraIova + static_cast<uint64_t> (kExtraBlocks) * kBlock; iova += 4096) {
          write32 (cb, 0x800, static_cast<uint32_t> (iova)); write32 (cb, 0x804, 0);
          uint32_t spin = 0;
          while ((read32 (cb, 0x8f0) & 1) && ++spin < 100000) { }
          if (spin >= 100000) { native_ufs_extra_atos[3] = 0xdead0000U | tested; break; }
          const uint32_t parLo = read32 (cb, 0x50), parHi = read32 (cb, 0x54);
          ++tested;
          if (tested == 1) { native_ufs_extra_atos[4] = parLo; native_ufs_extra_atos[5] = parHi; native_ufs_extra_atos[6] = static_cast<uint32_t> (bpa); native_ufs_extra_atos[7] = static_cast<uint32_t> (bpa >> 32); }
          if (parLo & 1) { if (!faults++) first = static_cast<uint32_t> (iova); continue; }
          const uint64_t pa = ((static_cast<uint64_t> (parHi) << 32) | parLo) & 0x0000fffffffff000ULL;
          if (pa != ((bpa + (iova - kExtraIova)) & ~0xfffULL)) { if (!wrong++ && !first) first = static_cast<uint32_t> (iova); }
        }
        native_ufs_extra_atos[0] = tested; native_ufs_extra_atos[1] = faults; native_ufs_extra_atos[2] = wrong;
        if (native_ufs_extra_atos[3] == 0) native_ufs_extra_atos[3] = first;
      }
      // The CPU reaches the buffer through a second mapping that is not cached (the buffer's own kernel mapping is cached), so what the CPU writes is in
      // memory when the endpoint reads it and what the endpoint writes is seen at once, whether or not the link is cache coherent. The cached lines are
      // written back and dropped first, and that mapping is not used again.
      for (uint64_t off = 0; off < (kExtraBlocks + 1) * static_cast<uint64_t> (kBlock); off += 64)
        __asm__ volatile ("dc civac, %0" :: "r" (static_cast<uint8_t *> (buffer->getBytesNoCopy ()) + off) : "memory");
      __asm__ volatile ("dsb sy" ::: "memory");
      IOMemoryMap *wc = buffer->createMappingInTask (kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
      native_ufs_extra_va = wc ? reinterpret_cast<uint8_t *> (wc->getVirtualAddress ()) + (bva - static_cast<uint8_t *> (buffer->getBytesNoCopy ())) : bva;
      native_ufs_extra_uncached = wc != nullptr;
      native_ufs_extra_bytes = kExtraBlocks * kBlock - 0;
      native_ufs_extra_iova = kExtraIova;
    }
    native_ufs_extra_stream = 0x80000000U | extraReport[0];
  }
  // The display's streams (dpu=2 or more, or dpu-scanout), read here for the same reason: what the boot loader left for 0x1c00 and 0x1c02 (`iommus =
  // <&apps_smmu 0x1c00 0x2>`), the first step of letting the display fetch the compositor's pages. Nothing is written.
  uint32_t dpu = 0, scanout = 0;
  PE_parse_boot_argn ("dpu", &dpu, sizeof (dpu));
  PE_parse_boot_argn ("dpu-scanout", &scanout, sizeof (scanout));
  if (dpu >= 2 || scanout) {
    const uintptr_t s = gHost.smmu;
    const uint32_t idr0 = read32 (s, 0x20), idr1 = read32 (s, 0x24);
    const unsigned groups = (idr0 & 255) > 128 ? 128 : (idr0 & 255), banks = idr1 & 255;
    const unsigned pages = 1U << (((idr1 >> 28) & 7) + 1);
    native_ufs_dpu_smmu[1] = read32 (s, 0x0); native_ufs_dpu_smmu[2] = idr0; native_ufs_dpu_smmu[3] = idr1;
    unsigned valid = 0;
    for (unsigned k = 0; k < 2; ++k) native_ufs_dpu_smmu[4 + 9 * k] = 0xffffffffU;
    for (unsigned i = 0; i < groups; ++i) {
      const uint32_t smr = read32 (s, 0x800 + 4 * i);
      if (!(smr & 0x80000000U)) continue;
      ++valid;
      const uint32_t mask = (smr >> 16) & 0x7fff;
      for (unsigned k = 0; k < 2; ++k) {
        volatile uint32_t *r = &native_ufs_dpu_smmu[4 + 9 * k];
        if (r[0] != 0xffffffffU || ((smr ^ (0x1c00U + 2 * k)) & 0x7fff & ~mask)) continue;
        const uint32_t s2cr = read32 (s, 0xc00 + 4 * i), bank = s2cr & 255;
        r[0] = i | (bank << 16); r[1] = smr; r[2] = s2cr;
        if (((s2cr >> 16) & 3) == 0 && bank < banks && (pages + banks) * 4096 <= 0xd0000) {
          const uintptr_t cb = s + (pages + bank) * 4096;
          r[3] = read32 (s, 0x1000 + 4 * bank); r[4] = read32 (s, 0x1800 + 4 * bank);
          r[5] = read32 (cb, 0x0); r[6] = read32 (cb, 0x20); r[7] = read32 (cb, 0x24); r[8] = read32 (cb, 0x30);
          native_ufs_dpu_smmu[22 + k] = read32 (cb, 0x58);
        }
      }
    }
    native_ufs_dpu_smmu[0] = 0x80000000U | groups | (valid << 8) | (banks << 16);
    // dpu-scanout=1 or more: stage 1 for the display's bank (i562: bank 3, CBAR type 1, SCTLR 0xe0 = translation off, so the display
    // fetched physical addresses; its pipe address registers are 32-bit and every kernel allocation is above 4 GiB). The table keeps
    // 0x80000000..0xffffffff as it was (two 1 GiB identity blocks, so the boot loader's scanout at 0xb8000000 carries on unchanged) and adds
    // kDpuSlots windows of kDpuSlotBytes at kDpuWindow for the compositor's surfaces, filled by native_ufs_dpu_map. Undone at once when the
    // bank does not take the table or a check translation of 0xb8000000 does not come back identical.
    const uint32_t found = native_ufs_dpu_smmu[4], bank = found >> 16;
    if (scanout && found != 0xffffffffU && bank < banks && ((native_ufs_dpu_smmu[6] >> 16) & 3) == 0 && !(native_ufs_dpu_smmu[9] & 1) &&
        ((native_ufs_dpu_smmu[7] >> 16) & 3) == 1) {
      dpuEnable (s, s + (pages + bank) * 4096, bank, native_ufs_dpu_smmu[9]);
    } else if (scanout) {
      native_ufs_dpu_state = 0xdead0001U;
    }
  }
  uint32_t idr1 = read32 (gHost.smmu, 0x24);
  gHost.cb = gHost.smmu + ((1U << (((idr1 >> 28) & 7) + 1)) + (report[0] >> 16)) * 4096;
  if (gRootDiagnosticEnabled) {
    gRootDiagnostic.gfsrBefore = read32 (gHost.smmu, 0x48);
    gRootDiagnostic.fsrBefore = read32 (gHost.cb, 0x58);
    gRootDiagnostic.smmuId2 = read32 (gHost.smmu, 0x28);
    gRootDiagnostic.cba2r = read32 (gHost.smmu, 0x1800 + 4 * (report[0] >> 16));
  }
  {
    uint64_t limit = wide ? ~0ULL : 0x100000000ULL;
    const uint32_t idr2 = gHost.smmu ? read32 (gHost.smmu, 0x28) : 0;
    for (unsigned shift = 0; shift <= 8; shift += 4) {
      const unsigned bits = ufsSmmuAddressBits ((idr2 >> shift) & 15);
      const uint64_t width = bits ? (bits >= 64 ? ~0ULL : 1ULL << bits) : 0;
      if (width < limit) limit = width;
    }
    gDmaLimit = limit;
  }
  hostSlotsUpgrade (regionSlots, entries, wide);
  hostSlotPolicyBoot ();
  hostQosStart ();
  // ufs-iacr (the perf audit's Quick Win Q4): native-ufs-iacr=1 arms the completion interrupt aggregation on the legacy
  // request list before the takeover (UTRIACR 0x4c, Linux ufshcd's SDB defaults: 31 completions or 80 us, whichever
  // first; RootQueue.h). Default 0 keeps hostStartQueue's hard disable byte-identical. =1 verifies that IAEN and the
  // parameters stick (IAPWEN is write-only and never reads back); a genuine mismatch disables aggregation again and the
  // boot goes on in the normal unaggregated IRQ mode (RootQueue.h's hostIacrNotice logs it). Re-armed after a host reset
  // (RootRecover.h's tier 2 goes through hostStartQueue) and on the wake (RootPower.h); the counter resets per batch in
  // the handler (CompletionIrq.h). While active, the SCSI entries carry no I bit (RootCommands.h) so their completions
  // are aggregated; with polling (native-ufs-irq=0) nothing raises UTRCS and the flags sit unused.
  uint32_t iacrArg = 0;
  gUfsIacr = PE_parse_boot_argn ("native-ufs-iacr", &iacrArg, sizeof (iacrArg)) && iacrArg != 0;
  if (!hostStartQueue (why)) return false;
  rootStage ("NOP OUT");
  // NOP OUT proves the transport before touching the SCSI layer.
  if (hostNop () != kIOReturnSuccess) {
    gHost.ready = false;
    *why = "NOP OUT";
    return false;
  }
  uint32_t power = 0;
  rootStage ("power mode query");
  if (hostQueryRead (0x03, 0x02, &power) != kIOReturnSuccess) {
    gHost.ready = false;
    *why = "power mode query";
    return false;
  }
  gRootDiagnostic.power = power;
  if ((power & 0xff) != 0x11) {
    rootStage ("device wake");
    // START STOP UNIT, power condition ACTIVE, to the UFS Device well-known LU (as Linux resumes).
    uint8_t ssu[6] = { 0x1b, 0, 0, 0, 0x10, 0 };
    uint32_t scsi = 0;
    if (hostScsi (0xd0, ssu, 6, false, 0, 500000, &scsi) != kIOReturnSuccess) {
      gHost.ready = false;
      *why = "wake (START STOP UNIT)";
      return false;
    }
    IOSleep (50);
  }
  rootStage ("LUN ready");
  for (unsigned attempt = 0; attempt < 20; attempt++) {
    uint8_t tur[6] = { 0, 0, 0, 0, 0, 0 };
    uint32_t scsi = 0;
    if (hostScsi (0, tur, 6, false, 0, 200000, &scsi) == kIOReturnSuccess) {
      gHost.ready = true;
      hostEnableInterrupt ();
#if defined(NATIVE_UFS_SM8750) && NATIVE_UFS_SM8750
      // UniXNU-piano: native-ufs-ahit=MS, the runtime auto-hibernate timer (RootPower.h); without it AHIT stays 0 as hostWakeLink left it.
      // ufs-ahit: native-ufs-recover=N (0 off, 1 link, 2 + host reset (default), 3 = 2 also without auto-hibernate); the link
      // snapshot a host reset restores is taken before auto-hibernate goes on (link active).
      uint32_t ahitMs = 0, recover = kRecoverReset;
      gRecoverLock = IOLockAlloc ();
      if (PE_parse_boot_argn ("native-ufs-recover", &recover, sizeof (recover)) && recover <= kRecoverAlways) gRecover.mode = recover;
      if (!gRecoverLock) gRecover.mode = kRecoverOff;
      if (PE_parse_boot_argn ("native-ufs-ahit", &ahitMs, sizeof (ahitMs)) && ahitMs && gRecover.mode != kRecoverOff) hostRecoverSnapshot ();
      if (gRecover.mode == kRecoverAlways) hostRecoverSnapshot ();
      if (ahitMs) {
        hostAh8ClockSet (gAh8Clk);
        hostAutoHibernateStart (ahitMs);
      }
      hostRecoverAhitStarted ();
#endif
      return true;
    }
    if (gHost.poisoned) break;
    IOSleep (10);
  }
  gHost.ready = false;
  *why = "LUN 0 not ready";
  return false;
}
}

namespace {
static uint32_t be32w (const uint8_t *at)
{
  return (uint32_t (at[0]) << 24) | (uint32_t (at[1]) << 16) | (uint32_t (at[2]) << 8) | at[3];
}

#include "RootLayout.h"
#include "XblLogSnapshot.h"
#include "RootWindowRead.h"
#include "RootDirectRead.h"
#include "RootPublication.h"

static UfsDirectReadMode gDirectReadMode = UfsDirectReadMode::Off;

}

// ---- Persistent Data store window (data-persist) ----------------------------------------------------------
// NativeRamBlock asks for a bounded window at the end of the selected Data partition, below the reserve.
// Mode 1 only reads. Mode 2 additionally opens the write window.
namespace {
struct StoreGeometry {
  uint64_t first, last, imageBytes, entriesLba;
  uint32_t headerCrc, entriesCrc, entryCount;
  uint64_t alternateLba, alternateEntriesLba;
  uint32_t alternateHeaderCrc;
  GptPartition storePart[kStorePartitions];
};
StoreGeometry gStoreGeometry;
char gStorePartition[37];
bool gPoolOnly, gWantShared;
static unsigned gSharedArgs;   // the explicit native-ufs-shared-part occurrences; 0 = the shared window is derived
UfsAtomicField<bool, true> gStoreGeometryValid;
uint64_t gStoreRegionFirst;
UfsAtomicField<uint64_t, true> gStoreRegionBlocks;
// The diagnostic log (log=1): always the last 32 MiB of userdata, so the Data store's place does not depend on logging.
constexpr uint64_t kLogReserveBlocks = 8192;
// The log's export region: the 256 MiB just below the log window (the render server's pipeline caches, kits/sheng BootLog.c). It is
// part of the log's write window, so the store ends below both.
constexpr uint64_t kExportBlocks = 65536;
uint64_t gLogRegionFirst;
UfsAtomicField<uint64_t, true> gLogRegionBlocks;
// The reserve at the end of userdata that the Data store stays clear of: the log and its export region sit inside it (log=1), the rest
// is unused. log-reserve=<MiB>, default 1024; 0 gives all the room to Data and is only accepted with the log off. The store's place
// depends on it, so an image keeps one value for its whole life (a different value moves the store: the old one is read as blank).
constexpr uint32_t kDefaultReserveMiB = 1024;
static uint64_t reserveBlocks (void)
{
  uint32_t mib = kDefaultReserveMiB;
  if (!PE_parse_boot_argn ("log-reserve", &mib, sizeof (mib)) || mib > 16384) mib = kDefaultReserveMiB;
  return uint64_t (mib) * 256;
}

static unsigned storeMode (void)
{
  static UfsAtomicField<int> cached = -1;
  int mode = cached.load ();
  if (mode < 0) {
    uint32_t value = 0;
    if (!PE_parse_boot_argn ("data-persist", &value, sizeof (value)) || value > 2) value = 0;
    cached = mode = static_cast<int> (value);
  }
  return static_cast<unsigned> (mode);
}
}

extern "C" unsigned native_ufs_store_mode (void) { return storeMode (); }

extern "C" unsigned native_ufs_store_gpt_check (void);

// Returns 1 and the first absolute 4096-byte LBA of the window, 0 on refusal (reason in *why, may be null).
extern "C" int native_ufs_store_open (uint64_t blocks, uint64_t *firstLba, const char **why)
{
  const char *reason = "";
  int ok = 0;
  GptPartition part{};
  uint64_t imageBlocks = 0;
  const unsigned mode = storeMode ();
  if (!StoreWindow::canOpen (mode)) reason = "off";
  else if (!gStoreGeometryValid || !gHost.ready) reason = "no root layout";
  else if (native_ufs_store_gpt_check () != 0) reason = "GPT changed or unreadable";
  else if (!resolveStorePartition (gPoolOnly ? nullptr : gRootPartition, gStorePartition[0] ? gStorePartition : nullptr,
                                  gStoreGeometry.storePart,
                                  {gStoreGeometry.first, gPoolOnly ? 0 : gStoreGeometry.last - gStoreGeometry.first + 1},
                                  (gStoreGeometry.imageBytes + 4095) / 4096, &part, &imageBlocks, &reason)) {}
  else {
    uint64_t partition = part.blocks;
    const uint64_t reserve = reserveBlocks ();
    if (!blocks || reserve >= partition || blocks > partition - reserve) reason = "size";
    else if (partition - blocks - reserve < imageBlocks + 1024) reason = "overlaps the root image";
    else {
      // The reserve at the end of the partition belongs to the diagnostic log (its last 32 MiB, with the export region below them);
      // the store ends just below it.
      uint64_t first = storeWindowFirst (part, reserve, blocks);
      // UniXNU-piano: data-store-lba=N (a second store, docs/k273-line.md): the window only at LBA N. Another place (another
      // partition, seed size or reserve) is refused before anything is read or written there.
      uint64_t expected = 0;
      if (PE_parse_boot_argn ("data-store-lba", &expected, sizeof (expected)) && expected && expected != first) {
        IOLog ("NativeUfs: store window would start at LBA %llu, data-store-lba=%llu: refused\n", first, expected);
        reason = "not at data-store-lba";
      }
      else {
        IOLockLock (gHost.lock);
        if (gStoreRegionBlocks) reason = "already open";
        else if (!gHost.ready || (StoreWindow::canWrite (mode) && !hostStoreOpen (first, blocks))) reason = "window refused";
        else {
          gStoreRegionFirst = first;
          gStoreRegionBlocks = blocks;
          if (firstLba) *firstLba = first;
          ok = 1;
        }
        IOLockUnlock (gHost.lock);
      }
    }
  }
  if (why) *why = reason;
  return ok;
}

// UniXNU-piano: NativeRamBlock publishes the Data disk from a thread that can run before the root layout is read; it waits on this
// before opening its store. 1 ready, 0 root bring-up still running, -1 it failed (the store will never open).
extern "C" int native_ufs_store_ready (void)
{
  if (gStoreGeometryValid && gHost.ready) return 1;
  return gHost.poisoned || __atomic_load_n (&native_ufs_root_failure, __ATOMIC_ACQUIRE) ? -1 : 0;
}

extern "C" unsigned native_ufs_store_data_slots (void)
{
  return gSlotLimit;   // the pool (every slot but the panic's) under its limit (native-ufs-qd, native-ufs-slots)
}

// Store window commands, in mach_absolute_time ticks: count and time of reads, writes and cache flushes, and the longest single call.
extern "C" volatile uint64_t native_ufs_store_rd_ops = 0, native_ufs_store_rd_ticks = 0, native_ufs_store_wr_ops = 0,
                             native_ufs_store_wr_ticks = 0, native_ufs_store_sync_ops = 0, native_ufs_store_sync_ticks = 0,
                             native_ufs_store_max_ticks = 0;
static void storeAccount (volatile uint64_t *ops, volatile uint64_t *ticks, uint64_t t0)
{
  const uint64_t spent = mach_absolute_time () - t0;
  __atomic_fetch_add (ops, 1, __ATOMIC_RELAXED);
  __atomic_fetch_add (ticks, spent, __ATOMIC_RELAXED);
  uint64_t seen = __atomic_load_n (&native_ufs_store_max_ticks, __ATOMIC_RELAXED);
  while (spent > seen && !__atomic_compare_exchange_n (&native_ufs_store_max_ticks, &seen, spent, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) { }
}

// Tracked calls let direct Data quarantine exactly those buffers that can still DMA after a timeout.
static int storeRead (uint64_t rel, uint32_t blocks, void *dst, bool *live, bool preferRead)
{
  if (live) *live = false;
  const uint64_t size = gStoreRegionBlocks;
  if (!size || !dst) return 0;
  const StoreWindow window = { gStoreRegionFirst, size };
  if (!window.contains (rel, blocks)) return 0;
  const uint64_t t0 = mach_absolute_time ();
  int ok = 1;
  while (blocks) {
    uint32_t chunk = blocks > kXferMax / 4096 ? static_cast<uint32_t> (kXferMax / 4096) : blocks;
    if (hostRead4k (0, window.first + rel, chunk, dst, live, preferRead) != kIOReturnSuccess) { ok = 0; break; }
    dst = static_cast<uint8_t *> (dst) + chunk * 4096ULL;
    rel += chunk;
    blocks -= chunk;
  }
  storeAccount (&native_ufs_store_rd_ops, &native_ufs_store_rd_ticks, t0);
  return ok;
}

extern "C" int native_ufs_store_read_tracked (uint64_t rel, uint32_t blocks, void *dst, bool *live)
{
  return storeRead (rel, blocks, dst, live, false);
}

extern "C" int native_ufs_store_read_queued (uint64_t rel, uint32_t blocks, void *dst, bool *live)
{
  return storeRead (rel, blocks, dst, live, true);
}

extern "C" int native_ufs_store_read (uint64_t rel, uint32_t blocks, void *dst)
{
  return native_ufs_store_read_tracked (rel, blocks, dst, nullptr);
}

static int storeWrite (uint64_t rel, uint32_t blocks, const void *src, bool fua, bool *live = nullptr)
{
  if (live) *live = false;
  if (!StoreWindow::canWrite (storeMode ()) || !src) return 0;
  const uint64_t size = gStoreRegionBlocks;
  if (!size) return 0;
  const StoreWindow window = { gStoreRegionFirst, size };
  if (!window.contains (rel, blocks)) return 0;
  const uint64_t t0 = mach_absolute_time ();
  int ok = 1;
  while (blocks) {
    uint32_t chunk = blocks > kXferMax / 4096 ? static_cast<uint32_t> (kXferMax / 4096) : blocks;
    if (hostWrite4k (0, window.first + rel, chunk, src, fua, live) != kIOReturnSuccess) { ok = 0; break; }
    src = static_cast<const uint8_t *> (src) + chunk * 4096ULL;
    rel += chunk;
    blocks -= chunk;
  }
  storeAccount (&native_ufs_store_wr_ops, &native_ufs_store_wr_ticks, t0);
  return ok;
}

// Forced unit access: the block is on the medium when the command completes, so a write-through overlay needs no cache flush.
extern "C" int native_ufs_store_write (uint64_t rel, uint32_t blocks, const void *src)
{
  return storeWrite (rel, blocks, src, true);
}

extern "C" int native_ufs_store_write_tracked (uint64_t rel, uint32_t blocks, const void *src, bool *live)
{
  return storeWrite (rel, blocks, src, true, live);
}

// Data uses this for already-present pages. Track caller DMA just as for FUA writes.
extern "C" int native_ufs_store_write_cached_tracked (uint64_t rel, uint32_t blocks, const void *src, bool *live)
{
  return storeWrite (rel, blocks, src, false, live);
}

// data-store-split: one store command in two halves, so a Data request can keep several in flight (RootCommands.h hostStoreBegin).
// flags: 1 write, 2 forced unit access, 4 spare (UniXNU-piano 2026-11-29: the caller has another command in flight; it is started only
// while more than native-ufs-slot-reserve slots are free). begin: 1 in flight (end must follow), 0 not started (the caller uses the calls above),
// -1 refused. end: 1 completed; *live as the tracked calls. The op is the caller's storage, opaque to it.
struct native_ufs_store_op { uint64_t opaque[16]; };
static_assert (sizeof (UfsStoreOp) <= sizeof (native_ufs_store_op) && alignof (UfsStoreOp) <= alignof (native_ufs_store_op),
               "native_ufs_store_op holds a UfsStoreOp");
extern "C" int native_ufs_store_begin (uint64_t rel, uint32_t blocks, const void *buffer, unsigned flags, native_ufs_store_op *handle)
{
  const bool write = flags & 1;
  if (!handle || !buffer || (write && !StoreWindow::canWrite (storeMode ()))) return -1;
  const uint64_t size = gStoreRegionBlocks;
  const StoreWindow window = { gStoreRegionFirst, size };
  if (!size || !blocks || !window.contains (rel, blocks)) return -1;
  if (blocks > kXferMax / 4096) return 0;
  UfsStoreOp &op = *reinterpret_cast<UfsStoreOp *> (handle);
  op.started = mach_absolute_time ();
  const IOReturn status = hostStoreBegin (op, window.first + rel, blocks, buffer, write, flags & 2, flags & 4, flags & 8);
  return status == kIOReturnSuccess ? 1 : status == kIOReturnBusy ? 0 : -1;
}

// UniXNU-piano 2026-11-29 (ufs-qos, data-store-zero-copy): native_ufs_store_begin's twin for a client's pages (`md` at byte `offset`):
// 1 in flight, 0 no free slot, 2 not lendable (not whole pages the stream reaches: the caller uses its stage), -1 refused. The
// descriptor is prepared (wired) and retained until the end; a command that may still own its pages keeps both for good, as
// native-ufs-direct keeps a window read's (review N2). The pages are cleaned and invalidated by physical address before, and after a
// read again (hostFlushPhys), so the client's cache never shares a line with the transfer.
struct DescriptorSegments {
  IOMemoryDescriptor *md;
  uint64_t base;
  uint64_t operator() (uint64_t at, uint64_t *length)
  {
    IOByteCount segment = 0;
    const addr64_t address = md->getPhysicalSegment (base + at, &segment, kIOMemoryMapperNone);
    *length = segment;
    return address;
  }
};
struct StoreFlush { void operator() (const UfsPrd *prd, unsigned prds) { hostFlushPhys (prd, prds); } };
extern "C" int native_ufs_store_begin_pages (uint64_t rel, uint32_t blocks, IOMemoryDescriptor *md, uint64_t offset, unsigned flags,
                                             native_ufs_store_op *handle)
{
  const bool write = flags & 1;
  if (!handle || !md || (write && !StoreWindow::canWrite (storeMode ()))) return -1;
  const uint64_t size = gStoreRegionBlocks;
  const StoreWindow window = { gStoreRegionFirst, size };
  if (!size || !blocks || !window.contains (rel, blocks)) return -1;
  if (!gDmaLimit || blocks > kXferMax / 4096 || offset + uint64_t (blocks) * 4096 > md->getLength ()) return 2;
  if (md->prepare () != kIOReturnSuccess) return 2;
  UfsStoreOp &op = *reinterpret_cast<UfsStoreOp *> (handle);
  op.started = mach_absolute_time ();
  DescriptorSegments segments = { md, offset };
  StoreFlush flush;
  bool notLendable = false;
  const IOReturn status = hostStoreBeginPages (op, window.first + rel, blocks, segments, flush, gDmaLimit, write, flags & 2, flags & 4,
                                               &notLendable);
  if (status != kIOReturnSuccess) {
    md->complete ();
    return notLendable ? 2 : status == kIOReturnBusy ? 0 : -1;
  }
  md->retain ();
  op.source = md;
  op.sourceOffset = offset;
  return 1;
}

extern "C" int native_ufs_store_end (native_ufs_store_op *handle, bool *live)
{
  UfsStoreOp &op = *reinterpret_cast<UfsStoreOp *> (handle);
  bool held = false;
  int ok;
  if (op.pages) {
    IOMemoryDescriptor *md = static_cast<IOMemoryDescriptor *> (op.source);
    DescriptorSegments segments = { md, op.sourceOffset };
    StoreFlush flush;
    ok = hostStoreEndPages (op, segments, flush, gDmaLimit, &held) == kIOReturnSuccess;
    if (!held) { md->complete (); md->release (); }   // held: the controller may still own the pages: wired and retained for good
    op.pages = false;
  } else {
    ok = hostStoreEnd (op, &held) == kIOReturnSuccess;
  }
  if (live) *live = held;
  storeAccount (op.write ? &native_ufs_store_wr_ops : &native_ufs_store_rd_ops,
                op.write ? &native_ufs_store_wr_ticks : &native_ufs_store_rd_ticks, op.started);
  return ok;
}

extern "C" int native_ufs_store_sync (void)
{
  if (!StoreWindow::canWrite (storeMode ()) || !gStoreRegionBlocks) return 0;
  const uint64_t t0 = mach_absolute_time ();
  const int ok = hostSyncCache () == kIOReturnSuccess;
  storeAccount (&native_ufs_store_sync_ops, &native_ufs_store_sync_ticks, t0);
  return ok;
}

// ---- Read-only access to other partitions, by GPT name ------------------------------------------------------------
// The firmware the board's own boot stages left on the modem partition is read from there (the audio DSP's images), so it never has to be
// part of the boot image. Nothing here writes: only reads of 4096-byte blocks of the LUN the name was found on.
// The stream-match slot | context bank << 16 of the extra pass-through stream, bit 31 set once it exists (0: not requested).
extern "C" volatile uint32_t native_ufs_extra_stream = 0;
// The endpoint's DMA buffer: physically contiguous, seen by the endpoint at native_ufs_extra_iova (it only addresses 32 bits).
extern "C" uint8_t *native_ufs_extra_va = nullptr;
extern "C" volatile uint32_t native_ufs_extra_uncached = 0;
extern "C" volatile uint32_t native_ufs_extra_iova = 0, native_ufs_extra_bytes = 0;
extern "C" volatile uint32_t native_ufs_extra_atos[8] = { 0, 0, 0, 0 };
// The display streams' state as the boot loader left it (dpu=2): [0] bit 31 read, stream-match groups | valid ones << 8 | context banks << 16;
// [1] sCR0, [2] IDR0, [3] IDR1; for 0x1c00 at [4] and 0x1c02 at [13]: group | bank << 16 (all ones: no match), SMR, S2CR, CBAR, CBA2R, SCTLR,
// TTBR0 low, high, TCR; [22], [23] the two banks' FSR.
extern "C" volatile uint32_t native_ufs_dpu_smmu[24] = {};
// The display bank's stage 1 (dpu-scanout): bit 31 on, low bits the bank; 0xdead000n the step that refused it (1 bank not as expected,
// 2 no memory, 3 the bank ignored the table registers, 4 TLB sync timeout, 5 the display's fetches faulted with translation on).
extern "C" volatile uint32_t native_ufs_dpu_state = 0;
// TTBR0 low and TCR read back, FSR before and after the 50 ms watch, FAR low and high and FSYNR0 of the first fault, us watched.
extern "C" volatile uint32_t native_ufs_dpu_check[8] = {};
// The display bank's SCTLR (reg 0) or FSR (reg 1) now, for the log; all ones before the bank was touched.
extern "C" uint32_t native_ufs_dpu_live (unsigned reg)
{
  return gDpuLiveCb ? read32 (gDpuLiveCb, reg ? 0x58 : 0x0) : 0xffffffffU;
}

// Points slot (0 .. kDpuSlots-1) of the display's window at count 4 KiB pages and returns the slot's address for the display, 0 when
// translation is off or the pages do not fit. The caller makes sure the display is not fetching from the slot while it changes.
extern "C" uint32_t native_ufs_dpu_map (unsigned slot, const uint64_t *pages, unsigned count)
{
  if (!gDpuTables || slot >= kDpuSlots || count > kDpuSlotBytes / 4096) return 0;
  uint64_t *l3 = gDpuTables + 1024 + static_cast<size_t> (slot) * kDpuSlotTables * 512;
  const uint64_t attrs = (1ULL << 10) | (1ULL << 6);
  for (unsigned i = 0; i < kDpuSlotTables * 512; ++i) {
    if (i < count && (pages[i] & 0xfff)) return 0;
    l3[i] = i < count ? (pages[i] | attrs | 3) : 0;
  }
  dpuClean (l3, kDpuSlotTables * 4096);
  IOLockLock (gDpuLock);
  const bool synced = dpuTlbFlush (gDpuCb);
  IOLockUnlock (gDpuLock);
  return synced ? kDpuWindow + slot * kDpuSlotBytes : 0;
}

extern "C" int native_ufs_part_find (const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks)
{
  if (!gHost.ready || !name || !lun || !first || !blocks) return 0;
  const size_t length = strnlen (name, 37);
  if (!length || length > 36) return 0;
  uint8_t *buffer = static_cast<uint8_t *> (IOMallocData (4096));
  if (!buffer) return 0;
  int found = 0;
  for (uint32_t l = 0; l < 6 && !found; ++l) {
    if (hostRead4k (static_cast<uint8_t> (l), 1, 1, buffer) != kIOReturnSuccess || memcmp (buffer, "EFI PART", 8)) continue;
    const uint32_t headerBytes = le32 (buffer + 12), count = le32 (buffer + 80), size = le32 (buffer + 84);
    const uint64_t backup = le64 (buffer + 32), usableFirst = le64 (buffer + 40), usableLast = le64 (buffer + 48);
    const uint64_t entriesLba = le64 (buffer + 72);
    const uint32_t entriesCrc = le32 (buffer + 88);
    if (headerBytes < 92 || headerBytes > 4096 || rootCrc32 (buffer, headerBytes, true) != le32 (buffer + 16) ||
        le32 (buffer + 8) != 0x00010000 || le32 (buffer + 20) || le64 (buffer + 24) != 1 ||
        size < 128 || size > 4096 || (size & (size - 1)) || !count || count > 512) continue;
    const uint32_t tableBlocks = (count * size + 4095) / 4096;
    if (entriesLba < 2 || entriesLba > UINT32_MAX || entriesLba + tableBlocks > usableFirst ||
        usableLast < usableFirst || backup <= usableLast || backup > UINT32_MAX || backup - usableLast <= tableBlocks) continue;
    GptPartition match{};
    uint32_t crc = 0, remaining = count;
    bool valid = true;
    for (uint32_t b = 0; b < tableBlocks && valid; ++b) {
      if (hostRead4k (static_cast<uint8_t> (l), entriesLba + b, 1, buffer) != kIOReturnSuccess) { valid = false; break; }
      const uint32_t n = remaining < 4096 / size ? remaining : 4096 / size;
      crc = rootCrc32 (buffer, n * size, false, crc);
      remaining -= n;
      for (uint32_t i = 0; i < n; ++i) {
        const uint8_t *entry = buffer + i * size;
        if (!rootEntryUsed (entry)) continue;
        const uint64_t start = le64 (entry + 32), end = le64 (entry + 40);
        if (start < usableFirst || end < start || end > usableLast) { valid = false; break; }
        if (!gptNameMatches (entry, name, length)) continue;
        if (match.blocks) { valid = false; break; }
        match = { start, end - start + 1 };
      }
    }
    if (valid && crc == entriesCrc && match.blocks) {
      *lun = l;
      *first = match.first;
      *blocks = match.blocks;
      found = 1;
    }
  }
  IOFreeData (buffer, 4096);
  return found;
}

// Reads `blocks` 4096-byte blocks from lba of the LUN (absolute, as native_ufs_part_find returned them).
extern "C" int native_ufs_part_read (uint32_t lun, uint64_t lba, uint32_t blocks, void *dst)
{
  if (!gHost.ready || !dst || lun > 5 || !ufsRangeFitsRead10 (lba, blocks)) return 0;
  while (blocks) {
    uint32_t chunk = blocks > kXferMax / 4096 ? static_cast<uint32_t> (kXferMax / 4096) : blocks;
    if (hostRead4k (static_cast<uint8_t> (lun), lba, chunk, dst) != kIOReturnSuccess) return 0;
    dst = static_cast<uint8_t *> (dst) + chunk * 4096ULL;
    lba += chunk;
    blocks -= chunk;
  }
  return 1;
}

// The fault registers of the endpoint's stream: global fault status and syndrome, then the context bank's FSR, FAR (low, high) and FSYNR0.
extern "C" int native_ufs_extra_fault (uint32_t *out)
{
  if (!gExtraSmmu || !gExtraCb) return 0;
  out[0] = read32 (gExtraSmmu, 0x48); out[1] = read32 (gExtraSmmu, 0x50);
  out[2] = read32 (gExtraCb, 0x58); out[3] = read32 (gExtraCb, 0x60); out[4] = read32 (gExtraCb, 0x64); out[5] = read32 (gExtraCb, 0x68);
  out[6] = read32 (gExtraCb, 0x0); out[7] = read32 (gExtraCb, 0x30); out[8] = read32 (gExtraCb, 0x20); out[9] = read32 (gExtraSmmu, 0x1000 + 4 * gExtraBank);
  return 1;
}

// ---- Diagnostic log window (log=1) --------------------------------------------------------------------------
// The board's log writer (kits/sheng BootLog.c) gets the last kLogReserveBlocks of userdata and the kExportBlocks below them, refused
// unless the partition holds them clear of the flashed root image plus a 4 MiB guard. Off without the boot argument.
static unsigned logMode (void)
{
  uint32_t value = 0;
  return PE_parse_boot_argn ("log", &value, sizeof (value)) && value == 1;
}

// Returns 1 with the window's first absolute LBA and size in 4096-byte blocks, 0 on refusal (reason in *why, may be null).
extern "C" int native_ufs_log_open (uint64_t *firstLba, uint64_t *blocks, const char **why)
{
  const char *reason = "";
  int ok = 0;
  if (gPoolOnly || !logMode ()) reason = "off";
  else if (!gStoreGeometryValid || !gHost.ready) reason = "no root layout";
  else {
    IOLockLock (gHost.lock);
    uint64_t partition = gStoreGeometry.last - gStoreGeometry.first + 1;
    uint64_t imageBlocks = (gStoreGeometry.imageBytes + 4095) / 4096;
    const uint64_t reserve = reserveBlocks ();
    if (gLogRegionBlocks) reason = "already open";
    else if (reserve < kLogReserveBlocks + kExportBlocks) reason = "reserve too small for the log";
    else if (reserve >= partition || partition - reserve < imageBlocks + 1024) reason = "overlaps the root image";
    else {
      uint64_t first = gStoreGeometry.last + 1 - kLogReserveBlocks;
      // One write window covers the export region and the log: [first - kExportBlocks, first + kLogReserveBlocks).
      if (!hostLogOpen (first - kExportBlocks, kExportBlocks + kLogReserveBlocks)) reason = "window refused";
      else {
        gLogRegionFirst = first;
        gLogRegionBlocks = kLogReserveBlocks;
        if (firstLba) *firstLba = first;
        if (blocks) *blocks = kLogReserveBlocks;
        ok = 1;
      }
    }
    IOLockUnlock (gHost.lock);
  }
  if (why) *why = reason;
  return ok;
}

extern "C" int native_ufs_log_write (uint64_t rel, uint32_t blocks, const void *src)
{
  if (!gLogRegionBlocks || !src || !blocks || rel >= gLogRegionBlocks || blocks > gLogRegionBlocks - rel) return 0;
  while (blocks) {
    uint32_t chunk = blocks > kDataMax / 4096 ? static_cast<uint32_t> (kDataMax / 4096) : blocks;
    if (hostWrite4k (0, gLogRegionFirst + rel, chunk, src) != kIOReturnSuccess) return 0;
    src = static_cast<const uint8_t *> (src) + chunk * 4096ULL;
    rel += chunk;
    blocks -= chunk;
  }
  return 1;
}

// The export region below the log window: its size in blocks once the log is open, else 0; writes at a block offset inside it.
extern "C" uint64_t native_ufs_export_blocks (void) { return gLogRegionBlocks ? kExportBlocks : 0; }

extern "C" int native_ufs_export_write (uint64_t rel, uint32_t blocks, const void *src)
{
  if (!gLogRegionBlocks || !src || !blocks || rel >= kExportBlocks || blocks > kExportBlocks - rel) return 0;
  const uint64_t base = gLogRegionFirst - kExportBlocks;
  while (blocks) {
    uint32_t chunk = blocks > kDataMax / 4096 ? static_cast<uint32_t> (kDataMax / 4096) : blocks;
    if (hostWrite4k (0, base + rel, chunk, src) != kIOReturnSuccess) return 0;
    src = static_cast<const uint8_t *> (src) + chunk * 4096ULL;
    rel += chunk;
    blocks -= chunk;
  }
  return 1;
}

// Kernel callers use the ShengUfs return convention. The output length is zero on failure.
extern "C" int native_ufs_query_desc (uint8_t idn, uint8_t index, void *dst, uint32_t maxBytes, uint32_t *actualBytes)
{
  return hostQueryReadDesc (idn, index, static_cast<uint8_t *> (dst), maxBytes, actualBytes) == kIOReturnSuccess ? 0 : -1;
}

static struct sysctl_oid gRuntimeQueryOid;
static int runtimeQuerySysctl (struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  if (req->newptr || !kauth_cred_issuser (kauth_cred_get ())) return EPERM;
  uint32_t length = 0;
  if (req->oldptr) {
    uint8_t descriptor[255];
    const IOReturn status = hostQueryReadDesc (0, 0, descriptor, sizeof descriptor, &length);
    if (status != kIOReturnSuccess) return status == kIOReturnBusy ? EBUSY : EIO;
  }
  return SYSCTL_OUT (req, &length, sizeof length);
}

static void runtimeQueryStart (void)
{
  uint32_t enabled = 1;
  PE_parse_boot_argn ("ufs-rpmb", &enabled, sizeof enabled);
  if (enabled != 1) return;
  // Registration happens after the last unpooled bring-up command. Only the descriptor length is exposed to userland.
  gRuntimeQueryOid.oid_parent = &sysctl__machdep_children;
  gRuntimeQueryOid.oid_number = OID_AUTO;
  gRuntimeQueryOid.oid_kind = static_cast<int> (CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gRuntimeQueryOid.oid_name = "native_ufs_query_desc_bytes";
  gRuntimeQueryOid.oid_handler = runtimeQuerySysctl;
  gRuntimeQueryOid.oid_fmt = "I";
  gRuntimeQueryOid.oid_version = SYSCTL_OID_VERSION;
  gRuntimeQueryEnabled = true;
  sysctl_register_oid (&gRuntimeQueryOid);
}

static void runtimeQueryStop (void)
{
  if (!gRuntimeQueryEnabled) return;
  gRuntimeQueryEnabled = false;
  sysctl_unregister_oid (&gRuntimeQueryOid);
}

// ---- UniPro attributes (read only) --------------------------------------------------------------------------------
// DME_GET through the UIC command registers (UFSHCI 5.6): wait for HCS.UCRDY, write UCMDARG1..3 and UICCMD, wait IS.UCCS
// (by the completion interrupt when the mode is on, hostWaitUic; the bounded poll otherwise), read the
// result code (UCMDARG2[7:0]) and the value (UCMDARG3). Under the slot pool lock: one
// UIC command at a time. Returns 1 with *value, 0 on refusal, timeout or a nonzero result code (*value then holds 0xffff0000 | code).
extern "C" int native_ufs_dme_get (uint32_t attribute, uint32_t selector, uint32_t *value)
{
  if (!gHost.ready || !value || gHostPanic) return 0;
  IOLockLock (gHost.lock);
  int ok = 0;
  *value = 0xffffffffU;
  // UniXNU-piano: not while a system sleep holds the queue (the link is going into, or is in, Hibern8: RootPower.h).
#if defined(NATIVE_UFS_RECOVER) && NATIVE_UFS_RECOVER
  const bool recovering = hostRecoverBusy ();   // ufs-ahit: a recovery's own UIC commands
#else
  const bool recovering = false;
#endif
  if (!hostShuttingDown () && !gHostHeld && !recovering && hostWaitRegister (0x30, 1U << 3, 1U << 3)) {
    hostWrite (0x20, 1U << 10);                       // clear a stale UIC completion
    const uint32_t seen = hostUicSeen ();             // k11-ufs-irq: the first announce from here is this command's
    hostWrite (0x94, (attribute << 16) | (selector & 0xffff));
    hostWrite (0x98, 0);
    hostWrite (0x9c, 0);
    hostWrite (0x90, 0x01);                           // DME_GET
    if (hostWaitUic (seen, 100)) {                    // IS.UCCS by the completion interrupt; the bounded poll otherwise
      const uint32_t code = read32 (gHost.hc, 0x98) & 0xff;
      if (!code) { *value = read32 (gHost.hc, 0x9c); ok = 1; }
      else *value = 0xffff0000U | code;
      hostWrite (0x20, 1U << 10);
    }
  }
  IOLockUnlock (gHost.lock);
  return ok;
}

// Command slots: in use, the most taken at once, takes that waited for a free slot (RootCommands.h), for the log.
extern "C" void native_ufs_slot_stats (uint32_t *slots, uint32_t *peak, uint64_t *waits)
{
  auto *lock = gSlotLock;
  if (lock) IOLockLock (lock);
  *slots = gSlotCount; *peak = gSlotsPeak; *waits = gSlotWaits;
  if (lock) IOLockUnlock (lock);
}

extern "C" int native_ufs_log_sync (void)
{
  return gLogRegionBlocks && hostSyncCache () == kIOReturnSuccess;
}

// From a panic, before the log writes that keep its message: later host commands no longer wait on the host lock. 1 = the log is open.
extern "C" int native_ufs_log_panic (void)
{
  gHostPanic = true;
  return gLogRegionBlocks != 0;
}

// Re-read the GPT header and entry array and compare their CRCs with what was recorded at root start. 0 = unchanged.
extern "C" unsigned native_ufs_store_gpt_check (void)
{
  if (!gStoreGeometryValid || !gHost.ready) return 1;
  const uint32_t bytes = gStoreGeometry.entryCount * 128;
  const uint32_t blocks = (bytes + 4095) / 4096;
  auto *buffer = static_cast<uint8_t *> (IOMallocData (blocks * 4096));
  if (!buffer) return 2;
  unsigned status = 0;
  if (hostRead4k (0, 1, 1, buffer) != kIOReturnSuccess) status = 2;
  else {
    const uint32_t headerBytes = le32 (buffer + 12);
    if (headerBytes < 92 || headerBytes > 4096 || rootCrc32 (buffer, headerBytes, true) != le32 (buffer + 16) ||
        le32 (buffer + 16) != gStoreGeometry.headerCrc) status = 3;
    else if (hostRead4k (0, gStoreGeometry.entriesLba, blocks, buffer) != kIOReturnSuccess) status = 4;
    else if (rootCrc32 (buffer, bytes) != gStoreGeometry.entriesCrc) status = 5;
    else if (gStoreGeometry.alternateLba) {
      if (hostRead4k (0, gStoreGeometry.alternateLba, 1, buffer) != kIOReturnSuccess) status = 2;
      else {
        const uint32_t alternateBytes = le32 (buffer + 12);
        if (alternateBytes < 92 || alternateBytes > 4096 || le32 (buffer + 16) != gStoreGeometry.alternateHeaderCrc ||
            rootCrc32 (buffer, alternateBytes, true) != gStoreGeometry.alternateHeaderCrc) status = 3;
        else if (hostRead4k (0, gStoreGeometry.alternateEntriesLba, blocks, buffer) != kIOReturnSuccess) status = 4;
        else if (rootCrc32 (buffer, bytes) != gStoreGeometry.entriesCrc) status = 5;
      }
    }
  }
  IOFreeData (buffer, blocks * 4096);
  return status;
}

// One read-only window of the root image as a block device: 512-byte sectors on top of 4096-byte
// UFS blocks, so the unchanged dmg disk images (GPT with 512-byte sectors) parse as they do on
// the virtio path.
class NativeUfsBlock : public IOBlockStorageDevice {
  OSDeclareDefaultStructors (NativeUfsBlock)
  uint64_t absolute = 0;      // byte offset of the window on LUN 0
  uint64_t bytes = 0;
  char label[32] = {};
  char product[48] = {};      // the IOMedia's and diskutil's name (PianoDiskIdentity.h); empty: the old "Native <label>"
  // Requests run concurrently, each with its own bounce buffer from the pool: a request verifies and copies the snapshot in its
  // own buffer, so no lock is held across the read, the integrity check or the copy (RootWindowRead.h).
  // UniXNU-piano: 4 bounces of kDataMax by default (as before); native-ufs-async=N gives N (one per read worker, at most kBounces),
  // native-ufs-bounce=KiB makes them bigger (physically contiguous, so one command fills one; bounceMd keeps their descriptors).
  static constexpr unsigned kBounces = 31;   // UniXNU-piano 2026-11-29 (ufs-slots): was 16, now as many as the pool's data slots
  uint8_t *bounces[kBounces] = {};
  uint32_t bounceBytes[kBounces] = {};
  IOBufferMemoryDescriptor *bounceMd[kBounces] = {};
  uint32_t bounceFree = 0;
  uint32_t bounceQuarantined = 0;
  IOLock *windowLock = nullptr;   // guards both bounce masks
  bool online = false;
  bool writable = false;      // development build only (NATIVE_UFS_UNVERIFIED_ROOT)
  IOReturn writeWindow (IOMemoryDescriptor *buffer, UInt64 block, UInt64 count, uint64_t *done);
  bool allocBounce (unsigned k);
  unsigned takeBounce ()
  {
    const uint64_t waitStart = hostPerfNow ();
    bool waited = false;
    IOLockLock (windowLock);
    while (!bounceFree && gHost.ready) {
      waited = true;
      IOLockSleep (windowLock, &bounceFree, THREAD_UNINT);
    }
    if (!gHost.ready) {
      IOLockUnlock (windowLock);
      return kBounces;
    }
    const unsigned k = static_cast<unsigned> (__builtin_ctz (bounceFree));
    bounceFree &= ~(1U << k);
    IOLockUnlock (windowLock);
    if (waited) hostPerfSpan (kUfsPerfBounceWait, waitStart, 0);
    return k;
  }
  void giveBounce (unsigned k, bool live)
  {
    IOLockLock (windowLock);
    if (live) bounceQuarantined |= 1U << k;
    else bounceFree |= 1U << k;
    IOLockWakeup (windowLock, &bounceFree, gHost.ready);
    IOLockUnlock (windowLock);
  }
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
  struct vr_view verified = {};
  vm_offset_t verifiedStorage = 0;
  vm_size_t verifiedStorageBytes = 0;
  bool configureVerification ();
#endif
public:
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
  bool authenticatesVolume (const char *uuid, uint8_t *manifestDigest = nullptr) const;
  bool signedVolumeUuid (char out[37]) const;
#endif
  const char *windowLabel () const { return label; }
  bool configure (const char *name, uint64_t absoluteOffset, uint64_t size);
  bool start (IOService *provider) override;
  void free () override;
  IOReturn doEjectMedia () override { return kIOReturnUnsupported; }
  IOReturn doFormatMedia (UInt64) override { return kIOReturnNotWritable; }
  UInt32 doGetFormatCapacities (UInt64 *, UInt32) const override { return 0; }
  char *getVendorString () override { return const_cast<char *> (product[0] ? pianodisk::kVendor : "Native"); }
  char *getProductString () override { return product[0] ? product : label; }
  char *getRevisionString () override { return const_cast<char *> ("1.0"); }
  char *getAdditionalDeviceInfoString () override { return const_cast<char *> ("UFS LUN 0 userdata window, read-only"); }
  IOReturn reportBlockSize (UInt64 *value) override { *value = 512; return kIOReturnSuccess; }
  IOReturn reportEjectability (bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportMaxValidBlock (UInt64 *value) override { *value = bytes / 512 - 1; return kIOReturnSuccess; }
  IOReturn reportMediaState (bool *present, bool *changed) override {
    *present = online; if (changed) *changed = false; return kIOReturnSuccess;
  }
  IOReturn reportRemovability (bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportWriteProtection (bool *value) override { *value = !writable; return kIOReturnSuccess; }
  IOReturn doSynchronizeCache () override {
    if (!online) return kIOReturnNotReady;
    return writable ? hostSyncCache () : kIOReturnSuccess;
  }
  IOReturn doSynchronize (UInt64, UInt64, IOOptionBits) override { return doSynchronizeCache (); }
  IOReturn getWriteCacheState (bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn setWriteCacheState (bool) override { return kIOReturnUnsupported; }
  IOReturn doAsyncReadWrite (IOMemoryDescriptor *, UInt64, UInt64, IOStorageAttributes *, IOStorageCompletion *) override;
  // One window read, start to completion (the caller's thread, or a read worker with native-ufs-async).
  void serveRead (IOMemoryDescriptor *buffer, UInt64 block, UInt64 count, IOStorageCompletion completion, uint64_t requestStart);
  // Read into the buffer's pages. False leaves the unread suffix for the bounce. A held request may still be owned by the controller.
  bool readDirect (IOMemoryDescriptor *buffer, UInt64 block, UInt64 count, UfsWindowResult *outcome, bool *held);
};
OSDefineMetaClassAndStructors (NativeUfsBlock, IOBlockStorageDevice)

class NativeUfsSharedBlock : public IOBlockStorageDevice {
  OSDeclareDefaultStructors (NativeUfsSharedBlock)
  StoreWindow window{};
public:
  bool start (IOService *provider) override {
    if (!IOBlockStorageDevice::start (provider)) return false;
    window = gSharedWindow;
    registerService ();
    return true;
  }
  IOReturn doEjectMedia () override { return kIOReturnUnsupported; }
  IOReturn doFormatMedia (UInt64) override { return kIOReturnUnsupported; }
  UInt32 doGetFormatCapacities (UInt64 *, UInt32) const override { return 0; }
  char *getVendorString () override { return const_cast<char *> ("Native"); }
  char *getProductString () override { return const_cast<char *> ("UFS Shared"); }
  char *getRevisionString () override { return const_cast<char *> ("1.0"); }
  char *getAdditionalDeviceInfoString () override { return const_cast<char *> ("UFS LUN 0 shared_data"); }
  IOReturn reportBlockSize (UInt64 *value) override { *value = 4096; return kIOReturnSuccess; }
  IOReturn reportMaxValidBlock (UInt64 *value) override { *value = window.blocks - 1; return kIOReturnSuccess; }
  IOReturn reportMediaState (bool *present, bool *changed) override {
    *present = gHost.ready && !isInactive ();
    if (changed) *changed = false;
    return kIOReturnSuccess;
  }
  IOReturn reportEjectability (bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportRemovability (bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportWriteProtection (bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn getWriteCacheState (bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn setWriteCacheState (bool) override { return kIOReturnUnsupported; }
  IOReturn doSynchronizeCache () override { return isInactive () ? kIOReturnNotReady : hostSyncCache (); }
  IOReturn doSynchronize (UInt64, UInt64, IOOptionBits) override { return doSynchronizeCache (); }
  IOReturn doAsyncReadWrite (IOMemoryDescriptor *, UInt64, UInt64, IOStorageAttributes *, IOStorageCompletion *) override;
};
OSDefineMetaClassAndStructors (NativeUfsSharedBlock, IOBlockStorageDevice)

IOReturn NativeUfsSharedBlock::doAsyncReadWrite (IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                                                IOStorageAttributes *, IOStorageCompletion *completion)
{
  if (!buffer || !completion || !completion->action || !window.contains (block, count) ||
      buffer->getLength () < count * 4096) return kIOReturnBadArgument;
  if (isInactive () || !gHost.ready) return kIOReturnNotReady;
  const auto direction = buffer->getDirection ();
  if (direction != kIODirectionIn && direction != kIODirectionOut) return kIOReturnBadArgument;
  const bool write = direction == kIODirectionOut;
  const size_t stagingBytes = count <= kDataMax / 4096 ? count * 4096 : kDataMax;
  auto *staging = static_cast<uint8_t *> (IOMallocData (stagingBytes));
  if (!staging) return kIOReturnNoMemory;
  // The transport uses its own DMA slot buffer here, even after a timeout. Neither this allocation nor the
  // client's buffer is mapped for DMA. The UFS parent drains those slots and flushes the LUN before suspend.
  IOReturn status = kIOReturnSuccess;
  uint64_t done = 0;
  while (count) {
    const uint32_t blocks = count <= stagingBytes / 4096 ? static_cast<uint32_t> (count) : stagingBytes / 4096;
    const size_t bytes = blocks * 4096;
    const uint64_t lba = window.first + block;
    if (write) {
      if (buffer->readBytes (done, staging, bytes) != bytes) { status = kIOReturnIOError; break; }
      status = hostWrite4k (0, lba, blocks, staging, true, nullptr, true);
    } else {
      status = hostRead4k (0, lba, blocks, staging);
      if (status == kIOReturnSuccess && buffer->writeBytes (done, staging, bytes) != bytes) status = kIOReturnIOError;
    }
    if (status != kIOReturnSuccess) break;
    done += bytes;
    block += blocks;
    count -= blocks;
  }
  IOFreeData (staging, stagingBytes);
  completion->action (completion->target, completion->parameter, status, done);
  return kIOReturnSuccess;
}

#if defined(NATIVE_UFS_SOURCE_API) && NATIVE_UFS_SOURCE_API
// The source runtime owns registration and attachment after IOStorageFamily
// has loaded. No second IOKit personality starts this service in that mode.
extern "C" IOService *native_ufs_source_create (void)
{
  return new NativeUfs;
}
#endif

extern "C" {
volatile uint32_t native_ufs_blocks_published = 0;
volatile uint64_t native_ufs_block_reads = 0;
volatile uint64_t native_ufs_bytes_read = 0;   // the root and Data windows' bytes handed up (native-ufs-iolog)
volatile uint64_t native_ufs_block_failures = 0;
}

static char gRootDiagnosticText[2500];
static char gRootMediaText[1000];
// Passive diagnostic reader: cached software values only. It must remain safe
// when called from an IRQ while the transport is busy: no locks, allocations,
// MMIO reads, queue resets, or changes to the command/trust state. Fields can
// represent adjacent updates; this is explicitly not an atomic HW snapshot.
extern "C" void native_ufs_progress_text (char *out, size_t size)
{
  UfsRootDiagnostics sample = gRootDiagnostic;
  sample.published = native_ufs_blocks_published;
  sample.reads = native_ufs_block_reads;
  sample.failures = native_ufs_block_failures;
  formatUfsRootDiagnostics (out, size, sample, "cached values; not a new HW fault sample", "UFS CACHED SNAPSHOT");
}

static void rootDiagnosticFailure (const char *reason)
{
  // Kept even when the panic diagnostic is off, so the boot page can say why nothing was published.
  __atomic_store_n (&native_ufs_root_failure, reason, __ATOMIC_RELEASE);
  const char *stage = gRootDiagnostic.stage.load ();
  IOLog ("NativeUfs: FAILED at %s: %s\n", stage ? stage : "?", reason ? reason : "?");
  if (!gRootDiagnosticEnabled) return;
  gRootDiagnostic.published = native_ufs_blocks_published;
  gRootDiagnostic.reads = native_ufs_block_reads;
  gRootDiagnostic.failures = native_ufs_block_failures;
  formatUfsRootDiagnostics (gRootDiagnosticText, sizeof (gRootDiagnosticText), gRootDiagnostic, reason);
  strlcat (gRootDiagnosticText, gRootMediaText, sizeof (gRootDiagnosticText));
  IOLog ("%s\n", gRootDiagnosticText);   // UniXNU-piano: the panic text does not reach the pstore mailbox yet
  IOSleep (200);
  panic ("%s", gRootDiagnosticText);
}

bool NativeUfsBlock::configure (const char *name, uint64_t absoluteOffset, uint64_t size)
{
  if (!name || !ufsWindowGeometry (absoluteOffset, size)) {
    return false;
  }
  strlcpy (label, name, sizeof (label));
  if (pianodisk::enabled ()) snprintf (product, sizeof (product), "UFS 4.0 %s", label);   // "Xiaomi UFS 4.0 OS Media"
  absolute = absoluteOffset;
  bytes = size;
  windowLock = IOLockAlloc ();
  if (!windowLock) return false;
  const unsigned wanted = gReadWorkers > 4 ? (gReadWorkers < kBounces ? gReadWorkers : kBounces) : 4;
  unsigned big = 0;
  for (unsigned k = 0; k < wanted; ++k) {
    if (!allocBounce (k)) {
      if (!k) return false;
      break;
    }
    if (bounceBytes[k] > kDataMax) ++big;
    bounceFree |= 1U << k;
  }
  if (gReadWorkers || gBounceBytes > kDataMax || gPerf)
    IOLog ("NativeUfs: %s window: %u bounces, %u of them %u KiB (physically contiguous), the others %u KiB\n", label,
           static_cast<unsigned> (__builtin_popcount (bounceFree)), big, gBounceBytes >> 10, kDataMax >> 10);
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
  // Reads are served only after each 4096-byte integrity block verifies against the owner-signed
  // policy; without a matching policy the device is never published.
  return configureVerification ();
#else
#if defined(NATIVE_UFS_UNVERIFIED_ROOT) && NATIVE_UFS_UNVERIFIED_ROOT
  // Development build: the windows are writable in place (the OS volume is the live root, as on the VM's virtio disk).
  writable = !(absolute % 4096) && !(bytes % 4096) && hostDevWritableOpen (absolute / 4096, bytes / 4096);
  IOLog ("NativeUfs: %s window %s\n", label, writable ? "writable (development build)" : "read-only");
#endif
  return true;
#endif
}

// Data objects of the root image (version 2 manifest), recorded by startRoot before windows are configured.
static RootWindow gRootObject[4];
static uint32_t gRootObjects;
static uint64_t gRootObjectBase;

#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
volatile uint64_t native_ufs_verified_blocks = 0;

// Read the hash table of a header-only policy from the root image object "<window>.vroot" into `table`.
// The bytes are untrusted here; vr_open checks them against the digest in the signed header.
static bool readPolicyTable (const char *window, uint8_t *table, uint64_t tableBytes)
{
  char name[32];
  if (snprintf (name, sizeof (name), "%s.vroot", window) >= static_cast<int> (sizeof (name))) return false;
  const RootWindow *object = nullptr;
  for (unsigned i = 0; i < gRootObjects; ++i)
    if (!strcmp (gRootObject[i].name, name)) object = &gRootObject[i];
  if (!object || object->size != tableBytes) return false;
  uint64_t lba = (gRootObjectBase + object->offset) / 4096, done = 0;
  while (done < tableBytes) {
    uint64_t left = tableBytes - done;
    uint32_t blocks = static_cast<uint32_t> (left >= kDataMax ? kDataMax / 4096 : (left + 4095) / 4096);
    if (hostRead4k (0, lba, blocks, gScratch) != kIOReturnSuccess) return false;
    uint64_t take = left < blocks * 4096ULL ? left : blocks * 4096ULL;
    memcpy (table + done, gScratch, take);
    done += take;
    lba += blocks;
  }
  return true;
}
volatile uint32_t native_ufs_integrity_failures = 0;

bool NativeUfsBlock::configureVerification ()
{
  rootStage ("policy selection");
  gRootDiagnostic.windowBytes = bytes;
  gRootDiagnostic.policyCount = verified_root_policy_count;
  gRootDiagnostic.verify = 0xffffffff;
  // Select the one policy whose signed image size equals this window; two matches are refused.
  const uint8_t *manifest = nullptr;
  uint64_t manifestBytes = 0;
  if (!verified_root_policy_count || verified_root_policy_count > 16) {
    rootStage ("policy count invalid");
    return false;
  }
  for (uint64_t index = 0; index < verified_root_policy_count; ++index) {
    const NativeVerifiedBlockPolicy &policy = verified_root_policies[index];
    if (!policy.manifest || policy.manifestBytes < VR_HEADER_BYTES + VR_SIGNATURE_BYTES) {
      rootStage ("policy envelope invalid");
      return false;
    }
    uint64_t imageBytes = 0;
    for (unsigned i = 0; i < 8; ++i) {
      imageBytes |= static_cast<uint64_t> (policy.manifest[24 + i]) << (8 * i);
    }
    if (imageBytes != bytes) {
      continue;
    }
    if (manifest) {
      rootStage ("duplicate capacity-matching policy");
      return false;
    }
    manifest = policy.manifest;
    manifestBytes = policy.manifestBytes;
  }
  if (!manifest) {
    rootStage ("no capacity-matching policy");
    return false;
  }
  // A header-only policy carries its hash table in the root image instead of the boot image.
  const bool headerOnly = manifestBytes == VR_HEADER_BYTES + VR_SIGNATURE_BYTES;
  uint64_t hashBytes = 0;
  if (headerOnly) {
    uint64_t count = 0;
    for (unsigned i = 0; i < 8; ++i) count |= static_cast<uint64_t> (manifest[32 + i]) << (8 * i);
    if (!count || count > (UINT64_MAX - manifestBytes) / 32) {
      rootStage ("policy header block count");
      return false;
    }
    hashBytes = count * 32;
    manifestBytes += hashBytes;
  }
  rootStage ("policy storage");
  vm_size_t tableBytes = round_page (static_cast<vm_size_t> (manifestBytes));
  if (tableBytes < manifestBytes || tableBytes > UINT64_MAX - 4096) {
    rootStage ("policy size overflow");
    return false;
  }
  verifiedStorageBytes = tableBytes + 4096;
  rootStage ("policy allocation");
  if (kmem_alloc (kernel_map, &verifiedStorage, verifiedStorageBytes,
                  static_cast<kma_flags_t> (KMA_KOBJECT | KMA_DATA), VM_KERN_MEMORY_SECURITY) != KERN_SUCCESS) {
    return false;
  }
  if (headerOnly) {
    memcpy (reinterpret_cast<void *> (verifiedStorage), manifest, VR_HEADER_BYTES + VR_SIGNATURE_BYTES);
    rootStage ("policy table object read");
    if (!readPolicyTable (label, reinterpret_cast<uint8_t *> (verifiedStorage) + VR_HEADER_BYTES + VR_SIGNATURE_BYTES,
                          hashBytes)) {
      return false;
    }
  } else {
    memcpy (reinterpret_cast<void *> (verifiedStorage), manifest, manifestBytes);
  }
  uint8_t *key = reinterpret_cast<uint8_t *> (verifiedStorage + tableBytes);
  memcpy (key, verified_root_key, VR_KEY_BYTES);
  rootStage ("policy read-only protection");
  if (mach_vm_protect (kernel_map, verifiedStorage, verifiedStorageBytes,
                       TRUE, VM_PROT_READ) != KERN_SUCCESS) {
    return false;
  }
  rootStage ("owner signature and hash table");
  int status = vr_open (reinterpret_cast<const uint8_t *> (verifiedStorage), manifestBytes, key, 1,
                        &vr_xnu_crypto, &verified);
  gRootDiagnostic.verify = static_cast<uint32_t> (status);
  return status == VR_OK && verified.image_bytes == bytes;
}

bool NativeUfsBlock::authenticatesVolume (const char *uuid, uint8_t *manifestDigest) const
{
  if (!uuid || !online || !verifiedStorage || !verified.hashes) {
    return false;
  }
  static const char hex[] = "0123456789ABCDEF";
  char expected[37];
  unsigned at = 0;
  for (unsigned i = 0; i < 16; ++i) {
    if (i == 4 || i == 6 || i == 8 || i == 10) {
      expected[at++] = '-';
    }
    expected[at++] = hex[verified.volume_uuid[i] >> 4];
    expected[at++] = hex[verified.volume_uuid[i] & 15];
  }
  expected[at] = 0;
  if (strcmp (uuid, expected)) {
    return false;
  }
  if (manifestDigest) {
    // Hash only the authenticated envelope, excluding allocation padding and the key.
    const uint64_t envelope = VR_HEADER_BYTES + VR_SIGNATURE_BYTES + verified.block_count * 32;
    SHA384_CTX context;
    SHA384_Init (&context);
    SHA384_Update (&context, reinterpret_cast<const void *> (verifiedStorage), envelope);
    SHA384_Final (manifestDigest, &context);
  }
  return true;
}

bool NativeUfsBlock::signedVolumeUuid (char out[37]) const
{
  if (!verifiedStorage || !verified.hashes) {
    return false;
  }
  static const char hex[] = "0123456789ABCDEF";
  unsigned at = 0;
  for (unsigned i = 0; i < 16; ++i) {
    if (i == 4 || i == 6 || i == 8 || i == 10) {
      out[at++] = '-';
    }
    out[at++] = hex[verified.volume_uuid[i] >> 4];
    out[at++] = hex[verified.volume_uuid[i] & 15];
  }
  out[at] = 0;
  return true;
}

// Called from the root authorization query in NativeVirtioBlock: -1 when `provider` is not a
// UFS window, otherwise 1 if its signed volume UUID equals `uuid`, else 0.
extern "C" int native_ufs_block_authenticates (IOService *provider, const char *uuid, uint8_t *digest)
{
  NativeUfsBlock *block = OSDynamicCast (NativeUfsBlock, provider);
  if (!block) {
    return -1;
  }
  return block->authenticatesVolume (uuid, digest) ? 1 : 0;
}
#endif

// ---- native-ufs-async=N: the read workers (UniXNU-piano, 2026-11-14) --------------------------------------------------------------
// doAsyncReadWrite queues a window read here and returns; a worker serves it (NativeUfsBlock::serveRead, the same code the caller's
// thread runs without the switch) and calls its completion, as a controller's interrupt path would. The requests come from a fixed
// pool, so queueing never allocates; with the pool empty the read runs in the caller's thread as before. FIFO; reads only.
struct UfsReadRequest {
  UfsReadRequest *next;
  NativeUfsBlock *device;
  IOMemoryDescriptor *buffer;
  UInt64 block, count;
  IOStorageCompletion completion;
  uint64_t requestStart, queued;
};
static constexpr unsigned kReadRequests = 256;
static UfsReadRequest *gReadPool = nullptr, *gReadFree = nullptr, *gReadHead = nullptr, *gReadTail = nullptr;
static IOLock *gReadLock = nullptr;
extern "C" volatile uint64_t native_ufs_async_queued = 0, native_ufs_async_inline = 0;

static void readWorker (void *, wait_result_t)
{
  for (;;) {
    IOLockLock (gReadLock);
    while (!gReadHead) IOLockSleep (gReadLock, &gReadHead, THREAD_UNINT);
    UfsReadRequest *request = gReadHead;
    gReadHead = request->next;
    if (!gReadHead) gReadTail = nullptr;
    IOLockUnlock (gReadLock);
    hostPerfSpan (kUfsPerfQueue, request->queued, 0);
    request->device->serveRead (request->buffer, request->block, request->count, request->completion, request->requestStart);
    request->buffer->release ();
    request->device->release ();
    IOLockLock (gReadLock);
    request->next = gReadFree;
    gReadFree = request;
    IOLockUnlock (gReadLock);
  }
}

// Called once from NativeUfs::start, before any window exists. Returns the number of workers running (0: the switch stays off).
static unsigned readWorkersStart (unsigned wanted)
{
  if (!wanted) return 0;
  gReadLock = IOLockAlloc ();
  gReadPool = static_cast<UfsReadRequest *> (IOMalloc (sizeof (UfsReadRequest) * kReadRequests));
  if (!gReadLock || !gReadPool) return 0;
  bzero (gReadPool, sizeof (UfsReadRequest) * kReadRequests);
  for (unsigned i = 0; i < kReadRequests; ++i) {
    gReadPool[i].next = gReadFree;
    gReadFree = &gReadPool[i];
  }
  for (unsigned i = 0; i < wanted && i < kReadWorkersMax; ++i) {
    thread_t thread = nullptr;
    if (kernel_thread_start (readWorker, nullptr, &thread) != KERN_SUCCESS) break;
    thread_set_thread_name (thread, "NativeUfs.read");
    gReadThread[i] = thread;        // kept (never deallocated): hostIsReadWorker compares against it
    gReadThreads = i + 1;
  }
  return gReadThreads;
}

// Queue a window read; false when no worker or no free request (the caller then serves it itself).
static bool readQueue (NativeUfsBlock *device, IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                       const IOStorageCompletion &completion, uint64_t requestStart)
{
  if (!gReadThreads || gHostPanic) return false;
  IOLockLock (gReadLock);
  UfsReadRequest *request = gReadFree;
  if (request) gReadFree = request->next;
  IOLockUnlock (gReadLock);
  if (!request) {
    __atomic_fetch_add (&native_ufs_async_inline, 1, __ATOMIC_RELAXED);
    return false;
  }
  buffer->retain ();
  device->retain ();
  *request = { nullptr, device, buffer, block, count, completion, requestStart, hostPerfNow () };
  IOLockLock (gReadLock);
  if (gReadTail) gReadTail->next = request; else gReadHead = request;
  gReadTail = request;
  IOLockWakeup (gReadLock, &gReadHead, true);
  IOLockUnlock (gReadLock);
  __atomic_fetch_add (&native_ufs_async_queued, 1, __ATOMIC_RELAXED);
  return true;
}

// One bounce of the window: today's kDataMax from IOMalloc, or with native-ufs-bounce one physically contiguous, DMA-reachable buffer
// of gBounceBytes (hostRead4k then reads it with one zero-copy command); a refusal falls back to kDataMax.
bool NativeUfsBlock::allocBounce (unsigned k)
{
  if (gBounceBytes > kDataMax) {
    IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithOptions (
      kernel_task, static_cast<IOOptionBits> (kIODirectionInOut) | static_cast<IOOptionBits> (kIOMemoryPhysicallyContiguous) |
      static_cast<IOOptionBits> (kIOMemoryMapperNone), gBounceBytes, 4096);
    if (md) {
      uint8_t *va = static_cast<uint8_t *> (md->getBytesNoCopy ());
      IOByteCount contiguous = 0;
      const uint64_t pa = md->getPhysicalSegment (0, &contiguous, kIOMemoryMapperNone);
      if (va && pa && !(pa & 4095) && !(reinterpret_cast<uintptr_t> (va) & 4095) && contiguous >= gBounceBytes &&
          hostDmaAddress (va) == pa && hostDmaAddress (va + gBounceBytes - 4096) == pa + gBounceBytes - 4096) {
        bounces[k] = va;
        bounceBytes[k] = gBounceBytes;
        bounceMd[k] = md;
        return true;
      }
      md->release ();
    }
  }
  bounces[k] = static_cast<uint8_t *> (IOMalloc (kDataMax));
  bounceBytes[k] = kDataMax;
  return bounces[k] != nullptr;
}

bool NativeUfsBlock::start (IOService *provider)
{
  if (!bounceFree || !windowLock || !IOBlockStorageDevice::start (provider)) {
    return false;
  }
  online = true;
  if (product[0] && !pianodisk::publish (this, product, "1.0")) product[0] = 0;   // internal, UFS, solid state (PianoDiskIdentity.h)
  // native-ufs-maxio=KiB: the read size the layers above may send (IOBlockStorageDriver, the BSD client's DKIOCGETMAXBYTECOUNTREAD that
  // sizes the file systems' clusters); set before registerService, which starts IOBlockStorageDriver. Write keys stay absent.
  if (gMaxIoBytes) {
    setProperty (kIOMaximumByteCountReadKey, gMaxIoBytes, 64);
    setProperty (kIOMaximumBlockCountReadKey, gMaxIoBytes / 512, 64);
  }
  registerService ();
  return true;
}

IOReturn NativeUfsBlock::doAsyncReadWrite (IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                                           IOStorageAttributes *, IOStorageCompletion *completion)
{
  if (!buffer || !completion || !completion->action || !count || block >= bytes / 512 ||
      count > bytes / 512 - block || buffer->getLength () < count * 512) {
    return kIOReturnBadArgument;
  }
  if (!online) {
    return kIOReturnNotReady;
  }
  if (buffer->getDirection () == kIODirectionOut && writable) {
    uint64_t written = 0;
    IOReturn status = writeWindow (buffer, block, count, &written);
    if (status != kIOReturnSuccess) {
      __atomic_fetch_add (&native_ufs_block_failures, 1, __ATOMIC_RELAXED);
      IOLog ("NativeUfs: %s write of %llu sectors at %llu failed: %x\n", label, count, block, status);
    }
    completion->action (completion->target, completion->parameter, status, written);
    return kIOReturnSuccess;
  }
  if (buffer->getDirection () != kIODirectionIn) {
    return kIOReturnNotWritable;
  }
  // native-ufs-perf: the request's size and alignment on the 4 KiB device blocks, and its time from here to its completion.
  const uint64_t requestStart = hostPerfNow ();
  if (requestStart) {
    const uint64_t length = count * 512;
    unsigned bucket = 0;
    while (bucket < kPerfSizeBuckets - 1 && length > (4096ULL << bucket)) ++bucket;
    __atomic_fetch_add (&gPerfSize[bucket], 1, __ATOMIC_RELAXED);
    if (((absolute + block * 512) | length) & 4095) __atomic_fetch_add (&gPerfUnaligned, 1, __ATOMIC_RELAXED);
    perfDepth (gPerfRequests, 1);
  }
  if (readQueue (this, buffer, block, count, *completion, requestStart)) return kIOReturnSuccess;
  serveRead (buffer, block, count, *completion, requestStart);
  return kIOReturnSuccess;
}

void NativeUfsBlock::serveRead (IOMemoryDescriptor *buffer, UInt64 block, UInt64 count, IOStorageCompletion completion,
                                uint64_t requestStart)
{
  struct Operations {
    IOMemoryDescriptor *buffer;
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
    const vr_view *view;
#endif
    bool live = false;
    void lock () {}     // the request's own bounce buffer holds its snapshot
    void unlock () {}
    IOReturn read (uint64_t lba, uint32_t blocks, void *out) {
      uint64_t t0 = timerTicks ();
      IOReturn r = hostRead4k (0, lba, blocks, out, &live);
      __atomic_fetch_add (&native_ufs_read_ticks, timerTicks () - t0, __ATOMIC_RELAXED);
      return r;
    }
    IOReturn verify (uint64_t index, const void *data, size_t length) {
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
      uint64_t t0 = timerTicks ();
      int status = vr_verify_block (view, index, data, length, &vr_xnu_crypto);
      __atomic_fetch_add (&native_ufs_verify_ticks, timerTicks () - t0, __ATOMIC_RELAXED);
      if (status != VR_OK) {
        rootStage ("read block integrity");
        gRootDiagnostic.verify = static_cast<uint32_t> (status);
        __atomic_fetch_add (&native_ufs_integrity_failures, 1, __ATOMIC_RELAXED);
        return kIOReturnNotPrivileged;
      }
      __atomic_fetch_add (&native_ufs_verified_blocks, 1, __ATOMIC_RELAXED);
#if defined(NATIVE_UFS_SOURCE_API) && NATIVE_UFS_SOURCE_API
      boot_progress_poll ();
#else
      if (boot_progress_poll) boot_progress_poll ();
#endif
#else
      (void) index; (void) data; (void) length;
#endif
      return kIOReturnSuccess;
    }
    uint64_t copy (uint64_t offset, const void *data, uint64_t length) {
      const uint64_t copyStart = hostPerfNow ();
      uint64_t copied = buffer->writeBytes (offset, data, length);
      hostPerfSpan (kUfsPerfCopy, copyStart, length);
      if (copied == length) {
        __atomic_fetch_add (&native_ufs_block_reads, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add (&native_ufs_bytes_read, length, __ATOMIC_RELAXED);
      }
      return copied;
    }
  } operations = { buffer
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
    , &verified
#endif
  };
  UfsWindowResult outcome = { kIOReturnSuccess, 0 };
  bool held = false;
  if (gDirectReadMode == UfsDirectReadMode::Off || !readDirect (buffer, block, count, &outcome, &held)) {
    const unsigned bounceIndex = takeBounce ();
    if (bounceIndex == kBounces) outcome.status = kIOReturnNotReady;
    else {
      outcome = ufsReadWindow (operations, absolute, bytes, block, count, bounces[bounceIndex], bounceBytes[bounceIndex], outcome.done);
      giveBounce (bounceIndex, operations.live);
    }
  }
  IOReturn result = outcome.status;
  uint64_t done = outcome.done;
  if (held) {
    // A direct command timed out or met a fatal status: the controller may still write these pages. The request is never completed
    // and its descriptor stays retained and prepared, so the client cannot drop the pages under that DMA (review N2, 2026-11-14).
    buffer->retain ();
    __atomic_fetch_add (&native_ufs_block_failures, 1, __ATOMIC_RELAXED);
    gRootDiagnostic.result = static_cast<uint32_t> (result);
    IOLog ("NativeUfs: %s: direct read of %llu sectors at %llu held: the transport is quarantined with its command possibly live; "
           "the request is never completed (its pages stay the controller's)\n", label, count, block);
    if (requestStart) perfDepth (gPerfRequests, -1);
    rootDiagnosticFailure ("root window read failed (direct, held)");
    return;
  }
  if (result != kIOReturnSuccess) {
    __atomic_fetch_add (&native_ufs_block_failures, 1, __ATOMIC_RELAXED);
    gRootDiagnostic.result = static_cast<uint32_t> (result);
    rootDiagnosticFailure ("root window read failed");
  }
  if (requestStart) {
    hostPerfSpan (kUfsPerfRequest, requestStart, done);
    perfDepth (gPerfRequests, -1);
  }
  completion.action (completion.target, completion.parameter, result, done);
}

// The IOKit and cache operations for the shared direct-read loop.
bool NativeUfsBlock::readDirect (IOMemoryDescriptor *buffer, UInt64 block, UInt64 count, UfsWindowResult *outcome, bool *held)
{
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
  (void) buffer; (void) block; (void) count; (void) outcome; (void) held;
  return false;
#else
  struct Operations {
    IOMemoryDescriptor *buffer;
    bool prepare () { return buffer->prepare (kIODirectionIn) == kIOReturnSuccess; }
    void complete () { buffer->complete (kIODirectionIn); }
    void flush (const UfsPrd *prd, unsigned prds) { hostFlushPhys (prd, prds); }
    IOReturn read (uint64_t lba, uint32_t blocks, const UfsPrd *prd, unsigned prds, bool *live, bool *issued) {
      const uint64_t t0 = timerTicks ();
      const IOReturn status = hostReadPrd (0, lba, blocks, prd, prds, live, issued);
      __atomic_fetch_add (&native_ufs_read_ticks, timerTicks () - t0, __ATOMIC_RELAXED);
      return status;
    }
    void account (uint64_t piece) {
      __atomic_fetch_add (&native_ufs_block_reads, 1, __ATOMIC_RELAXED);
      __atomic_fetch_add (&native_ufs_bytes_read, piece, __ATOMIC_RELAXED);
    }
  } operations = { buffer };
  DescriptorSegments segments = { buffer, 0 };
  const uint64_t directStart = hostPerfNow ();
  const bool handled = ufsReadDirect (operations, segments, gDirectReadMode, absolute, bytes, block, count, gDmaLimit, *outcome, *held);
  if (handled || outcome->done) hostPerfSpan (kUfsPerfDirect, directStart, outcome->done);
  return handled;
#endif
}

// Development build: 512-byte sectors written onto 4 KiB UFS blocks; partial blocks at the edges are read first.
IOReturn NativeUfsBlock::writeWindow (IOMemoryDescriptor *buffer, UInt64 block, UInt64 count, uint64_t *done)
{
  *done = 0;
  const unsigned bounceIndex = takeBounce ();
  if (bounceIndex == kBounces) return kIOReturnNotReady;
  uint8_t *bounce = bounces[bounceIndex];   // every bounce has at least kDataMax; writes use that much, as before
  const uint64_t start = absolute + block * 512;
  uint64_t remaining = count * 512;
  IOReturn status = kIOReturnSuccess;
  bool live = false;
  while (remaining) {
    const uint64_t pos = start + *done, lba = pos / 4096, skip = pos % 4096;
    uint64_t blocks = (skip + remaining + 4095) / 4096;
    if (blocks > kDataMax / 4096) blocks = kDataMax / 4096;
    uint64_t usable = blocks * 4096 - skip;
    if (usable > remaining) usable = remaining;
    if (skip || (skip + usable) % 4096) {
      status = hostRead4k (0, lba, static_cast<uint32_t> (blocks), bounce, &live);
      if (status != kIOReturnSuccess) break;
    }
    if (buffer->readBytes (*done, bounce + skip, usable) != usable) { status = kIOReturnIOError; break; }
    status = hostWrite4k (0, lba, static_cast<uint32_t> (blocks), bounce, false, &live);
    if (status != kIOReturnSuccess) break;
    *done += usable;
    remaining -= usable;
  }
  giveBounce (bounceIndex, live);
  return status;
}

void NativeUfsBlock::free ()
{
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
  if (verifiedStorage) {
    kmem_free (kernel_map, verifiedStorage, verifiedStorageBytes);
    verifiedStorage = 0;
  }
#endif
  for (unsigned k = 0; k < kBounces; ++k) {
    if (bounceQuarantined & (1U << k)) continue;  // the controller may still own this allocation
    if (bounceMd[k]) bounceMd[k]->release ();
    else if (bounces[k]) IOFree (bounces[k], kDataMax);
    bounceMd[k] = nullptr;
    bounces[k] = nullptr;
    bounceBytes[k] = 0;
  }
  bounceFree = 0;
  if (windowLock) {
    IOLockFree (windowLock);
    windowLock = nullptr;
  }
  IOBlockStorageDevice::free ();
}

// Ordered publication of the root windows. The original owner-trust code resolves the SystemOS
// volume by UUID immediately after the root is mounted, so SystemOS must already have published its
// volume media by then; the OS window (whose volume is the root being waited for) goes last.
static NativeUfsBlock *gPendingDevice[4];
static unsigned gPending;
static bool gPendingAttached[4];
static char gPendingUuid[4][37];
static UfsRootPlan gPublicationPlan;
static NativeUfs *gPendingProvider;

static bool mediaWithUuidExists (const char *uuid, NativeUfsBlock *window)
{
  OSDictionary *matching = IOService::serviceMatching ("IOMedia");
  OSDictionary *properties = OSDictionary::withCapacity (1);
  OSString *wanted = OSString::withCString (uuid);
  bool found = false;
  if (matching && properties && wanted && properties->setObject ("UUID", wanted) &&
      matching->setObject ("IOPropertyMatch", properties)) {
    OSIterator *iterator = IOService::getMatchingServices (matching);
    if (iterator) {
      for (unsigned matches = 0; matches < 64 && !found; ++matches) {
        IORegistryEntry *media = OSDynamicCast (IORegistryEntry, iterator->getNextObject ());
        if (!media) break;
        IORegistryIterator *parents = IORegistryIterator::iterateOver (
          media, gIOServicePlane, kIORegistryIterateRecursively | kIORegistryIterateParents);
        if (parents) {
          found = ufsMediaHasAncestor (*parents, window);
          parents->release ();
        }
      }
      iterator->release ();
    }
  }
  OSSafeReleaseNULL (wanted);
  OSSafeReleaseNULL (properties);
  OSSafeReleaseNULL (matching);
  return found;
}

// What sits below the window in the service plane, matched or not (getMatchingServices lists only services whose matching has
// finished, so media held up in matching would not show): each entry's class, BSD name, busy count and whether its matching is done.
static void captureMissingMedia (const char *uuid, IOService *window)
{
  int used = snprintf (gRootMediaText, sizeof (gRootMediaText), "Waiting for signed UUID %s\n", uuid);
  IORegistryIterator *children = window ? IORegistryIterator::iterateOver (window, gIOServicePlane, kIORegistryIterateRecursively) : nullptr;
  unsigned count = 0;
  while (children && used >= 0 && used < int (sizeof (gRootMediaText)) - 160 && count++ < 8) {
    IOService *entry = OSDynamicCast (IOService, children->getNextObject ());
    if (!entry) break;
    OSString *id = OSDynamicCast (OSString, entry->getProperty ("UUID"));
    OSString *bsd = OSDynamicCast (OSString, entry->getProperty (kIOBSDNameKey));
    used += snprintf (gRootMediaText + used, sizeof (gRootMediaText) - static_cast<size_t> (used), "%.32s %.12s busy=%u matched=%u uuid=%.36s\n",
                      entry->getMetaClass ()->getClassName (), bsd ? bsd->getCStringNoCopy () : "-", entry->getBusyState (),
                      entry->isInactive () ? 2u : (entry->getState () & kIOServiceMatchedState) ? 1u : 0u,
                      id ? id->getCStringNoCopy () : "-");
  }
  OSSafeReleaseNULL (children);
}

// Used only for objects that were never started/published. Started objects
// retain their owner references even on a later failure; clients can have I/O.
static void discardPendingWindow (unsigned index)
{
  NativeUfsBlock *device = gPendingDevice[index];
  if (!device) return;
  if (gPendingAttached[index]) device->detach (gPendingProvider);
  gPendingAttached[index] = false;
  gPendingDevice[index] = nullptr;
  device->release ();
}

static void publishThread (void *, wait_result_t)
{
  // UniXNU-piano (2026-11-11): publish no window before IOResources has matched IOBSD. Otherwise AppleAPFSContainer::start can run on
  // a window first: it takes APFS's module lock and waits for that matching, which itself waits in com_apple_filesystems_apfs::start
  // for the lock (the same deadlock NativeRamBlock's publishWhenBSDMatched avoids). Seen on the tablet as "!BSD", both windows busy
  // for 30 s and no root, whenever the windows came up before IOBSD (a slower display start or an accelerator shifted the timing).
  // The same match as IOKitBSDInit's "!BSD" wait: IOResources once its matching for the IOBSD resource has finished.
  if (OSDictionary *matching = IOService::serviceMatching ("IOResources")) {
    if (const OSSymbol *bsd = OSSymbol::withCString (kIOBSDKey)) { matching->setObject ("IOResourceMatched", bsd); bsd->release (); }
    rootStage ("waiting for IOBSD");
    if (IOService *resources = IOService::waitForMatchingService (matching, 60ULL * kSecondScale)) resources->release ();
    else IOLog ("NativeUfs: IOBSD not matched after 60 s; publishing anyway\n");
    matching->release ();
  }
  struct Operations {
    bool start (unsigned index) {
      NativeUfsBlock *device = gPendingDevice[index];
      rootStage ("root window service start");
      gRootDiagnostic.publicationPhase = static_cast<unsigned> (UfsRootPhase::Start);
      gRootDiagnostic.publicationWindow = index;
      if (!device->start (gPendingProvider)) return false;
      native_ufs_blocks_published = native_ufs_blocks_published + 1;
      IOLog ("NativeUfs: published %s\n", device->windowLabel ());
      return true;
    }
    bool wait (unsigned index) {
      NativeUfsBlock *device = gPendingDevice[index];
      const char *uuid = gPendingUuid[index];
      rootStage ("media publication");
      gRootDiagnostic.publicationPhase = static_cast<unsigned> (UfsRootPhase::Media);
      gRootDiagnostic.publicationWindow = index;
      bool ready = false;
#if defined(NATIVE_UFS_UNVERIFIED_ROOT) && NATIVE_UFS_UNVERIFIED_ROOT && !(defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK)
      if (!uuid[0]) {
        unsigned tick = 0;
        for (; tick < 300 && (tick < 5 || device->getBusyState ()); ++tick) IOSleep (100);
        IOLog ("NativeUfs: %s matched after %u ms (busy %u, unverified)\n", device->windowLabel (), tick * 100, device->getBusyState ());
        return true;
      }
#endif
      // Diagnostic mode affects reporting only, never the dependency gate.
      for (unsigned tick = 0; tick <= 300; ++tick) {
        ready = mediaWithUuidExists (uuid, device);
        if (ready || tick == 300) break;
        if (tick && tick % 50 == 0) {
          // Every 5 s: what the IOKit side has published so far, and whether the window's own matching is still busy.
          captureMissingMedia (uuid, device);
          IOLog ("NativeUfs: %s volume %s still missing after %u s, window busy %u\n%s", device->windowLabel (), uuid,
                 tick / 10, device->getBusyState (), gRootMediaText);
        }
        IOSleep (100);
      }
      IOLog ("NativeUfs: %s volume %s %s\n", device->windowLabel (), uuid, ready ? "ready" : "not ready");
      if (!ready) {
        captureMissingMedia (uuid, device);
        IOLog ("NativeUfs: media at timeout, window busy %u\n%s", device->getBusyState (), gRootMediaText);
      }
      return ready;
    }
    void discard (unsigned index) { discardPendingWindow (index); }
  } operations;
  UfsRootPublicationResult result = ufsPublishRootWindows (operations, gPublicationPlan);
  if (result.phase != UfsRootPhase::Complete) {
    gRootDiagnostic.result = static_cast<uint32_t> (result.phase == UfsRootPhase::Start ? kIOReturnIOError : kIOReturnTimeout);
    const char *reason = result.phase == UfsRootPhase::Start ? "root window service start failed" :
      (!strcmp (gPendingDevice[result.index]->windowLabel (), "SystemOS") ?
       "SystemOS signed volume not found" : "signed root window volume not found");
    IOLog ("NativeUfs: root publisher stopped at window %u; published=%u\n", result.index, result.published);
    // Start failures have already released their unpublished object; do not
    // dereference it here. The media-failure object is deliberately retained.
    rootDiagnosticFailure (reason);
  }
  gPendingProvider->release ();  // Balanced with successful thread dispatch.
}

static void publishSharedThread (void *argument, wait_result_t)
{
  auto *owner = static_cast<NativeUfs *> (argument);
  if (OSDictionary *matching = IOService::serviceMatching ("IOResources")) {
    if (const OSSymbol *bsd = OSSymbol::withCString (kIOBSDKey)) { matching->setObject ("IOResourceMatched", bsd); bsd->release (); }
    if (IOService *resources = IOService::waitForMatchingService (matching, 60ULL * kSecondScale)) resources->release ();
    matching->release ();
  }
  NativeUfsSharedBlock *device = OSTypeAlloc (NativeUfsSharedBlock);
  const bool attached = gStoreGeometryValid && !owner->isInactive () && native_ufs_store_gpt_check () == 0 &&
                        device && device->init (static_cast<OSDictionary *> (nullptr)) && device->attach (owner);
  if (attached && device->start (owner)) {
    IOLog ("NativeUfs: published shared_data at LBA %llu, %llu blocks (4 KiB)\n", gSharedWindow.first, gSharedWindow.blocks);
  } else {
    if (attached) device->detach (owner);
    gSharedOpen = false;
    IOLog ("NativeUfs: shared_data service could not be published\n");
  }
  OSSafeReleaseNULL (device);
  owner->release ();
}

// Memory snapshot (native-ufs-probe=13): root mode as usual, then, after a delay, the kernel's own
// page counters on the panic screen. Observation only.
extern "C" {
extern unsigned int vm_page_free_count, vm_page_active_count, vm_page_inactive_count,
  vm_page_wire_count, vm_page_speculative_count, vm_page_purgeable_count;
extern uint32_t vm_page_pages;
extern unsigned int memorystatus_available_pages;
extern int nprocs;
}

// native-ufs-iolog=S (UniXNU-piano, 2026-11-14, the boot-time question): for S seconds after NativeUfs starts, one line a second with
// the reads and MiB handed up in that second, so a boot log tells an I/O-bound stretch (launchd's 40 s before its first line) from
// a CPU-bound one. Off by default; nothing else changes.
// native-ufs-perf=1: two lines after each iolog second with reads in it (UniXNU-piano, 2026-11-14). Times in microseconds.
//   perf N s: req R (K KiB) avg A us max M us, queue Q us, copy C us/MiB; qd D max X busy B%; sizes s4K/8K/16K/32K/64K/128K/256K/512K/
//             1M/more, unaligned U, bounce waits W
//   perf N s: cmd Z zc + S slot (K KiB) avg A us; dev avg D us max M us, F MB/s busy; clean C inval I slotcopy P us/MiB; take T us;
//             qd D max X busy B%
// req: window reads handed to NativeUfs (from doAsyncReadWrite to the completion; queue: waiting for a read worker); cmd: the UFS
// READ(10) commands (zc straight into the bounce, slot through the slot's 128 KiB data area); dev: doorbell to completion seen;
// qd/busy: the time-weighted number in flight and the share of the second with at least one.
static uint64_t perfMicros (uint64_t ticks)
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds (ticks, &ns);
  return ns / 1000;
}
static UfsPerfSum perfTake (unsigned kind)
{
  UfsPerfSum &sum = gPerfSum[kind];
  UfsPerfSum out;
  out.count = __atomic_exchange_n (&sum.count, 0, __ATOMIC_RELAXED);
  out.ticks = __atomic_exchange_n (&sum.ticks, 0, __ATOMIC_RELAXED);
  out.bytes = __atomic_exchange_n (&sum.bytes, 0, __ATOMIC_RELAXED);
  out.maxTicks = __atomic_exchange_n (&sum.maxTicks, 0, __ATOMIC_RELAXED);
  return out;
}
static UfsPerfDepth perfDepthTake (UfsPerfDepth &depth, uint64_t now)
{
  IOSimpleLockLock (gPerfLock);
  if (depth.last && now > depth.last) {
    depth.area += (now - depth.last) * depth.now;
    if (depth.now) depth.busy += now - depth.last;
  }
  depth.last = now;
  UfsPerfDepth out = depth;
  depth.area = depth.busy = 0;
  depth.max = depth.now;
  IOSimpleLockUnlock (gPerfLock);
  return out;
}
static uint64_t perfAvg (const UfsPerfSum &sum) { return sum.count ? perfMicros (sum.ticks) / sum.count : 0; }
static uint64_t perfPerMiB (const UfsPerfSum &sum) { return sum.bytes ? perfMicros (sum.ticks) * 1048576 / sum.bytes : 0; }

// The kernel's native 4K code-signing counters (k27, XNU_NATIVE_CS_HASH_CACHE, bsd/kern/ubc_subr.c): on 4 KiB pages a signature with
// 16 KiB hash pages is authenticated when it is added (ubc_cs_blob_add -> cs_native4k_prepare): the whole signed range is read with
// vn_rdwr 16 KiB at a time, each 16 KiB block hashed against the signature and its four 4 KiB pages hashed again for the fault-time
// table. full_blocks counts those 16 KiB blocks, ready_blobs the signatures done, page_checks the 4 KiB fault validations against the
// table. Read only, for the third perf line: whether the root windows' bytes in a second are a signature's pre-hash.
extern "C" {
extern unsigned long cs_native4k_full_blocks, cs_native4k_page_checks, cs_native4k_ready_blobs, cs_validate_page_bad_hash;
}
static unsigned long gCsSeen[4];
static void perfCsTake (unsigned long out[4])
{
  const unsigned long now[4] = { __atomic_load_n (&cs_native4k_full_blocks, __ATOMIC_RELAXED),
                                 __atomic_load_n (&cs_native4k_ready_blobs, __ATOMIC_RELAXED),
                                 __atomic_load_n (&cs_native4k_page_checks, __ATOMIC_RELAXED),
                                 __atomic_load_n (&cs_validate_page_bad_hash, __ATOMIC_RELAXED) };
  for (unsigned i = 0; i < 4; ++i) {
    out[i] = now[i] - gCsSeen[i];
    gCsSeen[i] = now[i];
  }
}

static void perfLines (unsigned second, uint64_t windowTicks, bool print)
{
  if (!gPerf || !gPerfLock || !windowTicks) return;
  const uint64_t now = mach_absolute_time ();
  unsigned long cs[4];
  perfCsTake (cs);
  const UfsPerfSum req = perfTake (kUfsPerfRequest), queue = perfTake (kUfsPerfQueue), copy = perfTake (kUfsPerfCopy),
                   bounce = perfTake (kUfsPerfBounceWait), take = perfTake (kUfsPerfTake), clean = perfTake (kUfsPerfClean),
                   dev = perfTake (kUfsPerfDevice), inval = perfTake (kUfsPerfInval), slotCopy = perfTake (kUfsPerfSlotCopy),
                   cmdSlot = perfTake (kUfsPerfCommand), cmdZc = perfTake (kUfsPerfCommandZc),
                   cmdDirect = perfTake (kUfsPerfCommandDirect), direct = perfTake (kUfsPerfDirect), flush = perfTake (kUfsPerfFlush);
  uint64_t size[kPerfSizeBuckets];
  for (unsigned i = 0; i < kPerfSizeBuckets; ++i) size[i] = __atomic_exchange_n (&gPerfSize[i], 0, __ATOMIC_RELAXED);
  const uint64_t unaligned = __atomic_exchange_n (&gPerfUnaligned, 0, __ATOMIC_RELAXED);
  const UfsPerfDepth rq = perfDepthTake (gPerfRequests, now), cq = perfDepthTake (gPerfCommands, now);
  const uint64_t rqx10 = rq.area * 10 / windowTicks, cqx10 = cq.area * 10 / windowTicks;
  const uint64_t busyUs = perfMicros (cq.busy);
  const uint64_t cmds = cmdSlot.count + cmdZc.count + cmdDirect.count, cmdBytes = cmdSlot.bytes + cmdZc.bytes + cmdDirect.bytes;
  const uint64_t cmdAvg = cmds ? perfMicros (cmdSlot.ticks + cmdZc.ticks + cmdDirect.ticks) / cmds : 0;
  if (!print) return;
  IOLog ("NativeUfs: perf %u s: req %llu (%llu KiB) avg %llu us max %llu us, queue %llu us, copy %llu us/MiB; qd %llu.%llu max %u busy "
         "%llu%%; sizes %llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu, unaligned %llu, bounce waits %llu, direct %llu\n",
         second, req.count, req.bytes >> 10, perfAvg (req), perfMicros (req.maxTicks), perfAvg (queue), perfPerMiB (copy),
         rqx10 / 10, rqx10 % 10, rq.max, rq.busy * 100 / windowTicks, size[0], size[1], size[2], size[3], size[4], size[5], size[6],
         size[7], size[8], size[9], unaligned, bounce.count, direct.count);
  IOLog ("NativeUfs: perf %u s: cmd %llu zc + %llu slot + %llu direct (%llu KiB) avg %llu us; dev avg %llu us max %llu us, %llu MB/s "
         "busy; clean %llu inval %llu slotcopy %llu flush %llu us/MiB; take %llu us; qd %llu.%llu max %u busy %llu%%\n",
         second, cmdZc.count, cmdSlot.count, cmdDirect.count, cmdBytes >> 10, cmdAvg, perfAvg (dev), perfMicros (dev.maxTicks),
         busyUs ? dev.bytes / busyUs : 0, perfPerMiB (clean), perfPerMiB (inval), perfPerMiB (slotCopy), perfPerMiB (flush),
         perfAvg (take), cqx10 / 10, cqx10 % 10, cq.max, cq.busy * 100 / windowTicks);
  IOLog ("NativeUfs: perf %u s: cs native4k: %lu 16K blocks (%lu MiB) pre-hashed, %lu signatures ready, %lu 4K page checks, %lu bad hashes\n",
         second, cs[0], cs[0] >> 6, cs[1], cs[2], cs[3]);
}

// UniXNU-piano 2026-11-25: the UFS clock roots as the boot firmware left them (read only; nothing here writes the GCC). CMD_RCGR
// bit 31 ROOT_OFF; CFG_RCGR SRC_SEL [10:8], SRC_DIV [4:0] (divide by (n+1)/2). Sources (Linux gcc-sm8750.c gcc_parent_map_3):
// 0 TCXO 19.2 MHz, 1 GPLL0 600 MHz, 5 GPLL4 806 MHz, 6 GPLL0_EVEN 300 MHz. Linux's OPPs: 100 and 403 MHz (sm8750.dtsi ufs_opp_table).
static void ufsClockLine (void)
{
#if defined(NATIVE_UFS_SM8750) && NATIVE_UFS_SM8750
  OSSharedPtr<IOMemoryMap> gccMap;
  const uintptr_t gcc = mapPhys (GCC_BASE + 0x77000, 0x1000, gccMap);
  if (!gcc) { IOLog ("NativeUfs: ufs-clocks: GCC map failed\n"); return; }
  static const struct { uint32_t cmd; const char *name; } kRoot[] = { { 0x034, "axi" }, { 0x08c, "ice" }, { 0x0a4, "unipro" } };
  static const uint32_t kSourceKHz[8] = { 19200, 600000, 0, 0, 0, 806000, 300000, 0 };
  char text[256]; int n = 0;
  for (const auto &root : kRoot) {
    const uint32_t cmd = read32 (gcc, root.cmd), cfg = read32 (gcc, root.cmd + 4);
    const uint32_t source = (cfg >> 8) & 7, div = cfg & 0x1f, khz = kSourceKHz[source];
    const uint32_t mhz = khz ? static_cast<uint32_t> ((uint64_t (khz) * 2 / (div + 1)) / 1000) : 0;
    n += snprintf (text + n, sizeof (text) - static_cast<size_t> (n), " %s cmd %08x cfg %08x (~%u MHz%s)", root.name, cmd, cfg, mhz,
                   (cmd & 0x80000000U) ? ", root off" : "");
    if (n < 0 || size_t (n) >= sizeof (text)) break;
  }
  IOLog ("NativeUfs: ufs-clocks:%s\n", text);
#endif
}

// Once after the bring-up (no command is in flight then; every boot since 2026-11-25, before only with native-ufs-perf=1): the
// link as the boot firmware left it (UniPro PA attributes through DME_GET), the slots and the DMA reach.
static void perfLinkLine (void)
{
  static const uint16_t kAttr[] = { 0x1568, 0x1560, 0x1561, 0x1583, 0x1580, 0x1581, 0x1571, 0x156a, 0x1569, 0x1584 };
  uint32_t v[sizeof (kAttr) / sizeof (kAttr[0])];
  for (unsigned i = 0; i < sizeof (kAttr) / sizeof (kAttr[0]); ++i)
    if (!native_ufs_dme_get (kAttr[i], 0, &v[i])) v[i] = 0xffffffffU;
  IOLog ("NativeUfs: perf link: tx gear %u lanes %u of %u, rx gear %u lanes %u of %u, pwrmode %02x (rx<<4|tx: 1 fast, 2 slow, 4 fastauto,"
         " 5 slowauto), hs series %u (1 A, 2 B), termination tx %u rx %u; ahit %08x; slots %u, list mode %u, zero copy %d, dma limit %llx\n",
         v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], read32 (gHost.hc, 0x18), native_ufs_slots, native_ufs_list_mode,
         gZeroCopy ? 1 : 0, static_cast<unsigned long long> (gDmaLimit));
}

static void ioLogThread (void *argument, wait_result_t)
{
  unsigned seconds = static_cast<unsigned> (reinterpret_cast<uintptr_t> (argument));
  uint64_t lastReads = native_ufs_block_reads, lastBytes = native_ufs_bytes_read, totalBytes = 0;
  uint64_t lastTick = mach_absolute_time ();
  for (unsigned s = 1; s <= seconds; s++) {
    IOSleep (1000);
    uint64_t reads = native_ufs_block_reads, bytes = native_ufs_bytes_read;
    uint64_t dr = reads - lastReads, db = bytes - lastBytes;
    totalBytes += db;
    if (dr) IOLog ("NativeUfs: iolog %u s: %llu reads, %llu KiB (%llu MiB so far)\n", s, dr, db >> 10, totalBytes >> 20);
    const uint64_t tick = mach_absolute_time ();
    perfLines (s, tick - lastTick, dr != 0);   // a second without reads: its sums are taken and dropped
    lastTick = tick;
    lastReads = reads;
    lastBytes = bytes;
  }
  IOLog ("NativeUfs: iolog ends after %u s: %llu MiB read in it\n", seconds, totalBytes >> 20);
}

static void statsThread (void *argument, wait_result_t)
{
  unsigned delay = static_cast<unsigned> (reinterpret_cast<uintptr_t> (argument));
  IOSleep (delay * 1000);
  panic ("NATIVE_UFS memory snapshot after %u s\n"
         "pages total=%u free=%u active=%u inactive=%u wired=%u spec=%u purgeable=%u\n"
         "available=%u max_mem=%llx procs=%d blocks=%llu\n",
         delay, vm_page_pages, vm_page_free_count, vm_page_active_count, vm_page_inactive_count,
         vm_page_wire_count, vm_page_speculative_count, vm_page_purgeable_count,
         memorystatus_available_pages, max_mem, nprocs, native_ufs_block_reads);
}

// Storage discovery report (native-ufs-probe=12): a separate thread waits for the original
// IOStorageFamily to publish IOMedia for the root windows, then shows what exists on the screen.
// It must not run inside the matching thread that is starting NativeUfs.
static char gMediaReport[3000];

static void mediaReportThread (void *, wait_result_t)
{
  unsigned count = 0;
  for (unsigned tick = 0; tick < 200; tick++) {      // up to 20 s
    OSDictionary *matching = IOService::serviceMatching ("IOMedia");
    OSIterator *iterator = matching ? IOService::getMatchingServices (matching) : nullptr;
    count = 0;
    if (iterator) {
      while (iterator->getNextObject ()) {
        count++;
      }
      iterator->release ();
    }
    if (matching) {
      matching->release ();
    }
    if (count >= 4) {
      break;
    }
    IOSleep (100);
  }
  IOSleep (500);
  int used = snprintf (gMediaReport, sizeof (gMediaReport),
                       "NATIVE_UFS media report: published=%u reads=%llu failures=%llu media=%u\n",
                       native_ufs_blocks_published, native_ufs_block_reads, native_ufs_block_failures, count);
  OSDictionary *matching = IOService::serviceMatching ("IOMedia");
  OSIterator *iterator = matching ? IOService::getMatchingServices (matching) : nullptr;
  while (iterator && used >= 0 && used < int (sizeof (gMediaReport)) - 200) {
    IOService *media = OSDynamicCast (IOService, iterator->getNextObject ());
    if (!media) {
      break;
    }
    OSString *uuid = OSDynamicCast (OSString, media->getProperty ("UUID"));
    OSString *bsd = OSDynamicCast (OSString, media->getProperty (kIOBSDNameKey));
    OSString *content = OSDynamicCast (OSString, media->getProperty ("Content"));
    OSNumber *size = OSDynamicCast (OSNumber, media->getProperty ("Size"));
    used += snprintf (gMediaReport + used, sizeof (gMediaReport) - static_cast<size_t> (used), "%s %s size=%llx uuid=%s\n",
                      bsd ? bsd->getCStringNoCopy () : "-", content ? content->getCStringNoCopy () : "-",
                      size ? size->unsigned64BitValue () : 0ULL, uuid ? uuid->getCStringNoCopy () : "-");
  }
  if (iterator) {
    iterator->release ();
  }
  if (matching) {
    matching->release ();
  }
  panic ("%s", gMediaReport);
}

// ---- System sleep: the power tree (UniXNU-piano, native-ufs-suspend=1; RootPower.h has the sequence) ----------------------------
// native-ufs-suspend=1 joins NativeUfs to the power tree once the root windows are prepared (startRoot), so IOPMrootDomain takes it
// to off before a system sleep and back on after; the Data disk (NativeRamBlock) joins as its power child, so it is held and synced
// before the link goes down and released after the link is back. With suspend off only the terminal shutdown callback touches the transport.
static uint32_t gPowerArg = 0;
// native-ufs-suspend-cancel=1 (2026-11-12, default 0; docs/power.md §3.7): a suspend NativeUfs had to abort for a state the system
// must not sleep in (RootPower.h ufsCancelWanted: the Data store not synced, I/O in flight, the cache not synced, a link that cannot
// enter Hibern8) asks the kernel to cancel the whole sleep (pianopower::cancelSystemSleep; honoured by k27 0064 with
// piano-sleep-cancel=1, else refused and the sleep goes on with UFS up, as before).
static uint32_t gCancelArg = 0;
static uint32_t gCancels = 0, gCancelRefusals = 0;
// native-ufs-suspend-abort-test=N (a test's switch, default 0): suspend N is aborted as "I/O in flight" before anything is held or
// touched (no hold, no drain, no sync, no UIC command), so an unattended run proves the cancel path with the link never in Hibern8.
static uint32_t gAbortTest = 0;
static UfsAtomicField<int, true> gPowerJoin;   // 0 starting, 1 joined, -1 not taking part
static NativeUfs *gPowerOwner = nullptr;
// UEFI's UFS clocks and power domains, read only, for the log: NativeUfs holds none of them and never writes GCC (GccUfs.h).
static OSSharedPtr<IOMemoryMap> gPowerGccMap, gPowerPhyGdscMap;
static uintptr_t gPowerGcc = 0, gPowerPhyGdsc = 0;

static void powerClockLine (const char *when)
{
  if (!gPowerGcc) return;
  const auto r = [] (unsigned offset) { return read32 (gPowerGcc, offset - 0x77000); };
  IOLog ("NativeUfs: %s: UFS clocks and GDSCs as UEFI left them (NativeUfs holds no vote to drop): GDSC %08x, PHY GDSC %08x, AXI %08x, "
         "AHB %08x, UniPro %08x, ICE %08x, TX symbol 0 %08x, RX symbol 0/1 %08x/%08x, PHY aux %08x, aggre AXI %08x\n", when,
         r (GCC_UFS_PHY_GDSCR), gPowerPhyGdsc ? read32 (gPowerPhyGdsc, 0) : 0, r (GCC_UFS_PHY_AXI_ENABLE), r (GCC_UFS_PHY_AHB_ENABLE),
         r (GCC_UFS_PHY_UNIPRO_CORE_ENABLE), r (GCC_UFS_PHY_ICE_CORE_ENABLE), r (GCC_UFS_PHY_TX_SYMBOL0_ENABLE),
         r (GCC_UFS_PHY_RX_SYMBOL0_ENABLE), r (GCC_UFS_PHY_RX_SYMBOL1_ENABLE), r (GCC_UFS_PHY_PHY_AUX_ENABLE),
         r (GCC_AGGRE_UFS_PHY_AXI_ENABLE));
}

void NativeUfs::joinPower (void)
{
#if defined(NATIVE_UFS_SM8750) && NATIVE_UFS_SM8750
  if (gPowerArg) {
    gPowerGcc = mapPhys (GCC_BASE + 0x77000, 0x1000, gPowerGccMap);
    gPowerPhyGdsc = mapPhys (GCC_BASE + GCC_UFS_MEM_PHY_GDSCR, 0x1000, gPowerPhyGdscMap);
  }
  fPowerJoined = true;
  IOReturn r;
  if (gPowerArg) {
    r = pianopower::join (this);
  } else {
    PMinit ();
    auto *root = getPMRootDomain ();
    r = root ? root->addPowerChild (this) : kIOReturnNotReady;
    if (r == kIOReturnSuccess)
      r = registerPowerDriver (this, pianopower::powerStates (), pianopower::kStateCount);
    if (r == kIOReturnSuccess) changePowerStateTo (pianopower::kOn);
  }
  if (r != kIOReturnSuccess) {
    IOLog ("NativeUfs: power: PM registration failed (%#x), shutdown cache flush unavailable\n", r);
    PMstop ();
    fPowerJoined = false;
    gPowerJoin = -1;
    return;
  }
  if (!gPowerArg) {
    // Keep the store's existing sleep parent/veto policy. Only an already registered
    // write-back PM client needs the extra dependency for children-first shutdown.
    if (auto matching = serviceMatching ("NativeRamBlock")) {
      fStorePublished = addMatchingNotification (gIOFirstPublishNotification, matching, orderShutdown, this, nullptr);
      matching->release ();
    }
    if (!fStorePublished) IOLog ("NativeUfs: could not register Data shutdown ordering\n");
    return;
  }
  gPowerOwner = this;
  gPowerJoin = 1;   // publishes gPowerOwner to native_ufs_power_parent
  IOLog ("NativeUfs: power: native-ufs-suspend=1: in the power tree; a system sleep holds and drains the queue, syncs the cache, "
         "turns auto-hibernate off and puts the link into Hibern8; any failure first undoes it and %s\n",
         gCancelArg ? "the kernel is asked to cancel the sleep (native-ufs-suspend-cancel=1)" : "the sleep goes on with UFS up");
  powerClockLine ("power");
#else
  IOLog ("NativeUfs: power: native-ufs-suspend=1 needs the SM8750 link handling; no part in a system sleep\n");
  gPowerJoin = -1;
#endif
}

bool NativeUfs::orderShutdown (void *target, void *, IOService *store, IONotifier *)
{
  auto *self = static_cast<NativeUfs *> (target);
  if (store->getProperty (kIOBlockStorageDeviceWriteCacheStateKey) == kOSBooleanTrue &&
      self->addPowerChild (store) != kIOReturnSuccess)
    IOLog ("NativeUfs: could not order the write-back Data child before UFS shutdown\n");
  return true;
}

#if defined(NATIVE_UFS_SM8750) && NATIVE_UFS_SM8750
static constexpr const char *kBeforeTimedReset = "PianoUfsBeforeTimedReset";
static bool shutdownContextSafe ()
{
  return !panic_active () && !ml_at_interrupt_context () && ml_get_interrupts_enabled () && preemption_enabled ();
}
#endif

IOReturn NativeUfs::callPlatformFunction (const OSSymbol *name, bool wait, void *a, void *b, void *c, void *d)
{
#if defined(NATIVE_UFS_SM8750) && NATIVE_UFS_SM8750
  if (name && name->isEqualTo (kBeforeTimedReset)) {
    hostShutdown (shutdownContextSafe ());
    return kIOReturnSuccess;  // best effort: the timed reset always proceeds
  }
#endif
  return IOService::callPlatformFunction (name, wait, a, b, c, d);
}

void NativeUfs::systemWillShutdown (IOOptionBits message)
{
#if defined(NATIVE_UFS_SM8750) && NATIVE_UFS_SM8750
  if (fPowerJoined && (message == kIOMessageSystemWillRestart || message == kIOMessageSystemWillPowerOff))
    hostShutdown (shutdownContextSafe ());
#endif
  IOService::systemWillShutdown (message);
}

IOReturn NativeUfs::setPowerState (unsigned long state, IOService *)
{
#if defined(NATIVE_UFS_SM8750) && NATIVE_UFS_SM8750
  if (!fPowerJoined || !gPowerArg) return kIOPMAckImplied;
  // PM serializes state changes, but a halt worker can arrive during one.
  __atomic_store_n (&gSleepChanging, true, __ATOMIC_SEQ_CST);
  if (__atomic_load_n (&gShutdownStarted, __ATOMIC_SEQ_CST)) {
    __atomic_store_n (&gSleepChanging, false, __ATOMIC_SEQ_CST);
    return kIOPMAckImplied;
  }
  if (state != pianopower::kOff) {
    fPowerSeenOn = true;   // IOKit's initial change is to on (the root domain supplies it): nothing to undo then
    hostResume ();
    // PianoA830's sleep-set gate (L2 stage 3): out of Hibern8 again, so the CX/MX vote cannot enter the set
    setProperty ("piano-ufs-hibernated", false);
  } else if (!fPowerSeenOn) {
    IOLog ("NativeUfs: power: an off before the first on (not a system sleep): ignored\n");
  } else if (gAbortTest && gPower.state == UfsPower::On && gPower.suspends + 1 == gAbortTest) {
    ++gPower.suspends;
    ++gPower.aborts;
    gPower.abortKind = UfsAbort::InFlight;
    gPower.lastStep = "test";
    gPower.lastWhy = "native-ufs-suspend-abort-test";
    IOLog ("NativeUfs: power: suspend %u ABORTED by native-ufs-suspend-abort-test=%u (as I/O in flight; nothing held or touched)\n",
           gPower.suspends, gAbortTest);
    cancelSleep ();
  } else if (hostSuspend ()) {
    // PianoA830's sleep-set gate (L2 stage 3): the link in Hibern8 with the queue held — CX's parent clock domain is free
    setProperty ("piano-ufs-hibernated", true);
    powerClockLine ("suspended");
  } else if (gPower.state != UfsPower::Failed && ufsCancelWanted (gPower.abortKind)) {
    cancelSleep ();
  }
  __atomic_store_n (&gSleepChanging, false, __ATOMIC_SEQ_CST);
#else
  (void) state;
#endif
  return kIOPMAckImplied;
}

#if defined(NATIVE_UFS_SM8750) && NATIVE_UFS_SM8750
// The abort just made is one a sleep must not happen in (ufsCancelWanted): native-ufs-suspend-cancel=1 asks the kernel to cancel it.
void NativeUfs::cancelSleep (void)
{
  if (!gCancelArg) {
    IOLog ("NativeUfs: power: suspend %u aborted (%s): a sleep that should not happen; native-ufs-suspend-cancel=1 would ask the "
           "kernel to cancel it\n", gPower.suspends, ufsAbortName (gPower.abortKind));
  } else {
    char why[96];
    snprintf (why, sizeof (why), "%s (%s: %s)", ufsAbortName (gPower.abortKind), gPower.lastStep, gPower.lastWhy);
    const IOReturn r = pianopower::cancelSystemSleep ("NativeUfs", why);
    if (r == kIOReturnSuccess) ++gCancels;
    else ++gCancelRefusals;
    IOLog ("NativeUfs: power: suspend %u aborted (%s): asked the kernel to cancel this sleep (native-ufs-suspend-cancel=1): %s "
           "(%u cancelled, %u refused)\n", gPower.suspends, why,
           r == kIOReturnSuccess ? "cancelled, nothing is suspended" : r == kIOReturnUnsupported ?
           "refused (piano-sleep-cancel=0, no piano-sleep, or a kernel before k27 0064): the sleep goes on with UFS up" :
           r == kIOReturnNotReady ? "no system sleep in progress" : "too late", gCancels, gCancelRefusals);
  }
}
#endif

// For NativeRamBlock: the power parent of the Data disk (waits up to 10 s for the root start to decide); nullptr when
// native-ufs-suspend is off or the join failed: the Data disk then takes no part either.
extern "C" IOService *native_ufs_power_parent (void)
{
  for (unsigned i = 0; i < 100 && gPowerJoin == 0; ++i) IOSleep (100);
  return gPowerJoin == 1 ? gPowerOwner : nullptr;
}

// From a power child's off (NativeRamBlock: its store's cache sync failed): the next suspend leaves the link up and says who.
extern "C" void native_ufs_power_veto (const char *who)
{
#if defined(NATIVE_UFS_SM8750) && NATIVE_UFS_SM8750
  __atomic_store_n (&gPowerVeto, who ? who : "a power child", __ATOMIC_RELEASE);
#else
  (void) who;
#endif
}

static unsigned bootArgOccurrences (const char *name)
{
  unsigned count = 0;
  const size_t length = strlen (name);
  const char *arg = PE_boot_args ();
  // PE's boot command line uses spaces and tabs between arguments.
  while (arg && *arg) {
    while (*arg == ' ' || *arg == '\t') ++arg;
    if (!strncmp (arg, name, length) && (!arg[length] || arg[length] == '=' || arg[length] == ' ' || arg[length] == '\t')) ++count;
    while (*arg && *arg != ' ' && *arg != '\t') ++arg;
  }
  return count;
}

bool NativeUfs::start (IOService *provider)
{
  unsigned probe = 0, rootMode = 0, poolMode = 0;
  PE_parse_boot_argn ("native-ufs-probe", &probe, sizeof (probe));
  PE_parse_boot_argn ("native-ufs-root", &rootMode, sizeof (rootMode));
  const bool parsedPool = PE_parse_boot_argn ("native-ufs-pool-only", &poolMode, sizeof (poolMode));
  const unsigned poolArgs = bootArgOccurrences ("native-ufs-pool-only");
  if (!PE_parse_boot_argn ("native-ufs-suspend", &gPowerArg, sizeof (gPowerArg)) || gPowerArg != 1) gPowerArg = 0;
  if (!PE_parse_boot_argn ("native-ufs-suspend-cancel", &gCancelArg, sizeof (gCancelArg)) || gCancelArg != 1) gCancelArg = 0;
  if (!PE_parse_boot_argn ("native-ufs-suspend-abort-test", &gAbortTest, sizeof (gAbortTest))) gAbortTest = 0;
  if (!gPowerArg) gPowerJoin = -1;
  native_ufs_probe_requested = probe != 0;
  // Default: match for observability only, never touch the controller. Hardware work runs once,
  // from the root-device personality; the ufshc nub match stays observation-only.
  if ((!probe && !rootMode && !poolArgs) || !OSDynamicCast (IOPlatformExpertDevice, provider)) {
    return false;
  }
  // Leave room to detect truncation past the 31-character root name limit.
  char part[37] = {};
  char shared[37] = {};
  char given[37] = {};
  const bool hasRoot = PE_parse_boot_arg_str ("native-ufs-root-part", part, sizeof (part));
  // Args governance 2026-12-01 (per-unit values off the command line): the store partition is DERIVED from the
  // GPT by its name — the compiled default "macos_data", the Linux root=PARTLABEL rule — and the window binding
  // from the derived window itself. An explicit data-store-part / data-store-lba still wins (the override). A
  // root partition the derived name cannot pair with (partitionRolesValid) keeps the old absent semantics: the
  // store lives in the root partition itself (gStorePartition empty; reachable only off the installed lines,
  // whose UFS line is pool-only). A GPT with a duplicate name refuses at the layout (no guessing): findRootLayout
  // clears an ambiguous store slot and resolveStorePartition then reports "missing, ambiguous or ESP".
  const bool hasStore = PE_parse_boot_arg_str ("data-store-part", given, sizeof (given));
  strlcpy (gStorePartition, "macos_data", sizeof (gStorePartition));
  const unsigned sharedArgs = bootArgOccurrences ("native-ufs-shared-part");
  gSharedArgs = sharedArgs;
  PE_parse_boot_arg_str ("native-ufs-shared-part", shared, sizeof (shared));
  gPoolOnly = poolMode == 1;
  uint64_t bindLba = 0;
  PE_parse_boot_argn ("data-store-lba", &bindLba, sizeof (bindLba));
  if (hasStore) {
    strlcpy (gStorePartition, given, sizeof (gStorePartition));
  } else if (!partitionRolesValid (gPoolOnly ? nullptr : gRootPartition, gStorePartition, storeMode () != 0)) {
    gStorePartition[0] = 0;   // the derived macos_data does not pair with this root: the store in the root partition
  }
  const char *store = gStorePartition;   // the effective name: the explicit override, or the derived default
  if (poolArgs && (!parsedPool || poolArgs != 1 || poolMode > 1 ||
      (gPoolOnly && (!poolBootArgumentsValid (rootMode, probe, bootArgOccurrences ("native-ufs-root-part") != 0,
                                             store, bindLba, storeMode ()) ||
                    bootArgOccurrences ("native-ufs-root") != 1 || bootArgOccurrences ("data-store-part") > 1 ||
                    bootArgOccurrences ("data-store-lba") > 1 || bootArgOccurrences ("data-persist") != 1)))) {
    rootDiagnosticFailure ("pool-only requires native-ufs-root=1, a macos_data or linux_data store and data-persist=2");
    gPowerJoin = -1;
    return false;
  }
  if (sharedArgs && (sharedArgs != 1 || !sharedPartitionNameValid (shared))) {
    rootDiagnosticFailure ("native-ufs-shared-part only accepts shared_data");
    gPowerJoin = -1;
    return false;
  }
  if ((hasRoot && !rootPartitionNameValid (part)) || (hasStore && !rootPartitionNameValid (gStorePartition))) {
    rootDiagnosticFailure ("invalid explicit GPT partition name");
    gPowerJoin = -1;
    return false;
  }
  if (hasRoot) strlcpy (gRootPartition, part, sizeof (gRootPartition));
  if (!partitionRolesValid (gPoolOnly ? nullptr : gRootPartition, store, storeMode () != 0)) {
    rootDiagnosticFailure ("macos_root and macos_data must be paired for persistence");
    gPowerJoin = -1;
    return false;
  }
  IOLog ("NativeUfs: start on %s probe=%u root=%u root-part=%s\n", provider ? provider->getName () : "?", probe, rootMode,
         gPoolOnly ? "(pool)" : gRootPartition);
  // Args governance 2026-12-01: the effective store values and their source at start (diff-effective-config.py
  // compares these records between the installed and the governed console; source= is normalized away there).
  IOLog ("NativeUfs: store: store=%s source=%s, window binding source=%s\n",
         gStorePartition[0] ? gStorePartition : "(the root partition)", hasStore ? "arg" : "derived",
         bindLba ? "arg" : "derived");
  if (!gScratch) {
    gScratch = static_cast<uint8_t *> (IOMallocAligned (kDataMax, 4096));
    if (!gScratch) {
      if (gPoolOnly) rootDiagnosticFailure ("GPT buffer allocation failed");
      gPowerJoin = -1;
      return false;
    }
    bzero (gScratch, kDataMax);
  }
  // UniXNU-piano: the read path switches; args governance 2026-12-01: native-ufs-fast is the installed 1 (the fast
  // preset: async 8, bounce/maxio 1024 KiB, nap 25), an explicit =0 keeps the plain read path; every explicit switch
  // above still wins; see "Read path switches" above.
  {
    uint32_t fast = 1, perf = 0, workers = 0, bounceKiB = 0, maxioKiB = 0, nap = 0, napSpin = 30, direct = 0, directRead = 1;
    PE_parse_boot_argn ("native-ufs-fast", &fast, sizeof (fast));
    fast = fast == 1;
    if (fast) { workers = 8; bounceKiB = 1024; maxioKiB = 1024; nap = 25; }
    PE_parse_boot_argn ("native-ufs-perf", &perf, sizeof (perf));
    PE_parse_boot_argn ("native-ufs-async", &workers, sizeof (workers));
    PE_parse_boot_argn ("native-ufs-bounce", &bounceKiB, sizeof (bounceKiB));
    PE_parse_boot_argn ("native-ufs-maxio", &maxioKiB, sizeof (maxioKiB));
    PE_parse_boot_argn ("native-ufs-nap", &nap, sizeof (nap));
    PE_parse_boot_argn ("native-ufs-nap-spin", &napSpin, sizeof (napSpin));
    PE_parse_boot_argn ("native-ufs-direct", &direct, sizeof (direct));
    PE_parse_boot_argn ("native-ufs-direct-read", &directRead, sizeof (directRead));
#if !(defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK)
    if (directRead == 1) gDirectReadMode = UfsDirectReadMode::Fallback;
    else gDirectReadMode = direct == 1 ? UfsDirectReadMode::Legacy : UfsDirectReadMode::Off;
#endif
    gPerf = perf == 1;
    if (gPerf && !(gPerfLock = IOSimpleLockAlloc ())) gPerf = false;
    if (gPerf) {
      unsigned long before[4];
      perfCsTake (before);   // the code-signing counters from here on
      IOLog ("NativeUfs: perf: cs native4k before the root: %lu 16K blocks pre-hashed, %lu signatures ready\n", before[0], before[1]);
    }
    if (workers > kReadWorkersMax) workers = kReadWorkersMax;
    gBounceBytes = bounceKiB > kDataMax / 1024 ? (bounceKiB >= kXferMax / 1024 ? kXferMax : (bounceKiB * 1024) & ~(kDataMax - 1)) : kDataMax;
    gMaxIoBytes = maxioKiB >= 64 && maxioKiB <= 16384 ? maxioKiB * 1024 : 0;
    gNapSpinUs = napSpin <= 1000 ? napSpin : 1000;
    nanoseconds_to_absolutetime (uint64_t (gNapSpinUs) * 1000, &gNapSpinTicks);
    gReadWorkers = readWorkersStart (workers);
    gNapUs = gReadWorkers && nap >= 1 && nap <= 1000 ? nap : 0;
    const bool directEnabled = gDirectReadMode != UfsDirectReadMode::Off;
    if (fast || gPerf || workers || gBounceBytes != kDataMax || gMaxIoBytes || gNapUs || directEnabled)
      IOLog ("NativeUfs: read path: fast %u, async %u of %u workers, bounce %u KiB, maxio %u KiB, nap %u us after %u us, direct %u, "
             "perf %u\n", fast, gReadWorkers, workers, gBounceBytes >> 10, gMaxIoBytes >> 10, gNapUs, gNapSpinUs, directEnabled ? 1 : 0,
             gPerf ? 1 : 0);
    if (gDirectReadMode == UfsDirectReadMode::Fallback) IOLog ("NativeUfs: native-ufs-direct-read=1\n");
  }
  unsigned iolog = 0;
  if ((PE_parse_boot_argn ("native-ufs-iolog", &iolog, sizeof (iolog)) && iolog) || (gPerf && (iolog = 120))) {
    if (iolog > 600) iolog = 600;
    thread_t thread = nullptr;
    if (kernel_thread_start (ioLogThread, reinterpret_cast<void *> (static_cast<uintptr_t> (iolog)), &thread) == KERN_SUCCESS) {
      thread_deallocate (thread);
    }
  }
  unsigned diagnostic = 0;
  PE_parse_boot_argn ("native-ufs-diagnostics", &diagnostic, sizeof (diagnostic));
  gRootDiagnosticEnabled = diagnostic == 1;
  if (probe == 2) {
    inspect ();
  }
  if (probe == 8) {
    inspectContextBanks ();
  }
  if (probe == 7) {
    inspectSmmu ();
  }
  if (probe == 6) {
    dumpFirmwareList ();
  }
  if ((probe >= 3 && probe <= 5) || probe == 9) {
    adoptAndRead (probe);
  }
  if (probe == 10) {
    // Read-only check before anything is flashed: LUN 0 GPT -> "userdata" -> its first block.
    const char *why = "";
    if (!hostBringUp (&why)) {
      panic ("NATIVE_UFS root check: bring-up failed: %s", why);
    }
    RootLayout *layout = static_cast<RootLayout *> (IOMalloc (sizeof (RootLayout)));
    if (!layout || !findRootLayout (layout, &why)) {
      panic ("NATIVE_UFS root check: %s", why);
    }
    panic ("NATIVE_UFS root check\n"
           "userdata first=%llx last=%llx\n"
           "block0 magic %08x %08x ext4magic=%04x ext4blocks=%u\n"
           "manifest status=%u windows=%u",
           layout->userdataFirst, layout->userdataLast, layout->magic0, layout->magic1,
           layout->ext4Magic, layout->ext4Blocks, layout->manifestStatus, layout->windows);
  }
  if (probe == 11) {
    // After the root image is flashed: manifest, then each window's own GPT (sector 1 of the
    // attached dmg disk image carries "EFI PART"). Read-only.
    const char *why = "";
    if (!hostBringUp (&why)) {
      panic ("NATIVE_UFS root windows: bring-up failed: %s", why);
    }
    RootLayout *layout = static_cast<RootLayout *> (IOMalloc (sizeof (RootLayout)));
    if (!layout || !findRootLayout (layout, &why)) {
      panic ("NATIVE_UFS root windows: %s", why);
    }
    uint32_t sig[4][2] = {};
    uint32_t seen[4] = {};
    for (uint32_t index = 0; index < layout->windows && index < 4; index++) {
      uint64_t absolute = layout->userdataFirst * 4096ULL + layout->window[index].offset;
      if (hostRead4k (0, absolute / 4096, 1, gScratch) == kIOReturnSuccess) {
        seen[index] = 1;
        sig[index][0] = le32 (gScratch + 512);
        sig[index][1] = le32 (gScratch + 516);
      }
    }
    panic ("NATIVE_UFS root windows\n"
           "userdata first=%llx last=%llx manifest status=%u windows=%u\n"
           "w0 %s off=%llx size=%llx gpt=%08x %08x read=%u\n"
           "w1 %s off=%llx size=%llx gpt=%08x %08x read=%u\n"
           "w0 sha %08x %08x %08x %08x\n"
           "w1 sha %08x %08x %08x %08x",
           layout->userdataFirst, layout->userdataLast, layout->manifestStatus, layout->windows,
           layout->window[0].name, layout->window[0].offset, layout->window[0].size, sig[0][0], sig[0][1], seen[0],
           layout->window[1].name, layout->window[1].offset, layout->window[1].size, sig[1][0], sig[1][1], seen[1],
           be32w (layout->window[0].sha256), be32w (layout->window[0].sha256 + 4), be32w (layout->window[0].sha256 + 8), be32w (layout->window[0].sha256 + 12),
           be32w (layout->window[1].sha256), be32w (layout->window[1].sha256 + 4), be32w (layout->window[1].sha256 + 8), be32w (layout->window[1].sha256 + 12));
  }
  if (probe == 14) {
    // Immediate memory snapshot at root-device start, before the userspace that triggers jetsam.
    panic ("NATIVE_UFS early memory snapshot\n"
           "pages total=%u free=%u active=%u inactive=%u wired=%u spec=%u purgeable=%u\n"
           "available=%u max_mem=%llx procs=%d",
           vm_page_pages, vm_page_free_count, vm_page_active_count, vm_page_inactive_count,
           vm_page_wire_count, vm_page_speculative_count, vm_page_purgeable_count,
           memorystatus_available_pages, max_mem, nprocs);
  }
  if (probe == 13) {
    unsigned delay = 12;
    PE_parse_boot_argn ("native-ufs-stats-delay", &delay, sizeof (delay));
    if (!startRoot (provider)) {
      panic ("NATIVE_UFS memory snapshot: root start failed");
    }
    thread_t thread = nullptr;
    if (kernel_thread_start (statsThread, reinterpret_cast<void *> (static_cast<uintptr_t> (delay)), &thread) != KERN_SUCCESS) {
      panic ("NATIVE_UFS memory snapshot: cannot start the thread");
    }
    thread_deallocate (thread);
    return true;
  }
  if (probe == 12) {
    bool published = startRoot (provider);
    if (!published) {
      panic ("NATIVE_UFS media report: root start failed (blocks=%u)", native_ufs_blocks_published);
    }
    thread_t thread = nullptr;
    if (kernel_thread_start (mediaReportThread, nullptr, &thread) != KERN_SUCCESS) {
      panic ("NATIVE_UFS media report: cannot start the report thread");
    }
    thread_deallocate (thread);
    return true;
  }
  if (rootMode && !probe) {
    const bool started = startRoot (provider);
    if (gPowerJoin == 0) gPowerJoin = -1;   // the root start failed before the join: NativeRamBlock stops waiting for it
    return started;
  }
  gPowerJoin = -1;
  return false;
}

// Bring up the store and any raw root windows.
bool NativeUfs::startRoot (IOService *provider)
{
  const char *why = "";
  native_ufs_root_step = 1;
  if (!hostBringUp (&why)) {
    rootDiagnosticFailure (why);
    IOLog ("NativeUfs: root bring-up failed: %s\n", why);
    return false;
  }
  native_ufs_root_step = 2;
  captureXblLog ();
  // UniXNU-piano 2026-11-25 (disk-speed lane): every boot logs the device's state and the link (both were native-ufs-perf only or
  // never read), and native-ufs-wb=1 turns WriteBooster on as Linux does (RootDevice.h). Still single-threaded, nothing published.
  {
    uint32_t wb = 0;
    const bool wantWb = PE_parse_boot_argn ("native-ufs-wb", &wb, sizeof (wb)) && wb == 1;
    UfsDeviceState state;
    hostDeviceState (wantWb, &state);
#if defined(NATIVE_UFS_RECOVER) && NATIVE_UFS_RECOVER
    for (unsigned k = 0; k < 3; ++k) if (state.wbAfter[k] == 1) gRecover.wbFlags |= 1U << k;   // ufs-ahit: set again after a host reset
#endif
    char line[640];
    hostDeviceStateLine (state, line, sizeof (line));
    IOLog ("NativeUfs: %s\n", line);
    ufsClockLine ();
    hostQueueDepthBoot ();
    slotSysctls ();
    recoverSysctls ();
  }
  perfLinkLine ();
  uint64_t lunLast = 0;
  if (gPoolOnly || gSharedArgs) {
    uint8_t capacity[10] = { 0x25 };  // READ CAPACITY(10), in 4 KiB blocks
    uint32_t scsi = 0;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
      if (hostScsi (0, capacity, sizeof capacity, true, 8, 200000, &scsi) == kIOReturnSuccess) {
        const auto *data = ufsSlot (0).data;
        if (loadBe32 (data + 4) == 4096) lunLast = loadBe32 (data);
        break;
      }
      if (gHost.poisoned || (gRootDiagnostic.sense >> 16) != 6) break;  // retry unit attention after wake
    }
    if (!lunLast || lunLast == UINT32_MAX) {
      rootDiagnosticFailure ("LUN 0 requires 4 KiB blocks and READ(10) capacity");
      return false;
    }
  }
  RootLayout *layout = static_cast<RootLayout *> (IOMalloc (sizeof (RootLayout)));
  const char *requiredStore = gPoolOnly || !strcmp (gStorePartition, "macos_data") ? gStorePartition : nullptr;
  // The shared_data scan always runs (args governance 2026-12-01: the shared window is derived from the GPT like
  // the store): an invalid or duplicate shared_data partition refuses the root here — no guessing.
  if (!layout || !findRootLayout (layout, &why, requiredStore, gPoolOnly ? nullptr : gRootPartition, true, lunLast)) {
    rootDiagnosticFailure (layout ? why : "root layout allocation failed");
    IOLog ("NativeUfs: root layout failed: %s\n", why);
    if (layout) IOFree (layout, sizeof (RootLayout));
    return false;
  }
  // The shared window: an explicit native-ufs-shared-part forces it on (its absence from the GPT stays a
  // warning), otherwise it is derived from the scan above.
  gWantShared = gSharedArgs != 0 || layout->sharedPart.blocks != 0;
  native_ufs_root_step = 3;
  if (!gPoolOnly && layout->manifestStatus != 0) {
    rootDiagnosticFailure ("root manifest rejected");
    IOLog ("NativeUfs: no valid root manifest in userdata (status %u, magic %08x %08x)\n",
           layout->manifestStatus, layout->magic0, layout->magic1);
    IOFree (layout, sizeof (RootLayout));
    return false;
  }
  gStoreGeometry = { layout->userdataFirst, layout->userdataLast, layout->imageBytes, layout->gptEntriesLba,
                     layout->gptHeaderCrc, layout->gptEntriesCrc, layout->gptEntryCount,
                     layout->alternateLba, layout->alternateEntriesLba, layout->alternateHeaderCrc, {} };
  memcpy (gStoreGeometry.storePart, layout->storePart, sizeof (layout->storePart));
  if (!gPoolOnly) {
    gRootObjects = layout->objects;
    for (unsigned i = 0; i < layout->objects; ++i) gRootObject[i] = layout->object[i];
    gRootObjectBase = layout->userdataFirst * 4096ULL;
    const char *names[4] = {};
    for (unsigned i = 0; i < layout->windows; ++i) names[i] = layout->window[i].name;
    if (!ufsBuildRootPlan (names, layout->windows, gPublicationPlan)) {
      rootDiagnosticFailure ("root windows require distinct OS and SystemOS");
      IOFree (layout, sizeof (RootLayout));
      return false;
    }
  }
  if (!IOService::start (provider)) {
    rootDiagnosticFailure ("root IOService start failed");
    IOFree (layout, sizeof (RootLayout));
    return false;
  }
  const uint64_t espFirst = layout->espFirst, espBlocks = layout->espBlocks;
  const StoreWindow shared = { layout->sharedPart.first, layout->sharedPart.blocks };
  if (gPoolOnly) {
    IOFree (layout, sizeof (RootLayout));
    finishRootStart (espFirst, espBlocks, shared);
    return true;
  }
  // Prepare all windows or publish none. Diagnostics never decide policy.
  gPending = 0;
  gPendingProvider = this;
  struct Operations {
    NativeUfs *owner;
    RootLayout *layout;
    bool prepare (unsigned index) {
      rootStage ("root window allocation/configuration");
      gRootDiagnostic.publicationPhase = static_cast<unsigned> (UfsRootPhase::Prepare);
      gRootDiagnostic.publicationWindow = index;
      gRootDiagnostic.windowBytes = layout->window[index].size;
      NativeUfsBlock *device = OSTypeAlloc (NativeUfsBlock);
      gPendingDevice[index] = device;
      gPendingAttached[index] = false;
      gPendingUuid[index][0] = 0;
      uint64_t absolute = layout->userdataFirst * 4096ULL + layout->window[index].offset;
      if (!device || !device->init (static_cast<OSDictionary *> (nullptr)) ||
          !device->configure (layout->window[index].name, absolute, layout->window[index].size)) return false;
      rootStage ("root window attachment");
      if (!device->attach (owner)) return false;
      gPendingAttached[index] = true;
      ++gPending;
      gRootDiagnostic.prepared = gPending;
      return true;
    }
    bool validate () {
      rootStage ("signed window identities");
      gRootDiagnostic.publicationPhase = static_cast<unsigned> (UfsRootPhase::Identity);
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
      for (unsigned i = 0; i < gPending; ++i) {
        gRootDiagnostic.publicationWindow = i;
        if (!gPendingDevice[i]->signedVolumeUuid (gPendingUuid[i])) return false;
        for (unsigned j = 0; j < i; ++j) if (!strcmp (gPendingUuid[i], gPendingUuid[j])) return false;
      }
      return true;
#elif defined(NATIVE_UFS_UNVERIFIED_ROOT) && NATIVE_UFS_UNVERIFIED_ROOT
      // UniXNU-piano development build: the windows are published unverified, as k27's NativeVirtioBlock disks are in the VM.
      // No identity: wait() takes the window's own matching as its readiness. Owner-signed policies replace this before release.
      IOLog ("NativeUfs: UNVERIFIED development root: %u windows published without owner policies\n", gPending);
      return true;
#else
      return false; // Root publication requires owner verification in every build.
#endif
    }
    bool schedule () {
      rootStage ("root publisher thread");
      gRootDiagnostic.publicationPhase = static_cast<unsigned> (UfsRootPhase::Schedule);
      gRootDiagnostic.publicationWindow = 0xffffffff;
      thread_t thread = nullptr;
      owner->retain ();
      if (kernel_thread_start (publishThread, nullptr, &thread) != KERN_SUCCESS) {
        owner->release ();
        return false;
      }
      thread_deallocate (thread);
      return true;
    }
    void discard (unsigned index) { discardPendingWindow (index); }
  } operations = { this, layout };
  UfsRootPublicationResult result = ufsPrepareRootWindows (operations, layout->windows);
  IOFree (layout, sizeof (RootLayout));
  if (result.phase != UfsRootPhase::Complete) {
    gPending = 0;
    gRootDiagnostic.result = static_cast<uint32_t> (result.phase == UfsRootPhase::Identity ? kIOReturnNotPrivileged :
      result.phase == UfsRootPhase::Schedule ? kIOReturnNoResources : kIOReturnError);
    IOLog ("NativeUfs: root preparation failed phase=%u window=%u; nothing published\n",
           static_cast<unsigned> (result.phase), result.index);
    IOService::stop (provider);
    rootDiagnosticFailure (result.phase == UfsRootPhase::Schedule ? "root publisher thread creation failed" :
                          result.phase == UfsRootPhase::Identity ? "signed window identities rejected" :
                          "root window preparation failed");
    return false;
  }
  finishRootStart (espFirst, espBlocks, shared);
  return true;
}

void NativeUfs::finishRootStart (uint64_t espFirst, uint64_t espBlocks, StoreWindow shared)
{
  joinPower ();
#if defined(NATIVE_UFS_SM8750) && NATIVE_UFS_SM8750
  uint32_t resetAfter = 0;
  if (PE_parse_boot_argn ("piano-reset-after", &resetAfter, sizeof (resetAfter)) && resetAfter) {
    publishResource (kBeforeTimedReset, this);
    fResetPublished = true;
  }
#endif
  nativeUfsRegisterEsp (espFirst, espBlocks);
  gStoreGeometryValid = true;
  runtimeQueryStart ();
  if (!gWantShared) return;
  IOLog ("NativeUfs: shared: shared=%s source=%s\n", shared.blocks ? "shared_data" : "absent",
         gSharedArgs ? "arg" : "derived");
  if (!shared.blocks) {
    IOLog ("NativeUfs: warning: shared_data is absent from LUN 0 GPT\n");
    return;
  }
  IOLockLock (gHost.lock);
  const bool opened = hostSharedOpen (shared);
  IOLockUnlock (gHost.lock);
  if (!opened) {
    IOLog ("NativeUfs: shared_data write window refused\n");
    return;
  }
  thread_t thread = nullptr;
  retain ();
  if (kernel_thread_start (publishSharedThread, this, &thread) == KERN_SUCCESS) thread_deallocate (thread);
  else {
    release ();
    gSharedOpen = false;
    IOLog ("NativeUfs: shared_data publisher thread creation failed\n");
  }
}

void NativeUfs::stop (IOService *provider)
{
  runtimeQueryStop ();
#if defined(NATIVE_UFS_SM8750) && NATIVE_UFS_SM8750
  if (fResetPublished) {
    getResourceService ()->removeProperty (kBeforeTimedReset);
    fResetPublished = false;
  }
#endif
  nativeUfsUnregisterEsp ();
  gStoreGeometryValid = false;
  gSharedOpen = false;
  gHost.ready = false;
  gPowerJoin = -1;
  hostIrqStop ();
  recoverSysctlsStop ();
  slotSysctlsStop ();
  releaseXblLog ();
  if (fStorePublished) { fStorePublished->remove (); fStorePublished = nullptr; }
  if (fPowerJoined) {
    PMstop ();
    fPowerJoined = false;
  }
  fCmdDesc.reset ();
  fMap.reset ();
  IOService::stop (provider);
}
