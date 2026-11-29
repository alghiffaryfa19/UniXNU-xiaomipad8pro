// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang. All rights reserved.
/*
 * piano-mic-probe: the microphone through the app-level path (AVFoundation: AVAudioRecorder and AVAudioEngine's input node, the
 * route QuickTime Player and Voice Memos take through coreaudiod and its microphone TCC check), not PianoAudio's HAL or driver.
 *
 * Signed ad hoc with com.apple.private.tcc.allow = [kTCCServiceMicrophone] (+ no-container), the pattern of piano-bt-probe: tccd
 * grants an accessing process that holds the entitlement before it looks at the responsible process (an ssh login has no grant
 * and cannot answer a prompt). AMFI runs it only when its CDHash is in the boot's trust cache.
 *
 *   piano-mic-probe --tcc                       the microphone authorization as this process sees it (no prompt)
 *   piano-mic-probe --devices                   HAL input/output devices, the defaults, AVFoundation's audio capture devices
 *   piano-mic-probe --record SECS FILE.wav      AVAudioRecorder, default input, 48 kHz mono 16-bit, then the file's levels
 *   piano-mic-probe --loopback SECS             AVAudioEngine: a 1 kHz tone to the default output while the input is tapped;
 *                                               levels, the tone bin against the floor, a tone-off control, latency
 *   piano-mic-probe --analyze FILE.wav          the same analysis on a WAV file (host tests; a QuickTime/Voice Memos take after
 *                                               afconvert)
 *   options: --tone HZ (1000), --tone-dbfs X (-36, loopback: the calibrated piano-mic-check stimulus level; -18 clipped the
 *            mic), --save FILE.wav (loopback), --dual (loopback: two engines),
 *            --force (record/loopback without the authorization; may raise a prompt), --quiet S0 S1, --window S0 S1,
 *            --tone-start S, --ramp-ms MS (analyze)
 *
 * Output: one `piano-mic-probe STAGE: key=value ...` line per stage on stdout (line buffered); usage errors only on stderr.
 * Exit: 0 pass, 1 framework/file error, 2 usage, 3 not authorized (before any device is opened), 4 no capture (no input
 * buffers, a short file or window), 5 digital silence (what a TCC-denied client receives), 6 analysis below the criteria
 * (tone >= 20 dB above the local floor, tone-window RMS > -50 dBFS, the tone-off control < 10 dB), 7 unreadable WAV.
 */
#import <AVFoundation/AVFoundation.h>
#import <CoreAudio/CoreAudio.h>
#import <Foundation/Foundation.h>
#include <ctype.h>
#include <dlfcn.h>
#include <libproc.h>
#include <mach/mach_time.h>
#include <stdatomic.h>
#include <unistd.h>

#include "mic-analysis.h"

#define VERSION 1
#define P(stage, ...) do { printf("piano-mic-probe %s: ", stage); printf(__VA_ARGS__); printf("\n"); } while (0)

enum { EXIT_PASS = 0, EXIT_ERR = 1, EXIT_USAGE = 2, EXIT_TCC = 3, EXIT_NOCAP = 4, EXIT_SILENT = 5, EXIT_FAIL = 6, EXIT_BADWAV = 7 };

static const double PASS_SNR_DB = 20.0, PASS_RMS_DBFS = -50.0, CONTROL_MAX_DB = 10.0;

/* ---------- small helpers ---------- */

static const char *esc(NSString *s, char *buf, size_t len)
{
    const char *u = s.UTF8String ?: "";
    size_t o = 0;
    for (; *u && o + 4 < len; u++) {
        unsigned char c = (unsigned char)*u;
        if (isalnum(c) || strchr("._:/-+", c)) buf[o++] = (char)c;
        else o += (size_t)snprintf(buf + o, len - o, "%%%02X", c);
    }
    buf[o] = 0;
    if (!o) snprintf(buf, len, "-");
    return buf;
}

static void fourcc(UInt32 v, char out[8])
{
    char c[4] = {(char)(v >> 24), (char)(v >> 16), (char)(v >> 8), (char)v};
    for (int i = 0; i < 4; i++) out[i] = isalnum((unsigned char)c[i]) ? c[i] : '_';
    out[4] = 0;
}

static double host_ticks_per_sec(void)
{
    static double tps;
    if (!tps) {
        mach_timebase_info_data_t tb;
        mach_timebase_info(&tb);
        tps = 1e9 * tb.denom / tb.numer;
    }
    return tps;
}

static double now_s(void) { return mach_absolute_time() / host_ticks_per_sec(); }

static void pump(double seconds)
{
    [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode beforeDate:[NSDate dateWithTimeIntervalSinceNow:seconds]];
}

static void process_line(const char *mode)
{
    pid_t (*resp)(pid_t) = (pid_t (*)(pid_t))dlsym(RTLD_DEFAULT, "responsibility_get_pid_responsible_for_pid");
    pid_t rp = resp ? resp(getpid()) : -1;
    char path[PROC_PIDPATHINFO_MAXSIZE] = "", rname[256] = "unknown";
    if (rp > 0 && proc_pidpath(rp, path, sizeof path) > 0) {
        const char *b = strrchr(path, '/');
        snprintf(rname, sizeof rname, "%s", b ? b + 1 : path);
    }
    char e[512];
    P("probe", "version=%d mode=%s uid=%u euid=%u pid=%d ppid=%d responsible_pid=%d responsible=%s", VERSION, mode, getuid(),
      geteuid(), getpid(), getppid(), rp, esc(@(rname), e, sizeof e));
}

/* ---------- CoreAudio properties ---------- */

static OSStatus get_prop(AudioObjectID obj, AudioObjectPropertySelector sel, AudioObjectPropertyScope scope,
                         AudioObjectPropertyElement el, void *data, UInt32 size)
{
    AudioObjectPropertyAddress a = {sel, scope, el};
    UInt32 s = size;
    return AudioObjectGetPropertyData(obj, &a, 0, NULL, &s, data);
}

