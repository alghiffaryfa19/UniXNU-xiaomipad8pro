/* SPDX-License-Identifier: MIT */
#ifndef A830_SUSPEND_H
#define A830_SUSPEND_H
#include <stddef.h>
#include <stdint.h>

/* UniXNU-piano (macOS 27, compiled with ADRENO830_MACOS): the GPU's part of a system suspend, piano-gpu-suspend=1 (UniXNU-piano
 * docs/drivers/gpu.md "System suspend", docs/power.md §4, package/include/PianoPowerContract.h). Four steps, each on the thread
 * the system runs it on, in this order:
 *   1. kOff (setPowerState, the power tree's thread): the submission gate shut, the GPU quiet within idleWaitMs (no holder,
 *      everything retired, a recovery in progress waited out), then A830PowerState's full slumber (PREPARE_SLUMBER, the RSCC
 *      sleep that drops the GMU's own GX, CX and DDR votes through the GPU's RSC, GBIF halt, the CX power-off). The GPU then
 *      stays asleep: no submission, touch, screen or IFPC wake, and no idle vote, until step 4 (A830PowerState::suspend).
 *   2. the platform sleep action (IOCPUSleepKernel's PreSleep, after every driver of the power tree acknowledged its kOff): the
 *      host votes, under the orchestrator's host-vote mutex and the DRV-2 lock (Sm8750RpmhWriteActive): the DDR (SH0, MC0, ACV)
 *      to the keepalive minimum, or to the display's floor while the panel is still scanning out, then CX and MX to railVlvl
 *      (0: hlvl 0, the votes gone; never below the lit panel's NOM_L1 while it scans; never above what is held). These host
 *      votes are the only HLOS votes for CX, MX and the DDR on this system (UFS, the display and the CPU have none of their own),
 *      which is why they wait for PreSleep and why the rails' default is NOM_L1 (A830Idle.h's idle level, what UFS at HS-G5, USB
 *      and the lit panel need) and 0 only on request. CN0 stays (the CPU's config-NoC keepalive; only a SLEEP set drops it).
 *   3. the platform wake action (PostResume, before any driver's kOn): the rails back to what was held, then the DDR.
 *   4. kOn: the votes again if step 3 did not run or failed, the gate open and, with eagerWake, the GPU woken at once (its first
 *      frame then waits for nothing; the wake's time is reported against wakeBoundMs).
 * A failure in 1 leaves the GPU as it was (busy: nothing changed) or with the recovery (a failed slumber entry: kOff waits for it
 * to bring the GPU back), never half down, and ends the GPU's participation for the boot; the system suspend goes on without the
 * GPU's share (k27 0062 has no cancel a driver could ask for). A failure in 2 puts back what went down; in 3 it is tried again in 4.
 * The votes stay ACTIVE-only: what persists through the sleep is these lowered values (no SLEEP/WAKE TCS is written here). */

/* The display's scanout as the power contract reads it (PianoPowerContract.h pianopower::displayScanout). */
enum A830Scanout : uint8_t {A830ScanoutUnknown,A830ScanoutRunning,A830ScanoutStopped};

/* What CX/MX keep while the panel scans out: NOM_L1 (A830Idle.h: the boot framebuffer's MMCX, whose parent domain is CX). */
enum : uint32_t {A830SuspendDisplayRailVlvl=0x140};

