/* SPDX-License-Identifier: MIT */
#ifndef A830_IDLE_H
#define A830_IDLE_H
#include <stddef.h>
#include <stdint.h>

/* UniXNU-piano (macOS 27, compiled with ADRENO830_MACOS): the GPU's idle power policy, piano-gpu-idle (docs/drivers/gpu.md §6).
 *
 * What the driver held all day before: P0 (no slumber), the DCVS's wake boost to the ceiling for 50 ms on every submission after 64 ms
 * of quiet (a login screen at ~10 frames a second spent 47 % of its time at 342 MHz for 2.5 ms of work a frame), the DCVS service
 * thread awake every 16 ms window whether or not anything ran, and the host votes on apps DRV-2 that nothing ever lowers: CX and MX at
 * the top of their cmd-db tables and DDR at bus level 11 (18.6 GB/s, the table's top), with ACV. Those host votes are the HLOS's only
 * votes on this system (ARCHITECTURE 4.3.3: UFS and MDP have none of their own), so they keep the DDR at its top frequency and the
 * CX/MX rails at their top voltage for everything, all the time.
 *
 * The levels:
 *   0: as before.
 *   1: the DCVS floor: no wake boost (an isolated frame runs at the floor: 2.5 ms of 342 MHz work is about 5 ms at 160 MHz, inside a
 *      120 Hz frame; a sustained load still climbs through the governor's up rules within a window or two), and while the governor sits
 *      idle at the floor its window is windowMs (250 ms) instead of 16 ms: the first submission wakes the thread anyway
 *      (A830Dcvs::noteSubmit), so nothing waits for that window.
 *   2: 1, and the boot bandwidth vote goes once the GMU votes the GPU's own (Linux on this GPU drops its boot vote the same way; a
 *      kept one holds the DDR at its top speed): at S10 the host DDR vote falls to the display's floor for the rest of the boot
 *      (unless pagani-gpu-ddr-floor chose a floor), the GMU adding what each GPU level needs (its bus table) while the GPU runs.
 *      And after idleMs (1000 ms) with nothing submitted, nothing in flight and no holder: the idle votes, the host DDR vote at the
 *      display's floor (when a chosen floor is above it) and the host CX/MX votes at railVlvl (NOM_L1; never raised by this), held
 *      until the next submission, and with slumber (piano-gpu-idle-slumber=1) the GPU's full slumber (A830PowerState P1, CX
 *      collapsed, the GMU's own votes dropped through its RSC's sleep) after the same idleMs.
 *      The GPU needs none of the host votes for its own work: the GMU votes its GX, CX and DDR through the GPU's RSC, so the host
 *      votes go back up (rails first, then DDR) on the DCVS thread right after the first submission and the GPU's work does not wait
 *      for them; a wake from slumber starts at the host's idle rails, which are above every CX level the GMU's own table asks (its
 *      500/650 MHz at LOW_SVS/SVS).
 *      The DDR floor: what the panel's scanout reads from DDR (the GOP framebuffer, width x height x 4 bytes at 120 Hz: 3.28 GB/s at
 *      3200x2136) twice over (the fetch is bursty, and the CPU copies frames into it), at the lowest bus level that holds it: level 5,
 *      6.67 GB/s, on piano. Linux on this tablet (the Ubuntu port's DT, read as facts) votes the boot framebuffer's display path at
 *      3.28 GB/s average, 4.26 GB/s peak (the 2310-line vertical total), and its DPU at least 0.8 GB/s peak: level 5 is above all three.
 *      NOM_L1 for CX and MX: the same DT holds MMCX at NOM_L1 for the boot framebuffer (the MDP at 575 MHz), and on SM8750 MMCX has CX
 *      as its parent domain, so Linux keeps CX at NOM_L1 while the panel is lit; UFS at HS-G5 (403 MHz), USB and PCIe Gen3 need NOM.
 *      MMCX itself is never voted by this driver (what the boot stages voted stays). A failed vote ends the idle votes for the boot (the
 *      held votes are put back first, best effort); a failed slumber entry or wake ends the slumber for the boot (A830PowerState, after
 *      the recovery).
 * Slumber and the lowered host votes never ran on any hardware before piano (Adreno830 PROGRESS: the slumber rounds of M13 were never
 * run on the 13T; Linux slumbers this GPU 66 ms after its last work and runs IFPC): level 1 is the default; level 2 is the A/B's
 * (docs/drivers/gpu.md, "GPU idle power"). */

