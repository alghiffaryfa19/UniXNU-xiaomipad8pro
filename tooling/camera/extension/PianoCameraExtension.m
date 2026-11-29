// SPDX-License-Identifier: GPL-2.0-or-later
// CMIO publisher for the two Piano sensors and a separate moving-pattern control.
#import <CoreMediaIO/CoreMediaIO.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#import <os/log.h>
#import <IOKit/IOKitLib.h>
#import <CoreGraphics/CoreGraphics.h>
#include <mach/mach_time.h>
#include <stdatomic.h>
#include "CameraLiveParallel.h"
#import "Devices.h"
#include "CameraOutput.h"

// Private 27.x CoreMediaIO export (CoreMediaIO.tbd:51, no SDK header declares it): the stream-facing
// position key AVFoundation reads to label a device front/back. Weak-import so a future OS that drops
// the symbol still links and runs (uses are guarded on the symbol address being non-NULL).
extern CMIOExtensionProperty const CMIOExtensionPropertyStreamPosition __attribute__((weak_import));

static os_log_t gLog;

// CMIO enumeration and the initial active format put HD first. Keep VGA
// selectable for clients that explicitly request it.
static const unsigned kPianoStreamFormats[kPianoOutputFormatCount] = {
  kPianoOutput720p, kPianoOutput1080p, kPianoOutputNative, kPianoOutputVga,
};
// The kext's Spectra pixel path (boot arg piano-camera-pix=1, its registry property of the same name): the sensors arrive as
// 1920x1080 NV12 at 30 fps from the hardware ISP. The provider then publishes that frame as it is (420f, BT.601 full range: what
// the hardware writes) and two resized formats; there is no CPU ISP and no native BGRA format. Decided once, before the devices
// are published; a kext that answers the other mode at stream start makes the provider exit, so it restarts with the right formats.
static BOOL gPix;
static const unsigned kPianoPixFormats[] = {kPianoOutput1080p, kPianoOutput720p, kPianoOutputVga};
enum { kPianoPixFormatCount = sizeof kPianoPixFormats / sizeof kPianoPixFormats[0] };
static void restartProvider(void)
{
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC / 2), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ exit(0); });
}
static void (*gModeChanged)(void) = restartProvider;

// ------------------------------------------------------------------------------------------------------------------ the stream
@interface PianoStreamSource : NSObject <CMIOExtensionStreamSource>
@property(nonatomic, strong) CMIOExtensionStream *stream;
- (instancetype)initWithWidth:(int32_t)width height:(int32_t)height sensor:(uint32_t)sensor;
@end

@implementation PianoStreamSource {
  CVPixelBufferPoolRef _bgraPools[kPianoOutputFormatCount], _videoPools[kPianoOutputFormatCount], _sourcePool;
  NSArray<CMIOExtensionStreamFormat *> *_formats;
  dispatch_source_t _timer;
  dispatch_semaphore_t _timerCancelled;
  dispatch_queue_t _outputQueue, _captureQueue;
  NSObject *_lifecycleLock;
  uint64_t _generation; // Written under the lifecycle lock, stable until the reader drains.
  int32_t _nativeWidth, _nativeHeight;
  uint32_t _sensor;
  BOOL _pix, _modeLogged;                       // hardware NV12 source (gPix at init)
  unsigned _modes[kPianoOutputFormatCount];     // each format index's output mode
  unsigned _formatCount;
  atomic_bool _running;
  atomic_uint_fast64_t _captureDropped;
  // Output queue owns all published state and the immutable latest source reference.
  NSUInteger _activeFormat;
  CMTime _duration, _maxDuration;
  CVPixelBufferRef _latest, _rendered;
  uint64_t _latestSequence, _latestDrops, _latestSourceNs;
  uint64_t _frame, _dropped, _repeated, _sourceFrames, _staleTicks, _discontinuities;
  uint64_t _lastPublishedSequence, _lastPresentationTicks, _lastPresentationNs, _lastDropCount, _firstDropCount;
  BOOL _configurationChanged, _stalled;
  // Capture queue owns the RAW lease, ISP buffers and these capture counters.
  io_connect_t _connection;
  mach_vm_address_t _raw;
  mach_vm_size_t _rawSize;
  PianoLiveQuad *_ispRows;
  PianoLiveColor _ispColor;
  uint64_t _lastReadSequence, _ispTotal, _ispMax, _converted;
}

static CVReturn makePool(uint32_t width, uint32_t height, OSType subtype, CVPixelBufferPoolRef *pool)
{
  NSMutableDictionary *attrs = [@{
    (id)kCVPixelBufferWidthKey : @(width), (id)kCVPixelBufferHeightKey : @(height),
    (id)kCVPixelBufferPixelFormatTypeKey : @(subtype),
    (id)kCVPixelBufferIOSurfacePropertiesKey : @{},
  } mutableCopy];
  if (subtype == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange || subtype == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange)
    attrs[(id)kCVPixelBufferMetalCompatibilityKey] = @YES;
  return CVPixelBufferPoolCreate(kCFAllocatorDefault, NULL, (__bridge CFDictionaryRef)attrs, pool);
}

static NSDictionary *timeDictionary(CMTime time)
{
  return CFBridgingRelease(CMTimeCopyAsDictionary(time, kCFAllocatorDefault));
}

static BOOL validDuration(unsigned mode, CMTime time)
{
  return CMTIME_IS_NUMERIC(time) && time.epoch == 0 && pianoOutputDurationValid(mode, time.value, time.timescale);
}

