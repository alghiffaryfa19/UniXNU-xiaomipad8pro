/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Clean-room cold-speaker-open model; no device, firmware, or real sleeps.
 * Graphs, sequence, amps, capture pump and FIFO are production code. Bus time,
 * independent HAL deadlines and optional capture service are synthetic.
 * In particular, the 1,776-frame fixture is NOT a recovered inst-y12q trace. */
#include "../AudioLive.c"
#define main piano_audio_live_host_main
#include "live_host.c"
#undef main

/* Default-mode producer emulation for the two-channel Mic ring: every mono sample becomes an
 * interleaved (m,m) frame (chunked, so any count works); returns the frames written like audio_ring_write. */
static uint32_t mic_write_mono(AudioRing *r, const int16_t *mono, uint32_t n)
{
    uint32_t done = 0;
    while (done < n) {
        const uint32_t want = n - done > 512u ? 512u : n - done;
        int16_t pair[512 * 2];
        for (uint32_t i = 0; i < want; ++i) { pair[2 * i] = mono[done + i]; pair[2 * i + 1] = mono[done + i]; }
        const uint32_t w = audio_ring_write(r, pair, want);
        done += w;
        if (w != want) break;   /* ring full: the rest is dropped and counted like a single write's tail */
    }
    return done;
}

static struct {
    uint64_t next_in, next_out, blocked_at, blocked_us, missing_at_up;
    uint32_t reserve, seed_fill, sleeps, transfers, returns, returns_at_end, start_returns, phase;
    int watching;
} cold;

/* The HAL keeps draining while the worker is in a local amp action. The base
 * live_host sleep fixture only advances now_us, so its normal engine cannot
 * observe this interval until the action has returned. */
static void cold_engine(void)
{
    int16_t pcm[480];
    if (w.in_running) {
        if (!cold.next_in) cold.next_in = w.now_us + 5000;
        while (cold.next_in <= w.now_us) {
            (void)audio_live_capture(&sh, pcm, 240, 1);
            cold.next_in += 5000;
        }
    }
    if (w.out_running) {
        if (!cold.next_out) cold.next_out = w.now_us + 5000;
        while (cold.next_out <= w.now_us) {
            for (unsigned i = 0; i < 480; ++i) pcm[i] = i & 1u ? -1000 : 1000;
            int wake;
            (void)audio_live_play(&sh, pcm, 240, now_ms(), &wake);
            w.wake |= wake;
            cold.next_out += 5000;
        }
    }
}

static int in_amp_start(void)
{
    return live.spk_state == LiveStarting && live.splan.seq.state == ArSeqIdle &&
        !strcmp(ar_seq_step_name(&live.splan.seq, (int)live.splan.seq.done), "amplifiers on");
}

static void cold_advance(uint32_t us)
{
    const uint64_t until = w.now_us + us;
    while (w.now_us < until) {
        const uint64_t left = until - w.now_us;
        w.now_us += left < 100u ? left : 100u;
        cold_engine();
    }
}

static int cold_transfer(void *ctx, uint8_t address, const uint8_t *out, uint32_t out_len, uint8_t *in, uint32_t in_len)
{
    if (!cold.watching || !in_amp_start()) return transfer(ctx, address, out, out_len, in, in_len);
    if (!cold.transfers) {
        cold.blocked_at = w.now_us;
        /* A selected starting condition for the exact-count counterexample,
         * not an assertion about the installed FIFO fill at this boundary. */
        if (cold.seed_fill) {
            CHECK(audio_ring_fill(&sh.in) >= cold.seed_fill);
            audio_ring_skip(&sh.in, audio_ring_fill(&sh.in) - cold.seed_fill);
        }
        cold.reserve = audio_ring_fill(&sh.in);
        cold.returns = live.cap.returned;
        CHECK(sh.input_primed && !sh.input_hal.missing);
        CHECK(cold.returns > cold.start_returns); /* control waits did not stop PCM */
    }
    ++cold.transfers;
    /* transfer() supplies the base fixture's 300 us bus transaction. Restore
     * its time and advance both clocks explicitly across that same interval. */
    const uint64_t at = w.now_us;
    const int rc = transfer(ctx, address, out, out_len, in, in_len);
    CHECK(w.now_us == at + 300);
    w.now_us = at;
    cold_advance(300);
    cold.blocked_us = w.now_us - cold.blocked_at;
    cold.returns_at_end = live.cap.returned;
    return rc;
}

