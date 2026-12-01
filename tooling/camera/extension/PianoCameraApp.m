// SPDX-License-Identifier: GPL-2.0-or-later
// PianoCamera.app: the host of PianoCamera's camera extension (docs/drivers/camera.md section 4.5.2). Its commands print to stdout
// (as root over the USB root shell, from piano-camera-sysext's boot job, or by the logged-in user):
//   /Applications/PianoCamera.app/Contents/MacOS/PianoCamera activate [SECONDS]    submit the activation request; wait for its
//        result (default 60 s); "needs user approval" means Settings › General › Login Items & Extensions › Camera Extensions
//   ... deactivate [SECONDS]                                                         the deactivation request
//   ... properties                                                                   the extension's state as sysextd has it
//   ... window                                                                       the status window described below
// Exit status: 0 completed (or the properties were read), 3 waiting for the user's approval, 1 failed, 2 usage.
// Opened as an app (Finder, Launchpad, `open -a PianoCamera`: LaunchServices starts it with no command and names it in
// __CFBundleIdentifier) it shows a small window instead of printing to a stdout nobody reads and exiting at once: the extension's
// state as sysextd has it, and buttons to activate it, to open the Camera Extensions settings and to open Photo Booth (the camera's
// picture). That is what a camera extension's container app is for in Apple's design; a command still never opens a window.
#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>
#import <SystemExtensions/SystemExtensions.h>

static NSString *const kExtension = @"com.unixnu.PianoCamera.Extension";

@interface Delegate : NSObject <OSSystemExtensionRequestDelegate>
@property(atomic) int status;
@property(atomic) BOOL done;
@end

@implementation Delegate
- (OSSystemExtensionReplacementAction)request:(OSSystemExtensionRequest *)request
                  actionForReplacingExtension:(OSSystemExtensionProperties *)existing
                                withExtension:(OSSystemExtensionProperties *)ext
{
  printf("PianoCamera: replacing version %s (%s) with %s (%s)\n", existing.bundleShortVersion.UTF8String, existing.bundleVersion.UTF8String,
         ext.bundleShortVersion.UTF8String, ext.bundleVersion.UTF8String);
  return OSSystemExtensionReplacementActionReplace;
}

- (void)requestNeedsUserApproval:(OSSystemExtensionRequest *)request
{
  printf("PianoCamera: the request needs the user's approval (Settings > General > Login Items & Extensions > Camera Extensions)\n");
  fflush(stdout);
  self.status = 3;
}

- (void)request:(OSSystemExtensionRequest *)request didFinishWithResult:(OSSystemExtensionRequestResult)result
{
  printf("PianoCamera: request finished: %s\n", result == OSSystemExtensionRequestCompleted ? "completed"
                                                 : result == OSSystemExtensionRequestWillCompleteAfterReboot ? "will complete after a reboot"
                                                                                                              : "unknown result");
  self.status = result == OSSystemExtensionRequestCompleted ? 0 : 4;
  self.done = YES;
}

- (void)request:(OSSystemExtensionRequest *)request didFailWithError:(NSError *)error
{
  printf("PianoCamera: request failed: %s %ld\n", error.domain.UTF8String, (long)error.code);
  self.status = 1;
  self.done = YES;
}

- (void)request:(OSSystemExtensionRequest *)request foundProperties:(NSArray<OSSystemExtensionProperties *> *)properties
{
  if (!properties.count) printf("PianoCamera: sysextd knows no %s\n", kExtension.UTF8String);
  for (OSSystemExtensionProperties *p in properties)
    printf("PianoCamera: %s %s (%s): enabled %d, awaiting approval %d, uninstalling %d\n", p.bundleIdentifier.UTF8String,
           p.bundleShortVersion.UTF8String, p.bundleVersion.UTF8String, p.isEnabled, p.isAwaitingUserApproval, p.isUninstalling);
  self.status = 0;
  self.done = YES;
}
@end

// The status window. PIANO_CAMERA_WINDOW_TEST=1 (the host check) prints the window's size and the first state line, then quits.
@interface Panel : NSObject <NSApplicationDelegate, OSSystemExtensionRequestDelegate>
@property(strong) NSWindow *window;
@property(strong) NSTextField *state;
@property(strong) NSButton *activate;
@property(strong) OSSystemExtensionRequest *request;
@end