- (instancetype)initWithWidth:(int32_t)width height:(int32_t)height sensor:(uint32_t)sensor
{
  if (!(self = [super init])) return nil;
  _pix = gPix && sensor != 0;
  if (_pix) {
    width = kPianoPixWidth;
    height = kPianoPixHeight;
  }
  if (width <= 0 || height <= 0 || width > kPianoRearWidth / 2 || height > kPianoRearHeight / 2 ||
      (!_pix && sensor == kPianoCameraFront && (width != kPianoFrontWidth / 2 || height != kPianoFrontHeight / 2)) ||
      (!_pix && sensor == kPianoCameraRear && (width != kPianoRearWidth / 2 || height != kPianoRearHeight / 2)) ||
      (sensor && sensor != kPianoCameraFront && sensor != kPianoCameraRear)) return nil;
  _nativeWidth = width;
  _nativeHeight = height;
  _sensor = sensor;
  _formatCount = _pix ? kPianoPixFormatCount : kPianoOutputFormatCount;
  for (unsigned i = 0; i < _formatCount; ++i) _modes[i] = _pix ? kPianoPixFormats[i] : kPianoStreamFormats[i];
  _duration = _maxDuration = CMTimeMake(1, kPianoCompatMaxFps);
  atomic_init(&_running, false);
  atomic_init(&_captureDropped, 0);
  _lifecycleLock = [NSObject new];
  _outputQueue = dispatch_queue_create("com.unixnu.PianoCamera.output", DISPATCH_QUEUE_SERIAL);
  _captureQueue = dispatch_queue_create("com.unixnu.PianoCamera.capture",
      dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0));
  NSDictionary *color = @{
      (__bridge NSString *)kCMFormatDescriptionExtension_ColorPrimaries:
          (__bridge NSString *)kCMFormatDescriptionColorPrimaries_ITU_R_709_2,
      (__bridge NSString *)kCMFormatDescriptionExtension_TransferFunction:
          (__bridge NSString *)kCMFormatDescriptionTransferFunction_sRGB,
  };
  NSMutableArray *formats = [NSMutableArray array];
  for (unsigned index = 0; index < _formatCount; ++index) {
    const unsigned mode = _modes[index];
    const BOOL planar = mode != kPianoOutputNative;
    PianoOutputFormat f = pianoOutputFormat(width, height, mode);
    CMFormatDescriptionRef description = NULL;
    NSMutableDictionary *extensions = [color mutableCopy];
    if (planar) {
      extensions[(__bridge NSString *)kCMFormatDescriptionExtension_YCbCrMatrix] =
          (__bridge NSString *)(_pix ? kCMFormatDescriptionYCbCrMatrix_ITU_R_601_4 : kCMFormatDescriptionYCbCrMatrix_ITU_R_709_2);
      extensions[(__bridge NSString *)kCMFormatDescriptionExtension_ChromaLocationTopField] =
          (__bridge NSString *)kCMFormatDescriptionChromaLocation_Center;
    }
    const OSType subtype = !planar ? kCVPixelFormatType_32BGRA
        : _pix ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    OSStatus result = CMVideoFormatDescriptionCreate(kCFAllocatorDefault, subtype, f.width, f.height,
                                                    (__bridge CFDictionaryRef)extensions, &description);
    if (!result) {
      [formats addObject:[CMIOExtensionStreamFormat streamFormatWithFormatDescription:description
                           maxFrameDuration:CMTimeMake(1, f.minFps) minFrameDuration:CMTimeMake(1, f.maxFps)
                           validFrameDurations:nil]];
      CFRelease(description);
      if (!_pix) result = makePool(f.width, f.height, kCVPixelFormatType_32BGRA, &_bgraPools[index]);
      if (!result && planar) result = makePool(f.width, f.height, subtype, &_videoPools[index]);
    }
    if (result) {
      os_log_error(gLog, "camera init failed sensor=%u format=%u result=%d", _sensor, index, (int)result);
      return nil;
    }
  }
  _formats = [formats copy];
  if (sensor && makePool(width, height, _pix ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange : kCVPixelFormatType_32BGRA,
                         &_sourcePool)) return nil;
  return self;
}

- (void)dealloc
{
  if (_latest) CVPixelBufferRelease(_latest);
  if (_rendered) CVPixelBufferRelease(_rendered);
  if (_sourcePool) CVPixelBufferPoolRelease(_sourcePool);
  for (unsigned i = 0; i < kPianoOutputFormatCount; ++i) {
    if (_bgraPools[i]) CVPixelBufferPoolRelease(_bgraPools[i]);
    if (_videoPools[i]) CVPixelBufferPoolRelease(_videoPools[i]);
  }
}

- (NSArray<CMIOExtensionStreamFormat *> *)formats { return _formats; }

- (NSSet<CMIOExtensionProperty> *)availableProperties
{
  NSMutableSet *properties = [NSMutableSet setWithObjects:CMIOExtensionPropertyStreamActiveFormatIndex,
                                                          CMIOExtensionPropertyStreamFrameDuration,
                                                          CMIOExtensionPropertyStreamMaxFrameDuration, nil];
  // The real sensors report their facing so AVFoundation labels the device (AVCaptureDevice.position)
  // and keys selfie mirroring / FaceTime dual capture on it; the pattern sensor stays unspecified.
  if ((self->_sensor == kPianoCameraFront || self->_sensor == kPianoCameraRear) &&
      &CMIOExtensionPropertyStreamPosition != NULL && CMIOExtensionPropertyStreamPosition != nil)
    [properties addObject:CMIOExtensionPropertyStreamPosition];
  return properties;
}

- (CMIOExtensionStreamProperties *)streamPropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties error:(NSError **)outError
{
  CMIOExtensionStreamProperties *p = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
  dispatch_sync(_outputQueue, ^{
    if ([properties containsObject:CMIOExtensionPropertyStreamActiveFormatIndex]) p.activeFormatIndex = @(self->_activeFormat);
    if ([properties containsObject:CMIOExtensionPropertyStreamFrameDuration]) p.frameDuration = timeDictionary(self->_duration);
    if ([properties containsObject:CMIOExtensionPropertyStreamMaxFrameDuration]) p.maxFrameDuration = timeDictionary(self->_maxDuration);
    // AVCaptureDevicePosition convention (Unspecified=0, Front=1, Back=2) as a plain NSNumber:
    // CMIOExtensionStreamProperties has no typed position accessor, so use the generic setter.
    if ((self->_sensor == kPianoCameraFront || self->_sensor == kPianoCameraRear) &&
        &CMIOExtensionPropertyStreamPosition != NULL && CMIOExtensionPropertyStreamPosition != nil &&
        [properties containsObject:CMIOExtensionPropertyStreamPosition])
      [p setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@(self->_sensor == kPianoCameraFront ? 1 : 2)]
              forProperty:CMIOExtensionPropertyStreamPosition];
    os_log(gLog, "camera format query sensor=%u index=%lu duration=%lld/%d max=%lld/%d", self->_sensor,
           (unsigned long)self->_activeFormat, self->_duration.value, self->_duration.timescale,
           self->_maxDuration.value, self->_maxDuration.timescale);
  });
  return p;
}

- (void)retimeOutput
{
  if (_timer) {
    uint64_t interval = (uint64_t)llround(CMTimeGetSeconds(_duration) * NSEC_PER_SEC);
    dispatch_source_set_timer(_timer, DISPATCH_TIME_NOW, interval, NSEC_PER_MSEC);
  }
}

- (void)discardRenderedFrame
{
  if (_rendered) CVPixelBufferRelease(_rendered);
  _rendered = NULL;
}

- (void)flushOutputPoolsAtIndex:(NSUInteger)index
{
  if (_bgraPools[index]) CVPixelBufferPoolFlush(_bgraPools[index], kCVPixelBufferPoolFlushExcessBuffers);
  if (_videoPools[index]) CVPixelBufferPoolFlush(_videoPools[index], kCVPixelBufferPoolFlushExcessBuffers);
}

