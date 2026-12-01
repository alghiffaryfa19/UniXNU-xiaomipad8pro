// SPDX-License-Identifier: GPL-2.0-or-later
#include <assert.h>
#include <float.h>
#include <time.h>

// Exercise the production file writer as well as the renderer. Never enter the IOKit capture path.
#define main pianoCameraGrabMain
#include "../../native/piano-camera-grab/piano-camera-grab.c"
#undef main
#include "isp_polish_fixture.h"

static const PianoIspStats unity = {.gain = {1, 1, 1}, .digital = 1};

static void pack(uint8_t *raw, unsigned x, unsigned code)
{
  uint8_t *group = raw + x / 4 * 5;
  group[x % 4] = (uint8_t)(code >> 2);
  group[4] |= (uint8_t)((code & 3) << (2 * (x % 4)));
}

static uint8_t *render(const uint8_t *raw, size_t bytes, unsigned w, unsigned h, unsigned stride,
                       unsigned bayer, unsigned black, const PianoIspStats *stats, float analog)
{
  char *out = NULL;
  size_t size = 0;
  FILE *file = open_memstream(&out, &size);
  assert(file && !pianoStillWritePpm(file, raw, bytes, w, h, stride, bayer, black, stats, analog));
  assert(!fclose(file));
  char header[64];
  const size_t len = (size_t)snprintf(header, sizeof header, "P6\n%u %u\n255\n", w, h);
  assert(size == len + (size_t)w * h * 3 && !memcmp(out, header, len));
  memmove(out, out + len, size - len);
  return (uint8_t *)out;
}

static uint8_t expected(unsigned code, unsigned black, float gain)
{
  return pianoSrgb8(code > black ? (float)(code - black) * gain / (float)(1023 - black) : 0);
}

static void chart(unsigned bayer)
{
  enum { w = 48, h = 25, stride = 64 };
  static const unsigned patches[6][3] = {
    {253, 253, 253}, {789, 415, 312}, {247, 602, 315}, {168, 255, 670}, {991, 914, 801}, {65, 68, 67},
  };
  static const char *const patterns[] = {"RGGB", "GRBG", "GBRG", "BGGR"};
  // The fixture has an odd final row and only the packed bytes in that row.
  uint8_t raw[(h - 1) * stride + w * 5 / 4] = {0};
  for (unsigned y = 0; y < h; ++y)
    for (unsigned x = 0; x < w; ++x) {
      const char color = patterns[bayer][2 * (y % 2) + x % 2];
      const unsigned ch = color == 'R' ? 0 : color == 'G' ? 1 : 2;
      pack(raw + y * stride, x, patches[(y / 9) * 2 + x / 24][ch]);
    }
  uint8_t *rgb = render(raw, sizeof raw, w, h, stride, bayer, 64, &unity, 0.f);
  for (unsigned y = 0; y < h; ++y)
    for (unsigned x = 0; x < w; ++x) {
      if (x >= 22 && x < 26) continue;
      if ((y >= 7 && y < 11) || (y >= 16 && y < 20)) continue;
      const unsigned *patch = patches[(y / 9) * 2 + x / 24];
      for (int ch = 0; ch < 3; ++ch) assert(rgb[(y * w + x) * 3 + ch] == expected(patch[ch], 64, 1.f));
    }
  uint8_t *polished = render(raw, sizeof raw, w, h, stride, bayer, 64, &unity, 1.f);
  unsigned error = 0;
  for (unsigned i = 0; i < 6; ++i) {
    const unsigned x = 12 + (i % 2) * 24, y = 4 + (i / 2) * 9;
    for (unsigned ch = 0; ch < 3; ++ch) {
      const int delta = abs(polished[(y * w + x) * 3 + ch] - expected(patches[i][ch], 64, 1.f));
      error += delta;
    }
  }
  assert(!error);
  printf("  %s still chart sRGB channel MAE 0.00 -> %.2f codes\n", patterns[bayer], error / 18.);
  free(polished);
  free(rgb);
}

