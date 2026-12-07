// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// piano-osk-watch: the cover-aware on-screen keyboard and floating touch button in Aqua
// (docs/attended-desktop.md "Login and the cover-aware on-screen keyboard"). The OSK is stock macOS's Assistive Control: the Aqua session shows
// it with com.apple.universalaccess virtualKeyboardOnOff + SystemAdministration's activateSettings -u and flips
// the live state through UniversalAccessCore's UAVirtualKeyboardSetEnabled (dlopen + dlsym,
// every lookup NULL-checked: the private symbol's absence degrades to the pref path, never crashes). The owner's ask
// (2026-12-03 00:12): no physical keyboard -> the soft keyboard opens by itself; or an always-available touch button.
// A physical keyboard is present when EITHER the Pogo cover's piano-keyboard-attached bit is 1 OR any external USB/BT
// HID keyboard (IOHIDDevice services with the GenericDesktop/Keyboard primary usage 0x01/0x06, our own stand-ins
// excluded by product name) is enumerated (OskPolicy.h is the state machine):
//   keyboard attaches -> virtualKeyboardOnOff=0 -> activateSettings -u (hide; UAVirtualKeyboardSetEnabled(0) at login)
//   keyboard detaches -> virtualKeyboardOnOff=1 -> activateSettings -u (show: touch is the only typing source)
//   boot without one  -> first observation 0 -> show
// The floating button (com.unixnu.piano oskFloatingButton, default on) is a translucent dark ⌨ pill at the
// screen's bottom-right, assistive-tech-high, all-spaces/stationary, never key (a tap cannot steal focus from a
// password field). The pill is open-only: a tap opens the OSK (also with a keyboard attached); a tap on an already
// open panel does nothing (owner spec 2026-12-06: without a hardware
// keyboard the OSK cannot be closed by the user; collapse-to-dot is the stock panel's minimize). The re-assert guard
// runs in both sessions: with no physical keyboard and the opt-out unset, a close of the panel (virtualKeyboardOnOff
// cleared) is re-asserted on the universalaccess change notification plus a one-shot ~1 s re-verify.
// Owner final spec 2026-12-06: a hardware keyboard edge collapses the full OSK to the dot (the pill stays on screen;
// a long press then offers a 132x44 pt "Close" target that hides the dot until the last keyboard goes); the last
// keyboard leaving brings the OSK back at once — expanded when a text field has the focus (Accessibility API; unknown,
// e.g. no Accessibility grant, counts as focused: never less than before), otherwise the dot — even after a dot close. Strictly event driven (K11 rule): PianoKeyboard's
// kIOMessageServicePropertyChange on the attach bit and IOHIDDevice first-match/terminated notifications only —
// no polling; the one-shot timer is just the inert log when the cover driver never appears. The owner's explicit
// opt-out wins over everything: com.unixnu.piano oskAutoToggle=false silences the auto show/hide so it never fights a
// manual choice (the button keeps working).
// r5u9c (2026-12-06 21:xx, pad1 r5u9b full OSK with the cover typing): the decided state is pushed to the live panel at
// agent start and on every session switch (unlock, switch back) even when the pref already matches; fail open: only a
// confirmed keyboard (cover link ok, or a real USB/BT HID keyboard) hides. The dot is a 64x64 pt target (56 pt visual)
// at the right edge inside NSScreen.visibleFrame (never over the Dock), draggable (the place is kept, clamped on screen
// changes); one tap reopens the full panel also when it is minimized to Apple's pill (Assistive Control off/on).
//
//   piano-osk-watch --run                     the Aqua LaunchAgent (oskLegacyRestart also enables the LoginWindow instance)
//   piano-osk-watch --check                   read only: every input and the next decision
//   piano-osk-watch --button                  the floating button alone (debugging at a real login window)
//   piano-osk-watch --loginwindow on|off|status   the login-window feature store via UANVRAM (UniversalAccessCore)
#import <Foundation/Foundation.h>
#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/hid/IOHIDKeys.h>
#include <IOKit/hid/IOHIDUsageTables.h>
#include <dlfcn.h>
#include <os/log.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "OskPolicy.h"

enum { kKextWaitMs = 300000, kLoginGuardIntervalS = 2, kLoginGuardMaxTicks = 15 };
static const CFTimeInterval kReverifyDelayS = 1.0;
static const CFTimeInterval kLongPressS = 0.6, kConfirmS = 4.0;   // the dot's long press and its close target's lifetime
static const CGFloat kPillW = OSK_DOT_SIZE, kPillH = OSK_DOT_SIZE, kConfirmW = 132;   // a 64x64 pt hit area (owner 12-06 21:3x)
static const CFTimeInterval kReopenGapS = 0.35;   // a dot tap on a minimized/open panel: off, then on again after this gap
static const char *const kActivatePath = "/System/Library/PrivateFrameworks/SystemAdministration.framework/Resources/activateSettings";
static const char *const kUACPath =
    "/System/Library/PrivateFrameworks/UniversalAccess.framework/Versions/A/Frameworks/UniversalAccessCore.framework/UniversalAccessCore";
static const char *const kUACFallbackPath =
    "/System/Library/PrivateFrameworks/UniversalAccessCore.framework/UniversalAccessCore";
static NSString *const kUAKey = @"virtualKeyboardOnOff";
static NSString *const kUADomain = @"com.apple.universalaccess";
static NSString *const kOwnKey = @"oskAutoToggle";
static NSString *const kButtonKey = @"oskFloatingButton";
static NSString *const kOwnDomain = @"com.unixnu.piano";
// The login-window feature id of the Accessibility Keyboard (libUAPreferences' feature.virtualKeyboard; the store
// UANVRAM mirrors to NVRAM). Best-effort: absent private symbols degrade with a printed status, never a crash.
static NSString *const kLoginwindowFeature = @"virtualKeyboard";

static os_log_t gLog;
static io_service_t gKeyboard;
static io_object_t gInterest;
static IONotificationPortRef gPort;
static CFRunLoopTimerRef gInertTimer;
static CFRunLoopTimerRef gLoginGuardTimer;
static CFRunLoopTimerRef gReverifyTimer;   // Aqua: one-shot, re-armed per notification/show; never a polling loop
static unsigned gLoginGuardTicks;
static id gUADistObserver;
static int gPrevPhysical = -1;      // the combined presence last acted on, -1 before the first observation
static int gExternal = -1;          // external HID keyboards counted, -1 until the first enumeration
static int gLoginwindow = -1;       // 1 at the login window / lock screen, 0 in the Aqua session, -1 unresolved
static int gPinned;                 // a dot tap opened the OSK (logged; cleared by the next keyboard edge, no longer exempts it)
static int gUserHid;                // set only by an older binary's toggle-off tap; the open-only pill never sets it (kept for the guard)
static int gDotDismissed;           // the user closed the dot (allowed only while a hardware keyboard is attached)
static int gDotOnly;                // the last keyboard left with no text field focused: the dot, not the full panel
static int gConfirmClose;           // the dot shows its "Close" target after a long press
static int gPressInConfirm;         // the current press began on the close target
static CFRunLoopTimerRef gPressTimer, gConfirmTimer;
static unsigned gToggles;
static NSWindow *gButton;
static uint64_t gStartMs;
static int gExitStatus;
static BOOL gLegacyRestart, gProvisionSession;
static int gForceApply;              // the next evaluate re-applies the live panel state (agent start, session switch)
static BOOL gDotPlaced;              // the user dragged the dot: keep its place
static NSPoint gDotOrigin;
static NSPoint gPressStart, gPressWindowOrigin;
static BOOL gDragging;
static CFRunLoopTimerRef gReopenTimer;
static id gWsActiveObserver, gUnlockObserver;

static uint64_t nowMs(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000; }