- (BOOL)setStreamProperties:(CMIOExtensionStreamProperties *)properties error:(NSError **)outError
{
  NSNumber *index = properties.activeFormatIndex;
  NSDictionary *requested = properties.frameDuration, *requestedMax = properties.maxFrameDuration;
  __block BOOL accepted = NO;
  dispatch_sync(_outputQueue, ^{
    NSUInteger next = self->_activeFormat;
    if (index) {
      for (next = 0; next < self->_formats.count; ++next)
        if ([index isEqualToNumber:@(next)]) break;
      if (next == self->_formats.count) return;
    }
    CMTime duration = requested ? CMTimeMakeFromDictionary((__bridge CFDictionaryRef)requested) : self->_duration;
    CMTime maximum = requestedMax ? CMTimeMakeFromDictionary((__bridge CFDictionaryRef)requestedMax) : self->_maxDuration;
    // A format-only transition chooses a valid duration before notifying the client.
    const unsigned mode = self->_modes[next];
    if (!requested && !validDuration(mode, duration)) duration = CMTimeMake(1, kPianoNativeFps);
    if (!requestedMax && !validDuration(mode, maximum)) maximum = CMTimeMake(1, kPianoNativeFps);
    if (!validDuration(mode, duration) || !validDuration(mode, maximum)) return;
    if (CMTimeCompare(duration, maximum) > 0) {
      // AVCapture clients may set min/max separately, in either order.
      if (requested && !requestedMax) maximum = duration;
      else if (requestedMax && !requested) duration = maximum;
      else return;
    }
    const BOOL formatChanged = next != self->_activeFormat;
    const BOOL outputChanged = formatChanged || CMTimeCompare(duration, self->_duration) != 0;
    const BOOL maximumChanged = CMTimeCompare(maximum, self->_maxDuration) != 0;
    if (formatChanged) {
      [self discardRenderedFrame];
      // Reclaim idle surfaces as soon as we leave their format. Client-held buffers stay valid.
      [self flushOutputPoolsAtIndex:self->_activeFormat];
    }
    self->_activeFormat = next;
    self->_duration = duration;
    self->_maxDuration = maximum;
    // Publish the configuration on the same queue that sends samples. Even an
    // already pending timer tick must see the notification sent first.
    if (outputChanged || maximumChanged) {
      [self->_stream notifyPropertiesChanged:@{
        CMIOExtensionPropertyStreamActiveFormatIndex: [CMIOExtensionPropertyState propertyStateWithValue:@(next)],
        CMIOExtensionPropertyStreamFrameDuration: [CMIOExtensionPropertyState propertyStateWithValue:timeDictionary(duration)],
        CMIOExtensionPropertyStreamMaxFrameDuration: [CMIOExtensionPropertyState propertyStateWithValue:timeDictionary(maximum)],
      }];
    }
    if (outputChanged) {
      self->_configurationChanged = YES;
      [self retimeOutput];
    }
    accepted = YES;
    os_log(gLog, "camera format set sensor=%u index=%lu duration=%lld/%d max=%lld/%d running=%u", self->_sensor,
           (unsigned long)next, duration.value, duration.timescale, maximum.value, maximum.timescale,
           atomic_load(&self->_running));
  });
  if (!accepted) {
    os_log_error(gLog, "camera format rejected sensor=%u index=%{public}@ duration=%{public}@ max=%{public}@",
                 _sensor, index, requested, requestedMax);
    if (outError) *outError = [NSError errorWithDomain:NSPOSIXErrorDomain code:EINVAL
                     userInfo:@{NSLocalizedDescriptionKey:
                       @"Expected native BGRA at 15 fps or VGA, 720p, or 1080p 420v at 15–30 fps."}];
  }
  return accepted;
}

- (BOOL)authorizedToStartStreamForClient:(CMIOExtensionClient *)client { return YES; }

// Eight moving bars, a sweeping line and 24 clipped counter squares.
- (BOOL)fill:(CVPixelBufferRef)pb
{
  uint8_t *base = CVPixelBufferGetBaseAddress(pb);
  const size_t stride = CVPixelBufferGetBytesPerRow(pb);
  const int32_t width = (int32_t)CVPixelBufferGetWidth(pb), height = (int32_t)CVPixelBufferGetHeight(pb);
  if (!base || width <= 0 || height <= 0 || !pianoOutputRowsValid(stride, (uint64_t)width * 4, height)) return NO;
  static const uint8_t bars[8][3] = {{255, 255, 255}, {0, 255, 255}, {255, 255, 0}, {0, 255, 0},
                                     {255, 0, 255}, {0, 0, 255},   {255, 0, 0},   {16, 16, 16}};
  const uint32_t shift = (uint32_t)(_frame * 8 % width), sweep = (uint32_t)(_frame * 6 % height);
  for (int32_t y = 0; y < height; ++y) {
    uint8_t *row = base + (size_t)y * stride;
    for (int32_t x = 0; x < width; ++x) {
      const uint8_t *c = bars[((x + shift) % width) * 8 / width];
      uint8_t *px = row + (size_t)x * 4;
      const int line = (uint32_t)y >= sweep && (uint32_t)y < sweep + 4;
      px[0] = line ? 255 : c[0]; px[1] = line ? 255 : c[1]; px[2] = line ? 255 : c[2]; px[3] = 255;
    }
  }
  const int32_t cell = MAX(1, MIN(48, (width - 32) / 24)), square = MIN(32, cell);
  for (int bit = 0; bit < 24; ++bit) {
    const uint8_t v = (_frame >> (23 - bit)) & 1 ? 255 : 0;
    for (int32_t y = 16; y < MIN(48, height); ++y)
      for (int32_t x = 16 + bit * cell; x < MIN(16 + bit * cell + square, width); ++x) {
        uint8_t *px = base + (size_t)y * stride + (size_t)x * 4;
        px[0] = px[1] = px[2] = v;
      }
  }
  return YES;
}

static IOReturn liveCall(io_connect_t connection, uint32_t op, const void *in, size_t inSize, void *out, size_t size)
{
  size_t actual = size;
  IOReturn result = IOConnectCallStructMethod(connection, op, in, inSize, out, &actual);
  return !result && actual != size ? kIOReturnBadArgument : result;
}

static BOOL ioResult(IOReturn status, NSError **outError)
{
  if (status && outError) *outError = [NSError errorWithDomain:NSMachErrorDomain code:status userInfo:nil];
  return status == kIOReturnSuccess;
}

// The one place a sample leaves the extension (the host tests observe the flags here).
- (void)deliverSample:(CMSampleBufferRef)sample discontinuity:(CMIOExtensionStreamDiscontinuityFlags)flags hostTime:(uint64_t)ns
{
  [_stream sendSampleBuffer:sample discontinuity:flags hostTimeInNanoseconds:ns];
}

static void attachColorMatrix(CVPixelBufferRef pb, BOOL bt601);
static void attachColor(CVPixelBufferRef pb) { attachColorMatrix(pb, NO); }
static void attachColorMatrix(CVPixelBufferRef pb, BOOL bt601)
{
  CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2,
                        kCVAttachmentMode_ShouldPropagate);
  CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_sRGB,
                        kCVAttachmentMode_ShouldPropagate);
  if (CVPixelBufferIsPlanar(pb)) {
    CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey,
                          bt601 ? kCVImageBufferYCbCrMatrix_ITU_R_601_4 : kCVImageBufferYCbCrMatrix_ITU_R_709_2,
                          kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(pb, kCVImageBufferChromaLocationTopFieldKey, kCVImageBufferChromaLocation_Center,
                          kCVAttachmentMode_ShouldPropagate);
  }
}

