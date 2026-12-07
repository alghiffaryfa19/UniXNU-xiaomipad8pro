// SPDX-License-Identifier: GPL-2.0-or-later
#import <Foundation/Foundation.h>
#include <IOKit/IOKitLib.h>
#include <assert.h>
#include <errno.h>
#include <sys/sysctl.h>
#include <unistd.h>

static int stubSysctl(const char *, void *, size_t *, void *, size_t);
static uid_t stubUid(void);
static CFTypeRef stubProperty(io_registry_entry_t, CFStringRef, CFAllocatorRef, IOOptionBits);
static kern_return_t stubTell(io_registry_entry_t, CFTypeRef);
static uint64_t stubClock(clockid_t);
#define sysctlbyname stubSysctl
#define geteuid stubUid
#define IORegistryEntryCreateCFProperty stubProperty
#define IORegistryEntrySetCFProperties stubTell
#define clock_gettime_nsec_np stubClock
#define main brightnessSyncMain
#include "../piano-brightness-sync.m"
#undef main

static enum { full, legacy, denied, truncated, unterminated, embeddedNul, empty, oversized } bootReply;
static unsigned sysctlCalls, leaseWrites, syncWrites, moveWrites;
static int leaseValue;
static int64_t moveValue;
static bool refuseMove;
static id requestedFlag, generation, generationDuringSync, replyDuringSync;
static id panelParams, panelDuringSync;
static bool guarded = true;
static uint64_t timeMs = 1000;

static uid_t stubUid(void) { return 501; }
static uint64_t stubClock(clockid_t clock) { assert(clock == CLOCK_UPTIME_RAW); return timeMs * 1000000; }

static int stubSysctl(const char *name, void *old, size_t *size, void *new, size_t newSize)
{
  assert(new == NULL && newSize == 0 && *size == PIANO_BOOT_ARGS_MAX);
  const bool fallback = sysctlCalls++ == 1;
  assert(!strcmp(name, fallback ? "kern.bootargs" : "kern.piano_bootargs"));
  static const char flags[] = "piano-backlight-native=1\tpiano-backlight-auto=1";
  if (!fallback && bootReply == legacy) {
    errno = ENOENT;
    return -1;
  }
  if (bootReply == denied || bootReply == truncated) {
    memcpy(old, flags, sizeof flags);
    errno = bootReply == denied ? EPERM : ENOMEM;
    return -1;
  }
  if (bootReply == empty || bootReply == oversized) {
    *size = bootReply == empty ? 0 : PIANO_BOOT_ARGS_MAX + 1;
    return 0;
  }
  if (bootReply == full) {
    memset(old, ' ', *size);
    memcpy((char *)old + *size - sizeof flags, flags, sizeof flags);
    return 0;
  }
  memcpy(old, flags, sizeof flags);
  *size = sizeof flags;
  if (bootReply == unterminated) ((char *)old)[*size - 1] = ' ';
  if (bootReply == embeddedNul) {
    ((char *)old)[*size] = '\0';
    ++*size;
  }
  return 0;
}

static CFTypeRef stubProperty(io_registry_entry_t service, CFStringRef key, CFAllocatorRef alloc, IOOptionBits options)
{
  assert(service == 1 && alloc == kCFAllocatorDefault && options == 0);
  if (CFEqual(key, CFSTR("IODisplayParameters"))) return CFBridgingRetain(panelParams);
  if (CFEqual(key, CFSTR("piano-backlight-native-implementation"))) return CFRetain(CFSTR("PianoBacklightNativeV1"));
  if (CFEqual(key, CFSTR("piano-backlight-auto-requested"))) return CFBridgingRetain(requestedFlag);
  if (CFEqual(key, CFSTR("piano-backlight-sync-generation"))) return CFBridgingRetain(generation);
  if (CFEqual(key, CFSTR("piano-backlight-sync-guarded"))) return guarded ? CFRetain(kCFBooleanTrue) : NULL;
  return CFRetain(kCFBooleanTrue);
}

