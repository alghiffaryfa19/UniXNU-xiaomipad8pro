// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../AdspIcc.h"
#include "../PianoAdsp.h"
#include "../QcomMdt.h"
#include "../Sm8750Scm.h"
#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

static void put(uint8_t *at, uint32_t value, unsigned bytes)
{
    for (unsigned i = 0; i < bytes; ++i)
        at[i] = uint8_t(value >> (8 * i));
}

static std::unique_ptr<Sm8750CmdDb> fixture(uint32_t unit)
{
    auto db = std::make_unique<Sm8750CmdDb>();
    db->bytes = Sm8750CmdDbBytes;
    auto *p = db->snapshot;
    put(p + 4, Sm8750CmdDbMagic, 4);
    put(p + 8, Sm8750CmdDbSlaveBcm, 2);
    put(p + 12, 7 * 24, 2);
    put(p + 14, 7, 2);
    constexpr const char *names[] = {"LP0", "CE0", "SN3", "SN0", "SH1", "SH0", "MC0"};
    constexpr unsigned vcd[] = {2, 4, 1, 1, 3, 3, 0};
    for (unsigned i = 0; i < 7; ++i) {
        auto *entry = p + Sm8750CmdDbDataOffset + 24 * i;
        std::memcpy(entry, names[i], 3);
        put(entry + 16, 0x50000 + 4 * i, 4);
        put(entry + 20, 8, 2);
        put(entry + 22, 8 * i, 2);
        auto *aux = p + Sm8750CmdDbDataOffset + 7 * 24 + 8 * i;
        put(aux, unit, 4);
        put(aux + 4, 16, 2);
        put(aux + 6, vcd[i], 1);
    }
    return db;
}

static void testVoteWords()
{
    adspicc::Vote vote;
    auto db = fixture(UINT32_MAX); // Keep x and y below saturation to check width, channels and both paths.
    assert(adspicc::build(*db, vote) == 0);
    constexpr unsigned order[] = {6, 2, 3, 0, 4, 5, 1};
    constexpr uint32_t expected[] = {
        0x61f40fa0, 0x20fa03e8, 0x60fa03e8, 0x60fa03e8, 0x20000001, 0x607cc3e8, 0x61f407d0,
    };
    assert(vote.request.count == 7 && vote.request.wait_mask == 0x6d && vote.maskVotes == 0x10);
    for (unsigned i = 0; i < 7; ++i) {
        assert(!std::strcmp(vote.names[i], adspicc::kPathBcms[order[i]].name));
        assert(vote.request.cmd[i].addr == 0x50000 + 4 * order[i]);
        assert(vote.request.cmd[i].data == expected[i]);
    }

    db = fixture(4800000);
    assert(adspicc::build(*db, vote) == 0);
    for (unsigned i = 0; i < 7; ++i) {
        const uint32_t word = vote.request.cmd[i].data;
        assert((word & 0x3fffffffu) == (i == 4 ? 0x20000001u : 0x2fffffffu));
    }

    auto *snapshot = db->snapshot;
    snapshot[Sm8750CmdDbDataOffset + 24 * 6] = 'X'; // Missing MC0, before any write.
    assert(adspicc::build(*db, vote) == Sm8750RpmhNotFound);
    db = fixture(0);
    assert(adspicc::build(*db, vote) == Sm8750RpmhCorrupt);

    std::puts("PASS: ADSP ICC path values and command database validation");
}

