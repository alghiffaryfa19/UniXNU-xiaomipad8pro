/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoMemory.h"
#include "NativeAdrenoKopt.h"
#include "../../include/PianoExtraRam.h"   /* the shared validator: the piano-extra-ram records the boot published */
#include <IOKit/IOLib.h>   /* IOLog for the refusal line */
#include <kern/cpu_data.h>
#include <vm/vm_map.h>
#include <mach/vm_param.h>
#include <kern/clock.h>
#include <vm/memory_types.h>
extern "C" vm_offset_t phystokv(uint64_t pa);
extern "C" uint64_t gPhysBase,gPhysSize;   /* the physical range phystokv covers (the kernel's own DRAM); anything else panics in phystokv */
extern "C" void pmap_set_cache_attributes(ppnum_t pn,unsigned int cacheattr);
extern "C" unsigned int pmap_cache_attributes(ppnum_t pn);
/* Time and bytes of every CPU cache maintenance pass (the board page shows them per submission), and the pages user BOs made
 * write-combined: [0] ticks, [1] bytes, [2] longest pass in ticks, [3] passes, [4] write-combined pages now. */
extern "C" {volatile uint64_t native_adreno_cache_stats[5];}
/* Time spent checking and re-asserting write-combined page attributes (NativeAdrenoReassertWriteCombined), for the board page. */
extern "C" {volatile uint64_t native_adreno_reassert_ticks;}
/* Refusals of physical maintenance against a published extra-RAM page (below), for the rate rule and the board page. */
extern "C" {volatile uint64_t native_adreno_extra_ram_refusals;}
namespace {
/* The piano-extra-ram records the boot published, whatever use tag each one serves, parsed once at start by the board
 * (PianoA830.cpp's configureGpuTier reads /chosen and calls NativeAdrenoInstallPublishedExtraRam). A page inside one is
 * DRAM the drivers own that the kernel does not manage: phystokv has no view of it, yet a silent skip would drop
 * maintenance a future caller could expect (GH7: such a page is refused loudly instead). */
pianoxram::Run gPublishedRuns[pianoxram::kMaxRuns];
volatile unsigned gPublishedRunCount;
/* A physical page the CPU may expect a DRAM view of: inside the kernel's own window (what phystokv covers), or inside
 * a published extra-RAM record. Anything else is device memory (the boot firmware's framebuffer the display hand-off
 * imports): CPU-mapped uncached, no cache line of it exists to maintain and phystokv would panic on it. */
bool dramPageValid(uint64_t page)
{
    if(page>=gPhysBase && page-gPhysBase<gPhysSize)return true;
    const unsigned n=__atomic_load_n(&gPublishedRunCount,__ATOMIC_ACQUIRE);
    for(unsigned i=0;i<n;++i)
        if(page>=gPublishedRuns[i].base && page<gPublishedRuns[i].base+gPublishedRuns[i].size)return true;
    return false;
}
/* The refusal line's rate: the first, then every 10th, 100th, ... refusal — the decade rule NativeAdrenoPublish.h's
 * NativeAdrenoEventNote uses for the session's events (that one is the macOS shell's; this is the same rule), so a
 * storm stays visible at the cost of one line per decade. */
bool refusalLineDue(uint64_t count)
{
    uint64_t mark=1;
    while(mark<count)mark*=10;
    return count && mark==count;
}
}
void NativeAdrenoInstallPublishedExtraRam(const uint8_t *property,size_t bytes)
{
    const unsigned n=pianoxram::loadAcceptedRuns(property,bytes,gPhysBase,gPhysSize,gPublishedRuns,pianoxram::kMaxRuns);
    __atomic_store_n(&gPublishedRunCount,n,__ATOMIC_RELEASE);
}
static void noteMaintenance(uint64_t began,size_t bytes)
{
    const uint64_t ticks=mach_absolute_time()-began;
    __atomic_fetch_add(&native_adreno_cache_stats[0],ticks,__ATOMIC_RELAXED);
    __atomic_fetch_add(&native_adreno_cache_stats[1],bytes,__ATOMIC_RELAXED);
    __atomic_fetch_add(&native_adreno_cache_stats[3],1,__ATOMIC_RELAXED);
    uint64_t longest=__atomic_load_n(&native_adreno_cache_stats[2],__ATOMIC_RELAXED);
    while(ticks>longest && !__atomic_compare_exchange_n(&native_adreno_cache_stats[2],&longest,ticks,true,__ATOMIC_RELAXED,__ATOMIC_RELAXED)) {}
}

IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *out)
{
    if(!out)return kIOReturnBadArgument;
    *out={};
    disable_preemption();
    __asm__ volatile("mrs %0, tcr_el1" : "=r"(out->tcr));
    __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(out->ttbr0));
    __asm__ volatile("mrs %0, ttbr1_el1" : "=r"(out->ttbr1));
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(out->sctlr));
    out->kernel_page_bytes=page_size;
    out->kernel_map_page_bytes=uint64_t(vm_map_page_size(kernel_map));
    enable_preemption();
    bool native=PAGE_SIZE==4096 && out->kernel_page_bytes==4096 && out->kernel_map_page_bytes==4096 &&
        ((out->tcr>>14)&3)==0 && ((out->tcr>>30)&3)==2 &&
        (out->sctlr&1) && (out->ttbr1&UINT64_C(0x0000fffffffff000));
    return native?kIOReturnSuccess:kIOReturnUnsupported;
}
namespace {
/* NativeAdrenoMaintainRuns on this CPU. */
struct CpuRuns {
    NativeAdrenoCacheOperation op;
    void pin() {disable_preemption();}
    void unpin() {enable_preemption();}
    size_t lineBytes() {
        uint64_t ctr;
#ifdef ADRENO830_HOST_TEST
        ctr=host_ctr_el0();
#else
        __asm__ volatile("mrs %0, ctr_el0":"=r"(ctr));
#endif
        return size_t(4)<<((ctr>>16)&15);
    }
    void barrier() {
#ifdef ADRENO830_HOST_TEST
        if(host_cache_barrier)host_cache_barrier();
#endif
        __asm__ volatile("dsb sy":::"memory");
    }
    void maintain(uintptr_t address) {
#ifdef ADRENO830_HOST_TEST
        if(host_cache_line)host_cache_line(op,address);
        if(op==NativeAdrenoInvalidate)return;   /* dc ivac requires EL1. */
#endif
        if(op==NativeAdrenoClean)__asm__ volatile("dc cvac, %0"::"r"(address):"memory");
        else if(op==NativeAdrenoCleanInvalidate)__asm__ volatile("dc civac, %0"::"r"(address):"memory");
        else __asm__ volatile("dc ivac, %0"::"r"(address):"memory");
    }
};
}
static IOReturn maintainOwnedPages(void *mapping,size_t bytes,NativeAdrenoCacheOperation op)
{
    /* Whole owned pages avoid IVAC corruption of a neighbour's dirty line.
     * No Apple coherent-I/O shortcut is used for these noncoherent DMA paths.
     * Pin this CPU while reading its CTR and issuing the cache operations: a run of 64 pages at a time (a 1024 MiB pool was one run, and
     * so was every surface-sized BO outside the pool: no thread of that core ran until it ended), or with pagani-gpu-kopt bit 3 off
     * the whole range. */
    if(!mapping || !bytes || (((uintptr_t)mapping|bytes)&4095) ||
        bytes>UINTPTR_MAX-(uintptr_t)mapping || op>NativeAdrenoInvalidate || op<NativeAdrenoClean)
        return kIOReturnBadArgument;
    CpuRuns runs{op};
    return NativeAdrenoMaintainRuns((uintptr_t)mapping,bytes,NativeAdrenoKoptOn(NativeAdrenoKoptRuns)?size_t(NativeAdrenoMaintainRunBytes):bytes,runs);
}
IOReturn NativeAdrenoMaintainOwnedPages(void *mapping,size_t bytes,NativeAdrenoCacheOperation op)
{
    const uint64_t began=mach_absolute_time();
    const IOReturn status=maintainOwnedPages(mapping,bytes,op);
    if(!status)noteMaintenance(began,bytes);
    return status;
}
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t physical,size_t bytes,NativeAdrenoCacheOperation op)
{
    if(!physical || !bytes || ((physical|bytes)&4095) || physical>UINT64_MAX-bytes || op>NativeAdrenoInvalidate || op<NativeAdrenoClean)
        return kIOReturnBadArgument;
    const uint64_t began=mach_absolute_time();
    /* One barrier pair per run of up to 64 pages instead of per page (an imported 3048x2032 surface is 5952 pages): preemption stays off
     * for a bounded run, and the closing DSB on the issuing core completes every operation of that run. */
    for(size_t offset=0;offset<bytes;) {
        disable_preemption();
        uint64_t ctr;
        #ifdef ADRENO830_HOST_TEST
        ctr=host_ctr_el0();   /* this kernel traps the CTR_EL0 read at EL0: the host test supplies the value */
        #else
        __asm__ volatile("mrs %0, ctr_el0":"=r"(ctr));
        #endif
        const size_t line=(size_t)4<<((ctr>>16)&15);
        if(line>4096) {enable_preemption();return kIOReturnUnsupported;}
#ifdef ADRENO830_HOST_TEST
        if(host_cache_barrier)host_cache_barrier();
#endif
        __asm__ volatile("dsb sy":::"memory");
        for(unsigned run=0;run<64 && offset<bytes;++run,offset+=4096) {
            /* A page outside the kernel's DRAM is device memory (the firmware framebuffer the display hand-off imports): the CPU maps it
             * uncached (kIOMapInhibitCache), no cache line of it exists to maintain, and phystokv would panic on it (int-080: illegal PA
             * 0xb8000000). A published extra-RAM page is not that: it is DRAM the boot published for the drivers (GH7), so the silent
             * skip would drop maintenance a future caller could rely on — refuse it loudly instead. */
            const uint64_t page=physical+offset;
            if(page<gPhysBase || page-gPhysBase>=gPhysSize) {
                if(dramPageValid(page)) {
                    const uint64_t count=__atomic_add_fetch(&native_adreno_extra_ram_refusals,1,__ATOMIC_RELAXED);
                    __asm__ volatile("dsb sy":::"memory");
                    enable_preemption();
                    #ifndef ADRENO830_HOST_TEST
                    if(refusalLineDue(count))IOLog("PianoA830: adreno-cpu: maintenance refused for published extra-RAM page %#llx (no CPU view expected)%s\n",
                        (unsigned long long)page,count>1?", %llu times":"");
                    #else
                    (void)count;(void)refusalLineDue;   /* the line is the tablet's IOLog; the host test checks the counter */
                    #endif
                    return kIOReturnUnsupported;
                }
                continue;
            }
            const vm_offset_t alias=phystokv(page);
            if(!alias) {__asm__ volatile("dsb sy":::"memory");enable_preemption();return kIOReturnUnsupported;}
            for(uintptr_t address=alias,end=alias+4096;address<end;address+=line) {
#ifdef ADRENO830_HOST_TEST
                if(host_cache_line)host_cache_line(op,address);
                if(op==NativeAdrenoInvalidate)continue;
#endif
                if(op==NativeAdrenoClean)__asm__ volatile("dc cvac, %0"::"r"(address):"memory");
                else if(op==NativeAdrenoCleanInvalidate)__asm__ volatile("dc civac, %0"::"r"(address):"memory");
                else __asm__ volatile("dc ivac, %0"::"r"(address):"memory");
            }
        }
#ifdef ADRENO830_HOST_TEST
        if(host_cache_barrier)host_cache_barrier();
#endif
        __asm__ volatile("dsb sy":::"memory");
        enable_preemption();
    }
    noteMaintenance(began,bytes);
    return kIOReturnSuccess;
}
namespace {
constexpr size_t kPageBytes=4096;
constexpr size_t kBatchPages=NativeAdrenoMaintainRunBytes/kPageBytes;
struct CacheRange {
    uintptr_t address;
    size_t bytes;
};
IOReturn maintainPhysicalBatch(const CacheRange *ranges,size_t count,NativeAdrenoCacheOperation op)
{
    CpuRuns cpu{op};
    cpu.pin();
    const size_t line=cpu.lineBytes();
    if(line>kPageBytes) {cpu.unpin();return kIOReturnUnsupported;}
    cpu.barrier();
    for(size_t i=0;i<count;++i) {
        const uintptr_t end=ranges[i].address+ranges[i].bytes;
        for(uintptr_t at=ranges[i].address;at<end;at+=line)cpu.maintain(at);
    }
    cpu.barrier();
    cpu.unpin();
    return kIOReturnSuccess;
}
}
/* The SM8750 physical aperture is permanent. Collect its aliases across BO
 * spans, then pin the issuing CPU for each bounded batch of cache operations. */