// A boolean or an integer 0/1 both read as 0/1; anything else (missing, malformed) is -1: never guess.
static int switchValue(CFTypeRef v)
{
  int on = -1;
  if (v && CFGetTypeID(v) == CFBooleanGetTypeID()) on = CFBooleanGetValue((CFBooleanRef)v);
  else if (v && CFGetTypeID(v) == CFNumberGetTypeID()) {
    int64_t n = 0;
    if (CFNumberGetValue((CFNumberRef)v, kCFNumberSInt64Type, &n) && (n == 0 || n == 1)) on = (int)n;
  }
  return on;
}

static int boolPref(NSString *domain, NSString *key)
{
  CFTypeRef v = CFPreferencesCopyAppValue((__bridge CFStringRef)key, (__bridge CFStringRef)domain);
  const int value = switchValue(v);
  if (v) CFRelease(v);
  return value;
}

static int uaPref(void) { return boolPref(kUADomain, kUAKey); }

// The opt-out defaults to on (the agent acts); any true value of oskAutoToggle=false turns it off.
static int autoToggleEnabled(void) { return boolPref(kOwnDomain, kOwnKey) != 0; }

// The floating button defaults to on; com.unixnu.piano oskFloatingButton=false removes it.
static int floatButtonEnabled(void) { return boolPref(kOwnDomain, kButtonKey) != 0; }

