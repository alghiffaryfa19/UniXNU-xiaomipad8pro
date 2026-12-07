// SPDX-License-Identifier: BSD-2-Clause-Patent
// UniXNU-piano 2026-11-25 (disk-speed lane): the UFS device's own state after the bring-up, and WriteBooster turned on as Linux
// does it. Runs once in startRoot after the bring-up, single-threaded, before any window is published (the place of
// captureXblLog and the perf link line): its queries use slot 0 with nothing else in flight (RootCommands.h hostQuery).
//
// Reference (behaviour, reimplemented): Linux drivers/ufs/core/ufshcd.c ufshcd_configure_wb(), called by ufshcd_probe_hba() on
// every probe and every reset when the host allows WriteBooster (ufs-qcom sets UFSHCD_CAP_WB_EN): SET FLAG fWriteBoosterEn
// (IDN 0x0E), then fWBBufferFlushDuringHibernate (0x10), then fWriteBoosterBufferFlushEn (0x0F). Index 0: this unit's device
// (KIOXIA THGJFLT2G46BATPB, UFS 4.10) has a shared WriteBooster buffer (Android 20261120 root capture: wb_type 0x01,
// wb_shared_alloc_units 0x3000; there wb_on 1, wb_flush_en 1, wb_flush_during_h8 1, wb_avail_buf 0x0A). NativeUfs never set
// these flags before; whether the boot firmware does is what the state line answers (`ufs-state:`).
//
//   native-ufs-wb=1   set the three flags (each only when it reads 0), read them back. Absent: read only, as before.
//
// Nothing here is fatal for the boot: a query the device answers with a nonzero response code (an IDN it lacks, a flag it
// refuses) is recorded and the next one runs; a malformed answer quarantines the transport exactly as any other command would,
// and then nothing more is asked.
#pragma once

struct UfsDeviceState {
  // the values (0xffffffff: not read); `failed` bit i: read i of kStateReads failed
  uint32_t value[10];
  uint32_t failed = 0;
  bool wbRequested = false;
  uint32_t wbBefore[3] = { 0xffffffffU, 0xffffffffU, 0xffffffffU }, wbAfter[3] = { 0xffffffffU, 0xffffffffU, 0xffffffffU };
  unsigned wbSets = 0, wbSetFailures = 0;
  bool stoppedPoisoned = false;
};

struct UfsStateRead { uint8_t opcode, idn; const char *name; };
// 0x03 READ ATTRIBUTE, 0x05 READ FLAG (JESD220 IDNs, the names Linux's ufs.h gives them)
static constexpr UfsStateRead kStateReads[10] = {
  { 0x03, 0x02, "power" },          // bCurrentPowerMode (0x11 active)
  { 0x03, 0x03, "icc" },            // bActiveICCLevel (Linux sets it on every probe from the power descriptor)
  { 0x05, 0x0e, "wb" },             // fWriteBoosterEn
  { 0x05, 0x0f, "wb-flush" },       // fWriteBoosterBufferFlushEn
  { 0x05, 0x10, "wb-flush-h8" },    // fWBBufferFlushDuringHibernate
  { 0x03, 0x1d, "wb-avail" },       // bAvailableWriteBoosterBufferSize (0x0A = 100 %)
  { 0x03, 0x1f, "wb-size" },        // dCurrentWriteBoosterBufferSize (allocation units)
  { 0x03, 0x1e, "wb-life" },        // bWriteBoosterBufferLifeTimeEst
  { 0x03, 0x1c, "wb-flush-status" },// bWriteBoosterBufferFlushStatus
  { 0x03, 0x05, "bkops" },          // bBackgroundOpStatus
};
// Linux's order: enable, flush during Hibern8, flush. Their places in kStateReads.
static constexpr uint8_t kWbFlags[3] = { 0x0e, 0x10, 0x0f };
static constexpr unsigned kWbRead[3] = { 2, 4, 3 };

static void hostDeviceState (bool enableWb, UfsDeviceState *s)
{
  *s = UfsDeviceState {};
  s->wbRequested = enableWb;
  for (unsigned i = 0; i < 10; ++i) {
    s->value[i] = 0xffffffffU;
    if (gHost.poisoned) { s->stoppedPoisoned = true; s->failed |= 1U << i; continue; }
    uint32_t v = 0;
    if (hostQuery (kStateReads[i].opcode, kStateReads[i].idn, 0, &v) == kIOReturnSuccess) s->value[i] = v;
    else s->failed |= 1U << i;
  }
  for (unsigned k = 0; k < 3; ++k) s->wbBefore[k] = s->wbAfter[k] = s->value[kWbRead[k]];
  if (!enableWb) return;
  for (unsigned k = 0; k < 3; ++k) {
    if (gHost.poisoned) { s->stoppedPoisoned = true; return; }
    if (s->wbBefore[k] == 1) continue;                    // already on: nothing to write
    uint32_t v = 0;
    ++s->wbSets;
    if (hostQuery (0x06, kWbFlags[k], 0, &v) != kIOReturnSuccess) { ++s->wbSetFailures; continue; }
    if (gHost.poisoned) { s->stoppedPoisoned = true; return; }
    uint32_t back = 0xffffffffU;
    if (hostQuery (0x05, kWbFlags[k], 0, &back) == kIOReturnSuccess) s->wbAfter[k] = back;
    if (s->wbAfter[k] != 1) ++s->wbSetFailures;
  }
}

