// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// piano-power-settings: the owner's three choices about the cover and the power button (docs/policy.md section 13), and automatic
// brightness (docs/drivers/backlight.md).
//   cover close on battery   sleep | displayOff      LidCloseOnBattery    -> machdep.piano_policy_lid_sleep_batt  (1 sleep, 0 display off)
//   cover close on power     displayOff | sleep      LidCloseOnPower      -> machdep.piano_policy_lid_sleep_ac    (1 sleep, 0 display off)
//   power button short press displayOff | sleep      PowerKeyShortPress   -> machdep.piano_policy_powerkey_action (1 display off, 0 sleep)
//   automatic brightness     on | off                AutomaticBrightness  -> PianoBacklight piano-backlight-auto (1 on, 0 manual), written
//                                                                            only when piano-backlight-auto-requested differs (so "on",
//                                                                            the driver's own default, writes nothing); "off" is brought
//                                                                            back after every boot (the driver keeps it for the boot)
//   charge limit             on | off                ChargeLimit          -> PianoPower's 6-key setProperties transaction (enabled,
//                                                                            stop 80, resume 75, mode 0, inhibit 0, the revision read
//                                                                            before), issued only when the published PianoCharge state
//                                                                            differs: on = the 80 % hold, the adapter powering the
//                                                                            system (resume at 75); off = charge to 100 % (the default;
//                                                                            a boot default never costs a transaction)
// A root LaunchDaemon (com.unixnu.piano-power-settings: RunAtLoad, KeepAlive; Mach service com.unixnu.piano.power-settings):
//   1. reads /Library/Preferences/com.unixnu.piano.plist at start and whenever it changes (a vnode watch; a slow retry while the file or
//      the kernel's sysctls are absent, or PianoBacklight while the brightness choice is off), and writes the three sysctls PianoPolicy
//      owns and PianoBacklight's automatic mode (only when they differ). A missing plist means
//      the defaults (battery sleep, power display off, key display off); a bad value falls back to that key's default, logged.
//   2. serves the Mach service: "get" and "set" (key, value), from a peer whose euid is root or a member of admin. The plist is written
//      here, atomically (the UI never writes it, never touches a sysctl). "bootflag" reads the OS switch's byte (machdep.piano_bootflag is
//      root-only both ways, so the pane and PianoMonitor read it here); "bootflag-set" <request> writes it: the request number is checked
//      against the whitelist first (1..8 valid, 9/10 reserved for the Windows tile, anything else refused) and only then written as root by
//      sysctlbyname; the PianoDwc3 kext refuses every write unless piano-bootflag-write=1 (EPERM), and the daemon maps that and the other
//      errno/kext refusals to a ps_bootflag_status for the client. The restart itself is the client's job (shutdown -r now).
//   3. serves the power key's display-off request: PianoPolicy bumps the property piano-policy-display-sleep-requests on its service and
//      sends kIOMessageServicePropertyChange; on a counter above the last handled one this runs /usr/bin/pmset displaysleepnow (the root
//      daemon of piano-policy-agent does the same for the cover) and writes machdep.piano_policy_display_sleep_served. If the display
//      stays on, PianoPolicy sleeps the system itself 2 s after the request (a dead daemon never leaves the key doing nothing).
//   4. while PowerKeyShortPress is displayOff, turns on the macOS user setting "require password immediately after sleep or screen
//      saver begins" for the console user: com.apple.screensaver askForPassword = 1 and askForPasswordDelay = 0, written with
//      `launchctl asuser UID sudo -u #UID defaults write` (the documented preferences; no TCC, SIP or profile change), only when they
//      differ, at start, whenever the plist is applied and, if nobody was logged in then, when a user shows up (a slow retry) or the
//      key is pressed. With PowerKeyShortPress=sleep nothing of the user's lock setting is read or written.
// Stock calls only: CoreFoundation, IOKit, XPC, sysctlbyname, posix_spawn of pmset, launchctl, sudo and defaults. Idle cost: no timer
// unless something is missing.
//
//   piano-power-settings --run            the daemon (its job's arguments)
//   piano-power-settings --check          read only: the plist, the effective settings, the kernel's values, the counters
//   piano-power-settings --get            the four settings, one KEY=VALUE per line
//   piano-power-settings --set KEY VALUE  (root) write the plist and apply it now; the daemon notices the plist as well
// Log: log show --last 1h --predicate 'process == "piano-power-settings"'
#include "PowerSettingsModel.h"
#include "PowerSettingsPlist.h"
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <grp.h>
#include <membership.h>
#include <notify.h>
#include <pwd.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <string.h>
#include <sys/event.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <syslog.h>
#include <xpc/xpc.h>

extern char **environ;

static const char *gPlist = PS_PLIST_PATH;
static const char *gService = PS_SERVICE;
static const char *gPmset = "/usr/bin/pmset";
static gid_t gAdminGid = PS_ADMIN_GID;
static unsigned gRetryMs = 60000;       // while the plist or a sysctl is missing
static const char *gSysctlDir;          // host tests: files in place of sysctls
static const char *gRequestsFile;       // host tests: the request counter in place of the registry property
static const char *gDefaultsStub;       // host tests: a stand-in for "defaults as the console user" (UID, then defaults' own arguments)
static const char *gConsoleUidFile;     // host tests: the console user's uid in a file (0 = nobody)
static const char *gBacklightFile;      // host tests: PianoBacklight's piano-backlight-auto-requested in a file (absent = no driver)
static int gBacklightPending;           // the brightness choice is off and PianoBacklight (with automatic mode) is not there yet
static const char *gChargeFile;         // host tests: PianoPower's PianoCharge state in a file (absent = no service)
static int gChargePending;              // the charge-limit choice is not applied yet (PianoPower absent, or a failed transaction)
static int gCli;                        // the command line modes print to stdout, the daemon logs
#ifdef PIANO_PS_HOST_TEST
static const char *gLogFile;
#endif

static dispatch_queue_t gQ;
static struct ps_settings gSettings;    // as last applied
static int gHaveSettings, gKernelOk;
static uint32_t gHandled;               // display-off requests handled (the counter's last value acted on)
static int gBaselined;
static dispatch_source_t gWatch, gRetry, gLockRetry;
static int gLockPending;                // the lock setting is wanted but not (yet) in place: no console user, or a write failed
static unsigned gGeneration;

