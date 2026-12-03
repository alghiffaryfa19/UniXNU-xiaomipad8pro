// PianoGpuBench: Metal frame-time / present-cadence benchmark for the piano port (macOS 27.3 on the Adreno 830, displayed by
// NativeGopDisplay). Build with build.sh (beside this file); run inside the GUI session:
//   open -n PianoGpuBench.app --args MODE [options]
// Modes (exactly one):
//   --modes             every CGDisplay mode, the current refresh rate, NSScreen's frame-rate facts, CVDisplayLink periods
//   --cadence S         S seconds of a cheap producer (a per-frame clear colour and a moving bar) on a display link
//   --bench3d S         S seconds of a real 3D load: depth buffer, N instanced lit icospheres, per-pixel Blinn-Phong, orbiting camera
//   --startup-check     3 frames of the 3D scene plus an offscreen readback, then GPUBENCH_READY
// Options: --out PATH (default /tmp/piano-gpubench.txt)  --frames-csv PATH  --fps N (120)  --fullscreen | --borderless
//   --window WxH (points, 1024x640)  --res WxH (drawable pixels)  --instances N (4096)  --subdiv N (2)  --lights N (4)  --msaa 1|4
//   --runtime-shaders  --warmup S (2)  --period S (10)  --hang-timeout S (5)  --drawables 2|3 (3)  --link auto|cv  --no-display-sync
//   --no-cull  --cells N (16; 0 = off)
// Cells: a strip of N cells along the top 12 % of the drawable; only cell (frame % N) is white, the others black, where frame counts
// submitted frames: a 30 fps camera sees ~4 lit cells per exposure at 120 Hz presentation, ~2 at 60 Hz (CELLS=N in GPUBENCH_START).
// Output: every line goes to stdout and to --out, flushed per line. First line GPUBENCH_START, last line GPUBENCH_END rc=N.
// rc: 0 ok, 1 usage, 2 setup error (device, shaders, window, no display-link ticks), 3 GPU error or hang (no completion for
// --hang-timeout s), 4 startup-check readback failed, 5 window closed, 130/143 ended by SIGINT/SIGTERM (the summary still printed).
// All times are host seconds (CACurrentMediaTime's base, the base of GPUStartTime/GPUEndTime and presentedTime); reports are ms.
#import <AppKit/AppKit.h>
#import <CoreVideo/CoreVideo.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <simd/simd.h>
#include <mach/mach_time.h>
#include <math.h>
#include <os/lock.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define GPUBENCH_VERSION "1.0"

#pragma clang diagnostic ignored "-Wdeprecated-declarations"   // CVDisplayLink: the fallback path and the --modes periods

// ---------------------------------------------------------------------------------------------------------------- options

typedef enum { M_NONE, M_MODES, M_CADENCE, M_BENCH3D, M_STARTUP } BenchMode;

static const char *modeName(BenchMode m)
{
    switch (m) {
    case M_MODES: return "modes";
    case M_CADENCE: return "cadence";
    case M_BENCH3D: return "bench3d";
    case M_STARTUP: return "startup-check";
    default: return "none";
    }
}

typedef struct {
    BenchMode mode;
    double seconds;
    int fullscreen, borderless;
    int fps, instances, subdiv, lights, msaa;
    int resW, resH, winW, winH;
    char out[1024], csv[1024];
    int runtimeShaders;
    double period, warmup, hangTimeout;
    int drawables;
    int forceCv;
    int noDisplaySync, noCull;
    int cells;
} Opts;

static Opts O;

static int parseWxH(const char *s, int *w, int *h)
{
    return sscanf(s, "%dx%d", w, h) == 2 && *w > 0 && *h > 0 && *w <= 16384 && *h <= 16384;
}

static const char *parseArgs(int argc, const char **argv)
{
    static char err[256];
    O.fps = 120; O.instances = 4096; O.subdiv = 2; O.lights = 4; O.msaa = 1;
    O.winW = 1024; O.winH = 640; O.period = 10; O.warmup = 2; O.hangTimeout = 5; O.drawables = 3; O.cells = 16;
    snprintf(O.out, sizeof O.out, "/tmp/piano-gpubench.txt");
    int modes = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;
#define NEEDV() do { if (!v) { snprintf(err, sizeof err, "%s needs a value", a); return err; } i++; } while (0)
        if (!strncmp(a, "-psn_", 5)) continue;
        if (!strncmp(a, "-NS", 3) || !strncmp(a, "-Apple", 6)) { if (v) i++; continue; }   // AppKit's own defaults arguments
        if (!strcmp(a, "--modes")) { O.mode = M_MODES; modes++; }
        else if (!strcmp(a, "--startup-check")) { O.mode = M_STARTUP; modes++; }
        else if (!strcmp(a, "--cadence")) { NEEDV(); O.mode = M_CADENCE; O.seconds = atof(v); modes++; }
        else if (!strcmp(a, "--bench3d")) { NEEDV(); O.mode = M_BENCH3D; O.seconds = atof(v); modes++; }
        else if (!strcmp(a, "--out")) { NEEDV(); snprintf(O.out, sizeof O.out, "%s", v); }
        else if (!strcmp(a, "--frames-csv")) { NEEDV(); snprintf(O.csv, sizeof O.csv, "%s", v); }
        else if (!strcmp(a, "--fps")) { NEEDV(); O.fps = atoi(v); }
        else if (!strcmp(a, "--fullscreen")) O.fullscreen = 1;
        else if (!strcmp(a, "--borderless")) O.borderless = 1;
        else if (!strcmp(a, "--window")) { NEEDV(); if (!parseWxH(v, &O.winW, &O.winH)) { snprintf(err, sizeof err, "bad --window %s", v); return err; } }
        else if (!strcmp(a, "--res")) { NEEDV(); if (!parseWxH(v, &O.resW, &O.resH)) { snprintf(err, sizeof err, "bad --res %s", v); return err; } }
        else if (!strcmp(a, "--instances")) { NEEDV(); O.instances = atoi(v); }
        else if (!strcmp(a, "--subdiv")) { NEEDV(); O.subdiv = atoi(v); }
        else if (!strcmp(a, "--lights")) { NEEDV(); O.lights = atoi(v); }
        else if (!strcmp(a, "--msaa")) { NEEDV(); O.msaa = atoi(v); }
        else if (!strcmp(a, "--runtime-shaders")) O.runtimeShaders = 1;
        else if (!strcmp(a, "--warmup")) { NEEDV(); O.warmup = atof(v); }
        else if (!strcmp(a, "--period")) { NEEDV(); O.period = atof(v); }
        else if (!strcmp(a, "--hang-timeout")) { NEEDV(); O.hangTimeout = atof(v); }
        else if (!strcmp(a, "--drawables")) { NEEDV(); O.drawables = atoi(v); }
        else if (!strcmp(a, "--link")) { NEEDV(); if (!strcmp(v, "cv")) O.forceCv = 1; else if (strcmp(v, "auto")) { snprintf(err, sizeof err, "bad --link %s (auto|cv)", v); return err; } }
        else if (!strcmp(a, "--no-display-sync")) O.noDisplaySync = 1;
        else if (!strcmp(a, "--no-cull")) O.noCull = 1;
        else if (!strcmp(a, "--cells")) { NEEDV(); O.cells = atoi(v); }
        else { snprintf(err, sizeof err, "unknown argument %s", a); return err; }
#undef NEEDV
    }
    if (modes != 1) return "give exactly one of --modes, --cadence S, --bench3d S, --startup-check";
    if ((O.mode == M_CADENCE || O.mode == M_BENCH3D) && !(O.seconds > 0 && O.seconds <= 86400)) return "duration must be 0 < S <= 86400";
    if (O.fps < 1 || O.fps > 1000) return "--fps must be 1..1000";
    if (O.instances < 1 || O.instances > 1 << 20) return "--instances must be 1..1048576";
    if (O.subdiv < 0 || O.subdiv > 5) return "--subdiv must be 0..5";
    if (O.lights < 0 || O.lights > 8) return "--lights must be 0..8";
    if (O.msaa != 1 && O.msaa != 2 && O.msaa != 4) return "--msaa must be 1, 2 or 4";
    if (O.drawables < 2 || O.drawables > 3) return "--drawables must be 2 or 3";
    if (O.cells < 0 || O.cells > 64) return "--cells must be 0..64";
    if (!(O.period >= 1)) return "--period must be >= 1";
    if (!(O.warmup >= 0)) return "--warmup must be >= 0";
    if (!(O.hangTimeout >= 0.5)) return "--hang-timeout must be >= 0.5";
    if (O.mode == M_STARTUP) O.warmup = 0;
    return NULL;
}

// ---------------------------------------------------------------------------------------------------------------- output

static FILE *gOut;
static os_unfair_lock gLogLock = OS_UNFAIR_LOCK_INIT;

