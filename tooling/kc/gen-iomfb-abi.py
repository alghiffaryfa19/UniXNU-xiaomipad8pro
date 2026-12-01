#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Generate the framebuffer base declarations consumed by NativeGopDisplay."""

import argparse
from collections import defaultdict
from functools import cache
from pathlib import Path
import re
import subprocess

from fileset_kc import Kernelcache
from kc_vtable import Vtables, instance_size
from ptrauth_disc import discriminator

GRAPHICS = 'com.apple.iokit.IOMobileGraphicsFamily'
PARAVIRT = 'com.apple.driver.AppleParavirtGPUIOGPUFamily'
BASE, LEGACY, DERIVED = 'IOMobileFramebuffer', 'IOMobileFramebufferLegacy', 'AppleParavirtDisplay'
SERVICE_SLOTS = 272
MACROS = {0, 1, 7, 16}
MEMBER = re.compile(r'__ZN(K?)(\d+)(\w+)$')
IDENTIFIER = re.compile(r'[A-Za-z_][\w:]*')
BUILTIN = set('void bool char signed unsigned short int long float double const volatile __int128'.split())
INCLUDED = set('IOService IOUserClient OSDictionary OSObject IOMemoryMap IOMemoryDescriptor task OSString OSData '
               'IOSurface OSArray OSNumber OSSymbol IOWorkLoop IOCommandGate'.split())
RETURN_TYPES = {
    'void': 'has_multiple_dcp flush_rtps idle_surface_release set_power_on_pending',
    'void *': 'getDisplayedDataAP get_diags_handler',
    'uint32_t': 'display_width display_height global_index protection_bits syncRate getActivePeriod_us',
    'uint64_t': 'get_current_absolute_time getDefaultVBLDelta',
    'bool': ('supports_write_debug_info is_main_display start_hardware are_timings_enabled async_swap_supported '
             'keep_swaps_on_disconnect isReplaying aot_enabled vmaod_enabled is_dual_pipe_config need_swap_notify '
             'finfo_support_io_shared_queue is_ready_to_notify_power_on is_power_on_pending get_clamshell_state '
             'get_second_external_state'),
}
RETURNS = {method: result for result, names in RETURN_TYPES.items() for method in names.split()}
SERVICE = {
    'free': 'void free()',
    'init': 'bool init(OSDictionary *)',
    'setProperties': 'IOReturn setProperties(OSObject *)',
    'systemWillShutdown': 'void systemWillShutdown(IOOptionBits)',
    'probe': 'IOService *probe(IOService *, SInt32 *)',
    'start': 'bool start(IOService *)',
    'stop': 'void stop(IOService *)',
    'getWorkLoop': 'IOWorkLoop *getWorkLoop() const',
    'newUserClient': 'IOReturn newUserClient(task_t, void *, UInt32, IOUserClient **)',
    'setPowerState': 'IOReturn setPowerState(unsigned long, IOService *)',
}


def member(symbol):
    match = MEMBER.fullmatch(symbol)
    if match is not None:
        const, length, suffix = match.groups()
        size = int(length)
        if size < len(suffix):
            return suffix[:size], const, suffix[size:]
    return None


@cache
def signature(symbol):
    result = subprocess.run(['llvm-cxxfilt', '-n', symbol], text=True, capture_output=True, check=True)
    match = re.fullmatch(r'.*?::(~?\w+)\((.*)\)( const)?', result.stdout.strip())
    if match is None:
        raise ValueError(f'cannot demangle {symbol}: {result.stdout.strip()}')
    name, params, const = match.groups()
    params = '' if params == 'void' else params
    return f'    virtual {RETURNS.get(name, "IOReturn")} {name}({params}){const or ""}', params


def implementing_class(symbol):
    if symbol.startswith('___cxa_pure_virtual'):
        return None
    parsed = member(symbol)
    return parsed[0] if parsed else symbol


def methods_by_diversity(kc):
    tails = {}
    for kext in (GRAPHICS, PARAVIRT):
        for symbol, *_ in kc.symbols(kc.macho(kext)):
            parsed = member(symbol)
            if parsed and parsed[0] in (BASE, LEGACY, DERIVED):
                tails.setdefault(parsed[1:], symbol)
    result = {}
    for owner in (BASE, LEGACY):
        encoded_owner = f'{len(owner)}{owner}'
        index = defaultdict(list)
        for (const, tail), symbol in tails.items():
            introducing = tail.replace(f'N{encoded_owner}', 'NS_')
            index[discriminator(f'_ZN{const}{encoded_owner}{introducing}')].append(symbol)
        result[owner] = index
    return result


def annotated(declaration, slot, diversity):
    return f'{declaration:<130} // {slot} {diversity:#06x}'


