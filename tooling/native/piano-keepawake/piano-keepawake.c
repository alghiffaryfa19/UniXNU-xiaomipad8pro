// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// piano-keepawake: the tablet stays out of idle sleep while it is worked on over the USB debug link, and only then
// (docs/userland.md section 6a; the rule is KeepAwakePolicy.h's). A root LaunchDaemon (com.unixnu.piano-keepawake: RunAtLoad,
// restarted on failure). It evaluates at start, on every IOPS power-source notification and every 10 s, and holds its assertions
// with IOPMAssertionCreateWithName (public IOKit; powerd drops them when the process ends). The inputs:
//   power  IOPSGetProvidingPowerSourceType (PianoPower's AppleSmartBattery through powerd): "AC Power" is external
//   link   PianoUsbNet's IOLinkStatus, the standard IONetworkController property, read from the provider of the
//          IOEthernetInterface that PianoDwc3 publishes with piano-usb-net=1. Valid and active once the Mac has selected the NCM
//          data interface; down again at a disconnect, a bus reset or when the Mac leaves it (Dwc3Gadget.h netSetAlt/netReset).
//   files  /private/var/piano/keepawake.force: the old always-on behaviour; /private/var/piano/keepawake.display: the display
//          kept on as well while the debug link holds
// After its first evaluation it retires the hand-installed com.unixnu.piano.keepawake job, once (LegacyJob.h).
// State: /private/var/db/piano-keepawake/status, rewritten on every change. Lines go to the system log:
//   log show --last 1h --predicate 'process == "piano-keepawake"'
//
//   piano-keepawake --run      the daemon (its job's arguments)
//   piano-keepawake --check    the inputs, the decision, the daemon's status file and the old job's state; changes nothing
#include "KeepAwakePolicy.h"
#include "LegacyJob.h"
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/ps/IOPSKeys.h>
#include <IOKit/ps/IOPowerSources.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#define KA_FORCE "/private/var/piano/keepawake.force"
#define KA_DISPLAY "/private/var/piano/keepawake.display"
#define KA_STATUS KA_STATE_DIR "/status"
#define KA_LINK_STATUS_KEY "IOLinkStatus"   // kIOLinkStatus (IOKit/network/IONetworkController.h)
#define KA_USB_NET_CLASS "PianoUsbNet"
enum { KA_PERIOD_MS = 10000, KA_LEGACY_RETRY_S = 60 };

static const char *gRoot = "";
static const char *gLaunchctl = "/bin/launchctl";
static unsigned gPeriodMs = KA_PERIOD_MS;

static struct ka_held gHeld;
static struct ka_inputs gLast;
static int gEvaluated, gLastFailed;
static enum ka_legacy gLegacy = KA_LEGACY_FAILED;
static int gLegacyDone;
static time_t gLegacyNext;

static void path_of(const char *path, char *out, size_t size)
{
  snprintf(out, size, "%s%s", gRoot, path);
}

static int present(const char *path)
{
  char p[1024];
  struct stat st;
  path_of(path, p, sizeof p);
  return !stat(p, &st);
}

#ifdef PIANO_KEEPAWAKE_HOST_TEST
// The host tests (tests/run-keepawake-host.sh) only: a scratch root, a launchctl stand-in, a short period, and simulated power and
// link states from ROOT/sim-power (ac|battery|unknown) and ROOT/sim-link (up|down|absent). Not in the installed binary.
static void host_config(void)
{
  const char *v;
  if ((v = getenv("PIANO_KEEPAWAKE_ROOT"))) gRoot = v;
  if ((v = getenv("PIANO_KEEPAWAKE_LAUNCHCTL"))) gLaunchctl = v;
  if ((v = getenv("PIANO_KEEPAWAKE_PERIOD_MS")) && atoi(v) > 0) gPeriodMs = (unsigned)atoi(v);
}

static int sim(const char *name, char *out, size_t size)
{
  char p[1024];
  snprintf(p, sizeof p, "%s/%s", gRoot, name);
  FILE *f = fopen(p, "r");
  if (!f) return 0;
  int ok = fgets(out, (int)size, f) != NULL;
  fclose(f);
  if (ok) out[strcspn(out, "\r\n")] = 0;
  return ok;
}
#endif