IOReturn NativeAdrenoMaintainPhysicalSpans(const NativeAdrenoPhysicalSpan *spans,size_t count,size_t offset,size_t bytes,
    NativeAdrenoCacheOperation op)
{
    if(!spans || !count || !bytes || ((offset|bytes)&(kPageBytes-1)) || offset>SIZE_MAX-bytes ||
        op<NativeAdrenoClean || op>NativeAdrenoInvalidate)return kIOReturnBadArgument;
    const uint64_t began=mach_absolute_time();
    const size_t end=offset+bytes;
    CacheRange ranges[kBatchPages];
    size_t used=0,pages=0;
    bool maintained=false;
    for(size_t i=0;i<count && offset<end;++i) {
        const auto &span=spans[i];
        if(!span.physical || !span.bytes || ((span.offset|span.physical|span.bytes)&(kPageBytes-1)) ||
            span.physical>UINT64_MAX-span.bytes || span.offset>offset)return kIOReturnBadArgument;
        for(uint64_t within=offset-span.offset;within<span.bytes && offset<end;within+=kPageBytes,offset+=kPageBytes) {
            const uint64_t page=span.physical+within;
            if(page<gPhysBase || page-gPhysBase>=gPhysSize) {
                if(!dramPageValid(page))continue;   /* The device mapping is uncached. */
                if(used) {
                    const IOReturn status=maintainPhysicalBatch(ranges,used,op);
                    if(status)return status;
                }
                /* Keep the existing published extra-RAM refusal and its diagnostic. */
                return NativeAdrenoMaintainPhysicalPages(page,kPageBytes,op);
            }
            const uintptr_t alias=phystokv(page);
            if(!alias || (alias&(kPageBytes-1)) || alias>UINTPTR_MAX-kPageBytes) {
                if(used)(void)maintainPhysicalBatch(ranges,used,op);
                return kIOReturnUnsupported;
            }
            if(used && ranges[used-1].address+ranges[used-1].bytes==alias)ranges[used-1].bytes+=kPageBytes;
            else ranges[used++]={alias,kPageBytes};
            if(++pages==kBatchPages) {
                const IOReturn status=maintainPhysicalBatch(ranges,used,op);
                if(status)return status;
                maintained=true;
                used=pages=0;
            }
        }
    }
    if(offset!=end)return kIOReturnBadArgument;
    if(used || !maintained) {
        /* An all-device range still gets the barrier pair of the physical path. */
        const IOReturn status=maintainPhysicalBatch(ranges,used,op);
        if(status)return status;
    }
    noteMaintenance(began,bytes);
    return kIOReturnSuccess;
}
/* A user BO's pages become Normal non-cacheable (write-combined) for every CPU mapping the pmap tracks: the kernel's own mapping and each
 * client view. The views did not get the cache mode their mapping asked for (int-070: Turnip's write-combine view left IB words in a CPU
 * cache line), but they do take the page's own attribute. That is the Linux msm model for its WC BOs: CPU writes reach DRAM, the GPU's
 * non-cacheable reads see them and CPU reads see GPU writes without per-submission maintenance. The physical aperture keeps its cacheable
 * block mapping on this kernel (no __ARM_PTE_PHYSMAP__); nothing writes through it, and the caller cleans and invalidates the pages first.
 * Before the pages go back to the VM they get the default attribute again. */
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *spans,size_t count,bool write_combined)
{
    if(!spans || !count)return kIOReturnBadArgument;
    uint64_t pages=0;
    for(size_t i=0;i<count;++i) {
        const NativeAdrenoPhysicalSpan &span=spans[i];
        if(!span.bytes || ((span.physical|span.bytes)&4095) || span.physical>UINT64_MAX-span.bytes ||
            span.physical<gPhysBase || span.physical+span.bytes-gPhysBase>gPhysSize)return kIOReturnBadArgument;
        pages+=span.bytes/4096;
    }
    for(size_t i=0;i<count;++i)
        for(uint64_t offset=0;offset<spans[i].bytes;offset+=4096)
            pmap_set_cache_attributes((ppnum_t)((spans[i].physical+offset)>>12),write_combined?VM_WIMG_WCOMB:VM_WIMG_USE_DEFAULT);
    if(write_combined)__atomic_fetch_add(&native_adreno_cache_stats[4],pages,__ATOMIC_RELAXED);
    else __atomic_fetch_sub(&native_adreno_cache_stats[4],pages,__ATOMIC_RELAXED);
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *spans,size_t count,uint32_t *reset)
{
    if(!spans || !count || !reset)return kIOReturnBadArgument;
    const uint64_t began=mach_absolute_time();
    for(size_t i=0;i<count;++i) {
        const NativeAdrenoPhysicalSpan &span=spans[i];
        if(!span.bytes || ((span.physical|span.bytes)&4095) || span.physical>UINT64_MAX-span.bytes ||
            span.physical<gPhysBase || span.physical+span.bytes-gPhysBase>gPhysSize)return kIOReturnBadArgument;
        for(uint64_t offset=0;offset<span.bytes;offset+=4096) {
            const ppnum_t pn=(ppnum_t)((span.physical+offset)>>12);
            /* From the default attribute the pmap also cleans and invalidates the page (pmap_sync_wimg), so lines a cacheable view
             * dirtied reach DRAM before the GPU reads it. */
            if((pmap_cache_attributes(pn)&VM_WIMG_MASK)!=VM_WIMG_WCOMB) {pmap_set_cache_attributes(pn,VM_WIMG_WCOMB);++*reset;}
        }
    }
    __atomic_fetch_add(&native_adreno_reassert_ticks,mach_absolute_time()-began,__ATOMIC_RELAXED);
    return kIOReturnSuccess;
}
