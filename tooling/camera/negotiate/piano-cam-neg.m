// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// piano-cam-neg: what AVFoundation negotiates with the PianoCamera CMIO devices for the common client patterns
// (the release analysis). Read-only for the system: it opens capture sessions, never prompts.
//
//   piano-cam-neg --tcc                      this process's camera authorization (no prompt); exit 0 authorized, 5 not
//   piano-cam-neg --list [--json FILE]       Piano devices: AVF formats, frame-rate ranges, presets, CMIO stream view,
//                                            and the predicted AVF best-match choice per preset
//   piano-cam-neg --cases                    the built-in cases
//   piano-cam-neg --run [--seconds S] [--camera front|rear|both] [--case A,B,...] [--json FILE] [--work DIR]
//   piano-cam-neg --selftest                 host check of the predictor and the bar/fingerprint analysis (no camera)
//   --no-disclaim                            do not respawn as our own TCC-responsible process (A/B of the attribution)
// One line per result: "CAMNEG <kind> key=value ...". Exit: 0 all PASS, 1 a FAIL, 2 usage, 3 VOID only, 5 no camera grant.
#import <AVFoundation/AVFoundation.h>
#import <CoreMediaIO/CMIOHardware.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#include <libproc.h>
#include <mach/mach_time.h>
#include <spawn.h>
#include <sys/wait.h>

extern char **environ;
// libquarantine (re-exported by libSystem): Terminal, Chromium and lldb use these to make a child its own TCC-responsible
// process. Weak: the tool still runs if a release drops them.
extern int responsibility_spawnattrs_setdisclaim(posix_spawnattr_t *attrs, int disclaim) __attribute__((weak_import));
extern pid_t responsibility_get_pid_responsible_for_pid(pid_t pid) __attribute__((weak_import));

static NSString *const kPianoPrefix = @"6A1F2A8E-4C2B-4E8F-9B57-50494E4F000";
static NSMutableArray *gResults;
static NSString *gJsonPath;
static BOOL gChildTimedOut;
static int gFails, gPasses, gVoids;

// The JSON record is written on every exit path (a refused or void run is evidence too).
static void writeJSON(void)
{
  if (!gJsonPath) return;
  NSData *data = [NSJSONSerialization dataWithJSONObject:gResults options:NSJSONWritingPrettyPrinted | NSJSONWritingSortedKeys error:NULL];
  if (![data writeToFile:gJsonPath atomically:YES]) fprintf(stderr, "piano-cam-neg: cannot write %s\n", gJsonPath.UTF8String);
}

static NSString *fourcc(OSType t)
{
  if (t < 0x20202020) return [NSString stringWithFormat:@"%u", (unsigned)t];
  char c[5] = {(char)(t >> 24), (char)(t >> 16), (char)(t >> 8), (char)t, 0};
  return [NSString stringWithUTF8String:c];
}

static double fpsOf(CMTime d) { return CMTIME_IS_NUMERIC(d) && d.value > 0 ? (double)d.timescale / (double)d.value : 0; }
static double nowMs(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6; }

// "CAMNEG kind k=v ..." plus the same record in the JSON result list.
static void emit(NSString *kind, NSDictionary *fields, NSArray *order)
{
  NSMutableString *line = [NSMutableString stringWithFormat:@"CAMNEG %@", kind];
  for (NSString *key in order) {
    id v = fields[key];
    if (!v) continue;
    NSString *s = [v isKindOfClass:NSNumber.class] && strcmp([v objCType], "d") == 0
        ? [NSString stringWithFormat:@"%.2f", [v doubleValue]] : [v description];
    [line appendFormat:@" %@=%@", key, [s stringByReplacingOccurrencesOfString:@" " withString:@"_"]];
  }
  printf("%s\n", line.UTF8String);
  fflush(stdout);
  NSMutableDictionary *record = [fields mutableCopy];
  record[@"kind"] = kind;
  [gResults addObject:record];
}

// ------------------------------------------------------------------------------------------------ the format model
typedef struct {
  int w, h;
  OSType sub;
  double minFps, maxFps;   // union of the format's frame-rate ranges
} Fmt;

static Fmt fmtOf(AVCaptureDeviceFormat *f)
{
  CMVideoDimensions d = CMVideoFormatDescriptionGetDimensions(f.formatDescription);
  Fmt r = {d.width, d.height, CMFormatDescriptionGetMediaSubType(f.formatDescription), 0, 0};
  for (AVFrameRateRange *range in f.videoSupportedFrameRateRanges) {
    if (r.minFps == 0 || range.minFrameRate < r.minFps) r.minFps = range.minFrameRate;
    if (range.maxFrameRate > r.maxFps) r.maxFps = range.maxFrameRate;
  }
  return r;
}

// AVFCapture 764.60.7 (27.3) MediaIODeviceConfigureToBestMatchPixelBufferAttributesAndMinimumFrameDuration, as read from the
// decoded shared cache (ANALYSIS.md section 3): the Tundra session calls it for a DAL device that is not locked for
// configuration, with the outputs' resolved pixel-buffer attributes and connection frame durations. It sets the active format
// and the active min frame duration. One frame-rate range per format is assumed (true for PianoCamera).
static const OSType kAvfRank[6] = {0x20, 'BGRA', 'yuvs', '2vuy', '420f', '420v'};
typedef struct { int index; double rate; double minRate; int exact; int strict; } Prediction;

static Prediction predict(const Fmt *f, int n, long reqW, long reqH, OSType pix, double maxRate, double minRate)
{
  const int haveDims = reqW > 0 && reqH > 0;
  const int noRates = maxRate == 0 && minRate == 0;
  const double aspect = haveDims ? (double)reqW / (double)reqH : 0;
  Prediction p = {-1, 0, 0, 0, minRate == 0 && !haveDims};
  for (int strict = p.strict; strict >= 0 && p.index < 0; --strict) {
    long bestArea = 0, bestW = 0, bestH = 0;
    int best = -1, bestRank = -1;
    double bestAspect = 0;
    for (int i = 0; i < n; ++i) {
      if (pix && haveDims && f[i].sub == pix && f[i].w == reqW && f[i].h == reqH &&
          (noRates || ((maxRate == 0 || f[i].maxFps >= maxRate) && (minRate == 0 || f[i].minFps <= minRate)))) {
        p.index = i; p.exact = 1; p.rate = maxRate; p.minRate = minRate; p.strict = 0;
        goto rate;
      }
      const long area = (long)f[i].w * f[i].h;
      int rank = -1;
      for (int k = 0; k < 6; ++k) if (kAvfRank[k] == f[i].sub) rank = k;
      if (pix && f[i].sub == pix) rank += 7;
      const double fa = (double)f[i].w / f[i].h;
      const int aspectBetter = aspect > 0 && fabs(fa - aspect) < fabs(bestAspect - aspect);
      int accept = 0;
      if (!haveDims) accept = area > bestArea;
      else if (area > bestArea)
        accept = (reqW > bestW && reqH > bestH) || (aspectBetter && (reqW <= f[i].w || f[i].h >= reqH));
      else if (area < bestArea)
        accept = (f[i].w >= reqW && f[i].h >= reqH) || (aspectBetter && !(f[i].w < reqW && f[i].h < reqH));
      if (!accept && !(best < 0 || (area == bestArea && rank > bestRank))) continue;
      if (strict && !(f[i].maxFps > 23 && area <= 1920L * 1080)) continue;
      best = i; bestArea = area; bestW = f[i].w; bestH = f[i].h; bestRank = rank; bestAspect = fa;
    }
    if (best >= 0) { p.index = best; p.strict = strict; }
  }
  if (p.index < 0) return p;
rate:
  if (p.rate == 0) {
    const Fmt *c = &f[p.index];
    const long area = (long)c->w * c->h;
    for (int strict = p.strict; strict >= 0 && p.rate == 0; --strict) {
      double below = 0, r = 0;
      if (maxRate > 0) {
        if (c->maxFps >= maxRate) r = c->maxFps; else below = c->maxFps;
      } else if (!strict) r = c->maxFps;
      else {
        const double cap = area >= 1280L * 720 ? 30 : 60;
        if (c->minFps <= cap && c->maxFps > 0) r = c->maxFps > cap ? cap : c->maxFps;
      }
      p.rate = r ? r : below;
    }
  }
  return p;
}

