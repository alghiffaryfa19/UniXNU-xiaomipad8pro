// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// piano-power-settings' portable part: the three policy settings (cover close on battery, cover close on power, power key short
// press), automatic brightness, and the charge limit, their plist keys and values, the sysctls PianoPolicy takes the first three
// through, the rule for PianoBacklight's automatic mode, PianoPower's charge-limit transaction, and the request rules of the daemon's
// Mach service. Pure C11
// without CoreFoundation, XPC or IOKit, so tests/power_settings_model_host.c checks every rule on the host; the daemon
// (piano-power-settings.c) and the settings pane (pane/) include it.
//
// docs/policy.md section 13. The kernel's defaults (PianoPolicy: sleep on battery, lock-only on power, the key sleeps) are today's
// behaviour; the DEFAULTS here are the daily choices of the owner (2026-11-29): battery sleep, power display off, key display off.
#ifndef PIANO_POWER_SETTINGS_MODEL_H
#define PIANO_POWER_SETTINGS_MODEL_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/types.h>

#define PS_PLIST_PATH "/Library/Preferences/com.unixnu.piano.plist"
#define PS_SERVICE "com.unixnu.piano.power-settings"
#define PS_NOTIFY_CHANGED "com.unixnu.piano.power-settings.changed"
#define PS_ADMIN_GID 80   // the admin group

// The first PS_NPOLICY keys are PianoPolicy's (a sysctl each, values sleep | displayOff); PS_AUTO_BRIGHTNESS is PianoBacklight's
// automatic mode (values on | off, applied to its piano-backlight-auto property, see ps_backlight_decide); PS_CHARGE_LIMIT is
// PianoPower's charge limit (values on | off, applied through its 6-key setProperties transaction, see ps_charge_decide).
enum ps_key { PS_LID_BATTERY, PS_LID_POWER, PS_POWER_KEY, PS_AUTO_BRIGHTNESS, PS_CHARGE_LIMIT, PS_NKEYS };
#define PS_NPOLICY 3
enum ps_value { PS_SLEEP = 0, PS_DISPLAY_OFF = 1, PS_NVALUES };
enum ps_auto_value { PS_AUTO_ON = 0, PS_AUTO_OFF = 1 };   // the two values of PS_AUTO_BRIGHTNESS
enum ps_charge_value { PS_CHG_ON = 0, PS_CHG_OFF = 1 };   // the two values of PS_CHARGE_LIMIT

struct ps_settings {
  int v[PS_NKEYS];   // PS_SLEEP or PS_DISPLAY_OFF; PS_AUTO_ON or PS_AUTO_OFF; PS_CHG_ON or PS_CHG_OFF
};

static const char *const ps_key_names[PS_NKEYS] = {"LidCloseOnBattery", "LidCloseOnPower", "PowerKeyShortPress", "AutomaticBrightness",
                                                   "ChargeLimit"};
static const char *const ps_value_names[PS_NVALUES] = {"sleep", "displayOff"};
static const char *const ps_auto_names[2] = {"on", "off"};
static const char *const ps_charge_names[2] = {"on", "off"};   // PS_CHARGE_LIMIT: the same words as the brightness
// The sysctl behind each policy key, and what a value writes there (PianoPolicy.cpp): the battery and power sysctls say "sleeps" (1),
// the key's says "display off" (1).
static const char *const ps_sysctl_names[PS_NPOLICY] = {"machdep.piano_policy_lid_sleep_batt", "machdep.piano_policy_lid_sleep_ac",
                                                        "machdep.piano_policy_powerkey_action"};
// PianoBacklight (backlight.md): automatic mode as a property (administrator), and whether the user's choice asks for it.
#define PS_BACKLIGHT_CLASS "AppleARMBacklight"  // the service class since the A5 rename (12-01)
#define PS_BACKLIGHT_AUTO "piano-backlight-auto"
#define PS_BACKLIGHT_REQUESTED "piano-backlight-auto-requested"
#define PS_SYSCTL_SERVED "machdep.piano_policy_display_sleep_served"
#define PS_SYSCTL_STATUS "machdep.piano_policy"
#define PS_PROPERTY_REQUESTS "piano-policy-display-sleep-requests"

static inline struct ps_settings ps_defaults(void)
{
  // ChargeLimit defaults off: a missing key (every install before it existed) charges to 100 %, exactly the behaviour before.
  struct ps_settings s = {{PS_SLEEP, PS_DISPLAY_OFF, PS_DISPLAY_OFF, PS_AUTO_ON, PS_CHG_OFF}};
  return s;
}