static void cold_sleep(void *ctx, uint32_t us)
{
    if (!cold.watching || !in_amp_start()) {sleep_us(ctx, us); return;}
    CHECK(us == 10000);
    ++cold.sleeps;
    cold_advance(us);
    cold.blocked_us = w.now_us - cold.blocked_at;
}

static const Fs19xxBus cold_bus = {0, cold_transfer, cold_sleep};

static void cold_config(AudioLiveConfig *c)
{
    c->duplex_hold = g_hold;
    for (unsigned i = 0; i < AUDIO_AMPS; ++i) session.amps.amp[i].bus = &cold_bus;
}

static void cold_hook(uint32_t t)
{
    if (!cold.phase) {device(0, 1); cold.phase = 1;}
    if (cold.phase == 1 && t >= 700) {
        CHECK(live.mic_state == LiveRunning && sh.input_primed && !sh.input_hal.missing);
        cold.watching = 1;
        cold.start_returns = live.cap.returned;
        device(1, 1);
        cold.phase = 2;
    }
    if (cold.phase == 2 && live.spk_state == LiveRunning) {
        CHECK(live.prot_active && live.mip_active && cold.sleeps == AUDIO_AMPS);
        CHECK(cold.transfers == 48 && cold.blocked_us == 54400);
        CHECK(cold.returns_at_end == cold.returns);
        cold.phase = 3;
    }
    if (cold.phase == 3 && t >= 1500) {
        cold.missing_at_up = sh.input_hal.missing;
        CHECK(cold.missing_at_up > 0);
        if (cold.seed_fill) CHECK(cold.missing_at_up == 1776);
        cold.phase = 4;
    }
    if (cold.phase == 4 && t >= 8500) {
        CHECK(sh.input_hal.missing == cold.missing_at_up); /* seven seconds, no additional shortage */
        CHECK(!sh.input_fault && !live.cap.errors && !live.cap.late && !live.timeouts);
        CHECK(!live.prot_fallbacks && !live.mip_fallbacks && !live.mic_full_frames && !sh.in.overruns);
        CHECK(live.mic_starts == 1 && live.spk_starts == 1);
        cold.watching = 0;
        cold.phase = 5;
    }
}

static void cold_graph(int hold, unsigned seed_fill)
{
    memset(&cold, 0, sizeof cold);
    cold.seed_fill = seed_fill;
    spk_reset(); spk_files(); mip_files();
    g_spk = 3; g_miplay = 1; g_hold = hold; g_setup = cold_config;
    fixture_engine = cold_engine;
    const struct Scenario sc = {10, FS19XX_GAIN_CAP_PROTECTED, 1, 0, 8600, AudioPortsUbuntu, 0, cold_hook};
    run(&sc);
    CHECK(cold.phase == 5 && !w.violations);
    printf("cold open: hold=%d amp-block=%llu us reserve=%u missing=%llu (+0 over 7 s)\n",
           hold, (unsigned long long)cold.blocked_us, cold.reserve,
           (unsigned long long)cold.missing_at_up);
    fixture_engine = 0;
}

enum {CompareAmps, StartNack, StopNack, RestartDuringStart, SleepDuringStart, QuietSleepDuringStart, FatalDuringStop,
      PassthroughCap, Level8Cap};
enum {TraceOn, TraceOff};
typedef struct {
    uint64_t at;
    uint8_t address, reg;
    uint16_t value;
    int write;
} AmpTransfer;
typedef struct {
    AmpTransfer bus[48];
    unsigned count, sleeps, returns, max_poll_us;
    uint64_t first_us, last_us, missing_base, missing;
} AmpTrace;
static struct {
    AmpTrace trace[2];
    uint64_t previous_poll;
    uint32_t release_quiet_at;
    unsigned previous_dones;
    int scenario, async, phase, nacked, direction;
} ab;

static int tracing_stop(void)
{
    return live.spk_state == LiveStopping && live.splan.seq.state == ArSeqUnwinding;
}