// ------------------------------------------------------------------------------------------------ the device views
static NSArray<AVCaptureDevice *> *pianoDevices(void)
{
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
  NSArray *types = @[AVCaptureDeviceTypeExternal, AVCaptureDeviceTypeBuiltInWideAngleCamera, AVCaptureDeviceTypeExternalUnknown];
#pragma clang diagnostic pop
  NSArray *all = [AVCaptureDeviceDiscoverySession discoverySessionWithDeviceTypes:types mediaType:AVMediaTypeVideo
                                                                           position:AVCaptureDevicePositionUnspecified].devices;
  NSMutableArray *out = [NSMutableArray array];
  for (AVCaptureDevice *d in all)
    if ([d.uniqueID.uppercaseString hasPrefix:kPianoPrefix] && ![out containsObject:d]) [out addObject:d];
  [out sortUsingComparator:^NSComparisonResult(AVCaptureDevice *a, AVCaptureDevice *b) { return [a.uniqueID compare:b.uniqueID]; }];
  return out;
}

static NSString *role(AVCaptureDevice *d)
{
  NSString *u = d.uniqueID.uppercaseString;
  return [u hasSuffix:@"0002"] ? @"front" : [u hasSuffix:@"0003"] ? @"rear" : [u hasSuffix:@"0001"] ? @"pattern" : @"other";
}

static CMIOObjectID cmioDevice(NSString *uid)
{
  CMIOObjectPropertyAddress a = {kCMIOHardwarePropertyDevices, kCMIOObjectPropertyScopeGlobal, kCMIOObjectPropertyElementMain};
  UInt32 size = 0, used = 0;
  if (CMIOObjectGetPropertyDataSize(kCMIOObjectSystemObject, &a, 0, NULL, &size) || !size) return kCMIOObjectUnknown;
  CMIOObjectID *ids = malloc(size), found = kCMIOObjectUnknown;
  if (ids && !CMIOObjectGetPropertyData(kCMIOObjectSystemObject, &a, 0, NULL, size, &used, ids)) {
    for (UInt32 i = 0; i < used / sizeof *ids && found == kCMIOObjectUnknown; ++i) {
      CMIOObjectPropertyAddress u = {kCMIODevicePropertyDeviceUID, kCMIOObjectPropertyScopeGlobal, kCMIOObjectPropertyElementMain};
      CFStringRef s = NULL;
      UInt32 got = 0;
      if (!CMIOObjectGetPropertyData(ids[i], &u, 0, NULL, sizeof s, &got, &s) && s) {
        if ([(__bridge NSString *)s caseInsensitiveCompare:uid] == NSOrderedSame) found = ids[i];
        CFRelease(s);
      }
    }
  }
  free(ids);
  return found;
}

static CMIOObjectID cmioStream(CMIOObjectID device)
{
  CMIOObjectPropertyAddress a = {kCMIODevicePropertyStreams, kCMIODevicePropertyScopeInput, kCMIOObjectPropertyElementMain};
  CMIOObjectID streams[8];
  UInt32 used = 0;
  if (device == kCMIOObjectUnknown || CMIOObjectGetPropertyData(device, &a, 0, NULL, sizeof streams, &used, streams) || !used)
    return kCMIOObjectUnknown;
  return streams[0];
}

static double cmioFloat(CMIOObjectID stream, CMIOObjectPropertySelector sel)
{
  CMIOObjectPropertyAddress a = {sel, kCMIOObjectPropertyScopeGlobal, kCMIOObjectPropertyElementMain};
  Float64 v = 0;
  UInt32 used = 0;
  if (stream == kCMIOObjectUnknown || CMIOObjectGetPropertyData(stream, &a, 0, NULL, sizeof v, &used, &v)) return -1;
  return v;
}

// The stream's current format as the extension reports it, "WxH/FourCC".
static NSString *cmioCurrent(CMIOObjectID stream)
{
  CMIOObjectPropertyAddress a = {kCMIOStreamPropertyFormatDescription, kCMIOObjectPropertyScopeGlobal, kCMIOObjectPropertyElementMain};
  CMFormatDescriptionRef fd = NULL;
  UInt32 used = 0;
  if (stream == kCMIOObjectUnknown || CMIOObjectGetPropertyData(stream, &a, 0, NULL, sizeof fd, &used, &fd) || !fd) return @"-";
  CMVideoDimensions d = CMVideoFormatDescriptionGetDimensions(fd);
  NSString *s = [NSString stringWithFormat:@"%dx%d/%@", d.width, d.height, fourcc(CMFormatDescriptionGetMediaSubType(fd))];
  CFRelease(fd);
  return s;
}

static void listCMIO(AVCaptureDevice *dev)
{
  CMIOObjectID stream = cmioStream(cmioDevice(dev.uniqueID));
  if (stream == kCMIOObjectUnknown) {
    emit(@"cmio", @{@"camera": role(dev), @"stream": @"unknown"}, @[@"camera", @"stream"]);
    return;
  }
  CMIOObjectPropertyAddress a = {kCMIOStreamPropertyFormatDescriptions, kCMIOObjectPropertyScopeGlobal, kCMIOObjectPropertyElementMain};
  CFArrayRef list = NULL;
  UInt32 used = 0;
  if (!CMIOObjectGetPropertyData(stream, &a, 0, NULL, sizeof list, &used, &list) && list) {
    for (CFIndex i = 0; i < CFArrayGetCount(list); ++i) {
      CMFormatDescriptionRef fd = (CMFormatDescriptionRef)CFArrayGetValueAtIndex(list, i);
      CMVideoDimensions d = CMVideoFormatDescriptionGetDimensions(fd);
      CMIOObjectPropertyAddress r = {kCMIOStreamPropertyFrameRateRanges, kCMIOObjectPropertyScopeGlobal, kCMIOObjectPropertyElementMain};
      AudioValueRange ranges[8];
      UInt32 got = 0;
      NSMutableArray *text = [NSMutableArray array];
      if (!CMIOObjectGetPropertyData(stream, &r, sizeof fd, &fd, sizeof ranges, &got, ranges))
        for (UInt32 k = 0; k < got / sizeof *ranges; ++k)
          [text addObject:[NSString stringWithFormat:@"%.3f-%.3f", ranges[k].mMinimum, ranges[k].mMaximum]];
      emit(@"cmio", @{@"camera": role(dev), @"index": @(i), @"dims": [NSString stringWithFormat:@"%dx%d", d.width, d.height],
                      @"fourcc": fourcc(CMFormatDescriptionGetMediaSubType(fd)),
                      @"frrg": text.count ? [text componentsJoinedByString:@","] : @"-"},
           @[@"camera", @"index", @"dims", @"fourcc", @"frrg"]);
    }
    CFRelease(list);
  }
  emit(@"cmio-active", @{@"camera": role(dev), @"format": cmioCurrent(stream),
                         @"fps": @(cmioFloat(stream, kCMIOStreamPropertyFrameRate)),
                         @"min_fps": @(cmioFloat(stream, kCMIOStreamPropertyMinimumFrameRate))},
       @[@"camera", @"format", @"fps", @"min_fps"]);
}

static NSArray *presetList(void)
{
  return @[AVCaptureSessionPresetLow, AVCaptureSessionPresetMedium, AVCaptureSessionPresetHigh, AVCaptureSessionPresetPhoto,
           AVCaptureSessionPreset320x240, AVCaptureSessionPreset352x288, AVCaptureSessionPreset640x480,
           AVCaptureSessionPreset960x540, AVCaptureSessionPreset1280x720, AVCaptureSessionPreset1920x1080,
           AVCaptureSessionPreset3840x2160, AVCaptureSessionPresetiFrame960x540, AVCaptureSessionPresetiFrame1280x720];
}

