// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// piano-power-settings' portable part: the three policy settings (cover close on battery, cover close on power, power key short
// press) and automatic brightness, their plist keys and values, the sysctls PianoPolicy takes the first three through, the rule for
// PianoBacklight's automatic mode, and the request rules of the daemon's Mach service. Pure C11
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
// automatic mode (values on | off, applied to its piano-backlight-auto property, see ps_backlight_decide).
enum ps_key { PS_LID_BATTERY, PS_LID_POWER, PS_POWER_KEY, PS_AUTO_BRIGHTNESS, PS_NKEYS };
#define PS_NPOLICY 3
enum ps_value { PS_SLEEP = 0, PS_DISPLAY_OFF = 1, PS_NVALUES };
enum ps_auto_value { PS_AUTO_ON = 0, PS_AUTO_OFF = 1 };   // the two values of PS_AUTO_BRIGHTNESS

struct ps_settings {
  int v[PS_NKEYS];   // PS_SLEEP or PS_DISPLAY_OFF; PS_AUTO_ON or PS_AUTO_OFF for PS_AUTO_BRIGHTNESS
};

static const char *const ps_key_names[PS_NKEYS] = {"LidCloseOnBattery", "LidCloseOnPower", "PowerKeyShortPress", "AutomaticBrightness"};
static const char *const ps_value_names[PS_NVALUES] = {"sleep", "displayOff"};
static const char *const ps_auto_names[2] = {"on", "off"};
// The sysctl behind each policy key, and what a value writes there (PianoPolicy.cpp): the battery and power sysctls say "sleeps" (1),
// the key's says "display off" (1).
static const char *const ps_sysctl_names[PS_NPOLICY] = {"machdep.piano_policy_lid_sleep_batt", "machdep.piano_policy_lid_sleep_ac",
                                                        "machdep.piano_policy_powerkey_action"};
// PianoBacklight (backlight.md): automatic mode as a property (administrator), and whether the user's choice asks for it.
#define PS_BACKLIGHT_CLASS "PianoBacklight"
#define PS_BACKLIGHT_AUTO "piano-backlight-auto"
#define PS_BACKLIGHT_REQUESTED "piano-backlight-auto-requested"
#define PS_SYSCTL_SERVED "machdep.piano_policy_display_sleep_served"
#define PS_SYSCTL_STATUS "machdep.piano_policy"
#define PS_PROPERTY_REQUESTS "piano-policy-display-sleep-requests"

static inline struct ps_settings ps_defaults(void)
{
  struct ps_settings s = {{PS_SLEEP, PS_DISPLAY_OFF, PS_DISPLAY_OFF, PS_AUTO_ON}};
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
// A value of KEY by name (sleep | displayOff for the policy keys, on | off for AutomaticBrightness), or -1.
static inline int ps_value_parse_for(int key, const char *name)
{
  if (key < 0 || key >= PS_NKEYS || !name) return -1;
  if (key < PS_NPOLICY) return ps_value_parse(name);
  for (int i = 0; i < 2; ++i)
    if (!strcmp(name, ps_auto_names[i])) return i;
  return -1;
}
// The name of VALUE of KEY ("?" when out of range).
static inline const char *ps_value_name(int key, int value)
{
  if (key < 0 || key >= PS_NKEYS || value < 0 || value > 1) return "?";
  return key < PS_NPOLICY ? ps_value_names[value] : ps_auto_names[value];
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

enum ps_request_status { PS_REQ_OK, PS_REQ_BAD_OP, PS_REQ_BAD_KEY, PS_REQ_BAD_VALUE, PS_REQ_DENIED };
enum ps_op { PS_OP_NONE, PS_OP_GET, PS_OP_SET };

// A request as the Mach service decodes it: OP "get" / "set", KEY and VALUE strings (null when absent or not a string).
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
    case PS_REQ_BAD_VALUE: return "unknown value (sleep or displayOff; on or off for AutomaticBrightness)";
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