struct A830IdleConfig {
    uint8_t mode=0;            /* piano-gpu-idle: 0, 1 or 2 (above) */
    bool slumber=true;         /* piano-gpu-idle-slumber: with mode 2, also the full slumber */
    uint32_t idleMs=1000;      /* piano-gpu-idle-ms: quiet this long -> the idle votes (and slumber) */
    uint32_t windowMs=250;     /* the DCVS window while the governor idles at the floor */
    uint8_t ddrLevel=5;        /* piano-gpu-idle-ddr: the host DDR bus level while idle (the board computes the default) */
    uint32_t railVlvl=0x140;   /* piano-gpu-idle-rails: host CX/MX vlvl while idle (0x140 NOM_L1); 0 = keep the rails */
    bool activeMin=false;      /* piano-gpu-idle-active-min=1: level 1 at active idle on the guarded daily fullopp curve */
    uint8_t liveVotes=0;       /* piano-gpu-idle-votes: mode 1's idle votes at boot (A830IdleVotesRails | A830IdleVotesDdr), 0 none */
    uint32_t liveSlumberMs=0;  /* piano-gpu-idle-p1: mode 1's CX-keeping slumber at boot, the quiet time in ms (0 off; below) */
    uint8_t follow=0;          /* piano-gpu-votes-follow: mode 1's host votes follow need from the boot (0 off, 1 on; below) */
    uint32_t followCpuMhz=2400;/* piano-gpu-votes-follow-cpu: the CPU step's threshold in MHz (0 no CPU input; below) */
};

/* UniXNU-piano (gpu-slumber, 2026-11-29; private GPU-SLUMBER.md): mode 1's CX-keeping slumber as a run-time switch. The daily line
 * configures no slumber (P1 comes from pagani-gpu-slumber or mode 2, and S10 refuses mode 2 on the guarded fullopp curve), so GX, its
 * rail and the GMU stayed up at the floor level all day. With the switch A830PowerState runs its CX-keeping slumber (S1..S9: the GMU
 * stopped through PREPARE_SLUMBER and its RSC's sleep, GX off, CX, the SMMU and the GPU_CC clocks kept) after `ms` of quiet; the next
 * submission, VM map/free or GPU-time read wakes it through the bring-up the recovery runs (gmuStart with the RSC wake, no firmware
 * reload, CP, secure resume). The full collapse (CX off) and IFPC stay off the daily line. machdep.piano_gpu_idle_p1 (root) and
 * piano-gpu-idle-p1=N: 0 off, 1 on after piano-gpu-idle-ms, 100..60000 on after that many ms; anything else refused. A failed entry
 * or wake: the recovery takes the GPU and P1 is off for the boot (A830PowerStats::slumberBlocked). */
enum : uint32_t {A830IdleP1MinMs=100,A830IdleP1MaxMs=60000};
/* The switch's value -> the quiet time (ms, 0 off); -1 for a value it refuses. bootMs: piano-gpu-idle-ms (what 1 means). */
static inline int A830IdleP1Ms(uint32_t value,uint32_t bootMs,uint32_t *ms)
{
    uint32_t out=0;
    if(value==1)out=bootMs<A830IdleP1MinMs?uint32_t(A830IdleP1MinMs):bootMs>A830IdleP1MaxMs?uint32_t(A830IdleP1MaxMs):bootMs;
    else if(value>=A830IdleP1MinMs && value<=A830IdleP1MaxMs)out=value;
    else if(value)return -1;
    if(ms)*ms=out;
    return 0;
}
/* machdep.piano_gpu_idle_p1_state (adreno830_idle_p1_state): the switch and A830PowerState's own counters since the boot. */
struct A830IdleP1State {
    uint32_t mode,ms,phase;              /* piano-gpu-idle, the switch (0 off), A830PowerPhase now */
    uint32_t entries,aborts,failures,wakes,blocked;
    uint32_t lastWakeUs,maxWakeUs,lastEntryUs;
    uint32_t gxOff,gxOn;                 /* entries that found GFX_PWR_CLK_STATUS GX off / GX still on after S9 */
    uint64_t sleptMs;                    /* time asleep, the finished sleeps */
};