- (void)publish:(CVPixelBufferRef)pb ticks:(uint64_t)ticks sequence:(uint64_t)sequence drops:(uint64_t)drops
{
  if (ticks <= _lastPresentationTicks) { ++_dropped; return; }
  if (!CMVideoFormatDescriptionMatchesImageBuffer(_formats[_activeFormat].formatDescription, pb)) {
    ++_dropped;
    os_log_error(gLog, "camera output mismatch sensor=%u index=%lu actual=%zux%zu subtype=%#x", _sensor,
                 (unsigned long)_activeFormat, CVPixelBufferGetWidth(pb), CVPixelBufferGetHeight(pb),
                 CVPixelBufferGetPixelFormatType(pb));
    return;
  }
  CMTime pts = CMClockMakeHostTimeFromSystemUnits(ticks);
  CMTime ns = CMTimeConvertScale(pts, NSEC_PER_SEC, kCMTimeRoundingMethod_RoundHalfAwayFromZero);
  if (!CMTIME_IS_NUMERIC(ns) || ns.value <= 0 || (uint64_t)ns.value <= _lastPresentationNs) { ++_dropped; return; }
  CMSampleTimingInfo timing = {_duration, pts, kCMTimeInvalid};
  CMSampleBufferRef sample = NULL;
  CMVideoFormatDescriptionRef description = NULL;
  OSStatus error = CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, pb, &description);
  if (!error) {
    error = CMSampleBufferCreateReadyWithImageBuffer(kCFAllocatorDefault, pb, description, &timing, &sample);
    CFRelease(description);
  }
  if (error) { ++_dropped; return; }
  const uint64_t interval = (uint64_t)llround(CMTimeGetSeconds(_duration) * NSEC_PER_SEC);
  // Kernel source drops no longer flag a discontinuity (the latest frame is repeated instead): only a format/duration change or a
  // stall does (pianoOutputDiscontinuity), so a movie recording keeps one continuous timeline.
  const BOOL gap = pianoOutputDiscontinuity(_configurationChanged, _lastPresentationNs, (uint64_t)ns.value, interval);
  if (!_frame) _firstDropCount = drops;
  if (gap) {
    ++_discontinuities;
    os_log(gLog, "camera discontinuity sensor=%u seq=%llu delta_ns=%llu source_drops=%llu format_change=%u",
           _sensor, sequence, _lastPresentationNs ? (uint64_t)ns.value - _lastPresentationNs : 0, drops - _firstDropCount,
           _configurationChanged);
  }
  _lastPresentationTicks = ticks;
  _lastPresentationNs = ns.value;
  _lastDropCount = drops;
  _configurationChanged = NO;
  const BOOL repeated = _sensor && sequence == _lastPublishedSequence;
  _lastPublishedSequence = sequence;
  if (repeated) ++_repeated;
  [self deliverSample:sample
        discontinuity:gap ? CMIOExtensionStreamDiscontinuityFlagSampleDropped : CMIOExtensionStreamDiscontinuityFlagNone
             hostTime:(uint64_t)ns.value];
  CFRelease(sample);
  if (++_frame == 1)
    os_log(gLog, "camera first sample sensor=%u index=%lu seq=%llu pts_ns=%lld pool=%u", _sensor,
           (unsigned long)_activeFormat, sequence, ns.value, (unsigned)kPianoDeliveryBuffers);
  if (_frame % 30 == 0)
    os_log(gLog, "camera output sensor=%u index=%lu sent=%llu sources=%llu repeated=%llu dropped=%llu stale_ticks=%llu "
           "source_drops=%llu discontinuities=%llu duration=%lld/%d",
           _sensor, (unsigned long)_activeFormat, _frame, _sourceFrames, _repeated, _dropped, _staleTicks,
           _lastDropCount - _firstDropCount, _discontinuities, _duration.value, _duration.timescale);
}

static CVPixelBufferRef borrowPixel(CVPixelBufferPoolRef pool, unsigned threshold)
{
  CVPixelBufferRef pb = NULL;
  NSDictionary *limits = @{(__bridge NSString *)kCVPixelBufferPoolAllocationThresholdKey: @(threshold)};
  CVPixelBufferPoolCreatePixelBufferWithAuxAttributes(kCFAllocatorDefault, pool, (__bridge CFDictionaryRef)limits, &pb);
  return pb;
}

// At the sensor's own rate the pixel path publishes each frame as it arrives (acceptSource), so the client's cadence is the
// sensor's and not a free-running timer's beat against it. The timer then only repeats the last frame when the source is late.
- (BOOL)sourceDriven { return _pix && _sensor && CMTimeCompare(_duration, CMTimeMake(1, kPianoPixFps - 1)) < 0; }

- (void)tick
{
  const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  if ([self sourceDriven] && _lastPresentationNs && _latestSequence == _lastPublishedSequence) {
    const uint64_t interval = (uint64_t)llround(CMTimeGetSeconds(_duration) * NSEC_PER_SEC);
    if (now < _lastPresentationNs + interval + interval / 2) return;
  }
  [self tickAtSourceTime:now];
}

// The hardware's NV12 frame: published as it is in its own size, resized (centre crop to the format's aspect) for the others.
- (CVPixelBufferRef)createPixRenderedPixel CF_RETURNS_RETAINED
{
  const PianoOutputFormat f = pianoOutputFormat((uint32_t)_nativeWidth, (uint32_t)_nativeHeight, _modes[_activeFormat]);
  if (f.width == (uint32_t)_nativeWidth && f.height == (uint32_t)_nativeHeight) return CVPixelBufferRetain(_latest);
  CVPixelBufferRef output = borrowPixel(_videoPools[_activeFormat], kPianoDeliveryBuffers);
  if (!output) return NULL;
  BOOL complete = NO;
  if (!CVPixelBufferLockBaseAddress(_latest, kCVPixelBufferLock_ReadOnly)) {
    if (!CVPixelBufferLockBaseAddress(output, 0)) {
      complete = pianoNv12Scale(CVPixelBufferGetBaseAddressOfPlane(_latest, 0), CVPixelBufferGetBytesPerRowOfPlane(_latest, 0),
          CVPixelBufferGetBaseAddressOfPlane(_latest, 1), CVPixelBufferGetBytesPerRowOfPlane(_latest, 1),
          (uint32_t)_nativeWidth, (uint32_t)_nativeHeight,
          CVPixelBufferGetBaseAddressOfPlane(output, 0), CVPixelBufferGetBytesPerRowOfPlane(output, 0),
          CVPixelBufferGetBaseAddressOfPlane(output, 1), CVPixelBufferGetBytesPerRowOfPlane(output, 1), f.width, f.height);
      CVPixelBufferUnlockBaseAddress(output, 0);
    }
    CVPixelBufferUnlockBaseAddress(_latest, kCVPixelBufferLock_ReadOnly);
  }
  if (complete) {
    attachColorMatrix(output, YES);
    return output;
  }
  CVPixelBufferRelease(output);
  return NULL;
}