static inline int ps_key_index(const char *name)
{
  if (!name) return -1;
  for (int i = 0; i < PS_NKEYS; ++i)
    if (!strcmp(name, ps_key_names[i])) return i;
  return -1;
}
static inline int ps_value_parse(const char *name)
{
  if (!name) return -1;
  for (int i = 0; i < PS_NVALUES; ++i)
    if (!strcmp(name, ps_value_names[i])) return i;
  return -1;
}
// A value of KEY by name (sleep | displayOff for the policy keys, on | off for AutomaticBrightness and ChargeLimit), or -1.
static inline int ps_value_parse_for(int key, const char *name)
{
  if (key < 0 || key >= PS_NKEYS || !name) return -1;
  if (key < PS_NPOLICY) return ps_value_parse(name);
  const char *const *names = key == PS_CHARGE_LIMIT ? ps_charge_names : ps_auto_names;
  for (int i = 0; i < 2; ++i)
    if (!strcmp(name, names[i])) return i;
  return -1;
}
// The name of VALUE of KEY ("?" when out of range).
static inline const char *ps_value_name(int key, int value)
{
  if (key < 0 || key >= PS_NKEYS || value < 0 || value > 1) return "?";
  const char *const *names = key < PS_NPOLICY ? ps_value_names : key == PS_CHARGE_LIMIT ? ps_charge_names : ps_auto_names;
  return names[value];
}

static inline int ps_sysctl_value(const struct ps_settings *s, int key)
{
  return key == PS_POWER_KEY ? s->v[key] == PS_DISPLAY_OFF : s->v[key] == PS_SLEEP;
}

// AutomaticBrightness against PianoBacklight's published piano-backlight-auto-requested (REQUESTED 1/0; -1: no PianoBacklight, or one
// without automatic mode, i.e. not piano-backlight=2 piano-backlight-auto=1). The daemon writes piano-backlight-auto only on
// PS_BL_WRITE, so "on" with automatic mode requested (every boot's default) writes nothing; the driver keeps a manual choice for the
// boot only, so the daemon brings "off" back after every boot. PS_BL_UNAVAILABLE asks for a retry only while the choice is "off"
// (the driver's own default is automatic mode).
enum ps_backlight_action { PS_BL_NONE, PS_BL_WRITE, PS_BL_UNAVAILABLE };
static inline enum ps_backlight_action ps_backlight_decide(int value, int requested)
{
  if (requested < 0) return value == PS_AUTO_OFF ? PS_BL_UNAVAILABLE : PS_BL_NONE;
  return (requested != 0) == (value == PS_AUTO_ON) ? PS_BL_NONE : PS_BL_WRITE;
}

// The screen lock behind "the power key turns the display off": the macOS user setting "require password immediately after sleep or
// screen saver begins" is com.apple.screensaver askForPassword = 1 with askForPasswordDelay = 0 (seconds), in the console user's
// preferences. The daemon turns it on while PowerKeyShortPress is displayOff and does not touch it otherwise.
#define PS_LOCK_DOMAIN "com.apple.screensaver"
#define PS_LOCK_ASK_KEY "askForPassword"
#define PS_LOCK_DELAY_KEY "askForPasswordDelay"
static inline int ps_lock_wanted(const struct ps_settings *s) { return s->v[PS_POWER_KEY] == PS_DISPLAY_OFF; }
// What is still to write, from the two values read (-1 = not set or unreadable): bit 0 askForPassword, bit 1 askForPasswordDelay.
#define PS_LOCK_ASK 1u
#define PS_LOCK_DELAY 2u
static inline unsigned ps_lock_missing(int ask, int delay) { return (ask != 1 ? PS_LOCK_ASK : 0u) | (delay != 0 ? PS_LOCK_DELAY : 0u); }
// A value `defaults read` printed ("1\n", "0\n", "300.0"): the integer part, or -1.
static inline int ps_lock_parse(const char *text)
{
  if (!text) return -1;
  while (*text == ' ' || *text == '\t' || *text == '\n') ++text;
  if (*text < '0' || *text > '9') return -1;
  long v = 0;
  while (*text >= '0' && *text <= '9') {
    v = v * 10 + (*text++ - '0');
    if (v > 1000000) v = 1000000;
  }
  if (*text && *text != '\n' && *text != '.' && *text != ' ') return -1;
  return (int)v;
}

// Whether a request may be served: root, or a member of admin.
static inline int ps_peer_allowed(uid_t euid, int is_admin) { return euid == 0 || is_admin; }