/* UniXNU-piano (idle-power, 2026-11-29): the idle votes as a run-time switch in mode 1, the daily line's mode (its guarded fullopp
 * curve refuses mode 2). What stays as mode 1 has it: no slumber, no S10 drop of the boot DDR vote. What the switch adds, per bit,
 * is mode 2's part (b) alone: after idleMs of quiet the host CX/MX votes at railVlvl (bit 0) and the host DDR vote at the display's
 * floor (bit 1), back at the next submission, rails first. machdep.piano_gpu_idle_votes (root writes) and piano-gpu-idle-votes=N
 * (default 0: nothing changes, the tick returns at once). A change while the votes are down puts them back first; the next look
 * takes down what the new mask says. Mode 2 is the whole mask from the start and the switch is refused there. */
enum : uint32_t {A830IdleVotesRails=1u,A830IdleVotesDdr=2u,A830IdleVotesAll=3u};
/* The mask in force: mode 2 all, mode 1 the switch, mode 0 none. */
static inline uint32_t A830IdleVotesMask(uint8_t mode,uint32_t live)
{
    return mode>=2?uint32_t(A830IdleVotesAll):mode==1?(live&A830IdleVotesAll):0u;
}
/* The switch's state for machdep.piano_gpu_idle_votes_state (adreno830_idle_votes_state): written by the DCVS thread at each look. */
struct A830IdleVotesState {
    uint32_t mode,mask,applied;     /* piano-gpu-idle, the mask in force, the mask the votes now down went down under (0: up) */
    uint32_t down,blocked;          /* the votes are down now; a vote failed, none for the rest of the boot */
    uint32_t downs,ups,failures;    /* since the boot */
    uint64_t downMs;                /* time down since the boot, to the DCVS thread's last look */
    uint32_t cxVlvl,mxVlvl,ddrKbps; /* the host votes now */
    /* gpu-votes-follow (below): the switch, the CPU threshold, blocked by a failure; what the last look chose and why */
    uint32_t follow,followCpuMhz,followBlocked;
    uint32_t followReason;          /* A830FollowReason of the DDR choice */
    uint32_t followLevel;           /* the GMU level the need came from (0: the GPU asleep or recovering) */
    uint32_t followDdrLevel,followRailsTop;   /* the need's DDR bus level and whether the rails had to be at the top */
    uint32_t followCpuSeenMhz;      /* the CPU input at the last look (the highest cluster's MHz; 0 none) */
    uint32_t followVotes,followFailures;      /* host votes the follow sent, failed ones; since the boot */
};

/* UniXNU-piano (gpu-votes-follow, 2026-11-29; private 20261129-idle-power/AERIAL-POWER.md fix 1, GPU-VOTES-FOLLOW.md): the host votes
 * follow need instead of activity. Before it, the daily line held the host CX/MX votes at the top of their tables and the host DDR vote
 * at level 11 (18.6 GB/s) whenever anything had been submitted in the last piano-gpu-idle-ms: a steady animation or video (the lock
 * screen's Aerial: 80 submissions a second, the GPU at 832 MHz and 48 % busy) kept the whole SoC at its top votes for as long as it
 * played. The GPU itself needs none of the host votes: its GMU votes GX (with MX as the secondary rail and the dependency votes:
 * A830Votes.h, the same as Linux a6xx_gmu_rpmh_arc_votes_init / dep_votes_init and KGSL), its own CX (500/650 MHz at LOW_SVS/SVS) and
 * its DDR (the level's bus-freq, Linux's opp-peak-kBps) through the GPU's RSC. The host votes are the HLOS's for everything else that
 * has no voter of its own on this system: the lit panel's scanout and MDP (MMCX under CX), UFS, and the CPU (no CPU bandwidth monitor).
 * With the switch, on the DCVS thread at each look, from the GMU level the DCVS voted (A830DcvsOps::noteLevel):
 *   DDR  = the highest of: the display's scanout floor (A830IdleConfig::ddrLevel, level 5 on piano); the GPU level's qcom,bus-min (what
 *          KGSL's bus DCVS never goes below at that level; 7 at 832 MHz, 11 from 967 MHz on); the CPU step (any cluster at or above
 *          followCpuMhz: level A830FollowCpuLevel; at or above followCpuMhz + A830FollowCpuTopMhz: the top). Never above the vote S5 left
 *          (the boot level, 11 on the daily line).
 *   CX/MX = railVlvl (NOM_L1, the lit panel's level) while the GPU level's GX vlvl is at or below it; the top of their tables (as S1 set
 *          them) for a GX level above it (1050 MHz and up: 0x1a0..0x1c4), so the host never asks less than the MX the GX corner
 *          depends on, whatever the GMU votes.
 * Raised at once, lowered only after the need stayed lower for A830FollowHoldMs (the highest need of that time). A failed vote puts the
 * rails and DDR back to the top and the follow is off for the boot. While the switch is on it owns the host votes: the idle votes'
 * machine (piano_gpu_idle_votes) takes nothing down (an idle GPU's need already is their level). Off again: back to the top at the next
 * look. machdep.piano_gpu_votes_follow (root, 0|1), machdep.piano_gpu_votes_follow_cpu (root, 0 or 1000..5000 MHz), the fields above. */
