// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
#import "PianoSettingsController.h"
#include <errno.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef PIANO_PS_HOST_TEST
#define PS_CLIENT_SERVICE getenv("PIANO_PS_SERVICE")   // the host tests' own Mach service; not in the installed build
#else
#define PS_CLIENT_SERVICE NULL                         // PS_SERVICE
#endif

@implementation PianoSettingsController {
  NSMutableArray<NSArray<NSButton *> *> *_radios;
  NSMutableArray<NSButton *> *_restart;
  NSTextField *_status;
  NSTextField *_bootStatus;
  NSButton *_lockScreen;
  NSView *_view;
}

- (instancetype)init
{
  if ((self = [super init])) {
    self.synchronous = NO;
    self.autoConfirm = NO;
    self.transport = ^int(NSString *op, NSString *key, NSString *value, struct ps_client_result *r) {
      return ps_client_call(PS_CLIENT_SERVICE, op.UTF8String, key.UTF8String, value.UTF8String, r);
    };
    // The restart is the client's job (like piano-startup-disk): /sbin/shutdown -r now with a restricted environment, no sudo, no sysctl.
    self.restartRunner = ^int {
      char *argv[] = {(char *)"/sbin/shutdown", (char *)"-r", (char *)"now", NULL};
      char *envp[] = {(char *)"PATH=/usr/bin:/bin:/usr/sbin:/sbin", (char *)"LANG=C", NULL};
      pid_t pid;
      if (posix_spawn(&pid, "/sbin/shutdown", NULL, NULL, argv, envp)) return -1;
      int status;
      for (int i = 0; i < 400; ++i) {   // shutdown returns once the restart is scheduled (at most 8 s)
        const pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        if (r < 0 && errno != EINTR) return -1;
        usleep(20000);
      }
      return -1;
    };
  }
  return self;
}

- (NSArray<NSArray<NSButton *> *> *)radios { return _radios; }
- (NSArray<NSButton *> *)restartButtons { return _restart; }
- (NSTextField *)statusField { return _status; }
- (NSTextField *)bootStatusField { return _bootStatus; }
- (NSButton *)lockScreenButton { return _lockScreen; }

static NSTextField *label(NSString *text, NSFont *font, NSColor *color)
{
  NSTextField *t = [NSTextField wrappingLabelWithString:text];
  t.font = font;
  t.textColor = color;
  return t;
}

- (NSView *)buildView
{
  _radios = [NSMutableArray array];
  NSStackView *root = [NSStackView stackViewWithViews:@[]];
  root.orientation = NSUserInterfaceLayoutOrientationVertical;
  root.alignment = NSLayoutAttributeLeading;
  root.spacing = 8;
  root.edgeInsets = NSEdgeInsetsMake(20, 24, 20, 24);
  for (int g = 0; g < PS_NKEYS; ++g) {
    const struct pane_group *grp = &pane_groups[g];
    NSMutableArray<NSButton *> *row = [NSMutableArray array];
    [root addArrangedSubview:label(@(grp->heading), [NSFont boldSystemFontOfSize:13], NSColor.labelColor)];
    NSStackView *box = [NSStackView stackViewWithViews:@[]];   // one superview per group: the radios of a group exclude each other
    box.orientation = NSUserInterfaceLayoutOrientationVertical;
    box.alignment = NSLayoutAttributeLeading;
    box.spacing = 4;
    for (int o = 0; o < 2; ++o) {
      NSButton *b = [NSButton radioButtonWithTitle:@(grp->opt[o].title) target:self action:@selector(choose:)];
      b.tag = g * 10 + o;
      b.enabled = NO;   // until the daemon answers
      [box addArrangedSubview:b];
      [row addObject:b];
    }
    [root addArrangedSubview:box];
    [root addArrangedSubview:label(@(grp->note), [NSFont systemFontOfSize:11], NSColor.secondaryLabelColor)];
    [_radios addObject:row];
    [root setCustomSpacing:18 afterView:root.arrangedSubviews.lastObject];
  }
  _lockScreen = [NSButton buttonWithTitle:@"Lock Screen settings…" target:self action:@selector(openLockScreen:)];
  [root addArrangedSubview:_lockScreen];
  _status = label(@"Reading the settings…", [NSFont systemFontOfSize:11], NSColor.secondaryLabelColor);
  [root addArrangedSubview:_status];
  // the OS switch: a "重启到 / Restart into" section. Every choice is a boot-flag request to the daemon (never a sysctl here); the restart
  // (shutdown -r now) is the client's own job after the daemon's write succeeds.
  [root setCustomSpacing:18 afterView:_status];
  [root addArrangedSubview:label(@"重启到 / Restart into", [NSFont boldSystemFontOfSize:13], NSColor.labelColor)];
  _restart = [NSMutableArray array];
  NSStackView *restartBox = [NSStackView stackViewWithViews:@[]];
  restartBox.orientation = NSUserInterfaceLayoutOrientationVertical;
  restartBox.alignment = NSLayoutAttributeLeading;
  restartBox.spacing = 4;
  for (int c = 0; c < PANE_BOOT_N; ++c) {
    NSButton *b = [NSButton buttonWithTitle:@(pane_boot_choices[c].title) target:self action:@selector(restartChoice:)];
    b.tag = c;
    b.enabled = NO;   // until the daemon answers
    [restartBox addArrangedSubview:b];
    [_restart addObject:b];
  }
  [root addArrangedSubview:restartBox];
  _bootStatus = label(@"正在读取启动标志…", [NSFont systemFontOfSize:11], NSColor.secondaryLabelColor);
  [root addArrangedSubview:_bootStatus];
  root.frame = NSMakeRect(0, 0, 560, 760);
  _view = root;
  return root;
}

