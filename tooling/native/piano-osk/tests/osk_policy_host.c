// SPDX-License-Identifier: BSD-2-Clause-Patent
// The pure cover-aware OSK state machine (OskPolicy.h): edges only, no polling, opt-out wins, never guess.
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
  puts("osk policy: edges, first observation, unreadable property and opt-out passed");
  return 0;
}