enum : uint32_t {A830FollowHoldMs=250,A830FollowCpuPollMs=200,A830FollowCpuLevel=8,A830FollowCpuTopMhz=800,
                 A830FollowCpuMinMhz=1000,A830FollowCpuMaxMhz=5000};
enum A830FollowReason : uint8_t {
    A830FollowOff=0,       /* the switch is off (or the follow is blocked): the votes are the boot's */
    A830FollowDisplay=1,   /* the display's floor */
    A830FollowGpu=2,       /* the GPU level's bus-min */
    A830FollowCpu=3,       /* the CPU step */
    A830FollowCpuTop=4,    /* the CPU's top step */
    A830FollowFailed=5,    /* a vote failed: the top, no follow for the boot */
};
/* The switch's CPU value: 0 (no CPU input) or A830FollowCpuMinMhz..A830FollowCpuMaxMhz; false for anything else. */
static inline bool A830FollowCpuValid(uint32_t mhz) {return !mhz || (mhz>=A830FollowCpuMinMhz && mhz<=A830FollowCpuMaxMhz);}
struct A830FollowNeed {uint8_t ddrLevel;bool railsTop;uint8_t reason;};
/* The need for one look. gmuLevel: the DCVS's (0 asleep); gxVlvl, busMin: that level's qcom,level and qcom,bus-min; floorLevel: the
 * display's; topLevel: the level S5 left (the follow never asks more); railVlvl: the idle rails (0 keeps them at the top); cpuMhz: the
 * busiest cluster's frequency now (0 unknown); cpuStepMhz: the threshold (0 no CPU input). */
static inline A830FollowNeed A830FollowNeedOf(uint8_t gmuLevel,uint32_t gxVlvl,uint8_t busMin,uint8_t floorLevel,uint8_t topLevel,
    uint32_t railVlvl,uint32_t cpuMhz,uint32_t cpuStepMhz)
{
    A830FollowNeed need{floorLevel,false,A830FollowDisplay};
    if(gmuLevel && busMin>need.ddrLevel) {need.ddrLevel=busMin;need.reason=A830FollowGpu;}
    if(cpuStepMhz && cpuMhz>=cpuStepMhz) {
        const uint8_t cpu=cpuMhz>=cpuStepMhz+A830FollowCpuTopMhz?topLevel:uint8_t(A830FollowCpuLevel);
        if(cpu>need.ddrLevel) {need.ddrLevel=cpu;need.reason=cpuMhz>=cpuStepMhz+A830FollowCpuTopMhz?A830FollowCpuTop:A830FollowCpu;}
    }
    if(need.ddrLevel>topLevel)need.ddrLevel=topLevel;
    need.railsTop=!railVlvl || (gmuLevel && gxVlvl>railVlvl);
    return need;
}
/* One value the follow holds (the DDR kBps, or the rails as 0 idle / 1 top): raised at once, lowered to the highest need of the last
 * holdNs once the need stayed below what is held that long. step returns true when *held changed; *next (unchanged when 0 wanted) gets
 * the time a pending lowering is due. */
struct A830FollowHeld {
    bool have=false;
    uint32_t held=0,windowMax=0;
    uint64_t belowSince=0;
    bool step(uint64_t now,uint32_t need,uint64_t holdNs,uint64_t *next)
    {
        if(!have || need>held) {have=true;held=need;belowSince=0;return true;}
        if(need==held) {belowSince=0;return false;}
        if(!belowSince) {belowSince=now;windowMax=need;}
        else if(need>windowMax)windowMax=need;
        if(now-belowSince>=holdNs) {held=windowMax;belowSince=0;return true;}
        if(next && (!*next || belowSince+holdNs<*next))*next=belowSince+holdNs;
        return false;
    }
    void reset() {have=false;held=windowMax=0;belowSince=0;}
};

