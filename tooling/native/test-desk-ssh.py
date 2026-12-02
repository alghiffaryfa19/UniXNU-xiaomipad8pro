#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host test of desk-ssh.sh's -n dry run (no tablet needed; ifconfig via PATH stubs): the per-unit MAC -> its own /30 target
(the same table as the kernel and piano-usbnet-address.sh), -s SERIAL -> the derived host MAC and target, the legacy MAC ->
169.254.80.2 with the -B bind, one attached tablet chosen without flags, two refused with exit 2, and -a / fe80 overrides."""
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
        env = dict(os.environ, IFACES=ifaces, IFDETAIL=ifdetail, INET169=inet169,
                   PATH=f'{stubs}:{os.environ["PATH"]}')
        env.pop('DESK_SSH_MAC', None)
        if USER:
            env['DESK_SSH_USER'] = USER
        else:
            env.pop('DESK_SSH_USER', None)
        if mac_env:
            env['DESK_SSH_MAC'] = mac_env
        p = subprocess.run(['/bin/sh', str(SCRIPT), *args], capture_output=True, text=True, env=env)
        if made:
            key.unlink()
        return p.returncode, p.stdout.strip(), p.stderr.strip()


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

print(f'\n{"PASS" if not failures else "FAIL"}: {len(failures)} failure(s)')
sys.exit(1 if failures else 0)
