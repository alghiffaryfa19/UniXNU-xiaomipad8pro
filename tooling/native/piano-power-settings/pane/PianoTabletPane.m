// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// PianoTablet.prefPane: "Cover & Power Button" in System Settings (a legacy preference pane, shown at the bottom of the sidebar).
// Built with clang, no Xcode project; the view is PianoSettingsController's (shared with the fallback app).
#import <PreferencePanes/PreferencePanes.h>
#import "PianoSettingsController.h"

@interface PianoTabletPane : NSPreferencePane
@end

@implementation PianoTabletPane {
  PianoSettingsController *_controller;
}

- (NSView *)loadMainView
{
  _controller = [[PianoSettingsController alloc] init];
  NSView *view = [_controller buildView];
  [self setMainView:view];
  [self mainViewDidLoad];
  return view;
}

- (void)willSelect { [_controller refresh]; }

@end