@implementation Panel
- (void)show:(NSString *)text
{
  self.state.stringValue = text;
  printf("PianoCamera: %s\n", text.UTF8String);
  if (getenv("PIANO_CAMERA_WINDOW_TEST")) {
    printf("PianoCamera: window %.0fx%.0f visible %d\n", self.window.frame.size.width, self.window.frame.size.height, self.window.isVisible);
    [NSApp terminate:nil];
  }
}

- (void)submit:(OSSystemExtensionRequest *)request
{
  self.request = request;
  request.delegate = self;
  [OSSystemExtensionManager.sharedManager submitRequest:request];
}

- (void)readState
{
  [self submit:[OSSystemExtensionRequest propertiesRequestForExtension:kExtension queue:dispatch_get_main_queue()]];
}

- (void)activateExtension:(id)sender
{
  self.activate.enabled = NO;
  self.state.stringValue = @"Activating the camera extension…";
  [self submit:[OSSystemExtensionRequest activationRequestForExtension:kExtension queue:dispatch_get_main_queue()]];
}

- (void)openSettings:(id)sender
{
  [NSWorkspace.sharedWorkspace openURL:[NSURL URLWithString:@"x-apple.systempreferences:com.apple.LoginItems-Settings.extension"]];
}

- (void)openPhotoBooth:(id)sender
{
  [NSWorkspace.sharedWorkspace openApplicationAtURL:[NSURL fileURLWithPath:@"/System/Applications/Photo Booth.app"]
                                     configuration:[NSWorkspaceOpenConfiguration configuration]
                                 completionHandler:nil];
}

- (NSButton *)button:(NSString *)title action:(SEL)action
{
  NSButton *button = [NSButton buttonWithTitle:title target:self action:action];
  button.bezelStyle = NSBezelStyleRounded;
  return button;
}

- (void)applicationDidFinishLaunching:(NSNotification *)note
{
  NSTextField *title = [NSTextField labelWithString:@"Piano Camera"];
  title.font = [NSFont boldSystemFontOfSize:20];
  NSTextField *about = [NSTextField wrappingLabelWithString:@"The front and rear cameras of this tablet reach Photo Booth, FaceTime "
                                                             "and other apps through the Piano camera extension."];
  self.state = [NSTextField wrappingLabelWithString:@"Reading the camera extension's state…"];
  self.activate = [self button:@"Activate Extension" action:@selector(activateExtension:)];
  NSStackView *buttons = [NSStackView stackViewWithViews:@[
    self.activate, [self button:@"Camera Extension Settings…" action:@selector(openSettings:)],
    [self button:@"Open Photo Booth" action:@selector(openPhotoBooth:)]
  ]];
  NSStackView *column = [NSStackView stackViewWithViews:@[title, about, self.state, buttons]];
  column.orientation = NSUserInterfaceLayoutOrientationVertical;
  column.alignment = NSLayoutAttributeLeading;
  column.spacing = 14;
  column.edgeInsets = NSEdgeInsetsMake(20, 20, 20, 20);
  self.window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 560, 240)
                                            styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable
                                              backing:NSBackingStoreBuffered
                                                defer:NO];
  self.window.title = @"Piano Camera";
  self.window.releasedWhenClosed = NO;
  self.window.contentView = column;
  [self.window setContentSize:NSMakeSize(560, 240)];
  [self.window center];
  [self.window makeKeyAndOrderFront:nil];
  [NSApp activate];
  [self readState];
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)sender
{
  return YES;
}

- (OSSystemExtensionReplacementAction)request:(OSSystemExtensionRequest *)request
                  actionForReplacingExtension:(OSSystemExtensionProperties *)existing
                                withExtension:(OSSystemExtensionProperties *)ext
{
  return OSSystemExtensionReplacementActionReplace;
}

- (void)requestNeedsUserApproval:(OSSystemExtensionRequest *)request
{
  self.activate.enabled = YES;
  [self show:@"The extension waits for approval: Settings › General › Login Items & Extensions › Camera Extensions."];
}

