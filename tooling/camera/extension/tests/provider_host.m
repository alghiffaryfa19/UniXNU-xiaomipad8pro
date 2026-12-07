// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Leo Zhang.
// Exercise the actual CMIO provider without opening camera hardware.
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>

#ifdef PIANO_CAMERA_HOST_HEAP
// The CI host may deny IOSurface's IOKit service. Exercise the same provider and CoreVideo operations with local buffers.
static CVReturn heapPoolCreate(CFAllocatorRef a, CFDictionaryRef options, CFDictionaryRef attributes, CVPixelBufferPoolRef *pool)
{
  NSMutableDictionary *local = [(__bridge NSDictionary *)attributes mutableCopy];
  [local removeObjectForKey:(id)kCVPixelBufferIOSurfacePropertiesKey];
  [local removeObjectForKey:(id)kCVPixelBufferMetalCompatibilityKey];
  return CVPixelBufferPoolCreate(a, options, (__bridge CFDictionaryRef)local, pool);
}
#define CVPixelBufferPoolCreate heapPoolCreate
#endif
#import <IOKit/IOKitLib.h>
#include "../../../../package/PianoCamera/PianoCameraABI.h"
#include <assert.h>
#include <stdatomic.h>

// Substitute the IOKit boundary. Provider start, conversion, lease release,
// cancellation and close all run through their production entry points.
typedef enum { noFault, waitFault, releaseFault } LiveFault;
static struct {
  dispatch_semaphore_t waiting, wake, stopping, finishStop, releasing, finishRelease;
  dispatch_semaphore_t firstWait, allowFirst, closed;
  PianoCameraLiveFrame frame;
  uint8_t *ring;
  io_connect_t owner;
  unsigned opens, closes, maps, unmaps, waits, releases, stops, modes, modeAnswer;
  BOOL failStop;
  LiveFault fault;
} live;

static struct {
  dispatch_semaphore_t entered, resume;
  atomic_uint completed;
} rawWorkers;

static void await(dispatch_semaphore_t event)
{
  assert(!dispatch_semaphore_wait(event, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)));
}

typedef struct {
  void *context;
  void (*work)(void *, size_t);
} TestStripJob;

static void pauseRawStrip(void *context, size_t index)
{
  const TestStripJob *job = context;
  if (!index) {
    dispatch_semaphore_signal(rawWorkers.entered);
    await(rawWorkers.resume);
  }
  job->work(job->context, index);
  atomic_fetch_add(&rawWorkers.completed, 1);
}

static void applyRawStrips(size_t count, dispatch_queue_t queue, void *context, void (*work)(void *, size_t))
{
  if (rawWorkers.entered) {
    TestStripJob job = {context, work};
    dispatch_apply_f(count, queue, &job, pauseRawStrip);
  } else dispatch_apply_f(count, queue, context, work);
}

// Pause a real RAW worker without changing the output queue's NV12 dispatch.
#define dispatch_apply_f applyRawStrips
#include "../CameraLiveParallel.h"
#undef dispatch_apply_f

static io_service_t testMatchingService(mach_port_t port, CFDictionaryRef matching)
{
  assert(port == kIOMainPortDefault && matching);
  CFRelease(matching);
  return live.waiting ? 1 : IO_OBJECT_NULL;
}

static kern_return_t testOpen(io_service_t service, task_port_t task, uint32_t type, io_connect_t *connection)
{
  assert(service == 1 && task == mach_task_self() && type == 0);
  *connection = ++live.opens;
  return kIOReturnSuccess;
}

static kern_return_t testReleaseService(io_object_t service)
{
  assert(service == 1);
  return kIOReturnSuccess;
}

static kern_return_t testMap(io_connect_t connection, uint32_t type, task_port_t task,
                             mach_vm_address_t *address, mach_vm_size_t *size, IOOptionBits options)
{
  assert(connection == live.owner && type == kPianoCameraMemoryRing && task == mach_task_self());
  assert(options == (kIOMapAnywhere | kIOMapReadOnly) && !live.ring);
  *size = kPianoCameraSlots * (uint64_t)kPianoCameraSlotBytes;
  live.ring = calloc(1, *size);
  assert(live.ring);
  const PianoCameraLiveFrame *f = &live.frame;
  uint8_t *raw = live.ring + (size_t)f->slot * kPianoCameraSlotBytes;
  // Four distinct gray quadrants expose either axis being flipped. Each
  // RAW10 group has four high bytes and a zero packed low byte.
  for (uint32_t y = 0; y < f->height; ++y)
    for (uint32_t x = 0; x < f->width; x += 4)
      memset(raw + (size_t)y * f->stride + x / 4 * 5,
             32 + 64 * (y >= f->height / 2) + 32 * (x >= f->width / 2), 4);
  *address = (mach_vm_address_t)(uintptr_t)live.ring;
  ++live.maps;
  return kIOReturnSuccess;
}

static kern_return_t testUnmap(io_connect_t connection, uint32_t type, task_port_t task, mach_vm_address_t address)
{
  assert(connection == live.owner && type == kPianoCameraMemoryRing && task == mach_task_self());
  assert(address == (mach_vm_address_t)(uintptr_t)live.ring && live.waits == (rawWorkers.entered ? 2 : 3));
  assert(live.releases == live.waits - (live.fault == waitFault));
  free(live.ring);
  live.ring = NULL;
  ++live.unmaps;
  return kIOReturnSuccess;
}

static kern_return_t testClose(io_connect_t connection)
{
  if (connection == live.owner) {
    assert(!live.ring);
    live.owner = 0;
  }
  ++live.closes;
  if (live.closed) dispatch_semaphore_signal(live.closed);
  return kIOReturnSuccess;
}

static kern_return_t testCall(io_connect_t connection, uint32_t op, const void *in, size_t inSize, void *out, size_t *outSize)
{
  switch (op) {
  case kPianoCameraLiveStart: {
    const PianoCameraLiveStartArgs *args = in;
    assert(inSize == sizeof *args && !*outSize && args->version == kPianoCameraLiveVersion);
    if (live.owner) return kIOReturnBusy;
    assert(args->sensor == live.frame.sensor);
    live.owner = connection;
    return kIOReturnSuccess;
  }
  case kPianoCameraLiveWait: {
    assert(connection == live.owner && !inSize && *outSize == sizeof live.frame);
    ++live.waits;
    if (live.waits == 1 && live.firstWait) {
      dispatch_semaphore_signal(live.firstWait);
      await(live.allowFirst);
    }
    if (live.waits == 3) {
      dispatch_semaphore_signal(live.waiting);
      await(live.wake);
      // A successful Wait reply can already be in flight when Stop runs.
      if (live.fault == waitFault) return kIOReturnNoDevice;
    }
    // The first descriptor is one byte short. Return the lease even though
    // the ISP can't use it, then accept the next frame in the same slot.
    PianoCameraLiveFrame frame = live.frame;
    frame.sequence = live.waits;
    frame.bytes -= live.waits == 1;
    memcpy(out, &frame, sizeof frame);
    return kIOReturnSuccess;
  }
  case kPianoCameraLiveRelease: {
    const PianoCameraLiveReleaseArgs *args = in;
    assert(connection == live.owner && inSize == sizeof *args && !*outSize);
    assert(args->version == kPianoCameraLiveVersion && args->slot == live.frame.slot && args->sequence == live.waits);
    if (rawWorkers.entered && live.waits == 2)
      assert(atomic_load(&rawWorkers.completed) == kPianoLiveStrips);
    if (live.waits == 3) {
      if (live.fault == releaseFault) {
        ++live.releases;
        return kIOReturnNoDevice;
      }
      dispatch_semaphore_signal(live.releasing);
      await(live.finishRelease);
    }
    ++live.releases;
    return kIOReturnSuccess;
  }
  case kPianoCameraLiveStop: {
    assert(connection == live.owner && !inSize && *outSize == sizeof(PianoCameraLiveStatus));
    ++live.stops;
    dispatch_semaphore_signal(live.stopping);
    await(live.finishStop);
    if (live.fault) return kIOReturnNoDevice;
    dispatch_semaphore_signal(live.wake);
    if (live.failStop) return kIOReturnTimeout;
    const PianoCameraLiveStatus state = {.version = kPianoCameraLiveVersion, .sensor = live.frame.sensor,
                                       .state = kPianoCameraStopped, .cleanOff = 1};
    memcpy(out, &state, sizeof state);
    return kIOReturnSuccess;
  }
  case kPianoCameraLiveMode: {
    // The kext's mode, asked on the open connection before Start. modeAnswer: 0 a kext without the selector, 1 RAW, 2 the pixel path.
    assert(!inSize && *outSize == sizeof(PianoCameraLiveMode));
    ++live.modes;
    if (!live.modeAnswer) return kIOReturnUnsupported;
    const PianoCameraLiveMode mode = {kPianoCameraLiveVersion, live.modeAnswer == 2, 1920, 1080, 1920, live.modeAnswer == 2 ? 30 : 15,
                                      live.modeAnswer == 2, live.modeAnswer == 2};
    memcpy(out, &mode, sizeof mode);
    return kIOReturnSuccess;
  }
  default: abort();
  }
}

