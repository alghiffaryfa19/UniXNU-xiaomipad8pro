#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Apply k27 patch 0095 to scratch copies and check that library validation is no longer global.

The XNU source is read only (any k27 tree through 0094). The test expands the bcm2837 config's tag macros (the
config the native kernel builds: DEVELOPMENT_ARM64_BCM2837) before and after the patch and checks that
CONFIG_ENFORCE_LIBRARY_VALIDATION is selected before and not after, exactly as in stock macOS's MASTER.arm64.MacOSX.
With --recipe (the kernel build's kern_cs.o compile recipe, e.g. <obj>/bsd/DEVELOPMENT/kern_cs.o.json) the patched
kern_cs.c is compiled twice with the kernel's own flags: with the option (known-negative: no sysctl, no boot-arg)
and without it, as the patched config builds it (the vm.cs_library_validation sysctl and the cs_library_val_enable
boot-arg are present, the global starts at 0).
"""

import argparse
import json
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
PATCH = REPO / 'patches/k27/0095-k27-no-global-library-validation.patch'
FILES = (Path('bsd/kern/kern_cs.c'), Path('config/MASTER.arm64.bcm2837'))
TAG = 'config_library_validation'
OPTION = 'CONFIG_ENFORCE_LIBRARY_VALIDATION'


def config_macros(text):
    macros = {}
    for line in text.splitlines():
        m = re.match(r'#\s+([A-Z][A-Z0-9_]*)\s*=\s*\[(.*)\]\s*$', line)
        if m:
            macros[m.group(1)] = m.group(2).split()
    return macros


def expand(macros, name):
    tags, todo = set(), list(macros[name])
    while todo:
        tok = todo.pop()
        if tok in macros:
            todo.extend(macros[tok])
        else:
            tags.add(tok)
    return tags


def options_for(master, tag):
    """The CONFIG_ options MASTER switches on with this tag."""
    out = []
    for line in master.splitlines():
        m = re.match(r'options\s+(\S+)\s*#\s*<([^>]*)>', line)
        if m and tag in m.group(2).split(','):
            out.append(m.group(1))
    return out


class NoGlobalLibraryValidationTests(unittest.TestCase):
    xnu = None
    recipe = None

    @classmethod
    def setUpClass(cls):
        cls.scratch = tempfile.TemporaryDirectory(prefix='piano-no-global-lv-')
        root = Path(cls.scratch.name)
        cls.baseline = {}
        for f in FILES:
            data = (cls.xnu / f).read_bytes()
            cls.baseline[f] = data
            for sub in ('patched', 'reverse'):
                (root / sub / f).parent.mkdir(parents=True, exist_ok=True)
                (root / sub / f).write_bytes(data)
        apply = ['git', '--git-dir=/dev/null', 'apply', '--whitespace=error-all']
        subprocess.run([*apply, '--check', PATCH], cwd=root / 'patched', check=True)
        subprocess.run([*apply, PATCH], cwd=root / 'patched', check=True)
        for f in FILES:
            (root / 'reverse' / f).write_bytes((root / 'patched' / f).read_bytes())
        subprocess.run([*apply, '--reverse', PATCH], cwd=root / 'reverse', check=True)
        cls.patched = {f: (root / 'patched' / f).read_text() for f in FILES}
        cls.patched_cs = root / 'patched' / FILES[0]
        cls.reverse = {f: (root / 'reverse' / f).read_bytes() for f in FILES}

    @classmethod
    def tearDownClass(cls):
        cls.scratch.cleanup()

    def test_patch_round_trip(self):
        for f in FILES:
            self.assertEqual(self.reverse[f], self.baseline[f], f)

    def test_tag_maps_only_to_the_option(self):
        master = (self.xnu / 'config/MASTER').read_text()
        self.assertEqual(options_for(master, TAG), [OPTION])

    def test_bcm2837_selected_it_before_and_not_after(self):
        before = config_macros(self.baseline[FILES[1]].decode())
        after = config_macros(self.patched[FILES[1]])
        for build in ('RELEASE', 'DEVELOPMENT', 'DEBUG'):
            self.assertIn(TAG, expand(before, build), build)
            self.assertNotIn(TAG, expand(after, build), build)
            # nothing else in the build changes
            self.assertEqual(expand(before, build) - {TAG}, expand(after, build), build)

    def test_stock_macos_config_has_no_global_lv(self):
        macos = config_macros((self.xnu / 'config/MASTER.arm64.MacOSX').read_text())
        for build in ('RELEASE', 'DEVELOPMENT'):
            self.assertNotIn(TAG, expand(macos, build), build)

    def test_kern_cs_semantics_unchanged(self):
        base = self.baseline[FILES[0]].decode()
        new = self.patched[FILES[0]]
        strip = lambda s: re.sub(r'\n+', '\n', re.sub(r'/\*.*?\*/', '', s, flags=re.S))
        self.assertEqual(strip(base), strip(new))  # only a comment is added
        self.assertRegex(new, r'#if !CONFIG_ENFORCE_LIBRARY_VALIDATION\nSYSCTL_INT\(_vm, OID_AUTO, cs_library_validation,')
        self.assertRegex(new, r'#if !CONFIG_ENFORCE_LIBRARY_VALIDATION\n\tPE_parse_boot_argn\("cs_library_val_enable"')
        self.assertRegex(new, r'#else\n#define DEFAULT_CS_LIBRARY_VA_ENABLE 0\n')
        # cs_require_lv still honours the per-process CS_REQUIRE_LV
        self.assertRegex(new, r'if \(cs_library_val_enable\) \{\n\t\treturn 1;\n\t\}[\s\S]{0,200}'
                              r'proc_getcsflags\(p\) & CS_REQUIRE_LV\)\) \{\n\t\treturn 1;')

    def test_option_used_only_in_kern_cs(self):
        users = set()
        for top in ('bsd', 'osfmk', 'security', 'iokit', 'libkern', 'pexpert', 'san'):
            d = self.xnu / top
            if not d.is_dir():
                continue
            for p in d.rglob('*'):
                if p.suffix in ('.c', '.h', '.cpp', '.s', '.mk') and p.is_file():
                    if OPTION in p.read_text(errors='replace'):
                        users.add(p.relative_to(self.xnu).as_posix())
        self.assertEqual(users, {'bsd/kern/kern_cs.c'})

    def compile(self, with_option):
        entry, _ = json.JSONDecoder().raw_decode(self.recipe.read_text())
        original = entry['file']
        out = Path(self.scratch.name) / f'kern_cs-{int(with_option)}.o'
        args, skip, it = [], False, iter(entry['arguments'])
        for arg in it:
            if skip:
                skip = False
            elif arg in ('-o', '-MF', '-MT', '-MQ'):
                skip = True
            elif arg in ('-MD', '-MMD'):
                pass
            elif arg == '-D':
                val = next(it)
                if val.split('=')[0] != OPTION:
                    args += [arg, val]
            elif arg.startswith('-D') and arg[2:].split('=')[0] == OPTION:
                pass
            else:
                args.append(str(self.patched_cs) if arg == original else arg)
        self.assertIn(str(self.patched_cs), args)
        if with_option:
            args.append(f'-D{OPTION}=1')
        args[1:1] = ['-iquote', str(Path(original).parent)]
        subprocess.run([*args, '-o', str(out)], cwd=entry['directory'], check=True)
        # the C strings only (the symbol table and the debug info carry the variable's name either way)
        listing = subprocess.check_output(['otool', '-X', '-v', '-s', '__TEXT', '__cstring', str(out)], text=True)
        return {line.split('\t', 1)[-1].strip() for line in listing.splitlines()}

    def test_compiles_with_the_kernel_recipe(self):
        if not self.recipe:
            self.skipTest('no --recipe')
        forced = self.compile(True)
        stock = self.compile(False)
        # known-negative: the option compiles the sysctl and the boot-arg out (what the device kernel shows)
        self.assertIn('cs_debug', forced)  # known-positive: a boot-arg both builds parse
        self.assertIn('cs_debug', stock)
        self.assertNotIn('cs_library_validation', forced)
        self.assertNotIn('cs_library_val_enable', forced)
        self.assertIn('cs_library_validation', stock)
        self.assertIn('cs_library_val_enable', stock)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('xnu', type=Path, help='read-only k27 XNU source through 0094, before 0095')
    parser.add_argument('--recipe', type=Path, help="the kernel build's kern_cs.o compile recipe (JSON)")
    args = parser.parse_args()
    NoGlobalLibraryValidationTests.xnu = args.xnu.resolve()
    NoGlobalLibraryValidationTests.recipe = args.recipe
    unittest.main(argv=[__file__], verbosity=2)
