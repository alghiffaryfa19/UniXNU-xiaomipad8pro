// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// OskPolicy: the pure cover-aware on-screen keyboard state machine (docs/attended-desktop.md "Login and the cover-aware
// on-screen keyboard"). The OSK itself is stock macOS's Assistive Control (private evidence notes):
// com.apple.universalaccess virtualKeyboardOnOff shows/hides it and activateSettings -u makes universalaccessd apply the
// change at once. The watcher (piano-osk-watch) acts only on physical-keyboard edges — PianoKeyboard's
// piano-keyboard-attached property changes and the external keyboards' first-match/terminated notifications — no polling
// — and never acts when the owner opted out (com.unixnu.piano oskAutoToggle=false). The external keyboards are real
// IOHIDDevice services with the GenericDesktop/Keyboard primary usage (0x01/0x06), first-match/terminated only.
//
// Attached values: 1 = the Pogo cover is attached (the physical keyboard owns typing, hide the OSK), 0 = detached (touch
// only: show the OSK), -1 = the property is missing or unreadable (do nothing: never guess). prev is the last attached
// value seen, -1 on the first observation after launch (boot without the cover: the first observation of 0 shows the OSK).
#ifndef OSK_POLICY_H
#define OSK_POLICY_H

enum osk_action { OSK_NONE = 0, OSK_SHOW = 1, OSK_HIDE = 2 };

static inline enum osk_action osk_decide(int attached, int prev, int autoEnabled)
{
  if (!autoEnabled || attached < 0 || attached == prev) return OSK_NONE;
  return attached ? OSK_HIDE : OSK_SHOW;
}

// The multi-source decision (LOGIN-OSK-AUTO-AND-BUTTON-REA.md 2a): a physical keyboard is present when the Pogo cover's
// attach bit is 1 OR at least one external USB/BT HID keyboard is enumerated. pogoAttached -1 = the PianoKeyboard driver
// is not matched at all — the cover cannot be attached without its driver, so it carries no positive evidence; the HID
// count is the whole signal then. externalCount -1 = the HID enumeration has not completed yet (never guess: OSK_NONE on
// the caller's side). Positive evidence anywhere wins; otherwise 0.
static inline int osk_physical_present(int pogoAttached, int externalCount)
{
  if (pogoAttached == 1 || externalCount > 0) return 1;
  return externalCount < 0 ? -1 : 0;
}

// The same edge rule as osk_decide over the combined presence, with the floating-button pin: an explicit tap that turned
// the OSK on pins it open for the session, so an attach edge does not yank the panel away while the owner is typing on it.
static inline enum osk_action osk_decide_ex(int physical, int prevPhysical, int autoEnabled, int pinned)
{
  if (!autoEnabled || physical < 0 || physical == prevPhysical) return OSK_NONE;
  if (physical && pinned) return OSK_NONE;
  return physical ? OSK_HIDE : OSK_SHOW;
}

// Our own stand-in HID devices must never count as physical keyboards (REA 2a): the watcher's own virtual devices keep
// the OSK from feeding back into itself. Case-insensitive; NULL or an empty name is a real device (fail closed).
static inline int osk_hid_excluded(const char *name)
{
  if (!name || !*name) return 0;
  static const char *const kExcluded[] = {"Piano USB Keyboard", "Piano Keyboard Cover", "Piano Buttons", "Piano Touch",
                                          "PianoTouch", "Assistive Control"};
  for (unsigned i = 0; i < sizeof kExcluded / sizeof kExcluded[0]; ++i) {
    const char *n = name;
    const char *e = kExcluded[i];
    while (*n && *e) {   // a tiny tolower compare: ctype.h's tolower is fine but this keeps the header dependency-free
      char a = *n >= 'A' && *n <= 'Z' ? (char)(*n - 'A' + 'a') : *n;
      char b = *e >= 'A' && *e <= 'Z' ? (char)(*e - 'A' + 'a') : *e;
      if (a != b) break;
      ++n;
      ++e;
    }
    if (!*e) return 1;   // the whole excluded name matched as a prefix of the device name
  }
  return 0;
}