#ifdef PIANO_PS_HOST_TEST
// The host tests (tests/run-power-settings-host.sh) only, never in the installed binary: scratch plist and sysctl files, a pmset
// stand-in, an own Mach service name, a short retry, another "admin" group, and SIGUSR1 for the request counter.
static void host_config(void)
{
  const char *v;
  if ((v = getenv("PIANO_PS_PLIST"))) gPlist = v;
  gLogFile = getenv("PIANO_PS_LOGFILE");
  if ((v = getenv("PIANO_PS_SERVICE"))) gService = v;
  if ((v = getenv("PIANO_PS_PMSET"))) gPmset = v;
  if ((v = getenv("PIANO_PS_SYSCTL_DIR"))) gSysctlDir = v;
  if ((v = getenv("PIANO_PS_REQUESTS_FILE"))) gRequestsFile = v;
  if ((v = getenv("PIANO_PS_DEFAULTS"))) gDefaultsStub = v;
  if ((v = getenv("PIANO_PS_CONSOLE_UID_FILE"))) gConsoleUidFile = v;
  if ((v = getenv("PIANO_PS_BACKLIGHT_FILE"))) gBacklightFile = v;
  if ((v = getenv("PIANO_PS_CHARGE_FILE"))) gChargeFile = v;
  if ((v = getenv("PIANO_PS_ADMIN_GID"))) gAdminGid = (gid_t)atoi(v);
  if ((v = getenv("PIANO_PS_RETRY_MS")) && atoi(v) > 0) gRetryMs = (unsigned)atoi(v);
}
#endif

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...)
{
  char line[600];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  if (gCli) printf("%s\n", line);
  else syslog(LOG_NOTICE, "%s", line);
#ifdef PIANO_PS_HOST_TEST
  if (gLogFile) {   // the host tests read the daemon's lines from a file
    FILE *f = fopen(gLogFile, "a");
    if (f) {
      fprintf(f, "%s\n", line);
      fclose(f);
    }
  }
#endif
}

// ------------------------------------------------------------------------------------------------------------------- sysctls
// 0, or an errno. In a host test a sysctl is a file DIR/NAME holding a number.
static int sysctl_get(const char *name, int *value)
{
  if (gSysctlDir) {
    char p[1024];
    snprintf(p, sizeof p, "%s/%s", gSysctlDir, name);
    FILE *f = fopen(p, "r");
    if (!f) return ENOENT;
    int ok = fscanf(f, "%d", value) == 1;
    fclose(f);
    return ok ? 0 : EINVAL;
  }
  size_t len = sizeof *value;
  return sysctlbyname(name, value, &len, NULL, 0) ? errno : 0;
}
static int sysctl_set(const char *name, int value)
{
  if (gSysctlDir) {
    char p[1024];
    snprintf(p, sizeof p, "%s/%s", gSysctlDir, name);
    if (access(p, F_OK)) return ENOENT;
    FILE *f = fopen(p, "w");
    if (!f) return errno;
    fprintf(f, "%d\n", value);
    return fclose(f) ? errno : 0;
  }
  return sysctlbyname(name, NULL, NULL, &value, sizeof value) ? errno : 0;
}
static int sysctl_text(const char *name, char *out, size_t size)
{
  out[0] = 0;
  if (gSysctlDir) return ENOENT;
  size_t len = size - 1;
  if (sysctlbyname(name, out, &len, NULL, 0)) return errno;
  out[len < size ? len : size - 1] = 0;
  return 0;
}

// ------------------------------------------------------------------------------------------------------------ the OS switch's boot flag
// machdep.piano_bootflag (firmware/selector/bootflag.h): root-only to read AND write (the PianoDwc3 kext gates both with
// kauth_cred_issuser), so the pane and the menu read it through this daemon. The kext refuses every write unless the boot argument
// piano-bootflag-write=1 is set (EPERM), and refuses a byte another writer owns (also EPERM). The daemon is root, so it reads the byte,
// decides whether it is ours (skip the write if it is not), and writes the whitelisted request.
static int bootflag_read(int *byte)
{
  *byte = -1;
  return sysctl_get(PS_BF_SYSCTL, byte);   // 0 or an errno (ENOENT: PianoDwc3 absent or older)
}

// The piano-bootflag-write boot argument as the kext holds it (host tests only: the file DIR/piano-bootflag-write; absent = writes refused).
#ifdef PIANO_PS_HOST_TEST
static int bootflag_write_allowed(void)
{
  int v = 0;
  return sysctl_get("piano-bootflag-write", &v) == 0 && v == 1;
}
#endif

// Writes a whitelisted request (the caller already checked 1..8) and maps the outcome to a ps_bootflag_status. The byte is read first: if
// it is not ours the write is skipped (FOREIGN), so the EPERM that comes back after a byte that is ours is only the piano-bootflag-write=0
// refusal. Host tests emulate the kext's piano-bootflag-write gate with the file DIR/piano-bootflag-write.
static enum ps_bootflag_status bootflag_write(int req)
{
  int byte = -1;
  if (bootflag_read(&byte)) return PS_BF_READ_FAILED;
  int once, def;
  if (ps_bootflag_decode(byte, &once, &def) != 0) return PS_BF_FOREIGN;
#ifdef PIANO_PS_HOST_TEST
  if (!bootflag_write_allowed()) return PS_BF_WRITE_REFUSED;
#endif
  const int err = sysctl_set(PS_BF_SYSCTL, req);
  if (err == 0) return PS_BF_OK;
  if (err == EPERM) return PS_BF_WRITE_REFUSED;
  return PS_BF_WRITE_FAILED;
}

// ------------------------------------------------------------------------------------------------------------- PianoBacklight
// piano-backlight-auto-requested: 1, 0, or -1 (no PianoBacklight, or one without automatic mode).
static int backlight_requested(void)
{
  if (gBacklightFile) {
    FILE *f = fopen(gBacklightFile, "r");
    if (!f) return -1;
    int v = -1;
    const int ok = fscanf(f, "%d", &v) == 1;
    fclose(f);
    return ok ? v != 0 : -1;
  }
  const io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(PS_BACKLIGHT_CLASS));
  if (!svc) return -1;
  CFStringRef name = CFStringCreateWithCString(kCFAllocatorDefault, PS_BACKLIGHT_REQUESTED, kCFStringEncodingUTF8);
  CFTypeRef p = name ? IORegistryEntryCreateCFProperty(svc, name, kCFAllocatorDefault, 0) : NULL;
  if (name) CFRelease(name);
  IOObjectRelease(svc);
  int r = -1;
  if (p && CFGetTypeID(p) == CFBooleanGetTypeID()) r = CFBooleanGetValue((CFBooleanRef)p) ? 1 : 0;
  else if (p && CFGetTypeID(p) == CFNumberGetTypeID()) {
    int v = 0;
    if (CFNumberGetValue((CFNumberRef)p, kCFNumberIntType, &v)) r = v != 0;
  }
  if (p) CFRelease(p);
  return r;
}
// Sets piano-backlight-auto (ON 1/0) as an administrator; 0 or an IOReturn / errno.
static int backlight_set(int on)
{
  if (gBacklightFile) {
    FILE *f = fopen(gBacklightFile, "w");
    if (!f) return errno;
    fprintf(f, "%d\n", on ? 1 : 0);
    if (fclose(f)) return errno;
    char calls[1100];
    snprintf(calls, sizeof calls, "%s.calls", gBacklightFile);
    if ((f = fopen(calls, "a"))) {
      fprintf(f, "%s=%d\n", PS_BACKLIGHT_AUTO, on ? 1 : 0);
      fclose(f);
    }
    return 0;
  }
  const io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(PS_BACKLIGHT_CLASS));
  if (!svc) return ENOENT;
  const int32_t value = on ? 1 : 0;
  CFStringRef key = CFStringCreateWithCString(kCFAllocatorDefault, PS_BACKLIGHT_AUTO, kCFStringEncodingUTF8);
  CFNumberRef number = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &value);
  const void *keys[] = {key}, *values[] = {number};
  CFDictionaryRef request = key && number ? CFDictionaryCreate(kCFAllocatorDefault, keys, values, 1, &kCFTypeDictionaryKeyCallBacks,
                                                               &kCFTypeDictionaryValueCallBacks)
                                          : NULL;
  const kern_return_t kr = request ? IORegistryEntrySetCFProperties(svc, request) : KERN_RESOURCE_SHORTAGE;
  if (request) CFRelease(request);
  if (number) CFRelease(number);
  if (key) CFRelease(key);
  IOObjectRelease(svc);
  return kr == KERN_SUCCESS ? 0 : (int)kr;
}