struct A830SuspendConfig {
    bool enabled=false;          /* piano-gpu-suspend=1 */
    uint32_t idleWaitMs=500;     /* piano-gpu-suspend-idle-ms: quiet within this or the suspend goes on without the GPU (50..2000) */
    uint32_t railVlvl=0x140;     /* piano-gpu-suspend-rails: host CX/MX while suspended (RPMh vlvl); 0: the rails' votes gone */
    uint8_t ddrFloorLevel=5;     /* the display's DDR floor while it scans (piano-gpu-idle-ddr's level) */
    bool eagerWake=true;         /* piano-gpu-suspend-wake: wake the GPU in kOn (0: the first submission wakes it) */
    uint32_t wakeBoundMs=100;    /* piano-gpu-suspend-wake-ms: a wake slower than this is reported as over the bound */
    uint32_t displayWaitMs=300;  /* PreSleep: how long to wait for PianoDpu's panel sleep to finish (it runs on its own thread) */
    bool cancel=false;           /* piano-gpu-suspend-cancel=1 (UniXNU-piano, 2026-11-12): a failed entry cancels the sleep (0064) */
    bool sleepDdr=false;         /* piano-gpu-sleep-ddr=1 (UniXNU-piano, 2026-11-29): the DDR's entries of the kernel's DRV2 sleep set */
    bool sleepCx=false;          /* piano-sleep-cx=1 (UniXNU-piano, 2026-11-30): the host CX/MX rails into that same set (L2 stage 3) */
    uint32_t failTest=0;         /* piano-gpu-suspend-fail-test=N: suspend N counts as a failed entry, the GPU untouched (a test) */
};

/* The DDR vote while suspended: 0 kBps (Sm8750RpmhHostDdr's keepalive minimum: SH0/MC0 x = y = 1, ACV off) once the scanout
 * stopped; else the display's floor, never above what is held (a held vote below the floor stays). */
static inline uint32_t A830SuspendDdrKbps(uint32_t heldKbps,uint8_t scanout,uint32_t floorKbps)
{
    if(scanout==A830ScanoutStopped)return 0;
    return floorKbps && floorKbps<heldKbps?floorKbps:heldKbps;
}

/* The rails' RPMh level while suspended: the configured one, but at least the lit panel's while the scanout is not known stopped. */
static inline uint32_t A830SuspendRailVlvl(uint32_t railVlvl,uint8_t scanout)
{
    if(scanout==A830ScanoutStopped)return railVlvl;
    return railVlvl>A830SuspendDisplayRailVlvl?railVlvl:A830SuspendDisplayRailVlvl;
}

/* The hlvl of one ARC (its vlvl table, `count` levels) for `vlvl`: 0 for vlvl 0 (the vote gone), else the first level reaching
 * vlvl, never above the level held; a table without such a level keeps the held one. */
static inline uint32_t A830SuspendRailHlvl(const uint16_t *table,uint8_t count,uint32_t heldHlvl,uint32_t vlvl)
{
    if(!vlvl)return 0;
    for(uint32_t h=0;table && h<count;++h)
        if(table[h]>=vlvl)return h<heldHlvl?h:heldHlvl;
    return heldHlvl;
}

/* Where the suspend is (the board's, one per boot; kOff, PreSleep, PostResume and kOn run one after the other). */
enum A830SuspendPhase : uint8_t {A830SuspendUp,A830SuspendGpuDown,A830SuspendVotesDown};
/* kOff's outcome. */
enum A830SuspendOutcome : uint8_t {
    A830SuspendOk,          /* the GPU is down (full slumber, gate shut) */
    A830SuspendOff,         /* not participating: piano-gpu-suspend=0, the GPU not running, or blocked by an earlier failure */
    A830SuspendBusy,        /* still busy after idleWaitMs: nothing changed */
    A830SuspendFailed,      /* the slumber entry failed: the recovery has the GPU (kOff waited for it); participation off for the boot */
    A830SuspendLost,        /* the GPU is lost: nothing of it is touched, its votes stay */
};