static int hostDeviceStateLine (const UfsDeviceState &s, char *line, size_t size)
{
  int n = snprintf (line, size, "ufs-state: power %x icc %x wb %x wb-flush %x wb-flush-h8 %x wb-avail %x wb-size %x wb-life %x "
                    "wb-flush-status %x bkops %x (ffffffff: not read; failed reads %03x)",
                    s.value[0], s.value[1], s.value[2], s.value[3], s.value[4], s.value[5], s.value[6], s.value[7], s.value[8],
                    s.value[9], s.failed);
  if (n < 0 || size_t (n) >= size) return n;
  const size_t remaining = size - static_cast<size_t> (n);
  if (!s.wbRequested)
    return n + snprintf (line + n, remaining, "; native-ufs-wb absent: WriteBooster flags left as the boot firmware set them%s",
                         s.stoppedPoisoned ? "; STOPPED: transport quarantined" : "");
  return n + snprintf (line + n, remaining, "; native-ufs-wb=1: wb %x->%x wb-flush-h8 %x->%x wb-flush %x->%x, %u set%s, %u failed%s",
                       s.wbBefore[0], s.wbAfter[0], s.wbBefore[1], s.wbAfter[1], s.wbBefore[2], s.wbAfter[2], s.wbSets,
                       s.wbSets == 1 ? "" : "s", s.wbSetFailures, s.stoppedPoisoned ? "; STOPPED: transport quarantined" : "");
}

// UniXNU-piano 2026-11-29 (ufs-slots): the queue depths that bound the commands in flight, for native-ufs-qd=1. Runs once in startRoot
// with the state reads above (slot 0, nothing else in flight). CAP.NUTRS is the request list's size (the host: 32 here); the device
// descriptor's bQueueDepth (offset 0x21) the commands the device queues for all LUNs together, 0 meaning a queue per LUN whose depth is
// the unit descriptor's bLUQueueDepth (offset 0x06). Android 2026-11-20 root capture of this unit: bQueueDepth 0x40 (64), hba->nutrs
// 64 in MCQ, can_queue 63, cmd_per_lun 31 (legacy NUTRS 32 less one). The data slots: the pool (NUTRS less the reserved panic slot)
// and, when the device's depth is known and smaller, that depth less one (the reserved command's place), never fewer than one.
// Nothing is changed when a descriptor cannot be read: the pool stays as it is.
struct UfsQueueDepth {
  uint32_t nutrs = 0;
  int device = -1, lu = -1;        // bQueueDepth, bLUQueueDepth of LUN 0; -1: not read
  unsigned descriptorBytes = 0, unitBytes = 0;
  unsigned pool = 0, limit = 0;
  bool stoppedPoisoned = false;
};

static void hostQueueDepth (unsigned pool, UfsQueueDepth *q)
{
  *q = UfsQueueDepth {};
  q->nutrs = (read32 (gHost.hc, 0x00) & 0x1f) + 1;
  q->pool = q->limit = pool;
  uint8_t d[256];
  unsigned n = 0;
  if (gHost.poisoned) { q->stoppedPoisoned = true; return; }
  if (hostQueryDescriptor (0x00, 0, d, sizeof d, &n) == kIOReturnSuccess && n > 0x21) q->device = d[0x21];
  q->descriptorBytes = n;
  if (gHost.poisoned) { q->stoppedPoisoned = true; return; }
  if (hostQueryDescriptor (0x02, 0, d, sizeof d, &n) == kIOReturnSuccess && n > 0x06) q->lu = d[0x06];
  q->unitBytes = n;
  const int depth = q->device > 0 ? q->device : q->device == 0 && q->lu > 0 ? q->lu : 0;
  if (depth > 0) {
    const unsigned cap = depth > 1 ? unsigned (depth - 1) : 1U;
    if (cap < q->limit) q->limit = cap;
  }
}

static int hostQueueDepthLine (const UfsQueueDepth &q, char *line, size_t size)
{
  char device[24], lu[24];
  if (q.device >= 0) snprintf (device, sizeof device, "%d%s", q.device, q.device ? " (shared)" : " (per LUN)");
  else snprintf (device, sizeof device, "unread");
  if (q.lu >= 0) snprintf (lu, sizeof lu, "%d", q.lu); else snprintf (lu, sizeof lu, "unread");
  return snprintf (line, size, "queue: CAP.NUTRS %u, device bQueueDepth %s, LUN 0 bLUQueueDepth %s (descriptors %u/%u bytes); "
                   "pool %u -> data slots %u%s", q.nutrs, device, lu, q.descriptorBytes, q.unitBytes, q.pool, q.limit,
                   q.stoppedPoisoned ? "; STOPPED: transport quarantined" : "");
}