static void smallAndClipping(void)
{
  uint8_t raw[10] = {0};
  for (unsigned y = 0; y < 2; ++y)
    for (unsigned x = 0; x < 4; ++x)
      pack(raw + y * 5, x, 60);
  uint8_t *rgb = render(raw, sizeof raw, 4, 2, 5, kPianoCameraRGGB, 64, &unity, 0.f);
  for (size_t i = 0; i < 24; ++i) assert(rgb[i] == 0);
  free(rgb);

  memset(raw, 255, sizeof raw);
  const PianoIspStats boosted = {.gain = {4.f, 1.f, 0.25f}, .digital = 4.f};
  rgb = render(raw, sizeof raw, 4, 2, 5, kPianoCameraGRBG, 64, &boosted, 0.f);
  for (size_t i = 0; i < 24; ++i) assert(rgb[i] == 255);
  free(rgb);

  // Isolated saturated R produces negative green estimates two sites away and positive estimates beside it.
  uint8_t impulse[50] = {0};
  for (unsigned y = 0; y < 5; ++y)
    for (unsigned x = 0; x < 8; ++x)
      pack(impulse + y * 10, x, (y == 2 && x == 4) ? 1023 : 64);
  rgb = render(impulse, sizeof impulse, 8, 5, 10, kPianoCameraRGGB, 64, &unity, 0.f);
  assert(rgb[(2 * 8 + 4) * 3] == 255);
  assert(rgb[(2 * 8 + 4) * 3 + 1] == pianoSrgb8(0.5f));
  assert(rgb[(2 * 8 + 4) * 3 + 2] == pianoSrgb8(0.75f));
  assert(rgb[(2 * 8 + 2) * 3 + 1] == 0);
  assert(rgb[(2 * 8 + 3) * 3] == pianoSrgb8(0.5f));
  assert(rgb[(2 * 8 + 3) * 3 + 1] == 0);
  assert(rgb[(1 * 8 + 4) * 3] == pianoSrgb8(0.5f));
  free(rgb);
}

static void sharpness(unsigned bayer, int horizontal)
{
  enum { w = 64, h = 48, stride = 80 };
  uint8_t raw[h * stride] = {0};
  unsigned scene[h][w];
  for (unsigned y = 0; y < h; ++y)
    for (unsigned x = 0; x < w; ++x) {
      scene[y][x] = ((horizontal ? y : x) % 4 < 2) ? 180 : 730;
      pack(raw + y * stride, x, scene[y][x]);
    }
  float work[w * h / 16 * 3];
  uint8_t preview[w * h / 16 * 3];
  PianoIspStats stats;
  assert(!pianoIsp(raw, sizeof raw, w, h, stride, bayer, 64, 2, work, sizeof work / sizeof *work,
                   preview, sizeof preview, &stats));
  uint8_t *rgb = render(raw, sizeof raw, w, h, stride, bayer, 64, &stats, 1.f);
  unsigned oldError = 0, newError = 0;
  for (unsigned y = 2; y < h - 2; ++y)
    for (unsigned x = 2; x < w - 2; ++x) {
      const uint8_t target = expected(scene[y][x], 64, stats.digital);
      oldError += (unsigned)abs(preview[((y / 4) * stats.width + x / 4) * 3 + 1] - target);
      newError += (unsigned)abs(rgb[(y * w + x) * 3 + 1] - target);
    }
  assert(newError * 4 < oldError);
  printf("  %s bars, green absolute error %.3f× preview\n", horizontal ? "horizontal" : "vertical",
         (double)newError / oldError);
  free(rgb);
}

