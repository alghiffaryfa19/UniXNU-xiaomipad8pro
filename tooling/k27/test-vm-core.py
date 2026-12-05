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


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--xnu', required=True, type=Path)
    args, remaining = parser.parse_known_args()
    KernelSourceTest.xnu = args.xnu
    unittest.main(argv=[__file__, *remaining])