// Brings PianoBacklight's automatic mode in line with the AutomaticBrightness choice (nothing when it already is).
static void backlight_apply(const char *why, const struct ps_settings *s)
{
  const int value = s->v[PS_AUTO_BRIGHTNESS];
  const int requested = backlight_requested();
  const enum ps_backlight_action a = ps_backlight_decide(value, requested);
  const int was = gBacklightPending;
  gBacklightPending = a == PS_BL_UNAVAILABLE;
  if (a == PS_BL_UNAVAILABLE) {
    if (!was)
      say("%s: AutomaticBrightness = off, but PianoBacklight has no automatic mode (piano-backlight=2 piano-backlight-auto=1) yet; asked "
          "again in %u s", why, gRetryMs / 1000);
    return;
  }
  if (a == PS_BL_NONE) return;
  const int err = backlight_set(value == PS_AUTO_ON);
  if (err) {
    gBacklightPending = 1;   // retried with the slow timer
    say("%s: AutomaticBrightness = %s: %s = %d failed (%#x)", why, ps_value_name(PS_AUTO_BRIGHTNESS, value), PS_BACKLIGHT_AUTO,
        value == PS_AUTO_ON, (unsigned)err);
    return;
  }
  say("%s: AutomaticBrightness = %s: %s %d -> %d", why, ps_value_name(PS_AUTO_BRIGHTNESS, value), PS_BACKLIGHT_REQUESTED, requested,
      value == PS_AUTO_ON);
}

// ------------------------------------------------------------------------------------------------------------- PianoPower charge limit
// The PianoCharge dictionary's numbers (host tests: the file holds "enabled stop resume revision", -1 when the state is unknown).
static int charge_state_read(struct ps_charge_state *st)
{
  st->enabled = st->stop = st->resume = st->revision = -1;
  if (gChargeFile) {
    FILE *f = fopen(gChargeFile, "r");
    if (!f) return ENOENT;
    const int ok = fscanf(f, "%d %d %d %d", &st->enabled, &st->stop, &st->resume, &st->revision) == 4;
    fclose(f);
    return ok ? 0 : EINVAL;
  }
  const io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(PS_CHARGE_CLASS));
  if (!svc) return ENOENT;
  CFTypeRef p = IORegistryEntryCreateCFProperty(svc, CFSTR(PS_CHARGE_DICT), kCFAllocatorDefault, 0);
  int r = ENOENT;
  if (p && CFGetTypeID(p) == CFDictionaryGetTypeID()) {
    CFDictionaryRef d = (CFDictionaryRef)p;
    const char *const keys[4] = {"HealthEnabled", "HealthStop", "HealthResume", "ConfigRevision"};
    int *const out[4] = {&st->enabled, &st->stop, &st->resume, &st->revision};
    int got = 0;
    for (int i = 0; i < 4; ++i) {
      CFStringRef k = ps_cf(keys[i]);
      CFNumberRef n = k ? (CFNumberRef)CFDictionaryGetValue(d, k) : NULL;   // borrowed; d stays for the loop
      if (n && CFGetTypeID(n) == CFNumberGetTypeID()) {
        int64_t v = 0;
        if (CFNumberGetValue(n, kCFNumberSInt64Type, &v)) {
          *out[i] = (int)v;
          ++got;
        }
      }
      if (k) CFRelease(k);
    }
    r = got == 4 ? 0 : ENOENT;
  }
  if (p) CFRelease(p);
  IOObjectRelease(svc);
  return r;
}
// Sends the 6-key transaction to PianoPower (administrator-gated in the kext; the daemon is root). Host tests: the applied state is
// written to the file (the kext bumps the revision on apply) and the transaction is appended to CALLS.
static int charge_tx_send(const struct ps_charge_tx *t)
{
  if (gChargeFile) {
    FILE *f = fopen(gChargeFile, "w");
    if (!f) return errno;
    fprintf(f, "%u %u %u %u\n", t->enabled, t->stop, t->resume, t->revision + 1u);
    if (fclose(f)) return errno;
    char calls[1100];
    snprintf(calls, sizeof calls, "%s.calls", gChargeFile);
    if ((f = fopen(calls, "a"))) {
      fprintf(f, "enabled=%u stop=%u resume=%u mode=%u inhibit=%u rev=%u\n", t->enabled, t->stop, t->resume, t->mode, t->inhibit,
              t->revision);
      fclose(f);
    }
    return 0;
  }
  const io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(PS_CHARGE_CLASS));
  if (!svc) return ENOENT;
  const uint32_t values[6] = {t->enabled, t->stop, t->resume, t->mode, t->inhibit, t->revision};
  const char *const keys[6] = {"ChargeLimitEnabled", "ChargeLimitStop", "ChargeLimitResume", "ChargeMode", "ChargeTestInhibitSeconds",
                               "ChargeConfigRevision"};
  CFStringRef ckeys[6] = {0};
  CFNumberRef cnums[6] = {0};
  CFMutableDictionaryRef request = CFDictionaryCreateMutable(kCFAllocatorDefault, 6, &kCFTypeDictionaryKeyCallBacks,
                                                             &kCFTypeDictionaryValueCallBacks);
  for (int i = 0; i < 6 && request; ++i) {
    ckeys[i] = CFStringCreateWithCString(kCFAllocatorDefault, keys[i], kCFStringEncodingUTF8);
    cnums[i] = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &values[i]);
    if (!ckeys[i] || !cnums[i]) { request = NULL; break; }   // the loop's creations are released below
    CFDictionarySetValue(request, ckeys[i], cnums[i]);
  }
  const kern_return_t kr = request ? IORegistryEntrySetCFProperties(svc, request) : KERN_RESOURCE_SHORTAGE;
  for (int i = 0; i < 6; ++i) {
    if (ckeys[i]) CFRelease(ckeys[i]);
    if (cnums[i]) CFRelease(cnums[i]);
  }
  if (request) CFRelease(request);
  IOObjectRelease(svc);
  return kr == KERN_SUCCESS ? 0 : (int)kr;
}

