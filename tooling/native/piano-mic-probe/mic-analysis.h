// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang. All rights reserved.
/*
 * piano-mic-probe's signal analysis: WAV read/write, levels, a Welch power spectrum, the test tone's bin against the local noise
 * floor, and the tone's onset in a capture. Pure C (libm only), so the host tests (tests/test-mic-analysis.py through
 * `piano-mic-probe --analyze`) run exactly the code the probe runs on the tablet.
 *
 * Units: levels are dBFS of the RMS (20 log10 rms; a full-scale sine is -3.01 dBFS), spectra are mean-square per bin (one-sided,
 * Hann window, normalised so that the bins of a component sum to its mean square).
 */
#ifndef PIANO_MIC_ANALYSIS_H
#define PIANO_MIC_ANALYSIS_H

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MPA_NFFT 8192
#define MPA_MAX_CH 8
#define MPA_MAX_FILE (1024u * 1024u * 1024u)

typedef struct {
    size_t n;
    double rms_dbfs, peak_dbfs, dc, zero_pct, clip_pct;
} mpa_level;

typedef struct {
    int segments;            /* Welch segments averaged (0: the window is shorter than one segment) */
    int nfft;
    double f0, bin_hz;
    double tone_bin_db;      /* the strongest bin within +-3 bins of f0 */
    double floor_db;         /* the median bin of 0.5 f0 .. 1.9 f0 without f0 +-60 Hz (the local noise floor) */
    double snr_db;           /* tone_bin_db - floor_db: the pass criterion */
    double tone_dbfs;        /* the f0 component's RMS (its bins summed) */
    double peak_hz, peak_db; /* the strongest bin 100 Hz .. 0.45 rate (parabolic interpolation) */
    double wide_floor_db;    /* the median bin 150 Hz .. min(16 kHz, 0.45 rate) */
} mpa_tone;

typedef struct {
    float *x;                /* channel 0 as float */
    size_t frames;
    double rate;
    int channels, bits, is_float, format_tag;
    double ch_rms_dbfs[MPA_MAX_CH];
    int data_clamped;        /* the data chunk claimed more bytes than the file holds */
} mpa_wav;

static inline double mpa_db10(double power) { return power > 1e-30 ? 10.0 * log10(power) : -300.0; }
static inline double mpa_db20(double amp) { return amp > 1e-15 ? 20.0 * log10(amp) : -300.0; }

static inline void mpa_levels(const float *x, size_t n, mpa_level *o)
{
    double ss = 0, sum = 0, peak = 0;
    size_t zeros = 0, clips = 0;
    for (size_t i = 0; i < n; i++) {
        double v = x[i], a = fabs(v);
        ss += v * v;
        sum += v;
        if (a > peak) peak = a;
        if (v == 0) zeros++;
        if (a >= 0.999) clips++;
    }
    o->n = n;
    o->rms_dbfs = n ? mpa_db20(sqrt(ss / (double)n)) : -300.0;
    o->peak_dbfs = mpa_db20(peak);
    o->dc = n ? sum / (double)n : 0;
    o->zero_pct = n ? 100.0 * (double)zeros / (double)n : 100.0;
    o->clip_pct = n ? 100.0 * (double)clips / (double)n : 0;
}

/* In-place iterative radix-2 complex FFT, n a power of two. */
static inline void mpa_fft(double *re, double *im, int n)
{
    for (int i = 1, j = 0; i < n; i++) {
        int bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            double t = re[i]; re[i] = re[j]; re[j] = t;
            t = im[i]; im[i] = im[j]; im[j] = t;
        }
    }
    for (int len = 2; len <= n; len <<= 1) {
        double ang = -2.0 * M_PI / len;
        int half = len >> 1;
        for (int k = 0; k < half; k++) {
            double wr = cos(ang * k), wi = sin(ang * k);
            for (int i = k; i < n; i += len) {
                double xr = re[i + half] * wr - im[i + half] * wi;
                double xi = re[i + half] * wi + im[i + half] * wr;
                re[i + half] = re[i] - xr; im[i + half] = im[i] - xi;
                re[i] += xr; im[i] += xi;
            }
        }
    }
}