static void invalid(void)
{
  uint8_t raw[26] = {0};
  char *out = NULL;
  size_t size = 0;
  FILE *file = open_memstream(&out, &size);
  assert(file);
  assert(pianoStillWritePpm(file, raw, 24, 4, 5, 5, 0, 64, &unity, 0.f) == -1);
  assert(pianoStillWritePpm(file, raw, 25, 5, 5, 5, 0, 64, &unity, 0.f) == -1);
  assert(pianoStillWritePpm(file, raw, 25, 4, 5, 4, 0, 64, &unity, 0.f) == -1);
  assert(pianoStillWritePpm(file, raw, 5, 4, 1, 5, 0, 64, &unity, 0.f) == -1);
  assert(pianoStillWritePpm(file, raw, 25, 4, 5, 5, 4, 64, &unity, 0.f) == -1);
  assert(pianoStillWritePpm(file, raw, 25, 4, 5, 5, 0, 1023, &unity, 0.f) == -1);
  assert(pianoStillWritePpm(file, NULL, 25, 4, 5, 5, 0, 64, &unity, 0.f) == -1);
  assert(pianoStillWritePpm(file, raw, 25, 4, 5, 5, 0, 64, NULL, 0.f) == -1);
  PianoIspStats bad = unity;
  bad.gain[0] = NAN;
  assert(pianoStillWritePpm(file, raw, 25, 4, 5, 5, 0, 64, &bad, 0.f) == -1);
  bad = unity;
  bad.digital = INFINITY;
  assert(pianoStillWritePpm(file, raw, 25, 4, 5, 5, 0, 64, &bad, 0.f) == -1);
  const float invalidGain[] = {NAN, INFINITY, -INFINITY, -1.f};
  for (size_t i = 0; i < sizeof invalidGain / sizeof *invalidGain; ++i)
    assert(pianoStillWritePpm(file, raw, 25, 4, 5, 5, 0, 64, &unity, invalidGain[i]) == -1);
  assert(!fclose(file) && size == 0);
  free(out);
}

static void fileWriter(const char *dir)
{
  char path[512];
  const int n = snprintf(path, sizeof path, "%s/output.ppm", dir);
  assert(n > 0 && (size_t)n < sizeof path);
  const uint8_t raw[20] = {0};
  PianoCameraFrameInfo info = {.bytes = sizeof raw, .width = 4, .height = 4, .stride = 5, .black = 64};
  const mode_t mask = umask(0027);
  assert(!replaceCaptureFile(path, raw, info.bytes, &info, &unity, 0));
  umask(mask);
  struct stat mode;
  assert(!stat(path, &mode) && (mode.st_mode & 0777) == 0640);
  info.bytes = 19;
  assert(replaceCaptureFile(path, raw, info.bytes, &info, &unity, 0) == -1);
  char actual[128];
  const char header[] = "P6\n4 4\n255\n";
  FILE *file = fopen(path, "rb");
  assert(file);
  assert(fread(actual, 1, sizeof actual, file) == sizeof header - 1 + 4 * 4 * 3);
  assert(!memcmp(actual, header, sizeof header - 1));
  for (size_t i = sizeof header - 1; i < sizeof header - 1 + 4 * 4 * 3; ++i) assert(actual[i] == 0);
  assert(!fclose(file) && !unlink(path));
  info.bytes = sizeof raw;
  assert(!mkdir(path, 0700));
  assert(replaceCaptureFile(path, raw, info.bytes, &info, &unity, 0) == -1);
  assert(!rmdir(path));
  char target[512];
  const int targetLength = snprintf(target, sizeof target, "%s/target", dir);
  assert(targetLength > 0 && (size_t)targetLength < sizeof target);
  file = fopen(target, "wb");
  assert(file && fputs("keep", file) >= 0 && !fclose(file));
  const PianoIspStats small = {.width = 2, .height = 2};
  for (int ppm = 0; ppm <= 1; ++ppm) {
    assert(!symlink(target, path));
    assert(!replaceCaptureFile(path, raw, ppm ? 12 : sizeof raw, NULL, ppm ? &small : NULL, 0));
    assert(!lstat(path, &mode) && S_ISREG(mode.st_mode) && !unlink(path));
    file = fopen(target, "rb");
    assert(file && fread(actual, 1, sizeof actual, file) == 4 && !memcmp(actual, "keep", 4) && !fclose(file));
  }
  assert(!unlink(target));
}

