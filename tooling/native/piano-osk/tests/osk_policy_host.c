// SPDX-License-Identifier: BSD-2-Clause-Patent
// The pure cover-aware OSK state machine (OskPolicy.h): edges only, no polling, opt-out wins, never guess; the
// multi-source presence (Pogo cover OR external USB/BT HID), the floating-button pin, our stand-in exclusion and the
// session branch (loginwindow vs aqua).
#include <assert.h>
#include <stdio.h>
#include "../OskPolicy.h"

int main(void)
{
  // An attach edge hides the panel; a detach edge shows it.
  assert(osk_decide(1, 0, 1) == OSK_HIDE);
  assert(osk_decide(0, 1, 1) == OSK_SHOW);
  // Republished properties without an edge (hall/status changes share the interest notification) do nothing.
  assert(osk_decide(1, 1, 1) == OSK_NONE);
  assert(osk_decide(0, 0, 1) == OSK_NONE);
  // Boot without the cover: the first observation of 0 shows the OSK (touch is the only typing source).
  assert(osk_decide(0, -1, 1) == OSK_SHOW);
  // Boot with the cover already attached: the first observation of 1 keeps the panel hidden.
  assert(osk_decide(1, -1, 1) == OSK_HIDE);
  // A missing or malformed attach bit (-1) is never guessed on.
  assert(osk_decide(-1, -1, 1) == OSK_NONE);
  assert(osk_decide(-1, 0, 1) == OSK_NONE);
  // The owner's opt-out silences every action.
  assert(osk_decide(1, 0, 0) == OSK_NONE);
  assert(osk_decide(0, 1, 0) == OSK_NONE);
  assert(osk_decide(0, -1, 0) == OSK_NONE);
  assert(osk_action_name(OSK_SHOW) && osk_action_name(OSK_HIDE) && osk_action_name(OSK_NONE));

  // Multi-source presence: the cover bit is positive evidence anywhere, an external count too; without the driver
  // (-1) the cover carries no evidence; an unfinished HID enumeration (-1) is unknown unless the cover proves presence.
  assert(osk_physical_present(1, 0) == 1);
  assert(osk_physical_present(1, -1) == 1);
  assert(osk_physical_present(0, 2) == 1);
  assert(osk_physical_present(-1, 1) == 1);
  assert(osk_physical_present(0, 0) == 0);
  assert(osk_physical_present(-1, 0) == 0);   // driver missing and no externals: touch only, show
  assert(osk_physical_present(0, -1) == -1);  // enumeration unfinished: unknown
  assert(osk_physical_present(-1, -1) == -1);

  // The multi-source decision follows the same edge rule; the pin keeps the panel open across an attach edge.
  assert(osk_decide_ex(1, 0, 1, 0) == OSK_HIDE);
  assert(osk_decide_ex(0, 1, 1, 0) == OSK_SHOW);
  assert(osk_decide_ex(1, 0, 1, 1) == OSK_NONE);   // the owner tapped the button: the panel stays
  assert(osk_decide_ex(0, 1, 1, 1) == OSK_SHOW);   // the pin never blocks a show
  assert(osk_decide_ex(0, 0, 1, 1) == OSK_NONE);
  assert(osk_decide_ex(-1, 1, 1, 0) == OSK_NONE);  // unknown presence is never guessed
  assert(osk_decide_ex(0, -1, 1, 0) == OSK_SHOW);
  assert(osk_decide_ex(1, -1, 1, 0) == OSK_HIDE);
  assert(osk_decide_ex(1, 0, 0, 0) == OSK_NONE);   // opt-out silences the auto policy (the button still works)

  // Our own stand-ins never count as physical keyboards; real ones do; a missing name fails closed.
  assert(osk_hid_excluded("Piano USB Keyboard"));
  assert(osk_hid_excluded("Piano Keyboard Cover"));
  assert(osk_hid_excluded("Piano Buttons"));
  assert(osk_hid_excluded("Piano Touch Screen"));
  assert(osk_hid_excluded("Piano Touch Screen (native)"));
  assert(osk_hid_excluded("PianoTouch"));
  assert(osk_hid_excluded("Assistive Control"));
  assert(osk_hid_excluded("pianoTouch keyboard"));   // case-insensitive prefix
  assert(!osk_hid_excluded("Apple Internal Keyboard"));
  assert(!osk_hid_excluded("Keychron K2"));
  // By identity: our vendor 0x1AF4 with our product ids only; a real keyboard (or 0x1AF4 with another id) counts.
  assert(osk_hid_excluded_id(0x1af4, 0x5055) && osk_hid_excluded_id(0x1af4, 0x504b));
  assert(osk_hid_excluded_id(0x1af4, 0x5042) && osk_hid_excluded_id(0x1af4, 0x5054));
  assert(!osk_hid_excluded_id(0x1af4, 0x1100) && !osk_hid_excluded_id(0x05ac, 0x5055) && !osk_hid_excluded_id(-1, -1));
  assert(!osk_hid_excluded_id(0x046d, 0xb35b));   // a Logitech BT keyboard
  assert(!osk_hid_excluded(""));
  assert(!osk_hid_excluded(NULL));

  // The session branch: the console owner at the login window is loginwindow itself (root), an unresolved name is
  // treated as the login window (the conservative branch), a real user is Aqua.
  assert(osk_session_loginwindow("root"));
  assert(osk_session_loginwindow("loginwindow"));
  assert(osk_session_loginwindow(""));
  assert(osk_session_loginwindow(NULL));
  assert(!osk_session_loginwindow("leo"));
  assert(!osk_session_loginwindow("owner"));

  // r5u9c dot geometry: home on the right edge inside the visible frame (Dock/menu bar excluded), clamp, tap slop.
  {
    const struct osk_rect vis = {0, 80, 1600, 900};   // a bottom Dock of 80 pt and the menu bar removed
    const struct osk_rect h = osk_dot_home(vis, OSK_DOT_SIZE, OSK_DOT_SIZE);
    assert(h.x == 1600 - 64 - OSK_DOT_INSET && h.y > vis.y + 300 && h.y + h.h < vis.y + vis.h);
    const struct osk_rect off = osk_dot_clamp((struct osk_rect){-500, -500, 64, 64}, vis);
    assert(off.x == 8 && off.y == 88);   // never under the Dock
    const struct osk_rect hi = osk_dot_clamp((struct osk_rect){5000, 5000, 64, 64}, vis);
    assert(hi.x == 1600 - 64 - 8 && hi.y == 80 + 900 - 64 - 8);
    const struct osk_rect in = osk_dot_clamp((struct osk_rect){300, 400, 64, 64}, vis);
    assert(in.x == 300 && in.y == 400);
    assert(OSK_DOT_SIZE >= 64 && OSK_DOT_VISUAL >= 56);
    assert(osk_is_tap(0, 0) && osk_is_tap(6, 6) && !osk_is_tap(10, 0) && !osk_is_tap(-8, 8));
  }

  puts("osk policy: edges, first observation, unreadable property, opt-out, multi-source presence, pin, exclusion, session and dot geometry passed");
  return 0;
}