static void setBoolPref(NSString *domain, NSString *key, int on)
{
  CFPreferencesSetValue((__bridge CFStringRef)key, on ? kCFBooleanTrue : kCFBooleanFalse, (__bridge CFStringRef)domain,
                        kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
}

static void activateSettings(void)
{
  if (access(kActivatePath, X_OK) != 0) {
    os_log_error(gLog, "activateSettings missing at %s", kActivatePath);
    return;
  }
  char command[256];
  snprintf(command, sizeof command, "%s -u >/dev/null 2>&1", kActivatePath);   // a constant path, no shell input
  const int rc = system(command);
  if (rc != 0) os_log_error(gLog, "activateSettings -u exited %#x", rc);
}

// The live-state flip through UniversalAccessCore's UAVirtualKeyboardSetEnabled (REA 2b): at the login window the user
// default alone does not reach the panel (Gate A), this does — once the login-window feature is provisioned. The symbol
// may be absent on some builds: every lookup is NULL-checked and the failure only logs, never crashes.
// The call itself passes all four arguments the 27.3 function reads (see the typedef below).
static void *gUAC;
static void *openUAC(void)
{
  if (!gUAC) gUAC = dlopen(kUACPath, RTLD_LAZY);
  if (!gUAC) gUAC = dlopen(kUACFallbackPath, RTLD_LAZY);
  return gUAC;
}

static int uaSetVirtualKeyboardEnabled(int on)
{
  if (!openUAC()) {
    os_log_error(gLog, "UniversalAccessCore dlopen failed: %{public}s", dlerror() ?: "unknown");
    return -1;
  }
  // 27.3 declares it with four integer arguments: the second picks the enable branch and is stored into a second
  // Universal Access preference, the third and fourth gate two optional routines. A one-argument call handed it whatever
  // dlsym had left in x1-x3 at every show, hide and reopen, so every argument is explicit: 1 reproduces the usual branch,
  // 0 and 0 skip the optional routines.
  typedef void (*UAVkSetEnabled)(int, int, int, int);
  UAVkSetEnabled fn = (UAVkSetEnabled)dlsym(gUAC, "UAVirtualKeyboardSetEnabled");
  if (!fn) {
    os_log_error(gLog, "UAVirtualKeyboardSetEnabled absent in UniversalAccessCore");
    return -1;
  }
  fn(on ? 1 : 0, 1, 0, 0);
  os_log(gLog, "UAVirtualKeyboardSetEnabled(%{public}s) applied", on ? "YES" : "NO");
  return 0;
}

// The login-window feature store through UANVRAM (REA 2b: what System Settings' Login Window Accessibility Options
// writes, mirrored to NVRAM). On macOS 27.3 enabledLoginWindowFeatures is an NSSet * (not NSArray *) and UANVRAM
// exposes +shared; handle both NSSet and NSArray cleanly and never throw on unexpected types.
@interface UANVRAMShim : NSObject
+ (id)shared;
- (id)enabledLoginWindowFeatures;
- (void)setEnabledLoginWindowFeatures:(id)features;
@end

// status: 0 set (or already so), 1 the class/symbol was absent, 2 the call failed. Feature list logged either way.
// on -1 is a read-only status: the current list comes back through *featuresOut.
static int loginwindowFeaturesSet(int on, NSArray **featuresOut)
{
  if (!openUAC()) {
    os_log_error(gLog, "UniversalAccessCore dlopen failed: %{public}s", dlerror() ?: "unknown");
    return 1;
  }
  Class cls = NSClassFromString(@"UANVRAM");
  if (!cls || ![cls instancesRespondToSelector:@selector(enabledLoginWindowFeatures)] ||
      (on >= 0 && ![cls instancesRespondToSelector:@selector(setEnabledLoginWindowFeatures:)])) {
    os_log_error(gLog, "UANVRAM absent in UniversalAccessCore or lacks the login-window feature selectors");
    return 1;
  }
  id store = [cls respondsToSelector:@selector(shared)] ? [cls performSelector:@selector(shared)] : [[cls alloc] init];
  if (!store) {
    os_log_error(gLog, "UANVRAM did not instantiate");
    return 1;
  }
  UANVRAMShim *nvram = store;
  id cur = nil;
  @try {
    cur = [nvram enabledLoginWindowFeatures];
  } @catch (NSException *e) {
    os_log_error(gLog, "enabledLoginWindowFeatures failed: %{public}@", e);
    return 2;
  }
  const BOOL expectArray = [cur isKindOfClass:[NSArray class]];
  NSMutableArray *want = [NSMutableArray array];
  if ([cur isKindOfClass:[NSSet class]]) [want addObjectsFromArray:[(NSSet *)cur allObjects]];
  else if (expectArray) [want addObjectsFromArray:(NSArray *)cur];
  if (on >= 0) {
    const BOOL has = [want containsObject:kLoginwindowFeature];
    if (on && !has) [want addObject:kLoginwindowFeature];
    if (!on && has) [want removeObject:kLoginwindowFeature];
    id payload = expectArray ? (id)want : (id)[NSSet setWithArray:want];
    @try {
      [nvram setEnabledLoginWindowFeatures:payload];
    } @catch (NSException *e) {
      os_log_error(gLog, "setEnabledLoginWindowFeatures failed: %{public}@", e);
      return 2;
    }
    os_log(gLog, "login-window features %{public}@ -> %{public}@ (via UANVRAM)", has ? @"with virtualKeyboard" : @"without virtualKeyboard", want);
  }
  if (featuresOut) *featuresOut = want;
  return 0;
}

// The console owner decides the store: at the login window the agent runs as root (loginwindow itself); in the Aqua
// session as the user. osk_session_loginwindow treats an unresolved name as the login window (the conservative branch).
static void resolveSession(void)
{
  char name[64];
  if (getuid() == 0) strlcpy(name, "root", sizeof name);
  else {
    struct passwd *pw = getpwuid(getuid());
    strlcpy(name, pw && pw->pw_name ? pw->pw_name : "", sizeof name);
  }
  gLoginwindow = osk_session_loginwindow(name);
  os_log(gLog, "session %{public}s (%{public}s owner)", gLoginwindow ? "loginwindow" : "aqua", name);
}

static int attachedValue(io_service_t s)
{
  CFTypeRef v = s ? IORegistryEntryCreateCFProperty(s, CFSTR("piano-keyboard-attached"), kCFAllocatorDefault, 0) : NULL;
  const int value = switchValue(v);
  if (v) CFRelease(v);
  return value;
}

static void stopDaemon(int status)
{
  gExitStatus = status;
  if (NSApp) {   // the AppKit event loop ([NSApp run]) only leaves after an explicit stop plus a wake event it can dispatch
    [NSApp stop:nil];
    NSEvent *wake = [NSEvent otherEventWithType:NSEventTypeApplicationDefined location:NSZeroPoint modifierFlags:0 timestamp:0
                                   windowNumber:0 context:nil subtype:0 data1:0 data2:0];
    [NSApp postEvent:wake atStart:YES];
  }
  CFRunLoopStop(CFRunLoopGetMain());
}

// Whether a text input has the system-wide focus (Accessibility API): 1 yes, 0 nothing or a non-text element focused,
// -1 unknown (not trusted for Accessibility, AX error or timeout). Callers treat -1 like 1 (show the full panel).
static int textFieldFocused(void)
{
  if (!AXIsProcessTrusted()) return -1;
  AXUIElementRef sys = AXUIElementCreateSystemWide();
  if (!sys) return -1;
  AXUIElementSetMessagingTimeout(sys, 0.25f);
  CFTypeRef focused = NULL;
  const AXError e = AXUIElementCopyAttributeValue(sys, kAXFocusedUIElementAttribute, &focused);
  CFRelease(sys);
  if (e == kAXErrorNoValue || (e == kAXErrorSuccess && !focused)) return 0;
  if (e != kAXErrorSuccess) return -1;
  CFTypeRef role = NULL;
  int text = 0;
  if (CFGetTypeID(focused) == AXUIElementGetTypeID() &&
      AXUIElementCopyAttributeValue((AXUIElementRef)focused, kAXRoleAttribute, &role) == kAXErrorSuccess && role &&
      CFGetTypeID(role) == CFStringGetTypeID())
    text = CFEqual(role, kAXTextFieldRole) || CFEqual(role, kAXTextAreaRole) || CFEqual(role, kAXComboBoxRole) ||
           CFEqual(role, CFSTR("AXSearchField"));
  if (role) CFRelease(role);
  CFRelease(focused);
  return text;
}

// ---- the floating touch button (REA 2c) -----------------------------------------------------------------------------------------------------

static void buttonTapped(void);
static void raiseButton(void);
static int countKeyboardHIDs(void);
static void pillPress(void);
static void pillRelease(void);
static void pillDragBegan(void);
static void pillDragEnded(void);

@interface OskButtonPanel : NSPanel
@end
@implementation OskButtonPanel
// Never key, never main: a PianoTouch tap must not steal focus from the login window's password field or an app's text
// field. The panel is also constructed with NSWindowStyleMaskNonactivatingPanel (createButton) so the click never even
// activates this agent — canBecomeKeyWindow=NO alone does not prevent application activation.
- (BOOL)canBecomeKeyWindow { return NO; }
- (BOOL)canBecomeMainWindow { return NO; }
@end

@interface OskPillView : NSView
@end
@implementation OskPillView
- (void)drawRect:(NSRect)dirty
{
  (void)dirty;
  // The dot: a 56 pt circle centred in the 64x64 hit area; the close target: the whole widened rect.
  const CGFloat inset = gConfirmClose ? 2 : (OSK_DOT_SIZE - OSK_DOT_VISUAL) / 2.0;
  const NSRect body = NSInsetRect(self.bounds, inset, inset);
  NSBezierPath *pill = gConfirmClose ? [NSBezierPath bezierPathWithRoundedRect:body xRadius:18 yRadius:18]
                                     : [NSBezierPath bezierPathWithOvalInRect:body];
  if (gConfirmClose) [[NSColor colorWithCalibratedRed:0.75 green:0.12 blue:0.12 alpha:0.92] setFill];
  else [[NSColor colorWithCalibratedWhite:0.07 alpha:0.60] setFill];
  [pill fill];
  [[NSColor colorWithCalibratedWhite:1.0 alpha:0.25] setStroke];
  [pill setLineWidth:1];
  [pill stroke];
  NSMutableParagraphStyle *style = [NSMutableParagraphStyle new];
  style.alignment = NSTextAlignmentCenter;
  NSDictionary *attrs = @{NSFontAttributeName: [NSFont systemFontOfSize:gConfirmClose ? 19 : 26 weight:NSFontWeightMedium],
                          NSForegroundColorAttributeName: [NSColor colorWithCalibratedWhite:0.96 alpha:0.92],
                          NSParagraphStyleAttributeName: style};
  NSString *glyph = gConfirmClose ? @"✕ Close" : @"⌨";
  const NSSize sz = [glyph sizeWithAttributes:attrs];
  [glyph drawAtPoint:NSMakePoint((self.bounds.size.width - sz.width) / 2, (self.bounds.size.height - sz.height) / 2) withAttributes:attrs];
}
- (BOOL)acceptsFirstMouse:(NSEvent *)event
{
  (void)event;
  return YES;   // the first click acts (a tap at the login window must not be swallowed by activation)
}
- (BOOL)isOpaque { return NO; }
- (void)mouseDown:(NSEvent *)event
{
  (void)event;
  gPressStart = NSEvent.mouseLocation;
  gPressWindowOrigin = self.window.frame.origin;
  gDragging = NO;
  pillPress();
}
- (void)mouseDragged:(NSEvent *)event
{
  (void)event;
  const NSPoint p = NSEvent.mouseLocation;
  const CGFloat dx = p.x - gPressStart.x, dy = p.y - gPressStart.y;
  if (!gDragging && osk_is_tap(dx, dy)) return;
  if (!gDragging) pillDragBegan();
  gDragging = YES;
  [self.window setFrameOrigin:NSMakePoint(gPressWindowOrigin.x + dx, gPressWindowOrigin.y + dy)];
}
- (void)mouseUp:(NSEvent *)event
{
  (void)event;
  if (gDragging) {
    gDragging = NO;
    pillDragEnded();
    return;
  }
  pillRelease();
}
@end

static BOOL applyOsk(int on, BOOL provision);

// Open-only (owner spec 2026-12-06): a tap on a closed panel opens it and pins it open for the session (an attach edge
// then leaves the panel alone); a tap while the panel is open changes nothing — the pill is never a close control.
static void stopTimer(CFRunLoopTimerRef *t);
static CFRunLoopTimerRef oneShot(CFTimeInterval s, void (^fire)(void));
static int uaSetVirtualKeyboardEnabled(int on);

static void buttonTapped(void)
{
  if (gLoginwindow < 0) resolveSession();
  if (uaPref() == 1) {
    // Open but minimized to Apple's small pill (minimize keeps virtualKeyboardOnOff=1), or open behind other windows:
    // one tap on our dot brings the full panel back by restarting Assistive Control (off, then on after a short gap).
    // Never a close: the panel is on again within kReopenGapS, and the guard re-asserts it if the off sticks.
    if (gReopenTimer) return;   // a reopen is already in flight
    gPinned = 1;
    gDotOnly = 0;
    os_log(gLog, "button tap: panel open/minimized -> reopen (Assistive Control off/on)");
    uaSetVirtualKeyboardEnabled(0);
    gReopenTimer = oneShot(kReopenGapS, ^{
      stopTimer(&gReopenTimer);
      if (uaSetVirtualKeyboardEnabled(1) != 0 && !gLoginwindow) {
        char cmd[160];
        snprintf(cmd, sizeof cmd, "/bin/launchctl kickstart gui/%u/com.apple.AssistiveControl >/dev/null 2>&1", (unsigned)getuid());
        (void)system(cmd);
      }
      if (uaPref() != 1) applyOsk(1, NO);
      if (gButton && gButton.isVisible) [gButton orderFrontRegardless];
    });
    return;
  }
  gPinned = 1;
  gUserHid = 0;
  gDotOnly = 0;
  applyOsk(1, NO);
  os_log(gLog, "button tap: virtualKeyboardOnOff=1 (pinned this session)");
}

// The dot is always there once the first observation is in; only a user close with a keyboard attached removes it.
static int dotWanted(void) { return floatButtonEnabled() && gPrevPhysical >= 0 && !(gDotDismissed && gPrevPhysical == 1); }

static void placeButton(void);
static void updateButton(void)
{
  if (!gButton) return;
  const int want = dotWanted();
  if ((BOOL)want == [gButton isVisible]) return;
  if (want) {
    placeButton();
    [gButton orderFrontRegardless];   // above the login shield regardless of what is frontmost
    os_log(gLog, "floating button shown (physical %{public}s, pinned %{public}s)", gPrevPhysical ? "yes" : "no", gPinned ? "yes" : "no");
  } else {
    [gButton orderOut:nil];
    os_log(gLog, "floating button hidden (physical %{public}s, pinned %{public}s)", gPrevPhysical ? "yes" : "no", gPinned ? "yes" : "no");
  }
}

// The dot's place: the home spot inside NSScreen.visibleFrame (never over the Dock or the menu bar), or where the user
// dragged it, clamped into the visible frame again (a Dock / resolution / rotation change can shrink it).
static void placeButton(void)
{
  if (!gButton) return;
  {
    NSScreen *screen = NSScreen.mainScreen ?: NSScreen.screens.firstObject;
    if (screen) {
      const NSRect vf = screen.visibleFrame;
      const struct osk_rect visible = {vf.origin.x, vf.origin.y, vf.size.width, vf.size.height};
      const NSRect f = gButton.frame;
      struct osk_rect r = gDotPlaced ? (struct osk_rect){gDotOrigin.x, gDotOrigin.y, f.size.width, f.size.height}
                                     : osk_dot_home(visible, f.size.width, f.size.height);
      r = osk_dot_clamp(r, visible);
      [gButton setFrameOrigin:NSMakePoint(r.x, r.y)];
    }
  }
}

static void stopTimer(CFRunLoopTimerRef *t)
{
  if (!*t) return;
  CFRunLoopTimerInvalidate(*t);
  CFRelease(*t);
  *t = NULL;
}

static CFRunLoopTimerRef oneShot(CFTimeInterval s, void (^fire)(void))
{
  CFRunLoopTimerRef t = CFRunLoopTimerCreateWithHandler(kCFAllocatorDefault, CFAbsoluteTimeGetCurrent() + s, 0, 0, 0,
                                                        ^(CFRunLoopTimerRef timer) {
                                                          (void)timer;
                                                          @autoreleasepool { fire(); }
                                                        });
  if (t) CFRunLoopAddTimer(CFRunLoopGetMain(), t, kCFRunLoopCommonModes);
  return t;
}

// The close target: the pill widens leftwards (right edge kept) to a red 132x44 pt "✕ Close" for kConfirmS.
static void setConfirm(int on)
{
  stopTimer(&gConfirmTimer);
  if (gConfirmClose != on && gButton) {
    const NSRect f = gButton.frame;
    const CGFloat w = on ? kConfirmW : kPillW;
    [gButton setFrame:NSMakeRect(NSMaxX(f) - w, f.origin.y, w, kPillH) display:YES];
    gButton.contentView.needsDisplay = YES;
  }
  gConfirmClose = on;
  if (on) gConfirmTimer = oneShot(kConfirmS, ^{ setConfirm(0); });
}

static void dismissDot(void)
{
  setConfirm(0);
  if (gPrevPhysical != 1) {
    os_log(gLog, "dot close refused (no hardware keyboard)");
    return;
  }
  gDotDismissed = 1;
  os_log(gLog, "dot closed by the user (hardware keyboard attached; it returns when the last keyboard goes)");
  updateButton();
}

// A long press: with a hardware keyboard the close target appears; without one the dot cannot be closed, so the
// press counts as a tap (open the panel).
static void pillLongPress(void)
{
  stopTimer(&gPressTimer);
  if (gPrevPhysical == 1) {
    os_log(gLog, "long press: close target shown");
    setConfirm(1);
  } else {
    os_log(gLog, "long press: dot close disabled (no hardware keyboard) -> open");
    buttonTapped();
  }
}

static void pillPress(void)
{
  gPressInConfirm = gConfirmClose;
  stopTimer(&gPressTimer);
  if (!gPressInConfirm) gPressTimer = oneShot(kLongPressS, ^{ pillLongPress(); });
}

// A release before the long-press time is a tap; a release that ends a long press does nothing; a press that began on
// the close target closes the dot.
static void pillRelease(void)
{
  if (gPressInConfirm) {
    gPressInConfirm = 0;
    if (gConfirmClose) dismissDot();
    return;
  }
  if (gPressTimer) {
    stopTimer(&gPressTimer);
    buttonTapped();
  }
}

static void pillDragBegan(void)
{
  stopTimer(&gPressTimer);   // a drag is never a tap or a long press
  gPressInConfirm = 0;
  if (gConfirmClose) setConfirm(0);
}

static void pillDragEnded(void)
{
  if (!gButton) return;
  NSScreen *screen = gButton.screen ?: NSScreen.mainScreen ?: NSScreen.screens.firstObject;
  NSRect f = gButton.frame;
  if (screen) {
    const NSRect vf = screen.visibleFrame;
    const struct osk_rect r = osk_dot_clamp((struct osk_rect){f.origin.x, f.origin.y, f.size.width, f.size.height},
                                            (struct osk_rect){vf.origin.x, vf.origin.y, vf.size.width, vf.size.height});
    f.origin = NSMakePoint(r.x, r.y);
    [gButton setFrameOrigin:f.origin];
  }
  gDotPlaced = YES;
  gDotOrigin = f.origin;
  os_log(gLog, "floating button dragged to %.0f,%.0f", f.origin.x, f.origin.y);
}

static void raiseButton(void)
{
  if (gButton && gButton.isVisible) [gButton orderFrontRegardless];   // stay above the keyboard panel / its minimized pill
}

static void createButton(void)
{
  const NSRect frame = NSMakeRect(0, 0, kPillW, kPillH);   // 64x64 pt hit area, 56 pt visual dot
  // NSPanel + NSWindowStyleMaskNonactivatingPanel: the tap must not activate piano-osk-watch or take the typing focus
  // from SecurityAgent / a password field, and the pill must survive the login shield taking key status.
  OskButtonPanel *window = [[OskButtonPanel alloc] initWithContentRect:frame
                                                               styleMask:NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel
                                                                 backing:NSBackingStoreBuffered
                                                                   defer:NO];
  window.becomesKeyOnlyIfNeeded = YES;
  window.hidesOnDeactivate = NO;   // the login shield deactivating this accessory app must not take the pill away
  window.level = CGWindowLevelForKey(kCGAssistiveTechHighWindowLevelKey);
  window.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorStationary |
                              NSWindowCollectionBehaviorFullScreenAuxiliary;
  window.opaque = NO;
  window.backgroundColor = [NSColor clearColor];
  window.hasShadow = NO;
  window.releasedWhenClosed = NO;
  window.contentView = [[OskPillView alloc] initWithFrame:frame];
  gButton = window;
}

// ---- the decision and its application -------------------------------------------------------------------------------------------------------

// The one place that changes the OSK: the Aqua store (the user default + the immediate apply) and, at the login window
// or lock screen, the live-state flip (Gate A/B of the REA: the user default alone never reaches the login panel).
static BOOL applyOsk(int on, BOOL provision)
{
  const BOOL changeKeyboard = gLegacyRestart || uaPref() != on;
  const BOOL changeDwell = provision && boolPref(kUADomain, @"dwellEnabled") != 0;
  if (changeKeyboard) setBoolPref(kUADomain, kUAKey, on);
  if (changeDwell) setBoolPref(kUADomain, @"dwellEnabled", 0);
  BOOL saved = YES;
  if (changeKeyboard || changeDwell) {
    saved = CFPreferencesAppSynchronize((__bridge CFStringRef)kUADomain);
  }
  if (provision && saved && uaPref() == on && boolPref(kUADomain, @"dwellEnabled") == 0) {
    setBoolPref(kOwnDomain, @"oskSessionProvisioned", 1);
    gProvisionSession = !CFPreferencesAppSynchronize((__bridge CFStringRef)kOwnDomain);
  }
  if (!changeKeyboard) return NO;
  activateSettings();
  if (gLoginwindow < 0) resolveSession();
  // On macOS 27.3, activateSettings -u alone does not spawn/terminate Assistive Control in Aqua either:
  // call UAVirtualKeyboardSetEnabled in BOTH sessions, falling back to launchctl kickstart/kill if absent.
  if (uaSetVirtualKeyboardEnabled(on) != 0) {
    if (gLoginwindow) {
      os_log_error(gLog, "login-window apply degraded to the pref path (the feature must still be provisioned: see --loginwindow)");
    } else {
      char cmd[160];
      if (on) snprintf(cmd, sizeof cmd, "/bin/launchctl kickstart gui/%u/com.apple.AssistiveControl >/dev/null 2>&1", (unsigned)getuid());
      else snprintf(cmd, sizeof cmd, "/bin/launchctl kill SIGTERM gui/%u/com.apple.AssistiveControl >/dev/null 2>&1", (unsigned)getuid());
      (void)system(cmd);
    }
  }
  return YES;
}

// The re-assert guard, both sessions. LoginWindow: macOS 27.3's universalaccessd resets com.apple.universalaccess
// (virtualKeyboardOnOff=0) ~8 s after LoginWindow launches (including after a WindowServer restart), killing Assistive
// Control right after our initial applyOsk(1). Aqua (owner spec 2026-12-06): the panel's close button (confirm dialog),
// the input menu and System Settings all clear the same pref; without a hardware keyboard the OSK must come back.
// Re-assert when no physical keyboard is attached, the opt-out (oskAutoToggle=false) is unset and no older binary's
// pill tap hid it. Minimize-to-dot keeps virtualKeyboardOnOff=1, so the guard never fights a collapse.
static void guardCheck(const char *why)
{
  if (gPrevPhysical != 0 || gUserHid || !autoToggleEnabled()) return;
  CFPreferencesAppSynchronize((__bridge CFStringRef)kUADomain);
  const int pref = uaPref();
  if (gDotOnly && pref == 1) gDotOnly = 0;   // the full panel came up (dot tap, text field): from now on it stays
  if (pref != 1 && !gDotOnly) {
    os_log(gLog, "%{public}s guard (%{public}s): virtualKeyboardOnOff cleared -> re-asserting OSK", gLoginwindow == 1 ? "loginwindow" : "aqua", why);
    applyOsk(1, NO);
  }
  updateButton();
}

static void cancelReverify(void)
{
  if (!gReverifyTimer) return;
  CFRunLoopTimerInvalidate(gReverifyTimer);
  CFRelease(gReverifyTimer);
  gReverifyTimer = NULL;
}

// Aqua only: universalaccessd writes the pref asynchronously, so a notification (or our own show) is re-checked once
// ~1 s later. One pending timer at most; a new trigger pushes its fire date. Not a polling loop: it fires once and ends.
static void armReverify(void)
{
  if (gLoginwindow != 0) return;   // the login window keeps its settle ticks unchanged
  const CFAbsoluteTime when = CFAbsoluteTimeGetCurrent() + kReverifyDelayS;
  if (gReverifyTimer && CFRunLoopTimerIsValid(gReverifyTimer)) {
    CFRunLoopTimerSetNextFireDate(gReverifyTimer, when);
    return;
  }
  cancelReverify();
  gReverifyTimer = CFRunLoopTimerCreateWithHandler(kCFAllocatorDefault, when, 0, 0, 0, ^(CFRunLoopTimerRef timer) {
    (void)timer;
    @autoreleasepool {
      cancelReverify();
      guardCheck("reverify-1s");
    }
  });
  if (gReverifyTimer) CFRunLoopAddTimer(CFRunLoopGetMain(), gReverifyTimer, kCFRunLoopDefaultMode);
}

static void uaSettingsChanged(void)
{
  guardCheck("ua-settings-changed");
  armReverify();
  raiseButton();
}

static void startGuard(void)
{
  if (gLoginwindow < 0) resolveSession();
  if (!gUADistObserver) {
    gUADistObserver = [[NSDistributedNotificationCenter defaultCenter]
        addObserverForName:@"UniversalAccessDomainAssistiveControlSettingsDidChangeNotification"
                    object:nil
                     queue:[NSOperationQueue mainQueue]
                usingBlock:^(NSNotification *n) {
                  (void)n;
                  uaSettingsChanged();
                }];
  }
  if (gLoginwindow != 1) return;   // the 2 s x 15 settle ticks stay loginwindow-only (Aqua is event-driven)
  if (!gLoginGuardTimer) {
    gLoginGuardTicks = 0;
    gLoginGuardTimer = CFRunLoopTimerCreateWithHandler(
        kCFAllocatorDefault, CFAbsoluteTimeGetCurrent() + kLoginGuardIntervalS, kLoginGuardIntervalS, 0, 0,
        ^(CFRunLoopTimerRef timer) {
          (void)timer;
          @autoreleasepool {
            guardCheck("settle-tick");
            if (++gLoginGuardTicks >= kLoginGuardMaxTicks && gLoginGuardTimer) {
              CFRunLoopTimerInvalidate(gLoginGuardTimer);
              CFRelease(gLoginGuardTimer);
              gLoginGuardTimer = NULL;
            }
          }
        });
    if (gLoginGuardTimer) CFRunLoopAddTimer(CFRunLoopGetMain(), gLoginGuardTimer, kCFRunLoopDefaultMode);
  }
}

// The live panel state without a preference edge (r5u9c, pad1 r5u9b: the full OSK stayed up with the cover attached):
// the stored pref can already match while the panel itself does not (a panel left up by the login window, by
// universalaccessd at login, or across a lock/unlock). At agent start and on every session switch the decided state is
// pushed to Assistive Control directly. Fail open (owner 21:4x): only a confirmed physical keyboard ever hides.
static void liveApply(int on, const char *why)
{
  if (uaPref() != on) {
    applyOsk(on, NO);
    os_log(gLog, "%{public}s: virtualKeyboardOnOff -> %d (pref edge)", why, on);
    return;
  }
  if (uaSetVirtualKeyboardEnabled(on) != 0 && on && !gLoginwindow) {
    char cmd[160];
    snprintf(cmd, sizeof cmd, "/bin/launchctl kickstart gui/%u/com.apple.AssistiveControl >/dev/null 2>&1", (unsigned)getuid());
    (void)system(cmd);
  }
  os_log(gLog, "%{public}s: live panel state re-applied (%{public}s)", why, on ? "shown" : "hidden");
}

static void evaluate(void)
{
  if (gLoginwindow < 0) resolveSession();
  const int pogo = gKeyboard ? attachedValue(gKeyboard) : -1;
  const int physical = osk_physical_present(pogo, gExternal);
  if (physical < 0) return;   // the HID enumeration has not completed: never guess
  const int enabled = autoToggleEnabled();
  const int force = gForceApply;
  gForceApply = 0;
  // No pin exemption any more (owner final spec): a keyboard edge always collapses the panel to the dot.
  const enum osk_action action = osk_decide_ex(physical, gPrevPhysical, enabled, 0);
  if (physical != gPrevPhysical) {
    const int first = gPrevPhysical < 0;
    gDotDismissed = 0;   // attach: the dot is shown afresh; detach: it comes back even after a dot close
    gDotOnly = 0;
    gPinned = 0;
    setConfirm(0);
    int focus = 1;
    if (action == OSK_SHOW && gPrevPhysical == 1 && gLoginwindow == 0) focus = textFieldFocused();
    if (action == OSK_SHOW && focus == 0) {
      gUserHid = 0;
      gDotOnly = 1;
      if (gProvisionSession) applyOsk(uaPref() == 1, YES);   // provisioning only: never changes the panel state
      os_log(gLog, "keyboard detached: no text field focused -> the dot (full panel on tap)");
    } else if (action != OSK_NONE) {
      if (action == OSK_SHOW) gUserHid = 0;
      const BOOL applied = applyOsk(action == OSK_SHOW, gProvisionSession);
      if (applied) ++gToggles;
      else if (first || force) liveApply(action == OSK_SHOW, first ? "agent start" : "session switch");
      if (action == OSK_SHOW) armReverify();   // Aqua: re-check once that the show stuck
      os_log(gLog, "%{public}s: keyboard %{public}s -> virtualKeyboardOnOff=%d (physical %d->%d, pogo %{public}s, external %d, "
                   "opt-out %{public}s, pinned %{public}s, session %{public}s, toggle %u)",
             applied ? osk_action_name(action) : "already set", action == OSK_SHOW ? "detached" : "attached", action == OSK_SHOW, gPrevPhysical, physical,
             pogo < 0 ? "unknown" : pogo ? "attached" : "detached", gExternal, enabled ? "no" : "yes", gPinned ? "yes" : "no",
             gLoginwindow ? "loginwindow" : "aqua", gToggles);
    }
    gPrevPhysical = physical;
  } else if (force && enabled) {
    // A session switch (login, unlock, switch back) with the presence unchanged: the panel follows the state again.
    if (physical == 1 && !gPinned) liveApply(0, "session switch");
    else if (physical == 0 && !gDotOnly && !gUserHid) liveApply(1, "session switch");
    if (physical == 0) armReverify();
  } else if (physical == 0 && !gUserHid && enabled) {
    guardCheck("evaluate");
  }
  updateButton();
  raiseButton();
}

// Session switches (login is the agent start itself): the console session becoming active again after a fast user
// switch, and the screen unlock. Each re-counts the HID keyboards (a keyboard may have come or gone meanwhile) and
// re-applies the decided state to the live panel.
static void sessionSwitched(const char *why)
{
  os_log(gLog, "session switch: %{public}s -> re-evaluating the keyboard state", why);
  gForceApply = 1;
  const int count = countKeyboardHIDs();
  if (count >= 0) gExternal = count;
  evaluate();
}

static void watchSessionSwitches(void)
{
  if (gLoginwindow != 0) return;   // the LoginWindow instance ends at login; its start is its only switch
  if (!gWsActiveObserver)
    gWsActiveObserver = [NSWorkspace.sharedWorkspace.notificationCenter addObserverForName:NSWorkspaceSessionDidBecomeActiveNotification
                                                                                     object:nil
                                                                                      queue:NSOperationQueue.mainQueue
                                                                                 usingBlock:^(NSNotification *n) {
                                                                                   (void)n;
                                                                                   sessionSwitched("session active");
                                                                                 }];
  if (!gUnlockObserver)
    gUnlockObserver = [NSDistributedNotificationCenter.defaultCenter addObserverForName:@"com.apple.screenIsUnlocked"
                                                                                 object:nil
                                                                                  queue:NSOperationQueue.mainQueue
                                                                             usingBlock:^(NSNotification *n) {
                                                                               (void)n;
                                                                               sessionSwitched("screen unlocked");
                                                                             }];
}

// ---- external USB/BT HID keyboards (REA 2a) -------------------------------------------------------------------------------------------------

// The keyboard-capable HID matching dictionary: real IOHIDDevice services whose primary usage is GenericDesktop/
// Keyboard (0x01/0x06), the same match IOHIDManager's device matching uses. IOHIDKeyboardDevice (the old class) is a
// compatibility shim whose constructor rejects entries with IOHIDDevice ancestry, so ordinary USB/BT keyboards never
// appeared in its enumeration or notifications at all. The caller's IOServiceGetMatchingServices /
// IOServiceAddMatchingNotification consume the dictionary's reference either way.
static CFMutableDictionaryRef hidKeyboardMatching(void)
{
  CFMutableDictionaryRef matching = IOServiceMatching("IOHIDDevice");
  if (!matching) return NULL;
  const int32_t page = kHIDPage_GenericDesktop, usage = kHIDUsage_GD_Keyboard;
  CFNumberRef pageN = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &page);
  CFNumberRef usageN = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &usage);
  if (pageN && usageN) {
    CFDictionarySetValue(matching, CFSTR(kIOHIDDeviceUsagePageKey), pageN);
    CFDictionarySetValue(matching, CFSTR(kIOHIDDeviceUsageKey), usageN);
  }
  if (pageN) CFRelease(pageN);
  if (usageN) CFRelease(usageN);
  return matching;
}