static int ab_transfer(void *ctx, uint8_t address, const uint8_t *out, uint32_t out_len, uint8_t *in, uint32_t in_len)
{
    const int starting = in_amp_start();
    const int stopping = tracing_stop();
    AmpTrace *trace = 0;
    const uint64_t at = w.now_us;
    if (ab.scenario == CompareAmps && (starting || stopping)) {
        ab.direction = starting ? TraceOn : TraceOff;
        trace = &ab.trace[ab.direction];
        if (!trace->count) {
            CHECK(sh.input_primed && audio_ring_fill(&sh.in) >= 864);
            audio_ring_skip(&sh.in, audio_ring_fill(&sh.in) - 864);
            /* Use the same near-boundary consumer phase in both variants. */
            cold.next_in = at + 4900;
            trace->first_us = at;
            trace->missing_base = sh.input_hal.missing;
            trace->returns = live.cap.returned;
        }
        CHECK(trace->count < sizeof trace->bus / sizeof trace->bus[0]);
        const uint16_t value = out_len == 3 ? (uint16_t)(out[1] << 8 | out[2]) : 0;
        trace->bus[trace->count++] = (AmpTransfer){at, address, out[0], value, out_len == 3};
    }
    /* Fail the third slot after power-up, or fail its PWDN write on teardown. */
    const int fail = out_len == 3 && address == audio_amp_address(2) &&
        ((ab.scenario == StartNack && starting && out[0] == FS19XX_REG_VOLCTRL) ||
         (ab.scenario == StopNack && stopping && out[0] == FS19XX_REG_PWRCTRL));
    int rc = -1;
    if (fail) {
        CHECK(any_powered());
        ab.nacked++;
    } else {
        rc = transfer(ctx, address, out, out_len, in, in_len);
        CHECK(w.now_us == at + 300);
        w.now_us = at;
    }
    cold_advance(300);
    if (trace) trace->last_us = w.now_us;
    return rc;
}

static void ab_sleep(void *ctx, uint32_t us)
{
    (void)ctx;
    CHECK(!ab.async);
    CHECK(us == (in_amp_start() ? FS19XX_START_WAIT_US : FS19XX_STOP_WAIT_US));
    if (in_amp_start() || tracing_stop()) ab.trace[ab.direction].sleeps++;
    cold_advance(us);
}

static const Fs19xxBus ab_bus = {0, ab_transfer, ab_sleep};

static void ab_config(AudioLiveConfig *c)
{
    c->async_amps = ab.async;
    for (unsigned i = 0; i < AUDIO_AMPS; ++i) session.amps.amp[i].bus = &ab_bus;
}

static void ab_poll(void)
{
    AmpTrace *trace = &ab.trace[ab.direction];
    const unsigned complete = ab.direction == TraceOn ? 48u : 16u;
    if (ab.scenario == CompareAmps && trace->count == complete && trace->last_us > ab.previous_poll)
        trace->missing = sh.input_hal.missing - trace->missing_base;
    if (ab.async && ab.scenario == CompareAmps && live.splan.seq.local_pending) {
        const unsigned gap = (unsigned)(w.now_us - ab.previous_poll);
        if (gap > trace->max_poll_us) trace->max_poll_us = gap;
        CHECK(gap <= 5000);
        /* Before this tick's reposts, every freed slot has a DONE from this
         * poll. The previous tick already reposted its own completions. */
        CHECK(live.cap.in_flight + w.read_dones - ab.previous_dones == AUDIO_LIVE_MIC_DEPTH);
    }
    ab.previous_poll = w.now_us;
    ab.previous_dones = w.read_dones;
}

static void check_down_amps(int released)
{
    CHECK(!any_powered() && live.amp_transition.phase == AudioAmpsIdle && !live.amps->started);
    for (unsigned i = 0; i < AUDIO_AMPS; ++i) {
        CHECK(w.amp[i].released == released);
        CHECK(w.amp[i].reg[FS19XX_REG_PWRCTRL] & FS19XX_PWRCTRL_PWDN);
        CHECK(w.amp[i].reg[FS19XX_REG_DACCTRL] == FS19XX_DACCTRL_MUTE);
        CHECK(!w.amp[i].reg[FS19XX_REG_SYSCTRL]);
    }
}