#define IOServiceGetMatchingService testMatchingService
#define IOServiceOpen testOpen
#define IOObjectRelease testReleaseService
#define IOServiceClose testClose
#define IOConnectMapMemory64 testMap
#define IOConnectUnmapMemory64 testUnmap
#define IOConnectCallStructMethod testCall
#define main pianoCameraProviderMain
#include "../PianoCameraExtension.m"
#undef main
#undef IOServiceGetMatchingService
#undef IOServiceOpen
#undef IOObjectRelease
#undef IOServiceClose
#undef IOConnectMapMemory64
#undef IOConnectUnmapMemory64
#undef IOConnectCallStructMethod
#include <unistd.h>

static NSDictionary *testPixelAttributes(void)
{
#ifdef PIANO_CAMERA_HOST_HEAP
  return nil;
#else
  return @{(id)kCVPixelBufferIOSurfacePropertiesKey: @{}};
#endif
}

@interface OutputProbe : PianoStreamSource
@property(nonatomic, strong) NSMutableArray<NSDictionary *> *observations;
@property(nonatomic, strong) NSMutableArray<NSNumber *> *flags;
@property(nonatomic) uint64_t publishingSequence;
@end
@implementation OutputProbe
- (void)publish:(CVPixelBufferRef)pb ticks:(uint64_t)ticks sequence:(uint64_t)sequence drops:(uint64_t)drops
{
  self.publishingSequence = sequence;
  [super publish:pb ticks:ticks sequence:sequence drops:drops];
}
- (void)deliverSample:(CMSampleBufferRef)sample discontinuity:(CMIOExtensionStreamDiscontinuityFlags)flags hostTime:(uint64_t)ns
{
  assert(CMSampleBufferIsValid(sample) && CMSampleBufferDataIsReady(sample) && CMSampleBufferGetNumSamples(sample) == 1);
  CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(sample);
  CMFormatDescriptionRef description = CMSampleBufferGetFormatDescription(sample);
  const BOOL planar = CVPixelBufferIsPlanar(pb);
  const CFStringRef keys[] = {kCVImageBufferColorPrimariesKey, kCVImageBufferTransferFunctionKey,
                            kCVImageBufferYCbCrMatrixKey, kCVImageBufferChromaLocationTopFieldKey};
  const CFStringRef expected[] = {kCVImageBufferColorPrimaries_ITU_R_709_2, kCVImageBufferTransferFunction_sRGB,
                               kCVImageBufferYCbCrMatrix_ITU_R_709_2, kCVImageBufferChromaLocation_Center};
  assert(CMVideoFormatDescriptionMatchesImageBuffer(description, pb));
  const size_t w = CVPixelBufferGetWidth(pb), h = CVPixelBufferGetHeight(pb);
  BOOL advertised = NO;
  for (CMIOExtensionStreamFormat *format in self.formats)
    advertised |= CMVideoFormatDescriptionMatchesImageBuffer(format.formatDescription, pb);
  assert(advertised);
  for (unsigned i = 0; i < sizeof keys / sizeof *keys; ++i) {
    CVAttachmentMode mode = kCVAttachmentMode_ShouldNotPropagate;
    CFTypeRef attachment = CVBufferCopyAttachment(pb, keys[i], &mode);
    if (i < 2 || planar) {
      assert(attachment && CFEqual(attachment, expected[i]) && mode == kCVAttachmentMode_ShouldPropagate);
      CFRelease(attachment);
    } else assert(!attachment);
  }
  assert(!CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly));
  if (CVPixelBufferGetPixelFormatType(pb) == kCVPixelFormatType_32BGRA) {
    const uint8_t *bytes = CVPixelBufferGetBaseAddress(pb);
    const size_t stride = CVPixelBufferGetBytesPerRow(pb);
    for (size_t y = 0; y < h; ++y)
      for (size_t x = 0; x < w; ++x) assert(bytes[y * stride + x * 4 + 3] == 255);
  } else {
    assert(CVPixelBufferGetPixelFormatType(pb) == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
    assert(CVPixelBufferGetPlaneCount(pb) == 2);
    assert(CVPixelBufferGetWidthOfPlane(pb, 0) == w && CVPixelBufferGetHeightOfPlane(pb, 0) == h);
    assert(CVPixelBufferGetWidthOfPlane(pb, 1) == w / 2 && CVPixelBufferGetHeightOfPlane(pb, 1) == h / 2);
    for (unsigned plane = 0; plane < 2; ++plane) {
      const uint8_t *bytes = CVPixelBufferGetBaseAddressOfPlane(pb, plane);
      const size_t stride = CVPixelBufferGetBytesPerRowOfPlane(pb, plane);
      for (size_t y = 0; y < (h >> plane); ++y) for (size_t x = 0; x < w; ++x)
        assert(bytes[y * stride + x] >= 16 && bytes[y * stride + x] <= (plane ? 240 : 235));
    }
  }
  CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
  @synchronized (self) {
    [self.flags addObject:@(flags)];
    [self.observations addObject:@{@"width": @(w), @"height": @(h), @"ns": @(ns), @"sequence": @(self.publishingSequence),
                                  @"duration": timeDictionary(CMSampleBufferGetDuration(sample))}];
  }
  [super deliverSample:sample discontinuity:flags hostTime:ns];
}
@end

@implementation PianoStreamSource (HostTick)
- (void)hostTick:(uint64_t)now
{
  dispatch_sync(_outputQueue, ^{ [self tickAtSourceTime:now]; });
}
- (void)hostAssertOutputQueue { dispatch_assert_queue(_outputQueue); }
@end

@interface SyntheticSource : OutputProbe
@property(nonatomic) uint64_t now;
@property(nonatomic) unsigned renderedFrames;
- (void)feed:(uint64_t)sequence drops:(uint64_t)drops;
@end
@implementation SyntheticSource
- (BOOL)openLiveAndReturnError:(NSError **)outError { return YES; }
- (void)readLive {}
- (void)tick {} // The test drives the output queue explicitly.
- (CVPixelBufferRef)createRenderedPixel CF_RETURNS_RETAINED
{
  ++_renderedFrames;
  return [super createRenderedPixel];
}
- (void)publish:(CVPixelBufferRef)pb ticks:(uint64_t)ticks sequence:(uint64_t)sequence drops:(uint64_t)drops
{
  [super publish:pb ticks:CMClockConvertHostTimeToSystemUnits(CMTimeMake(self.now, NSEC_PER_SEC))
         sequence:sequence drops:drops];
}
- (IOReturn)stopLive:(PianoCameraLiveStatus *)state
{
  state->state = kPianoCameraStopped;
  state->cleanOff = 1;
  return kIOReturnSuccess;
}
- (void)feed:(uint64_t)sequence drops:(uint64_t)drops
{
  CVPixelBufferRef pb = NULL;
  assert(!CVPixelBufferCreate(kCFAllocatorDefault, 1632, 918, kCVPixelFormatType_32BGRA,
                             (__bridge CFDictionaryRef)testPixelAttributes(), &pb));
  assert(!CVPixelBufferLockBaseAddress(pb, 0));
  uint8_t *bytes = CVPixelBufferGetBaseAddress(pb);
  const size_t stride = CVPixelBufferGetBytesPerRow(pb);
  for (unsigned y = 0; y < 918; ++y)
    for (unsigned x = 0; x < 1632; ++x) {
      uint8_t *pixel = bytes + y * stride + x * 4;
      pixel[0] = (uint8_t)sequence; pixel[1] = pixel[2] = 37; pixel[3] = 255;
    }
  CVPixelBufferUnlockBaseAddress(pb, 0);
  [self acceptSource:pb sequence:sequence drops:drops sourceNs:self.now];
  CVPixelBufferRelease(pb);
}
@end

// A client that keeps the last HOLD delivered buffers, as VideoToolbox's software H.264 encoder keeps ~15 inputs before its first
// output (verify-1: with a 4-buffer pool it got 4 frames, then nothing).
@interface HoldingProbe : OutputProbe
@property(nonatomic) NSUInteger hold;
@property(nonatomic, strong) NSMutableArray *held;
@end
@implementation HoldingProbe
- (void)deliverSample:(CMSampleBufferRef)sample discontinuity:(CMIOExtensionStreamDiscontinuityFlags)flags hostTime:(uint64_t)ns
{
  [super deliverSample:sample discontinuity:flags hostTime:ns];
  @synchronized (self) {
    [self.held addObject:(__bridge id)CMSampleBufferGetImageBuffer(sample)];
    while (self.held.count > self.hold) [self.held removeObjectAtIndex:0];
  }
}
@end