// ----------------------------------------------------------------------------------------------------------------- the charge limit
// ChargeLimit (analysis 20261201-charge-limit): macOS 27.3's Battery Charge Limit, the policy; the mechanism is PianoPower's own
// (ChargePolicy.c's hold writes 0x2003 = 0 while the input limit and the contract stay in force - the adapter powers the system,
// the battery rests). on = the 80 % hold with bypass (stop 80, resume 75); off = charge to 100 %, every install's behaviour today.
// The daemon issues PianoPower's ONE versioned 6-key setProperties transaction (PianoPower.cpp: ChargeLimitEnabled, ChargeLimitStop,
// ChargeLimitResume, ChargeMode, ChargeTestInhibitSeconds, ChargeConfigRevision; the kext validates, applies on its worker and bumps
// the revision itself, so the transaction carries the revision read just before). ChargeMode 0 (the 5 V contract) and an inhibit of
// 0 seconds: the limit changes nothing else.
#define PS_CHARGE_CLASS "PianoPower"
#define PS_CHARGE_DICT "PianoCharge"          // the PianoPower registry dictionary that publishes the state
#define PS_CHARGE_STOP 80u
#define PS_CHARGE_RESUME 75u
#define PS_CHARGE_MODE 0u
#define PS_CHARGE_INHIBIT 0u

// What PianoPower holds now (its PianoCharge dictionary's HealthEnabled, HealthStop, HealthResume, ConfigRevision; -1 = unknown:
// no PianoPower, or a dictionary without the numbers).
struct ps_charge_state { int enabled, stop, resume, revision; };

// What is still to do for the ChargeLimit choice against the published state. off matches enabled == 0 whatever the thresholds are
// (the kext keeps 80/75 with the limit off, and a boot default must not cost a transaction); on matches the exact hold.
enum ps_charge_action { PS_CHG_NONE, PS_CHG_TX_ON, PS_CHG_TX_OFF, PS_CHG_UNAVAILABLE };
static inline enum ps_charge_action ps_charge_decide(int value, const struct ps_charge_state *cur)
{
  if (cur->enabled < 0) return value == PS_CHG_OFF ? PS_CHG_NONE : PS_CHG_UNAVAILABLE;
  if (value == PS_CHG_OFF) return cur->enabled != 0 ? PS_CHG_TX_OFF : PS_CHG_NONE;
  return cur->enabled == 1 && cur->stop == (int)PS_CHARGE_STOP && cur->resume == (int)PS_CHARGE_RESUME ? PS_CHG_NONE : PS_CHG_TX_ON;
}

// The transaction's six values: the choice, the hold, and the revision read before it (the kext expects the current one and
// increments on apply; a caller with an unknown revision waits for the next read).
struct ps_charge_tx { uint32_t enabled, stop, resume, mode, inhibit, revision; };
static inline int ps_charge_tx_build(int on, unsigned revision, struct ps_charge_tx *t)
{
  if (revision > 0xfffffffeu) return -1;
  t->enabled = on ? 1u : 0u;
  t->stop = PS_CHARGE_STOP;
  t->resume = PS_CHARGE_RESUME;
  t->mode = PS_CHARGE_MODE;
  t->inhibit = PS_CHARGE_INHIBIT;
  t->revision = revision;
  return 0;
}

// ---------------------------------------------------------------------------------- the OS switch's boot flag (T-16 / impl-os-switch)
// firmware/selector/bootflag.h (a READ-ONLY spec) stores one PMIC SDAM byte that picks the next or the default OS among macOS, Android
// (HyperOS on this tablet) and Ubuntu. The daemon (piano-power-settings.c) writes it as root through the machine-only sysctl
// machdep.piano_bootflag, which the PianoDwc3 kext owns and which refuses every write unless the boot argument piano-bootflag-write=1
// is set; the byte itself is root-only to READ as well (kauth_cred_issuser), so the pane and the menu read it through the daemon.
// The writer's requests (bootflag.h enum piano_bootflag_req): 1..8 are valid; 9/10 are once-/default-Windows, reserved for the coming
// Windows tile and refused here until that consumer lands. Everything else is refused.
enum ps_bootflag_req {
  PS_BF_REQ_ONCE_ANDROID = 1, PS_BF_REQ_ONCE_MACOS = 2, PS_BF_REQ_ONCE_CLEAR = 3,
  PS_BF_REQ_DEFAULT_ANDROID = 4, PS_BF_REQ_DEFAULT_MACOS = 5, PS_BF_REQ_RESET = 6,
  PS_BF_REQ_ONCE_UBUNTU = 7, PS_BF_REQ_DEFAULT_UBUNTU = 8,
  PS_BF_REQ_ONCE_WINDOWS = 9, PS_BF_REQ_DEFAULT_WINDOWS = 10
};
#define PS_BF_REQ_LAST PS_BF_REQ_DEFAULT_WINDOWS
#define PS_BF_SYSCTL "machdep.piano_bootflag"

