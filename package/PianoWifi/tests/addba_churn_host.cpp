// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "wifi_station_model.h"
#include "WifiBa.h"

namespace {
using namespace wifi_test;
constexpr uint32_t kAgreements = kReoPoolBytes / kReoPoolStep + kBaTids;
constexpr uint64_t kPoolBus = 0x1'2340'0000ull;

void testFreshDescriptorsWrap()
{
  std::vector<uint8_t> memory(kReoPoolBytes);
  ReoPool pool;
  reoPoolInit(pool, memory.data(), kPoolBus, memory.size());
  uint8_t *join = nullptr;
  CHECK(reoPoolTake(pool, stadetail::kStaReoqBytes, &join, nullptr, nullptr));
  reoQueueInit(join, 0, 1, 0);
  CHECK(wmiGet(join, 2) & kReoQueueVld);
  // The older allocation policy recycled the live join addresses when it ran out of fresh slots.
  const uint32_t freshSlots = (pool.bytes - pool.used) / kReoPoolStep;
  for (uint32_t i = 0; i < freshSlots; ++i)
    CHECK(reoPoolTake(pool, kReoQueueQosBytes, nullptr, nullptr, nullptr));
  CHECK(pool.used == pool.bytes && pool.wraps == 0);
  uint8_t *reused = nullptr;
  uint64_t bus = 0;
  bool wrapped = false;
  CHECK(reoPoolTake(pool, kReoQueueQosBytes, &reused, &bus, &wrapped));
  CHECK(wrapped && pool.wraps == 1 && bus == kPoolBus && reused == join && wmiGet(join, 2) == 0);
  std::printf("Fresh descriptors: pool exhausted on agreement %u, aliased the live join queue\n", freshSlots + 1);
}

void testBoundDescriptorsUnderChurn()
{
  ReceiveRings rings;
  dpProgram(rings.dp, rings.io);
  auto &cmd = rings.dp.reoCmd;
  std::vector<uint8_t> memory(kReoPoolBytes);
  ReoPool pool;
  reoPoolInit(pool, memory.data(), kPoolBus, memory.size());
  uint8_t *join = nullptr;
  uint64_t joinBus = 0;
  CHECK(reoPoolTake(pool, stadetail::kStaReoqBytes, &join, &joinBus, nullptr));
  std::array<uint8_t *, kBaTids> queues{};
  std::array<uint64_t, kBaTids> buses{};
  for (uint32_t tid = 0; tid < kBaTids; ++tid) {
    const uint32_t offset = stadetail::reoqOffset(tid);
    queues[tid] = join + offset;
    buses[tid] = joinBus + offset;
    reoQueueInit(queues[tid], tid, 1, 0);
  }
  // This TID has already been rebound by DELBA before the churn starts.
  CHECK(reoPoolTake(pool, kReoQueueQosBytes, &queues.back(), &buses.back(), nullptr));
  reoQueueInit(queues.back(), kBaTids - 1, 1, 0);
  const uint32_t used = pool.used;
  constexpr uint32_t windowMask = kReoQueueBaWindowMask << kReoQueueBaWindowShift;
  constexpr uint32_t ssnMask = kReoQueueSsnMask << kReoQueueSsnShift;
  constexpr uint32_t otherInfo1 = 0x52008001u;
  static_assert(!(otherInfo1 & ssnMask));
  for (auto *q : queues) wmiPut(q, 3, otherInfo1);

  uint8_t wmi[128];
  for (uint32_t i = 0; i < kAgreements; ++i) {
    const uint32_t tid = i % kBaTids;
    BaRequest request;
    request.tid = uint8_t(tid);
    request.immediate = true;
    request.window = uint16_t(1 + i % kBaWindowMax);
    request.ssn = uint16_t((0xffeu + i) & kReoQueueSsnMask);
    const BaAnswer answer = baDecide(request, kBaModeAccept);
    CHECK(answer.accept && answer.window == request.window);
    auto *q = queues[tid];
    const uint64_t bus = buses[tid];
    const uint32_t encodedWindow = (answer.window == 1 ? 2 : answer.window) - 1;
    std::array<uint8_t, kReoQueueQosBytes> expected;
    std::memcpy(expected.data(), q, expected.size());
    wmiPut(expected.data(), 2, (wmiGet(q, 2) & ~windowMask) | (encodedWindow << kReoQueueBaWindowShift));
    wmiPut(expected.data(), 3, otherInfo1 | (uint32_t(request.ssn) << kReoQueueSsnShift));

    reoQueuePatchAgreement(q, answer.window, request.ssn);
    dpdetail::publishBarrier();
    const uint8_t *entry = cmd.va + cmd.ours * cmd.words * 4;
    CHECK(dpReoUpdateQueue(rings.dp, rings.io, bus, answer.window, request.ssn) > 0);
    CHECK(wmiGet(entry, 2) == uint32_t(bus) && (wmiGet(entry, 3) & 0xffu) == bus >> 32);
    CHECK(wmiGet(entry, 5) == (encodedWindow | (uint32_t(request.ssn) << kReoUpdateSsnShift)));
    *cmd.theirs = cmd.ours * cmd.words;

    WmiWriter writer;
    const uint32_t n = assocBuildReorderQueueSetup(writer, wmi, sizeof wmi, 0, kApMac, tid, bus, answer.window);
    CHECK(n > kWmiCmdHeaderBytes);
    uint32_t bytes = 0;
    const uint8_t *setup = wmiFind(wmi + kWmiCmdHeaderBytes, n - kWmiCmdHeaderBytes, kWmiTagReorderQueueSetupCmd, &bytes);
    CHECK(setup && bytes == kWmiReorderQueueSetupWords * 4);
    const uint64_t binding = wmiGet(setup, 4) | uint64_t(wmiGet(setup, 5)) << 32;
    CHECK(binding == bus && wmiGet(setup, 3) == tid && wmiGet(setup, 8) == answer.window);
    // Firmware reads the named memory after REO consumes the command. Both must see the same agreement.
    CHECK(std::equal(expected.begin(), expected.end(), memory.data() + (binding - kPoolBus)));
  }

  CHECK(pool.used == used && pool.takes == 2 && pool.wraps == 0);
  std::printf("Bound descriptors: %u agreements, %u setup takes, %u wraps\n", kAgreements, pool.takes, pool.wraps);
}
}  // namespace

int main()
{
  testFreshDescriptorsWrap();
  testBoundDescriptorsUnderChurn();
  std::puts("addba_churn_host: all checks passed");
  return 0;
}
