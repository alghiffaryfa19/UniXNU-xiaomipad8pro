// SPDX-License-Identifier: BSD-2-Clause-Patent
// The piano-osk-watch harness: fake preferences, a fake attach-bit property, fake HID enumeration and a fake
// activateSettings, so the full evaluate()/matched()/hidChanged() paths are host-tested (attach -> hide, detach ->
// show, boot without any keyboard -> show, the opt-out wins, the button tap pins the panel, our stand-in HID devices
// are excluded) with no real IOKit, AppKit or preference writes. The login-window branch is pinned to Aqua here: the
// real one is dlopen-guarded and is verified on the tablet (REA section 4).
#import <Foundation/Foundation.h>
#import <AppKit/AppKit.h>
#include <IOKit/IOKitLib.h>
#include <assert.h>
#include <sys/stat.h>
#include <dlfcn.h>

static CFTypeRef stubCopyValue(CFStringRef key, CFStringRef domain);
static void stubSetValue(CFStringRef key, CFTypeRef value, CFStringRef domain, CFStringRef user, CFStringRef host);
static Boolean stubSync(CFStringRef domain);
static int stubSystem(const char *command);
static CFTypeRef stubProperty(io_registry_entry_t, CFStringRef, CFAllocatorRef, IOOptionBits);
static CFTypeRef stubSearch(io_registry_entry_t, const char *, CFStringRef, CFAllocatorRef, IOOptionBits);
static kern_return_t stubGetMatching(mach_port_t, CFMutableDictionaryRef, io_iterator_t *);
static kern_return_t stubInterest(IONotificationPortRef, io_service_t, const char *, IOServiceInterestCallback, void *, io_object_t *);
static io_object_t stubNext(io_iterator_t);
static kern_return_t stubRelease(io_object_t);
static kern_return_t stubAddMatching(IONotificationPortRef, const char *, CFMutableDictionaryRef, void *, void *, io_iterator_t *);
static IONotificationPortRef stubPort(mach_port_t);
static CFRunLoopSourceRef stubPortSource(IONotificationPortRef port);
static void stubDestroyPort(IONotificationPortRef port);
static bool useShims, enteredLoop;
static void testRunLoop(void);
static int stubAccess(const char *path, int mode)
{
  assert(strstr(path, "/activateSettings") && mode == X_OK);
  return 0;
}

static FILE *stubManager(const char *command, const char *mode)
{
  assert(!strcmp(command, "/bin/launchctl managername") && !strcmp(mode, "r"));
  const char *session = getenv("PIANO_OSK_SHIM_SESSION") ?: "Aqua";
  int fds[2];
  assert(pipe(fds) == 0);
  assert(dprintf(fds[1], "%s\n", session) > 0);
  close(fds[1]);
  return fdopen(fds[0], "r");
}