// AVCaptureSession.plist (27.3, identical to 27.2.1): the presets' movie-output dimensions; 0 = none (High, Photo).
static void presetSize(NSString *preset, long *w, long *h)
{
  NSDictionary *sizes = @{AVCaptureSessionPresetLow: @[@192, @192], AVCaptureSessionPresetMedium: @[@480, @480],
                          AVCaptureSessionPreset320x240: @[@320, @240], AVCaptureSessionPreset352x288: @[@352, @288],
                          AVCaptureSessionPreset640x480: @[@640, @480], AVCaptureSessionPreset960x540: @[@960, @540],
                          AVCaptureSessionPreset1280x720: @[@1280, @720], AVCaptureSessionPreset1920x1080: @[@1920, @1080],
                          AVCaptureSessionPreset3840x2160: @[@3840, @2160], AVCaptureSessionPresetiFrame960x540: @[@960, @540],
                          AVCaptureSessionPresetiFrame1280x720: @[@1280, @720]};
  NSArray *s = preset ? sizes[preset] : nil;
  *w = s ? [s[0] longValue] : 0;
  *h = s ? [s[1] longValue] : 0;
}

static NSString *fmtText(const Fmt *f) { return [NSString stringWithFormat:@"%dx%d/%@@%g-%g", f->w, f->h, fourcc(f->sub), f->minFps, f->maxFps]; }

static void listDevice(AVCaptureDevice *dev)
{
  NSArray *formats = dev.formats;
  Fmt fm[32];
  const int n = (int)MIN(formats.count, 32u);
  for (int i = 0; i < n; ++i) {
    fm[i] = fmtOf(formats[i]);
    NSMutableArray *ranges = [NSMutableArray array];
    for (AVFrameRateRange *r in ((AVCaptureDeviceFormat *)formats[i]).videoSupportedFrameRateRanges)
      [ranges addObject:[NSString stringWithFormat:@"%.3f-%.3f", r.minFrameRate, r.maxFrameRate]];
    emit(@"format", @{@"camera": role(dev), @"index": @(i), @"dims": [NSString stringWithFormat:@"%dx%d", fm[i].w, fm[i].h],
                      @"fourcc": fourcc(fm[i].sub), @"fps": [ranges componentsJoinedByString:@","],
                      @"active": @([formats[i] isEqual:dev.activeFormat])},
         @[@"camera", @"index", @"dims", @"fourcc", @"fps", @"active"]);
  }
  emit(@"device", @{@"camera": role(dev), @"name": dev.localizedName, @"uid": dev.uniqueID, @"type": dev.deviceType,
                    @"model": dev.modelID ?: @"-", @"formats": @(formats.count), @"connected": @(dev.connected),
                    @"suspended": @(dev.suspended), @"in_use_elsewhere": @(dev.inUseByAnotherApplication),
                    @"active_min_fps": @(fpsOf(dev.activeVideoMinFrameDuration)),
                    @"active_max_fps": @(fpsOf(dev.activeVideoMaxFrameDuration))},
       @[@"camera", @"name", @"uid", @"type", @"model", @"formats", @"connected", @"suspended", @"in_use_elsewhere",
         @"active_min_fps", @"active_max_fps"]);
  for (NSString *preset in presetList()) {
    long w, h;
    presetSize(preset, &w, &h);
    Prediction p = predict(fm, n, w, h, 0, 0, 0);
    emit(@"preset", @{@"camera": role(dev), @"preset": [preset stringByReplacingOccurrencesOfString:@"AVCaptureSessionPreset" withString:@""],
                      @"supported": @([dev supportsAVCaptureSessionPreset:preset]),
                      @"predicted": p.index >= 0 ? [NSString stringWithFormat:@"%d:%@", p.index, fmtText(&fm[p.index])] : @"none",
                      @"predicted_fps": @(p.rate)},
         @[@"camera", @"preset", @"supported", @"predicted", @"predicted_fps"]);
  }
  listCMIO(dev);
}

// ------------------------------------------------------------------------------------------------ frame analysis
typedef struct {
  uint64_t fingerprint;
  int barsLeft, barsRight, barsTop, barsBottom, maxLuma;
} FrameLook;

// Luma at (x, y) on a 0..255 scale for the pixel formats PianoCamera delivers or AVF converts to.
static int lumaAt(CVPixelBufferRef pb, OSType t, size_t x, size_t y)
{
  if (CVPixelBufferIsPlanar(pb)) {
    const uint8_t *p = CVPixelBufferGetBaseAddressOfPlane(pb, 0);
    return p[y * CVPixelBufferGetBytesPerRowOfPlane(pb, 0) + x];
  }
  const uint8_t *p = (const uint8_t *)CVPixelBufferGetBaseAddress(pb) + y * CVPixelBufferGetBytesPerRow(pb);
  switch (t) {
  case kCVPixelFormatType_32BGRA: p += x * 4; return (p[0] + 2 * p[1] + p[2]) / 4;
  case kCVPixelFormatType_32ARGB: p += x * 4; return (p[1] + 2 * p[2] + p[3]) / 4;
  case kCVPixelFormatType_422YpCbCr8: return p[x * 2 + 1];                    // 2vuy: U Y V Y
  case kCVPixelFormatType_422YpCbCr8_yuvs: return p[x * 2];                   // yuvs: Y U Y V
  default: return p[x];
  }
}

// A letterbox/pillarbox column or row is one whose every sample is at or below black: video-range 420v black is Y=16,
// converted RGB black is 0. The analysis threshold is the format's black + 2.
static FrameLook look(CVPixelBufferRef pb)
{
  FrameLook r = {14695981039346656037ULL, 0, 0, 0, 0, 0};
  if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly)) return r;
  const OSType t = CVPixelBufferGetPixelFormatType(pb);
  const size_t w = CVPixelBufferGetWidth(pb), h = CVPixelBufferGetHeight(pb);
  const int black = (t == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange || t == kCVPixelFormatType_422YpCbCr8 ||
                     t == kCVPixelFormatType_422YpCbCr8_yuvs) ? 18 : 2;
  for (size_t y = 0; y < h; y += MAX((size_t)1, h / 48))
    for (size_t x = 0; x < w; x += MAX((size_t)1, w / 64)) {
      const int v = lumaAt(pb, t, x, y);
      r.maxLuma = MAX(r.maxLuma, v);
      r.fingerprint = (r.fingerprint ^ (uint64_t)v) * 1099511628211ULL;
    }
  const size_t ys = MAX((size_t)1, h / 96), xs = MAX((size_t)1, w / 128);
  int (^colDark)(size_t) = ^int(size_t x) {
    for (size_t y = 0; y < h; y += ys) if (lumaAt(pb, t, x, y) > black) return 0;
    return 1;
  };
  int (^rowDark)(size_t) = ^int(size_t y) {
    for (size_t x = 0; x < w; x += xs) if (lumaAt(pb, t, x, y) > black) return 0;
    return 1;
  };
  while ((size_t)r.barsLeft < w / 2 && colDark((size_t)r.barsLeft)) ++r.barsLeft;
  while ((size_t)r.barsRight < w / 2 && colDark(w - 1 - (size_t)r.barsRight)) ++r.barsRight;
  while ((size_t)r.barsTop < h / 2 && rowDark((size_t)r.barsTop)) ++r.barsTop;
  while ((size_t)r.barsBottom < h / 2 && rowDark(h - 1 - (size_t)r.barsBottom)) ++r.barsBottom;
  CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
  return r;
}

@interface Sink : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate>
@property(atomic) NSUInteger frames, unique, dropped, lateDrops;
@property(atomic) double firstArrival, lastArrival, firstPts, lastPts;
@property(atomic) int width, height, maxLuma, barsLR, barsTB, mixedDims;
@property(atomic) OSType pixelFormat;
@property(atomic, copy) NSString *matrix, *primaries, *transfer;
@property(nonatomic) NSMutableArray<NSNumber *> *arrivals;
@property(atomic) uint64_t lastFingerprint;
@end

