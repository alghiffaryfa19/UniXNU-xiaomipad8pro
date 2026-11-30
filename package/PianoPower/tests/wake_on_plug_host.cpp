// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests of WakeOnPlug.h (owner UX 2026-12-01): the gate, the edges (attach only, never a detach), the system-asleep no
// (the wake mask unchanged there), the display states (dark wakes, lit and unknown do not), the cover (closed never wakes,
// open and unknown do), the 10 s bound (a flapping cable: one request per 10 s at most, the boundary exact, a clock that went
// backwards counts as elapsed, a no leaves the rate-limit state untouched), the connector plan's consumer edge (power known
// as ours-the-consumer only: a provider edge and an unknown direction never make the edge), and both edges of one physical
// plug leaving a single request.
#include <cstdio>
#include <string>
#include "WakeOnPlug.h"

using namespace pianopower;

static int failures, checks;
#define CHECK(cond, ...) do { ++checks; if (!(cond)) { ++failures; std::printf("FAIL %s:%d: ", __FILE__, __LINE__); \
  std::printf(__VA_ARGS__); std::printf("\n"); } } while (0)

static WopInput in(int edge, uint64_t now, int display = 1, int lid = -1, bool awake = true, bool gate = true)
{
  WopInput x;
  x.gate = gate; x.edge = edge; x.awake = awake; x.display = display; x.lid = lid; x.nowMs = now;
  return x;
}

static void testGateEdgesAwake()
{
  WopState st;
  CHECK(wopDecide(in(kWopEdgeSource, 1000, 1, -1, true, false), &st) == nullptr, "gate off does not wake");
  CHECK(st.lastMs == 0, "gate off leaves the state");
  CHECK(wopDecide(in(kWopEdgeNone, 1000), &st) == nullptr, "no edge does not wake");
  CHECK(wopDecide(in(kWopEdgeSource, 1000, 1, -1, false), &st) == nullptr, "asleep does not wake (the wake mask does)");
  CHECK(st.lastMs == 0, "a no leaves the rate-limit state");
  CHECK(wopEdgeName(kWopEdgeNone)[0] == 'n' && wopEdgeName(kWopEdgeSource)[0] == 'c' &&
        wopEdgeName(kWopEdgePlan)[0] == 'c', "edge names");
}

static void testDisplayAndCover()
{
  WopState st;
  CHECK(wopDecide(in(kWopEdgeSource, 1000, 0, -1), &st) == nullptr, "lit display: nothing to light");
  CHECK(wopDecide(in(kWopEdgeSource, 1000, -1, -1), &st) == nullptr, "unknown display is never guessed");
  CHECK(wopDecide(in(kWopEdgeSource, 1000, 1, 0), &st) == nullptr, "cover closed: must not wake");
  const char *why = wopDecide(in(kWopEdgeSource, 1000, 1, 1), &st);
  CHECK(why && std::string(why).find("charge link") != std::string::npos, "open cover wakes: %s", why ? why : "null");
  st.lastMs = 0;
  CHECK(wopDecide(in(kWopEdgeSource, 12000, 1, -1), &st) != nullptr, "unknown cover wakes (cannot prove it closed)");
}

static void testRateLimit()
{
  WopState st;
  CHECK(wopDecide(in(kWopEdgeSource, 1000), &st) != nullptr, "first attach wakes");
  CHECK(st.lastMs == 1000, "the window starts at the request");
  CHECK(wopDecide(in(kWopEdgeSource, 5000), &st) == nullptr, "5 s flap: no second request");
  CHECK(wopDecide(in(kWopEdgePlan, 10999), &st) == nullptr, "9.999 s after the request: still bounded");
  CHECK(wopDecide(in(kWopEdgePlan, 11000), &st) != nullptr, "10 s exact after the request: the next one");
  CHECK(st.lastMs == 11000, "the window moved");
  CHECK(wopDecide(in(kWopEdgeSource, 11001), &st) == nullptr, "the same 10 s again: one request");
  CHECK(wopDecide(in(kWopEdgeSource, 500), &st) != nullptr, "a clock backwards counts as elapsed");
  CHECK(st.lastMs == 500, "the window follows the new clock");
}

static void testOnePhysicalPlug()
{
  // The charge link's attach edge and the connector plan's connected edge are the same plug; whichever comes first wins and
  // the other is inside the window: the console gets one line.
  WopState st;
  CHECK(wopDecide(in(kWopEdgeSource, 20000), &st) != nullptr, "source edge wakes");
  CHECK(wopDecide(in(kWopEdgePlan, 20100), &st) == nullptr, "the plan edge of the same plug is bounded");
  CHECK(wopDecide(in(kWopEdgeNone, 20200), &st) == nullptr, "the detach that follows is not an edge");
}

static void testPlanConsumer()
{
  CHECK(!wopPlanConsumer(0, 1, 2), "not a fresh committed sample");
  CHECK(!wopPlanConsumer(1, 0, 2), "not connected");
  CHECK(!wopPlanConsumer(1, 1, 0), "power direction unknown");
  CHECK(!wopPlanConsumer(1, 1, 1), "we are the provider (our own sourced VBUS): not external power");
  CHECK(wopPlanConsumer(1, 1, 2), "connected, consumer: external power attached");
  WopState st;
  const char *why = wopDecide(in(kWopEdgePlan, 1000), &st);
  CHECK(why && std::string(why).find("power consumer") != std::string::npos, "the consumer edge wakes: %s", why ? why : "null");
  CHECK(wopDecide(in(kWopEdgePlan, 10500), &st) == nullptr, "bounded inside the window (lastMs 1000)");
}

int main()
{
  testGateEdgesAwake();
  testDisplayAndCover();
  testRateLimit();
  testOnePhysicalPlug();
  testPlanConsumer();
  std::printf("wake_on_plug_host: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
