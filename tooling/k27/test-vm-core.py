#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the VM core patch train against a staged XNU source tree."""

import argparse
from pathlib import Path
import re
import subprocess
import tempfile
import unittest


class KernelSourceTest(unittest.TestCase):
    xnu = None

    def source(self, path):
        return (self.xnu / path).read_text()

    def tunable(self, text, name, option):
        self.assertRegex(text, rf'TUNABLE\(bool, {name},\s*"{option}", false\);')

    def compile_and_run(self, text):
        with tempfile.TemporaryDirectory(prefix='piano-vm-core-') as scratch:
            binary = Path(scratch) / 'test'
            subprocess.run([
                'cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                '-fsanitize=undefined', '-fno-sanitize-recover=all',
                '-x', 'c', '-', '-o', binary,
            ], input=text, text=True, check=True)
            subprocess.run([binary], check=True)


class HostStatsTests(KernelSourceTest):
    def test_opt_in_preserves_reply_and_caps_repeated_logs(self):
        src = self.source('osfmk/kern/host.c')
        self.tunable(src, 'piano_vm_stats_quiet', 'piano-vm-stats-quiet')
        guard = re.search(r'if \((!piano_vm_stats_quiet .*?)\) \{', src, re.S)
        self.assertIsNotNone(guard)
        self.assertIn('DTRACE_VM2(vm_stats_bad_count', src[guard.end():guard.end() + 1000])
        self.compile_and_run(r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#define os_atomic_load(p, order) (*(p))
#define os_atomic_inc_orig(p, order) ((*(p))++)
static unsigned int logs(bool piano_vm_stats_quiet) {
    unsigned int count = 0;
    uint32_t vm_stats_bad_count_logs = 0;
    for (int i = 0; i < 104; i++) {
        if (''' + guard[1] + r''') {
            count++;
        }
    }
    return count;
}
int main(void) {
    assert(logs(false) == 104);
    assert(logs(true) == 5);
}
''')


class PmapBatchTests(KernelSourceTest):
    def test_batch_stops_at_twig_and_request_boundaries(self):
        src = self.source('osfmk/arm/pmap/pmap.c')
        self.tunable(src, 'piano_pmap_remove_batch', 'piano-pmap-remove-batch')
        cap = src.index('unsigned int\npmap_piano_remove_batch_leaves')
        cap_end = src.index('\nvoid\npmap_remove(', cap)
        start = src.index('const vm_map_address_t twig_end =')
        stop = src.index('#if XNU_MONITOR', start)
        self.compile_and_run(r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
typedef uint64_t vm_map_address_t;
struct attr { unsigned int leaf, twig; };
#define pt_attr_leaf_size(a) ((a)->leaf)
#define pt_attr_twig_size(a) ((a)->twig)
#define pt_attr_twig_offmask(a) ((vm_map_address_t)(a)->twig - 1)
#define XNU_TARGET_OS_XR 0
static bool piano_pmap_remove_batch;
''' + src[cap:cap_end] + r'''
static uint64_t boundary(const struct attr *pt_attr, uint64_t va, uint64_t end,
                        bool enabled) {
    piano_pmap_remove_batch = enabled;
    vm_map_address_t l;
    ''' + src[start:stop] + r'''
    return l;
}
int main(void) {
    const struct attr pages4k = {4096, 2097152};
    const struct attr pages16k = {16384, 33554432};
    assert(boundary(&pages4k, 0, 2097152, false) == 2097152);
    assert(boundary(&pages4k, 0, 2097152, true) == 524288);
    assert(boundary(&pages4k, 2093056, 4194304, true) == 2097152);
    assert(boundary(&pages4k, 0, 4096, true) == 4096);
    assert(boundary(&pages16k, 0, 33554432, true) == 2097152);
}
''')