static kern_return_t stubTell(io_registry_entry_t service, CFTypeRef properties)
{
  assert(service == 1);
  NSDictionary *values = (__bridge NSDictionary *)properties;
  if (values[@"piano-backlight-managed"]) {
    assert(values.count == 1);
    ++leaseWrites;
    leaseValue = [values[@"piano-backlight-managed"] intValue];
  } else {
    if (guarded) assert(values.count == 2 && [values[@"piano-backlight-sync-generation"] isEqual:generation]);
    else assert(values.count == 1);
    if (values[@"piano-backlight-moved"]) {
      ++moveWrites;
      moveValue = [values[@"piano-backlight-moved"] longLongValue];
      if (refuseMove) return kIOReturnNotReady;
    } else {
      assert(values[@"piano-backlight-sync"]);
      ++syncWrites;
      if (generationDuringSync) generation = generationDuringSync;
      if (panelDuringSync) panelParams = panelDuringSync;
    }
  }
  return KERN_SUCCESS;
}

@interface TestClient : NSObject <PianoDisplayServicesClient>
@property id reply;
@property id generationDuringRead;
@property unsigned sets;
@end

@implementation TestClient
- (id)copyPropertyForKey:(NSString *)key
{
  assert([key isEqualToString:@"DisplayNitsKey"]);
  if (replyDuringSync && syncWrites) self.reply = replyDuringSync;
  if (self.generationDuringRead) generation = self.generationDuringRead;
  return self.reply;
}
- (BOOL)setProperty:(id)value withKey:(NSString *)key
{
  assert([key isEqualToString:@"DisplayNitsKey"]);
  ++_sets;
  self.reply = value;
  return YES;
}
@end

static void testBootArgs(void)
{
  for (bootReply = full; bootReply <= oversized; ++bootReply) {
    sysctlCalls = 0;
    assert(kextReady(IO_OBJECT_NULL) == (bootReply <= legacy ? bootArgsReady : notReady));
    assert(sysctlCalls == (bootReply == legacy ? 2u : 1u));
  }
  assert(bootArgEnabled("piano-backlight-auto=0\tpiano-backlight-auto=1 ", "piano-backlight-auto"));
  assert(!bootArgEnabled("piano-backlight-auto=1 piano-backlight-auto=0", "piano-backlight-auto"));
  assert(!bootArgEnabled("piano-backlight-auto-extra=1 piano-backlight-auto=", "piano-backlight-auto"));

  // Registry readiness survives clipped or denied boot arguments, including an explicitly manual panel.
  bootReply = denied;
  sysctlCalls = 0;
  requestedFlag = @NO;
  assert(kextReady(1) == registryReady && sysctlCalls == 0);
}

static void testInputs(void)
{
  assert(coreMilliNits(@(26.1595)) == 26160 && coreMilliNits(@(-0.0)) == 0);
  assert(coreMilliNits(@(PBS_MAX_MILLINITS / 1000.0)) == PBS_MAX_MILLINITS);
  assert(pbs_fixed(PBS_MAX_MILLINITS) <= INT32_MAX && pbs_fixed(PBS_MAX_MILLINITS + 1) > INT32_MAX);
  for (id value in @[@YES, @"12", [NSNull null], @(-0.1), @(NAN), @(INFINITY), @(DBL_MAX), @(PBS_MAX_MILLINITS + 1)]) {
    assert(coreMilliNits(value) == -1);
    assert(positiveMilliNits(value) == 0);
  }
  assert(coreMilliNits(@32768.0) == -1);
  assert(coreMilliNits(nil) == -1 && panelValue(nil) == 0 && panelValue(@[]) == 0);
  assert(panelValue(@{@"BrightnessMilliNits": @7000}) == 0);
  assert(panelValue(@{@"BrightnessMilliNits": @{@"min": @2000, @"max": @600000, @"value": @7000.5}}) == 0);
  assert(panelValue(@{@"BrightnessMilliNits": @{@"min": @2000, @"max": @600000, @"value": @700000}}) == 0);

  TestClient *client = [TestClient new];
  client.reply = @26.16;
  gClient = client;
  gBacklight = 1;
  pbs_init(&gState);
  requestedFlag = @YES;
  panelParams = @{@"BrightnessMilliNits": @{@"min": @2000, @"max": @600000, @"value": @(-1)}};
  evaluate();
  assert(leaseWrites == 0 && gState.level == 0);
  panelParams = @{@"BrightnessMilliNits": @{@"min": @2000, @"max": @600000, @"value": @26160}};
  assert(panelMilliNits(gBacklight) == 26160);
  requestedFlag = @1;
  sysctlCalls = 0;
  bootReply = full;
  evaluate();
  assert(leaseWrites == 0 && gState.level == 0 && sysctlCalls == 1);
  requestedFlag = @YES;
  evaluate();
  assert(leaseWrites == 1 && leaseValue == kLeaseS && gLeaseHeld);
}