@implementation Sink
- (instancetype)init { if ((self = [super init])) _arrivals = [NSMutableArray array]; return self; }
- (void)captureOutput:(AVCaptureOutput *)o didOutputSampleBuffer:(CMSampleBufferRef)s fromConnection:(AVCaptureConnection *)c
{
  const double t = nowMs();
  CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(s);
  if (!pb) return;
  const double pts = CMTimeGetSeconds(CMSampleBufferGetPresentationTimeStamp(s));
  const int w = (int)CVPixelBufferGetWidth(pb), h = (int)CVPixelBufferGetHeight(pb);
  if (!self.frames) {
    self.firstArrival = t; self.firstPts = pts; self.width = w; self.height = h;
    self.pixelFormat = CVPixelBufferGetPixelFormatType(pb);
    self.matrix = CFBridgingRelease(CVBufferCopyAttachment(pb, kCVImageBufferYCbCrMatrixKey, NULL)) ?: @"-";
    self.primaries = CFBridgingRelease(CVBufferCopyAttachment(pb, kCVImageBufferColorPrimariesKey, NULL)) ?: @"-";
    self.transfer = CFBridgingRelease(CVBufferCopyAttachment(pb, kCVImageBufferTransferFunctionKey, NULL)) ?: @"-";
  } else if (w != self.width || h != self.height) self.mixedDims = 1;
  FrameLook l = look(pb);
  if (!self.frames || l.fingerprint != self.lastFingerprint) {
    self.unique = self.unique + 1;
    // Bars from the brightest unique frame seen: a dark scene cannot fake them away, only void them.
    if (l.maxLuma >= self.maxLuma) {
      self.maxLuma = l.maxLuma;
      self.barsLR = MIN(l.barsLeft, l.barsRight);
      self.barsTB = MIN(l.barsTop, l.barsBottom);
    }
  }
  self.lastFingerprint = l.fingerprint;
  self.lastArrival = t;
  self.lastPts = pts;
  self.frames = self.frames + 1;
  @synchronized (_arrivals) { [_arrivals addObject:@(t)]; }
}
- (void)captureOutput:(AVCaptureOutput *)o didDropSampleBuffer:(CMSampleBufferRef)s fromConnection:(AVCaptureConnection *)c
{
  CFStringRef reason = CMGetAttachment(s, kCMSampleBufferAttachmentKey_DroppedFrameReason, NULL);
  if (reason && CFEqual(reason, kCMSampleBufferDroppedFrameReason_FrameWasLate)) self.lateDrops = self.lateDrops + 1;
  self.dropped = self.dropped + 1;
}
@end

@interface MovieSink : NSObject <AVCaptureFileOutputRecordingDelegate>
@property(atomic) BOOL started, finished;
@property(atomic) long code;
@end
@implementation MovieSink
- (void)captureOutput:(AVCaptureFileOutput *)o didStartRecordingToOutputFileAtURL:(NSURL *)u fromConnections:(NSArray *)c { self.started = YES; }
- (void)captureOutput:(AVCaptureFileOutput *)o didFinishRecordingToOutputFileAtURL:(NSURL *)u fromConnections:(NSArray *)c error:(NSError *)e
{
  self.code = e && ![e.userInfo[AVErrorRecordingSuccessfullyFinishedKey] boolValue] ? (long)e.code : 0;
  self.finished = YES;
}
@end

static void spin(double seconds, BOOL (^done)(void))
{
  NSDate *until = [NSDate dateWithTimeIntervalSinceNow:seconds];
  while ((!done || !done()) && until.timeIntervalSinceNow > 0)
    [[NSRunLoop mainRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.02]];
}

// ------------------------------------------------------------------------------------------------ the cases
enum { kPickNone, kPickExact, kPickPhotoBooth, kPickNative };
enum { kOutData, kOutMovie };
enum { kFpsNone, kFpsMinMax, kFpsChrome, kFpsMinOnly };
typedef struct {
  const char *name, *about;
  NSString *__unsafe_unretained preset;  // nil: the session default (High)
  int pick;                              // who chooses the device format
  int w, h;                              // requested dimensions (pick and/or videoSettings)
  OSType pickSub, outSub;                // the format subtype to pick; the videoSettings pixel format (0: none)
  int settingsDims;                      // width/height in videoSettings
  double fps; int fpsStyle;
  int output;
  int holdLock;                          // keep the configuration lock across startRunning (Chrome/WebKit style)
} Case;

#define P(x) AVCaptureSessionPreset##x
static Case *cases(int *count)
{
  static Case c[] = {
    {"pb", "Photo Booth: largest 420v/420f >=24 fps, height <=1080; activeFormat + 420v videoSettings at its size", nil,
     kPickPhotoBooth, 0, 0, 0, '420v', 1, 30, kFpsMinOnly, kOutData, 0},
    {"qt-high", "QuickTime New Movie Recording (High): default preset, movie output H.264, no format chosen", nil,
     kPickNone, 0, 0, 0, 0, 0, 0, kFpsNone, kOutMovie, 0},
    {"high-default", "preset High, video data output with default settings", nil, kPickNone, 0, 0, 0, 0, 0, 0, kFpsNone, kOutData, 0},
    {"high-bgra", "preset High, video data output BGRA (no dims)", nil, kPickNone, 0, 0, 0, 'BGRA', 0, 0, kFpsNone, kOutData, 0},
    {"p640-bgra", "preset 640x480, BGRA", nil, kPickNone, 640, 480, 0, 'BGRA', 0, 0, kFpsNone, kOutData, 0},
    {"p720-bgra", "preset 1280x720, BGRA", nil, kPickNone, 1280, 720, 0, 'BGRA', 0, 0, kFpsNone, kOutData, 0},
    {"p1080-bgra", "preset 1920x1080, BGRA", nil, kPickNone, 1920, 1080, 0, 'BGRA', 0, 0, kFpsNone, kOutData, 0},
    {"p720-420v", "preset 1280x720, 420v", nil, kPickNone, 1280, 720, 0, '420v', 0, 0, kFpsNone, kOutData, 0},
    {"p720-420f", "preset 1280x720, 420f (AVF converts)", nil, kPickNone, 1280, 720, 0, '420f', 0, 0, kFpsNone, kOutData, 0},
    {"web640", "getUserMedia 640x480@30 (WebKit/Chrome): exact 420v format, lock across start, 10000/300000", nil,
     kPickExact, 640, 480, '420v', '420v', 1, 30, kFpsChrome, kOutData, 1},
    {"web720", "getUserMedia 1280x720@30", nil, kPickExact, 1280, 720, '420v', '420v', 1, 30, kFpsChrome, kOutData, 1},
    {"web1080", "getUserMedia 1920x1080@30", nil, kPickExact, 1920, 1080, '420v', '420v', 1, 30, kFpsChrome, kOutData, 1},
    {"ft720", "FaceTime-style 1280x720@30: exact 420v/420f format, 420f output", nil,
     kPickExact, 1280, 720, '420v', '420f', 0, 30, kFpsMinMax, kOutData, 1},
    {"zoom720", "Zoom-style: preset 1280x720 + 420v output, then 30 fps min+max", nil,
     kPickNone, 1280, 720, 0, '420v', 0, 30, kFpsMinMax, kOutData, 0},
    {"fps15", "720p exact 420v at 15 fps", nil, kPickExact, 1280, 720, '420v', '420v', 1, 15, kFpsMinMax, kOutData, 1},
    {"fps24", "720p exact 420v at 24 fps", nil, kPickExact, 1280, 720, '420v', '420v', 1, 24, kFpsMinMax, kOutData, 1},
    {"native", "native BGRA 15 fps format", nil, kPickNative, 0, 0, 'BGRA', 'BGRA', 0, 15, kFpsMinMax, kOutData, 1},
    {"badfps", "out-of-range frame durations (1/60, 1/10) on 720p: AVF must refuse, nothing streams", nil,
     kPickExact, 1280, 720, '420v', 0, 0, 0, kFpsNone, -1, 0},
  };
  static BOOL presets;
  if (!presets) {   // presets are runtime NSString constants
    for (unsigned i = 0; i < sizeof c / sizeof *c; ++i) {
      NSString *n = [NSString stringWithUTF8String:c[i].name];
      if ([n hasPrefix:@"p640"]) c[i].preset = P(640x480);
      else if ([n hasPrefix:@"p720"] || [n isEqualToString:@"zoom720"]) c[i].preset = P(1280x720);
      else if ([n hasPrefix:@"p1080"]) c[i].preset = P(1920x1080);
      else if ([n hasPrefix:@"high"] || [n isEqualToString:@"qt-high"]) c[i].preset = P(High);
    }
    presets = YES;
  }
  *count = sizeof c / sizeof *c;
  return c;
}