static enum ka_power read_power(void)
{
#ifdef PIANO_KEEPAWAKE_HOST_TEST
  char s[32];
  if (sim("sim-power", s, sizeof s))
    return !strcmp(s, "ac") ? KA_POWER_EXTERNAL : !strcmp(s, "battery") ? KA_POWER_BATTERY : KA_POWER_UNKNOWN;
#endif
  CFTypeRef blob = IOPSCopyPowerSourcesInfo();
  if (!blob) return KA_POWER_UNKNOWN;
  CFStringRef type = IOPSGetProvidingPowerSourceType(blob);   // not ours to release
  char buf[64];
  enum ka_power p = type && CFStringGetCString(type, buf, sizeof buf, kCFStringEncodingUTF8) ? ka_power_from_type(buf)
                                                                                              : KA_POWER_UNKNOWN;
  CFRelease(blob);
  return p;
}

static enum ka_link controller_link(io_registry_entry_t controller)
{
  CFTypeRef v = IORegistryEntryCreateCFProperty(controller, CFSTR(KA_LINK_STATUS_KEY), kCFAllocatorDefault, 0);
  int64_t status = 0;
  int have = v && CFGetTypeID(v) == CFNumberGetTypeID() && CFNumberGetValue((CFNumberRef)v, kCFNumberSInt64Type, &status);
  if (v) CFRelease(v);
  return ka_link_from_status(have, (uint64_t)status);
}

// PianoUsbNet itself is attached and started but not registered (only its interface is), so it is found as the interface's
// provider rather than by matching its class.
static enum ka_link read_link(void)
{
#ifdef PIANO_KEEPAWAKE_HOST_TEST
  char v[32];
  if (sim("sim-link", v, sizeof v)) return !strcmp(v, "up") ? KA_LINK_UP : !strcmp(v, "down") ? KA_LINK_DOWN : KA_LINK_ABSENT;
#endif
  enum ka_link link = KA_LINK_ABSENT;
  io_iterator_t it = IO_OBJECT_NULL;
  if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOEthernetInterface"), &it) != KERN_SUCCESS) return link;
  io_service_t s;
  while ((s = IOIteratorNext(it))) {
    io_registry_entry_t parent = IO_OBJECT_NULL;
    if (IORegistryEntryGetParentEntry(s, kIOServicePlane, &parent) == KERN_SUCCESS) {
      if (IOObjectConformsTo(parent, KA_USB_NET_CLASS)) link = ka_link_merge(link, controller_link(parent));
      IOObjectRelease(parent);
    }
    IOObjectRelease(s);
  }
  IOObjectRelease(it);
  return link;
}

static struct ka_inputs read_inputs(void)
{
  struct ka_inputs in = {read_power(), read_link(), present(KA_FORCE), present(KA_DISPLAY)};
  return in;
}

static CFStringRef assertion_type(unsigned index)
{
  switch (index) {
  case 0: return kIOPMAssertPreventUserIdleSystemSleep;
  case 1: return kIOPMAssertPreventUserIdleDisplaySleep;
  case 2: return CFSTR("PreventSystemSleep");   // what caffeinate -s takes (IOPMLib.h marks the constant deprecated)
  default: return kIOPMAssertPreventDiskIdle;
  }
}

static int take(void *ctx, unsigned index, enum ka_mode mode, uint32_t *id)
{
  (void)ctx;
  CFStringRef name = mode == KA_MODE_FORCE ? CFSTR("piano-keepawake: forced on by " KA_FORCE)
                     : index == 1          ? CFSTR("piano-keepawake: USB debug link on external power (display: " KA_DISPLAY ")")
                                           : CFSTR("piano-keepawake: USB debug link on external power");
  IOPMAssertionID a = kIOPMNullAssertionID;
  IOReturn r = IOPMAssertionCreateWithName(assertion_type(index), kIOPMAssertionLevelOn, name, &a);
  if (r != kIOReturnSuccess) {
    syslog(LOG_ERR, "%s for %s: IOPMAssertionCreateWithName failed (0x%x)", ka_type_name(index), ka_mode_name(mode), r);
    return -1;
  }
  *id = a;
  return 0;
}