static void L(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void L(const char *fmt, ...)
{
    char *s = NULL;
    va_list ap;
    va_start(ap, fmt);
    int n = vasprintf(&s, fmt, ap);
    va_end(ap);
    if (n < 0 || !s) return;
    os_unfair_lock_lock(&gLogLock);
    fputs(s, stdout); fputc('\n', stdout); fflush(stdout);
    if (gOut) { fputs(s, gOut); fputc('\n', gOut); fflush(gOut); }
    os_unfair_lock_unlock(&gLogLock);
    free(s);
}

static double now(void) { return CACurrentMediaTime(); }

static double hostToSec(uint64_t h)
{
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return (double)h * tb.numer / tb.denom / 1e9;
}

static void sanitize(char *s)
{
    for (; *s; s++) if (*s == '"' || *s == '\n' || *s == '\r') *s = '\'';
}

// ---------------------------------------------------------------------------------------------------------------- frame table

enum { ST_PENDING = 0, ST_DONE = 1, ST_ERROR = 2, ST_NODRAWABLE = 3, ST_SKIPPED = 4 };

typedef struct {
    double dl_ts, dl_target;       // the display link's timestamp and targetTimestamp
    double cpu_begin, cpu_submit;  // the tick's start, the commit
    double drawable_wait;          // seconds inside nextDrawable
    double gpu_start, gpu_end;     // GPUStartTime / GPUEndTime
    double completed;              // CPU time of the completion handler
    double presented;              // the drawable's presentedTime (0: not presented)
    int status, measured, presented_cb;
} Frame;

static Frame *gF;
static double *gTicks;
static long gCap;
static _Atomic long gN, gNT;
static os_unfair_lock gFL = OS_UNFAIR_LOCK_INIT;
static _Atomic int gInflight, gStopping, gFinishing;
static double gRunStart, gMeasStart, gMeasEnd, gEndTime, gLastTick, gWindowShown;
static int gLinkKind;                 // 1 CADisplayLink of the view, 2 CVDisplayLink
static long gOcclusionChanges;
static const char *gShaderPath = "none";
static NSString *gDeviceName = @"none";
static double gFirstLinkDuration;
static int gDrawW, gDrawH;
static long gTriangles;

// ---------------------------------------------------------------------------------------------------------------- statistics

typedef struct { long n; double p50, p95, p99, max, mean; } Pct;

static int cmpd(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y ? 1 : 0;
}

static Pct pctOf(double *v, long n)
{
    Pct p = {n, NAN, NAN, NAN, NAN, NAN};
    if (n <= 0) return p;
    qsort(v, (size_t)n, sizeof *v, cmpd);
    double s = 0;
    for (long i = 0; i < n; i++) s += v[i];
#define RANK(q) v[(long)fmin((double)n - 1, fmax(0, ceil((q) * (double)n) - 1))]
    p.p50 = RANK(0.50); p.p95 = RANK(0.95); p.p99 = RANK(0.99);
#undef RANK
    p.max = v[n - 1]; p.mean = s / (double)n;
    return p;
}

static const char *ms(double v, char *buf)
{
    if (isnan(v)) snprintf(buf, 24, "na"); else snprintf(buf, 24, "%.2f", v);
    return buf;
}

typedef struct {
    double a, b;
    long submitted, completed, presented, notShown, skipped, nilDrawable, errors;
    Pct present, completion, dl, gpu, cpuInt, cpuEnc, drawWait, latency;
    long hist[6], over16, over33;
    int srcPresent, gpuTimes;
    double fps;
} WStats;

static const double kHistEdges[5] = {9.5, 12.5, 18, 26, 35};

// Intervals (ms) between consecutive sorted times whose later time lies in [a, b).
static long intervalsIn(double *t, long n, double a, double b, double *out)
{
    qsort(t, (size_t)n, sizeof *t, cmpd);
    long k = 0;
    for (long i = 1; i < n; i++) if (t[i] >= a && t[i] < b) out[k++] = (t[i] - t[i - 1]) * 1000.0;
    return k;
}

static void windowStats(double a, double b, WStats *w)
{
    memset(w, 0, sizeof *w);
    w->a = a; w->b = b;
    os_unfair_lock_lock(&gFL);
    long n = atomic_load(&gN), nt = atomic_load(&gNT);
    Frame *s = malloc(sizeof(Frame) * (size_t)(n ? n : 1));
    double *ticks = malloc(sizeof(double) * (size_t)(nt ? nt : 1));
    memcpy(s, gF, sizeof(Frame) * (size_t)n);
    memcpy(ticks, gTicks, sizeof(double) * (size_t)nt);
    os_unfair_lock_unlock(&gFL);

    size_t cap = (size_t)(n + nt + 2);
    double *t1 = malloc(sizeof(double) * cap), *v1 = malloc(sizeof(double) * cap);
    long k, m;
    long presentedAll = 0;
    for (long i = 0; i < n; i++) if (s[i].measured && s[i].presented > 0) presentedAll++;
    w->srcPresent = presentedAll > 0;

    // counts
    for (long i = 0; i < n; i++) {
        Frame *f = &s[i];
        if (!f->measured) continue;
        if (f->status == ST_SKIPPED) { if (f->cpu_begin >= a && f->cpu_begin < b) w->skipped++; continue; }
        if (f->status == ST_NODRAWABLE) { if (f->cpu_begin >= a && f->cpu_begin < b) w->nilDrawable++; continue; }
        if (f->cpu_submit >= a && f->cpu_submit < b) {
            w->submitted++;
            if (f->presented_cb && f->presented <= 0) w->notShown++;
        }
        if ((f->status == ST_DONE || f->status == ST_ERROR) && f->completed >= a && f->completed < b) {
            if (f->status == ST_DONE) w->completed++; else w->errors++;
        }
        if (f->presented >= a && f->presented < b) w->presented++;
        if (f->gpu_end > 0 && f->gpu_end > f->gpu_start && f->gpu_start > 0) w->gpuTimes = 1;
    }
    // presented intervals
    m = 0;
    for (long i = 0; i < n; i++) if (s[i].measured && s[i].presented > 0) t1[m++] = s[i].presented;
    k = intervalsIn(t1, m, a, b, v1);
    double *pv = malloc(sizeof(double) * (size_t)(k + 1));
    memcpy(pv, v1, sizeof(double) * (size_t)k);
    long pk = k;
    // completion intervals (GPU end time when the driver reports it, else the CPU completion time)
    m = 0;
    for (long i = 0; i < n; i++)
        if (s[i].measured && s[i].status == ST_DONE) t1[m++] = s[i].gpu_end > 0 ? s[i].gpu_end : s[i].completed;
    k = intervalsIn(t1, m, a, b, v1);
    double *cv = malloc(sizeof(double) * (size_t)(k + 1));
    memcpy(cv, v1, sizeof(double) * (size_t)k);
    long ck = k;
    // histogram and long frames from the primary series
    double *prim = w->srcPresent ? pv : cv;
    long primN = w->srcPresent ? pk : ck;
    for (long i = 0; i < primN; i++) {
        int bkt = 5;
        for (int e = 0; e < 5; e++) if (prim[i] <= kHistEdges[e]) { bkt = e; break; }
        w->hist[bkt]++;
        if (prim[i] > 16.7) w->over16++;
        if (prim[i] > 33.3) w->over33++;
    }
    w->present = pctOf(pv, pk);
    w->completion = pctOf(cv, ck);
    // display-link intervals (every tick, also the ones that produced no frame)
    m = 0;
    for (long i = 0; i < nt; i++) if (gMeasStart > 0 && ticks[i] >= gMeasStart) t1[m++] = ticks[i];
    k = intervalsIn(t1, m, a, b, v1);
    w->dl = pctOf(v1, k);
    // GPU time
    k = 0;
    for (long i = 0; i < n; i++) {
        Frame *f = &s[i];
        if (f->measured && f->status == ST_DONE && f->gpu_start > 0 && f->gpu_end > f->gpu_start && f->gpu_end >= a && f->gpu_end < b)
            v1[k++] = (f->gpu_end - f->gpu_start) * 1000.0;
    }
    w->gpu = pctOf(v1, k);
    // CPU frame interval (ticks that made a command buffer)
    m = 0;
    for (long i = 0; i < n; i++) if (s[i].measured && s[i].cpu_submit > 0) t1[m++] = s[i].cpu_begin;
    k = intervalsIn(t1, m, a, b, v1);
    w->cpuInt = pctOf(v1, k);
    // CPU encode (tick start to commit), drawable wait, submit-to-present latency
    k = 0;
    for (long i = 0; i < n; i++) if (s[i].measured && s[i].cpu_submit >= a && s[i].cpu_submit < b) v1[k++] = (s[i].cpu_submit - s[i].cpu_begin) * 1000.0;
    w->cpuEnc = pctOf(v1, k);
    k = 0;
    for (long i = 0; i < n; i++) if (s[i].measured && s[i].cpu_submit >= a && s[i].cpu_submit < b) v1[k++] = s[i].drawable_wait * 1000.0;
    w->drawWait = pctOf(v1, k);
    k = 0;
    for (long i = 0; i < n; i++) if (s[i].measured && s[i].presented >= a && s[i].presented < b && s[i].cpu_submit > 0) v1[k++] = (s[i].presented - s[i].cpu_submit) * 1000.0;
    w->latency = pctOf(v1, k);
    double dur = b - a;
    w->fps = dur > 0 ? (double)(w->srcPresent ? w->presented : w->completed) / dur : 0;
    free(s); free(ticks); free(t1); free(v1); free(pv); free(cv);
}

static void printWindow(const char *tag, double t, const WStats *w)
{
    char b[20][24];
    L("%s t=%.1f fps=%.2f p50=%s p95=%s p99=%s max=%s gpu_p50=%s gpu_p95=%s gpu_p99=%s dl_p50=%s dl_p95=%s src=%s submitted=%ld "
      "completed=%ld presented=%ld not_shown=%ld hist=%ld/%ld/%ld/%ld/%ld/%ld over16_7=%ld over33_3=%ld cpu_p50=%s cpu_p95=%s "
      "cpu_p99=%s enc_p95=%s draw_wait_p95=%s lat_p50=%s lat_p95=%s skipped=%ld nil_drawable=%ld errors=%ld",
      tag, t, w->fps,
      ms(w->srcPresent ? w->present.p50 : w->completion.p50, b[0]), ms(w->srcPresent ? w->present.p95 : w->completion.p95, b[1]),
      ms(w->srcPresent ? w->present.p99 : w->completion.p99, b[2]), ms(w->srcPresent ? w->present.max : w->completion.max, b[3]),
      ms(w->gpu.p50, b[4]), ms(w->gpu.p95, b[5]), ms(w->gpu.p99, b[6]), ms(w->dl.p50, b[7]), ms(w->dl.p95, b[8]),
      w->srcPresent ? "present" : "completion", w->submitted, w->completed, w->presented, w->notShown,
      w->hist[0], w->hist[1], w->hist[2], w->hist[3], w->hist[4], w->hist[5], w->over16, w->over33,
      ms(w->cpuInt.p50, b[9]), ms(w->cpuInt.p95, b[10]), ms(w->cpuInt.p99, b[11]), ms(w->cpuEnc.p95, b[12]),
      ms(w->drawWait.p95, b[13]), ms(w->latency.p50, b[14]), ms(w->latency.p95, b[15]), w->skipped, w->nilDrawable, w->errors);
}

// JSON numbers with 3 decimals as written (NSDecimalNumber keeps "16.94" instead of 16.940000000000001)
static id pj(double v)
{
    if (isnan(v) || isinf(v)) return (id)[NSNull null];
    return [NSDecimalNumber decimalNumberWithString:[NSString stringWithFormat:@"%.3f", v]];
}

static NSDictionary *pctJson(Pct p)
{
    return @{@"n": @(p.n), @"p50": pj(p.p50), @"p95": pj(p.p95), @"p99": pj(p.p99), @"max": pj(p.max), @"mean": pj(p.mean)};
}

// ---------------------------------------------------------------------------------------------------------------- matrices, mesh

typedef struct {
    simd_float4x4 viewProj;
    simd_float4 camPos;
    simd_float4 params;
    simd_float4 lightPos[8];
    simd_float4 lightColor[8];
    simd_uint4 counts;
} Uniforms;

static simd_float4x4 persp(float fovy, float aspect, float n, float f)
{
    float ys = 1.0f / tanf(fovy * 0.5f), xs = ys / aspect, zs = f / (n - f);
    return (simd_float4x4){{{xs, 0, 0, 0}, {0, ys, 0, 0}, {0, 0, zs, -1}, {0, 0, zs * n, 0}}};
}

static simd_float4x4 lookAt(simd_float3 eye, simd_float3 c, simd_float3 up)
{
    simd_float3 z = simd_normalize(eye - c), x = simd_normalize(simd_cross(up, z)), y = simd_cross(z, x);
    return (simd_float4x4){{{x.x, y.x, z.x, 0}, {x.y, y.y, z.y, 0}, {x.z, y.z, z.z, 0},
                            {-simd_dot(x, eye), -simd_dot(y, eye), -simd_dot(z, eye), 1}}};
}

typedef struct { uint64_t key; uint32_t val; } EdgeSlot;

// An icosphere, counter-clockwise seen from outside; vertices are (pos, 1) and (normal, 0).
static void buildIco(int subdiv, NSData **vertsOut, NSData **idxOut, uint32_t *indexCount)
{
    const float t = (1.0f + sqrtf(5.0f)) / 2.0f;
    uint32_t vmax = 10u * (1u << (2 * subdiv)) + 2u, fmax = 20u * (1u << (2 * subdiv));
    simd_float3 *p = calloc(vmax, sizeof *p);
    uint32_t np = 0;
    const float base[12][3] = {{-1, t, 0}, {1, t, 0}, {-1, -t, 0}, {1, -t, 0}, {0, -1, t}, {0, 1, t},
                               {0, -1, -t}, {0, 1, -t}, {t, 0, -1}, {t, 0, 1}, {-t, 0, -1}, {-t, 0, 1}};
    for (int i = 0; i < 12; i++) p[np++] = simd_normalize((simd_float3){base[i][0], base[i][1], base[i][2]});
    static const uint32_t f0[20][3] = {{0, 11, 5}, {0, 5, 1}, {0, 1, 7}, {0, 7, 10}, {0, 10, 11}, {1, 5, 9}, {5, 11, 4},
                                       {11, 10, 2}, {10, 7, 6}, {7, 1, 8}, {3, 9, 4}, {3, 4, 2}, {3, 2, 6}, {3, 6, 8},
                                       {3, 8, 9}, {4, 9, 5}, {2, 4, 11}, {6, 2, 10}, {8, 6, 7}, {9, 8, 1}};
    uint32_t *fa = calloc((size_t)fmax * 3, sizeof *fa), *fb = calloc((size_t)fmax * 3, sizeof *fb);
    memcpy(fa, f0, sizeof f0);
    uint32_t nf = 20;
    uint32_t tsz = 1;
    while (tsz < fmax * 4) tsz <<= 1;
    EdgeSlot *tab = calloc(tsz, sizeof *tab);
    for (int s = 0; s < subdiv; s++) {
        memset(tab, 0, sizeof(EdgeSlot) * tsz);
        uint32_t nnf = 0;
        for (uint32_t f = 0; f < nf; f++) {
            uint32_t v[3] = {fa[f * 3], fa[f * 3 + 1], fa[f * 3 + 2]}, mid[3];
            for (int e = 0; e < 3; e++) {
                uint32_t a = v[e], b = v[(e + 1) % 3];
                uint64_t key = (a < b ? ((uint64_t)a << 32 | b) : ((uint64_t)b << 32 | a)) + 1;
                uint32_t h = (uint32_t)((key * 0x9E3779B97F4A7C15ull) >> 40) & (tsz - 1);
                while (tab[h].key && tab[h].key != key) h = (h + 1) & (tsz - 1);
                if (!tab[h].key) {
                    tab[h].key = key;
                    tab[h].val = np;
                    p[np++] = simd_normalize((p[a] + p[b]) * 0.5f);
                }
                mid[e] = tab[h].val;
            }
            uint32_t q[4][3] = {{v[0], mid[0], mid[2]}, {v[1], mid[1], mid[0]}, {v[2], mid[2], mid[1]}, {mid[0], mid[1], mid[2]}};
            memcpy(&fb[nnf * 3], q, sizeof q);
            nnf += 4;
        }
        uint32_t *tmp = fa; fa = fb; fb = tmp;
        nf = nnf;
    }
    NSMutableData *vd = [NSMutableData dataWithLength:sizeof(simd_float4) * 2 * np];
    simd_float4 *vo = vd.mutableBytes;
    for (uint32_t i = 0; i < np; i++) { vo[i * 2] = simd_make_float4(p[i], 1); vo[i * 2 + 1] = simd_make_float4(p[i], 0); }
    NSMutableData *id16 = [NSMutableData dataWithLength:sizeof(uint16_t) * nf * 3];
    uint16_t *io = id16.mutableBytes;
    for (uint32_t i = 0; i < nf * 3; i++) io[i] = (uint16_t)fa[i];
    *vertsOut = vd; *idxOut = id16; *indexCount = nf * 3;
    free(p); free(fa); free(fb); free(tab);
}

// ---------------------------------------------------------------------------------------------------------------- the app

@class Bench;
static Bench *gBench;
static void finish(int rc, const char *why);

@interface BenchView : NSView
@end

@interface Bench : NSObject <NSApplicationDelegate, NSWindowDelegate>
@property(strong) id<MTLDevice> device;
@property(strong) id<MTLLibrary> library;
@property(strong) id<MTLCommandQueue> queue;
@property(strong) id<MTLRenderPipelineState> scenePipe, scenePipe1, barPipe, cellPipe;
@property(strong) id<MTLDepthStencilState> depthState, alwaysDepth;
@property(strong) id<MTLTexture> depthTex, msaaTex;
@property(strong) id<MTLBuffer> vbuf, ibuf;
@property(strong) NSArray<id<MTLBuffer>> *uniBufs;
@property(assign) uint32_t indexCount;
@property(assign) int side;
@property(strong) NSWindow *window;
@property(strong) BenchView *view;
@property(strong) CAMetalLayer *layer;
@property(strong) CADisplayLink *link;
@property(assign) CVDisplayLinkRef cvLink;
@property(strong) id<NSObject> activity;
@property(assign) BOOL started;
@property(assign) double lastFrameTs;
@property(assign) long submittedFrames;
- (void)updateDrawableSize;
@end

@implementation BenchView
- (CALayer *)makeBackingLayer { return [CAMetalLayer layer]; }
- (BOOL)wantsUpdateLayer { return YES; }
- (BOOL)isOpaque { return YES; }
- (void)setFrameSize:(NSSize)s { [super setFrameSize:s]; [gBench updateDrawableSize]; }
- (void)viewDidChangeBackingProperties { [super viewDidChangeBackingProperties]; [gBench updateDrawableSize]; }
@end

static CVReturn cvTick(CVDisplayLinkRef l, const CVTimeStamp *nowTs, const CVTimeStamp *outTs, CVOptionFlags fi, CVOptionFlags *fo, void *ctx);

@implementation Bench

// ------------------------------------------------------------------ --modes

static long gModeTicks;
static double gModeFirst, gModeLast, gModeDur, gModeTarget;
static _Atomic long gCvTicks;
static double gCvFirst, gCvLast;

static CVReturn cvCount(CVDisplayLinkRef l, const CVTimeStamp *n, const CVTimeStamp *o, CVOptionFlags fi, CVOptionFlags *fo, void *c)
{
    double t = hostToSec(n->hostTime);
    if (atomic_fetch_add(&gCvTicks, 1) == 0) gCvFirst = t;
    gCvLast = t;
    return kCVReturnSuccess;
}

- (void)modeTick:(CADisplayLink *)l
{
    double t = l.timestamp;
    if (gModeTicks == 0) { gModeFirst = t; gModeDur = l.duration; gModeTarget = l.targetTimestamp - l.timestamp; }
    gModeLast = t;
    gModeTicks++;
}

- (void)dumpModes
{
    CGDirectDisplayID ids[16];
    uint32_t n = 0;
    CGGetActiveDisplayList(16, ids, &n);
    CGDirectDisplayID mainId = CGMainDisplayID();
    L("DISPLAY_COUNT=%u", n);
    L("MAIN_DISPLAY_ID=%u", mainId);
    NSDictionary *opt = @{(__bridge NSString *)kCGDisplayShowDuplicateLowResolutionModes: @YES};
    for (uint32_t k = 0; k < n; k++) {
        CGDirectDisplayID d = ids[k];
        CGSize mm = CGDisplayScreenSize(d);
        L("DISPLAY id=%u builtin=%d main=%d pixels=%zux%zu mm=%.0fx%.0f vendor=%u model=%u", d, (int)CGDisplayIsBuiltin(d),
          d == mainId, CGDisplayPixelsWide(d), CGDisplayPixelsHigh(d), mm.width, mm.height, CGDisplayVendorNumber(d), CGDisplayModelNumber(d));
        CGDisplayModeRef cur = CGDisplayCopyDisplayMode(d);
        CFArrayRef all = CGDisplayCopyAllDisplayModes(d, (__bridge CFDictionaryRef)opt);
        long cnt = all ? CFArrayGetCount(all) : 0;
        for (long i = 0; i < cnt; i++) {
            CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(all, i);
            int isCur = cur && CGDisplayModeGetIODisplayModeID(m) == CGDisplayModeGetIODisplayModeID(cur) &&
                        CGDisplayModeGetWidth(m) == CGDisplayModeGetWidth(cur) && CGDisplayModeGetHeight(m) == CGDisplayModeGetHeight(cur) &&
                        CGDisplayModeGetPixelWidth(m) == CGDisplayModeGetPixelWidth(cur) &&
                        CGDisplayModeGetPixelHeight(m) == CGDisplayModeGetPixelHeight(cur) &&
                        CGDisplayModeGetRefreshRate(m) == CGDisplayModeGetRefreshRate(cur);
            L("MODE w=%zu h=%zu pw=%zu ph=%zu hz=%.3f flags=0x%08x current=%d display=%u io_id=%d usable=%d", CGDisplayModeGetWidth(m),
              CGDisplayModeGetHeight(m), CGDisplayModeGetPixelWidth(m), CGDisplayModeGetPixelHeight(m), CGDisplayModeGetRefreshRate(m),
              CGDisplayModeGetIOFlags(m), isCur, d, CGDisplayModeGetIODisplayModeID(m), (int)CGDisplayModeIsUsableForDesktopGUI(m));
        }
        L("MODE_COUNT display=%u count=%ld", d, cnt);
        if (cur) {
            if (d == mainId) {
                L("CURRENT_HZ=%.3f", CGDisplayModeGetRefreshRate(cur));
                L("CURRENT_MODE=%zux%zu pixels=%zux%zu", CGDisplayModeGetWidth(cur), CGDisplayModeGetHeight(cur),
                  CGDisplayModeGetPixelWidth(cur), CGDisplayModeGetPixelHeight(cur));
                L("CG_DISPLAY_IS_BUILTIN=%d", (int)CGDisplayIsBuiltin(d));
            } else {
                L("DISPLAY_CURRENT id=%u hz=%.3f", d, CGDisplayModeGetRefreshRate(cur));
            }
            CGDisplayModeRelease(cur);
        }
        if (all) CFRelease(all);
    }
    if (n == 0) L("CURRENT_HZ=na");
    NSScreen *sc = [NSScreen mainScreen];
    L("NSSCREEN_COUNT=%lu", (unsigned long)[NSScreen screens].count);
    if (sc) {
        NSString *nm = sc.localizedName ?: @"";
        char nb[256];
        snprintf(nb, sizeof nb, "%s", nm.UTF8String);
        sanitize(nb);
        L("NSSCREEN_NAME=\"%s\"", nb);
        L("NSSCREEN_FRAME=%.0fx%.0f", sc.frame.size.width, sc.frame.size.height);
        L("NSSCREEN_BACKING_SCALE=%.2f", sc.backingScaleFactor);
        L("MAXIMUM_FRAMES_PER_SECOND=%ld", (long)sc.maximumFramesPerSecond);
        L("MINIMUM_REFRESH_INTERVAL=%.6f", sc.minimumRefreshInterval);
        L("MAXIMUM_REFRESH_INTERVAL=%.6f", sc.maximumRefreshInterval);
        L("DISPLAY_UPDATE_GRANULARITY=%.6f", sc.displayUpdateGranularity);
    } else {
        L("NSSCREEN=none");
    }
    // CVDisplayLink of the main display: nominal period now, actual period and a tick count after ~2 s of running
    CVDisplayLinkRef cv = NULL;
    CVReturn cr = n ? CVDisplayLinkCreateWithCGDisplay(mainId, &cv) : kCVReturnError;
    if (cr == kCVReturnSuccess && cv) {
        CVTime nom = CVDisplayLinkGetNominalOutputVideoRefreshPeriod(cv);
        if (!(nom.flags & kCVTimeIsIndefinite) && nom.timeValue > 0) {
            double s = (double)nom.timeValue / (double)nom.timeScale;
            L("CVDISPLAYLINK_NOMINAL_PERIOD_MS=%.4f", s * 1000);
            L("CVDISPLAYLINK_NOMINAL_HZ=%.3f", 1 / s);
        } else {
            L("CVDISPLAYLINK_NOMINAL_PERIOD_MS=indefinite");
        }
        CVDisplayLinkSetOutputCallback(cv, cvCount, NULL);
        CVDisplayLinkStart(cv);
    } else {
        L("CVDISPLAYLINK=unavailable rc=%d", cr);
    }
    // the screen's own display link asking for --fps (default 120): what macOS actually delivers
    CADisplayLink *dl = sc ? [sc displayLinkWithTarget:self selector:@selector(modeTick:)] : nil;
    if (dl) {
        float f = (float)O.fps;
        dl.preferredFrameRateRange = CAFrameRateRangeMake(f >= 80 ? 80 : f, f, f);
        [dl addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];
    }
    double t0 = now();
    while (now() - t0 < 2.2) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, false);
    [dl invalidate];
    if (dl) {
        double span = gModeLast - gModeFirst;
        L("SCREEN_LINK_REQUESTED_FPS=%d", O.fps);
        L("SCREEN_LINK_TICKS=%ld", gModeTicks);
        if (gModeTicks > 1 && span > 0) L("SCREEN_LINK_MEASURED_HZ=%.2f", (double)(gModeTicks - 1) / span);
        else L("SCREEN_LINK_MEASURED_HZ=na");
        L("SCREEN_LINK_DURATION_MS=%.4f", gModeDur * 1000);
        L("SCREEN_LINK_TARGET_INTERVAL_MS=%.4f", gModeTarget * 1000);
    }
    if (cv) {
        double act = CVDisplayLinkGetActualOutputVideoRefreshPeriod(cv);
        long ct = atomic_load(&gCvTicks);
        CVDisplayLinkStop(cv);
        L("CVDISPLAYLINK_ACTUAL_PERIOD_MS=%.4f", act * 1000);
        L("CVDISPLAYLINK_ACTUAL_HZ=%s", act > 0 ? [NSString stringWithFormat:@"%.3f", 1 / act].UTF8String : "na");
        L("CVDISPLAYLINK_TICKS=%ld", ct);
        if (ct > 1 && gCvLast > gCvFirst) L("CVDISPLAYLINK_MEASURED_HZ=%.2f", (double)(ct - 1) / (gCvLast - gCvFirst));
        else L("CVDISPLAYLINK_MEASURED_HZ=na");
        CVDisplayLinkRelease(cv);
    }
}

