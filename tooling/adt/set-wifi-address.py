#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Give a built piano ADT the unit's own Wi-Fi address: /chosen mac-address-wifi0, everything else byte for byte the input's.

  set-wifi-address.py IN.adt OUT.adt --address-file FILE    FILE: one line, six hex pairs separated by colons (private, never
                                                            committed; the value never appears in a message)
  set-wifi-address.py IN.adt OUT.adt --from-wlan-mac FILE   FILE: stock Android's persist wlan/wlan_mac.bin ("wlan0=" and twelve
                                                            hex digits), the unit's factory address as Android itself takes it
  set-wifi-address.py ADT --show                            whether the ADT carries a unit's address or a retired shared constant

Why (docs/drivers/wifi.md "The station's address is the unit's", 2026-12-05): en0's address was one constant on every tablet
(02:50:49:41:4e:01, configs/k273-adt.toml), and two tablets on one access point were one station to it. The kexts (PianoUnitMac.h)
take this property when it is a unit's address, else they make one from /chosen piano-hw-serial. A Mac's iBoot fills the same
property; the chip's Linux driver takes the system firmware's address the same way when the firmware's own is zeros.

The property must already exist with six bytes (every piano ADT has it): the edit changes those six bytes and nothing else, which
the tool proves on its output before writing it (same length, no byte outside the property's value differs).
"""
import argparse
import importlib.util
import re
import sys
from pathlib import Path

spec = importlib.util.spec_from_file_location('boot_args', Path(__file__).with_name('boot_args.py'))
boot_args = importlib.util.module_from_spec(spec)
spec.loader.exec_module(boot_args)

PROP = 'mac-address-wifi0'
SHARED_PREFIX = bytes.fromhex('025049414e')   # the retired shared constants 4e:01 to 4e:04 (PianoUnitMac.h sharedConstant)


def shared_constant(mac):
    return mac[:5] == SHARED_PREFIX and 1 <= mac[5] <= 4


def unit_address(mac):
    """PianoUnitMac.h unitAddress: six bytes, unicast, not zeros, not a retired shared constant."""
    return len(mac) == 6 and not mac[0] & 1 and any(mac) and not shared_constant(mac)


def read_address(path, wlan_mac):
    """The six bytes of a private address file. The value never appears in a message."""
    try:
        text = path.read_text().strip()
    except (OSError, UnicodeDecodeError):
        raise SystemExit(f'{path}: cannot read an address') from None
    if wlan_mac:
        match = re.fullmatch(r'wlan0=([0-9A-Fa-f]{12})', text.splitlines()[0].strip() if text else '')
        raw = bytes.fromhex(match.group(1)) if match else b''
    else:
        parts = text.split(':')
        try:
            raw = bytes(int(x, 16) for x in parts) if len(parts) == 6 and all(len(x) == 2 for x in parts) else b''
        except ValueError:
            raw = b''
    if not unit_address(raw):
        raise SystemExit(f'{path}: not a unit address (six hex pairs, unicast, not zeros, not a retired shared constant)')
    return raw


def wifi_prop(root):
    props = [p for p in boot_args.chosen(root)[0] if p[0] == PROP]
    if len(props) != 1:
        raise SystemExit(f'the ADT has {len(props)} /chosen {PROP} properties (one expected)')
    p = props[0]
    if p[1] & 0x80000000 or p[1] != 6 or len(p[2]) != 6:
        raise SystemExit(f'/chosen {PROP} is not a plain six-byte property')
    return p


def set_address(data, mac):
    """ADT bytes with /chosen mac-address-wifi0 = mac; proven to differ from `data` in that value only."""
    root = boot_args.load(data)
    p = wifi_prop(root)
    old = bytes(p[2])
    p[2] = bytes(mac)
    out = boot_args.serialize(root)
    if len(out) != len(data):
        raise SystemExit('the edit changed the ADT length')
    changed = [i for i, (a, b) in enumerate(zip(data, out)) if a != b]
    if changed and changed[-1] - changed[0] >= 6:
        raise SystemExit('the edit changed bytes outside one six-byte value')
    if changed:
        # the changed span lies inside the one place where the old value sat with the property's name before it
        start = data.find(PROP.encode().ljust(32, b'\0') + (6).to_bytes(4, 'little') + old)
        value_at = start + 36
        if start < 0 or not (value_at <= changed[0] and changed[-1] < value_at + 6):
            raise SystemExit('the edit is not at /chosen mac-address-wifi0')
    check = wifi_prop(boot_args.load(out))
    if bytes(check[2]) != bytes(mac):
        raise SystemExit('the written ADT does not read back the address')
    return out, old


def kind(mac):
    if shared_constant(mac):
        return 'a retired shared constant (the kexts make an address from piano-hw-serial instead)'
    if not unit_address(mac):
        return 'not a station address (the kexts make an address from piano-hw-serial instead)'
    return "a unit's address, " + ('locally administered' if mac[0] & 2 else 'globally administered (a factory address)')


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('input', type=Path)
    p.add_argument('output', type=Path, nargs='?')
    p.add_argument('--address-file', type=Path)
    p.add_argument('--from-wlan-mac', type=Path)
    p.add_argument('--show', action='store_true')
    a = p.parse_args()
    data = a.input.read_bytes()
    if a.show:
        mac = bytes(wifi_prop(boot_args.load(data))[2])
        print(f'{a.input}: /chosen {PROP}: {kind(mac)}, first three bytes {mac[:3].hex(":")}')
        return 0
    if not a.output or bool(a.address_file) == bool(a.from_wlan_mac):
        p.error('IN OUT with exactly one of --address-file / --from-wlan-mac (or ADT --show)')
    mac = read_address(a.from_wlan_mac or a.address_file, bool(a.from_wlan_mac))
    out, old = set_address(data, mac)
    a.output.parent.mkdir(parents=True, exist_ok=True)
    a.output.write_bytes(out)
    print(f'{a.output}: /chosen {PROP} was {kind(old)}; now {kind(mac)}, first three bytes {mac[:3].hex(":")}; '
          f'{len(out)} bytes, {sum(x != y for x, y in zip(data, out))} byte(s) differ from the input, all in that value')
    return 0


if __name__ == '__main__':
    sys.exit(main())
