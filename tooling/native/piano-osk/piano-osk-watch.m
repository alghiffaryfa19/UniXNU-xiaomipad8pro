// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// piano-osk-watch: the cover-aware on-screen keyboard (docs/attended-desktop.md "Login and the cover-aware on-screen
// keyboard"; the private evidence notes). The OSK is stock macOS's Assistive Control, shown by
// com.apple.universalaccess virtualKeyboardOnOff and applied by universalaccessd when SystemAdministration's
// activateSettings -u runs. At the login window and lock screen no user agent runs, so the provisioned static state
// rules there — the OSK is always available to PianoTouch's taps (piano-osk-setup.sh provisions it). In the Aqua
// session this agent keeps the panel out of the way while the Pogo cover owns typing (OskPolicy.h is the state machine):
//   cover attaches -> piano-keyboard-attached 0->1 -> virtualKeyboardOnOff=0 -> activateSettings -u (hide)
//   cover detaches -> 1->0 -> virtualKeyboardOnOff=1 -> activateSettings -u (show: touch is the only typing source)
//   boot without the cover -> first observation 0 -> show
// Strictly event driven (K11 rule): PianoKeyboard's kIOMessageServicePropertyChange on the attach bit only — no
// polling; the one-shot timer is just the inert deadline when the driver never appears. The owner's explicit opt-out
// wins over everything: com.unixnu.piano oskAutoToggle=false silences the agent so it never fights a manual choice
// (System Settings -> Accessibility -> Keyboard or the menu-bar toggle).
//
//   piano-osk-watch --run     the LaunchAgent (Aqua session); exits 0 once PianoKeyboard proves absent
//   piano-osk-watch --check   read only: the attach bit, the opt-out, the UA preference, the next decision
#import <Foundation/Foundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <os/log.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "OskPolicy.h"

enum { kKextWaitMs = 300000 };
static const char *const kActivatePath = "/System/Library/PrivateFrameworks/SystemAdministration.framework/Resources/activateSettings";
static NSString *const kUAKey = @"virtualKeyboardOnOff";
static NSString *const kUADomain = @"com.apple.universalaccess";
static NSString *const kOwnKey = @"oskAutoToggle";
static NSString *const kOwnDomain = @"com.unixnu.piano";

static os_log_t gLog;
static io_service_t gKeyboard;
static io_object_t gInterest;
static IONotificationPortRef gPort;
static CFRunLoopTimerRef gInertTimer;
static int gPrevAttached = -1;
static unsigned gToggles;
static uint64_t gStartMs;
static int gExitStatus;

static uint64_t nowMs(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000; }

// A boolean or an integer 0/1 both read as 0/1; anything else (missing, malformed) is -1: never guess.
static int switchValue(CFTypeRef v)
{
  int on = -1;
  if (v && CFGetTypeID(v) == CFBooleanGetTypeID()) on = CFBooleanGetValue((CFBooleanRef)v);
  else if (v && CFGetTypeID(v) == CFNumberGetTypeID()) {
    int64_t n = 0;
    if (CFNumberGetValue((CFNumberRef)v, kCFNumberSInt64Type, &n) && (n == 0 || n == 1)) on = (int)n;
  }
  return on;
}

// -1 is the preference unset or unreadable: the agent leaves the owner's value alone until it has a reason of its own.
static int uaPref(void) { return switchValue(CFPreferencesCopyAppValue((__bridge CFStringRef)kUAKey, (__bridge CFStringRef)kUADomain)); }

// The opt-out defaults to on (the agent acts); any true value of oskAutoToggle=false turns it off.
static int autoToggleEnabled(void)
{
  CFTypeRef v = CFPreferencesCopyAppValue((__bridge CFStringRef)kOwnKey, (__bridge CFStringRef)kOwnDomain);
  const int value = switchValue(v);
  if (v) CFRelease(v);
  return value != 0;
}