// ------------------------------------------------------------------ setup

- (BOOL)setupPipelines
{
    NSError *e = nil;
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    double t0 = now();
    pd.vertexFunction = [self.library newFunctionWithName:@"scene_vs"];
    pd.fragmentFunction = [self.library newFunctionWithName:@"scene_fs"];
    if (!pd.vertexFunction || !pd.fragmentFunction) { L("GPUBENCH_ERROR kind=shaders what=\"scene functions missing\""); return NO; }
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    pd.rasterSampleCount = 1;
    self.scenePipe1 = [self.device newRenderPipelineStateWithDescriptor:pd error:&e];
    if (!self.scenePipe1) { L("GPUBENCH_ERROR kind=pipeline what=scene error=\"%s\"", e.localizedDescription.UTF8String); return NO; }
    if (O.msaa > 1) {
        if (![self.device supportsTextureSampleCount:(NSUInteger)O.msaa]) { L("GPUBENCH_ERROR kind=msaa what=\"sample count %d unsupported\"", O.msaa); return NO; }
        pd.rasterSampleCount = (NSUInteger)O.msaa;
        self.scenePipe = [self.device newRenderPipelineStateWithDescriptor:pd error:&e];
        if (!self.scenePipe) { L("GPUBENCH_ERROR kind=pipeline what=scene-msaa error=\"%s\"", e.localizedDescription.UTF8String); return NO; }
    } else {
        self.scenePipe = self.scenePipe1;
    }
    double t1 = now();
    MTLRenderPipelineDescriptor *bd = [MTLRenderPipelineDescriptor new];
    bd.vertexFunction = [self.library newFunctionWithName:@"bar_vs"];
    bd.fragmentFunction = [self.library newFunctionWithName:@"bar_fs"];
    bd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    self.barPipe = [self.device newRenderPipelineStateWithDescriptor:bd error:&e];
    if (!self.barPipe) { L("GPUBENCH_ERROR kind=pipeline what=bar error=\"%s\"", e.localizedDescription.UTF8String); return NO; }
    bd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;   // the cells inside the scene's pass
    bd.rasterSampleCount = (NSUInteger)O.msaa;
    self.cellPipe = [self.device newRenderPipelineStateWithDescriptor:bd error:&e];
    if (!self.cellPipe) { L("GPUBENCH_ERROR kind=pipeline what=cells error=\"%s\"", e.localizedDescription.UTF8String); return NO; }
    double t2 = now();
    MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
    dd.depthCompareFunction = MTLCompareFunctionLess;
    dd.depthWriteEnabled = YES;
    self.depthState = [self.device newDepthStencilStateWithDescriptor:dd];
    MTLDepthStencilDescriptor *ad = [MTLDepthStencilDescriptor new];
    ad.depthCompareFunction = MTLCompareFunctionAlways;
    ad.depthWriteEnabled = NO;
    self.alwaysDepth = [self.device newDepthStencilStateWithDescriptor:ad];
    NSData *vd = nil, *id16 = nil;
    uint32_t ic = 0;
    buildIco(O.subdiv, &vd, &id16, &ic);
    self.vbuf = [self.device newBufferWithBytes:vd.bytes length:vd.length options:MTLResourceStorageModeShared];
    self.ibuf = [self.device newBufferWithBytes:id16.bytes length:id16.length options:MTLResourceStorageModeShared];
    self.indexCount = ic;
    NSMutableArray *ub = [NSMutableArray array];
    for (int i = 0; i < 3; i++) [ub addObject:[self.device newBufferWithLength:sizeof(Uniforms) options:MTLResourceStorageModeShared]];
    self.uniBufs = ub;
    self.side = (int)ceil(cbrt((double)O.instances) - 1e-9);
    gTriangles = (long)(ic / 3) * O.instances;
    L("PIPELINES scene_ms=%.1f bar_ms=%.1f msaa=%d mesh=icosphere subdiv=%d vertices=%lu triangles_per_instance=%u instances=%d "
      "triangles_per_frame=%ld lights=%d grid=%d cull=%s", (t1 - t0) * 1000, (t2 - t1) * 1000, O.msaa, O.subdiv,
      (unsigned long)(vd.length / (sizeof(simd_float4) * 2)), ic / 3, O.instances, gTriangles, O.lights, self.side, O.noCull ? "none" : "back");
    return YES;
}

