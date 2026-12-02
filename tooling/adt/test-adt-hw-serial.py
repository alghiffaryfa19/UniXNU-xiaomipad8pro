#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host test of make-piano-adt.py --hw-serial (the unit's ABL fastboot serial as ADT /chosen piano-hw-serial): 8 hex validated,
empty (or PIANO_HW_SERIAL unset) means no property; with the property PianoDwc3 derives its per-unit USB serial and NCM MACs.
Round trip via adt-dump.py's parse_tree; the property lands byte for byte "0a0b00c3\\0" (the generator's string encoding).
The full build needs the research tree (dtc, the UniXNU generator), like test-adt-panic-pram.py; the argument parsing is
checked without it."""
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import importlib.util  # noqa: E402


def _load_dump():
    spec = importlib.util.spec_from_file_location('adt_dump', Path(__file__).resolve().parent / 'adt-dump.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


adt_dump = _load_dump()
parse_tree = adt_dump.parse_tree

DEVICE = Path(__file__).resolve().parents[2]
TOOLS = DEVICE / 'tooling/adt'
RESEARCH = Path(os.environ.get('UNIXNU_RESEARCH', Path.home() / 'Downloads/XiaomiPad8Pro-Ubuntu/unixnu-research'))
failures = []


def check(ok, what):
    print(('  ok    ' if ok else '  FAIL  ') + what)
    if not ok:
        failures.append(what)


def research_ready():
    return (shutil.which('dtc') and (RESEARCH / 'UniXNU/scripts/unixnu/config.py').exists()
            and (RESEARCH / 'UniXNU-sm8750-common/dts').exists())


def make_adt(out, extra=()):
    env = {**os.environ, 'UNIXNU_RESEARCH': str(RESEARCH)}
    result = subprocess.run([sys.executable, str(TOOLS / 'make-piano-adt.py'), str(out),
                             '--unique-chip-id', '47554e5941480001', '--no-bt-address', *extra],
                            capture_output=True, text=True, env=env, cwd=DEVICE)
    return result


def chosen_property(adt_bytes, name):
    """The /chosen property `name` (None when absent), read with adt-dump.py's own parser."""
    props, children = parse_tree(adt_bytes)
    chosen = next((child for child in children if child and child[0] and
                   any(n == 'name' and v == b'chosen\x00' for n, v in child[0])), None)
    if chosen is None:
        return None
    return dict((n, v) for n, v in chosen[0]).get(name)


def main():
    if not research_ready():
        print('SKIP: no research tree (UNIXNU_RESEARCH) or dtc: the ADT build itself is not checked here')
        return 0
    with tempfile.TemporaryDirectory(prefix='adt-hw-serial-') as directory:
        out = Path(directory) / 'p.adt'
        # The property round trip: given on the command line.
        r = make_adt(out, ['--hw-serial', '0A0B00C3'])
        check(r.returncode == 0, f'--hw-serial 0A0B00C3 builds ({r.stderr[-160:] if r.returncode else "ok"})')
        if r.returncode == 0:
            prop = chosen_property(out.read_bytes(), 'piano-hw-serial')
            check(prop == b'0a0b00c3\x00', f'/chosen piano-hw-serial is "0a0b00c3\\0" ({prop!r})')
            check('piano-hw-serial 0a0b00c3' in r.stdout, 'the build note names it')
        # The env path: PIANO_HW_SERIAL.
        env_out = Path(directory) / 'e.adt'
        r = subprocess.run([sys.executable, str(TOOLS / 'make-piano-adt.py'), str(env_out),
                            '--unique-chip-id', '47554e5941480001', '--no-bt-address'],
                           capture_output=True, text=True,
                           env={**os.environ, 'UNIXNU_RESEARCH': str(RESEARCH), 'PIANO_HW_SERIAL': '0c0d0093'}, cwd=DEVICE)
        check(r.returncode == 0 and chosen_property(env_out.read_bytes(), 'piano-hw-serial') == b'0c0d0093\x00',
              'PIANO_HW_SERIAL lands the same way')
        # Absent without the flag (and with an empty env value): no property, byte-identical to the legacy ADT.
        plain_out = Path(directory) / 'p0.adt'
        r = make_adt(plain_out)
        plain = chosen_property(plain_out.read_bytes(), 'piano-hw-serial') if r.returncode == 0 else 'build failed'
        check(r.returncode == 0 and plain is None, f'no flag: no piano-hw-serial ({plain!r})')
        empty_out = Path(directory) / 'p1.adt'
        r = subprocess.run([sys.executable, str(TOOLS / 'make-piano-adt.py'), str(empty_out),
                            '--unique-chip-id', '47554e5941480001', '--no-bt-address'],
                           capture_output=True, text=True,
                           env={**os.environ, 'UNIXNU_RESEARCH': str(RESEARCH), 'PIANO_HW_SERIAL': ''}, cwd=DEVICE)
        check(r.returncode == 0 and chosen_property(empty_out.read_bytes(), 'piano-hw-serial') is None,
              'empty PIANO_HW_SERIAL: no property (the legacy VM behavior)')
        # The validation.
        for bad in ('0a0b00c', '0a0b00c30', '0a0b00cg', 'zzzzzzzz'):
            r = make_adt(out, ['--hw-serial', bad])
            check(r.returncode != 0 and '8 hex' in (r.stderr + r.stdout), f'--hw-serial {bad}: refused')
    print(f'\n{"PASS" if not failures else "FAIL"}: {len(failures)} failure(s)')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