static AudioObjectID default_device(AudioObjectPropertySelector sel)
{
    AudioObjectID d = kAudioObjectUnknown;
    get_prop(kAudioObjectSystemObject, sel, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain, &d, sizeof d);
    return d;
}

static NSString *dev_string(AudioObjectID dev, AudioObjectPropertySelector sel)
{
    CFStringRef s = NULL;
    if (get_prop(dev, sel, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain, &s, sizeof s) || !s) return @"";
    return CFBridgingRelease(s);
}

static UInt32 dev_u32(AudioObjectID dev, AudioObjectPropertySelector sel, AudioObjectPropertyScope scope)
{
    UInt32 v = 0;
    get_prop(dev, sel, scope, kAudioObjectPropertyElementMain, &v, sizeof v);
    return v;
}

static double dev_rate(AudioObjectID dev)
{
    Float64 r = 0;
    get_prop(dev, kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain, &r,
             sizeof r);
    return r;
}

static UInt32 dev_channels(AudioObjectID dev, AudioObjectPropertyScope scope)
{
    AudioObjectPropertyAddress a = {kAudioDevicePropertyStreamConfiguration, scope, kAudioObjectPropertyElementMain};
    UInt32 size = 0, ch = 0;
    if (AudioObjectGetPropertyDataSize(dev, &a, 0, NULL, &size) || size < sizeof(AudioBufferList)) return 0;
    AudioBufferList *l = malloc(size);
    if (l && !AudioObjectGetPropertyData(dev, &a, 0, NULL, &size, l))
        for (UInt32 i = 0; i < l->mNumberBuffers; i++) ch += l->mBuffers[i].mNumberChannels;
    free(l);
    return ch;
}

static UInt32 stream_latency(AudioObjectID dev, AudioObjectPropertyScope scope)
{
    AudioObjectPropertyAddress a = {kAudioDevicePropertyStreams, scope, kAudioObjectPropertyElementMain};
    UInt32 size = 0;
    AudioStreamID st = kAudioObjectUnknown;
    if (AudioObjectGetPropertyDataSize(dev, &a, 0, NULL, &size) || size < sizeof st) return 0;
    AudioStreamID *all = malloc(size);
    if (all && !AudioObjectGetPropertyData(dev, &a, 0, NULL, &size, all) && size >= sizeof st) st = all[0];   /* the first stream */
    free(all);
    return st ? dev_u32(st, kAudioStreamPropertyLatency, kAudioObjectPropertyScopeGlobal) : 0;
}

/* Volume scalar and mute of the main element, else element 1. */
static void dev_volume(AudioObjectID dev, AudioObjectPropertyScope scope, float *vol, int *mute)
{
    *vol = -1;
    *mute = -1;
    for (UInt32 el = 0; el <= 1 && *vol < 0; el++) {
        Float32 v;
        if (!get_prop(dev, kAudioDevicePropertyVolumeScalar, scope, el, &v, sizeof v)) *vol = v;
    }
    for (UInt32 el = 0; el <= 1 && *mute < 0; el++) {
        UInt32 m;
        if (!get_prop(dev, kAudioDevicePropertyMute, scope, el, &m, sizeof m)) *mute = (int)m;
    }
}

/* "<dir>_dev=ID <dir>_name= <dir>_uid= <dir>_rate= <dir>_ch= <dir>_latency_frames= <dir>_safety_frames= <dir>_stream_latency=
 *  <dir>_buffer_frames= <dir>_volume= <dir>_mute=" for the default input or output; returns the device's total latency in s. */
static double default_line(const char *stage, int input)
{
    AudioObjectID d = default_device(input ? kAudioHardwarePropertyDefaultInputDevice : kAudioHardwarePropertyDefaultOutputDevice);
    AudioObjectPropertyScope sc = input ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput;
    const char *dir = input ? "in" : "out";
    char n[256], u[256];
    UInt32 lat = dev_u32(d, kAudioDevicePropertyLatency, sc), saf = dev_u32(d, kAudioDevicePropertySafetyOffset, sc);
    UInt32 sl = stream_latency(d, sc), bf = dev_u32(d, kAudioDevicePropertyBufferFrameSize, sc);
    float vol;
    int mute;
    dev_volume(d, sc, &vol, &mute);
    double rate = dev_rate(d);
    P(stage, "%s_dev=%u %s_name=%s %s_uid=%s %s_rate=%.0f %s_ch=%u %s_latency_frames=%u %s_safety_frames=%u %s_stream_latency=%u "
      "%s_buffer_frames=%u %s_volume=%.3f %s_mute=%d", dir, d, dir, esc(dev_string(d, kAudioObjectPropertyName), n, sizeof n), dir,
      esc(dev_string(d, kAudioDevicePropertyDeviceUID), u, sizeof u), dir, rate, dir, dev_channels(d, sc), dir, lat, dir, saf, dir,
      sl, dir, bf, dir, vol, dir, mute);
    return rate > 0 ? (lat + saf + sl + bf) / rate : 0;
}

/* ---------- TCC as this process sees it (preflight only: never requests, never prompts) ---------- */

static long tcc_line(const char *stage, const char *when)
{
    AVAuthorizationStatus s = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio];
    char rp[8] = "na";
    if (@available(macOS 14.0, *)) fourcc((UInt32)AVAudioApplication.sharedInstance.recordPermission, rp);
    P(stage, "tcc_when=%s av_authorization=%ld authorized=%d record_permission=%s", when, (long)s,
      s == AVAuthorizationStatusAuthorized, rp);
    return (long)s;
}

static int mode_tcc(void)
{
    long s = tcc_line("tcc", "now");
    P("tcc", "complete=1 pass=%d", s == AVAuthorizationStatusAuthorized);
    return s == AVAuthorizationStatusAuthorized ? EXIT_PASS : EXIT_TCC;
}

/* ---------- --devices ---------- */