/* The display scanout's DDR floor: the lowest level of the bus table (kBps, ascending) holding the scanout's read rate (width x height x
 * bytesPerPixel x hz) times marginPermille / 1000; the top level when none does. *scanoutKbps (may be null) gets the scanout's own rate. */
static inline uint8_t A830IdleScanoutLevel(const uint32_t *kbps,uint8_t levels,uint32_t width,uint32_t height,uint32_t bytesPerPixel,
    uint32_t hz,uint32_t marginPermille,uint32_t *scanoutKbps)
{
    const uint64_t rate=uint64_t(width)*height*bytesPerPixel*hz/1000;   /* kBps */
    const uint64_t need=rate*marginPermille/1000;
    if(scanoutKbps)*scanoutKbps=rate>0xffffffffu?0xffffffffu:uint32_t(rate);
    if(!kbps || !levels)return 0;
    for(uint8_t level=0;level<levels;++level)
        if(kbps[level]>=need)return level;
    return uint8_t(levels-1);
}

/* (The idle rails' level arithmetic is Sm8750RpmhHostRailsIdle's.) What the DCVS service thread does with the host votes at each look. */
enum A830IdleAction : uint8_t {A830IdleKeep,A830IdleDown,A830IdleUp};

/* The idle votes' state (the DCVS thread's alone). step: quiet = nothing in flight and no holder, the GPU up or asleep (not being
 * recovered); lastActivity = the newest submission's time (ns, may be later than now: it was stamped after now was read). Returns the
 * action and sets *next to the time of the next look it needs (0: none). done: the action's outcome; a failure blocks the idle votes for
 * the boot (an Up that failed leaves them recorded down: the caller tries Up again on the next activity, a failed Down is not retried). */
struct A830IdleVotes {
    bool down=false,blocked=false;
    uint64_t downAt=0,activityAtDown=0;
    uint32_t downs=0,ups=0,failures=0;
    A830IdleAction step(uint64_t now,bool quiet,uint64_t lastActivity,uint32_t idleMs,uint64_t *next)
    {
        if(next)*next=0;
        const uint64_t wait=uint64_t(idleMs)*1000000u;
        if(down) {
            /* Any work since the votes went down, or the GPU not quiet (a recovery, work in flight): up at once. */
            if(!quiet || lastActivity!=activityAtDown)return A830IdleUp;
            return A830IdleKeep;
        }
        if(blocked || !quiet)return A830IdleKeep;
        if(lastActivity>now || now-lastActivity<wait) {
            if(next)*next=lastActivity+wait;
            return A830IdleKeep;
        }
        return A830IdleDown;
    }
    void done(A830IdleAction action,bool ok,uint64_t now,uint64_t lastActivity)
    {
        if(action==A830IdleDown) {
            if(ok) {down=true;downAt=now;activityAtDown=lastActivity;++downs;}
            else {blocked=true;++failures;}
        } else if(action==A830IdleUp) {
            if(ok) {down=false;++ups;}
            else {blocked=true;++failures;}
        }
    }
};

/* What the tick does after A830IdleVotes::step: `stepped` is its answer, `down` and `applied` what is down now and under which mask.
 * A mask that changed under votes that are down: Up (also when step said Keep); no mask: never Down. *again: look again at once
 * (the votes just came back for a new non-empty mask). */
static inline A830IdleAction A830IdleLiveAction(A830IdleAction stepped,bool down,uint32_t mask,uint32_t applied,bool *again)
{
    if(again)*again=false;
    if(down && mask!=applied) {
        if(again)*again=mask!=0;
        return A830IdleUp;
    }
    if(!mask && stepped==A830IdleDown)return A830IdleKeep;
    return stepped;
}

/* Which transitions get a console line of their own: the first 8, then every 10th, 100th, ...; the rest go into the minute's summary. */
static inline bool A830IdleLogged(uint32_t count)
{
    if(count<=8)return count!=0;
    uint64_t mark=1;
    while(mark<count)mark*=10;
    return mark==count;
}

/* One transition (or the minute's summary) for the console: the orchestrator decides which (A830IdleLogged), the board prints it as a
 * "PianoA830: gpu idle ..." line (adreno830_board_idle_event). */