struct A830SuspendMachine {
    uint8_t phase=A830SuspendUp;
    bool blocked=false;          /* a failed entry: no participation for the rest of the boot */
    uint8_t last=A830SuspendOff; /* the last kOff outcome */
    uint32_t suspends=0,refusals=0,voteDowns=0,voteFailures=0,wakes=0,wakeFailures=0,overBound=0;
    uint32_t lastWakeUs=0,maxWakeUs=0;
    bool sleepWanted() const {return phase==A830SuspendUp && !blocked;}
    void sleepDone(uint8_t outcome)
    {
        last=outcome;
        if(outcome==A830SuspendOk) {phase=A830SuspendGpuDown;++suspends;return;}
        if(outcome!=A830SuspendOff)++refusals;
        if(outcome==A830SuspendFailed)blocked=true;
    }
    /* UniXNU-piano (2026-11-12, docs/power.md 3.7): the outcome a system sleep must not go on with, for the board's opt-in cancel
     * (piano-gpu-suspend-cancel=1, k27 0064's piano-sleep-cancel=1): a failed slumber entry (the recovery had the GPU, possibly still
     * running it when the CPUs would freeze). Busy, lost or off cost only the GPU's share of the saving: no cancel. */
    static bool cancelWanted(uint8_t outcome) {return outcome==A830SuspendFailed;}
    bool votesDownWanted() const {return phase==A830SuspendGpuDown;}
    void votesDownDone(bool ok) {if(ok) {phase=A830SuspendVotesDown;++voteDowns;} else ++voteFailures;}
    bool votesUpWanted() const {return phase==A830SuspendVotesDown;}
    void votesUpDone(bool ok) {if(ok)phase=A830SuspendGpuDown; else ++voteFailures;}
    /* kOn: the GPU comes back only with its votes back (a GPU powered up on rails that went to 0 is not safe: Sm8750GpuPowerOn
     * needs the host's cx/mx votes held). */
    bool wakeWanted() const {return phase==A830SuspendGpuDown;}
    void wakeDone(bool ok,uint32_t us,uint32_t boundMs)
    {
        phase=A830SuspendUp;
        if(!ok) {++wakeFailures;return;}
        ++wakes;lastWakeUs=us;
        if(us>maxWakeUs)maxWakeUs=us;
        if(boundMs && us>uint64_t(boundMs)*1000u)++overBound;
    }
};

/* One step's evidence (the orchestrator fills it; the board prints it). Rails as RPMh vlvl, DDR in kBps. */
struct A830SuspendReport {
    int32_t result;              /* IOReturn of the step */
    int32_t rpmh;                /* Sm8750Rpmh status of a failed vote (0 none) */
    uint8_t powerPhase;          /* A830PowerPhase after the step */
    uint32_t waitedUs,entryUs,wakeUs,votesUs;
    uint32_t warnings;           /* Sm8750GpuPowerOff warnings of the entry (Sm8750GpuOffCxStillOn: another voter kept CX) */
    uint32_t ddrBefore,ddrAfter,cxBefore,cxAfter,mxBefore,mxAfter;
    bool cxCollapsed;            /* the entry's CX power-off completed */
    bool alreadyAsleep;          /* the GPU was in a full slumber already (piano-gpu-idle=2) */
};

/* ---- UniXNU-piano (2026-11-29): the DDR in the kernel's DRV2 sleep set (L2 stage 2, piano-gpu-sleep-ddr=1) --------------------
 * docs/power.md §3.8, stage 2; k27 0086 / 0087 (piano-sleep-rpmh=1)
 * write what drivers register into the APPS RSC's DRV2 SLEEP / WAKE TCSes at the freeze, and the RSC plays the sleep set when the
 * CPU subsystem powers down (ss3). PianoA830's host SH0 / MC0 / ACV votes are DRV2's only votes for the DDR (A830Suspend.h step 2
 * above), so they are this driver's to register: asleep no bandwidth at all (valid 0, x = y = 0: Linux's sleep bucket of a
 * keepalive BCM, which keeps x = y = 1 only in its ACTIVE and WAKE buckets, bcm-voter.c bcm_aggregate), after the wake the word
 * PreSleep left in force (the keepalive minimum). Only at PreSleep, after the votes went down, and only with every DDR user this
 * driver can see down: the GPU in its full slumber, the display's scan-out stopped (pianopower::displayScanout), the USB gadget
 * disconnected (PianoDwc3's piano-usb-quiesced) and no USB host stack, the DDR vote at the keepalive minimum. Anything else: no
 * entry, the sleep as in stage 1, one line saying why.
 * UniXNU-piano (2026-11-30, L2S2P-DDR): the set grows past the host's three to every standing word of DRV2's ACTIVE TCSes (the
 * AMC, Sm8750RpmhAmcBcm) whose last word still votes — PianoA830's own CN0 and the boot chain's bandwidth BCMs, which hold the
 * AOP's ddr managers above 0 through the sleep otherwise; asleep 0x40000000 each, awake the AMC word read at the flush (the wake
 * restores exactly what stood). Each standing address is named and classed by the cmd-db probe (Sm8750CmdDbAt): a name that is a
 * clock / XO manager (A830SleepDdrClockClass) is NOT a bandwidth vote and is left out of the set (stage 4's to drop). */