static int mode_devices(void)
{
    AudioObjectID din = default_device(kAudioHardwarePropertyDefaultInputDevice);
    AudioObjectID dout = default_device(kAudioHardwarePropertyDefaultOutputDevice);
    AudioObjectID dsys = default_device(kAudioHardwarePropertyDefaultSystemOutputDevice);
    AudioObjectPropertyAddress a = {kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    UInt32 size = 0;
    AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &a, 0, NULL, &size);
    UInt32 count = size / sizeof(AudioObjectID);
    AudioObjectID *ids = calloc(count ? count : 1, sizeof(AudioObjectID));
    if (count && AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, &size, ids)) count = 0;
    char n[256], u[256], t[8];
    for (UInt32 i = 0; i < count; i++) {
        AudioObjectID d = ids[i];
        fourcc(dev_u32(d, kAudioDevicePropertyTransportType, kAudioObjectPropertyScopeGlobal), t);
        P("devices", "device=1 id=%u name=%s uid=%s in_ch=%u out_ch=%u rate=%.0f transport=%s alive=%u running=%u default_in=%d "
          "default_out=%d default_system=%d", d, esc(dev_string(d, kAudioObjectPropertyName), n, sizeof n),
          esc(dev_string(d, kAudioDevicePropertyDeviceUID), u, sizeof u), dev_channels(d, kAudioObjectPropertyScopeInput),
          dev_channels(d, kAudioObjectPropertyScopeOutput), dev_rate(d), t,
          dev_u32(d, kAudioDevicePropertyDeviceIsAlive, kAudioObjectPropertyScopeGlobal),
          dev_u32(d, kAudioDevicePropertyDeviceIsRunningSomewhere, kAudioObjectPropertyScopeGlobal), d == din, d == dout, d == dsys);
    }
    free(ids);
    default_line("devices", 1);
    default_line("devices", 0);
    NSArray<AVCaptureDevice *> *av = @[];
    if (@available(macOS 14.0, *)) {
        AVCaptureDeviceDiscoverySession *ds = [AVCaptureDeviceDiscoverySession
            discoverySessionWithDeviceTypes:@[AVCaptureDeviceTypeMicrophone, AVCaptureDeviceTypeExternal]
                                  mediaType:AVMediaTypeAudio position:AVCaptureDevicePositionUnspecified];
        av = ds.devices;
    }
    for (AVCaptureDevice *c in av)
        P("devices", "av_device=1 unique_id=%s name=%s connected=%d", esc(c.uniqueID, u, sizeof u), esc(c.localizedName, n, sizeof n),
          c.connected);
    AVCaptureDevice *def = [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeAudio];
    NSString *halUID = dev_string(din, kAudioDevicePropertyDeviceUID);
    UInt32 inCh = din ? dev_channels(din, kAudioObjectPropertyScopeInput) : 0;
    UInt32 outCh = dout ? dev_channels(dout, kAudioObjectPropertyScopeOutput) : 0;
    int pass = din && inCh && dout && outCh;
    P("devices", "complete=1 pass=%d count=%u default_in=%u default_in_ch=%u default_out=%u default_out_ch=%u av_devices=%lu "
      "av_default_uid=%s av_default_is_hal_default=%d", pass, count, din, inCh, dout, outCh, (unsigned long)av.count,
      esc(def.uniqueID, u, sizeof u), def && [def.uniqueID isEqualToString:halUID]);
    return pass ? EXIT_PASS : EXIT_NOCAP;
}

/* ---------- analysis lines (shared by record, loopback and analyze) ---------- */

static void level_line(const char *stage, const char *window, const float *x, size_t n, double rate, mpa_level *lv)
{
    mpa_levels(x, n, lv);
    P(stage, "window=%s frames=%zu seconds=%.3f rms_dbfs=%.1f peak_dbfs=%.1f dc=%.5f zero_pct=%.2f clip_pct=%.3f", window, n,
      rate > 0 ? n / rate : 0, lv->rms_dbfs, lv->peak_dbfs, lv->dc, lv->zero_pct, lv->clip_pct);
}

static int spectrum_line(const char *stage, const char *window, const float *x, size_t n, double rate, double f0, mpa_tone *t)
{
    int rc = mpa_tone_snr(x, n, rate, f0, t);
    P(stage, "window=%s f0=%.0f segments=%d nfft=%d bin_hz=%.2f tone_bin_db=%.1f floor_db=%.1f snr_db=%.1f tone_dbfs=%.1f "
      "peak_hz=%.1f peak_db=%.1f wide_floor_db=%.1f", window, f0, t->segments, t->nfft, t->bin_hz, t->tone_bin_db, t->floor_db,
      t->snr_db, t->tone_dbfs, t->peak_hz, t->peak_db, t->wide_floor_db);
    return rc;
}

static size_t clampz(double v, size_t n) { return v <= 0 ? 0 : v >= (double)n ? n : (size_t)v; }

/* The verdict of a tone measurement; reason names the first criterion that failed. */
static int tone_verdict(const mpa_tone *tone, const mpa_level *lv, int have_control, const mpa_tone *control, const char **reason)
{
    if (lv->zero_pct >= 99.9) { *reason = "digital_silence"; return EXIT_SILENT; }
    if (tone->segments == 0) { *reason = "tone_window_short"; return EXIT_NOCAP; }
    if (have_control && control->segments == 0) { *reason = "control_window_short"; return EXIT_NOCAP; }
    if (tone->snr_db < PASS_SNR_DB) { *reason = "tone_below_floor"; return EXIT_FAIL; }
    if (lv->rms_dbfs <= PASS_RMS_DBFS) { *reason = "rms_too_low"; return EXIT_FAIL; }
    if (have_control && control->snr_db >= CONTROL_MAX_DB) { *reason = "control_has_tone"; return EXIT_FAIL; }
    *reason = "ok";
    return EXIT_PASS;
}

/* ---------- --analyze FILE.wav ---------- */

typedef struct {
    double f0, tone_dbfs, ramp_ms, q0, q1, w0, w1, tone_start;
    int have_quiet, have_window, have_tone_start, dual, force;
    const char *save;
} opts_t;