enum A830IdleEventKind : uint8_t {
    A830IdleEventDown,      /* the idle votes went down after quietMs */
    A830IdleEventUp,        /* back up after they held downMs */
    A830IdleEventSlumber,   /* the GPU slumbered (A830PowerState P1), entryUs */
    A830IdleEventWake,      /* woke after asleepMs, the wake (what the first submission waited) wakeUs */
    A830IdleEventFailed,    /* a vote failed (result: the Sm8750Rpmh status); the idle votes are off for the boot */
    A830IdleEventSlumberOff,/* a slumber or a wake failed (A830PowerState); P1 is off for the boot */
    A830IdleEventSummary,   /* the last minute: counts, time down, the longest wake */
    A830IdleEventFloor,     /* S10, mode 2: the boot DDR vote dropped to the display's floor (result 0) or could not (result) */
    A830IdleEventFollow,    /* gpu-votes-follow: a change of the followed votes (count: the follow's votes; us: the GMU level;
                               result: the A830FollowReason); logged as A830IdleLogged says, the rest in the summary */
    A830IdleEventFollowFailed, /* a followed vote failed (result: the Sm8750Rpmh status): the top, no follow for the boot */
};
struct A830IdleEvent {
    uint8_t kind;
    uint32_t count;               /* the transition's own count since the boot */
    uint64_t ms;                  /* Down: quiet before it; Up: how long the votes were down; Wake: asleep; Summary: the period */
    uint32_t us;                  /* Slumber: the entry; Wake: the wake */
    uint32_t ddrLevel,ddrKbps;    /* the host DDR vote after the transition */
    uint32_t cxVlvl,mxVlvl;       /* the host rails after it */
    int32_t result;               /* Failed */
    uint32_t downs,ups,slumbers,wakes,maxWakeUs,downPermille;   /* Summary: in the period */
    uint32_t follows;             /* Summary: the follow's votes in the period (gpu-votes-follow) */
};

/* UniXNU-piano (piano-dark-idle bit 1, 2026-11-29; package/include/PianoDarkIdle.h, docs/power.md "Dark idle"): the GPU's display-off
 * mode. While the display is dark and machdep.piano_dark_idle has bit 1 the DCVS service thread takes the dark branch at its next look:
 *   - the CX-keeping slumber after A830DarkSlumberMs (100 ms) of quiet (mode 1's run-time switch, where it may run: idleP1Allowed);
 *   - the idle votes' DDR bit on whatever the switch says, and their DDR floor the scan-out's at its published rate (PianoDpu's slot:
 *     10 Hz with bit 0) instead of the lit 120 Hz one; never a vote above the lit floor (the DCVS owns those);
 *   - the service thread parked while the GPU slumbers and nothing is pending (A830DarkParkDeadline): no 1 s status look.
 * Lit (the pre-lit point, before PianoDpu's up-switch and the backlight; or bit 1 cleared): the switch's own slumber time and mask again,
 * the DDR vote back at the lit floor if it sat lower, a slumbering GPU woken (its first frame waits for nothing), then the lit report.
 * A faster scan-out at any other time raises the vote first (adreno830_dark_scanout_raise, PianoDpu's call before its up-switch). */
enum : uint32_t {A830DarkSlumberMs=100,A830DarkParkMs=60000};
enum A830DarkOp : uint8_t {A830DarkNone=0,A830DarkEnter=1,A830DarkLeave=2};
enum A830DarkStep : uint8_t {A830DarkEnterBegin=0,A830DarkEnterEnd=1,A830DarkLeaveDone=2};
/* The CX-keeping slumber's quiet time in force (0 off): dark and allowed: A830DarkSlumberMs; else the switch's own. */
static inline uint32_t A830DarkSlumber(bool dark,bool allowed,uint32_t userMs)
{
    return dark && allowed?uint32_t(A830DarkSlumberMs):userMs;
}
/* The idle votes' mask in force (mode 1's live mask): the DDR bit added while dark. */
static inline uint32_t A830DarkVotesMask(bool dark,uint32_t userMask)
{
    return dark?(userMask|A830IdleVotesDdr)&A830IdleVotesAll:userMask&A830IdleVotesAll;
}
/* The idle DDR floor in force: the scan-out's level at its published rate while dark (0 Hz: unknown, the lit floor), never above lit. */
static inline uint8_t A830DarkDdrLevel(bool dark,uint8_t litLevel,uint8_t scanoutLevel,uint32_t scanoutHz)
{
    return dark && scanoutHz && scanoutLevel<litLevel?scanoutLevel:litLevel;
}
/* With the idle votes down: move the held DDR vote to the floor in force? Only between floors at or below the lit one. */
static inline bool A830DarkDdrMove(uint32_t heldKbps,uint32_t wantKbps,uint32_t litKbps)
{
    return wantKbps && heldKbps!=wantKbps && heldKbps<=litKbps && wantKbps<=litKbps;
}
/* The service thread's next deadline: parked (now + A830DarkParkMs, or an earlier idle-votes deadline) while the mode holds, the GPU
 * slumbers and nothing is pending; else `next` as computed. Never earlier than `next`. */