enum : uint32_t {A830SleepDdrHostBcm=3,A830SleepDdrAmcBcm=16 /* Sm8750RpmhMaxCommands */,A830SleepDdrMaxBcm=A830SleepDdrHostBcm+A830SleepDdrAmcBcm};
/* A BCM of the sleep set: the host three as held, then the AMC's standing words. `name` is the cmd-db 4-ASCII name, "" when the
 * probe found none (a standing word needs no name to be voted); `clock` 1 marks a clock / XO class: not a bandwidth vote. */
struct A830SleepBcm {uint32_t addr;uint8_t vcd;uint32_t word;char name[9];uint32_t unit;uint16_t width;uint8_t aux8;uint8_t clock;};
struct A830SleepVote {uint32_t addr,sleep,wake;};                   /* one entry for the kernel's table */
enum : uint32_t {A830BcmCommit=1u<<30,A830BcmValid=1u<<29,A830BcmVote=0x0fffffffu};   /* BCM_TCS_CMD: commit, valid, x [27:14], y [13:0] */

/* The cmd-db names that are clock / XO managers, not bandwidth votes (SN4, the PCIe NoC's bus clock manager, votes a clock
 * rate: PianoWifi's kNocBcm, L2S2P-DDR's STOP gate — clock managers are stage 4's, never guessed here). 1: clock class. */
static inline uint8_t A830SleepDdrClockClass(const char *name)
{
    static const char *const clocks[]={"SN4"};
    if(!name)return 0;
    for(uint32_t i=0;i<sizeof clocks/sizeof *clocks;++i) {
        uint32_t j=0;
        while(name[j] && clocks[i][j] && name[j]==clocks[i][j])++j;
        if(!name[j] && !clocks[i][j])return 1;
    }
    return 0;
}

/* The entries for the N (<= A830SleepDdrMaxBcm) BCMs: a BCM whose word votes nothing (not valid, x = y = 0) and one of a
 * clock / XO class (clock 1) are left out; the rest ordered by VCD (stable; an address the probe could not name sorts last,
 * its own 0xf0+ slot), the commit bit on the last entry of each VCD and on no other, in both values, as Linux's tcs_list_gen
 * builds a set (the kernel writes the entries in registration order). Returns the count. */
static inline uint32_t A830SleepDdrVotes(const A830SleepBcm *bcm,uint32_t n,A830SleepVote *out)
{
    A830SleepBcm keep[A830SleepDdrMaxBcm];
    uint32_t count=0,unnamed=0;
    for(uint32_t i=0;bcm && i<n && i<A830SleepDdrMaxBcm;++i) {
        if(bcm[i].clock || !(bcm[i].word&(A830BcmValid|A830BcmVote)))continue;
        A830SleepBcm e=bcm[i];
        if(!e.name[0])e.vcd=(uint8_t)(0xef+(++unnamed));   /* unnamed: last, each its own slot (0xf0..0xff, 16 of them) */
        uint32_t at=count++;
        while(at>0 && keep[at-1].vcd>e.vcd) {keep[at]=keep[at-1];--at;}
        keep[at]=e;
    }
    for(uint32_t i=0;i<count;++i) {
        const uint32_t commit=i+1==count || keep[i+1].vcd!=keep[i].vcd?A830BcmCommit:0u;
        out[i].addr=keep[i].addr;
        out[i].sleep=commit;
        /* the kernel's BCM check refuses bits 31 and 28 set: the AMC word's other markers never reach the set */
        out[i].wake=(keep[i].word&~(A830BcmCommit|0x90000000u))|commit;
    }
    return count;
}