// Brings PianoPower's charge limit in line with the ChargeLimit choice (nothing when it already is). PianoPower absent while the
// choice is on, a state without the numbers, or a transaction the kext refused: the slow retry (its next read has a fresh revision).
static void charge_apply(const char *why, const struct ps_settings *s)
{
  const int value = s->v[PS_CHARGE_LIMIT];
  struct ps_charge_state cur = {-1, -1, -1, -1};
  (void)charge_state_read(&cur);
  const enum ps_charge_action a = ps_charge_decide(value, &cur);
  const int was = gChargePending;
  gChargePending = a != PS_CHG_NONE;
  if (a == PS_CHG_NONE) return;
  if (a == PS_CHG_UNAVAILABLE) {
    if (!was)
      say("%s: ChargeLimit = on, but PianoPower has no %s state yet; asked again in %u s", why, PS_CHARGE_DICT, gRetryMs / 1000);
    return;
  }
  if (cur.revision < 0) {   // a state that names no revision: the transaction cannot be versioned, wait for the next read
    if (!was) say("%s: ChargeLimit = %s: PianoPower publishes no %s yet; asked again in %u s", why, ps_value_name(PS_CHARGE_LIMIT, value),
                  "ConfigRevision", gRetryMs / 1000);
    return;
  }
  struct ps_charge_tx t;
  (void)ps_charge_tx_build(value == PS_CHG_ON, (unsigned)cur.revision, &t);
  const int serr = charge_tx_send(&t);
  if (serr) {
    gChargePending = 1;
    say("%s: ChargeLimit = %s: the PianoPower transaction failed (%#x); asked again in %u s", why,
        ps_value_name(PS_CHARGE_LIMIT, value), (unsigned)serr, gRetryMs / 1000);
    return;
  }
  gChargePending = 0;
  say("%s: ChargeLimit = %s: PianoCharge enabled %d -> %d (stop %u, resume %u, rev %u)", why, ps_value_name(PS_CHARGE_LIMIT, value),
      cur.enabled, t.enabled, t.stop, t.resume, t.revision);
}

// ---------------------------------------------------------------------------------------------------------------- the settings
static struct ps_settings load_settings(enum ps_plist_state *state, int *bad)
{
  CFMutableDictionaryRef d = ps_plist_read(gPlist, state);
  struct ps_settings s = ps_plist_settings(d, bad);
  CFRelease(d);
  return s;
}

static void arm_retry(void);
static void ensure_lock(const char *why);

// Reads the plist and brings the three sysctls and PianoBacklight's automatic mode in line (only those that differ). Returns 1 when the
// kernel has the three sysctls (the brightness choice has its own retry flag, gBacklightPending).
static int apply(const char *why)
{
  enum ps_plist_state state;
  int bad;
  const struct ps_settings s = load_settings(&state, &bad);
  if (state == PS_PLIST_BAD) say("%s: %s is not a readable property list: the defaults apply", why, gPlist);
  else if (bad) say("%s: %d setting(s) of %s invalid: their defaults apply", why, bad, gPlist);
  int absent = 0, failed = 0;
  for (int k = 0; k < PS_NPOLICY; ++k) {
    const int want = ps_sysctl_value(&s, k);
    int cur = -1;
    int err = sysctl_get(ps_sysctl_names[k], &cur);
    if (err == 0 && cur == want) continue;
    if (err == 0) err = sysctl_set(ps_sysctl_names[k], want);
    if (err == ENOENT) {
      ++absent;
      continue;
    }
    if (err) {
      ++failed;
      say("%s: %s = %d failed (errno %d)", why, ps_sysctl_names[k], want, err);
      continue;
    }
    say("%s: %s = %s: %s %d -> %d", why, ps_key_names[k], ps_value_name(k, s.v[k]), ps_sysctl_names[k], cur, want);
  }
  if (absent && (!gHaveSettings || gKernelOk))
    say("%s: the kernel has no %s (PianoPolicy absent or older: piano-policy=2 and the 2026-11-29 KC); asked again in %u s", why,
        absent == PS_NPOLICY ? "PianoPolicy choices" : "choice sysctl", gRetryMs / 1000);
  backlight_apply(why, &s);
  charge_apply(why, &s);
  gSettings = s;
  gHaveSettings = 1;
  gKernelOk = !absent && !failed;
  arm_retry();
  ensure_lock(why);
  return gKernelOk;
}

static void apply_soon(void)
{
  const unsigned gen = ++gGeneration;   // a burst of events (a write is several) is one apply
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 300 * NSEC_PER_MSEC), gQ, ^{
    if (gen == gGeneration) apply("plist changed");
  });
}

// A timer only while the kernel's sysctls are missing (PianoPolicy later, or an older KC), the brightness choice "off" waits for
// PianoBacklight, or the charge-limit choice waits for PianoPower. A plist that appears is noticed through
// the change notification (--set and the Mach service post it); one already there through its vnode watch.
static void watch_plist(void);
static void arm_retry(void)
{
  if (gKernelOk && !gBacklightPending && !gChargePending) {
    if (gRetry) {
      dispatch_source_cancel(gRetry);
      gRetry = NULL;
    }
    return;
  }
  if (gRetry) return;
  gRetry = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, gQ);
  dispatch_source_set_timer(gRetry, dispatch_time(DISPATCH_TIME_NOW, (int64_t)gRetryMs * NSEC_PER_MSEC), (uint64_t)gRetryMs * NSEC_PER_MSEC,
                            (uint64_t)gRetryMs * NSEC_PER_MSEC / 10);
  dispatch_source_set_event_handler(gRetry, ^{
    if (!gWatch) watch_plist();
    apply("retry");
  });
  // (arm_retry is called again by apply: it cancels this timer once the kernel has the sysctls and nothing waits for PianoBacklight or PianoPower)
  dispatch_resume(gRetry);
}

// The plist's vnode: written (our own atomic write replaces the file: renamed over, deleted), then the watch is re-made.
static void watch_plist(void)
{
  if (gWatch) {
    dispatch_source_cancel(gWatch);
    gWatch = NULL;
  }
  const int fd = open(gPlist, O_EVTONLY);
  if (fd < 0) return;
  dispatch_source_t w = dispatch_source_create(DISPATCH_SOURCE_TYPE_VNODE, (uintptr_t)fd,
                                               DISPATCH_VNODE_WRITE | DISPATCH_VNODE_DELETE | DISPATCH_VNODE_RENAME |
                                                   DISPATCH_VNODE_EXTEND | DISPATCH_VNODE_REVOKE,
                                               gQ);
  dispatch_source_set_event_handler(w, ^{
    const unsigned long flags = dispatch_source_get_data(w);
    if (flags & (DISPATCH_VNODE_DELETE | DISPATCH_VNODE_RENAME | DISPATCH_VNODE_REVOKE)) {
      watch_plist();   // the file was replaced: watch the new one (a retry while it is not there yet)
      arm_retry();
    }
    apply_soon();
  });
  dispatch_source_set_cancel_handler(w, ^{ close(fd); });
  gWatch = w;
  dispatch_resume(w);
}