- (CVPixelBufferRef)createRenderedPixel CF_RETURNS_RETAINED
{
  if (_pix) return [self createPixRenderedPixel];
  const BOOL planar = _videoPools[_activeFormat] != NULL;
  CVPixelBufferRef bgra = borrowPixel(_bgraPools[_activeFormat], planar ? 1 : kPianoDeliveryBuffers);
  if (!bgra) return NULL;
  BOOL complete = NO;
  CVPixelBufferRef output = bgra;
  if (!CVPixelBufferLockBaseAddress(bgra, 0)) {
    if (!_sensor) complete = [self fill:bgra];
    else if (!CVPixelBufferLockBaseAddress(_latest, kCVPixelBufferLock_ReadOnly)) {
      complete = pianoOutputScaleBGRA(CVPixelBufferGetBaseAddress(_latest), _nativeWidth, _nativeHeight,
          CVPixelBufferGetBytesPerRow(_latest), CVPixelBufferGetBaseAddress(bgra),
          (uint32_t)CVPixelBufferGetWidth(bgra), (uint32_t)CVPixelBufferGetHeight(bgra), CVPixelBufferGetBytesPerRow(bgra));
      CVPixelBufferUnlockBaseAddress(_latest, kCVPixelBufferLock_ReadOnly);
    }
    if (complete && planar) {
      output = borrowPixel(_videoPools[_activeFormat], kPianoDeliveryBuffers);
      complete = output && !CVPixelBufferLockBaseAddress(output, 0);
      if (complete) {
        complete = pianoOutputBGRAto420vParallel(CVPixelBufferGetBaseAddress(bgra),
            (uint32_t)CVPixelBufferGetWidth(bgra), (uint32_t)CVPixelBufferGetHeight(bgra), CVPixelBufferGetBytesPerRow(bgra),
            CVPixelBufferGetBaseAddressOfPlane(output, 0), CVPixelBufferGetBytesPerRowOfPlane(output, 0),
            CVPixelBufferGetBaseAddressOfPlane(output, 1), CVPixelBufferGetBytesPerRowOfPlane(output, 1));
        CVPixelBufferUnlockBaseAddress(output, 0);
      }
    }
    CVPixelBufferUnlockBaseAddress(bgra, 0);
  }
  if (output != bgra) CVPixelBufferRelease(bgra);
  if (complete) {
    attachColor(output);
    return output;
  }
  if (output) CVPixelBufferRelease(output);
  return NULL;
}

- (void)tickAtSourceTime:(uint64_t)now
{
  if (!atomic_load(&_running)) return;
  const BOOL realCamera = _sensor != 0;
  if (realCamera && (!_latest || !pianoOutputSourceFresh(now, _latestSourceNs))) {
    ++_staleTicks;
    if (_latest && !_stalled) {
      os_log_error(gLog, "camera source stalled sensor=%u seq=%llu age_ns=%llu repeated=%llu", _sensor,
                   _latestSequence, now >= _latestSourceNs ? now - _latestSourceNs : 0, _repeated);
      _stalled = YES;
      _configurationChanged = YES;
    }
    return;
  }
  // A real camera can publish the same immutable image with a fresh sample timestamp.
  // The moving test pattern renders anew on every tick.
  CVPixelBufferRef pb = _rendered;
  if (!pb) {
    pb = [self createRenderedPixel];
    if (!pb) { ++_dropped; return; }
    if (realCamera) _rendered = pb;
  }
  if (atomic_load(&_running)) {
    if (_videoPools[_activeFormat] && !_frame)
      os_log(gLog, "camera cpu420v-v1 sensor=%u size=%zux%zu Y=%zu UV=%zu complete-before-send", _sensor,
             CVPixelBufferGetWidth(pb), CVPixelBufferGetHeight(pb),
             CVPixelBufferGetBytesPerRowOfPlane(pb, 0), CVPixelBufferGetBytesPerRowOfPlane(pb, 1));
    [self publish:pb ticks:mach_absolute_time() sequence:realCamera ? _latestSequence : _frame + 1
            drops:_latestDrops + atomic_load(&_captureDropped)];
  }
  if (!realCamera) CVPixelBufferRelease(pb);
}

static BOOL validLiveFrame(const PianoCameraLiveFrame *frame, uint32_t sensor, uint64_t mapSize, uint64_t lastSequence)
{
  if (!frame || (sensor != kPianoCameraRear && sensor != kPianoCameraFront)) return NO;
  const BOOL rear = sensor == kPianoCameraRear;
  const uint32_t rawWidth = rear ? kPianoRearWidth : kPianoFrontWidth;
  const uint32_t rawHeight = rear ? kPianoRearHeight : kPianoFrontHeight;
  const uint32_t stride = rear ? kPianoRearStride : kPianoFrontStride;
  return frame->version == kPianoCameraLiveVersion && frame->sensor == sensor && frame->slot < kPianoCameraSlots &&
      frame->width == rawWidth && frame->height == rawHeight && frame->stride == stride &&
      frame->bayer == (rear ? kPianoCameraGRBG : kPianoCameraBGGR) && frame->black == kPianoLiveBlack &&
      frame->bytes == stride * rawHeight && frame->bytes <= kPianoCameraSlotBytes && frame->sofTicks &&
      frame->sequence > lastSequence && (uint64_t)frame->slot * kPianoCameraSlotBytes + frame->bytes <= mapSize;
}

static BOOL validPixFrame(const PianoCameraLiveFrame *frame, uint32_t sensor, uint64_t mapSize, uint64_t lastSequence)
{
  return frame && (sensor == kPianoCameraRear || sensor == kPianoCameraFront) && frame->version == kPianoCameraLiveVersion &&
      frame->sensor == sensor && frame->slot < kPianoCameraSlots && frame->bayer == kPianoCameraNV12 &&
      frame->width == kPianoPixWidth && frame->height == kPianoPixHeight &&
      pianoNv12FrameValid(frame->width, frame->height, frame->stride, frame->bytes) && frame->bytes <= kPianoCameraSlotBytes &&
      frame->sofTicks && frame->sequence > lastSequence && (uint64_t)frame->slot * kPianoCameraSlotBytes + frame->bytes <= mapSize;
}

// The pixel path's whole per-frame work: both planes of the leased ring slot into an IOSurface-backed buffer.
- (BOOL)copyNv12:(const PianoCameraLiveFrame *)frame pixel:(CVPixelBufferRef)pb
{
  if (!_raw || !validPixFrame(frame, _sensor, _rawSize, _lastReadSequence) || !pb ||
      CVPixelBufferGetPixelFormatType(pb) != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange ||
      CVPixelBufferGetWidth(pb) != frame->width || CVPixelBufferGetHeight(pb) != frame->height) return NO;
  const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  const uint8_t *y = (const uint8_t *)(uintptr_t)_raw + (uint64_t)frame->slot * kPianoCameraSlotBytes;
  const uint8_t *uv = y + (size_t)frame->stride * frame->height;
  if (CVPixelBufferLockBaseAddress(pb, 0)) return NO;
  pianoCopyRows(y, frame->stride, CVPixelBufferGetBaseAddressOfPlane(pb, 0), CVPixelBufferGetBytesPerRowOfPlane(pb, 0),
                frame->width, frame->height);
  pianoCopyRows(uv, frame->stride, CVPixelBufferGetBaseAddressOfPlane(pb, 1), CVPixelBufferGetBytesPerRowOfPlane(pb, 1),
                frame->width, frame->height / 2);
  CVPixelBufferUnlockBaseAddress(pb, 0);
  attachColorMatrix(pb, YES);
  const uint64_t elapsed = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
  _ispTotal += elapsed;
  _ispMax = MAX(_ispMax, elapsed);
  ++_converted;
  return YES;
}

