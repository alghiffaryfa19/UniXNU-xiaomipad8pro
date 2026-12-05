/* SPDX-License-Identifier: MIT */
/* The real NativeAdrenoMaintainPhysicalPages (the physical maintenance path, not a test double) against host doubles of
 * phystokv, gPhysBase/gPhysSize and the preemption pin (GH7 hardening): a page outside the kernel window that lies inside a
 * published piano-extra-ram record is refused loudly (kIOReturnUnsupported, counted), device memory outside every record is
 * skipped silently as before, and an in-window page is maintained with no change. The refusal line itself is the tablet's
 * IOLog (guarded out here); the refusal counter is what the host test pins.
 * host-test: NativeAdrenoCpu.cpp */
#include "XnuMemoryFixture.h"
#include "Adreno830HostCpu.h"
#include "NativeAdrenoMemory.h"
#include "NativeAdrenoKopt.h"
#include "../../../include/PianoExtraRam.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#define CHECK(x) do {if(!(x)){std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);std::exit(1);}}while(0)

/* The board's window: XNU's own DRAM 0x8c0000000..0xc00000000 (dts/piano.dts memory@8c0000000), what phystokv covers. */
extern "C" uint64_t gPhysBase=0x8c0000000ull,gPhysSize=0x340000000ull;
/* The kernel's physical-to-virtual alias, doubled: every in-window page maps into this host buffer, where the maintenance
 * runs the cache instructions for real (the host is arm64). The kernel's phystokv faults on pages outside the window,
 * so the double fails the test if the driver asks for one. */
namespace {
char *alias=nullptr;
unsigned phystokv_calls=0,barriers=0;
uint64_t invalid_alias_page=0;
size_t line_bytes=64;
std::vector<std::pair<unsigned,uintptr_t>> cache_lines;
}
constexpr size_t kFramePages=(3200*2136*4+4095)/4096;   /* packed BGRA at the panel's dimensions */
constexpr size_t kAliasBytes=2*kFramePages*4096;
extern "C" vm_offset_t phystokv(uint64_t pa)
{
    CHECK(pa>=gPhysBase && pa-gPhysBase<gPhysSize);
    ++phystokv_calls;
    if(pa==invalid_alias_page)return 0;
    return reinterpret_cast<vm_offset_t>(alias)+(pa-gPhysBase)%kAliasBytes;
}
extern "C" uint64_t mach_absolute_time(void) {static uint64_t now;return ++now;}
/* DminLine defaults to 64 bytes. A line larger than 4 KiB tests refusal before any cache instruction. */
extern "C" uint64_t host_ctr_el0(void) {return uint64_t(__builtin_ctzl(line_bytes/4))<<16;}
extern "C" void pmap_set_cache_attributes(ppnum_t,unsigned) {}
extern "C" unsigned pmap_cache_attributes(ppnum_t) {return VM_WIMG_WCOMB;}
extern "C" volatile uint32_t native_adreno_kopt=NativeAdrenoKoptAll;   /* NativeAdrenoKoptOn reads it; defined elsewhere on the tablet */
extern "C" volatile uint64_t native_adreno_cache_stats[5];             /* defined by NativeAdrenoCpu.cpp: time, bytes, longest, passes, WC pages */
extern "C" volatile uint64_t native_adreno_extra_ram_refusals;         /* defined by NativeAdrenoCpu.cpp */

/* The published property as DarwinBoot writes it: 24-byte little-endian {base,size,bank,use} records, zero padding to kMaxRuns. */
static void put(uint8_t *p,uint64_t v,unsigned bytes) {for(unsigned i=0;i<bytes;++i)p[i]=uint8_t(v>>(8*i));}
static std::vector<uint8_t> property(std::initializer_list<pianoxram::Run> runs)
{
    std::vector<uint8_t> bytes(pianoxram::kMaxRuns*pianoxram::kRecordBytes,0);
    uint8_t *p=bytes.data();
    for(const pianoxram::Run &run:runs) {
        put(p,run.base,8);put(p+8,run.size,8);put(p+16,run.bank,4);put(p+20,run.use,4);
        p+=pianoxram::kRecordBytes;
    }
    return bytes;
}
/* What the boot publishes on this board (run-1130-0137: 15 records): the video arena run, the region1 GPU run, an S3
 * stage-3 video run, and the firmware framebuffer and the region1 hole — records the validator refuses, which are
 * never driver DRAM (the framebuffer is the device memory the display hand-off imports, at 0xfc800000). */