static AVCaptureDeviceFormat *pickFormat(AVCaptureDevice *dev, const Case *k)
{
  AVCaptureDeviceFormat *best = nil;
  int bw = 0, bh = 0;
  for (AVCaptureDeviceFormat *f in dev.formats) {
    Fmt m = fmtOf(f);
    if (k->pick == kPickExact && m.w == k->w && m.h == k->h && (m.sub == k->pickSub || (m.sub | 0x10) == (k->pickSub | 0x10)))
      if (!best || m.sub == k->pickSub) best = f;
    if (k->pick == kPickNative && m.sub == 'BGRA') best = f;
    // Photo Booth -[CameraController bestDimensionsForCameraInputDevice:]: 420v/420f (subtype & ~0x10), a range reaching
    // 24 fps, height <= 1080, the largest (width and height >= the best so far), starting from 640x480.
    if (k->pick == kPickPhotoBooth && m.maxFps >= 24 && (m.sub & ~0x10u) == '420f' && m.h <= 1080 &&
        m.w >= MAX(bw, 640) && m.h >= MAX(bh, 480)) { best = f; bw = m.w; bh = m.h; }
  }
  return best;
}

static NSString *casePrediction(AVCaptureDevice *dev, const Case *k)
{
  if (k->pick != kPickNone) return @"client-pick";
  NSArray *formats = dev.formats;
  Fmt fm[32];
  const int n = (int)MIN(formats.count, 32u);
  for (int i = 0; i < n; ++i) fm[i] = fmtOf(formats[i]);
  long w = k->settingsDims ? k->w : 0, h = k->settingsDims ? k->h : 0;
  if (!w) presetSize(k->preset, &w, &h);
  // App-set device rates are not part of the resolved output settings; only preset connection properties are (Low, iFrame).
  Prediction p = predict(fm, n, w, h, k->outSub, 0, 0);
  return p.index >= 0 ? [NSString stringWithFormat:@"%dx%d/%@@%g", fm[p.index].w, fm[p.index].h, fourcc(fm[p.index].sub), p.rate] : @"none";
}

static void setRate(AVCaptureDevice *dev, const Case *k)
{
  if (k->fpsStyle == kFpsNone || k->fps <= 0) return;
  CMTime d = k->fpsStyle == kFpsChrome ? CMTimeMake(10000, (int32_t)(k->fps * 10000)) : CMTimeMake(1, (int32_t)k->fps);
  dev.activeVideoMinFrameDuration = d;
  if (k->fpsStyle != kFpsMinOnly) dev.activeVideoMaxFrameDuration = d;
}

static NSString *activeText(AVCaptureDevice *dev)
{
  Fmt m = fmtOf(dev.activeFormat);
  return [NSString stringWithFormat:@"%dx%d/%@", m.w, m.h, fourcc(m.sub)];
}

// The badfps case: AVF validates against the format's ranges before anything reaches the extension.
static void runBadFps(AVCaptureDevice *dev, const Case *k)
{
  AVCaptureDeviceFormat *f = pickFormat(dev, k);
  NSError *e = nil;
  NSMutableDictionary *r = [@{@"case": @(k->name), @"camera": role(dev)} mutableCopy];
  if (!f || ![dev lockForConfiguration:&e]) {
    r[@"verdict"] = @"VOID"; r[@"why"] = f ? @"lock" : @"no-720p";
    ++gVoids;
  } else {
    dev.activeFormat = f;
    const CMTime keep = dev.activeVideoMinFrameDuration;
    NSString *(^attempt)(CMTime) = ^NSString *(CMTime d) {
      @try { dev.activeVideoMinFrameDuration = d; return @"accepted"; }
      @catch (NSException *x) { return x.name; }
    };
    r[@"fps60"] = attempt(CMTimeMake(1, 60));
    r[@"fps10"] = attempt(CMTimeMake(1, 10));
    @try { dev.activeVideoMinFrameDuration = keep; } @catch (NSException *x) { (void)x; }
    [dev unlockForConfiguration];
    // Informational: an accepted duration reaches the extension, which refuses it (setStreamProperties: EINVAL).
    const BOOL ok = ![r[@"fps60"] isEqual:@"accepted"] && ![r[@"fps10"] isEqual:@"accepted"];
    r[@"verdict"] = ok ? @"PASS" : @"INFO";
    ++gPasses;
  }
  emit(@"case", r, @[@"case", @"camera", @"fps60", @"fps10", @"why", @"verdict"]);
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
static NSDictionary *movieFacts(NSURL *url)
{
  AVURLAsset *asset = [AVURLAsset URLAssetWithURL:url options:nil];
  AVAssetTrack *track = [asset tracksWithMediaType:AVMediaTypeVideo].firstObject;
  if (!track) return @{@"movie": @"no-track"};
  CMFormatDescriptionRef fd = (__bridge CMFormatDescriptionRef)track.formatDescriptions.firstObject;
  CMVideoDimensions d = fd ? CMVideoFormatDescriptionGetDimensions(fd) : (CMVideoDimensions){0, 0};
  NSUInteger frames = 0, unique = 0;
  AVAssetReader *reader = [AVAssetReader assetReaderWithAsset:asset error:NULL];
  AVAssetReaderTrackOutput *out = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track outputSettings:nil];
  if (reader && [reader canAddOutput:out]) {
    [reader addOutput:out];
    if ([reader startReading]) {
      CMSampleBufferRef s;
      size_t lastSize = 0;
      while ((s = [out copyNextSampleBuffer])) {
        const CMItemCount n = CMSampleBufferGetNumSamples(s);
        frames += (NSUInteger)MAX(0, n);
        // H.264 P-frames of a repeated picture are tiny: count the samples above 1/8 of the last as distinct pictures.
        const size_t size = CMSampleBufferGetTotalSampleSize(s);
        if (!lastSize || size * 8 > lastSize) ++unique;
        lastSize = size ? size : lastSize;
        CFRelease(s);
      }
    }
  }
  const double duration = CMTimeGetSeconds(asset.duration);
  return @{@"movie_dims": [NSString stringWithFormat:@"%dx%d", d.width, d.height],
           @"movie_codec": fd ? fourcc(CMFormatDescriptionGetMediaSubType(fd)) : @"-",
           @"movie_s": @(duration), @"movie_frames": @(frames), @"movie_fps": @(duration > 0 ? frames / duration : 0),
           @"movie_big_samples": @(unique)};
}
#pragma clang diagnostic pop