- (BOOL)convert:(const PianoCameraLiveFrame *)frame pixel:(CVPixelBufferRef)pb
{
  if (!_raw || !validLiveFrame(frame, _sensor, _rawSize, _lastReadSequence) || !pb ||
      CVPixelBufferGetPixelFormatType(pb) != kCVPixelFormatType_32BGRA ||
      CVPixelBufferGetWidth(pb) != (size_t)_nativeWidth || CVPixelBufferGetHeight(pb) != (size_t)_nativeHeight) return NO;
  const BOOL rear = _sensor == kPianoCameraRear;
  const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  const uint8_t *raw = (const uint8_t *)(uintptr_t)_raw + (uint64_t)frame->slot * kPianoCameraSlotBytes;
  if (CVPixelBufferLockBaseAddress(pb, 0)) return NO;
  // The rear sensor is mounted upside down. Leave selfie mirroring to clients.
  const BOOL complete = pianoLiveRenderParallel(raw, frame->bytes, frame->width, frame->height, frame->stride, frame->bayer,
      rear, rear ? &pianoLiveRear : &pianoLiveFront, &_ispColor, pianoIspAnalogGain(frame->gain, frame->gainUnit),
      _ispRows, pianoLiveParallelScratchCount(_nativeWidth),
      CVPixelBufferGetBaseAddress(pb), CVPixelBufferGetBytesPerRow(pb));
  CVPixelBufferUnlockBaseAddress(pb, 0);
  if (!complete) return NO;
  const uint64_t elapsed = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
  _ispTotal += elapsed;
  _ispMax = MAX(_ispMax, elapsed);
  ++_converted;
  return YES;
}

// Called only with a fully converted, immutable source after its RAW lease has been returned.
- (void)acceptSource:(CVPixelBufferRef)pb sequence:(uint64_t)sequence drops:(uint64_t)drops sourceNs:(uint64_t)sourceNs
{
  // Backpressure bounds this handoff to one frame instead of accumulating an async queue of sources.
  dispatch_sync(_outputQueue, ^{
    if (!atomic_load(&self->_running)) return;
    [self discardRenderedFrame];
    if (self->_latest) CVPixelBufferRelease(self->_latest);
    self->_latest = CVPixelBufferRetain(pb);
    self->_latestSequence = sequence;
    self->_latestDrops = drops;
    self->_latestSourceNs = sourceNs;
    ++self->_sourceFrames;
    if (self->_stalled) os_log(gLog, "camera source resumed sensor=%u seq=%llu", self->_sensor, sequence);
    self->_stalled = NO;
    if ([self sourceDriven]) [self tickAtSourceTime:sourceNs];
  });
}

- (void)readLive
{
  const uint64_t generation = _generation;
  IOReturn failure = kIOReturnSuccess;
  uint64_t deadline = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + 8 * NSEC_PER_SEC;
  while (atomic_load(&_running)) {
    @autoreleasepool {
      PianoCameraLiveFrame frame = {0};
      IOReturn result = liveCall(_connection, kPianoCameraLiveWait, NULL, 0, &frame, sizeof frame);
      if (result == kIOReturnTimeout && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < deadline) continue;
      if (result) {
        failure = result;
        if (atomic_load(&_running)) os_log_error(gLog, "camera RAW wait failed sensor=%u result=%#x", _sensor, result);
        break;
      }
      deadline = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + NSEC_PER_SEC;
      // A published NV12 source is the delivered buffer itself: the pool then holds what clients hold.
      CVPixelBufferRef pb = atomic_load(&_running) ? borrowPixel(_sourcePool, _pix ? kPianoDeliveryBuffers : 3) : NULL;
      const BOOL valid = pb && (_pix ? [self copyNv12:&frame pixel:pb] : [self convert:&frame pixel:pb]);
      if (!valid && (frame.bayer == kPianoCameraNV12) != _pix && !_modeLogged) {
        _modeLogged = YES;
        os_log_error(gLog, "camera frame kind mismatch sensor=%u pix=%u frame=%u: restarting the provider", _sensor, _pix, frame.bayer);
        gModeChanged();
      }
      PianoCameraLiveReleaseArgs release = {kPianoCameraLiveVersion, frame.slot, frame.sequence};
      result = liveCall(_connection, kPianoCameraLiveRelease, &release, sizeof release, NULL, 0);
      if (valid && !result && atomic_load(&_running)) {
        _lastReadSequence = frame.sequence;
        // Detect stalls from the arrival of the last complete image so sensor readout and ISP latency do not break the timeline.
        [self acceptSource:pb sequence:frame.sequence drops:frame.drops sourceNs:clock_gettime_nsec_np(CLOCK_UPTIME_RAW)];
      } else atomic_fetch_add(&_captureDropped, 1);
      if (pb) CVPixelBufferRelease(pb);
      if (result) {
        os_log_error(gLog, "camera RAW lease release failed sensor=%u result=%#x", _sensor, result);
        failure = result;
        break;
      }
    }
  }
  if (failure && atomic_exchange(&_running, false)) {
    // Teardown waits for this reader to return. A CMIO stop or restart may drain
    // it before this block runs, so only close the failing generation.
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
      @synchronized (self->_lifecycleLock) {
        if (self->_generation == generation) [self stopCurrentStreamAndReturnError:NULL];
      }
    });
  }
}

- (BOOL)openLiveAndReturnError:(NSError **)outError
{
  if (_sensor) {
    if (!_pix) _ispRows = malloc(pianoLiveParallelScratchCount(_nativeWidth) * sizeof(*_ispRows));
    const BOOL ready = _pix || _ispRows;
    const char *step = ready ? "service-open" : "isp-rows";
    IOReturn result = ready ? kIOReturnNotFound : kIOReturnNoMemory;
    if (ready) {
      if (!_pix) pianoLiveColorInit(&_ispColor, _sensor == kPianoCameraRear ? &pianoLiveRear : &pianoLiveFront);
      io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoCamera"));
      if (service) {
        result = IOServiceOpen(service, mach_task_self(), 0, &_connection);
        IOObjectRelease(service);
      }
      os_log(gLog, "camera role open sensor=%u result=%#x", _sensor, result);
    }
    if (!result) {
      // What this boot's kext delivers now (it leaves the pixel path for RAW after a failed start): the formats published at
      // launch must be for that mode. A kext without the selector is the RAW one.
      PianoCameraLiveMode mode = {0};
      const IOReturn asked = liveCall(_connection, kPianoCameraLiveMode, NULL, 0, &mode, sizeof mode);
      const BOOL kextPix = !asked && mode.version == kPianoCameraLiveVersion && mode.pix == 1;
      os_log(gLog, "camera mode sensor=%u provider_pix=%u kext_pix=%u result=%#x %ux%u stride=%u fps=%u", _sensor, _pix, kextPix, asked,
             mode.width, mode.height, mode.stride, mode.fps);
      if (kextPix != _pix || (kextPix && (mode.width != kPianoPixWidth || mode.height != kPianoPixHeight))) {
        step = "mode";
        result = kIOReturnNotReady;
        os_log_error(gLog, "camera mode changed sensor=%u: restarting the provider to publish the other formats", _sensor);
        gModeChanged();
      }
    }
    if (!result) {
      step = "abi2-start";
      PianoCameraLiveStartArgs req = {kPianoCameraLiveVersion, _sensor};
      result = liveCall(_connection, kPianoCameraLiveStart, &req, sizeof req, NULL, 0);
      os_log(gLog, "camera ABI2 start sensor=%u result=%#x", _sensor, result);
    }
    const BOOL started = !result;
    if (!result) {
      step = "ring-map";
      result = IOConnectMapMemory64(_connection, kPianoCameraMemoryRing, mach_task_self(), &_raw, &_rawSize,
                                    kIOMapAnywhere | kIOMapReadOnly);
      os_log(gLog, "camera ring map sensor=%u bytes=%llu result=%#x", _sensor, _rawSize, result);
      if (!result && (!_raw || _rawSize != kPianoCameraSlots * (uint64_t)kPianoCameraSlotBytes)) {
        step = "ring-length";
        result = kIOReturnBadArgument;
      }
    }
    if (result) {
      os_log_error(gLog, "camera stream start failed sensor=%u step=%{public}s result=%#x", _sensor, step, result);
      if (started) {
        PianoCameraLiveStatus state = {0};
        [self stopLive:&state];
      }
      [self closeLive];
      return ioResult(result, outError);
    }
  }
  return YES;
}