static inline uint64_t A830DarkParkDeadline(bool park,bool slumbered,bool quiet,uint64_t now,uint64_t next,uint64_t idleNext)
{
    if(!park || !slumbered || !quiet)return next;
    uint64_t parked=now+uint64_t(A830DarkParkMs)*1000000ull;
    if(idleNext && idleNext>now && idleNext<parked)parked=idleNext;
    return parked>next?parked:next;
}
/* What the board's slot says the GPU did (its state line words). */
struct A830DarkReport {
    uint8_t op;                 /* A830DarkEnter or A830DarkLeave */
    bool slumberAllowed,undone,woke;
    uint32_t slumberMs,mask;    /* in force after it */
    uint8_t ddrLevel;           /* the idle DDR floor in force */
    uint32_t scanoutHz,ddrKbps; /* the scan-out rate it follows, the host DDR vote held now */
    int32_t wakeResult;
};

#ifdef __cplusplus
extern "C" {
#endif
/* piano-dark-idle bit 1 (above): the board's slot (weak defaults in Adreno830Start.cpp: nothing to do, the host tests). op: what to do
 * now (A830DarkOp; *scanoutHz the published scan-out rate, 0 unknown); step: the slot's transitions (true: done, false for EnterBegin /
 * EnterEnd: do not enter / undo); level: the DDR floor of a scan-out at hz (0xff: unknown). kick wakes the service thread. */
uint8_t adreno830_board_dark_op(uint32_t *scanoutHz);
bool adreno830_board_dark_step(uint8_t step);
uint8_t adreno830_board_scanout_level(uint32_t hz);
void adreno830_board_dark_report(const A830DarkReport *report);
void adreno830_dark_kick(void);
/* PianoDpu's raise before a faster scan-out (the board's piano-gpu-scanout-raise): the host DDR vote at least the floor for hz, now. */
int adreno830_dark_scanout_raise(uint32_t hz);
/* A live PCIe link's DDR floor (PianoWifi, the board's piano-ddr-floor): folded into every host DDR vote while set. */
int adreno830_pcie_ddr_floor(uint32_t kbps);
/* Board hooks (board/PianoA830Board.cpp, PianoA830.cpp); weak defaults in Adreno830Start.cpp: mode 0 and no line. */
void adreno830_board_idle(A830IdleConfig *config);
void adreno830_board_idle_event(const A830IdleEvent *event);
/* The run-time switch (Adreno830Start.cpp). set: 0, or -1 for a mask above A830IdleVotesAll or outside mode 1. */
int adreno830_idle_votes_set(uint32_t mask);
void adreno830_idle_votes_state(A830IdleVotesState *state);
/* The CX-keeping slumber's switch (Adreno830Start.cpp). set: 0; -1 a value A830IdleP1Ms refuses; -2 outside mode 1, before the power
 * state is bound, or on the strict R3b line (pagani-gpu-r3b=1 without pagani-gpu-daily=1). */
int adreno830_idle_p1_set(uint32_t value);
void adreno830_idle_p1_state(A830IdleP1State *state);
/* gpu-votes-follow (Adreno830Start.cpp): set 0 or 1 / a CPU threshold (A830FollowCpuValid); -1 a value it refuses, -2 outside mode 1.
 * The state is in adreno830_idle_votes_state. */
int adreno830_votes_follow_set(uint32_t on);
int adreno830_votes_follow_cpu_set(uint32_t mhz);
/* Board hook (board/PianoA830.cpp; weak default 0 = no CPU input): the busiest CPU cluster's frequency now, in MHz (PianoThermal's
 * "piano-thermal-cpu-mhz"). Called from the DCVS thread at most every A830FollowCpuPollMs while the follow is on. */
uint32_t adreno830_board_cpu_mhz(void);
#ifdef __cplusplus
}
#endif
#endif