- (void)fillUniforms:(Uniforms *)u time:(float)t aspect:(float)aspect
{
    float sp = 2.5f, ext = (float)self.side * sp;
    float r = ext * 1.1f + 4.0f, ang = t * 0.25f;
    simd_float3 eye = {r * cosf(ang), ext * 0.35f + 2.0f * sinf(t * 0.3f), r * sinf(ang)};
    simd_float4x4 view = lookAt(eye, (simd_float3){0, 0, 0}, (simd_float3){0, 1, 0});
    simd_float4x4 proj = persp(60.0f * (float)M_PI / 180.0f, aspect, 0.5f, r * 2.0f + ext * 2.0f);
    memset(u, 0, sizeof *u);
    u->viewProj = simd_mul(proj, view);
    u->camPos = simd_make_float4(eye, 1);
    u->params = (simd_float4){t, (float)self.side, sp, (float)O.instances};
    static const float col[8][3] = {{1, 0.9f, 0.8f}, {0.3f, 0.8f, 1}, {1, 0.4f, 0.8f}, {0.9f, 1, 0.4f},
                                    {0.6f, 0.6f, 1}, {1, 0.6f, 0.3f}, {0.4f, 1, 0.7f}, {1, 1, 1}};
    int nl = O.lights;
    for (int i = 0; i < nl; i++) {
        float a = t * (0.4f + 0.1f * (float)i) + (float)i * 6.2831853f / (float)(nl ? nl : 1);
        float rad = ext * 0.6f + 1.0f;
        u->lightPos[i] = (simd_float4){rad * cosf(a), ext * 0.3f * sinf(t * 0.5f + (float)i), rad * sinf(a), 1.6f};
        u->lightColor[i] = (simd_float4){col[i][0], col[i][1], col[i][2], 4.0f / (ext * ext + 1.0f)};
    }
    u->counts = (simd_uint4){(unsigned)nl, 0, 0, 0};
}