// Count the keyboard-capable HID services in the IORegistry, our own stand-ins excluded by product name (OskPolicy.h).
// "Product" is searched up the chain: HID entries inherit it from their HID device provider.
static int countKeyboardHIDs(void)
{
  CFMutableDictionaryRef matching = hidKeyboardMatching();
  if (!matching) return -1;
  io_iterator_t it = IO_OBJECT_NULL;
  if (IOServiceGetMatchingServices(kIOMainPortDefault, matching, &it) != KERN_SUCCESS) return -1;   // matching is consumed either way
  int count = 0;
  for (io_service_t s; (s = IOIteratorNext(it)); IOObjectRelease(s)) {
    CFTypeRef v = IORegistryEntrySearchCFProperty(s, kIOServicePlane, CFSTR("Product"), kCFAllocatorDefault,
                                                  kIORegistryIterateRecursively | kIORegistryIterateParents);
    char name[128];
    const int named = v && CFGetTypeID(v) == CFStringGetTypeID() &&
                      CFStringGetCString((CFStringRef)v, name, sizeof name, kCFStringEncodingUTF8);
    if (v) CFRelease(v);
    long ids[2] = {-1, -1};
    const CFStringRef idKeys[2] = {CFSTR(kIOHIDVendorIDKey), CFSTR(kIOHIDProductIDKey)};
    for (int k = 0; k < 2; ++k) {
      CFTypeRef n = IORegistryEntrySearchCFProperty(s, kIOServicePlane, idKeys[k], kCFAllocatorDefault,
                                                    kIORegistryIterateRecursively | kIORegistryIterateParents);
      if (n && CFGetTypeID(n) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)n, kCFNumberLongType, &ids[k]);
      if (n) CFRelease(n);
    }
    if (osk_hid_excluded_id(ids[0], ids[1])) {
      os_log(gLog, "HID keyboard %#lx/%#lx %{public}s excluded (our own virtual device)", ids[0], ids[1], named ? name : "");
      continue;
    }
    if (named && osk_hid_excluded(name)) {
      os_log(gLog, "HID keyboard %{public}s excluded (our own stand-in)", name);
      continue;
    }
    os_log(gLog, "HID keyboard counted: %{public}s", named ? name : "(no product name)");
    ++count;
  }
  IOObjectRelease(it);
  return count;
}

