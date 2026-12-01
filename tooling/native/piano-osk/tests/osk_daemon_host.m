// SPDX-License-Identifier: BSD-2-Clause-Patent
// The piano-osk-watch harness: fake preferences, a fake attach-bit property and a fake activateSettings, so the full
// evaluate()/matched() path is host-tested (attach -> hide, detach -> show, boot without the cover -> show, the
// opt-out wins, unreadable properties are ignored) with no real IOKit or preference writes.
#import <Foundation/Foundation.h>
#include <IOKit/IOKitLib.h>
#include <assert.h>
#include <sys/stat.h>

static CFTypeRef stubCopyValue(CFStringRef key, CFStringRef domain);
static void stubSetValue(CFStringRef key, CFTypeRef value, CFStringRef domain, CFStringRef user, CFStringRef host);
static void stubSync(CFStringRef domain);
static int stubSystem(const char *command);
static CFTypeRef stubProperty(io_registry_entry_t, CFStringRef, CFAllocatorRef, IOOptionBits);
static kern_return_t stubInterest(IONotificationPortRef, io_service_t, const char *, IOServiceInterestCallback, void *, io_object_t *);
static io_object_t stubNext(io_iterator_t);
static kern_return_t stubRelease(io_object_t);
static kern_return_t stubAddMatching(IONotificationPortRef, const char *, CFMutableDictionaryRef, void *, void *, io_iterator_t *);
static IONotificationPortRef stubPort(mach_port_t);
#define CFPreferencesCopyAppValue stubCopyValue
#define CFPreferencesSetValue stubSetValue
#define CFPreferencesAppSynchronize stubSync
#define system stubSystem
#define IORegistryEntryCreateCFProperty stubProperty
#define IOServiceAddInterestNotification stubInterest
#define IOIteratorNext stubNext
#define IOObjectRelease stubRelease
#define IOServiceAddMatchingNotification stubAddMatching
#define IONotificationPortCreate stubPort
#define main oskWatchMain
#include "../piano-osk-watch.m"
#undef main

// The fakes: gPrefObject is com.apple.universalaccess virtualKeyboardOnOff (nil = unset), gOptOutObject is
// com.unixnu.piano oskAutoToggle (nil = unset = the agent acts), gAttachedObject is the PianoKeyboard property.
static id gPrefObject, gOptOutObject, gAttachedObject;
static unsigned prefWrites, activateCalls, interestAdds, matchedServices;
static io_service_t gFakeKeyboard = (io_service_t)1;
static bool failPort;
static int prefValue(void) { return [gPrefObject boolValue]; }

static CFTypeRef stubCopyValue(CFStringRef key, CFStringRef domain)
{
  if (CFEqual(domain, (__bridge CFStringRef)kOwnDomain)) return gOptOutObject ? CFRetain((__bridge CFTypeRef)gOptOutObject) : NULL;
  assert(CFEqual(domain, (__bridge CFStringRef)kUADomain));
  assert(CFEqual(key, (__bridge CFStringRef)kUAKey));
  return gPrefObject ? CFRetain((__bridge CFTypeRef)gPrefObject) : NULL;
}

static void stubSetValue(CFStringRef key, CFTypeRef value, CFStringRef domain, CFStringRef user, CFStringRef host)
{
  assert(CFEqual(domain, (__bridge CFStringRef)kUADomain) && CFEqual(key, (__bridge CFStringRef)kUAKey));
  assert(CFEqual(user, kCFPreferencesCurrentUser) && CFEqual(host, kCFPreferencesAnyHost));
  assert(CFEqual(value, kCFBooleanTrue) || CFEqual(value, kCFBooleanFalse));
  gPrefObject = (__bridge id)value;
  ++prefWrites;
}

static void stubSync(CFStringRef domain) { assert(CFEqual(domain, (__bridge CFStringRef)kUADomain)); }

static int stubSystem(const char *command)
{
  assert(strstr(command, kActivatePath) && strstr(command, " -u >/dev/null 2>&1"));
  ++activateCalls;
  return 0;
}

