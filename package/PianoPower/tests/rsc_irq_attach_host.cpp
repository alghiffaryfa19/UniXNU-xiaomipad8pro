// SPDX-License-Identifier: BSD-2-Clause-Patent
// Built by run-platform-host.sh against the production ensure() and fake I/O.
#include <cstdint>
#include <cstdio>
#include <cstdlib>

using IOReturn = uint32_t;
constexpr IOReturn kIOReturnSuccess = 0;
constexpr IOReturn kIOReturnNotReady = 0xe00002d8;
constexpr IOReturn kIOReturnNoMemory = 0xe00002bd;
constexpr IOReturn kIOReturnExclusiveAccess = 0xe00002c5;
constexpr IOReturn kIOReturnTimeout = 0xe00002d6;

struct Scenario {
  const char *name;
  unsigned notReadyAttempts;
  IOReturn result;
  unsigned expectedAttaches;
  bool mapOk = true;
  bool enabled = true;
};

constexpr Scenario scenarios[] = {
  {"GIC ready", 0, kIOReturnSuccess, 1},
  {"GIC ready after 380 ms", 38, kIOReturnSuccess, 39},
  {"GIC ready on the final attempt", 199, kIOReturnSuccess, 200},
  {"GIC stays unready", 200, kIOReturnNotReady, 200},
  {"attach refused", 0, kIOReturnExclusiveAccess, 1},
  {"attach times out after a retry", 1, kIOReturnTimeout, 2},
  {"attach cannot map GICD", 0, kIOReturnNoMemory, 1},
  {"DRV-2 mapping fails", 0, kIOReturnNoMemory, 0, false},
  {"boot argument off", 0, kIOReturnSuccess, 0, true, false},
};

static const Scenario *scenario;
static unsigned failures, maps, attaches, sleeps, logs;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", scenario->name, __LINE__, #c); ++failures; } } while (0)

static volatile uint32_t piano_rsc_irq_owner, piano_rsc_irq_state;
constexpr uint32_t kOwnerTag = 0x52736349;
constexpr uint32_t kSpiRscDrv2 = 5;
constexpr uint64_t kRscDrv2 = 0x16520000, kRscBytes = 0x10000;

static bool argOn() { return scenario->enabled; }
static bool live() { return argOn() && piano_rsc_irq_state == 1; }
static void handler(void *) {}

static void IOSleep(unsigned ms)
{
  CHECK(ms == 10 && piano_rsc_irq_owner == kOwnerTag && piano_rsc_irq_state == 0);
  CHECK(++sleeps == attaches);
}

static void IOLog(const char *, const char *, const char *, unsigned spi, unsigned intid, IOReturn result, const char *)
{
  ++logs;
  CHECK(spi == 5 && intid == 37 && result == scenario->result);
  CHECK(piano_rsc_irq_state == (result == kIOReturnSuccess ? 1u : 2u));
}

namespace pianoirq {
static uintptr_t mapDevice(uint64_t pa, uint64_t bytes)
{
  ++maps;
  CHECK(pa == kRscDrv2 && bytes == kRscBytes && piano_rsc_irq_owner == kOwnerTag && piano_rsc_irq_state == 0);
  return scenario->mapOk ? 1 : 0;
}

constexpr uint32_t intid(uint32_t spi) { return spi + 32; }

struct SpiLine {
  IOReturn attach(uint32_t id, bool edge, void (*callback)(void *), void *context)
  {
    CHECK(id == 37 && !edge && callback == handler && !context);
    CHECK(piano_rsc_irq_owner == kOwnerTag && piano_rsc_irq_state == 0 && maps == 1);
    CHECK(attaches == sleeps);
    return ++attaches <= scenario->notReadyAttempts ? kIOReturnNotReady : scenario->result;
  }
};
}

struct Line {
  pianoirq::SpiLine spi;
  uintptr_t va;
};

static Line &line()
{
  static Line l{};
  return l;
}

#include "RscEnsureSource.inc"

int main(int argc, char **argv)
{
  if (argc != 2) return 2;
  const auto index = std::strtoul(argv[1], nullptr, 10);
  if (index >= sizeof scenarios / sizeof scenarios[0]) return 2;
  scenario = &scenarios[index];
  const bool up = scenario->enabled && scenario->result == kIOReturnSuccess;
  CHECK(ensure("PianoCamera") == up);
  CHECK(ensure("PianoCamera") == up);
  CHECK(piano_rsc_irq_owner == (scenario->enabled ? kOwnerTag : 0));
  CHECK(piano_rsc_irq_state == (scenario->enabled ? (up ? 1u : 2u) : 0u));
  CHECK(attaches == scenario->expectedAttaches);
  CHECK(sleeps == (scenario->expectedAttaches ? scenario->expectedAttaches - 1 : 0));
  CHECK(maps == unsigned(scenario->enabled) && logs == unsigned(scenario->enabled));
  if (!failures) std::printf("rsc_irq_attach_host: %s passed\n", scenario->name);
  return failures ? 1 : 0;
}