- (void)request:(OSSystemExtensionRequest *)request didFinishWithResult:(OSSystemExtensionRequestResult)result
{
  self.activate.enabled = YES;
  if (result == OSSystemExtensionRequestCompleted) [self readState];
  else [self show:@"The extension will be active after a restart."];
}

- (void)request:(OSSystemExtensionRequest *)request didFailWithError:(NSError *)error
{
  self.activate.enabled = YES;
  [self show:[NSString stringWithFormat:@"The request failed: %@ %ld (%@).", error.domain, (long)error.code, error.localizedDescription]];
}

- (void)request:(OSSystemExtensionRequest *)request foundProperties:(NSArray<OSSystemExtensionProperties *> *)properties
{
  if (!properties.count) {
    [self show:@"The camera extension is not installed yet. Activate it to add the cameras."];
    return;
  }
  NSMutableArray<NSString *> *lines = [NSMutableArray array];
  for (OSSystemExtensionProperties *p in properties)
    [lines addObject:[NSString stringWithFormat:@"Camera extension %@ (%@): %@.", p.bundleShortVersion, p.bundleVersion,
                                                p.isUninstalling ? @"being removed" : p.isAwaitingUserApproval ? @"waiting for approval in Settings"
                                                                 : p.isEnabled ? @"active" : @"not active"]];
  [self show:[lines componentsJoinedByString:@"\n"]];
}
@end

// Whether LaunchServices started this app as an app: no command, and the launcher named this bundle. A shell that starts the binary
// passes its own __CFBundleIdentifier (Terminal's) or none (ssh, a boot job).
static BOOL openedAsApp(int argc)
{
  const char *launched = getenv("__CFBundleIdentifier");
  NSString *own = NSBundle.mainBundle.bundleIdentifier;
  return argc == 1 && launched && own && !strcmp(launched, own.UTF8String);
}

static int runWindow(void)
{
  NSApplication *app = NSApplication.sharedApplication;
  static Panel *panel;   // the application holds its delegate weakly
  panel = [[Panel alloc] init];
  app.delegate = panel;
  [app setActivationPolicy:NSApplicationActivationPolicyRegular];   // the bundle is LSUIElement for its commands' sake
  [app run];
  return 0;
}

int main(int argc, const char *argv[])
{
  @autoreleasepool {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (openedAsApp(argc) || (argc > 1 && !strcmp(argv[1], "window"))) return runWindow();
    const char *cmd = argc > 1 ? argv[1] : "properties";
    const double wait = argc > 2 ? atof(argv[2]) : 60;
    dispatch_queue_t q = dispatch_get_main_queue();
    OSSystemExtensionRequest *request = nil;
    if (!strcmp(cmd, "activate")) request = [OSSystemExtensionRequest activationRequestForExtension:kExtension queue:q];
    else if (!strcmp(cmd, "deactivate")) request = [OSSystemExtensionRequest deactivationRequestForExtension:kExtension queue:q];
    else if (!strcmp(cmd, "properties")) request = [OSSystemExtensionRequest propertiesRequestForExtension:kExtension queue:q];
    else {
      fprintf(stderr, "usage: PianoCamera activate|deactivate [SECONDS] | properties | window\n");
      return 2;
    }
    printf("PianoCamera: %s %s from %s (uid %d)\n", cmd, kExtension.UTF8String, NSBundle.mainBundle.bundlePath.UTF8String, getuid());
    Delegate *d = [[Delegate alloc] init];
    d.status = 1;
    request.delegate = d;
    [OSSystemExtensionManager.sharedManager submitRequest:request];
    NSDate *until = [NSDate dateWithTimeIntervalSinceNow:wait];
    while (!d.done && [until timeIntervalSinceNow] > 0)
      [[NSRunLoop mainRunLoop] runMode:NSDefaultRunLoopMode beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.25]];
    if (!d.done) printf("PianoCamera: no result within %.0f s%s\n", wait, d.status == 3 ? " (still waiting for the approval)" : "");
    return d.status;
  }
}