static CFTypeRef stubProperty(io_registry_entry_t service, CFStringRef key, CFAllocatorRef alloc, IOOptionBits options)
{
  assert(service == gFakeKeyboard && alloc == kCFAllocatorDefault && options == 0);
  assert(CFEqual(key, CFSTR("piano-keyboard-attached")));
  return gAttachedObject ? CFRetain((__bridge CFTypeRef)gAttachedObject) : NULL;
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

// The fake iterator delivers two services then ends: the first is taken, the second must be released untouched.
static io_object_t stubNext(io_iterator_t it)
{
  (void)it;
  return matchedServices++ < 2 ? gFakeKeyboard : IO_OBJECT_NULL;
}

static kern_return_t stubRelease(io_object_t object)
{
  assert(object == gFakeKeyboard);
  return KERN_SUCCESS;
}

static kern_return_t stubAddMatching(IONotificationPortRef port, const char *type, CFMutableDictionaryRef matching, void *a, void *b,
                                     io_iterator_t *it)
{
  (void)port;
  (void)type;
  (void)matching;
  (void)a;
  (void)b;
  *it = (io_iterator_t)3;
  return KERN_SUCCESS;
}

static IONotificationPortRef stubPort(mach_port_t port) { (void)port; return failPort ? NULL : (IONotificationPortRef)4; }

static void reset(void)
{
  gPrefObject = gOptOutObject = gAttachedObject = nil;
  prefWrites = activateCalls = interestAdds = matchedServices = 0;
  gKeyboard = IO_OBJECT_NULL;
  gInterest = IO_OBJECT_NULL;
  gPrevAttached = -1;
  gToggles = 0;
}

static void setAttached(int value) { gAttachedObject = value < 0 ? nil : @(value); }

int main(void)
{
  @autoreleasepool {
    // The switch reader: booleans and 0/1 numbers read; other numbers, strings and missing values are -1.
    assert(switchValue((CFTypeRef)kCFBooleanTrue) == 1 && switchValue((CFTypeRef)kCFBooleanFalse) == 0);
    for (id value in @[ @0, @1, @(1.0) ]) assert(switchValue((__bridge CFTypeRef)value) == [value intValue]);
    for (id value in @[ @2, @(-1), @((int64_t)INT64_MAX), @"1", [NSNull null] ]) assert(switchValue((__bridge CFTypeRef)value) == -1);
    assert(switchValue(NULL) == -1);
    // The opt-out reader: unset or a true value leaves the agent on; false turns it off; malformed values act (default on).
    for (id value in @[ @YES, @1 ]) { gOptOutObject = value; assert(autoToggleEnabled() == 1); }
    for (id value in @[ @NO, @0 ]) { gOptOutObject = value; assert(autoToggleEnabled() == 0); }
    gOptOutObject = nil;
    assert(autoToggleEnabled() == 1);

    // Boot without the cover: the first observation of detached shows the OSK.
    reset();
    setAttached(0);
    gKeyboard = gFakeKeyboard;
    evaluate();
    assert(prefWrites == 1 && activateCalls == 1 && prefValue() == 1 && gPrevAttached == 0 && gToggles == 1);
    // Republished properties without an attach edge write nothing (no polling, no repeats).
    evaluate();
    assert(prefWrites == 1 && activateCalls == 1);
    // Attach: the panel is hidden so the cover owns typing.
    setAttached(1);
    evaluate();
    assert(prefWrites == 2 && activateCalls == 2 && prefValue() == 0 && gPrevAttached == 1 && gToggles == 2);
    // Detach: touch is the only typing source again.
    setAttached(0);
    evaluate();
    assert(prefWrites == 3 && activateCalls == 3 && prefValue() == 1 && gToggles == 3);
    // A missing attach bit (a malformed or missing property) is ignored and keeps the previous observation.
    setAttached(-1);
    evaluate();
    assert(prefWrites == 3 && activateCalls == 3 && gPrevAttached == 0);
    // The owner's opt-out silences every edge, and re-enabling resumes on the next edge.
    setAttached(1);
    gOptOutObject = @NO;
    evaluate();
    assert(prefWrites == 3 && activateCalls == 3 && gPrevAttached == 1);
    gOptOutObject = nil;
    setAttached(0);
    evaluate();
    assert(prefWrites == 4 && activateCalls == 4 && prefValue() == 1);

    // matched() wires the interest notification and evaluates the first observation.
    reset();
    setAttached(1);
    io_iterator_t fakeIterator = (io_iterator_t)3;
    matched(NULL, fakeIterator);
    assert(gKeyboard == gFakeKeyboard && interestAdds == 1 && prefWrites == 1 && prefValue() == 0 && matchedServices == 3);
    // The iterator is drained: a drained notification writes nothing new.
    matched(NULL, fakeIterator);
    assert(gKeyboard == gFakeKeyboard && interestAdds == 1 && prefWrites == 1 && matchedServices == 4);

    // --run without a notification port fails loudly (launchd restarts it); the usage line is 64; a root-free agent.
    reset();
    failPort = true;
    const char *runArgs[] = { "piano-osk-watch", "--run" };
    assert(oskWatchMain(2, runArgs) == 69);
    failPort = false;
    const char *badArgs[] = { "piano-osk-watch", "--watch" };
    assert(oskWatchMain(2, badArgs) == 64);
    const char *noArgs[] = { "piano-osk-watch" };
    assert(oskWatchMain(1, noArgs) == 64);
    puts("osk daemon harness: show/hide edges, boot observation, opt-out, unreadable property, matched() wiring and argument handling passed");
  }
  return 0;
}