// ----------------------------------------------------------------------------------------------------- display-off requests
static int console_uid(void)
{
  if (gConsoleUidFile) {
    FILE *f = fopen(gConsoleUidFile, "r");
    int v = 0;
    if (f && fscanf(f, "%d", &v) != 1) v = 0;
    if (f) fclose(f);
    return v;
  }
  struct stat st;
  return stat("/dev/console", &st) ? 0 : (int)st.st_uid;
}

// posix_spawn + wait (at most 8 s). Returns the exit status, or -1.
static int spawn_wait(char *const argv[])
{
  pid_t pid;
  if (posix_spawn(&pid, argv[0], NULL, NULL, argv, environ)) return -1;
  for (int i = 0; i < 400; ++i) {
    int status;
    const pid_t r = waitpid(pid, &status, WNOHANG);
    if (r == pid) return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    if (r < 0 && errno != EINTR) return -1;
    usleep(20000);
  }
  kill(pid, SIGKILL);
  waitpid(pid, NULL, 0);
  return -1;
}

// A command's standard output (at most size-1 bytes) and exit status (at most 8 s), or -1.
static int spawn_capture(char *const argv[], char *out, size_t size)
{
  int fds[2];
  if (out && size) out[0] = 0;
  if (pipe(fds)) return -1;
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_adddup2(&fa, fds[1], 1);
  posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
  posix_spawn_file_actions_addclose(&fa, fds[0]);
  posix_spawn_file_actions_addclose(&fa, fds[1]);
  pid_t pid;
  const int err = posix_spawn(&pid, argv[0], &fa, NULL, argv, environ);
  posix_spawn_file_actions_destroy(&fa);
  close(fds[1]);
  if (err) {
    close(fds[0]);
    return -1;
  }
  fcntl(fds[0], F_SETFL, O_NONBLOCK);
  size_t n = 0;
  int rc = -1;
  for (int i = 0; i < 400; ++i) {
    ssize_t r;
    while (out && n + 1 < size && (r = read(fds[0], out + n, size - 1 - n)) > 0) n += (size_t)r;
    int status;
    const pid_t w = waitpid(pid, &status, WNOHANG);
    if (w == pid) {
      while (out && n + 1 < size && (r = read(fds[0], out + n, size - 1 - n)) > 0) n += (size_t)r;
      rc = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
      break;
    }
    if (w < 0 && errno != EINTR) break;
    usleep(20000);
    if (i == 399) {
      kill(pid, SIGKILL);
      waitpid(pid, NULL, 0);
    }
  }
  if (out && size) out[n < size ? n : size - 1] = 0;
  close(fds[0]);
  return rc;
}

// ------------------------------------------------------------------------------------------------------------------ screen lock
// `defaults ARGS` as the console user (uid): in the user's session through launchctl asuser, then sudo to the user's uid (the daemon is
// root). Host tests: the stand-in, called as STUB UID ARGS.
static int user_defaults(int uid, const char *const args[], char *out, size_t size)
{
  char u[16], who[24];
  snprintf(u, sizeof u, "%d", uid);
  snprintf(who, sizeof who, "#%d", uid);
  const char *argv[24];
  int n = 0;
  if (gDefaultsStub) {
    argv[n++] = gDefaultsStub;
    argv[n++] = u;
  } else {
    argv[n++] = "/bin/launchctl";
    argv[n++] = "asuser";
    argv[n++] = u;
    argv[n++] = "/usr/bin/sudo";
    argv[n++] = "-n";
    argv[n++] = "-u";
    argv[n++] = who;
    argv[n++] = "/usr/bin/defaults";
  }
  for (int i = 0; args[i] && n < 22; ++i) argv[n++] = args[i];
  argv[n] = NULL;
  return spawn_capture((char *const *)argv, out, size);
}
static int lock_read(int uid, const char *key)
{
  const char *const args[] = {"read", PS_LOCK_DOMAIN, key, NULL};
  char out[64];
  return user_defaults(uid, args, out, sizeof out) == 0 ? ps_lock_parse(out) : -1;
}
static int lock_write(int uid, const char *key, int value)
{
  char v[16];
  snprintf(v, sizeof v, "%d", value);
  const char *const args[] = {"write", PS_LOCK_DOMAIN, key, "-int", v, NULL};
  return user_defaults(uid, args, NULL, 0) == 0 ? 0 : -1;
}
static void lock_retry_stop(void)
{
  if (gLockRetry) {
    dispatch_source_cancel(gLockRetry);
    gLockRetry = NULL;
  }
}
static void lock_retry_arm(void)
{
  if (gLockRetry || gCli) return;
  gLockRetry = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, gQ);
  dispatch_source_set_timer(gLockRetry, dispatch_time(DISPATCH_TIME_NOW, (int64_t)gRetryMs * NSEC_PER_MSEC),
                            (uint64_t)gRetryMs * NSEC_PER_MSEC, (uint64_t)gRetryMs * NSEC_PER_MSEC / 10);
  dispatch_source_set_event_handler(gLockRetry, ^{ ensure_lock("retry"); });   // a stat of /dev/console until somebody is there
  dispatch_resume(gLockRetry);
}
// With PowerKeyShortPress=displayOff: the console user's askForPassword = 1 and askForPasswordDelay = 0, written only where they
// differ. Not displayOff: nothing is read or written (the user's own choice stays). No console user yet (the login window: root owns
// /dev/console): remembered, tried again by the slow timer and before the next display-off request.
static void ensure_lock(const char *why)
{
  if (!gHaveSettings || !ps_lock_wanted(&gSettings)) {
    gLockPending = 0;
    lock_retry_stop();
    return;
  }
  const int uid = console_uid();
  if (uid <= 0) {
    if (!gLockPending) say("%s: the power key turns the display off, but nobody is logged in: the screen lock setting waits for a login", why);
    gLockPending = 1;
    lock_retry_arm();
    return;
  }
  const int ask = lock_read(uid, PS_LOCK_ASK_KEY), delay = lock_read(uid, PS_LOCK_DELAY_KEY);
  const unsigned missing = ps_lock_missing(ask, delay);
  int failed = 0;
  if (missing & PS_LOCK_ASK) failed |= lock_write(uid, PS_LOCK_ASK_KEY, 1);
  if (missing & PS_LOCK_DELAY) failed |= lock_write(uid, PS_LOCK_DELAY_KEY, 0);
  if (missing) {
    if (failed) say("%s: require password after display sleep for uid %d: the write FAILED (askForPassword %d, askForPasswordDelay %d)", why, uid, ask, delay);
    else say("%s: require password immediately after display sleep for uid %d: askForPassword %d -> 1, askForPasswordDelay %d -> 0", why, uid, ask, delay);
  }
  gLockPending = failed ? 1 : 0;
  if (gLockPending) lock_retry_arm();
  else lock_retry_stop();
}

