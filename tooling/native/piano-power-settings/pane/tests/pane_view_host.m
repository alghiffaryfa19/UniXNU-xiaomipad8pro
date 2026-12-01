// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Host test of PianoSettingsController's view (the pane's and the app's): the radios of a reply, a click as a "set" request with the right key
// and value (through a stand-in transport: no daemon, no sysctl), an error reply disabling everything and showing the reason.
#import "../PianoSettingsController.h"

static int failures, checks;
#define CHECK(c) do { ++checks; if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static NSString *gOp, *gKey, *gValue;
static struct ps_client_result gReply;
static int gRestarts;

static int transport(NSString *op, NSString *key, NSString *value, struct ps_client_result *r)
{
  gOp = op; gKey = key; gValue = value;
  *r = gReply;
  return r->ok ? 0 : -1;
}
// the boot-flag byte and status the daemon's reply carries (the pane reads them through the daemon, never a sysctl)
static void setBoot(int bootflag, long long bfstatus) { gReply.bootflag = bootflag; gReply.bfstatus = bfstatus; }

static void setReply(int ok, const char *a, const char *b, const char *c, const char *error)
{
  memset(&gReply, 0, sizeof gReply);
  gReply.ok = ok;
  gReply.kernel = 1;
  gReply.backlight = 1;
  snprintf(gReply.value[0], sizeof gReply.value[0], "%s", a);
  snprintf(gReply.value[1], sizeof gReply.value[1], "%s", b);
  snprintf(gReply.value[2], sizeof gReply.value[2], "%s", c);
  snprintf(gReply.value[3], sizeof gReply.value[3], "%s", ok ? "on" : "");
  snprintf(gReply.value[4], sizeof gReply.value[4], "%s", ok ? "off" : "");
  snprintf(gReply.error, sizeof gReply.error, "%s", error);
}

static int on(PianoSettingsController *c, int g, int o) { return c.radios[g][o].state == NSControlStateValueOn; }