class PageoutBalanceTests(KernelSourceTest):
    def test_macos_divisors_and_legacy_jetsam_fallback(self):
        src = self.source('osfmk/vm/vm_pageout.c')
        self.tunable(src, 'piano_vm_pageout_balance', 'piano-vm-pageout-balance')
        self.assertRegex(src, r'if \(\*grab_anonymous == TRUE[^{}]+&& !piano_vm_pageout_balance')
        start = src.index('#if CONFIG_JETSAM', src.rindex('vm_pageout_state.vm_page_filecache_min = 0;'))
        end = src.index('\n#endif', src.index('#else\n\tvm_pageout_state.vm_page_filecache_min_divisor', start))
        self.compile_and_run(r'''
#include <assert.h>
#include <stdbool.h>
#define CONFIG_JETSAM 1
#define XNU_TARGET_OS_OSX 1
static struct {
    int vm_page_filecache_min_divisor;
    int vm_page_xpmapped_min_divisor;
} vm_pageout_state;
static void set_divisors(bool piano_vm_pageout_balance) {
''' + src[start:end + len('\n#endif')] + r'''
}
int main(void) {
    set_divisors(false);
    assert(vm_pageout_state.vm_page_filecache_min_divisor == 70);
    assert(vm_pageout_state.vm_page_xpmapped_min_divisor == 40);
    set_divisors(true);
    assert(vm_pageout_state.vm_page_filecache_min_divisor == 27);
    assert(vm_pageout_state.vm_page_xpmapped_min_divisor == 36);
}
''')


class FreeLimitsTests(KernelSourceTest):
    def test_only_opted_in_runtime_4k_gets_16k_byte_caps(self):
        src = self.source('osfmk/vm/vm_pageout.c')
        self.tunable(src, 'piano_vm_4k_free_limits', 'piano-vm-4k-free-limits')
        start = src.index('const unsigned int free_limit_scale')
        end = src.index('#else', start)
        self.compile_and_run(r'''
#include <assert.h>
#include <stdbool.h>
#define VM_PAGE_FREE_RESERVED_LIMIT 1700
#define VM_PAGE_FREE_MIN_LIMIT 3500
#define VM_PAGE_FREE_TARGET_LIMIT 4000
static void check(bool piano_vm_4k_free_limits, unsigned int PAGE_SHIFT, unsigned int scale) {
''' + src[start:end] + r'''
    assert(free_reserved_limit == 1700 * scale);
    assert(free_min_limit == 3500 * scale);
    assert(free_target_limit == 4000 * scale);
}
int main(void) {
    check(false, 12, 1);
    check(true, 12, 4);
    check(true, 14, 1);
}
''')


class IdleCompressorTests(KernelSourceTest):
    def test_runtime_4k_and_bounded_headroom(self):
        src = self.source('osfmk/vm/vm_pageout.c')
        self.tunable(src, 'piano_vm_idle_compress', 'piano-vm-idle-compress')
        start = src.index('#define PIANO_IDLE_COMPRESS_SCAN_PAGES')
        end = src.index('uint64_t piano_idle_compress_runs;', start)
        guards = src.index('static bool\nvm_pageout_idle_compress_ready(void)', end)
        end_guards = src.index('static void\nvm_pageout_idle_compress_sleep(', guards)
        self.compile_and_run(r'''
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#define MIN(a, b) (((a) < (b)) ? (a) : (b))
#define counter_load(p) (*(p))
static unsigned PAGE_SHIFT = 12;
static uint64_t max_mem = 13ULL << 30;
static bool VM_CONFIG_COMPRESSOR_IS_ACTIVE = true, VM_CONFIG_SWAP_IS_ACTIVE;
static bool hibernation_vmqueues_inspection, hibernate_cleaning_in_progress;
static bool low, full;
static bool vm_compressor_low_on_space(void) { return low; }
static bool vm_compressor_out_of_space(void) { return full; }
static uint64_t vm_page_free_count = 16384, vm_page_free_target = 16000;
static uint64_t vm_page_pageable_internal_count = 819201, vm_page_purgeable_count;
static uint64_t vm_page_wire_count, VM_PAGE_COMPRESSOR_COUNT;
static struct { uint64_t pgo_laundry; } vm_pageout_queue_internal;
''' + src[start:end] + src[guards:end_guards] + r'''
int main(void) {
    assert(PIANO_IDLE_COMPRESS_SCAN_PAGES == 32768);
    assert(vm_pageout_idle_compress_ready());
    PAGE_SHIFT = 14;
    assert(!vm_pageout_idle_compress_ready());
    PAGE_SHIFT = 12;
    assert(vm_pageout_idle_compress_budget(32768) == 4096);
    assert(vm_pageout_idle_compress_budget(5) == 5);
    VM_CONFIG_SWAP_IS_ACTIVE = true;
    assert(!vm_pageout_idle_compress_ready() && vm_pageout_idle_compress_budget(1) == 0);
    VM_CONFIG_SWAP_IS_ACTIVE = false;
    hibernation_vmqueues_inspection = true;
    assert(vm_pageout_idle_compress_budget(1) == 0);
    hibernation_vmqueues_inspection = false;
    vm_page_free_count = 15999;
    assert(vm_pageout_idle_compress_budget(1) == 0);
    vm_page_free_count = 16000;
    low = true;
    assert(vm_pageout_idle_compress_budget(1) == 0);
    low = false;
    full = true;
    assert(vm_pageout_idle_compress_budget(1) == 0);
    full = false;
    vm_page_purgeable_count = 1;
    assert(vm_pageout_idle_compress_budget(1) == 0);
    VM_PAGE_COMPRESSOR_COUNT = 262130;
    vm_pageout_queue_internal.pgo_laundry = 10;
    assert(vm_pageout_idle_compress_budget(4096) == 4);
    vm_pageout_queue_internal.pgo_laundry = 14;
    assert(vm_pageout_idle_compress_budget(4096) == 0);
}
''')