static void setUAPref(int on)
{
  CFPreferencesSetValue((__bridge CFStringRef)kUAKey, on ? kCFBooleanTrue : kCFBooleanFalse, (__bridge CFStringRef)kUADomain,
                        kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
  CFPreferencesAppSynchronize((__bridge CFStringRef)kUADomain);
}

static void activateSettings(void)
{
  if (access(kActivatePath, X_OK) != 0) {
    os_log_error(gLog, "activateSettings missing at %s", kActivatePath);
    return;
  }
  char command[256];
  snprintf(command, sizeof command, "%s -u >/dev/null 2>&1", kActivatePath);   // a constant path, no shell input
  const int rc = system(command);
  if (rc != 0) os_log_error(gLog, "activateSettings -u exited %#x", rc);
}

static int attachedValue(io_service_t s)
{
  CFTypeRef v = s ? IORegistryEntryCreateCFProperty(s, CFSTR("piano-keyboard-attached"), kCFAllocatorDefault, 0) : NULL;
  const int value = switchValue(v);
  if (v) CFRelease(v);
  return value;
}

static void stopDaemon(int status)
{
  gExitStatus = status;
  CFRunLoopStop(CFRunLoopGetMain());
}

static void evaluate(void)
{
  if (!gKeyboard) {
    if (nowMs() - gStartMs > kKextWaitMs) {
      os_log(gLog, "inert: no PianoKeyboard within %u s", kKextWaitMs / 1000);
      stopDaemon(0);
    }
    return;
  }
  const int attached = attachedValue(gKeyboard);
  const int enabled = autoToggleEnabled();
  const int pref = uaPref();
  const enum osk_action action = osk_decide(attached, gPrevAttached, enabled);
  if (attached >= 0) gPrevAttached = attached;
  if (action == OSK_NONE) return;
  setUAPref(action == OSK_SHOW);
  activateSettings();
  ++gToggles;
  os_log(gLog, "%{public}s: cover %{public}s -> virtualKeyboardOnOff=%d (preference was %{public}s, opt-out %{public}s, toggle %u)",
         osk_action_name(action), attached ? "attached" : "detached", action == OSK_SHOW, pref < 0 ? "unset" : pref ? "on" : "off",
         enabled ? "no" : "yes", gToggles);
}

static void interest(void *refcon, io_service_t service, natural_t type, void *argument)
{
  (void)refcon;
  (void)argument;
  if (service != gKeyboard) return;
  if (type == kIOMessageServicePropertyChange) evaluate();   // the attach bit was republished (a physical edge)
  else if (type == kIOMessageServiceIsTerminated) {
    gKeyboard = IO_OBJECT_NULL;
    stopDaemon(69);   // the driver went away; launchd restarts the agent and it re-matches
  }
}

static void matched(void *refcon, io_iterator_t it)
{
  (void)refcon;
  for (io_service_t s; (s = IOIteratorNext(it));) {
    if (gKeyboard) {
      IOObjectRelease(s);
      continue;
    }
    gKeyboard = s;
    @autoreleasepool {
      const kern_return_t r = IOServiceAddInterestNotification(gPort, s, kIOGeneralInterest, interest, NULL, &gInterest);
      os_log(gLog, "PianoKeyboard found (interest %#x): the OSK follows the cover's attach bit", r);
    }
    if (gInertTimer) {   // the deadline has done its job once a driver is matched
      CFRunLoopTimerInvalidate(gInertTimer);
      CFRelease(gInertTimer);
      gInertTimer = NULL;
    }
    evaluate();
  }
}

static void inertDeadline(CFRunLoopTimerRef timer, void *context)
{
  (void)timer;
  (void)context;
  evaluate();
}

static dispatch_source_t watchSignal(int sig, struct sigaction *previous)
{
  const struct sigaction ignore = {.sa_handler = SIG_IGN};
  if (sigaction(sig, &ignore, previous) != 0) return NULL;
  dispatch_source_t source = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, (uintptr_t)sig, 0, dispatch_get_main_queue());
  if (!source) {
    sigaction(sig, previous, NULL);
    return NULL;
  }
  dispatch_source_set_event_handler(source, ^{ stopDaemon(0); });
  dispatch_activate(source);
  return source;
}