static int display_sleep_now(void)
{
  char *const argv[] = {(char *)gPmset, (char *)"displaysleepnow", NULL};
  int rc = spawn_wait(argv);
  if (rc == 0) return 0;
  say("%s displaysleepnow: status %d", gPmset, rc);
#ifndef PIANO_PS_HOST_TEST
  // The same call in the console user's session, in case SkyLight refuses it from the system domain.
  const int uid = console_uid();
  if (uid > 0) {
    char u[16];
    snprintf(u, sizeof u, "%d", uid);
    char *const argv2[] = {(char *)"/bin/launchctl", (char *)"asuser", u, (char *)gPmset, (char *)"displaysleepnow", NULL};
    rc = spawn_wait(argv2);
    say("launchctl asuser %d pmset displaysleepnow: status %d", uid, rc);
  }
#endif
  return rc;
}

// The request counter: PianoPolicy's registry property (host tests: a file). 0, or an errno.
static io_service_t gPolicyService;
static int requests_read(uint32_t *count)
{
  if (gRequestsFile) {
    FILE *f = fopen(gRequestsFile, "r");
    unsigned v = 0;
    const int ok = f && fscanf(f, "%u", &v) == 1;
    if (f) fclose(f);
    *count = v;
    return ok ? 0 : ENOENT;
  }
  if (!gPolicyService) return ENOENT;
  CFTypeRef p = IORegistryEntryCreateCFProperty(gPolicyService, CFSTR(PS_PROPERTY_REQUESTS), kCFAllocatorDefault, 0);
  if (!p) {
    *count = 0;   // PianoPolicy sets the property at its first request: before that it is 0
    return 0;
  }
  int64_t v = 0;
  const int ok = CFGetTypeID(p) == CFNumberGetTypeID() && CFNumberGetValue((CFNumberRef)p, kCFNumberSInt64Type, &v);
  CFRelease(p);
  *count = (uint32_t)v;
  return ok ? 0 : EINVAL;
}

static void serve_requests(void)
{
  for (int round = 0; round < 4; ++round) {
    uint32_t seen;
    if (requests_read(&seen)) return;
    if (!gBaselined) {   // the first reading is the baseline: a request that came before this daemon was there is not replayed
      gBaselined = 1;
      gHandled = seen;
      return;
    }
    const enum ps_serve what = ps_requests_decide(seen, gHandled);
    if (what == PS_SERVE_NONE) return;
    if (what == PS_SERVE_RESET) {
      say("display-off request counter went back (%u -> %u): PianoPolicy restarted; baseline reset", gHandled, seen);
      gHandled = seen;
      return;
    }
    gHandled = seen;
    if (gLockPending) ensure_lock("display-off request");   // nobody was logged in when the setting was asked for: before the display goes off
    const int rc = display_sleep_now();
    if (rc == 0) {
      const int err = sysctl_set(PS_SYSCTL_SERVED, (int)seen);
      say("display sleep requested (%u): pmset displaysleepnow rc 0%s", seen, err ? " (the served counter could not be written)" : "");
    } else {
      say("display sleep requested (%u): pmset displaysleepnow FAILED (rc %d): PianoPolicy sleeps the system instead", seen, rc);
    }
  }
}

static IONotificationPortRef gPort;
static void policy_message(void *refcon, io_service_t service, natural_t type, void *arg)
{
  (void)refcon;
  (void)service;
  (void)arg;
  if (type == kIOMessageServicePropertyChange) serve_requests();   // any property change of PianoPolicy: the counter read decides
}

static void policy_appeared(void *refcon, io_iterator_t it)
{
  (void)refcon;
  io_service_t s;
  while ((s = IOIteratorNext(it))) {
    if (gPolicyService) {
      IOObjectRelease(s);
      continue;
    }
    gPolicyService = s;   // kept for the daemon's life
    io_object_t notifier;
    const kern_return_t kr = IOServiceAddInterestNotification(gPort, s, kIOGeneralInterest, policy_message, NULL, &notifier);
    gBaselined = 0;
    serve_requests();   // the baseline
    say("watching PianoPolicy for display-off requests (interest %s, counter %u)", kr == KERN_SUCCESS ? "registered" : "FAILED", gHandled);
    if (kr == KERN_SUCCESS) apply("PianoPolicy appeared");   // its sysctls exist from its start: the choices go in at once
  }
}

static void start_requests(void)
{
#ifdef PIANO_PS_HOST_TEST
  if (gRequestsFile) {   // SIGUSR1 stands for the kernel's message
    signal(SIGUSR1, SIG_IGN);
    dispatch_source_t u = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGUSR1, 0, gQ);
    dispatch_source_set_event_handler(u, ^{ serve_requests(); });
    dispatch_resume(u);
    serve_requests();   // the baseline
    return;
  }
#endif
  gPort = IONotificationPortCreate(kIOMainPortDefault);
  IONotificationPortSetDispatchQueue(gPort, gQ);
  io_iterator_t it;
  const kern_return_t kr =
      IOServiceAddMatchingNotification(gPort, kIOFirstMatchNotification, IOServiceMatching("PianoPolicy"), policy_appeared, NULL, &it);
  if (kr != KERN_SUCCESS) {
    say("no match notification for PianoPolicy (kr %#x): display-off requests are not served", kr);
    return;
  }
  policy_appeared(NULL, it);   // arms the iterator (and takes PianoPolicy when it is there already)
}

// ----------------------------------------------------------------------------------------------------------------- the service
static int is_admin(uid_t uid)
{
  uuid_t user, group;
  int member = 0;
  if (!mbr_uid_to_uuid(uid, user) && !mbr_gid_to_uuid(gAdminGid, group) && !mbr_check_membership(user, group, &member)) return member;
  struct passwd *pw = getpwuid(uid);   // the directory service did not answer: the group list
  if (!pw) return 0;
  gid_t groups[64];
  int n = 64;
  if (getgrouplist(pw->pw_name, (int)pw->pw_gid, (int *)groups, &n) < 0) return 0;
  for (int i = 0; i < n; ++i)
    if (groups[i] == gAdminGid) return 1;
  return 0;
}

