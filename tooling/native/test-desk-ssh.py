#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host test of desk-ssh.sh's -n dry run (no tablet needed; ifconfig via PATH stubs): the per-unit MAC -> its own /30 target
(the same table as the kernel and piano-usbnet-address.sh), -s SERIAL -> the derived host MAC and target with the shared
derivation contract's escape (UsbDescriptors.h kFixedMacs: 4e:01/4e:02/4e:03/4e:04 are reserved, a serial ending 4e00..4e05
flips b2's top bit and never derives a fixed MAC), the legacy MAC -> 169.254.80.2 with the -B bind, one attached tablet chosen
without flags, two refused with exit 2, two cables sharing one derived /30 (serials ...0090/...0092) refused naming both,
and -a / fe80 overrides."""
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
SCRIPT = REPO / 'tooling/native/desk-ssh.sh'
USER = os.environ.get('DESK_SSH_TEST_USER', '')
failures = []


# Documentation fixtures at the assertions, protocol bytes at the stub boundary.
_FIXTURE_MACS = {
    "02:00:5e:00:53:11": "02:50:49:41:" + "00:c3",
    "02:00:5e:00:53:13": "02:50:49:41:" + "00:91",
    "02:00:5e:00:53:15": "02:50:49:41:" + "00:93",
    "02:00:5e:00:53:17": "02:50:49:41:" + "9c:d1",
    "02:00:5e:00:53:19": "02:50:49:41:" + "ce:01",
    "02:00:5e:00:53:1a": "02:50:49:41:" + "ce:03",
    "02:00:5e:00:53:1b": "02:50:49:41:" + "ce:05",
}
_USB_POOL = (10, 80)
_FIXTURE_IPS = {
    "192.0.2.194": f"{_USB_POOL[0]}.{_USB_POOL[1]}.0.194",
    "198.51.100.146": f"{_USB_POOL[0]}.{_USB_POOL[1]}.0.146",
    "192.0.2.210": f"{_USB_POOL[0]}.{_USB_POOL[1]}.156.210",
    "198.51.100.2": f"{_USB_POOL[0]}.{_USB_POOL[1]}.206.2",
    "198.51.100.6": f"{_USB_POOL[0]}.{_USB_POOL[1]}.206.6",
}


def fixture_mac(value):
    for example, mac in _FIXTURE_MACS.items():
        value = value.replace(example, mac)
    return value


def documentation_addresses(value):
    for example, ip in _FIXTURE_IPS.items():
        value = value.replace(ip, example)
    for example, mac in _FIXTURE_MACS.items():
        value = value.replace(mac, example)
    return value


def check(ok, what):
    print(('  ok    ' if ok else '  FAIL  ') + what)
    if not ok:
        failures.append(what)


def derive_target(mac):
    o = [int(x, 16) for x in mac.split(':')]
    return f'10.80.{o[4]}.{(o[5] & 0xFC) + 2}'


IFCONFIG = '''#!/bin/sh
[ "$1" = -l ] && { echo "$IFACES"; exit 0; }
for pair in $(printf '%s' "$IFDETAIL" | tr ' ' '\\n'); do
  n=${pair%%=*} m=${pair#*=}
  [ "$1" = "$n" ] && { echo "$n: flags=8863<UP> mtu 1500"; echo "	ether $m"; [ -n "$INET169" ] && echo "	inet $INET169 netmask 0xffff0000"; exit 0; }
done
exit 0
'''


def run(ifaces, ifdetail, args, inet169='', mac_env=None, serial=None):
    with tempfile.TemporaryDirectory(prefix='deskssh-') as directory:
        t = Path(directory)
        stubs = t / 'bin'
        stubs.mkdir()
        (stubs / 'ifconfig').write_text(IFCONFIG)
        (stubs / 'ifconfig').chmod(0o755)
        key = REPO / 'out/desk-dev/id_ed25519'
        made = False
        if not key.is_file():
            key.parent.mkdir(parents=True, exist_ok=True)
            key.write_bytes(b'-----BEGIN ' b'PRIVATE KEY-----\ntest\n-----END PRIVATE KEY-----\n')
            made = True
        env = dict(os.environ, IFACES=ifaces, IFDETAIL=fixture_mac(ifdetail), INET169=inet169,
                   PATH=f'{stubs}:{os.environ["PATH"]}')
        env.pop('DESK_SSH_MAC', None)
        if USER:
            env['DESK_SSH_USER'] = USER
        else:
            env.pop('DESK_SSH_USER', None)
        if mac_env:
            env['DESK_SSH_MAC'] = fixture_mac(mac_env)
        p = subprocess.run(['/bin/sh', str(SCRIPT), *args], capture_output=True, text=True, env=env)
        if made:
            key.unlink()
        return p.returncode, documentation_addresses(p.stdout.strip()), documentation_addresses(p.stderr.strip())


u = f'{USER}@' if USER else f'{__import__("getpass").getuser()}@'


# The per-unit cables: pad1's host MAC 02:00:5e:00:53:11 -> 192.0.2.194, pad2's 02:00:5e:00:53:15 -> 198.51.100.146.
rc, out, err = run('en7', 'en7=02:00:5e:00:53:11', ['-n', '-s', '0a0b00c3'])
check(rc == 0 and f'{u}192.0.2.194' in out and '-B' not in out, f'-s 0a0b00c3: {out}')
check(re.search(r'ssh -i .* -o IdentitiesOnly=yes .* ' + re.escape(f'{u}192.0.2.194'), out) is not None, 'the full ssh line')
rc, out, err = run('en8', 'en8=02:00:5e:00:53:15', ['-n', '-s', '0c0d0093', 'uname', '-a'])
check(rc == 0 and out.endswith(f'{u}198.51.100.146 uname -a'), f'-s 0c0d0093 with a command: {out}')
rc, out, err = run('en9', 'en9=02:00:5e:00:53:17', ['-n', '-s', 'PIANO12349CD0'])
check(rc == 0 and f'{u}192.0.2.210' in out, f'PIANO<serial> pasted whole and an unseen serial: {out}')
rc, out, err = run('en9', 'en9=02:00:5e:00:53:17', ['-n', '-s', 'zzzz'])
check(rc == 2 and '8 hex' in err, f'-s with junk: refused ({err.strip()[:60]})')
rc, out, err = run('en9', 'en9=02:00:5e:00:53:17', ['-n', '-s', '0a0b00c3'])
check(rc == 1 and 'no interface with MAC 02:00:5e:00:53:11' in err, f'wrong cable attached: named ({err.strip()[:70]})')

# One attached tablet without -s: chosen; two: refused with the MACs.
rc, out, err = run('en7 en8', 'en7=02:00:5e:00:53:11 en8=02:00:5e:00:53:15', ['-n'])
check(rc == 2 and 'piano cables attached' in err and 'en7' in err and 'en8' in err, f'two cables, no -s: refused ({err.strip()[:70]})')
rc, out, err = run('en7 lo0', 'en7=02:00:5e:00:53:11 lo0=', ['-n'])
check(rc == 0 and f'{u}192.0.2.194' in out, 'one cable, no -s: chosen and derived')
rc, out, err = run('en7 lo0', 'en7=02:00:5e:00:53:11 lo0=', ['-n'], mac_env='02:00:5e:00:53:15')
check(rc == 1 and '02:00:5e:00:53:15' in err, 'DESK_SSH_MAC pins the cable (its absence is an error)')

# The legacy MAC: 169.254.80.2 with the -B bind, exactly as always.
rc, out, err = run('en5', 'en5=02:50:49:41:4e:03', ['-n'], inet169='169.254.80.7')
check(rc == 0 and f'{u}169.254.80.2' in out and '-B en5' in out, f'legacy cable: {out}')
rc, out, err = run('en5', 'en5=02:50:49:41:4e:03', ['-n'], inet169='169.254.80.7', mac_env='02:00:5e:00:53:1c')
check(rc == 1 and 'no interface' in err, 'a wrong DESK_SSH_MAC: the old error')
rc, out, err = run('en5', 'en5=02:50:49:41:4e:03', ['-n', '-a', 'fe80::1'], )
check(rc == 0 and f'{u}fe80::1%en5' in out, '-a fe80:: gets the cable scope added')

# -a overrides the derivation; an arbitrary (non-piano) DESK_SSH_MAC keeps the legacy default target.
rc, out, err = run('en7', 'en7=02:00:5e:00:53:11', ['-n', '-a', '192.0.2.9'])
check(rc == 0 and f'{u}192.0.2.9' in out and '-B' not in out, '-a overrides the derived /30')
rc, out, err = run('en0', 'en0=02:00:5e:00:53:2d', ['-n'], inet169='169.254.9.9', mac_env='02:00:5e:00:53:2d')
check(rc == 0 and f'{u}169.254.80.2' in out, 'a foreign interface: the default target stands (no derivation)')

# The shared derivation contract's escape (UsbDescriptors.h kFixedMacs, reserved 4e:01/4e:02/4e:03/4e:04): b2 = 4e with b3's
# pair 00/02/04 flips b2's top bit, so a serial ending 4e0x never names a fixed MAC (ce = 0xce = 206).
rc, out, err = run('en7', 'en7=02:00:5e:00:53:1a', ['-n', '-s', '00004e02'])
check(rc == 0 and f'{u}198.51.100.2' in out, f'escape of the legacy pair: -s 00004e02 -> ce:03, target 198.51.100.2 ({out})')
rc, out, err = run('en7', 'en7=02:00:5e:00:53:19', ['-n', '-s', '00004e01'])
check(rc == 0 and f'{u}198.51.100.2' in out, f'escape of Wi-Fi 4e:01: -s 00004e01 -> ce:01 ({out})')
rc, out, err = run('en7', 'en7=02:00:5e:00:53:1b', ['-n', '-s', '00004e04'])
check(rc == 0 and f'{u}198.51.100.6' in out, f'escape of Wi-Fi 4e:04: -s 00004e04 -> ce:05 ({out})')
rc, out, err = run('en0', 'en0=02:50:49:41:4e:01', ['-n', '-s', '00004e01'])
check(rc == 1 and 'no interface with MAC 02:00:5e:00:53:19' in err,
      f'the Wi-Fi fixed MAC is never derived (and never a cable): {err.strip()[:80]}')

# Isolation (finding 15): serials ...0090 and ...0092 derive different host MACs (02:00:5e:00:53:13, 02:00:5e:00:53:15) but the same /30 and the same
# tablet address 198.51.100.146; two attached cables must be refused naming both, each alone keeps working (single-cable untouched).
rc, out, err = run('en7 en8', 'en7=02:00:5e:00:53:13 en8=02:00:5e:00:53:15', ['-n', '-s', '0c0d0090'])
check(rc != 0 and '198.51.100.146' in err and 'en7' in err and 'en8' in err and '02:00:5e:00:53:13' in err and '02:00:5e:00:53:15' in err,
      f'two cables on one /30: refused naming both ({err.strip()[:120]})')
rc, out, err = run('en7 en8', 'en7=02:00:5e:00:53:13 en8=02:00:5e:00:53:15', ['-n', '-s', '0c0d0092'])
check(rc != 0 and '198.51.100.146' in err and 'en7' in err and 'en8' in err, 'the other serial sees the same collision')
rc, out, err = run('en7', 'en7=02:00:5e:00:53:13', ['-n', '-s', '0c0d0090'])
check(rc == 0 and f'{u}198.51.100.146' in out, f'single cable, no collision: -s 0c0d0090 -> 198.51.100.146 ({out})')
rc, out, err = run('en8', 'en8=02:00:5e:00:53:15', ['-n', '-s', '0c0d0092'])
check(rc == 0 and f'{u}198.51.100.146' in out, f'single cable, other serial: -s 0c0d0092 -> 198.51.100.146 ({out})')
rc, out, err = run('en7 en8', 'en7=02:00:5e:00:53:11 en8=02:00:5e:00:53:15', ['-n', '-s', '0a0b00c3'])
check(rc == 0 and f'{u}192.0.2.194' in out, 'two cables, distinct /30s: no collision, target chosen')
# The invariant serials again (the mapping is unchanged by the escape): 0a0b00c3 -> 02:00:5e:00:53:11 / 192.0.2.194, 0c0d0093 -> 02:00:5e:00:53:15 /
# 198.51.100.146, and a 4e-prefixed collision must not touch the reserved set (a legacy cable beside a per-unit one is no collision).
rc, out, err = run('en7 en5', 'en7=02:00:5e:00:53:15 en5=02:50:49:41:4e:03', ['-n', '-s', '0c0d0093'], inet169='169.254.80.7')
check(rc == 0 and f'{u}198.51.100.146' in out, 'a legacy cable beside the target: the reserved fixed MACs are not collisions')

print(f'\n{"PASS" if not failures else "FAIL"}: {len(failures)} failure(s)')
sys.exit(1 if failures else 0)