class ICachePiptTests(KernelSourceTest):
    def test_each_cpu_must_qualify(self):
        src = self.source('osfmk/arm/caches.c')
        start = src.find('static bool\npiano_icache_ctr_eligible')
        self.assertGreaterEqual(start, 0)
        stop = src.index('#endif', start)
        asm = self.source('osfmk/arm64/caches_asm.s')
        self.assertRegex(asm, r'ldar\s+x9, \[x9\]\s+cmp\s+x9, x10\s+b.ne\s+L_ipui_full')
        self.assertRegex(asm, r'L_ipui_full:\s+bl\s+EXT\(InvalidatePoU_Icache\)')
        self.compile_and_run(r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#define CTR_EL0_L1Ip_MASK (3ULL << 14)
#define CTR_EL0_L1Ip_PIPT (3ULL << 14)
#define MMU_I_CLINE 6
#define __builtin_arm_rsr64(reg) (test_ctr)
#define os_atomic_or(p, bit, order) (*(p) |= (bit))
#define os_atomic_andnot_orig(p, bit, order) andnot_orig(p, bit)
static uint64_t piano_icache_pipt_required, piano_icache_pipt_eligible;
static uint64_t test_ctr = CTR_EL0_L1Ip_PIPT | 4;
static unsigned int boot_arg, invalidations;
static bool PE_parse_boot_argn(const char *name, unsigned int *value, unsigned long size) {
    assert(strcmp(name, "piano-icache-pipt") == 0 && size == sizeof(*value));
    *value = boot_arg;
    return boot_arg != 0;
}
static uint64_t andnot_orig(uint64_t *mask, uint64_t bit) {
    uint64_t old = *mask;
    *mask &= ~bit;
    return old;
}
static void InvalidatePoU_Icache(void) { invalidations++; }
''' + src[start:stop] + r'''
int main(void) {
    piano_icache_pipt_bootstrap(7, 0);
    assert(piano_icache_pipt_required == 0 && piano_icache_pipt_eligible == 0);
    boot_arg = 1;
    piano_icache_pipt_bootstrap(64, 0);
    assert(piano_icache_pipt_required == 0);
    piano_icache_pipt_bootstrap(7, 0);
    assert(piano_icache_pipt_required == 255 && piano_icache_pipt_eligible == 1);
    for (unsigned int cpu = 1; cpu < 7; cpu++) {
        piano_icache_pipt_probe(cpu);
    }
    assert(piano_icache_pipt_eligible == 127);
    test_ctr = CTR_EL0_L1Ip_PIPT | 3;  // Only 32-byte lines.
    piano_icache_pipt_probe(7);
    assert(piano_icache_pipt_eligible == 127);
    test_ctr = CTR_EL0_L1Ip_PIPT | 4;
    piano_icache_pipt_probe(7);
    assert(piano_icache_pipt_eligible == 255);
    test_ctr = 4;                    // A non-PIPT CPU rejoins.
    piano_icache_pipt_probe(2);
    assert(piano_icache_pipt_eligible == 251 && invalidations == 1);
}
''')


class CCIDXTests(KernelSourceTest):
    def test_geometry_uses_the_version_advertised_by_mmfr2(self):
        src = self.source('osfmk/arm/cpuid.c')
        self.assertIn('PE_parse_boot_argn("piano-cache-ccidx", &enabled, sizeof(enabled))', src)
        start = src.index('static bool\narm64_ccidx_supported')
        stop = src.index('static void\narm64_read_ccsidr_geometry', start)
        self.compile_and_run(r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
''' + src[start:stop] + r'''
int main(void) {
    uint32_t line, ways, sets, type;
    assert(!arm64_ccidx_supported(0));
    assert(arm64_ccidx_supported(1ULL << 20));
    assert(!arm64_ccidx_supported(2ULL << 20));
    const uint64_t legacy = (4ULL << 28) | (63ULL << 13) | (15ULL << 3) | 2;
    arm64_decode_ccsidr_geometry(legacy, false, &line, &ways, &sets, &type);
    assert(line == 64 && ways == 16 && sets == 64 && type == 4);
    const uint64_t ccidx = (2047ULL << 32) | (2048ULL << 3) | 2;
    arm64_decode_ccsidr_geometry(ccidx, true, &line, &ways, &sets, &type);
    assert(line == 64 && ways == 2049 && sets == 2048 && type == 0);
    arm64_decode_ccsidr_geometry(ccidx, true, &line, &ways, &sets, 0);
}
''')


