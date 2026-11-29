// SPDX-License-Identifier: GPL-2.0-or-later
// PianoDpu B1b in the kernel (DpuFlip.cpp).
#pragma once
#include <IOKit/IOLocks.h>
#include <IOKit/IOReturn.h>
#include "DpuSurvey.h"

class IOService;
class OSSymbol;
struct PianoDpuScanoutRequest;
struct PianoDpuScanoutDiagnostics;

namespace pianodpu {

namespace flip { struct Stats; struct CleanQualification; struct CursorSnapshot; }
namespace scaler { struct Snapshot; }

// piano-dpu=2: B1b's ladder (piano-dpu-flip=N, docs/drivers/dpu.md section 8) on the calling thread, after the survey s and m
// (smmuLevel: piano-dpu-smmu, 3 lets a bank the boot loader translates be walked and taken over). Step 4 does not return while
// it serves: the thread then watches the surface on the panel (piano-dpu-watch) and logs the summaries.
void flipRun(IOService *owner, const Survey &s, const SmmuSurvey &m, uint32_t smmuLevel, bool reserveDp, uint32_t measuredFramePeriodUs);

// PianoDpu::callPlatformFunction: true when name is "PianoDpuFlip" (PianoDpuFlipClient.h), with *result set.
bool flipFunction(const OSSymbol *name, void *request, void *handoff, IOReturn *result);
IOReturn scaleRecoveryFunction(void *op, void *source);
// K11 #6: the vsync clients (PianoDpuVblank; p2 the IOInterruptEventSource on arm), with *result set.
bool vblankFunction(void *request, void *source, void *timestamp, IOReturn *result);
bool flipStatsSnapshot(flip::Stats &stats, flip::CleanQualification &clean, flip::CursorSnapshot *cursor = nullptr);
bool flipScalerSnapshot(scaler::Snapshot &);
IOReturn scanoutRead(PianoDpuScanoutRequest *request, PianoDpuScanoutDiagnostics *diagnostics);
// The slices' Io::waitEdge (DpuSlices.h waitFrameEdge, DpuModeSwitch.h waitPosition): one wait of the vsync wake with
// the enable on for it. Caller holds flipTransactionLock(). False: no live line — the caller keeps its spin.
bool flipVsyncWait(uint32_t us);

// Serializes timing and PCC transactions with flips.
IOLock *flipTransactionLock();
void flipInvalidateCleanEpochs();   // caller holds flipTransactionLock()
void flipSetFramePeriodUs(uint32_t us);   // caller holds flipTransactionLock(); 0 = 120 Hz (the latch timeout as configured)
bool flipDirectBusy();             // caller holds flipTransactionLock()
bool flipClearCursor();            // caller holds flipTransactionLock()
bool flipPresentationQuarantined();
void flipQuarantinePresentation();  // caller holds flipTransactionLock()
uint32_t flipPendingUnderruns(bool clear);   // underruns acknowledged by the interrupt handler

// The panel worker calls these as a pair after the flip ladder has finished.
bool flipPanelBegin(bool requireShadow = false);
void flipPanelEnd(bool paused);

}  // namespace pianodpu