static void unwatchSignal(dispatch_source_t source, int sig, const struct sigaction *previous)
{
  if (!source) return;
  dispatch_source_cancel(source);
  sigaction(sig, previous, NULL);
}

static int runAgent(void)
{
  gStartMs = nowMs();
  gExitStatus = 69;
  gPort = IONotificationPortCreate(kIOMainPortDefault);
  CFRunLoopSourceRef notifications = gPort ? IONotificationPortGetRunLoopSource(gPort) : NULL;
  CFMutableDictionaryRef matching = notifications ? IOServiceMatching("PianoKeyboard") : NULL;
  io_iterator_t it = IO_OBJECT_NULL;
  if (matching && IOServiceAddMatchingNotification(gPort, kIOFirstMatchNotification, matching, matched, NULL, &it) == KERN_SUCCESS) {
    gInertTimer = CFRunLoopTimerCreateWithHandler(kCFAllocatorDefault, CFAbsoluteTimeGetCurrent() + kKextWaitMs / 1000, 0, 0, 0,
                                                  ^(CFRunLoopTimerRef timer) {
                                                    @autoreleasepool { inertDeadline(timer, NULL); }
                                                  });
    struct sigaction previousTerm, previousInt;
    dispatch_source_t term = gInertTimer ? watchSignal(SIGTERM, &previousTerm) : NULL;
    dispatch_source_t interrupt = term ? watchSignal(SIGINT, &previousInt) : NULL;
    if (interrupt) {
      CFRunLoopAddSource(CFRunLoopGetCurrent(), notifications, kCFRunLoopDefaultMode);
      matched(NULL, it);   // arms the matching notification and takes an already published PianoKeyboard
      CFRunLoopRun();
    } else {
      os_log_error(gLog, "could not set up the agent's inert deadline or signal handlers");
    }
    unwatchSignal(interrupt, SIGINT, &previousInt);
    unwatchSignal(term, SIGTERM, &previousTerm);
  } else {
    os_log_error(gLog, "could not register for PianoKeyboard notifications");
  }
  if (gInertTimer) {
    CFRunLoopTimerInvalidate(gInertTimer);
    CFRelease(gInertTimer);
    gInertTimer = NULL;
  }
  if (gInterest) IOObjectRelease(gInterest);
  if (gKeyboard) IOObjectRelease(gKeyboard);
  if (it) IOObjectRelease(it);
  if (gPort) IONotificationPortDestroy(gPort);
  gInterest = gKeyboard = IO_OBJECT_NULL;
  gPort = NULL;
  return gExitStatus;
}

static int check(void)
{
  CFMutableDictionaryRef matching = IOServiceMatching("PianoKeyboard");
  io_service_t s = matching ? IOServiceGetMatchingService(kIOMainPortDefault, matching) : IO_OBJECT_NULL;   // matching is consumed
  const int attached = attachedValue(s);
  const int enabled = autoToggleEnabled();
  const int pref = uaPref();
  printf("keyboard=%s\nattached=%s\nopt_out=%s\nvirtual_keyboard=%s\nactivate_settings=%s\ndecision_on_first_edge=%s\n",
         s != IO_OBJECT_NULL ? "present" : "missing", attached < 0 ? "unknown" : attached ? "yes" : "no", enabled ? "no" : "yes",
         pref < 0 ? "unset" : pref ? "on" : "off", access(kActivatePath, X_OK) == 0 ? "present" : "missing",
         osk_action_name(osk_decide(attached, -1, enabled)));
  if (s != IO_OBJECT_NULL) IOObjectRelease(s);
  return s != IO_OBJECT_NULL && attached >= 0 ? 0 : 69;
}

int main(int argc, const char **argv)
{
  @autoreleasepool {
    gLog = os_log_create("com.unixnu.piano", "osk-watch");
    if (argc == 2 && !strcmp(argv[1], "--check")) return check();
    if (argc != 2 || strcmp(argv[1], "--run")) {
      fprintf(stderr, "usage: piano-osk-watch --run | --check\n");
      return 64;
    }
    return runAgent();
  }
}
