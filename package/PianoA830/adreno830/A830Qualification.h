/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Leo Zhang
 * R3a is an operator qualification, not a daily frequency policy. One heartbeat owns the sensor state;
 * requests, the ceiling and the fault latch cross threads atomically. Never waits for the power/HFI mutex.
 */
#ifndef A830_QUALIFICATION_H
#define A830_QUALIFICATION_H
#include "A830Recovery.h"
#include "A830R3bThermal.h"
#include "Sm8750Tsens.h"
#include "../../include/PianoBoardTemps.h"

enum A830QualReason : uint32_t {A830QualNone,A830QualVote,A830QualGpuHot,A830QualBoardHot,A830QualSensor,A830QualExpired};
// Current pre-arm blockers, distinct from the first armed-run fault (reason). Diagnostic only.
enum A830QualInhibit : uint32_t {A830QualGpuInvalid=1,A830QualBoardInvalid=2,A830QualGpuOver=4,
    A830QualBoardOver=8,A830QualNeedRounds=16};
class A830Qualification {
public:
    void init(A830PowerState *power,A830Recovery *recovery,bool r3b=false,void (*unsafe)(void *,A830ExitOrigin)=nullptr,
              bool residency607=false) {
        power_=power;recovery_=recovery;r3b_=r3b;unsafe_=unsafe;power_->setQualificationCeiling(3,3);
        // Bound the residency run from permit open, allowing the four thermally guarded up-steps before timing level 7.
        windowNs_=r3b && residency607?625000000000ull:602000000000ull;
        if(r3b) {
            recovery_->qualificationR3b();
            power_->qualificationGuard([](void *p,uint64_t now,A830ExitContext source) {
                static_cast<A830Qualification *>(p)->checkLease(now,source);
            },this);
        }
        // gpu-lease-resume: the GPU suspend/resume boundary refreshes this guard (heartbeat, permit window, lease, thermal
        // rounds) so a system sleep never reads as a stalled guard. Registered whatever the mode: the lease trip is not R3b only.
        power_->qualificationResume([](void *p,uint64_t now,uint64_t asleepNs) {
            static_cast<A830Qualification *>(p)->resumeAfter(now,asleepNs);
        },this);
    }
    bool r3b() const {return r3b_;}
    /* gpu/daily4: the qualified ceiling, GMU level 7 (607 MHz), 8 (660) or 9 (734), with its default bus (Sm8750GpuLevels, GPU-ANDROID.md
     * table: 607 and 660 bus 6, 734 bus 8). Set once after init(), before the guard runs. */
    static constexpr uint8_t TopMin=7,TopMax=9;
    /* gpu/fullopp1 (ANALYSIS.md 3.1): with fullopp() the top may be any bin-2 level from 7 to 14 (607 .. 1100 MHz). */
    static constexpr uint8_t TopMaxFull=14;
    static uint8_t defaultBus(uint8_t level) {
        static const uint8_t buses[TopMaxFull+1]={0,2,2,3,4,4,4,6,6,8,10,10,11,11,11};
        return buses[level<=TopMaxFull?level:TopMaxFull];
    }
    bool setTop(uint8_t level) {
        if(level<TopMin || level>(fullopp_?TopMaxFull:TopMax))return false;
        top_=level;thermal_.top=level;return true;
    }
    uint8_t top() const {return top_;}
    /* gpu/fullopp1: Android's thermal table in the guard (A830R3bThermal::useAndroid) and tops up to 14. Before setTop(). */
    void fullopp() {fullopp_=true;thermal_.useAndroid();}
    bool isFullopp() const {return fullopp_;}
    uint64_t skinSnapshot() const {return thermal_.publishedSkin();}
    /* Daily mode (pagani-gpu-daily=1, gpu/daily1): the same guard as the daily frequency policy. The permit arms itself once the
     * guard is ready (two fresh board rounds, GPU and board sensors healthy and cool) and has no expiry; every limit of the R3b
     * contract stays: the soft ladder, the board hold, the hard exits (raw 85 C, board 65/40 C, sensor/lease, an unacknowledged
     * vote) with a frequency cap, raw 105 C to the unsafe exit. A hard thermal exit caps the incident at 160 MHz
     * and releases again after the cool-down dwell (gpu-nolatch). */
    static constexpr uint64_t DailyWindowNs=1000000000000000000ull;   /* about 31.7 years: no expiry within a boot */
    void daily() {daily_=true;windowNs_=DailyWindowNs;if(recovery_)recovery_->qualificationDaily();}
    bool isDaily() const {return daily_;}
    A830R3bThermal &thermal() {return thermal_;}
    uint64_t thermalSnapshot() const {return thermal_.published();}
    bool ready() const {return __atomic_load_n(&ready_,__ATOMIC_ACQUIRE);}
    uint32_t inhibit() const {return __atomic_load_n(&inhibit_,__ATOMIC_ACQUIRE);}
    bool high() const {return __atomic_load_n(&high_,__ATOMIC_ACQUIRE) && !power_->qualificationLatched();}
    bool arm() {
        if(!ready() || power_->qualificationLatched() || __atomic_exchange_n(&armed_,true,__ATOMIC_ACQ_REL))return false;
        return true;
    }
    uint32_t reason() const {return uint32_t(__atomic_load_n(&firstFailure_,__ATOMIC_ACQUIRE)&7);}
    uint64_t failedAt() const {return __atomic_load_n(&firstFailure_,__ATOMIC_ACQUIRE)>>3;}
    // Hard sensor/temperature exits hold level 1 through the dwell. A real vote fault
    // also needs a confirmed recovery. Hot incidents require the deep GPU/board clear
    // thresholds; a sensor incident needs healthy readings below all hard exits.
    static constexpr int32_t GpuCoolDeci=600;
    static constexpr uint64_t CoolDwellNs=30000000000ull;
    static const char *reasonName(uint32_t r) {
        static const char *const names[]={"none","vote","gpuhot","boardhot","sensor","expired"};
        return names[r<=5?r:0];
    }
    /* gpu-nolatch: the board's one log line per release (Adreno830Start.cpp's qualLog: the reason, when the latch fired,
     * the incident's peak die reading and the trip count; the qual607 log sysctl's read-only diagnostic). Host tests
     * leave it unset (they pass their own). */
    void latchNote(void (*note)(void *,uint64_t,uint64_t,int32_t,uint32_t,uint32_t),void *context) {
        latchNote_=note;latchNoteContext_=context;
    }
    uint32_t latchTrips() const {return __atomic_load_n(&latchTrips_,__ATOMIC_ACQUIRE);}
    uint64_t latchReleasedAt() const {return __atomic_load_n(&latchReleasedAt_,__ATOMIC_ACQUIRE);}
    /* machdep.piano_gpu_limits' inputs: the release dwell's start in ns (the next re-check is its CoolDwellNs end) and
     * the incident's peak die reading. Same thread writes and reads in the guard; plain loads for the tests. */
    uint64_t latchDwellSinceNs() const {return dwellSince_;}
    int32_t latchPeakDeci() const {return latchPeak_;}
    uint64_t openedAt() const {return __atomic_load_n(&openedAt_,__ATOMIC_ACQUIRE);}
    /* gpu-lease-resume: what the last GPU resume healed, for the kernel's log line (zero until the first resume healed something). */
    uint64_t lastResumeAsleepNs() const {return __atomic_load_n(&lastResumeAsleepNs_,__ATOMIC_ACQUIRE);}
    uint64_t lastResumeExtendNs() const {return __atomic_load_n(&lastResumeExtendNs_,__ATOMIC_ACQUIRE);}
    uint32_t resumeRefreshes() const {return __atomic_load_n(&resumeRefreshes_,__ATOMIC_ACQUIRE);}
    /* The board's one log line per resume (Adreno830Start.cpp sets it after init(); host tests leave it unset). */
    void resumeNote(void (*note)(void *,uint64_t,uint64_t,uint32_t),void *context) {resumeNote_=note;resumeNoteContext_=context;}
    /* gpu-lease-resume: called by A830PowerState::resume with the gate's shut duration, before the gate opens and before any
     * DCVS/wake/HFI path can run checkLease against the stale heartbeat; since LEASE-FIX2 also by the board's kOn (systemWake)
     * with the system sleep's duration, when the GPU suspend gate never shut (the daily image joins the power tree without it).
     * The guard's leases measure guard-thread liveness while
     * the system RUNS: the heartbeat and the guard lease are republished as a tick's liveness proof, the permit window extends by
     * the suspended duration when it would have expired only because of the sleep, and the thermal rounds' timestamps shift so
     * their gaps keep measuring run time. Real staleness after the wake still faults (checkLease/tickR3b are unchanged for it). */
    void resumeAfter(uint64_t now,uint64_t asleepNs) {
        __atomic_store_n(&heartbeatAt_,now,__ATOMIC_RELEASE);
        if(asleepNs)__atomic_store_n(&wakeAtNs_,now,__ATOMIC_RELEASE);   // gpu-lease3: the board-freshness grace starts at the wake
        uint64_t extendNs=0;
        if(asleepNs) {
            const uint64_t at=now-asleepNs;   // the suspend entry
            /* Only a permit that had not expired at the suspend entry extends (the sleep must not resurrect an expired one);
             * a window that had already expired in run time faults again at the first check after the wake. */
            if(high() && openedAt() && at<openedAt()+windowNs_) {
                extendNs=asleepNs;
                __atomic_store_n(&openedAt_,openedAt()+extendNs,__ATOMIC_RELEASE);
            }
            thermal_.resumeAfter(now,asleepNs);
            /* gpu-nolatch: the cool-down dwell measures run time, like every other guard clock */
            if(dwellSince_ && dwellSince_<=at)dwellSince_+=asleepNs;
        }
        const uint64_t end=openedAt()+windowNs_;
        const uint64_t lease=r3b_?A830R3bThermal::Lease:2500000000ull;
        power_->setQualificationLease(now+lease<end?now+lease:end);
        __atomic_store_n(&lastResumeAsleepNs_,asleepNs,__ATOMIC_RELEASE);
        __atomic_store_n(&lastResumeExtendNs_,extendNs,__ATOMIC_RELEASE);
        if(asleepNs) {   // a gate window that shut and opened at the same tick never slept: no line, no count
            const uint32_t n=__atomic_add_fetch(&resumeRefreshes_,1,__ATOMIC_ACQ_REL);
            if(resumeNote_)resumeNote_(resumeNoteContext_,asleepNs,extendNs,n);
        }
    }
    void observePowerLatch(uint64_t now,A830ExitContext source=A830ExitContext::Guard) {
        if(power_->qualificationLatched() && !reason())
            fault(power_->guardLimit()?A830QualSensor:A830QualVote,now,source);
    }
    void fault(uint32_t reason,uint64_t now,A830ExitContext source=A830ExitContext::Guard) {
        // One publication for the incident and its timestamp. A later real HFI fault still needs recovery.
        uint64_t expected=0;
        const bool first=__atomic_compare_exchange_n(&firstFailure_,&expected,now<<3|reason,false,
                                                     __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
        const uint8_t cap=first && r3b_?power_->qualificationCap():0;
        /* gpu-nolatch: one incident per first fault, whatever the reason; the count survives the release (the diagnostic's trips). */
        if(first)__atomic_add_fetch(&latchTrips_,1,__ATOMIC_ACQ_REL);
        __atomic_store_n(&high_,false,__ATOMIC_RELEASE);
        if(reason==A830QualSensor || reason==A830QualGpuHot || (r3b_ && reason==A830QualBoardHot))
            power_->setQualificationCeiling(1,2);
        if(r3b_ && first) {
            const uint64_t opened=openedAt();
            a830ExitTrace.firstCause(now,reason,source,opened,opened?opened+windowNs_:0,
                                     __atomic_load_n(&heartbeatAt_,__ATOMIC_ACQUIRE),cap);
        }
        if(reason!=A830QualVote) {
            // A policy limit is a vote ceiling. The ordinary DCVS worker applies it
            // while active; every wake vote is clamped before M9 when asleep.
            if(first)power_->latchGuardLimit(reason==A830QualExpired?3:1);
            return;
        }
        if(!r3b_)__atomic_store_n(&legacyProtectionAt_,now,__ATOMIC_RELEASE);
        if(!r3b_)recovery_->closeQualification();
        // daily: a latch from a recovery is not a new fault, and the vote path reports its own failure (qualificationVoteFault)
        if(daily_)return;
        recovery_->report(A830FaultHfi,reason);
    }
    // Called every second by a separate kernel thread. 600 s soak + at most 2 s for the last, dropped ACK.
    // A missing callback/service, partial VALID mask, implausible reading or stalled sample is never a permit.
    void tick(uint64_t now,const Sm8750TsensSample &gpu,const piano_gpu_temps &board,bool boardOk,bool injectBoardHard=false,
              const piano_skin_temps *skin=nullptr) {
        if(r3b_) {tickR3b(now,gpu,board,boardOk,injectBoardHard,skin);return;}
        // gpu-lease-resume: while the GPU is suspended no run time passes for the guard: the die is down, its readings are
        // phantom; the wake path heals the leases and the window. The R3b raw exit stays armed in tickR3b.
        if(systemSuspended()) {__atomic_store_n(&heartbeatAt_,now,__ATOMIC_RELEASE);return;}
        __atomic_store_n(&heartbeatAt_,now,__ATOMIC_RELEASE);
        observePowerLatch(now);
        bool gpuOk=Sm8750TsensZonesUsable(&gpu)!=0;
        for(unsigned i=0;i<8;++i)if(gpu.deci[i]<-400 || gpu.deci[i]>1250)gpuOk=false;
        bool fresh;
        const bool boardGood=thermal_.observeBoard(now,board,boardOk,fresh,true);
        const bool gpuHot=gpu.valid && gpu.max_deci>=700;
        const bool boardHot=boardGood && (board.milli_c[0]>=65000 || board.milli_c[1]>=40000);
        if(boardGood && gpuOk && !gpuHot && !boardHot) {
            if(fresh && rounds_<2)++rounds_;
        } else rounds_=0;
        __atomic_store_n(&inhibit_,(!gpuOk?A830QualGpuInvalid:0u)|(!boardGood?A830QualBoardInvalid:0u)|
            (gpuHot?A830QualGpuOver:0u)|(boardHot?A830QualBoardOver:0u)|(rounds_<2?A830QualNeedRounds:0u),__ATOMIC_RELEASE);
        __atomic_store_n(&ready_,gpuOk && boardGood && !gpuHot && !boardHot && rounds_>=2,__ATOMIC_RELEASE);
        if(high()) {
            if(gpuHot)fault(A830QualGpuHot,now);
            else if(boardHot)fault(A830QualBoardHot,now);
            else if(!gpuOk || !boardGood)fault(A830QualSensor,now);
            else if(now-openedAt()>=windowNs_)fault(A830QualExpired,now);
        }
        /* gpu-nolatch: the legacy line's release dwell (the same mechanics as tickR3b's, on the legacy readings): the
         * hot reasons want the die under 60 C / the NTCs under their 60/35 hold, the others any reading the fault block
         * above cannot immediately re-fault on. The armed_ permit below re-opens on the release tick. */
        {
            const uint32_t r=reason();
            bool cool=false;
            if(r==A830QualGpuHot)cool=gpuOk && boardGood && gpu.max_deci<GpuCoolDeci;
            else if(r==A830QualBoardHot)cool=gpuOk && boardGood && board.milli_c[0]<60000 && board.milli_c[1]<35000;
            else cool=gpuOk && boardGood && !gpuHot && !boardHot;
            latchDwell(now,cool,gpu.max_deci);
        }
        if(!openedAt() && __atomic_load_n(&armed_,__ATOMIC_ACQUIRE) && ready() && !power_->qualificationLatched()) {
            __atomic_store_n(&openedAt_,now,__ATOMIC_RELEASE);
            __atomic_store_n(&high_,true,__ATOMIC_RELEASE);
        }
        const uint64_t end=openedAt()+windowNs_;
        power_->setQualificationLease(now+2500000000ull<end?now+2500000000ull:end);
        // After the boot latch, cool readings may still reach 342; unknown/hot must always be able to reach 160.
        power_->setQualificationCeiling(!gpuOk || gpuHot?1:high()?top_:3,!gpuOk || gpuHot?2:high()?defaultBus(top_):3);
    }
    void checkLease(uint64_t now,A830ExitContext source=A830ExitContext::Guard) {
        const uint64_t at=__atomic_load_n(&heartbeatAt_,__ATOMIC_ACQUIRE);
        // gpu-lease-resume: while the GPU is suspended the sleep's time is not run time. The wake path refreshes the heartbeat
        // before the gate opens; tickR3b waits at its raw exit while the gate is shut, so staleness seen here against the shut
        // gate is the sleep itself, never a dead guard.
        const bool runTime=!systemSuspended();
        // DCVS, wake and HFI can have taken their clock reading before a newer
        // heartbeat was published. Only time elapsed after that heartbeat is stale.
        const bool stale=runTime && now>=at && (r3b_?now-at>A830R3bThermal::Lease:now-at>=2500000000ull);
        if(r3b_ && high() && openedAt() && now>=openedAt() && now-openedAt()>=windowNs_ && runTime)
            fault(A830QualExpired,now,source);
        else if(__atomic_load_n(&high_,__ATOMIC_ACQUIRE) && stale)
            fault(A830QualSensor,now,source);
        else observePowerLatch(now,source);
        if(r3b_ && openedAt() && stale)power_->setQualificationCeiling(1,2);
    }
    void sample(uint64_t now,const Sm8750TsensSample &gpu,A830ExitContext source=A830ExitContext::Dcvs) {
        if(r3b_) {
            bool valid=Sm8750TsensZonesUsable(&gpu)!=0,hot=false;
            for(unsigned i=0;i<8;++i) {
                if(gpu.deci[i]<-400 || gpu.deci[i]>1250)valid=false;
                if(gpu.valid&(1u<<i)) {
                    if(gpu.deci[i]>=1050 && unsafe_) {unsafe_(nullptr,A830ExitOrigin::Raw105);break;}
                    if(gpu.deci[i]>=thermal_.hardDeci)hot=true;
                }
            }
            if(!reason() && hot)fault(A830QualGpuHot,now,source);
            else if(high() && !valid)fault(A830QualSensor,now,source);
            return; // no filter/cap update here: the sole 100 ms owner does that in tickR3b
        }
        if(!openedAt())return;
        if(gpu.valid && gpu.max_deci>=700 && !power_->qualificationLatched())fault(A830QualGpuHot,now);
        else if(!Sm8750TsensZonesUsable(&gpu) && !power_->qualificationLatched())fault(A830QualSensor,now);
    }
    bool deadlineMissed(uint64_t now) const {
        if(daily_)return false;   // daily: no protection-deadline unsafe exit (gpu-daily1); PianoThermal's shutdown stays independent
        if(const uint8_t limit=power_->guardLimit()) {
            const uint64_t at=failedAt();
            return now>=at && now-at>=5000000000ull && power_->phase()==A830PowerActive &&
                   power_->votedLevel()>limit;
        }
        const uint64_t at=r3b_?recovery_->protectionAt():__atomic_load_n(&legacyProtectionAt_,__ATOMIC_ACQUIRE);
        return at && now>=at && now-at>=5000000000ull && !recovery_->safeOff() && !recovery_->qualificationSafeLow();
    }
private:
    // gpu-lease-resume/LEASE-FIX2: the GPU suspended (A830PowerState's gate shut) or the board's system-sleep marker set
    // (PianoA830 joins the power tree without the gate, LEASE-FIX2): false on builds without the system suspend.
    bool systemSuspended() const {
#ifdef ADRENO830_MACOS
        return power_->suspended() || power_->systemSleeping();
#else
        return false;
#endif
    }
    /* gpu-lease3 (private evidence notes, c17t-2315): the bounded post-wake grace for board-temps freshness.
     * PianoThermal parks its poll thread across a system sleep and its age clock runs through it, so the board record is
     * invalid BY DESIGN until its first fresh post-wake round; the guard's first post-wake tick (+13 ms) always loses that
     * race and, with the permit high, judged the stale record exactly like a dead poller: fault(A830QualSensor) -> the one-way
     * latch (qual607 7 -> 1035, 342 MHz for the rest of the boot). True while a stamped wake's first fresh board round
     * (thermal_.freshAt, shifted by the same resume) has not arrived yet and less than 15 s (3 board periods + margin) passed
     * since the wake: tickR3b suppresses ONLY its !healthy Sensor fault for it - raw105/GpuHot/BoardHot/Expired and the
     * checkLease staleness stay armed, the ceiling meanwhile is the thermal published cap (1, reversible, not the latch's
     * one-way drop), and a genuinely dead board poller still latches at the bound. */
    bool boardGrace(uint64_t now) const {
        const uint64_t wake=__atomic_load_n(&wakeAtNs_,__ATOMIC_ACQUIRE);
        return wake && thermal_.freshAt<=wake && now>=wake && now-wake<15000000000ull;
    }
    // The guard owns this dwell. Nothing here requests work from a sleeping GPU.
    // Only a recovery-owned latch needs confirmation from the recovery worker.
    void latchDwell(uint64_t now,bool cool,int32_t peakDeci) {
        if(peakDeci>latchPeak_)latchPeak_=peakDeci;
        if(!power_->qualificationLatched() || !reason() || high() ||
           recovery_->pending() || recovery_->busy() || recovery_->lost() || (!power_->guardLimit() && !recovery_->qualificationLowConfirmed()) || !cool) {
            dwellSince_=0;return;
        }
        if(!dwellSince_)dwellSince_=now;
        else if(now-dwellSince_>=CoolDwellNs)releaseLatch(now);
    }
    /* gpu-nolatch: the release. The sticky latch (A830PowerState::releaseQualification, its one false-writer) and the
     * incident clear, the old permit window drops, the ladder restarts at level 3 (the published cap byte follows), the
     * dwell and the incident peak reset, and the one diagnostic line fires; the armed permit (or the daily auto-arm, or
     * the legacy armed_ below) then re-opens through the normal path once the entry rounds are fresh. */
    void releaseLatch(uint64_t now) {
        const uint32_t r=reason();
        const uint64_t fired=failedAt();
        const int32_t peak=latchPeak_;
        if(power_->guardLimit())power_->releaseGuardLimit();
        else power_->releaseQualification();
        __atomic_store_n(&latchReleasedAt_,now,__ATOMIC_RELEASE);
        __atomic_store_n(&firstFailure_,0,__ATOMIC_RELEASE);
        __atomic_store_n(&openedAt_,0,__ATOMIC_RELEASE);
        dwellSince_=0;latchPeak_=0;
        if(r3b_) {
            thermal_.step=3;thermal_.coolSince=0;   // the ladder restarts at the floor
            __atomic_store_n(&thermal_.snapshot,(thermal_.published()&~255ull)|3,__ATOMIC_RELEASE);
            thermal_.events|=1;   // an up event: the R3b EVENT line marks the release tick
        }
        if(latchNote_)latchNote_(latchNoteContext_,now,fired,peak,__atomic_load_n(&latchTrips_,__ATOMIC_ACQUIRE),r);
    }
    void tickR3b(uint64_t now,const Sm8750TsensSample &gpu,const piano_gpu_temps &board,bool boardOk,bool injectBoardHard,
                 const piano_skin_temps *skin) {
        // Last protection runs before any board call/log/fault path can stall.
        for(unsigned i=0;i<8;++i)if((gpu.valid&(1u<<i)) && gpu.deci[i]>=1050 && unsafe_) {unsafe_(nullptr,A830ExitOrigin::Raw105);break;}
        // gpu-lease-resume: the raw exit stays armed through a sleep; everything time-derived waits for the wake.
        if(systemSuspended()) {__atomic_store_n(&heartbeatAt_,now,__ATOMIC_RELEASE);return;}
        checkLease(now); // never renew a missing guard's expired lease
        thermal_.tick(now,gpu,board,boardOk,high(),skin);
        __atomic_store_n(&heartbeatAt_,now,__ATOMIC_RELEASE);
        bool gpuOk=Sm8750TsensZonesUsable(&gpu)!=0;
        for(unsigned i=0;i<8;++i)if(gpu.deci[i]<-400 || gpu.deci[i]>1250)gpuOk=false;
        __atomic_store_n(&ready_,thermal_.ready,__ATOMIC_RELEASE);
        __atomic_store_n(&inhibit_,(!gpuOk?A830QualGpuInvalid:0u)|(!thermal_.healthy?A830QualBoardInvalid:0u)|
            (thermal_.raw>=thermal_.softDeci?A830QualGpuOver:0u)|(thermal_.boardCap || thermal_.xoHard?A830QualBoardOver:0u)|
            (thermal_.entryRounds<2?A830QualNeedRounds:0u),__ATOMIC_RELEASE);
        /* gpu/fullopp1: Android's table has no board exit; its XO shutdown trip (90 C) is the only board-side hard limit. */
        const bool hardBoard=injectBoardHard || (fullopp_?thermal_.xoHard:
            boardOk && board.valid==3 && board.state==PIANO_BOARD_TEMPS_RUNNING &&
            (board.milli_c[0]>=65000 || board.milli_c[1]>=40000));
        if(high() || (!reason() && ((gpuOk && thermal_.raw>=thermal_.hardDeci) || hardBoard))) {
            if(thermal_.raw>=thermal_.hardDeci)fault(A830QualGpuHot,now);
            else if(hardBoard)fault(A830QualBoardHot,now);
            else if(!thermal_.healthy && !boardGrace(now))fault(A830QualSensor,now);   // gpu-lease3: the grace waits for PianoThermal's first fresh round
            else if(now-openedAt()>=windowNs_)fault(A830QualExpired,now);
        }
        /* gpu-nolatch: the releasable latch's cool-down dwell, and its release. reason() names the incident - any of the
         * five. Temperature reasons (GpuHot/BoardHot) want their deep cool: the die strictly below 60 C and the exit's
         * board source gone (the NTCs under the 60/35 hold, XO under its 70 C clear), continuously for 30 s of run time.
         * The others (Sensor, Expired, Vote) want only readings the fault block above cannot immediately re-fault on -
         * healthy, valid, nothing at a hard exit; a persistently invalid sensor keeps the guard's conservative
         * cap and this re-checks it every round. One hot or unknown round restarts the dwell. The release clears the
         * sticky latch and the incident, drops the old permit window, restarts the ladder at level 3 (the published cap
         * follows) and logs the one line; the daily auto-arm below or the armed operator permit then re-opens it once
         * the entry rounds are fresh. */
        {
            const uint32_t r=reason();
            bool cool=false;
            if(r==A830QualGpuHot || r==A830QualBoardHot)
                cool=thermal_.healthy && gpuOk && thermal_.raw<GpuCoolDeci &&
                     (fullopp_?!thermal_.xoHot:(boardOk && board.valid==3 && board.state==PIANO_BOARD_TEMPS_RUNNING &&
                      board.milli_c[0]<60000 && board.milli_c[1]<35000));
            else cool=thermal_.healthy && gpuOk && thermal_.raw<thermal_.hardDeci && !hardBoard;
            latchDwell(now,cool,thermal_.raw);
        }
        if(daily_ && !openedAt() && ready() && !reason() && !power_->qualificationLatched())
            __atomic_store_n(&armed_,true,__ATOMIC_RELEASE);   // daily: the permit arms itself (no operator, no sysctl)
        if(!openedAt() && __atomic_load_n(&armed_,__ATOMIC_ACQUIRE) && ready() && !power_->qualificationLatched()) {
            __atomic_store_n(&openedAt_,now,__ATOMIC_RELEASE);__atomic_store_n(&high_,true,__ATOMIC_RELEASE);
            a830ExitTrace.add(A830ExitStage::Permit,0,now+windowNs_,0,0,0,now);
        }
        const uint64_t end=openedAt()+windowNs_;
        power_->setQualificationLease(now+A830R3bThermal::Lease<end?now+A830R3bThermal::Lease:end);
        uint8_t cap=hardBoard?1:uint8_t(thermal_.published());
        if(!high() && cap>3)cap=3;
        if(cap>top_)cap=top_;
        if(thermal_.events&12)a830ExitTrace.board(thermal_.boardCap,now,cap);
        power_->setQualificationCeiling(cap,defaultBus(cap));
        if(deadlineMissed(now) && unsafe_)unsafe_(nullptr,A830ExitOrigin::ProtectionDeadline);
    }
    bool r3b_=false,daily_=false,fullopp_=false;
    uint8_t top_=7;
    void (*unsafe_)(void *,A830ExitOrigin)=nullptr;
    A830R3bThermal thermal_{};
    A830PowerState *power_=nullptr;
    A830Recovery *recovery_=nullptr;
    bool ready_=false,high_=false,armed_=false;
    uint32_t rounds_=0,inhibit_=A830QualNeedRounds;
    uint64_t firstFailure_=0,legacyProtectionAt_=0;
    uint64_t openedAt_=0;
    uint64_t heartbeatAt_=0;
    /* gpu-lease3: the last wake after a real sleep (resumeAfter, asleepNs set) - the boardGrace bound's zero point. */
    uint64_t wakeAtNs_=0;
    uint64_t windowNs_=602000000000ull;
    /* gpu-lease-resume: what the last resume healed and the board's one log line per resume. */
    uint64_t lastResumeAsleepNs_=0,lastResumeExtendNs_=0;
    uint32_t resumeRefreshes_=0;
    void (*resumeNote_)(void *,uint64_t,uint64_t,uint32_t)=nullptr;
    void *resumeNoteContext_=nullptr;
    /* gpu-nolatch: the incident count (crossed threads; fault and the readers), the cool-down dwell's start and the
     * incident's peak die reading (the tick thread's own), the last release (the diagnostic's), and the board's one log
     * line per release. */
    uint32_t latchTrips_=0;
    uint64_t dwellSince_=0,latchReleasedAt_=0;
    int32_t latchPeak_=0;
    void (*latchNote_)(void *,uint64_t,uint64_t,int32_t,uint32_t,uint32_t)=nullptr;
    void *latchNoteContext_=nullptr;
};
#endif