// Recount on every first-match or terminated notification only (no polling): a real attach/detach edge for the
// combined presence. Unchanged counts are inert (a count equals its prev, osk_decide_ex returns OSK_NONE).
static void hidChanged(void)
{
  const int count = countKeyboardHIDs();
  if (count < 0) return;
  if (count != gExternal) {
    os_log(gLog, "external HID keyboards %d -> %d", gExternal, count);
    gExternal = count;
    evaluate();
  }
}

static void hidNotification(void *refcon, io_iterator_t it)
{
  (void)refcon;
  for (io_service_t s; (s = IOIteratorNext(it)); IOObjectRelease(s));   // drain to arm; the iterator stays for the next edge
  hidChanged();
}

// ---- the Pogo cover (the PianoKeyboard attach bit) ------------------------------------------------------------------------------------------

static void interest(void *refcon, io_service_t service, natural_t type, void *argument)
{
  (void)refcon;
  (void)argument;
  if (service != gKeyboard) return;
  if (type == kIOMessageServicePropertyChange) evaluate();   // the attach bit was republished (a physical edge)
  else if (type == kIOMessageServiceIsTerminated) {
    if (gInterest) IOObjectRelease(gInterest);
    gInterest = IO_OBJECT_NULL;
    IOObjectRelease(gKeyboard);
    gKeyboard = IO_OBJECT_NULL;
    if (gLegacyRestart) stopDaemon(69);
    else evaluate();     // HID still works, and the first-match iterator can deliver a replacement cover driver.
  }
}