static void testSyncGeneration(void)
{
  TestClient *client = [TestClient new];
  gClient = client;
  panelParams = @{ @"BrightnessMilliNits": @{ @"min": @2293, @"max": @600000, @"value": @32127 } };
  for (id value in @[@YES, @(-1), @1.0, @((uint64_t)UINT32_MAX + 1), @"1"]) {
    generation = value;
    assert(syncGeneration(gBacklight) == 0);
  }
  generation = @1;
  client.reply = @32.127;
  evaluate();
  assert(gSyncGeneration == 1 && gState.expected == 32127 && gState.level == 32127);

  // Both evaluations see an identical lit panel. In between, blank/wake happened and CoreBrightness restored a preference.
  timeMs += 2000;
  generation = @3;
  client.reply = @600;
  gLastSynced = 32127;
  evaluate();
  assert(gSyncGeneration == 3 && gState.expected == 600000 && gState.level_since == timeMs && gLastSynced == 0 && gMoves == 0);
  struct pbs_state copy = gState;
  assert(pbs_decide(&copy, timeMs + PBS_SETTLE_MS, 32127, 1, 1, 1, 600000) == PBS_SYNC);
  assert(pbs_decide(&copy, timeMs + 10, 32127, 1, 1, 1, 55000) == PBS_MOVED);

  // A boundary during a CoreBrightness call also invalidates an otherwise actionable observation.
  timeMs += 200;
  client.reply = @480;
  client.generationDuringRead = @4;
  evaluate();
  assert(gSyncGeneration == 3 && gState.expected == 600000 && gMoves == 0 && gSyncs == 0);
  client.generationDuringRead = nil;
  evaluate();
  assert(gSyncGeneration == 4 && gState.expected == 480000 && gState.level_since == timeMs && leaseWrites == 1);

  // A missing property does not create a new generation. A small real slider move still gets through.
  generation = nil;
  client.reply = @478;
  evaluate();
  assert(gSyncGeneration == 4 && gState.expected == 480000 && moveWrites == 0);
  generation = @4;
  refuseMove = true;
  evaluate();
  assert(moveWrites == 1 && gMoves == 0 && gState.expected == 480000);
  refuseMove = false;
  evaluate();
  assert(moveWrites == 2 && gMoves == 1 && moveValue == pbs_fixed(478000) && gState.expected == 478000);
  evaluate();
  assert(moveWrites == 2);
}