/* Why the DDR's entries are (not) registered at this PreSleep. */
enum A830SleepDdrVerdict : uint8_t {
    A830SleepDdrOk,             /* registered */
    A830SleepDdrOff,            /* piano-gpu-sleep-ddr is 0 (or piano-gpu-suspend is) */
    A830SleepDdrGpu,            /* the GPU is not in its full slumber, or the suspend's votes are not down */
    A830SleepDdrScanout,        /* the display's scan-out is not known stopped */
    A830SleepDdrUsb,            /* the USB gadget is not disconnected (kept for a host, not answered, no PianoDwc3) */
    A830SleepDdrUsbHost,        /* a USB host stack is configured (piano-usbhost) */
    A830SleepDdrVote,           /* the DDR vote is not held at the keepalive minimum */
};
struct A830SleepDdrInputs {
    bool enabled;               /* piano-gpu-sleep-ddr=1 with piano-gpu-suspend=1 */
    bool gpuDown;               /* kOff's outcome A830SuspendOk and this PreSleep's votes down */
    uint8_t scanout;            /* A830Scanout */
    bool usbQuiesced;           /* PianoDwc3: piano-usb-quiesced true */
    bool usbHost;               /* piano-usbhost above 0 */
    bool ddrHeld;               /* Sm8750RpmhHeldDdr */
    uint32_t ddrKbps;           /* the held vote */
};
static inline uint8_t A830SleepDdrGate(const A830SleepDdrInputs *in)
{
    if(!in->enabled)return A830SleepDdrOff;
    if(!in->gpuDown)return A830SleepDdrGpu;
    if(in->scanout!=A830ScanoutStopped)return A830SleepDdrScanout;
    if(in->usbHost)return A830SleepDdrUsbHost;
    if(!in->usbQuiesced)return A830SleepDdrUsb;
    if(!in->ddrHeld || in->ddrKbps)return A830SleepDdrVote;
    return A830SleepDdrOk;
}
static inline const char *A830SleepDdrName(uint8_t v)
{
    switch(v) {
    case A830SleepDdrOk:return "registered";
    case A830SleepDdrOff:return "off (piano-gpu-sleep-ddr=0)";
    case A830SleepDdrGpu:return "the GPU is not down with its votes";
    case A830SleepDdrScanout:return "the display's scan-out is not stopped";
    case A830SleepDdrUsb:return "the USB gadget is not disconnected (piano-usb-quiesced not true)";
    case A830SleepDdrUsbHost:return "a USB host stack is configured (piano-usbhost)";
    case A830SleepDdrVote:return "the DDR vote is not at the keepalive minimum";
    default:return "unknown";
    }
}