- (void)encodeScene:(id<MTLRenderCommandEncoder>)enc pipe:(id<MTLRenderPipelineState>)pipe uni:(const Uniforms *)u buffer:(id<MTLBuffer>)ub cull:(MTLCullMode)cull
{
    [enc setRenderPipelineState:pipe];
    [enc setDepthStencilState:self.depthState];
    [enc setFrontFacingWinding:MTLWindingCounterClockwise];
    [enc setCullMode:cull];
    [enc setVertexBuffer:self.vbuf offset:0 atIndex:0];
    if (ub) {
        memcpy(ub.contents, u, sizeof *u);
        [enc setVertexBuffer:ub offset:0 atIndex:1];
        [enc setFragmentBuffer:ub offset:0 atIndex:1];
    } else {
        [enc setVertexBytes:u length:sizeof *u atIndex:1];
        [enc setFragmentBytes:u length:sizeof *u atIndex:1];
    }
    [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:self.indexCount indexType:MTLIndexTypeUInt16 indexBuffer:self.ibuf
             indexBufferOffset:0 instanceCount:(NSUInteger)O.instances];
}

// The optical frame counter: N cells along the top 12 % of the drawable, only cell (frame % N) white.
- (void)drawCells:(id<MTLRenderCommandEncoder>)enc pipe:(id<MTLRenderPipelineState>)pipe frame:(long)k
{
    if (O.cells <= 0) return;
    [enc setRenderPipelineState:pipe];
    if (pipe == self.cellPipe) { [enc setDepthStencilState:self.alwaysDepth]; [enc setCullMode:MTLCullModeNone]; }
    long c = k % O.cells;
    float w = 2.0f / (float)O.cells;
    struct { simd_float4 rect, color; } q[2] = {{{-1, 0.76f, 1, 1}, {0, 0, 0, 1}},
                                               {{-1 + w * (float)c, 0.76f, -1 + w * (float)(c + 1), 1}, {1, 1, 1, 1}}};
    for (int i = 0; i < 2; i++) {
        [enc setVertexBytes:&q[i] length:sizeof q[i] atIndex:0];
        [enc setFragmentBytes:&q[i] length:sizeof q[i] atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    }
}

- (void)updateDrawableSize
{
    if (!self.layer || !self.window) return;
    CGFloat sc = self.window.backingScaleFactor;
    self.layer.contentsScale = sc;
    if (O.resW) self.layer.drawableSize = CGSizeMake(O.resW, O.resH);
    else {
        NSSize s = self.view.bounds.size;
        self.layer.drawableSize = CGSizeMake(round(s.width * sc), round(s.height * sc));
    }
}

- (void)applicationDidFinishLaunching:(NSNotification *)n
{
    if (O.mode == M_MODES) {
        [self dumpModes];
        finish(0, "done");
        return;
    }
    self.activity = [[NSProcessInfo processInfo] beginActivityWithOptions:(NSActivityUserInitiated | NSActivityIdleDisplaySleepDisabled |
                                                                           NSActivityLatencyCritical) reason:@"PianoGpuBench run"];
    self.queue = [self.device newCommandQueue];
    if (!self.queue || ![self setupPipelines]) { finish(2, "setup"); return; }
    NSScreen *sc = [NSScreen mainScreen];
    if (!sc) { L("GPUBENCH_ERROR kind=window what=\"no NSScreen\""); finish(2, "setup"); return; }
    L("SCREEN frame=%.0fx%.0f scale=%.2f max_fps=%ld min_refresh_interval=%.6f max_refresh_interval=%.6f granularity=%.6f",
      sc.frame.size.width, sc.frame.size.height, sc.backingScaleFactor, (long)sc.maximumFramesPerSecond, sc.minimumRefreshInterval,
      sc.maximumRefreshInterval, sc.displayUpdateGranularity);
    NSRect fr;
    NSWindowStyleMask style;
    if (O.borderless) { fr = sc.frame; style = NSWindowStyleMaskBorderless; }
    else {
        fr = NSMakeRect(0, 0, O.winW, O.winH);
        style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable;
    }
    self.window = [[NSWindow alloc] initWithContentRect:fr styleMask:style backing:NSBackingStoreBuffered defer:NO screen:sc];
    self.window.releasedWhenClosed = NO;
    self.window.delegate = self;
    self.window.title = [NSString stringWithFormat:@"PianoGpuBench %s", modeName(O.mode)];
    self.window.collectionBehavior = NSWindowCollectionBehaviorFullScreenPrimary;
    if (O.borderless) { self.window.level = NSMainMenuWindowLevel + 1; [self.window setFrame:sc.frame display:NO]; }
    else [self.window center];
    self.view = [[BenchView alloc] initWithFrame:NSMakeRect(0, 0, fr.size.width, fr.size.height)];
    self.view.wantsLayer = YES;
    self.view.layerContentsRedrawPolicy = NSViewLayerContentsRedrawNever;
    self.window.contentView = self.view;
    self.layer = (CAMetalLayer *)self.view.layer;
    if (![self.layer isKindOfClass:[CAMetalLayer class]]) { L("GPUBENCH_ERROR kind=window what=\"backing layer is not a CAMetalLayer\""); finish(2, "setup"); return; }
    self.layer.device = self.device;
    self.layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    self.layer.framebufferOnly = YES;
    self.layer.opaque = YES;
    self.layer.maximumDrawableCount = (NSUInteger)O.drawables;
    self.layer.displaySyncEnabled = !O.noDisplaySync;
    self.layer.presentsWithTransaction = NO;
    [self updateDrawableSize];
    [[NSNotificationCenter defaultCenter] addObserver:self selector:@selector(occlusion:) name:NSWindowDidChangeOcclusionStateNotification object:self.window];
    [self.window makeKeyAndOrderFront:nil];
    [NSApp activate];
    gWindowShown = now();
    L("LAYER drawable_size=%.0fx%.0f contents_scale=%.2f max_drawables=%lu display_sync=%d framebuffer_only=1 opaque=1 window=%.0fx%.0f "
      "fullscreen=%d borderless=%d", self.layer.drawableSize.width, self.layer.drawableSize.height, self.layer.contentsScale,
      (unsigned long)self.layer.maximumDrawableCount, (int)self.layer.displaySyncEnabled, self.view.bounds.size.width,
      self.view.bounds.size.height, O.fullscreen, O.borderless);
    if (O.fullscreen) {
        [self.window toggleFullScreen:nil];
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(6 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
            if (!self.started) { L("GPUBENCH_FULLSCREEN entered=0 waited_s=6 (starting in a window)"); [self startLink]; }
        });
    } else {
        [self startLink];
    }
}

- (void)windowDidEnterFullScreen:(NSNotification *)n
{
    [self updateDrawableSize];
    L("GPUBENCH_FULLSCREEN entered=1 after_s=%.2f view=%.0fx%.0f drawable_size=%.0fx%.0f", now() - gWindowShown, self.view.bounds.size.width,
      self.view.bounds.size.height, self.layer.drawableSize.width, self.layer.drawableSize.height);
    if (!self.started) [self startLink];
}

- (void)occlusion:(NSNotification *)n
{
    gOcclusionChanges++;
    L("GPUBENCH_OCCLUSION visible=%d t=%.2f", (self.window.occlusionState & NSWindowOcclusionStateVisible) ? 1 : 0,
      gRunStart > 0 ? now() - gRunStart : 0.0);
}

- (void)windowWillClose:(NSNotification *)n { finish(5, "window_closed"); }

- (void)startLink
{
    if (self.started) return;
    self.started = YES;
    float f = (float)O.fps;
    if (!O.forceCv) {
        self.link = [self.view displayLinkWithTarget:self selector:@selector(linkTick:)];
        if (self.link) {
            self.link.preferredFrameRateRange = CAFrameRateRangeMake(f >= 80 ? 80 : f, f, f);
            [self.link addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];
            gLinkKind = 1;
            L("LINK kind=nsview-cadisplaylink preferred=%.0f min=%.0f max=%.0f", f, f >= 80 ? 80.0 : f, f);
            return;
        }
        L("LINK nsview-cadisplaylink unavailable: CVDisplayLink fallback");
    }
    CVDisplayLinkRef cv = NULL;
    if (CVDisplayLinkCreateWithActiveCGDisplays(&cv) != kCVReturnSuccess || !cv) { L("GPUBENCH_ERROR kind=link what=\"no CVDisplayLink\""); finish(2, "setup"); return; }
    CVDisplayLinkSetCurrentCGDisplay(cv, CGMainDisplayID());
    CVDisplayLinkSetOutputCallback(cv, cvTick, (__bridge void *)self);
    self.cvLink = cv;
    gLinkKind = 2;
    CVDisplayLinkStart(cv);
    L("LINK kind=cvdisplaylink preferred=%.0f (ticks closer than 1/fps are not used)", f);
}

- (void)linkTick:(CADisplayLink *)l
{
    if (gFirstLinkDuration == 0) {
        gFirstLinkDuration = l.duration;
        L("LINK first_tick duration_ms=%.3f target_interval_ms=%.3f", l.duration * 1000, (l.targetTimestamp - l.timestamp) * 1000);
    }
    [self tickTs:l.timestamp target:l.targetTimestamp];
}

// ------------------------------------------------------------------ the frame

