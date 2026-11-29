// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOLib.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <IOKit/IOBSD.h>
#include <sys/param.h>
#include <sys/sysctl.h>
#include <libkern/crypto/sha2.h>
#include <mach/machine.h>
#include <machine/machine_routines.h>
#include <mach/vm_param.h>   // max_mem: the RAM window line in start()
#include <vm/vm_kern.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <libkern/libkern.h>
#include "SparseDisk.h"
#include "PersistOverlay.h"
#include "DirectAsync.h"
#include "BatchPublish.h"
#include "SplitDirect.h"
#include "PipelineDirect.h"
#include "DataIoLine.h"
#include "VolatileLog.h"
#include <PianoLogVerbose.h>
#include "DailyDefaults.h"
#include "VolatileDisk.h"
#include "VolatilePool.h"
#include <IOKit/storage/IOStorage.h>
#include "PowerHold.h"
#include <PianoPowerContract.h>   // UniXNU-piano: the Data disk's part of a system sleep (native-ufs-suspend=1, PowerHold.h)
#include <IOKit/IOMessage.h>
#include <PianoDiskIdentity.h>    // UniXNU-piano: the Data disk as an internal disk to diskutil (piano-disk-identity)

extern "C" {
extern unsigned long gPhysBase, gPhysSize;
extern uint64_t gDramBase, gDramSize;   // the ADT's /chosen dram-base, dram-size (arm_init)
int native_ram_block_volume_device(const char *, dev_t *, char *, size_t);
volatile uint32_t native_ram_block_ready = 0;
volatile uint64_t native_ram_block_bytes = 0;
volatile uint64_t native_ram_block_reads = 0;
volatile uint64_t native_ram_block_writes = 0;
volatile uint64_t native_ram_block_failures = 0;
volatile uint64_t native_ram_block_resident_bytes = 0;
volatile uint32_t native_ram_block_sparse = 0;
uint8_t native_ram_block_seed_sha256[32];
// Optional persistence of the changed pages through a board-provided store window (see PersistOverlay.h). All weak: a build
// without the provider keeps the volatile disk.
unsigned native_ufs_store_mode(void);
int native_ufs_store_open(uint64_t, uint64_t *, const char **);
int native_ufs_store_read(uint64_t, uint32_t, void *);
int native_ufs_store_write(uint64_t, uint32_t, const void *);
int native_ufs_store_sync(void);
int native_ufs_store_read_tracked(uint64_t, uint32_t, void *, bool *);
int native_ufs_store_read_queued(uint64_t, uint32_t, void *, bool *);
int native_ufs_store_write_tracked(uint64_t, uint32_t, const void *, bool *);
int native_ufs_store_write_cached_tracked(uint64_t, uint32_t, const void *, bool *);
unsigned native_ufs_store_data_slots(void);
// data-store-split: one store command in two halves (NativeUfs.cpp). The op is storage for NativeUfs, opaque here.
struct native_ufs_store_op { uint64_t opaque[16]; };
int native_ufs_store_begin(uint64_t, uint32_t, const void *, unsigned, struct native_ufs_store_op *);
// UniXNU-piano 2026-11-29 (ufs-qos, data-store-zero-copy): the same straight in or out of a client's pages: 1 in flight, 0 no free slot,
// 2 not lendable (use the stage), -1 refused (NativeUfs.cpp).
int native_ufs_store_begin_pages(uint64_t, uint32_t, IOMemoryDescriptor *, uint64_t, unsigned, struct native_ufs_store_op *);
int native_ufs_store_end(struct native_ufs_store_op *, bool *);
void native_ufs_slot_stats(uint32_t *, uint32_t *, uint64_t *);
// UniXNU-piano 2026-11-29 (ufs-slots): 1 while NativeUfs's completion waits sleep on its proven interrupt (native-ufs-irq=1).
int native_ufs_irq_active(void);
unsigned native_ufs_store_gpt_check(void);
// NativeUfs's store window commands (count, mach ticks, the longest single call), reported in machdep.piano_data_io
// (UniXNU-piano 2026-11-25, disk-speed lane: the device side of a Data request, without the gate/stage wait above it).
extern volatile uint64_t native_ufs_store_rd_ops, native_ufs_store_rd_ticks, native_ufs_store_wr_ops, native_ufs_store_wr_ticks,
                         native_ufs_store_sync_ops, native_ufs_store_sync_ticks, native_ufs_store_max_ticks;
// UniXNU-piano (NativeUfs, native-ufs-suspend=1): the Data disk's power parent (nullptr: no part in a system sleep), and the veto a
// failed store sync sends it (its suspend then leaves the link up).
IOService *native_ufs_power_parent(void);
void native_ufs_power_veto(const char *who);
// Diagnostics. state: 0 off, 1 blank (read-only probe), 2 resumed, 3 fresh, 4 refused/failed, 5 degraded after an I/O error,
// 6 resumed read-only (probe), 7 kept (another seed's store, untouched; Data volatile). header: persist::checkHeader result.
// flags: the header's extension flags (1 self-contained); store_tag: the first 4 bytes of the store's seed digest;
// flattened: pages data-store-flatten wrote this boot; volatile_bytes: RAM held by the volatile disk's written pages.
volatile uint32_t native_data_persist_state = 0, native_data_persist_header = 9, native_data_persist_gpt = 0xff, native_data_persist_gpt_after = 0xff,
                  native_data_persist_flags = 0, native_data_persist_store_tag = 0;
volatile uint64_t native_data_persist_pages = 0, native_data_persist_loaded = 0, native_data_persist_writes = 0,
                  native_data_persist_syncs = 0, native_data_persist_errors = 0, native_data_persist_first_lba = 0,
                  native_data_persist_present = 0, native_data_persist_flattened = 0, native_ram_block_volatile_bytes = 0;
}

SYSCTL_DECL(_machdep);

// UniXNU-piano (2026-11-11, docs/forensics-2026-11-11.md): native-ram-trace=1 prints a short console line before and after each step
// of the Data store's set-up: the waits for IOBSD and for NativeUfs's root layout, the GPT check, the window, the header and bitmap
// I/O, the cache syncs, the disk's registration. Each line carries the milliseconds since the publish thread started, so a set-up
// that stops names the step it stopped in and how long the steps before it took. Without the argument nothing is printed and the
// set-up is unchanged (the same I/O in the same order; the trace only observes it).
namespace {
bool gStoreTrace;
uint64_t gStoreTraceStart;
__attribute__((format(printf, 1, 2))) void storeTrace(const char *format, ...)
{
  if (!gStoreTrace) return;
  char line[200];
  va_list ap;
  va_start(ap, format);
  vsnprintf(line, sizeof line, format, ap);
  va_end(ap);
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time() - gStoreTraceStart, &ns);
  IOLog("NativeRamBlock: store +%llu ms: %s\n", ns / 1000000, line);
}
// One store call of the set-up, before (done false) or after it (done true, ok its result). The header block is described once read;
// the bitmap gets a line at its first block, every 32nd and its last; the page area its first call; every failure its own line.
void storeTraceIo(char op, uint64_t block, uint32_t count, uint64_t bitmapBlocks, bool done, bool ok, const void *data)
{
  if (!gStoreTrace) return;
  const char *what = op == 'r' ? "read" : "write";
  if (done && !ok) {
    storeTrace("%s of block %llu (%u blocks) FAILED", what, block, count);
    return;
  }
  if (block == 0) {
    if (!done) {
      storeTrace("%s the header (block 0)", op == 'r' ? "reading" : "writing");
    } else if (op == 'w') {
      storeTrace("header written");
    } else {
      persist::HeaderInfo info;
      const int parsed = data ? persist::parseHeader(static_cast<const uint8_t *>(data), &info) : 1;
      if (parsed == 1) storeTrace("header read: no store header (blank or foreign)");
      else if (parsed == 2) storeTrace("header read: damaged (version, size or CRC)");
      else
        storeTrace("header read: SHNGDATA v1, %llu pages, seed %08x, generation %llu, flags %u", info.pages, persist::seedTag(info.seed),
                   info.generation, info.flags);
    }
    return;
  }
  if (block <= bitmapBlocks) {
    if (!done && block == 1)
      storeTrace(op == 'r' ? "reading the bitmap (%llu blocks)" : "clearing the bitmap (%llu blocks, one FUA write each)", bitmapBlocks);
    else if (done && block == bitmapBlocks)
      storeTrace(op == 'r' ? "bitmap read (%llu blocks)" : "bitmap cleared (%llu blocks)", bitmapBlocks);
    else if (done && block % 32 == 0)
      storeTrace("bitmap block %llu of %llu %s", block, bitmapBlocks, op == 'r' ? "read" : "written");
    return;
  }
  static bool pagesSeen;
  if (!pagesSeen) {
    if (done) pagesSeen = true;
    storeTrace("%s page area block %llu (%u blocks)%s", what, block, count, done ? ": done (later page calls get no line)" : "");
  }
}
}  // namespace

class NativeRamBlock : public IOBlockStorageDevice {
  OSDeclareDefaultStructors(NativeRamBlock)
  IOLock *gate = nullptr;
  uint8_t *memory = nullptr;
  uint64_t capacity = 0;
  bool online = false;
  // UniXNU-piano: the IOMedia's and diskutil's name (PianoDiskIdentity.h): "UFS 4.0 Data" with the store on UFS (data-persist), "RAM
  // Data" without; nullptr with piano-disk-identity=0 (the old "Native Owned RAM block storage").
  const char *product = nullptr;
  RamSparseDisk sparse = {};
  // A disk above 2 GiB keeps only the nonzero pages of its seed (SeedDisk.h), in memory proportional to the content, and is served by the
  // direct (store-backed) path when the persistent store is open read-write; otherwise (UniXNU-piano) by the volatile disk below.
  SeedDisk big = {};
  bool isBig = false;
  // UniXNU-piano: the volatile disk of a large seed (VolatileDisk.h), set up by attachStore whenever the store is not open read-write.
  // Its pages come from `pool` (VolatilePool.h), which a refill thread fills in chunks (2 MiB, smaller ones when those fail) and which
  // takes the boot reservation (data-volatile-reserve-mib) at once; the I/O path never allocates.
  VolatileDisk vol = {};
  VolatilePool pool;
  bool refillStop = false, unmapOn = false;        // the refill thread's backoff sleeps on &refillStop: only stop() wakes it
  uint8_t spareEvent = 0;                          // writers wait on &spareEvent, the refill thread on &pool
  uint64_t statusShown = ~0ULL, refusalsShown = 0, statusAt = 0, refillStartedAt = 0;
  bool reserveShown = false;
  static constexpr uint32_t kAdmitMs = 10000;      // the longest a write waits for pages before it is refused (an I/O error)
  static uint64_t volatileBudgetPages() {
    uint32_t mib = 0;
    if (PE_parse_boot_argn("data-volatile-mib", &mib, sizeof mib) && mib >= 64 && mib <= 65536) return mib * 256ULL;
    uint64_t pages = gPhysSize / 4 / 4096;          // a quarter of the memory this kernel manages
    // At most 2 GiB until k27 0065 is in the kernel: with the 13 GiB window kmem's private data range is 2611 MiB, and a budget
    // past it sends chunks into the shared range, where a failed contiguous allocation leaks gobbled pages (0065, bringup-debugging.md §6).
    return pages < 65536 ? 65536 : pages > 524288 ? 524288 : pages;   // 256 MiB .. 2 GiB
  }
  // The boot reservation, taken by the refill thread as soon as the disk is set up, before the GPU and the desktop take memory and
  // the kernel's address ranges (2026-11-12: at 1080 MiB held no 2 MiB was left in the range IOMallocAligned uses). Default a sixth of
  // the memory this kernel manages, at most 2 GiB and the budget: 2 GiB with the 13 GiB window, 1365 MiB with 8 GiB; the two desktop
  // sessions of 2026-11-12 peaked at 1080 and 1552 MiB held. Its pages are wired for the whole boot. Past it the pool grows as Data
  // is written, from kmem's private data range first (not the GPU's) and smaller chunks when 2 MiB fail.
  // data-volatile-reserve-mib=N: N MiB (up to the budget; 0: none, the pool grows from the start).
  static uint64_t volatileReservePages(uint64_t budget) {
    uint64_t pages = gPhysSize / 6 / 4096;
    if (pages > 524288) pages = 524288;
    uint32_t mib = 0;
    if (PE_parse_boot_argn("data-volatile-reserve-mib", &mib, sizeof mib) && mib <= 65536) pages = mib * 256ULL;
    return pages < budget ? pages : budget;
  }
  // The refill thread's allocators, in the order it tries them at each chunk size (VolatilePool.h kinds): 0 IOMallocData, kmem's
  // private data range (kalloc_large: KMA_DATA); 1 IOMallocAligned, the shared data range (KMA_DATA_SHARED, where the GPU's kernel
  // buffers are); 2 IOMalloc, the default heap (kmem's pointer ranges; a zone for a single page). All wired, none from the I/O path.
  static constexpr uint32_t kChunkKinds = 3;
  static uint8_t *volatileAllocChunk(uint32_t pages, uint32_t kind) {
    const vm_size_t bytes = (vm_size_t) pages * 4096;
    if (kind == 0) return static_cast<uint8_t *>(IOMallocData(bytes));
    if (kind == 1) return static_cast<uint8_t *>(IOMallocAligned(bytes, 4096));
    return static_cast<uint8_t *>(IOMalloc(bytes));
  }
  static void volatileFreeChunk(uint8_t *chunk, uint32_t pages, uint32_t kind) {
    const vm_size_t bytes = (vm_size_t) pages * 4096;
    if (kind == 0) IOFreeData(chunk, bytes);
    else if (kind == 1) IOFreeAligned(chunk, bytes);
    else IOFree(chunk, bytes);
  }
  static void volatileRefillThread(void *argument, wait_result_t);
  void volatileStatus();
  void volatileReserveShown();
  uint8_t seedHash[32] = {};
  persist::Overlay overlay;
  uint8_t *overlayBits = nullptr;
  struct Stage {
    uint8_t *data = nullptr;
    uint32_t pages = kDirectStagePages;
    static Stage allocate(bool large) {
      // At 16 KiB alignment, a 1 MiB stage backed by 16 KiB kernel pages fits
      // the 64-entry UFS PRDT even when every kernel page is discontiguous.
      constexpr size_t bytes = kDirectLargeStagePages * persist::kBlock;
      if (large) {
        if (auto *p = static_cast<uint8_t *>(IOMallocAligned(bytes, 16 * 1024))) {
          memset(p, 0, bytes);
          return {p, kDirectLargeStagePages};
        }
        return {};
      }
      return {static_cast<uint8_t *>(IOMallocZero(kDirectStagePages * persist::kBlock)), kDirectStagePages};
    }
    void release() const {
      if (!data) return;
      if (pages == kDirectLargeStagePages) IOFreeAligned(data, pages * persist::kBlock);
      else IOFree(data, pages * persist::kBlock);
    }
  } stages[DirectAdmission::kMaxDepth];    // setup and serial I/O use stage zero; data-store-depth=N allocates N
  bool storeAttached = false;
  // UniXNU-piano: a system sleep (native-ufs-suspend=1): off syncs the store and holds new requests, on releases them (PowerHold.h).
  DataPowerHold power;
  bool powerJoined = false, powerSeenOn = false, powerViaUfs = false;
  uint64_t powerWaits = 0;
  // Direct mode (the store is open read-write): changed pages live in the store window only, never in RAM; reads of them go to the
  // window. A failed store write stops all further writes (a page the system was told is written must be on the medium).
  bool direct = false, directFailed = false;
  bool concurrentArmed = false, writeBack = false, largeDirectIO = false;
  DirectAdmission admission;
  DirectCommitQueue commits;
  DirectWriteState writeState;
  IOLock *commitGate = nullptr;  // non-null only when the boot opted in and setup acquired a pool
  bool keepLegacyBitmap = false;  // a tracked serial write may still DMA from the live bitmap
  uint64_t bitmapPublications = 0;
  uint64_t fuaWrites = 0, cachedWrites = 0, fuaTicks = 0, cachedTicks = 0, flushes = 0, barriers = 0, forcedWrites = 0;
  // data-store-batch-publish=1 (BatchPublish.h): first touches through the write cache, their bits published per batch after a
  // cache sync. The snapshot page is the only buffer a bitmap write uses in this mode; it is kept if the controller may still own it.
  DirectBatch batch;
  uint8_t *batchSnapshot = nullptr;
  bool batchSnapshotLive = false;
  uint64_t batchLimitFlushes = 0;
  // data-store-split=N (SplitDirect.h): N - 1 extra stages for the one request at a time that runs N commands in flight.
  // UniXNU-piano 2026-11-29 (ufs-slots): data-store-split-streams=S (1..4, default 1): S requests may split at once, each with a lane
  // set of its own (before: one, `splitBusy`). A set whose command may still own a stage is never lent again.
  static constexpr unsigned kMaxSplitSets = 4;
  // Each set is allocated on its own (the disk object must stay below kalloc's 16 KiB safe size).
  struct SplitSet {
    Stage stages[DirectSplit::kMaxLanes - 1];
    struct native_ufs_store_op ops[DirectSplit::kMaxLanes];
  };
  SplitSet *splitSet[kMaxSplitSets] = {};
  unsigned splitLanes = 0, splitSets = 0, splitLimit = 0, splitActive = 0, splitActivePeak = 0;   // splitLimit: live, 1..splitSets
  uint32_t splitPages = 0;
  uint32_t splitSetBusy = 0, splitSetQuarantined = 0;
  int splitTake();
  void splitGive(int set, bool live);
  // ufs-qos: data-store-zero-copy=1 (live machdep.piano_data_zero_copy, default 0): a split request's runs go straight in or out of the
  // request's own pages (no stage, no copy) when they are whole pages the stream reaches; others through their stage as before.
  // ufs-defaults: 1 = reads only (the default when on: zero-copy writes were 11 % slower on the tablet, seqw 4M QD1 1935 -> 1721 MB/s),
  // 2 = reads and writes.
  uint32_t zeroCopyOn = 0;
  uint64_t zeroCopyCommands = 0;
  struct sysctl_oid zeroCopyOid = {};
  bool zeroCopySysctlRegistered = false;
  static int zeroCopySysctl(struct sysctl_oid *, void *, int, struct sysctl_req *);
  // UniXNU-piano 2026-11-29 (ufs-slots): data-store-async-large=K (0..8, default 0): a request larger than one stage, admitted in the
  // caller's thread (its range and stage taken there, so the order of requests is the admission's as before), is served by one of K
  // worker threads and completed from it; the caller returns at once. XNU issues its read-ahead and write-behind as asynchronous I/O
  // and its direct I/O several commands ahead; served in the caller each of those waited for the device before the next was issued.
  // Only while a worker is free; otherwise the caller serves the request itself, as before.
  struct LargeJob {
    DirectAdmission::Request request{0, 1, false};
    IOMemoryDescriptor *buffer = nullptr;
    IOStorageCompletion completion = {};
    uint64_t offset = 0, bytes = 0, queued = 0;
    int slot = -1;
    int splitSet = -1;   // ufs-qos: the lane set reserved for it at the hand-off (-1: none: it does not split)
    LargeJob *next = nullptr;
  };
  static constexpr unsigned kLargeJobs = 8;
  LargeJob largeJobs[kLargeJobs];
  LargeJob *largeFree = nullptr, *largeHead = nullptr, *largeTail = nullptr;
  unsigned largeWorkers = 0, largeLimit = 0, largeQueued = 0, largeServing = 0, largeServingPeak = 0;   // largeLimit: live, 0..workers
  bool largeEnding = false;
  uint64_t largeHanded = 0, largeInline = 0, largeQueueTicks = 0, largePublishes = 0;
  void configureLarge(unsigned workers);
  struct sysctl_oid largeOid = {}, splitOid = {};
  bool largeSysctlRegistered = false, splitSysctlRegistered = false;
  static int largeSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *);
  static int splitSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *);
  void runLarge();
  static void largeWorker(void *, wait_result_t);
  uint64_t splitRequests = 0, splitCommands = 0;
  // data-store-pipeline=N (PipelineDirect.h): a cached write of one stage completes to its caller with its command in flight.
  // The limit is live (machdep.piano_data_pipeline, 0..pipelineMax) once the boot argument is present.
  DirectPipeline pipeline;
  struct native_ufs_store_op *pipelineOps = nullptr;   // kMaxDepth of them, allocated when the pipeline is armed
  unsigned pipelineMax = 0;
  struct sysctl_oid pipelineOid = {};
  bool pipelineSysctlRegistered = false;
  // UniXNU-piano 2026-11-29 (ufs-slots): data-store-depth=N stages (2..31, default 8); while NativeUfs polls for completions only
  // depthPoll of them admit (data-store-depth-poll=M, default 8: every polled command keeps a core busy); depthLive (live
  // machdep.piano_data_depth, 0 = that automatic choice) fixes the open count; smallReserve (data-store-small-reserve=K, default 4
  // while more than 8 stages are open, else 0) stages of the open ones take only requests of one stage.
  unsigned depthPoll = DirectAdmission::kDepth, depthLive = 0;
  int smallReserve = -1;
  uint64_t openChanges = 0;
  struct sysctl_oid depthOid = {};
  bool depthSysctlRegistered = false;
  // What the layers above send: Data requests by size (up to 4, 16, 64, 128, 512 KiB, 1, 4 MiB, more), reads and writes.
  static constexpr unsigned kSizeBins = 8;
  uint64_t sizeHist[2][kSizeBins] = {};
  using AsyncQueue = DirectAsync<IOMemoryDescriptor, IOStorageCompletion>;
  AsyncQueue *async = nullptr;
  bool asyncEnabled = false, asyncEnding = false;
  unsigned asyncStages[2] = {};
  uint64_t queueAccepted = 0, queueFull = 0, queueFinished = 0, queueCallbacks = 0;
  uint64_t queueWaitTicks = 0, queueIOTicks = 0, queueCompletionTicks = 0;
  struct sysctl_oid modeOid = {}, statsOid = {};
  bool sysctlsRegistered = false;

  struct DirectEnv {
    NativeRamBlock &disk;
    void lock() { IOLockLock(disk.gate); }
    void unlock() { IOLockUnlock(disk.gate); }
    void wait() { IOLockSleep(disk.gate, &disk.admission, THREAD_UNINT); }
    void wake() { IOLockWakeup(disk.gate, &disk.admission, false); }
    void lockCommit() { IOLockLock(disk.commitGate); }
    void unlockCommit() { IOLockUnlock(disk.commitGate); }
    bool reap() { return disk.reapPending(*this); }   // DirectAdmission, before it would sleep (PipelineDirect.h)
  };
  struct PipelineOps;
  bool reapPending(DirectEnv &);
  unsigned openNow() const;
  void refreshOpen(DirectEnv &);
  int pipelineWrite(DirectEnv &, DirectAdmission::Request &, unsigned, IOMemoryDescriptor *, uint64_t);
  static int pipelineSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *);
  static int depthSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *);
  void configureDirect();
  void registerDirectSysctls();
  static int directModeSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *);
  static int directStatsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *);
  IOReturn serveExperiment(IOMemoryDescriptor *, uint64_t, uint64_t, bool, IOStorageCompletion *);
  struct DirectResult { IOReturn status; uint64_t actual; };
  DirectResult executeDirect(DirectEnv &, DirectAdmission::Request &, int, IOMemoryDescriptor *, uint64_t, uint64_t,
                             bool publish = true, int splitPreset = -1);
  void configureAsync();
  IOReturn submitAsync(DirectEnv &, IOMemoryDescriptor *, uint64_t, uint64_t, bool, const IOStorageCompletion &);
  void runAsync(bool);
  static void readWorker(void *, wait_result_t);
  static void writeWorker(void *, wait_result_t);
  static void completionWorker(void *, wait_result_t);
  IOReturn synchronizeDirect(IOOptionBits);
  bool flushWriteBack();
  void publishDue(DirectEnv &env);
  bool closeDirectWrites(DirectEnv &env);
  IOReturn experimentPower(unsigned long);
  void directWriteAccounting(uint64_t actual, bool cached) {
    __atomic_fetch_add(&native_data_persist_writes, (actual + 4095) / 4096, __ATOMIC_RELAXED);
    if (!cached) __atomic_fetch_add(&native_data_persist_syncs, 1, __ATOMIC_RELAXED);
  }
  struct StoreOps {
    // UniXNU-piano: the set-up's calls get native-ram-trace=1's lines (attachStore sets traceBitmap to the bitmap's size); 0: none.
    uint64_t traceBitmap = 0, runtimeBitmap = 0;
    uint64_t *bitmapPublications = nullptr;
    bool read(uint64_t b, uint32_t n, void *d) {
      __atomic_fetch_add(&native_data_persist_loaded, n, __ATOMIC_RELAXED);
      if (!traceBitmap) return native_ufs_store_read(b, n, d);
      storeTraceIo('r', b, n, traceBitmap, false, false, nullptr);
      const bool ok = native_ufs_store_read(b, n, d);
      storeTraceIo('r', b, n, traceBitmap, true, ok, d);
      return ok;
    }
    bool write(uint64_t b, uint32_t n, const void *s) {
      if (!traceBitmap) {
        const bool ok = native_ufs_store_write(b, n, s);
        if (ok && b && b <= runtimeBitmap) __atomic_fetch_add(bitmapPublications, 1, __ATOMIC_RELAXED);
        return ok;
      }
      storeTraceIo('w', b, n, traceBitmap, false, false, nullptr);
      const bool ok = native_ufs_store_write(b, n, s);
      storeTraceIo('w', b, n, traceBitmap, true, ok, s);
      return ok;
    }
    bool sync() {
      if (!traceBitmap) return native_ufs_store_sync();
      storeTrace("cache sync");
      const bool ok = native_ufs_store_sync();
      storeTrace(ok ? "synced" : "cache sync FAILED");
      return ok;
    }
  };
  void persistFailed() { overlay.active = false; native_data_persist_state = 5; __atomic_fetch_add(&native_data_persist_errors, 1, __ATOMIC_RELAXED); }
