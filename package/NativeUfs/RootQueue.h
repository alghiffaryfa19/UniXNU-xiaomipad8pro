// SPDX-License-Identifier: BSD-2-Clause-Patent
// Root queue takeover; shared with the host fault-injection harness.
// UniXNU-piano: the SM8750 link handling (MCQ guard, auto-hibernate off, Hibern8 exit, aggregation off unless
// native-ufs-iacr=1) is UniXNU-Odin3's
// (modules/Pagani/drivers/NativeUfs, BSD-2, blu-sharky); the request list address keeps ShengUfs b11de87's gUtrlPhys.
static bool hostWaitRegister (unsigned offset, uint32_t mask, uint32_t value, unsigned timeoutMs = 100)
{
  uint64_t deadline;
  clock_interval_to_deadline (timeoutMs, kMillisecondScale, &deadline);
  do {
    if ((read32 (gHost.hc, offset) & mask) == value) return true;
#if defined(NATIVE_UFS_SM8750) && NATIVE_UFS_SM8750
    // Early boot has no scheduler wakeup guarantee for IODelay.
#if defined(__aarch64__)
    __asm__ volatile ("yield");
#endif
#else
    IODelay (10);
#endif
  } while (mach_absolute_time () < deadline);
  return false;
}

static bool hostStopQueue (const char **why)
{
  // A legacy UTRL cannot take over an active UFS 4.x MCQ engine.
  if ((read32 (gHost.hc, 0x00) & 0x40000000U) && (read32 (gHost.hc, 0x300) & 1)) {
    *why = "MCQ active; legacy takeover refused";
    return false;
  }
  // Confirm the firmware has no active transfer/task before changing its
  // request list or the storage stream's SMMU routing.
  if (!(read32 (gHost.hc, 0x34) & 1) || (read32 (gHost.hc, 0x30) & 0x0f) != 0x0f) {
    recordTransport (kIOReturnNotReady, 15);
    *why = "controller not ready for takeover";
    return false;
  }
  if (read32 (gHost.hc, 0x58) || read32 (gHost.hc, 0x78)) {
    recordTransport (kIOReturnBusy, 15);
    *why = "firmware request outstanding";
    return false;
  }
  if (read32 (gHost.hc, 0x20) & kUfsFatalStatus) {
    recordTransport (kIOReturnIOError, 15);
    *why = "firmware controller error";
    return false;
  }
  hostWrite (0x24, 0);
  hostWrite (0x60, 0);
  if (!hostWaitRegister (0x60, 1, 0)) {
    recordTransport (kIOReturnTimeout, 15);
    *why = "request list stop";
    return false;
  }
  return true;
}

// The request list's physical address: its own page when the port gave it one (RootTransportLayout.h), else region A's offset 0.
static uint64_t gUtrlPhys = 0;

// ---- Completion interrupt aggregation (UniXNU-piano 2026-12-02, native-ufs-iacr; the perf audit's Quick Win Q4) ------
// UTRIACR 0x4c, the layout JEDEC UFSHCI and Linux ufshcd.h (ufshci.h) agree on: IAEN bit 31 (aggregation on), IAPWEN
// bit 24 (WRITE-ONLY: the parameters take on this write and the bit itself never reads back — real silicon reads 0, so
// the read-back may not require it), CTRST bit 16 (the aggregation counter and timer reset), IACTH bits 12:8
// (completed commands per batch, 5 bits), IATOVAL bits 7:0 (the batch timeout in 40 us units). Linux ufshcd's legacy
// doorbell defaults: IACTH = nutrs - 1 (31 of this controller's 32 entries) and IATOVAL 2 = 80 us (ufshcd.c:91-92,
// INT_AGGR_DEF_TO 0x02, "unit: 40us"), so a QD32 burst raises one UTRCS for up to 31 completions or after 80 us,
// whichever first: fewer handler entries, any single command still bounded by the 80 us timer. Strictly opt-in:
// absent native-ufs-iacr (or =0) hostStartQueue keeps the hard disable the takeover was qualified with, byte-identical;
// =1 writes the parameters there and verifies that IAEN, IACTH and IATOVAL stick (never IAPWEN). A genuine mismatch is
// not a transport fault: aggregation is disabled again (IAEN 0 verified) and the boot goes on in the normal
// unaggregated IRQ mode with the I bit on every entry — never a refused takeover, never a quarantine. While active
// (gUfsIacrActive), hostIssue clears the I bit of the SCSI entries (an I bit fires UTRCS at once and would bypass the
// coalescing; RootCommands.h) and the handler resets the counter before every handled batch (CompletionIrq.h, Linux
// ufshcd_reset_intr_aggr); the word is re-written after a host reset (RootRecover.h's tier 2 calls hostStartQueue) and
// on the wake (RootPower.h). The reset write is Linux's own: IAEN kept set, IAPWEN clear, so the parameters stay and
// only the counter and timer start over.
static constexpr uint32_t kUtriacrIaen = 1U << 31, kUtriacrIapwen = 1U << 24, kUtriacrCtrst = 1U << 16;
static constexpr uint32_t kUtriacrCthShift = 8, kUtriacrCthMask = 0x1f, kUtriacrTmoMask = 0xff;
static constexpr uint32_t kUfsIacrCth = 31;                    // CAP.NUTRS 32 entries: one UTRCS per full batch
static constexpr uint32_t kUfsIacrTmo = 2;                     // 2 x 40 us = 80 us
static constexpr uint32_t kUfsIacrCthWord = (kUfsIacrCth & kUtriacrCthMask) << kUtriacrCthShift;
static constexpr uint32_t kUfsIacrWord = kUtriacrIaen | kUtriacrIapwen | kUfsIacrCthWord | (kUfsIacrTmo & kUtriacrTmoMask);
static constexpr uint32_t kUfsIacrResetWord = kUtriacrIaen | kUtriacrCtrst;
static_assert (kUfsIacrWord == 0x81001f02U && kUfsIacrResetWord == 0x80010000U,
               "UTRIACR layout: IAEN bit 31, IAPWEN 24, CTRST 16, IACTH 12:8, IATOVAL 7:0");