static void ab_hook(uint32_t t)
{
    const int sleep = ab.scenario == SleepDuringStart || ab.scenario == QuietSleepDuringStart;
    if (!ab.phase && t >= 5) {
        device(0, ab.scenario != Level8Cap);
        ab.phase = 1;
    }
    if (ab.phase == 1 && t >= 700) {
        CHECK(ab.scenario == Level8Cap || (live.mic_state == LiveRunning && sh.input_primed && !sh.input_hal.missing));
        device(1, ab.scenario != Level8Cap);
        ab.phase = 2;
    }
    if (ab.phase == 2 && live.amp_transition.phase == AudioAmpsStartFinish && live.amp_transition.slot == 0) {
        CHECK(!live.unmuted && !load(&sh.accepting));
        if (ab.scenario == RestartDuringStart) {
            device(0, 1);
            device(1, 1);    /* The worker sees a new epoch even if it missed want_out=0. */
            ab.phase = 3;
        }
        if (sleep) {
            device(0, 0);
            audio_live_sleep(&live, 1);
            if (ab.scenario == QuietSleepDuringStart) {
                w.o.quiet = 1;
                ab.release_quiet_at = t + 250;
            }
            ab.phase = 3;
        }
    }
    if (ab.release_quiet_at && t >= ab.release_quiet_at) {
        check_down_amps(1);
        CHECK(w.map_spk && w.map_mic && !live.parked);
        w.o.quiet = 0;
        ab.release_quiet_at = 0;
    }
    if (ab.phase == 3 && sleep && live.parked) {
        CHECK(!live.sleep_failed && !w.map_spk && !w.map_mic && !w.pins_on);
        check_down_amps(1);
        CHECK(w.power_ups == 1 && w.unmutes == 0);
        CHECK(audio_live_rearm(&live) == 0);
        device(1, 1);
        ab.phase = 4;
    }
    if (ab.phase >= 2 && ab.phase < 5 && live.unmuted) {
        if (ab.scenario == RestartDuringStart) CHECK(ab.phase == 3 && live.spk_starts == 2 && w.power_ups == 5);
        if (sleep) CHECK(ab.phase == 4 && live.spk_starts == 2);
        CHECK(ab.scenario != StartNack && all_unmuted());
        const unsigned cap = ab.scenario == Level8Cap ? AUDIO_AMPS_TEST_GAIN :
                             ab.scenario == PassthroughCap ? FS19XX_GAIN_CAP : FS19XX_GAIN_CAP_PROTECTED;
        for (unsigned i = 0; i < AUDIO_AMPS; ++i) CHECK(w.amp[i].reg[FS19XX_REG_VOLCTRL] >> 8 == cap);
        if (ab.scenario == CompareAmps) {
            CHECK(live.prot_active && live.mip_active);
            CHECK((live.cap.returned > ab.trace[TraceOn].returns) &&
                  sh.input_hal.missing == (ab.async ? 0u : 1776u));
        }
        device(0, ab.scenario != Level8Cap);
        ab.phase = 5;
    }
    if (ab.phase == 5 && ab.scenario == FatalDuringStop && live.amp_transition.phase == AudioAmpsStopFinish) {
        w.off = 1;
        w.o.fatal = 1;
        w.o.fatal_reports = 1;
        CHECK(audio_live_tick(&live, &w.o, now_ms()) == 0 && live.finished);
        check_down_amps(0);
        CHECK(w.sends_after_off == 0 && w.va_on);  /* fatal DSP owns the VA clock state */
        ab.phase = 6;
    }
    if ((ab.scenario == StartNack || ab.scenario == StopNack) && live.spk_state == LiveOff && ab.phase != 6) {
        CHECK(ab.nacked == 1 && live.mic_state == LiveRunning && !sh.input_hal.missing);
        CHECK(live.amps->off_errors == (unsigned)(ab.scenario == StopNack));
        if (ab.scenario == StartNack) CHECK(w.power_ups == 3 && !w.unmutes && live.splan.seq.error == ArSeqErrLocal);
        check_down_amps(0);
        ab.phase = 6;
    }
    if (ab.phase == 5 && live.spk_state == LiveDown) {
        check_down_amps(1);
        if (ab.scenario == CompareAmps) CHECK(sh.input_hal.missing == (ab.async ? 0u : 1776u + 6096u));
        ab.phase = 6;
    }
}