static int mode_analyze(const char *path, const opts_t *o)
{
    mpa_wav w;
    char err[128];
    if (mpa_wav_read(path, &w, err, sizeof err)) {
        P("analyze", "read=0 error=%s", err);
        P("analyze", "complete=1 pass=0 reason=bad_wav");
        return EXIT_BADWAV;
    }
    char chs[160] = "";
    for (int c = 0, o2 = 0; c < w.channels && c < MPA_MAX_CH; c++)
        o2 += snprintf(chs + o2, sizeof chs - (size_t)o2, "%s%.1f", c ? "," : "", w.ch_rms_dbfs[c]);
    P("analyze", "read=1 frames=%zu rate=%.0f channels=%d bits=%d float=%d format_tag=%d data_clamped=%d duration_s=%.3f "
      "ch_rms_dbfs=%s", w.frames, w.rate, w.channels, w.bits, w.is_float, w.format_tag, w.data_clamped, w.frames / w.rate, chs);
    mpa_level all, lv;
    level_line("analyze", "all", w.x, w.frames, w.rate, &all);
    size_t a = o->have_window ? clampz(o->w0 * w.rate, w.frames) : 0, b = o->have_window ? clampz(o->w1 * w.rate, w.frames) : w.frames;
    if (b < a) b = a;
    level_line("analyze", "tone", w.x + a, b - a, w.rate, &lv);
    mpa_tone tone, ctl;
    memset(&ctl, 0, sizeof ctl);
    spectrum_line("analyze", "tone", w.x + a, b - a, w.rate, o->f0, &tone);
    size_t qa = 0, qb = 0;
    if (o->have_quiet) {
        qa = clampz(o->q0 * w.rate, w.frames);
        qb = clampz(o->q1 * w.rate, w.frames);
        if (qb < qa) qb = qa;
        mpa_level ql;
        level_line("analyze", "quiet", w.x + qa, qb - qa, w.rate, &ql);
        spectrum_line("analyze", "quiet", w.x + qa, qb - qa, w.rate, o->f0, &ctl);
    }
    if (o->have_tone_start) {
        size_t ts = clampz(o->tone_start * w.rate, w.frames);
        size_t from = clampz((o->tone_start - 0.05) * w.rate, w.frames), to = clampz((o->tone_start + 0.6) * w.rate, w.frames);
        mpa_onset on;
        mpa_find_onset(w.x, w.frames, w.rate, o->f0, from, to, a, b, qa, qb, &on);
        double lat = on.found ? (on.onset_frame - (double)ts) / w.rate * 1000.0 - o->ramp_ms / 2.0 : 0;
        P("analyze", "onset=%d onset_s=%.4f latency_ms=%.1f steady_amp_db=%.1f quiet_amp_db=%.1f contrast_db=%.1f", on.found,
          on.found ? on.onset_frame / w.rate : -1.0, lat, on.steady_amp_db, on.quiet_amp_db, on.contrast_db);
    }
    const char *reason;
    int rc = tone_verdict(&tone, &lv, o->have_quiet, &ctl, &reason);
    P("analyze", "complete=1 pass=%d reason=%s snr_db=%.1f tone_rms_dbfs=%.1f control_snr_db=%.1f peak_hz=%.1f", rc == EXIT_PASS,
      reason, tone.snr_db, lv.rms_dbfs, o->have_quiet ? ctl.snr_db : 0.0, tone.peak_hz);
    free(w.x);
    return rc;
}

/* ---------- --record SECS FILE.wav (AVAudioRecorder) ---------- */

@interface RecDelegate : NSObject <AVAudioRecorderDelegate>
@property(atomic) BOOL finished, success;
@property(atomic, strong) NSError *encodeError;
@end

@implementation RecDelegate
- (void)audioRecorderDidFinishRecording:(AVAudioRecorder *)recorder successfully:(BOOL)flag
{
    (void)recorder;
    self.success = flag;
    self.finished = YES;
}
- (void)audioRecorderEncodeErrorDidOccur:(AVAudioRecorder *)recorder error:(NSError *)error
{
    (void)recorder;
    self.encodeError = error;
}
@end