static const pianoxram::Run kModem{0x89e00000ull,274ull<<20,pianoxram::Region0,pianoxram::UseVideo};
static const pianoxram::Run kRegion1A{0x880000000ull,758ull<<20,pianoxram::Region1,pianoxram::UseGpu};
static const pianoxram::Run kDxeVideo{0xbda00000ull,154ull<<20,pianoxram::Region0,pianoxram::UseVideo};
static const pianoxram::Run kSplash{0xfc400000ull,64ull<<20,pianoxram::Region0,pianoxram::UseDisplay};
static const pianoxram::Run kRegion1Hole{0x8b7500000ull,139ull<<20,pianoxram::Region1,pianoxram::UseGpu};

static unsigned refusals() {return unsigned(__atomic_load_n(&native_adreno_extra_ram_refusals,__ATOMIC_RELAXED));}
/* One published run: every page of the span is refused loudly, phystokv is never asked, the CPU is left unpinned. */
static void expectRefuse(uint64_t pa,size_t bytes,NativeAdrenoCacheOperation op,unsigned expected_refusals)
{
    phystokv_calls=0;
    CHECK(NativeAdrenoMaintainPhysicalPages(pa,bytes,op)==kIOReturnUnsupported);
    CHECK(refusals()==expected_refusals);
    CHECK(phystokv_calls==0);
    CHECK(host_preemption_pins==0);
}
/* Device memory or an in-window span: the path answers as it does today; the doubles show what it touched. */
static unsigned maintain(uint64_t pa,size_t bytes,NativeAdrenoCacheOperation op,IOReturn expected)
{
    phystokv_calls=0;
    const uint64_t passes_before=__atomic_load_n(&native_adreno_cache_stats[3],__ATOMIC_RELAXED);
    const uint64_t bytes_before=__atomic_load_n(&native_adreno_cache_stats[1],__ATOMIC_RELAXED);
    CHECK(NativeAdrenoMaintainPhysicalPages(pa,bytes,op)==expected);
    CHECK(host_preemption_pins==0);
    const uint64_t passes=__atomic_load_n(&native_adreno_cache_stats[3],__ATOMIC_RELAXED);
    CHECK(passes==passes_before+1 && __atomic_load_n(&native_adreno_cache_stats[1],__ATOMIC_RELAXED)==bytes_before+bytes);
    return phystokv_calls;
}