static BOOL set(PianoStreamSource *source, NSNumber *index, CMTime duration, CMTime max)
{
  CMIOExtensionStreamProperties *p = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
  p.activeFormatIndex = index;
  if (CMTIME_IS_VALID(duration)) p.frameDuration = timeDictionary(duration);
  if (CMTIME_IS_VALID(max)) p.maxFrameDuration = timeDictionary(max);
  NSError *error = nil;
  BOOL result = [source setStreamProperties:p error:&error];
  assert(result || error.code == EINVAL);
  return result;
}

enum { stream720p, stream1080p, streamBGRA, streamVGA };

@interface FormatObserver : NSObject
@property(nonatomic, weak) PianoStreamSource *source;
@property(nonatomic) NSUInteger index;
@property(nonatomic) CMTime duration;
@end
@implementation FormatObserver
- (void)notifyPropertiesChanged:(NSDictionary<CMIOExtensionProperty, CMIOExtensionPropertyState *> *)states
{
  // The retimed output timer can run as soon as the format update leaves this queue.
  [self.source hostAssertOutputQueue];
  self.index = [states[CMIOExtensionPropertyStreamActiveFormatIndex].value unsignedIntegerValue];
  self.duration = CMTimeMakeFromDictionary((__bridge CFDictionaryRef)states[CMIOExtensionPropertyStreamFrameDuration].value);
}
- (void)sendSampleBuffer:(CMSampleBufferRef)sample discontinuity:(CMIOExtensionStreamDiscontinuityFlags)flags
   hostTimeInNanoseconds:(uint64_t)ns
{
  assert(CMVideoFormatDescriptionMatchesImageBuffer(self.source.formats[self.index].formatDescription,
                                                    CMSampleBufferGetImageBuffer(sample)));
  assert(!CMTimeCompare(self.duration, CMSampleBufferGetDuration(sample)));
}
@end

static void state(PianoStreamSource *source, unsigned index, int fps, int maximumFps)
{
  CMIOExtensionStreamProperties *p = [source streamPropertiesForProperties:source.availableProperties error:NULL];
  assert(p.activeFormatIndex.unsignedIntValue == index);
  assert(!CMTimeCompare(CMTimeMakeFromDictionary((__bridge CFDictionaryRef)p.frameDuration), CMTimeMake(1, fps)));
  assert(!CMTimeCompare(CMTimeMakeFromDictionary((__bridge CFDictionaryRef)p.maxFrameDuration), CMTimeMake(1, maximumFps)));
}

static void metadata(void)
{
  PianoProviderSource *provider = [[PianoProviderSource alloc] initWithClientQueue:NULL];
  assert(provider.deviceSources.count == 2);
  assert([provider.deviceSources[0].device.localizedName isEqualToString:PIANO_FRONT_NAME]);
  assert([provider.deviceSources[1].device.localizedName isEqualToString:PIANO_REAR_NAME]);
  for (PianoDeviceSource *device in provider.deviceSources) {
    assert(device.streamSource.stream.clockType == CMIOExtensionStreamClockTypeHostTime);
    dispatch_sync(provider.provider.clientQueue, ^{
      assert(set(device.streamSource, @(stream1080p), kCMTimeInvalid, kCMTimeInvalid));
      state(device.streamSource, stream1080p, 30, 30);
    });
  }

  const int widths[] = {1280, 1632, 2040}, heights[] = {720, 918, 1536};
  const uint32_t sensors[] = {0, kPianoCameraFront, kPianoCameraRear};
  for (unsigned i = 0; i < 3; ++i) {
    PianoStreamSource *source = [[PianoStreamSource alloc] initWithWidth:widths[i] height:heights[i] sensor:sensors[i]];
    assert(source && source.formats.count == kPianoOutputFormatCount);
    // The private stream position key: the real sensors answer it (AVCaptureDevicePosition Front=1, Back=2);
    // the pattern sensor stays unspecified. Skipped when the weak import did not bind: an OS whose CoreMediaIO does not
    // export the symbol (macOS 26, the CI runners) cannot answer it, which is what the product's guard is for.
    if (&CMIOExtensionPropertyStreamPosition != NULL && CMIOExtensionPropertyStreamPosition != nil) {
      const BOOL real = sensors[i] == kPianoCameraFront || sensors[i] == kPianoCameraRear;
      assert([source.availableProperties containsObject:CMIOExtensionPropertyStreamPosition] == real);
      CMIOExtensionStreamProperties *p = [source streamPropertiesForProperties:source.availableProperties error:NULL];
      CMIOExtensionPropertyState *position = p.propertiesDictionary[CMIOExtensionPropertyStreamPosition];
      assert((position != nil) == real);
      if (real) assert([position.value isEqualToNumber:@(sensors[i] == kPianoCameraFront ? 1 : 2)]);
    } else if (sensors[i] != 0) {
      puts("SKIP stream position checks: CMIOExtensionPropertyStreamPosition is not exported by this macOS (a 27 export)");
    }
    const unsigned expectedWidths[] = {1280, 1920, widths[i], 640}, expectedHeights[] = {720, 1080, heights[i], 480};
    for (unsigned j = 0; j < kPianoOutputFormatCount; ++j) {
      CMIOExtensionStreamFormat *f = source.formats[j];
      const BOOL planar = j != streamBGRA;
      CMVideoDimensions d = CMVideoFormatDescriptionGetDimensions(f.formatDescription);
      assert(d.width == (int32_t)expectedWidths[j] && d.height == (int32_t)expectedHeights[j]);
      assert(CMFormatDescriptionGetMediaSubType(f.formatDescription) == (planar ? kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange : kCVPixelFormatType_32BGRA));
      assert(!CMTimeCompare(f.minFrameDuration, CMTimeMake(1, planar ? 30 : 15)));
      assert(!CMTimeCompare(f.maxFrameDuration, CMTimeMake(1, 15)));
      assert(!f.validFrameDurations.count);
    }
    state(source, stream720p, 30, 30);
    assert(!set(source, @(streamBGRA), CMTimeMake(1, 30), kCMTimeInvalid));
    assert(!set(source, @(kPianoOutputFormatCount), kCMTimeInvalid, kCMTimeInvalid));
    assert(!set(source, @(-1), kCMTimeInvalid, kCMTimeInvalid));
    assert(!set(source, @0.5, kCMTimeInvalid, kCMTimeInvalid));
    assert(!set(source, @(NAN), kCMTimeInvalid, kCMTimeInvalid));
    assert(!set(source, @(INFINITY), kCMTimeInvalid, kCMTimeInvalid));
    assert(!set(source, @(UINT64_MAX), kCMTimeInvalid, kCMTimeInvalid));
    assert(set(source, @(streamVGA), CMTimeMake(1, 30), CMTimeMake(1, 30)));
    state(source, streamVGA, 30, 30);
    assert(!set(source, nil, CMTimeMake(1, 31), kCMTimeInvalid));
    assert(!set(source, nil, CMTimeMake(1, 14), kCMTimeInvalid));
    assert(!set(source, nil, kCMTimePositiveInfinity, kCMTimeInvalid));
    assert(!set(source, nil, CMTimeMake(1, 15), CMTimeMake(1, 30)));
    state(source, streamVGA, 30, 30);
    // Thermal downshift and normal upshift, with the two properties arriving in either order.
    assert(set(source, nil, CMTimeMake(1, 15), kCMTimeInvalid));
    state(source, streamVGA, 15, 15);
    assert(set(source, nil, kCMTimeInvalid, CMTimeMake(1, 30)));
    state(source, streamVGA, 30, 30);
    assert(set(source, nil, kCMTimeInvalid, CMTimeMake(1, 15)));
    state(source, streamVGA, 30, 15);
    assert(set(source, nil, CMTimeMake(1, 24), kCMTimeInvalid));
    state(source, streamVGA, 24, 15);
    assert(set(source, @(streamBGRA), kCMTimeInvalid, kCMTimeInvalid));
    state(source, streamBGRA, 15, 15);
  }
}

static void invalidFrames(void)
{
  assert(![[PianoStreamSource alloc] initWithWidth:0 height:720 sensor:0]);
  assert(![[PianoStreamSource alloc] initWithWidth:1280 height:-1 sensor:0]);
  assert(![[PianoStreamSource alloc] initWithWidth:INT32_MAX height:INT32_MAX sensor:0]);
  assert(![[PianoStreamSource alloc] initWithWidth:1632 height:612 sensor:kPianoCameraFront]);
  assert(![[PianoStreamSource alloc] initWithWidth:1632 height:918 sensor:3]);
  const PianoCameraLiveFrame front = { .version = kPianoCameraLiveVersion, .sensor = kPianoCameraFront,
      .slot = kPianoCameraSlots - 1, .width = 3264, .height = 1836, .stride = 4080, .bayer = kPianoCameraBGGR, .black = 64,
      .bytes = 7490880, .sequence = 1, .sofTicks = 1 };
  const uint64_t end = (uint64_t)front.slot * kPianoCameraSlotBytes + front.bytes;
  assert(validLiveFrame(&front, kPianoCameraFront, end, 0));
  assert(!validLiveFrame(NULL, kPianoCameraFront, end, 0));
  assert(!validLiveFrame(&front, kPianoCameraRear, end, 0));
  assert(!validLiveFrame(&front, kPianoCameraFront, end - 1, 0));
  assert(!validLiveFrame(&front, kPianoCameraFront, end, 1));
  PianoCameraLiveFrame invalid = front;
  invalid.width = 6528; invalid.height = 4896; invalid.stride = 8160; invalid.bytes = 39951360;
  assert(!validLiveFrame(&invalid, kPianoCameraFront, UINT64_MAX, 0));
  invalid = front; invalid.height = 2448; invalid.bytes = 9987840;
  assert(!validLiveFrame(&invalid, kPianoCameraFront, UINT64_MAX, 0));
  invalid = front; invalid.slot = UINT32_MAX;
  assert(!validLiveFrame(&invalid, kPianoCameraFront, UINT64_MAX, 0));
  invalid = front; invalid.black = 1023;
  assert(!validLiveFrame(&invalid, kPianoCameraFront, end, 0));
  invalid = front; invalid.bytes = 0;
  assert(!validLiveFrame(&invalid, kPianoCameraFront, end, 0));
  invalid = front; invalid.sofTicks = 0;
  assert(!validLiveFrame(&invalid, kPianoCameraFront, end, 0));
}