- (void)tickTs:(double)ts target:(double)tgt
{
    if (atomic_load(&gStopping)) return;
    double t = now();
    gLastTick = t;
    if (gRunStart == 0) {
        gRunStart = t;
        gMeasStart = t + O.warmup;
        gMeasEnd = gMeasStart + O.seconds;
        L("GPUBENCH_RUN warmup_s=%.1f measure_s=%.1f period_s=%.1f", O.warmup, O.seconds, O.period);
    }
    if (O.mode != M_STARTUP && t >= gMeasEnd) { finish(0, "time"); return; }
    if (gLinkKind == 2 && self.lastFrameTs > 0 && ts - self.lastFrameTs < 1.0 / O.fps - 0.002) return;
    long nt = atomic_load(&gNT);
    if (nt >= gCap) { L("GPUBENCH_NOTE frame table full (%ld)", gCap); finish(0, "capacity"); return; }
    gTicks[nt] = ts;
    atomic_store(&gNT, nt + 1);
    if (O.mode == M_STARTUP) {
        long sub = 0;
        for (long i = 0; i < atomic_load(&gN); i++) if (gF[i].cpu_submit > 0) sub++;
        if (sub >= 3) return;
    }
    long i = atomic_load(&gN);
    if (i >= gCap) { L("GPUBENCH_NOTE frame table full (%ld)", gCap); finish(0, "capacity"); return; }
    Frame *f = &gF[i];
    os_unfair_lock_lock(&gFL);
    memset(f, 0, sizeof *f);
    f->dl_ts = ts; f->dl_target = tgt; f->cpu_begin = t; f->measured = O.mode == M_STARTUP || t >= gMeasStart;
    f->status = ST_PENDING;
    if (atomic_load(&gInflight) >= O.drawables) f->status = ST_SKIPPED;
    os_unfair_lock_unlock(&gFL);
    atomic_store(&gN, i + 1);
    if (f->status == ST_SKIPPED) return;
    self.lastFrameTs = ts;
    double d0 = now();
    id<CAMetalDrawable> d = [self.layer nextDrawable];
    double d1 = now();
    f->drawable_wait = d1 - d0;
    if (!d) { os_unfair_lock_lock(&gFL); f->status = ST_NODRAWABLE; os_unfair_lock_unlock(&gFL); return; }
    id<MTLTexture> tex = d.texture;
    if ((int)tex.width != gDrawW || (int)tex.height != gDrawH) {
        gDrawW = (int)tex.width; gDrawH = (int)tex.height;
        L("DRAWABLE w=%d h=%d format=%lu frame=%ld", gDrawW, gDrawH, (unsigned long)tex.pixelFormat, i);
    }
    id<MTLCommandBuffer> cb = [self.queue commandBuffer];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    if (O.mode == M_CADENCE) {
        double h = fmod((double)self.submittedFrames / 240.0, 1.0) * 6.0;
        double x = 1 - fabs(fmod(h, 2.0) - 1);
        double rgb[3] = {0, 0, 0};
        int hi = (int)h % 6;
        double c = 0.35;
        switch (hi) {
        case 0: rgb[0] = c; rgb[1] = c * x; break;
        case 1: rgb[0] = c * x; rgb[1] = c; break;
        case 2: rgb[1] = c; rgb[2] = c * x; break;
        case 3: rgb[1] = c * x; rgb[2] = c; break;
        case 4: rgb[0] = c * x; rgb[2] = c; break;
        default: rgb[0] = c; rgb[2] = c * x; break;
        }
        rp.colorAttachments[0].texture = tex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(rgb[0] + 0.05, rgb[1] + 0.05, rgb[2] + 0.05, 1);
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        // the bar moves by 1/120 of the width per FRAME: one sweep a second at 120 fps, two seconds at 60 fps
        float pos = (float)(self.submittedFrames % 120) / 120.0f;
        struct { simd_float4 rect, color; } bar = {{-1 + 2 * pos, -1, -1 + 2 * pos + 0.06f, 1}, {1, 1, 1, 1}};
        [enc setRenderPipelineState:self.barPipe];
        [enc setVertexBytes:&bar length:sizeof bar atIndex:0];
        [enc setFragmentBytes:&bar length:sizeof bar atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [self drawCells:enc pipe:self.barPipe frame:self.submittedFrames];
        [enc endEncoding];
    } else {
        if (!self.depthTex || self.depthTex.width != tex.width || self.depthTex.height != tex.height) {
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:tex.width
                                                                                          height:tex.height mipmapped:NO];
            td.usage = MTLTextureUsageRenderTarget;
            td.storageMode = MTLStorageModePrivate;
            if (O.msaa > 1) { td.textureType = MTLTextureType2DMultisample; td.sampleCount = (NSUInteger)O.msaa; }
            self.depthTex = [self.device newTextureWithDescriptor:td];
            if (O.msaa > 1) {
                MTLTextureDescriptor *cd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:tex.width
                                                                                              height:tex.height mipmapped:NO];
                cd.usage = MTLTextureUsageRenderTarget;
                cd.storageMode = MTLStorageModePrivate;
                cd.textureType = MTLTextureType2DMultisample;
                cd.sampleCount = (NSUInteger)O.msaa;
                self.msaaTex = [self.device newTextureWithDescriptor:cd];
            }
            L("TARGETS depth=%lux%lu msaa=%d", (unsigned long)tex.width, (unsigned long)tex.height, O.msaa);
        }
        if (O.msaa > 1) {
            rp.colorAttachments[0].texture = self.msaaTex;
            rp.colorAttachments[0].resolveTexture = tex;
            rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        } else {
            rp.colorAttachments[0].texture = tex;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        }
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.02, 0.025, 0.04, 1);
        rp.depthAttachment.texture = self.depthTex;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        rp.depthAttachment.clearDepth = 1.0;
        Uniforms u;
        [self fillUniforms:&u time:(float)(tgt - gRunStart) aspect:(float)tex.width / (float)tex.height];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [self encodeScene:enc pipe:self.scenePipe uni:&u buffer:self.uniBufs[(NSUInteger)(i % 3)] cull:O.noCull ? MTLCullModeNone : MTLCullModeBack];
        [self drawCells:enc pipe:self.cellPipe frame:self.submittedFrames];
        [enc endEncoding];
    }
    long idx = i;
    atomic_fetch_add(&gInflight, 1);
    [d addPresentedHandler:^(id<MTLDrawable> dr) {
        double p = dr.presentedTime;
        os_unfair_lock_lock(&gFL);
        gF[idx].presented = p;
        gF[idx].presented_cb = 1;
        os_unfair_lock_unlock(&gFL);
    }];
    [cb addCompletedHandler:^(id<MTLCommandBuffer> c) {
        double tc = now();
        MTLCommandBufferStatus st = c.status;
        os_unfair_lock_lock(&gFL);
        gF[idx].completed = tc;
        gF[idx].gpu_start = c.GPUStartTime;
        gF[idx].gpu_end = c.GPUEndTime;
        gF[idx].status = st == MTLCommandBufferStatusCompleted ? ST_DONE : ST_ERROR;
        os_unfair_lock_unlock(&gFL);
        atomic_fetch_sub(&gInflight, 1);
        if (st != MTLCommandBufferStatusCompleted) {
            NSError *e = c.error;
            char desc[512];
            snprintf(desc, sizeof desc, "%s", e ? e.localizedDescription.UTF8String : "none");
            sanitize(desc);
            L("GPUBENCH_GPU_ERROR kind=command_buffer frame=%ld status=%ld domain=%s code=%ld desc=\"%s\"", idx, (long)st,
              e ? e.domain.UTF8String : "none", e ? (long)e.code : 0L, desc);
            finish(3, "gpu_error");
        }
    }];
    [cb presentDrawable:d];
    self.submittedFrames++;
    os_unfair_lock_lock(&gFL);
    f->cpu_submit = now();
    os_unfair_lock_unlock(&gFL);
    [cb commit];
}

// ------------------------------------------------------------------ startup check readback

- (BOOL)readbackCull:(MTLCullMode)cull into:(uint8_t *)px
{
    const NSUInteger W = 256, H = 256;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> ct = [self.device newTextureWithDescriptor:td];
    MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:W height:H mipmapped:NO];
    dd.usage = MTLTextureUsageRenderTarget;
    dd.storageMode = MTLStorageModePrivate;
    id<MTLTexture> dt = [self.device newTextureWithDescriptor:dd];
    id<MTLBuffer> buf = [self.device newBufferWithLength:W * H * 4 options:MTLResourceStorageModeShared];
    if (!ct || !dt || !buf) return NO;
    memset(buf.contents, 0, W * H * 4);
    id<MTLCommandBuffer> cb = [self.queue commandBuffer];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = ct;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0.02, 0.025, 0.04, 1);
    rp.depthAttachment.texture = dt;
    rp.depthAttachment.loadAction = MTLLoadActionClear;
    rp.depthAttachment.storeAction = MTLStoreActionDontCare;
    rp.depthAttachment.clearDepth = 1.0;
    Uniforms u;
    [self fillUniforms:&u time:1.0f aspect:1.0f];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    [self encodeScene:enc pipe:self.scenePipe1 uni:&u buffer:nil cull:cull];
    [enc endEncoding];
    id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
    [bl copyFromTexture:ct sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1) toBuffer:buf
        destinationOffset:0 destinationBytesPerRow:W * 4 destinationBytesPerImage:W * H * 4];
    [bl endEncoding];
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    __block MTLCommandBufferStatus st = MTLCommandBufferStatusNotEnqueued;
    [cb addCompletedHandler:^(id<MTLCommandBuffer> c) { st = c.status; dispatch_semaphore_signal(sem); }];
    [cb commit];
    if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(O.hangTimeout * NSEC_PER_SEC)))) {
        L("GPUBENCH_GPU_ERROR kind=hang what=readback waited_s=%.1f", O.hangTimeout);
        return NO;
    }
    if (st != MTLCommandBufferStatusCompleted) { L("GPUBENCH_GPU_ERROR kind=command_buffer what=readback status=%ld", (long)st); return NO; }
    memcpy(px, buf.contents, W * H * 4);
    return YES;
}

// The cells strip alone (frame k) into a 256x256 texture: row 0 is the top of the drawable.
- (BOOL)readbackCellsFrame:(long)k into:(uint8_t *)px
{
    const NSUInteger W = 256, H = 256;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> ct = [self.device newTextureWithDescriptor:td];
    id<MTLBuffer> buf = [self.device newBufferWithLength:W * H * 4 options:MTLResourceStorageModeShared];
    if (!ct || !buf) return NO;
    id<MTLCommandBuffer> cb = [self.queue commandBuffer];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = ct;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0.5, 0.5, 0.5, 1);
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    [self drawCells:enc pipe:self.barPipe frame:k];
    [enc endEncoding];
    id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
    [bl copyFromTexture:ct sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1) toBuffer:buf
        destinationOffset:0 destinationBytesPerRow:W * 4 destinationBytesPerImage:W * H * 4];
    [bl endEncoding];
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    __block MTLCommandBufferStatus st = MTLCommandBufferStatusNotEnqueued;
    [cb addCompletedHandler:^(id<MTLCommandBuffer> c) { st = c.status; dispatch_semaphore_signal(sem); }];
    [cb commit];
    if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(O.hangTimeout * NSEC_PER_SEC)))) {
        L("GPUBENCH_GPU_ERROR kind=hang what=cells-readback waited_s=%.1f", O.hangTimeout);
        return NO;
    }
    if (st != MTLCommandBufferStatusCompleted) { L("GPUBENCH_GPU_ERROR kind=command_buffer what=cells-readback status=%ld", (long)st); return NO; }
    memcpy(px, buf.contents, W * H * 4);
    return YES;
}