static int mode_record(double secs, const char *path, const opts_t *o)
{
    default_line("record", 1);
    long auth = tcc_line("record", "before");
    if (auth != AVAuthorizationStatusAuthorized && !o->force) {
        P("record", "complete=1 pass=0 reason=tcc_not_authorized av_authorization=%ld opened_device=0", auth);
        return EXIT_TCC;
    }
    NSURL *url = [NSURL fileURLWithPath:@(path)];
    [[NSFileManager defaultManager] removeItemAtURL:url error:nil];
    NSDictionary *settings = @{AVAudioFileTypeKey: @(kAudioFileWAVEType), AVFormatIDKey: @(kAudioFormatLinearPCM),
                               AVSampleRateKey: @48000.0, AVNumberOfChannelsKey: @1,
                               AVLinearPCMBitDepthKey: @16, AVLinearPCMIsFloatKey: @NO, AVLinearPCMIsBigEndianKey: @NO,
                               AVLinearPCMIsNonInterleaved: @NO};
    NSError *err = nil;
    AVAudioRecorder *rec = [[AVAudioRecorder alloc] initWithURL:url settings:settings error:&err];
    char e1[256], e2[512];
    if (!rec) {
        P("record", "init=0 error_domain=%s error_code=%ld", esc(err.domain, e1, sizeof e1), (long)err.code);
        P("record", "complete=1 pass=0 reason=recorder_init_failed");
        return EXIT_ERR;
    }
    RecDelegate *d = [RecDelegate new];
    rec.delegate = d;
    rec.meteringEnabled = YES;
    BOOL prepared = [rec prepareToRecord];
    double t0 = now_s();
    BOOL started = [rec recordForDuration:secs];
    P("record", "start=1 prepared=%d started=%d recording=%d file_rate=%.0f file_channels=%u path=%s", prepared, started,
      rec.recording, rec.format.sampleRate, (unsigned)rec.format.channelCount, esc(@(path), e2, sizeof e2));
    if (!started) {
        P("record", "complete=1 pass=0 reason=record_did_not_start");
        return EXIT_ERR;
    }
    NSTimer *keep = [NSTimer scheduledTimerWithTimeInterval:3600 repeats:YES block:^(NSTimer *t) { (void)t; }];
    int next = 1;
    while (!d.finished && now_s() - t0 < secs + 5) {
        pump(0.05);
        if (now_s() - t0 >= next && next <= (int)secs) {
            [rec updateMeters];
            P("record", "t_s=%d current_time=%.2f recording=%d avg_db=%.1f peak_db=%.1f", next, rec.currentTime, rec.recording,
              [rec averagePowerForChannel:0], [rec peakPowerForChannel:0]);
            next++;
        }
    }
    if (rec.recording) [rec stop];
    for (double t1 = now_s(); !d.finished && now_s() - t1 < 2;) pump(0.05);
    [keep invalidate];
    P("record", "stopped=1 finished=%d successfully=%d encode_error=%ld elapsed_s=%.2f", d.finished, d.success,
      d.encodeError ? (long)d.encodeError.code : 0L, now_s() - t0);
    tcc_line("record", "after");
    mpa_wav w;
    char err2[128];
    if (mpa_wav_read(path, &w, err2, sizeof err2)) {
        P("record", "read=0 error=%s", err2);
        P("record", "complete=1 pass=0 reason=file_unreadable");
        return EXIT_NOCAP;
    }
    P("record", "read=1 frames=%zu rate=%.0f channels=%d bits=%d duration_s=%.3f", w.frames, w.rate, w.channels, w.bits,
      w.frames / w.rate);
    mpa_level lv;
    mpa_tone t;
    level_line("record", "all", w.x, w.frames, w.rate, &lv);
    size_t skip = clampz(0.2 * w.rate, w.frames);   /* the recorder's start transient */
    mpa_level body;
    level_line("record", "body", w.x + skip, w.frames - skip, w.rate, &body);
    spectrum_line("record", "body", w.x + skip, w.frames - skip, w.rate, o->f0, &t);
    const char *reason = "ok";
    int rc = EXIT_PASS;
    if (w.frames < 0.9 * secs * w.rate) { reason = "file_short"; rc = EXIT_NOCAP; }
    else if (lv.zero_pct >= 99.9) { reason = "digital_silence_like_tcc_denial"; rc = EXIT_SILENT; }
    else if (lv.zero_pct >= 50 || body.rms_dbfs <= -70) { reason = "near_silent"; rc = EXIT_SILENT; }
    P("record", "complete=1 pass=%d reason=%s frames=%zu rms_dbfs=%.1f zero_pct=%.2f peak_hz=%.1f", rc == EXIT_PASS, reason,
      w.frames, body.rms_dbfs, lv.zero_pct, t.peak_hz);
    free(w.x);
    return rc;
}

/* ---------- --loopback SECS (AVAudioEngine) ---------- */

#define LB_MAXBUF 32768

typedef struct {
    /* render thread */
    double out_rate, phase, phase_inc, amp, ticks_per_frame_out;
    uint64_t rendered, tone_start, tone_end, ramp;
    uint64_t tone_start_host;
    double tone_start_sample_time;
    _Atomic int tone_host_valid, tone_rendered;
    _Atomic uint64_t render_calls;
    /* tap thread */
    float *cap;
    size_t cap_len, cap_cap;
    double in_rate;
    uint32_t in_channels;
    uint64_t buf_host[LB_MAXBUF];
    size_t buf_start[LB_MAXBUF], nbuf;
    double next_sample_time, ch_ss[MPA_MAX_CH];
    int have_prev;
    _Atomic uint64_t in_buffers, in_frames, gaps, gap_frames, host_invalid, dropped;
    _Atomic int config_changes;
} lb_state;

static lb_state *LB;

static double host_of_frame(const lb_state *s, double k)
{
    size_t lo = 0, hi = s->nbuf;
    while (hi - lo > 1) {
        size_t mid = (lo + hi) / 2;
        if ((double)s->buf_start[mid] <= k) lo = mid; else hi = mid;
    }
    return (double)s->buf_host[lo] + (k - (double)s->buf_start[lo]) * host_ticks_per_sec() / s->in_rate;
}

static double frame_of_host(const lb_state *s, double host)
{
    size_t lo = 0, hi = s->nbuf;
    while (hi - lo > 1) {
        size_t mid = (lo + hi) / 2;
        if ((double)s->buf_host[mid] <= host) lo = mid; else hi = mid;
    }
    return (double)s->buf_start[lo] + (host - (double)s->buf_host[lo]) / host_ticks_per_sec() * s->in_rate;
}

