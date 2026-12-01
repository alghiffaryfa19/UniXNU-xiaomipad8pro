// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The settings pane's portable part: the five radio groups (their texts, in display order, and the daemon values they stand for), the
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
    {PS_CHARGE_LIMIT,
     "充电上限 · Charge limit",
     {{"开启：80% 充电上限 / 旁路供电 (On: stop at 80 %, the adapter powers the system)", "on"},
      {"关闭：充电到 100% (Off: charge to 100 %)", "off"}},
     "对齐 macOS 的电池充电上限：开启后充电到 80 % 暂停，由充电器直接供电（75 % 恢复充电）。Off is every install's default: the "
     "battery charges to 100 % as before."},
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

// ------------------------------------------------------------------------------------- "重启到 / Restart into" (the OS switch, firmware/selector/bootflag.h)
// Each system is offered once (a one-shot for the next boot) and as the persistent default. The pane sends the request number to the
// daemon and never reads or writes the byte itself (machdep.piano_bootflag is root-only both ways). HyperOS is Android on this tablet.
// Bilingual copy, matching the pane's own English settings and the tablet's Chinese UI.
struct pane_boot_choice {
  int req;               // the boot-flag request number (PS_BF_REQ_*)
  const char *title;     // the button's text, Chinese first with an English gloss
};
static const struct pane_boot_choice pane_boot_choices[] = {
    {PS_BF_REQ_ONCE_ANDROID, "重启到 HyperOS（一次） · Restart into HyperOS once"},
    {PS_BF_REQ_DEFAULT_ANDROID, "设为默认 HyperOS · Make HyperOS the default"},
    {PS_BF_REQ_ONCE_MACOS, "重启到 macOS（一次） · Restart into macOS once"},
    {PS_BF_REQ_DEFAULT_MACOS, "设为默认 macOS · Make macOS the default"},
    {PS_BF_REQ_ONCE_UBUNTU, "重启到 Ubuntu（一次） · Restart into Ubuntu once"},
    {PS_BF_REQ_DEFAULT_UBUNTU, "设为默认 Ubuntu · Make Ubuntu the default"},
};
#define PANE_BOOT_N ((int)(sizeof pane_boot_choices / sizeof pane_boot_choices[0]))

// The boot-flag request a click on CHOICE asks for, or -1 when CHOICE is out of range.
static inline int pane_boot_request(int choice)
{
  if (choice < 0 || choice >= PANE_BOOT_N) return -1;
  return pane_boot_choices[choice].req;
}
// The system a boot-flag target name shows in the UI (Android is HyperOS on this tablet).
static inline const char *pane_boot_target_name(int target)
{
  return target == PS_BF_T_ANDROID ? "HyperOS" : target == PS_BF_T_UBUNTU ? "Ubuntu" : "macOS";
}
// The line under the "Restart into" section: what starts next, decoded from the raw byte the daemon read (the pane never touches the
// sysctl), or why it cannot be shown. The byte is -1 when PianoDwc3 is absent, and foreign when another writer owns it.
static inline void pane_boot_status(const struct ps_client_result *r, char *out, size_t size)
{
  int once = -1, def = PS_BF_T_MACOS;
  if (r->bootflag < 0 || ps_bootflag_decode((int)r->bootflag, &once, &def) != 0) {
    snprintf(out, size, "启动标志不可用（PianoDwc3 未加载，或被其他写入者占用） · Boot flag unavailable: PianoDwc3 absent or owned by another writer.");
    return;
  }
  const char *dn = pane_boot_target_name(def);
  if (once < 0) {
    snprintf(out, size, "默认启动 %s；无待启动的一次 · Default %s; nothing pending.", dn, dn);
    return;
  }
  const char *on = pane_boot_target_name(once);
  snprintf(out, size, "默认启动 %s；下次启动一次 %s · Default %s; the next boot once: %s.", dn, on, dn, on);
}
// The Chinese hint for a refused boot-flag request (the pane shows it when the daemon's reply is not ok). The write refused for
// piano-bootflag-write=0 is the one the owner can act on, so its hint names the boot argument.
static inline const char *pane_boot_error(enum ps_bootflag_status s)
{
  switch (s) {
    case PS_BF_RESERVED: return "Windows（once-/default-Windows）为后续功能预留，暂未提供。";
    case PS_BF_BAD_REQUEST: return "未知的启动标志请求（应为 1..8）。";
    case PS_BF_WRITE_REFUSED: return "需要在启动参数加 piano-bootflag-write=1（当前为 0，内核拒绝写入）。";
    case PS_BF_FOREIGN: return "启动标志由其他写入者占用，我们改不了。";
    case PS_BF_WRITE_FAILED: return "启动标志写入失败。";
    case PS_BF_READ_FAILED: return "读不到启动标志（PianoDwc3 未加载或版本过旧）。";
    default: return "启动请求未完成。";
  }
}

#endif