// What the read-back must show after kUfsIacrWord: IAEN and the parameters, NOT IAPWEN (write-only, reads 0).
static constexpr uint32_t kUfsIacrReadback = kUtriacrIaen | kUfsIacrCthWord | (kUfsIacrTmo & kUtriacrTmoMask);
static_assert (kUfsIacrReadback == 0x80001f02U, "UTRIACR read-back: IAEN 31, IACTH 12:8, IATOVAL 7:0; IAPWEN never reads back");
static bool gUfsIacr = false;        // set once from native-ufs-iacr at the bring-up (NativeUfs.cpp); the tests set it directly
static bool gUfsIacrActive = false;  // the parameters verified on the controller (hostStartQueue); the SCSI entries' I bit is
                                     // cleared only while this is true, and the handler's per-batch reset writes only then
// The boot log's aggregation notices (NativeUfs.cpp's hostPowerLog, the tests' gPowerLines): the port defines it after
// this header (as the IRQ port hooks in Bridge.h are).
static void hostIacrNotice (const char *detail);

#if defined(NATIVE_UFS_SM8750) && NATIVE_UFS_SM8750
// UniXNU-piano: DME_HIBERNATE_ENTER (0x17, RootPower.h's system sleep) completes as DME_HIBERNATE_EXIT (0x18) does, with UHES (IS
// bit 6) where the exit has UHXS (bit 5), and the same HCS.UPMCRS = PWR_LOCAL check; 0x18 and DME_GET (0x01) are unchanged.
static bool hostLinkCommand (uint32_t command, uint32_t argument, const char **why)
{
  gRootDiagnostic.linkCommand = command;
  gRootDiagnostic.linkResult = 0xffffffff;
  gRootDiagnostic.linkStatus = read32 (gHost.hc, 0x20);
  if (!hostWaitRegister (0x30, 8, 8)) {
    recordTransport (kIOReturnTimeout, 15);
    *why = "UIC command not ready";
    return false;
  }
  const uint32_t linkBit = command == 0x18 ? 0x20 : command == 0x17 ? 0x40 : 0;
  const uint32_t completion = 0x400 | linkBit;
  hostWrite (0x20, completion); // Clear stale completion, preserving error bits.
  const uint32_t seen = hostUicSeen ();   // k11-ufs-irq: the first announce from here is this command's
  hostWrite (0x94, argument);
  hostWrite (0x98, 0);
  hostWrite (0x9c, 0);
  hostWrite (0x90, command);
  bool done = hostWaitUic (seen, 100);   // IS.UCCS by the completion interrupt; the bounded poll otherwise
  gRootDiagnostic.linkResult = read32 (gHost.hc, 0x98) & 0xff;
  // UHXS (UHES) may arrive after UCCS; allow the link transition its own bounded wait.
  if (done && !gRootDiagnostic.linkResult && linkBit &&
      !(read32 (gHost.hc, 0x20) & (kUfsFatalStatus | 4))) {
    done = hostWaitRegister (0x20, linkBit, linkBit, 500);
  }
  gRootDiagnostic.linkStatus = read32 (gHost.hc, 0x20);
  if (!done || gRootDiagnostic.linkResult || (gRootDiagnostic.linkStatus & (kUfsFatalStatus | 4)) ||
      (linkBit && ((read32 (gHost.hc, 0x30) >> 8) & 7) != 1)) {
    recordTransport (done ? kIOReturnIOError : kIOReturnTimeout, 15);
    *why = "UIC link command failed";
    return false;
  }
  hostWrite (0x20, completion);
  return true;
}