static void release(void *ctx, unsigned index, uint32_t id)
{
  (void)ctx;
  IOReturn r = IOPMAssertionRelease(id);
  if (r != kIOReturnSuccess) syslog(LOG_ERR, "%s: IOPMAssertionRelease failed (0x%x)", ka_type_name(index), r);
}

static const struct ka_ops gOps = {take, release, NULL};

static const char *legacy_name(void)
{
  if (!gLegacyDone && gLegacy == KA_LEGACY_FAILED) return "pending";
  switch (gLegacy) {
  case KA_LEGACY_NONE: return "none";
  case KA_LEGACY_RETIRED: return "retired";
  case KA_LEGACY_LEFT: return "left";
  default: return "failed";
  }
}

static enum ka_mode held_mode(void)
{
  for (unsigned i = 0; i < KA_COUNT; ++i)
    if (gHeld.mask & (1u << i)) return gHeld.mode[i];
  return KA_MODE_NONE;
}

static void write_status(const char *state)
{
  char dir[1024], path[1024], tmp[1100], held[160];
  path_of(KA_STATE_DIR, dir, sizeof dir);
  path_of(KA_STATUS, path, sizeof path);
  snprintf(tmp, sizeof tmp, "%s.new", path);
  if (ka_mkdir(dir, 0755)) return;
  FILE *f = fopen(tmp, "w");
  if (!f) return;
  char stamp[32] = "?";
  time_t now = time(NULL);
  struct tm tm;
  if (gmtime_r(&now, &tm)) strftime(stamp, sizeof stamp, "%Y-%m-%dT%H:%M:%SZ", &tm);
  ka_mask_names(gHeld.mask, held, sizeof held);
  fprintf(f, "state=%s\npid=%d\nupdated=%s\npower=%s\nusb_link=%s\nforce=%d\ndisplay=%d\nmode=%s\nheld=%s\nfailed=%d\nlegacy=%s\n",
          state, (int)getpid(), stamp, ka_power_name(gLast.power), ka_link_name(gLast.link), gLast.force, gLast.display,
          ka_mode_name(held_mode()), held, gLastFailed, legacy_name());
  if (fclose(f) || rename(tmp, path)) unlink(tmp);
}

static void evaluate(const char *why)
{
  struct ka_inputs in = read_inputs();
  struct ka_want want = ka_decide(in);
  const unsigned before = gHeld.mask;
  const enum ka_mode before_mode = held_mode();
  int failed = ka_reconcile(&gHeld, want, &gOps);
  int changed = !gEvaluated || in.power != gLast.power || in.link != gLast.link || in.force != gLast.force ||
                in.display != gLast.display || before != gHeld.mask || before_mode != held_mode() || failed != gLastFailed;
  gLast = in;
  gLastFailed = failed;
  gEvaluated = 1;
  if (!changed) return;
  char held[160];
  ka_mask_names(gHeld.mask, held, sizeof held);
  syslog(LOG_NOTICE, "%s: power %s, USB debug link %s, force %d, display %d: holding %s (%s)%s", why, ka_power_name(in.power),
         ka_link_name(in.link), in.force, in.display, held, ka_mode_name(held_mode()), failed ? "; a take failed, retried in 10 s" : "");
  write_status("running");
}

static void legacy_step(int first)
{
  if (gLegacyDone || (!first && time(NULL) < gLegacyNext)) return;
  static char said[sizeof ((struct ka_legacy_env *)0)->message];
  struct ka_legacy_env e = {gRoot, gLaunchctl, {0}};
  const enum ka_legacy before = gLegacy;
  gLegacy = ka_legacy_retire(&e);
  gLegacyDone = gLegacy != KA_LEGACY_FAILED;
  gLegacyNext = time(NULL) + KA_LEGACY_RETRY_S;
  if (e.message[0] && strcmp(e.message, said)) {   // a retry that fails the same way is not logged again
    syslog(gLegacy == KA_LEGACY_FAILED ? LOG_ERR : LOG_NOTICE, "%s", e.message);
    memcpy(said, e.message, sizeof said);
  }
  if (first || gLegacy != before || gLegacyDone) write_status("running");
}