/* ---- UniXNU-piano (2026-11-30): the host CX/MX rails in the same DRV2 sleep set (L2 stage 3, piano-sleep-cx=1) -------------------
 * docs/power.md, private/host-checks/20261130-sleep-l3/ANALYSIS.md §7: stage 2's set drops every standing bandwidth word, and
 * the AOP's cxsd stayed 0 because the host CX/MX ARCs (cmd-db "cx.lvl", "mx.lvl", slave 3) are ACTIVE-only votes at NOM_L1 —
 * the AOP never sees a sleep corner for CX on DRV2. The same registration path as stage 2 (the kernel's table is generic,
 * {address, asleep, wake}, and its flush writes MSGID+addr+data into the SLEEP TCS, so an ARC level rides it as a BCM word
 * does — k27 0086 / 0087 unchanged, no new kernel patch): at PreSleep, after the DDR set registered, the two rail entries go
 * in too — asleep the retention corner (hlvl 0, the votes gone: what railVlvl=0 gives), awake the held level (NOM_L1 0x140
 * on the tablet) restored by the WAKE TCS, which the RSC plays as the CPU subsystem comes back, before the CPUs run and so
 * before any owner powers up; the board's PostResume puts the same level back through the ACTIVE votes, and kOn wakes the
 * GPU only after that.
 * The gate is the DDR gate's verdict plus the CX-collapse guards: the LLCC island reading reserved NOW (CX collapse resets
 * the board when it is not: C3, Ubuntu — the same live read the kernel's flush gate makes) and every owner of a CX/MX
 * consumer reporting its hardware down, ranked as ANALYSIS.md §2 lists them: PianoA830 itself (the DDR gate: the GPU in its
 * full slumber with its votes down, the scan-out stopped, the gadget quiesced), the MMX clients (mxc.lvl / mmcx.lvl / MM1:
 * a client whose need stands keeps MX — and through the MMCX parent, CX — up), NativeUfs (the link in Hibern8: CX's parent
 * clock domain must be free: C10/C11), PianoWifi (PCIe0 and the QMP PHY parked: WLAN_EN low, PERST# asserted, rails given
 * back). Any one of them not down: the set stays exactly as stage 2 left it and one line names the blocker (blocked-by). */
enum A830SleepCxVerdict : uint8_t {
    A830SleepCxOk,              /* registered */
    A830SleepCxOff,             /* machdep.piano_sleep_cx is 0: today's behaviour exactly */
    A830SleepCxDdr,             /* the DDR set is not registered (this entry rides that gate) */
    A830SleepCxIslandArg,       /* piano-llcc-island-live is not 1: nobody reads the island at the freeze */
    A830SleepCxIsland,          /* the island does not read reserved now: CX collapse would reset the board */
    A830SleepCxVideo,           /* PianoVideo's MMX need stands (the core or its rails are up) */
    A830SleepCxCamera,          /* PianoCamera's MMX need stands */
    A830SleepCxMmOther,         /* another MMX client's need stands (the reserved display / GPU slots) */
    A830SleepCxWifi,            /* PianoWifi has not parked PCIe0 for this sleep (or reports no state at all) */
    A830SleepCxUfs,             /* NativeUfs has not put the link into Hibern8 for this sleep */
    A830SleepCxRails,           /* the gate passed but the rails give no entry: the votes are not held, or a saved level is 0
                                 * (sleep would equal wake) — the board's check after the builder answers, never the gate's */
};
struct A830SleepCxInputs {
    bool enabled;               /* machdep.piano_sleep_cx reads 1 now (the live switch) */
    bool ddrRegistered;         /* the DDR set fully registered at this PreSleep */
    bool islandLive;            /* piano-llcc-island-live=1 */
    bool islandReserved;        /* the two island words read now: reserved ways 0x7fffffff, no bonus way */
    bool mmxVideoDown;          /* no need recorded for the video client (mxc, mmcx, MM1) */
    bool mmxCameraDown;         /* none for the camera client */
    bool mmxOtherDown;          /* none for the reserved display / GPU slots */
    bool wifiParked;            /* parked for the latest sleep: parked-for >= sleeps */
    bool ufsHibernated;         /* the link in Hibern8 with the queue held for this sleep */
};
static inline uint8_t A830SleepCxGate(const A830SleepCxInputs *in)
{
    if(!in->enabled)return A830SleepCxOff;
    if(!in->ddrRegistered)return A830SleepCxDdr;
    if(!in->islandLive)return A830SleepCxIslandArg;
    if(!in->islandReserved)return A830SleepCxIsland;
    if(!in->mmxVideoDown)return A830SleepCxVideo;
    if(!in->mmxCameraDown)return A830SleepCxCamera;
    if(!in->mmxOtherDown)return A830SleepCxMmOther;
    if(!in->wifiParked)return A830SleepCxWifi;
    if(!in->ufsHibernated)return A830SleepCxUfs;
    return A830SleepCxOk;
}
static inline const char *A830SleepCxName(uint8_t v)
{
    switch(v) {
    case A830SleepCxOk:return "registered";
    case A830SleepCxOff:return "off (machdep.piano_sleep_cx=0)";
    case A830SleepCxDdr:return "blocked-by PianoA830: the DDR set is not registered";
    case A830SleepCxIslandArg:return "blocked-by the LLCC island: piano-llcc-island-live is not 1";
    case A830SleepCxIsland:return "blocked-by the LLCC island: it does not read reserved now";
    case A830SleepCxVideo:return "blocked-by PianoVideo: its MMX need stands";
    case A830SleepCxCamera:return "blocked-by PianoCamera: its MMX need stands";
    case A830SleepCxMmOther:return "blocked-by PianoMmVotes: another client's need stands";
    case A830SleepCxWifi:return "blocked-by PianoWifi: PCIe0 is not parked for this sleep";
    case A830SleepCxUfs:return "blocked-by NativeUfs: the link is not in Hibern8 for this sleep";
    case A830SleepCxRails:return "blocked-by PianoA830: the rails' votes are not held";
    default:return "unknown";
    }
}