static void fill_state(xpc_object_t reply)
{
  for (int k = 0; k < PS_NKEYS; ++k) xpc_dictionary_set_string(reply, ps_key_names[k], ps_value_name(k, gSettings.v[k]));
  xpc_dictionary_set_bool(reply, "kernel", gKernelOk);
  xpc_dictionary_set_int64(reply, "backlight", backlight_requested());   // piano-backlight-auto-requested, -1 without automatic mode
  uint32_t requests = 0;
  int served = -1;
  requests_read(&requests);
  sysctl_get(PS_SYSCTL_SERVED, &served);
  xpc_dictionary_set_uint64(reply, "requests", requests);
  xpc_dictionary_set_int64(reply, "served", served);
  char status[1536];
  if (!sysctl_text(PS_SYSCTL_STATUS, status, sizeof status)) xpc_dictionary_set_string(reply, "policy", status);
  int bootflag = -1;
  bootflag_read(&bootflag);   // the raw byte (-1 when PianoDwc3 is absent); the UI decodes it
  xpc_dictionary_set_int64(reply, "bootflag", bootflag);
}

static void handle(xpc_connection_t peer, xpc_object_t msg)
{
  if (xpc_get_type(msg) != XPC_TYPE_DICTIONARY) return;
  xpc_object_t reply = xpc_dictionary_create_reply(msg);
  if (!reply) return;
  const uid_t euid = xpc_connection_get_euid(peer);
  enum ps_request_status st;
  struct ps_request r = {PS_OP_NONE, -1, -1};
  if (!ps_peer_allowed(euid, euid == 0 ? 1 : is_admin(euid))) {
    st = PS_REQ_DENIED;
    say("request from uid %u refused: not root or an administrator", (unsigned)euid);
  } else {
    st = ps_request_parse(xpc_dictionary_get_string(msg, "op"), xpc_dictionary_get_string(msg, "key"),
                          xpc_dictionary_get_string(msg, "value"), &r);
    if (st != PS_REQ_OK) say("request from uid %u refused: %s", (unsigned)euid, ps_status_text(st));
  }
  if (st == PS_REQ_OK && r.op == PS_OP_SET) {
    enum ps_plist_state state;
    int bad;
    struct ps_settings s = load_settings(&state, &bad);   // the file's other values stay as they are
    s.v[r.key] = r.value;
    const int err = ps_plist_write(gPlist, &s);
    if (err) {
      xpc_dictionary_set_bool(reply, "ok", false);
      xpc_dictionary_set_string(reply, "error", strerror(-err));
      say("set %s=%s from uid %u: the plist could not be written (%s)", ps_key_names[r.key], ps_value_name(r.key, r.value), (unsigned)euid,
          strerror(-err));
      xpc_connection_send_message(peer, reply);
      return;
    }
    say("set %s=%s from uid %u", ps_key_names[r.key], ps_value_name(r.key, r.value), (unsigned)euid);
    apply("set");
    watch_plist();   // a plist that did not exist before is watched now
    notify_post(PS_NOTIFY_CHANGED);
  }
  if (st == PS_REQ_OK && r.op == PS_OP_BF_SET) {   // the OS switch: the whitelist first, then the sysctl write as root
    const enum ps_bootflag_status bs = r.value < 0 ? PS_BF_BAD_REQUEST : ps_bootflag_request_check(r.value);
    enum ps_bootflag_status outcome = bs;
    if (bs == PS_BF_OK) outcome = bootflag_write(r.value);
    xpc_dictionary_set_bool(reply, "ok", outcome == PS_BF_OK);
    xpc_dictionary_set_int64(reply, "bfstatus", outcome);
    int byte = -1;
    bootflag_read(&byte);   // the byte after the write (or the current one when it did not go in)
    xpc_dictionary_set_int64(reply, "bootflag", byte);
    if (outcome != PS_BF_OK) xpc_dictionary_set_string(reply, "error", ps_bootflag_status_text(outcome));
    say("bootflag request %d from uid %u: %s", r.value, (unsigned)euid,
        outcome == PS_BF_OK ? "written" : ps_bootflag_status_text(outcome));
    xpc_connection_send_message(peer, reply);
    return;
  }
  if (st == PS_REQ_OK && (r.op == PS_OP_GET || r.op == PS_OP_BF_GET) && !gHaveSettings) apply("get");
  xpc_dictionary_set_bool(reply, "ok", st == PS_REQ_OK);
  if (st != PS_REQ_OK) xpc_dictionary_set_string(reply, "error", ps_status_text(st));
  else fill_state(reply);
  xpc_connection_send_message(peer, reply);
}

static void serve_xpc(void)
{
  xpc_connection_t listener = xpc_connection_create_mach_service(gService, gQ, XPC_CONNECTION_MACH_SERVICE_LISTENER);
  xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
    if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) return;
    xpc_connection_set_target_queue((xpc_connection_t)peer, gQ);
    xpc_connection_set_event_handler((xpc_connection_t)peer, ^(xpc_object_t msg) { handle((xpc_connection_t)peer, msg); });
    xpc_connection_resume((xpc_connection_t)peer);
  });
  xpc_connection_resume(listener);
}

// -------------------------------------------------------------------------------------------------------------- command line
static void print_settings(const struct ps_settings *s)
{
  for (int k = 0; k < PS_NKEYS; ++k) printf("%s=%s\n", ps_key_names[k], ps_value_name(k, s->v[k]));
}

