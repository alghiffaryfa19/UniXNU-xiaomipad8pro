#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host test of usb-console.py's gadget selection (the pure parts, no ioreg, no device): the product+serial matching predicate,
0 / 1 / >1 attached with and without --serial (None / auto / refusal with the list and exit 2), and the port mapping of one
gadget's IOService subtree, legacy and per-unit (docs/drivers/usb-device-debug.md multi-unit section)."""
import importlib.util
import sys
from pathlib import Path

spec = importlib.util.spec_from_file_location('usb_console', Path(__file__).resolve().parent / 'usb-console.py')
uc = importlib.util.module_from_spec(spec)
spec.loader.exec_module(uc)

failures = []


def check(ok, what):
    print(('  ok    ' if ok else '  FAIL  ') + what)
    if not ok:
        failures.append(what)


def gadget(serial='PIANODBG', ports=('piano kernel console', 'piano user pipe'), product=uc.PRODUCT, callouts=('/dev/cu.usbmodemX1', '/dev/cu.usbmodemX3')):
    """A fake ioreg IOUSBHostDevice with an interface per name and the callout devices macOS made."""
    kids = [{'IOObjectClass': 'IOUSBHostInterface', 'kUSBString': name, 'IOCalloutDevice': callouts[i]}
            for i, name in enumerate(ports)]
    return {'IOObjectClass': 'IOUSBHostDevice', 'kUSBProductString': product, 'kUSBSerialNumberString': serial,
            'IORegistryEntryChildren': kids}


def run(gadgets, serial=None):
    gadget_, message, code = uc.select_gadget(gadgets, serial)
    return gadget_, message, code


legacy = gadget()
pad1, pad2 = gadget('PIANO0A0B00C3', callouts=('/dev/cu.a1', '/dev/cu.a3')), gadget('PIANO0C0D0093', callouts=('/dev/cu.b1', '/dev/cu.b3'))
no_serial = gadget('')

# The predicate: product strings gate, serial strings match case-insensitively, "PIANODBG" is its own name.
check(uc.serial_matches(legacy, 'pianodbg') and uc.serial_matches(legacy, 'PIANODBG') and uc.serial_matches(legacy, 'DBG'),
      'the legacy gadget answers to pianodbg/DBG, case-insensitive')
check(uc.serial_matches(pad1, '0a0b00c3') and uc.serial_matches(pad1, '0A0B00C3') and uc.serial_matches(pad1, 'PIANO0A0B00C3'),
      'a per-unit gadget answers to its hex and to PIANO<hex>')
check(not uc.serial_matches(pad1, '0c0d0093') and not uc.serial_matches(pad1, 'PIANODBG') and not uc.serial_matches(legacy, '0a0b00c3'),
      'serials do not cross')
check(uc.gadget_serial({'kUSBSerialNumberString': None}) == '', 'a gadget without a serial string: empty')

# 0 / 1 / >1, without --serial (the default: one tablet is chosen, two are refused with the list, none waits).
g, msg, code = run([])
check(g is None and msg is None and code == 0, 'none attached: no choice to make (the caller waits, as always)')
g, msg, code = run([legacy])
check(g is legacy and msg is None and code == 0, 'one attached without --serial: chosen (today\'s behavior)')
g, msg, code = run([pad1, pad2])
check(g is None and code == 2 and 'PIANO0A0B00C3' in msg and 'PIANO0C0D0093' in msg and '--serial' in msg,
      'two attached without --serial: refused with the list and exit 2')

# With --serial: the match, the misses, the impossible double.
g, msg, code = run([pad1, pad2], '0a0b00c3')
check(g is pad1 and msg is None and code == 0, '--serial 0a0b00c3 picks pad1')
g, msg, code = run([pad1, pad2], 'PIANO0C0D0093')
check(g is pad2, '--serial PIANO0C0D0093 picks pad2')
g, msg, code = run([legacy], '0a0b00c3')
check(g is None and code == 1 and '0a0b00c3' in msg and 'PIANODBG' in msg, '--serial on a legacy-only bus: error naming what is attached')
g, msg, code = run([legacy], 'PIANODBG')
check(g is legacy, '--serial PIANODBG picks the legacy gadget')
g, msg, code = run([no_serial, no_serial], '0a0b00c3')
check(g is None and code == 1 and '<none>' in msg, '--serial with serial-less gadgets: the list says <none>')

# The ports of one gadget: by interface name, and by order when macOS hides them.
ports = uc.ports_of(pad1)
check(ports == {0: '/dev/cu.a1', 1: '/dev/cu.a3'}, f'ports by interface name ({ports})')
anon = {'IOObjectClass': 'IOUSBHostDevice', 'kUSBProductString': uc.PRODUCT, 'kUSBSerialNumberString': 'PIANO0A0B00C3',
        'IORegistryEntryChildren': [{'IOObjectClass': 'IOUSBHostInterface', 'IOCalloutDevice': '/dev/cu.z9'},
                                    {'IOObjectClass': 'IOUSBHostInterface', 'IOCalloutDevice': '/dev/cu.z8'}]}
check(uc.ports_of(anon) == {0: '/dev/cu.z8', 1: '/dev/cu.z9'}, f'unnamed interfaces: the nodes in order ({uc.ports_of(anon)})')

# The --list network scan (find_networks on given text): the legacy line's interface and per-unit ones apart.
ifconfig = '''lo0: flags=8049<UP,RUNNING> status: active
en0: flags=8863<UP> status: active
	ether 02:00:5e:00:53:2d
	en0: IP-Address
en7: flags=8863<UP> status: active
	ether 02:00:5e:00:53:11
	inet 192.0.2.193 netmask 0xfffffffc
en8: flags=8863<UP> status: active
	ether 02:50:49:41:4e:03
	inet 169.254.80.7 netmask 0xffff0000'''
device_fixture_mac = ':'.join(('02:50:49:41', '00:c3'))
nets = uc.find_networks(ifconfig.replace('02:00:5e:00:53:11', device_fixture_mac))
check([(n[0], n[1]) for n in nets] == [('en7', device_fixture_mac), ('en8', '02:50:49:41:4e:03')],
      f'find_networks: the family by MAC prefix ({[(n[0], n[1]) for n in nets]})')
check(nets[0][3] == ['192.0.2.193'], 'the /30 address listed')
check(uc.parse_ifconfig(ifconfig)[0] == 'en8', 'parse_ifconfig (the legacy helper) still finds the fixed MAC')

print(f'\n{"PASS" if not failures else "FAIL"}: {len(failures)} failure(s)')
sys.exit(1 if failures else 0)
