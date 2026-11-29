// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Host test of the pane's model (PaneModel.h): every group's options map to the daemon values both ways, every reply maps to the radios, an
// unreachable daemon is the status line and nothing selected.
#include "../PaneModel.h"

static int failures, checks;
#define CHECK(c) do { ++checks; if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

int main(void)
{
  // the groups are the three keys, once each, in the design's order
  CHECK(PS_NKEYS == 3);
  for (int g = 0; g < PS_NKEYS; ++g) {
    CHECK(pane_groups[g].key == g && *pane_groups[g].heading && *pane_groups[g].note);
    CHECK(ps_key_index(ps_key_names[pane_groups[g].key]) == pane_groups[g].key);
    // the two options are the two values, each once, and map back to themselves
    CHECK(strcmp(pane_groups[g].opt[0].value, pane_groups[g].opt[1].value) != 0);
    for (int o = 0; o < 2; ++o) {
      CHECK(*pane_groups[g].opt[o].title && ps_value_parse(pane_groups[g].opt[o].value) >= 0);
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
  // out-of-range and unknown values
  CHECK(pane_option_for(-1, "sleep") < 0 && pane_option_for(PS_NKEYS, "sleep") < 0 && pane_option_for(0, NULL) < 0 && pane_option_for(0, "hibernate") < 0);
  CHECK(pane_value_for(-1, 0) == NULL && pane_value_for(0, 2) == NULL && pane_value_for(0, -1) == NULL && pane_value_for(PS_NKEYS, 0) == NULL);
  // replies
  struct ps_client_result r;
  int sel[PS_NKEYS];
  for (int a = 0; a < 2; ++a) for (int b = 0; b < 2; ++b) for (int c = 0; c < 2; ++c) {
    memset(&r, 0, sizeof r);
    r.ok = 1;
    r.kernel = 1;
    snprintf(r.value[PS_LID_BATTERY], sizeof r.value[0], "%s", ps_value_names[a]);
    snprintf(r.value[PS_LID_POWER], sizeof r.value[0], "%s", ps_value_names[b]);
    snprintf(r.value[PS_POWER_KEY], sizeof r.value[0], "%s", ps_value_names[c]);
    pane_selection(&r, sel);
    CHECK(!strcmp(pane_value_for(PS_LID_BATTERY, sel[PS_LID_BATTERY]), ps_value_names[a]) &&
          !strcmp(pane_value_for(PS_LID_POWER, sel[PS_LID_POWER]), ps_value_names[b]) &&
          !strcmp(pane_value_for(PS_POWER_KEY, sel[PS_POWER_KEY]), ps_value_names[c]));
  }
  memset(&r, 0, sizeof r);
  r.ok = 1;
  snprintf(r.value[0], sizeof r.value[0], "hibernate");   // a value from a newer daemon: nothing selected, no crash
  pane_selection(&r, sel);
  CHECK(sel[0] == -1 && sel[1] == -1 && sel[2] == -1);
  // an error reply: nothing selected whatever it carries; the status line names the reason
  memset(&r, 0, sizeof r);
  snprintf(r.error, sizeof r.error, "the piano-power-settings daemon is not running");
  snprintf(r.value[0], sizeof r.value[0], "sleep");
  pane_selection(&r, sel);
  CHECK(sel[0] == -1 && sel[1] == -1 && sel[2] == -1);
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
  pane_status(&r, text, 12);   // a small buffer is cut, not overrun
  CHECK(strlen(text) == 11);
  if (failures) {
    printf("pane_model_host: %d of %d checks FAILED\n", failures, checks);
    return 1;
  }
  printf("pane_model_host: all %d checks passed\n", checks);
  return 0;
}
