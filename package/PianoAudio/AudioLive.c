/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Levels 8-10, the macOS devices on the DSP: see AudioLive.h. */
#include "AudioLive.h"
#include <sys/errno.h>
#include "PianoGpr.h"

#define LOG(l, ...) do {if ((l)->ops.log) (l)->ops.log((l)->ops.ctx, __VA_ARGS__);} while (0)
/* The kext allocates both with IOMallocType, whose typed zones end at 16 KiB: a host build fails here first. */
_Static_assert(sizeof(AudioLive) <= 16u * 1024u, "AudioLive exceeds IOMallocType's 16 KiB");
_Static_assert(sizeof(AudioLiveSpk) <= 16u * 1024u, "AudioLiveSpk exceeds IOMallocType's 16 KiB");

static void zero(void *p, uint32_t n) {for (uint32_t i = 0; i < n; ++i) ((uint8_t *)p)[i] = 0;}
static unsigned rd32(const uint8_t *p) {return (unsigned)p[0] | (unsigned)p[1] << 8 | (unsigned)p[2] << 16 | (unsigned)p[3] << 24;}
static int load(const int *p) {return __atomic_load_n(p, __ATOMIC_ACQUIRE);}
static void store(int *p, int v) {__atomic_store_n(p, v, __ATOMIC_RELEASE);}

#define PROBE_RESERVED UINT32_MAX
#define PROBE_CLOSED (UINT32_MAX - 1u)

static void ledger(AudioLive *l, unsigned event, uint32_t before, uint32_t after, uint32_t want, uint32_t got, int slip)
{
    if (!l->ledger) return;
    const AudioLiveShared *s = l->sh;
    uint64_t w[AUDIO_LEDGER_WORDS] = {0};
    w[0]=event; w[1]=l->now; w[2]=__atomic_load_n(&s->epoch,__ATOMIC_ACQUIRE);
    w[3]=(uint64_t)l->spk_mode; w[4]=(uint64_t)load(&s->want_out);
    w[5]=before; w[6]=after; w[7]=want; w[8]=got; w[9]=want-got;
    const uint32_t producer_seq=__atomic_load_n(&s->producer_seq,__ATOMIC_SEQ_CST);
    w[10]=__atomic_load_n(&s->producer_ms,__ATOMIC_ACQUIRE);
    w[11]=__atomic_load_n(&s->producer_frames,__ATOMIC_ACQUIRE);
    w[12]=__atomic_load_n(&s->producer_late_us,__ATOMIC_ACQUIRE);
    w[13]=l->pump.sent; w[14]=l->pump.returned; w[15]=l->pump.in_flight; w[16]=l->done_batch;
    w[17]=l->monitor_start; w[18]=l->monitor_end; w[19]=l->monitor_field;
    w[20]=l->skipped; w[21]=l->drops; w[22]=l->repeats; w[23]=(uint64_t)(int64_t)slip;
    w[24]=__atomic_load_n(&s->hal_sample,__ATOMIC_ACQUIRE); w[25]=__atomic_load_n(&s->hal_host,__ATOMIC_ACQUIRE);
    w[26]=__atomic_load_n(&s->hal_write_end,__ATOMIC_ACQUIRE); w[27]=s->out.underruns;
    if ((producer_seq&1u) || producer_seq!=__atomic_load_n(&s->producer_seq,__ATOMIC_SEQ_CST)) {
        w[10]=w[11]=w[24]=w[25]=w[26]=0; w[12]=UINT32_MAX;
    }
    w[28]=__atomic_load_n(&s->boundary_ms,__ATOMIC_ACQUIRE); w[29]=l->sleep_generation;
    w[30]=(uint64_t)l->spk_state; w[31]=l->underruns;
    audio_ledger_put(l->ledger,w);
}

/* ------------------------------------------------------------------------------------------------ levels in dB, as Q15 */
/* vol-floor1: the IOAudio2 volume control and the DSP use the same scalar
 * curve, floor dB at the slider's 0 and 0 dB at unity, with
 *   dB(p) = floor x (1 - p/100)^k,  k = log2(|floor| / 9).
 * The anchor -9 dB at 50% is what every floor shares: 100% stays unity, the
 * top half stays within about a dB of the old curve, and floor -36 has k = 2,
 * exactly the old squared curve. Deeper floors drop the first steps (floor
 * -60: 1% at -58.4 dB instead of -35.3, where Macs and iPads sit) while the
 * published HAL map (AudioLevelDictionary.h) and the MIPLAY pregain follow
 * the same numbers. Built in integer fixed point, no FP in the kernel;
 * tests/volfloor_host.c pins floor -36 bit for bit against the shipped
 * table. The initial table below IS that floor: the driver selects the boot
 * argument's floor before anything publishes (PianoAudio.cpp readArgs). */
static int32_t sVolFloor = PIANO_AUDIO_VOLUME_FLOOR_MAX_DB;
static int16_t sVolQ15[101] = {
    0, 564, 612, 663, 719, 778, 841, 909, 982, 1059, 1141, 1229, 1323, 1422, 1528, 1640, 1759, 1885, 2019, 2160,
    2309, 2466, 2632, 2807, 2991, 3184, 3387, 3599, 3822, 4056, 4300, 4555, 4821, 5098, 5387, 5688, 6000, 6324, 6661, 7009,
    7369, 7742, 8127, 8523, 8932, 9353, 9785, 10229, 10684, 11150, 11626, 12113, 12610, 13116, 13632, 14156, 14688, 15227, 15773, 16325,
    16882, 17444, 18010, 18579, 19149, 19721, 20293, 20865, 21435, 22002, 22565, 23124, 23676, 24222, 24760, 25289, 25808, 26316, 26811, 27293,
    27761, 28213, 28649, 29068, 29468, 29849, 30210, 30550, 30869, 31164, 31437, 31685, 31909, 32108, 32282, 32429, 32550, 32645, 32713, 32753, 32767};

/* The curve's fixed point: 28-bit log2/exp2 fractions (an error budget under
 * 0.01 Q15 LSB, what the -36 regression's exactness needs). */
#define VOL_FRAC 28
/* 2^(2^(i-28)) in Q32 (33-bit values): the exp2 digit constants (round(log2(10)/20 x 2^32) is VOL_C_Q32). */
static const uint64_t kVolExp2Q32[28] = {
    0x10000000bu, 0x100000016u, 0x10000002cu, 0x100000059u,
    0x1000000b1u, 0x100000163u, 0x1000002c6u, 0x10000058cu,
    0x100000b17u, 0x10000162eu, 0x100002c5du, 0x1000058b9u,
    0x10000b172u, 0x1000162e5u, 0x10002c5ccu, 0x100058ba0u,
    0x1000b175fu, 0x100162f39u, 0x1002c605eu, 0x10058c86eu,
    0x100b1afa6u, 0x10163daa0u, 0x102c9a3e7u, 0x1059b0d31u,
    0x10b5586d0u, 0x1172b83c8u, 0x1306fe0a3u, 0x16a09e668u};
#define VOL_C_Q32 0x2a854b42u   /* log2(10)/20 in Q32 */

/* (a x b) >> 32 for these Q32 operands (< 2^33 each), without a 128-bit intermediate. */
static uint64_t vol_mul_q32(uint64_t a, uint64_t b)
{
    const uint64_t alo = a & 0xffffffffULL, ahi = a >> 32, blo = b & 0xffffffffULL, bhi = b >> 32;
    return (ahi * bhi << 32) + ahi * blo + alo * bhi + (alo * blo >> 32);
}

/* log2(x) x 2^28 for x >= 1: integer part, then the fraction by digit-by-digit squaring (m stays in [1, 2) of Q28). */
static int64_t vol_log2_q28(uint32_t x)
{
    int32_t n = 0;
    while (n < 31 && (x >> (n + 1))) ++n;   /* the cap first: x may be 2^31 (floor -72's k input), and x >> 32 would be UB */
    uint64_t m = (uint64_t)x << VOL_FRAC >> n;
    uint64_t frac = 0;
    for (int i = VOL_FRAC - 1; i >= 0; --i) {
        m = (m * m) >> VOL_FRAC;
        if (m >= (uint64_t)2 << VOL_FRAC) {m >>= 1; frac |= (uint64_t)1 << i;}
    }
    return (int64_t)n * ((int64_t)1 << VOL_FRAC) + (int64_t)frac;
}

/* 2^(f / 2^28) in Q32 for the 28-bit fraction f. */
static uint64_t vol_exp2_frac_q32(uint32_t f)
{
    uint64_t r = (uint64_t)1 << 32;
    for (int i = 0; i < VOL_FRAC; ++i)
        if (f & (1u << i)) r = vol_mul_q32(r, kVolExp2Q32[i]);
    return r;
}

/* The Q15 gain of one percent p (1..99) on the floor's curve: s = 1-p/100 in
 * Q28, k = log2(|floor|/9) in Q28, s^k = 2^(k log2 s) in Q31, then
 * round(32767 x 10^(floor s^k / 20)) through the same exp2. */
static int32_t vol_q15_at(int floor_db, int p)
{
    const uint32_t fdb = (uint32_t)-floor_db;   /* 36..72, validated by the caller */
    const int64_t l2s = vol_log2_q28((uint32_t)(((100 - p) * 268435456ULL + 50) / 100)) - ((int64_t)VOL_FRAC << VOL_FRAC);
    const int64_t kq = vol_log2_q28((uint32_t)((fdb * 268435456ULL + 4) / 9)) - ((int64_t)VOL_FRAC << VOL_FRAC);
    const uint64_t ae = (uint64_t)(-(kq * l2s >> VOL_FRAC));   /* |k log2 s| in Q28 */
    const int64_t sk = (int64_t)((1ULL << (63 - (ae >> VOL_FRAC))) / vol_exp2_frac_q32((uint32_t)(ae & (((uint32_t)1 << VOL_FRAC) - 1))));
    const uint64_t y = (uint64_t)fdb * VOL_C_Q32 * (uint64_t)(sk >> 8);   /* |floor| c s^k in Q55, c = log2(10)/20 */
    const uint64_t amp = (1ULL << (56 - (y >> 55))) /
        vol_exp2_frac_q32((uint32_t)((y & (((uint64_t)1 << 55) - 1)) >> 27));   /* 10^(dB/20) in Q24 */
    return (int32_t)((32767ULL * amp + (1ULL << 23)) >> 24);
}

/* The safety-chain ceiling remains a conventional half-dB table, independent
 * of the user-volume curve above. */
static const int16_t kHalfDb[101] = {
    32767, 30934, 29204, 27570, 26028, 24572, 23197, 21900, 20675, 19518, 18426, 17395, 16422, 15504, 14636, 13818, 13045, 12315,
    11626, 10976, 10362, 9782, 9235, 8718, 8231, 7770, 7336, 6925, 6538, 6172, 5827, 5501, 5193, 4903, 4628, 4370, 4125, 3894, 3677,
    3471, 3277, 3093, 2920, 2757, 2603, 2457, 2320, 2190, 2067, 1952, 1843, 1740, 1642, 1550, 1464, 1382, 1304, 1232, 1163, 1098,
    1036, 978, 923, 872, 823, 777, 734, 693, 654, 617, 583, 550, 519, 490, 463, 437, 413, 389, 368, 347, 328, 309, 292, 276, 260,
    246, 232, 219, 207, 195, 184, 174, 164, 155, 146, 138, 130, 123, 116, 110, 104};

int32_t audio_volume_q15(int percent)
{
    if (percent <= 0) return 0;   /* 0% silent at every floor; muting stays separate */
    if (percent >= 100) return AUDIO_Q15_ONE;
    return sVolQ15[percent];
}

int32_t audio_volume_floor_db(void)
{
    return __atomic_load_n(&sVolFloor, __ATOMIC_ACQUIRE);
}

int audio_volume_floor_select(int floor_db)
{
    if (floor_db < PIANO_AUDIO_VOLUME_FLOOR_MIN_DB || floor_db > PIANO_AUDIO_VOLUME_FLOOR_MAX_DB) return -1;
    if (floor_db == audio_volume_floor_db()) return 0;
    int16_t t[101];
    t[0] = 0; t[100] = AUDIO_Q15_ONE;
    for (int p = 1; p < 100; ++p) t[p] = (int16_t)vol_q15_at(floor_db, p);
    /* Entries first, the floor last: a control read mid-rebuild sees a mix of
     * two valid curves for a moment (the ramp absorbs it). */
    for (int p = 0; p <= 100; ++p) sVolQ15[p] = t[p];
    __atomic_store_n(&sVolFloor, floor_db, __ATOMIC_RELEASE);
    return 0;
}

int32_t audio_ceiling_db(unsigned db)
{
    if (db < 1 || db > 40) return AUDIO_CEILING_TEST;
    const int32_t c = kHalfDb[2 * db];
    return c > AUDIO_CEILING_MAX ? AUDIO_CEILING_MAX : c;
}

/* ------------------------------------------------------------------------------------------------ the two clocks */
/* The ring's fill, sampled once a period where its owner reads or writes it, is noisy by up to a device period (480 frames: where
 * the other side's last 10 ms landed) and biased by where in that cycle the sample falls; so its slow average (1/64 a period) is held
 * at the level it settled at over the first 64 periods, give or take AUDIO_LIVE_SLIP_BAND: beyond, one frame slips a period
 * (+1: one too many, drop one; -1: one too few, repeat one). Only a drifting clock moves the average that far. */
static void drift_reset(AudioLiveDrift *d) {d->avg = 0; d->setpoint = 0; d->samples = 0;}
static int drift_update(AudioLiveDrift *d, uint32_t fill)
{
    const int32_t f = (int32_t)fill * 64;
    d->avg = d->samples ? d->avg + (f - d->avg) / 64 : f;
    if (++d->samples < 64) return 0;
    if (d->samples == 64) {d->setpoint = d->avg; return 0;}
    d->samples = 65;
    if (d->avg > d->setpoint + (int32_t)AUDIO_LIVE_SLIP_BAND * 64) {d->avg -= 64; return 1;}
    if (d->avg < d->setpoint - (int32_t)AUDIO_LIVE_SLIP_BAND * 64) {d->avg += 64; return -1;}
    return 0;
}

/* ------------------------------------------------------------------------------------------------ the devices' side */
void audio_live_shared_init(AudioLiveShared *sh, int16_t *out_storage, int16_t *in_storage, int32_t volume_q15)
{
    zero(sh, sizeof *sh);
    (void)audio_ring_init(&sh->out, out_storage, AUDIO_LIVE_RING, 2);
    (void)audio_ring_init(&sh->in, in_storage, AUDIO_LIVE_MIC_RING, 2);
    sh->volume_q15 = volume_q15 < 0 ? 0 : volume_q15 > AUDIO_Q15_ONE ? AUDIO_Q15_ONE : volume_q15;
    sh->zero_volume_seen = sh->volume_q15 == 0;
    sh->input_q15 = AUDIO_Q15_ONE;
    sh->mic_dual = 1;   /* governed default (mic-array1, 2026-12-02): the Ubuntu endfire pair; piano-audio-mic-dual=0 rolls back */
    sh->mic_quad = 0;   /* mic-quad1 (governed default 0): the TX macro's quad only with piano-audio-mic-quad=1 */
}

/* Requested and applied each encode route+1 in three bits and the diagnostic
 * enable in bit 3. HAL StartIO, owner release and control requests share a
 * linearization point. The owner alone writes applied settings and generation. */
enum {
    MicDiag = 1u << 3, MicSetting = 0xfu, MicAppliedShift = 4,
    MicGraphReleased = 1u << 8, MicEngineRunning = 1u << 9,
    MicWindowArmed = 1u << 10, MicWindowReady = 1u << 11, MicWindowStop = 1u << 12, MicGenerationShift = 32,
};

static uint64_t mic_control(const AudioLiveShared *sh)
{
    return __atomic_load_n(&sh->mic_control, __ATOMIC_ACQUIRE);
}