- (BOOL)startStreamAndReturnError:(NSError **)outError
{
  @synchronized (_lifecycleLock) {
    if (atomic_load(&_running)) return YES;
    [self stopCurrentStreamAndReturnError:NULL];
    _lastReadSequence = _ispTotal = _ispMax = _converted = 0;
    atomic_store(&_captureDropped, 0);
    dispatch_sync(_outputQueue, ^{
      self->_frame = self->_dropped = self->_repeated = self->_sourceFrames = self->_staleTicks = self->_discontinuities = 0;
      self->_lastPublishedSequence = self->_lastPresentationTicks = self->_lastPresentationNs = self->_lastDropCount = 0;
      self->_firstDropCount = 0;
      self->_latestSequence = self->_latestDrops = self->_latestSourceNs = 0;
      self->_stalled = self->_configurationChanged = NO;
    });
    if (![self openLiveAndReturnError:outError]) return NO;
    ++_generation;
    atomic_store(&_running, true);
    dispatch_sync(_outputQueue, ^{
      self->_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, self->_outputQueue);
      self->_timerCancelled = dispatch_semaphore_create(0);
      dispatch_semaphore_t cancelled = self->_timerCancelled;
      dispatch_source_set_cancel_handler(self->_timer, ^{ dispatch_semaphore_signal(cancelled); });
      __weak PianoStreamSource *weakSelf = self;
      dispatch_source_set_event_handler(self->_timer, ^{ [weakSelf tick]; });
      [self retimeOutput];
      dispatch_resume(self->_timer);
      os_log(gLog, "camera stream start sensor=%u index=%lu duration=%lld/%d source_fps=%d", self->_sensor,
             (unsigned long)self->_activeFormat, self->_duration.value, self->_duration.timescale, kPianoNativeFps);
    });
    if (_sensor) dispatch_async(_captureQueue, ^{ [self readLive]; });
    return YES;
  }
}

- (IOReturn)stopLive:(PianoCameraLiveStatus *)state
{
  if (!_connection) return kIOReturnSuccess;
  IOReturn result = liveCall(_connection, kPianoCameraLiveStop, NULL, 0, state, sizeof *state);
  if (!result && (state->version != kPianoCameraLiveVersion || state->sensor != _sensor)) return kIOReturnBadArgument;
  return result;
}

- (void)closeLive
{
  if (_raw) IOConnectUnmapMemory64(_connection, kPianoCameraMemoryRing, mach_task_self(), _raw);
  if (_connection) IOServiceClose(_connection);
  _raw = _rawSize = _connection = 0;
  free(_ispRows);
  _ispRows = NULL;
}

- (BOOL)stopStreamAndReturnError:(NSError **)outError
{
  @synchronized (_lifecycleLock) {
    return [self stopCurrentStreamAndReturnError:outError];
  }
}

// Called under the lifecycle lock. The timer identifies a run even after the
// reader clears _running to prevent output on a terminal error.
- (BOOL)stopCurrentStreamAndReturnError:(NSError **)outError
{
  if (!_timer) return YES;
  atomic_store(&_running, false);
  dispatch_semaphore_t cancelled = _timerCancelled;
  dispatch_sync(_outputQueue, ^{
    dispatch_source_cancel(self->_timer);
    self->_timer = nil;
    self->_timerCancelled = nil;
  });
  dispatch_semaphore_wait(cancelled, DISPATCH_TIME_FOREVER);
  PianoCameraLiveStatus state = {0};
  IOReturn result = [self stopLive:&state];
  // A Wait reply may have already granted a lease. Let it return the lease
  // before unmapping the ring or freeing ISP scratch.
  dispatch_sync(_captureQueue, ^{});
  dispatch_sync(_outputQueue, ^{
    [self discardRenderedFrame];
    if (self->_latest) CVPixelBufferRelease(self->_latest);
    self->_latest = NULL;
    for (unsigned i = 0; i < self->_formatCount; ++i) [self flushOutputPoolsAtIndex:i];
    os_log(gLog, "camera output stop sensor=%u sent=%llu sources=%llu repeated=%llu dropped=%llu stale_ticks=%llu "
           "source_drops=%llu discontinuities=%llu",
           self->_sensor, self->_frame, self->_sourceFrames, self->_repeated, self->_dropped, self->_staleTicks,
           self->_lastDropCount - self->_firstDropCount, self->_discontinuities);
  });
  [self closeLive];
  if (_sourcePool) CVPixelBufferPoolFlush(_sourcePool, kCVPixelBufferPoolFlushExcessBuffers);
  os_log(gLog, "camera stream stop sensor=%u pix=%u result=%#x state=%u clean=%u guard=%u smmu=%#x capture_dropped=%llu kernel_drops=%llu converted=%llu isp_avg_ns=%llu isp_max_ns=%llu",
         _sensor, _pix, result, state.state, state.cleanOff, state.guardFault, state.smmuFault, (uint64_t)atomic_load(&_captureDropped),
         state.dropped, _converted, _converted ? _ispTotal / _converted : 0, _ispMax);
  if (!result && _sensor && (state.state != kPianoCameraStopped || !state.cleanOff || state.guardFault || state.smmuFault))
    result = kIOReturnIOError;
  return ioResult(result, outError);
}

@end

// ------------------------------------------------------------------------------------------------------------------ the device
@interface PianoDeviceSource : NSObject <CMIOExtensionDeviceSource>
@property(nonatomic, strong) CMIOExtensionDevice *device;
@property(nonatomic, strong) PianoStreamSource *streamSource;
- (instancetype)initWithName:(NSString *)name identifier:(NSString *)identifier sensor:(uint32_t)sensor
                        width:(int32_t)width height:(int32_t)height;
@end

