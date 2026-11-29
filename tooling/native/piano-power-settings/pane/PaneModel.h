// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The settings pane's portable part: the four radio groups (their texts, in display order, and the daemon values they stand for), the
// mapping from the daemon's values to the selected radio, and the status text. Plain C so tests/pane_model_host.c checks it without AppKit.
#ifndef PIANO_PANE_MODEL_H
#define PIANO_PANE_MODEL_H

#include "../PowerSettingsClient.h"

struct pane_option {
  const char *title;
  const char *value;   // what the daemon calls it: "sleep", "displayOff"; "on", "off"
};
struct pane_group {
  int key;                  // PS_LID_BATTERY ...
  const char *heading;
  struct pane_option opt[2];
  const char *note;         // under the group
};

static const struct pane_group pane_groups[PS_NKEYS] = {
    {PS_LID_BATTERY,
     "When the cover closes, on battery",
     {{"Sleep", "sleep"}, {"Turn the display off", "displayOff"}},
     "Sleep saves the battery. Turning the display off keeps the tablet running; macOS's own timers sleep it later."},
    {PS_LID_POWER,
     "When the cover closes, on the power adapter",
     {{"Turn the display off (charging continues)", "displayOff"}, {"Sleep (charging pauses)", "sleep"}},
     "While the tablet sleeps the charger is handed over, so the battery does not charge until it wakes."},
    {PS_POWER_KEY,
     "Power button, short press",
     {{"Turn the display off and lock", "displayOff"}, {"Sleep", "sleep"}},
     "Hold the button for 1.5 seconds for macOS's power options. Locking follows Lock Screen settings."},
    {PS_AUTO_BRIGHTNESS,
     "Brightness",
     {{"Adjust automatically with the light sensor", "on"}, {"Manual (the brightness keys and the slider only)", "off"}},
     "In automatic mode the brightness keys and the slider make it brighter or darker than the light sensor's level. Displays "
     "settings cannot offer macOS's own switch on this tablet."},
};

// The option of GROUP that stands for the daemon's VALUE, or -1.
static inline int pane_option_for(int group, const char *value)
{
  if (group < 0 || group >= PS_NKEYS || !value) return -1;
  for (int i = 0; i < 2; ++i)
    if (!strcmp(pane_groups[group].opt[i].value, value)) return i;
  return -1;
}
// The daemon value a click on OPTION of GROUP asks for, or NULL.
static inline const char *pane_value_for(int group, int option)
{
  if (group < 0 || group >= PS_NKEYS || option < 0 || option > 1) return NULL;
  return pane_groups[group].opt[option].value;
}
// The selected option of every group from a reply (-1: the reply holds a value the pane does not know).
static inline void pane_selection(const struct ps_client_result *r, int selected[PS_NKEYS])
{
  for (int g = 0; g < PS_NKEYS; ++g) selected[g] = r->ok ? pane_option_for(g, r->value[pane_groups[g].key]) : -1;
}
// The line under the groups: what the daemon says, or why the pane cannot change anything.
static inline void pane_status(const struct ps_client_result *r, char *out, size_t size)
{
  if (!r->ok) {
    snprintf(out, size, "Cannot change these settings: %s.", r->error[0] ? r->error : "no answer");
    return;
  }
  if (!r->kernel) {
    snprintf(out, size, "Saved. The kernel part is not available yet (PianoPolicy without the cover and power button choices); the settings apply once it is.");
    return;
  }
  if (r->backlight < 0 && !strcmp(r->value[PS_AUTO_BRIGHTNESS], "off")) {
    snprintf(out, size, "Applied, except the brightness choice: this boot has no automatic brightness (it stays manual already).");
    return;
  }
  snprintf(out, size, "Applied. Display-off requests from the power button: %llu (served %lld).", (unsigned long long)r->requests,
           (long long)r->served);
}

#endif
