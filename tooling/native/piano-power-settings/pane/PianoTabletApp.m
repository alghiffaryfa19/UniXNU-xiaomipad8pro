// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// PianoTabletSettings.app: the same view as the preference pane (PianoSettingsController) in a window, for a System Settings that does not
// host legacy panes. `PianoTabletSettings --check` prints the daemon's answer and exits (no window).
#import <Cocoa/Cocoa.h>
#import "PianoSettingsController.h"

@interface AppDelegate : NSObject <NSApplicationDelegate>
@end

@implementation AppDelegate {
  NSWindow *_window;
  PianoSettingsController *_controller;
}
- (void)applicationDidFinishLaunching:(NSNotification *)n
{
  (void)n;
  _controller = [[PianoSettingsController alloc] init];
  NSView *view = [_controller buildView];
  _window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 580, 460)
                                        styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable
                                          backing:NSBackingStoreBuffered
                                            defer:NO];
  _window.title = @"Cover & Power Button";
  _window.contentView = view;
  [_window center];
  [_window makeKeyAndOrderFront:nil];
  [_controller refresh];
}
- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)app
{
  (void)app;
  return YES;
}
@end

int main(int argc, char **argv)
{
  @autoreleasepool {
    if (argc == 2 && !strcmp(argv[1], "--check")) {
      struct ps_client_result r;
      #ifdef PIANO_PS_HOST_TEST
      const int rc = ps_client_call(getenv("PIANO_PS_SERVICE"), "get", NULL, NULL, &r);
#else
      const int rc = ps_client_call(NULL, "get", NULL, NULL, &r);
#endif
      char status[400];
      pane_status(&r, status, sizeof status);
      printf("%s\n", status);
      for (int k = 0; k < PS_NKEYS; ++k) printf("%s=%s\n", ps_key_names[k], r.value[k]);
      char boot[400];
      pane_boot_status(&r, boot, sizeof boot);
      printf("bootflag=%lld\nbootflag_line=%s\n", (long long)r.bootflag, boot);
      return rc ? 1 : 0;
    }
    NSApplication *app = NSApplication.sharedApplication;
    app.activationPolicy = NSApplicationActivationPolicyRegular;
    AppDelegate *d = [[AppDelegate alloc] init];
    app.delegate = d;
    [app activateIgnoringOtherApps:YES];
    [app run];
  }
  return 0;
}