@implementation PianoDeviceSource
- (instancetype)initWithName:(NSString *)name identifier:(NSString *)identifier sensor:(uint32_t)sensor
                        width:(int32_t)width height:(int32_t)height
{
  if (!(self = [super init])) return nil;
  NSUUID *deviceID = [[NSUUID alloc] initWithUUIDString:identifier];
  NSString *streamIdentifier = [identifier stringByReplacingOccurrencesOfString:@"50494E4F00" withString:@"50494E4F01"];
  NSUUID *streamID = [[NSUUID alloc] initWithUUIDString:streamIdentifier];
  _device = [CMIOExtensionDevice deviceWithLocalizedName:name deviceID:deviceID legacyDeviceID:identifier source:self];
  _streamSource = [[PianoStreamSource alloc] initWithWidth:width height:height sensor:sensor];
  if (!_streamSource) return nil;
  _streamSource.stream = [CMIOExtensionStream streamWithLocalizedName:name streamID:streamID
                                  direction:CMIOExtensionStreamDirectionSource clockType:CMIOExtensionStreamClockTypeHostTime
                                     source:_streamSource];
  NSError *error = nil;
  if (![_device addStream:_streamSource.stream error:&error]) {
    os_log_error(gLog, "camera addStream failed sensor=%u code=%ld", sensor, (long)error.code);
    return nil;
  }
  return self;
}

- (NSSet<CMIOExtensionProperty> *)availableProperties
{
  return [NSSet setWithObjects:CMIOExtensionPropertyDeviceTransportType, CMIOExtensionPropertyDeviceModel, nil];
}

- (CMIOExtensionDeviceProperties *)devicePropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties error:(NSError **)outError
{
  CMIOExtensionDeviceProperties *p = [CMIOExtensionDeviceProperties devicePropertiesWithDictionary:@{}];
  if ([properties containsObject:CMIOExtensionPropertyDeviceTransportType]) p.transportType = @((uint32_t)'bltn');   // built in (kIOAudioDeviceTransportTypeBuiltIn)
  if ([properties containsObject:CMIOExtensionPropertyDeviceModel]) p.model = @"Xiaomi Pad 8 Pro";
  return p;
}

- (BOOL)setDeviceProperties:(CMIOExtensionDeviceProperties *)deviceProperties error:(NSError **)outError { return YES; }
@end

// ---------------------------------------------------------------------------------------------------------------- the provider
@interface PianoProviderSource : NSObject <CMIOExtensionProviderSource>
@property(nonatomic, strong) CMIOExtensionProvider *provider;
@property(nonatomic, strong) NSArray<PianoDeviceSource *> *deviceSources;
@end

@implementation PianoProviderSource
static BOOL kextPixelPath(void)
{
  io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoCamera"));
  if (!service) return NO;
  CFTypeRef value = IORegistryEntryCreateCFProperty(service, CFSTR("piano-camera-pix"), kCFAllocatorDefault, 0);
  IOObjectRelease(service);
  int flag = 0;
  const BOOL enabled = value && CFGetTypeID(value) == CFNumberGetTypeID() &&
                       CFNumberGetValue((CFNumberRef)value, kCFNumberIntType, &flag) && flag == 1;
  if (value) CFRelease(value);
  return enabled;
}

static BOOL publishTestCamera(void)
{
  io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoCamera"));
  if (!service) return NO;
  CFTypeRef value = IORegistryEntryCreateCFProperty(service, CFSTR("piano-camera-pattern"), kCFAllocatorDefault, 0);
  IOObjectRelease(service);
  int flag = 0;
  const BOOL enabled = value && CFGetTypeID(value) == CFNumberGetTypeID() &&
                       CFNumberGetValue((CFNumberRef)value, kCFNumberIntType, &flag) && flag == 1;
  if (value) CFRelease(value);
  return enabled;
}

- (instancetype)initWithClientQueue:(dispatch_queue_t)queue
{
  if (!(self = [super init])) return nil;
  _provider = [CMIOExtensionProvider providerWithSource:self clientQueue:queue];
  gPix = kextPixelPath();
  os_log(gLog, "camera source mode pix=%u (%{public}s)", gPix,
         gPix ? "hardware ISP NV12 1920x1080 at 30 fps, 420f BT.601" : "RAW10 with the CPU ISP, about 15 fps");
  PianoDeviceSource *front = [[PianoDeviceSource alloc] initWithName:PIANO_FRONT_NAME identifier:PIANO_FRONT_ID
      sensor:kPianoCameraFront width:kPianoFrontWidth / 2 height:kPianoFrontHeight / 2];
  PianoDeviceSource *rear = [[PianoDeviceSource alloc] initWithName:PIANO_REAR_NAME identifier:PIANO_REAR_ID
      sensor:kPianoCameraRear width:kPianoRearWidth / 2 height:kPianoRearHeight / 2];
  if (!front || !rear) return nil;
  const BOOL testEnabled = publishTestCamera();
  NSMutableArray *sources = [NSMutableArray arrayWithObjects:front, rear, nil];
  if (testEnabled) {
    PianoDeviceSource *pattern = [[PianoDeviceSource alloc] initWithName:PIANO_PATTERN_NAME
                                       identifier:PIANO_PATTERN_ID sensor:0 width:1280 height:720];
    if (!pattern) return nil;
    [sources addObject:pattern];
  }
  _deviceSources = [sources copy];
  os_log(gLog, "camera device policy cmio-apps3-device-policy-v1 pattern=%u real=2", testEnabled);
  for (PianoDeviceSource *source in _deviceSources) {
    NSError *error = nil;
    if (![_provider addDevice:source.device error:&error]) {
      os_log_error(gLog, "camera addDevice failed code=%ld", (long)error.code);
      return nil;
    }
    os_log(gLog, "camera added %{public}@", source.device.localizedName);
  }
  return self;
}

- (BOOL)connectClient:(CMIOExtensionClient *)client error:(NSError **)outError
{
  os_log(gLog, "client %{public}@ connected", client.clientID);
  return YES;
}

// CMIO removes the client's stream subscriptions and stops the last subscriber's
// source before this callback. A disconnect can also leave other subscribers.
- (void)disconnectClient:(CMIOExtensionClient *)client { os_log(gLog, "client %{public}@ gone", client.clientID); }

- (NSSet<CMIOExtensionProperty> *)availableProperties
{
  return [NSSet setWithObjects:CMIOExtensionPropertyProviderManufacturer, CMIOExtensionPropertyProviderName, nil];
}

- (CMIOExtensionProviderProperties *)providerPropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties error:(NSError **)outError
{
  CMIOExtensionProviderProperties *p = [CMIOExtensionProviderProperties providerPropertiesWithDictionary:@{}];
  if ([properties containsObject:CMIOExtensionPropertyProviderManufacturer]) p.manufacturer = @"UniXNU-piano";
  if ([properties containsObject:CMIOExtensionPropertyProviderName]) p.name = @"PianoCamera";
  return p;
}

- (BOOL)setProviderProperties:(CMIOExtensionProviderProperties *)providerProperties error:(NSError **)outError { return YES; }
@end

int main(void)
{
  @autoreleasepool {
    gLog = os_log_create("com.unixnu.PianoCamera", "extension");
    os_log(gLog, "PianoCamera extension starting: sensor=%d fps compat=15..30 fps", kPianoNativeFps);
    dispatch_queue_t control = dispatch_queue_create("com.unixnu.PianoCamera.client", DISPATCH_QUEUE_SERIAL);
    __attribute__((objc_precise_lifetime)) PianoProviderSource *source = [[PianoProviderSource alloc] initWithClientQueue:control];
    if (!source) return 1;
    [CMIOExtensionProvider startServiceWithProvider:source.provider];
    CFRunLoopRun();
  }
  return 0;
}