@interface LifecycleProbe : PianoStreamSource
@property(nonatomic, strong) dispatch_semaphore_t opening, allowOpen, stopReading;
@property(nonatomic) BOOL failOpen, reportUnclean, readFinished;
@property(nonatomic) unsigned opens, stops, closes;
@end

@implementation LifecycleProbe
- (BOOL)openLiveAndReturnError:(NSError **)outError
{
  ++self.opens;
  self.readFinished = NO;
  if (self.opening) {
    dispatch_semaphore_signal(self.opening);
    assert(!dispatch_semaphore_wait(self.allowOpen, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)));
  }
  return self.failOpen ? ioResult(kIOReturnNoMemory, outError) : YES;
}
- (void)readLive
{
  assert(!dispatch_semaphore_wait(self.stopReading, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)));
  self.readFinished = YES;
}
- (IOReturn)stopLive:(PianoCameraLiveStatus *)state
{
  ++self.stops;
  state->state = kPianoCameraStopped;
  state->cleanOff = !self.reportUnclean;
  dispatch_semaphore_signal(self.stopReading);
  return kIOReturnSuccess;
}
- (void)closeLive
{
  assert(self.readFinished);
  ++self.closes;
}
@end

static void lifecycle(void)
{
  LifecycleProbe *source = [[LifecycleProbe alloc] initWithWidth:1632 height:918 sensor:kPianoCameraFront];
  source.failOpen = YES;
  NSError *error = nil;
  assert(![source startStreamAndReturnError:&error] && error.code == kIOReturnNoMemory);
  assert([source stopStreamAndReturnError:NULL] && source.stops == 0);
  source.failOpen = NO;
  source.stopReading = dispatch_semaphore_create(0);
  source.opening = dispatch_semaphore_create(0);
  source.allowOpen = dispatch_semaphore_create(0);
  dispatch_semaphore_t stopping = dispatch_semaphore_create(0), stopped = dispatch_semaphore_create(0);
  dispatch_group_t group = dispatch_group_create();
  dispatch_queue_t queue = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
  dispatch_group_async(group, queue, ^{ assert([source startStreamAndReturnError:NULL]); });
  assert(!dispatch_semaphore_wait(source.opening, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)));
  dispatch_group_async(group, queue, ^{
    dispatch_semaphore_signal(stopping);
    assert([source stopStreamAndReturnError:NULL]);
    dispatch_semaphore_signal(stopped);
  });
  assert(!dispatch_semaphore_wait(stopping, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)));
  assert(dispatch_semaphore_wait(stopped, dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC)));
  dispatch_semaphore_signal(source.allowOpen);
  assert(!dispatch_group_wait(group, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)));
  assert(source.opens == 2 && source.stops == 1 && source.closes == 1);

  source.opening = nil;
  for (unsigned round = 0; round < 3; ++round) {
    source.reportUnclean = round == 0;
    assert([source startStreamAndReturnError:NULL] && [source startStreamAndReturnError:NULL]);
    if (round == 0) assert(![source stopStreamAndReturnError:&error] && error.code == kIOReturnIOError);
    else assert([source stopStreamAndReturnError:NULL]);
    assert([source stopStreamAndReturnError:NULL]);
    assert(source.opens == round + 3 && source.stops == round + 2 && source.closes == round + 2);
  }
}

@interface LiveOutputProbe : OutputProbe
@property(nonatomic, strong) id sample;
@property(nonatomic) uint64_t presentationTicks;
@end

@implementation LiveOutputProbe
- (void)tick {} // Advance only when the test requests a tick.
- (void)publish:(CVPixelBufferRef)pb ticks:(uint64_t)ticks sequence:(uint64_t)sequence drops:(uint64_t)drops
{
  [super publish:pb ticks:self.presentationTicks sequence:sequence drops:drops];
}
- (void)deliverSample:(CMSampleBufferRef)sample discontinuity:(CMIOExtensionStreamDiscontinuityFlags)flags hostTime:(uint64_t)ns
{
  [super deliverSample:sample discontinuity:flags hostTime:ns];
  self.sample = (__bridge id)sample;
}
@end

static void checkOrientation(CMSampleBufferRef sample, BOOL rear, BOOL compat)
{
  CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(sample);
  assert(CVPixelBufferGetPixelFormatType(pb) == (compat ? kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange :
                                                           kCVPixelFormatType_32BGRA));
  CMFormatDescriptionRef format = CMSampleBufferGetFormatDescription(sample);
  assert(!CMFormatDescriptionGetExtension(format, CFSTR("Orientation")));
  assert(!CVBufferHasAttachment(pb, CFSTR("Orientation")));
  assert(!CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly));
  const uint8_t *base = compat ? CVPixelBufferGetBaseAddressOfPlane(pb, 0) : CVPixelBufferGetBaseAddress(pb);
  const size_t stride = compat ? CVPixelBufferGetBytesPerRowOfPlane(pb, 0) : CVPixelBufferGetBytesPerRow(pb);
  const size_t w = CVPixelBufferGetWidth(pb), h = CVPixelBufferGetHeight(pb);
  uint8_t corners[4];
  for (unsigned i = 0; i < 4; ++i)
    corners[i] = base[(h * (i < 2 ? 1 : 3) / 4) * stride + (w * (i % 2 ? 3 : 1) / 4) * (compat ? 1 : 4)];
  assert(!CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly));
  for (unsigned i = 1; i < 4; ++i)
    assert(rear ? corners[i - 1] > corners[i] : corners[i - 1] < corners[i]);
}

static void checkLiveSample(LiveOutputProbe *source, BOOL rear, unsigned index, CMTime audioPTS, CMTime frameDuration)
{
  CMSampleBufferRef sample = (__bridge CMSampleBufferRef)source.sample;
  assert(sample && !CMTIME_IS_VALID(CMSampleBufferGetDecodeTimeStamp(sample)));
  assert(CMTimeCompare(CMSampleBufferGetDuration(sample), frameDuration) == 0);
  const CMTime pts = CMSampleBufferGetPresentationTimeStamp(sample);
  assert(CMTimeCompare(pts, CMClockMakeHostTimeFromSystemUnits(source.presentationTicks)) == 0);
  assert(fabs(CMTimeGetSeconds(CMTimeSubtract(pts, audioPTS))) < 0.5 / 48000 + 1e-7);
  const CMTime ns = CMTimeConvertScale(pts, NSEC_PER_SEC, kCMTimeRoundingMethod_RoundHalfAwayFromZero);
  assert(ns.value == [source.observations.lastObject[@"ns"] longLongValue]);
  assert([source.observations.lastObject[@"sequence"] unsignedIntValue] == 2);
  CVPixelBufferRef pixel = CMSampleBufferGetImageBuffer(sample);
  const unsigned widths[] = {1280, 1920, rear ? 2040 : 1632, 640};
  const unsigned heights[] = {720, 1080, rear ? 1536 : 918, 480};
  assert(CVPixelBufferGetWidth(pixel) == widths[index] && CVPixelBufferGetHeight(pixel) == heights[index]);
  assert(CMVideoFormatDescriptionMatchesImageBuffer(source.formats[index].formatDescription, pixel));
  checkOrientation(sample, rear, index != streamBGRA);
}

static void setupLiveFixture(BOOL rear)
{
  live.waiting = dispatch_semaphore_create(0);
  live.wake = dispatch_semaphore_create(0);
  live.stopping = dispatch_semaphore_create(0);
  live.finishStop = dispatch_semaphore_create(0);
  live.releasing = dispatch_semaphore_create(0);
  live.finishRelease = dispatch_semaphore_create(0);
  live.firstWait = dispatch_semaphore_create(0);
  live.allowFirst = dispatch_semaphore_create(0);
  live.waits = live.releases = 0;
  live.frame = (PianoCameraLiveFrame){.version = kPianoCameraLiveVersion, .slot = kPianoCameraSlots - 1,
      .sensor = rear ? kPianoCameraRear : kPianoCameraFront, .width = rear ? 4080 : 3264,
      .height = rear ? 3072 : 1836, .stride = rear ? 5104 : 4080, .black = 64,
      .bayer = rear ? kPianoCameraGRBG : kPianoCameraBGGR, .sofTicks = 1};
  live.frame.bytes = live.frame.stride * live.frame.height;
}

