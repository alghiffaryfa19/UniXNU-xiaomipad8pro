#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Apply k27 patch 0078 to a scratch copy and audit the EL0 PAC boundaries."""

import argparse
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
PATCH = REPO / 'patches/k27/0078-k27-arm64-nojop-dwarf-unwind.patch'
ARM64 = Path('osfmk/arm64')
LOCORE = ARM64 / 'locore.s'
VECTOR_KINDS = ('synchronous', 'irq', 'fiq', 'serror')


def source_lines(source):
    source = re.sub(r'/\*.*?\*/', '', source, flags=re.S)
    return [' '.join(code.split()) for line in source.splitlines()
            if (code := line.partition('//')[0].strip())]


def macro(lines, name):
    start = next(i for i, line in enumerate(lines) if line.split()[:2] == ['.macro', name])
    return lines[start + 1:lines.index('.endmacro', start)]


def instructions(lines):
    return [line for line in lines if not re.match(r'#(?:if\w*|elif|else|endif)\b', line)]


class NoJopUnwindTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        baseline = (cls.xnu / LOCORE).read_bytes()
        with tempfile.TemporaryDirectory(prefix='piano-nojop-unwind-') as directory:
            scratch = Path(directory)
            dest = scratch / LOCORE
            dest.parent.mkdir(parents=True)
            dest.write_bytes(baseline)
            apply = ['git', '--git-dir=/dev/null', 'apply', '--whitespace=error-all']
            subprocess.run([*apply, '--check', PATCH], cwd=scratch, check=True)
            subprocess.run([*apply, PATCH], cwd=scratch, check=True)
            cls.locore = source_lines(dest.read_text())
            subprocess.run([*apply, '--reverse', PATCH], cwd=scratch, check=True)
            cls.round_trip = (baseline, dest.read_bytes())
        cls.proc_reg = source_lines((cls.xnu / ARM64 / 'proc_reg.h').read_text())

    def test_patch_round_trip(self):
        self.assertEqual(*self.round_trip)

    def test_address_key_mask_and_board_scope(self):
        guard = '#if defined(BCM2837) && defined(HAS_APPLE_PAC) && !HAS_PARAVIRTUALIZED_PAC'
        start = self.locore.index(guard)
        self.assertEqual(self.locore[start + 1:start + 4], [
            '#define NOJOP_SCTLR 1', '#define NOJOP_SCTLR_KEYS SCTLR_PAC_KEYS_ENABLED', '#endif',
        ])
        self.assertIn(
            '#define SCTLR_PAC_KEYS_ENABLED '
            '(SCTLR_PACIA_ENABLED | SCTLR_PACIB_ENABLED | SCTLR_PACDA_ENABLED | SCTLR_PACDB_ENABLED)',
            self.proc_reg,
        )

    def test_el0_aarch64_vectors(self):
        table = self.locore.index('LEXT(exc_vectors_table)')
        for index, kind in enumerate(VECTOR_KINDS, start=8):
            with self.subTest(vector=kind):
                handler = f'el0_{kind}_vector_64_long'
                entry = self.locore.index(f'Lel0_{kind}_vector_64:')
                self.assertEqual(self.locore[entry - 1:entry + 3], [
                    '.align 7', f'Lel0_{kind}_vector_64:', 'MAP_KERNEL',
                    f'BRANCH_TO_KVA_VECTOR {handler}, {index}',
                ])
                self.assertEqual(self.locore[table + index + 1], f'.quad {handler}')
                prologue = 'sync' if kind == 'synchronous' else kind
                self.assertEqual(self.locore[self.locore.index(f'{handler}:') + 1],
                                 f'EL0_64_VECTOR {prologue}')
                next_directive = '.align 12' if kind == 'serror' else '.text'
                self.assertEqual(self.locore[entry + 3], next_directive)

    def test_el0_aarch32_slots_are_padding(self):
        last = self.locore.index('Lel0_serror_vector_64:')
        first_el1_handler = self.locore.index('.macro EL1_SP0_VECTOR', last)
        # The four AArch32 slots after slot 11 have no entry stubs in this tree.
        self.assertEqual(self.locore[last + 3:first_el1_handler], ['.align 12'])

    def test_vector_dispatch_before_pac_restore(self):
        self.assertEqual(instructions(macro(self.locore, 'MAP_KERNEL')), [
            'mrs x18, TTBR0_EL1', 'orr x18, x18, #(1 << TTBR_ASID_SHIFT)',
            'msr TTBR0_EL1, x18', 'isb sy', 'MOV64 x18, TCR_EL1_BOOT',
            'msr TCR_EL1, x18', 'isb sy',
        ])
        self.assertEqual(instructions(macro(self.locore, 'BRANCH_TO_KVA_VECTOR')), [
            'msr TCO, #0', 'mrs x18, TPIDR_EL1', 'ldr x18, [x18, ACT_CPUDATAP]',
            'ldr x18, [x18, CPU_EXC_VECTORS]', 'ldr x18, [x18, #($1 << 3)]', 'br x18', 'b $0',
        ])
        asm = source_lines((self.xnu / ARM64 / 'asm.h').read_text())
        self.assertEqual([line.split()[0] for line in macro(asm, 'MOV64')], ['movk'] * 4)

    def test_entry_restores_keys_and_synchronizes_before_pcb(self):
        body = macro(self.locore, 'EL0_64_VECTOR')
        self.assertEqual(body[:10], [
            'stp x0, x1, [sp, #-16]!', '#if NOJOP_SCTLR', 'mrs x0, SCTLR_EL1',
            'tbnz x0, #SCTLR_PACIA_ENABLED_SHIFT, 1f', 'MOV64 x1, NOJOP_SCTLR_KEYS',
            'orr x0, x0, x1', 'msr SCTLR_EL1, x0', 'isb sy', '1:', '#endif',
        ])
        self.assertEqual(instructions(body[10:])[:3], [
            'mov x18, #0', 'mrs x0, TPIDR_EL1', 'LOAD_USER_PCB dst=x0, src=x0, tmp=x1',
        ])

    def test_only_nojop_el0_return_clears_keys_after_state_authentication(self):
        restore = self.locore.index('Lexception_return_restore_registers:')
        auth = next(i for i, line in enumerate(self.locore[restore:], restore)
                    if line.startswith('AUTH_THREAD_STATE_IN_X0 '))
        guard = self.locore.index('#if NOJOP_SCTLR', auth)
        self.assertEqual(self.locore[guard + 1:guard + 12], [
            'mrs x2, SPSR_EL1', 'tst x2, #(PSR64_MODE_EL_MASK)', 'b.ne 1f',
            'mrs x2, TPIDR_EL1', 'ldr w2, [x2, TH_ARM_MACHINE_FLAGS]',
            'tbz w2, #ARM_MACHINE_THREAD_DISABLE_USER_JOP_SHIFT, 1f',
            'mrs x2, SCTLR_EL1', 'MOV64 x3, NOJOP_SCTLR_KEYS',
            'bic x2, x2, x3', 'msr SCTLR_EL1, x2', '1:',
        ])
        self.assertEqual([line for line in self.locore if re.match(r'msr SCTLR_EL1\b', line)],
                         ['msr SCTLR_EL1, x0', 'msr SCTLR_EL1, x2'])
        check_asts = self.locore.index('check_user_asts:')
        no_asts = self.locore.index('no_asts:', check_asts)
        self.assertIn('msr DAIFSet, #DAIFSC_ALL', self.locore[check_asts:no_asts])
        exception_return = self.locore.index('exception_return:')
        self.assertEqual(self.locore[exception_return + 1], 'msr DAIFSet, #DAIFSC_ALL')

    def test_return_tail_to_plain_eret(self):
        start = self.locore.index('msr SCTLR_EL1, x2')
        end = self.locore.index('user_take_ast:', start)
        tail = instructions(self.locore[start + 1:end])
        self.assertEqual(tail[-1], 'ERET_NO_STRAIGHT_LINE_SPECULATION')
        self.assertEqual(macro(self.proc_reg, 'ERET_NO_STRAIGHT_LINE_SPECULATION')[0], 'eret')
        self.assertIn('#define SCTLR_EOS_DEFAULT (SCTLR_EOS)', self.proc_reg)
        # Reject calls, authenticated branches/returns, DAIF changes, and raw opcodes.
        safe = re.compile(
            r'1:|Lskip_eret_isb:|Lskip_ttbr1_switch:|isb sy'
            r'|tbz x5, #\(BIT_ISB_PENDING\), Lskip_eret_isb'
            r'|tbnz w18, PSR64_MODE_EL_SHIFT, Lskip_ttbr1_switch'
            r'|ld[pr] [\w, ]+, \[x0, SS64_\w+\]'
            r'|mov (?:sp, x1|x18, #0)|MOV64 x18, TCR_EL1_USER'
            r'|(?:mrs x18,|msr) TTBR0_EL1(?:, x18)?|msr TCR_EL1, x18'
            r'|bic x18, x18, #\(1 << TTBR_ASID_SHIFT\)'
        )
        for line in tail[:-1]:
            self.assertIsNotNone(safe.fullmatch(line), f'unexpected instruction before ERET: {line}')

    def test_boot_and_context_switch(self):
        self.assertIn('#define SCTLR_PAC_KEYS_DEFAULT SCTLR_PAC_KEYS_ENABLED', self.proc_reg)
        self.assertTrue(any('SCTLR_PAC_KEYS_DEFAULT | SCTLR_TP2_DEFAULT' in line
                            for line in self.proc_reg))
        boot = source_lines((self.xnu / ARM64 / 'start.s').read_text())
        start = boot.index('MOV64 x0, SCTLR_EL1_DEFAULT')
        self.assertEqual(boot[start + 1:start + 3], ['MSR_SCTLR_EL1_X0', 'isb sy'])
        for name in ('cswitch.s', 'sleh.c', 'pcb.c', 'status.c'):
            for line in source_lines((self.xnu / ARM64 / name).read_text()):
                self.assertNotRegex(line, r'(?i)\b(?:SCTLR_EL1|eret(?:aa|ab)?|'
                                    r'ERET_NO_STRAIGHT_LINE_SPECULATION)\b')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('xnu', type=Path, help='read-only k27 XNU source with 0045 applied, before 0078')
    NoJopUnwindTests.xnu = parser.parse_args().xnu.resolve()
    unittest.main(argv=[__file__], verbosity=2)