static int mic_control_update(AudioLiveShared *sh, uint64_t *old, uint64_t next)
{
    return __atomic_compare_exchange_n(&sh->mic_control, old, next, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static int mic_stopped(uint64_t control)
{
    return (control & (MicGraphReleased | MicEngineRunning)) == MicGraphReleased;
}

AudioMicRouteStatus audio_live_mic_route_status(const AudioLiveShared *sh)
{
    const uint64_t control = mic_control(sh), active = control >> MicAppliedShift;
    return (AudioMicRouteStatus){
        (int)(control & 7u) - 1, (int)(active & 7u) - 1, !!(control & MicDiag), !!(active & MicDiag),
        mic_stopped(control), !!(control & MicWindowArmed), !!(control & MicWindowReady), (uint32_t)(control >> MicGenerationShift),
    };
}

int audio_live_mic_request(AudioLiveShared *sh, int diagnostic, int value)
{
    if (diagnostic ? (value != 0 && value != 1) : !audio_mic_route_valid(value)) return EINVAL;
    uint64_t old = mic_control(sh);
    do {
        if (!mic_stopped(old)) return EBUSY;
        const uint64_t mask = diagnostic ? MicDiag : 7u;
        const uint64_t setting = diagnostic ? (uint64_t)value * MicDiag : (uint64_t)(value + 1);
        if ((old & mask) == setting) return 0;
        const uint64_t next = (old & ~(mask | MicWindowArmed | MicWindowReady)) | setting;
        if (mic_control_update(sh, &old, next)) return 0;
    } while (1);
}

int audio_live_mic_record(AudioLive *l, int on, AudioMicWindow *backing)
{
    if (on != 0 && on != 1) return EINVAL;
    uint64_t old = mic_control(l->sh);
    do {
        if (!mic_stopped(old)) return EBUSY;
        if (on) {
            const unsigned setting = old & MicSetting;
            if (setting != ((old >> MicAppliedShift) & MicSetting)) return EBUSY;
            if (!(setting & MicDiag)) return EPERM;
            if (!backing) return ENOMEM;
            AudioMicWindow *allocated = __atomic_load_n(&l->mic_window, __ATOMIC_ACQUIRE);
            if (allocated && allocated != backing) return EINVAL;
            __atomic_store_n(&l->mic_window, backing, __ATOMIC_RELEASE);
        }
        const uint64_t next = (old & ~(uint64_t)(MicWindowArmed | MicWindowReady | MicWindowStop)) | (on ? MicWindowArmed : 0);
        if (mic_control_update(l->sh, &old, next)) return 0;
    } while (1);
}

const AudioMicWindow *audio_live_mic_window(const AudioLive *l)
{
    return (mic_control(l->sh) & MicWindowReady) ? __atomic_load_n(&l->mic_window, __ATOMIC_ACQUIRE) : 0;
}

void audio_live_running(AudioLiveShared *sh, int output, int input)
{
    if (input) __atomic_fetch_or(&sh->mic_control, MicEngineRunning, __ATOMIC_ACQ_REL);
    if (input && !load(&sh->want_in)) {
        /* StartIO owns the stopped engine's tail. A warm graph may still
         * have unread PCM from the previous client. */
        audio_ring_reset(&sh->in);
        zero(&sh->input_hal, sizeof sh->input_hal);
        store(&sh->input_primed, 0);
        ++sh->input_runs;
    }
    if (output && !load(&sh->want_out)) {
        /* The engine is stopped here. Publish the old/new PCM boundary, never
         * reset its head from the consumer (a new reader may already be writing). */
        __atomic_store_n(&sh->output_head, __atomic_load_n(&sh->out.head, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
        store(&sh->sound, 0);
        store(&sh->have_sound, 0);
        store(&sh->have_pcm, 0);
        __atomic_store_n(&sh->sound_at, 0u, __ATOMIC_RELEASE);
        __atomic_add_fetch(&sh->epoch, 1u, __ATOMIC_RELEASE);
    }
    store(&sh->want_out, output ? 1 : 0);
    if (!input && load(&sh->want_in)) __atomic_fetch_or(&sh->mic_control, MicWindowStop, __ATOMIC_ACQ_REL);
    store(&sh->want_in, input ? 1 : 0);
    if (!input) __atomic_fetch_and(&sh->mic_control, ~(uint64_t)MicEngineRunning, __ATOMIC_ACQ_REL);
}

uint32_t audio_live_play(AudioLiveShared *sh, const int16_t *stereo, uint32_t frames, uint32_t now_ms, int *wake)
{
    __atomic_store_n(&sh->output_frames, frames, __ATOMIC_RELEASE);
    int any = 0;
    for (uint32_t i = 0; i < 2 * frames; ++i) any |= stereo[i];
    *wake = 0;
    sh->offered += frames;
    if (any) {
        __atomic_store_n(&sh->sound_at, now_ms, __ATOMIC_RELEASE);
        store(&sh->have_sound, 1);
    }
    if (!load(&sh->accepting)) {
        if (any && !__atomic_exchange_n(&sh->sound, 1, __ATOMIC_ACQ_REL)) *wake = 1;   /* the first sound while the path is down */
        sh->dropped += frames;
        return frames;
    }
    const uint32_t n = audio_ring_write(&sh->out, stereo, frames);
    if (any && n) {
        int accepted = n == frames ? any : 0;
        if (n != frames) for (uint32_t i = 0; i < 2u * n; ++i) accepted |= stereo[i];
        if (accepted) store(&sh->have_pcm, 1);
    }
    sh->taken += n;
    sh->dropped += frames - n;
    return frames;
}

uint32_t audio_live_capture(AudioLiveShared *sh, int16_t *buf, uint32_t frames, uint32_t channels)
{
    AudioCaptureHal *h = &sh->input_hal;
    /* The published layouts are 1 (the mono mix), 2 (mic-dual1's pair) and 4 (mic-quad1's quad); a request wider than the
     * ring's applied layout (a flip between the HAL's latch and the next Mic start) is refused, as a 3-channel one is. */
    if (!frames || !channels || channels > AUDIO_LIVE_MIC_MAX_CHANNELS ||
        (channels != 1u && channels != 2u && channels != 4u) || channels > sh->in.channels) return 0;
    h->requested += frames;
    if (!load(&sh->capturing)) {
        if (load(&sh->input_fault)) h->unavailable += frames; else h->startup += frames;
        return 0;
    }
    const uint32_t run = __atomic_load_n(&sh->input_graph_run, __ATOMIC_ACQUIRE);
    if (run != sh->input_seen_run) {
        const uint32_t head = __atomic_load_n(&sh->input_graph_head, __ATOMIC_ACQUIRE);
        const uint32_t old = head - sh->in.tail;
        if (old <= audio_ring_fill(&sh->in)) audio_ring_skip(&sh->in, old);
        sh->input_seen_run = run;
        store(&sh->input_primed, 0);
    }
    /* A queued DSP request is not PCM already in this FIFO. Keep a real
     * target reserve after the first consumer batch, accounting these zeros
     * as startup rather than pretending capture was primed at graph START. */
    if (!load(&sh->input_primed)) {
        if (audio_ring_fill(&sh->in) < AUDIO_LIVE_MIC_TARGET + frames) {
            h->startup += frames;
            return 0;
        }
        store(&sh->input_primed, 1);
    }
    /* A caller whose layout matches the ring reads it directly; a narrower one goes through the bounce and keeps the
     * ring's first channels (the undelivered tail of every chunk zero-filled by the read). */
    const uint32_t width = sh->in.channels;
    uint32_t done = 0, n = 0;
    while (done < frames) {
        const uint32_t want = frames - done > AUDIO_PERIOD_FRAMES ? AUDIO_PERIOD_FRAMES : frames - done;
        int16_t *const to = channels == width ? buf + channels * done : sh->in_bounce;
        const uint32_t got = audio_ring_read(&sh->in, to, want);
        if (channels != width)
            for (uint32_t i = 0; i < want; ++i) buf[done + i] = to[i * width];
        done += want;
        n += got;
    }
    const int muted = load(&sh->input_muted);
    const int32_t gain = __atomic_load_n(&sh->input_q15, __ATOMIC_ACQUIRE);
    if (n && !h->first_delivery) h->first_delivery = h->requested - frames + 1;
    h->delivered += n;
    h->missing += frames - n;
    if (muted) h->muted += n;
    for (uint32_t i = 0; i < n * channels; ++i) {
        buf[i] = muted ? 0 : (int16_t)((int32_t)buf[i] * gain / AUDIO_Q15_ONE);
        if (muted) sh->input_hal.mute_nonzero += buf[i] != 0;
        audio_capture_sample(&h->pcm, buf[i]);
    }
    sh->captured += n;
    return n;
}

void audio_live_control(AudioLiveShared *sh, int volume_percent, int mute)
{
    if (volume_percent == 0) store(&sh->zero_volume_seen, 1);
    if (volume_percent >= 0 && volume_percent <= 100) __atomic_store_n(&sh->volume_q15, audio_volume_q15(volume_percent), __ATOMIC_RELEASE);
    if (mute == 0 || mute == 1) store(&sh->muted, mute);
    if (mute == 1 || volume_percent == 0) __atomic_add_fetch(&sh->playback_interrupts, 1u, __ATOMIC_RELEASE);
    __atomic_add_fetch(&sh->controls, 1, __ATOMIC_RELAXED);
}

int audio_live_gain_select(AudioLiveShared *sh, unsigned gain)
{
    if (gain != 192u && gain != 231u && gain != FS19XX_GAIN_CAP_PROTECTED) return -1;   /* 243: applied only under protection */
    __atomic_store_n(&sh->amp_gain_requested, gain, __ATOMIC_RELEASE);
    return 0;
}

int audio_live_age_select(AudioLiveShared *sh, int signed_age)
{
    if (signed_age != 0 && signed_age != 1) return -1;
    __atomic_store_n(&sh->age_signed, signed_age, __ATOMIC_RELEASE);
    return 0;
}

int audio_live_mic_dual_select(AudioLiveShared *sh, int on)
{
    if (on != 0 && on != 1) return -1;
    __atomic_store_n(&sh->mic_dual, on, __ATOMIC_RELEASE);
    return 0;
}

int audio_live_mic_quad_select(AudioLiveShared *sh, int on)
{
    if (on != 0 && on != 1) return -1;
    __atomic_store_n(&sh->mic_quad, on, __ATOMIC_RELEASE);
    return 0;
}

int audio_live_mic_ns_select(AudioLiveShared *sh, int on)
{
    if (on != 0 && on != 1) return -1;
    __atomic_store_n(&sh->mic_ns, on, __ATOMIC_RELEASE);
    __atomic_add_fetch(&sh->mic_ns_gen, 1u, __ATOMIC_ACQ_REL);
    return 0;
}

int audio_live_spk_select(AudioLiveShared *sh, int on)
{
    if (!spk_request_valid(on)) return -1;   /* 0, or an odd mask of SPK_VAR_* (round 2) */
    store(&sh->spk_prot, on);
    __atomic_add_fetch(&sh->spk_prot_gen, 1u, __ATOMIC_ACQ_REL);
    return 0;
}

int audio_live_spk_probe(AudioLiveShared *sh, uint32_t request)
{
    const uint32_t secs = request > AUDIO_SPK_PROBE_AMPS ? request - AUDIO_SPK_PROBE_AMPS : request;
    if (!secs || secs > AUDIO_SPK_PROBE_MAX_S) return EINVAL;
    uint32_t idle = 0;
    if (__atomic_compare_exchange_n(&sh->spk_probe, &idle, request, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return 0;
    return idle == PROBE_CLOSED ? ENXIO : EBUSY;
}

int audio_live_miplay_select(AudioLiveShared *sh, int request)
{
    if (!spk_miplay_valid(request)) return -1;   /* 0, or AudioSpkProt.h's MIPLAY request */
    store(&sh->miplay, request);
    __atomic_add_fetch(&sh->miplay_gen, 1u, __ATOMIC_ACQ_REL);
    return 0;
}

int audio_live_miplay_rotation_request(int current, int rotation, int *request)
{
    if (rotation < 0 || rotation > 3) return EINVAL;
    if (!spk_miplay_valid(current) || !current) return EPERM;   /* off (0): never turned on here; anything else is not steerable */
    const uint32_t r = (uint32_t)current & (SPK_MIP_PERF_MASK | SPK_MIP_PREG_TRACKED);
    *request = (int)(r | (16u * ((uint32_t)rotation + 1u)));
    return 0;
}

int audio_live_miplay_rotation_select(AudioLiveShared *sh, int rotation)
{
    const int current = __atomic_load_n(&sh->miplay, __ATOMIC_ACQUIRE);
    if (!spk_miplay_valid(current) || !current) return EPERM;   /* off (0): never turned on here; anything else is not steerable */
    if (rotation < 0 || rotation > 3) return EINVAL;
    if (spk_miplay_rotation((uint32_t)current) == (uint32_t)rotation)
        return 0;   /* already at that rotation: nothing sent (the gen stays, no fallback is cleared) */
    int request = 0;
    const int err = audio_live_miplay_rotation_request(current, rotation, &request);
    if (err) return err;   /* unreachable: current is valid and rotation is 0..3 here */
    store(&sh->miplay, request);
    __atomic_add_fetch(&sh->miplay_gen, 1u, __ATOMIC_ACQ_REL);
    return 0;
}

int audio_live_hold_select(AudioLiveShared *sh, int mask)
{
    if (!ar_hold_valid(mask)) return -1;   /* 0, 1 (the votes) or 3 (the votes and the mclk) */
    store(&sh->duplex_hold, mask);
    __atomic_add_fetch(&sh->duplex_hold_gen, 1u, __ATOMIC_ACQ_REL);
    return 0;
}

void audio_live_input_control(AudioLiveShared *sh, int level_percent, int mute)
{
    const int32_t gain = piano_audio_input_q15(level_percent);
    if (gain >= 0) __atomic_store_n(&sh->input_q15, gain, __ATOMIC_RELEASE);
    if (mute == 0 || mute == 1) store(&sh->input_muted, mute);
    __atomic_add_fetch(&sh->input_controls, 1, __ATOMIC_RELEASE);
}

static uint32_t tap_clients(const AudioLiveShared *sh)
{
    return sh->tap ? __atomic_load_n(&sh->tap->clients, __ATOMIC_ACQUIRE) : 0;
}

int audio_live_tap_client(AudioLiveShared *sh, int delta)
{
    PianoTapHeader *tap = sh->tap;
    if (!tap) return 0;
    uint32_t old = tap_clients(sh);
    uint32_t now;
    do {
        const int64_t updated = (int64_t)old + delta;
        if (updated < 0 || updated > INT32_MAX) return (int)old;
        now = (uint32_t)updated;
    } while (!__atomic_compare_exchange_n(&tap->clients, &old, now, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    if (delta > 0) __atomic_add_fetch(&tap->opens, 1u, __ATOMIC_RELEASE);
    return (int)now;
}

/* The capture plan runs while the Mic device runs or a tap client is open. */
static int mic_wanted(AudioLiveShared *sh) {return load(&sh->want_in) || tap_clients(sh);}

/* ------------------------------------------------------------------------------------------------ the configuration */
void audio_live_defaults(AudioLiveConfig *c, uint32_t level)
{
    zero(c, sizeof *c);
    c->level = level < 8 ? 8 : level > 10 ? 10 : level;
    c->gain = c->level >= 9 ? FS19XX_GAIN_CAP : AUDIO_AMPS_TEST_GAIN;
    c->ceiling = c->level >= 9 ? audio_ceiling_db(6) : AUDIO_CEILING_TEST;
    c->idle_ms = AUDIO_LIVE_IDLE_MS;
    c->status_ms = AUDIO_LIVE_STATUS_MS;
    c->answer_ms = AUDIO_ANSWER_MS;
    c->mic = c->level >= 10;
    c->mic_route = AUDIO_MIC_ROUTE_LEGACY;
}

/* ---- spk-probe1 (audio_live_spk_probe): the protection pair up for a while without sound */
#define PROBE "spk-probe1"
static int probe_on(const AudioLive *l, uint32_t now) {return l->probing && (int32_t)(l->probe_until - now) > 0;}
static void probe_end(AudioLive *l, const char *why)
{
    l->probing = 0;
    l->probe_reads = l->live_reads - l->probe_reads_from;
    l->probe_why = why ? why : !l->probe_up ? "done: the pair never came up" : l->probe_reads ? "done: the pair came up and the monitor read" :
        "done: the pair came up, no live data";
    LOG(l, PROBE ": probe %u over: %s (live reads %u, amplifiers %s)", l->probe_runs, l->probe_why, l->probe_reads,
        l->probe_amps ? "up muted" : "down");
}

static void probe_close(AudioLive *l, const char *why)
{
    __atomic_exchange_n(&l->sh->spk_probe, PROBE_CLOSED, __ATOMIC_ACQ_REL);
    if (l->probing) probe_end(l, why);
}
/* spk-probe1's text: a freestanding append (no libc formatting in this file) */
typedef struct {char *b; unsigned n, cap;} LiveText;
static void lt_s(LiveText *t, const char *s) {while (*s && t->n + 1 < t->cap) t->b[t->n++] = *s++; t->b[t->n] = 0;}
static void lt_u(LiveText *t, uint32_t v)
{
    char d[11];
    unsigned k = 0;
    do {d[k++] = (char)('0' + v % 10u); v /= 10u;} while (v);
    while (k && t->n + 1 < t->cap) t->b[t->n++] = d[--k];
    t->b[t->n] = 0;
}
static void lt_i(LiveText *t, int32_t v)
{
    if (v < 0) {lt_s(t, "-"); lt_u(t, (uint32_t)(-(int64_t)v)); return;}
    lt_u(t, (uint32_t)v);
}

void audio_live_spk_status(const AudioLive *l, AudioLiveSpkStatus *status)
{
    *status = (AudioLiveSpkStatus){
        .requests = l->probe_requests,
        .runs = l->probe_runs,
        .refused = l->probe_refused,
        .until = l->probe_until,
        .reads = l->probing ? l->live_reads - l->probe_reads_from : l->probe_reads,
        .live_reads = l->live_reads,
        .live_at = l->live_at,
        .enabled = l->cfg.spk_probe,
        .probing = l->probing,
        .prot_active = l->prot_active,
        .why = l->probe_why,
        .live_data = l->live_data,
    };
    if (l->spk) {
        for (unsigned c = 0; c < 4; ++c) status->re25[c] = l->spk->prot.re25[c];
    }
}

unsigned audio_live_spk_live_text(const AudioLiveSpkStatus *status, uint32_t now, char *buf, unsigned cap)
{
    if (!cap) return 0;
    LiveText t = {buf, 0, cap};
    buf[0] = 0;
    const int32_t left = (int32_t)(status->until - now);
    lt_s(&t, "probe "); lt_s(&t, status->enabled ? "enabled" : "disabled");
    lt_s(&t, " requests "); lt_u(&t, status->requests);
    lt_s(&t, " runs "); lt_u(&t, status->runs);
    lt_s(&t, " refused "); lt_u(&t, status->refused);
    lt_s(&t, " until-ms "); lt_u(&t, status->probing && left > 0 ? (uint32_t)left : 0u);
    lt_s(&t, " reads "); lt_u(&t, status->reads);
    lt_s(&t, " why "); lt_s(&t, status->why ? status->why : "-");
    lt_s(&t, "; prot "); lt_s(&t, status->prot_active ? "active" : "idle");
    lt_s(&t, " reads "); lt_u(&t, status->live_reads);
    if (!status->live_reads) {lt_s(&t, " age-ms - (no live data this boot)"); return t.n;}
    lt_s(&t, " age-ms "); lt_u(&t, now - status->live_at);
    for (unsigned c = 0; c < 4; ++c) {
        const uint32_t re25 = status->re25[c];
        const uint64_t scaled_re = (uint64_t)status->live_data.re[c] * 1000u;
        const uint32_t pm = re25 ? (uint32_t)(scaled_re / re25) : 0;
        const uint32_t f0 = status->live_data.f0[c] / 256u;
        const int32_t dc = (int32_t)(((int64_t)(int32_t)status->live_data.temp[c] * 10) / 4096);
        const int ok = re25 && scaled_re >= (uint64_t)AUDIO_SPK_LIVE_OK_MIN * re25 && scaled_re <= (uint64_t)AUDIO_SPK_LIVE_OK_MAX * re25 &&
            status->live_data.f0[c] >= AUDIO_SPK_F0_OK_MIN * 256u && status->live_data.f0[c] <= AUDIO_SPK_F0_OK_MAX * 256u;
        lt_s(&t, "; amp"); lt_u(&t, c);
        lt_s(&t, " r0-permille "); lt_u(&t, pm);
        lt_s(&t, " f0 "); lt_u(&t, f0);
        lt_s(&t, " q "); lt_u(&t, status->live_data.q[c]);
        lt_s(&t, " t-dC "); lt_i(&t, dc);
        lt_s(&t, ok ? " ok" : " check");
    }
    return t.n;
}

const char *audio_live_state(int state)
{
    switch (state) {
    case LiveDown: return "down";
    case LiveStarting: return "starting";
    case LiveRunning: return "running";
    case LiveStopping: return "stopping";
    case LiveOff: return "OFF for this boot";
    default: return "?";
    }
}

static const char *op_name(uint32_t op)
{
    switch (op) {
    case AR_OP_GRAPH_OPEN: return "GRAPH_OPEN";
    case AR_OP_GRAPH_PREPARE: return "GRAPH_PREPARE";
    case AR_OP_GRAPH_START: return "GRAPH_START";
    case AR_OP_GRAPH_STOP: return "GRAPH_STOP";
    case AR_OP_GRAPH_CLOSE: return "GRAPH_CLOSE";
    case AR_OP_SET_CFG: return "SET_CFG";
    case AR_OP_GET_CFG: return "GET_CFG";
    case AR_OP_MEM_MAP: return "MEM_MAP";
    case AR_OP_MEM_UNMAP: return "MEM_UNMAP";
    case AR_OP_PRM_REQUEST: return "PRM REQUEST";
    case AR_OP_PRM_RELEASE: return "PRM RELEASE";
    default: return "?";
    }
}

/* ------------------------------------------------------------------------------------------------ the plans (one command at a time) */
_Static_assert(SPK_MAX_STEPS <= AR_SEQ_TOKEN_SPAN / 2u, "speaker plan exceeds its token range");

static void plan_init(AudioLive *l, AudioLivePlan *p, const ArStep *steps, unsigned count, void *context)
{
    /* Every graph attempt and monitor round gets its own range, including the undo tokens. */
    ar_seq_init(&p->seq, steps, count, l->ports->apm, l->ports->prm, l->plan_token, context);
    l->plan_token += AR_SEQ_TOKEN_SPAN;
    if (l->plan_token == 0) l->plan_token = 0x8000u;
    p->active = 1;
    p->in_flight = 0;
    p->unsent = 0;
}

static void plan_start(AudioLive *l, AudioLivePlan *p, const char *name, const ArStep *steps, unsigned count, void *context)
{
    plan_init(l, p, steps, count, context);
    p->name = name;
    p->quiet = 0;
    LOG(l, "live: plan %s: %u steps (APM from port %#x, PRM from port %#x)", name, count, l->ports->apm, l->ports->prm);
}

static int plan_settled(const AudioLivePlan *p)
{
    return !p->in_flight && !p->unsent &&
           (p->seq.state == ArSeqUp || p->seq.state == ArSeqDown || p->seq.state == ArSeqFailed);
}

static int plan_busy(const AudioLivePlan *p) {return p->in_flight || p->unsent;}
enum {AmpNoAction, AmpPowerOn, AmpPowerOff};

/* Serialize graph control and the speaker's local transition. PCM pumps bypass this gate. */
static int others_busy(const AudioLive *l, const AudioLivePlan *p)
{
    return (p != &l->splan && (plan_busy(&l->splan) || l->splan.seq.local_pending || l->amp_transition.phase)) ||
           (p != &l->mplan && plan_busy(&l->mplan)) || (p != &l->xplan && plan_busy(&l->xplan)) ||
           (p != &l->hplan && plan_busy(&l->hplan));
}

static void cancel_start(AudioLivePlan *p)
{
    if (p->unsent && !p->pending_undo) {
        p->unsent = 0;
        p->seq.state = ArSeqIdle;
    }
    ar_seq_stop(&p->seq);
}

static void cancel_spk_start(AudioLive *l)
{
    cancel_start(&l->splan);
    l->spk_state = LiveStopping;
    l->spk_reason = l->aborting ? AudioGuardOwner : AudioGuardOk;
}

static void mic_window_end(AudioLive *l, const char *event, uint32_t now);

static int spk_volume_zero(const AudioLive *l)
{
    return l->cfg.level >= 9 && __atomic_load_n(&l->sh->volume_q15, __ATOMIC_ACQUIRE) == 0;
}

/* A running output at the master volume floor follows the mute lifecycle. */
static int spk_playback_requested(const AudioLive *l)
{
    return load(&l->sh->want_out) && !spk_volume_zero(l) && (l->cfg.level < 9 || !load(&l->sh->muted));
}

/* Moving through zero can cycle the speaker while capture is live. Keep
 * servicing READ_DONEs across amp waits, including on the next speaker start. */
static int amps_stepped(const AudioLive *l)
{
    return l->cfg.async_amps || (l->cfg.mic && l->ops.clock_us && load(&l->sh->zero_volume_seen));
}

static int spk_start_cancelled(const AudioLive *l)
{
    if (l->amp_action == AmpPowerOn && l->amp_transition.result) return 0;
    if (l->sleeping) return 1;
    if (l->probe_only) return !l->probing;
    if (!amps_stepped(l)) return spk_volume_zero(l);
    return !spk_playback_requested(l) || __atomic_load_n(&l->sh->epoch, __ATOMIC_ACQUIRE) != l->amp_epoch;
}

/* A submitted command may have changed DSP ownership. A rejected enqueue
 * never reached the DSP, and has its own bounded retry window. */
static void plan_expire(AudioLive *l, AudioLivePlan *p, uint32_t now)
{
    if (p->in_flight && now - p->sent_at >= l->cfg.answer_ms) {
        if (l->sleeping) {l->sleep_failed = 1; return;}
        l->timeouts++;
        LOG(l, "live: dsp: no answer to %s%s within %u ms", p->pending_undo ? "undo: " : "",
            ar_seq_step_name(&p->seq, p->pending_step), l->cfg.answer_ms);
        p->in_flight = 0;
        ar_seq_timeout(&p->seq);
    }
    if (p->unsent && now - p->queued_at >= l->cfg.answer_ms) {
        LOG(l, "live: dsp: enqueue expired for %s%s", p->pending_undo ? "undo: " : "",
            ar_seq_step_name(&p->seq, p->pending_step));
        p->unsent = 0;
        ar_seq_unsent(&p->seq);
    }
}

/* One graph command at a time across both paths and their auxiliaries. */
static void plan_send(AudioLive *l, AudioLivePlan *p, uint32_t now)
{
    if (!p->active || l->off || l->sleep_failed) return;
    plan_expire(l, p, now);
    if (p->in_flight || l->sleep_failed) return;
    const int forward = p->seq.state == ArSeqIdle || p->seq.state == ArSeqUp || (p->unsent && !p->pending_undo);
    if (forward && l->aborting &&
        ((p == &l->splan && l->spk_state == LiveStopping) || (p == &l->mplan && l->mic_state == LiveStopping))) cancel_start(p);
    if (l->held || others_busy(l, p)) return;
    if (forward && p == &l->splan && l->spk_state == LiveStarting && spk_start_cancelled(l)) cancel_spk_start(l);
    if (forward && p == &l->mplan && l->mic_state == LiveStarting && (l->sleeping || !mic_wanted(l->sh))) {
        cancel_start(p);
        l->mic_state = LiveStopping;
        mic_window_end(l, l->sleeping ? "sleep" : "input-stop", now);
    }
    if (!p->unsent) {
        const uint32_t n = ar_seq_next(&p->seq, p->pkt, sizeof p->pkt);
        if (!n) return;
        p->unsent = n;
        p->queued_at = now;
        p->pending_undo = p->seq.pending_undo;
        p->pending_step = p->pending_undo ? (int)p->seq.undo_next : (int)p->seq.done;
        if (!p->quiet)
            LOG(l, "live: dsp: -> %s%s (%s, %u bytes, token %#x, from port %#x)", p->pending_undo ? "undo: " : "",
                ar_seq_step_name(&p->seq, p->pending_step), op_name(p->seq.pending_opcode), n, p->seq.pending_token, p->seq.pending_port);
    }
    if (l->ops.send(l->ops.ctx, p->pkt, p->unsent)) {l->queue_full++; return;}
    p->unsent = 0;
    p->in_flight = 1;
    p->sent_at = now;
    l->sends++;
}

static int plan_receive(AudioLive *l, AudioLivePlan *p, const uint8_t *in, uint32_t n, uint32_t now)
{
    if (!p->active || !p->in_flight) return 0;
    const int r = ar_seq_receive(&p->seq, in, n);
    if (r == ArSeqIgnored) return 0;
    p->in_flight = 0;
    const char *name = ar_seq_step_name(&p->seq, p->pending_step);
    if (r == ArSeqAdvanced && p->quiet) return 1;
    if (r == ArSeqAdvanced) LOG(l, "live: dsp: <- %s%s: done in %u ms", p->pending_undo ? "undo: " : "", name, now - p->sent_at);
    else if (p->pending_undo) LOG(l, "live: dsp: <- undo: %s: status %#x (counted; the undoing goes on)", name, p->seq.last_status);
    else LOG(l, "live: dsp: <- %s: status %#x: undoing what was done", name, p->seq.last_status);
    return 1;
}

static void plan_drop(AudioLivePlan *p)
{
    if (p->active && p->seq.state != ArSeqDown && p->seq.state != ArSeqFailed) {
        if (p->seq.handle || (p->in_flight && p->seq.pending_opcode == AR_OP_MEM_MAP))
            p->seq.mapping_uncertain = 1;
        if (p->unsent) ar_seq_unsent(&p->seq);
        ar_seq_abort(&p->seq, ArSeqErrDspDown, 1);
        uint8_t scratch[GPR_MAX_PACKET];
        (void)ar_seq_next(&p->seq, scratch, sizeof scratch);   /* without the DSP: only the local undos run */
    }
    p->in_flight = 0;
    p->unsent = 0;
}

static void dma_zero(AudioLive *l, uint32_t offset, uint32_t bytes)
{
    if (!l->ops.dma || offset + bytes > l->ops.dma_bytes) return;
    volatile uint64_t *d = (volatile uint64_t *)(void *)(l->ops.dma + offset);
    for (uint32_t i = 0; i < bytes / 8u; ++i) d[i] = 0;
    if (l->ops.publish) l->ops.publish(l->ops.ctx);
}

/* ------------------------------------------------------------------------------------------------ duplex-hold1 (A/B switch) */
/* The VA clocks (the LPASS macro and digital codec votes, with 3 also the TX core mclk) in a plan of their own: up before the first
 * path begins, down once both paths are down, so a Mic start or stop while the speaker plays requests or releases no PRM resource
 * (private DUPLEX-VOTES.txt). One owner per vote: never brought up while a Mic run holds its own votes. Off (0) by default. */
#define HOLD "duplex-hold1"
static int path_idle(int state) {return state == LiveDown || state == LiveOff;}

/* Before a path begins (who: "speaker" or "Mic"). 1: begin now (the hold is up, not asked for, or not possible); 0: wait for it. */
static int hold_gate(AudioLive *l, const char *who)
{
    if (l->hold_mask) {
        if (l->hplan.seq.state == ArSeqUp && plan_settled(&l->hplan)) return 1;
        l->hold_demand = 1;   /* coming up (or going down): wait; hold_tick keeps it for this path once up */
        return 0;
    }
    if (!l->cfg.mic || l->mic_state == LiveOff) return 1;   /* only the Mic needs these clocks */
    const uint32_t gen = __atomic_load_n(&l->sh->duplex_hold_gen, __ATOMIC_ACQUIRE);
    if (gen != l->hold_gen) {
        l->hold_gen = gen;
        if (l->hold_failed == 1) LOG(l, HOLD ": a new request: the failure of this boot is cleared");
        if (l->hold_failed == 1) l->hold_failed = 0;   /* 2 (an undo failed: a vote may still be held) stays for the boot */
    }
    const int want = load(&l->sh->duplex_hold);
    if (!want || l->hold_failed) return 1;
    if (!path_idle(l->mic_state) && !l->mic_held) return 1;   /* this Mic run holds its own votes: no second owner */
    unsigned count;
    const ArStep *steps = ar_va_hold_steps((unsigned)want, &count);
    if (!steps) return 1;
    l->hold_mask = (unsigned)want;
    l->hold_demand = 1;
    l->hold_starts++;
    LOG(l, HOLD ": hold %d up before the %s starts (hold start %u): %s; the speaker %s", want, who, l->hold_starts,
        want == (int)(AR_HOLD_VOTES | AR_HOLD_MCLK) ? "the LPASS macro and digital codec votes, then the VA mclk 19.2 MHz" :
        "the LPASS macro and digital codec votes (the Mic's plan still requests the mclk)",
        path_idle(l->spk_state) ? "is down (the votes come before its TDM clock)" : "plays (requested while it plays, as without the hold)");
    plan_start(l, &l->hplan, "duplex-hold", steps, count, 0);
    return 0;
}

/* Every tick after both paths': the hold's next command, its end, and its release once neither path needs it. */
static int hold_tick(AudioLive *l, uint32_t now)
{
    const int demand = l->hold_demand;   /* a path waited for the hold in this tick: it begins at the next */
    l->hold_demand = 0;
    if (!l->hold_mask) return 0;
    plan_send(l, &l->hplan, now);
    if (!plan_settled(&l->hplan)) return 0;
    if (l->hplan.seq.state == ArSeqUp) {
        if (demand || !path_idle(l->spk_state) || l->splan.active || !path_idle(l->mic_state) || l->mplan.active) return 0;
        LOG(l, HOLD ": both paths down: the held clocks released (hold %u)", l->hold_mask);
        ar_seq_stop(&l->hplan.seq);
        plan_send(l, &l->hplan, now);
        return 0;
    }
    if (l->hplan.seq.state == ArSeqFailed || l->hplan.seq.undo_errors) {
        l->hold_failed = l->hplan.seq.undo_errors ? 2 : 1;
        l->hold_failures++;
        LOG(l, HOLD ": the hold plan failed at %s (status %#x, %u undo errors): no hold %s; the paths start as without it",
            ar_seq_step_name(&l->hplan.seq, l->hplan.seq.failed_step), l->hplan.seq.error_status, l->hplan.seq.undo_errors,
            l->hold_failed == 2 ? "for this boot" : "until a new request");
    }
    l->hplan.active = 0;
    l->hold_mask = 0;
    return demand;
}

/* ------------------------------------------------------------------------------------------------ the speaker path */
/* 231 on the passthrough graph; 243 (Android's) only while this start is the stock protection pair (Fs19xx.h, AudioSpkProt.h) */
static unsigned live_gain_cap(const AudioLive *l)
{
    return l->cfg.level < 9 ? AUDIO_AMPS_TEST_GAIN : l->prot_active ? FS19XX_GAIN_CAP_PROTECTED : FS19XX_GAIN_CAP;
}
static int spk_epoch_lead(const AudioLive *l) {return __atomic_load_n(&l->sh->output_frames, __ATOMIC_ACQUIRE) != 480u;}
static uint32_t spk_prefill(const AudioLive *l) {return spk_epoch_lead(l) ? AUDIO_LIVE_START_FRAMES : AUDIO_LIVE_TARGET;}
static int spk_same_epoch(const AudioLive *l) {return __atomic_load_n(&l->sh->epoch, __ATOMIC_ACQUIRE) == l->ledger_epoch;}
static int spk_has_prefill(const AudioLive *l) {return spk_same_epoch(l) && load(&l->sh->have_pcm) && audio_ring_fill(&l->sh->out) >= spk_prefill(l);}

static void amp_trace_begin(AudioLive *l)
{
    if (!l->ops.clock_us || l->amp_reports >= 16) return;
    l->amp_tracing = 1;
    l->amp_start_us = l->ops.clock_us(l->ops.ctx);
    l->amp_max_step_us = 0;
    l->amp_min_fill = load(&l->sh->input_primed) ? audio_ring_fill(&l->sh->in) : UINT32_MAX;
    l->amp_first_returned = l->mic_periods;
}

static void amp_trace_sample(AudioLive *l)
{
    if (l->amp_tracing && load(&l->sh->input_primed)) {
        const uint32_t fill = audio_ring_fill(&l->sh->in);
        if (fill < l->amp_min_fill) l->amp_min_fill = fill;
    }
}

static void amp_trace_end(AudioLive *l, const char *action, const char *result)
{
    if (!l->amp_tracing) return;
    const uint64_t end = l->ops.clock_us(l->ops.ctx);
    amp_trace_sample(l);
    l->amp_reports++;
    l->amp_tracing = 0;
    LOG(l, "audio-amp-transition: async %d %s %s start-us %llu duration-us %llu max-step-us %u mic-min-fill %d mic-returns %u",
        l->amp_action != AmpNoAction, action, result, (unsigned long long)l->amp_start_us, (unsigned long long)(end - l->amp_start_us),
        l->amp_max_step_us, l->amp_min_fill == UINT32_MAX ? -1 : (int)l->amp_min_fill, l->mic_periods - l->amp_first_returned);
}

static int live_amps_off(void *owner);

static void amp_tick(AudioLive *l)
{
    if (!l->amp_transition.phase) return;
    if (l->amp_action == AmpPowerOn && (l->held || spk_start_cancelled(l))) {
        cancel_spk_start(l);
        (void)live_amps_off(l);
    }
    uint64_t before = 0;
    amp_trace_sample(l);
    if (l->amp_tracing) before = l->ops.clock_us(l->ops.ctx);
    audio_amps_step(l->amps, &l->amp_transition, l->ops.clock_us, l->ops.ctx);
    if (l->amp_tracing) {
        const uint32_t us = (uint32_t)(l->ops.clock_us(l->ops.ctx) - before);
        if (us > l->amp_max_step_us) l->amp_max_step_us = us;
    }
    if (l->amp_fault_zero && l->amp_transition.phase != AudioAmpsStopMute) {
        l->amp_fault_zero = 0;
        dma_zero(l, AUDIO_DMA_SPEAKER, AUDIO_SPK_SLOTS * AUDIO_SPK_PERIOD_BYTES);
    }
    if (!l->amp_transition.phase)
        amp_trace_end(l, l->amp_action == AmpPowerOn ? "on" : "off", audio_amps_error(l->amp_transition.result));
}

static void live_amps_hold(AudioLive *l)
{
    if (!amps_stepped(l)) {audio_amps_hold(l->amps); return;}
    if (l->amps->released) audio_amps_reset(l->amps);
    amp_trace_end(l, l->amp_action == AmpPowerOn ? "on" : "off", "reset");
    l->amp_transition = (AudioAmpsTransition){0};
    l->amp_action = AmpNoAction;
    l->amp_fault_zero = 0;
}

static int live_amps_on(void *owner)
{
    AudioLive *l = owner;
    if (l->probe_noamps) {
        LOG(l, "spk-probe1: amplifiers left powered down (silent probe: the pair runs without them)");
        return 0;
    }
    if (l->amp_action == AmpPowerOn)
        return l->amp_transition.phase ? ArLocalPending : l->amp_transition.result;
    l->cfg.gain = __atomic_load_n(&l->sh->amp_gain_requested, __ATOMIC_ACQUIRE);
    if (l->cfg.gain > live_gain_cap(l)) l->cfg.gain = live_gain_cap(l);
    l->gain_changing = 0;
    if (amps_stepped(l)) {
        l->amp_action = AmpPowerOn;
        audio_amps_begin_start(l->amps, &l->amp_transition, l->cfg.gain, live_gain_cap(l));
        if (!l->amp_transition.phase) return l->amp_transition.result;
        amp_trace_begin(l);
        return ArLocalPending;
    }
    amp_trace_begin(l);
    const int r = audio_amps_start_capped(l->amps, l->cfg.gain, live_gain_cap(l));
    if (l->amp_tracing) l->amp_max_step_us = (uint32_t)(l->ops.clock_us(l->ops.ctx) - l->amp_start_us);
    amp_trace_end(l, "on", audio_amps_error(r));
    const int db10 = fs19xx_gain_db10(l->amps->amp[0].gain);
    if (r) LOG(l, "live: amplifiers on FAILED (%s): all four muted and powered down again", audio_amps_error(r));
    else LOG(l, "live: amplifiers on: all four powered up MUTED, gain %u (-%d.%d dB)", l->amps->amp[0].gain, -db10 / 10, -db10 % 10);
    return r;
}

static int live_amps_off(void *owner)
{
    AudioLive *l = owner;
    if (l->probe_noamps) return 0;   /* never powered in this start (live_amps_on); off since the last stop */
    if (amps_stepped(l)) {
        if (l->amp_action != AmpPowerOff) {
            amp_trace_end(l, "on", "cancelled");
            l->amp_action = AmpPowerOff;
            audio_amps_begin_stop(l->amps, &l->amp_transition);
            if (l->amp_transition.phase) amp_trace_begin(l);
        }
        return l->amp_transition.phase ? ArLocalPending : l->amp_transition.result;
    }
    amp_trace_begin(l);
    const unsigned bad = audio_amps_off(l->amps);
    if (l->amp_tracing) l->amp_max_step_us = (uint32_t)(l->ops.clock_us(l->ops.ctx) - l->amp_start_us);
    amp_trace_end(l, "off", audio_amps_error(bad ? AudioAmpsErrBus : AudioAmpsOk));
    LOG(l, "live: amplifiers off: all four muted and powered down%s", bad ? " (a bus error on some: every write was tried)" : "");
    return bad ? -1 : 0;
}

/* ------------------------------------------------------------------------------------------------ speaker protection */
#define PROT "PianoSpeakerProtV1"

/* This start's mode: the protection pair when asked for, both files valid and no fallback since the last request. */
static int prot_choose(AudioLive *l)
{
    const uint32_t gen = __atomic_load_n(&l->sh->spk_prot_gen, __ATOMIC_ACQUIRE);
    if (gen != l->prot_gen) {
        l->prot_gen = gen;
        if (l->prot_failed) LOG(l, PROT ": a new request: the fallback of this boot is cleared");
        l->prot_failed = 0;
    }
    if (!load(&l->sh->spk_prot)) return 0;
    if (!l->prot_ready) {
        LOG(l, PROT ": asked for, but %s: the passthrough graph", l->prot_why ? l->prot_why : "the private files are not there");
        return 0;
    }
    if (l->prot_failed) {
        LOG(l, PROT ": the passthrough graph (fallback after %s; a new request clears it)", l->prot_why ? l->prot_why : "an error");
        return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------------------------------------ MIPLAY (AudioSpkProt.h) */
#define MIP "PianoMiplayV1"
#define NS "mic-ns1"

/* This start's MIPLAY request (the protection pair is this start's): 0 with *off saying why not. */
static uint32_t mip_choose(AudioLive *l, const char **off)
{
    const uint32_t gen = __atomic_load_n(&l->sh->miplay_gen, __ATOMIC_ACQUIRE);
    if (gen != l->mip_gen) {
        l->mip_gen = gen;
        if (l->mip_failed) LOG(l, MIP ": a new request: the MIPLAY fallback of this boot is cleared");
        l->mip_failed = 0;
    }
    const int r = load(&l->sh->miplay);
    if (!r) {*off = 0; return 0;}
    if (!l->mip_ready) {*off = l->mip_why ? l->mip_why : "no MIPLAY file"; return 0;}
    if (l->mip_failed) {*off = "a MIPLAY fallback of this boot (see above; a new request clears it)"; return 0;}
    return (uint32_t)r;
}

/* The DAP's pregain for this request now: fixed 0 dB, or the master volume (level 9 and up) in 1/16 dB, the floor when muted. */
static int32_t mip_preg(const AudioLive *l, uint32_t request)
{
    if (!request || !(request & SPK_MIP_PREG_TRACKED) || l->cfg.level < 9) return 0;
    if (load(&l->sh->muted)) return SPK_PREG_MUTE;
    return spk_preg_q4(__atomic_load_n(&l->sh->volume_q15, __ATOMIC_ACQUIRE));
}

/* One line per speaker start: MIPLAY's state for it. */
static void mip_report(AudioLive *l, const char *off)
{
    char words[96];
    const int request = load(&l->sh->miplay);
    if (l->mip_active) {
        const SpkPlan *p = &l->spk->plan;
        unsigned params = 0;
        for (unsigned k = 0; k < p->chunks; ++k) params += p->chunk[k].graph == 3 ? p->chunk[k].count : 0u;
        LOG(l, MIP ": speaker start %u: MIPLAY ON (request %u: %s): Dolby DAP %#x in MIPLAY %#x between the stream and MFC %#x; %u "
            "parameters (%u of the DAP) in %u packets; pregain %d/16 dB%s", l->spk_starts, l->mip_request,
            spk_miplay_text(l->mip_request, words, sizeof words), SPK_IID_DAP, SPK_SG_MIP, SPK_IID_MFC, params, l->spk->mip.dap, p->mip_chunks,
            p->preg, l->spk->mip.preg_pid ? "" : " (the file names no pregain parameter: none sent)");
    } else if (!request) {
        LOG(l, MIP ": speaker start %u: MIPLAY off (request 0)", l->spk_starts);
    } else {
        LOG(l, MIP ": speaker start %u: MIPLAY off (request %d asked for: %s)", l->spk_starts, request,
            off ? off : "MIPLAY runs only inside the protection plan, which is not this start's");
    }
}

/* The monitor stops sending: a command in flight completes (it cannot be recalled), nothing more goes out. */
static void mon_stop(AudioLive *l)
{
    l->mon_stopping = 1;
    if (l->xplan.active && !l->xplan.in_flight) {l->xplan.active = 0; l->xplan.unsent = 0;}
}

static void stream_fault(AudioLive *l, int reason, uint32_t now);

/* After the live data's answer: the DSP's header checked, one line per channel. */
static void live_report(AudioLive *l, uint32_t now)
{
    SpkLive v;
    const uint8_t *slot = l->ops.dma + AUDIO_DMA_PARAM + l->spk->plan.live_slot;
    const int result = spk_live_parse(slot, SPK_LIVE_SLOT, &v);
    if (result) {
        if (!l->live_bad && result == SpkLiveInvalid)
            LOG(l, PROT " live: the answer's header is not the live data's (iid %#x param %#x size %u error %#x)", rd32(slot), rd32(slot + 4),
                rd32(slot + 8), rd32(slot + 12));
        l->live_bad = result;
        return;
    }
    l->live_data = v;
    l->live_reads++;
    if (l->cfg.spk_probe) l->live_at = now;
    for (unsigned c = 0; c < 4; ++c) {
        const uint32_t mohm = (uint32_t)((uint64_t)v.re[c] * 1000u / 4096u);
        const uint32_t pct = l->spk->prot.re25[c] ? (uint32_t)((uint64_t)v.re[c] * 1000u / l->spk->prot.re25[c]) : 0;
        LOG(l, PROT " live ch%u slot %u r0 %u.%03u ohm (%u.%u%% of Re25) f0 %u Hz q %u t %u w2 %#x w5 %#x read %u vbat %u uV", c, c,
            mohm / 1000u, mohm % 1000u, pct / 10u, pct % 10u, v.f0[c] / 256u, v.q[c], v.temp[c], v.w2[c], v.w5[c], l->live_reads, l->vbat_uv);
    }
}

/* Every SPK_MONITOR_MS while the protected stream runs: the battery voltage (when PianoPower's gauge knows it), then the live data.
 * A refused or unanswered command, or live data under another header: an FSADSP error, so the pair is undone (fallback). */
static void mon_tick(AudioLive *l, uint32_t now)
{
    if (l->xplan.active) {
        if (l->mon_stopping) {
            plan_expire(l, &l->xplan, now);
            if (!l->xplan.in_flight) {l->xplan.active = 0; l->xplan.unsent = 0;}
            return;
        }
        plan_send(l, &l->xplan, now);
        if (!plan_settled(&l->xplan)) return;
        l->xplan.active = 0;
        if (l->xplan.seq.state == ArSeqUp && !l->live_bad) {
            if (l->mon_preg) {
                l->preg_sent = l->mon.preg;
                l->preg_updates++;
                LOG(l, MIP ": pregain %d/16 dB (the master volume) to the DAP", l->preg_sent);
            }
            l->mon_preg = 0;
            return;
        }
        l->mon_preg = 0;
        l->prot_why = l->live_bad == SpkLiveEmpty ? "an empty live-data reply" :
            l->live_bad == SpkLiveInvalid ? "live data under another header" : "a monitor command refused or unanswered";
        LOG(l, PROT ": monitor: %s (%s, status %#x): FSADSP error", l->prot_why,
            l->live_bad ? "live data from SP_RX" : ar_seq_step_name(&l->xplan.seq, l->xplan.seq.failed_step), l->xplan.seq.error_status);
        l->prot_fallback = 1;
        stream_fault(l, AudioGuardDsp, now);
        return;
    }
    if (!l->prot_active || l->spk_state != LiveRunning || l->spk_ending || l->mon_stopping || l->held || l->sleeping) return;
    if (now - l->mon_at < SPK_MONITOR_MS) return;
    l->mon_at = now;
    const uint32_t uv = l->ops.battery_uv ? l->ops.battery_uv(l->ops.ctx) : 0;
    l->mon.vbat_uv = uv >= 2500000u && uv <= 5000000u ? uv : 0;
    if (l->mon.vbat_uv) {l->vbat_uv = uv; l->vbat_sends++;}
    else if (!l->vbat_noted) {
        l->vbat_noted = 1;
        LOG(l, PROT ": no battery voltage from PianoPower's gauge (read %u uV): not sent; the live data still read", uv);
    }
    spk_live_stage(l->ops.dma + AUDIO_DMA_PARAM + l->spk->plan.live_slot);
    if (l->ops.publish) l->ops.publish(l->ops.ctx);
    l->mon.live_address = spk_plan_address(&l->spk->plan, l->spk->plan.live_slot);
    l->mon.handle = l->splan.seq.handle;
    /* MIPLAY with the pregain following the volume: a changed pregain goes first */
    l->mon_preg = 0;
    if (l->mip_active && (l->mip_request & SPK_MIP_PREG_TRACKED) && l->spk->mip.preg_pid) {
        const int32_t want = mip_preg(l, l->mip_request);
        if (want != l->preg_sent) {l->mon.preg = want; l->mon.preg_pid = l->spk->mip.preg_pid; l->mon_preg = 1;}
    }
    unsigned count;
    const ArStep *steps = spk_monitor_plan(l->mon.vbat_uv != 0, l->mon_preg, &count);
    plan_init(l, &l->xplan, steps, count, &l->mon);
    l->xplan.name = "speaker-protection monitor";
    l->xplan.quiet = 1;
    plan_send(l, &l->xplan, now);
}

/* The speaker wants to play if sound came within idle_ms. */
/* duplex-age1 (private DUPLEX-R3.md): the engine thread stamps sound_at with its own clock, so it can be a millisecond AFTER the now
 * this tick read (the inbox drain between them grows with the Mic's READ_DONEs). The old unsigned now - at then wrapped to about
 * 4.29e9: a playing speaker counted as silent and faded out and back in (20 ms dips while the Mic ran). Signed age; the old test
 * stays selectable (machdep.piano_audio_age=0) as the A/B control. */
static int sound_old(const AudioLive *l, uint32_t now, uint32_t from)
{
    if (!__atomic_load_n(&l->sh->age_signed, __ATOMIC_ACQUIRE)) return now - from >= l->cfg.idle_ms;
    return (int32_t)(now - from) >= (int32_t)l->cfg.idle_ms;
}

static int spk_active(AudioLive *l, uint32_t now, int *silent)
{
    const AudioLiveShared *sh = l->sh;
    const int have = load(&sh->have_sound);
    const uint32_t at = __atomic_load_n(&sh->sound_at, __ATOMIC_ACQUIRE);
    if (have && (int32_t)(now - at) < 0) {l->dx_ahead++; l->ahead_total++;}
    *silent = !have || sound_old(l, now, at);
    return !l->sleeping && spk_playback_requested(l) && !*silent;
}

#define LATE_RECOVERY_PERIODS (AUDIO_LIVE_LATE_RECOVERY_MS * (AUDIO_RATE / 1000u) / AUDIO_PERIOD_FRAMES)

static void late_recovery_reset(AudioLive *l)
{
    l->late_clean_periods = l->late_clean_slots = 0;
    l->late_recovery_poll = 0;
}

static void late_recovery_check_playback(AudioLive *l)
{
    const int playing = l->spk_mode == SpkPlaying && l->unmuted && !l->sleeping &&
                        load(&l->sh->want_out) && spk_same_epoch(l);
    if (!playing) late_recovery_reset(l);
    if (l->cfg.level >= 9) {
        const int muted = load(&l->sh->muted) || !__atomic_load_n(&l->sh->volume_q15, __ATOMIC_ACQUIRE);
        const uint32_t interrupts = __atomic_load_n(&l->sh->playback_interrupts, __ATOMIC_ACQUIRE);
        if (muted || interrupts != l->late_recovery_interrupts) late_recovery_reset(l);
        l->late_recovery_interrupts = interrupts;
    }
}

static void spk_begin(AudioLive *l, uint32_t now)
{
    l->amp_action = AmpNoAction;
    l->amp_epoch = l->ledger_epoch;
    ar_speaker_defaults(&l->speaker);
    l->speaker.buffer_phys = l->ops.dma_phys + AUDIO_DMA_SPEAKER;
    l->speaker.buffer_bytes = AUDIO_SPK_SLOTS * AUDIO_SPK_PERIOD_BYTES;
    l->speaker.owner = l;
    l->speaker.amps_on = live_amps_on;
    l->speaker.amps_off = live_amps_off;
    dma_zero(l, AUDIO_DMA_SPEAKER, AUDIO_SPK_SLOTS * AUDIO_SPK_PERIOD_BYTES);
    l->spk_starts++;
    {
        const int requested = load(&l->sh->duplex_hold);
        LOG(l, HOLD ": speaker start %u: hold %u (requested %d, Mic %s%s): %s", l->spk_starts, l->hold_mask, requested,
            audio_live_state(l->mic_state), !path_idle(l->mic_state) && l->mic_held ? " on the hold" : "",
            l->hold_mask ? "the VA clocks are held from before this TDM clock until both paths are down; a Mic start or stop changes no PRM resource" :
            !requested ? "off: the Mic's plan requests and releases its own votes and mclk" :
            !l->cfg.mic ? "not applied: no Mic path at this level" :
            l->hold_failed ? "not applied: a hold plan failed (see above)" :
            "not applied: a Mic run started before the request holds its own votes");
    }
    l->prot_active = prot_choose(l);
    l->mip_active = 0;
    l->mip_request = 0;
    const char *mip_off = 0;
    if (l->prot_active) {
        const char *why = 0;
        uint8_t *area = l->ops.dma + AUDIO_DMA_PARAM;
        const uint32_t area_bytes = l->ops.dma_bytes >= AUDIO_DMA_PARAM + AUDIO_DMA_PARAM_BYTES ? AUDIO_DMA_PARAM_BYTES : 0;
        l->spk->plan.base = l->speaker;
        l->spk->plan.variant = (uint32_t)load(&l->sh->spk_prot) & SPK_VAR_ALL & ~1u;
        l->spk->plan.mip = &l->spk->mip;
        l->spk->plan.miplay = mip_choose(l, &mip_off);
        l->spk->plan.preg = mip_preg(l, l->spk->plan.miplay);
        int bad = spk_plan_init(&l->spk->plan, &l->spk->prot, area, area_bytes, &why);
        if (bad && l->spk->plan.miplay) {   /* MIPLAY's layout: the protection plan without it */
            l->mip_why = why;
            l->mip_failed = 1;
            l->mip_fallbacks++;
            LOG(l, MIP ": FALLBACK to the protection plan without MIPLAY: the plan cannot be laid out with it (%s)", why);
            mip_off = "a MIPLAY fallback of this boot (see above; a new request clears it)";
            l->spk->plan.miplay = 0;
            l->spk->plan.preg = 0;
            why = 0;
            bad = spk_plan_init(&l->spk->plan, &l->spk->prot, area, area_bytes, &why);
        }
        if (bad) {
            l->prot_active = 0;
            l->prot_failed = 1;
            l->prot_why = why;
            l->prot_fallbacks++;
            LOG(l, PROT ": FALLBACK to passthrough: the plan cannot be laid out (%s)", why);
        }
    }
    if (!l->prot_active && l->probe_only) {
        probe_end(l, "ended: protection unavailable");
        l->probe_only = l->probe_noamps = 0;
        return;
    }
    if (l->prot_active) {
        if (l->ops.publish) l->ops.publish(l->ops.ctx);   /* the out-of-band payloads before the first command names them */
        l->prot_starts++;
        l->mip_request = l->spk->plan.miplay;
        l->mip_active = l->mip_request != 0;
        l->mip_starts += (uint32_t)l->mip_active;
        l->preg_sent = l->spk->plan.preg;
        char variant[128];
        LOG(l, PROT ": start %u: the stock protection pair: V/I graph %#x and %#x with SP_RX %#x linked to SP_TX %#x; %u ACDB "
            "parameters (%u not sent) in %u packets, %u out of band; Re25 x4; gain cap %u", l->prot_starts, SPK_SG_VI, SPK_SG_DEV,
            SPK_IID_SP_RX, SPK_IID_SP_TX, l->spk->prot.count - l->spk->plan.skipped, l->spk->plan.skipped, l->spk->plan.chunks,
            l->spk->plan.oob_chunks, live_gain_cap(l));
        LOG(l, PROT ": variant %u: %s (round 2)", l->spk->plan.variant | 1u, spk_variant_text(l->spk->plan.variant, variant, sizeof variant));
        mip_report(l, mip_off);
        LOG(l, "live: speaker: sound from the Speaker device: the speaker-protection plan (start %u)", l->spk_starts);
        plan_start(l, &l->splan, "speaker-protection", l->spk->plan.steps, l->spk->plan.count, &l->spk->plan);
    } else {
        unsigned count;
        const ArStep *steps = ar_speaker_steps(&count);
        mip_report(l, 0);
        LOG(l, "live: speaker: sound from the Speaker device: the speaker plan (start %u)", l->spk_starts);
        plan_start(l, &l->splan, "speaker", steps, count, &l->speaker);
    }
    l->spk_state = LiveStarting;
    (void)now;
}

static void stream_begin(AudioLive *l, uint32_t now)
{
    uint64_t base = 0;
    (void)ar_dsp_address(l->speaker.buffer_phys, l->speaker.stream_id, &base);
    l->spk_mode = SpkPriming;
    l->spk_primed = 0;
    l->prime_left = AUDIO_LIVE_DEPTH;
    l->spk_ending = l->unmuted = l->dsp_error = l->stream_unsent = 0;
    l->amp_bad = 0;
    l->amp_retry = 0;
    l->stream_at = l->next_status = now;
    l->spk_reason = 0;
    l->status_poll_active = 0;
    late_recovery_reset(l);
    if (ar_pump_init(&l->pump, base, l->splan.seq.handle, l->ports->data, AUDIO_SPK_SLOTS, AUDIO_SPK_PERIOD_BYTES, AUDIO_LIVE_DEPTH,
                     AUDIO_LATE_MS)) {
        LOG(l, "live: speaker: the period pump refused its geometry");
        l->dsp_error = 1;
    }
    l->pump.token_base += (l->spk_starts - 1u) << 16;
    (void)audio_chain_init(&l->chain, 4);
    (void)audio_chain_set_ceiling(&l->chain, l->cfg.ceiling);
    l->gain_now = l->cfg.level >= 9 ? __atomic_load_n(&l->sh->volume_q15, __ATOMIC_ACQUIRE) : AUDIO_Q15_ONE;
    audio_guard_start(&l->sguard, now, 0);   /* no time limit: the device's stream */
    audio_ring_reset(&l->sh->out);
    store(&l->sh->have_pcm, 0);
    drift_reset(&l->spk_drift);
    store(&l->sh->accepting, !l->sleeping);
    l->spk_state = LiveRunning;
    l->mon_stopping = l->live_bad = 0;
    l->mon_at = now - SPK_MONITOR_MS;   /* the first battery voltage and live data at once */
    LOG(l, "live: speaker: stream up: 10 ms periods, %u in flight, the ring's target %u frames; ceiling %d, gain %u; %u silent periods "
        "first, the amplifiers muted", AUDIO_LIVE_DEPTH, AUDIO_LIVE_TARGET, l->chain.ceiling, l->amps->amp[0].gain, AUDIO_UNMUTE_PERIODS);
    if (l->prot_active)
        LOG(l, PROT ": up: SP_RX protects the four speakers; battery voltage and live data every %u ms", SPK_MONITOR_MS);
    if (l->mip_active)
        LOG(l, MIP ": up: the Dolby DAP runs in MIPLAY %#x%s", SPK_SG_MIP, (l->mip_request & SPK_MIP_PREG_TRACKED) && l->spk->mip.preg_pid ?
            "; its pregain follows the master volume (checked with the monitor)" : "");
}

/* The ring's frames for one period: the drift held near the target by single frames, a stale backlog skipped. */
static int take_period(AudioLive *l, uint32_t burst)
{
    AudioRing *r = &l->sh->out;
    uint32_t fill = audio_ring_fill(r);
    const uint32_t before = fill, skipped = l->skipped;
    /* Keep this entire burst AND the reserve, including after startup. The
     * former >2400 -> 960 trim destroyed cold-start PCM just before refill. */
    const uint32_t pending = l->prime_left > burst ? l->prime_left : burst;
    const uint32_t keep = AUDIO_LIVE_TARGET + (spk_epoch_lead(l) ? pending * AUDIO_PERIOD_FRAMES : 0u);
    const uint32_t threshold = spk_epoch_lead(l) ? (keep > AUDIO_LIVE_START_FRAMES ? keep : AUDIO_LIVE_START_FRAMES) : AUDIO_LIVE_TARGET + 3u * AUDIO_PERIOD_FRAMES;
    if (fill > threshold) {
        audio_ring_skip(r, fill - keep);
        l->skipped++;
        fill = keep;
        drift_reset(&l->spk_drift);
    }
    uint32_t want = AUDIO_PERIOD_FRAMES;
    const int slip = l->prime_left ? 0 : drift_update(&l->spk_drift, fill);
    if (l->prime_left && !--l->prime_left) drift_reset(&l->spk_drift);
    if (slip > 0 && fill > AUDIO_PERIOD_FRAMES) {
        audio_ring_skip(r, 1);   /* the device runs fast: one frame less */
        l->drops++;
    } else if (slip < 0 && fill >= AUDIO_PERIOD_FRAMES) {
        want = AUDIO_PERIOD_FRAMES - 1u;   /* the DSP runs fast: one frame repeated */
        l->repeats++;
    }
    const uint32_t got = audio_ring_read(r, l->stereo, want);
    if (want < AUDIO_PERIOD_FRAMES) {
        l->stereo[2 * want] = got ? l->stereo[2 * want - 2] : 0;
        l->stereo[2 * want + 1] = got ? l->stereo[2 * want - 1] : 0;
    }
    if (got < want) l->underruns++;
    if (got < want || skipped != l->skipped || slip) ledger(l, AlRefill, before, audio_ring_fill(r), want, got, slip);
    return got == want;
}

static void fill_period(AudioLive *l, uint32_t slot, uint32_t burst)
{
    const int listening = l->spk_primed && spk_same_epoch(l) && (l->spk_mode == SpkPlaying || l->spk_mode == SpkFading || l->spk_mode == SpkMuting);
    int full = 0;
    if (listening) {
        full = take_period(l, burst);
    } else {
        for (uint32_t i = 0; i < 2u * AUDIO_PERIOD_FRAMES; ++i) l->stereo[i] = 0;
        const uint32_t fill = audio_ring_fill(&l->sh->out);
        const uint32_t keep = spk_prefill(l);
        if (fill > keep) audio_ring_skip(&l->sh->out, fill - keep);
    }
    /* the master volume (level 9), ramped */
    const int32_t target = l->cfg.level >= 9 ? __atomic_load_n(&l->sh->volume_q15, __ATOMIC_ACQUIRE) : AUDIO_Q15_ONE;
    if (l->gain_now < target) l->gain_now = target - l->gain_now > AUDIO_VOLUME_STEP ? l->gain_now + AUDIO_VOLUME_STEP : target;
    else if (l->gain_now > target) l->gain_now = l->gain_now - target > AUDIO_VOLUME_STEP ? l->gain_now - AUDIO_VOLUME_STEP : target;
    /* full scale lands on the ceiling (no clipping at the cap; the clamp stays as the last guard) */
    (void)audio_chain_set_gain(&l->chain, (int32_t)((int64_t)l->gain_now * l->chain.ceiling / AUDIO_Q15_ONE));
    audio_stereo_to_quad(l->stereo, l->quad, AUDIO_PERIOD_FRAMES);
    audio_chain_run(&l->chain, l->quad, AUDIO_PERIOD_FRAMES);
    volatile uint64_t *d = (volatile uint64_t *)(void *)(l->ops.dma + AUDIO_DMA_SPEAKER + slot * AUDIO_SPK_PERIOD_BYTES);
    int sound = 0;
    for (uint32_t i = 0; i < AUDIO_PERIOD_FRAMES; ++i) {
        const int16_t *f = l->quad + 4u * i;
        for (unsigned c = 0; c < 4; ++c) {
            const int32_t v = f[c] < 0 ? -(int32_t)f[c] : f[c];
            if (v > l->peak) l->peak = v;
            sound |= v != 0;
        }
        d[i] = (uint64_t)(uint16_t)f[0] | (uint64_t)(uint16_t)f[1] << 16 | (uint64_t)(uint16_t)f[2] << 32 | (uint64_t)(uint16_t)f[3] << 48;
    }
    if (l->ops.publish) l->ops.publish(l->ops.ctx);
    l->periods++;
    if (sound) l->sound_periods++;
    if (l->late_stops && !l->prot_active && l->spk_mode == SpkPlaying) {
        /* A successful WRITE_DONE can cover silence or zero-padding. Require
         * real source PCM as well as nonzero output after gain and filtering. */
        int source_sound = 0;
        if (full && target && sound)
            for (uint32_t i = 0; i < 2u * AUDIO_PERIOD_FRAMES && !source_sound; ++i) source_sound = l->stereo[i] != 0;
        if (source_sound) l->late_clean_slots |= 1u << slot;
        else late_recovery_reset(l);
    }
}

static void late_recovery_complete_poll(AudioLive *l)
{
    /* The owner drains DONEs between status slices. Recheck output controls
     * after the final bus read, and leave any newly overdue write to the guard. */
    late_recovery_check_playback(l);
    if (!l->late_recovery_poll) return;
    for (uint32_t i = 0; i < l->pump.slots; ++i)
        if (l->pump.busy[i] && l->monitor_end - l->pump.sent_ms[i] > l->pump.late_ms) return;

    LOG(l, "live: speaker: cleared %u late stops after %u ms of clean playback", l->late_stops, AUDIO_LIVE_LATE_RECOVERY_MS);
    l->late_stops = 0;
    late_recovery_reset(l);
}

static void status_sample(AudioLive *l)
{
    ++l->status_slices;
    l->monitor_start = l->ops.clock_ms ? l->ops.clock_ms(l->ops.ctx) : l->now;
    l->monitor_field = l->status_poll.next;
    const int complete = audio_amps_poll(l->amps, &l->status_poll);
    l->monitor_end = l->ops.clock_ms ? l->ops.clock_ms(l->ops.ctx) : l->now;
    if (complete == AUDIO_AMPS_POLL_BUS) {
        const unsigned slot = l->status_poll.bus_slot, field = l->status_poll.bus_field;
        if (!l->amp_retry) {
            /* Transport only (no STATUS was read): BitI2c::run recovers the lines before the next START and ends every
             * transaction with a STOP, so the next tick reads the same field again. A flagged STATUS never comes here. */
            l->amp_retry = 1;
            l->amp_retry_slot = slot;
            l->amp_retry_field = field;
            ++l->amp_retries;
            LOG(l, "live: amp: status read failed on the bus slot %u field %u: retrying once on the next tick (retry %u this boot)",
                slot, field, l->amp_retries);
            return;
        }
        l->amp_retry = 0;
        l->status_poll.failed |= 1u << slot;
        LOG(l, "live: amp: status read failed again slot %u field %u (after slot %u field %u): no more retries",
            slot, field, l->amp_retry_slot, l->amp_retry_field);
    }
    if (complete < 0) {
        l->amp_bad |= l->status_poll.failed;
        LOG(l, "live: amp: a status read failed (slots %#x)", l->status_poll.failed);
        return;
    }
    if (l->amp_retry) {
        l->amp_retry = 0;
        ++l->amp_retries_ok;
        LOG(l, "live: amp: status read retried ok slot %u field %u (%u of %u retries ok this boot)", l->amp_retry_slot,
            l->amp_retry_field, l->amp_retries_ok, l->amp_retries);
    }
    if (!complete) return;
    l->status_poll_active = 0;
    ++l->status_polls;
    const unsigned bad = audio_amps_check(l->amps);
    if (!bad && !l->amp_bad && !l->dsp_error && l->late_recovery_poll) late_recovery_complete_poll(l);
    if (!bad && l->gain_witness && l->gain_reports < 8) {
        ++l->gain_reports;
        l->gain_witness = 0;
        for (unsigned i = 0; i < AUDIO_AMPS; ++i) {
            const Fs19xxStatus *st = &l->amps->status[i];
            LOG(l, "aud-gain231-v1: active snapshot %u slot %u requested %u gain %u VOLCTRL 0x%04x STATUS 0x%04x DIGSTAT 0x%04x DACCTRL 0x%04x bus-errors %u",
                l->gain_reports, i, l->cfg.gain, st->volctrl >> 8, st->volctrl, st->status, st->digstat, st->dacctrl, l->amps->amp[i].bus_errors);
        }
    }
    if (bad) {
        l->amp_bad |= bad;
        for (unsigned i = 0; i < AUDIO_AMPS; ++i) {
            if (!(bad >> i & 1u)) continue;
            char names[80];
            const Fs19xxStatus *st = &l->amps->status[i];
            fs19xx_status_names(st->status & FS19XX_STATUS_BITS, names, sizeof names);
            LOG(l, "live: amp %s: STATUS 0x%04x (%s) PWRCTRL 0x%04x DIGSTAT 0x%04x VOLCTRL 0x%04x: flagged by the group check", audio_amp_name(i),
                st->status, names[0] ? names : "none", st->pwrctrl, st->digstat, st->volctrl);
        }
    }
}

/* A fault while the stream runs: the amplifiers down at once, the buffer zeroed, the plan undone. */
static void stream_fault(AudioLive *l, int reason, uint32_t now)
{
    store(&l->sh->accepting, 0);
    mon_stop(l);
    /* on the protection pair, a refused or late period is the graph's error too: undone, then the passthrough graph */
    if (l->prot_active && (reason == AudioGuardDsp || reason == AudioGuardLate)) {
        if (!l->prot_fallback) l->prot_why = reason == AudioGuardDsp ? "a refused period or command" : "a late period";
        l->prot_fallback = 1;
    }
    const int stepped = amps_stepped(l);
    const unsigned bad = stepped ? 0 : audio_amps_off(l->amps);
    if (stepped) (void)live_amps_off(l);
    /* The stepped shutdown mutes the group before clearing queued PCM. */
    if (l->amp_transition.phase == AudioAmpsStopMute) l->amp_fault_zero = 1;
    else dma_zero(l, AUDIO_DMA_SPEAKER, AUDIO_SPK_SLOTS * AUDIO_SPK_PERIOD_BYTES);
    audio_guard_trip(&l->sguard, reason);
    l->spk_reason = reason;
    l->unmuted = 0;
    LOG(l, "live: speaker: STOPPED: %s after %u ms (%u periods sent, %u returned, %u late, %u errors, last status %#x); "
        "%s%s; undoing the plan", audio_guard_reason(reason), now - l->stream_at, l->pump.sent, l->pump.returned, l->pump.late,
        l->pump.errors, l->pump.last_status, stepped ? "amplifier shutdown requested" : "the amplifiers muted and powered down at once",
        bad ? " (a bus error on some)" : "");
    ar_seq_abort(&l->splan.seq, ArSeqErrAbort, 0);
    l->spk_state = LiveStopping;
}

/* duplex-obs1: one line per window, then a new window */
static void dx_report(AudioLive *l, uint32_t now, const char *why)
{
    if (l->dx_ticks)
        LOG(l, "duplex-obs1: %s: %u ms, %u refill ticks (%u with the Mic up), DSP queue depth min %u, %u ticks at 0, %u at <= 1, "
            "largest gap between WRITE sends %u ms, %u queue-full; duplex-age1 %s: sound stamped ahead %u, fades %u (%u as silent)", why,
            now - l->dx_last_log, l->dx_ticks, l->dx_mic_ticks, l->dx_depth_min, l->dx_starved, l->dx_low, l->dx_gap_max,
            l->queue_full - l->dx_qfull_base, __atomic_load_n(&l->sh->age_signed, __ATOMIC_ACQUIRE) ? "signed" : "OLD unsigned",
            l->dx_ahead, l->dx_fades, l->dx_fades_silent);
    l->dx_ticks = l->dx_starved = l->dx_low = l->dx_gap_max = l->dx_mic_ticks = 0;
    l->dx_ahead = l->dx_fades = l->dx_fades_silent = 0;
    l->dx_depth_min = AUDIO_LIVE_DEPTH;
    l->dx_qfull_base = l->queue_full;
    l->dx_last_log = now;
}

static void stream_end(AudioLive *l, uint32_t now)
{
    dx_report(l, now, "speaker down");
    store(&l->sh->accepting, 0);
    mon_stop(l);
    LOG(l, "live: speaker: no sound for %u ms: down after %u ms (%u periods, %u with sound, %u underruns, %u skips, %u frames dropped, %u "
        "repeated; peak %d of ceiling %d): the plan undone, the amplifiers first", l->cfg.idle_ms, now - l->stream_at, l->pump.sent,
        l->sound_periods, l->underruns, l->skipped, l->drops, l->repeats, l->peak, l->chain.ceiling);
    ar_seq_stop(&l->splan.seq);
    l->spk_state = LiveStopping;
}

static void spk_stream_tick(AudioLive *l, uint32_t now)
{
    const int late = ar_pump_check(&l->pump, now);
    int r = audio_guard_check(&l->sguard, now, l->dsp_error, late, l->amp_bad);
    if (!r && l->held) r = AudioGuardQuiet;
    if (r && l->sleeping) {
        l->sleep_failed = 1;
        if (!amps_stepped(l)) (void)audio_amps_off(l->amps);
        return;
    }
    if (r) {stream_fault(l, r, now); return;}
    int silent = 0;
    const int active = spk_active(l, now, &silent);
    switch (l->spk_mode) {
    case SpkPriming:
        if (l->pump.returned < AUDIO_UNMUTE_PERIODS) break;
        if (!active) {
            l->spk_mode = SpkQuiet;
            l->quiet_at = now;
            l->hold_from_sound = silent;
            break;
        }
        /* fallthrough: unmute */
    case SpkQuiet:
        if (l->spk_mode == SpkQuiet && !active) {
            /* PCM can resume during a silence-triggered fade. Muted PCM
             * cannot extend the quiet hold or keep the speaker clock on. */
            const int follow_sound = l->hold_from_sound && spk_playback_requested(l) && load(&l->sh->have_sound);
            const uint32_t from = follow_sound ? __atomic_load_n(&l->sh->sound_at, __ATOMIC_ACQUIRE) : l->quiet_at;
            if (l->sleeping || (!probe_on(l, now) && (l->probe_only || sound_old(l, now, from) ||
                                                     (!load(&l->sh->want_out) && !load(&l->sh->have_sound)))))
                l->spk_ending = 1;
            break;
        }
        if (l->probing) probe_end(l, "ended: real sound took over");
        if (l->probe_noamps) {
            if (!l->spk_ending) LOG(l, PROBE ": sound during the amplifier-less probe: this start ends, the path comes back with the amplifiers");
            l->spk_ending = 1;
            break;
        }
        l->probe_only = 0;
        l->spk_ending = 0;
        /* Silent DONE proves only the transport. Both cold and warm starts
         * need this epoch's accepted PCM and the worst four-slot burst budget. */
        if (!spk_has_prefill(l)) break;
        const uint32_t primed_fill = audio_ring_fill(&l->sh->out);
        /* Still quiet: retain the same bounded prefill as silent refills do.
         * Unmute may admit more PCM; take_period preserves the first burst. */
        if (primed_fill > spk_prefill(l)) audio_ring_skip(&l->sh->out, primed_fill - spk_prefill(l));
        const int stepped = amps_stepped(l);
        if (stepped ? audio_amps_try_unmute(l->amps) : audio_amps_unmute(l->amps)) {
            LOG(l, "live: speaker: unmuting failed: %s",
                stepped ? "powering down the amplifiers" : "the amplifiers muted and powered down");
            stream_fault(l, AudioGuardAmplifier, now);
            return;
        }
        /* StartIO/StopIO may race the synchronous bus writes. No PCM has
         * been submitted here yet: a cancelled arm returns safely to quiet. */
        if (!spk_same_epoch(l) || !spk_active(l, now, &silent)) {
            if (audio_amps_mute(l->amps)) {stream_fault(l, AudioGuardAmplifier, now); return;}
            l->spk_mode = SpkQuiet;
            l->spk_primed = l->unmuted = 0;
            l->quiet_at = now;
            break;
        }
        audio_chain_restart(&l->chain);
        l->unmuted = 1;
        l->gain_witness = 1;
        l->status_poll_active = 0;   /* discard a snapshot taken before this unmute */
        l->next_status = now + AUDIO_STATUS_MS;
        drift_reset(&l->spk_drift);
        l->spk_primed = 1;
        l->prime_left = spk_epoch_lead(l) ? AUDIO_LIVE_DEPTH : 0;
        l->spk_mode = SpkPlaying;
        ledger(l, AlPrime, primed_fill, audio_ring_fill(&l->sh->out), 0, 0, 0);
        LOG(l, "speaker-prime1:epoch-pcm:burst-reserve epoch %u fill %u budget %u burst %u reserve %u",
            l->ledger_epoch, primed_fill, spk_prefill(l), AUDIO_LIVE_DEPTH - l->pump.in_flight, AUDIO_LIVE_TARGET);
        LOG(l, "live: speaker: %u periods returned: the amplifiers unmuted, the sound fades in", l->pump.returned);
        break;
    case SpkPlaying:
        if (active && l->spk_primed && spk_same_epoch(l)) break;
        l->dx_fades++;
        l->dx_fades_silent += silent != 0;
        l->fades_silent_total += silent != 0;
        audio_chain_fade(&l->chain, -1);
        l->spk_mode = SpkFading;
        l->hold_from_sound = silent;
        break;
    case SpkFading:
        if (active && l->spk_primed && spk_same_epoch(l)) {audio_chain_fade(&l->chain, +1); l->spk_mode = SpkPlaying; break;}
        if (!audio_chain_silent(&l->chain)) break;
        l->mute_after = l->pump.sent;   /* the fade's last periods are still queued at the DSP: muted once they played */
        l->spk_mode = SpkMuting;
        break;
    case SpkMuting:
        if (active && l->spk_primed && spk_same_epoch(l)) {audio_chain_restart(&l->chain); l->spk_mode = SpkPlaying; break;}
        if (l->pump.returned < l->mute_after) break;
        if (audio_amps_mute(l->amps)) {stream_fault(l, AudioGuardAmplifier, now); return;}
        l->unmuted = 0;
        l->spk_primed = 0;
        l->status_poll_active = 0;
        l->spk_mode = SpkQuiet;
        l->quiet_at = now;
        LOG(l, "live: speaker: %s: faded to silence, the amplifiers muted; down after %u ms more without sound", silent ? "silence" :
            !load(&l->sh->want_out) ? "the device stopped" : "muted", l->cfg.idle_ms);
        break;
    }
    if (l->late_stops && !l->prot_active) late_recovery_check_playback(l);
    if (l->stream_unsent) {
        if (l->ops.send(l->ops.ctx, l->spkt, l->stream_len)) {l->queue_full++; return;}
        l->stream_unsent = 0;
        l->sends++;
    }
    if (l->spk_primed && l->unmuted) {   /* duplex-obs1: the DSP's queue as this refill finds it */
        const uint32_t depth = (uint32_t)l->pump.in_flight;
        if (!l->dx_ticks && !l->dx_last_log) l->dx_last_log = now;
        if (!l->dx_ticks || depth < l->dx_depth_min) l->dx_depth_min = depth;
        l->dx_ticks++;
        l->dx_mic_ticks += l->mic_state == LiveRunning;
        l->dx_starved += depth == 0;
        l->dx_low += depth <= 1;
    }
    uint32_t burst = AUDIO_LIVE_DEPTH - l->pump.in_flight;
    const uint32_t lead_before = audio_ring_fill(&l->sh->out), prime_before = l->prime_left;
    const uint32_t sent_before = l->pump.sent;
    while (!l->spk_ending) {
        const int slot = ar_pump_free_slot(&l->pump);
        if (slot < 0) break;
        fill_period(l, (uint32_t)slot, burst);
        if (burst) --burst;
        l->stream_len = ar_pump_write(&l->pump, l->spkt, sizeof l->spkt, now);
        if (!l->stream_len) {l->dsp_error = 1; break;}
        if (l->ops.send(l->ops.ctx, l->spkt, l->stream_len)) {l->stream_unsent = 1; l->queue_full++; break;}
        l->sends++;
    }
    if (l->spk_primed && prime_before && l->pump.sent != sent_before)
        ledger(l, AlLead, lead_before, audio_ring_fill(&l->sh->out), 0, 0, 0);
    if (l->pump.sent != sent_before) {   /* duplex-obs1: the cadence of WRITE sends */
        if (l->dx_last_send && l->unmuted && now - l->dx_last_send > l->dx_gap_max) l->dx_gap_max = now - l->dx_last_send;
        l->dx_last_send = now;
    }
    if (l->dx_ticks && now - l->dx_last_log >= 2000u) dx_report(l, now, l->mic_state == LiveRunning ? "window, Mic up" : "window");
    if (l->spk_ending && !l->stream_unsent && !l->pump.in_flight) stream_end(l, now);
    /* Refill first. Twenty-four synchronous I2C reads here used to block the
     * four-period queue, then trim its recovered FIFO backlog to two periods.
     * Yield to completion handling between EVERY register, keeping the group
     * snapshot private until all reads succeed. No second bus/DSP owner. */
    if (l->spk_state == LiveRunning && !l->spk_ending && !l->stream_unsent && !l->probe_noamps) {
        unsigned requested = __atomic_load_n(&l->sh->amp_gain_requested, __ATOMIC_ACQUIRE);
        if (requested > live_gain_cap(l)) requested = live_gain_cap(l);
        if (!l->gain_changing && requested != l->cfg.gain) {
            l->gain_target = requested;
            l->gain_slot = 0;
            l->gain_changing = 1;
            l->status_poll_active = 0;   /* never publish a mixed-gain snapshot */
        }
        if (l->gain_changing) {
            const int gain_error = amps_stepped(l) ? audio_amps_try_gain_slot(l->amps, l->gain_slot, l->gain_target, live_gain_cap(l)) :
                                                     audio_amps_gain_slot(l->amps, l->gain_slot, l->gain_target, live_gain_cap(l));
            if (gain_error) {
                stream_fault(l, AudioGuardAmplifier, now);
                return;
            }
            if (++l->gain_slot == AUDIO_AMPS) {
                l->cfg.gain = l->gain_target;
                l->gain_changing = 0;
                l->gain_witness = 1;
                l->next_status = now;
                LOG(l, "aud-gain231-v1: applied gain %u cap %u (four slots; refill first)", l->cfg.gain, live_gain_cap(l));
            }
            return;   /* yield to DSP completion handling after each I2C write */
        }
        if (!l->unmuted) return;
        if (!l->status_poll_active && (int32_t)(now - l->next_status) >= 0) {
            zero(&l->status_poll, sizeof l->status_poll);
            l->status_poll_active = 1;
            l->late_recovery_poll = l->late_clean_periods == LATE_RECOVERY_PERIODS;
            l->next_status = now + l->cfg.status_ms;
        }
        if (l->status_poll_active) {
            status_sample(l);
            if (l->amp_bad) stream_fault(l, AudioGuardAmplifier, now);
        }
    }
}

static void probe_tick(AudioLive *l, uint32_t now)
{
    uint32_t r = __atomic_load_n(&l->sh->spk_probe, __ATOMIC_ACQUIRE);
    if (r && r < PROBE_CLOSED &&
        __atomic_compare_exchange_n(&l->sh->spk_probe, &r, PROBE_RESERVED, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        l->probe_requests++;
        const char *no = !l->cfg.spk_probe ? "refused: not enabled (piano-audio-spk-probe=1)" :
            l->cfg.level < 9 ? "refused: below level 9" : l->sleeping ? "refused: the system sleeps" :
            !(load(&l->sh->spk_prot) & 1) ? "refused: protection not asked for" :
            !l->prot_ready ? "refused: protection not ready" : l->prot_failed ? "refused: a protection fallback of this boot" :
            l->spk_state == LiveOff || l->aborting ? "refused: the speaker path is off" :
            l->spk_state != LiveDown ? "refused: the speaker path is busy" : 0;
        if (no) {
            l->probe_refused++;
            l->probe_why = no;
            LOG(l, PROBE ": request %u %s", r, no);
        } else {
            const uint32_t secs = r > AUDIO_SPK_PROBE_AMPS ? r - AUDIO_SPK_PROBE_AMPS : r;
            l->probing = 1;
            l->probe_amps = r > AUDIO_SPK_PROBE_AMPS;
            l->probe_until = now + secs * 1000u;
            l->probe_runs++;
            l->probe_up = 0;
            l->probe_reads_from = l->live_reads;
            l->probe_why = "running";
            LOG(l, PROBE ": probe %u: the protection pair for %u s without sound, amplifiers %s (speaker %s)", l->probe_runs, secs,
                l->probe_amps ? "powered up and held MUTED" : "left powered down", audio_live_state(l->spk_state));
        }
    }
    if (l->probing && (l->prot_failed || l->spk_state == LiveOff)) probe_end(l, "ended: protection unavailable");
    else if (l->probing && !probe_on(l, now)) probe_end(l, 0);
}

static void spk_tick(AudioLive *l, uint32_t now)
{
    probe_tick(l, now);
    switch (l->spk_state) {
    case LiveDown: {
        /* held, muted, zero volume or no device: the sound flag stays set, so play() wakes nobody until it is taken (the control, the device's
         * start and the end of quiet come with their own wake or the next tick) */
        /* spk-probe1: an unexpired probe opens the gate without sound, a running device or an unmuted master */
        const int probe = probe_on(l, now);
        if (l->sleeping || l->held || l->aborting) return;
        const int playback = spk_playback_requested(l);
        if (!probe && !playback) return;
        int silent = 0;
        int active = playback && spk_active(l, now, &silent);
        if (!active && playback && __atomic_exchange_n(&l->sh->sound, 0, __ATOMIC_ACQ_REL)) {
            /* A wake can remain pending through a long mute. Check the PCM
             * timestamp again after taking it, including a racing producer. */
            active = spk_active(l, now, &silent) || !load(&l->sh->age_signed);
        }
        if (!active && !probe) return;
        if (!hold_gate(l, "speaker")) return;   /* duplex-hold1: the held clocks first (the sound flag stays for the next tick) */
        if (playback) store(&l->sh->sound, 0);
        if (probe && active) probe_end(l, "ended: real sound took over");
        l->probe_only = probe && !active;
        l->probe_noamps = l->probe_only && !l->probe_amps;
        spk_begin(l, now);
        break;
    }
    case LiveRunning:
        spk_stream_tick(l, now);
        break;
    default:
        break;
    }
    mon_tick(l, now);
    plan_send(l, &l->splan, now);
    if (!plan_settled(&l->splan)) return;
    const int up = l->splan.seq.state == ArSeqUp;
    const int down = (l->splan.seq.state == ArSeqDown || l->splan.seq.state == ArSeqFailed) && !l->splan.seq.undo_errors && !l->splan.seq.mapping_uncertain;
    if (l->spk_state == LiveStarting) {
        if (up) {
            if (spk_start_cancelled(l)) {cancel_spk_start(l); return;}
            if (l->probing && l->prot_active) l->probe_up = 1;
            stream_begin(l, now);
            return;
        }
        /* the protection pair refused (or left unanswered) a DSP step, and everything it did is undone: the passthrough graph next */
        if (l->prot_active && l->mip_active && l->splan.seq.error != ArSeqErrLocal && down) {
            l->mip_why = "a step of the protection plan with MIPLAY failed";
            LOG(l, MIP ": FALLBACK to the protection plan without MIPLAY: %s refused or unanswered (status %#x); everything it did is "
                "undone; the speaker comes back on the protection plan", ar_seq_step_name(&l->splan.seq, l->splan.seq.failed_step),
                l->splan.seq.error_status);
            l->mip_active = 0;
            l->mip_failed = 1;
            l->mip_fallbacks++;
            l->prot_active = 0;
            l->splan.active = 0;
            l->spk_state = LiveDown;
            return;
        }
        if (l->prot_active && l->splan.seq.error != ArSeqErrLocal && down) {
            l->prot_why = "a step of the protection plan failed";
            LOG(l, PROT ": FALLBACK to passthrough: %s refused or unanswered (status %#x); everything it did is undone; the speaker "
                "comes back on the passthrough graph", ar_seq_step_name(&l->splan.seq, l->splan.seq.failed_step), l->splan.seq.error_status);
            l->prot_active = 0;
            l->prot_failed = 1;
            l->prot_fallbacks++;
            l->splan.active = 0;
            l->spk_state = LiveDown;
            return;
        }
        LOG(l, "live: speaker: the plan failed at %s (status %#x): the speaker path is OFF for this boot",
            ar_seq_step_name(&l->splan.seq, l->splan.seq.failed_step), l->splan.seq.error_status);
        l->splan.active = 0;
        l->prot_active = 0;
        l->mip_active = 0;
        l->probe_only = l->probe_noamps = 0;
        l->spk_state = LiveOff;
        live_amps_hold(l);
        return;
    }
    if (l->spk_state == LiveStopping) {
        l->splan.active = 0;
        l->spk_stops++;
        const int reason = l->spk_reason;
        const int fallback = l->prot_fallback;
        const int mip = l->mip_active;
        l->prot_fallback = 0;
        l->prot_active = 0;   /* this start is over */
        l->mip_active = 0;
        l->probe_only = l->probe_noamps = 0;  /* its undo (amplifiers off first) has run */
        if (!down) {
            LOG(l, "live: speaker: undoing the plan failed (%u undo errors): the speaker path is OFF for this boot", l->splan.seq.undo_errors);
            l->spk_state = LiveOff;
        } else if (fallback && mip) {
            l->mip_why = l->prot_why ? l->prot_why : "an error";
            l->prot_why = 0;
            LOG(l, MIP ": FALLBACK to the protection plan without MIPLAY: %s on the protection pair with MIPLAY; all of it is undone; the "
                "speaker comes back on the protection plan", l->mip_why);
            l->mip_failed = 1;
            l->mip_fallbacks++;
            l->spk_state = LiveDown;
            store(&l->sh->sound, 0);
        } else if (fallback) {
            LOG(l, PROT ": FALLBACK to passthrough: %s on the protection pair; the pair is undone; the speaker comes back on the "
                "passthrough graph", l->prot_why ? l->prot_why : "an FSADSP error");
            l->prot_failed = 1;
            l->prot_fallbacks++;
            l->spk_state = LiveDown;
            store(&l->sh->sound, 0);
        } else if (reason == AudioGuardLate && ++l->late_stops >= AUDIO_LIVE_LATE_STOPS) {
            LOG(l, "live: speaker: %u late stops: the speaker path is OFF for this boot", l->late_stops);
            l->spk_state = LiveOff;
        } else if (reason && reason != AudioGuardLate && reason != AudioGuardQuiet) {
            LOG(l, "live: speaker: stopped by %s: the speaker path is OFF for this boot", audio_guard_reason(reason));
            l->spk_state = LiveOff;
        } else {
            LOG(l, "live: speaker: down%s", reason ? " (it comes back with the next sound)" : "");
            l->spk_state = LiveDown;
            store(&l->sh->sound, 0);
        }
        if (l->spk_state == LiveOff) live_amps_hold(l);
    }
}

/* ------------------------------------------------------------------------------------------------ the mic path (level 10) */
static void mic_route_applied(AudioLive *l, unsigned setting, uint32_t generation)
{
    l->mic_route = (int)(setting & 7u) - 1;
    l->mic_route_generation = generation;
    if (l->cfg.mic_route_apply) l->cfg.mic_route_apply(l->mic_route, generation);
    LOG(l, "mic-route1: apply request %d applied %d gen %u diag %u mono %s",
        l->mic_route, l->mic_route, generation, !!(setting & MicDiag), audio_mic_mono_name(l->mic_route));
}

static void mic_apply_pending(AudioLive *l)
{
    uint64_t old = mic_control(l->sh);
    while (mic_stopped(old)) {
        const unsigned requested = old & MicSetting;
        if (requested == ((old >> MicAppliedShift) & MicSetting)) return;
        const uint32_t generation = (uint32_t)(old >> MicGenerationShift) + 1;
        const uint64_t next = ((uint32_t)old & ~((uint32_t)MicSetting << MicAppliedShift)) |
                              (requested << MicAppliedShift) | ((uint64_t)generation << MicGenerationShift);
        if (mic_control_update(l->sh, &old, next)) {
            mic_route_applied(l, requested, generation);
            return;
        }
    }
}

static void mic_window_end(AudioLive *l, const char *event, uint32_t now)
{
    AudioMicWindow *w = l->mic_recording;
    if (!w) return;
    w->end_ms = now;
    l->mic_recording = 0;
    uint64_t old = mic_control(l->sh);
    uint64_t next;
    do {
        next = (old & ~(uint64_t)MicWindowArmed) | (w->frames ? MicWindowReady : 0);
    } while (!mic_control_update(l->sh, &old, next));
    LOG(l, "mic-route1: window %s gen %u run %u route %d start-ms %u end-ms %u frames %u periods %u",
        event, w->generation, w->run, w->route, w->start_ms, now, w->frames, w->periods);
}

static int live_va_on(void *owner)
{
    AudioLive *l = owner;
    const int r = l->ops.va_mic ? l->ops.va_mic(l->ops.ctx, 1) : -1;
    LOG(l, "live: mic: the VA macro's DMIC path %s gen %u", r ? "FAILED" : "on", l->mic_route_generation);
    if (!r) l->va_on = 1;
    return r;
}

static int live_va_off(void *owner)
{
    AudioLive *l = owner;
    if (!l->va_on) return 0;
    const int r = l->ops.va_mic ? l->ops.va_mic(l->ops.ctx, 0) : 0;
    l->va_on = 0;
    LOG(l, "live: mic: the VA macro's DMIC path off gen %u result %d", l->mic_route_generation, r);
    return r;
}

static void mic_begin(AudioLive *l)
{
    const uint64_t control = __atomic_fetch_and(&l->sh->mic_control, ~(uint64_t)MicGraphReleased, __ATOMIC_ACQ_REL);
    if (control & MicWindowArmed) {
        AudioMicWindow *w = __atomic_load_n(&l->mic_window, __ATOMIC_ACQUIRE);
        w->magic = AUDIO_MIC_DIAG_MAGIC;
        w->generation = l->mic_route_generation;
        w->run = l->mic_starts + 1;
        w->route = l->mic_route;
        w->start_ms = w->end_ms = w->periods = w->frames = 0;
        l->mic_recording = w;
        if (control & MicWindowStop) mic_window_end(l, "input-stop", l->now);
    }
    l->mic_reason = 0;
    zero(l->mic_pcm, sizeof l->mic_pcm);
    l->mic_frames = l->mic_settle = l->mic_full_frames = l->mic_tail_frames = 0;
    l->mic_first_read = l->mic_first_pcm = 0;
    l->mic_drop_base = l->mic_drops; l->mic_repeat_base = l->mic_repeats; l->mic_full_base = l->mic_full;
    l->mic_underrun_base = l->sh->in.underruns; l->mic_overrun_base = l->sh->in.overruns;
    /* mic-quad1: the geometry follows the flag at the Mic start (the capture is down; the devices' engine re-anchors at
     * its next run). On: the quad plan (four channels, 3840-byte periods, the TX macro's RXTX TX0), the ring four wide.
     * Off: ar_mic_defaults exactly, today's VA path byte for byte. */
    const int quad = __atomic_load_n(&l->sh->mic_quad, __ATOMIC_ACQUIRE) != 0;
    const uint32_t period_bytes = quad ? AUDIO_MIC_PERIOD_BYTES_QUAD : AUDIO_MIC_PERIOD_BYTES;
    if (l->sh->in.channels != (quad ? 4u : 2u)) {
        (void)audio_ring_init(&l->sh->in, l->sh->in.data, AUDIO_LIVE_MIC_RING, quad ? 4u : 2u);
        LOG(l, "mic-quad1: the Mic ring now carries %u channels per frame (start %u)", quad ? 4u : 2u, l->mic_starts + 1);
    }
    if (quad) ar_mic_defaults_quad(&l->micplan);
    else ar_mic_defaults(&l->micplan);
    l->micplan.buffer_phys = l->ops.dma_phys + AUDIO_DMA_MIC;
    l->micplan.buffer_bytes = AUDIO_MIC_SLOTS * period_bytes;
    l->micplan.owner = l;
    l->micplan.va_on = live_va_on;
    l->micplan.va_off = live_va_off;
    dma_zero(l, AUDIO_DMA_MIC, AUDIO_MIC_SLOTS * period_bytes);
    unsigned count;
    /* duplex-hold1: on a held prefix (hold_gate let this start through only with the hold up) the plan skips those steps */
    l->mic_held = l->hold_mask && l->hplan.seq.state == ArSeqUp ? l->hold_mask : 0;
    const ArStep *steps = l->mic_held ? ar_mic_live_steps_held(l->mic_held, &count) : ar_mic_live_steps(&count);
    void *ctx = &l->micplan;
    const char *plan_name = quad ? "microphone (quad, TX macro)" : "microphone";
    /* mic-ns1: the device-pp chain when asked for, its file is valid and no fallback of this boot stands; a new
     * machdep.piano_audio_mic_ns request (mic_ns_gen) clears one. Quad starts keep the passthrough: the Endfire
     * device-pp is a two-channel model (its MFC builder refuses four channels). */
    l->ns_active = l->ns_running = 0;
    const uint32_t ns_gen = __atomic_load_n(&l->sh->mic_ns_gen, __ATOMIC_ACQUIRE);
    if (ns_gen != l->ns_gen) {l->ns_gen = ns_gen; l->ns_failed = 0;}
    if (load(&l->sh->mic_ns) == 1 && l->ns_ready && !l->ns_failed && l->nst && !quad) {
        MicNsPlan *np = &l->nst->nsplan;
        np->mic = l->micplan;
        np->dma_phys = l->micplan.buffer_phys - AUDIO_DMA_MIC;
        np->dma_bytes = AUDIO_DMA_BYTES;
        np->ns = &l->nst->ns;
        /* mic-ns1's own staging area (AUDIO_DMA_MIC_NS_PARAM), never the speaker protection's (AUDIO_DMA_PARAM): both stage before
         * their first command names the payload, and a simultaneous speaker + Mic start must not overwrite the other's */
        uint8_t *area = l->ops.dma + AUDIO_DMA_MIC_NS_PARAM;
        const uint32_t area_bytes = l->ops.dma_bytes >= AUDIO_DMA_MIC_NS_PARAM + AUDIO_DMA_MIC_NS_PARAM_BYTES ? AUDIO_DMA_MIC_NS_PARAM_BYTES : 0;
        const char *why = 0;
        if (!ar_mic_ns_plan_init(np, area, area_bytes, &why)) {
            l->ns_active = l->ns_running = 1;
            l->ns_starts++;
            steps = np->steps;
            count = np->step_count;
            if (l->mic_held) steps = ar_mic_ns_steps_held(np, l->mic_held, &count);
            ctx = np;
            plan_name = "microphone (Endfire device-pp)";
            LOG(l, NS ": this start opens the Endfire device-pp %#x between the mic device and the capture stream (%u steps, %u "
                "parameters, %u out of band; start %u)", MIC_NS_SG, count, np->ns->count, np->oob_chunks, l->ns_starts);
        } else {
            LOG(l, NS ": the device-pp plan not built (%s): this start runs the direct passthrough", why);
        }
    } else if (load(&l->sh->mic_ns) == 1 && l->nst && quad && l->ns_ready) {
        LOG(l, NS ": quad capture keeps the passthrough (the Endfire device-pp is a two-channel model)");
    }
    l->mic_starts++;
    const AudioMicRouteStatus route = audio_live_mic_route_status(l->sh);
    LOG(l, "mic-route1: start request %d applied %d gen %u run %u", route.requested, route.applied, route.generation, l->mic_starts);
    LOG(l, "live: mic: the Mic device runs: the capture plan (start %u)", l->mic_starts);
    LOG(l, HOLD ": Mic start %u: hold %u, speaker %s: %s", l->mic_starts, l->mic_held, audio_live_state(l->spk_state),
        l->mic_held == (AR_HOLD_VOTES | AR_HOLD_MCLK) ? "no PRM request (the votes and the mclk are held)" :
        l->mic_held ? "the mclk requested, the votes held" : "the votes and the mclk requested by this plan");
    plan_start(l, &l->mplan, plan_name, steps, count, ctx);
    l->mic_state = LiveStarting;
}

static void capture_begin(AudioLive *l, uint32_t now)
{
    uint64_t base = 0;
    (void)ar_dsp_address(l->micplan.buffer_phys, l->micplan.stream_id, &base);
    l->mic_ending = l->cap_unsent = l->cap_error = 0;
    l->mic_reason = 0;
    l->mic_late_clean = 0;   /* mic-late1: the credit is earned inside one capture run */
    l->mic_at = now;
    if (l->mic_recording) l->mic_recording->start_ms = now;
    l->mic_diag_at = now;
    l->mic_idle = 0;
    const uint32_t period_bytes = l->micplan.buffer_bytes / AUDIO_MIC_SLOTS;
    if (ar_pump_init_capture(&l->cap, base, l->mplan.seq.handle, l->ports->data, AUDIO_MIC_SLOTS, period_bytes,
                             AUDIO_LIVE_MIC_DEPTH, AUDIO_LATE_MS))
        l->cap_error = 1;
    l->cap.token_base += (l->mic_starts - 1u) << 16;
    if (l->sh->tap) __atomic_add_fetch(&l->sh->tap->run, 1u, __ATOMIC_RELEASE);   /* a tap reader re-anchors at a new run */
    __atomic_store_n(&l->sh->input_graph_head, __atomic_load_n(&l->sh->in.head, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
    __atomic_add_fetch(&l->sh->input_graph_run, 1u, __ATOMIC_RELEASE);
    drift_reset(&l->mic_drift);
    store(&l->sh->capturing, !l->sleeping);
    store(&l->sh->input_fault, 0);
    l->mic_state = LiveRunning;
    LOG(l, "live: mic: capture up: 10 ms periods of %u channel(s), %u in flight, mono %s gen %u; the first %u ms dropped",
        period_bytes == AUDIO_MIC_PERIOD_BYTES_QUAD ? 4u : 2u, AUDIO_LIVE_MIC_DEPTH, audio_mic_mono_name(l->mic_route),
        l->mic_route_generation, AUDIO_LIVE_MIC_SETTLE_MS);
    if (l->ns_active)
        LOG(l, NS ": capture through the Endfire device-pp %#x (module 0x07001033, the models from the owner's ACDB); the stream is "
            "linked from its SPLITTER 0x46fb", MIC_NS_SG);
    if (period_bytes == AUDIO_MIC_PERIOD_BYTES_QUAD)
        LOG(l, "mic-quad1: TX DEC0..3 <- DMIC0/2/4/6, RXTX TX0 mask 0xf: four channels to the ring and the tap");
    else
        LOG(l, "mic-dual1: %s: DEC0 (route %d) -> channel 1, DEC1 DMIC2 -> channel 2%s", __atomic_load_n(&l->sh->mic_dual, __ATOMIC_ACQUIRE) ?
            "stereo (the Ubuntu pair)" : "mono (the mix in both channels)", l->mic_route,
            __atomic_load_n(&l->sh->mic_dual, __ATOMIC_ACQUIRE) ? "; the tap carries the pair for the two-mic NS" : "");
    if (l->sh->tap)
        LOG(l, "live: mic: tap1: run %u clients %u mic-device %d written %llu", __atomic_load_n(&l->sh->tap->run, __ATOMIC_ACQUIRE),
            tap_clients(l->sh), load(&l->sh->want_in), (unsigned long long)audio_tap_written(l->sh->tap));
    LOG(l, "live: mic: mic-clock2:prime-target:fixed-center reserve %u band %u ring %u",
        AUDIO_LIVE_MIC_TARGET, AUDIO_LIVE_SLIP_BAND, AUDIO_LIVE_MIC_RING);
    LOG(l, "live: mic: mic-clock3:queue-margin center %u trough %u batch-bias %u band %u transport-latency %u",
        AUDIO_LIVE_MIC_TARGET, AUDIO_LIVE_MIC_RESERVE, AUDIO_LIVE_MIC_BATCH_BIAS,
        AUDIO_LIVE_SLIP_BAND, AUDIO_LIVE_INPUT_LATENCY);
    LOG(l, "live: mic: read-v2:56bytes:no-offset request %#x endpoint %#x port %#x base %#llx handle %#x period %u slots %u token %#x",
        AR_OP_READ, AR_IID_CAP_SHMEM, l->cap.port, (unsigned long long)l->cap.base, l->cap.handle,
        l->cap.period_bytes, l->cap.slots, l->cap.token_base);
}

/* One returned capture period into the Mic's ring: the period's channels (two today, four with mic-quad1) to mono, the
 * drift held near the ring's target. The quad staging reuses l->quad (the speaker refill's scratch: the same worker
 * thread runs the paths one after the other, never interleaved). */
static void capture_period(AudioLive *l, const ArAnswer *a, uint32_t now)
{
    const uint32_t period_bytes = l->micplan.buffer_bytes / AUDIO_MIC_SLOTS;
    /* 2 channels today; 4 with mic-quad1 (the plan's quad periods); anything else (a zeroed plan, the synthetic
     * fixtures) reads as today's two. */
    const uint32_t width = period_bytes == AUDIO_MIC_PERIOD_BYTES_QUAD ? 4u : 2u;
    const uint8_t *src = l->ops.dma + AUDIO_DMA_MIC + l->cap.last_slot * period_bytes + a->offset;
    uint32_t frames = a->data_bytes / (2u * width);
    if (frames > AUDIO_PERIOD_FRAMES) frames = AUDIO_PERIOD_FRAMES;
    const int settle = now - l->mic_at < AUDIO_LIVE_MIC_SETTLE_MS;
    if (!l->mic_first_read) l->mic_first_read = now - l->mic_at + 1;
    l->mic_frames += frames;
    if (settle) l->mic_settle += frames;
    AudioMicWindow *w = l->mic_recording;
    if (w && (mic_control(l->sh) & MicWindowStop)) {mic_window_end(l, "input-stop", now); w = 0;}
    if (w && now - w->start_ms >= AUDIO_MIC_DIAG_MS) {mic_window_end(l, "limit", now); w = 0;}
    uint32_t raw_frames = 0;
    int16_t *raw = 0;
    if (w && !settle && frames) {
        raw_frames = AUDIO_MIC_DIAG_FRAMES - w->frames;
        if (raw_frames > frames) raw_frames = frames;
        raw = w->pcm + w->frames * 2u;
        w->period[w->periods++] = (AudioMicPeriod){now, raw_frames, (uint32_t)a->timestamp, (uint32_t)(a->timestamp >> 32)};
        w->frames += raw_frames;
    }
    const int legacy = audio_live_mic_route_status(l->sh).applied == AUDIO_MIC_ROUTE_LEGACY;
    const int dual = __atomic_load_n(&l->sh->mic_dual, __ATOMIC_ACQUIRE) != 0;
    const int quad = width == 4u;
    for (uint32_t i = 0; i < frames; ++i) {
        const uint32_t at = 2u * width * i;
        const int16_t a0 = (int16_t)(src[at] | src[at + 1] << 8), a1 = (int16_t)(src[at + 2] | src[at + 3] << 8);
        const int16_t a2 = quad ? (int16_t)(src[at + 4] | src[at + 5] << 8) : 0;
        const int16_t a3 = quad ? (int16_t)(src[at + 6] | src[at + 7] << 8) : 0;
        const int16_t mono = quad ? (int16_t)(((int32_t)a0 + a1 + a2 + a3) / 4) : legacy ? (int16_t)(((int32_t)a0 + a1) / 2) : a0;
        if (i < raw_frames) {raw[2 * i] = a0; raw[2 * i + 1] = a1;}   /* the window keeps the endfire pair in every layout */
        audio_capture_sample(&l->mic_pcm[0], a0);
        audio_capture_sample(&l->mic_pcm[1], a1);
        audio_capture_sample(&l->mic_pcm[2], mono);
        if ((a0 || a1) && !l->mic_first_pcm) l->mic_first_pcm = now - l->mic_at + 1;
        l->mono[i] = settle ? 0 : mono;
        if (quad) {
            /* mic-quad1: the ring and the tap carry the quad DEC0..3 <- DMIC0/2/4/6 interleaved. */
            l->quad[4 * i] = settle ? 0 : a0;
            l->quad[4 * i + 1] = settle ? 0 : a1;
            l->quad[4 * i + 2] = settle ? 0 : a2;
            l->quad[4 * i + 3] = settle ? 0 : a3;
        } else {
            /* mic-dual1: the ring carries DEC0 and DEC1 (the Ubuntu pair) or the mono mix twice (the mono
             * reader then compacts channel 0, today's delivery exactly). The tap keeps the mono mean. */
            l->micframe[2 * i] = settle ? 0 : dual ? a0 : mono;
            l->micframe[2 * i + 1] = settle ? 0 : dual ? a1 : mono;
        }
    }
    if (w && (w->frames == AUDIO_MIC_DIAG_FRAMES || w->periods == AUDIO_MIC_DIAG_PERIODS)) mic_window_end(l, "limit", now);
    /* The tap (AudioTap.h): this period's frames as captured (the settle zeros included, before the Mic ring's slip and the Mic's
     * level) — the mono mix, the interleaved endfire pair DEC0 (DMIC0) + DEC1 (DMIC2) (mic-dual1) that "Mic (noise reduced)"
     * runs its two-mic suppressor on, or the quad (mic-quad1), with the Mic's level and mute for the reader to apply; only
     * while a tap client is open. The layout is published before the frames; a reader re-anchors on it. */
    if (tap_clients(l->sh)) {
        const uint32_t gain = (uint32_t)__atomic_load_n(&l->sh->input_q15, __ATOMIC_ACQUIRE);
        const int bad = load(&l->sh->input_muted) || load(&l->sh->input_fault);
        if (quad) audio_tap_write4(l->sh->tap, l->quad, frames, gain, bad, now);
        else if (dual) audio_tap_write2(l->sh->tap, l->micframe, frames, gain, bad, now);
        else audio_tap_write(l->sh->tap, l->mono, frames, gain, bad, now);
    }
    l->mic_periods++;
    if (!load(&l->sh->capturing) || !frames) return;
    if (!load(&l->sh->want_in)) {l->mic_tail_frames += frames; return;}
    AudioRing *r = &l->sh->in;
    const uint32_t fill = audio_ring_fill(r);
    /* A completion batch can raise fill above the controller's mean without
     * exhausting storage. Use the actual room for this return plus a possible
     * repeat; the old target+3-period cutoff discarded still-fitting PCM. */
    if (fill + frames + 1u > AUDIO_LIVE_MIC_RING) {
        l->mic_full++;
        l->mic_full_frames += frames;
        drift_reset(&l->mic_drift); return;
    }   /* not read: dropped */
    /* Empty-start calibration learns zero: later batched completions then
     * look permanently overfull, dropping one frame on every READ even as
     * the consumer underruns. Capture has a declared FIFO target; use that
     * fixed center and do not learn a clock from startup/prefill or idle. */
    int slip = 0;
    if (load(&l->sh->want_in) && load(&l->sh->input_primed)) {
        if (!l->mic_drift.samples) {
            l->mic_drift.avg = l->mic_drift.setpoint = AUDIO_LIVE_MIC_TARGET * 64;
            l->mic_drift.samples = 65;
        }
        slip = drift_update(&l->mic_drift, fill);
    } else drift_reset(&l->mic_drift);
    if (frames && slip > 0) {
        frames--;   /* the Mic's engine runs slow: one frame less */
        l->mic_drops++;
    } else if (frames && slip < 0) {
        l->mic_repeats++;                                                 /* it runs fast: one frame repeated */
        if (quad) {
            /* the quad staging has no room after its last frame: the last frame goes twice, as two writes */
            (void)audio_ring_write(r, l->quad, frames - 1);
            (void)audio_ring_write(r, l->quad + 4u * (frames - 1), 1);
            return;
        }
        l->micframe[2 * frames] = l->micframe[2 * (frames - 1)];
        l->micframe[2 * frames + 1] = l->micframe[2 * (frames - 1) + 1];
        frames++;
    }
    (void)audio_ring_write(r, quad ? l->quad : l->micframe, frames);
}

/* Bounded snapshots, at one-second intervals and stop, rather than one line
 * per 10 ms READ. Totals start at this DSP capture run; HAL totals identify
 * their independent StartIO window. PCM sums/squares permit AC/DC analysis. */
void audio_live_mic_report(AudioLive *l, const char *event, uint32_t now)
{
    const ArPump *p = &l->cap;
    LOG(l, "mic health: run %u event %s ms %u active %d sent %u returned %u flight %u errors %u late %u status %#x bytes %llu min %u max %u offset-min %u offset-max %u short %u zero %u align %u origin %u range %u",
        l->mic_starts, event, now - l->mic_at, load(&l->sh->want_in), p->sent, p->returned, p->in_flight, p->errors, p->late,
        p->last_status, (unsigned long long)p->returned_bytes, p->min_bytes, p->max_bytes, p->min_offset, p->max_offset,
        p->short_returns, p->zero_returns, p->bad_alignment, p->bad_origin, p->bad_range);
    LOG(l, "mic frames: run %u returned %llu settle %llu full-periods %u active-full %llu idle-tail %llu fifo-missing %llu fifo-overrun %llu drop %u repeat %u fill %u first-read-ms+1 %u first-pcm-ms+1 %u primed %d drift-avg %d drift-target %d",
        l->mic_starts, (unsigned long long)l->mic_frames, (unsigned long long)l->mic_settle, l->mic_full - l->mic_full_base,
        (unsigned long long)l->mic_full_frames, (unsigned long long)l->mic_tail_frames,
        (unsigned long long)(l->sh->in.underruns - l->mic_underrun_base), (unsigned long long)(l->sh->in.overruns - l->mic_overrun_base),
        l->mic_drops - l->mic_drop_base, l->mic_repeats - l->mic_repeat_base, audio_ring_fill(&l->sh->in), l->mic_first_read, l->mic_first_pcm,
        load(&l->sh->input_primed), l->mic_drift.avg / 64, l->mic_drift.setpoint / 64);
    for (unsigned i = 0; i < 3; ++i) {
        const AudioCapturePcm *s = &l->mic_pcm[i];
        LOG(l, "mic PCM: run %u layer %s frames %llu nonzero %llu peak %u sum %lld squares %llu clipped %llu",
            l->mic_starts, i == 0 ? "DEC0" : i == 1 ? "DEC1" : "mono", (unsigned long long)s->frames,
            (unsigned long long)s->nonzero, s->peak, (long long)s->sum, (unsigned long long)s->squares, (unsigned long long)s->clipped);
    }
}

/* mic-late1 (piano-audio-mic-late-recovery=1): AUDIO_LIVE_LATE_STOPS late Mic stops latch the Mic OFF for the boot however far
 * apart they are (the speaker's same latch was 83497f40/61f27b02's bug). With the switch, AUDIO_LIVE_MIC_LATE_RECOVERY_MS of
 * READ_DONEs that each came back within the pump's late limit, in one capture run, expire the counted stops. A late completion
 * restarts the count; a new run starts from zero; without the switch nothing changes. Every READ_DONE is a real DSP transfer,
 * so unlike the speaker no audible-PCM condition is needed. */
#define MIC_LATE_RECOVERY_PERIODS (AUDIO_LIVE_MIC_LATE_RECOVERY_MS / 10u)   /* 10 ms capture periods */
static void mic_late_credit(AudioLive *l, uint32_t now_ms)
{
    if (!l->cfg.mic_late_recovery || !l->mic_late_stops) return;
    const uint32_t slot = l->cap.last_slot;
    if (slot >= l->cap.slots || now_ms - l->cap.sent_ms[slot] > l->cap.late_ms) {l->mic_late_clean = 0; return;}
    if (++l->mic_late_clean < MIC_LATE_RECOVERY_PERIODS) return;
    l->mic_late_cleared += l->mic_late_stops;
    LOG(l, "live: mic: cleared %u late stops after %u ms of clean capture (mic-late1, %u this boot)", l->mic_late_stops,
        AUDIO_LIVE_MIC_LATE_RECOVERY_MS, l->mic_late_cleared);
    l->mic_late_stops = 0;
    l->mic_late_clean = 0;
}

static void mic_fault(AudioLive *l, int reason, uint32_t now)
{
    store(&l->sh->input_fault, 1);
    store(&l->sh->capturing, 0);
    mic_window_end(l, "fault", now);
    audio_live_mic_report(l, "fault", now);
    l->mic_reason = reason;
    LOG(l, "live: mic: STOPPED: %s after %u ms (%u periods sent, %u returned, %u late, %u errors, last status %#x): undoing the plan",
        audio_guard_reason(reason), now - l->mic_at, l->cap.sent, l->cap.returned, l->cap.late, l->cap.errors, l->cap.last_status);
    ar_seq_abort(&l->mplan.seq, ArSeqErrAbort, 0);
    l->mic_state = LiveStopping;
}

static void capture_tick(AudioLive *l, uint32_t now)
{
    int r = l->cap_error ? AudioGuardDsp : ar_pump_check(&l->cap, now) ? AudioGuardLate : AudioGuardOk;
    if (!r && l->held) r = AudioGuardQuiet;
    if (r && l->sleeping) {l->sleep_failed=1; return;}
    if (r) {mic_fault(l, r, now); return;}
    if (l->mic_recording && now - l->mic_recording->start_ms >= AUDIO_MIC_DIAG_MS) mic_window_end(l, "limit", now);
    if (l->mic_recording && (mic_control(l->sh) & MicWindowStop)) mic_window_end(l, "input-stop", now);
    if (now - l->mic_diag_at >= 1000) {audio_live_mic_report(l, "tick", now); l->mic_diag_at = now;}
    if (mic_wanted(l->sh)) {
        l->mic_idle = 0;
        l->mic_ending = 0;   /* StartIO arrived while the running graph was still draining. */
    } else if (!l->mic_idle) {
        l->mic_idle = 1;
        l->mic_idle_at = now;
    } else if (now - l->mic_idle_at >= l->cfg.idle_ms) l->mic_ending = 1;
    if (l->sleeping) l->mic_ending = 1;
    if (l->cap_unsent) {
        if (l->ops.send(l->ops.ctx, l->cpkt, l->cap_len)) {l->queue_full++; return;}
        l->cap_unsent = 0;
        l->sends++;
    }
    while (!l->mic_ending && ar_pump_free_slot(&l->cap) >= 0) {
        l->cap_len = ar_pump_write(&l->cap, l->cpkt, sizeof l->cpkt, now);
        if (!l->cap_len) {l->cap_error = 1; break;}
        if (l->ops.send(l->ops.ctx, l->cpkt, l->cap_len)) {l->cap_unsent = 1; l->queue_full++; break;}
        l->sends++;
    }
    if (l->mic_ending && !l->cap_unsent && !l->cap.in_flight) {
        store(&l->sh->capturing, 0);
        audio_live_mic_report(l, "stop", now);
        LOG(l, "live: mic: the Mic device stopped: down after %u ms (%u periods, %u dropped, %u repeated, %u times the ring was full): "
            "the plan undone", now - l->mic_at, l->mic_periods, l->mic_drops, l->mic_repeats, l->mic_full);
        ar_seq_stop(&l->mplan.seq);
        l->mic_state = LiveStopping;
    }
}

static void mic_tick(AudioLive *l, uint32_t now)
{
    if (!l->cfg.mic) return;
    switch (l->mic_state) {
    case LiveDown:
        if (l->sleeping || l->aborting) return;
        if (l->hold_failed == 2) {
            /* An unacknowledged PRM release can still own the Mic's votes. */
            l->mic_state = LiveOff;
            store(&l->sh->input_fault, 1);
            __atomic_fetch_and(&l->sh->mic_control, ~(uint64_t)MicGraphReleased, __ATOMIC_ACQ_REL);
            LOG(l, HOLD ": Mic unavailable: shared VA clock ownership is uncertain");
            return;
        }
        mic_apply_pending(l);
        if (l->held || !mic_wanted(l->sh)) return;
        if (!hold_gate(l, "Mic")) return;   /* duplex-hold1: the held clocks first */
        mic_begin(l);
        break;
    case LiveRunning:
        capture_tick(l, now);
        break;
    default:
        break;
    }
    plan_send(l, &l->mplan, now);
    if (!plan_settled(&l->mplan)) return;
    const int up = l->mplan.seq.state == ArSeqUp;
    const int down = (l->mplan.seq.state == ArSeqDown || l->mplan.seq.state == ArSeqFailed) && !l->mplan.seq.undo_errors && !l->mplan.seq.mapping_uncertain;
    if (l->mic_state == LiveStarting) {
        if (up) {capture_begin(l, now); return;}
        if (l->ns_running) {
            /* mic-ns1's fail-safe: the device-pp never leaves the Mic dead — with a clean unwind the undone plan is followed by the
             * direct passthrough plan in the same tick, and no device-pp again until a new request (a fallback of this boot). An
             * unclean unwind (undo errors, an uncertain mapping: a graph or the slice may still be open at the DSP) must not be
             * retried on top of: the ownership state stands untouched and the mic path is OFF, exactly as a failed passthrough. */
            const char *at = ar_seq_step_name(&l->mplan.seq, l->mplan.seq.failed_step);
            l->ns_running = l->ns_active = 0;
            l->ns_failed = 1;
            l->ns_fallbacks++;
            l->mplan.active = 0;
            mic_window_end(l, "ns-fallback", now);
            if (!down) {
                LOG(l, NS ": the device-pp plan failed at %s (status %#x) and its unwind was not clean (%u undo errors, the mapping "
                    "%s): the mic path is OFF for this boot — no passthrough retry on top of the uncertain ownership; a new "
                    "machdep.piano_audio_mic_ns request clears the fallback", at, l->mplan.seq.error_status, l->mplan.seq.undo_errors,
                    l->mplan.seq.mapping_uncertain ? "uncertain" : "known");
                l->mic_state = LiveOff;
                store(&l->sh->input_fault, 1);
                return;
            }
            LOG(l, NS ": the device-pp plan failed at %s (status %#x): the Mic retries on the direct passthrough plan; no device-pp "
                "again until a new machdep.piano_audio_mic_ns request (fallbacks %u)", at, l->mplan.seq.error_status, l->ns_fallbacks);
            mic_begin(l);
            return;
        }
        LOG(l, "live: mic: the capture plan failed at %s (status %#x): the mic path is OFF for this boot",
            ar_seq_step_name(&l->mplan.seq, l->mplan.seq.failed_step), l->mplan.seq.error_status);
        l->mplan.active = 0;
        l->mic_state = LiveOff;
        mic_window_end(l, "setup-failed", now);
        store(&l->sh->input_fault, 1);
        return;
    }
    if (l->mic_state == LiveStopping) {
        l->mplan.active = 0;
        const int reason = l->mic_reason;
        if (!down) l->mic_state = LiveOff;
        else if (reason == AudioGuardLate && ++l->mic_late_stops >= AUDIO_LIVE_LATE_STOPS) l->mic_state = LiveOff;
        else if (reason && reason != AudioGuardLate && reason != AudioGuardQuiet) l->mic_state = LiveOff;
        else l->mic_state = LiveDown;
        LOG(l, "live: mic: %s", l->mic_state == LiveOff ? "the mic path is OFF for this boot" : "down");
        LOG(l, "mic release: run %u down %d va %d retired-handle %#x undo-errors %u route %d gen %u", l->mic_starts, down, l->va_on,
            l->mplan.seq.handle, l->mplan.seq.undo_errors, l->mic_route, l->mic_route_generation);
        if (l->mic_state == LiveDown && !l->va_on && !l->sleeping && !l->aborting)
            __atomic_fetch_or(&l->sh->mic_control, MicGraphReleased, __ATOMIC_RELEASE);
    }
}

/* ------------------------------------------------------------------------------------------------ the whole */
static void finish(AudioLive *l, uint32_t now)
{
    probe_close(l, "cancelled: the audio worker stopped");
    mic_window_end(l, "finish", now);
    __atomic_fetch_and(&l->sh->mic_control, ~(uint64_t)(MicGraphReleased | MicWindowArmed), __ATOMIC_ACQ_REL);
    store(&l->sh->accepting, 0);
    store(&l->sh->capturing, 0);
    live_amps_hold(l);
    if (l->va_on && l->ops.va_mic) {(void)l->ops.va_mic(l->ops.ctx, 0); l->va_on = 0;}
    if (!l->sleep_failed) {
        if (!l->splan.seq.mapping_uncertain) dma_zero(l, AUDIO_DMA_SPEAKER, AUDIO_DMA_MIC);
        if (!l->mplan.seq.mapping_uncertain) dma_zero(l, AUDIO_DMA_MIC, AUDIO_DMA_BYTES - AUDIO_DMA_MIC);
    }
    if (l->ops.tdm_pins) (void)l->ops.tdm_pins(l->ops.ctx, 0);
    l->splan.active = l->mplan.active = l->xplan.active = l->hplan.active = 0;
    l->hold_mask = 0;
    l->prot_active = l->mip_active = l->unmuted = 0;
    l->probe_only = l->probe_noamps = 0;
    if (l->spk_state != LiveOff) l->spk_state = LiveDown;
    if (l->mic_state != LiveOff) l->mic_state = LiveDown;
    LOG(l, "live: done after %u ms: the amplifiers held in reset, the TDM pins given back; speaker %s (%u starts, %u periods, %u with "
        "sound, %u underruns, %u skips, %u dropped, %u repeated, peak %d), mic %s (%u starts, %u periods); %u packets sent, %u received, "
        "%u ignored, %u unanswered, %u times the queue was full", now - l->started_at, audio_live_state(l->spk_state), l->spk_starts,
        l->periods, l->sound_periods, l->underruns, l->skipped, l->drops, l->repeats, l->peak, audio_live_state(l->mic_state),
        l->mic_starts, l->mic_periods, l->sends, l->received, l->stray, l->timeouts, l->queue_full);
    l->finished = 1;
}

/* PianoPower's health turned the guard off: no DSP command any more; the amplifiers down and held now. */
static void go_off(AudioLive *l, uint32_t now)
{
    store(&l->sh->input_fault, 1);
    if (l->mic_state == LiveRunning) audio_live_mic_report(l, "guard-off", now);
    l->off = 1;
    LOG(l, "live: dsp: guard OFF: %s: no DSP command goes out any more in this boot; the amplifiers muted, powered down and held in reset",
        adg_reason(l->guard ? l->guard->reason : AdgReasonOwner));
    store(&l->sh->accepting, 0);
    store(&l->sh->capturing, 0);
    live_amps_hold(l);
    l->va_on = 0;   /* the VA macro and the LPI pins are clocked by the DSP's votes: not touched once it may be gone */
    plan_drop(&l->splan);
    plan_drop(&l->mplan);
    plan_drop(&l->xplan);
    plan_drop(&l->hplan);
    finish(l, now);
}

int audio_live_init(AudioLive *l, const AudioLiveConfig *c, const AudioSession *s, AudioLiveShared *sh)
{
    zero(l, sizeof *l);
    if (!s || !s->kept || !s->guard || !s->ops.dma || !sh || !sh->out.data || !sh->in.data) return -1;
    l->cfg = *c;
    l->cfg.async_amps = c->async_amps == 1 && s->ops.clock_us;
    l->plan_token = 0x8000u;
    __atomic_store_n(&sh->spk_probe, 0u, __ATOMIC_RELEASE);
    if (l->cfg.level < 8) l->cfg.level = 8;
    if (l->cfg.level > 10) l->cfg.level = 10;
    if (l->cfg.level < 10) l->cfg.mic = 0;
    /* the request may be 243 (applied only under protection, live_gain_cap); 231 is what the passthrough graph plays */
    const unsigned cap = l->cfg.level >= 9 ? FS19XX_GAIN_CAP_PROTECTED : AUDIO_AMPS_TEST_GAIN;
    if (l->cfg.gain > cap) l->cfg.gain = cap;
    const int32_t ceiling = l->cfg.level >= 9 ? AUDIO_CEILING_MAX : AUDIO_CEILING_TEST;
    if (l->cfg.ceiling <= 0 || l->cfg.ceiling > ceiling) l->cfg.ceiling = ceiling;
    if (!l->cfg.idle_ms) l->cfg.idle_ms = AUDIO_LIVE_IDLE_MS;
    if (l->cfg.idle_ms > AUDIO_LIVE_IDLE_MAX_MS) l->cfg.idle_ms = AUDIO_LIVE_IDLE_MAX_MS;
    if (l->cfg.status_ms < 100) l->cfg.status_ms = 100;
    if (!l->cfg.answer_ms) l->cfg.answer_ms = AUDIO_ANSWER_MS;
    l->ops = s->ops;
    l->guard = s->guard;
    l->ports = s->ports;
    l->amps = (AudioAmps *)&s->amps;
    l->sh = sh;
    __atomic_store_n(&sh->amp_gain_requested, l->cfg.gain, __ATOMIC_RELEASE);
    store(&sh->input_fault, !l->cfg.mic);
    if (l->cfg.mic) {
        const int route = audio_mic_route_valid(c->mic_route) ? c->mic_route : AUDIO_MIC_ROUTE_LEGACY;
        const unsigned setting = (unsigned)(route + 1) | (c->mic_diag == 1 ? MicDiag : 0);
        mic_route_applied(l, setting, 1);
        __atomic_fetch_or(&sh->mic_control, MicGraphReleased | setting | (setting << MicAppliedShift) |
                          (1ull << MicGenerationShift), __ATOMIC_RELEASE);
    }
    /* speaker protection: the private files checked once; asked for by the boot argument (the sysctl may ask later) */
    const char *why = l->ops.spk_why;
    l->spk = c->spk_state;
    if (!l->spk) {
        why = "no memory for its state";
    } else if (l->ops.spk_params && l->ops.spk_re25) {
        why = 0;
        if (!spk_params_parse(&l->spk->prot, l->ops.spk_params, l->ops.spk_params_bytes, &why) &&
            !spk_re25_parse(&l->spk->prot, l->ops.spk_re25, l->ops.spk_re25_bytes, &why))
            l->prot_ready = 1;
    } else if (!why) {
        why = "no private files (PianoAudio/spk-prot.bin and spk-re25.bin)";
    }
    l->prot_why = l->prot_ready ? 0 : why;
    store(&sh->spk_prot, spk_request_valid(c->spk_prot) ? c->spk_prot : 0);
    /* MIPLAY: its private file checked once; asked for by the boot argument (the sysctl may ask later) */
    l->mip_why = l->ops.spk_dolby_why;
    if (!l->spk) {
        l->mip_why = "no memory for its state";
    } else if (l->ops.spk_dolby) {
        l->mip_why = 0;
        if (!spk_mip_parse(&l->spk->mip, l->ops.spk_dolby, l->ops.spk_dolby_bytes, &l->mip_why)) l->mip_ready = 1;
    } else if (!l->mip_why) {
        l->mip_why = "no private file (PianoAudio/spk-dolby.bin)";
    }
    store(&sh->miplay, spk_miplay_valid(c->miplay) ? c->miplay : 0);
    l->mip_gen = __atomic_load_n(&sh->miplay_gen, __ATOMIC_ACQUIRE);
    /* mic-ns1: its private file checked once; asked for by the boot argument (the sysctl may ask later) */
    l->nst = c->mic_ns_state;
    l->ns_why = l->ops.mic_ns_why;
    if (!l->nst) {
        l->ns_why = "no memory for its state";
    } else if (l->ops.mic_ns) {
        l->ns_why = 0;
        if (!mic_ns_parse(&l->nst->ns, l->ops.mic_ns, l->ops.mic_ns_bytes, &l->ns_why)) l->ns_ready = 1;
    } else if (!l->ns_why) {
        l->ns_why = "no private file (PianoAudio/mic-ns.bin)";
    }
    store(&sh->mic_ns, c->mic_ns == 1 ? 1 : 0);
    l->ns_gen = __atomic_load_n(&sh->mic_ns_gen, __ATOMIC_ACQUIRE);
    if (l->ns_ready)
        LOG(l, NS ": ready: %u ACDB parameters (%u bytes) of the Endfire device-pp %#x; request %d (%s from the next Mic start; "
            "machdep.piano_audio_mic_ns changes it)", l->nst->ns.count, l->nst->ns.bytes, MIC_NS_SG, load(&sh->mic_ns),
            load(&sh->mic_ns) ? "on" : "off");
    else if (c->mic_ns)
        LOG(l, NS ": OFF: %s; the capture plan runs as the direct passthrough", l->ns_why);
    __atomic_store_n(&sh->age_signed, c->age_old ? 0 : 1, __ATOMIC_RELEASE);   /* duplex-age1: signed unless piano-audio-age=0 */
    l->prot_gen = __atomic_load_n(&sh->spk_prot_gen, __ATOMIC_ACQUIRE);
    store(&sh->duplex_hold, ar_hold_valid(c->duplex_hold) ? c->duplex_hold : 0);
    l->hold_gen = __atomic_load_n(&sh->duplex_hold_gen, __ATOMIC_ACQUIRE);
    LOG(l, HOLD ": request %d from the boot argument (0 off, 1 the two LPASS votes, 3 also the VA mclk; machdep.piano_audio_duplex_hold "
        "changes it, taken when both paths are down)%s", load(&sh->duplex_hold), l->cfg.mic ? "" : "; no Mic path at this level: inert");
    if (l->prot_ready)
        LOG(l, PROT ": ready: %u ACDB parameters (%u bytes) of the V/I and speaker graphs, Re25 for four channels; %s", l->spk->prot.count,
            l->spk->prot.bytes, c->spk_prot ? "on from the first start (piano-audio-spk=1)" : "off (piano-audio-spk=0; machdep.piano_audio_spk=1 turns it on)");
    else if (c->spk_prot)
        LOG(l, PROT ": OFF: %s; the speaker plays through the passthrough graph", why);
    {
        char words[96];
        const int request = load(&sh->miplay);
        if (l->mip_ready)
            LOG(l, MIP ": ready: %u parameters (%u bytes) of MIPLAY %#x, %u of them the Dolby DAP's; request %d (%s; piano-audio-miplay, "
                "machdep.piano_audio_miplay changes it, taken at the next start of the protection plan)", l->spk->mip.count, l->spk->mip.bytes,
                SPK_SG_MIP, l->spk->mip.dap, request, spk_miplay_text((uint32_t)request, words, sizeof words));
        else if (request)
            LOG(l, MIP ": OFF: %s; the protection plan runs without MIPLAY", l->mip_why);
    }
    return 0;
}

uint32_t audio_live_tick(AudioLive *l, const AdgObservation *o, uint32_t now_ms)
{
    if (l->finished) return 0;
    if (!l->started_at) {
        l->started_at = now_ms ? now_ms : 1;
        const int db10 = fs19xx_gain_db10(l->cfg.gain);
        LOG(l, "live: level %u: the Speaker%s on the DSP: playing gain %u (-%d.%d dB, cap %u), ceiling %d (max %d), master volume %s; down after "
            "%u ms without sound; ports %s", l->cfg.level, l->cfg.mic ? " and the Mic" : "", l->cfg.gain, -db10 / 10, -db10 % 10,
            live_gain_cap(l), l->cfg.ceiling, l->cfg.level >= 9 ? AUDIO_CEILING_MAX : AUDIO_CEILING_TEST, l->cfg.level >= 9 ? "on" : "off (level 9)",
            l->cfg.idle_ms, l->ports->name);
    }
    l->now = now_ms;
    const int spk_was_stopping = l->spk_state == LiveStopping;
    const int mic_was_stopping = l->mic_state == LiveStopping;
    const uint32_t epoch = __atomic_load_n(&l->sh->epoch,__ATOMIC_ACQUIRE);
    const uint32_t out = (uint32_t)load(&l->sh->want_out);
    if (epoch != l->ledger_epoch || out != l->ledger_out) {
        if (epoch != l->ledger_epoch) {
            AudioRing *r = &l->sh->out;
            const uint32_t old = __atomic_load_n(&l->sh->output_head, __ATOMIC_ACQUIRE) - r->tail;
            if (old <= audio_ring_fill(r)) audio_ring_skip(r, old);
            l->spk_primed = 0;
            l->prime_left = AUDIO_LIVE_DEPTH;
            l->quiet_at = now_ms;
            l->spk_ending = 0;
            drift_reset(&l->spk_drift);
        }
        ledger(l, out ? AlStart : AlStop, audio_ring_fill(&l->sh->out), audio_ring_fill(&l->sh->out), 0, 0, 0);
        l->ledger_epoch=epoch; l->ledger_out=out;
    }
    const int g = o ? adg_observe(l->guard, o, now_ms) : l->guard->state;
    if (g == AdgOff) {go_off(l, now_ms); return 0;}
    l->held = g == AdgWait;
    if (l->held != l->was_held)
        LOG(l, l->held ? "live: dsp: PianoPower asks for quiet: nothing new goes to the DSP until it ends" : "live: dsp: quiet over");
    l->was_held = l->held;
    int hold_retry = 0;
    if (l->sleeping && l->held) {
        /* Shared charger quiet forbids new DSP packets, including undo. Mute
         * locally once, keep receiving DONE, then continue drain when released.
         * The PM owner's 8s deadline cancels an unbounded quiet. */
        if (!l->sleep_quiet) {
            l->sleep_quiet=1;
            if (amps_stepped(l)) {
                if (l->amp_action == AmpPowerOn && l->amp_transition.result) l->sleep_failed = 1;
                else {
                    if (l->spk_state == LiveStarting && l->splan.seq.local_pending) cancel_spk_start(l);
                    (void)live_amps_off(l);
                }
            } else if (audio_amps_off(l->amps)) l->sleep_failed=1;
            l->unmuted=0;
            if (l->spk_state==LiveRunning) {l->spk_mode=SpkQuiet; l->spk_ending=1;}
        }
    } else if (!l->sleep_failed) {
        spk_tick(l, now_ms);
        mic_tick(l, now_ms);
        hold_retry = hold_tick(l, now_ms);
    }
    if (!l->sleep_failed) amp_tick(l);
    if (!l->probing && !l->probe_only) {
        uint32_t reserved = PROBE_RESERVED;
        __atomic_compare_exchange_n(&l->sh->spk_probe, &reserved, 0u, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }
    if (l->aborting && l->spk_state != LiveStarting && l->spk_state != LiveRunning && l->spk_state != LiveStopping &&
        l->mic_state != LiveStarting && l->mic_state != LiveRunning && l->mic_state != LiveStopping && !l->hold_mask)
        finish(l, now_ms);
    if (l->finished) return 0;
    if (l->sleep_failed) audio_live_sleep_fail(l);
    if (l->sleeping && !l->parked) (void)audio_live_parked(l);
    l->done_batch = 0;
    if (l->spk_state == LiveRunning || l->mic_state == LiveRunning) return 5;   /* 40 ms queued at the DSP: a refill within 5 ms */
    if (l->spk_state == LiveStarting || l->spk_state == LiveStopping || l->mic_state == LiveStarting || l->mic_state == LiveStopping) return 2;
    /* A producer can publish sound while the last STOP/UNMAP is settling.
     * Recheck demand before switching to the slow idle poll. */
    if (spk_was_stopping && l->spk_state == LiveDown && !l->sleeping) return 2;
    /* HAL or a tap can reopen before the old capture graph releases its
     * mapping. Its wake has already been handled while the plan was stopping. */
    if (mic_was_stopping && l->mic_state == LiveDown && !l->sleeping && !l->aborting && mic_wanted(l->sh)) return 2;
    if (l->hold_mask || hold_retry) return 2;   /* finish clock changes, then recheck demand that waited on them */
    return AUDIO_LIVE_IDLE_TICK_MS;
}

void audio_live_receive(AudioLive *l, const uint8_t *packet, uint32_t length, uint32_t now_ms)
{
    if (l->finished || l->off) return;
    l->received++;
    ArAnswer a;
    const int kind = ar_parse(packet, length, &a);
    /* The DSP can reuse a map handle and slot address after an idle reopen.
     * A completion from a retired graph must never consume the new slot. */
    if ((a.opcode == AR_OP_READ_DONE && l->mic_state == LiveRunning && (a.token >> 16) != (l->cap.token_base >> 16)) ||
        (a.opcode == AR_OP_WRITE_DONE && l->spk_state == LiveRunning && (a.token >> 16) != (l->pump.token_base >> 16))) return;
    if (kind == ArBad && a.opcode == AR_OP_READ_DONE && a.dst_port == l->ports->data && l->mic_state == LiveRunning) {
        l->cap.bad_range++; l->cap.errors++; l->cap_error = 1;
        LOG(l, "live: dsp: READ_DONE refused: opcode %#x malformed payload %u token %#x domains %u->%u ports %#x->%#x",
            a.opcode, a.payload_bytes, a.token, a.src_domain, a.dst_domain, a.src_port, a.dst_port);
        return;
    }
    if (kind == ArWriteDone && l->spk_state == LiveRunning) {
        const int r = ar_pump_done(&l->pump, &a);
        if (r == 1) {
            if (l->late_stops && !l->prot_active) {
                const uint32_t slot = l->pump.last_slot, bit = 1u << slot;
                if (now_ms - l->pump.sent_ms[slot] > l->pump.late_ms) late_recovery_reset(l);
                else if ((l->late_clean_slots & bit) && l->late_clean_periods < LATE_RECOVERY_PERIODS) ++l->late_clean_periods;
                l->late_clean_slots &= ~bit;
            }
            ++l->done_batch;
            return;
        }
        if (r == -1) {
            LOG(l, "live: dsp: WRITE_DONE refused: status %#x for %#llx (token %#x)", a.status, (unsigned long long)a.address, a.token);
            l->dsp_error = 1;
            return;
        }
    }
    if (kind == ArReadDone && l->mic_state == LiveRunning) {
        const int r = ar_pump_done(&l->cap, &a);
        if (r < 0 || (r == 1 && l->cap.returned <= 4)) {
            LOG(l, "live: dsp: READ_DONE wire: opcode %#x status %#x payload %u token %#x domains %u->%u ports %#x->%#x address %#llx handle %#x bytes %u offset %u",
                a.opcode, a.status, a.payload_bytes, a.token, a.src_domain, a.dst_domain, a.src_port, a.dst_port,
                (unsigned long long)a.address, a.handle, a.data_bytes, a.offset);
            LOG(l, "live: dsp: READ_DONE tail: timestamp %#llx flags %#x frames %u md-status %#x md-address %#llx md-handle %#x md-bytes %u result %d",
                (unsigned long long)a.timestamp, a.flags, a.num_frames, a.md_status,
                (unsigned long long)a.md_address, a.md_handle, a.md_bytes, r);
        }
        if (r == 1) {
            amp_trace_sample(l);
            mic_late_credit(l, now_ms);
            capture_period(l, &a, now_ms);
            return;
        }
        if (r == -1) {
            LOG(l, "live: dsp: READ_DONE refused: status %#x for %#llx (token %#x, %u bytes at %u)", a.status, (unsigned long long)a.address,
                a.token, a.data_bytes, a.offset);
            l->cap_error = 1;
            return;
        }
    }
    if (l->xplan.active && l->xplan.in_flight) {
        const int live_step = l->xplan.seq.pending_opcode == AR_OP_GET_CFG;
        if (plan_receive(l, &l->xplan, packet, length, now_ms)) {
            if (live_step && l->xplan.seq.error == ArSeqOk && !l->mon_stopping) live_report(l, now_ms);
            return;
        }
    }
    if (plan_receive(l, &l->splan, packet, length, now_ms) || plan_receive(l, &l->mplan, packet, length, now_ms) ||
        plan_receive(l, &l->hplan, packet, length, now_ms)) return;
    if ((kind == ArWriteDone || kind == ArReadDone) && (l->spk_state == LiveStopping || l->mic_state == LiveStopping)) return;
    if (++l->stray <= 8)
        LOG(l, "live: dsp: a packet nobody waits for: opcode %#x token %#x to port %#x%s", a.opcode, a.token, a.dst_port, kind == ArBad ? " (malformed)" : "");
}

void audio_live_abort(AudioLive *l, int hard, uint32_t now_ms)
{
    if (l->finished) return;
    probe_close(l, "cancelled: the audio worker stopped");
    LOG(l, "live: stopped by the owner%s", hard ? " (without DSP commands)" : "");
    store(&l->sh->accepting, 0);
    store(&l->sh->capturing, 0);
    if (!amps_stepped(l)) (void)audio_amps_off(l->amps);
    else if (hard || l->off) live_amps_hold(l);
    else (void)live_amps_off(l);
    mon_stop(l);
    if (hard || l->off) {
        plan_drop(&l->splan);
        plan_drop(&l->mplan);
        plan_drop(&l->xplan);
        plan_drop(&l->hplan);
        finish(l, now_ms);
        return;
    }
    /* soft: each plan's undo commands; the owner ticks on until both are down (or stops hard) */
    __atomic_fetch_and(&l->sh->mic_control, ~(uint64_t)MicGraphReleased, __ATOMIC_ACQ_REL);
    l->aborting = 1;
    const int probe_starting = l->spk_state == LiveStarting && l->probe_only;
    if (!probe_starting && l->splan.active && l->splan.seq.state != ArSeqDown && l->splan.seq.state != ArSeqFailed) {
        l->spk_state = LiveStopping;
        l->spk_reason = AudioGuardOwner;
    }
    if (l->mplan.active && l->mplan.seq.state != ArSeqDown && l->mplan.seq.state != ArSeqFailed) {
        l->mic_state = LiveStopping;
        l->mic_reason = AudioGuardOwner;
    }
    /* duplex-hold1: a hold is released by hold_tick once both paths are down (never before the Mic's own undo touched the VA macro) */
    if (!probe_starting && l->spk_state != LiveStopping && l->mic_state != LiveStopping && !l->hold_mask) finish(l, now_ms);
}


void audio_live_sleep(AudioLive *l, uint32_t generation)
{
    if (l->sleeping) return;
    probe_close(l, "cancelled: the system sleeps");
    __atomic_fetch_and(&l->sh->mic_control, ~(uint64_t)MicGraphReleased, __ATOMIC_ACQ_REL);
    mic_window_end(l, "sleep", l->now);
    __atomic_fetch_and(&l->sh->mic_control, ~(uint64_t)MicWindowArmed, __ATOMIC_ACQ_REL);
    l->sleeping=1; l->sleep_quiet=0; l->sleep_generation=generation;
    store(&l->sh->accepting,0); store(&l->sh->capturing,0);
    mon_stop(l);   /* a monitor command in flight completes; nothing more is sent */
    /* Keep receiving outstanding commands, especially MEM_MAP. The stepped
     * speaker plan can then unwind directly, including a partial amp start. */
}

int audio_live_parked(AudioLive *l)
{
    if (!l->sleeping || l->sleep_failed || l->finished || l->off || l->spk_state==LiveOff || l->mic_state==LiveOff ||
        l->splan.seq.undo_errors || l->mplan.seq.undo_errors || l->hold_failed == 2) return -1;
    if (l->parked) return 1;
    /* A prior quiet-stop may have already ACKed STOP/UNMAP. Its old pump
     * bookkeeping is no longer ownership; never clear an active plan. */
    if (l->spk_state==LiveDown && !l->splan.active && (l->splan.seq.state==ArSeqDown || l->splan.seq.state==ArSeqFailed) && !l->splan.in_flight && !l->splan.unsent) {
        l->stream_unsent=0; l->pump.in_flight=0;
    }
    if (l->mic_state==LiveDown && !l->mplan.active && (l->mplan.seq.state==ArSeqDown || l->mplan.seq.state==ArSeqFailed) && !l->mplan.in_flight && !l->mplan.unsent) {
        l->cap_unsent=0; l->cap.in_flight=0;
    }
    if (l->spk_state!=LiveDown || l->mic_state!=LiveDown || l->splan.in_flight || l->mplan.in_flight || plan_busy(&l->xplan) ||
        l->splan.unsent || l->mplan.unsent || l->stream_unsent || l->cap_unsent || l->pump.in_flight || l->cap.in_flight ||
        l->hold_mask || plan_busy(&l->hplan) || l->amp_transition.phase) return 0;
    /* Graph stops, UNMAPs, and plan-owned TDM/VA releases have all ACKed.
     * Preserve configured amps in powered-down mute, not terminal reset. */
    if ((amps_stepped(l) ? l->amps->started != 0 : audio_amps_off(l->amps) != 0) ||
        l->amps->reset_errors || l->amps->off_errors) return -1;
    dma_zero(l,0,AUDIO_DMA_BYTES);
    if (l->ops.tdm_pins && l->ops.tdm_pins(l->ops.ctx,0)) return -1;
    audio_ring_reset(&l->sh->out); audio_ring_reset(&l->sh->in);
    l->parked=1;
    ledger(l,AlPark,0,0,0,0,0);
    return 1;
}

int audio_live_rearm(AudioLive *l)
{
    if (!l->parked || audio_live_parked(l)!=1 || !l->guard || l->guard->state!=AdgRun) return -1;
    if (l->ops.tdm_pins && l->ops.tdm_pins(l->ops.ctx,1)) return -1;
    audio_ring_reset(&l->sh->out); audio_ring_reset(&l->sh->in);
    store(&l->sh->sound,0); store(&l->sh->have_sound,0);
    zero(&l->pump,sizeof l->pump); zero(&l->cap,sizeof l->cap);
    drift_reset(&l->spk_drift); drift_reset(&l->mic_drift);
    l->status_poll_active=0; l->stream_unsent=l->cap_unsent=0;
    l->sleeping=l->parked=0;
    __atomic_store_n(&l->sh->spk_probe, 0u, __ATOMIC_RELEASE);
    if (l->cfg.mic) __atomic_fetch_or(&l->sh->mic_control, MicGraphReleased, __ATOMIC_RELEASE);
    ledger(l,AlRearm,0,0,0,0,0);
    return 0;
}

void audio_live_sleep_fail(AudioLive *l)
{
    probe_close(l, "cancelled: the system sleeps");
    __atomic_fetch_and(&l->sh->mic_control, ~(uint64_t)MicGraphReleased, __ATOMIC_ACQ_REL);
    mic_window_end(l, "sleep-failed", l->now);
    l->sleeping=1; l->sleep_failed=1;
    store(&l->sh->accepting,0); store(&l->sh->capturing,0);
    if (!l->sleep_safe) {
        l->sleep_safe=1;
        if (amps_stepped(l)) live_amps_hold(l);
        else if (audio_amps_off(l->amps)) audio_amps_hold(l->amps);
        l->unmuted=0;
        LOG(l,"sleep-contract1: owner fail-safe mute; uncertain DSP mappings/backing retained");
    }
    /* No DSP abort, unmap, DMA zero, VA access or new acquisition. CPU ready
     * gate + cancellation keep the host alive; a health-fatal still wins. */
}