static inline int mpa_cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

/* The median of psd[lo..hi) without the bins for which skip(f) is true (f0 harmonics). Returns 0 when no bin qualifies. */
static inline double mpa_band_median(const double *psd, int lo, int hi, double bin_hz, double f0, int skip_harmonics, int only_f0)
{
    if (hi <= lo) return 0;
    double *v = malloc(sizeof(double) * (size_t)(hi - lo));
    int m = 0;
    if (!v) return 0;
    for (int k = lo; k < hi; k++) {
        double f = k * bin_hz;
        int skip = 0;
        if (f0 > 0 && (skip_harmonics || only_f0)) {
            for (int h = 1; h <= (only_f0 ? 1 : 8); h++)
                if (fabs(f - h * f0) < 60.0) skip = 1;
        }
        if (!skip) v[m++] = psd[k];
    }
    double r = 0;
    if (m) {
        qsort(v, (size_t)m, sizeof(double), mpa_cmp_double);
        r = (m & 1) ? v[m / 2] : 0.5 * (v[m / 2 - 1] + v[m / 2]);
    }
    free(v);
    return r;
}

/* Welch spectrum of x[0..n) and the f0 tone against the local floor. Segments of MPA_NFFT (or the largest power of two >= 1024
 * that fits), Hann, 50 % overlap. Returns 0, or -1 when the window is too short or memory is short. */
static inline int mpa_tone_snr(const float *x, size_t n, double rate, double f0, mpa_tone *o)
{
    memset(o, 0, sizeof *o);
    o->f0 = f0;
    o->tone_bin_db = o->floor_db = o->tone_dbfs = o->peak_db = o->wide_floor_db = -300.0;
    int nfft = MPA_NFFT;
    while (nfft > 1024 && (size_t)nfft > n) nfft >>= 1;
    if ((size_t)nfft > n || rate <= 0) return -1;
    double *re = malloc(sizeof(double) * nfft), *im = malloc(sizeof(double) * nfft), *w = malloc(sizeof(double) * nfft);
    double *psd = calloc((size_t)nfft / 2 + 1, sizeof(double));
    if (!re || !im || !w || !psd) { free(re); free(im); free(w); free(psd); return -1; }
    double s2 = 0;
    for (int i = 0; i < nfft; i++) {
        w[i] = 0.5 * (1.0 - cos(2.0 * M_PI * i / nfft));
        s2 += w[i] * w[i];
    }
    int hop = nfft / 2, segs = 0;
    for (size_t start = 0; start + (size_t)nfft <= n; start += (size_t)hop) {
        double mean = 0;
        for (int i = 0; i < nfft; i++) mean += x[start + i];
        mean /= nfft;
        for (int i = 0; i < nfft; i++) { re[i] = (x[start + i] - mean) * w[i]; im[i] = 0; }
        mpa_fft(re, im, nfft);
        for (int k = 1; k < nfft / 2; k++) psd[k] += 2.0 * (re[k] * re[k] + im[k] * im[k]) / ((double)nfft * s2);
        segs++;
    }
    for (int k = 0; k <= nfft / 2; k++) psd[k] /= segs;
    double bin = rate / nfft;
    o->segments = segs;
    o->nfft = nfft;
    o->bin_hz = bin;
    int top = (int)(0.45 * rate / bin);
    if (top > nfft / 2 - 1) top = nfft / 2 - 1;
    if (f0 > 0 && f0 < 0.45 * rate) {
        int k0 = (int)lround(f0 / bin), best = k0;
        double sum = 0;
        for (int k = k0 - 3; k <= k0 + 3; k++) {
            if (k < 1 || k >= nfft / 2) continue;
            sum += psd[k];
            if (psd[k] > psd[best]) best = k;
        }
        o->tone_bin_db = mpa_db10(psd[best]);
        o->tone_dbfs = mpa_db10(sum);
        int lo = (int)ceil(0.5 * f0 / bin), hi = (int)floor(1.9 * f0 / bin);
        if (lo < 1) lo = 1;
        if (hi > top) hi = top;
        o->floor_db = mpa_db10(mpa_band_median(psd, lo, hi, bin, f0, 0, 1));
        o->snr_db = o->tone_bin_db - o->floor_db;
    }
    int lo = (int)ceil(100.0 / bin), pk = lo;
    for (int k = lo; k < top; k++) if (psd[k] > psd[pk]) pk = k;
    double fpk = pk;
    if (pk > 1 && pk < top - 1 && psd[pk - 1] > 0 && psd[pk + 1] > 0 && psd[pk] > 0) {
        double a = log(psd[pk - 1]), b = log(psd[pk]), c = log(psd[pk + 1]), d = a - 2 * b + c;
        if (d < 0) fpk = pk + 0.5 * (a - c) / d;
    }
    o->peak_hz = fpk * bin;
    o->peak_db = mpa_db10(psd[pk]);
    int wlo = (int)ceil(150.0 / bin), whi = (int)floor((16000.0 < 0.45 * rate ? 16000.0 : 0.45 * rate) / bin);
    o->wide_floor_db = mpa_db10(mpa_band_median(psd, wlo, whi, bin, f0, 1, 0));
    free(re); free(im); free(w); free(psd);
    return 0;
}