namespace {
constexpr uint64_t kCmdDb = 0x81c60000, kCmdDbSize = Sm8750CmdDbBytes;
constexpr uint32_t kPasAdsp = 1, kPasDtb = 36;
constexpr uint32_t kIrqStatus = Sm8750RpmhTcsBase + 4, kIrqClear = Sm8750RpmhTcsBase + 8;
constexpr uint32_t kControl = Sm8750RpmhTcsBase + 0x24, kStatus = Sm8750RpmhTcsBase + 0x28;
constexpr uint32_t kCmdEnable = Sm8750RpmhTcsBase + 0x2c;

struct Window { const uint8_t *db = nullptr; };
struct Image { QcomMdtImage mdt{}; };
struct { uint32_t stop = 0, loadFirst = 0; } gKnobs;
int gStage, gCurrent;
int64_t gScmX0;
uint64_t gScmX1;
Window gRsc;
Sm8750Scm gScm;

struct Fixture {
    std::vector<std::string> events;
    std::unique_ptr<Sm8750CmdDb> db = fixture(UINT32_MAX);
    uint32_t regs[(Sm8750RpmhTcsBase + Sm8750RpmhActiveTcs * Sm8750RpmhTcsStride) / 4]{};
    int bootArg = -1;
    unsigned reads = 0, writes = 0, maps = 0;
    bool failPas = false;
};
Fixture *host;

bool PE_parse_boot_argn(const char *name, uint32_t *value, size_t size)
{
    assert(std::strcmp(name, "piano-adsp-icc") == 0 && size == sizeof *value);
    if (host->bootArg < 0) return false;
    *value = static_cast<uint32_t>(host->bootArg);
    return true;
}

void IOLog(const char *format, ...)
{
    char line[512];
    va_list args;
    va_start(args, format);
    const int length = std::vsnprintf(line, sizeof line, format, args);
    va_end(args);
    assert(length >= 0 && static_cast<size_t>(length) < sizeof line);
    host->events.emplace_back(line);
}

void *IOMallocData(size_t bytes) { return std::malloc(bytes); }
void IOFreeData(void *buffer, size_t) { std::free(buffer); }
void IOSleep(unsigned) {}
void IODelay(unsigned) {}
uint64_t nowUs(void *) { return 0; }
void probeCarveout(const char *, uint64_t) {}
int prepareMetadata(Image &, uint64_t *phys) { *phys = 0x1000; return 0; }
int loadSegments(Image &, uint64_t, uint64_t) { return 0; }

bool mapWindow(Window &window, uint64_t base, uint64_t bytes)
{
    assert(base == kCmdDb && bytes == kCmdDbSize);
    ++host->maps;
    window.db = host->db ? host->db->snapshot : nullptr;
    return window.db != nullptr;
}
void unmap(Window &window) { window = {}; }

uint32_t rd(const Window &window, uint32_t offset)
{
    assert(offset % 4 == 0);
    if (!window.db) {
        assert(&window == &gRsc && offset < sizeof host->regs);
        return host->regs[offset / 4];
    }
    assert(offset < kCmdDbSize);
    uint32_t value;
    std::memcpy(&value, window.db + offset, sizeof value);
    return value;
}

void wr(const Window &window, uint32_t offset, uint32_t value)
{
    assert(&window == &gRsc && offset % 4 == 0 && offset < sizeof host->regs);
    host->regs[offset / 4] = value;
    if (offset == kIrqClear) host->regs[kIrqStatus / 4] &= ~value;
    if (offset != kControl || !(value & Sm8750RpmhAmcTrigger)) return;
    const uint32_t count = host->regs[kCmdEnable / 4];
    if (count == 1) {
        ++host->reads;
    } else {
        assert(count == (1u << adspicc::kCount) - 1);
        ++host->writes;
        host->events.emplace_back("RSC: seven BCM writes triggered");
    }
    host->regs[kIrqStatus / 4] |= 1;
}

int smc(void *, uint64_t regs[8])
{
    if (regs[0] == SM8750_SCM_PAS_AUTH_AND_RESET) {
        assert(regs[2] == kPasAdsp || regs[2] == kPasDtb);
        host->events.emplace_back(regs[2] == kPasAdsp ? "SMC: DSP reset" : "SMC: DTB reset");
        regs[1] = host->failPas ? 1 : 0;
    } else {
        assert(regs[0] == SM8750_SCM_PAS_INIT_IMAGE || regs[0] == SM8750_SCM_PAS_MEM_SETUP);
        regs[1] = 0;
    }
    regs[0] = 0;
    return 0;
}

#include "AdspPasSource.inc"

size_t position(std::string_view prefix)
{
    const auto &events = host->events;
    return static_cast<size_t>(std::find_if(events.begin(), events.end(),
        [prefix](const std::string &line) { return line.starts_with(prefix); }) - events.begin());
}

void testPas(const char *test, int bootArg, int stop, bool dtb, int voteError, bool failPas = false)
{
    Fixture state;
    host = &state;
    state.bootArg = bootArg;
    state.failPas = failPas;
    if (voteError == -ENXIO) state.db.reset();
    state.regs[0] = 0x30800;
    state.regs[0xc / 4] = (7u << 12) | (16u << 27);
    state.regs[kStatus / 4] = voteError == Sm8750RpmhBusy ? 0 : 1;
    gKnobs.stop = static_cast<uint32_t>(stop);
    const Sm8750ScmOps ops{nullptr, smc, nowUs, [](void *, uint32_t) {}, nullptr, nullptr, nullptr, nullptr};
    Sm8750ScmInit(&gScm, &ops);
    Image image;
    image.mdt.relocatable = 1;
    image.mdt.min_address = 0x1000;
    image.mdt.max_address = 0x2000;
    const int rc = startImageHeld(image, dtb ? "DTB" : "DSP", dtb ? kPasDtb : kPasAdsp, 0x1000, 0x1000,
                                  dtb ? PianoAdspDtbMeta : PianoAdspMeta);
    const size_t missing = state.events.size();
    const size_t decision = position("PianoPower: adsp: ICC before DSP PAS step 17:");
    const size_t result = position("PianoPower: adsp: ICC rproc_ddr/crypto_ddr");
    const size_t begin = position("PianoPower: adsp: step 17 (DSP PAS auth_and_reset): begin: DSP");
    const size_t reset = position("SMC: DSP reset");
    const size_t done = position("PianoPower: adsp: step 17 done:");
    const bool voted = !stop && !dtb && bootArg != 0;
    assert(state.maps == unsigned(voted));
    assert(state.writes == unsigned(voted && !voteError));
    assert(state.reads == (voted && !voteError ? adspicc::kCount : 0));
    if (stop || dtb) {
        assert(decision == missing && result == missing && begin == missing && reset == missing && done == missing);
        assert(rc == (stop ? 1 : 0));
        assert((position("SMC: DTB reset") < missing) == dtb);
        assert((position("PianoPower: adsp: step 17 (DSP PAS auth_and_reset) not started:") < missing) == bool(stop));
    } else {
        assert(decision < begin && begin < reset && reset < missing);
        assert(rc == (failPas ? -3 : 0));
        assert(failPas ? done == missing : reset < done && done < missing);
        const std::string source = bootArg < 0 ? "1 (default), voting" :
            (bootArg == 0 ? "0 (boot arg), skipped" : "1 (boot arg), voting");
        assert(state.events[decision] == "PianoPower: adsp: ICC before DSP PAS step 17: piano-adsp-icc=" + source + "\n");
        if (voted) {
            assert(decision < result && result < begin);
            const auto &line = state.events[result];
            assert(line.find("rc=" + std::to_string(voteError) + " RSC step=") != std::string::npos);
            if (!voteError) {
                const size_t trigger = position("RSC: seven BCM writes triggered");
                assert(decision < trigger && trigger < result && line.find(" MC0=0x") != std::string::npos);
            }
        } else {
            assert(result == missing);
        }
    }
    dropAdspIcc();
    assert(!gIccAttempted);
    std::printf("PASS: PAS path %s\n", test);
    if (decision < missing) std::fputs(state.events[decision].c_str(), stdout);
    if (result < missing) std::fputs(state.events[result].c_str(), stdout);
    if (begin < missing) std::fputs(state.events[begin].c_str(), stdout);
}
} // namespace

int main()
{
    testVoteWords();
    testPas("default on", -1, 0, false, 0);
    testPas("explicit on", 1, 0, false, 0);
    testPas("explicit off", 0, 0, false, 0);
    testPas("step 17 stopped", -1, PianoAdspAuth, false, 0);
    testPas("DTB PAS 36", -1, 0, true, 0);
    testPas("cmd-db map failure", -1, 0, false, -ENXIO);
    testPas("no idle RSC TCS", -1, 0, false, Sm8750RpmhBusy);
    testPas("PAS rejection after ICC vote", -1, 0, false, 0, true);
}