static void traceStart()
{
    barriers=0;
    cache_lines.clear();
    host_cache_barrier=[] {CHECK(host_preemption_pins==1);++barriers;};
    host_cache_line=[](unsigned op,uintptr_t at) {CHECK(host_preemption_pins==1);cache_lines.emplace_back(op,at);};
}
static void traceStop()
{
    CHECK(host_preemption_pins==0);
    host_cache_line=nullptr;
    host_cache_barrier=nullptr;
}
static void crossSpanBatches()
{
    std::vector<NativeAdrenoPhysicalSpan> spans;
    for(size_t page=0;page<kFramePages;++page)spans.push_back({page*4096,gPhysBase+page*8192,4096});
    traceStart();
    for(const auto &span:spans)
        CHECK(NativeAdrenoMaintainPhysicalPages(span.physical,span.bytes,NativeAdrenoCleanInvalidate)==kIOReturnSuccess);
    CHECK(barriers==2*kFramePages && cache_lines.size()==kFramePages*4096/line_bytes);
    const auto legacy=cache_lines;
    const unsigned legacy_barriers=barriers;
    traceStart();
    CHECK(NativeAdrenoMaintainPhysicalSpans(spans.data(),spans.size(),0,kFramePages*4096,NativeAdrenoCleanInvalidate)==kIOReturnSuccess);
    CHECK(cache_lines==legacy && barriers==2*((kFramePages+63)/64));
    std::printf("Physical cache ops per fragmented surface pass: dc %zu -> %zu, dsb %u -> %u (one 3200x2136 BGRA frame)\n",
                legacy.size(),cache_lines.size(),legacy_barriers,barriers);

    /* A subrange starts inside the first span, crosses a contiguous alias at its boundary, and ends before the last page. */
    const NativeAdrenoPhysicalSpan adjacent[]={{0,gPhysBase,8192},{8192,gPhysBase+8192,8192}};
    for(auto op:{NativeAdrenoClean,NativeAdrenoCleanInvalidate,NativeAdrenoInvalidate}) {
        traceStart();
        CHECK(NativeAdrenoMaintainPhysicalSpans(adjacent,2,4096,8192,op)==kIOReturnSuccess);
        CHECK(barriers==2 && cache_lines.size()==8192/line_bytes);
        for(size_t i=0;i<cache_lines.size();++i)
            CHECK(cache_lines[i]==std::make_pair(unsigned(op),reinterpret_cast<uintptr_t>(alias)+4096+i*line_bytes));
    }

    const NativeAdrenoPhysicalSpan mixed[]={{0,gPhysBase,4096},{4096,kSplash.base,4096},{8192,gPhysBase+8192,4096}};
    traceStart();
    CHECK(NativeAdrenoMaintainPhysicalSpans(mixed,3,0,12288,NativeAdrenoClean)==kIOReturnSuccess);
    CHECK(barriers==2 && cache_lines.size()==8192/line_bytes);
    CHECK(cache_lines[4096/line_bytes].second==reinterpret_cast<uintptr_t>(alias)+8192);
    traceStart();
    CHECK(NativeAdrenoMaintainPhysicalSpans(mixed+1,1,4096,4096,NativeAdrenoClean)==kIOReturnSuccess);
    CHECK(barriers==2 && cache_lines.empty());

    const NativeAdrenoPhysicalSpan blocked[]={{0,gPhysBase,4096},{4096,kModem.base,4096},{8192,gPhysBase+8192,4096}};
    const unsigned previous_refusals=refusals();
    traceStart();
    CHECK(NativeAdrenoMaintainPhysicalSpans(blocked,3,0,12288,NativeAdrenoClean)==kIOReturnUnsupported);
    CHECK(refusals()==previous_refusals+1 && cache_lines.size()==4096/line_bytes);
    invalid_alias_page=gPhysBase+8192;
    traceStart();
    CHECK(NativeAdrenoMaintainPhysicalSpans(mixed,3,0,12288,NativeAdrenoClean)==kIOReturnUnsupported);
    CHECK(cache_lines.size()==4096/line_bytes);
    invalid_alias_page=0;
    line_bytes=8192;
    traceStart();
    CHECK(NativeAdrenoMaintainPhysicalSpans(mixed,3,0,12288,NativeAdrenoClean)==kIOReturnUnsupported);
    CHECK(barriers==0 && cache_lines.empty());
    line_bytes=64;
    traceStop();
    const NativeAdrenoPhysicalSpan broken[]={{0,gPhysBase,4096},{8192,gPhysBase+4096,4096}};
    CHECK(NativeAdrenoMaintainPhysicalSpans(broken,2,0,12288,NativeAdrenoClean)==kIOReturnBadArgument);
    CHECK(NativeAdrenoMaintainPhysicalSpans(adjacent,2,0,20480,NativeAdrenoClean)==kIOReturnBadArgument);
    CHECK(NativeAdrenoMaintainPhysicalSpans(adjacent,2,SIZE_MAX-4095,8192,NativeAdrenoClean)==kIOReturnBadArgument);
    std::puts("PASS: 12 cross-span cache cases (identical line trace, barrier count, subranges, device and extra RAM, and refusals)");
}

