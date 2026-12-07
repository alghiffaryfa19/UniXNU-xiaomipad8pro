// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Host test of PowerSettingsModel.h and PowerSettingsPlist.h: keys and values, the sysctl each choice writes, the request rules (parse,
// peer allowed), the counter decision (with wraparound), the plist read (absent, bad, partial, invalid values) and write (atomic, other keys
// kept, mode 0644, no temporary left behind).
#include "../PowerSettingsModel.h"
#include "../PowerSettingsPlist.h"
#include <assert.h>
#include <dirent.h>

static int failures, checks;
#define CHECK(c) do { ++checks; if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static void write_file(const char *path, const char *text)
{
  FILE *f = fopen(path, "w");
  assert(f);
  fputs(text, f);
  fclose(f);
}

static int entries(const char *dir)
{
  int n = 0;
  DIR *d = opendir(dir);
  struct dirent *e;
  while ((e = readdir(d)))
    if (e->d_name[0] != '.') ++n;
  closedir(d);
  return n;
}

int main(void)
{
  // keys, values, defaults
  CHECK(PS_NKEYS == 5 && PS_NPOLICY == 3 && PS_NVALUES == 2 && PS_AUTO_BRIGHTNESS == PS_NPOLICY && PS_CHARGE_LIMIT == PS_NPOLICY + 1);
  CHECK(!strcmp(ps_key_names[PS_LID_BATTERY], "LidCloseOnBattery") && !strcmp(ps_key_names[PS_LID_POWER], "LidCloseOnPower") &&
        !strcmp(ps_key_names[PS_POWER_KEY], "PowerKeyShortPress") && !strcmp(ps_key_names[PS_AUTO_BRIGHTNESS], "AutomaticBrightness") &&
        !strcmp(ps_key_names[PS_CHARGE_LIMIT], "ChargeLimit"));
  CHECK(ps_key_index("AutomaticBrightness") == PS_AUTO_BRIGHTNESS && ps_key_index("ChargeLimit") == PS_CHARGE_LIMIT &&
        ps_key_index("chargelimit") < 0 && ps_key_index("automaticbrightness") < 0);
  // values per key: sleep | displayOff for the policy keys, on | off for AutomaticBrightness, never the other kind
  for (int k = 0; k < PS_NPOLICY; ++k)
    CHECK(ps_value_parse_for(k, "sleep") == PS_SLEEP && ps_value_parse_for(k, "displayOff") == PS_DISPLAY_OFF && ps_value_parse_for(k, "on") < 0 &&
          ps_value_parse_for(k, "off") < 0 && !strcmp(ps_value_name(k, PS_SLEEP), "sleep") && !strcmp(ps_value_name(k, PS_DISPLAY_OFF), "displayOff"));
  CHECK(ps_value_parse_for(PS_AUTO_BRIGHTNESS, "on") == PS_AUTO_ON && ps_value_parse_for(PS_AUTO_BRIGHTNESS, "off") == PS_AUTO_OFF &&
        ps_value_parse_for(PS_AUTO_BRIGHTNESS, "sleep") < 0 && ps_value_parse_for(PS_AUTO_BRIGHTNESS, "On") < 0 &&
        ps_value_parse_for(PS_AUTO_BRIGHTNESS, "") < 0 && ps_value_parse_for(PS_AUTO_BRIGHTNESS, NULL) < 0);
  CHECK(ps_value_parse_for(-1, "sleep") < 0 && ps_value_parse_for(PS_NKEYS, "on") < 0);
  // ChargeLimit: on | off, the same words as the brightness; sleep/displayOff rejected
  CHECK(ps_value_parse_for(PS_CHARGE_LIMIT, "on") == PS_CHG_ON && ps_value_parse_for(PS_CHARGE_LIMIT, "off") == PS_CHG_OFF &&
        ps_value_parse_for(PS_CHARGE_LIMIT, "sleep") < 0 && ps_value_parse_for(PS_CHARGE_LIMIT, "On") < 0 &&
        ps_value_parse_for(PS_CHARGE_LIMIT, "") < 0 && ps_value_parse_for(PS_CHARGE_LIMIT, NULL) < 0 &&
        !strcmp(ps_value_name(PS_CHARGE_LIMIT, PS_CHG_ON), "on") && !strcmp(ps_value_name(PS_CHARGE_LIMIT, PS_CHG_OFF), "off") &&
        !strcmp(ps_value_name(PS_CHARGE_LIMIT, 2), "?"));
  CHECK(!strcmp(ps_value_name(PS_AUTO_BRIGHTNESS, PS_AUTO_ON), "on") && !strcmp(ps_value_name(PS_AUTO_BRIGHTNESS, PS_AUTO_OFF), "off") &&
        !strcmp(ps_value_name(PS_AUTO_BRIGHTNESS, 2), "?") && !strcmp(ps_value_name(PS_NKEYS, 0), "?") && !strcmp(ps_value_name(0, -1), "?"));
  CHECK(ps_key_index("LidCloseOnBattery") == PS_LID_BATTERY && ps_key_index("PowerKeyShortPress") == PS_POWER_KEY && ps_key_index("lidclosebattery") < 0 &&
        ps_key_index("") < 0 && ps_key_index(NULL) < 0 && ps_key_index("LidCloseOnBatteryX") < 0);
  CHECK(ps_value_parse("sleep") == PS_SLEEP && ps_value_parse("displayOff") == PS_DISPLAY_OFF && ps_value_parse("Sleep") < 0 &&
        ps_value_parse("displayoff") < 0 && ps_value_parse("") < 0 && ps_value_parse(NULL) < 0 && ps_value_parse("sleep ") < 0);
  const struct ps_settings d = ps_defaults();
  CHECK(d.v[PS_LID_BATTERY] == PS_SLEEP && d.v[PS_LID_POWER] == PS_DISPLAY_OFF && d.v[PS_POWER_KEY] == PS_DISPLAY_OFF &&
        d.v[PS_AUTO_BRIGHTNESS] == PS_AUTO_ON && d.v[PS_CHARGE_LIMIT] == PS_CHG_OFF);   // a missing key charges to 100 %
  // PianoBacklight: on with automatic mode requested (every boot) writes nothing; off is written, also after a boot (requested 1 again);
  // without automatic mode only "off" waits (a retry), "on" is the driver's own default anyway
  CHECK(ps_backlight_decide(PS_AUTO_ON, 1) == PS_BL_NONE && ps_backlight_decide(PS_AUTO_OFF, 0) == PS_BL_NONE);
  CHECK(ps_backlight_decide(PS_AUTO_OFF, 1) == PS_BL_WRITE && ps_backlight_decide(PS_AUTO_ON, 0) == PS_BL_WRITE);
  CHECK(ps_backlight_decide(PS_AUTO_ON, -1) == PS_BL_NONE && ps_backlight_decide(PS_AUTO_OFF, -1) == PS_BL_UNAVAILABLE);
  CHECK(!strcmp(PS_BACKLIGHT_AUTO, "piano-backlight-auto") && !strcmp(PS_BACKLIGHT_REQUESTED, "piano-backlight-auto-requested") &&
        !strcmp(PS_BACKLIGHT_CLASS, "AppleARMBacklight"));
  // PianoPower's charge limit: off matches the limit off (whatever the thresholds: no transaction for a boot default), on matches the
  // exact 80/75 hold, an unknown state only "off" can accept; the transaction always carries the full usable configuration
  {
    CHECK(!strcmp(PS_CHARGE_CLASS, "PianoPower") && !strcmp(PS_CHARGE_DICT, "PianoCharge") && PS_CHARGE_STOP == 80 && PS_CHARGE_RESUME == 75 &&
          PS_CHARGE_MODE == 0 && PS_CHARGE_INHIBIT == 0);
    const struct ps_charge_state off = {0, 80, 75, 4}, hold = {1, 80, 75, 5}, other = {1, 90, 85, 6}, lost = {-1, -1, -1, -1};
    CHECK(ps_charge_decide(PS_CHG_OFF, &off) == PS_CHG_NONE && ps_charge_decide(PS_CHG_OFF, &hold) == PS_CHG_TX_OFF);
    CHECK(ps_charge_decide(PS_CHG_OFF, &other) == PS_CHG_TX_OFF && ps_charge_decide(PS_CHG_OFF, &lost) == PS_CHG_NONE);
    CHECK(ps_charge_decide(PS_CHG_ON, &hold) == PS_CHG_NONE && ps_charge_decide(PS_CHG_ON, &off) == PS_CHG_TX_ON &&
          ps_charge_decide(PS_CHG_ON, &other) == PS_CHG_TX_ON && ps_charge_decide(PS_CHG_ON, &lost) == PS_CHG_UNAVAILABLE);
    struct ps_charge_tx t;
    CHECK(ps_charge_tx_build(1, 7, &t) == 0 && t.enabled == 1 && t.stop == 80 && t.resume == 75 && t.mode == 0 && t.inhibit == 0 &&
          t.revision == 7);
    CHECK(ps_charge_tx_build(0, 7, &t) == 0 && t.enabled == 0 && t.stop == 80 && t.resume == 75 && t.revision == 7);
    CHECK(ps_charge_tx_build(1, 0xffffffffu, &t) == -1);   // the revision the kext could not hold
  }
  // the sysctls: battery and power say "sleeps" with 1, the key says "display off" with 1; the defaults 1, 0, 1
  CHECK(ps_sysctl_value(&d, PS_LID_BATTERY) == 1 && ps_sysctl_value(&d, PS_LID_POWER) == 0 && ps_sysctl_value(&d, PS_POWER_KEY) == 1);
  for (int a = 0; a < 2; ++a) for (int b = 0; b < 2; ++b) for (int c = 0; c < 2; ++c) {
    struct ps_settings s = {{a, b, c}};
    CHECK(ps_sysctl_value(&s, PS_LID_BATTERY) == (a == PS_SLEEP) && ps_sysctl_value(&s, PS_LID_POWER) == (b == PS_SLEEP) &&
          ps_sysctl_value(&s, PS_POWER_KEY) == (c == PS_DISPLAY_OFF));
  }
  CHECK(!strcmp(ps_sysctl_names[PS_LID_BATTERY], "machdep.piano_policy_lid_sleep_batt") &&
        !strcmp(ps_sysctl_names[PS_LID_POWER], "machdep.piano_policy_lid_sleep_ac") &&
        !strcmp(ps_sysctl_names[PS_POWER_KEY], "machdep.piano_policy_powerkey_action"));
  // peers: root always, admins, nobody else
  CHECK(ps_peer_allowed(0, 0) && ps_peer_allowed(0, 1) && ps_peer_allowed(501, 1) && !ps_peer_allowed(501, 0) && !ps_peer_allowed(1, 0));
  // requests
  struct ps_request r;
  CHECK(ps_request_parse("get", NULL, NULL, &r) == PS_REQ_OK && r.op == PS_OP_GET);
  CHECK(ps_request_parse("get", "junk", "junk", &r) == PS_REQ_OK && r.op == PS_OP_GET);
  CHECK(ps_request_parse("set", "LidCloseOnPower", "sleep", &r) == PS_REQ_OK && r.op == PS_OP_SET && r.key == PS_LID_POWER && r.value == PS_SLEEP);
  CHECK(ps_request_parse("set", "PowerKeyShortPress", "displayOff", &r) == PS_REQ_OK && r.key == PS_POWER_KEY && r.value == PS_DISPLAY_OFF);
  CHECK(ps_request_parse("set", "Nope", "sleep", &r) == PS_REQ_BAD_KEY && r.op == PS_OP_SET);
  CHECK(ps_request_parse("set", NULL, "sleep", &r) == PS_REQ_BAD_KEY);
  CHECK(ps_request_parse("set", "LidCloseOnPower", "hibernate", &r) == PS_REQ_BAD_VALUE);
  CHECK(ps_request_parse("set", "LidCloseOnPower", NULL, &r) == PS_REQ_BAD_VALUE);
  CHECK(ps_request_parse("set", "AutomaticBrightness", "off", &r) == PS_REQ_OK && r.key == PS_AUTO_BRIGHTNESS && r.value == PS_AUTO_OFF);
  CHECK(ps_request_parse("set", "AutomaticBrightness", "on", &r) == PS_REQ_OK && r.value == PS_AUTO_ON);
  CHECK(ps_request_parse("set", "AutomaticBrightness", "sleep", &r) == PS_REQ_BAD_VALUE);
  CHECK(ps_request_parse("set", "ChargeLimit", "on", &r) == PS_REQ_OK && r.key == PS_CHARGE_LIMIT && r.value == PS_CHG_ON);
  CHECK(ps_request_parse("set", "ChargeLimit", "off", &r) == PS_REQ_OK && r.value == PS_CHG_OFF);
  CHECK(ps_request_parse("set", "ChargeLimit", "displayOff", &r) == PS_REQ_BAD_VALUE);
  CHECK(ps_request_parse("set", "ChargeLimit", NULL, &r) == PS_REQ_BAD_VALUE);
  CHECK(ps_request_parse("set", "LidCloseOnPower", "off", &r) == PS_REQ_BAD_VALUE);
  CHECK(strstr(ps_status_text(PS_REQ_BAD_VALUE), "on or off"));
  CHECK(ps_request_parse("delete", "LidCloseOnPower", "sleep", &r) == PS_REQ_BAD_OP && r.op == PS_OP_NONE);
  CHECK(ps_request_parse(NULL, "LidCloseOnPower", "sleep", &r) == PS_REQ_BAD_OP);
  CHECK(*ps_status_text(PS_REQ_OK) == 0 && *ps_status_text(PS_REQ_DENIED) && *ps_status_text(PS_REQ_BAD_KEY) && *ps_status_text(PS_REQ_BAD_VALUE));
  for (int k = 0; k < PS_NKEYS; ++k) for (int v = 0; v < PS_NVALUES; ++v) CHECK(*ps_describe(k, v));
  // the counter
  CHECK(ps_requests_decide(5, 5) == PS_SERVE_NONE && ps_requests_decide(6, 5) == PS_SERVE_NEW && ps_requests_decide(9, 5) == PS_SERVE_NEW &&
        ps_requests_decide(0, 5) == PS_SERVE_RESET && ps_requests_decide(4, 5) == PS_SERVE_RESET &&
        ps_requests_decide(0, UINT32_MAX) == PS_SERVE_NEW && ps_requests_decide(1, UINT32_MAX) == PS_SERVE_NEW);

  // the OS switch's boot flag (firmware/selector/bootflag.h, mirrored): the request parse, the whitelist, the status text, the decode
  {
    CHECK(ps_bootflag_parse("1") == 1 && ps_bootflag_parse("7") == 7 && ps_bootflag_parse("8") == 8 && ps_bootflag_parse("9") == 9 &&
          ps_bootflag_parse("10") == 10 && ps_bootflag_parse(" 7 ") == 7 && ps_bootflag_parse("3\n") == 3);
    CHECK(ps_bootflag_parse("0") == 0 && ps_bootflag_parse("") == -1 && ps_bootflag_parse("  ") == -1 && ps_bootflag_parse(NULL) == -1 &&
          ps_bootflag_parse("x") == -1 && ps_bootflag_parse("1x") == -1 && ps_bootflag_parse("-5") == -1 && ps_bootflag_parse("1.5") == -1);
    // the requests are bootflag.h's: 1..8 valid, 9/10 (once-/default-Windows) reserved, everything else refused
    CHECK(PS_BF_REQ_ONCE_ANDROID == 1 && PS_BF_REQ_DEFAULT_UBUNTU == 8 && PS_BF_REQ_LAST == 10 &&
          !strcmp(PS_BF_SYSCTL, "machdep.piano_bootflag"));
    for (int r = 1; r <= 8; ++r) CHECK(ps_bootflag_request_check(r) == PS_BF_OK);
    CHECK(ps_bootflag_request_check(9) == PS_BF_RESERVED && ps_bootflag_request_check(10) == PS_BF_RESERVED);
    CHECK(ps_bootflag_request_check(0) == PS_BF_BAD_REQUEST && ps_bootflag_request_check(11) == PS_BF_BAD_REQUEST &&
          ps_bootflag_request_check(-1) == PS_BF_BAD_REQUEST && ps_bootflag_request_check(1000000) == PS_BF_BAD_REQUEST);
    CHECK(*ps_bootflag_status_text(PS_BF_OK) == 0);
    for (int s = PS_BF_RESERVED; s <= PS_BF_READ_FAILED; ++s) CHECK(*ps_bootflag_status_text((enum ps_bootflag_status)s));
    CHECK(strstr(ps_bootflag_status_text(PS_BF_RESERVED), "Windows") && strstr(ps_bootflag_status_text(PS_BF_RESERVED), "reserved") &&
          strstr(ps_bootflag_status_text(PS_BF_WRITE_REFUSED), "piano-bootflag-write"));
    // a boot-flag-set request the daemon refuses before it touches the sysctl
    struct ps_request bfr;
    CHECK(ps_request_parse("bootflag", NULL, NULL, &bfr) == PS_REQ_OK && bfr.op == PS_OP_BF_GET);
    CHECK(ps_request_parse("bootflag", "junk", "junk", &bfr) == PS_REQ_OK && bfr.op == PS_OP_BF_GET);
    CHECK(ps_request_parse("bootflag-set", NULL, "4", &bfr) == PS_REQ_OK && bfr.op == PS_OP_BF_SET && bfr.value == 4);
    CHECK(ps_request_parse("bootflag-set", NULL, "8", &bfr) == PS_REQ_OK && bfr.value == 8);
    CHECK(ps_request_parse("bootflag-set", NULL, "9", &bfr) == PS_REQ_OK && bfr.value == 9);   // parse ok; the daemon calls it reserved
    CHECK(ps_request_parse("bootflag-set", NULL, "junk", &bfr) == PS_REQ_BAD_VALUE);
    CHECK(ps_request_parse("bootflag-set", NULL, NULL, &bfr) == PS_REQ_BAD_VALUE);
    CHECK(ps_request_parse("bootflag-set", NULL, "1x", &bfr) == PS_REQ_BAD_VALUE);
    // the raw byte decodes into what starts next: bootflag.h's baseline, v2 family, the v1 family still honoured, and foreign bytes
    int once, def;
    CHECK(ps_bootflag_decode(0x00, &once, &def) == 0 && once == -1 && def == PS_BF_T_MACOS);   // baseline: nothing pending, default macOS
    CHECK(ps_bootflag_decode(0xE1, &once, &def) == 0 && once == PS_BF_T_ANDROID && def == PS_BF_T_MACOS);   // once Android, default macOS
    CHECK(ps_bootflag_decode(0xE4, &once, &def) == 0 && once == -1 && def == PS_BF_T_ANDROID);              // default Android, no once
    CHECK(ps_bootflag_decode(0xEA, &once, &def) == 0 && once == PS_BF_T_MACOS && def == PS_BF_T_UBUNTU);    // once macOS, default Ubuntu
    CHECK(ps_bootflag_decode(0xE3, &once, &def) == 0 && once == PS_BF_T_UBUNTU && def == PS_BF_T_MACOS);    // once Ubuntu, default macOS
    CHECK(ps_bootflag_decode(0xEF, &once, &def) == 0 && once == PS_BF_T_UBUNTU && def == PS_BF_T_MACOS);    // Windows default reserved -> macOS
    CHECK(ps_bootflag_decode(0xA1, &once, &def) == 0 && once == PS_BF_T_ANDROID && def == PS_BF_T_MACOS);   // v1 once Android
    CHECK(ps_bootflag_decode(0xA2, &once, &def) == 0 && once == PS_BF_T_MACOS && def == PS_BF_T_MACOS);     // v1 once macOS
    CHECK(ps_bootflag_decode(0xA4, &once, &def) == 0 && once == -1 && def == PS_BF_T_ANDROID);              // v1 default Android
    CHECK(ps_bootflag_decode(0xA5, &once, &def) == 0 && once == PS_BF_T_ANDROID && def == PS_BF_T_ANDROID); // v1 once + default Android
    CHECK(ps_bootflag_decode(0xA3, &once, &def) == -1 && ps_bootflag_decode(0xA7, &once, &def) == -1);      // both ONCE bits: foreign
    CHECK(ps_bootflag_decode(0x55, &once, &def) == -1 && ps_bootflag_decode(-1, &once, &def) == -1);        // another writer / unreadable: foreign
  }

  // the plist
  char dir[] = "/tmp/pps-model-XXXXXX";
  CHECK(mkdtemp(dir));
  char path[256];
  snprintf(path, sizeof path, "%s/com.unixnu.piano.plist", dir);
  enum ps_plist_state st;
  int bad;
  CFMutableDictionaryRef dict = ps_plist_read(path, &st);
  CHECK(st == PS_PLIST_ABSENT && CFDictionaryGetCount(dict) == 0);
  struct ps_settings s = ps_plist_settings(dict, &bad);
  CHECK(bad == 0 && s.v[0] == d.v[0] && s.v[1] == d.v[1] && s.v[2] == d.v[2] && s.v[3] == PS_AUTO_ON && s.v[4] == PS_CHG_OFF);
  CFRelease(dict);
  // the brightness choice: off read, a policy value for it is invalid (its default on, counted), an older plist without it is on
  write_file(path, "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>AutomaticBrightness</key><string>off</string></dict></plist>");
  dict = ps_plist_read(path, &st);
  s = ps_plist_settings(dict, &bad);
  CHECK(st == PS_PLIST_OK && bad == 0 && s.v[PS_AUTO_BRIGHTNESS] == PS_AUTO_OFF && s.v[0] == d.v[0] && s.v[2] == d.v[2]);
  CFRelease(dict);
  write_file(path, "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>AutomaticBrightness</key><string>sleep</string>"
                   "<key>PowerKeyShortPress</key><string>off</string></dict></plist>");
  dict = ps_plist_read(path, &st);
  s = ps_plist_settings(dict, &bad);
  CHECK(st == PS_PLIST_OK && bad == 2 && s.v[PS_AUTO_BRIGHTNESS] == PS_AUTO_ON && s.v[PS_POWER_KEY] == d.v[PS_POWER_KEY]);
  CFRelease(dict);
  {
    struct ps_settings w4 = {{PS_SLEEP, PS_SLEEP, PS_SLEEP, PS_AUTO_OFF, PS_CHG_ON}};
    CHECK(ps_plist_write(path, &w4) == 0);
    dict = ps_plist_read(path, &st);
    s = ps_plist_settings(dict, &bad);
    CFStringRef k4 = ps_cf("AutomaticBrightness");
    CFStringRef v4 = CFDictionaryGetValue(dict, k4);
    char t4[16] = "";
    CHECK(v4 && CFGetTypeID(v4) == CFStringGetTypeID() && CFStringGetCString(v4, t4, sizeof t4, kCFStringEncodingUTF8) && !strcmp(t4, "off"));
    CFStringRef k5 = ps_cf("ChargeLimit");
    CFStringRef v5 = CFDictionaryGetValue(dict, k5);
    char t5[16] = "";
    CHECK(v5 && CFGetTypeID(v5) == CFStringGetTypeID() && CFStringGetCString(v5, t5, sizeof t5, kCFStringEncodingUTF8) && !strcmp(t5, "on"));
    CHECK(bad == 0 && s.v[PS_AUTO_BRIGHTNESS] == PS_AUTO_OFF && s.v[PS_POWER_KEY] == PS_SLEEP && s.v[PS_CHARGE_LIMIT] == PS_CHG_ON);
    CFRelease(k4);
    CFRelease(k5);
    CFRelease(dict);
  }
  write_file(path, "this is not a plist");
  dict = ps_plist_read(path, &st);
  CHECK(st == PS_PLIST_BAD && CFDictionaryGetCount(dict) == 0);
  CFRelease(dict);
  write_file(path, "<?xml version=\"1.0\"?><plist version=\"1.0\"><array><string>x</string></array></plist>");
  dict = ps_plist_read(path, &st);
  CHECK(st == PS_PLIST_BAD);
  CFRelease(dict);
  // partial: one key, the others default; another key of someone else stays
  write_file(path, "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>LidCloseOnBattery</key><string>displayOff</string>"
                   "<key>Other</key><integer>7</integer></dict></plist>");
  dict = ps_plist_read(path, &st);
  s = ps_plist_settings(dict, &bad);
  CHECK(st == PS_PLIST_OK && bad == 0 && s.v[PS_LID_BATTERY] == PS_DISPLAY_OFF && s.v[PS_LID_POWER] == PS_DISPLAY_OFF && s.v[PS_POWER_KEY] == PS_DISPLAY_OFF);
  CFRelease(dict);
  // invalid values: a wrong string, a number, a case slip, a policy word for the charge limit: each its key's default, counted
  write_file(path, "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>LidCloseOnBattery</key><string>hibernate</string>"
                   "<key>LidCloseOnPower</key><integer>1</integer><key>PowerKeyShortPress</key><string>Sleep</string>"
                   "<key>ChargeLimit</key><string>sleep</string></dict></plist>");
  dict = ps_plist_read(path, &st);
  s = ps_plist_settings(dict, &bad);
  CHECK(st == PS_PLIST_OK && bad == 4 && s.v[0] == d.v[0] && s.v[1] == d.v[1] && s.v[2] == d.v[2] && s.v[4] == PS_CHG_OFF);
  CFRelease(dict);
  // write: atomic, kept key, mode 0644, no leftover
  write_file(path, "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>Other</key><integer>7</integer></dict></plist>");
  struct ps_settings w = {{PS_DISPLAY_OFF, PS_SLEEP, PS_SLEEP, PS_AUTO_ON, PS_CHG_OFF}};
  CHECK(ps_plist_write(path, &w) == 0);
  CHECK(entries(dir) == 1);
  struct stat sb;
  CHECK(!stat(path, &sb) && (sb.st_mode & 07777) == 0644);
  dict = ps_plist_read(path, &st);
  s = ps_plist_settings(dict, &bad);
  CHECK(st == PS_PLIST_OK && bad == 0 && s.v[0] == PS_DISPLAY_OFF && s.v[1] == PS_SLEEP && s.v[2] == PS_SLEEP && s.v[4] == PS_CHG_OFF);
  CFStringRef other = ps_cf("Other");
  CFNumberRef n = CFDictionaryGetValue(dict, other);
  int seven = 0;
  CHECK(n && CFNumberGetValue(n, kCFNumberIntType, &seven) && seven == 7);
  CFRelease(other);
  CFRelease(dict);
  // write into a directory that is not there: the error comes back, nothing is left
  char nowhere[300];
  snprintf(nowhere, sizeof nowhere, "%s/missing/x.plist", dir);
  CHECK(ps_plist_write(nowhere, &w) < 0);
  CHECK(entries(dir) == 1);
  unlink(path);
  rmdir(dir);

  // the screen lock behind a displayOff power key
  {
    struct ps_settings k = ps_defaults();
    CHECK(ps_lock_wanted(&k));   // the daily default: the key turns the display off
    k.v[PS_POWER_KEY] = PS_SLEEP;
    CHECK(!ps_lock_wanted(&k));
    k = ps_defaults();
    k.v[PS_LID_BATTERY] = PS_DISPLAY_OFF;
    k.v[PS_LID_POWER] = PS_SLEEP;
    CHECK(ps_lock_wanted(&k));   // only the key decides, not the cover settings
    CHECK(ps_lock_missing(1, 0) == 0);
    CHECK(ps_lock_missing(-1, -1) == (PS_LOCK_ASK | PS_LOCK_DELAY));
    CHECK(ps_lock_missing(0, 0) == PS_LOCK_ASK);
    CHECK(ps_lock_missing(1, 300) == PS_LOCK_DELAY);
    CHECK(ps_lock_missing(1, -1) == PS_LOCK_DELAY);
    CHECK(ps_lock_parse("1\n") == 1 && ps_lock_parse("0\n") == 0 && ps_lock_parse("300.0\n") == 300 && ps_lock_parse(" 5") == 5);
    CHECK(ps_lock_parse("") == -1 && ps_lock_parse(NULL) == -1 && ps_lock_parse("yes") == -1 && ps_lock_parse("1x") == -1);
    CHECK(ps_lock_parse("99999999999999999999") == 1000000);
  }

  if (failures) {
    printf("power_settings_model_host: %d of %d checks FAILED\n", failures, checks);
    return 1;
  }
  printf("power_settings_model_host: all %d checks passed\n", checks);
  return 0;
}