// What the daemon reports for a boot-flag request (its errno and the kext's refusal mapped to one of these; the UI localizes).
enum ps_bootflag_status {
  PS_BF_OK,              // the request reached the flag (or the read succeeded)
  PS_BF_RESERVED,        // 9 or 10: the Windows one-shot/default is reserved, not applied
  PS_BF_BAD_REQUEST,     // not a number, or outside 1..10
  PS_BF_WRITE_REFUSED,   // EPERM: the boot argument piano-bootflag-write=1 is not set
  PS_BF_FOREIGN,         // the byte is owned by another writer, not ours to write
  PS_BF_WRITE_FAILED,    // the SDAM write (or its read-back) failed
  PS_BF_READ_FAILED      // machdep.piano_bootflag is not there (PianoDwc3 absent or older)
};

// A boot-flag request number parsed from the request string (the daemon's "bootflag-set" value), or -1 (absent or not a number).
static inline int ps_bootflag_parse(const char *text)
{
  if (!text) return -1;
  while (*text == ' ' || *text == '\t') ++text;
  if (*text < '0' || *text > '9') return -1;
  long v = 0;
  while (*text >= '0' && *text <= '9') {
    v = v * 10 + (*text++ - '0');
    if (v > 1000000) v = 1000000;
  }
  while (*text == ' ' || *text == '\t' || *text == '\n') ++text;
  if (*text) return -1;
  return (int)v;
}

// The whitelist of a parsed request: 1..8 valid, 9/10 reserved, anything else refused. Pure (no sysctl): tests check every request.
static inline enum ps_bootflag_status ps_bootflag_request_check(int req)
{
  if (req >= PS_BF_REQ_ONCE_ANDROID && req <= PS_BF_REQ_DEFAULT_UBUNTU) return PS_BF_OK;
  if (req == PS_BF_REQ_ONCE_WINDOWS || req == PS_BF_REQ_DEFAULT_WINDOWS) return PS_BF_RESERVED;
  return PS_BF_BAD_REQUEST;
}

static inline const char *ps_bootflag_status_text(enum ps_bootflag_status s)
{
  switch (s) {
    case PS_BF_OK: return "";
    case PS_BF_RESERVED: return "reserved for the Windows tile (once-/default-Windows), not offered yet";
    case PS_BF_BAD_REQUEST: return "unknown boot-flag request (a number 1..8)";
    case PS_BF_WRITE_REFUSED: return "the boot-flag write is refused: the boot argument piano-bootflag-write=1 is not set";
    case PS_BF_FOREIGN: return "another writer owns the boot flag byte; it is not ours to change";
    case PS_BF_WRITE_FAILED: return "the boot-flag write failed";
    case PS_BF_READ_FAILED: return "the boot flag could not be read (PianoDwc3 absent or older)";
  }
  return "?";
}

// What starts next, decoded from the raw byte (machdep.piano_bootflag). Mirrors bootflag.h's v2 encode/decode (the v1 0xA0 family is
// still honoured as input): ONCE is the pending one-shot (-1 none), DEF the persistent default. 0 when the byte is ours (the 0x00
// baseline or a v1/v2 value), -1 when another writer owns it (the selector would boot macOS).
enum ps_bootflag_target { PS_BF_T_MACOS, PS_BF_T_ANDROID, PS_BF_T_UBUNTU };
static inline int ps_bootflag_target_of(unsigned once_f)
{
  return once_f == 1 ? PS_BF_T_ANDROID : once_f == 2 ? PS_BF_T_MACOS : once_f == 3 ? PS_BF_T_UBUNTU : -1;
}
static inline int ps_bootflag_decode(int byte, int *once, int *def)
{
  const unsigned v = (unsigned)byte;
  if ((v & 0xF0) == 0xE0) {   // v2 family: bits 1:0 ONCE, bits 3:2 DEFAULT (0 default macOS, 3 Windows reserved)
    const unsigned of = v & 0x3, df = (v >> 2) & 0x3;
    *once = ps_bootflag_target_of(of);
    *def = df == 1 ? PS_BF_T_ANDROID : df == 2 ? PS_BF_T_UBUNTU : PS_BF_T_MACOS;
    return 0;
  }
  if ((v & 0xF8) == 0xA0 && (v & 0x3) != 0x3) {   // v1 family, ours (0xA3 / 0xA7 have both ONCE bits and stay foreign)
    *once = (v & 1) ? PS_BF_T_ANDROID : (v & 2) ? PS_BF_T_MACOS : -1;
    *def = (v & 4) ? PS_BF_T_ANDROID : PS_BF_T_MACOS;
    return 0;
  }
  if (v == 0) {   // the baseline: nothing pending, default macOS
    *once = -1;
    *def = PS_BF_T_MACOS;
    return 0;
  }
  return -1;   // foreign
}

