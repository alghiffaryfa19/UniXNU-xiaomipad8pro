/* SPDX-License-Identifier: MIT */
/* Deliberately small authored host doubles, not original XNU headers or ABI.
 * Host doubles of the kernel headers NativeAdrenoCpu.cpp includes: the preemption pin the cache runs take, the page
 * sizes its CPU query reads, and the pmap's page cache attributes. phystokv and gPhysBase/gPhysSize (the kernel's own
 * DRAM window) are the test's own doubles, since the test decides what the window and the alias cover. */
#ifndef ADRENO830_HOST_CPU_H
#define ADRENO830_HOST_CPU_H
#include <cstddef>
#include <cstdint>
using ppnum_t=unsigned;
using vm_offset_t=uint64_t;
/* The page sizes NativeAdrenoQueryCpu4K reads; the host runs at 4 KiB everywhere, so the query's shape holds. */
constexpr uint64_t PAGE_SIZE=4096;
inline uint64_t page_size=4096;
inline void *kernel_map=reinterpret_cast<void *>(2);
inline uint64_t vm_map_page_size(void *){return 4096;}
/* The CTR_EL0 read: this kernel traps mrs of it at EL0 and Apple's CTR is non-standard, so the host run gets the
 * value from the test (the tablet's line-size layout, IminLine at bits 19:16, kept in the double's formula). */
extern "C" uint64_t host_ctr_el0(void);
/* The CPU is pinned while a run of cache operations issues; the double counts the pins so a test watches the balance. */
inline int host_preemption_pins=0;
inline void disable_preemption(){__atomic_add_fetch(&host_preemption_pins,1,__ATOMIC_RELAXED);}
inline void enable_preemption(){__atomic_sub_fetch(&host_preemption_pins,1,__ATOMIC_RELAXED);}
/* The pmap's page cache attributes, at XNU's write-combined shift. The test owns the two entry points. */
enum : unsigned {VM_WIMG_USE_DEFAULT=0x00u,VM_WIMG_WCOMB=0x40u,VM_WIMG_MASK=0x70u};
extern "C" void pmap_set_cache_attributes(ppnum_t,unsigned);
extern "C" unsigned pmap_cache_attributes(ppnum_t);
#endif