/* 0 ran; -1 the engine did not start; -2 no input buffers in the first 0.8 s; 4 the input format is unusable; 5 dry (tests). */
static int run_engines(lb_state *s, int dual, double secs, const opts_t *o)
{
    const char *topo = dual ? "dual" : "single";
    AVAudioEngine *eo = [AVAudioEngine new], *ei = dual ? [AVAudioEngine new] : eo;
    AVAudioInputNode *in = ei.inputNode;
    AVAudioFormat *inFmt = [in outputFormatForBus:0];
    AVAudioMixerNode *mix = eo.mainMixerNode;
    double outRate = [eo.outputNode outputFormatForBus:0].sampleRate;
    if (outRate <= 0) outRate = [mix outputFormatForBus:0].sampleRate;
    P("loopback", "topology=%s in_rate=%.0f in_channels=%u in_interleaved=%d out_rate=%.0f out_channels=%u", topo, inFmt.sampleRate,
      (unsigned)inFmt.channelCount, inFmt.interleaved, outRate, (unsigned)[eo.outputNode outputFormatForBus:0].channelCount);
    if (inFmt.sampleRate <= 0 || inFmt.channelCount == 0 || outRate <= 0) {
        P("loopback", "format_invalid=1 topology=%s", topo);
        return 4;
    }
    s->in_rate = inFmt.sampleRate;
    s->in_channels = inFmt.channelCount;
    s->cap_cap = (size_t)((secs + 2) * s->in_rate);
    s->cap = calloc(s->cap_cap, sizeof(float));
    if (!s->cap) return -1;
    s->out_rate = outRate;
    s->ticks_per_frame_out = host_ticks_per_sec() / outRate;
    s->phase_inc = 2 * M_PI * o->f0 / outRate;
    s->amp = pow(10.0, o->tone_dbfs / 20.0);
    s->tone_start = (uint64_t)(1.5 * outRate);
    s->tone_end = (uint64_t)((secs - 0.25) * outRate);
    s->ramp = (uint64_t)(0.005 * outRate);
    [in installTapOnBus:0 bufferSize:4800 format:inFmt block:^(AVAudioPCMBuffer *buf, AVAudioTime *when) {
        lb_state *t = LB;
        AVAudioFrameCount n = buf.frameLength;
        float *const *chd = buf.floatChannelData;
        if (!chd || !n) return;
        if (t->nbuf < LB_MAXBUF) {
            t->buf_start[t->nbuf] = t->cap_len;
            t->buf_host[t->nbuf] = when.hostTimeValid ? when.hostTime : 0;
            t->nbuf++;
        }
        if (!when.hostTimeValid) atomic_fetch_add(&t->host_invalid, 1);
        if (when.sampleTimeValid) {
            double st = (double)when.sampleTime;
            if (t->have_prev && fabs(st - t->next_sample_time) > 0.5) {
                atomic_fetch_add(&t->gaps, 1);
                atomic_fetch_add(&t->gap_frames, (uint64_t)fabs(st - t->next_sample_time));
            }
            t->next_sample_time = st + n;
            t->have_prev = 1;
        }
        for (AVAudioChannelCount c = 0; c < buf.format.channelCount && c < MPA_MAX_CH; c++)
            for (AVAudioFrameCount i = 0; i < n; i++) t->ch_ss[c] += (double)chd[c][i] * chd[c][i];
        size_t room = t->cap_cap - t->cap_len, k = n < room ? n : room;
        memcpy(t->cap + t->cap_len, chd[0], k * sizeof(float));
        t->cap_len += k;
        if (k < n) atomic_fetch_add(&t->dropped, n - k);
        atomic_fetch_add(&t->in_buffers, 1);
        atomic_fetch_add(&t->in_frames, n);
    }];
    AVAudioFormat *srcFmt = [[AVAudioFormat alloc] initStandardFormatWithSampleRate:outRate channels:1];
    AVAudioSourceNode *src = [[AVAudioSourceNode alloc] initWithFormat:srcFmt
        renderBlock:^OSStatus(BOOL *silence, const AudioTimeStamp *ts, AVAudioFrameCount n, AudioBufferList *abl) {
            lb_state *t = LB;
            float *o0 = abl->mBuffers[0].mData;
            for (AVAudioFrameCount i = 0; i < n; i++) {
                uint64_t f = t->rendered + i;
                float v = 0;
                if (f >= t->tone_start && f < t->tone_end) {
                    if (f == t->tone_start) {
                        if (ts->mFlags & kAudioTimeStampHostTimeValid) {
                            t->tone_start_host = ts->mHostTime + (uint64_t)(i * t->ticks_per_frame_out);
                            atomic_store(&t->tone_host_valid, 1);
                        }
                        t->tone_start_sample_time = (ts->mFlags & kAudioTimeStampSampleTimeValid) ? ts->mSampleTime + i : -1;
                        atomic_store(&t->tone_rendered, 1);
                    }
                    uint64_t a = f - t->tone_start, b = t->tone_end - 1 - f;
                    double g = a < t->ramp ? 0.5 * (1 - cos(M_PI * a / t->ramp)) : b < t->ramp ? 0.5 * (1 - cos(M_PI * b / t->ramp)) : 1;
                    v = (float)(t->amp * g * sin(t->phase));
                    t->phase += t->phase_inc;
                    if (t->phase > 2 * M_PI) t->phase -= 2 * M_PI;
                }
                o0[i] = v;
            }
            for (UInt32 b = 1; b < abl->mNumberBuffers; b++) memcpy(abl->mBuffers[b].mData, o0, n * sizeof(float));
            t->rendered += n;
            atomic_fetch_add(&t->render_calls, 1);
            *silence = NO;
            return noErr;
        }];
    [eo attachNode:src];
    [eo connect:src to:mix format:srcFmt];
    mix.outputVolume = 1.0;
    NSMutableArray *observers = [NSMutableArray array];
    for (AVAudioEngine *e in dual ? @[eo, ei] : @[eo])
        [observers addObject:[[NSNotificationCenter defaultCenter] addObserverForName:AVAudioEngineConfigurationChangeNotification
                                                                               object:e queue:nil usingBlock:^(NSNotification *nt) {
            (void)nt;
            atomic_fetch_add(&LB->config_changes, 1);
        }]];
    NSError *err = nil;
    BOOL ok = YES;
    char e1[256];
#ifdef PIANO_MIC_PROBE_DRY
    /* Host tests only (never in the shipped build): the graph and AudioUnitInitialize, no IO started, nothing captured or played. */
    [ei prepare];
    if (dual) [eo prepare];
    P("loopback", "dry=1 topology=%s prepared=1 src_rate=%.0f", topo, srcFmt.sampleRate);
    [in removeTapOnBus:0];
    for (id ob in observers) [[NSNotificationCenter defaultCenter] removeObserver:ob];
    return 5;
#endif
    if (dual) {
        [ei prepare];
        ok = [ei startAndReturnError:&err];
    }
    if (ok) {
        [eo prepare];
        ok = [eo startAndReturnError:&err];
    }
    if (!ok) {
        P("loopback", "start=0 topology=%s error_domain=%s error_code=%ld", topo, esc(err.domain, e1, sizeof e1), (long)err.code);
        [in removeTapOnBus:0];
        [ei stop];
        [eo stop];
        for (id ob in observers) [[NSNotificationCenter defaultCenter] removeObserver:ob];
        return -1;
    }
    double t0 = now_s();
    P("loopback", "start=1 topology=%s tone_hz=%.0f tone_dbfs=%.1f tone_start_s=1.500 tone_end_s=%.3f", topo, o->f0, o->tone_dbfs,
      secs - 0.25);
    int next = 1, rc = 0;
    NSTimer *keep = [NSTimer scheduledTimerWithTimeInterval:3600 repeats:YES block:^(NSTimer *t) { (void)t; }];
    while (now_s() - t0 < secs) {
        pump(0.05);
        double el = now_s() - t0;
        if (el > 0.8 && atomic_load(&s->in_buffers) == 0) {
            P("loopback", "no_input_buffers_after_s=0.8 topology=%s render_calls=%llu", topo,
              (unsigned long long)atomic_load(&s->render_calls));
            rc = -2;
            break;
        }
        if (el >= next) {
            P("loopback", "t_s=%d in_buffers=%llu in_frames=%llu render_calls=%llu tone=%d gaps=%llu config_changes=%d", next,
              (unsigned long long)atomic_load(&s->in_buffers), (unsigned long long)atomic_load(&s->in_frames),
              (unsigned long long)atomic_load(&s->render_calls), atomic_load(&s->tone_rendered),
              (unsigned long long)atomic_load(&s->gaps), atomic_load(&s->config_changes));
            next++;
        }
    }
    [keep invalidate];
    [eo stop];
    if (dual) [ei stop];
    [in removeTapOnBus:0];
    for (id ob in observers) [[NSNotificationCenter defaultCenter] removeObserver:ob];
    atomic_thread_fence(memory_order_seq_cst);
    return rc;
}