/* The f0 envelope: |mean over the last m samples of x e^{-j 2 pi f0 t}| for i in [from, to); m = 4 whole periods (>= 1 ms). The
 * value at i describes the window ending at i, i.e. it lags the signal by m/2. Caller frees. */
static inline float *mpa_envelope(const float *x, size_t n, double rate, double f0, size_t from, size_t to, int *m_out)
{
    if (to > n) to = n;
    if (from >= to || f0 <= 0 || rate <= 0) return NULL;
    int m = (int)lround(4.0 * rate / f0);
    if (m < (int)(rate / 1000.0)) m = (int)(rate / 1000.0);
    if (m < 4) m = 4;
    float *e = malloc(sizeof(float) * (to - from));
    if (!e) return NULL;
    size_t start = from >= (size_t)m ? from - (size_t)m : 0;
    double sr = 0, si = 0, w = 2.0 * M_PI * f0 / rate;
    double *ring_r = calloc((size_t)m, sizeof(double)), *ring_i = calloc((size_t)m, sizeof(double));
    if (!ring_r || !ring_i) { free(e); free(ring_r); free(ring_i); return NULL; }
    for (size_t i = start; i < to; i++) {
        int slot = (int)(i % (size_t)m);
        double ph = w * (double)i;
        double vr = x[i] * cos(ph), vi = -x[i] * sin(ph);
        sr += vr - ring_r[slot];
        si += vi - ring_i[slot];
        ring_r[slot] = vr;
        ring_i[slot] = vi;
        if (i >= from) e[i - from] = (float)(sqrt(sr * sr + si * si) / m);
    }
    free(ring_r);
    free(ring_i);
    *m_out = m;
    return e;
}

static inline int mpa_cmp_float(const void *a, const void *b)
{
    float x = *(const float *)a, y = *(const float *)b;
    return x < y ? -1 : x > y;
}

static inline double mpa_envelope_median(const float *x, size_t n, double rate, double f0, size_t from, size_t to)
{
    int m = 0;
    if (to > n) to = n;
    float *e = mpa_envelope(x, n, rate, f0, from, to, &m);
    if (!e) return 0;
    size_t cnt = to - from;
    qsort(e, cnt, sizeof(float), mpa_cmp_float);
    double r = e[cnt / 2];
    free(e);
    return r;
}

typedef struct {
    int found;
    double onset_frame;      /* where the f0 envelope first reaches half the steady level (lag removed) */
    double steady_amp_db, quiet_amp_db, contrast_db;
} mpa_onset;

/* The tone onset: the first frame in [search_from, search_to) where the f0 envelope reaches 0.5 x the steady level (the median
 * envelope of the steady window) and stays there for 2 ms. Needs the steady level >= 12 dB above the quiet window's (when given). */