static bool hostWakeLink (const char **why)
{
  gRootDiagnostic.stage = "link state";
  // Keep the link awake between the state query and the first transfer.
  gRootDiagnostic.linkAhit = read32 (gHost.hc, 0x18);
  if (gRootDiagnostic.linkAhit) hostWrite (0x18, 0);
  if (read32 (gHost.hc, 0x18)) {
    recordTransport (kIOReturnIOError, 15);
    *why = "auto hibernation disable";
    return false;
  }
  // Local MPHY_TX_FSM_STATE, TX lane 0 (same selector as ufs-qcom).
  if (!hostLinkCommand (0x01, 0x00410000, why)) return false;
  gRootDiagnostic.txBefore = gRootDiagnostic.txAfter = read32 (gHost.hc, 0x9c);
  if (gRootDiagnostic.txBefore != 1) return true;
  gRootDiagnostic.stage = "Hibern8 exit";
  gRootDiagnostic.txAfter = 0xffffffff;
  if (!hostLinkCommand (0x18, 0, why) || !hostLinkCommand (0x01, 0x00410000, why)) return false;
  gRootDiagnostic.txAfter = read32 (gHost.hc, 0x9c);
  if (gRootDiagnostic.txAfter == 1) {
    recordTransport (kIOReturnNotReady, 15);
    *why = "link remains in Hibern8";
    return false;
  }
  return true;
}
#endif

static bool hostStartQueue (const char **why)
{
#if defined(NATIVE_UFS_SM8750) && NATIVE_UFS_SM8750
  if (!hostWakeLink (why)) return false;
  // The takeover must not inherit the firmware's completion aggregation policy: the default keeps the hard disable that
  // single-slot polling was qualified with; native-ufs-iacr=1 writes Linux ufshcd's SDB parameters instead (kUfsIacrWord)
  // and verifies that IAEN and the parameters stick — IAPWEN (write-only) never reads back. A genuine mismatch disables
  // aggregation again and falls back for this boot: the bring-up goes on in the normal unaggregated IRQ mode (every
  // entry keeps its I bit), the transport is not refused and not quarantined.
  gUfsIacrActive = false;
  gRootDiagnostic.iacrBefore = read32 (gHost.hc, 0x4c);
  hostWrite (0x4c, gUfsIacr ? kUfsIacrWord : 0);
  gRootDiagnostic.iacr = read32 (gHost.hc, 0x4c);
  if (gUfsIacr) {
    // IAPWEN (write-only) is deliberately absent from the check; CTRST's own read-back value is not ours to demand.
    if ((gRootDiagnostic.iacr & (kUtriacrIaen | (kUtriacrCthMask << kUtriacrCthShift) | kUtriacrTmoMask)) == kUfsIacrReadback) {
      gUfsIacrActive = true;
    } else {
      // Not taken (a controller without the register, or parameters that will not latch): back to the qualified disable.
      hostWrite (0x4c, 0);
      if (read32 (gHost.hc, 0x4c) & kUtriacrIaen)
        hostIacrNotice ("UTRIACR read-back mismatch AND the disable left IAEN set: aggregation off, every completion "
                        "keeps its I bit (immediate UTRCS); bring-up goes on");
      else
        hostIacrNotice ("UTRIACR read-back mismatch (IAEN/IACTH/IATOVAL do not stick; IAPWEN is write-only and never "
                        "reads back): aggregation disabled again, normal unaggregated IRQ mode for this boot");
      gRootDiagnostic.iacr = read32 (gHost.hc, 0x4c);
    }
  } else if (gRootDiagnostic.iacr & kUtriacrIaen) {
    recordTransport (kIOReturnIOError, 15);
    *why = "interrupt aggregation disable";
    return false;
  }
#endif
  const uint64_t list = gUtrlPhys ? gUtrlPhys : gHost.phys;
  hostWrite (0x50, static_cast<uint32_t> (list));
  hostWrite (0x54, static_cast<uint32_t> (list >> 32));
  if (read32 (gHost.hc, 0x50) != uint32_t (list) ||
      read32 (gHost.hc, 0x54) != uint32_t (list >> 32)) {
    recordTransport (kIOReturnIOError, 15);
    *why = "request list address";
    return false;
  }
  gRootDiagnostic.isBefore = read32 (gHost.hc, 0x20);
  hostWrite (0x20, gRootDiagnostic.isBefore);
  hostWrite (0x60, 1);
  if (!hostWaitRegister (0x60, 1, 1) || !hostWaitRegister (0x30, 3, 3)) {
    recordTransport (kIOReturnTimeout, 15);
    *why = "request list ready";
    return false;
  }
  return true;
}