static void on_power(void *context)
{
  (void)context;
  evaluate("power source changed");
}

static void on_timer(CFRunLoopTimerRef timer, void *info)
{
  (void)timer;
  (void)info;
  evaluate("check");
  legacy_step(0);
}

static void on_term(void *context)
{
  (void)context;
  struct ka_want none = {KA_MODE_NONE, 0};
  ka_reconcile(&gHeld, none, &gOps);
  syslog(LOG_NOTICE, "stopped (SIGTERM): every assertion released");
  write_status("stopped");
  exit(0);
}

static int run(void)
{
  openlog("piano-keepawake", LOG_PID, LOG_DAEMON);
  signal(SIGPIPE, SIG_IGN);
  signal(SIGTERM, SIG_IGN);
  dispatch_source_t term = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, dispatch_get_main_queue());
  if (term) {
    dispatch_source_set_event_handler_f(term, on_term);
    dispatch_resume(term);
  } else {
    signal(SIGTERM, SIG_DFL);
  }
  CFRunLoopSourceRef ps = IOPSNotificationCreateRunLoopSource(on_power, NULL);
  if (ps) {
    CFRunLoopAddSource(CFRunLoopGetCurrent(), ps, kCFRunLoopDefaultMode);
    CFRelease(ps);
  } else {
    syslog(LOG_ERR, "no IOPS notification source: the %u ms check alone", gPeriodMs);
  }
  const double period = gPeriodMs / 1000.0;
  CFRunLoopTimerRef timer = CFRunLoopTimerCreate(kCFAllocatorDefault, CFAbsoluteTimeGetCurrent() + period, period, 0, 0, on_timer, NULL);
  if (!timer) {
    syslog(LOG_ERR, "cannot make the check timer");
    return 1;
  }
  CFRunLoopAddTimer(CFRunLoopGetCurrent(), timer, kCFRunLoopDefaultMode);
  syslog(LOG_NOTICE, "started: rule external power + USB debug link (PianoUsbNet IOLinkStatus) -> PreventUserIdleSystemSleep; "
                     "override " KA_FORCE "; check every %u ms and on power-source changes", gPeriodMs);
  evaluate("start");
  legacy_step(1);
  CFRunLoopRun();
  return 1;
}

static int check(void)
{
  struct ka_inputs in = read_inputs();
  struct ka_want want = ka_decide(in);
  char names[160], path[1024];
  ka_mask_names(want.mask, names, sizeof names);
  printf("power=%s\nusb_link=%s\nforce=%d\ndisplay=%d\ndecision=%s\nwant=%s\n", ka_power_name(in.power), ka_link_name(in.link),
         in.force, in.display, ka_mode_name(want.mode), names);
  struct ka_legacy_env e = {gRoot, gLaunchctl, {0}};
  int loaded = ka_legacy_loaded(&e);
  printf("legacy_plist=%s\nlegacy_loaded=%s\nlegacy_copy=%s\n", present(KA_LEGACY_PLIST) ? "present" : "absent",
         loaded < 0 ? "unknown" : loaded ? "yes" : "no", present(KA_LEGACY_COPY) ? "present" : "absent");
  path_of(KA_STATUS, path, sizeof path);
  FILE *f = fopen(path, "r");
  if (!f) {
    printf("daemon_status=none (%s)\n", strerror(errno));
    return 0;
  }
  char line[256];
  while (fgets(line, sizeof line, f)) printf("daemon_%s", line);
  fclose(f);
  return 0;
}

int main(int argc, char **argv)
{
#ifdef PIANO_KEEPAWAKE_HOST_TEST
  host_config();
#endif
  if (argc == 2 && !strcmp(argv[1], "--run")) return run();
  if (argc == 2 && !strcmp(argv[1], "--check")) return check();
  fprintf(stderr, "usage: piano-keepawake --run | --check\n");
  return 2;
}