// 1 = the strip shows exactly cell (k % N) white, the other cells black, the clear colour below the strip
- (int)checkCells
{
    if (O.cells <= 0) return 1;
    uint8_t *px = malloc(256 * 256 * 4);
    long k = 5 % O.cells + O.cells;   // a frame number past one wrap
    if (![self readbackCellsFrame:k into:px]) { free(px); return -1; }
    int white = 0, black = 0, wrong = 0, below = 0;
    const int row = 12, rowBelow = 128;   // 12 of 256 lies in the strip (top 12 %), 128 below it
    for (int x = 0; x < 256; x++) {
        uint8_t *p = &px[(row * 256 + x) * 4];
        int cell = x * O.cells / 256, centre = abs((x * O.cells) % 256 - 128) < 64;   // the middle half of each cell only
        if (!centre) continue;
        int lum = (p[0] + p[1] + p[2]) / 3;
        if (cell == (int)(k % O.cells)) { if (lum > 240) white++; else wrong++; }
        else { if (lum < 16) black++; else wrong++; }
        uint8_t *q = &px[(rowBelow * 256 + x) * 4];
        if (abs(q[0] - 128) < 12 && abs(q[1] - 128) < 12 && abs(q[2] - 128) < 12) below++;
    }
    free(px);
    int ok = white > 0 && black > 0 && wrong == 0 && below > 0;
    L("CELLS_CHECK ok=%d cells=%d frame=%ld lit_cell=%ld white=%d black=%d wrong=%d below_clear=%d", ok, O.cells, k, k % O.cells, white, black, wrong, below);
    return ok;
}

- (int)startupFinish
{
    const int N = 256 * 256;
    uint8_t *a = malloc(N * 4), *b = malloc(N * 4);
    int rc = 0;
    BOOL okA = [self readbackCull:MTLCullModeBack into:a];
    BOOL okB = okA && [self readbackCull:MTLCullModeNone into:b];
    if (!okA || !okB) { free(a); free(b); return 3; }
    long lit = 0, diff = 0, colours = 0;
    uint32_t seen[64] = {0};
    for (int i = 0; i < N; i++) {
        uint8_t *p = &a[i * 4], *q = &b[i * 4];
        int mx = p[0] > p[1] ? p[0] : p[1];
        mx = mx > p[2] ? mx : p[2];
        if (mx > 48) lit++;
        if (abs(p[0] - q[0]) > 8 || abs(p[1] - q[1]) > 8 || abs(p[2] - q[2]) > 8) diff++;
        int bin = ((p[2] >> 6) << 4) | ((p[1] >> 6) << 2) | (p[0] >> 6);
        if (!(seen[bin >> 5] & (1u << (bin & 31)))) { seen[bin >> 5] |= 1u << (bin & 31); colours++; }
    }
    double litPct = 100.0 * (double)lit / N, diffPct = 100.0 * (double)diff / N;
    long done = 0, presented = 0;
    char gms[128] = "";
    os_unfair_lock_lock(&gFL);
    long n = atomic_load(&gN);
    for (long i = 0; i < n; i++) {
        if (gF[i].status == ST_DONE) {
            done++;
            char one[24];
            snprintf(one, sizeof one, "%s%.2f", done > 1 ? "/" : "", gF[i].gpu_end > gF[i].gpu_start && gF[i].gpu_start > 0 ? (gF[i].gpu_end - gF[i].gpu_start) * 1000 : -1.0);
            strlcat(gms, one, sizeof gms);
        }
        if (gF[i].presented > 0) presented++;
    }
    os_unfair_lock_unlock(&gFL);
    L("READBACK size=256x256 lit_pct=%.2f cull_diff_pct=%.2f colour_bins=%ld", litPct, diffPct, colours);
    int cellsOk = [self checkCells];
    if (cellsOk < 0) { free(a); free(b); return 3; }
    if (done >= 3 && litPct >= 1.0 && diffPct <= 2.0 && colours >= 3 && cellsOk) {
        L("GPUBENCH_READY frames=%ld presented=%ld gpu_ms=%s drawable=%dx%d readback_lit_pct=%.2f cull_diff_pct=%.2f shaders=%s", done, presented, gms,
          gDrawW, gDrawH, litPct, diffPct, gShaderPath);
    } else {
        L("GPUBENCH_READBACK_FAIL frames=%ld lit_pct=%.2f cull_diff_pct=%.2f colour_bins=%ld cells_ok=%d (want >= 3 frames, lit >= 1 %%, "
          "cull diff <= 2 %%, >= 3 colour bins, the cells strip right)", done, litPct, diffPct, colours, cellsOk);
        rc = 4;
    }
    free(a); free(b);
    return rc;
}
@end

static CVReturn cvTick(CVDisplayLinkRef l, const CVTimeStamp *nowTs, const CVTimeStamp *outTs, CVOptionFlags fi, CVOptionFlags *fo, void *ctx)
{
    @autoreleasepool {
        [(__bridge Bench *)ctx tickTs:hostToSec(nowTs->hostTime) target:hostToSec(outTs->hostTime)];
    }
    return kCVReturnSuccess;
}

// ---------------------------------------------------------------------------------------------------------------- finish

static dispatch_queue_t gCtlQueue;
static long gNextPeriod = 1;   // the next period window to report (watchdog; finalReport flushes the rest on gCtlQueue)

static void writeCsv(void)
{
    if (!O.csv[0]) return;
    FILE *c = fopen(O.csv, "w");
    if (!c) { L("GPUBENCH_NOTE frames-csv %s: cannot open", O.csv); return; }
    fprintf(c, "idx,measured,status,dl_ts_ms,dl_target_ms,cpu_begin_ms,drawable_wait_ms,cpu_submit_ms,gpu_start_ms,gpu_end_ms,completed_ms,presented_ms,presented_cb\n");
    os_unfair_lock_lock(&gFL);
    long n = atomic_load(&gN);
#define R(x) ((x) > 0 ? ((x) - gRunStart) * 1000.0 : 0.0)
    for (long i = 0; i < n; i++) {
        Frame *f = &gF[i];
        fprintf(c, "%ld,%d,%d,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%d\n", i, f->measured, f->status, R(f->dl_ts), R(f->dl_target),
                R(f->cpu_begin), f->drawable_wait * 1000.0, R(f->cpu_submit), R(f->gpu_start), R(f->gpu_end), R(f->completed),
                R(f->presented), f->presented_cb);
    }
#undef R
    os_unfair_lock_unlock(&gFL);
    fclose(c);
    L("FRAMES_CSV path=%s rows=%ld", O.csv, n);
}

static void finalReport(int rc, const char *why)
{
    if (O.mode == M_MODES) { L("GPUBENCH_END rc=%d", rc); return; }
    if (O.mode == M_STARTUP && rc == 0) rc = [gBench startupFinish];
    if (O.mode == M_STARTUP) { writeCsv(); L("GPUBENCH_END rc=%d", rc); return; }
    double end = gEndTime;
    if (gMeasEnd > 0 && end > gMeasEnd) end = gMeasEnd;
    // the periods that closed while the run ended (the last one closes exactly at the end of a timed run)
    dispatch_sync(gCtlQueue, ^{
        while (gMeasStart > 0 && gMeasStart + gNextPeriod * O.period <= end + 1e-6) {
            WStats pw;
            windowStats(gMeasStart + (gNextPeriod - 1) * O.period, gMeasStart + gNextPeriod * O.period, &pw);
            printWindow("GPUBENCH_PERIOD", gNextPeriod * O.period, &pw);
            gNextPeriod++;
        }
    });
    WStats w;
    double a = gMeasStart > 0 ? gMeasStart : end, b = end > a ? end : a;
    windowStats(a, b, &w);
    double elapsed = b - a;
    long presentedAll = 0, gpuAll = 0, warm = 0;
    os_unfair_lock_lock(&gFL);
    long n = atomic_load(&gN);
    for (long i = 0; i < n; i++) {
        if (gF[i].measured && gF[i].presented > 0) presentedAll++;
        if (gF[i].measured && gF[i].gpu_start > 0 && gF[i].gpu_end > gF[i].gpu_start) gpuAll++;
        if (!gF[i].measured && gF[i].cpu_submit > 0) warm++;
    }
    os_unfair_lock_unlock(&gFL);
    printWindow("GPUBENCH_TOTAL", elapsed, &w);
    if (presentedAll > 0) L("PRESENTED_TIME=available frames_with_presented_time=%ld submitted=%ld", presentedAll, w.submitted);
    else L("PRESENTED_TIME=unavailable (no drawable reported a nonzero presentedTime; p50/p95/p99/max/hist/fps are GPU completion intervals, src=completion)");
    if (gpuAll == 0) L("GPU_TIME=unavailable (GPUStartTime/GPUEndTime were 0)");
    NSDictionary *hist = @{@"le_9_5": @(w.hist[0]), @"9_5_12_5": @(w.hist[1]), @"12_5_18": @(w.hist[2]), @"18_26": @(w.hist[3]),
                           @"26_35": @(w.hist[4]), @"gt_35": @(w.hist[5])};
    NSDictionary *sum = @{
        @"mode": @(modeName(O.mode)), @"version": @GPUBENCH_VERSION, @"device": gDeviceName, @"shaders": @(gShaderPath),
        @"link": gLinkKind == 1 ? @"nsview-cadisplaylink" : gLinkKind == 2 ? @"cvdisplaylink" : @"none",
        @"rc": @(rc), @"ended": @(why), @"requested_s": @(O.seconds), @"elapsed_s": pj(elapsed), @"warmup_s": @(O.warmup),
        @"warmup_frames": @(warm), @"fps_target": @(O.fps), @"display_sync": @(!O.noDisplaySync),
        @"submitted": @(w.submitted), @"completed": @(w.completed), @"presented": @(w.presented), @"not_shown": @(w.notShown),
        @"skipped": @(w.skipped), @"nil_drawable": @(w.nilDrawable), @"errors": @(w.errors),
        @"presented_time": presentedAll > 0 ? @"available" : @"unavailable", @"gpu_time": gpuAll > 0 ? @"available" : @"unavailable",
        @"interval_source": w.srcPresent ? @"present" : @"completion", @"fps": pj(w.fps),
        @"present_ms": pctJson(w.present), @"completion_interval_ms": pctJson(w.completion), @"hist_ms": hist,
        @"over_16_7": @(w.over16), @"over_33_3": @(w.over33), @"display_link_ms": pctJson(w.dl), @"gpu_ms": pctJson(w.gpu),
        @"cpu_interval_ms": pctJson(w.cpuInt), @"cpu_encode_ms": pctJson(w.cpuEnc), @"drawable_wait_ms": pctJson(w.drawWait),
        @"latency_ms": pctJson(w.latency), @"drawable": @{@"w": @(gDrawW), @"h": @(gDrawH), @"msaa": @(O.msaa)},
        @"instances": @(O.mode == M_BENCH3D ? O.instances : 0), @"triangles_per_frame": @(O.mode == M_BENCH3D ? gTriangles : 0),
        @"lights": @(O.lights), @"fullscreen": @(O.fullscreen), @"borderless": @(O.borderless), @"occlusion_changes": @(gOcclusionChanges),
        @"first_link_duration_ms": pj(gFirstLinkDuration * 1000), @"cells": @(O.cells)};
    NSData *js = [NSJSONSerialization dataWithJSONObject:sum options:NSJSONWritingSortedKeys error:nil];
    NSString *jss = js ? [[NSString alloc] initWithData:js encoding:NSUTF8StringEncoding] : @"{}";
    L("GPUBENCH_SUMMARY %s", jss.UTF8String);
    writeCsv();
    L("GPUBENCH_END rc=%d", rc);
}