int main(void)
{
  @autoreleasepool {
    PianoSettingsController *c = [[PianoSettingsController alloc] init];
    c.synchronous = YES;
    c.transport = ^int(NSString *op, NSString *key, NSString *value, struct ps_client_result *r) { return transport(op, key, value, r); };
    NSView *view = [c buildView];
    CHECK(view != nil && c.radios.count == 5 && c.radios[0].count == 2 && c.statusField != nil && c.lockScreenButton != nil);
    for (int g = 0; g < 5; ++g)
      for (int o = 0; o < 2; ++o) {
        CHECK(!c.radios[g][o].enabled);   // nothing can be clicked before the daemon answered
        CHECK([c.radios[g][o].title isEqualToString:@(pane_groups[g].opt[o].title)]);
        CHECK(c.radios[g][o].superview == c.radios[g][0].superview);   // one superview per group: the radios exclude each other
        if (g) CHECK(c.radios[g][0].superview != c.radios[g - 1][0].superview);
      }
    // the defaults as the daemon reports them
    setReply(1, "sleep", "displayOff", "displayOff", "");
    [c refresh];
    CHECK([gOp isEqualToString:@"get"] && gKey == nil && gValue == nil);
    CHECK(on(c, 0, 0) && !on(c, 0, 1));    // battery: sleep
    CHECK(on(c, 1, 0) && !on(c, 1, 1));    // power: display off (its first radio)
    CHECK(on(c, 2, 0) && !on(c, 2, 1));    // key: display off (its first radio)
    CHECK(on(c, 3, 0) && !on(c, 3, 1));    // brightness: automatic (its first radio)
    CHECK(!on(c, 4, 0) && on(c, 4, 1));    // charge limit: off (its second radio, every install's default)
    for (int g = 0; g < 5; ++g) for (int o = 0; o < 2; ++o) CHECK(c.radios[g][o].enabled);
    CHECK([c.statusField.stringValue hasPrefix:@"Applied"]);
    // a click: a set request with the key and the value of that radio, and the radios follow the reply
    setReply(1, "displayOff", "displayOff", "displayOff", "");
    [c.radios[0][1] performClick:nil];
    CHECK([gOp isEqualToString:@"set"] && [gKey isEqualToString:@"LidCloseOnBattery"] && [gValue isEqualToString:@"displayOff"]);
    CHECK(!on(c, 0, 0) && on(c, 0, 1));
    setReply(1, "displayOff", "sleep", "displayOff", "");
    [c.radios[1][1] performClick:nil];
    CHECK([gKey isEqualToString:@"LidCloseOnPower"] && [gValue isEqualToString:@"sleep"] && on(c, 1, 1) && !on(c, 1, 0));
    setReply(1, "displayOff", "sleep", "sleep", "");
    [c.radios[2][1] performClick:nil];
    CHECK([gKey isEqualToString:@"PowerKeyShortPress"] && [gValue isEqualToString:@"sleep"] && on(c, 2, 1) && !on(c, 2, 0));
    setReply(1, "displayOff", "sleep", "sleep", "");
    snprintf(gReply.value[3], sizeof gReply.value[3], "off");
    gReply.backlight = 0;
    [c.radios[3][1] performClick:nil];
    CHECK([gKey isEqualToString:@"AutomaticBrightness"] && [gValue isEqualToString:@"off"] && on(c, 3, 1) && !on(c, 3, 0));
    setReply(1, "displayOff", "sleep", "sleep", "");
    snprintf(gReply.value[4], sizeof gReply.value[4], "%s", "on");
    [c.radios[4][0] performClick:nil];   // the charge limit on: 80 % hold, bypass
    CHECK([gKey isEqualToString:@"ChargeLimit"] && [gValue isEqualToString:@"on"] && on(c, 4, 0) && !on(c, 4, 1));
    snprintf(gReply.value[3], sizeof gReply.value[3], "%s", "off");   // the brightness back where the next checks left it
    gReply.backlight = 0;
    CHECK([c.statusField.stringValue hasPrefix:@"Applied"]);
    gReply.backlight = -1;   // a boot without automatic brightness: off is saved, the status says it cannot apply
    [c refresh];
    CHECK(on(c, 3, 1) && [c.statusField.stringValue containsString:@"except the brightness choice"]);
    // the daemon refuses: the radios return to what the daemon holds, disabled, with the reason
    setReply(0, "", "", "", "not allowed (administrator or root only)");
    [c.radios[0][0] performClick:nil];
    CHECK([gKey isEqualToString:@"LidCloseOnBattery"] && [gValue isEqualToString:@"sleep"]);
    CHECK([c.statusField.stringValue containsString:@"not allowed"] && [c.statusField.stringValue hasPrefix:@"Cannot change"]);
    for (int g = 0; g < 5; ++g) for (int o = 0; o < 2; ++o) CHECK(!c.radios[g][o].enabled && !on(c, g, o));
    // the daemon is gone
    setReply(0, "", "", "", "the piano-power-settings daemon is not running");
    [c refresh];
    CHECK([c.statusField.stringValue containsString:@"daemon is not running"]);
    // it comes back
    setReply(1, "sleep", "sleep", "displayOff", "");
    [c refresh];
    CHECK(on(c, 0, 0) && on(c, 1, 1) && on(c, 2, 0) && on(c, 3, 0) && on(c, 4, 1) && c.radios[0][0].enabled && c.radios[3][1].enabled);
    // the kernel without the choices: saved, said so
    setReply(1, "sleep", "sleep", "displayOff", "");
    gReply.kernel = 0;
    [c refresh];
    CHECK([c.statusField.stringValue containsString:@"kernel part is not available"]);
    // the Lock Screen button points at System Settings
    CHECK([c.lockScreenButton.title containsString:@"Lock Screen"]);

    // the "重启到 / Restart into" section: the six boot-flag choices, disabled until the daemon answers, enabled once it does
    CHECK(c.restartButtons.count == 6);
    setReply(0, "", "", "", "the piano-power-settings daemon is not running");
    setBoot(-1, 0);
    [c refresh];
    for (int b = 0; b < 6; ++b) CHECK(!c.restartButtons[b].enabled);   // the daemon is gone: nothing can be requested
    CHECK([c.bootStatusField.stringValue containsString:@"unavailable"]);   // the byte is unreadable without the daemon
    setReply(1, "sleep", "displayOff", "displayOff", "");
    setBoot(0xE3, PS_BF_OK);   // once Ubuntu, default macOS (the byte the daemon read)
    [c refresh];
    for (int b = 0; b < 6; ++b) CHECK(c.restartButtons[b].enabled);   // the daemon answered: the choices are usable
    CHECK([c.bootStatusField.stringValue containsString:@"Ubuntu"] && [c.bootStatusField.stringValue containsString:@"next boot once"]);
    for (int b = 0; b < 6; ++b) CHECK([c.restartButtons[b].title isEqualToString:@(pane_boot_choices[b].title)]);
    CHECK([c.restartButtons[0].title containsString:@"HyperOS"] && [c.restartButtons[2].title containsString:@"macOS"] &&
          [c.restartButtons[4].title containsString:@"Ubuntu"]);
    // once choices say "Restart into", the default choices say "the default" (the bilingual copy of PaneModel.h)
    for (int b = 0; b < 6; ++b)
      CHECK([c.restartButtons[b].title containsString:(b % 2 == 0 ? @"Restart into" : @"the default")]);
    // a click writes the boot-flag request through the daemon (never a sysctl); on success the restart runs (the client's job)
    c.autoConfirm = YES;
    c.restartRunner = ^int { ++gRestarts; return 0; };
    gRestarts = 0;
    setReply(1, "sleep", "displayOff", "displayOff", "");
    setBoot(0xE3, PS_BF_OK);
    [c.restartButtons[4] performClick:nil];   // 重启到 Ubuntu（一次）= request 7
    CHECK([gOp isEqualToString:@"bootflag-set"] && gKey == nil && [gValue isEqualToString:@"7"]);
    CHECK(gRestarts == 1);   // the flag reached the byte, so shutdown -r now ran
    setReply(1, "sleep", "displayOff", "displayOff", "");
    setBoot(0xA5, PS_BF_OK);
    [c.restartButtons[0] performClick:nil];   // 重启到 HyperOS（一次）= request 1
    CHECK([gValue isEqualToString:@"1"] && gRestarts == 2);
    // the kext refuses the write (piano-bootflag-write=0): the exact hint shows and nothing restarts
    setReply(0, "", "", "", "the boot-flag write is refused");
    setBoot(0, PS_BF_WRITE_REFUSED);
    gRestarts = 0;
    [c.restartButtons[1] performClick:nil];   // 设为默认 HyperOS = request 4
    CHECK([gOp isEqualToString:@"bootflag-set"] && [gValue isEqualToString:@"4"]);
    CHECK(gRestarts == 0);
    CHECK([c.bootStatusField.stringValue containsString:@"piano-bootflag-write=1"]);
    // a reserved request (the daemon's reserved note): surfaced, nothing restarts
    setReply(0, "", "", "", "reserved");
    setBoot(0, PS_BF_RESERVED);
    gRestarts = 0;
    [c.restartButtons[3] performClick:nil];   // a request whose reply the daemon marked reserved
    CHECK([gValue isEqualToString:@"5"] && gRestarts == 0);
    CHECK([c.bootStatusField.stringValue containsString:@"Windows"]);
    // the daemon comes back: the choices are usable again
    setReply(1, "sleep", "displayOff", "displayOff", "");
    setBoot(0, PS_BF_OK);
    [c refresh];
    for (int b = 0; b < 6; ++b) CHECK(c.restartButtons[b].enabled);
    CHECK([c.bootStatusField.stringValue containsString:@"nothing pending"]);
  }
  if (failures) {
    printf("pane_view_host: %d of %d checks FAILED\n", failures, checks);
    return 1;
  }
  printf("pane_view_host: all %d checks passed\n", checks);
  return 0;
}