static inline void mpa_find_onset(const float *x, size_t n, double rate, double f0, size_t search_from, size_t search_to,
                           size_t steady_from, size_t steady_to, size_t quiet_from, size_t quiet_to, mpa_onset *o)
{
    memset(o, 0, sizeof *o);
    o->onset_frame = -1;
    o->steady_amp_db = o->quiet_amp_db = -300.0;
    if (steady_to > n) steady_to = n;
    if (steady_from >= steady_to) return;
    double steady = mpa_envelope_median(x, n, rate, f0, steady_from, steady_to);
    double quiet = quiet_to > quiet_from ? mpa_envelope_median(x, n, rate, f0, quiet_from, quiet_to) : 0;
    o->steady_amp_db = mpa_db20(steady);
    o->quiet_amp_db = mpa_db20(quiet);
    o->contrast_db = o->steady_amp_db - o->quiet_amp_db;
    if (steady <= 0 || (quiet_to > quiet_from && steady < 4.0 * quiet)) return;
    int m = 0;
    if (search_to > n) search_to = n;
    float *e = mpa_envelope(x, n, rate, f0, search_from, search_to, &m);
    if (!e) return;
    size_t cnt = search_to - search_from, hold = (size_t)(0.002 * rate);
    for (size_t i = 0; i + hold < cnt; i++) {
        if (e[i] < 0.5 * steady) continue;
        size_t j = 0;
        while (j < hold && e[i + j] >= 0.5 * steady) j++;
        if (j == hold) {
            o->found = 1;
            o->onset_frame = (double)(search_from + i) - m / 2.0;
            break;
        }
    }
    free(e);
}

static inline uint32_t mpa_le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static inline uint16_t mpa_le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

/* Reads a RIFF/WAVE file: PCM 8/16/24/32, float 32/64, WAVE_FORMAT_EXTENSIBLE of either; any other chunks skipped. Channel 0 goes
 * to w->x; every channel's RMS to ch_rms_dbfs. Returns 0, or -1 with a reason in err. */
