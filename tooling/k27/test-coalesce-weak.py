#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Gate the k27 kext input's armcpu_spi_attach/armcpu_spi_count binding (docs/power-irq.md 2.1).

A830Irq.cpp defines the four PaganiArmCpu exports as weak defaults (ARCHITECTURE 4.12.1: a board whose kernel lacks an
export must still link, and Unsupported reads as "missing"). The k27 kernel exports armcpu_spi_attach/armcpu_spi_count,
but the KC's native linker resolves same-kext references to same-kext definitions and coalesce-weak.py coalesces only
duplicates: with exactly one definition per symbol the driver's kArmCpu stayed bound to its own refusing stubs, so the
GPU fence line (INTID 332) never attached and every fence retire slept in 1 ms poll slices even with pagani-gpu-irq=1.
build-native-piano-a830.sh therefore passes --externalize for the two symbols, which rewrites the weak definitions into
undefined externals (the same nlist rewrite a dropped duplicate gets) for kc-build.py resolve_native() to bind against
the kernel. This test compiles the driver's A830Irq.cpp as an arm64 object and gates the symbol table over both runs:
without --externalize the four stay defined (the portability shape other boards' KCs rely on); with it the two are
undefined externals (n_type N_EXT, no section, no value, no N_WEAK_DEF - what nm prints U) while disable/enable keep
their weak definitions, and nm's own text agrees. On synthetic objects it also gates the tool's rules: the strong
definition wins a duplicate, the duplicate becomes an undefined external, two strong definitions are refused, an
--externalize request for a strong definition is refused, a symbol no object defines is a no-op, and externalizing a
symbol defined twice turns both copies external so no object keeps its own.
"""
import json
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DRIVER = ROOT / 'package/PianoA830/adreno830'
TESTS = DRIVER / 'tests'
TOOL = ROOT / 'tooling/k27/coalesce-weak.py'
N_STAB, N_TYPE, N_EXT, N_SECT, N_WEAK_DEF = 0xe0, 0x0e, 0x01, 0x0e, 0x0080
EXTERNALIZED = ('armcpu_spi_attach', 'armcpu_spi_count')
KEPT_WEAK = ('armcpu_spi_disable', 'armcpu_spi_enable')

PROBE_WEAK = """
__attribute__((weak)) int armcpu_spi_attach(unsigned long a, char b, void (*h)(void *), void *c, unsigned int *r,
                                            unsigned long *t) {(void)a;(void)b;(void)h;(void)c;(void)r;(void)t;return 1;}
__attribute__((weak)) unsigned long long armcpu_spi_count(unsigned long a) {return a;}
__attribute__((weak)) int armcpu_spi_disable(unsigned long a) {return a;}
__attribute__((weak)) int armcpu_spi_enable(unsigned long a) {return a;}
void *const platform[] = {(void *)armcpu_spi_attach, (void *)armcpu_spi_disable, (void *)armcpu_spi_enable,
                          (void *)armcpu_spi_count};
"""
PROBE_DUP_A = "__attribute__((weak)) int dup_sym(void) {return 1;}\n"
PROBE_DUP_B = "__attribute__((weak)) int dup_sym(void) {return 2;}\n"
PROBE_STRONG = "int strong_sym(void) {return 1;}\n"
PROBE_WEAK_STRONG = "__attribute__((weak)) int strong_sym(void) {return 2;}\n"
PROBE_STRONG_B = "int strong_sym(void) {return 3;}\n"
PROBE_EXT_STRONG = "int ext_sym(void) {return 9;}\n"
# The driver's host doubles (adreno830/tests/run-host-tests.py Runner.__init__): the kernel headers become the fixtures.
HOST_DOUBLES = {'IOKit/IOTypes.h': 'XnuMemoryFixture.h', 'IOKit/IOReturn.h': 'XnuMemoryFixture.h',
                'IOKit/IOBufferMemoryDescriptor.h': 'XnuMemoryFixture.h', 'IOKit/IOLib.h': 'XnuMemoryFixture.h',
                'kern/task.h': 'XnuMemoryFixture.h', 'kern/clock.h': 'Adreno830HostClock.h',
                'kern/cpu_data.h': 'Adreno830HostCpu.h', 'vm/vm_map.h': 'Adreno830HostCpu.h',
                'mach/vm_param.h': 'Adreno830HostCpu.h', 'vm/memory_types.h': 'Adreno830HostCpu.h'}


def run(command):
    return subprocess.run([str(c) for c in command], capture_output=True, text=True)


def symtab(path):
    """(name, n_type, n_sect, n_desc, n_value) for every symbol of an arm64 MH_OBJECT, as coalesce-weak.py parses it."""
    data = Path(path).read_bytes()
    magic, cpu, _, kind, count, _, _, _ = struct.unpack_from('<8I', data)
    assert (magic, cpu, kind) == (0xfeedfacf, 0x100000c, 1), f'not an arm64 MH_OBJECT: {path}'
    offset = 32
    for _ in range(count):
        cmd, size = struct.unpack_from('<II', data, offset)
        if cmd == 2:
            symoff, nsyms, stroff, strsize = struct.unpack_from('<4I', data, offset + 8)
            strings = bytes(data[stroff:stroff + strsize])
            found = []
            for i in range(nsyms):
                at = symoff + 16 * i
                strx, n_type, n_sect, n_desc, n_value = struct.unpack_from('<IBBHQ', data, at)
                found.append((strings[strx:strings.index(b'\0', strx)].decode(), n_type, n_sect, n_desc, n_value))
            return found
        offset += size
    raise AssertionError(f'no symbol table: {path}')


def entry(path, name):
    return next(s for s in symtab(path) if s[0] == name)


def compile_objects(out, sources):
    """{stem: text} -> arm64 objects next to out, their paths in out/objects.json (build-native-kext.py's shape)."""
    paths = []
    for stem, text in sources.items():
        source = out / f'{stem}.c'
        source.write_text(text)
        obj = out / f'{stem}.o'
        built = run(['xcrun', 'clang', '-std=c11', '-arch', 'arm64', '-Wall', '-c', source, '-o', obj])
        assert built.returncode == 0, f'clang {stem}: {built.stderr[-2000:]}'
        paths.append(obj)
    return paths


def run_tool(out, objects, *externalize):
    out.mkdir(parents=True, exist_ok=True)
    listing = out / 'objects.json'
    listing.write_text(json.dumps([str(p) for p in objects]))
    result = run([sys.executable, TOOL, listing, out / 'linked', *externalize])
    linked = out / 'linked'
    if result.returncode == 0:
        objects = [Path(p) for p in json.loads((linked / 'objects.json').read_text())]
        report = json.loads((linked / 'coalesce-report.json').read_text())
        return result, objects, report
    return result, None, None


def compile_driver(out):
    """A830Irq.cpp as an arm64 object over the host doubles: the kext input whose kArmCpu table takes the addresses."""
    doubles = out / 'host-include'
    for name, fixture in HOST_DOUBLES.items():
        path = doubles / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(f'#include "{fixture}"\n')
    obj = out / 'A830Irq.o'
    built = run(['xcrun', 'clang++', '-std=c++20', '-arch', 'arm64', '-DADRENO830_HOST_TEST', '-Wall', '-Wextra', '-Werror',
                 '-c', DRIVER / 'A830Irq.cpp', '-I', doubles, '-I', TESTS, '-I', DRIVER, '-I', ROOT / 'package/include',
                 '-o', obj])
    assert built.returncode == 0, f'clang A830Irq.cpp: {built.stderr[-2000:]}'
    return obj


def assert_weak_definition(obj, name):
    _, n_type, n_sect, n_desc, _ = entry(obj, name)
    assert n_type & N_EXT and n_type & N_TYPE == N_SECT and n_desc & N_WEAK_DEF and n_sect, \
        f'{name} is not a weak definition in {obj.name}: {n_type:#x}/{n_sect}/{n_desc:#x}'


def assert_undefined_external(obj, name):
    _, n_type, n_sect, n_desc, n_value = entry(obj, name)
    assert n_type == N_EXT and not n_sect and not n_desc and not n_value, \
        f'{name} is not an undefined external in {obj.name}: {n_type:#x}/{n_sect}/{n_desc:#x}/{n_value:#x}'


def nm_lines(obj):
    text = run(['xcrun', 'nm', obj])
    assert text.returncode == 0, text.stderr
    return text.stdout.splitlines()


def nm_gate(obj):
    """nm's own reading of the two symbols: undefined (U) and nothing defined (T/t/W/w) as the kext's local stubs."""
    lines = nm_lines(obj)
    for name in ('_' + symbol for symbol in EXTERNALIZED):
        about = [l for l in lines if l.endswith(f' {name}')]
        assert len(about) == 1 and about[0].strip().startswith('U '), f'nm {obj.name}: {about}'
    for name in ('_' + symbol for symbol in KEPT_WEAK):
        about = [l for l in lines if l.endswith(f' {name}')]
        assert len(about) == 1 and not about[0].strip().startswith('U '), f'nm {obj.name}: {about}'


def main():
    with tempfile.TemporaryDirectory(prefix='coalesce-weak-') as tmp:
        out = Path(tmp)
        driver = compile_driver(out)

        # Without --externalize (the shape every other board's KC links): the four stay the driver's weak defaults.
        result, objects, report = run_tool(out / 'baseline', [driver])
        assert result.returncode == 0, result.stderr
        assert not report, f'nothing to coalesce in one object: {report}'
        for symbol in EXTERNALIZED + KEPT_WEAK:
            assert_weak_definition(objects[0], '_' + symbol)

        # With it: attach/count are undefined externals for kc-build.py resolve_native(); disable/enable stay weak
        # (the kernel exports neither). nm agrees, and no T/t/W/w definition of the two remains.
        externalize = ('--externalize', 'armcpu_spi_attach', '--externalize', 'armcpu_spi_count')
        result, objects, report = run_tool(out / 'externalized', [driver], *externalize)
        assert result.returncode == 0, result.stderr
        for symbol in EXTERNALIZED:
            assert_undefined_external(objects[0], '_' + symbol)
        for symbol in KEPT_WEAK:
            assert_weak_definition(objects[0], '_' + symbol)
        assert report == {'_armcpu_spi_attach': {'kept': None, 'kind': 'externalized', 'dropped': ['A830Irq.o']},
                          '_armcpu_spi_count': {'kept': None, 'kind': 'externalized', 'dropped': ['A830Irq.o']}}, report
        assert '2 externalized' in result.stdout and '0 symbols coalesced' in result.stdout, result.stdout
        nm_gate(objects[0])

        # A symbol no object defines is already external: a no-op the kernel's export resolves.
        result, objects, report = run_tool(out / 'absent', [driver], '--externalize', 'never_exported_anywhere')
        assert result.returncode == 0, result.stderr
        assert report == {}, report
        assert objects[0].read_bytes() == driver.read_bytes(), 'an absent externalize changed the object'

        # The coalescing rules keep working: duplicate weak definitions keep the first, drop the other to an external.
        fixtures = compile_objects(out, {'dup_a': PROBE_DUP_A, 'dup_b': PROBE_DUP_B, 'strong': PROBE_STRONG,
                                         'weak_strong': PROBE_WEAK_STRONG, 'strong_b': PROBE_STRONG_B,
                                         'ext_strong': PROBE_EXT_STRONG})
        dup_a, dup_b, strong, weak_strong, strong_b, ext_strong = fixtures
        result, objects, report = run_tool(out / 'dup', [dup_a, dup_b])
        assert result.returncode == 0, result.stderr
        assert report == {'_dup_sym': {'kept': 'dup_a.o', 'kind': 'weak', 'dropped': ['dup_b.o']}}, report
        assert_weak_definition(objects[0], '_dup_sym')
        assert_undefined_external(objects[1], '_dup_sym')
        # The strong definition wins over the weak one.
        result, objects, report = run_tool(out / 'strong', [weak_strong, strong])
        assert result.returncode == 0, result.stderr
        assert report['_strong_sym']['kind'] == 'strong' and report['_strong_sym']['kept'] == 'strong.o', report
        # Two strong definitions are an error.
        result, _, _ = run_tool(out / 'clash', [strong, strong_b])
        assert result.returncode and 'duplicate strong definitions' in result.stderr, result.stderr
        # Externalizing a strong definition is refused: the kernel's symbol must not override it silently.
        result, _, _ = run_tool(out / 'refuse', [ext_strong], '--externalize', 'ext_sym')
        assert result.returncode and '--externalize _ext_sym: strong' in result.stderr, result.stderr
        # Externalizing a symbol defined twice turns both copies external, so no object resolves its own references.
        result, objects, report = run_tool(out / 'both', [dup_a, dup_b], '--externalize', 'dup_sym')
        assert result.returncode == 0, result.stderr
        assert report == {'_dup_sym': {'kept': None, 'kind': 'externalized', 'dropped': ['dup_a.o', 'dup_b.o']}}, report
        assert_undefined_external(objects[0], '_dup_sym')
        assert_undefined_external(objects[1], '_dup_sym')
        print('PASS: coalesce-weak externalizes armcpu_spi_attach/armcpu_spi_count in the k27 kext input '
              '(nm: U _armcpu_spi_attach, U _armcpu_spi_count; disable/enable stay weak), keeps its coalescing rules '
              '(strong over weak, duplicates to undefined externals, duplicate-strong and externalize-strong refusals, '
              'absent no-op, both copies external)')
        return 0


if __name__ == '__main__':
    sys.exit(main())