int main()
{
    if(posix_memalign(reinterpret_cast<void **>(&alias),4096,kAliasBytes))std::abort();
    std::memset(alias,0xa5,kAliasBytes);
    const std::vector<uint8_t> prop=property({kModem,kRegion1A,kDxeVideo,kSplash,kRegion1Hole});
    NativeAdrenoInstallPublishedExtraRam(prop.data(),prop.size());
    /* The shared parser keeps exactly the records the validator accepts, whatever use tag each serves, in record order;
     * the refused ones (never-use splash, the region1 hole) are not DRAM and the stage-3 record is kept as published. */
    pianoxram::Run runs[pianoxram::kMaxRuns];
    CHECK(pianoxram::loadAcceptedRuns(prop.data(),prop.size(),gPhysBase,gPhysSize,runs,pianoxram::kMaxRuns)==3);
    CHECK(runs[0].base==kModem.base && runs[0].size==kModem.size);
    CHECK(runs[1].base==kRegion1A.base && runs[1].size==kRegion1A.size);
    CHECK(runs[2].base==kDxeVideo.base && runs[2].size==kDxeVideo.size);

    /* Published DRAM outside the window: refused loudly, one refusal per call, at the record interior, at region1,
     * at a stage-3 record and at the last page of a record. */
    expectRefuse(kModem.base,4*4096ull,NativeAdrenoClean,1);
    expectRefuse(kRegion1A.base+0x100000,4096ull,NativeAdrenoCleanInvalidate,2);
    expectRefuse(kDxeVideo.base,2*4096ull,NativeAdrenoInvalidate,3);
    expectRefuse(kModem.base+kModem.size-4096ull,4096ull,NativeAdrenoClean,4);
    /* A span whose first page is device memory and whose second page is a published record: the refusal lands on that page. */
    phystokv_calls=0;
    CHECK(NativeAdrenoMaintainPhysicalPages(kModem.base-4096ull,2*4096ull,NativeAdrenoClean)==kIOReturnUnsupported);
    CHECK(refusals()==5 && phystokv_calls==0 && host_preemption_pins==0);

    /* Device memory: skipped silently as now, nothing maintained through phystokv; the refused splash record (the
     * firmware framebuffer the display hand-off imports at 0xfc800000) and the region1 hole stay device, not published. */
    const unsigned refusals_before=refusals();
    CHECK(maintain(0xfc800000ull,2*4096ull,NativeAdrenoCleanInvalidate,kIOReturnSuccess)==0);   /* the splash */
    CHECK(maintain(0x8b7500000ull+4096ull,4096ull,NativeAdrenoClean,kIOReturnSuccess)==0);      /* the region1 hole */
    CHECK(maintain(kModem.base+kModem.size,4096ull,NativeAdrenoClean,kIOReturnSuccess)==0);     /* one page past a record */
    CHECK(refusals()==refusals_before);
    /* A span across the window edge: the in-window page is maintained, the page past the end (device) is skipped. */
    CHECK(maintain(gPhysBase+gPhysSize-4096ull,2*4096ull,NativeAdrenoClean,kIOReturnSuccess)==1);

    /* In-window pages: maintained as before — phystokv is asked for every page, the cache operations run on the alias,
     * the pass counters move, the CPU pin balances across the runs (70 pages is two runs of the 64-page cap).
     * (The host runs Clean and CleanInvalidate. The cross-span test traces Invalidate without executing it at EL0.) */
    CHECK(maintain(gPhysBase+0x100000,2*4096ull,NativeAdrenoClean,kIOReturnSuccess)==2);
    CHECK(maintain(gPhysBase+0x100000,4096ull,NativeAdrenoCleanInvalidate,kIOReturnSuccess)==1);
    CHECK(maintain(gPhysBase+0x100000,70*4096ull,NativeAdrenoCleanInvalidate,kIOReturnSuccess)==70);

    /* Nothing published (no property, the state before the records existed): every out-of-window page classifies as
     * device memory and the silent skip is the behaviour again. */
    NativeAdrenoInstallPublishedExtraRam(nullptr,0);
    CHECK(maintain(kModem.base,4096ull,NativeAdrenoClean,kIOReturnSuccess)==0);
    CHECK(refusals()==refusals_before);
    NativeAdrenoInstallPublishedExtraRam(prop.data(),prop.size());   /* back: the published records refuse again */
    expectRefuse(kModem.base,4096ull,NativeAdrenoClean,refusals_before+1);

    /* Argument controls unchanged: zero and unaligned, the op range, the address width, physical 0. */
    CHECK(NativeAdrenoMaintainPhysicalPages(kModem.base,0,NativeAdrenoClean)==kIOReturnBadArgument);
    CHECK(NativeAdrenoMaintainPhysicalPages(kModem.base+1,4096,NativeAdrenoClean)==kIOReturnBadArgument);
    CHECK(NativeAdrenoMaintainPhysicalPages(kModem.base,4095,NativeAdrenoClean)==kIOReturnBadArgument);
    CHECK(NativeAdrenoMaintainPhysicalPages(kModem.base,4096,NativeAdrenoCacheOperation(NativeAdrenoInvalidate+1))==kIOReturnBadArgument);
    CHECK(NativeAdrenoMaintainPhysicalPages(0,4096,NativeAdrenoClean)==kIOReturnBadArgument);
    CHECK(NativeAdrenoMaintainPhysicalPages(0xFFFFFFFFFFFFF000ull,8192,NativeAdrenoClean)==kIOReturnBadArgument);   /* address width */
    CHECK(maintain(0xFFFFFFFFFFFFE000ull,4096ull,NativeAdrenoClean,kIOReturnSuccess)==0);                          /* far device PA: skipped */

    /* The attribute paths keep refusing out-of-window spans (the pmap cannot re-attribute pages it does not manage),
     * and still accept an in-window span. */
    const NativeAdrenoPhysicalSpan device[]={{0,0xfc800000ull,2*4096}};
    const NativeAdrenoPhysicalSpan published[]={{0,kModem.base,2*4096}};
    uint32_t reset=0;
    CHECK(NativeAdrenoSetPagesCacheMode(device,1,true)==kIOReturnBadArgument);
    CHECK(NativeAdrenoSetPagesCacheMode(published,1,true)==kIOReturnBadArgument);
    CHECK(NativeAdrenoReassertWriteCombined(device,1,&reset)==kIOReturnBadArgument);
    CHECK(NativeAdrenoReassertWriteCombined(published,1,&reset)==kIOReturnBadArgument);
    const NativeAdrenoPhysicalSpan inw[]={{0,gPhysBase+0x100000,2*4096}};
    CHECK(NativeAdrenoSetPagesCacheMode(inw,1,true)==kIOReturnSuccess);
    CHECK(NativeAdrenoReassertWriteCombined(inw,1,&reset)==kIOReturnSuccess);

    crossSpanBatches();
    std::free(alias);
    std::printf("PASS: physical maintenance classifies pages outside the kernel window: 5 published-DRAM spans refused "
                "loudly (record interior, region1, stage-3, record end, mixed span), 5 device-memory spans skipped "
                "silently (splash, region1 hole, past-record, nothing-published, far PA), 4 in-window maintenance runs "
                "(phystokv per page, cache ops on the alias, pin balanced across runs, window edge split), the shared "
                "parser keeps the accepted records only, 6 argument controls, the attribute paths still refuse out-of-window\n");
    std::puts("Host doubles only: no tablet window, no real phystokv, no real IOLog; the refusal line is the tablet's.");
    return 0;
}