public:
  // Called once, before the Data volume is mounted (native_ram_block_volume_seed): open the store window, put the pages that
  // earlier boots changed back into the sparse disk, and from then on write changed pages through. The seed identity
  // (seedHash) is not affected. For a pool-only boot, a refusal prevents disk publication.
  // Boot arguments (docs/data-store.md):
  //   sheng-data-reset=1|2   start the store over, whatever it holds (the old pages are dropped, not applied); 2 also asks for Setup
  //                          (BootWatchdogPolicy.c)
  //   data-store-replace=1   UniXNU-piano: replace a store made for another seed. Without it such a store is kept untouched and Data
  //                          runs volatile for this boot (state 7). =0x<8 hex>: only the store whose seed begins with those digits.
  //   data-store-flatten=1   UniXNU-piano: write every seed page the store lacks into it, then mark it self-contained (resumable)
  static bool discardRequested() { uint32_t v = 0; return PE_parse_boot_argn("sheng-data-reset", &v, sizeof v) && (v == 1 || v == 2); }
  static uint32_t replaceRequested() { uint32_t v = 0; return PE_parse_boot_argn("data-store-replace", &v, sizeof v) ? v : 0; }
  static bool flattenRequested() { uint32_t v = 0; return PE_parse_boot_argn("data-store-flatten", &v, sizeof v) && v == 1; }
  static bool poolOnlyRequested() { uint32_t v = 0; return PE_parse_boot_argn("native-ufs-pool-only", &v, sizeof v) && v == 1; }
  //   data-store-lba=N       UniXNU-piano (2026-11-13, a second store: docs/k273-line.md): the store window must start at LBA N
  //                          (NativeUfs refuses another place) and the store must be bound to it (PersistOverlay.h kBound): a valid
  //                          store not bound to N is kept as another seed's; a new store is bound to N. 0 or absent: as before.
  static uint64_t bindRequested() { uint64_t v = 0; return PE_parse_boot_argn("data-store-lba", &v, sizeof v) ? v : 0; }
  static void seedText(const uint8_t digest[32], char out[9]) { snprintf(out, 9, "%08x", persist::seedTag(digest)); }
  static constexpr uint32_t kFlattenPages = 256;   // 1 MiB per flatten run
  // data-store-flatten (PersistOverlay.h flatten): only this seed's store, open read-write. Runs before the disk is published.
  void flattenStore() {
    char ours[9], theirs[9];
    seedText(seedHash, ours);
    seedText(overlay.storeSeed, theirs);
    if (!direct || !overlay.active || overlay.readOnly) {
      IOLog("NativeRamBlock: data-store-flatten=1: the store is not open read-write this boot (state %u); nothing flattened\n",
            native_data_persist_state);
      return;
    }
    if (overlay.selfContained) {
      IOLog("NativeRamBlock: data-store-flatten=1: the store is self-contained already (made with seed %s); nothing to do\n", theirs);
      return;
    }
    uint8_t *buffer = static_cast<uint8_t *>(IOMallocZero(kFlattenPages * persist::kBlock));
    const uint32_t runPages = buffer ? kFlattenPages : kDirectStagePages;
    const uint64_t before = overlay.present;
    uint64_t written = 0;
    IOLog("NativeRamBlock: flatten: seed %s, %llu of %llu pages present; writing the seed's other pages into the store\n",
          ours, overlay.present, overlay.pages);
    StoreOps ops;
    int result = isBig ? overlay.flatten(ops, big, buffer ? buffer : stages[0].data, runPages, &written)
                       : overlay.flatten(ops, sparse, buffer ? buffer : stages[0].data, runPages, &written);
    if (buffer) IOFree(buffer, kFlattenPages * persist::kBlock);
    native_data_persist_flattened = written;
    native_data_persist_present = overlay.present;
    native_data_persist_flags = overlay.flags;
    if (result > 0) {
      IOLog("NativeRamBlock: flatten done: %llu seed pages written now (%llu present before, %llu now); the store is self-contained: "
            "any seed boots it from now on, a seed only starts a new store\n", written, before, overlay.present);
    } else {
      // Every run that reached the medium carries its bits; what is on the medium is still this seed's valid store.
      directFailed = true;
      native_data_persist_state = 5;
      __atomic_fetch_add(&native_data_persist_errors, 1, __ATOMIC_RELAXED);
      IOLog("NativeRamBlock: flatten stopped by a store error after %llu pages: the store stays seed %s's and valid; Data writes are off "
            "this boot; data-store-flatten=1 again resumes it\n", written, ours);
    }
  }
  bool attachStore() {
    if (!gate) return false;
    IOLockLock(gate);
    const bool resumeOnly = poolOnlyRequested();
    if (storeAttached || !online) {
      const bool usable = online && (!resumeOnly || (direct && overlay.active && !directFailed));
      IOLockUnlock(gate);
      return usable;
    }
    storeAttached = true;
    char ours[9], theirs[9] = "-";
    seedText(seedHash, ours);
    unsigned mode = &native_ufs_store_mode ? native_ufs_store_mode() : 0;
    // Args governance 2026-12-01: data-store-lba may be absent (derived binding): the pool-only store must
    // still be read-write and clean, and PersistOverlay.h's ResumeOnly then requires the SHNGDATA header to be
    // bound to exactly the window native_ufs_store_open derives (an unbound or elsewhere-bound store is refused).
    if (resumeOnly && (mode != 2 || discardRequested() || replaceRequested() || flattenRequested())) {
      IOLog("NativeRamBlock: pool-only requires a read-write store without reset, replace or flatten\n");
      native_data_persist_state = 4;
      IOLockUnlock(gate);
      return false;
    }
    storeTrace("set-up: data-persist=%u, seed %s, %s disk", mode, ours, isBig ? "large" : sparse.pages ? "sparse" : "flat");
    if ((mode == 1 || mode == 2) && (sparse.pages || isBig) && &native_ufs_store_open && &native_ufs_store_read && &native_ufs_store_write &&
        &native_ufs_store_sync && &native_ufs_store_gpt_check) {
      uint64_t pages = (isBig ? big.bytes : sparse.bytes) / 4096, first = 0;
      const char *why = "";
      native_data_persist_pages = pages;
      storeTrace("GPT check");
      native_data_persist_gpt = native_ufs_store_gpt_check();
      storeTrace("GPT check: %u; opening the window (%llu blocks)", native_data_persist_gpt, persist::windowBlocks(pages));
      if (!native_ufs_store_open(persist::windowBlocks(pages), &first, &why)) {
        native_data_persist_state = 4;
        storeTrace("window refused: %s", why);
        IOLog("NativeRamBlock: persistent store refused: %s\n", why);
      } else {
        native_data_persist_first_lba = first;
        uint64_t bb = persist::bitmapBlocks(pages);
        overlayBits = static_cast<uint8_t *>(IOMallocZero(bb * persist::kBlock));
        stages[0] = Stage::allocate(false);
        StoreOps ops;
        if (gStoreTrace) ops.traceBitmap = bb;
        storeTrace("window open at LBA %llu; opening the store (%s, data-store-replace %#x, sheng-data-reset %d)", first,
                   mode == 1 ? "read only" : "read-write", replaceRequested(), discardRequested() ? 1 : 0);
        // The binding: an explicit data-store-lba wins; absent, the derived window itself binds the store
        // (ResumeOnly then refuses a store whose header is not bound to exactly this window).
        const uint64_t requested = bindRequested();
        const uint64_t bind = requested ? requested : first;
        const auto policy = resumeOnly ? persist::OpenPolicy::ResumeOnly : persist::OpenPolicy::Normal;
        const auto result = overlayBits && stages[0].data
          ? overlay.open(ops, pages, seedHash, mode == 1, overlayBits, discardRequested(), replaceRequested(), bind, first, policy)
          : persist::Open::Failed;
        IOLog("NativeRamBlock: store window at LBA %llu (data-store-lba source=%s), store %s\n", first,
              requested ? "arg" : "derived",
              overlay.boundElsewhere ? (overlay.boundLba ? "bound to another window: kept" : "not bound to a window: kept")
              : result == persist::Open::Fresh ? "new, bound to it" : overlay.boundLba == bind ? "bound to it" : "-");
        storeTrace("store opened: %s (header check %d, generation %llu, present %llu)",
                   result == persist::Open::Resumed ? "resumed" : result == persist::Open::Fresh ? "fresh"
                   : result == persist::Open::Blank ? "blank" : result == persist::Open::Kept ? "kept" : "FAILED",
                   overlay.header, overlay.generation, overlay.present);
        native_data_persist_header = static_cast<uint32_t>(overlay.header);
        native_data_persist_flags = overlay.flags;
        native_data_persist_store_tag = persist::seedTag(overlay.storeSeed);
        if (overlay.header == 0 || overlay.header == 3) seedText(overlay.storeSeed, theirs);
        if (result == persist::Open::Failed) {
          native_data_persist_state = 4;
          overlay.active = false;
        } else if (result == persist::Open::Blank) {
          native_data_persist_state = 1;
        } else if (result == persist::Open::Kept) {
          // UniXNU-piano store guard: another seed's store (a test image, a rebuilt seed) is never replaced without being asked to.
          native_data_persist_state = 7;
          overlay.active = false;
          IOLog("NativeRamBlock: the store belongs to seed %s (this seed %s): kept; Data is volatile this boot; data-store-replace=1 starts over\n",
                theirs, ours);
        } else if (result == persist::Open::Fresh) {
          native_data_persist_state = 3;
          direct = mode == 2;
          if (overlay.replaced)
            IOLog("NativeRamBlock: the store was started over on request (data-store-replace or sheng-data-reset): a new store for seed %s, "
                  "generation %llu\n", ours, overlay.generation);
        } else if (mode == 2) {
          // Resumed read-write: nothing is copied into RAM. The window answers for every page whose bit is set.
          direct = true;
          native_data_persist_state = 2;
        } else if (isBig) {
          // A large disk has no RAM copy to load the store into (the loader below would need sparse.pages): the probe proves the
          // header and bitmap and leaves them alone.
          native_data_persist_state = 6;
          overlay.active = false;
          IOLog("NativeRamBlock: read-only probe: the store's %llu pages are not applied to a large disk; Data is the seed's this boot\n",
                overlay.present);
        } else {
          if (overlay.selfContained && !overlay.sameSeed) {
            // The store holds every page of its own seed; this seed's pages must not show through its clear bits.
            for (uint64_t i = 0; i < sparse.bytes / 4096; ++i)
              if (sparse.pages[i]) { IOFree(sparse.pages[i], 4096); sparse.pages[i] = nullptr; sparse.resident -= 4096; }
          }
          struct Loader {
            NativeRamBlock *self;
            bool operator()(uint64_t i, const uint8_t *page) {
              if (i >= self->sparse.bytes / 4096) return false;
              if (!self->sparse.pages[i]) {
                uint8_t *fresh = static_cast<uint8_t *>(IOMallocZero(4096));
                if (!fresh) return false;
                self->sparse.pages[i] = fresh;
                self->sparse.resident += 4096;
              }
              memcpy(self->sparse.pages[i], page, 4096);
              __atomic_fetch_add(&native_data_persist_loaded, 1, __ATOMIC_RELAXED);
              return true;
            }
          } load = { this };
          if (overlay.forEachPresent(ops, load, stages[0].data, kDirectStagePages)) {
            native_data_persist_state = mode == 1 ? 6 : 2;
            native_ram_block_resident_bytes = sparse.resident;
          } else {
            // A partly restored disk would be worse than a volatile one, but the pages already copied are consistent
            // overlay content; stop writing back and let the system decide what it can mount.
            native_data_persist_state = 4;
            overlay.active = false;
          }
        }
        if (result == persist::Open::Resumed && overlay.selfContained)
          IOLog("NativeRamBlock: self-contained store (made with seed %s, %llu pages flattened; this seed %s): the seed is not read\n",
                theirs, overlay.flattened, ours);
        if (flattenRequested()) {
          if (result == persist::Open::Kept)
            IOLog("NativeRamBlock: data-store-flatten=1: the store is seed %s's and flattens only under that seed; nothing written\n", theirs);
          else flattenStore();
        }
        native_data_persist_present = overlay.present;
        native_data_persist_gpt_after = native_ufs_store_gpt_check();
      }
    }
    if (resumeOnly && (!direct || native_data_persist_state != 2 || native_data_persist_gpt_after != 0)) {
      direct = overlay.active = false;
      native_data_persist_state = 4;
      IOLog("NativeRamBlock: pool-only refused: the matching bound SHNGDATA overlay could not be resumed\n");
      IOLockUnlock(gate);
      return false;
    }
    if (isBig && !direct) {
      // UniXNU-piano: a large seed without the store open read-write runs volatile (VolatileDisk.h) instead of refusing writes, its
      // pages from a budgeted pool that a refill thread fills (VolatilePool.h): the I/O path never allocates.
      vol.bytes = big.bytes;
      pool.budgetPages = volatileBudgetPages();
      pool.prefillPages = volatileReservePages(pool.budgetPages);
      pool.chunkCapacity = VolatilePool::capacityFor(pool.budgetPages);
      pool.chunks = static_cast<VolatileChunk *>(IOMallocZero(pool.chunkCapacity * sizeof(VolatileChunk)));
      refillStartedAt = mach_absolute_time();
      vol.dir = static_cast<uint8_t ***>(IOMallocZero(VolatileDisk::entries(vol.bytes) * sizeof(uint8_t **)));
      thread_t refill = nullptr;
      if (vol.dir && pool.chunks) {
        retain();                                     // the refill thread's; released when it ends (stop())
        if (kernel_thread_start(volatileRefillThread, this, &refill) != KERN_SUCCESS) { release(); refill = nullptr; }
        else thread_deallocate(refill);
      }
      if (!refill) {
        if (vol.dir) IOFree(vol.dir, VolatileDisk::entries(vol.bytes) * sizeof(uint8_t **));
        if (pool.chunks) IOFree(pool.chunks, pool.chunkCapacity * sizeof(VolatileChunk));
        vol.dir = nullptr; pool.chunks = nullptr; pool.chunkCapacity = 0;
        IOLog("NativeRamBlock: the volatile disk could not be set up: Data writes are refused this boot\n");
      } else {
        // Unmap (TRIM) gives APFS's freed blocks back to the pool, so the disk holds about the live data, not every block ever written.
        uint32_t unmap = 1;
        PE_parse_boot_argn("data-volatile-unmap", &unmap, sizeof unmap);
        unmapOn = unmap != 0;
        if (unmapOn) {
          if (OSDictionary *features = OSDictionary::withCapacity(1)) {
            features->setObject(kIOStorageFeatureUnmap, kOSBooleanTrue);
            setProperty(kIOStorageFeaturesKey, features);
            features->release();
          }
        }
        IOLog("NativeRamBlock: volatile: budget %llu MiB (data-volatile-mib), %llu MiB reserved at start (data-volatile-reserve-mib), "
              "chunks of 2 MiB down to a page; a write past the budget (no space) or after %u ms without pages (no memory) fails as an "
              "I/O error; unmap %s\n",
              pool.budgetPages / 256, pool.prefillPages / 256, kAdmitMs, unmapOn ? "on" : "off (data-volatile-unmap=0)");
      }
    }
    if (!direct)
      IOLog("NativeRamBlock: Data is volatile this boot (state %u, data-persist=%u): its changes stay in RAM and are gone at the next boot\n",
            native_data_persist_state, mode);
    // generation and present (the store's, as found or made): a boot after a kept one shows the same two numbers if nothing wrote.
    IOLog("NativeRamBlock: Data store state %u (1 blank, 2 resumed, 3 fresh, 4 failed, 7 kept), header %u, first LBA %llu, %llu pages, "
          "direct %d, seed %s, store seed %s, flags %u, generation %llu, present %llu\n",
          native_data_persist_state, native_data_persist_header, native_data_persist_first_lba, native_data_persist_pages, direct,
          ours, theirs, native_data_persist_flags, overlay.generation, overlay.present);
    configureDirect();
    registerDirectSysctls();
    IOLog("NativeRamBlock: Data I/O mode %s depth %u\n",
          admission.parallel ? "concurrent" : direct ? "single-gate" : "volatile",
          admission.parallel ? admission.depth : 1);
    storeTrace("set-up done");
    IOLockUnlock(gate);
    return true;
  }

  bool available() const { return online && (memory || sparse.pages || isBig) && capacity; }
  bool seedInfo(uint64_t *base,uint64_t *bytes,uint8_t hash[32]) {
    if(!gate || !base || !bytes || !hash)return false;
    IOLockLock(gate);bool ready=available();
    if(ready){*base=(sparse.pages||isBig)?0:reinterpret_cast<uint64_t>(memory);*bytes=capacity*512;memcpy(hash,seedHash,32);}
    IOLockUnlock(gate);return ready;
  }
  bool start(IOService *) override;
  void stop(IOService *) override;
  void systemWillShutdown(IOOptionBits specifier) override;
  void free() override;
  IOReturn setPowerState(unsigned long state, IOService *device) override;
  void joinPower();
  IOReturn doEjectMedia() override { return kIOReturnUnsupported; }
  IOReturn doFormatMedia(UInt64) override { return kIOReturnUnsupported; }
  UInt32 doGetFormatCapacities(UInt64 *, UInt32) const override { return 0; }
  char *getVendorString() override { return const_cast<char *>(product ? pianodisk::kVendor : "Native"); }
  char *getProductString() override { return const_cast<char *>(product ? product : "Owned RAM block storage"); }
  char *getRevisionString() override { return const_cast<char *>("1.0"); }
  char *getAdditionalDeviceInfoString() override { return const_cast<char *>("volatile storage; no persistent trust claim"); }
  IOReturn reportBlockSize(UInt64 *value) override { *value = 512; return kIOReturnSuccess; }
  IOReturn reportEjectability(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportMaxValidBlock(UInt64 *value) override { *value = capacity - 1; return kIOReturnSuccess; }
  IOReturn reportMediaState(bool *present, bool *changed) override {
    *present = __atomic_load_n(&online, __ATOMIC_RELAXED); if (changed) *changed = false; return kIOReturnSuccess;
  }
  IOReturn reportRemovability(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportWriteProtection(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn doSynchronizeCache() override;
  IOReturn doSynchronize(UInt64, UInt64, IOOptionBits options) override { return synchronizeDirect(options); }
  IOReturn getWriteCacheState(bool *value) override { *value = writeBack; return kIOReturnSuccess; }
  IOReturn setWriteCacheState(bool) override { return kIOReturnUnsupported; }
  IOReturn doAsyncReadWrite(IOMemoryDescriptor *, UInt64, UInt64, IOStorageAttributes *, IOStorageCompletion *) override;
  IOReturn doUnmap(IOBlockStorageDeviceExtent *, UInt32, IOStorageUnmapOptions) override;
};
OSDefineMetaClassAndStructors(NativeRamBlock, IOBlockStorageDevice)

#include <kern/thread.h>
extern "C" int native_ufs_store_ready(void);   // NativeUfs
// UniXNU-piano (UPSTREAM): publish once IOResources has matched IOBSD
static void publishWhenBSDMatched(void *argument, wait_result_t)
{
  NativeRamBlock *ram = static_cast<NativeRamBlock *>(argument);
  uint32_t trace = 0;   // UniXNU-piano: native-ram-trace=1, the set-up's lines (storeTrace above)
  gStoreTrace = PE_parse_boot_argn("native-ram-trace", &trace, sizeof trace) && trace == 1;
  gStoreTraceStart = mach_absolute_time();
  storeTrace("publish thread: waiting for IOBSD");
  if (OSDictionary *matching = IOService::resourceMatching(kIOBSDKey)) {
    if (IOService *resources = IOService::waitForMatchingService(matching)) resources->release();
    matching->release();
  }
  // UniXNU-piano: the store is part of NativeUfs's root layout: wait for it (60 s at most), open the store, then publish the disk,
  // so APFS never reads Data before its changed pages are attached.
  if (native_ufs_store_mode()) {
    storeTrace("IOBSD matched; waiting for NativeUfs's root layout (data-persist=%u)", native_ufs_store_mode());
    unsigned waited = 0;
    for (; waited < 600 && !native_ufs_store_ready(); ++waited) IOSleep(100);
    storeTrace("root layout: ready %d after %u ms", native_ufs_store_ready(), waited * 100);
  } else {
    storeTrace("IOBSD matched; data-persist=0: no store to open");
  }
  if (!ram->attachStore()) {
    IOLog("NativeRamBlock: disk publication refused\n");
    ram->release();
    return;
  }
  ram->joinPower();   // UniXNU-piano: native-ufs-suspend=1 with the store open read-write (PowerHold.h); else nothing
  if (NativeRamBlock::poolOnlyRequested()) native_ram_block_ready = 1;
  storeTrace("registering the disk");
  ram->registerService();
  storeTrace("disk registered");
  ram->release();
}

bool NativeRamBlock::start(IOService *provider)
{
  if (!IOBlockStorageDevice::start(provider)) return false;
  // UniXNU-piano: the RAM window XNU got (DarwinBoot's boot_args PhysicalBase/MemorySize, configs/k27-adt.toml owned_memory_size)
  // in the ADT's DRAM range, once a boot: "grep 'RAM window'" in any console log says which window a run had.
  IOLog("NativeRamBlock: RAM window 0x%lx..0x%lx (%lu MiB) in DRAM 0x%llx..0x%llx; max_mem %llu MiB\n", gPhysBase,
        gPhysBase + gPhysSize, gPhysSize >> 20, gDramBase, gDramBase + gDramSize, (unsigned long long)(max_mem >> 20));
  // UniXNU-piano: DarwinBoot's 16 KiB walk-probe verdict rides /chosen as
  // piano-16k-walk-probe-result (probe boots only: piano-16k-walk-probe=1/2):
  // one ASCII line (verdict word, raw TCR before/after, TTBR0 before/after, PAR,
  // expected pages, FST) that this start prints onto the console — the firmware
  // windows (piano-uefi `oem log`, its DEBUG dump) carry nothing, and the USB
  // console capture is the readout. Absent on every other boot: no line, no change.
  if (IORegistryEntry *chosenEntry = IORegistryEntry::fromPath("/chosen", gIODTPlane)) {
    OSData *verdict = OSDynamicCast(OSData, chosenEntry->getProperty("piano-16k-walk-probe-result"));
    if (verdict != nullptr && verdict->getLength() > 0) {
      const char *bytes = static_cast<const char *>(verdict->getBytesNoCopy());
      unsigned int len = static_cast<unsigned int>(verdict->getLength());
      char line[256];
      if (bytes[len - 1] == '\0') len--;   // the NUL travels with the value
      if (len > sizeof(line) - 1) len = sizeof(line) - 1;
      memcpy(line, bytes, len);
      line[len] = '\0';
      IOLog("16K-WALK: %s\n", line);
    } else {
      // A probe boot with nothing staged is itself the readout: say so instead
      // of silence, so the console always resolves the 16K-WALK line exactly once.
      unsigned int walkProbe = 0;
      if (PE_parse_boot_argn("piano-16k-walk-probe", &walkProbe, sizeof walkProbe) && walkProbe != 0) {
        IOLog("16K-WALK: no result (absent: no /chosen/piano-16k-walk-probe-result from the loader)\n");
      }
    }
    chosenEntry->release();
  }
  IORegistryEntry *map = IORegistryEntry::fromPath("/chosen/memory-map", gIODTPlane);
  if (!map) return false;
  OSData *packed = OSDynamicCast(OSData, map->getProperty("PackedRAMDisk"));
  OSData *range = OSDynamicCast(OSData, map->getProperty("RAMDisk"));
  if(packed && range){map->release();return false;}
  if(packed)range=packed;
  bool packedInput=packed!=nullptr;
  uint64_t physical = 0, bytes = 0;
  if (range && range->getLength() == 16) {
    memcpy(&physical, range->getBytesNoCopy(), 8);
    memcpy(&bytes, static_cast<const uint8_t *>(range->getBytesNoCopy()) + 8, 8);
  }
  map->release();
  // Boot memory belongs to the loader/kernel; never allocate or free it here.
  if (!bytes || bytes > 0x80000000 || (physical & 4095) || (!packedInput && (bytes & 4095)) ||
      physical < gPhysBase || bytes > gPhysSize || physical - gPhysBase > gPhysSize - bytes) return false;
  memory = reinterpret_cast<uint8_t *>(ml_static_ptovirt(physical));
  if (!memory || !(gate = IOLockAlloc())) return false;
  uint64_t logical=bytes;
  if(packedInput){
    if(!ramPackedLayout(memory,bytes,&logical))return false;
    struct ImportOps {uint8_t *allocate(){return static_cast<uint8_t *>(IOMallocZero(4096));}} ops;
    if(logical>0x80000000ULL){
      uint64_t nonzero=0;
      if(!seedCountNonzero(memory,bytes,&nonzero))return false;
      big.bytes=logical;big.capacity=nonzero;
      big.index=static_cast<uint64_t *>(IOMallocZero((nonzero?nonzero:1)*sizeof(uint64_t)));
      big.page=static_cast<uint8_t **>(IOMallocZero((nonzero?nonzero:1)*sizeof(uint8_t *)));
      if(!big.index||!big.page||!seedImportSparse(big,memory,bytes,ops))return false;
      isBig=true;sparse.bytes=logical;
    }else{
      sparse.bytes=logical;
      sparse.pages=static_cast<uint8_t **>(IOMallocZero((logical/4096)*sizeof(uint8_t *)));
      if(!ramSparseImport(sparse,memory,bytes,ops))return false;
    }
  }
  capacity = logical / 512;
  SHA256_CTX context;
  SHA256_Init(&context);
  if(isBig){
    seedIdentity(big,context,[](SHA256_CTX &c){SHA256_Init(&c);},[](SHA256_CTX &c,const void *p,size_t n){SHA256_Update(&c,p,n);},
                 [](SHA256_CTX &c,uint8_t *out){SHA256_Final(out,&c);},seedHash);
    memory=nullptr;
  }else{
  if(sparse.pages){
    static const uint8_t zero[4096]={};
    for(uint64_t i=0;i<logical/4096;++i)SHA256_Update(&context,sparse.pages[i]?sparse.pages[i]:zero,4096);
    memory=nullptr;
  }else SHA256_Update(&context, memory, bytes);
  SHA256_Final(seedHash, &context);
  }
  memcpy(native_ram_block_seed_sha256,seedHash,32);
  native_ram_block_bytes = logical;
  native_ram_block_sparse=(sparse.pages||isBig)?1:0;
  native_ram_block_resident_bytes=isBig?big.resident:sparse.pages?sparse.resident:logical;
  __atomic_store_n(&online, true, __ATOMIC_RELAXED);
  if (!poolOnlyRequested()) native_ram_block_ready = 1;
  {   // UniXNU-piano: internal, solid state, Xiaomi's (PianoDiskIdentity.h); before the publish thread registers the disk
    const char *name = (&native_ufs_store_mode && native_ufs_store_mode()) ? "UFS 4.0 Data" : "RAM Data";
    if (pianodisk::publish(this, name, "1.0")) product = name;
  }
  retain();
  thread_t thread;
  if (kernel_thread_start(publishWhenBSDMatched, this, &thread) != KERN_SUCCESS) {
    release();
    return false;
  }
  thread_deallocate(thread);
  return true;
}

// Store setup precedes publication. Keep the setup stage in slot zero if it cannot be enlarged.
// The larger stage requires tracked I/O so an outstanding DMA can quarantine its allocation.
void NativeRamBlock::configureDirect()
{
  if (!direct) return;
  // Args-governed compiled defaults (the installed c17.2 line): data-store-concurrent=2, data-store-write-back=1,
  // data-store-batch-publish=1, data-store-split=8; the token leaves the boot line, an argument that is present still wins.
  uint32_t requested = 2, cache = 1;
  uint32_t batchRequest = 1, batchMib = 256, splitRequest = 8, queueRequest = 0;
  PE_parse_boot_argn("data-store-batch-publish", &batchRequest, sizeof batchRequest);
  PE_parse_boot_argn("data-store-batch-mib", &batchMib, sizeof batchMib);
  PE_parse_boot_argn("data-store-split", &splitRequest, sizeof splitRequest);
  PE_parse_boot_argn("data-store-queue", &queueRequest, sizeof queueRequest);
  PE_parse_boot_argn("data-store-concurrent", &requested, sizeof requested);
  uint32_t pipeRequest = 0;
  bool pipeArg = PE_parse_boot_argn("data-store-pipeline", &pipeRequest, sizeof pipeRequest);
  // UniXNU-piano 2026-11-29 (ufs-slots): how many stages (requests in flight at once), and how many while completions are polled.
  uint32_t depthWanted = DirectAdmission::kDepth, depthPollArg = DirectAdmission::kDepth, reserveArg = 0;
  PE_parse_boot_argn("data-store-depth", &depthWanted, sizeof depthWanted);
  if (depthWanted < 2 || depthWanted > DirectAdmission::kMaxDepth) depthWanted = DirectAdmission::kDepth;
  if (PE_parse_boot_argn("data-store-depth-poll", &depthPollArg, sizeof depthPollArg) && depthPollArg >= 1 &&
      depthPollArg <= DirectAdmission::kMaxDepth) depthPoll = depthPollArg;
  if (PE_parse_boot_argn("data-store-small-reserve", &reserveArg, sizeof reserveArg))
    smallReserve = reserveArg < DirectAdmission::kMaxDepth ? static_cast<int>(reserveArg) : -1;
  PE_parse_boot_argn("data-store-write-back", &cache, sizeof cache);
  // combined13: the daily profile as code defaults under data-store-concurrent=2 + data-store-write-back=1 (an argument still wins).
  const DailyDefaults daily = dailyDefaults(requested, cache, DirectAdmission::kDepth);
  if (daily.daily) {
    uint32_t probe = 0;
    if (!PE_parse_boot_argn("data-store-depth", &probe, sizeof probe)) depthWanted = daily.depth;
    if (!pipeArg) {
      pipeArg = true;
      pipeRequest = daily.pipeline;
    }
    IOLog("NativeRamBlock: daily Data profile as code defaults (no boot argument): depth %u, split streams %u, async large %u, "
          "pipeline %u, zero copy reads %u; each argument still overrides\n", daily.depth, daily.streams, daily.asyncLarge,
          daily.pipeline, daily.zeroCopy);
  }
  uint32_t large = 1;
  PE_parse_boot_argn("data-store-large-io", &large, sizeof large);
  const bool largeIO = large == 1;
  const bool arm = requested == 1 || requested == 2;
  if (!arm && cache != 1 && !largeIO) return;
  auto *lock = IOLockAlloc();
  if (!lock) return;
  unsigned largeStages = 0;
  if (largeIO) {
    const Stage expanded = Stage::allocate(true);
    if (expanded.data) {
      stages[0].release();
      stages[0] = expanded;
      ++largeStages;
    }
  }
  unsigned count = 1;
  for (; arm && count < depthWanted; ++count) {
    Stage &next = stages[count];
    // 1 MiB stages for the first eight only (data-store-large-io): 31 of them would wire 31 MiB; the others are 128 KiB.
    if (largeIO && count < DirectAdmission::kDepth) next = Stage::allocate(true);
    if (next.data) ++largeStages;
    else next = Stage::allocate(false);
    if (!next.data) break;
  }
  if (largeIO) IOLog("NativeRamBlock: Data stages: %u/%u at 1024 KiB; fallback 128 KiB\n", largeStages, count);
  // Arm the live switch without parallel I/O during the initial mount and serial control.
  const bool startParallel = requested == 1;
  admission.configure(count, startParallel);
  pipeline.room = count >= 3 ? count - 2 : 0;
  concurrentArmed = arm;
  if (arm && count > DirectAdmission::kDepth)
    IOLog("NativeRamBlock: Data depth: %u stages (data-store-depth); %u admit while NativeUfs polls for completions "
          "(data-store-depth-poll), all while its completion interrupt is on; small-request reserve %d (data-store-small-reserve, -1: "
          "4 above 8 open stages); live machdep.piano_data_depth\n", count, depthPoll < count ? depthPoll : count, smallReserve);
  writeBack = cache == 1;
  largeDirectIO = largeIO;
  // Both default off. The batch mode needs the write-back fences and has no worker-queue variant; the split needs
  // concurrent admission (a request with its own stage) and at least one extra stage.
  if (batchRequest == 1) {
    const uint64_t bitmapBlocks = persist::bitmapBlocks(overlay.pages);
    auto *dirty = writeBack && queueRequest != 1 ? static_cast<uint8_t *>(IOMallocZero(DirectBatch::dirtyBytes(bitmapBlocks))) : nullptr;
    batchSnapshot = dirty ? static_cast<uint8_t *>(IOMallocAligned(persist::kBlock, persist::kBlock)) : nullptr;
    if (batchSnapshot) {
      if (batchMib < 16 || batchMib > 4096) batchMib = 256;
      batch.configure(dirty, bitmapBlocks, batchMib * 256ULL);
      IOLog("NativeRamBlock: Data batch publication armed: first touches cached, bits published after a cache sync, at most %u MiB pending\n",
            batchMib);
    } else {
      if (dirty) IOFree(dirty, DirectBatch::dirtyBytes(bitmapBlocks));
      IOLog("NativeRamBlock: data-store-batch-publish=1 needs data-store-write-back=1 without data-store-queue=1; not armed\n");
    }
  }
  if (arm && splitRequest >= 2 && splitRequest <= DirectSplit::kMaxLanes) {
    uint32_t streams = daily.streams;
    PE_parse_boot_argn("data-store-split-streams", &streams, sizeof streams);
    if (streams < 1 || streams > kMaxSplitSets) streams = 1;
    unsigned extra = 0, sets = 0;
    uint32_t pages = stages[0].pages;
    for (unsigned k = 1; k < count; ++k) if (stages[k].pages < pages) pages = stages[k].pages;
    for (; sets < streams; ++sets) {
      unsigned got = 0;
      if (!(splitSet[sets] = static_cast<SplitSet *>(IOMallocZero(sizeof(SplitSet))))) break;
      for (unsigned k = 0; k < DirectSplit::kMaxLanes - 1; ++k) splitSet[sets]->stages[k] = Stage();
      for (; got < splitRequest - 1; ++got) {
        Stage &next = splitSet[sets]->stages[got];
        if (largeIO && got + 1 < DirectAdmission::kDepth) next = Stage::allocate(true);   // 1 MiB lanes for the first eight only
        if (!next.data) next = Stage::allocate(false);
        if (!next.data) break;
        if (next.pages < pages) pages = next.pages;
      }
      if (!sets) extra = got;
      if (got < extra || !got) {   // a short set is not used (every set has the first set's lanes)
        for (unsigned k = 0; k < got; ++k) splitSet[sets]->stages[k].release();
        IOFree(splitSet[sets], sizeof(SplitSet));
        splitSet[sets] = nullptr;
        break;
      }
    }
    splitLanes = extra ? extra + 1 : 0;
    splitSets = splitLanes ? sets : 0;
    splitLimit = splitSets;
    uint32_t zero = daily.zeroCopy;
    PE_parse_boot_argn("data-store-zero-copy", &zero, sizeof zero);
    zeroCopyOn = splitLanes && (zero == 1 || zero == 2) ? zero : 0;
    splitPages = pages;
    IOLog("NativeRamBlock: Data split armed: up to %u commands of %u KiB in flight for one request at a time, %u such requests at once\n",
          splitLanes, pages * 4, splitSets);
  }
  // Default off. The pipeline needs concurrent admission (a request with its own stage and range), the write-back fences, and
  // two stages that never hold a pending write. data-store-pipeline=0 only registers the live switch.
  if (pipeArg) {
    if (arm && writeBack && queueRequest != 1 && count >= 3 &&
        (pipelineOps = static_cast<struct native_ufs_store_op *>(IOMallocZero(sizeof(struct native_ufs_store_op) * DirectAdmission::kMaxDepth)))) {
      pipelineMax = count - 2;
      pipeline.limit = pipeRequest > pipelineMax ? pipelineMax : pipeRequest;
      IOLog("NativeRamBlock: Data write pipeline: up to %u cached writes of one stage in flight past their completion (live "
            "limit 0..%u)\n", pipeline.limit, pipelineMax);
    } else {
      IOLog("NativeRamBlock: data-store-pipeline needs data-store-concurrent=1|2 and data-store-write-back=1 without "
            "data-store-queue=1; not armed\n");
    }
  }
  if (arm && queueRequest != 1) {
    uint32_t largeRequest = daily.asyncLarge;
    PE_parse_boot_argn("data-store-async-large", &largeRequest, sizeof largeRequest);
    if (largeRequest) configureLarge(largeRequest);
  }
  if (directFailed) writeState.fail();  // a prepublication flatten may have failed
  __atomic_store_n(&commitGate, lock, __ATOMIC_RELEASE);
  if (arm && !startParallel) IOLog("NativeRamBlock: Data concurrency armed at depth %u; starting in single-gate mode\n", count);
  uint32_t queue = 0;
  if (PE_parse_boot_argn("data-store-queue", &queue, sizeof queue) && queue == 1) configureAsync();
}

// Called with the gate before publication. Bound writers to the ordinary UFS
// slots minus one, when possible, and give reads their own workers and stages.
void NativeRamBlock::configureAsync()
{
  if (!concurrentArmed || admission.depth < 2) {
    IOLog("NativeRamBlock: Data queue requires armed concurrency and at least two stages\n");
    return;
  }
  void *storage = IOMalloc(sizeof(AsyncQueue));
  if (!storage) {
    IOLog("NativeRamBlock: Data queue record allocation failed\n");
    return;
  }
  async = new (storage) AsyncQueue;
  async->initialize();
  auto launch = [&](void (*entry)(void *, wait_result_t)) {
    thread_t thread;
    retain();
    if (kernel_thread_start(entry, this, &thread) != KERN_SUCCESS) {
      release();
      return false;
    }
    thread_deallocate(thread);
    return true;
  };
  const unsigned slots = native_ufs_store_data_slots();
  const unsigned maxReaders = IOMin(slots, (admission.depth + 1) / 2);
  unsigned readers = 0, writers = 0;
  if (launch(completionWorker)) {
    while (readers < maxReaders && launch(readWorker)) ++readers;
    if (readers) {
      const unsigned maxWriters = IOMin(admission.depth - readers, slots > 1 ? slots - 1 : 1);
      while (writers < maxWriters && launch(writeWorker)) ++writers;
    }
  }
  if (!readers || !writers) {
    asyncEnding = true;
    DirectEnv{*this}.wake();
    IOLog("NativeRamBlock: Data queue worker startup failed\n");
    return;
  }
  asyncStages[0] = (1U << readers) - 1;
  asyncStages[1] = ((1U << writers) - 1) << readers;
  asyncEnabled = true;
  IOLog("NativeRamBlock: Data queue armed: %u read workers, %u write workers, %u UFS data slots\n", readers, writers, slots);
}

IOReturn NativeRamBlock::submitAsync(DirectEnv &env, IOMemoryDescriptor *buffer, uint64_t offset, uint64_t length, bool force,
                                    const IOStorageCompletion &completion)
{
  const bool write = buffer->getDirection() == kIODirectionOut;
  auto *record = async->reserve(write);
  if (!record) {
    ++queueFull;
    return kIOReturnNoResources;
  }
  retain();
  buffer->retain();
  static_cast<DirectAdmission::Request &>(*record) = DirectAdmission::Request(offset, length, write, writeBack && write && force);
  record->buffer = buffer;
  record->completion = completion;
  record->offset = offset;
  record->length = length;
  record->accepted = mach_absolute_time();
  ++queueAccepted;
  admission.accept(env, *record);
  return kIOReturnSuccess;
}

void NativeRamBlock::readWorker(void *context, wait_result_t) { static_cast<NativeRamBlock *>(context)->runAsync(false); }
void NativeRamBlock::writeWorker(void *context, wait_result_t) { static_cast<NativeRamBlock *>(context)->runAsync(true); }

void NativeRamBlock::runAsync(bool write)
{
  DirectEnv env{*this};
  env.lock();
  while (!asyncEnding) {
    DirectAdmission::Request *range;
    const int slot = admission.dispatch(env, write, asyncStages[write], range);
    if (!range) { env.wait(); continue; }
    auto &record = *static_cast<AsyncQueue::Record *>(range);
    record.started = mach_absolute_time();
    const auto result = executeDirect(env, record, slot, record.buffer, record.offset, record.length);
    record.finished = mach_absolute_time();
    record.actual = result.actual;
    record.status = result.status;
    ++queueFinished;
    queueWaitTicks += record.started - record.accepted;
    queueIOTicks += record.finished - record.started;
    async->complete(record);
    env.wake();
  }
  env.unlock();
  release();
}

void NativeRamBlock::completionWorker(void *context, wait_result_t)
{
  auto &disk = *static_cast<NativeRamBlock *>(context);
  DirectEnv env{disk};
  env.lock();
  for (;;) {
    auto *record = disk.async->nextCompletion();
    if (!record) {
      if (disk.asyncEnding) break;
      env.wait();
      continue;
    }
    disk.queueCompletionTicks += mach_absolute_time() - record->finished;
    ++disk.queueCallbacks;
    env.unlock();
    // Workers can still drain I/O if a completion reenters submission, sync or stop.
    record->completion.action(record->completion.target, record->completion.parameter, record->status, record->actual);
    record->buffer->release();
    disk.release();  // the request's reference; the worker still owns its own
    env.lock();
    disk.async->reclaim(*record);
  }
  env.unlock();
  disk.release();
}

int NativeRamBlock::directModeSysctl(struct sysctl_oid *oid, void *arg, int, struct sysctl_req *req)
{
  auto &disk = *static_cast<NativeRamBlock *>(arg);
  DirectEnv env{disk};
  env.lock();
  int value = disk.admission.parallel;
  env.unlock();
  int error = sysctl_handle_int(oid, &value, 0, req);
  if (error || !req->newptr) return error;
  if (value != 0 && value != 1) return EINVAL;

  env.lock();
  if (!disk.concurrentArmed) error = ENOTSUP;
  else if (!disk.admission.beginFence(env)) error = ENXIO;
  else {
    const bool degraded = __atomic_load_n(&native_data_persist_state, __ATOMIC_RELAXED) == 5;
    if (disk.writeState.failed() || !disk.admission.modeChangeAllowed(value != 0, degraded)) error = EIO;
    else if (disk.admission.parallel != (value != 0)) {
      if (disk.writeBack && disk.writeState.dirty() && !disk.flushWriteBack()) error = EIO;
      else {
        disk.admission.parallel = value != 0;
        disk.admission.peak = 0;
        disk.admission.waits = 0;
        __atomic_store_n(&disk.bitmapPublications, 0, __ATOMIC_RELAXED);
      }
    }
    disk.admission.endFence(env);
  }
  env.unlock();
  return error;
}

int NativeRamBlock::directStatsSysctl(struct sysctl_oid *, void *arg, int, struct sysctl_req *req)
{
  auto &disk = *static_cast<NativeRamBlock *>(arg);
  DirectEnv env{disk};
  env.lock();
  const bool direct = disk.direct, parallel = disk.admission.parallel;
  const uint64_t generation = disk.overlay.generation, boundLba = disk.overlay.boundLba;
  const uint32_t flags = disk.overlay.flags;
  const unsigned depth = parallel ? disk.admission.depth : 1;
  const unsigned peak = disk.admission.peak;
  const uint64_t waits = disk.admission.waits, admits = disk.admission.admits, depthSum = disk.admission.depthSum;
  const uint64_t pubs = __atomic_load_n(&disk.bitmapPublications, __ATOMIC_RELAXED);
  const bool queued = parallel && disk.asyncEnabled;
  const int readers = __builtin_popcount(disk.asyncStages[0]), writers = __builtin_popcount(disk.asyncStages[1]);
  const unsigned pending = disk.admission.queued;
  const unsigned pipeLimit = disk.pipeline.limit, pipePending = disk.pipeline.count, pipePeak = disk.pipeline.peak;
  const unsigned stagesAll = disk.admission.depth, openNowStat = disk.admission.open, reserveNow = disk.admission.reserve;
  const uint64_t smallWaits = disk.admission.smallWaits, reservedTakes = disk.admission.reservedTakes, openChanges = disk.openChanges;
  const uint64_t largeHanded = disk.largeHanded, largeInline = disk.largeInline, largeQueueTicks = disk.largeQueueTicks,
                 largePublishes = disk.largePublishes;
  const unsigned largePeak = disk.largeServingPeak, largeLimitNow = disk.largeLimit;
  const uint64_t pipeIssued = disk.pipeline.issued, pipeReaped = disk.pipeline.reaped, pipeFailures = disk.pipeline.failures;
  const uint64_t accepted = disk.queueAccepted, full = disk.queueFull, queueTicks = disk.queueWaitTicks,
                 finished = disk.queueFinished, callbacks = disk.queueCallbacks, ioTicks = disk.queueIOTicks,
                 callbackTicks = disk.queueCompletionTicks;
  const VolatileStatus vol(disk.vol.resident, disk.pool);
  env.unlock();
  uint32_t ufsSlots = 0, ufsPeak = 0;
  uint64_t ufsWaits = 0;
  if (direct) native_ufs_slot_stats(&ufsSlots, &ufsPeak, &ufsWaits);
  // Read-only qualification evidence from the effective kernel arguments, including the ADT tail.
  char selector[16] = {}, part[32] = {}, root[32] = {}, resetTo[16] = {};
  uint32_t qual = 0, resetAfter = 0;
  PE_parse_boot_arg_str("piano-boot-args", selector, sizeof selector);
  PE_parse_boot_arg_str("data-store-part", part, sizeof part);
  PE_parse_boot_arg_str("native-ufs-root-part", root, sizeof root);
  PE_parse_boot_arg_str("piano-reset-to", resetTo, sizeof resetTo);
  PE_parse_boot_argn("piano-durability", &qual, sizeof qual);
  PE_parse_boot_argn("piano-reset-after", &resetAfter, sizeof resetAfter);
  const bool scratch = !strcmp(part, "linux_rootfs") && !strcmp(root, "linux_rootfs") &&
                       boundLba && bindRequested() == boundLba &&
                       !replaceRequested() && !discardRequested() && !flattenRequested();
  const unsigned state = __atomic_load_n(&native_data_persist_state, __ATOMIC_RELAXED);
  const uint64_t readTicks = __atomic_load_n(&native_ufs_store_rd_ticks, __ATOMIC_RELAXED);
  const uint64_t syncTicks = __atomic_load_n(&native_ufs_store_sync_ticks, __ATOMIC_RELAXED);
  auto us = [](uint64_t ticks) { uint64_t ns = 0; absolutetime_to_nanoseconds(ticks, &ns); return ns / 1000; };
  char line[PIANO_DATA_IO_LINE_MAX];
  // Format and argument order: DataIoLine.h (store_state is the last field; Test/dataio.cpp mirrors the argument types).
  snprintf(line, sizeof(line), PIANO_DATA_IO_FORMAT,
           parallel ? "concurrent" : direct ? "single-gate" : "volatile", depth, peak, waits, pubs,
           disk.writeBack, disk.writeState.dirty(), __atomic_load_n(&disk.fuaWrites, __ATOMIC_RELAXED),
           __atomic_load_n(&disk.cachedWrites, __ATOMIC_RELAXED), __atomic_load_n(&disk.fuaTicks, __ATOMIC_RELAXED),
           __atomic_load_n(&disk.cachedTicks, __ATOMIC_RELAXED), __atomic_load_n(&disk.flushes, __ATOMIC_RELAXED),
           __atomic_load_n(&disk.barriers, __ATOMIC_RELAXED), __atomic_load_n(&disk.forcedWrites, __ATOMIC_RELAXED),
           queued, readers, writers, pending, accepted, full, finished, callbacks, queueTicks, ioTicks, callbackTicks,
           ufsSlots, ufsPeak, ufsWaits,
           disk.batch.armed(), disk.batch.pendingPages(), __atomic_load_n(&disk.batch.batches, __ATOMIC_RELAXED),
           __atomic_load_n(&disk.batch.publishedBlocks, __ATOMIC_RELAXED),
           __atomic_load_n(&disk.batch.publishedPages, __ATOMIC_RELAXED), __atomic_load_n(&disk.batchLimitFlushes, __ATOMIC_RELAXED),
           disk.splitLanes, __atomic_load_n(&disk.splitRequests, __ATOMIC_RELAXED),
           __atomic_load_n(&disk.splitCommands, __ATOMIC_RELAXED), admits, depthSum,
           pipeLimit, disk.pipelineMax, pipeIssued, pipeReaped, pipePending, pipePeak, pipeFailures,
           disk.sizeHist[0][0], disk.sizeHist[0][1], disk.sizeHist[0][2], disk.sizeHist[0][3], disk.sizeHist[0][4],
           disk.sizeHist[0][5], disk.sizeHist[0][6], disk.sizeHist[0][7],
           disk.sizeHist[1][0], disk.sizeHist[1][1], disk.sizeHist[1][2], disk.sizeHist[1][3], disk.sizeHist[1][4],
           disk.sizeHist[1][5], disk.sizeHist[1][6], disk.sizeHist[1][7], readTicks, syncTicks,
           !strcmp(selector, "ram"), qual == 1, scratch, &native_ufs_store_mode ? native_ufs_store_mode() : 0,
           state, native_data_persist_first_lba,
           native_data_persist_pages, boundLba, generation, flags, persist::seedTag(disk.seedHash),
           native_data_persist_store_tag, __atomic_load_n(&native_data_persist_errors, __ATOMIC_RELAXED),
           resetAfter, !strcmp(resetTo, "bootloader"),
           __atomic_load_n(&native_ufs_store_rd_ops, __ATOMIC_RELAXED), us(readTicks),
           __atomic_load_n(&native_ufs_store_wr_ops, __ATOMIC_RELAXED),
           us(__atomic_load_n(&native_ufs_store_wr_ticks, __ATOMIC_RELAXED)),
           __atomic_load_n(&native_ufs_store_sync_ops, __ATOMIC_RELAXED), us(syncTicks),
           us(__atomic_load_n(&native_ufs_store_max_ticks, __ATOMIC_RELAXED)),
           stagesAll, openNowStat, disk.depthPoll, disk.depthLive, reserveNow, smallWaits, reservedTakes, openChanges,
           direct ? native_ufs_irq_active() : -1, __atomic_load_n(&disk.splitLimit, __ATOMIC_RELAXED), disk.splitSets,
           __atomic_load_n(&disk.splitActivePeak, __ATOMIC_RELAXED), largeLimitNow, disk.largeWorkers, largeHanded, largeInline,
           us(largeQueueTicks), largePeak, largePublishes, __atomic_load_n(&disk.zeroCopyOn, __ATOMIC_RELAXED),
           __atomic_load_n(&disk.zeroCopyCommands, __ATOMIC_RELAXED),
           vol.pages, vol.pages / 256, vol.held, vol.peak, vol.budget, vol.unmapped, vol.noSpace, vol.noMemory,
           vol.waits, vol.failures, vol.ready, vol.reserve, vol.fallbacks, vol.exhausted, state);
  return SYSCTL_OUT(req, line, strlen(line) + 1);
}

void NativeRamBlock::registerDirectSysctls()
{
  // Assign the handler and parent at run time for arm64e pointer authentication.
  auto install = [this](struct sysctl_oid &oid, const char *name, uint32_t kind, const char *fmt, const char *desc,
                        int (*handler)(struct sysctl_oid *, void *, int, struct sysctl_req *)) {
    oid.oid_parent = &sysctl__machdep_children;
    oid.oid_number = OID_AUTO;
    oid.oid_kind = static_cast<int>(kind | CTLFLAG_OID2 | CTLFLAG_LOCKED);
    oid.oid_arg1 = this;
    oid.oid_name = name;
    oid.oid_handler = handler;
    oid.oid_fmt = fmt;
    oid.oid_descr = desc;
    oid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&oid);
  };
  if (commitGate)
    install(modeOid, "piano_data_concurrent", CTLTYPE_INT | CTLFLAG_RW, "I", "Direct Data mode (boot opt-in required)",
            directModeSysctl);
  install(statsOid, "piano_data_io", CTLTYPE_STRING | CTLFLAG_RD, "A", "Direct Data I/O mode and counters",
          directStatsSysctl);
  if (pipelineMax) {
    install(pipelineOid, "piano_data_pipeline", CTLTYPE_INT | CTLFLAG_RW, "I", "Data write pipeline limit (boot opt-in required)",
            pipelineSysctl);
    pipelineSysctlRegistered = true;
  }
  if (commitGate && concurrentArmed && !asyncEnabled) {
    install(depthOid, "piano_data_depth", CTLTYPE_INT | CTLFLAG_RW, "I", "Data stages admitting at once (0: by completion mode)",
            depthSysctl);
    depthSysctlRegistered = true;
  }
  if (largeWorkers) {
    install(largeOid, "piano_data_async_large", CTLTYPE_INT | CTLFLAG_RW, "I", "Data async large-request workers in use",
            largeSysctl);
    largeSysctlRegistered = true;
  }
  if (splitSets > 1) {
    install(splitOid, "piano_data_split_streams", CTLTYPE_INT | CTLFLAG_RW, "I", "Data requests that may split at once",
            splitSysctl);
    splitSysctlRegistered = true;
  }
  if (splitSets) {
    install(zeroCopyOid, "piano_data_zero_copy", CTLTYPE_INT | CTLFLAG_RW, "I", "Data split runs straight to the client's pages",
            zeroCopySysctl);
    zeroCopySysctlRegistered = true;
  }
  sysctlsRegistered = true;
}

IOReturn NativeRamBlock::doSynchronizeCache()
{
  return synchronizeDirect(0);
}

bool NativeRamBlock::flushWriteBack()
{
  struct Store {
    NativeRamBlock &disk;
    bool sync() { return native_ufs_store_sync(); }
    // One bitmap block of a batch, with FUA, from the private snapshot page (BatchPublish.h step 3).
    bool publish(uint64_t block, const uint8_t *snapshot) {
      bool live = false;
      const uint64_t start = mach_absolute_time();
      const bool ok = native_ufs_store_write_tracked(block, 1, snapshot, &live);
      __atomic_fetch_add(&disk.fuaWrites, 1, __ATOMIC_RELAXED);
      __atomic_fetch_add(&disk.fuaTicks, mach_absolute_time() - start, __ATOMIC_RELAXED);
      if (live) disk.batchSnapshotLive = true;
      if (ok) __atomic_fetch_add(&disk.bitmapPublications, 1, __ATOMIC_RELAXED);
      return ok;
    }
  } store{*this};
  // A failed store keeps trying to sync cached data; it never publishes (DirectWriteState::flush).
  if (writeState.failed() && !writeState.cachedData()) return false;
  __atomic_fetch_add(&flushes, 1, __ATOMIC_RELAXED);
  const bool ok = writeState.flush(store, [&] {
    return batch.armed() && !batchSnapshotLive && batch.publish(overlay, store, batchSnapshot);
  });
  if (batch.armed()) __atomic_store_n(&native_data_persist_present, overlay.present, __ATOMIC_RELAXED);
  if (ok) {
    __atomic_fetch_add(&native_data_persist_syncs, 1, __ATOMIC_RELAXED);
    return true;
  }
  __atomic_store_n(&native_data_persist_state, 5, __ATOMIC_RELAXED);
  __atomic_fetch_add(&native_data_persist_errors, 1, __ATOMIC_RELAXED);
  IOLog("NativeRamBlock: Data write-back cache sync failed\n");
  return false;
}

// data-store-batch-publish: the writer that takes the pending pages to the limit publishes the batch before it completes. Entered
// with the gate and without a stage; the fence drains every admitted request, so the sync covers all the batch's data.
void NativeRamBlock::publishDue(DirectEnv &env)
{
  if (!admission.beginFence(env)) return;
  if (batch.due() && !admission.held) {
    __atomic_fetch_add(&batchLimitFlushes, 1, __ATOMIC_RELAXED);
    flushWriteBack();
  }
  admission.endFence(env);
}

IOReturn NativeRamBlock::synchronizeDirect(IOOptionBits options)
{
  if (!gate) return kIOReturnNotReady;
  DirectEnv env{*this};
  env.lock();
  // With a single gate, taking it drains the writer in progress. Its FUA
  // writes are already durable, so an extra device flush is unnecessary.
  if (!commitGate) {
    const IOReturn status = !online ? kIOReturnNotReady : directFailed ? kIOReturnIOError : kIOReturnSuccess;
    env.unlock();
    return status;
  }
  if (!admission.beginFence(env)) { env.unlock(); return kIOReturnNotReady; }
  if (options & kIOStorageSynchronizeOptionBarrier) __atomic_fetch_add(&barriers, 1, __ATOMIC_RELAXED);
  const bool ok = writeBack ? writeState.fence(admission.held, [this] { return flushWriteBack(); }) : !writeState.failed();
  admission.endFence(env);
  env.unlock();
  return ok ? kIOReturnSuccess : kIOReturnIOError;
}

// Entered with gate held. Both completion and release run without driver locks.
IOReturn NativeRamBlock::serveExperiment(IOMemoryDescriptor *buffer, uint64_t offset, uint64_t bytes, bool force,
                                      IOStorageCompletion *completion)
{
  DirectEnv env{*this};
  retain();
  buffer->retain();
  const bool write = buffer->getDirection() == kIODirectionOut;
  DirectAdmission::Request request(offset, bytes, write, writeBack && write && force);
  request.small = bytes <= static_cast<uint64_t>(kDirectStagePages) * persist::kBlock;
  refreshOpen(env);
  const int slot = admission.take(env, request);
  if (slot == DirectAdmission::kOffline) {
    env.unlock();
    buffer->release();
    release();
    return kIOReturnNotReady;
  }
  DirectAdmission::Request *owner = &request;
  // data-store-async-large: a free worker serves a request larger than one stage; the caller returns now.
  if (slot >= 0 && largeWorkers && !request.small && !request.exclusive && !asyncEnabled) {
    // ufs-qos: only with a lane set for it. A worker that served an unsplit 512 KiB read-ahead ran its four 128 KiB commands one
    // after another, slower than the caller would have (the tablet's 11-29 cold-read rows: 286 us per command against 128).
    int reserved = -1;
    if (largeFree && largeQueued + largeServing < largeLimit && splitLanes > 1 && (reserved = splitTake()) >= 0) {
      LargeJob &job = *largeFree;
      largeFree = job.next;
      job.request = request;
      job.request.next = nullptr;
      admission.rebind(static_cast<unsigned>(slot), job.request);
      job.buffer = buffer;
      job.completion = *completion;
      job.offset = offset;
      job.bytes = bytes;
      job.slot = slot;
      job.splitSet = reserved;
      job.queued = mach_absolute_time();
      job.next = nullptr;
      if (largeTail) largeTail->next = &job; else largeHead = &job;
      largeTail = &job;
      ++largeQueued;
      ++largeHanded;
      IOLockWakeup(gate, &largeHead, true);
      env.unlock();
      return kIOReturnSuccess;   // the buffer and this disk stay retained until the worker has completed the request
    }
    ++largeInline;
  }
  if (slot >= 0 && pipeline.armed() && write && !request.exclusive && writeBack && !asyncEnabled &&
      DirectPipeline::fits(offset, bytes, stages[slot].pages)) {
    const int piped = pipelineWrite(env, request, static_cast<unsigned>(slot), buffer, bytes);
    if (piped == 1) {
      env.unlock();
      completion->action(completion->target, completion->parameter, kIOReturnSuccess, bytes);
      buffer->release();
      release();
      return kIOReturnSuccess;
    }
    if (piped == 2) owner = &pipeline.entry[slot].request;   // adopted, not started: the ordinary path with the pipeline's record
  }
  const auto result = executeDirect(env, *owner, slot, buffer, offset, bytes);
  env.unlock();
  completion->action(completion->target, completion->parameter, result.status, result.actual);
  buffer->release();
  release();
  return kIOReturnSuccess;
}

// data-store-pipeline (PipelineDirect.h): the store side of a pipelined write and of its collection.
struct NativeRamBlock::PipelineOps {
  NativeRamBlock &disk;
  IOMemoryDescriptor *buffer = nullptr;   // submit only
  bool broken() const { return disk.writeState.failed(); }
  bool present(uint64_t page) const { return directPagePresent(disk.overlay, page); }
  bool batching() const { return disk.batch.armed(); }
  int begin(unsigned slot, uint64_t first, uint32_t pages) {
    const uint64_t bytes = static_cast<uint64_t>(pages) * 4096;
    if (!buffer || buffer->readBytes(0, disk.stages[slot].data, bytes) != bytes) return 0;
    disk.writeState.markCached();   // before submission, as every cached write
    // flag 8 (ufs-defaults): detached: nobody waits for this command until it is reaped (auto spin's "in flight" leaves it out)
    return native_ufs_store_begin(persist::pageBlock(disk.overlay.pages, first), pages, disk.stages[slot].data, 1 | 8,
                                  &disk.pipelineOps[slot]);
  }
  bool end(unsigned slot, bool *live) {
    const bool ok = native_ufs_store_end(&disk.pipelineOps[slot], live);
    __atomic_fetch_add(&disk.cachedWrites, 1, __ATOMIC_RELAXED);
    return ok;
  }
  void note(uint64_t first, uint32_t pages) { disk.batch.note(disk.overlay, disk.writeState, first, pages); }
  void failed() {
    disk.writeState.fail();
    __atomic_store_n(&native_data_persist_state, 5, __ATOMIC_RELAXED);
    __atomic_fetch_add(&native_data_persist_errors, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&native_ram_block_failures, 1, __ATOMIC_RELAXED);
  }
};

// Entered and left with the gate; `request` is active on `slot`, a non-forced write of whole pages that fits the stage.
// DirectPipeline::submit's result.
int NativeRamBlock::pipelineWrite(DirectEnv &env, DirectAdmission::Request &request, unsigned slot, IOMemoryDescriptor *buffer,
                                  uint64_t bytes)
{
  PipelineOps ops{*this, buffer};
  const int piped = pipeline.submit(env, admission, ops, slot, request);
  if (piped != 1) return piped;
  directWriteAccounting(bytes, true);
  __atomic_fetch_add(&native_ram_block_writes, 1, __ATOMIC_RELAXED);
  // The fence of a due publication reaps this entry with every other one before its sync.
  if (batch.armed() && batch.due()) publishDue(env);
  return 1;
}

// With the gate (released while the command is awaited): collect the oldest pending pipelined write.
bool NativeRamBlock::reapPending(DirectEnv &env)
{
  PipelineOps ops{*this};
  return pipeline.reap(env, admission, ops);
}

// UniXNU-piano 2026-11-29 (ufs-slots): the stages that admit now. machdep.piano_data_depth fixes them; else all of them while NativeUfs's
// completion waits sleep on its interrupt, and data-store-depth-poll of them while they poll (a polled command holds a core).
unsigned NativeRamBlock::openNow() const
{
  const unsigned stagesNow = admission.depth;
  const bool sleeps = !depthLive && stagesNow > depthPoll && native_ufs_irq_active();
  return directOpenStages(stagesNow, depthLive, depthPoll, sleeps);
}

// With the gate: the open stages, their small-request reserve and the pipeline's room follow openNow(); waiters look again when
// more stages open.
void NativeRamBlock::refreshOpen(DirectEnv &env)
{
  if (!admission.depth) return;
  const unsigned open = openNow();
  const unsigned keep = directSmallReserve(open, smallReserve);
  if (open == admission.open && (open > keep ? keep : open - 1) == admission.reserve) return;
  const bool wider = open > admission.open;
  admission.setOpen(open, keep);
  pipeline.room = open >= 3 ? open - 2 : 0;
  ++openChanges;
  if (wider && admission.waiting) env.wake();
}

int NativeRamBlock::depthSysctl(struct sysctl_oid *oid, void *arg, int, struct sysctl_req *req)
{
  auto &disk = *static_cast<NativeRamBlock *>(arg);
  DirectEnv env{disk};
  env.lock();
  int value = static_cast<int>(disk.depthLive);
  const unsigned stagesNow = disk.admission.depth;
  env.unlock();
  const int error = sysctl_handle_int(oid, &value, 0, req);
  if (error || !req->newptr) return error;
  if (value < 0 || static_cast<unsigned>(value) > stagesNow) return EINVAL;
  env.lock();
  disk.depthLive = static_cast<unsigned>(value);
  disk.refreshOpen(env);
  disk.admission.peak = disk.admission.inflight;
  env.unlock();
  return 0;
}

// data-store-split-streams: a free lane set for one splitting request, or -1 (the request runs its runs one after another).
int NativeRamBlock::splitTake()
{
  for (;;) {
    const uint32_t busy = __atomic_load_n(&splitSetBusy, __ATOMIC_ACQUIRE);
    const unsigned sets = __atomic_load_n(&splitLimit, __ATOMIC_RELAXED);
    const uint32_t avail = ((1U << sets) - 1) & ~busy & ~__atomic_load_n(&splitSetQuarantined, __ATOMIC_ACQUIRE);
    if (!avail) return -1;
    const int set = __builtin_ctz(avail);
    uint32_t expected = busy;
    if (__atomic_compare_exchange_n(&splitSetBusy, &expected, busy | (1U << set), false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
      const unsigned active = __atomic_add_fetch(&splitActive, 1U, __ATOMIC_RELAXED);
      unsigned peak = __atomic_load_n(&splitActivePeak, __ATOMIC_RELAXED);
      while (active > peak && !__atomic_compare_exchange_n(&splitActivePeak, &peak, active, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
      return set;
    }
  }
}
// A command that may still own a stage: that set is never lent again (the request's own stage is quarantined by admission).
void NativeRamBlock::splitGive(int set, bool live)
{
  __atomic_sub_fetch(&splitActive, 1U, __ATOMIC_RELAXED);
  if (live) __atomic_or_fetch(&splitSetQuarantined, 1U << set, __ATOMIC_ACQ_REL);
  __atomic_and_fetch(&splitSetBusy, ~(1U << set), __ATOMIC_ACQ_REL);
}

// data-store-async-large=K: K worker threads (at most kLargeJobs), each serving one handed-off request at a time.
void NativeRamBlock::configureLarge(unsigned workers)
{
  if (workers > kLargeJobs) workers = kLargeJobs;
  for (unsigned k = 0; k < kLargeJobs; ++k) { largeJobs[k].next = largeFree; largeFree = &largeJobs[k]; }
  unsigned started = 0;
  for (; started < workers; ++started) {
    thread_t thread;
    retain();
    if (kernel_thread_start(largeWorker, this, &thread) != KERN_SUCCESS) { release(); break; }
    thread_deallocate(thread);
  }
  largeWorkers = largeLimit = started;
  IOLog("NativeRamBlock: Data async large requests: %u workers serve requests above %u KiB, the caller returns at once (data-store-async-large)\n",
        started, kDirectStagePages * 4);
}

// machdep.piano_data_async_large (0..the workers started: how many may take requests; 0 = every request in its caller as before) and
// machdep.piano_data_split_streams (1..the lane sets: how many requests may split at once), for a same-boot A/B.
int NativeRamBlock::largeSysctl(struct sysctl_oid *oid, void *arg, int, struct sysctl_req *req)
{
  auto &disk = *static_cast<NativeRamBlock *>(arg);
  DirectEnv env{disk};
  env.lock();
  int value = static_cast<int>(disk.largeLimit);
  env.unlock();
  const int error = sysctl_handle_int(oid, &value, 0, req);
  if (error || !req->newptr) return error;
  if (value < 0 || static_cast<unsigned>(value) > disk.largeWorkers) return EINVAL;
  env.lock();
  disk.largeLimit = static_cast<unsigned>(value);   // requests already handed off are served; a lower limit takes no new ones
  disk.largeServingPeak = disk.largeServing;
  env.unlock();
  return 0;
}
int NativeRamBlock::zeroCopySysctl(struct sysctl_oid *oid, void *arg, int, struct sysctl_req *req)
{
  auto &disk = *static_cast<NativeRamBlock *>(arg);
  int value = static_cast<int>(__atomic_load_n(&disk.zeroCopyOn, __ATOMIC_RELAXED));
  const int error = sysctl_handle_int(oid, &value, 0, req);
  if (error || !req->newptr) return error;
  if (value < 0 || value > 2) return EINVAL;
  __atomic_store_n(&disk.zeroCopyOn, static_cast<uint32_t>(value), __ATOMIC_RELAXED);   // requests already splitting finish as they started
  return 0;
}
int NativeRamBlock::splitSysctl(struct sysctl_oid *oid, void *arg, int, struct sysctl_req *req)
{
  auto &disk = *static_cast<NativeRamBlock *>(arg);
  int value = static_cast<int>(__atomic_load_n(&disk.splitLimit, __ATOMIC_RELAXED));
  const int error = sysctl_handle_int(oid, &value, 0, req);
  if (error || !req->newptr) return error;
  if (value < 1 || static_cast<unsigned>(value) > disk.splitSets) return EINVAL;
  __atomic_store_n(&disk.splitLimit, static_cast<unsigned>(value), __ATOMIC_RELAXED);   // sets in use finish as they are
  __atomic_store_n(&disk.splitActivePeak, __atomic_load_n(&disk.splitActive, __ATOMIC_RELAXED), __ATOMIC_RELAXED);
  return 0;
}

void NativeRamBlock::largeWorker(void *context, wait_result_t) { static_cast<NativeRamBlock *>(context)->runLarge(); }

void NativeRamBlock::runLarge()
{
  DirectEnv env{*this};
  env.lock();
  for (;;) {
    LargeJob *job = largeHead;
    if (!job) {
      if (largeEnding) break;
      IOLockSleep(gate, &largeHead, THREAD_UNINT);
      continue;
    }
    largeHead = job->next;
    if (!largeHead) largeTail = nullptr;
    --largeQueued;
    if (++largeServing > largeServingPeak) largeServingPeak = largeServing;
    largeQueueTicks += mach_absolute_time() - job->queued;
    const IOStorageCompletion done = job->completion;
    IOMemoryDescriptor *buffer = job->buffer;
    // Entered and left with the gate; the job's request is active on its stage until executeDirect gives both back.
    const auto result = executeDirect(env, job->request, job->slot, buffer, job->offset, job->bytes, false, job->splitSet);
    job->next = largeFree;
    largeFree = job;
    --largeServing;
    // A due batch publication, only where its fence cannot wait for a request queued for a worker: nothing queued, admission open.
    if (batch.armed() && batch.due() && !largeHead && !admission.fenced && !admission.held) {
      ++largePublishes;
      publishDue(env);
    }
    env.unlock();
    done.action(done.target, done.parameter, result.status, result.actual);
    buffer->release();
    release();   // the request's reference (serveExperiment)
    env.lock();
  }
  env.unlock();
  release();     // the worker's own
}

int NativeRamBlock::pipelineSysctl(struct sysctl_oid *oid, void *arg, int, struct sysctl_req *req)
{
  auto &disk = *static_cast<NativeRamBlock *>(arg);
  DirectEnv env{disk};
  env.lock();
  int value = static_cast<int>(disk.pipeline.limit);
  env.unlock();
  const int error = sysctl_handle_int(oid, &value, 0, req);
  if (error || !req->newptr) return error;
  if (value < 0 || static_cast<unsigned>(value) > disk.pipelineMax) return EINVAL;
  // Lowering the limit starts no new pending write; the ones in flight are reaped by the next request or fence as always.
  env.lock();
  disk.pipeline.limit = static_cast<unsigned>(value);
  env.unlock();
  return 0;
}

// Enter and leave with the gate. A parallel request owns its range and stage
// while the gate is released for I/O, and gives both back before completion.
NativeRamBlock::DirectResult NativeRamBlock::executeDirect(DirectEnv &env, DirectAdmission::Request &request,
                                                           int slot, IOMemoryDescriptor *buffer,
                                                           uint64_t offset, uint64_t bytes, bool publish, int splitPreset)
{
  const bool serial = slot == DirectAdmission::kSerial, write = request.write;
  if (slot >= 0) env.unlock();

  struct BufferOps {
    IOMemoryDescriptor *buffer;
    uint64_t read(uint64_t at, void *p, uint64_t n) { return buffer->readBytes(at, p, n); }
    uint64_t copy(uint64_t at, const void *p, uint64_t n) { return buffer->writeBytes(at, p, n); }
  } bops{buffer};
  struct TrackedStore {
    NativeRamBlock &disk;
    bool writeRequest, serial, liveDMA = false, liveBitmap = false;
    bool read(uint64_t block, uint32_t n, void *dst) {
      __atomic_fetch_add(&native_data_persist_loaded, n, __ATOMIC_RELAXED);
      const bool preferred = disk.asyncEnabled && !serial && !writeRequest;
      const bool ok = preferred ? native_ufs_store_read_queued(block, n, dst, &liveDMA)
                                : native_ufs_store_read_tracked(block, n, dst, &liveDMA);
      if (!ok && (writeRequest || disk.writeBack)) disk.writeState.fail();
      return ok;
    }
    bool write(uint64_t block, uint32_t n, const void *src) {
      if (disk.writeState.failed()) return false;
      const uint64_t start = mach_absolute_time();
      const bool ok = native_ufs_store_write_tracked(block, n, src, &liveDMA);
      __atomic_fetch_add(&disk.fuaWrites, 1, __ATOMIC_RELAXED);
      __atomic_fetch_add(&disk.fuaTicks, mach_absolute_time() - start, __ATOMIC_RELAXED);
      if (!ok) disk.writeState.fail();
      if (serial && !disk.largeDirectIO && block <= persist::bitmapBlocks(disk.overlay.pages)) {
        liveBitmap = liveDMA;
        if (ok) __atomic_fetch_add(&disk.bitmapPublications, 1, __ATOMIC_RELAXED);
      }
      return ok;
    }
    bool writeCached(uint64_t block, uint32_t n, const void *src) {
      if (disk.writeState.failed()) return false;
      disk.writeState.markCached();
      const uint64_t start = mach_absolute_time();
      const bool ok = native_ufs_store_write_cached_tracked(block, n, src, &liveDMA);
      __atomic_fetch_add(&disk.cachedWrites, 1, __ATOMIC_RELAXED);
      __atomic_fetch_add(&disk.cachedTicks, mach_absolute_time() - start, __ATOMIC_RELAXED);
      if (!ok) disk.writeState.fail();
      return ok;
    }
    void published(uint64_t present) {
      __atomic_store_n(&native_data_persist_present, present, __ATOMIC_RELAXED);
      __atomic_fetch_add(&disk.bitmapPublications, 1, __ATOMIC_RELAXED);
    }
    // SplitDirect.h's halves. `ops` is the disk's, lent to the one request that splits.
    struct native_ufs_store_op *ops = nullptr;
    // UniXNU-piano 2026-11-29 (ufs-slots): a lane started while another of this request is in flight is a spare command (flag 4):
    // NativeUfs starts it only while more than native-ufs-slot-reserve slots are free.
    unsigned lanesInFlight = 0;
    int beginRead(unsigned lane, uint64_t block, uint32_t n, void *dst) {
      const int started = native_ufs_store_begin(block, n, dst, lanesInFlight ? 4U : 0U, &ops[lane]);
      if (started > 0) {
        ++lanesInFlight;
        __atomic_fetch_add(&native_data_persist_loaded, n, __ATOMIC_RELAXED);
        __atomic_fetch_add(&disk.splitCommands, 1, __ATOMIC_RELAXED);
      }
      if (started < 0 && (writeRequest || disk.writeBack)) disk.writeState.fail();
      return started;
    }
    bool endRead(unsigned lane) {
      bool live = false;
      if (lanesInFlight) --lanesInFlight;
      const bool ok = native_ufs_store_end(&ops[lane], &live);
      if (live) liveDMA = true;
      if (!ok && (writeRequest || disk.writeBack)) disk.writeState.fail();
      return ok;
    }
    // data-store-zero-copy (SplitDirect.h kDirect): the run's data straight in or out of the request's own pages at byte `at`.
    IOMemoryDescriptor *client = nullptr;
    int beginReadAt(unsigned lane, uint64_t block, uint32_t n, uint64_t at) {
      const int started = native_ufs_store_begin_pages(block, n, client, at, lanesInFlight ? 4U : 0U, &ops[lane]);
      if (started == 1) {
        ++lanesInFlight;
        __atomic_fetch_add(&native_data_persist_loaded, n, __ATOMIC_RELAXED);
        __atomic_fetch_add(&disk.splitCommands, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&disk.zeroCopyCommands, 1, __ATOMIC_RELAXED);
      }
      if (started < 0 && (writeRequest || disk.writeBack)) disk.writeState.fail();
      return started;
    }
    int beginCachedAt(unsigned lane, uint64_t block, uint32_t n, uint64_t at) {
      if (disk.writeState.failed()) return -1;
      disk.writeState.markCached();
      const int started = native_ufs_store_begin_pages(block, n, client, at, lanesInFlight ? 5U : 1U, &ops[lane]);
      if (started == 1) {
        ++lanesInFlight;
        __atomic_fetch_add(&disk.splitCommands, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&disk.zeroCopyCommands, 1, __ATOMIC_RELAXED);
      }
      if (started < 0) disk.writeState.fail();
      return started;
    }
    int beginCached(unsigned lane, uint64_t block, uint32_t n, const void *src) {
      if (disk.writeState.failed()) return -1;
      disk.writeState.markCached();
      const int started = native_ufs_store_begin(block, n, src, lanesInFlight ? 5U : 1U, &ops[lane]);
      if (started > 0) { ++lanesInFlight; __atomic_fetch_add(&disk.splitCommands, 1, __ATOMIC_RELAXED); }
      if (started < 0) disk.writeState.fail();
      return started;
    }
    bool endCached(unsigned lane) {
      bool live = false;
      if (lanesInFlight) --lanesInFlight;
      const bool ok = native_ufs_store_end(&ops[lane], &live);
      __atomic_fetch_add(&disk.cachedWrites, 1, __ATOMIC_RELAXED);
      if (live) liveDMA = true;
      if (!ok) disk.writeState.fail();
      return ok;
    }
  } store{*this, write, serial};

  uint64_t actual = 0;
  bool storeError = false, cachedWrite = false, batchWrite = false;
  if (request.exclusive) {
    __atomic_fetch_add(&forcedWrites, 1, __ATOMIC_RELAXED);
    if (slot != DirectAdmission::kNoStage && writeState.dirty()) flushWriteBack();
  }
  if (slot != DirectAdmission::kNoStage && (!write || !writeState.failed()) &&
      (!serial || !(admission.quarantined & 1))) {
    const Stage &scratch = stages[serial ? 0 : slot];
    CachedOverwrite<TrackedStore> cached{overlay, store};
    cachedWrite = writeBack && cached.eligible(request);
    // Batch mode: every other write (a clear page in its range, or a forced write) is cached data plus live bits, never
    // the bitmap. A forced write then publishes at once, below.
    batchWrite = writeBack && batch.armed() && write && !cachedWrite;
    BatchFirstTouch<TrackedStore> touched{overlay, batch, writeState, store};
    // One request at a time may run several commands in flight: reads, cached overwrites and batch-mode first touches of
    // whole pages. The write-through path (data FUA, then bitmap FUA) never splits.
    uint8_t *lanes[DirectSplit::kMaxLanes] = {scratch.data};
    const uint32_t lanePages = scratch.pages < splitPages ? scratch.pages : splitPages;
    int splitIndex = -1;
    const bool split = splitLanes > 1 && slot >= 0 && !request.exclusive && (!write || cachedWrite || batchWrite) &&
                       !asyncEnabled && DirectSplit::worthwhile(offset, bytes, lanePages, splitLanes) &&
                       (splitIndex = splitPreset >= 0 ? splitPreset : splitTake()) >= 0;
    // ufs-qos: a set reserved at the hand-off that this request turned out not to use goes back.
    if (splitPreset >= 0 && !split) splitGive(splitPreset, false);
    if (split) {
      for (unsigned k = 1; k < splitLanes; ++k) lanes[k] = splitSet[splitIndex]->stages[k - 1].data;
      store.ops = splitSet[splitIndex]->ops;
      store.client = buffer;
      __atomic_fetch_add(&splitRequests, 1, __ATOMIC_RELAXED);
    }
    const uint32_t zeroCopyMode = __atomic_load_n(&zeroCopyOn, __ATOMIC_RELAXED);
    const bool zeroCopy = split && (zeroCopyMode == 2 || (zeroCopyMode == 1 && !write));
    auto serve = [&](const auto &seed) {
      if (zeroCopy && batchWrite)
        return DirectSplit::run<true>(seed, overlay, store, lanes, splitLanes, lanePages, write, offset, bytes, bops, &storeError, touched);
      if (zeroCopy)
        return DirectSplit::run<true>(seed, overlay, store, lanes, splitLanes, lanePages, write, offset, bytes, bops, &storeError, cached);
      if (split && batchWrite)
        return DirectSplit::run(seed, overlay, store, lanes, splitLanes, lanePages, write, offset, bytes, bops, &storeError, touched);
      if (split)
        return DirectSplit::run(seed, overlay, store, lanes, splitLanes, lanePages, write, offset, bytes, bops, &storeError, cached);
      if (cachedWrite)
        return directDiskIOWithPolicy(seed, overlay, store, scratch.data, scratch.pages, write, offset, bytes, bops, &storeError, cached);
      if (batchWrite)
        return directDiskIOWithPolicy(seed, overlay, store, scratch.data, scratch.pages, write, offset, bytes, bops, &storeError, touched);
      if (serial && !largeDirectIO)
        return directDiskIO(seed, overlay, store, scratch.data, scratch.pages, write, offset, bytes, bops, &storeError);
      ConcurrentDirect<DirectEnv, TrackedStore> path{overlay, commits, env, store, scratch.data, serial};
      return directDiskIOWithPolicy(seed, overlay, store, scratch.data, scratch.pages, write, offset, bytes, bops, &storeError, path);
    };
    actual = isBig ? serve(big) : serve(sparse);
    if (split) {
      // A command that may still own a stage: that set's extra stages are never lent again (the request's own stage is
      // quarantined by admission below); with one set the split stays off for the rest of the boot.
      splitGive(splitIndex, store.liveDMA);
    }
    // A forced write is durable when it completes: this request owns the whole disk, so the sync covers its data and
    // the publication its bits.
    if (batchWrite && request.exclusive && actual == bytes && !flushWriteBack()) {
      actual = 0;
      storeError = true;
    }
  }
  if (writeBack && write && actual != bytes) {
    writeState.fail();
    storeError = true;
  }
  if (storeError) {
    __atomic_store_n(&native_data_persist_state, 5, __ATOMIC_RELAXED);
    __atomic_fetch_add(&native_data_persist_errors, 1, __ATOMIC_RELAXED);
  }
  if (write && actual) directWriteAccounting(actual, cachedWrite || batchWrite);
  __atomic_fetch_add(write ? &native_ram_block_writes : &native_ram_block_reads, 1, __ATOMIC_RELAXED);
  const IOReturn status = actual == bytes ? kIOReturnSuccess : kIOReturnIOError;
  if (status) __atomic_fetch_add(&native_ram_block_failures, 1, __ATOMIC_RELAXED);

  if (serial) {
    admission.peak = 1;
    if (store.liveDMA && !store.liveBitmap) admission.quarantined |= 1;
    if (store.liveBitmap) keepLegacyBitmap = true;
    if (write && actual) __atomic_store_n(&native_data_persist_present, overlay.present, __ATOMIC_RELAXED);
  } else if (slot >= 0) {
    env.lock();
    admission.give(env, static_cast<unsigned>(slot), store.liveDMA);
  }
  // A worker of data-store-async-large passes publish false: a fence there could wait for a request queued for that very worker.
  if (publish && batchWrite && batch.due() && slot != DirectAdmission::kNoStage) publishDue(env);
  return {status, actual};
}

IOReturn NativeRamBlock::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
    IOStorageAttributes *attributes, IOStorageCompletion *completion)
{
  if (!buffer || !completion || !completion->action || !count || block >= capacity ||
      count > capacity - block || buffer->getLength() < count * 512 ||
      (buffer->getDirection() != kIODirectionIn && buffer->getDirection() != kIODirectionOut)) return kIOReturnBadArgument;
  if (!gate) return kIOReturnNotReady;
  const uint64_t bytes = count * 512;
  {
    static const uint64_t kEdges[kSizeBins - 1] = {4096, 16384, 65536, 131072, 524288, 1048576, 4194304};
    unsigned bin = 0;
    while (bin < kSizeBins - 1 && bytes > kEdges[bin]) ++bin;
    __atomic_fetch_add(&sizeHist[buffer->getDirection() == kIODirectionOut][bin], 1, __ATOMIC_RELAXED);
  }
  IOLockLock(gate);
  if (commitGate) {
    const bool force = attributes && (attributes->options & kIOStorageOptionForceUnitAccess);
    if (asyncEnabled) {
      DirectEnv env{*this};
      if (admission.online && (admission.fenced || admission.held)) {
        ++admission.waiting;
        ++admission.waits;
        do { env.wait(); } while (admission.online && (admission.fenced || admission.held));
        --admission.waiting;
        env.wake();
      }
      if (!admission.online || admission.parallel) {
        const IOReturn status = admission.online ? submitAsync(env, buffer, block * 512, bytes, force, *completion)
                                                 : kIOReturnNotReady;
        env.unlock();
        return status;
      }
    }
    return serveExperiment(buffer, block * 512, bytes, force, completion);
  }
  // UniXNU-piano: a system sleep holds new requests from the store's sync until the UFS link is back (PowerHold.h).
  while (power.held) { ++powerWaits; IOLockSleep(gate, &power, THREAD_UNINT); }
  if (!online) { IOLockUnlock(gate); return kIOReturnNotReady; }
  uint64_t actual;bool noMemory=false;IOReturn refused=kIOReturnSuccess;
  if(isBig && !direct && !vol.dir) {
    // Before the store is attached (APFS probes the disk for its volume UUID long before the kernel asks for the Data volume, which is what
    // attaches the store) a disk this size is read from its seed alone, and writes wait. (UniXNU-piano publishes the disk only after
    // attachStore, which sets up the volatile disk whenever the store is not open read-write; this stays for a failed allocation.)
    if(buffer->getDirection()==kIODirectionIn) {
      struct SeedReadOps {
        IOMemoryDescriptor *buffer;
        uint64_t copy(uint64_t at,const void *p,uint64_t n){return buffer->writeBytes(at,p,n);}
      } rops={buffer};
      static const uint8_t zero[4096]={};
      uint64_t done=0,offset=block*512;
      while(done<bytes) {
        uint64_t at=offset+done,index=at/4096,skip=at&4095,n=4096-skip;
        if(n>bytes-done)n=bytes-done;
        const uint8_t *page=big.find(index);
        uint64_t got=rops.copy(done,(page?page:zero)+skip,n);
        done+=got;if(got!=n)break;
      }
      __atomic_fetch_add(&native_ram_block_reads,1,__ATOMIC_RELAXED);
      IOReturn early=done==bytes?kIOReturnSuccess:kIOReturnIOError;
      if(early)__atomic_fetch_add(&native_ram_block_failures,1,__ATOMIC_RELAXED);
      IOLockUnlock(gate);
      completion->action(completion->target,completion->parameter,early,done);
      return kIOReturnSuccess;
    }
    IOLockUnlock(gate);return kIOReturnNotReady;
  }
  if(isBig && !direct){
    // Volatile large disk (VolatileDisk.h): the pages written this boot in RAM, every other page from the seed; the store is not used.
    // A write first admits the pages it may take from the pool (VolatilePool.h): refused past the budget, or after kAdmitMs of waiting
    // for the refill thread (the gate released while it sleeps). volatileDiskIO then only takes pages that are there. A refused or
    // short write completes with kIOReturnIOError (EIO), what a disk that could not store the data says, never as written; the reason
    // is in the pool's counts (the status line). 2026-11-12: after kIOReturnNoMemory (ENOMEM) refusals APFS read those blocks back
    // as zeros (container corruption). Under the boot reservation a write never waits; past it the pool's fallbacks (other ranges,
    // smaller chunks) and the 10 s deadline keep a refusal to real exhaustion of memory, or the budget.
    struct VolatileOps {
      IOMemoryDescriptor *buffer;VolatilePool *pool;
      uint8_t *allocate(){return pool->take();}
      uint64_t read(uint64_t at,void *p,uint64_t n){return buffer->readBytes(at,p,n);}
      uint64_t copy(uint64_t at,const void *p,uint64_t n){return buffer->writeBytes(at,p,n);}
    } vops={buffer,&pool};
    bool write=buffer->getDirection()==kIODirectionOut;
    if(write){
      struct AdmitEnv {
        NativeRamBlock *self;uint64_t deadline,offset,length;
        uint64_t need(){return self->online?volatileNeed(self->vol,offset,length):0;}
        void wakeRefill(){IOLockWakeup(self->gate,&self->pool,false);}
        bool sleep(){return IOLockSleepDeadline(self->gate,&self->spareEvent,deadline,THREAD_UNINT)!=THREAD_TIMED_OUT;}
      } env={this,0,block*512,bytes};
      clock_interval_to_deadline(kAdmitMs,kMillisecondScale,&env.deadline);
      VolatileAdmit admit=volatileAdmit(pool,env);
      if(admit!=VolatileAdmit::Ok)refused=kIOReturnIOError;
      if(!online){IOLockUnlock(gate);return kIOReturnNotReady;}   // it may have slept
    }
    actual=refused?0:volatileDiskIO(big,vol,write,block*512,bytes,vops,vops,noMemory);
    if(noMemory){refused=kIOReturnIOError;++pool.refusedNoMemory;}   // a page missing after the admit (a bug): an I/O error as well
    if(refused)IOLockWakeup(gate,&pool,false);   // the status line says it within a second
    if(write)__atomic_fetch_add(&native_ram_block_writes,1,__ATOMIC_RELAXED);
    else __atomic_fetch_add(&native_ram_block_reads,1,__ATOMIC_RELAXED);
    native_ram_block_volatile_bytes=vol.resident;
    native_ram_block_resident_bytes=big.resident+pool.heldBytes();
  }else if(sparse.pages||isBig){
    struct Operations {
      IOMemoryDescriptor *buffer;
      uint8_t *allocate(){return static_cast<uint8_t *>(IOMallocZero(4096));}
      uint64_t read(uint64_t at,void *p,uint64_t n){return buffer->readBytes(at,p,n);}
      uint64_t copy(uint64_t at,const void *p,uint64_t n){return buffer->writeBytes(at,p,n);}
    } ops={buffer};
    bool write=buffer->getDirection()==kIODirectionOut;
    if(direct){
      struct BufferOps {
        IOMemoryDescriptor *buffer;
        uint64_t read(uint64_t at,void *p,uint64_t n){return buffer->readBytes(at,p,n);}
        uint64_t copy(uint64_t at,const void *p,uint64_t n){return buffer->writeBytes(at,p,n);}
      } bops={buffer};
      StoreOps store;bool storeError=false;
      admission.peak = 1;
      store.runtimeBitmap = persist::bitmapBlocks(overlay.pages);
      store.bitmapPublications = &bitmapPublications;
      if(write && directFailed)actual=0;
      else actual=isBig?directDiskIO(big,overlay,store,stages[0].data,kDirectStagePages,write,block*512,bytes,bops,&storeError)
                       :directDiskIO(sparse,overlay,store,stages[0].data,kDirectStagePages,write,block*512,bytes,bops,&storeError);
      if(storeError){
        if(write)directFailed=true;
        native_data_persist_state=5;__atomic_fetch_add(&native_data_persist_errors,1,__ATOMIC_RELAXED);
      }
      if(write && actual){__atomic_fetch_add(&native_data_persist_writes,(actual+4095)/4096,__ATOMIC_RELAXED);__atomic_fetch_add(&native_data_persist_syncs,1,__ATOMIC_RELAXED);native_data_persist_present=overlay.present;}
    } else {
    actual=ramSparseIO(sparse,write,block*512,bytes,ops,noMemory);
    }
    if(!direct && write && actual==bytes && overlay.active && !overlay.readOnly){
      StoreOps store;
      uint8_t *scratch=stages[0].data;
      uint64_t firstPage=block*512/4096,lastPage=(block*512+bytes-1)/4096;
      for(uint64_t i=firstPage;i<=lastPage && overlay.active;){
        uint32_t n=0;
        while(n<kDirectStagePages && i+n<=lastPage && sparse.pages[i+n]){memcpy(scratch+(uint64_t)n*persist::kBlock,sparse.pages[i+n],persist::kBlock);++n;}
        if(!n || !overlay.writeRun(store,i,n,scratch)){persistFailed();break;}
        __atomic_fetch_add(&native_data_persist_writes,n,__ATOMIC_RELAXED);
        __atomic_fetch_add(&native_data_persist_syncs,1,__ATOMIC_RELAXED);   // one run = one durable commit
        native_data_persist_present=overlay.present;
        i+=n;
      }
    }
    if(write)__atomic_fetch_add(&native_ram_block_writes,1,__ATOMIC_RELAXED);
    else __atomic_fetch_add(&native_ram_block_reads,1,__ATOMIC_RELAXED);
    native_ram_block_resident_bytes=isBig?big.resident:sparse.resident;
  }else if (buffer->getDirection() == kIODirectionIn) {
    actual = buffer->writeBytes(0, memory + block * 512, bytes);
    __atomic_fetch_add(&native_ram_block_reads, 1, __ATOMIC_RELAXED);
  } else {
    actual = buffer->readBytes(0, memory + block * 512, bytes);
    __atomic_fetch_add(&native_ram_block_writes, 1, __ATOMIC_RELAXED);
  }
  IOReturn status = refused ? refused : actual == bytes ? kIOReturnSuccess : noMemory ? kIOReturnNoMemory : kIOReturnIOError;
  if (status) __atomic_fetch_add(&native_ram_block_failures, 1, __ATOMIC_RELAXED);
  IOLockUnlock(gate);
  completion->action(completion->target, completion->parameter, status, actual);
  return kIOReturnSuccess;
}

bool NativeRamBlock::closeDirectWrites(DirectEnv &env)
{
  __atomic_store_n(&online, false, __ATOMIC_RELAXED);
  admission.stop(env);
  asyncEnding = true;
  largeEnding = true;
  IOLockWakeup(gate, &largeHead, false);
  env.wake();
  return !writeBack || writeState.finish(admission.held, [this] { return flushWriteBack(); });
}

void NativeRamBlock::systemWillShutdown(IOOptionBits specifier)
{
  if ((specifier == kIOMessageSystemWillPowerOff || specifier == kIOMessageSystemWillRestart) && gate) {
    DirectEnv env{*this};
    env.lock();
    if (writeBack && !closeDirectWrites(env))
      IOLog("NativeRamBlock: shutdown/restart with unconfirmed Data write-back, store degraded\n");
    env.unlock();
  }
  IOBlockStorageDevice::systemWillShutdown(specifier);
}

void NativeRamBlock::stop(IOService *provider)
{
  if (gate) {
    DirectEnv env{*this};
    env.lock();
    if (commitGate) {
      if (!closeDirectWrites(env))
        IOLog("NativeRamBlock: stopped with an unconfirmed Data write-back epoch\n");
    } else if (!storeAttached) {
      // Prevent the publish thread from setting up new admission during an early stop.
      __atomic_store_n(&online, false, __ATOMIC_RELAXED);
    }
    env.unlock();
  }
  if (__atomic_load_n(&powerJoined, __ATOMIC_ACQUIRE)) {
    PMstop();
    __atomic_store_n(&powerJoined, false, __ATOMIC_RELEASE);
  }
  if (gate) {
    IOLockLock(gate);
    __atomic_store_n(&online, false, __ATOMIC_RELAXED);
    if (power.on()) IOLockWakeup(gate, &power, false);   // held requests see !online and fail
    refillStop = true;                                   // the refill thread ends (and releases its reference)
    IOLockWakeup(gate, &pool, false);
    IOLockWakeup(gate, &refillStop, false);              // its backoff
    IOLockWakeup(gate, &spareEvent, false);              // waiting writers see !online and fail
    IOLockUnlock(gate);
  }
  if (sysctlsRegistered) {
    if (commitGate) sysctl_unregister_oid(&modeOid);
    if (pipelineSysctlRegistered) { sysctl_unregister_oid(&pipelineOid); pipelineSysctlRegistered = false; }
    if (depthSysctlRegistered) { sysctl_unregister_oid(&depthOid); depthSysctlRegistered = false; }
    if (largeSysctlRegistered) { sysctl_unregister_oid(&largeOid); largeSysctlRegistered = false; }
    if (splitSysctlRegistered) { sysctl_unregister_oid(&splitOid); splitSysctlRegistered = false; }
    if (zeroCopySysctlRegistered) { sysctl_unregister_oid(&zeroCopyOid); zeroCopySysctlRegistered = false; }
    sysctl_unregister_oid(&statsOid);
    sysctlsRegistered = false;
  }
  IOBlockStorageDevice::stop(provider);
}

// UniXNU-piano: the volatile disk's refill thread (VolatilePool.h volatileRefill): first the boot reservation, then chunks as the
// pool wants them (its reserve, a waiting write's need) up to the budget, all with no lock held: 2 MiB, smaller when those fail, over
// kChunkKinds allocators. The status line at most every 10 s when it changed (also while it backs off), the reservation's once.
void NativeRamBlock::volatileRefillThread(void *argument, wait_result_t)
{
  NativeRamBlock *self = static_cast<NativeRamBlock *>(argument);
  struct Env {
    NativeRamBlock *self;
    bool stopping() { return self->refillStop; }
    void idle() {
      self->volatileReserveShown();
      AbsoluteTime deadline;
      clock_interval_to_deadline(10, kSecondScale, &deadline);
      IOLockSleepDeadline(self->gate, &self->pool, deadline, THREAD_UNINT);
      self->volatileStatus();
    }
    void unlock() { IOLockUnlock(self->gate); }
    void lock() { IOLockLock(self->gate); }
    uint32_t kinds() { return kChunkKinds; }
    uint8_t *allocChunk(uint32_t pages, uint32_t kind) { return volatileAllocChunk(pages, kind); }
    void freeChunk(uint8_t *chunk, uint32_t pages, uint32_t kind) { volatileFreeChunk(chunk, pages, kind); }
    VolatileChunk *allocRecords(uint64_t n) { return static_cast<VolatileChunk *>(IOMallocZero(n * sizeof(VolatileChunk))); }
    void freeRecords(VolatileChunk *records, uint64_t n) { IOFree(records, n * sizeof(VolatileChunk)); }
    void wakeWriters() { IOLockWakeup(self->gate, &self->spareEvent, false); }
    void backoff(uint32_t ms) {   // on an event the writers do not signal: a waiting write cannot turn this into a busy loop
      AbsoluteTime deadline;
      clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
      IOLockSleepDeadline(self->gate, &self->refillStop, deadline, THREAD_UNINT);
      self->volatileStatus();
    }
  } env = { self };
  IOLockLock(self->gate);
  volatileRefill(self->pool, env);
  IOLockUnlock(self->gate);
  self->release();
}

// "NativeRamBlock: volatile: N pages, M MiB resident ..." (called with the gate held, from the refill thread only: never from I/O).
// Only this thread owns the last-reported counters. Sample under the disk gate and release it before consulting the sysctl.
void NativeRamBlock::volatileStatus()
{
  const uint64_t now = mach_absolute_time();
  uint64_t since = 0;
  absolutetime_to_nanoseconds(now - statusAt, &since);
  const uint64_t refusals = pool.refusedNoSpace + pool.refusedNoMemory;
  const bool refused = refusals != refusalsShown;
  const bool moved = vol.resident / 4096 != statusShown;
  const bool first = statusAt == 0;
  if (!refused && !volatileLogDue(true, first, since, moved, false)) return;
  const VolatileStatus sample(vol.resident, pool);
  IOLockUnlock(gate);
  const bool verbose = pianolog::verboseByName();
  if (volatileLogDue(verbose, first, since, moved, refused)) sample.print(IOLog);
  // Advance the old ten-second cadence even when an ordinary sample only went to the sysctl.
  if ((!verbose && refused) || volatileLogDue(true, first, since, moved, refused)) {
    statusAt = now;
    statusShown = sample.pages;
    refusalsShown = refusals;
  }
  IOLockLock(gate);
}

// "NativeRamBlock: volatile: N MiB reserved at start in T ms ..." once, when the boot reservation is complete (called with the gate
// held, from the refill thread).
void NativeRamBlock::volatileReserveShown()
{
  if (reserveShown || !pool.prefilled()) return;
  reserveShown = true;
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time() - refillStartedAt, &ns);
  const uint64_t held = pool.heldBytes() >> 20, chunks = pool.chunkCount, fallbacks = pool.fallbackChunks, failures = pool.chunkFailures;
  IOLockUnlock(gate);
  IOLog("NativeRamBlock: volatile: %llu MiB reserved at start in %llu ms (%llu chunks, %llu of them fallbacks, %llu failed "
        "allocations): writes under it never wait for memory\n", held, ns / 1000000, chunks, fallbacks, failures);
  IOLockLock(gate);
}

// UniXNU-piano: unmap (TRIM, advertised only for the volatile disk): the pages APFS freed go back to the pool. Never allocates.
IOReturn NativeRamBlock::doUnmap(IOBlockStorageDeviceExtent *extents, UInt32 extentsCount, IOStorageUnmapOptions)
{
  if (!gate) return kIOReturnNotReady;
  if (!extents && extentsCount) return kIOReturnBadArgument;
  IOLockLock(gate);
  if (!online || !isBig || direct || !vol.dir || !unmapOn) { IOLockUnlock(gate); return kIOReturnUnsupported; }
  struct Give { VolatilePool *pool; void operator()(uint8_t *page) { pool->give(page); } } give = { &pool };
  for (UInt32 k = 0; k < extentsCount; ++k) {
    const uint64_t first = extents[k].blockStart, count = extents[k].blockCount;
    if (first >= capacity || count > capacity - first) continue;   // outside the disk: nothing to give back
    pool.unmapped += volatileUnmap(vol, first * 512, count * 512, give);
  }
  native_ram_block_volatile_bytes = vol.resident;
  IOLockUnlock(gate);
  return kIOReturnSuccess;
}

// The writable store joins below NativeUfs when the link participates in sleep.
// When the link stays up, write-back joins the root domain for sleep and shutdown.
void NativeRamBlock::joinPower()
{
  if (!gate || __atomic_load_n(&powerJoined, __ATOMIC_ACQUIRE) || !overlay.active || overlay.readOnly) return;
  IOService *parent = native_ufs_power_parent();
  powerViaUfs = parent != nullptr;
  if (!parent && writeBack) parent = getPMRootDomain();
  if (!parent && !writeBack) return;
  IOReturn r = kIOReturnNotReady;
  if (parent) {
    PMinit();
    r = parent->addPowerChild(this);
    if (r == kIOReturnSuccess) r = registerPowerDriver(this, pianopower::powerStates(), pianopower::kStateCount);
  }
  if (r != kIOReturnSuccess) {
    IOLog("NativeRamBlock: Data power registration failed (%#x); write-through only\n", r);
    if (parent) PMstop();
    // Anything already cached (or live but unpublished) is fenced and flushed before the store falls back to write-through:
    // from here on a synchronize no longer flushes.
    DirectEnv env{*this};
    env.lock();
    if (commitGate && admission.beginFence(env)) {
      if (writeState.dirty()) flushWriteBack();
      writeBack = false;
      admission.endFence(env);
    } else {
      writeBack = false;
    }
    env.unlock();
    return;
  }
  __atomic_store_n(&powerJoined, true, __ATOMIC_RELEASE);
  changePowerStateTo(pianopower::kOn);
  if (writeBack) {
    setProperty(kIOBlockStorageDeviceWriteCacheStateKey, kOSBooleanTrue);
    IOLog("NativeRamBlock: Data write-back enabled for already-present pages with sleep and shutdown fences\n");
  }
}

IOReturn NativeRamBlock::setPowerState(unsigned long state, IOService *)
{
  if (!__atomic_load_n(&powerJoined, __ATOMIC_ACQUIRE) || !gate) return kIOPMAckImplied;
  if (commitGate) return experimentPower(state);
  struct Store {
    bool sync() { return native_ufs_store_sync(); }
    void veto(const char *who) { native_ufs_power_veto(who); }
  } store;
  IOLockLock(gate);   // waits for the request in progress: none is half done below
  if (state != pianopower::kOff) powerSeenOn = true;
  if (state == pianopower::kOff && !powerSeenOn) {
    IOLog("NativeRamBlock: power: an off before the first on (not a system sleep): ignored\n");
  } else if (state == pianopower::kOff) {
    const bool wasHeld = power.held;
    const uint64_t t0 = mach_absolute_time();
    const bool held = power.off(store, overlay.active && !overlay.readOnly);
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
    if (!wasHeld && held)
      IOLog("NativeRamBlock: suspend %u: store synced in %llu us (state %u, generation %llu, %llu pages present); new requests held\n",
            power.holds, ns / 1000, native_data_persist_state, overlay.generation, overlay.present);
    else if (!held)
      IOLog("NativeRamBlock: suspend: the store's cache sync FAILED (%llu us): the Data disk keeps running and NativeUfs leaves the "
            "link up for this sleep\n", ns / 1000);
  } else if (power.on()) {
    IOLockWakeup(gate, &power, false);
    IOLog("NativeRamBlock: resume %u: requests released (%llu waits across the sleep)\n", power.holds, powerWaits);
  }
  IOLockUnlock(gate);
  return kIOPMAckImplied;
}

IOReturn NativeRamBlock::experimentPower(unsigned long state)
{
  DirectEnv env{*this};
  env.lock();
  if (!admission.beginFence(env)) { env.unlock(); return kIOPMAckImplied; }

  if (state != pianopower::kOff) {
    powerSeenOn = true;
    admission.held = false;
    if (power.on())
      IOLog("NativeRamBlock: resume %u: Data I/O released (%llu admission waits)\n", power.holds, admission.waits);
  } else if (powerSeenOn && !admission.held) {
    struct Store {
      NativeRamBlock &disk;
      bool sync() {
        if (disk.admission.quarantined) return false;
        if (disk.writeBack) return disk.writeState.fence(false, [this] { return disk.flushWriteBack(); });
        return !disk.writeState.failed() && native_ufs_store_sync();
      }
      void veto(const char *who) {
        if (disk.powerViaUfs) native_ufs_power_veto(who);
        else {
          const IOReturn result = pianopower::cancelSystemSleep(who, "Data store cache sync failed");
          IOLog("NativeRamBlock: sleep cancellation request after Data sync failure: %#x\n", result);
        }
      }
    } store{*this};
    // The fence stays closed across the command, while callers can sleep on the gate.
    env.unlock();
    const uint64_t started = mach_absolute_time();
    const bool held = power.off(store, true);
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - started, &ns);
    env.lock();
    admission.held = held;
    if (held)
      IOLog("NativeRamBlock: suspend %u: Data I/O drained and store synced in %llu us (generation %llu, %llu pages present)\n",
            power.holds, ns / 1000, overlay.generation, overlay.present);
    else
      IOLog("NativeRamBlock: suspend: Data store sync FAILED (%llu us); Data admission reopened\n", ns / 1000);
  }

  admission.endFence(env);
  env.unlock();
  return kIOPMAckImplied;
}

void NativeRamBlock::free()
{
  if (overlayBits && !keepLegacyBitmap) IOFree(overlayBits, persist::bitmapBlocks(sparse.bytes / 4096) * persist::kBlock);
  // A stage the controller may still own stays wired until reboot, like the transport's poisoned slots.
  for (unsigned i = 0; i < DirectAdmission::kMaxDepth; ++i)
    if (!(admission.quarantined & (1U << i))) stages[i].release();
  for (unsigned set = 0; set < kMaxSplitSets; ++set)
    if (splitSet[set] && !(splitSetQuarantined & (1U << set))) {
      for (auto &stage : splitSet[set]->stages) stage.release();
      IOFree(splitSet[set], sizeof(SplitSet));
    }
  if (pipelineOps) IOFree(pipelineOps, sizeof(struct native_ufs_store_op) * DirectAdmission::kMaxDepth);
  if (batch.dirty) IOFree(batch.dirty, DirectBatch::dirtyBytes(batch.blocks));
  if (batchSnapshot && !batchSnapshotLive) IOFreeAligned(batchSnapshot, persist::kBlock);
  if (commitGate) IOLockFree(commitGate);
  if (async) {
    async->~AsyncQueue();
    IOFree(async, sizeof(AsyncQueue));
  }
  // The volatile disk's pages and leaves all live in the pool's chunks (the refill thread, which holds a reference, is gone by now).
  if (pool.chunks) {
    struct Release { void operator()(uint8_t *chunk, uint32_t pages, uint32_t kind) { volatileFreeChunk(chunk, pages, kind); } } release;
    pool.release(release);
    IOFree(pool.chunks, pool.chunkCapacity * sizeof(VolatileChunk));
    pool.chunks = nullptr;
  }
  if (vol.dir) {
    IOFree(vol.dir, VolatileDisk::entries(vol.bytes) * sizeof(uint8_t **));
    vol = {};
  }
  if (isBig) {
    for (uint64_t k = 0; k < big.count; ++k) IOFree(big.page[k], 4096);
    if (big.index) IOFree(big.index, (big.capacity ? big.capacity : 1) * sizeof(uint64_t));
    if (big.page) IOFree(big.page, (big.capacity ? big.capacity : 1) * sizeof(uint8_t *));
    big = {}; isBig = false;
  }
  if (gate) { IOLockFree(gate); gate = nullptr; }
  if(sparse.pages){
    for(uint64_t i=0;i<sparse.bytes/4096;++i)if(sparse.pages[i])IOFree(sparse.pages[i],4096);
    IOFree(sparse.pages,(sparse.bytes/4096)*sizeof(uint8_t *));sparse={};
  }
  // Dense boot allocation and packed input remain owned until reboot.
  IOBlockStorageDevice::free();
}

static int selectVolumeSeed(const char *uuid, dev_t *device, char *path, size_t size,
    uint64_t *seedBase,uint64_t *seedBytes,uint8_t seedDigest[32])
{
  if (!uuid || strlen(uuid) != 36 || !device || !path || size < 6) return 0;
  *device = NODEV;
  path[0] = 0;
  OSDictionary *matching = IOService::serviceMatching("IOMedia");
  OSDictionary *properties = OSDictionary::withCapacity(1);
  OSString *wanted = OSString::withCString(uuid);
  if (!matching || !properties || !wanted) {
    OSSafeReleaseNULL(wanted); OSSafeReleaseNULL(properties); OSSafeReleaseNULL(matching);
    return 0;
  }
  bool ready = properties->setObject("UUID", wanted) && matching->setObject("IOPropertyMatch", properties);
  wanted->release(); properties->release();
  OSIterator *iterator = ready ? IOService::getMatchingServices(matching) : nullptr;
  matching->release();
  if (!iterator) return 0;
  bool selected = false;
  unsigned matches = 0;
  dev_t candidate = NODEV;
  char candidatePath[64] = {};
  uint64_t base=0,bytes=0;uint8_t hash[32]={};
  while (OSObject *object = iterator->getNextObject()) {
    IOService *media = OSDynamicCast(IOService, object);
    if (!media) continue;
    if (++matches != 1) { selected = false; break; }
    OSString *identity = OSDynamicCast(OSString, media->getProperty("UUID"));
    OSString *name = OSDynamicCast(OSString, media->getProperty(kIOBSDNameKey));
    OSNumber *mjr = OSDynamicCast(OSNumber, media->getProperty(kIOBSDMajorKey));
    OSNumber *mnr = OSDynamicCast(OSNumber, media->getProperty(kIOBSDMinorKey));
    if (!identity || strcmp(identity->getCStringNoCopy(), uuid) || !name || !mjr || !mnr ||
        !name->getLength() || name->getLength() >= sizeof(candidatePath) - 6 || name->getLength() >= size - 6 ||
        mjr->unsigned64BitValue() > 255 || mnr->unsigned64BitValue() > 0xffffff) continue;
    unsigned depth = 0;
    for (IOService *provider = media; provider && depth++ < 64; provider = provider->getProvider()) {
      NativeRamBlock *ram = OSDynamicCast(NativeRamBlock, provider);
      if (!ram) continue;
      if (!ram->attachStore() || !ram->seedInfo(&base,&bytes,hash)) continue;
      candidate = static_cast<dev_t>(makedev(mjr->unsigned32BitValue(), mnr->unsigned32BitValue()));
      snprintf(candidatePath, sizeof(candidatePath), "/dev/%s", name->getCStringNoCopy());
      selected = true;
      break;
    }
  }
  iterator->release();
  if (!selected || matches != 1) return 0;
  *device = candidate;
  strlcpy(path, candidatePath, size);
  if(seedBase)*seedBase=base;
  if(seedBytes)*seedBytes=bytes;
  if(seedDigest)memcpy(seedDigest,hash,32);
  return 1;
}

extern "C" int native_ram_block_volume_device(const char *uuid,dev_t *device,char *path,size_t size) {
  return selectVolumeSeed(uuid,device,path,size,nullptr,nullptr,nullptr);
}
extern "C" int native_ram_block_volume_seed(const char *uuid,dev_t *device,char *path,size_t size,
    uint64_t *base,uint64_t *bytes,uint8_t digest[32]) {
  if(!base || !bytes || !digest)return 0;
  *base=0;*bytes=0;memset(digest,0,32);
  return selectVolumeSeed(uuid,device,path,size,base,bytes,digest);
}