static void liveSwitch(void)
{
  LiveOutputProbe *front = [[LiveOutputProbe alloc] initWithWidth:1632 height:918 sensor:kPianoCameraFront];
  LiveOutputProbe *rear = [[LiveOutputProbe alloc] initWithWidth:2040 height:1536 sensor:kPianoCameraRear];
  NSArray<LiveOutputProbe *> *order = @[front, rear, front];
  for (LiveOutputProbe *source in @[front, rear]) {
    FormatObserver *observer = [FormatObserver new];
    observer.source = source;
    observer.index = stream720p;
    observer.duration = CMTimeMake(1, 30);
    source.stream = (id)observer;
  }
  id heldFront = nil;
  uint64_t lastPTS = 0;
  for (unsigned round = 0; round < order.count; ++round) {
    LiveOutputProbe *source = order[round], *other = source == front ? rear : front;
    const BOOL isRear = source == rear;
    setupLiveFixture(isRear);
    live.failStop = isRear;
    source.observations = [NSMutableArray array];
    source.flags = [NSMutableArray array];
    if (round == 2) assert(set(source, @(stream720p), CMTimeMake(1, 30), CMTimeMake(1, 30)));
    state(source, stream720p, 30, 30);
    assert([source startStreamAndReturnError:NULL]);
    await(live.firstWait);
    [source hostTick:clock_gettime_nsec_np(CLOCK_UPTIME_RAW)];
    assert(!source.observations.count); // No frame from a previous run, including the front reopen.
    dispatch_semaphore_signal(live.allowFirst);
    await(live.waiting);
    NSError *error = nil;
    assert(![other startStreamAndReturnError:&error] && error.code == kIOReturnBusy);
    assert(live.closes == round * 3 + 1);

    // Model a 48 kHz mic on the same host clock as the fractional-rate video.
    // Compare video PTS to the nearest audio sample, within half a sample.
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    const CMTime anchor = CMTimeMake(MAX(now, lastPTS + NSEC_PER_MSEC), NSEC_PER_SEC);
    const CMTime ntsc = CMTimeMake(1001, 30000);
    const unsigned videoIndex = round == 2 ? streamVGA : stream1080p;
    const unsigned indices[] = {stream720p, videoIndex, videoIndex, streamBGRA,
        round == 2 ? stream1080p : streamVGA, stream720p};
    id firstVideoSample = nil;
    const unsigned frames = sizeof indices / sizeof *indices;
    for (unsigned i = 0; i < frames; ++i) {
      const BOOL formatChanged = i && indices[i - 1] != indices[i];
      const CMTime duration = !i ? CMTimeMake(1, 30) : indices[i] == streamBGRA ? CMTimeMake(1, 15) : ntsc;
      if (formatChanged) {
#ifndef PIANO_CAMERA_HOST_HEAP
        IOSurfaceID idle = 0;
        if (i != 3) { // The client deliberately holds the first compatibility surface.
          CVPixelBufferRef pixel = CMSampleBufferGetImageBuffer((__bridge CMSampleBufferRef)source.sample);
          idle = IOSurfaceGetID(CVPixelBufferGetIOSurface(pixel));
          assert(idle);
        }
#endif
        source.sample = nil;
        assert(set(source, @(indices[i]), duration, duration));
#ifndef PIANO_CAMERA_HOST_HEAP
        if (idle) assert(!IOSurfaceLookup(idle));
#endif
      }
      const int32_t micSamples = (i * 48000 * 1001 + 15000) / 30000;
      const CMTime audioPTS = CMTimeAdd(anchor, CMTimeMake(micSamples, 48000));
      const CMTime videoPTS = CMTimeAdd(anchor, CMTimeMultiply(ntsc, i));
      source.presentationTicks = CMClockConvertHostTimeToSystemUnits(videoPTS);
      [source hostTick:now + i * (NSEC_PER_SEC / 30)];
      assert(source.observations.count == i + 1);
      assert(source.flags.lastObject.unsignedIntValue ==
             (formatChanged ? CMIOExtensionStreamDiscontinuityFlagSampleDropped : CMIOExtensionStreamDiscontinuityFlagNone));
      checkLiveSample(source, isRear, indices[i], audioPTS, duration);
      if (i == 1) firstVideoSample = source.sample;
      if (i == 2) {
        assert(firstVideoSample != source.sample &&
               CMSampleBufferGetImageBuffer((__bridge CMSampleBufferRef)firstVideoSample) ==
               CMSampleBufferGetImageBuffer((__bridge CMSampleBufferRef)source.sample));
      }
      const uint64_t pts = [source.observations.lastObject[@"ns"] unsignedLongLongValue];
      assert(pts > lastPTS);
      lastPTS = pts;
    }
    [source hostTick:now + frames * (NSEC_PER_SEC / 30)];
    assert(source.observations.count == frames); // Same host timestamp is never delivered twice.
    checkOrientation((__bridge CMSampleBufferRef)firstVideoSample, isRear, YES);
    if (!round) heldFront = firstVideoSample;
    else assert(source.sample != heldFront);

    dispatch_group_t stop = dispatch_group_create();
    dispatch_group_async(stop, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
      NSError *stopError = nil;
      const BOOL clean = [source stopStreamAndReturnError:&stopError];
      assert(isRear ? (!clean && stopError.code == kIOReturnTimeout) : clean);
    });
    await(live.stopping);
    assert(![other startStreamAndReturnError:&error] && error.code == kIOReturnBusy);
    assert(live.closes == round * 3 + 2 && live.unmaps == round && live.ring);
    dispatch_semaphore_signal(live.finishStop);
    await(live.releasing);
    assert(live.unmaps == round && live.ring);
    dispatch_semaphore_signal(live.finishRelease);
    assert(!dispatch_group_wait(stop, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)));
    [source hostTick:now + (frames + 1) * (NSEC_PER_SEC / 30)];
    assert(source.observations.count == frames && !live.owner && !live.ring);
    assert(live.maps == round + 1 && live.unmaps == live.maps && live.opens == live.closes);
  }
  assert(heldFront);
  checkOrientation((__bridge CMSampleBufferRef)heldFront, NO, YES);
}

static void stopDuringRawConversion(void)
{
  LiveOutputProbe *source = [[LiveOutputProbe alloc] initWithWidth:1632 height:918 sensor:kPianoCameraFront];
  setupLiveFixture(NO);
  live.failStop = NO;
  rawWorkers.entered = dispatch_semaphore_create(0);
  rawWorkers.resume = dispatch_semaphore_create(0);
  atomic_init(&rawWorkers.completed, 0);
  assert([source startStreamAndReturnError:NULL]);
  await(live.firstWait);
  dispatch_semaphore_signal(live.allowFirst);
  await(rawWorkers.entered);

  dispatch_group_t stop = dispatch_group_create();
  dispatch_group_async(stop, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    assert([source stopStreamAndReturnError:NULL]);
  });
  await(live.stopping);
  dispatch_semaphore_signal(live.finishStop);
  assert(dispatch_group_wait(stop, dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC)));
  dispatch_semaphore_signal(rawWorkers.resume);
  assert(!dispatch_group_wait(stop, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)));
  assert(live.releases == 2 && !live.owner && !live.ring);
  rawWorkers.entered = rawWorkers.resume = nil;
}

static void liveConnectionLoss(void)
{
  LiveOutputProbe *source = [[LiveOutputProbe alloc] initWithWidth:1632 height:918 sensor:kPianoCameraFront];
  const unsigned firstClose = live.closes, firstStop = live.stops, firstUnmap = live.unmaps;
  source.observations = [NSMutableArray array];
  source.flags = [NSMutableArray array];
  live.closed = dispatch_semaphore_create(0);
  for (unsigned round = 0; round < 2; ++round) {
    setupLiveFixture(NO);
    live.fault = round == 0 ? waitFault : releaseFault;
    assert([source startStreamAndReturnError:NULL]);
    await(live.firstWait);
    [source hostTick:clock_gettime_nsec_np(CLOCK_UPTIME_RAW)];
    assert(source.observations.count == round);
    dispatch_semaphore_signal(live.allowFirst);
    await(live.waiting);
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    source.presentationTicks = mach_absolute_time();
    [source hostTick:now];
    assert(source.observations.count == round + 1);
    id lastSample = source.sample;

    dispatch_semaphore_signal(live.wake);
    await(live.stopping);
    [source hostTick:now + NSEC_PER_MSEC];
    assert(source.observations.count == round + 1 && source.sample == lastSample);
    dispatch_semaphore_signal(live.finishStop);
    await(live.closed); // Failure tears down all resources before an app calls Stop.
    assert(live.closes == firstClose + round + 1 && live.unmaps == firstUnmap + round + 1 &&
           live.stops == firstStop + round + 1 && !live.owner && !live.ring);
    checkOrientation((__bridge CMSampleBufferRef)lastSample, NO, YES);
  }
  assert([source stopStreamAndReturnError:NULL]);
  live.closed = nil;
  live.fault = noFault;
}