typedef struct {
  unsigned bayer;
  PianoIspStats stats;
} StillPolishFixture;

static uint8_t *renderPolishFixture(void *context, const uint8_t *raw, float analog)
{
  const StillPolishFixture *f = context;
  return render(raw, polishHeight * polishStride, polishWidth, polishHeight, polishStride,
                f->bayer, 64, &f->stats, analog);
}

static void polishQuality(int rear)
{
  StillPolishFixture f = {
    .bayer = rear ? kPianoCameraGRBG : kPianoCameraBGGR,
    .stats = {.gain = {1.02f, 1.f, rear ? 2.1f : 1.8f}, .digital = 1.f},
  };
  const float neutral[3] = {1.f / f.stats.gain[0], 1.f, 1.f / f.stats.gain[2]};
  const float radiusX = (float)(polishWidth * polishWidth) / (polishWidth * polishWidth + polishHeight * polishHeight);
  polishCheck(rear ? "still rear" : "still front", &f, renderPolishFixture, f.bayer, 1, neutral, radiusX);
}

static void polishedHighlights(void)
{
  enum { w = 256, h = 16, stride = w * 5 / 4 };
  uint8_t raw[h * stride] = {0};
  const unsigned bayer = kPianoCameraBGGR;
  const PianoIspStats stats = {.gain = {.75f, 1.f, 2.1f}, .digital = 1.f};
  for (unsigned y = 0; y < h; ++y)
    for (unsigned x = 0; x < w; ++x) {
      const int ch = pianoBayerChannel(bayer, y, x);
      const float level = x / 8 * 70.f;
      const float v = x >= w - 8 && ch == 2 ? 60.f : level / stats.gain[ch];
      pack(raw + y * stride, x, 64 + (unsigned)lroundf(fminf(959.f, v)));
    }
  uint8_t *rgb = render(raw, sizeof raw, w, h, stride, bayer, 64, &stats, 8.f);
  int maxCast = 0, last = 0;
  for (unsigned x = 4; x < w - 8; x += 8) {
    const uint8_t *p = &rgb[(h / 2 * w + x) * 3];
    const int cast = (int)fmax(abs(p[0] - p[1]), abs(p[2] - p[1]));
    if (cast > maxCast) maxCast = cast;
    assert(p[1] >= last && cast <= 4);
    if (x == 4) assert(!p[0] && !p[1] && !p[2]);
    last = p[1];
  }
  const uint8_t *saturated = &rgb[(h / 2 * w + w - 4) * 3];
  assert(last >= 248 && saturated[0] > saturated[2] + 90 && saturated[1] > saturated[2] + 90);
  printf("  still neutral ramp max channel error %d codes, brightest %d\n", maxCast, last);
  free(rgb);
}

static void digitallyClippedHighlights(void)
{
  enum { w = 128, h = 128, stride = w * 5 / 4, center = 64 };
  const unsigned sizes[] = {1, 4};
  for (unsigned bayer = 0; bayer < 4; ++bayer)
    for (size_t i = 0; i < sizeof sizes / sizeof *sizes; ++i) {
      uint8_t raw[h * stride] = {0};
      for (unsigned y = 0; y < h; ++y)
        for (unsigned x = 0; x < w; ++x) {
          const int highlight = x >= center && x < center + sizes[i] && y >= center && y < center + sizes[i];
          pack(raw + y * stride, x, highlight ? 1023 : 65);
        }
      float work[w * h / 16 * 3];
      uint8_t preview[w * h / 16 * 3];
      PianoIspStats stats;
      assert(!pianoIsp(raw, sizeof raw, w, h, stride, bayer, 64, 2, work, sizeof work / sizeof *work,
                       preview, sizeof preview, &stats));
      assert(stats.digital == 16.f);
      uint8_t *rgb = render(raw, sizeof raw, w, h, stride, bayer, 64, &stats, FLT_MAX);
      for (unsigned y = center; y < center + sizes[i]; ++y)
        for (unsigned x = center; x < center + sizes[i]; ++x) {
          const uint8_t *p = rgb + (y * w + x) * 3;
          assert(p[0] == 255 && p[1] == 255 && p[2] == 255);
        }
      free(rgb);
    }
}