static void ab_run(int scenario, int async)
{
    memset(&ab, 0, sizeof ab);
    memset(&cold, 0, sizeof cold);
    ab.scenario = scenario;
    ab.async = async;
    spk_reset(); spk_files(); mip_files();
    if (scenario != PassthroughCap && scenario != Level8Cap) {g_spk = 3; g_miplay = 1;}
    g_setup = ab_config;
    fixture_engine = cold_engine;
    fixture_poll = ab_poll;
    fixture_worker_poll = 1;
    const struct Scenario sc = {scenario == Level8Cap ? 8u : 10u, FS19XX_GAIN_CAP_PROTECTED, 1, 100, 3000, AudioPortsUbuntu, 0, ab_hook};
    run(&sc);
    CHECK(ab.phase == 6 && !w.violations && !live.timeouts && !live.cap.errors && !live.cap.late);
    if (async) CHECK(!sh.input_hal.missing);
    fixture_engine = 0;
    fixture_poll = 0;
    fixture_worker_poll = 0;
}

static void compare_amp_traces(void)
{
    ab_run(CompareAmps, 0);
    AmpTrace sync[2];
    memcpy(sync, ab.trace, sizeof sync);
    ab_run(CompareAmps, 1);
    for (unsigned direction = TraceOn; direction <= TraceOff; ++direction) {
        const AmpTrace *a = &sync[direction], *b = &ab.trace[direction];
        CHECK(a->count == (direction == TraceOn ? 48u : 16u) && b->count == a->count);
        CHECK(a->sleeps == AUDIO_AMPS && !b->sleeps && b->max_poll_us == 5000);
        const uint64_t stall = a->last_us - a->first_us;
        CHECK(stall == (direction == TraceOn ? 54400u : 144800u));
        CHECK(a->missing == (direction == TraceOn ? 1776u : 6096u) && !b->missing);
        unsigned waits = 0;
        for (unsigned i = 0; i < a->count; ++i) {
            const AmpTransfer x = a->bus[i], y = b->bus[i];
            CHECK(x.address == y.address && x.reg == y.reg && x.value == y.value && x.write == y.write);
            if ((direction == TraceOn && x.reg == FS19XX_REG_VOLCTRL) ||
                (direction == TraceOff && x.reg == FS19XX_REG_PWRCTRL)) {
                CHECK(b->bus[i + 1].address == y.address);
                CHECK(b->bus[i + 1].at - y.at - 300 >= (direction == TraceOn ? FS19XX_START_WAIT_US : FS19XX_STOP_WAIT_US));
                waits++;
            }
        }
        CHECK(waits == AUDIO_AMPS);
        printf("amp %s A/B: sync stall %llu us, async service gap <= %u us, missing %llu -> %llu frames\n",
               direction == TraceOn ? "on" : "off", (unsigned long long)stall, b->max_poll_us,
               (unsigned long long)a->missing, (unsigned long long)b->missing);
    }
}

/* Model the proposed separate capture owner at the actual completion/FIFO
 * boundary, without recursively ticking the shared production worker. One
 * owner copies/reposts; four queued 10 ms periods and healthy transport are
 * assumptions. This does not implement a second kernel worker. */
static void bounded_service(unsigned poll_ms, unsigned phase_ms)
{
    memset(&live, 0, sizeof live);
    audio_live_shared_init(&sh, g_out_ring, g_in_ring, AUDIO_Q15_ONE);
    audio_live_mic_dual_select(&sh, 0);   /* the mono mix (the rollback contract this suite pins) */
    audio_live_running(&sh, 0, 1);
    sh.capturing = sh.input_primed = 1;
    live.sh = &sh; live.ops.dma = g_dma;
    live.mic_at = 0;
    const uint32_t start_ms = 200; /* beyond settle */
    int16_t pcm[480];
    for (unsigned i = 0; i < 480; ++i) pcm[i] = 1234;
    /* Test the nominal 20 ms trough, rather than assuming a full 40 ms center. */
    CHECK(mic_write_mono(&sh.in, pcm, 480) == 480);
    CHECK(mic_write_mono(&sh.in, pcm, 480) == 480);
    uint32_t produced = 0, returned = 0;
    for (unsigned ms = 1; ms <= 7000; ++ms) {
        if (ms % 10 == 0) ++produced;
        /* Pessimistic tie order: the consumer runs before a same-time poll. */
        if (ms % 5 == 0) (void)audio_live_capture(&sh, pcm, 240, 1);
        if (ms % poll_ms == phase_ms) {
            CHECK(produced - returned <= AUDIO_LIVE_MIC_DEPTH);
            while (returned < produced) {
                ArAnswer a = {0}; a.data_bytes = AUDIO_MIC_PERIOD_BYTES;
                capture_period(&live, &a, start_ms + ms);
                ++returned;
            }
        }
    }
    CHECK(!sh.input_hal.missing && !sh.in.underruns && !sh.in.overruns && !live.mic_full_frames);
    CHECK(sh.input_hal.requested == sh.input_hal.delivered);
    /* Guarantee is conditional on this service bound, actual FIFO reserve,
     * available READ lead, and no firmware/transport blackout. */
}