class CleanWarningTests(KernelSourceTest):
    def test_inactive_limit_and_growth_watermark(self):
        src = self.source('bsd/kern/kern_memorystatus.c')
        self.tunable(src, 'piano_vm_clean_warn', 'piano-vm-clean-warn')
        self.assertRegex(src, r'piano_vm_clean_warn && was_dirty && !now_dirty &&\s*p == current_proc\(\)')
        self.assertIn('memorystatus_warn_process(p, FALSE, warn_fatal, FALSE)', src)
        self.compile_and_run(r'''
#include <assert.h>
''' + self.source('bsd/kern/kern_memstat_warn.h') + r'''
int main(void) {
    uint64_t last = 0;
    const uint64_t limit = 100ULL << 20;
    assert(!switch_memstat_inactive_warn((80ULL << 20) - 1, limit, &last) && last == 0);
    assert(switch_memstat_inactive_warn(80ULL << 20, limit, &last));
    assert(!switch_memstat_inactive_warn(80ULL << 20, limit, &last));
    assert(!switch_memstat_inactive_warn((85ULL << 20) - 1, limit, &last));
    assert(switch_memstat_inactive_warn(85ULL << 20, limit, &last));
    assert(!switch_memstat_inactive_warn(20ULL << 20, limit, &last));
    assert(!switch_memstat_inactive_warn(0, 0, &last));
}
''')