// --run exercises the installed shell entry and the native loop against the
// same defaults and activateSettings executables, including persistent stamps.
static NSString *runShim(const char *variable, NSArray<NSString *> *arguments)
{
  NSTask *task = [NSTask new];
  task.executableURL = [NSURL fileURLWithPath:@(getenv(variable))];
  task.arguments = arguments;
  NSPipe *pipe = [NSPipe pipe];
  task.standardOutput = pipe;
  assert([task launchAndReturnError:NULL]);
  NSData *output = [pipe.fileHandleForReading readDataToEndOfFile];
  [task waitUntilExit];
  return task.terminationStatus ? nil : [[NSString alloc] initWithData:output encoding:NSUTF8StringEncoding];
}
// Never resolve or call the host's real UAVirtualKeyboardSetEnabled.
static void stubLiveKeyboard(BOOL on)
{
  if (useShims) {
    FILE *log = fopen(getenv("PIANO_OSK_LIVE_LOG"), "a");
    assert(log && fprintf(log, "%d\n", !!on) > 0);
    fclose(log);
  }
}
static void *stubSymbol(void *handle, const char *name)
{
  assert(handle && !strcmp(name, "UAVirtualKeyboardSetEnabled"));
  return (void *)stubLiveKeyboard;
}
static io_service_t stubKeyboard(mach_port_t port, CFMutableDictionaryRef matching)
{
  (void)port;
  CFRelease(matching);
  return (io_service_t)1;
}
#define dlopen(path, flags) ((void *)1)
#define dlsym stubSymbol
#define IOServiceGetMatchingService stubKeyboard
#define CFPreferencesCopyAppValue stubCopyValue
#define CFPreferencesSetValue stubSetValue
#define CFPreferencesAppSynchronize stubSync
#define system stubSystem
#define IORegistryEntryCreateCFProperty stubProperty
#define IORegistryEntrySearchCFProperty stubSearch
#define IOServiceGetMatchingServices stubGetMatching
#define IOServiceAddInterestNotification stubInterest
#define IOIteratorNext stubNext
#define IOObjectRelease stubRelease
#define IOServiceAddMatchingNotification stubAddMatching
#define IONotificationPortCreate stubPort
#define IONotificationPortGetRunLoopSource stubPortSource
#define IONotificationPortDestroy stubDestroyPort
#define popen stubManager
#define pclose fclose
#define CFRunLoopRun testRunLoop
#define access stubAccess
#define main oskWatchMain
#include "../piano-osk-watch.m"
#undef main
#undef CFRunLoopRun

// The fakes: gPrefObject is com.apple.universalaccess virtualKeyboardOnOff (nil = unset), gOptOutObject /
// gButtonPrefObject are com.unixnu.piano oskAutoToggle / oskFloatingButton (nil = unset = on), gAttachedObject is the
// PianoKeyboard property. The HID enumeration is a queue of services with a per-handle product-name table.
static id gPrefObject, gOptOutObject, gButtonPrefObject, gAttachedObject;
static unsigned prefWrites, activateCalls, interestAdds, matchedServices;
static io_service_t gFakeKeyboard = (io_service_t)1;
static bool failPort, legacyPref;
static int prefValue(void) { return [gPrefObject boolValue]; }

static io_object_t gQueue[8];
static int gQueueLen;
static struct { io_object_t handle; const char *name; } gHidNames[8];
static int gHidNameCount;

static void queueServices(const io_object_t *handles, int count)
{
  assert(count <= 8);
  gQueueLen = count;
  for (int i = 0; i < count; ++i) gQueue[i] = handles[i];
}

static void queueNames(const char *const *names, int count)
{
  gHidNameCount = count;
  for (int i = 0; i < count; ++i) {
    gHidNames[i].handle = (io_object_t)(10 + i);
    gHidNames[i].name = names[i];
  }
}

static CFTypeRef stubCopyValue(CFStringRef key, CFStringRef domain)
{
  if (useShims) {
    NSString *value = runShim("PIANO_OSK_DEFAULTS_BIN", @[@"read", (__bridge NSString *)domain, (__bridge NSString *)key]);
    return value ? CFRetain(value.boolValue ? kCFBooleanTrue : kCFBooleanFalse) : NULL;
  }
  if (CFEqual(domain, (__bridge CFStringRef)kOwnDomain)) {
    if (CFEqual(key, CFSTR("oskLegacyRestart"))) return legacyPref ? CFRetain(kCFBooleanTrue) : NULL;
    if (CFEqual(key, CFSTR("oskSessionProvisioned"))) return NULL;
    if (CFEqual(key, (__bridge CFStringRef)kOwnKey)) return gOptOutObject ? CFRetain((__bridge CFTypeRef)gOptOutObject) : NULL;
    assert(CFEqual(key, (__bridge CFStringRef)kButtonKey));
    return gButtonPrefObject ? CFRetain((__bridge CFTypeRef)gButtonPrefObject) : NULL;
  }
  assert(CFEqual(domain, (__bridge CFStringRef)kUADomain));
  assert(CFEqual(key, (__bridge CFStringRef)kUAKey));
  return gPrefObject ? CFRetain((__bridge CFTypeRef)gPrefObject) : NULL;
}