static void boundedPools(void)
{
  CVPixelBufferPoolRef pools[2] = {NULL, NULL};
  CVPixelBufferRef held[8] = {NULL};
  assert(!makePool(1632, 918, kCVPixelFormatType_32BGRA, &pools[0]) &&
         !makePool(640, 480, kCVPixelFormatType_32BGRA, &pools[1]));
  for (unsigned i = 0; i < 8; ++i) { held[i] = borrowPixel(pools[i / 4], 4); assert(held[i]); }
  assert(!borrowPixel(pools[0], 4) && !borrowPixel(pools[1], 4));
  CVPixelBufferRelease(held[0]);
  held[0] = borrowPixel(pools[0], 4);
  assert(held[0]);
  for (unsigned i = 0; i < 8; ++i) CVPixelBufferRelease(held[i]);
  CVPixelBufferPoolRelease(pools[0]); CVPixelBufferPoolRelease(pools[1]);
}

static uint64_t monotonicMs(void)
{
  return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000ULL;
}

static NSUInteger countMatchingWidth(OutputProbe *source, size_t width)
{
  NSUInteger matched = 0;
  @synchronized (source) {
    for (NSDictionary *frame in source.observations)
      if ([frame[@"width"] unsignedIntegerValue] == width) ++matched;
  }
  return matched;
}

static BOOL waitForCount(OutputProbe *source, NSUInteger target, size_t widthFilter, uint64_t timeoutMs)
{
  const uint64_t deadline = monotonicMs() + timeoutMs;
  for (;;) {
    NSUInteger n = widthFilter ? countMatchingWidth(source, widthFilter) : 0;
    if (!widthFilter) {
      @synchronized (source) { n = source.observations.count; }
    }
    if (n >= target) return YES;
    if (monotonicMs() >= deadline) return NO;
    usleep(10000);
  }
}

static void checkTimeline(OutputProbe *source)
{
  assert(source.flags.count == source.observations.count);
  uint64_t previous = 0;
  NSUInteger width = 0;
  CMTime duration = kCMTimeInvalid;
  for (NSUInteger i = 0; i < source.observations.count; ++i) {
    NSDictionary *frame = source.observations[i];
    const uint64_t now = [frame[@"ns"] unsignedLongLongValue];
    const NSUInteger nextWidth = [frame[@"width"] unsignedIntegerValue];
    const CMTime nextDuration = CMTimeMakeFromDictionary((__bridge CFDictionaryRef)frame[@"duration"]);
    const uint64_t interval = (uint64_t)llround(CMTimeGetSeconds(nextDuration) * NSEC_PER_SEC);
    assert(now > previous);
    const BOOL discontinuity = previous && (width != nextWidth || CMTimeCompare(duration, nextDuration) != 0 ||
                                            now - previous > PIANO_OUTPUT_MAX_SOURCE_AGE_NS + interval);
    assert(source.flags[i].unsignedIntValue == (discontinuity ? CMIOExtensionStreamDiscontinuityFlagSampleDropped :
                                                               CMIOExtensionStreamDiscontinuityFlagNone));
    previous = now;
    width = nextWidth;
    duration = nextDuration;
  }
}

static void timer(void)
{
  OutputProbe *source = [[OutputProbe alloc] initWithWidth:1280 height:720 sensor:0];
  source.observations = [NSMutableArray array];
  source.flags = [NSMutableArray array];
  for (unsigned round = 0; round < 3; ++round) {
    const int firstFps = round == 0 ? 15 : 30;
    assert(set(source, @(streamVGA), CMTimeMake(1, firstFps), CMTimeMake(1, firstFps)));
    const uint64_t startMs = monotonicMs();
    assert([source startStreamAndReturnError:NULL]);
    assert(waitForCount(source, 6, 640, 2500));
    NSUInteger firstCount = 0;
    @synchronized (source) { firstCount = source.observations.count; }
    const uint64_t elapsedMs = monotonicMs() - startMs;
    // Check the upper rate bound with room for timer coalescing.
    assert(firstCount >= 6 && firstCount <= elapsedMs * firstFps / 1000 + 3);
    assert(set(source, @(streamBGRA), kCMTimeInvalid, kCMTimeInvalid));
    assert(waitForCount(source, 3, 1280, 2500));
    const NSUInteger compatBeforeResume = countMatchingWidth(source, 640);
    assert(set(source, @(streamVGA), CMTimeMake(1, 24), CMTimeMake(1, 24)));
    assert(waitForCount(source, compatBeforeResume + 3, 640, 2500));
    assert([source stopStreamAndReturnError:NULL]);
    checkTimeline(source);
    unsigned compat = 0, native = 0;
    for (NSDictionary *frame in source.observations) {
      const BOOL isCompat = [frame[@"width"] unsignedIntValue] == 640;
      const int fps = isCompat ? (native ? 24 : firstFps) : 15;
      assert(CMTimeCompare(CMTimeMakeFromDictionary((__bridge CFDictionaryRef)frame[@"duration"]), CMTimeMake(1, fps)) == 0);
      if (isCompat) { ++compat; assert([frame[@"height"] unsignedIntValue] == 480); }
      else { ++native; assert([frame[@"width"] unsignedIntValue] == 1280 && [frame[@"height"] unsignedIntValue] == 720); }
    }
    assert(compat >= 9 && native >= 3);
    [source.observations removeAllObjects];
    [source.flags removeAllObjects];
  }
}

static void encoderHold(void)
{
  for (unsigned index = 0; index < kPianoOutputFormatCount; ++index) {
    HoldingProbe *source = [[HoldingProbe alloc] initWithWidth:1280 height:720 sensor:0];
    source.observations = [NSMutableArray array];
    source.flags = [NSMutableArray array];
    source.held = [NSMutableArray array];
    source.hold = 18;
    const int fps = index == streamBGRA ? 15 : 30;
    assert(set(source, @(index), CMTimeMake(1, fps), CMTimeMake(1, fps)));
    assert([source startStreamAndReturnError:NULL]);
    // Instrumented plane validation can take longer than the HD timer interval.
    const uint64_t timeoutMs = __has_feature(thread_sanitizer) ? 20000 : (fps == 30 ? 4000 : 6000);
    assert(waitForCount(source, 26, 0, timeoutMs));
    assert([source stopStreamAndReturnError:NULL]);
    NSUInteger sent = source.observations.count;
    printf("encoder hold index=%u: %lu frames delivered while the client held the last 18\n", index, (unsigned long)sent);
    assert(sent >= 26);   // 30 or 15 fps; with the old 4-buffer bound this stopped at 4
    checkTimeline(source);
    [source.held removeAllObjects];
  }
}

static void poolMemory(void)
{
  // the memory a client can pin through each bounded pool (IOSurface allocations, page rounded)
  const struct { int w, h; OSType type; const char *what; } pools[] = {
    {640, 480, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, "640x480 420v"},
    {1280, 720, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, "1280x720 420v"},
    {1920, 1080, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, "1920x1080 420v"},
    {1632, 918, kCVPixelFormatType_32BGRA, "1632x918 BGRA (front native)"},
    {2040, 1536, kCVPixelFormatType_32BGRA, "2040x1536 BGRA (rear native)"},
  };
  for (unsigned p = 0; p < sizeof pools / sizeof pools[0]; ++p) {
    CVPixelBufferPoolRef pool = NULL;
    NSDictionary *attrs = @{(id)kCVPixelBufferWidthKey: @(pools[p].w), (id)kCVPixelBufferHeightKey: @(pools[p].h),
                            (id)kCVPixelBufferPixelFormatTypeKey: @(pools[p].type), (id)kCVPixelBufferIOSurfacePropertiesKey: @{}};
    assert(!CVPixelBufferPoolCreate(NULL, NULL, (__bridge CFDictionaryRef)attrs, &pool));
    CVPixelBufferRef held[kPianoDeliveryBuffers];
#ifndef PIANO_CAMERA_HOST_HEAP
    IOSurfaceID ids[kPianoDeliveryBuffers];
#endif
    size_t bytes = 0;
    for (unsigned i = 0; i < kPianoDeliveryBuffers; ++i) {
      held[i] = borrowPixel(pool, kPianoDeliveryBuffers);
      assert(held[i]);
#ifdef PIANO_CAMERA_HOST_HEAP
      bytes += CVPixelBufferGetDataSize(held[i]);
#else
      IOSurfaceRef surface = CVPixelBufferGetIOSurface(held[i]);
      assert(surface);
      bytes += IOSurfaceGetAllocSize(surface);
      ids[i] = IOSurfaceGetID(surface);
      IOSurfaceRef lookup = IOSurfaceLookup(ids[i]);
      assert(lookup);
      CFRelease(lookup);
#endif
    }
    assert(!borrowPixel(pool, kPianoDeliveryBuffers));
    printf("pool bound %s: %u buffers, %.1f MB at most\n", pools[p].what, (unsigned)kPianoDeliveryBuffers, bytes / 1048576.0);
    for (unsigned i = 0; i < kPianoDeliveryBuffers; ++i) CVPixelBufferRelease(held[i]);
    CVPixelBufferPoolFlush(pool, kCVPixelBufferPoolFlushExcessBuffers);
#ifndef PIANO_CAMERA_HOST_HEAP
    for (unsigned i = 0; i < kPianoDeliveryBuffers; ++i) assert(!IOSurfaceLookup(ids[i]));
#endif
    CVPixelBufferPoolRelease(pool);
  }
}