class NestedProtectTests(KernelSourceTest):
    def test_only_exact_read_protections_on_sealed_nested_mappings(self):
        src = self.source('osfmk/vm/vm_map.c')
        self.tunable(src, 'piano_vm_nested_noop', 'piano-vm-nested-noop')
        guards = src.index('static inline bool\npiano_vm_nested_protect_noop')
        end = src.index('\n/*', guards)
        request = src.index('const bool preserve_nested =')
        request_end = src.index(';', request) + 1
        self.assertRegex(src, r'preflight == KERN_SUCCESS && preserve_nested &&\s+'
                         r'piano_vm_nested_protect_noop\([^\n]+\)\) \{\s+return VMRL_ERR_SKIP_PREPARE;')
        self.compile_and_run(r'''
#include <assert.h>
#include <stdbool.h>
typedef unsigned int vm_prot_t;
#define VM_PROT_READ 1
#define VM_PROT_WRITE 2
#define VM_PROT_EXECUTE 4
#define VM_PROT_COPY 16
typedef struct map { int pmap; bool sealed; } *vm_map_t;
typedef struct entry {
    bool is_sub_map, use_pmap;
    int wired_count;
    vm_prot_t protection;
    vm_map_t submap;
} *vm_map_entry_t;
static struct map kern = {1, false};
#define kernel_map (&kern)
#define kernel_pmap 1
#define VME_SUBMAP(e) ((e)->submap)
#define vm_map_is_sealed(m) ((m)->sealed)
''' + src[guards:end] + r'''
static bool qualifies(bool piano_vm_nested_noop, bool set_max, vm_prot_t new_prot) {
    ''' + src[request:request_end] + r'''
    return preserve_nested;
}
int main(void) {
    struct map user = {2, false};
    struct map submap = {3, true};
    struct entry entry = {true, true, 0, VM_PROT_READ, &submap};
    assert(!qualifies(false, false, VM_PROT_READ));
    assert(qualifies(true, false, VM_PROT_READ));
    assert(qualifies(true, false, VM_PROT_READ | VM_PROT_EXECUTE));
    assert(!qualifies(true, false, VM_PROT_READ | VM_PROT_COPY));
    assert(!qualifies(true, false, VM_PROT_READ | VM_PROT_WRITE));
    assert(!qualifies(true, true, VM_PROT_READ));
    assert(piano_vm_nested_protect_noop(&user, &entry, VM_PROT_READ));
    assert(!piano_vm_nested_protect_noop(kernel_map, &entry, VM_PROT_READ));
    assert(!piano_vm_nested_protect_noop(&user, &entry, VM_PROT_EXECUTE));
    entry.wired_count = 1;
    assert(!piano_vm_nested_protect_noop(&user, &entry, VM_PROT_READ));
    entry.wired_count = 0;
    submap.sealed = false;
    assert(!piano_vm_nested_protect_noop(&user, &entry, VM_PROT_READ));
    submap.sealed = true;
    entry.use_pmap = false;
    assert(!piano_vm_nested_protect_noop(&user, &entry, VM_PROT_READ));
}
''')


class IdlePressureWarningTests(KernelSourceTest):
    def test_stuck_aging_uses_the_inactive_limit_and_exact_proc(self):
        src = self.source('bsd/kern/kern_memorystatus.c')
        self.tunable(src, 'piano_vm_idle_pressure_warn', 'piano-vm-idle-pressure-warn')
        self.assertIn('notes->count == PIANO_IDLE_PRESSURE_MAX', src)
        self.assertEqual(src.count('piano_idle_pressure_queue_locked(p, notes);'), 1)
        self.assertRegex(src, r'idle_delay_time = _memstat_sysprocs_aging_stuck_delay_time\(p\);'
                         r'[^{}]*piano_idle_pressure_queue_locked\(p, notes\);')
        self.assertRegex(src, r'proc_list_unlock\(\);\s+#if VM_PRESSURE_EVENTS\s+'
                         r'for \([^\n]+\) \{\s+if \(memorystatus_warn_stuck_aging_proc')
        notify = self.source('bsd/kern/kern_memorystatus_notify.c')
        self.assertIn('knote_get_kq(kn)->kq_p == p &&', notify)
        start = src.index('static bool\npiano_idle_pressure_eligible')
        stop = src.index('static void\npiano_idle_pressure_queue_locked', start)
        self.compile_and_run(r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
''' + src[start:stop] + r'''
int main(void) {
    assert(!piano_idle_pressure_eligible(UINT64_MAX, -1));
    assert(!piano_idle_pressure_eligible(0, 0));
    assert(!piano_idle_pressure_eligible((128ULL << 20) - 1, 128));
    assert(piano_idle_pressure_eligible(128ULL << 20, 128));
    assert(piano_idle_pressure_eligible(256ULL << 20, 128));
}
''')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--xnu', required=True, type=Path)
    args, remaining = parser.parse_known_args()
    KernelSourceTest.xnu = args.xnu
    unittest.main(argv=[__file__, *remaining])