static void stubSetValue(CFStringRef key, CFTypeRef value, CFStringRef domain, CFStringRef user, CFStringRef host)
{
  assert(CFEqual(user, kCFPreferencesCurrentUser) && CFEqual(host, kCFPreferencesAnyHost));
  assert(CFEqual(value, kCFBooleanTrue) || CFEqual(value, kCFBooleanFalse));
  if (useShims) {
    assert(runShim("PIANO_OSK_DEFAULTS_BIN", @[@"write", (__bridge NSString *)domain, (__bridge NSString *)key,
                                               @"-bool", CFEqual(value, kCFBooleanTrue) ? @"1" : @"0"]));
    return;
  }
  assert(CFEqual(domain, (__bridge CFStringRef)kUADomain) && CFEqual(key, (__bridge CFStringRef)kUAKey));
  gPrefObject = (__bridge id)value;
  ++prefWrites;
}

static Boolean stubSync(CFStringRef domain)
{
  assert(CFEqual(domain, (__bridge CFStringRef)kUADomain) || CFEqual(domain, (__bridge CFStringRef)kOwnDomain));
  return true;
}

static int stubSystem(const char *command)
{
  assert(strstr(command, kActivatePath) && strstr(command, " -u >/dev/null 2>&1"));
  ++activateCalls;
  if (useShims) assert(runShim("PIANO_OSK_ACTIVATE_BIN", @[@"-u"]));
  return 0;
}

static CFTypeRef stubProperty(io_registry_entry_t service, CFStringRef key, CFAllocatorRef alloc, IOOptionBits options)
{
  assert(service == gFakeKeyboard && alloc == kCFAllocatorDefault && options == 0);
  assert(CFEqual(key, CFSTR("piano-keyboard-attached")));
  return gAttachedObject ? CFRetain((__bridge CFTypeRef)gAttachedObject) : NULL;
}

static CFTypeRef stubSearch(io_registry_entry_t entry, const char *plane, CFStringRef key, CFAllocatorRef alloc, IOOptionBits options)
{
  (void)alloc;
  assert(!strcmp(plane, "IOService") && CFEqual(key, CFSTR("Product")));
  assert(options == (kIORegistryIterateRecursively | kIORegistryIterateParents));
  for (int i = 0; i < gHidNameCount; ++i)
    if (gHidNames[i].handle == (io_object_t)entry)
      return CFStringCreateWithCString(NULL, gHidNames[i].name, kCFStringEncodingUTF8);
  return NULL;   // a device without a product name counts (fail closed)
}

static CFMutableDictionaryRef gCapturedMatching;   // what countKeyboardHIDs() asked the registry for, retained

static kern_return_t stubGetMatching(mach_port_t port, CFMutableDictionaryRef matching, io_iterator_t *it)
{
  (void)port;
  if (gCapturedMatching) CFRelease(gCapturedMatching);
  gCapturedMatching = matching;   // IOServiceGetMatchingServices consumes the dictionary
  *it = (io_iterator_t)7;
  return KERN_SUCCESS;
}

static kern_return_t stubInterest(IONotificationPortRef port, io_service_t s, const char *interestType, IOServiceInterestCallback callback,
                                  void *refcon, io_object_t *out)
{
  (void)port;
  (void)s;
  assert(strcmp(interestType, "IOGeneralInterest") == 0);
  (void)callback;
  (void)refcon;
  assert(out);
  *out = (io_object_t)2;
  ++interestAdds;
  return KERN_SUCCESS;
}

// The fake iterators deliver whatever the test queued, then end: the PianoKeyboard matched() takes the first service
// and releases the second untouched; the HID notification drains to arm. matchedServices counts every delivery.
static io_object_t stubNext(io_iterator_t it)
{
  (void)it;
  if (!gQueueLen) return IO_OBJECT_NULL;
  ++matchedServices;
  return gQueue[--gQueueLen];
}

