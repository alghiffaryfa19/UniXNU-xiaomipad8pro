#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Test the boot memory row on a fixture or a read-only XNU source tree."""

import argparse
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]
PATCH = REPO / 'patches/k27/0105-k27-piano-boot-memory-row.patch'
SOURCE = Path('osfmk/vm/vm_resident.c')
BASE_CHECKPOINT = '''void
vm_init_before_launchd(void)
{
\tvm_page_lockspin_queues();
\tvm_page_wire_count_on_boot = vm_page_wire_count;
\tvm_page_unlock_queues();
}
\n\n'''
MEM_4K = (b'[mem] max=13183MiB actual=13000MiB sane=12999MiB | '
          b'wire=1025(4MiB) active=513(2MiB) inactive=256(1MiB) free=255(0MiB)\n')
MEM_16K = (b'[mem] max=13183MiB actual=13000MiB sane=12999MiB | '
           b'wire=1025(16MiB) active=513(8MiB) inactive=256(4MiB) free=255(3MiB)\n')
HARNESS = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define os_atomic_load(pointer, order) __atomic_load_n(pointer, __ATOMIC_RELAXED)

uint64_t max_mem = (13184ULL << 20) - 1;
uint64_t max_mem_actual = 13000ULL << 20;
uint64_t sane_size = 12999ULL << 20;
unsigned vm_page_wire_count = 1025, vm_page_wire_count_on_boot;
unsigned vm_page_active_count = 513, vm_page_inactive_count = 256, vm_page_free_count = 255;
int page_shift;
static const char *arg;
static bool locked;

bool PE_parse_boot_argn(const char *name, void *value, int size) {
    assert(strcmp(name, "piano-mem-row") == 0 && size == sizeof(int64_t));
    assert(!locked);
    if (!*arg) return false;
    *(int64_t *)value = strtoll(arg, NULL, 10);
    return true;
}

static void vm_page_lockspin_queues(void) {
    assert(!locked);
    locked = true;
}

static void vm_page_unlock_queues(void) {
    assert(locked);
    locked = false;
    vm_page_wire_count++;
}

#include "checkpoint.h"

int main(int argc, char **argv) {
    assert(argc == 3);
    arg = argv[1];
    page_shift = atoi(argv[2]);
    puts("before VM checkpoint");
    vm_init_before_launchd();
    puts("after VM checkpoint");
    assert(!locked && vm_page_wire_count_on_boot == 1025 && vm_page_wire_count == 1026);
}
'''


def compile_checkpoint(source, dest, sanitizers):
    dest.mkdir()
    checkpoint = re.search(r'^void\nvm_init_before_launchd\(void\)\n\{\n.*?^\}',
                           source, re.M | re.S)
    (dest / 'checkpoint.h').write_text(checkpoint.group() + '\n')
    (dest / 'test.c').write_text(HARNESS)
    subprocess.run([os.environ.get('CC', 'cc'), '-Wall', '-Wextra', '-Werror', '-O1',
                    *sanitizers, 'test.c', '-o', 'test'], cwd=dest, check=True)
    return dest / 'test'


def run_checkpoint(executable, arg='', shift=12):
    return subprocess.check_output([executable, arg, str(shift)])


class BootMemoryRowTests(unittest.TestCase):
    def test_disabled_console_bytes_match_parent(self):
        before = run_checkpoint(self.parent)
        self.assertEqual(before, b'before VM checkpoint\nafter VM checkpoint\n')
        for value in ('0', '2', '-1', '4294967297'):
            with self.subTest(value=value):
                self.assertEqual(run_checkpoint(self.candidate, value), before)

    def test_switch_emits_one_row_with_native_page_size(self):
        before, after = run_checkpoint(self.parent).splitlines(keepends=True)
        for shift, row in ((12, MEM_4K), (14, MEM_16K)):
            with self.subTest(page_shift=shift):
                for value in ('', '1'):
                    self.assertEqual(run_checkpoint(self.candidate, value, shift), before + row + after)

    def test_existing_console_decoder_carries_row(self):
        output = run_checkpoint(self.candidate, '1')
        header = bytearray(256)
        struct.pack_into('<4s', header, 0, b'DBGR')
        for copy in range(11):
            struct.pack_into('<II', header, 16 + 8 * copy, len(output), len(output))
        dump = self.workspace / 'console.bin'
        dump.write_bytes(header + output.ljust(512, b'\0') * 11)
        result = subprocess.run([sys.executable, REPO / 'tooling/native/xnu-log.py', 'decode', dump],
                                capture_output=True, check=True)
        self.assertIn(MEM_4K, result.stdout)
        self.assertEqual(result.stdout, output)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('xnu', type=Path, nargs='?', help='read-only XNU source before patch 0105')
    parser.add_argument('--parent', action='store_true', help='run the same regression on the unpatched source')
    parser.add_argument('--sanitize', action='store_true', help='build with ASan and UBSan')
    args = parser.parse_args()
    sanitizers = ['-fsanitize=address,undefined', '-fno-sanitize-recover=all'] if args.sanitize else []
    baseline = (args.xnu / SOURCE).read_text() if args.xnu else BASE_CHECKPOINT

    with tempfile.TemporaryDirectory(prefix='piano-mem-row-') as scratch:
        workspace = Path(scratch)
        candidate = workspace / SOURCE
        candidate.parent.mkdir(parents=True)
        candidate.write_text(baseline)
        if not args.parent:
            subprocess.run(['git', '--git-dir=/dev/null', 'apply', '--whitespace=error-all', PATCH],
                           cwd=workspace, check=True)
        BootMemoryRowTests.workspace = workspace
        BootMemoryRowTests.parent = compile_checkpoint(baseline, workspace / 'parent', sanitizers)
        BootMemoryRowTests.candidate = compile_checkpoint(candidate.read_text(), workspace / 'candidate', sanitizers)
        unittest.main(argv=[__file__], verbosity=2)


if __name__ == '__main__':
    main()