static inline int mpa_wav_read(const char *path, mpa_wav *w, char *err, size_t errlen)
{
    memset(w, 0, sizeof *w);
    FILE *f = fopen(path, "rb");
    if (!f) { snprintf(err, errlen, "open_failed"); return -1; }
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (len < 12 || (unsigned long)len > MPA_MAX_FILE) { fclose(f); snprintf(err, errlen, "size_%ld", len); return -1; }
    uint8_t *b = malloc((size_t)len);
    if (!b || fread(b, 1, (size_t)len, f) != (size_t)len) { fclose(f); free(b); snprintf(err, errlen, "read_failed"); return -1; }
    fclose(f);
    int rc = -1;
    if (memcmp(b, "RIFF", 4) || memcmp(b + 8, "WAVE", 4)) { snprintf(err, errlen, "not_riff_wave"); goto out; }
    const uint8_t *fmt = NULL, *data = NULL;
    size_t fmt_len = 0, data_len = 0, pos = 12;
    while (pos + 8 <= (size_t)len) {
        uint32_t clen = mpa_le32(b + pos + 4);
        const uint8_t *body = b + pos + 8;
        size_t avail = (size_t)len - pos - 8;
        if (!memcmp(b + pos, "fmt ", 4)) { fmt = body; fmt_len = clen < avail ? clen : avail; }
        else if (!memcmp(b + pos, "data", 4)) {
            data = body;
            data_len = clen;
            if (data_len > avail) { data_len = avail; w->data_clamped = 1; }
            break;
        }
        if (clen > avail) break;
        pos += 8 + (size_t)clen + (clen & 1);
    }
    if (!fmt || fmt_len < 16) { snprintf(err, errlen, "no_fmt_chunk"); goto out; }
    if (!data) { snprintf(err, errlen, "no_data_chunk"); goto out; }
    int tag = mpa_le16(fmt), ch = mpa_le16(fmt + 2), bits = mpa_le16(fmt + 14), align = mpa_le16(fmt + 12);
    double rate = mpa_le32(fmt + 4);
    if (tag == 0xFFFE && fmt_len >= 40) tag = mpa_le16(fmt + 24);
    w->format_tag = tag;
    if (tag != 1 && tag != 3) { snprintf(err, errlen, "unsupported_format_tag_%d", tag); goto out; }
    if (ch < 1 || rate < 1000 || rate > 768000) { snprintf(err, errlen, "bad_fmt_ch%d_rate%.0f", ch, rate); goto out; }
    int bps = bits / 8;
    if ((tag == 1 && bits != 8 && bits != 16 && bits != 24 && bits != 32) || (tag == 3 && bits != 32 && bits != 64) ||
        align != bps * ch) {
        snprintf(err, errlen, "unsupported_layout_tag%d_bits%d_align%d", tag, bits, align);
        goto out;
    }
    size_t frames = data_len / (size_t)align;
    w->x = malloc(sizeof(float) * (frames ? frames : 1));
    if (!w->x) { snprintf(err, errlen, "no_memory"); goto out; }
    double ss[MPA_MAX_CH] = {0};
    for (size_t i = 0; i < frames; i++) {
        for (int c = 0; c < ch; c++) {
            const uint8_t *p = data + i * (size_t)align + (size_t)c * (size_t)bps;
            double v;
            if (tag == 3) {
                if (bits == 32) { float fv; uint32_t u = mpa_le32(p); memcpy(&fv, &u, 4); v = fv; }
                else { double dv; uint64_t u = mpa_le32(p) | (uint64_t)mpa_le32(p + 4) << 32; memcpy(&dv, &u, 8); v = dv; }
            } else if (bits == 8) v = (p[0] - 128) / 128.0;
            else if (bits == 16) v = (int16_t)mpa_le16(p) / 32768.0;
            else if (bits == 24) v = (int32_t)((uint32_t)(p[0] << 8 | p[1] << 16 | (uint32_t)p[2] << 24)) / 2147483648.0;
            else v = (int32_t)mpa_le32(p) / 2147483648.0;
            if (c == 0) w->x[i] = (float)v;
            if (c < MPA_MAX_CH) ss[c] += v * v;
        }
    }
    for (int c = 0; c < ch && c < MPA_MAX_CH; c++) w->ch_rms_dbfs[c] = frames ? mpa_db20(sqrt(ss[c] / (double)frames)) : -300.0;
    w->frames = frames;
    w->rate = rate;
    w->channels = ch;
    w->bits = bits;
    w->is_float = tag == 3;
    rc = 0;
out:
    free(b);
    if (rc) { free(w->x); w->x = NULL; }
    return rc;
}

static inline void mpa_put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

/* A mono 16-bit PCM WAV (playable by afplay/QuickTime). Returns 0 or -1. */
static inline int mpa_wav_write16(const char *path, const float *x, size_t n, double rate)
{
    if (n > (0xFFFFFFF0u - 44) / 2) return -1;
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    uint8_t h[44];
    memcpy(h, "RIFF", 4); mpa_put32(h + 4, (uint32_t)(36 + n * 2)); memcpy(h + 8, "WAVEfmt ", 8);
    mpa_put32(h + 16, 16); h[20] = 1; h[21] = 0; h[22] = 1; h[23] = 0;
    mpa_put32(h + 24, (uint32_t)rate); mpa_put32(h + 28, (uint32_t)rate * 2); h[32] = 2; h[33] = 0; h[34] = 16; h[35] = 0;
    memcpy(h + 36, "data", 4); mpa_put32(h + 40, (uint32_t)(n * 2));
    int ok = fwrite(h, 1, 44, f) == 44;
    for (size_t i = 0; ok && i < n; i++) {
        double v = x[i] * 32768.0;
        int16_t s = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : lrint(v));
        uint8_t p[2] = {(uint8_t)s, (uint8_t)((uint16_t)s >> 8)};
        ok = fwrite(p, 1, 2, f) == 2;
    }
    if (fclose(f)) ok = 0;
    return ok ? 0 : -1;
}

#endif