// Our own in-tree virtual HID devices by identity (VendorID/ProductID of the IOHIDDevice): vendor 0x1AF4 is the one
// PianoInput, PianoKeyboard and PianoDwc3 publish under, each with its own product id: 'PB' 0x5042 PianoInput's buttons
// (transport SPMI), 'PT' 0x5054 PianoInput's touch, 'PK' 0x504b the cover's keyboard HID (transport I2C; the cover counts
// through its piano-keyboard-attached bit instead, which is 0 while the cover is open/detached even though the HID device
// stays published), 'PU' 0x5055 PianoDwc3's USB-gadget keyboard/pointer that the Mac harness (piano-input.py) types
// through. The gadget reports transport "USB" like a real keyboard, so the transport alone cannot separate it: the
// vendor+product pair does. Assistive Control's own injector carries no stable ids and stays on the name rule above.
static inline int osk_hid_excluded_id(long vendor, long product)
{
  if (vendor != 0x1af4) return 0;
  return product == 0x5042 || product == 0x5054 || product == 0x504b || product == 0x5055;
}

// The floating dot's geometry (owner 2026-12-06 21:3x: a finger-sized reopen target away from the edges and the Dock).
// Rects are AppKit screen points, origin bottom-left; visible = NSScreen.visibleFrame (menu bar and Dock excluded).
struct osk_rect { double x, y, w, h; };
enum { OSK_DOT_SIZE = 64, OSK_DOT_VISUAL = 56, OSK_DOT_INSET = 24, OSK_TAP_SLOP = 10 };

// Home: the right edge, OSK_DOT_INSET in, its centre at 55 % of the visible height (above a bottom-docked keyboard panel,
// below the menu bar, clear of a bottom Dock).
static inline struct osk_rect osk_dot_home(struct osk_rect visible, double w, double h)
{
  struct osk_rect r = {visible.x + visible.w - w - OSK_DOT_INSET, visible.y + visible.h * 0.55 - h / 2, w, h};
  return r;
}

// A dragged dot stays wholly inside the visible frame with a small margin (never under the Dock or off screen).
static inline struct osk_rect osk_dot_clamp(struct osk_rect f, struct osk_rect visible)
{
  const double m = 8;
  const double minX = visible.x + m, maxX = visible.x + visible.w - f.w - m;
  const double minY = visible.y + m, maxY = visible.y + visible.h - f.h - m;
  if (maxX >= minX) f.x = f.x < minX ? minX : f.x > maxX ? maxX : f.x;
  if (maxY >= minY) f.y = f.y < minY ? minY : f.y > maxY ? maxY : f.y;
  return f;
}

// A press that moved less than OSK_TAP_SLOP points is a tap; more is a drag (never opens or closes anything).
static inline int osk_is_tap(double dx, double dy) { return dx * dx + dy * dy < (double)OSK_TAP_SLOP * OSK_TAP_SLOP; }

// Which session the agent is in (REA 2: the login-window store and the Aqua user store are different gates). The console
// owner at the login window is loginwindow itself (root), the same strings piano-lw-quiet.sh treats as "no user logged
// in"; NULL or empty means not resolved yet — treated as the login window, the more conservative branch (it only adds the
// UAVirtualKeyboardSetEnabled call, which is a no-op in Aqua when the pref path already applied).
static inline int osk_session_loginwindow(const char *consoleUser)
{
  if (!consoleUser || !*consoleUser) return 1;
  static const char *const kLoginwindow[] = {"root", "loginwindow"};
  for (unsigned i = 0; i < sizeof kLoginwindow / sizeof kLoginwindow[0]; ++i) {
    const char *a = consoleUser;
    const char *b = kLoginwindow[i];
    while (*a && *b && *a == *b) { ++a; ++b; }
    if (!*a && !*b) return 1;
  }
  return 0;
}

static inline const char *osk_action_name(enum osk_action action)
{
  return action == OSK_SHOW ? "show" : action == OSK_HIDE ? "hide" : "none";
}

#endif