static kern_return_t stubRelease(io_object_t object) { (void)object; return KERN_SUCCESS; }

static kern_return_t stubAddMatching(IONotificationPortRef port, const char *type, CFMutableDictionaryRef matching, void *a, void *b,
                                     io_iterator_t *it)
{
  (void)port;
  (void)type;
  CFRelease(matching);
  (void)a;
  (void)b;
  *it = (io_iterator_t)3;
  return KERN_SUCCESS;
}

static IONotificationPortRef stubPort(mach_port_t port) { (void)port; return failPort ? NULL : (IONotificationPortRef)4; }

static CFRunLoopSourceRef testSource;
static CFRunLoopSourceRef stubPortSource(IONotificationPortRef port)
{
  assert(port && !testSource);
  CFRunLoopSourceContext context = {0};
  testSource = CFRunLoopSourceCreate(NULL, 0, &context);
  return testSource;
}
static void stubDestroyPort(IONotificationPortRef port)
{
  assert(port && testSource);
  CFRunLoopSourceInvalidate(testSource);
  CFRelease(testSource);
  testSource = NULL;
}

// Aqua is pinned for the harness: the real session resolve would dlopen on a root test host (never do that here).
static void reset(void)
{
  gPrefObject = gOptOutObject = gButtonPrefObject = gAttachedObject = nil;
  prefWrites = activateCalls = interestAdds = matchedServices = 0;
  gKeyboard = IO_OBJECT_NULL;
  gInterest = IO_OBJECT_NULL;
  gPrevPhysical = -1;
  gExternal = -1;
  gLoginwindow = 0;
  gPinned = 0;
  gUserHid = 0;
  gToggles = 0;
  cancelReverify();
  gButton = nil;
  gQueueLen = 0;
  gHidNameCount = 0;
  if (gCapturedMatching) CFRelease(gCapturedMatching);
  gCapturedMatching = NULL;
}

static void setAttached(int value) { gAttachedObject = value < 0 ? nil : @(value); }

static void testRunLoop(void)
{
  const int cover = atoi(getenv("PIANO_OSK_SHIM_COVER") ?: "-1");
  CFRunLoopPerformBlock(CFRunLoopGetMain(), kCFRunLoopDefaultMode, ^{
    assert(gPort && gPrevPhysical == (cover == 1) && !NSApp);
    enteredLoop = true;
    if (getenv("PIANO_OSK_SHIM_EDGES")) {
      assert(cover == 0);
      setAttached(1);
      interest(NULL, gKeyboard, kIOMessageServicePropertyChange, NULL);
      assert(uaPref() == 0 && activateCalls == 1);
      setAttached(0);
      interest(NULL, gKeyboard, kIOMessageServicePropertyChange, NULL);
      assert(uaPref() == 1 && activateCalls == 2);
      interest(NULL, gKeyboard, kIOMessageServiceIsTerminated, NULL);
      assert(!gKeyboard && uaPref() == 1 && activateCalls == 2 && gPort);
      queueServices(&gFakeKeyboard, 1);
      setAttached(0);
      matched(NULL, 3);
      assert(gKeyboard && activateCalls == 2);
    }
    stopDaemon(0);
  });
  CFRunLoopRun();
}