static void testSyncRaces(void)
{
  TestClient *client = [TestClient new];
  gClient = client;
  client.reply = @600;
  generation = @6;
  evaluate();
  assert(gState.expected == 600000 && gSyncGeneration == 6);
  timeMs += PBS_SETTLE_MS;
  replyDuringSync = @32.2;   // a user move close to the panel, while the sync announcement is in flight
  evaluate();
  assert(syncWrites == 1 && client.sets == 0 && gSyncs == 0 && gState.expected == 600000);
  replyDuringSync = nil;
  evaluate();
  assert(gMoves == 2 && moveValue == pbs_fixed(32200) && gState.expected == 32200);

  // Another boundary lands inside the announcement. The next stable observation is the restore baseline.
  generation = @8;
  client.reply = @600;
  evaluate();
  timeMs += PBS_SETTLE_MS;
  generationDuringSync = @10;
  evaluate();
  assert(syncWrites == 2 && client.sets == 0 && gSyncs == 0 && gSyncGeneration == 8);
  generationDuringSync = nil;
  client.reply = @500;
  evaluate();
  assert(gState.expected == 500000 && gSyncGeneration == 10 && gMoves == 2);
  timeMs += PBS_SETTLE_MS;
  // The ALS ramp advances during the announcement, leaving the announced value stale.
  id originalPanel = panelParams;
  panelDuringSync = @{ @"BrightnessMilliNits": @{ @"min": @2293, @"max": @600000, @"value": @36400 } };
  evaluate();
  assert(syncWrites == 3 && client.sets == 0 && gSyncs == 0);
  panelDuringSync = nil;
  evaluate();
  assert(gState.level == 36400 && gState.level_since == timeMs);
  panelParams = originalPanel;
  evaluate();
  timeMs += PBS_SETTLE_MS;
  evaluate();
  assert(syncWrites == 4 && client.sets == 1 && gSyncs == 1 && gState.expected == 32127);

  // A fresh daemon starts without a previous observation, even if the kext has kept its generation.
  resetObservation();
  gSyncGeneration = 0;
  gGuardedSync = guarded = false;   // older generation-aware kexts take untagged requests
  client.reply = @500;
  evaluate();
  assert(gSyncGeneration == 10 && gState.expected == 500000 && gMoves == 2 && client.sets == 1);
  client.reply = @480;
  evaluate();
  assert(gMoves == 3 && moveValue == pbs_fixed(480000));
}

static void testSignal(int sig)
{
  struct sigaction previous, after;
  dispatch_source_t signalSource = watchSignal(sig, &previous);
  assert(signalSource);
  const double now = CFAbsoluteTimeGetCurrent();
  CFRunLoopTimerRef send = CFRunLoopTimerCreateWithHandler(NULL, now + 0.05, 0, 0, 0, ^(CFRunLoopTimerRef timer) {
    (void)timer;
    assert(kill(getpid(), sig) == 0);
  });
  CFRunLoopTimerRef deadline = CFRunLoopTimerCreateWithHandler(NULL, now + 2, 0, 0, 0, ^(CFRunLoopTimerRef timer) {
    (void)timer;
    assert(false && "signal did not stop the run loop");
  });
  CFRunLoopAddTimer(CFRunLoopGetMain(), send, kCFRunLoopDefaultMode);
  CFRunLoopAddTimer(CFRunLoopGetMain(), deadline, kCFRunLoopDefaultMode);
  gExitStatus = 69;
  CFRunLoopRun();
  assert(gExitStatus == 0);
  releaseLease();
  assert(!gLeaseHeld && leaseValue == 0);
  unwatchSignal(signalSource, sig, &previous);
  assert(sigaction(sig, NULL, &after) == 0 && after.sa_handler == previous.sa_handler);
  CFRunLoopTimerInvalidate(send);
  CFRunLoopTimerInvalidate(deadline);
  CFRelease(send);
  CFRelease(deadline);
}

int main(void)
{
  @autoreleasepool {
    const char *args[] = {"piano-brightness-sync", "--run"};
    assert(brightnessSyncMain(2, args) == 77 && !gPort && leaseWrites == 0);
    testBootArgs();
    testInputs();
    testSyncGeneration();
    testSyncRaces();
    testSignal(SIGTERM);
    assert(leaseWrites == 2);
    testSignal(SIGINT);
    assert(leaseWrites == 2);   // no lease to revoke
    puts("sync daemon: readiness, input validation, wake and restart, slider moves, sync races, privileges and signal cleanup passed");
  }
}