- (void)setBusy:(BOOL)busy
{
  for (NSArray<NSButton *> *row in _radios)
    for (NSButton *b in row) b.enabled = !busy;
  for (NSButton *b in _restart) b.enabled = !busy;
}

- (void)applyResult:(const struct ps_client_result *)r
{
  int selected[PS_NKEYS];
  pane_selection(r, selected);
  for (int g = 0; g < PS_NKEYS; ++g)
    for (int o = 0; o < 2; ++o) {
      NSButton *b = _radios[g][o];
      b.state = selected[g] == o ? NSControlStateValueOn : NSControlStateValueOff;
      b.enabled = r->ok;
    }
  char text[400];
  pane_status(r, text, sizeof text);
  _status.stringValue = @(text);
  _status.textColor = r->ok ? NSColor.secondaryLabelColor : NSColor.systemRedColor;
  // the "Restart into" section: the buttons are usable once the daemon answers; the boot-flag line shows what starts next
  for (NSButton *b in _restart) b.enabled = r->ok;
  char boot[400];
  pane_boot_status(r, boot, sizeof boot);
  _bootStatus.stringValue = @(boot);
  _bootStatus.textColor = NSColor.secondaryLabelColor;
}

- (void)call:(NSString *)op key:(NSString *)key value:(NSString *)value
{
  PianoSettingsTransport t = self.transport;
  void (^done)(struct ps_client_result) = ^(struct ps_client_result r) { [self applyResult:&r]; };
  if (self.synchronous) {
    struct ps_client_result r;
    t(op, key, value, &r);
    done(r);
    return;
  }
  [self setBusy:YES];
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    struct ps_client_result r;
    t(op, key, value, &r);
    dispatch_async(dispatch_get_main_queue(), ^{ done(r); });
  });
}

- (void)refresh { [self call:@"get" key:nil value:nil]; }

- (void)choose:(NSButton *)sender
{
  const int group = (int)sender.tag / 10, option = (int)sender.tag % 10;
  const char *value = pane_value_for(group, option);
  if (!value) return;
  [self call:@"set" key:@(ps_key_names[pane_groups[group].key]) value:@(value)];
}

- (void)openLockScreen:(id)sender
{
  (void)sender;
  [NSWorkspace.sharedWorkspace openURL:[NSURL URLWithString:@"x-apple.systempreferences:com.apple.Lock-Screen-Settings.extension"]];
}

// A "Restart into" choice: confirm (a modal in System Settings; the host tests auto-confirm), write the boot-flag request through the
// daemon (never a sysctl here), and on success run the restart (shutdown -r now, the client's job). A refusal surfaces the exact hint
// (the piano-bootflag-write=0 case names the boot argument the owner can set).
- (void)restartChoice:(NSButton *)sender
{
  const int req = pane_boot_request((int)sender.tag);
  if (req < 0) return;
  if (!self.autoConfirm) {
    NSAlert *a = [[NSAlert alloc] init];
    a.messageText = @"重新启动？ / Restart?";
    a.informativeText = [NSString stringWithFormat:@"%@\n将写入启动标志并立即重启。", @(pane_boot_choices[(int)sender.tag].title)];
    [a addButtonWithTitle:@"立即重启 / Restart now"];
    [a addButtonWithTitle:@"取消 / Cancel"];
    if ([a runModal] != NSAlertFirstButtonReturn) return;
  }
  PianoSettingsTransport t = self.transport;
  NSString *value = [NSString stringWithFormat:@"%d", req];
  void (^done)(struct ps_client_result) = ^(struct ps_client_result r) {
    if (r.ok && r.bfstatus == PS_BF_OK) { self.restartRunner(); return; }   // the flag reached the byte: restart now
    char hint[200];
    snprintf(hint, sizeof hint, "%s", pane_boot_error((enum ps_bootflag_status)r.bfstatus));
    _bootStatus.stringValue = @(hint);
    _bootStatus.textColor = NSColor.systemRedColor;
    if (!self.autoConfirm) {   // surface the refusal as its own alert, not just the line under the section
      NSAlert *e = [[NSAlert alloc] init];
      e.messageText = @"启动请求被拒绝 / The restart request was refused";
      e.informativeText = @(hint);
      [e addButtonWithTitle:@"好 / OK"];
      [e runModal];
    }
  };
  if (self.synchronous) {
    struct ps_client_result r;
    t(@"bootflag-set", nil, value, &r);
    done(r);
    return;
  }
  [self setBusy:YES];
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    struct ps_client_result r;
    t(@"bootflag-set", nil, value, &r);
    dispatch_async(dispatch_get_main_queue(), ^{ done(r); });
  });
}

@end