int main(int argc, const char **argv)
{
  @autoreleasepool {
    if (argc == 2 && !strcmp(argv[1], "--run")) {
      reset();
      useShims = true;
      // Exercise the real CFRunLoop with GUI creation disabled by the fixture.
      assert(!floatButtonEnabled());
      const int cover = atoi(getenv("PIANO_OSK_SHIM_COVER") ?: "-1");
      if (cover >= 0) {
        setAttached(cover);
        queueServices(&gFakeKeyboard, 1);
      }
      alarm(10);
      int rc = oskWatchMain(argc, argv);
      assert(enteredLoop == (gLegacyRestart || inAquaSession()));
      return rc;
    }
    if (argc == 4 && !strcmp(argv[1], "--check")) {
      reset();
      setAttached(atoi(argv[2]));
      gLoginwindow = !strcmp(argv[3], "loginwindow");
      const char *checkArgs[] = {"piano-osk-watch", "--check"};
      return oskWatchMain(2, checkArgs);
    }
    // The switch reader: booleans and 0/1 numbers read; other numbers, strings and missing values are -1.
    assert(switchValue((CFTypeRef)kCFBooleanTrue) == 1 && switchValue((CFTypeRef)kCFBooleanFalse) == 0);
    for (id value in @[ @0, @1, @(1.0) ]) assert(switchValue((__bridge CFTypeRef)value) == [value intValue]);
    for (id value in @[ @2, @(-1), @((int64_t)INT64_MAX), @"1", [NSNull null] ]) assert(switchValue((__bridge CFTypeRef)value) == -1);
    assert(switchValue(NULL) == -1);
    // The opt-out and the button preference readers: unset or a true value means on; false turns it off.
    for (id value in @[ @YES, @1 ]) { gOptOutObject = value; gButtonPrefObject = value; assert(autoToggleEnabled() == 1); assert(floatButtonEnabled() == 1); }
    for (id value in @[ @NO, @0 ]) { gOptOutObject = value; gButtonPrefObject = value; assert(autoToggleEnabled() == 0); assert(floatButtonEnabled() == 0); }
    gOptOutObject = gButtonPrefObject = nil;
    assert(autoToggleEnabled() == 1 && floatButtonEnabled() == 1);

    // Boot without any keyboard: the first observation of detached shows the OSK.
    reset();
    setAttached(0);
    gKeyboard = gFakeKeyboard;
    gExternal = 0;
    evaluate();
    assert(prefWrites == 1 && activateCalls == 1 && prefValue() == 1 && gPrevPhysical == 0 && gToggles == 1);
    // Republished properties and unchanged presence write nothing (no polling, no repeats).
    evaluate();
    assert(prefWrites == 1 && activateCalls == 1);
    // An unfinished HID enumeration is unknown and acts never.
    reset();
    gExternal = -1;
    evaluate();
    assert(prefWrites == 0 && activateCalls == 0 && gPrevPhysical == -1);

    // Attach: the panel is hidden so the cover owns typing.
    reset();
    setAttached(0);
    gKeyboard = gFakeKeyboard;
    gExternal = 0;
    evaluate();
    setAttached(1);
    evaluate();
    assert(prefWrites == 2 && activateCalls == 2 && prefValue() == 0 && gPrevPhysical == 1 && gToggles == 2);
    // Detach: touch is the only typing source again.
    setAttached(0);
    evaluate();
    assert(prefWrites == 3 && activateCalls == 3 && prefValue() == 1 && gToggles == 3);
    // A missing attach bit with no externals: presence stays 0 (no driver means the cover cannot be attached).
    setAttached(-1);
    evaluate();
    assert(prefWrites == 3 && activateCalls == 3 && gPrevPhysical == 0);

    // The owner's opt-out silences every edge, and re-enabling resumes on the next edge.
    setAttached(1);
    gOptOutObject = @NO;
    evaluate();
    assert(prefWrites == 3 && activateCalls == 3 && gPrevPhysical == 1);
    gOptOutObject = nil;
    setAttached(0);
    evaluate();
    assert(prefWrites == 3 && activateCalls == 3 && prefValue() == 1);

    // (iii) The open-only pill: a tap while the panel is open changes nothing (no write, no apply, no unpin, no gUserHid).
    reset();
    gPrefObject = @YES;
    gExternal = 0;
    gKeyboard = gFakeKeyboard;
    setAttached(-1);
    buttonTapped();
    assert(prefWrites == 0 && activateCalls == 0 && prefValue() == 1 && gPinned == 0 && gUserHid == 0);
    // (iv) A tap while closed opens the panel and pins it for the session.
    gPrefObject = @NO;
    buttonTapped();
    assert(prefWrites == 1 && activateCalls == 1 && prefValue() == 1 && gPinned == 1 && gUserHid == 0);
    buttonTapped();   // open again: still a no-op
    assert(prefWrites == 1 && activateCalls == 1 && prefValue() == 1 && gPinned == 1);
    // (v) While pinned, an attach edge leaves the panel alone, and a further tap cannot close it either.
    setAttached(1);
    evaluate();
    assert(prefWrites == 1 && activateCalls == 1 && prefValue() == 1 && gPrevPhysical == 1);
    buttonTapped();
    assert(gPinned == 1 && prefValue() == 1 && prefWrites == 1);
    // A tap from an unpinned closed state with the cover attached also opens + pins (the pill is visible only then).
    reset();
    gPrefObject = @NO;
    gExternal = 0;
    gKeyboard = gFakeKeyboard;
    setAttached(1);
    evaluate();   // first observation attached -> hide (already 0: no write)
    assert(gPrevPhysical == 1 && prefValue() == 0);
    buttonTapped();
    assert(prefValue() == 1 && gPinned == 1);

    // (i) The Aqua re-assert guard: the panel was closed by the user (close button / settings) with no hardware keyboard.
    reset();
    gLoginwindow = 0;
    setAttached(0);
    gKeyboard = gFakeKeyboard;
    gExternal = 0;
    evaluate();                                   // boot detached -> shown
    assert(prefValue() == 1 && gPrevPhysical == 0 && prefWrites == 1 && activateCalls == 1);
    assert(gReverifyTimer && CFRunLoopTimerIsValid(gReverifyTimer));   // the show armed the one-shot re-verify
    gPrefObject = @NO;                            // the user closed the panel
    uaSettingsChanged();                          // the distributed notification
    assert(prefValue() == 1 && prefWrites == 2 && activateCalls == 2);
    // universalaccessd clears the pref again after the notification: the one-shot ~1 s re-verify answers it.
    gPrefObject = @NO;
    const CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
    while (gReverifyTimer && CFAbsoluteTimeGetCurrent() - t0 < 3.0) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.1, true);
    const double fired = CFAbsoluteTimeGetCurrent() - t0;
    assert(!gReverifyTimer && fired >= 0.8 && fired < 2.5);   // fired once, ~1 s, then gone (no polling loop)
    assert(prefValue() == 1 && prefWrites == 3 && activateCalls == 3);
    // An unchanged evaluate (property republish) with the pref cleared also re-asserts in Aqua.
    gPrefObject = @NO;
    evaluate();
    assert(prefValue() == 1 && prefWrites == 4);
    cancelReverify();
    // A notification while already open writes nothing (no fight, no loop with our own apply's notification).
    uaSettingsChanged();
    assert(prefWrites == 4 && activateCalls == 4);
    cancelReverify();
    // (ii) The owner's opt-out: oskAutoToggle=false -> a user close stays closed.
    gOptOutObject = @NO;
    gPrefObject = @NO;
    uaSettingsChanged();
    evaluate();
    assert(prefValue() == 0 && prefWrites == 4);
    cancelReverify();
    gOptOutObject = nil;
    // A hardware keyboard present: a close stays closed (the cover may hide the OSK).
    setAttached(1);
    evaluate();
    gPrefObject = @NO;
    const unsigned writesAttached = prefWrites;
    uaSettingsChanged();
    assert(prefValue() == 0 && prefWrites == writesAttached);
    cancelReverify();
    // The login window keeps its own settle ticks: the one-shot re-verify is never armed there.
    reset();
    gLoginwindow = 1;
    armReverify();
    assert(!gReverifyTimer);
    gPrevPhysical = 0;
    gPrefObject = @NO;
    uaSettingsChanged();
    assert(prefValue() == 1 && !gReverifyTimer);

    // matched() wires the interest notification and evaluates the first observation.
    reset();
    setAttached(1);
    gExternal = 0;
    io_object_t pianoHandles[] = { gFakeKeyboard, gFakeKeyboard };
    queueServices(pianoHandles, 2);
    io_iterator_t fakeIterator = (io_iterator_t)3;
    matched(NULL, fakeIterator);
    assert(gKeyboard == gFakeKeyboard && interestAdds == 1 && prefWrites == 1 && prefValue() == 0 && matchedServices == 2);
    // The iterator is drained: a drained notification writes nothing new.
    matched(NULL, fakeIterator);
    assert(gKeyboard == gFakeKeyboard && interestAdds == 1 && prefWrites == 1 && matchedServices == 2);

    // hidChanged(): the stand-ins are excluded, a real USB keyboard counts, and its attach edge hides the panel.
    reset();
    setAttached(0);
    gKeyboard = gFakeKeyboard;
    gPrefObject = @YES;     // the baseline the agent already settled: shown, no keyboard anywhere
    gPrevPhysical = 0;      // (settled by the boot observation, not acted on again here)
    gExternal = 0;
    evaluate();
    assert(prefValue() == 1 && gPrevPhysical == 0 && prefWrites == 0);
    const io_object_t hidHandles[] = { 10, 11, 12 };
    const char *const oursFirst[] = { "Piano USB Keyboard", "Keychron K2", "PianoTouch" };
    queueServices(hidHandles, 3);
    queueNames(oursFirst, 3);
    hidChanged();
    assert(gExternal == 1 && gPrevPhysical == 1 && prefValue() == 0 && prefWrites == 1 && activateCalls == 1);
    // The keyboard goes away: the OSK comes back.
    const io_object_t oneHandle[] = { 10 };
    const char *const none[] = { "Piano Keyboard Cover" };
    queueServices(oneHandle, 1);
    queueNames(none, 1);
    hidChanged();
    assert(gExternal == 0 && gPrevPhysical == 0 && prefValue() == 1 && prefWrites == 2 && activateCalls == 2);
    // A second real keyboard arrives over Bluetooth: physical again, so the panel hides once more.
    const io_object_t twoHandles[] = { 10, 11 };
    const char *const twoReal[] = { "Logitech MX Keys", "Keychron K2" };
    queueServices(twoHandles, 2);
    queueNames(twoReal, 2);
    hidChanged();
    assert(gExternal == 2 && gPrevPhysical == 1 && prefValue() == 0 && prefWrites == 3 && activateCalls == 3);

    // The P1 matching fix: the enumeration asks for real IOHIDDevice services by primary usage GenericDesktop/Keyboard
    // (0x01/0x06), not the IOHIDKeyboardDevice shim that rejects real keyboards, and our stand-ins drop out by name.
    reset();
    assert(countKeyboardHIDs() == 0);   // an empty queue: nothing matches
    CFStringRef matchedClass = CFDictionaryGetValue(gCapturedMatching, CFSTR("IOProviderClass"));
    assert(matchedClass && CFEqual(matchedClass, CFSTR("IOHIDDevice")));
    int32_t page = 0, usage = 0;
    CFNumberRef pageN = CFDictionaryGetValue(gCapturedMatching, CFSTR(kIOHIDDeviceUsagePageKey));
    CFNumberRef usageN = CFDictionaryGetValue(gCapturedMatching, CFSTR(kIOHIDDeviceUsageKey));
    assert(pageN && usageN);
    assert(CFNumberGetValue(pageN, kCFNumberSInt32Type, &page) && page == 0x01);
    assert(CFNumberGetValue(usageN, kCFNumberSInt32Type, &usage) && usage == 0x06);
    const io_object_t mixedHandles[] = { 10, 11, 12, 13 };
    const char *const mixedNames[] = { "Piano USB Keyboard", "Keychron K2", "Assistive Control", "Logitech MX Keys" };
    queueServices(mixedHandles, 4);
    queueNames(mixedNames, 4);
    assert(countKeyboardHIDs() == 2);   // the two real keyboards count, the two stand-ins do not
    // Fail closed: an unnamed IOHIDDevice still counts (it might be a real keyboard); an empty name never excludes.
    const io_object_t unnamedHandles[] = { 10, 11 };
    const char *const unnamedNames[] = { "", "" };
    queueServices(unnamedHandles, 2);
    queueNames(unnamedNames, 2);
    assert(countKeyboardHIDs() == 2);

    if (!getenv("PIANO_OSK_HEADLESS")) {
      // The P1 panel fix: the pill is a nonactivating NSPanel that can never become key or main.
      reset();
      createButton();
      assert(gButton && [gButton isKindOfClass:[NSPanel class]]);
      assert([gButton isKindOfClass:[OskButtonPanel class]]);
      const NSWindowStyleMask mask = gButton.styleMask;
      assert(mask & NSWindowStyleMaskNonactivatingPanel);
      assert(!(mask & NSWindowStyleMaskTitled));
      assert([gButton canBecomeKeyWindow] == NO);
      assert([gButton canBecomeMainWindow] == NO);
      assert(((NSPanel *)gButton).becomesKeyOnlyIfNeeded == YES);
      assert(((NSPanel *)gButton).hidesOnDeactivate == NO);
      assert(gButton.frame.size.width == 64 && gButton.frame.size.height == 44);   // the 44 pt touch minimum

      // The P1 tap fix + open-only: a mouseDown on an open panel's pill is a no-op; on a closed one it opens + pins.
      reset();
      gPrefObject = @YES;     // the OSK is shown; the tap must not close it
      gExternal = 0;
      gKeyboard = gFakeKeyboard;
      setAttached(-1);
      createButton();
      OskPillView *pill = (OskPillView *)gButton.contentView;
      assert([pill isKindOfClass:[OskPillView class]]);
      NSEvent *tap = [NSEvent mouseEventWithType:NSEventTypeLeftMouseDown location:pill.bounds.origin modifierFlags:0 timestamp:0
                                    windowNumber:gButton.windowNumber context:nil eventNumber:1 clickCount:1 pressure:1];
      [pill mouseDown:tap];
      assert(prefValue() == 1 && gPinned == 0 && prefWrites == 0 && activateCalls == 0);
      gPrefObject = @NO;
      [pill mouseDown:tap];
      assert(prefValue() == 1 && gPinned == 1 && prefWrites == 1 && activateCalls == 1);
      assert(gButton.contentView == pill);   // the window survived the taps (releasedWhenClosed = NO)

    }

    // A setup failure logs and exits cleanly, and a bad invocation is still 64.
    reset();
    failPort = true;
    const char *runArgs[] = { "piano-osk-watch", "--run" };
    assert(oskWatchMain(2, runArgs) == 0);
    legacyPref = true;
    assert(oskWatchMain(2, runArgs) == 69);
    legacyPref = false;
    failPort = false;
    const char *badArgs[] = { "piano-osk-watch", "--watch" };
    assert(oskWatchMain(2, badArgs) == 64);
    const char *noArgs[] = { "piano-osk-watch" };
    assert(oskWatchMain(1, noArgs) == 64);
    const char *badLw[] = { "piano-osk-watch", "--loginwindow", "maybe" };
    assert(oskWatchMain(3, badLw) == 64);
    puts("osk daemon harness: show/hide edges, boot observation, opt-out, open-only button tap + pin, Aqua re-assert guard (notification + 1 s one-shot), HID enumeration with our "
         "stand-ins excluded, IOHIDDevice/usage matching, matched() wiring "
         "and argument handling passed");
  }
  return 0;
}
