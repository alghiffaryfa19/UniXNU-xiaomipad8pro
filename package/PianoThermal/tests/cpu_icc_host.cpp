// SPDX-License-Identifier: GPL-2.0-or-later
#include "../../PianoPower/CpuIcc.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <memory>

static void put(uint8_t *at, uint32_t value, unsigned bytes)
{
    for (unsigned i = 0; i < bytes; ++i)
        at[i] = uint8_t(value >> (8 * i));
}

static std::unique_ptr<Sm8750CmdDb> fixture(uint32_t unit)
{
    constexpr const char *names[] = {"SH1", "SH0", "MC0", "ACV"};
    constexpr unsigned vcd[] = {3, 3, 0, 0};
    constexpr unsigned count = sizeof names / sizeof names[0];
    auto db = std::make_unique<Sm8750CmdDb>();
    db->bytes = Sm8750CmdDbBytes;
    auto *p = db->snapshot;
    put(p + 4, Sm8750CmdDbMagic, 4);
    put(p + 8, Sm8750CmdDbSlaveBcm, 2);
    put(p + 12, count * 24, 2);
    put(p + 14, count, 2);
    for (unsigned i = 0; i < count; ++i) {
        auto *entry = p + Sm8750CmdDbDataOffset + 24 * i;
        std::memcpy(entry, names[i], 3);
        put(entry + 16, 0x50000 + 4 * i, 4);
        put(entry + 20, 8, 2);
        put(entry + 22, 8 * i, 2);
        auto *aux = p + Sm8750CmdDbDataOffset + count * 24 + 8 * i;
        put(aux, unit, 4);
        put(aux + 4, 16, 2);
        put(aux + 6, vcd[i], 1);
    }
    return db;
}

static void testCpuPath()
{
    auto db = fixture(4000000);
    cpuicc::Path path;
    assert(path.discover(*db) == 0);
    uint32_t mask = 0;
    const auto idle = path.request(0, mask);
    assert(!idle.count && !idle.wait_mask && !mask);
    const auto mid = path.request(cpuicc::kPeakKBps[1], mask);
    assert(mid.count == 4 && mid.wait_mask == 0xa && mask == 0x6);
    assert(mid.cmd[0].addr == 0x50008 && mid.cmd[0].data == Sm8750BcmCommand(0, 1, 0, 10944)); // MC0
    assert(mid.cmd[1].addr == 0x5000c && mid.cmd[1].data == Sm8750BcmCommand(1, 1, 0, 1));     // ACV
    assert(mid.cmd[2].addr == 0x50000 && mid.cmd[2].data == Sm8750BcmCommand(0, 1, 0, 1));     // SH1
    assert(mid.cmd[3].addr == 0x50004 && mid.cmd[3].data == Sm8750BcmCommand(1, 1, 0, 2736));  // SH0
    const auto high = path.request(cpuicc::kPeakKBps[2], mask);
    assert(high.cmd[0].data == Sm8750BcmCommand(0, 1, 0, 0x3fff));
    assert(high.cmd[3].data == Sm8750BcmCommand(1, 1, 0, 4761));
    db->snapshot[Sm8750CmdDbDataOffset + 24 * 3] = 'X';
    assert(path.discover(*db) == Sm8750RpmhNotFound);
    db = fixture(0);
    assert(path.discover(*db) == Sm8750RpmhCorrupt);

    cpuicc::Demand demand;
    constexpr uint64_t ms = 1000000;
    assert(demand.update(1 * ms, true, true, 199, 1499, false) == 0);
    assert(demand.update(2 * ms, true, true, 200, 200, false) == 10944000);
    assert(demand.update(3 * ms, true, true, 500, 500, false) == 19046400);
    assert(demand.update(4 * ms, true, true, 100, 100, false) == 19046400);
    assert(demand.update(963 * ms, true, true, 100, 100, false) == 19046400);
    assert(demand.update(964 * ms, true, true, 100, 100, false) == 0);
    assert(demand.update(965 * ms, true, false, -1, 0, true) == 19046400);
    assert(demand.update(966 * ms, false, false, -1, 0, true) == 0);
    assert(demand.update(967 * ms, true, true, 400, 3000, false) == 19046400);
    assert(demand.update(968 * ms, true, true, -1, 0, false) == 0);
    std::puts("PASS: SM8750 CPU ICC path peak OPPs, VCD order, demand and decay");
}

int main()
{
    testCpuPath();
}