static int cmd_check(void)
{
  enum ps_plist_state state;
  int bad;
  const struct ps_settings s = load_settings(&state, &bad);
  printf("plist=%s\n", state == PS_PLIST_ABSENT ? "absent (defaults)" : state == PS_PLIST_OK ? "present" : "unreadable (defaults)");
  printf("plist_invalid_values=%d\n", bad);
  print_settings(&s);
  int mismatch = 0, absent = 0;
  for (int k = 0; k < PS_NPOLICY; ++k) {
    int cur = -1;
    const int err = sysctl_get(ps_sysctl_names[k], &cur);
    const int want = ps_sysctl_value(&s, k);
    if (err) printf("sysctl.%s=absent (errno %d) wants %d\n", ps_sysctl_names[k], err, want), ++absent;
    else printf("sysctl.%s=%d wants %d%s\n", ps_sysctl_names[k], cur, want, cur == want ? "" : " MISMATCH"), mismatch += cur != want;
  }
  {
    // PianoBacklight's automatic mode: a mismatch only where the driver has automatic mode (without it "off" cannot apply: UNAVAILABLE)
    const int requested = backlight_requested();
    const int want = s.v[PS_AUTO_BRIGHTNESS] == PS_AUTO_ON;
    const enum ps_backlight_action a = ps_backlight_decide(s.v[PS_AUTO_BRIGHTNESS], requested);
    if (requested < 0) printf("backlight.%s=absent wants %d%s\n", PS_BACKLIGHT_REQUESTED, want, a == PS_BL_UNAVAILABLE ? " UNAVAILABLE" : "");
    else printf("backlight.%s=%d wants %d%s\n", PS_BACKLIGHT_REQUESTED, requested, want, a == PS_BL_WRITE ? " MISMATCH" : "");
    mismatch += a == PS_BL_WRITE;
  }
  {
    // PianoPower's charge limit: the published PianoCharge state against the choice (absent matches "off": the kext's boot default
    // is the limit off, so a boot without PianoPower never makes --check inconsistent)
    struct ps_charge_state cs = {-1, -1, -1, -1};
    const int ce = charge_state_read(&cs);
    const enum ps_charge_action a = ps_charge_decide(s.v[PS_CHARGE_LIMIT], &cs);
    const char *want = ps_value_name(PS_CHARGE_LIMIT, s.v[PS_CHARGE_LIMIT]);
    if (ce) printf("chargelimit.%s=absent wants %s%s\n", PS_CHARGE_DICT, want, a == PS_CHG_UNAVAILABLE ? " UNAVAILABLE" : "");
    else
      printf("chargelimit.%s=enabled=%d stop=%d resume=%d rev=%d wants %s%s\n", PS_CHARGE_DICT, cs.enabled, cs.stop, cs.resume, cs.revision,
             want, a == PS_CHG_NONE ? "" : " MISMATCH");
    mismatch += a != PS_CHG_NONE;
  }
  int served = -1;
  uint32_t requests = 0;
  const int e1 = sysctl_get(PS_SYSCTL_SERVED, &served);
  if (!gRequestsFile) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoPolicy"));
    if (svc) {
      gPolicyService = svc;
      requests_read(&requests);
    }
    printf("pianopolicy_service=%s\n", svc ? "present" : "absent");
  } else {
    requests_read(&requests);
  }
  printf("display_sleep_requests=%u\ndisplay_sleep_served=%d\n", requests, e1 ? -1 : served);
  {
    // the OS switch's boot flag: the raw byte, what starts next, and whether the kext allows writes on this boot
    int byte = -1, once = -1, def = PS_BF_T_MACOS;
    const int be = bootflag_read(&byte);
    const int ours = !be && ps_bootflag_decode(byte, &once, &def) == 0;
    printf("bootflag=%d%s\n", be ? -1 : byte, ours ? "" : be ? " (absent)" : " (foreign)");
    if (ours)
      printf("bootflag_next=%s\nbootflag_default=%s\n",
             once < 0 ? "none" : once == PS_BF_T_ANDROID ? "HyperOS" : once == PS_BF_T_MACOS ? "macOS" : "Ubuntu",
             def == PS_BF_T_ANDROID ? "HyperOS" : def == PS_BF_T_UBUNTU ? "Ubuntu" : "macOS");
    char arg[64];
    if (!sysctl_text("kern.bootargs", arg, sizeof arg) && strstr(arg, "piano-bootflag-write=1"))
      printf("bootflag_write=allowed\n");
  }
  char status[1536];
  if (!sysctl_text(PS_SYSCTL_STATUS, status, sizeof status)) {
    const char *c = strstr(status, "choices:");
    printf("policy_status=%s", c ? c : status);
    if (!c || c[strlen(c) - 1] != '\n') printf("\n");
  }
  printf("screen_lock_wanted=%s\n", ps_lock_wanted(&s) ? "yes" : "no");   // information only: not part of the exit status
  {
    const int uid = console_uid();
    printf("console_uid=%d\n", uid);
    if (ps_lock_wanted(&s) && uid > 0)
      printf("screen_lock.%s=%d\nscreen_lock.%s=%d\n", PS_LOCK_ASK_KEY, lock_read(uid, PS_LOCK_ASK_KEY), PS_LOCK_DELAY_KEY, lock_read(uid, PS_LOCK_DELAY_KEY));
  }
  printf("consistent=%s\n", !absent && !mismatch ? "yes" : "no");
  return absent || mismatch ? 1 : 0;
}

static int cmd_set(const char *key, const char *value)
{
  if (geteuid() != 0
#ifdef PIANO_PS_HOST_TEST
      && !gSysctlDir
#endif
  ) {
    fprintf(stderr, "--set needs root\n");
    return 77;
  }
  struct ps_request r;
  const enum ps_request_status st = ps_request_parse("set", key, value, &r);
  if (st != PS_REQ_OK) {
    fprintf(stderr, "%s\n", ps_status_text(st));
    return 64;
  }
  enum ps_plist_state state;
  int bad;
  struct ps_settings s = load_settings(&state, &bad);
  s.v[r.key] = r.value;
  const int err = ps_plist_write(gPlist, &s);
  if (err) {
    fprintf(stderr, "the plist could not be written: %s\n", strerror(-err));
    return 74;
  }
  apply("--set");
  notify_post(PS_NOTIFY_CHANGED);   // the daemon watches the new plist and applies it (idempotent)
  print_settings(&s);
  return gKernelOk ? 0 : 1;
}

int main(int argc, char **argv)
{
#ifdef PIANO_PS_HOST_TEST
  host_config();
#endif
  if (argc >= 2 && (!strcmp(argv[1], "--check") || !strcmp(argv[1], "--get") || !strcmp(argv[1], "--set"))) {
    gCli = 1;
    if (!strcmp(argv[1], "--check")) return cmd_check();
    if (!strcmp(argv[1], "--get")) {
      enum ps_plist_state state;
      int bad;
      const struct ps_settings s = load_settings(&state, &bad);
      print_settings(&s);
      return 0;
    }
    if (argc != 4) {
      fprintf(stderr, "usage: piano-power-settings --set KEY VALUE (KEY: LidCloseOnBattery, LidCloseOnPower, PowerKeyShortPress; VALUE: sleep, "
                      "displayOff | KEY: AutomaticBrightness or ChargeLimit; VALUE: on, off)\n");
      return 64;
    }
    return cmd_set(argv[2], argv[3]);
  }
  if (argc != 2 || strcmp(argv[1], "--run")) {
    fprintf(stderr, "usage: piano-power-settings --run | --check | --get | --set KEY VALUE\n");
    return 2;
  }
  openlog("piano-power-settings", LOG_PID, LOG_DAEMON);
  signal(SIGTERM, SIG_IGN);
  dispatch_source_t term = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, dispatch_get_main_queue());
  dispatch_source_set_event_handler(term, ^{
    say("stopped");
    exit(0);
  });
  dispatch_resume(term);
  gQ = dispatch_queue_create("com.unixnu.piano-power-settings", DISPATCH_QUEUE_SERIAL);
  dispatch_async(gQ, ^{
    say("start: plist %s, service %s", gPlist, gService);
    apply("start");
    watch_plist();
    arm_retry();
    start_requests();
    serve_xpc();
    int token;
    const uint32_t nst = notify_register_dispatch(PS_NOTIFY_CHANGED, &token, gQ, ^(int t) {
      (void)t;
      say("change notification");
      apply("change notification");
      watch_plist();
    });
    if (nst != NOTIFY_STATUS_OK) say("notify_register_dispatch failed (%u)", nst);
  });
  dispatch_main();
}
