// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Host test of the pane's model (PaneModel.h): every group's options map to the daemon values both ways, every reply maps to the radios, an
// unreachable daemon is the status line and nothing selected.
#include "../PaneModel.h"

static int failures, checks;
#define CHECK(c) do { ++checks; if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

int main(void)
{
  // the groups are the five keys, once each, in the design's order
  CHECK(PS_NKEYS == 5);
  for (int g = 0; g < PS_NKEYS; ++g) {
    CHECK(pane_groups[g].key == g && *pane_groups[g].heading && *pane_groups[g].note);
    CHECK(ps_key_index(ps_key_names[pane_groups[g].key]) == pane_groups[g].key);
    // the two options are the two values, each once, and map back to themselves
    CHECK(strcmp(pane_groups[g].opt[0].value, pane_groups[g].opt[1].value) != 0);
    for (int o = 0; o < 2; ++o) {
      CHECK(*pane_groups[g].opt[o].title && ps_value_parse_for(pane_groups[g].key, pane_groups[g].opt[o].value) >= 0);
      CHECK(pane_option_for(g, pane_value_for(g, o)) == o);
      CHECK(!strcmp(pane_value_for(g, o), pane_groups[g].opt[o].value));
    }
  }
  // the texts the design names
  CHECK(strstr(pane_groups[PS_LID_BATTERY].heading, "battery") && strstr(pane_groups[PS_LID_POWER].heading, "power adapter") &&
        strstr(pane_groups[PS_POWER_KEY].heading, "Power button"));
  CHECK(!strcmp(pane_groups[PS_LID_BATTERY].opt[0].value, "sleep"));                    // battery: Sleep first (the default)
  CHECK(!strcmp(pane_groups[PS_LID_POWER].opt[0].value, "displayOff") && strstr(pane_groups[PS_LID_POWER].opt[0].title, "charging continues") &&
        strstr(pane_groups[PS_LID_POWER].opt[1].title, "charging pauses"));              // power: display off first, charging said
  CHECK(!strcmp(pane_groups[PS_POWER_KEY].opt[0].value, "displayOff") && strstr(pane_groups[PS_POWER_KEY].opt[0].title, "lock"));
  CHECK(strstr(pane_groups[PS_POWER_KEY].note, "1.5 seconds"));
  // brightness: automatic first (the driver's default), the values are on/off, and a policy value is not one of them
  CHECK(strstr(pane_groups[PS_AUTO_BRIGHTNESS].heading, "Brightness") && !strcmp(pane_groups[PS_AUTO_BRIGHTNESS].opt[0].value, "on") &&
        !strcmp(pane_groups[PS_AUTO_BRIGHTNESS].opt[1].value, "off") && strstr(pane_groups[PS_AUTO_BRIGHTNESS].opt[0].title, "automatically"));
  CHECK(pane_option_for(PS_AUTO_BRIGHTNESS, "sleep") < 0 && pane_option_for(PS_POWER_KEY, "on") < 0);
  // charge limit: the bilingual group the brief names, on first (the 80 % hold), off the default of every install
  CHECK(strstr(pane_groups[PS_CHARGE_LIMIT].heading, "充电上限") && strstr(pane_groups[PS_CHARGE_LIMIT].heading, "Charge limit"));
  CHECK(!strcmp(pane_groups[PS_CHARGE_LIMIT].opt[0].value, "on") && !strcmp(pane_groups[PS_CHARGE_LIMIT].opt[1].value, "off"));
  CHECK(strstr(pane_groups[PS_CHARGE_LIMIT].opt[0].title, "80%") && strstr(pane_groups[PS_CHARGE_LIMIT].opt[0].title, "旁路"));
  CHECK(strstr(pane_groups[PS_CHARGE_LIMIT].opt[1].title, "100%"));
  CHECK(strstr(pane_groups[PS_CHARGE_LIMIT].note, "75") || strstr(pane_groups[PS_CHARGE_LIMIT].note, "100 %"));
  // out-of-range and unknown values
  CHECK(pane_option_for(-1, "sleep") < 0 && pane_option_for(PS_NKEYS, "sleep") < 0 && pane_option_for(0, NULL) < 0 && pane_option_for(0, "hibernate") < 0);
  CHECK(pane_value_for(-1, 0) == NULL && pane_value_for(0, 2) == NULL && pane_value_for(0, -1) == NULL && pane_value_for(PS_NKEYS, 0) == NULL);
  // replies
  struct ps_client_result r;
  int sel[PS_NKEYS];
  for (int a = 0; a < 2; ++a) for (int b = 0; b < 2; ++b) for (int c = 0; c < 2; ++c) for (int d = 0; d < 2; ++d) for (int e = 0; e < 2; ++e) {
    memset(&r, 0, sizeof r);
    r.ok = 1;
    r.kernel = 1;
    snprintf(r.value[PS_LID_BATTERY], sizeof r.value[0], "%s", ps_value_names[a]);
    snprintf(r.value[PS_LID_POWER], sizeof r.value[0], "%s", ps_value_names[b]);
    snprintf(r.value[PS_POWER_KEY], sizeof r.value[0], "%s", ps_value_names[c]);
    snprintf(r.value[PS_AUTO_BRIGHTNESS], sizeof r.value[0], "%s", ps_value_name(PS_AUTO_BRIGHTNESS, d));
    snprintf(r.value[PS_CHARGE_LIMIT], sizeof r.value[0], "%s", ps_value_name(PS_CHARGE_LIMIT, e));
    pane_selection(&r, sel);
    CHECK(sel[PS_AUTO_BRIGHTNESS] == d && !strcmp(pane_value_for(PS_AUTO_BRIGHTNESS, d), ps_auto_names[d]));
    CHECK(sel[PS_CHARGE_LIMIT] == e && !strcmp(pane_value_for(PS_CHARGE_LIMIT, e), ps_charge_names[e]));
    CHECK(!strcmp(pane_value_for(PS_LID_BATTERY, sel[PS_LID_BATTERY]), ps_value_names[a]) &&
          !strcmp(pane_value_for(PS_LID_POWER, sel[PS_LID_POWER]), ps_value_names[b]) &&
          !strcmp(pane_value_for(PS_POWER_KEY, sel[PS_POWER_KEY]), ps_value_names[c]));
  }
  memset(&r, 0, sizeof r);
  r.ok = 1;
  snprintf(r.value[0], sizeof r.value[0], "hibernate");   // a value from a newer daemon: nothing selected, no crash
  pane_selection(&r, sel);
  CHECK(sel[0] == -1 && sel[1] == -1 && sel[2] == -1 && sel[3] == -1 && sel[4] == -1);
  // an error reply: nothing selected whatever it carries; the status line names the reason
  memset(&r, 0, sizeof r);
  snprintf(r.error, sizeof r.error, "the piano-power-settings daemon is not running");
  snprintf(r.value[0], sizeof r.value[0], "sleep");
  pane_selection(&r, sel);
  CHECK(sel[0] == -1 && sel[1] == -1 && sel[2] == -1 && sel[3] == -1 && sel[4] == -1);
  char text[400];
  pane_status(&r, text, sizeof text);
  CHECK(strstr(text, "Cannot change") && strstr(text, "daemon is not running"));
  r.error[0] = 0;
  pane_status(&r, text, sizeof text);
  CHECK(strstr(text, "no answer"));
  r.ok = 1;
  r.kernel = 0;
  pane_status(&r, text, sizeof text);
  CHECK(strstr(text, "kernel part is not available"));
  r.kernel = 1;
  r.requests = 3;
  r.served = 2;
  pane_status(&r, text, sizeof text);
  CHECK(strstr(text, "Applied") && strstr(text, "3 (served 2)"));
  r.backlight = -1;   // an older daemon or a boot without automatic brightness: "on" says nothing more, "off" says it cannot apply
  snprintf(r.value[PS_AUTO_BRIGHTNESS], sizeof r.value[0], "on");
  pane_status(&r, text, sizeof text);
  CHECK(strstr(text, "3 (served 2)"));
  snprintf(r.value[PS_AUTO_BRIGHTNESS], sizeof r.value[0], "off");
  pane_status(&r, text, sizeof text);
  CHECK(strstr(text, "except the brightness choice"));
  r.backlight = 0;
  pane_status(&r, text, sizeof text);
  CHECK(strstr(text, "3 (served 2)"));
  pane_status(&r, text, 12);   // a small buffer is cut, not overrun
  CHECK(strlen(text) == 11);

  // "重启到 / Restart into": the six choices are the boot-flag requests (once and default for each of the three systems), bilingual
  CHECK(PANE_BOOT_N == 6);
  CHECK(pane_boot_request(0) == PS_BF_REQ_ONCE_ANDROID && pane_boot_request(1) == PS_BF_REQ_DEFAULT_ANDROID &&
        pane_boot_request(2) == PS_BF_REQ_ONCE_MACOS && pane_boot_request(3) == PS_BF_REQ_DEFAULT_MACOS &&
        pane_boot_request(4) == PS_BF_REQ_ONCE_UBUNTU && pane_boot_request(5) == PS_BF_REQ_DEFAULT_UBUNTU);
  for (int c = 0; c < PANE_BOOT_N; ++c) {
    CHECK(ps_bootflag_request_check(pane_boot_request(c)) == PS_BF_OK);   // every offered request is valid (1..8)
    CHECK(*pane_boot_choices[c].title && (strstr(pane_boot_choices[c].title, "Restart") || strstr(pane_boot_choices[c].title, "default")));
    CHECK(strstr(pane_boot_choices[c].title, "HyperOS") || strstr(pane_boot_choices[c].title, "macOS") ||
          strstr(pane_boot_choices[c].title, "Ubuntu"));
  }
  CHECK(strstr(pane_boot_choices[0].title, "重启") && strstr(pane_boot_choices[1].title, "设为默认"));   // once, then default, in Chinese
  CHECK(pane_boot_request(-1) == -1 && pane_boot_request(PANE_BOOT_N) == -1);
  // the target names and the boot-flag line, decoded from the raw byte the daemon read
  CHECK(!strcmp(pane_boot_target_name(PS_BF_T_ANDROID), "HyperOS") && !strcmp(pane_boot_target_name(PS_BF_T_UBUNTU), "Ubuntu") &&
        !strcmp(pane_boot_target_name(PS_BF_T_MACOS), "macOS"));
  struct ps_client_result b;
  memset(&b, 0, sizeof b);
  b.ok = 1;
  b.bootflag = 0;   // the baseline: default macOS, nothing pending
  pane_boot_status(&b, text, sizeof text);
  CHECK(strstr(text, "macOS") && strstr(text, "无待启动") && strstr(text, "nothing pending"));
  b.bootflag = 0xE3;   // once Ubuntu, default macOS (bootflag.h)
  pane_boot_status(&b, text, sizeof text);
  CHECK(strstr(text, "Ubuntu") && strstr(text, "macOS") && strstr(text, "next boot once"));
  b.bootflag = 0xA5;   // v1 once Android + default Android, still honoured
  pane_boot_status(&b, text, sizeof text);
  CHECK(strstr(text, "HyperOS") && strstr(text, "next boot once"));
  b.bootflag = -1;   // PianoDwc3 absent
  pane_boot_status(&b, text, sizeof text);
  CHECK(strstr(text, "不可用") && strstr(text, "unavailable") && strstr(text, "PianoDwc3"));
  b.bootflag = 0x55;   // another writer owns the byte
  pane_boot_status(&b, text, sizeof text);
  CHECK(strstr(text, "unavailable") && strstr(text, "another writer"));
  // the localized hint for a refused request: the piano-bootflag-write=0 case names the boot argument, 9/10 say Windows reserved
  for (int s = PS_BF_RESERVED; s <= PS_BF_READ_FAILED; ++s) CHECK(*pane_boot_error((enum ps_bootflag_status)s));
  CHECK(strstr(pane_boot_error(PS_BF_WRITE_REFUSED), "piano-bootflag-write=1") && strstr(pane_boot_error(PS_BF_RESERVED), "Windows"));
  if (failures) {
    printf("pane_model_host: %d of %d checks FAILED\n", failures, checks);
    return 1;
  }
  printf("pane_model_host: all %d checks passed\n", checks);
  return 0;
}