static void repeatedAndStalled(void)
{
  SyntheticSource *source = [[SyntheticSource alloc] initWithWidth:1632 height:918 sensor:kPianoCameraFront];
  source.observations = [NSMutableArray array];
  source.flags = [NSMutableArray array];
  assert(set(source, @(streamVGA), CMTimeMake(1, 30), CMTimeMake(1, 30)));
  assert([source startStreamAndReturnError:NULL]);
  const uint64_t interval = NSEC_PER_SEC / 30;
  source.now = NSEC_PER_SEC;
  [source hostTick:source.now];
  assert(source.observations.count == 0);
  uint64_t lastSourceTime = 0;
  for (unsigned sequence = 1; sequence <= 3; ++sequence) {
    source.now += interval;
    lastSourceTime = source.now;
    [source feed:sequence drops:sequence * 3];
    [source hostTick:source.now];
    source.now += interval;
    [source hostTick:source.now];
  }
  assert(source.observations.count == 6 && source.flags.count == 6 && source.renderedFrames == 3);
  for (unsigned i = 0; i < 6; ++i) {
    assert([source.observations[i][@"sequence"] unsignedIntValue] == 1 + i / 2);
    assert(source.flags[i].unsignedIntValue == CMIOExtensionStreamDiscontinuityFlagNone);
  }
  source.now = lastSourceTime + PIANO_OUTPUT_MAX_SOURCE_AGE_NS;
  [source hostTick:source.now];
  assert(source.observations.count == 7 && source.flags[6].unsignedIntValue == CMIOExtensionStreamDiscontinuityFlagNone);
  ++source.now;
  [source hostTick:source.now];
  assert(source.observations.count == 7);
  source.now += interval;
  [source feed:4 drops:12];
  [source hostTick:source.now];
  assert(source.observations.count == 8 && [source.observations[7][@"sequence"] unsignedIntValue] == 4);
  assert(source.flags[7].unsignedIntValue == CMIOExtensionStreamDiscontinuityFlagSampleDropped);
  source.now += interval;
  [source hostTick:source.now];
  assert(source.observations.count == 9 && source.renderedFrames == 4 &&
         source.flags[8].unsignedIntValue == CMIOExtensionStreamDiscontinuityFlagNone);
  assert([source stopStreamAndReturnError:NULL]);
  [source hostTick:source.now + interval];
  assert(source.observations.count == 9);
}

static void durationDiscontinuities(void)
{
  SyntheticSource *source = [[SyntheticSource alloc] initWithWidth:1632 height:918 sensor:kPianoCameraFront];
  source.observations = [NSMutableArray array];
  source.flags = [NSMutableArray array];
  assert(set(source, @(streamVGA), CMTimeMake(1, 30), CMTimeMake(1, 30)));
  assert([source startStreamAndReturnError:NULL]);
  source.now = NSEC_PER_SEC;
  void (^publish)(int, CMIOExtensionStreamDiscontinuityFlags) = ^(int fps, CMIOExtensionStreamDiscontinuityFlags flags) {
    const NSUInteger sequence = source.observations.count + 1;
    source.now += NSEC_PER_SEC / fps;
    [source feed:sequence drops:0];
    [source hostTick:source.now];
    assert(source.observations.count == sequence && source.flags.lastObject.unsignedIntValue == flags);
  };
  publish(30, CMIOExtensionStreamDiscontinuityFlagNone);

  // Widen only the duration ceiling while keeping the output cadence and format.
  assert(set(source, nil, kCMTimeInvalid, CMTimeMake(1, 15)));
  state(source, streamVGA, 30, 15);
  publish(30, CMIOExtensionStreamDiscontinuityFlagNone);

  // An active duration change still breaks the timeline, even if a ceiling update follows it before the next sample.
  assert(set(source, nil, CMTimeMake(1, 24), kCMTimeInvalid));
  state(source, streamVGA, 24, 15);
  assert(set(source, nil, kCMTimeInvalid, CMTimeMake(1, 20)));
  state(source, streamVGA, 24, 20);
  publish(24, CMIOExtensionStreamDiscontinuityFlagSampleDropped);

  // A ceiling below the existing duration changes the active duration through reconciliation.
  assert(set(source, nil, kCMTimeInvalid, CMTimeMake(1, 30)));
  state(source, streamVGA, 30, 30);
  publish(30, CMIOExtensionStreamDiscontinuityFlagSampleDropped);

  assert(set(source, nil, CMTimeMake(1, 15), kCMTimeInvalid));
  publish(15, CMIOExtensionStreamDiscontinuityFlagSampleDropped);
  assert(set(source, @(streamBGRA), kCMTimeInvalid, kCMTimeInvalid));
  state(source, streamBGRA, 15, 15);
  publish(15, CMIOExtensionStreamDiscontinuityFlagSampleDropped);
  publish(15, CMIOExtensionStreamDiscontinuityFlagNone);
  assert([source stopStreamAndReturnError:NULL]);
  checkTimeline(source);
}

// ------------------------------------------------------------------------------------------------ the kext's pixel path
// The provider with a hardware NV12 source (gPix): three 420f BT.601 formats at up to 30 fps, the 1080p one the copied ring frame
// itself, the others resized from it with a centre crop; RAW frames refused; a kext answering the other mode restarts the provider.
@interface PixProbe : PianoStreamSource
@property(nonatomic) uint64_t now;
@property(nonatomic, strong) NSMutableArray<NSDictionary *> *seen;
@end
@implementation PixProbe
- (BOOL)openLiveAndReturnError:(NSError **)outError { return YES; }
- (void)readLive {}
- (void)tick {}
- (IOReturn)stopLive:(PianoCameraLiveStatus *)state
{
  state->state = kPianoCameraStopped;
  state->cleanOff = 1;
  return kIOReturnSuccess;
}
- (void)publish:(CVPixelBufferRef)pb ticks:(uint64_t)ticks sequence:(uint64_t)sequence drops:(uint64_t)drops
{
  [super publish:pb ticks:CMClockConvertHostTimeToSystemUnits(CMTimeMake(self.now, NSEC_PER_SEC)) sequence:sequence drops:drops];
}
- (void)deliverSample:(CMSampleBufferRef)sample discontinuity:(CMIOExtensionStreamDiscontinuityFlags)flags hostTime:(uint64_t)ns
{
  CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(sample);
  assert(CVPixelBufferGetPixelFormatType(pb) == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange && CVPixelBufferGetPlaneCount(pb) == 2);
  assert(CMVideoFormatDescriptionMatchesImageBuffer(CMSampleBufferGetFormatDescription(sample), pb));
  BOOL advertised = NO;
  for (CMIOExtensionStreamFormat *format in self.formats)
    advertised |= CMVideoFormatDescriptionMatchesImageBuffer(format.formatDescription, pb);
  assert(advertised);
  const CFStringRef keys[] = {kCVImageBufferColorPrimariesKey, kCVImageBufferTransferFunctionKey, kCVImageBufferYCbCrMatrixKey};
  const CFStringRef expected[] = {kCVImageBufferColorPrimaries_ITU_R_709_2, kCVImageBufferTransferFunction_sRGB,
                                  kCVImageBufferYCbCrMatrix_ITU_R_601_4};
  for (unsigned i = 0; i < 3; ++i) {
    CFTypeRef attachment = CVBufferCopyAttachment(pb, keys[i], NULL);
    assert(attachment && CFEqual(attachment, expected[i]));
    CFRelease(attachment);
  }
  const size_t w = CVPixelBufferGetWidth(pb), h = CVPixelBufferGetHeight(pb);
  assert(!CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly));
  const uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(pb, 0), *uv = CVPixelBufferGetBaseAddressOfPlane(pb, 1);
  const size_t ys = CVPixelBufferGetBytesPerRowOfPlane(pb, 0), uvs = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
  // The source: luma 60 left of centre and 180 right of it, 20 more in the lower half; chroma 90/170 everywhere.
  for (size_t row = 0; row < h; row += 7)
    for (size_t x = 0; x < w; x += 5) {
      if (x + 3 >= w / 2 && x <= w / 2 + 3) continue;       // the resampled edge
      if (row + 3 >= h / 2 && row <= h / 2 + 3) continue;
      assert(y[row * ys + x] == (x < w / 2 ? 60 : 180) + (row < h / 2 ? 0 : 20));
    }
  for (size_t row = 0; row < h / 2; row += 5)
    for (size_t x = 0; x + 1 < w; x += 6) assert(uv[row * uvs + x] == 90 && uv[row * uvs + x + 1] == 170);
  CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
  @synchronized (self) {
    [self.seen addObject:@{@"width": @(w), @"height": @(h), @"buffer": [NSValue valueWithPointer:pb]}];
  }
  [super deliverSample:sample discontinuity:flags hostTime:ns];
}
@end