static void finish(int rc, const char *why)
{
    if (atomic_exchange(&gFinishing, 1)) return;
    atomic_store(&gStopping, 1);
    gEndTime = now();
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        if (strcmp(why, "hang") && O.mode != M_MODES) {
            double t0 = now();
            while (atomic_load(&gInflight) > 0 && now() - t0 < 2.0) usleep(10000);
            usleep(300000);   // presented handlers arrive after the completion
        }
        finalReport(rc, why);
        if (gOut) { fflush(gOut); fclose(gOut); gOut = NULL; }
        fflush(stdout);
        _exit(rc);
    });
}

// ---------------------------------------------------------------------------------------------------------------- watchdog

static void watchdog(void)
{
    static int stalled;
    static double stallFrom;
    if (atomic_load(&gFinishing)) return;
    double t = now();
    if (O.mode == M_MODES) return;
    if (gRunStart == 0) {
        if (gWindowShown > 0 && t - gWindowShown > 20) {
            L("GPUBENCH_ERROR kind=no_ticks what=\"no display-link tick %.0f s after the window opened\"", t - gWindowShown);
            finish(2, "no_ticks");
        }
        return;
    }
    // a command buffer without completion for --hang-timeout s: a GPU hang
    long n = atomic_load(&gN);
    double oldest = 0;
    long oldestIdx = -1;
    os_unfair_lock_lock(&gFL);
    for (long i = n - 1; i >= 0 && i >= n - 64; i--)
        if (gF[i].status == ST_PENDING && gF[i].cpu_submit > 0 && (oldest == 0 || gF[i].cpu_submit < oldest)) { oldest = gF[i].cpu_submit; oldestIdx = i; }
    os_unfair_lock_unlock(&gFL);
    if (oldest > 0 && t - oldest > O.hangTimeout) {
        L("GPUBENCH_GPU_ERROR kind=hang frame=%ld pending_s=%.2f inflight=%d (no command buffer completion for %.1f s)", oldestIdx, t - oldest,
          atomic_load(&gInflight), O.hangTimeout);
        finish(3, "hang");
        return;
    }
    // display-link stalls (window occluded, display asleep, main thread blocked)
    if (!stalled && t - gLastTick > 5) { stalled = 1; stallFrom = gLastTick; L("GPUBENCH_STALL t=%.1f no display-link tick for %.1f s", t - gRunStart, t - gLastTick); }
    else if (stalled && gLastTick > stallFrom) { stalled = 0; L("GPUBENCH_STALL_END t=%.1f stalled_s=%.1f", t - gRunStart, gLastTick - stallFrom); }
    if (O.mode == M_STARTUP) {
        long done = 0, sub = 0;
        os_unfair_lock_lock(&gFL);
        for (long i = 0; i < n; i++) { if (gF[i].cpu_submit > 0) sub++; if (gF[i].status == ST_DONE) done++; }
        os_unfair_lock_unlock(&gFL);
        if (sub >= 3 && done >= 3) finish(0, "startup");
        else if (t - gRunStart > 30) { L("GPUBENCH_ERROR kind=startup what=\"3 frames not done in 30 s (submitted %ld, done %ld)\"", sub, done); finish(2, "startup_timeout"); }
        return;
    }
    // periods: window k is [start + (k-1)P, start + kP), reported 0.5 s after it closed (presented handlers arrive late)
    if (gMeasStart > 0 && t >= gMeasStart + gNextPeriod * O.period + 0.5 && gMeasStart + gNextPeriod * O.period <= gMeasEnd + 1e-6) {
        WStats w;
        windowStats(gMeasStart + (gNextPeriod - 1) * O.period, gMeasStart + gNextPeriod * O.period, &w);
        printWindow("GPUBENCH_PERIOD", gNextPeriod * O.period, &w);
        gNextPeriod++;
    }
    // the run ends at its time even when no tick comes
    if (gMeasEnd > 0 && t >= gMeasEnd + 1.0) finish(0, "time");
}

// ---------------------------------------------------------------------------------------------------------------- main

int main(int argc, const char **argv)
{
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0);
        const char *err = parseArgs(argc, argv);
        gOut = fopen(O.out, "w");
        if (!gOut) fprintf(stderr, "PianoGpuBench: cannot open --out %s\n", O.out);
        if (err) {
            L("GPUBENCH_START mode=%s version=%s device=\"none\" shaders=none pid=%d", modeName(O.mode), GPUBENCH_VERSION, getpid());
            L("GPUBENCH_USAGE_ERROR %s", err);
            L("GPUBENCH_END rc=1");
            return 1;
        }
        long cap = (long)((O.seconds + O.warmup + 60) * 250) + 2000;
        gCap = cap;
        gF = calloc((size_t)cap, sizeof(Frame));
        gTicks = calloc((size_t)cap, sizeof(double));
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (dev) gDeviceName = dev.name;
        char dn[256];
        snprintf(dn, sizeof dn, "%s", gDeviceName.UTF8String);
        sanitize(dn);
        id<MTLLibrary> lib = nil;
        char shaderNote[600] = "";
        double ls0 = now();
        if (dev && O.mode != M_MODES) {
            NSBundle *b = [NSBundle mainBundle];
            NSString *mlib = [b pathForResource:@"default" ofType:@"metallib"];
            NSError *e = nil;
            if (mlib && !O.runtimeShaders) {
                lib = [dev newLibraryWithURL:[NSURL fileURLWithPath:mlib] error:&e];
                if (lib) gShaderPath = "precompiled";
                else snprintf(shaderNote, sizeof shaderNote, "SHADERS fallback_from=precompiled error=\"%s\"", e.localizedDescription.UTF8String);
            }
            if (!lib) {
                NSString *srcPath = [b pathForResource:@"PianoGpuBench" ofType:@"metal"];
                NSString *src = srcPath ? [NSString stringWithContentsOfFile:srcPath encoding:NSUTF8StringEncoding error:&e] : nil;
                if (src) {
                    MTLCompileOptions *co = [MTLCompileOptions new];
                    lib = [dev newLibraryWithSource:src options:co error:&e];
                    if (lib) gShaderPath = "runtime";
                }
                if (!lib) gShaderPath = "failed";
                if (!lib && !shaderNote[0]) snprintf(shaderNote, sizeof shaderNote, "SHADERS error=\"%s\" source=%s", e ? e.localizedDescription.UTF8String : "none",
                                                     srcPath ? "bundle" : "missing");
            }
        }
        double ls1 = now();
        L("GPUBENCH_START mode=%s version=%s device=\"%s\" shaders=%s pid=%d CELLS=%d", modeName(O.mode), GPUBENCH_VERSION, dn, gShaderPath, getpid(),
          O.mode == M_MODES ? 0 : O.cells);
        sanitize(shaderNote);
        if (shaderNote[0]) L("%s", shaderNote);
        NSProcessInfo *pi = [NSProcessInfo processInfo];
        L("GPUBENCH_CONFIG os=\"%s\" seconds=%.1f fps=%d instances=%d subdiv=%d lights=%d msaa=%d res=%dx%d window=%dx%d fullscreen=%d borderless=%d "
          "warmup=%.1f period=%.1f hang_timeout=%.1f drawables=%d link=%s display_sync=%d cull=%s cells=%d out=%s csv=%s",
          pi.operatingSystemVersionString.UTF8String, O.seconds, O.fps, O.instances, O.subdiv, O.lights, O.msaa, O.resW, O.resH, O.winW, O.winH,
          O.fullscreen, O.borderless, O.warmup, O.period, O.hangTimeout, O.drawables, O.forceCv ? "cv" : "auto", !O.noDisplaySync,
          O.noCull ? "none" : "back", O.cells, O.out, O.csv[0] ? O.csv : "none");
        if (!dev) { L("GPUBENCH_ERROR kind=device what=\"MTLCreateSystemDefaultDevice returned nil\""); L("GPUBENCH_END rc=2"); return 2; }
        if (O.mode != M_MODES) {
            if (!lib) { L("GPUBENCH_ERROR kind=shaders what=\"no shader library\""); L("GPUBENCH_END rc=2"); return 2; }
            L("SHADERS path=%s load_ms=%.1f", gShaderPath, (ls1 - ls0) * 1000);
        }
        // SIGTERM / SIGINT end the run with its summary
        gCtlQueue = dispatch_queue_create("piano.gpubench.ctl", DISPATCH_QUEUE_SERIAL);
        static dispatch_source_t sigT, sigI, wd;
        signal(SIGTERM, SIG_IGN);
        signal(SIGINT, SIG_IGN);
        sigT = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, gCtlQueue);
        dispatch_source_set_event_handler(sigT, ^{ L("GPUBENCH_SIGNAL TERM"); finish(143, "sigterm"); });
        dispatch_resume(sigT);
        sigI = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGINT, 0, gCtlQueue);
        dispatch_source_set_event_handler(sigI, ^{ L("GPUBENCH_SIGNAL INT"); finish(130, "sigint"); });
        dispatch_resume(sigI);
        wd = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, gCtlQueue);
        dispatch_source_set_timer(wd, dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC), 100 * NSEC_PER_MSEC, 10 * NSEC_PER_MSEC);
        dispatch_source_set_event_handler(wd, ^{ watchdog(); });
        dispatch_resume(wd);

        NSApplication *app = [NSApplication sharedApplication];
        [app setActivationPolicy:NSApplicationActivationPolicyRegular];
        gBench = [Bench new];
        gBench.device = dev;
        gBench.library = lib;
        app.delegate = gBench;
        [app run];
    }
    return 0;
}