static void runCase(AVCaptureDevice *dev, const Case *k, double seconds, NSString *work)
{
  if (k->output < 0) { runBadFps(dev, k); return; }
  NSMutableDictionary *r = [@{@"case": @(k->name), @"camera": role(dev), @"predicted": casePrediction(dev, k)} mutableCopy];
  NSError *e = nil;
  AVCaptureDeviceInput *input = [AVCaptureDeviceInput deviceInputWithDevice:dev error:&e];
  AVCaptureSession *session = [AVCaptureSession new];
  Sink *sink = [Sink new];
  MovieSink *msink = [MovieSink new];
  AVCaptureVideoDataOutput *vdo = nil;
  AVCaptureMovieFileOutput *mfo = nil;
  dispatch_queue_t q = dispatch_queue_create("piano-cam-neg.frames", DISPATCH_QUEUE_SERIAL);
  NSString *(^finish)(NSString *, NSString *) = ^NSString *(NSString *verdict, NSString *why) {
    r[@"verdict"] = verdict;
    if (why) r[@"why"] = why;
    if ([verdict isEqual:@"PASS"]) ++gPasses; else if ([verdict isEqual:@"FAIL"]) ++gFails; else ++gVoids;
    emit(@"case", r, @[@"case", @"camera", @"preset", @"requested", @"predicted", @"active", @"active_fps", @"active_max_fps",
                       @"cmio", @"cmio_fps", @"predict_ok", @"first_ms", @"frames", @"unique", @"fps", @"unique_fps", @"wall_fps",
                       @"gap_p50_ms", @"gap_p95_ms", @"gap_max_ms", @"dropped", @"late", @"dims", @"pixel", @"mixed_dims",
                       @"bars_lr", @"bars_tb", @"max_luma", @"matrix", @"movie_dims", @"movie_codec", @"movie_s",
                       @"movie_frames", @"movie_fps", @"movie_big_samples", @"rec_code", @"why", @"verdict"]);
    return verdict;
  };
  if (!input || ![session canAddInput:input]) { finish(@"VOID", [NSString stringWithFormat:@"input-%ld", (long)e.code]); return; }
  [session beginConfiguration];
  if (k->preset && [session canSetSessionPreset:k->preset]) session.sessionPreset = k->preset;
  r[@"preset"] = [session.sessionPreset stringByReplacingOccurrencesOfString:@"AVCaptureSessionPreset" withString:@""];
  [session addInput:input];
  if (k->output == kOutData) {
    vdo = [AVCaptureVideoDataOutput new];
    vdo.alwaysDiscardsLateVideoFrames = YES;
    [vdo setSampleBufferDelegate:sink queue:q];
    if (![session canAddOutput:vdo]) { [session commitConfiguration]; finish(@"VOID", @"output"); return; }
    [session addOutput:vdo];
  } else {
    mfo = [AVCaptureMovieFileOutput new];
    if (![session canAddOutput:mfo]) { [session commitConfiguration]; finish(@"VOID", @"movie-output"); return; }
    [session addOutput:mfo];
  }
  AVCaptureDeviceFormat *chosen = k->pick == kPickNone ? nil : pickFormat(dev, k);
  if (k->pick != kPickNone && !chosen) { [session commitConfiguration]; finish(@"VOID", @"no-such-format"); return; }
  int ow = k->settingsDims ? k->w : 0, oh = k->settingsDims ? k->h : 0;
  if (k->pick == kPickPhotoBooth) { Fmt m = fmtOf(chosen); ow = m.w; oh = m.h; }
  NSMutableDictionary *settings = [NSMutableDictionary dictionary];
  if (k->outSub) settings[(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey] = @(k->outSub);
  if (ow) {
    settings[(__bridge NSString *)kCVPixelBufferWidthKey] = @(ow);
    settings[(__bridge NSString *)kCVPixelBufferHeightKey] = @(oh);
  }
  if (k->fpsStyle == kFpsChrome) settings[AVVideoScalingModeKey] = AVVideoScalingModeResizeAspectFill;
  if (k->pick == kPickPhotoBooth) settings[(__bridge NSString *)kCVPixelBufferMetalCompatibilityKey] = @YES;
  @try {
    if (vdo && settings.count) vdo.videoSettings = settings;
  } @catch (NSException *x) { [session commitConfiguration]; finish(@"VOID", [@"settings:" stringByAppendingString:x.name]); return; }
  Fmt cm = chosen ? fmtOf(chosen) : (Fmt){0, 0, 0, 0, 0};
  r[@"requested"] = [NSString stringWithFormat:@"%@%@%@%@",
                     chosen ? [NSString stringWithFormat:@"fmt:%dx%d/%@", cm.w, cm.h, fourcc(cm.sub)] : @"",
                     settings.count ? [NSString stringWithFormat:@"|%@%@", k->outSub ? fourcc(k->outSub) : @"-",
                                       ow ? [NSString stringWithFormat:@"@%dx%d", ow, oh] : @""] : @"",
                     k->fps > 0 ? [NSString stringWithFormat:@"|%gfps", k->fps] : @"", k->holdLock ? @"|lock" : @""];
  BOOL locked = NO;
  if (chosen || (k->fps > 0 && k->pick != kPickNone)) {
    if (![dev lockForConfiguration:&e]) { [session commitConfiguration]; finish(@"VOID", @"lock"); return; }
    locked = YES;
    @try {
      if (chosen) dev.activeFormat = chosen;
      setRate(dev, k);
    } @catch (NSException *x) {
      [dev unlockForConfiguration]; [session commitConfiguration]; finish(@"FAIL", [@"set:" stringByAppendingString:x.name]); return;
    }
    if (!k->holdLock) { [dev unlockForConfiguration]; locked = NO; }
  }
  [session commitConfiguration];
  const double t0 = nowMs();
  [session startRunning];
  if (locked) [dev unlockForConfiguration];
  // Zoom-style: the rate is set after the session runs, with the device format left to AVF.
  if (k->pick == kPickNone && k->fps > 0) {
    if ([dev lockForConfiguration:&e]) {
      @try { setRate(dev, k); } @catch (NSException *x) { r[@"why"] = [@"rate:" stringByAppendingString:x.name]; }
      [dev unlockForConfiguration];
    }
  }
  NSURL *movie = nil;
  if (mfo) {
    spin(5, ^BOOL { return session.isRunning; });
    AVCaptureConnection *c = [mfo connectionWithMediaType:AVMediaTypeVideo];
    if (c) @try { [mfo setOutputSettings:@{AVVideoCodecKey: AVVideoCodecTypeH264} forConnection:c]; } @catch (NSException *x) { (void)x; }
    movie = [NSURL fileURLWithPath:[work stringByAppendingPathComponent:
                                    [NSString stringWithFormat:@"camneg-%s-%@.mov", k->name, role(dev)]]];
    [NSFileManager.defaultManager removeItemAtURL:movie error:NULL];
    [mfo startRecordingToOutputFileURL:movie recordingDelegate:msink];
    spin(10, ^BOOL { return msink.started || msink.finished; });
    r[@"first_ms"] = @(nowMs() - t0);
    if (msink.started) spin(seconds, ^BOOL { return msink.finished; });
  } else {
    spin(10, ^BOOL { return sink.frames > 0; });
    if (sink.frames) {
      r[@"first_ms"] = @(sink.firstArrival - t0);
      spin(seconds, NULL);
    }
  }
  // The negotiated state while running: what AVF set and what the extension reports through CMIO.
  r[@"active"] = activeText(dev);
  r[@"active_fps"] = @(fpsOf(dev.activeVideoMinFrameDuration));
  r[@"active_max_fps"] = @(fpsOf(dev.activeVideoMaxFrameDuration));
  CMIOObjectID stream = cmioStream(cmioDevice(dev.uniqueID));
  r[@"cmio"] = cmioCurrent(stream);
  r[@"cmio_fps"] = @(cmioFloat(stream, kCMIOStreamPropertyFrameRate));
  // The static model's check (ANALYSIS.md section 3): AVF's own choice against the predicted one; a miss feeds the analysis.
  if (![r[@"predicted"] isEqual:@"client-pick"])
    r[@"predict_ok"] = @([r[@"predicted"] hasPrefix:[r[@"active"] stringByAppendingString:@"@"]]);
  if (mfo) {
    [mfo stopRecording];
    spin(30, ^BOOL { return msink.finished; });
  }
  [session stopRunning];
  [vdo setSampleBufferDelegate:nil queue:NULL];
  dispatch_sync(q, ^{});
  const double expect = fpsOf(dev.activeVideoMinFrameDuration);
  if (mfo) {
    r[@"rec_code"] = @(msink.code);
    if (!msink.started || !msink.finished) { finish(@"FAIL", @"no-recording"); return; }
    [r addEntriesFromDictionary:movieFacts(movie)];
    [NSFileManager.defaultManager removeItemAtURL:movie error:NULL];
    const double mfps = [r[@"movie_fps"] doubleValue];
    const BOOL ok = !msink.code && [r[@"movie_codec"] isEqual:@"avc1"] && [r[@"movie_s"] doubleValue] >= seconds - 1 &&
                    mfps >= 0.8 * (expect ? expect : 15);
    finish(ok ? @"PASS" : @"FAIL", ok ? nil : @"movie");
    return;
  }
  NSArray *arrivals;
  @synchronized (sink.arrivals) { arrivals = [sink.arrivals copy]; }
  NSMutableArray *gaps = [NSMutableArray array];
  for (NSUInteger i = 1; i < arrivals.count; ++i) [gaps addObject:@([arrivals[i] doubleValue] - [arrivals[i - 1] doubleValue])];
  [gaps sortUsingSelector:@selector(compare:)];
  const NSUInteger n = sink.frames;
  const double span = sink.lastPts - sink.firstPts, wall = (sink.lastArrival - sink.firstArrival) / 1000;
  r[@"frames"] = @(n);
  r[@"unique"] = @(sink.unique);
  r[@"fps"] = @(n > 1 && span > 0 ? (n - 1) / span : 0);
  r[@"unique_fps"] = @(n > 1 && wall > 0 ? (sink.unique - 1) / wall : 0);
  r[@"wall_fps"] = @(n > 1 && wall > 0 ? (n - 1) / wall : 0);
  if (gaps.count) {
    r[@"gap_p50_ms"] = gaps[gaps.count / 2];
    r[@"gap_p95_ms"] = gaps[MIN(gaps.count - 1, gaps.count * 95 / 100)];
    r[@"gap_max_ms"] = gaps.lastObject;
  }
  r[@"dropped"] = @(sink.dropped);
  r[@"late"] = @(sink.lateDrops);
  r[@"dims"] = [NSString stringWithFormat:@"%dx%d", sink.width, sink.height];
  r[@"pixel"] = fourcc(sink.pixelFormat);
  r[@"mixed_dims"] = @(sink.mixedDims);
  r[@"bars_lr"] = @(sink.barsLR);
  r[@"bars_tb"] = @(sink.barsTB);
  r[@"max_luma"] = @(sink.maxLuma);
  r[@"matrix"] = sink.matrix;
  if (!n) { finish(@"FAIL", @"no-frames"); return; }
  // Expected delivered size: the videoSettings size, else the preset's, else the active format's.
  long ew = ow, eh = oh;
  if (!ew && k->preset && ![k->preset isEqual:AVCaptureSessionPresetHigh]) presetSize(k->preset, &ew, &eh);
  if (!ew) { Fmt m = fmtOf(dev.activeFormat); ew = m.w; eh = m.h; }
  NSMutableArray *why = [NSMutableArray array];
  if (sink.width != ew || sink.height != eh) [why addObject:[NSString stringWithFormat:@"dims!=%ldx%ld", ew, eh]];
  if (k->outSub && sink.pixelFormat != k->outSub) [why addObject:@"pixel"];
  if ([r[@"first_ms"] doubleValue] > 3000) [why addObject:@"slow-first"];
  const double fps = [r[@"wall_fps"] doubleValue], want = k->fps > 0 ? MIN(k->fps, expect ? expect : k->fps) : expect;
  if (want > 0 && (fps < 0.8 * want || fps > 1.25 * want)) [why addObject:[NSString stringWithFormat:@"fps!=%g", want]];
  if ([r[@"unique_fps"] doubleValue] < 10) [why addObject:@"unique<10"];
  if (sink.dropped * 20 > n) [why addObject:@"drops>5%"];
  if (sink.mixedDims) [why addObject:@"mixed-dims"];
  const BOOL dark = sink.maxLuma < 40;
  if (!dark && (sink.barsLR > 2 || sink.barsTB > 2)) [why addObject:@"bars"];
  if (why.count) finish(@"FAIL", [why componentsJoinedByString:@","]);
  else if (dark) finish(@"VOID", @"dark-scene(bars-unchecked)");
  else finish(@"PASS", nil);
}

// ------------------------------------------------------------------------------------------------ TCC and the host self-test
static void identity(const char *phase)
{
  pid_t rp = responsibility_get_pid_responsible_for_pid ? responsibility_get_pid_responsible_for_pid(getpid()) : -1;
  char path[PROC_PIDPATHINFO_MAXSIZE] = "-";
  if (rp > 0 && proc_pidpath(rp, path, sizeof path) <= 0) strlcpy(path, "?", sizeof path);
  const AVAuthorizationStatus s = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo];
  emit(@"tcc", @{@"phase": @(phase), @"uid": @(getuid()), @"pid": @(getpid()), @"responsible_pid": @(rp),
                 @"responsible": @(path), @"self": @(rp == getpid()), @"authorization": @(s),
                 @"authorized": @(s == AVAuthorizationStatusAuthorized)},
       @[@"phase", @"uid", @"pid", @"responsible_pid", @"responsible", @"self", @"authorization", @"authorized"]);
}