enum ps_request_status { PS_REQ_OK, PS_REQ_BAD_OP, PS_REQ_BAD_KEY, PS_REQ_BAD_VALUE, PS_REQ_DENIED };
enum ps_op { PS_OP_NONE, PS_OP_GET, PS_OP_SET, PS_OP_BF_GET, PS_OP_BF_SET };

// A request as the Mach service decodes it: OP "get" / "set" / "bootflag" / "bootflag-set", KEY and VALUE strings (null when absent or
// not a string). For "bootflag-set" VALUE is the boot-flag request number (a number); VALUE is unused by the read.
struct ps_request {
  enum ps_op op;
  int key, value;
};
static inline enum ps_request_status ps_request_parse(const char *op, const char *key, const char *value, struct ps_request *out)
{
  out->op = PS_OP_NONE;
  out->key = out->value = -1;
  if (!op) return PS_REQ_BAD_OP;
  if (!strcmp(op, "get")) {
    out->op = PS_OP_GET;
    return PS_REQ_OK;
  }
  if (!strcmp(op, "bootflag")) {   // read the raw byte (root-only; the daemon is root)
    out->op = PS_OP_BF_GET;
    return PS_REQ_OK;
  }
  if (!strcmp(op, "bootflag-set")) {   // write a request; the whitelist is checked against ps_bootflag_request_check by the daemon
    out->op = PS_OP_BF_SET;
    out->value = ps_bootflag_parse(value);
    return out->value < 0 ? PS_REQ_BAD_VALUE : PS_REQ_OK;
  }
  if (strcmp(op, "set")) return PS_REQ_BAD_OP;
  out->op = PS_OP_SET;
  out->key = ps_key_index(key);
  if (out->key < 0) return PS_REQ_BAD_KEY;
  out->value = ps_value_parse_for(out->key, value);
  return out->value < 0 ? PS_REQ_BAD_VALUE : PS_REQ_OK;
}
static inline const char *ps_status_text(enum ps_request_status s)
{
  switch (s) {
    case PS_REQ_OK: return "";
    case PS_REQ_BAD_OP: return "unknown operation (get or set)";
    case PS_REQ_BAD_KEY: return "unknown setting";
    case PS_REQ_BAD_VALUE: return "unknown value (sleep or displayOff; on or off for AutomaticBrightness and ChargeLimit)";
    case PS_REQ_DENIED: return "not allowed (administrator or root only)";
  }
  return "?";
}

// What the settings do, in words (the status line of the pane and of --check).
static inline const char *ps_describe(int key, int value)
{
  switch (key) {
    case PS_LID_BATTERY: return value == PS_SLEEP ? "closing the cover on battery sleeps the tablet" : "closing the cover on battery turns the display off and locks";
    case PS_LID_POWER: return value == PS_SLEEP ? "closing the cover on the charger sleeps the tablet (charging pauses)" : "closing the cover on the charger turns the display off and locks (charging goes on)";
    case PS_POWER_KEY: return value == PS_SLEEP ? "a short press of the power button sleeps the tablet" : "a short press of the power button turns the display off and locks";
    case PS_AUTO_BRIGHTNESS: return value == PS_AUTO_ON ? "the light sensor adjusts the brightness (the keys and the slider trim it)" : "the brightness stays where the keys and the slider put it";
    case PS_CHARGE_LIMIT: return value == PS_CHG_ON ? "charging stops at 80 % and the adapter powers the system directly (charging resumes at 75 %)" : "the battery charges to 100 % (the default)";
  }
  return "";
}

// Reads PianoPolicy's "piano-policy-display-sleep-requests" counter into a decision: a request is new when the count rose past the last
// one handled. A smaller count (the service restarted) resets the baseline without serving.
enum ps_serve { PS_SERVE_NONE, PS_SERVE_NEW, PS_SERVE_RESET };
static inline enum ps_serve ps_requests_decide(uint32_t seen, uint32_t handled)
{
  if (seen == handled) return PS_SERVE_NONE;
  return (int32_t)(seen - handled) > 0 ? PS_SERVE_NEW : PS_SERVE_RESET;
}

#endif
