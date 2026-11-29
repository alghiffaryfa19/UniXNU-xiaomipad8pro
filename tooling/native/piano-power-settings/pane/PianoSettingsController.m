// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
#import "PianoSettingsController.h"

#ifdef PIANO_PS_HOST_TEST
#define PS_CLIENT_SERVICE getenv("PIANO_PS_SERVICE")   // the host tests' own Mach service; not in the installed build
#else
#define PS_CLIENT_SERVICE NULL                         // PS_SERVICE
#endif

@implementation PianoSettingsController {
  NSMutableArray<NSArray<NSButton *> *> *_radios;
  NSTextField *_status;
  NSButton *_lockScreen;
  NSView *_view;
}

- (instancetype)init
{
  if ((self = [super init])) {
    self.synchronous = NO;
    self.transport = ^int(NSString *op, NSString *key, NSString *value, struct ps_client_result *r) {
      return ps_client_call(PS_CLIENT_SERVICE, op.UTF8String, key.UTF8String, value.UTF8String, r);
    };
  }
  return self;
}

- (NSArray<NSArray<NSButton *> *> *)radios { return _radios; }
- (NSTextField *)statusField { return _status; }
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
  root.frame = NSMakeRect(0, 0, 560, 440);
  _view = root;
  return root;
}

- (void)setBusy:(BOOL)busy
{
  for (NSArray<NSButton *> *row in _radios)
    for (NSButton *b in row) b.enabled = !busy;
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

@end
