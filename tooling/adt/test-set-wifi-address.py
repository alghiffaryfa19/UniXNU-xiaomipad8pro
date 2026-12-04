#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host test of set-wifi-address.py: /chosen mac-address-wifi0 of a built ADT becomes the unit's address and nothing else changes.

The failure shape behind it (2026-12-05): every ADT carried the same constant and both kexts took it, so two tablets were one
station to an access point. Checked here on a synthetic ADT (no research tree needed): the six bytes change in place, the value
never appears in the tool's output, and everything that is not a unit's address is refused."""
import importlib.util
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

TOOLS = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('boot_args', TOOLS / 'boot_args.py')
boot_args = importlib.util.module_from_spec(spec)
spec.loader.exec_module(boot_args)
failures = []


def check(ok, what):
    print(('  ok    ' if ok else '  FAIL  ') + what)
    if not ok:
        failures.append(what)


def node(name, props, children=()):
    return [[['name', len(name) + 1, name.encode() + b'\0', None]] + [[k, len(v), v, None] for k, v in props], list(children)]


def adt(wifi=bytes.fromhex('025049414e01'), with_wifi=True):
    chosen = [('piano-hw-serial', b'0a1b2c3d\0'), ('mac-address-bluetooth0', bytes.fromhex('001122aabbcc')),
              ('piano-boot-args-macos', b'piano-wifi=8 piano-wifi-en0=1\0')]
    if with_wifi:
        chosen.insert(1, ('mac-address-wifi0', wifi))
    root = node('device-tree', [('serial-number', b'DVMPIANO001\0')],
                [node('chosen', chosen), node('arm-io', [('ranges', struct.pack('<QQ', 1, 2))])])
    data = boot_args.serialize(root)
    assert boot_args.serialize(boot_args.load(data)) == data
    return data


def colons(mac, upper=False):
    """Six bytes as an address file's line (the test's made-up addresses are built, not written out)."""
    text = ':'.join(f'{b:02x}' for b in mac)
    return text.upper() if upper else text


GROUP = bytes.fromhex('01005e000001')


def run(*args):
    return subprocess.run([sys.executable, str(TOOLS / 'set-wifi-address.py'), *map(str, args)], capture_output=True, text=True)


def builder():
    """make-piano-adt.py --wifi-address-file: the same property at build time (needs the research tree and dtc, like
    test-adt-hw-serial.py; skipped without them)."""
    import os
    import shutil
    device = TOOLS.parents[1]
    research = Path(os.environ.get('UNIXNU_RESEARCH', Path.home() / 'Downloads/XiaomiPad8Pro-Ubuntu/unixnu-research'))
    if not (shutil.which('dtc') and (research / 'UniXNU/scripts/unixnu/config.py').exists()
            and (research / 'UniXNU-sm8750-common/dts').exists()):
        print('  SKIP  make-piano-adt.py --wifi-address-file: no research tree or dtc')
        return

    def make(out, *extra):
        return subprocess.run([sys.executable, str(TOOLS / 'make-piano-adt.py'), str(out), '--unique-chip-id', '47554e5941480001',
                               '--no-bt-address', '--identity', 'configs/k273-adt.toml', *map(str, extra)],
                              capture_output=True, text=True, env={**os.environ, 'UNIXNU_RESEARCH': str(research)}, cwd=device)

    def wifi(path):
        props = [q for q in boot_args.chosen(boot_args.load(path.read_bytes()))[0] if q[0] == 'mac-address-wifi0']
        return bytes(props[0][2]) if props else None

    with tempfile.TemporaryDirectory(prefix='adt-wifi-') as tmp:
        tmp = Path(tmp)
        (tmp / 'address').write_text(colons(bytes.fromhex('00a1b2c3d4e5')) + '\n')
        r = make(tmp / 'unit.adt', '--wifi-address-file', tmp / 'address')
        check(r.returncode == 0 and wifi(tmp / 'unit.adt') == bytes.fromhex('00a1b2c3d4e5'),
              f'builder: --wifi-address-file lands in /chosen mac-address-wifi0 ({r.stderr[-160:] if r.returncode else "ok"})')
        check('c3d4e5' not in (r.stdout + r.stderr).lower().replace(':', ''), 'builder: the address is not in the build note')
        r = make(tmp / 'plain.adt', '--no-wifi-address')
        check(r.returncode == 0 and wifi(tmp / 'plain.adt') == bytes.fromhex('025049414e01'),
              'builder: --no-wifi-address keeps the table value (the kexts then make one from piano-hw-serial)')
        (tmp / 'shared').write_text('02:50:49:41:4e:01\n')
        r = make(tmp / 'shared.adt', '--wifi-address-file', tmp / 'shared')
        check(r.returncode != 0, 'builder: the retired shared constant is refused as a unit address')
        (tmp / 'group').write_text(colons(GROUP) + '\n')
        r = make(tmp / 'group.adt', '--wifi-address-file', tmp / 'group')
        check(r.returncode != 0, 'builder: a group address is refused')
        r = make(tmp / 'missing.adt', '--wifi-address-file', tmp / 'no-such-file')
        check(r.returncode != 0, 'builder: a missing address file is refused')


def main():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        src = tmp / 'in.adt'
        src.write_bytes(adt())
        factory = bytes.fromhex('00a1b2c3d4e5')   # made up, globally administered
        (tmp / 'address').write_text(colons(factory) + '\n')
        (tmp / 'wlan_mac.bin').write_text('wlan0=' + factory.hex().upper() + '\n')

        r = run(src, '--show')
        check(r.returncode == 0 and 'retired shared constant' in r.stdout, 'the built ADT shows the retired shared constant')

        for flag, file in (('--address-file', 'address'), ('--from-wlan-mac', 'wlan_mac.bin')):
            out = tmp / f'out{flag}.adt'
            r = run(src, out, flag, tmp / file)
            check(r.returncode == 0, f'{flag}: the tool succeeds ({r.stderr.strip()})')
            if r.returncode:
                continue
            a, b = src.read_bytes(), out.read_bytes()
            diff = [i for i, (x, y) in enumerate(zip(a, b)) if x != y]
            check(len(a) == len(b) and diff and diff[-1] - diff[0] < 6, f'{flag}: same length, the difference lies within six bytes')
            at = a.find(b'mac-address-wifi0'.ljust(32, b'\0')) + 36
            check(b[at:at + 6] == factory and all(at <= i < at + 6 for i in diff), f'{flag}: the six bytes are the property value')
            check(boot_args.serialize(boot_args.load(b)) == b, f'{flag}: the output parses and writes back byte for byte')
            said = (r.stdout + r.stderr).lower().replace(':', '')
            check('00a1b2c3d4e5' not in said and 'c3d4e5' not in said and '00a1b2' not in said, f'{flag}: the address is not in the tool\'s output')
            check('globally administered' in r.stdout and colons(factory[-2:]) in r.stdout, f'{flag}: the kind and the last two bytes are')
            r2 = run(out, '--show')
            check(r2.returncode == 0 and "a unit's address" in r2.stdout, f'{flag}: --show on the output says a unit\'s address')

        # fail closed: nothing that is not a unit's address reaches an ADT
        bad = {'zeros': colons(bytes(6)), 'a group address': colons(GROUP), 'all ones': colons(b'\xff' * 6),
               'the retired en0 constant': '02:50:49:41:4e:01', 'the retired station constant': '02:50:49:41:4e:04',
               'five pairs': colons(factory[:5]), 'seven pairs': colons(factory + b'\xf6'), 'no colons': factory.hex(),
               'not hex': colons(factory)[:-2] + 'zz', 'empty': ''}
        for what, text in bad.items():
            f = tmp / 'bad'
            f.write_text(text + '\n')
            out = tmp / 'bad.adt'
            r = run(src, out, '--address-file', f)
            check(r.returncode != 0 and not out.exists(), f'refused: {what}')
        for what, text in {'another interface': 'wlan1=' + factory.hex(), 'eleven digits': 'wlan0=' + factory.hex()[:11],
                           'a group address': 'wlan0=' + GROUP.hex(), 'colons': 'wlan0=' + colons(factory, upper=True)}.items():
            f = tmp / 'badwlan'
            f.write_text(text + '\n')
            out = tmp / 'badwlan.adt'
            r = run(src, out, '--from-wlan-mac', f)
            check(r.returncode != 0 and not out.exists(), f'refused wlan_mac.bin: {what}')
        r = run(src, tmp / 'x.adt', '--address-file', tmp / 'address', '--from-wlan-mac', tmp / 'wlan_mac.bin')
        check(r.returncode != 0, 'refused: both sources at once')
        r = run(src, tmp / 'x.adt', '--address-file', tmp / 'no-such-file')
        check(r.returncode != 0 and not (tmp / 'x.adt').exists(), 'refused: a missing address file')

        # an ADT without the property, or with one of another size, is not edited (the tool never adds or resizes)
        none = tmp / 'none.adt'
        none.write_bytes(adt(with_wifi=False))
        r = run(none, tmp / 'none-out.adt', '--address-file', tmp / 'address')
        check(r.returncode != 0 and not (tmp / 'none-out.adt').exists(), 'refused: an ADT without /chosen mac-address-wifi0')
        odd = tmp / 'odd.adt'
        odd.write_bytes(adt(wifi=bytes(8)))
        r = run(odd, tmp / 'odd-out.adt', '--address-file', tmp / 'address')
        check(r.returncode != 0 and not (tmp / 'odd-out.adt').exists(), 'refused: a property that is not six bytes')

        # setting the address an ADT already has changes nothing
        same = tmp / 'same.adt'
        r = run(tmp / 'out--address-file.adt', same, '--address-file', tmp / 'address')
        check(r.returncode == 0 and same.read_bytes() == (tmp / 'out--address-file.adt').read_bytes(), 'idempotent: same address, same bytes')
    builder()
    if failures:
        print(f'test-set-wifi-address: {len(failures)} check(s) FAILED')
        return 1
    print('test-set-wifi-address: all checks passed')
    return 0


if __name__ == '__main__':
    sys.exit(main())