def class_members(kc, index):
    base, legacy, derived = (index.slots(owner) for owner in (BASE, LEGACY, DERIVED))
    methods = methods_by_diversity(kc)
    declarations = {BASE: [], LEGACY: []}
    argument_lists = []
    for slot, diversity, symbol in legacy[:SERVICE_SLOTS]:
        parsed = member(symbol)
        if slot in MACROS or not parsed or parsed[0] != LEGACY:
            continue
        method = re.match(r'(\d+)(\w+)', parsed[2])
        name = method[2][:int(method[1])]
        if name not in SERVICE:
            raise ValueError(f'slot {slot}: unsupported IOService override {symbol}')
        declarations[LEGACY].append(annotated(f'    virtual {SERVICE[name]} override;', slot, diversity))

    for slot, _, symbol in legacy[SERVICE_SLOTS:]:
        owner = BASE if slot < len(base) else LEGACY
        diversity = derived[slot][1]
        candidates = methods[owner].get(diversity, [])
        if len(candidates) != 1:
            raise ValueError(f'{owner} slot {slot} ({diversity:#06x}): expected one declaration, found {candidates[:4]}')
        declaration, params = signature(candidates[0])
        argument_lists.append(params)
        inherited = implementing_class(base[slot][2] if owner == BASE else symbol)
        declarations[owner].append(annotated(declaration + (' = 0;' if inherited is None else ';'), slot, diversity))
        if owner == BASE:
            implementation = implementing_class(symbol)
            if implementation not in (BASE, LEGACY, None):
                raise ValueError(f'{LEGACY} slot {slot} names {symbol}')
            if implementation != BASE:
                suffix = ' override = 0;' if implementation is None else ' override;'
                declarations[LEGACY].append(annotated(declaration + suffix, slot, diversity))
    return declarations, argument_lists, len(legacy)


def forward_declarations(arguments):
    names = set(IDENTIFIER.findall(' '.join(arguments)))
    nested = sorted(name.split('::', 1)[1] for name in names if name.startswith(f'{LEGACY}::'))
    other = sorted(name for name in names if name.split('::')[0] not in BUILTIN | INCLUDED | {LEGACY})
    groups = defaultdict(list)
    for name in other:
        *namespace, simple = name.split('::')
        type_use = re.compile(r'(?:^|,)\s*' + re.escape(name) + r'\s*(?:,|$)')
        if any(type_use.search(params) for params in arguments):
            groups[tuple(namespace)].append(f'enum {simple} : uint32_t;')
        else:
            groups[tuple(namespace)].append(f'struct {simple};')
    lines = []
    for namespace, declarations in sorted(groups.items()):
        if namespace:
            lines.append(''.join(f'namespace {name} {{ ' for name in namespace) + ' '.join(declarations) + ' ' + '}' * len(namespace))
        else:
            lines.extend(declarations)
    return lines, nested, sorted(set(nested) & set(other))


def generate(kc):
    members, arguments, count = class_members(kc, Vtables(kc))
    forwards, nested, shadowed = forward_declarations(arguments)
    size = instance_size(kc, LEGACY, GRAPHICS)
    if size is None:
        raise ValueError(f'{LEGACY}: could not read the instance size')
    lines = [
        '// Generated by tooling/kc/gen-iomfb-abi.py. Do not edit.',
        '// Slot numbers and PAC diversities come from the reference kernel collection.',
        '#pragma once',
        '#include <IOKit/IOService.h>',
        '#include <IOKit/IOUserClient.h>',
        '#include <IOKit/IOMemoryDescriptor.h>',
        '#include <stdint.h>',
        '',
        'class IOSurface;',
        *forwards,
    ]
    for cls, parent in ((BASE, 'IOService'), (LEGACY, BASE)):
        lines.extend(('', f'class {cls} : public {parent} {{', f'    OSDeclareAbstractStructors({cls})', 'public:'))
        if cls == LEGACY:
            lines.extend(f'    struct {name};' for name in nested)
            if shadowed:
                qualify = re.compile(r'(?<![\w:])(' + '|'.join(map(re.escape, shadowed)) + r')\b')
                members[cls] = [qualify.sub(r'::\1', decl) for decl in members[cls]]
        lines.extend(members[cls])
        if cls == LEGACY:
            lines.append(f'    uint8_t iomfbLegacyState[{size:#x} - sizeof(IOService)];   // the instance size of its MetaClass')
        lines.append('};')
    lines.extend(('', f'static_assert(sizeof({LEGACY}) == {size:#x}, "{LEGACY} instance size");',
                  f'enum : unsigned {{IOMobileFramebufferLegacySlots = {count}}};', ''))
    return '\n'.join(lines)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('kc', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    try:
        args.output.write_text(generate(Kernelcache(args.kc.read_bytes())))
    except (OSError, ValueError, KeyError, IndexError, subprocess.CalledProcessError) as error:
        parser.exit(1, f'GOP ABI: {error}\n')
    print(f'{args.output}: generated framebuffer declarations')


if __name__ == '__main__':
    main()