static int mode_loopback(double secs, const opts_t *o)
{
    double in_lat = default_line("loopback", 1), out_lat = default_line("loopback", 0);
    long auth = tcc_line("loopback", "before");
#ifdef PIANO_MIC_PROBE_DRY
    (void)auth;
#else
    if (auth != AVAuthorizationStatusAuthorized && !o->force) {
        P("loopback", "complete=1 pass=0 reason=tcc_not_authorized av_authorization=%ld opened_device=0", auth);
        return EXIT_TCC;
    }
#endif
    lb_state *s = NULL;
    int topologies[2] = {o->dual, 1}, ntop = o->dual ? 1 : 2, r = -1, used = o->dual;
    for (int i = 0; i < ntop; i++) {
        if (s) { free(s->cap); free(s); }
        s = calloc(1, sizeof *s);
        if (!s) return EXIT_ERR;
        LB = s;
        used = topologies[i];
        @try {
            r = run_engines(s, used, secs, o);
        } @catch (NSException *ex) {
            char e1[256];
            P("loopback", "exception=1 topology=%s name=%s", used ? "dual" : "single", esc(ex.name, e1, sizeof e1));
            r = -1;
        }
        if (r == 0 || r == 4 || r == 5) break;
        if (i + 1 < ntop) P("loopback", "retry=1 next_topology=dual reason=%s", r == -1 ? "start_failed" : "no_input_buffers");
    }
    tcc_line("loopback", "after");
    if (r == 5) {
        P("loopback", "complete=1 pass=1 dry=1 topology=%s", used ? "dual" : "single");
        free(s->cap);
        free(s);
        return EXIT_PASS;
    }
    if (r != 0) {
        P("loopback", "complete=1 pass=0 reason=%s topology=%s", r == -1 ? "engine_start_failed" : "no_input", used ? "dual" : "single");
        int code = r == -1 ? EXIT_ERR : EXIT_NOCAP;
        free(s->cap);
        free(s);
        return code;
    }
    char chs[160] = "";
    for (uint32_t c = 0, o2 = 0; c < s->in_channels && c < MPA_MAX_CH; c++)
        o2 += (uint32_t)snprintf(chs + o2, sizeof chs - o2, "%s%.1f", c ? "," : "",
                                 s->cap_len ? mpa_db20(sqrt(s->ch_ss[c] / (double)atomic_load(&s->in_frames))) : -300.0);
    int host_ok = atomic_load(&s->tone_host_valid) && s->nbuf > 0 && s->buf_host[0] && !atomic_load(&s->host_invalid);
    P("loopback", "captured=1 frames=%zu in_buffers=%llu in_gaps=%llu gap_frames=%llu dropped=%llu host_time_valid=%d tone_rendered=%d "
      "config_changes=%d ch_rms_dbfs=%s", s->cap_len, (unsigned long long)atomic_load(&s->in_buffers),
      (unsigned long long)atomic_load(&s->gaps), (unsigned long long)atomic_load(&s->gap_frames),
      (unsigned long long)atomic_load(&s->dropped), host_ok, atomic_load(&s->tone_rendered), atomic_load(&s->config_changes), chs);
    /* Windows in capture frames: by host time (the tap's and the render block's timestamps), else by frame counts. */
    double R = s->in_rate, tone_len_s = (double)(s->tone_end - s->tone_start) / s->out_rate, ts;
    const char *source;
    if (host_ok) {
        ts = frame_of_host(s, (double)s->tone_start_host);
        source = "hosttime";
    } else {
        ts = 1.5 * R;
        source = "frames";
    }
    size_t n = s->cap_len;
    size_t qa = clampz(0.15 * R, n), qb = clampz(ts - 0.05 * R, n);
    size_t ta = clampz(ts + 0.30 * R, n), tb = clampz(ts + (tone_len_s - 0.02) * R, n);
    if (qb < qa) qb = qa;
    if (tb < ta) tb = ta;
    P("loopback", "windows=1 source=%s quiet_s=%.3f-%.3f tone_s=%.3f-%.3f tone_start_s=%.4f", source, qa / R, qb / R, ta / R, tb / R,
      ts / R);
    mpa_level all, ql, tl;
    mpa_tone tone, ctl;
    level_line("loopback", "all", s->cap, n, R, &all);
    level_line("loopback", "quiet", s->cap + qa, qb - qa, R, &ql);
    level_line("loopback", "tone", s->cap + ta, tb - ta, R, &tl);
    spectrum_line("loopback", "quiet", s->cap + qa, qb - qa, R, o->f0, &ctl);
    spectrum_line("loopback", "tone", s->cap + ta, tb - ta, R, o->f0, &tone);
    mpa_onset on;
    mpa_find_onset(s->cap, n, R, o->f0, clampz(ts - 0.05 * R, n), clampz(ts + 0.6 * R, n), ta, tb, qa, qb, &on);
    double lat = -1;
    if (on.found) {
        if (host_ok) lat = (host_of_frame(s, on.onset_frame) - (double)s->tone_start_host) / host_ticks_per_sec() * 1000.0 - 2.5;
        else lat = (on.onset_frame - ts) / R * 1000.0 - 2.5;
    }
    P("loopback", "onset=%d latency_ms=%.1f source=%s expected_device_ms=%.1f steady_amp_db=%.1f quiet_amp_db=%.1f contrast_db=%.1f",
      on.found, lat, source, (in_lat + out_lat) * 1000.0, on.steady_amp_db, on.quiet_amp_db, on.contrast_db);
    if (o->save) {
        char e2[512];
        int w = mpa_wav_write16(o->save, s->cap, n, R);
        P("loopback", "saved=%d path=%s frames=%zu rate=%.0f", w == 0, esc(@(o->save), e2, sizeof e2), n, R);
    }
    const char *reason;
    int rc = tone_verdict(&tone, &tl, 1, &ctl, &reason);
    if (rc == EXIT_PASS && (ql.n < (size_t)(0.25 * R))) { reason = "control_window_short"; rc = EXIT_NOCAP; }
    P("loopback", "complete=1 pass=%d reason=%s topology=%s snr_db=%.1f tone_rms_dbfs=%.1f tone_dbfs=%.1f control_snr_db=%.1f "
      "quiet_rms_dbfs=%.1f tone_clip_pct=%.3f latency_ms=%.1f in_gaps=%llu config_changes=%d stimulus_dbfs=%.1f", rc == EXIT_PASS,
      reason, used ? "dual" : "single", tone.snr_db, tl.rms_dbfs, tone.tone_dbfs, ctl.snr_db, ql.rms_dbfs, tl.clip_pct, lat,
      (unsigned long long)atomic_load(&s->gaps), atomic_load(&s->config_changes), o->tone_dbfs);
    free(s->cap);
    free(s);
    return rc;
}