static void matched(void *refcon, io_iterator_t it)
{
  (void)refcon;
  for (io_service_t s; (s = IOIteratorNext(it));) {
    if (gKeyboard) {
      IOObjectRelease(s);
      continue;
    }
    gKeyboard = s;
    @autoreleasepool {
      const kern_return_t r = IOServiceAddInterestNotification(gPort, s, kIOGeneralInterest, interest, NULL, &gInterest);
      os_log(gLog, "PianoKeyboard found (interest %#x): the OSK follows the cover's attach bit", r);
    }
    if (gInertTimer) {   // the deadline has done its job once a driver is matched
      CFRunLoopTimerInvalidate(gInertTimer);
      CFRelease(gInertTimer);
      gInertTimer = NULL;
    }
    evaluate();
  }
}

// Without the cover driver within 5 min the agent stays anyway: the external keyboards and the button still rule (the
// old behaviour exited 0, which made launchd leave nothing watching the touch-only desktop). One inert log, then done.
static void inertDeadline(CFRunLoopTimerRef timer, void *context)
{
  (void)timer;
  (void)context;
  if (!gKeyboard) os_log(gLog, "inert: no PianoKeyboard within %u s (the external keyboards and the button carry on)", kKextWaitMs / 1000);
  if (gInertTimer) {
    CFRunLoopTimerInvalidate(gInertTimer);
    CFRelease(gInertTimer);
    gInertTimer = NULL;
  }
}

