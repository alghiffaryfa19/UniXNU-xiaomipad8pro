// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// OskPolicy: the pure cover-aware on-screen keyboard state machine (docs/attended-desktop.md "Login and the cover-aware
// on-screen keyboard"). The OSK itself is stock macOS's Assistive Control (private evidence notes):
// com.apple.universalaccess virtualKeyboardOnOff shows/hides it and activateSettings -u makes universalaccessd apply the
// change at once. The watcher (piano-osk-watch) only acts on PianoKeyboard's piano-keyboard-attached edges — no polling —
// and never acts when the owner opted out (com.unixnu.piano oskAutoToggle=false).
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

static inline const char *osk_action_name(enum osk_action action)
{
  return action == OSK_SHOW ? "show" : action == OSK_HIDE ? "hide" : "none";
}

#endif