@implementation PianoStreamSource (HostPix)
- (void)hostMapRing:(uint8_t *)ring bytes:(uint64_t)bytes
{
  _raw = (mach_vm_address_t)(uintptr_t)ring;
  _rawSize = bytes;
}
// The capture queue's step for one leased frame: a source buffer, the copy, the sequence accepted.
- (CVPixelBufferRef)hostCopyNv12:(const PianoCameraLiveFrame *)frame CF_RETURNS_RETAINED
{
  CVPixelBufferRef pb = borrowPixel(_sourcePool, kPianoDeliveryBuffers);
  assert(pb && [self copyNv12:frame pixel:pb]);
  _lastReadSequence = frame->sequence;
  return pb;
}
@end

static unsigned modeChanges;
static void countModeChange(void) { ++modeChanges; }

static void pixelPath(void)
{
  gPix = YES;
  gModeChanged = countModeChange;
  // The size asked for is ignored in this mode: the kext's 1920x1080 is the source for either sensor.
  PixProbe *source = [[PixProbe alloc] initWithWidth:1632 height:918 sensor:kPianoCameraFront];
  assert(source && source.formats.count == 3);
  source.seen = [NSMutableArray array];
  const int32_t sizes[3][2] = {{1920, 1080}, {1280, 720}, {640, 480}};
  for (unsigned i = 0; i < 3; ++i) {
    CMIOExtensionStreamFormat *format = source.formats[i];
    const CMVideoDimensions d = CMVideoFormatDescriptionGetDimensions(format.formatDescription);
    assert(d.width == sizes[i][0] && d.height == sizes[i][1]);
    assert(CMFormatDescriptionGetMediaSubType(format.formatDescription) == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange);
    assert(!CMTimeCompare(format.minFrameDuration, CMTimeMake(1, 30)) && !CMTimeCompare(format.maxFrameDuration, CMTimeMake(1, 15)));
  }
  source.stream = [CMIOExtensionStream streamWithLocalizedName:@"pix" streamID:[NSUUID UUID]
                                    direction:CMIOExtensionStreamDirectionSource clockType:CMIOExtensionStreamClockTypeHostTime
                                       source:source];
  // One NV12 frame in ring slot 1, with a stride wider than the picture.
  const uint32_t stride = 1984, bytes = stride * 1080 * 3 / 2;
  uint8_t *ring = calloc(kPianoCameraSlots, kPianoCameraSlotBytes), *slot = ring + kPianoCameraSlotBytes;
  assert(ring);
  for (uint32_t row = 0; row < 1080; ++row)
    for (uint32_t x = 0; x < stride; ++x) slot[(size_t)row * stride + x] = x >= 1920 ? 255 : (uint8_t)((x < 960 ? 60 : 180) + (row < 540 ? 0 : 20));
  for (uint32_t row = 0; row < 540; ++row)
    for (uint32_t x = 0; x < stride; ++x) slot[(size_t)(1080 + row) * stride + x] = x >= 1920 ? 255 : (x & 1 ? 170 : 90);
  const uint64_t ringBytes = kPianoCameraSlots * (uint64_t)kPianoCameraSlotBytes;
  [source hostMapRing:ring bytes:ringBytes];
  PianoCameraLiveFrame frame = {.version = kPianoCameraLiveVersion, .sensor = kPianoCameraFront, .slot = 1, .width = 1920, .height = 1080,
                                .stride = stride, .bayer = kPianoCameraNV12, .bytes = bytes, .sequence = 1, .sofTicks = 1};
  assert(validPixFrame(&frame, kPianoCameraFront, ringBytes, 0));
  // Refused: a RAW frame, another size, a stride/length that do not agree, a stale sequence, the other sensor, past the map.
  PianoCameraLiveFrame bad = frame;
  bad.bayer = kPianoCameraBGGR;
  assert(!validPixFrame(&bad, kPianoCameraFront, ringBytes, 0));
  bad = frame;
  bad.width = 1280;
  assert(!validPixFrame(&bad, kPianoCameraFront, ringBytes, 0));
  bad = frame;
  bad.bytes -= 1;
  assert(!validPixFrame(&bad, kPianoCameraFront, ringBytes, 0));
  bad = frame;
  bad.stride = 1918;
  assert(!validPixFrame(&bad, kPianoCameraFront, ringBytes, 0));
  assert(!validPixFrame(&frame, kPianoCameraFront, ringBytes, 1) && !validPixFrame(&frame, kPianoCameraRear, ringBytes, 0));
  assert(!validPixFrame(&frame, kPianoCameraFront, kPianoCameraSlotBytes, 0));
  assert(!validLiveFrame(&frame, kPianoCameraFront, ringBytes, 0));   // and the RAW path refuses this one

  NSError *error = nil;
  assert([source startStreamAndReturnError:&error]);
  [source hostMapRing:ring bytes:ringBytes];
  for (unsigned i = 0; i < 3; ++i) {
    assert(set(source, @(i), CMTimeMake(1, 30), CMTimeMake(1, 30)));
    frame.sequence = i + 1;
    CVPixelBufferRef pb = [source hostCopyNv12:&frame];
    source.now = (i + 1) * 100 * NSEC_PER_MSEC;
    // At 30 fps the frame is published as it arrives, not on the timer.
    [source acceptSource:pb sequence:frame.sequence drops:0 sourceNs:source.now];
    assert(source.seen.count == i + 1);
    NSDictionary *got = source.seen.lastObject;
    assert([got[@"width"] intValue] == sizes[i][0] && [got[@"height"] intValue] == sizes[i][1]);
    // The 1080p format delivers the copied frame itself; the others a resized buffer.
    assert(([got[@"buffer"] pointerValue] == pb) == (i == 0));
    CVPixelBufferRelease(pb);
  }
  // A client that asks for 15 fps keeps the timer's cadence: an arriving frame waits for the tick.
  assert(set(source, @0, CMTimeMake(1, 15), CMTimeMake(1, 15)) && !set(source, @3, kCMTimeInvalid, kCMTimeInvalid));
  frame.sequence = 4;
  CVPixelBufferRef slow = [source hostCopyNv12:&frame];
  source.now = 400 * NSEC_PER_MSEC;
  [source acceptSource:slow sequence:4 drops:0 sourceNs:source.now];
  assert(source.seen.count == 3);
  [source hostTick:source.now];
  assert(source.seen.count == 4 && [source.seen.lastObject[@"buffer"] pointerValue] == slow);
  CVPixelBufferRelease(slow);
  [source hostMapRing:NULL bytes:0];   // the test's ring is not an IOKit mapping
  assert([source stopStreamAndReturnError:&error]);
  free(ring);

  // The mode asked of the kext at stream start: the same as at launch goes on; the other one fails the start and restarts.
  live.waiting = dispatch_semaphore_create(0);
  const unsigned answers[4][2] = {{0, 0}, {1, 0}, {2, 1}, {2, 0}};   // {the kext's answer, the provider's gPix}
  for (unsigned i = 0; i < 4; ++i) {
    gPix = answers[i][1];
    live.modeAnswer = answers[i][0];
    PianoStreamSource *real = [[PianoStreamSource alloc] initWithWidth:1632 height:918 sensor:kPianoCameraFront];
    assert(real);
    const unsigned before = modeChanges, asked = live.modes;
    const BOOL mismatch = (answers[i][0] == 2) != answers[i][1];
    if (mismatch) {
      assert(![real startStreamAndReturnError:&error] && modeChanges == before + 1 && live.modes == asked + 1 && !live.owner);
    } else {
      // (the matching cases go on to Start: the lifecycle scenarios cover that path with the selector answered "unsupported")
      assert(modeChanges == before);
    }
  }
  live.waiting = nil;
  live.modeAnswer = 0;
  gPix = NO;
  gModeChanged = restartProvider;
}

int main(void)
{
  @autoreleasepool {
    gLog = os_log_create("com.unixnu.PianoCamera", "host-tests");
    metadata();
    invalidFrames();
    lifecycle();
    liveSwitch();
    stopDuringRawConversion();
    liveConnectionLoss();
    boundedPools();
    timer();
    repeatedAndStalled();
    durationDiscontinuities();
    encoderHold();
    poolMemory();
    pixelPath();
    puts("PASS 13 camera provider scenarios (including 18 live samples across all four formats, and the kext's NV12 pixel path)");
  }
  return 0;
}