// ---- the agent runloop ----------------------------------------------------------------------------------------------------------------------

static dispatch_source_t watchSignal(int sig, struct sigaction *previous)
{
  const struct sigaction ignore = {.sa_handler = SIG_IGN};
  if (sigaction(sig, &ignore, previous) != 0) return NULL;
  dispatch_source_t source = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, (uintptr_t)sig, 0, dispatch_get_main_queue());
  if (!source) {
    sigaction(sig, previous, NULL);
    return NULL;
  }
  dispatch_source_set_event_handler(source, ^{ stopDaemon(0); });
  dispatch_activate(source);
  return source;
}

static void unwatchSignal(dispatch_source_t source, int sig, const struct sigaction *previous)
{
  if (!source) return;
  dispatch_source_cancel(source);
  sigaction(sig, previous, NULL);
}

// The AppKit side: an accessory application (no Dock icon, no menu bar) carrying the pill window. Without the button
// preference the agent stays Foundation-only.
static void setupApp(void)
{
  if (!floatButtonEnabled()) {
    os_log(gLog, "floating button off (com.unixnu.piano %{public}@=false)", kButtonKey);
    return;
  }
  [NSApplication sharedApplication];
  NSApp.activationPolicy = NSApplicationActivationPolicyAccessory;
  [NSProcessInfo.processInfo beginActivityWithOptions:NSActivityLatencyCritical | NSActivityIdleSystemSleepDisabled
                                                reason:@"the floating OSK button must respond to a tap at once"];
  createButton();
  // Dock moves/resizes, display mode and rotation changes: re-place the dot inside the new visible frame.
  [NSNotificationCenter.defaultCenter addObserverForName:NSApplicationDidChangeScreenParametersNotification
                                                  object:nil
                                                   queue:NSOperationQueue.mainQueue
                                              usingBlock:^(NSNotification *n) {
                                                (void)n;
                                                placeButton();
                                              }];
}

// The launchd session this process runs in, checked before AppKit is touched (a non-root process can belong to a
// Background bootstrap session, including for a direct --run): Aqua (the user's GUI session), LoginWindow (the
// LoginWindow LaunchAgent, root, the cold-boot login window), Other (Background and the rest: nothing to show), or
// Unknown (launchctl did not answer: a transient error, never read as "nothing to do").
enum { kSessionUnknown = -1, kSessionOther = 0, kSessionAqua = 1, kSessionLoginWindow = 2 };
static int launchdSession(void)
{
  FILE *manager = popen("/bin/launchctl managername", "r");
  if (!manager) return kSessionUnknown;
  char name[32];
  const BOOL answered = fgets(name, sizeof name, manager) != NULL;
  if (pclose(manager) != 0 || !answered) return kSessionUnknown;
  if (!strcmp(name, "Aqua\n")) return kSessionAqua;
  if (!strcmp(name, "LoginWindow\n")) return kSessionLoginWindow;
  return kSessionOther;
}

static int runAgent(void)
{
  gLegacyRestart = boolPref(kOwnDomain, @"oskLegacyRestart") == 1;
  // Normal mode: Aqua converges on the stored keyboard state. The LoginWindow instance is the only working path to an
  // OSK at the cold-boot login window (the login-window feature store rejects the write on 27.3: FIXLIST 63), so it
  // runs too, with the loginwindow apply/guard and without the Aqua provisioning stamp. Background exits 0 (nothing
  // to show). An unknown session exits nonzero so launchd (KeepAlive SuccessfulExit=false) retries.
  int session = kSessionAqua;
  if (!gLegacyRestart) {
    session = launchdSession();
    if (session == kSessionUnknown) {
      os_log_error(gLog, "launchctl managername failed: exiting for a launchd retry");
      return 69;
    }
    if (session == kSessionOther) return 0;
    gLoginwindow = session == kSessionLoginWindow;
    if (gLoginwindow) os_log(gLog, "session loginwindow (LoginWindow launchd session, uid %u)", (unsigned)getuid());
  }
  const BOOL loginwindowAgent = !gLegacyRestart && session == kSessionLoginWindow;
  gProvisionSession = !gLegacyRestart && !loginwindowAgent && boolPref(kOwnDomain, @"oskSessionProvisioned") != 1;
  gStartMs = nowMs();
  // The LoginWindow instance leaves its loop with 0 only on launchd's SIGTERM; a setup failure exits nonzero so
  // KeepAlive restarts it (exit 0 there would leave the login window without a keyboard until the next boot).
  gExitStatus = gLegacyRestart || loginwindowAgent ? 69 : 0;
  gPort = IONotificationPortCreate(kIOMainPortDefault);
  CFRunLoopSourceRef notifications = gPort ? IONotificationPortGetRunLoopSource(gPort) : NULL;
  CFMutableDictionaryRef pianoMatching = notifications ? IOServiceMatching("PianoKeyboard") : NULL;
  CFMutableDictionaryRef hidMatching = notifications ? hidKeyboardMatching() : NULL;
  io_iterator_t pianoIt = IO_OBJECT_NULL, hidFirstIt = IO_OBJECT_NULL, hidTermIt = IO_OBJECT_NULL;
  if (pianoMatching && hidMatching &&
      IOServiceAddMatchingNotification(gPort, kIOFirstMatchNotification, pianoMatching, matched, NULL, &pianoIt) == KERN_SUCCESS &&
      IOServiceAddMatchingNotification(gPort, kIOFirstMatchNotification, hidMatching, hidNotification, NULL, &hidFirstIt) == KERN_SUCCESS &&
      IOServiceAddMatchingNotification(gPort, kIOTerminatedNotification, hidKeyboardMatching(), hidNotification, NULL,
                                       &hidTermIt) == KERN_SUCCESS) {
    setupApp();
    gInertTimer = CFRunLoopTimerCreateWithHandler(kCFAllocatorDefault, CFAbsoluteTimeGetCurrent() + kKextWaitMs / 1000, 0, 0, 0,
                                                  ^(CFRunLoopTimerRef timer) {
                                                    @autoreleasepool { inertDeadline(timer, NULL); }
                                                  });
    struct sigaction previousTerm, previousInt;
    dispatch_source_t term = gInertTimer ? watchSignal(SIGTERM, &previousTerm) : NULL;
    dispatch_source_t interrupt = term ? watchSignal(SIGINT, &previousInt) : NULL;
    if (interrupt) {
      CFRunLoopAddSource(CFRunLoopGetMain(), notifications, kCFRunLoopDefaultMode);
      matched(NULL, pianoIt);        // arms the matching notification and takes an already published PianoKeyboard
      hidNotification(NULL, hidFirstIt);   // arms and counts the keyboards already attached
      hidNotification(NULL, hidTermIt);    // arms the terminated notification
      startGuard();                        // re-show a cleared panel (universalaccessd at loginwindow; a user close in Aqua)
      watchSessionSwitches();              // unlock / switch back: re-apply the live state
      if (NSApp) [NSApp run];   // GUI mode: the AppKit event loop is what delivers the pill's mouseDown
      else CFRunLoopRun();      // the button is off: the Foundation-only loop carries the IOKit notifications
    } else {
      os_log_error(gLog, "could not set up the agent's inert deadline or signal handlers");
    }
    unwatchSignal(interrupt, SIGINT, &previousInt);
    unwatchSignal(term, SIGTERM, &previousTerm);
  } else {
    os_log_error(gLog, "could not register for PianoKeyboard / IOHIDDevice keyboard notifications");
  }
  if (gUADistObserver) {
    [[NSDistributedNotificationCenter defaultCenter] removeObserver:gUADistObserver];
    gUADistObserver = nil;
  }
  if (gUnlockObserver) {
    [NSDistributedNotificationCenter.defaultCenter removeObserver:gUnlockObserver];
    gUnlockObserver = nil;
  }
  if (gWsActiveObserver) {
    [NSWorkspace.sharedWorkspace.notificationCenter removeObserver:gWsActiveObserver];
    gWsActiveObserver = nil;
  }
  stopTimer(&gReopenTimer);
  if (gLoginGuardTimer) {
    CFRunLoopTimerInvalidate(gLoginGuardTimer);
    CFRelease(gLoginGuardTimer);
    gLoginGuardTimer = NULL;
  }
  cancelReverify();
  stopTimer(&gPressTimer);
  stopTimer(&gConfirmTimer);
  if (gInertTimer) {
    CFRunLoopTimerInvalidate(gInertTimer);
    CFRelease(gInertTimer);
    gInertTimer = NULL;
  }
  if (gInterest) IOObjectRelease(gInterest);
  if (gKeyboard) IOObjectRelease(gKeyboard);
  if (pianoIt) IOObjectRelease(pianoIt);
  if (hidFirstIt) IOObjectRelease(hidFirstIt);
  if (hidTermIt) IOObjectRelease(hidTermIt);
  if (gPort) IONotificationPortDestroy(gPort);
  gInterest = gKeyboard = IO_OBJECT_NULL;
  gPort = NULL;
  return gExitStatus;
}