static double ms(void)
{
  struct timespec t;
  assert(!clock_gettime(CLOCK_MONOTONIC, &t));
  return t.tv_sec * 1000. + t.tv_nsec / 1e6;
}

static int compareDouble(const void *a, const void *b)
{
  const double x = *(const double *)a, y = *(const double *)b;
  return (x > y) - (x < y);
}

static void benchmark(unsigned w, unsigned h, unsigned stride, unsigned bayer)
{
  const size_t bytes = (size_t)stride * h;
  uint8_t *raw = calloc(1, bytes);
  PianoIspLayout layout;
  assert(raw && !pianoIspLayout(w, h, stride, bytes, 2, &layout));
  float *work = malloc(layout.samples * sizeof *work);
  uint8_t *rgb = malloc(layout.samples);
  FILE *file = fopen("/dev/null", "wb");
  assert(file && work && rgb);
  for (unsigned y = 0; y < h; ++y)
    for (unsigned x = 0; x < w; ++x)
      pack(raw + (size_t)y * stride, x, 64 + (x + y * 3) % 956);
  double legacy[7], added[7];
  for (unsigned i = 0; i < 8; ++i) {
    PianoIspStats stats;
    const double start = ms();
    assert(!pianoIsp(raw, bytes, w, h, stride, bayer, 64, 2, work, layout.samples, rgb, layout.samples, &stats));
    const double converted = ms();
    assert(!pianoStillWritePpm(file, raw, bytes, w, h, stride, bayer, 64, &stats, 8.f) && !fflush(file));
    const double done = ms();
    if (i) {
      legacy[i - 1] = converted - start;
      added[i - 1] = done - converted;
    }
  }
  qsort(legacy, 7, sizeof *legacy, compareDouble);
  qsort(added, 7, sizeof *added, compareDouble);
  const size_t samples = pianoIspRowSamples(w);
  const size_t scratch = 5 * (samples + 2) * sizeof(uint16_t) + 3 * samples * sizeof(PianoIspPixel) +
                         (size_t)w * 3 + kPianoStillGammaSteps + 1;
  assert(added[3] < 1000 && scratch < 142 * 1024);
  printf("  %ux%u legacy ISP median %.2f ms; added still median %.2f ms, max %.2f ms, row/LUT %zu B\n",
         w, h, legacy[3], added[3], added[6], scratch);
  assert(!fclose(file));
  free(rgb);
  free(work);
  free(raw);
}

int main(int argc, char **argv)
{
  assert(argc == 2);
  if (!strcmp(argv[1], "--benchmark")) {
    benchmark(3264, 1836, 4080, kPianoCameraBGGR);
    benchmark(4080, 3072, 5104, kPianoCameraGRBG);
    puts("PASS 2 full-frame still benchmarks");
    return 0;
  }
  for (unsigned bayer = 0; bayer < 4; ++bayer) chart(bayer);
  smallAndClipping();
  sharpness(kPianoCameraBGGR, 0);
  sharpness(kPianoCameraGRBG, 1);
  invalid();
  fileWriter(argv[1]);
  polishQuality(0);
  polishQuality(1);
  polishedHighlights();
  digitallyClippedHighlights();
  puts("PASS 26 still checks (Bayer charts, clipping, sharpness, validation, file writer and ISP polish)");
  return 0;
}