// Respawn ourselves as our own responsible process (TCC then evaluates this binary, not sshd or the caller). A disclaimed child
// has none of its parent's folder grants: started from ~/Downloads, ~/Desktop or ~/Documents it blocks in dyld's open() of its
// own executable (mini, 2026-11-29), so those locations run without the respawn, and the parent bounds the child's run.
static int disclaimAndWait(const char **argv, double budget)
{
  if (getenv("PIANO_CAMNEG_CHILD") || !responsibility_spawnattrs_setdisclaim) return -1;
  char exe[PROC_PIDPATHINFO_MAXSIZE];
  if (proc_pidpath(getpid(), exe, sizeof exe) <= 0) return -1;
  for (NSString *folder in @[@"Downloads", @"Desktop", @"Documents", @"Library/Mobile Documents"]) {
    NSString *home = [NSHomeDirectoryForUser(NSUserName()) stringByAppendingPathComponent:folder];
    if ([@(exe) hasPrefix:[home stringByAppendingString:@"/"]]) {
      emit(@"disclaim", @{@"skipped": @"protected-folder", @"path": @(exe)}, @[@"skipped", @"path"]);
      return -1;
    }
  }
  posix_spawnattr_t attr;
  posix_spawnattr_init(&attr);
  if (responsibility_spawnattrs_setdisclaim(&attr, 1)) { posix_spawnattr_destroy(&attr); return -1; }
  setenv("PIANO_CAMNEG_CHILD", "1", 1);
  pid_t child = 0;
  const int rc = posix_spawn(&child, exe, NULL, &attr, (char *const *)argv, environ);
  posix_spawnattr_destroy(&attr);
  if (rc) return -1;
  int status = 0;
  const double until = nowMs() + budget * 1000;
  for (;;) {
    const pid_t done = waitpid(child, &status, WNOHANG);
    if (done == child) break;
    if (done < 0 && errno != EINTR) return 3;
    if (nowMs() > until) {
      kill(child, SIGTERM);
      usleep(2000000);
      kill(child, SIGKILL);
      waitpid(child, &status, 0);
      gChildTimedOut = YES;
      emit(@"verdict", @{@"verdict": @"VOID", @"why": [NSString stringWithFormat:@"child-timeout(%.0fs)", budget]},
           @[@"verdict", @"why"]);
      return 3;
    }
    usleep(100000);
  }
  return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

static CVPixelBufferRef synth(int w, int h, OSType t, int barX, int barY)
{
  CVPixelBufferRef pb = NULL;
  if (CVPixelBufferCreate(NULL, w, h, t, NULL, &pb)) return NULL;
  CVPixelBufferLockBaseAddress(pb, 0);
  for (int y = 0; y < h; ++y)
    for (int x = 0; x < w; ++x) {
      const int in = x >= barX && x < w - barX && y >= barY && y < h - barY;
      const uint8_t v = in ? (uint8_t)(60 + (x * 7 + y * 3) % 150) : 0;
      if (CVPixelBufferIsPlanar(pb)) {
        uint8_t *yp = CVPixelBufferGetBaseAddressOfPlane(pb, 0);
        yp[y * CVPixelBufferGetBytesPerRowOfPlane(pb, 0) + x] = in ? v : 16;
        if (!(x & 1) && !(y & 1)) {
          uint8_t *uv = CVPixelBufferGetBaseAddressOfPlane(pb, 1);
          uv[(y / 2) * CVPixelBufferGetBytesPerRowOfPlane(pb, 1) + x] = 128;
          uv[(y / 2) * CVPixelBufferGetBytesPerRowOfPlane(pb, 1) + x + 1] = 128;
        }
      } else {
        uint8_t *p = (uint8_t *)CVPixelBufferGetBaseAddress(pb) + y * CVPixelBufferGetBytesPerRow(pb) + x * 4;
        p[0] = p[1] = p[2] = v; p[3] = 255;
      }
    }
  CVPixelBufferUnlockBaseAddress(pb, 0);
  return pb;
}

static int selftest(void)
{
  int bad = 0;
  // PianoCamera 1.1/11 as listed by CMIO: 720p, 1080p, native BGRA (rear), VGA.
  const Fmt rear[4] = {{1280, 720, '420v', 15, 30}, {1920, 1080, '420v', 15, 30}, {2040, 1536, 'BGRA', 15, 15}, {640, 480, '420v', 15, 30}};
  const Fmt v10[2] = {{1020, 768, 'BGRA', 15, 15}, {640, 480, '420v', 15, 30}};   // 1.1/10 (the w9 baseline)
  struct { const Fmt *f; int n; long w, h; OSType pix; double rate; int index; double fps; const char *what; } t[] = {
    {v10, 2, 0, 0, 0, 0, 1, 30, "1.1/10 no dims -> VGA@30 (w9 baseline: index 1, 1/30)"},
    {rear, 4, 0, 0, 0, 0, 1, 30, "High/Photo/no dims -> 1080p@30 (strict pass, largest <=1080p >23 fps)"},
    {rear, 4, 640, 480, 'BGRA', 0, 3, 30, "640x480 BGRA -> VGA"},
    {rear, 4, 1280, 720, 'BGRA', 0, 0, 30, "1280x720 BGRA -> 720p"},
    {rear, 4, 1280, 720, '420v', 0, 0, 30, "1280x720 420v exact -> 720p"},
    {rear, 4, 1920, 1080, 'BGRA', 0, 1, 30, "1920x1080 BGRA -> 1080p"},
    {rear, 4, 1280, 960, 0, 0, 2, 15, "1280x960 (4:3) -> native rear BGRA @15"},
    {rear, 4, 1280, 720, '420v', 24, 0, 24, "720p exact @24 -> 24 requested (device max frame rate path not taken)"},
    {rear, 4, 1280, 720, 'BGRA', 15, 0, 30, "720p BGRA @15 -> device 30 (range max >= request)"},
  };
  for (unsigned i = 0; i < sizeof t / sizeof *t; ++i) {
    Prediction p = predict(t[i].f, t[i].n, t[i].w, t[i].h, t[i].pix, t[i].rate, 0);
    const int ok = p.index == t[i].index && fabs(p.rate - t[i].fps) < 0.01;
    printf("SELFTEST predict %s got=%d@%g %s\n", ok ? "PASS" : "FAIL", p.index, p.rate, t[i].what);
    bad += !ok;
  }
  struct { int w, h; OSType t; int bx, by; } b[] = {
    {1280, 720, '420v', 160, 0}, {1280, 720, 'BGRA', 0, 0}, {640, 480, '420v', 0, 60}, {640, 480, 'BGRA', 0, 60}, {1920, 1080, '420v', 243, 0},
  };
  for (unsigned i = 0; i < sizeof b / sizeof *b; ++i) {
    CVPixelBufferRef pb = synth(b[i].w, b[i].h, b[i].t, b[i].bx, b[i].by);
    FrameLook l = pb ? look(pb) : (FrameLook){0};
    // Sampling granularity: columns are exact, rows are exact; allow one sample of slack.
    const int ok = pb && abs(MIN(l.barsLeft, l.barsRight) - b[i].bx) <= 1 && abs(MIN(l.barsTop, l.barsBottom) - b[i].by) <= 1 &&
                   l.maxLuma > 40;
    printf("SELFTEST bars %s %dx%d/%s want lr=%d tb=%d got lr=%d tb=%d luma=%d\n", ok ? "PASS" : "FAIL", b[i].w, b[i].h,
           fourcc(b[i].t).UTF8String, b[i].bx, b[i].by, MIN(l.barsLeft, l.barsRight), MIN(l.barsTop, l.barsBottom), l.maxLuma);
    bad += !ok;
    if (pb) CVPixelBufferRelease(pb);
  }
  printf("SELFTEST %s\n", bad ? "FAIL" : "PASS");
  return bad ? 1 : 0;
}

static void usage(void)
{
  fprintf(stderr, "usage: piano-cam-neg --tcc | --list [--json F] | --cases | --selftest |\n"
                  "       --run [--seconds S] [--camera front|rear|both] [--case A,B] [--json F] [--work DIR] [--no-disclaim]\n");
}

int main(int argc, const char **argv)
{
  @autoreleasepool {
    setvbuf(stdout, NULL, _IOLBF, 0);
    gResults = [NSMutableArray array];
    NSString *mode = nil, *json = nil, *camera = @"both", *only = nil, *work = NSTemporaryDirectory();
    double seconds = 5;
    BOOL disclaim = YES;
    for (int i = 1; i < argc; ++i) {
      NSString *a = @(argv[i]);
      if ([@[@"--tcc", @"--list", @"--cases", @"--run", @"--selftest"] containsObject:a]) mode = a;
      else if ([a isEqual:@"--no-disclaim"]) disclaim = NO;
      else if (i + 1 < argc && [a isEqual:@"--json"]) json = @(argv[++i]);
      else if (i + 1 < argc && [a isEqual:@"--camera"]) camera = @(argv[++i]);
      else if (i + 1 < argc && [a isEqual:@"--case"]) only = @(argv[++i]);
      else if (i + 1 < argc && [a isEqual:@"--work"]) work = @(argv[++i]);
      else if (i + 1 < argc && [a isEqual:@"--seconds"]) seconds = atof(argv[++i]);
      else { usage(); return 2; }
    }
    if (!mode || seconds < 1 || seconds > 60 || ![@[@"front", @"rear", @"both"] containsObject:camera]) { usage(); return 2; }
    if ([mode isEqual:@"--selftest"]) return selftest();
    if (json) {
      gJsonPath = json;
      atexit(writeJSON);
    }
    int n = 0;
    Case *k = cases(&n);
    if ([mode isEqual:@"--cases"]) {
      for (int i = 0; i < n; ++i) printf("%-13s %s\n", k[i].name, k[i].about);
      return 0;
    }
    if (disclaim && !getenv("PIANO_CAMNEG_CHILD") && ([mode isEqual:@"--run"] || [mode isEqual:@"--tcc"])) {
      identity("parent");
      const NSUInteger chosen = only ? [only componentsSeparatedByString:@","].count : (NSUInteger)n;
      const double budget = [mode isEqual:@"--tcc"] ? 60 : 120 + 2.0 * chosen * (seconds + 15) + 60;
      const int rc = disclaimAndWait(argv, budget);
      if (rc >= 0) {
        if (!gChildTimedOut) gJsonPath = nil;   // the disclaimed child wrote the record
        return rc;
      }
    }
    identity(getenv("PIANO_CAMNEG_CHILD") ? "disclaimed" : "inherited");
    const BOOL authorized = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo] == AVAuthorizationStatusAuthorized;
    if ([mode isEqual:@"--tcc"]) return authorized ? 0 : 5;
    if ([mode isEqual:@"--run"] && !geteuid()) { fprintf(stderr, "piano-cam-neg: run as the console user, not root\n"); return 2; }
    if ([mode isEqual:@"--run"] && !authorized) {
      emit(@"verdict", @{@"verdict": @"VOID", @"why": @"no-camera-grant(never-prompts)"}, @[@"verdict", @"why"]);
      return 5;
    }
    NSArray<AVCaptureDevice *> *devs = pianoDevices();
    emit(@"inventory", @{@"devices": @(devs.count), @"os": NSProcessInfo.processInfo.operatingSystemVersionString},
         @[@"devices", @"os"]);
    if ([mode isEqual:@"--list"]) for (AVCaptureDevice *d in devs) listDevice(d);
    else {
      NSArray *wanted = only ? [only componentsSeparatedByString:@","] : nil;
      for (AVCaptureDevice *d in devs) {
        NSString *r = role(d);
        if (![camera isEqual:@"both"] && ![camera isEqual:r]) continue;
        if (![r isEqual:@"front"] && ![r isEqual:@"rear"]) continue;
        listDevice(d);
        for (int i = 0; i < n; ++i)
          if (!wanted || [wanted containsObject:@(k[i].name)]) {
            runCase(d, &k[i], seconds, work);
            spin(0.7, NULL);   // let the provider finish the stop before the next session starts
          }
      }
      if (!devs.count) {
        emit(@"verdict", @{@"verdict": @"VOID", @"why": @"no-piano-device"}, @[@"verdict", @"why"]);
        ++gVoids;
      }
      printf("CAMNEG summary pass=%d fail=%d void=%d\n", gPasses, gFails, gVoids);
    }
    if ([mode isEqual:@"--list"]) return devs.count ? 0 : 3;
    return gFails ? 1 : gPasses ? 0 : 3;
  }
}
