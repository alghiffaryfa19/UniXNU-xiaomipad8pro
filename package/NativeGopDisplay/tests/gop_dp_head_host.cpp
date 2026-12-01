// SPDX-License-Identifier: GPL-2.0-or-later
#include "GopDpHead.h"
#include <cstdio>
#include <cstdlib>

static unsigned checks;
#define CHECK(expr) do { ++checks; if (!(expr)) { std::fprintf(stderr, "%d: %s\n", __LINE__, #expr); std::abort(); } } while (0)

int main()
{
  using namespace pianodpd;
  using gopdp::physicalEnabled;
  CHECK(!physicalEnabled(0, false) && !physicalEnabled(2, false) && !physicalEnabled(1, true));
  CHECK(physicalEnabled(1, false));
  CHECK(gopdp::dotPitch(1920, 0) == 96 && gopdp::dotPitch(1920, 527) == 93);
  Request request;
  CHECK(valid(request));
  request.version++;
  CHECK(!valid(request));
  request.version = kVersion;
  request.size--;
  CHECK(!valid(request));

  gopdp::HeadState state;
  Head head;
  CHECK(!gopdp::publishable(head) && !state.observe(head).unplug && !state.accepts(0, 0));
  head = {2, {0x4c2d, 1, 527, 296, 12345},
          {{2200, 1920, 44, 148, 88, true}, {1125, 1080, 5, 36, 4, true}, 148500000, 60u << 16},
          1000, UINT32_MAX, 0};
  CHECK(gopdp::publishable(head) && state.observe(head).plug);
  CHECK(!state.observe(head).plug && !state.observe(head).vblank);
  CHECK(!state.accepts(1, 1) && !state.accepts(2, 0) && state.accepts(2, 1) && !state.accepts(2, 2));
  head.frame = 0;
  head.frontSlot = 1;
  CHECK(state.observe(head).vblank && state.accepts(2, 0) && !state.accepts(2, 1));
  auto stale = head;
  stale.frame = UINT32_MAX;
  stale.frontSlot = 0;
  CHECK(!state.observe(stale).vblank && state.accepts(2, 0));
  stale.frame = 0;
  CHECK(!state.observe(stale).vblank && state.accepts(2, 0));
  stale.generation = 1;
  CHECK(!state.observe(stale).plug && state.accepts(2, 0));
  auto changed = head;
  changed.timingId++;
  changed.frame++;
  CHECK(!state.observe(changed).vblank && state.accepts(2, 0));
  head.generation++;
  const auto replacement = state.observe(head);
  CHECK(replacement.unplug && replacement.plug && !replacement.vblank);
  CHECK(!state.accepts(2, 0) && state.accepts(3, 0));
  CHECK(state.observe({}).unplug && !state.accepts(3, 0));
  CHECK(!state.observe({}).unplug && !state.observe(head).plug);
  head.generation++;
  CHECK(state.observe(head).plug && state.accepts(4, 0));
  std::printf("NativeGopDisplay DP head: %u checks, 0 failures\n", checks);
}