/* Exact counter witness, deliberately selected inputs: twelve 240-frame HAL
 * reads during a 60 ms delivery blackout, with 1,104 frames initially ready.
 * Missing = 2,880 - 1,104 = 1,776. This is a FIFO deficit, not a measurement
 * of the blackout, nor evidence that firmware lost exactly 1,776 samples. */
static void exact_deficit(unsigned reserve, unsigned reads)
{
    audio_live_shared_init(&sh, g_out_ring, g_in_ring, AUDIO_Q15_ONE);
    audio_live_mic_dual_select(&sh, 0);   /* the mono mix (the rollback contract this suite pins) */
    audio_live_running(&sh, 0, 1);
    sh.capturing = sh.input_primed = 1;
    int16_t pcm[AUDIO_LIVE_MIC_RING];
    for (unsigned i = 0; i < AUDIO_LIVE_MIC_RING; ++i) pcm[i] = 1234;
    CHECK(mic_write_mono(&sh.in, pcm, reserve) == reserve);
    for (unsigned i = 0; i < reads; ++i) (void)audio_live_capture(&sh, pcm, 240, 1);
    const uint64_t want = reads * 240u;
    const uint64_t missing = want > reserve ? want - reserve : 0;
    CHECK(sh.input_hal.missing == missing && sh.in.underruns == missing);
    CHECK(sh.input_hal.requested == sh.input_hal.delivered + sh.input_hal.missing);
    CHECK(!sh.input_hal.startup && !sh.input_hal.unavailable && !sh.input_fault);
    if (reserve == 1104 && reads == 12) {
        CHECK(missing == 1776 && missing * 1000 / PIANO_AUDIO_RATE == 37);
        /* Healthy delivery resumes. Remaining reserve + four completions fit
         * below the ring capacity, and missing stays cumulative. */
        for (unsigned i = 0; i < 700; ++i) {
            for (unsigned j = 0; j < 480; ++j) pcm[j] = 1234;
            CHECK(mic_write_mono(&sh.in, pcm, 480) == 480);
            CHECK(audio_live_capture(&sh, pcm, 240, 1) == 240);
            CHECK(audio_live_capture(&sh, pcm, 240, 1) == 240);
        }
        CHECK(sh.input_hal.missing == 1776 && !sh.in.overruns);
    }
}

int main(void)
{
    preset_bytes = sfsm_build(preset, sizeof preset, 0);
    CHECK(preset_bytes > 100);
    for (int hold = 0; hold <= 3; ++hold) {
        if (hold == 2) continue;
        cold_graph(hold, 0);
        cold_graph(hold, 864);
    }
    compare_amp_traces();
    for (int scenario = StartNack; scenario <= Level8Cap; ++scenario) ab_run(scenario, 1);
    const unsigned polls[] = {1, 5, 10, 15};
    for (unsigned i = 0; i < sizeof polls / sizeof polls[0]; ++i)
        for (unsigned phase = 0; phase < polls[i]; ++phase) bounded_service(polls[i], phase);
    exact_deficit(1104, 12);
    /* 20 ms nominal trough: four 5 ms consumer batches fit; the fifth does
     * not. Check phase/reserve variation instead of declaring a wall bound. */
    for (unsigned reserve = 0; reserve <= 1920; reserve += 48)
        for (unsigned reads = 0; reads <= 16; ++reads) exact_deficit(reserve, reads);
    printf("duplex_cold_open_host: %u checks passed (synthetic timing; fix image HOLD)\n", checks);
    return 0;
}