#ifdef __cplusplus
extern "C" {
#endif
/* The orchestrator's steps (Adreno830Start.cpp; thread context; NotReady before S10 bound the power state). */
int32_t adreno830_suspend_gpu(uint32_t idleWaitMs,A830SuspendReport *report);
int32_t adreno830_suspend_votes(uint8_t scanout,const A830SuspendConfig *config,A830SuspendReport *report);
int32_t adreno830_resume_votes(A830SuspendReport *report);
int32_t adreno830_resume_gpu(bool wake,A830SuspendReport *report);
/* The host votes as held now (for lines; vlvl and kBps), and whether a suspend's votes are down. */
void adreno830_host_votes(uint32_t *ddrKbps,uint32_t *cxVlvl,uint32_t *mxVlvl,bool *votesDown);
/* UniXNU-piano (2026-11-30): the sleep set's BCMs as they stand at the flush, at most `max` entries of `out`: the host
 * SH0 / MC0 / ACV first (the words Sm8750RpmhHostDdrRequest gives for the held vote), then the AMC's standing words
 * (Sm8750RpmhAmcBcm) for every address the host three do not cover, each named and classed by the cmd-db probe
 * (Sm8750CmdDbAt on the snapshot S0 took: the 4-ASCII name, its aux, A830SleepDdrClockClass into `clock`). 0 while the
 * DDR vote is not held or the suspend's votes are not down (as before). *kbps (optional) gets the held vote. */
uint32_t adreno830_sleep_ddr_bcms(A830SleepBcm *out,uint32_t max,uint32_t *kbps);
/* UniXNU-piano (2026-11-30): the AMC's standing words alone, named and classed the same way, read now (no held check):
 * the sleep set's extras and the boot line's survey. */
uint32_t adreno830_amc_standing(A830SleepBcm *out,uint32_t max);
/* UniXNU-piano (2026-11-30, L2 stage 3): the host CX/MX rail entries for the same kernel table, at most `max` of `out`:
 * cx.lvl first, then mx.lvl, asleep the retention corner (0: the votes gone), awake the level gSaved holds (what
 * PostResume puts back before kOn wakes the GPU — the same value the WAKE TCS restores). 0 when this PreSleep's votes
 * are not down, the rails are not held, a rail's saved level is 0 (the kernel refuses sleep==wake), or its address is
 * not there; an entry's wake is a level, so the commit bit plays no part here (slave 3, the kernel's check is <= 0xff). */
uint32_t adreno830_sleep_cx_entries(A830SleepVote *out,uint32_t max);
#ifdef __cplusplus
}
#endif
#endif