// The button alone (debugging at a real login window): the pill reacts to taps, the keyboard watchers stay off.
static int runButtonOnly(void)
{
  setupApp();
  if (!gButton) {
    fprintf(stderr, "piano-osk-watch --button: the floating button is off (com.unixnu.piano oskFloatingButton=false)\n");
    return 69;
  }
  struct sigaction previousTerm, previousInt;
  dispatch_source_t term = watchSignal(SIGTERM, &previousTerm);
  dispatch_source_t interrupt = term ? watchSignal(SIGINT, &previousInt) : NULL;
  if (interrupt) {
    resolveSession();
    gPinned = 0;
    gPrevPhysical = countKeyboardHIDs() > 0;   // the button follows the same visibility rule as the agent's
    updateButton();
    [NSApp run];   // the button alone: the AppKit event loop is what delivers the pill's mouseDown
  }
  unwatchSignal(interrupt, SIGINT, &previousInt);
  unwatchSignal(term, SIGTERM, &previousTerm);
  return gExitStatus;
}

// The login-window feature store subcommand: what System Settings' Login Window Accessibility Options writes, attempted
// programmatically (REA 2b). Degrades with a status line per stage; exit 0 only when the store accepted the value.
static int loginwindowSubcommand(const char *mode)
{
  resolveSession();
  NSArray *features = nil;
  if (!strcmp(mode, "status")) {
    const int rc = loginwindowFeaturesSet(-1, &features);
    if (rc != 0) {
      printf("uac_or_uanvram=absent (no crash: the private framework or class is missing on this build)\nloginwindow_features=unknown\n");
      return 69;
    }
    printf("uac_dlopen=ok\nloginwindow_features=%s\n", features.description.UTF8String ?: "(empty)");
    return 0;
  }
  const int on = strcmp(mode, "on") == 0;
  const int rc = loginwindowFeaturesSet(on, NULL);
  if (rc == 0) {
    printf("loginwindow_feature=%s (UANVRAM accepted; reboot to see it at the pre-boot UI)\n", on ? "on" : "off");
    return 0;
  }
  printf("loginwindow_feature=%s (%s)\n", on ? "on" : "off",
         rc == 1 ? "UniversalAccessCore or UANVRAM absent on this build"
                 : "the store rejected the write; use System Settings -> Users & Groups -> Login Window -> Accessibility Options");
  return 69;
}

static int check(void)
{
  CFMutableDictionaryRef matching = IOServiceMatching("PianoKeyboard");
  io_service_t s = matching ? IOServiceGetMatchingService(kIOMainPortDefault, matching) : IO_OBJECT_NULL;   // matching is consumed
  const int pogo = attachedValue(s);
  const int external = countKeyboardHIDs();
  const int physical = osk_physical_present(pogo, external);
  const int enabled = autoToggleEnabled();
  const int button = floatButtonEnabled();
  const int pref = uaPref();
  if (gLoginwindow < 0) resolveSession();
  printf("piano_keyboard=%s\npogo_attached=%s\nexternal_keyboards=%s\nphysical=%s\nsession=%s\nopt_out=%s\nfloating_button=%s\n"
         "virtual_keyboard=%s\nactivate_settings=%s\nuac_framework=%s\ndecision_on_first_edge=%s\n",
         s != IO_OBJECT_NULL ? "present" : "missing", pogo < 0 ? "unknown" : pogo ? "yes" : "no",
         external < 0 ? "unknown" : external == 0 ? "none" : "present", physical < 0 ? "unknown" : physical ? "yes" : "no",
         gLoginwindow ? "loginwindow" : "aqua", enabled ? "no" : "yes", button ? "on" : "off", pref < 0 ? "unset" : pref ? "on" : "off",
         access(kActivatePath, X_OK) == 0 ? "present" : "missing", openUAC() != NULL ? "present" : "missing",
         osk_action_name(osk_decide_ex(physical, -1, enabled, 0)));
  if (s != IO_OBJECT_NULL) IOObjectRelease(s);
  return physical >= 0 ? 0 : 69;
}

int main(int argc, const char **argv)
{
  @autoreleasepool {
    gLog = os_log_create("com.unixnu.piano", "osk-watch");
    if (argc == 2 && !strcmp(argv[1], "--check")) return check();
    if (argc == 2 && !strcmp(argv[1], "--button")) return runButtonOnly();
    if (argc == 3 && !strcmp(argv[1], "--loginwindow")) {
      if (!strcmp(argv[2], "on") || !strcmp(argv[2], "off") || !strcmp(argv[2], "status")) return loginwindowSubcommand(argv[2]);
      fprintf(stderr, "usage: piano-osk-watch --loginwindow on|off|status\n");
      return 64;
    }
    if (argc != 2 || strcmp(argv[1], "--run")) {
      fprintf(stderr, "usage: piano-osk-watch --run | --check | --button | --loginwindow on|off|status\n");
      return 64;
    }
    return runAgent();
  }
}