/* ---------- arguments ---------- */

static int usage(const char *why)
{
    fprintf(stderr, "piano-mic-probe: %s\n"
            "usage: piano-mic-probe --tcc | --devices | --record SECS FILE.wav | --loopback SECS | --analyze FILE.wav\n"
            "  options: --tone HZ  --tone-dbfs X  --save FILE.wav  --dual  --force  --quiet S0 S1  --window S0 S1  --tone-start S"
            "  --ramp-ms MS\n", why);
    return EXIT_USAGE;
}

static int num(const char *s, double lo, double hi, double *out)
{
    char *end = NULL;
    double v = s ? strtod(s, &end) : NAN;
    if (!s || !*s || *end || !(v >= lo && v <= hi)) return 0;
    *out = v;
    return 1;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0);
        if (argc < 2) return usage("no mode");
        const char *mode = argv[1], *file = NULL;
        double secs = 0;
        int i = 2;
        opts_t o = {.f0 = 1000, .tone_dbfs = -36, .ramp_ms = 0};
        if (!strcmp(mode, "--record")) {
            if (argc < 4 || !num(argv[2], 1, 600, &secs)) return usage("--record SECS (1..600) FILE.wav");
            file = argv[3];
            i = 4;
        } else if (!strcmp(mode, "--loopback")) {
            if (argc < 3 || !num(argv[2], 4, 60, &secs)) return usage("--loopback SECS (4..60)");
            i = 3;
        } else if (!strcmp(mode, "--analyze")) {
            if (argc < 3) return usage("--analyze FILE.wav");
            file = argv[2];
            i = 3;
        } else if (strcmp(mode, "--tcc") && strcmp(mode, "--devices")) {
            return usage("unknown mode");
        }
        for (; i < argc; i++) {
            const char *a = argv[i];
            int more = i + 1 < argc, two = i + 2 < argc;
            if (!strcmp(a, "--tone") && more && num(argv[i + 1], 200, 8000, &o.f0)) i++;
            else if (!strcmp(a, "--tone-dbfs") && more && num(argv[i + 1], -60, -6, &o.tone_dbfs)) i++;
            else if (!strcmp(a, "--ramp-ms") && more && num(argv[i + 1], 0, 50, &o.ramp_ms)) i++;
            else if (!strcmp(a, "--save") && more && !strcmp(mode, "--loopback")) o.save = argv[++i];
            else if (!strcmp(a, "--dual") && !strcmp(mode, "--loopback")) o.dual = 1;
            else if (!strcmp(a, "--force") && (!strcmp(mode, "--record") || !strcmp(mode, "--loopback"))) o.force = 1;
            else if (!strcmp(a, "--quiet") && two && num(argv[i + 1], 0, 3600, &o.q0) && num(argv[i + 2], 0, 3600, &o.q1) && o.q1 > o.q0)
                { o.have_quiet = 1; i += 2; }
            else if (!strcmp(a, "--window") && two && num(argv[i + 1], 0, 3600, &o.w0) && num(argv[i + 2], 0, 3600, &o.w1) &&
                     o.w1 > o.w0)
                { o.have_window = 1; i += 2; }
            else if (!strcmp(a, "--tone-start") && more && num(argv[i + 1], 0, 3600, &o.tone_start)) { o.have_tone_start = 1; i++; }
            else return usage("bad option or value");
        }
        if ((o.have_quiet || o.have_window || o.have_tone_start || o.ramp_ms > 0) && strcmp(mode, "--analyze"))
            return usage("--quiet/--window/--tone-start/--ramp-ms are --analyze options");
        process_line(mode + 2);
        if (!strcmp(mode, "--tcc")) return mode_tcc();
        if (!strcmp(mode, "--devices")) return mode_devices();
        if (!strcmp(mode, "--analyze")) return mode_analyze(file, &o);
        if (!strcmp(mode, "--record")) return mode_record(secs, file, &o);
        return mode_loopback(secs, &o);
    }
}
