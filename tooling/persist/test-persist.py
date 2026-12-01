#!/usr/bin/env python3
"""Host-only tests of tooling/persist (no tablet, no fastboot, no NAS):

1. tablet.sh's read/write subcommands on a scratch file (hash, peek, zero-sha, copy, write, fetch, send, restore), against Python.
2. maint-session.py's whole write path against a FAKE TABLET: a sparse 510 GB file as LUN 0 holding a synthetic GPT
   with the install geometry, a root manifest and a Data store bound to a test seed (window shrunk to 2049
   blocks), a sparse LUN 4 with boot_a/vendor_boot_a/init_boot_a/boot_b, a temporary "NAS" directory, and a stand-in for
   maint-shell.py that runs tablet.sh's subcommands in Python over those files (partitions as offset views of the disks).
   Runs map, backup, gpt, store (move), esp, check, boot-a, check, then the rollbacks esp, store, gpt, boot-a, and checks that
   every region is byte for byte what it was. Also checks that a changed-but-not-written region stops the session, and that once
   installed, esp-final refuses an ESP whose seed is not the store's (docs/data-store.md section 9) unless its record says
   --replace-data, and writes one of the store's seed.
  test-persist.py [--keep DIR]
"""
import argparse
import fcntl
import hashlib
import http.client
import importlib.util
import json
import os
import plistlib
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path
from unittest.mock import Mock, call, patch

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import common  # noqa: E402
sys.path.insert(0, str(common.DEVICE / 'tooling/kc/tests'))
from kc_fixture import kc_bytes, prelink_plist  # noqa: E402

B = common.LBA
MiB = 1 << 20
LUN4 = {'boot_a': ('sde13', 316825600, 100663296), 'vendor_boot_a': ('sde23', 497049600, 100663296),
        'init_boot_a': ('sde28', 736387072, 8388608), 'boot_b': ('sdf13', 838860800, 100663296)}
PAGES = 2047                                   # test seed: 2047 pages -> W = 1 + 1 + 2047 = 2049 blocks
failures = []


def check(ok, what):
    print(('  ok    ' if ok else '  FAIL  ') + what, flush=True)
    if not ok:
        failures.append(what)


# ---------------------------------------------------------------------------------------------------------------------------
# The fake tablet (this file is also the maint-shell stand-in: test-persist.py --fake-shell COMMAND TIMEOUT)

def fake_nodes(root):
    lun0 = root / 'lun0.img'
    nodes = {'sda': (lun0, 0, common.LUN0_BLOCKS * B), 'sde': (root / 'lun4.img', 0, 1 << 30), 'sdf': (root / 'lun4.img', 0, 1 << 30)}
    with open(lun0, 'rb') as f:
        f.seek(2 * B)
        entries = f.read(64 * 128)
    for i in range(64):
        e = entries[i * 128:(i + 1) * 128]
        if any(e[:16]):
            first, last = struct.unpack_from('<QQ', e, 32)
            nodes[f'sda{i + 1}'] = (lun0, first * B, (last - first + 1) * B)
    for name, (node, off, size) in LUN4.items():
        nodes[node] = (root / 'lun4.img', off, size)
    return nodes


def fake_shell(command):
    root = Path(os.environ['FAKE_ROOT'])
    pp = root / 'pp'
    pp.mkdir(exist_ok=True)
    out = []
    for part in [c.strip() for c in command.split(';')]:
        if not part or part.startswith('stty') or part == 'sync':
            continue
        argv = part.split()
        if argv[0] == 'sh' and argv[1] == '/run/pp/tablet.sh':
            out.append(fake_tablet(root, pp, argv[2:]))
        elif argv[0] == 'piano-maint':
            out.append(f'piano-maint {" ".join(argv[1:])}: ok')
        elif argv[:2] == ['sgdisk', '-v']:
            out.append('No problems found. 0 free sectors (0 bytes) available in 0\nsegments, the largest of which is' if gpt_ok(root) else 'Problem: CRC')
        elif argv[:2] == ['sgdisk', '-p']:
            out.append('\n'.join(f'{k} {v[1] // B}-{(v[1] + v[2]) // B - 1}' for k, v in fake_nodes(root).items() if k.startswith('sda3')))
        else:
            out.append(f'fake shell: {part}')
    return '\n'.join(out) + '\n'


def gpt_ok(root):
    with open(root / 'lun0.img', 'rb') as f:
        head = f.read(6 * B)
    h = bytearray(head[B:B + 92])
    crc = struct.unpack_from('<I', h, 16)[0]
    h[16:20] = bytes(4)
    return zlib.crc32(h) & 0xffffffff == crc and zlib.crc32(head[2 * B:2 * B + 8192]) & 0xffffffff == struct.unpack_from('<I', head, B + 88)[0]


def region(nodes, dev, skip, count, bs):
    path, off, size = nodes[dev]
    start, length = off + skip * bs, count * bs
    if skip * bs + length > size:
        raise ValueError(f'{dev}: beyond the end')
    return path, start, length


def read(path, start, length):
    with open(path, 'rb') as f:
        f.seek(start)
        return f.read(length)


def sha_region(path, start, length):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        f.seek(start)
        left = length
        while left:
            chunk = f.read(min(8 * MiB, left))
            h.update(chunk)
            left -= len(chunk)
    return h.hexdigest()


def write_at(path, start, data):
    with open(path, 'r+b') as f:
        f.seek(start)
        f.write(data)


def write_sparse(path, start, data):
    """Avoid allocating gigabytes of all-zero sectors in scratch-only media fixtures."""
    if not path.exists():
        with path.open('wb') as stream:
            stream.truncate(start + len(data))
    with path.open('r+b', buffering=0) as stream:
        for at in range(0, len(data), 4 * MiB):
            chunk = data[at:at + 4 * MiB]
            offset = start + at
            if sys.platform == 'darwin' and not (offset % B or len(chunk) % B) and chunk.count(0) == len(chunk):
                fcntl.fcntl(stream.fileno(), 99, struct.pack('=IIqq', 0, 0, offset, len(chunk)))  # F_PUNCHHOLE
            else:
                stream.seek(offset)
                stream.write(chunk)


def http_get(port, name):
    c = http.client.HTTPConnection('127.0.0.1', int(port), timeout=60)
    c.request('GET', '/' + name)
    r = c.getresponse()
    if r.status != 200:
        raise ValueError(f'GET {name}: {r.status}')
    return r.read()


def fake_tablet(root, pp, argv):
    nodes = fake_nodes(root)
    cmd, a = argv[0], argv[1:]
    try:
        if cmd == 'map':
            def show(n):
                if n not in nodes or n == 'sda':
                    return 'none'
                return f'{n} {nodes[n][1] // 512 if n.startswith("sda") else nodes[n][1] // 512} {nodes[n][2] // 512}'
            lines = ['lun0=sda', 'lun0_block_size=4096', f'lun0_bytes={common.LUN0_BLOCKS * B}', 'mounted=0']
            for name, node in (('boot_a', 'sde13'), ('boot_b', 'sdf13'), ('vendor_boot_a', 'sde23'), ('init_boot_a', 'sde28'),
                               ('linux_rootfs', 'sda35'), ('linux_data', 'sda36'), ('esp', 'sda37')):
                lines.append(f'{name}={show(node)}')
            return '\n'.join(lines)
        if cmd == 'hash':
            bs = int(a[3]) if len(a) > 3 else B
            return 'sha256=' + sha_region(*region(nodes, a[0], int(a[1]), int(a[2]), bs))
        if cmd == 'zero-sha':
            bs = int(a[1]) if len(a) > 1 else B
            h = hashlib.sha256()
            for _ in range(int(a[0])):
                h.update(bytes(bs))
            return 'sha256=' + h.hexdigest()
        if cmd == 'peek':
            path, start, _ = region(nodes, a[0], int(a[1]), 1, B)
            return 'hex=' + read(path, start + int(a[2]), int(a[3])).hex()
        if cmd == 'send':
            path, start, length = region(nodes, a[0], int(a[1]), int(a[2]), int(a[3]))
            s = socket.create_connection(('127.0.0.1', int(a[4])))
            # FAKE_SEND_FAIL=once:SKIP|always:SKIP: the stream of the piece at block SKIP breaks halfway (a flaky USB link)
            how, _, at = os.environ.get('FAKE_SEND_FAIL', '').partition(':')
            marker = root / f'send-failed-{at}'
            if at == a[1] and (how == 'always' or (how == 'once' and not marker.exists())):
                marker.touch()
                length //= 2
            with open(path, 'rb') as f:
                f.seek(start)
                left = length
                while left:
                    chunk = f.read(min(MiB, left))
                    s.sendall(chunk)
                    left -= len(chunk)
            s.close()
            return 'sent=0'
        if cmd == 'fetch':
            data = http_get(a[2], a[0])
            got = hashlib.sha256(data).hexdigest()
            if got != a[1]:
                return f'error={a[0]} sha256 {got}, expected {a[1]}'
            (pp / a[0]).unlink(missing_ok=True)
            write_sparse(pp / a[0], 0, data)
            return f'fetched={a[0]} sha256={got} bytes={len(data)}'
        if cmd == 'copy':
            path, src, length = region(nodes, a[0], int(a[1]), int(a[3]), B)
            _, dst, _ = region(nodes, a[0], int(a[2]), int(a[3]), B)
            for off in range(0, length, 256 * B):   # forward, chunk read before written, as dd
                n = min(256 * B, length - off)
                write_at(path, dst + off, read(path, src + off, n))
            return f'copied={a[3]}'
        if cmd == 'send-list':
            runs = [tuple(int(x) for x in line.split()) for line in (pp / a[0]).read_text().splitlines() if line.strip()]
            s = socket.create_connection(('127.0.0.1', int(a[2])))
            for first, _, count in runs:
                path, start, length = region(nodes, a[1], first, count, B)
                s.sendall(read(path, start, length))
            s.close()
            return 'sent=0'
        if cmd == 'restore-list':
            runs = [tuple(int(x) for x in line.split()) for line in (pp / a[0]).read_text().splitlines() if line.strip()]
            n = 0
            for k, (_, d, count) in enumerate(runs):
                data = http_get(a[2], f'{a[3]}@{k}')
                path, start, _ = region(nodes, a[1], d, count, B)
                write_at(path, start, data)
                n += count
            return f'restored={n}'
        if cmd in ('copy-list', 'hash-list'):
            runs = [tuple(int(x) for x in line.split()) for line in (pp / a[0]).read_text().splitlines() if line.strip()]
            h, n = hashlib.sha256(), 0
            for s, d, c in runs:
                path, src, length = region(nodes, a[1], s, c, B)
                _, dst, _ = region(nodes, a[1], d, c, B)
                if cmd == 'copy-list':
                    for off in range(0, length, 256 * B):
                        k = min(256 * B, length - off)
                        write_at(path, dst + off, read(path, src + off, k))
                else:
                    h.update(read(path, src if a[2] == '1' else dst, length))
                n += c
            return f'copied={n}' if cmd == 'copy-list' else f'sha256={h.hexdigest()}'
        if cmd == 'write':
            data = (pp / a[0]).read_bytes()
            path, start, _ = region(nodes, a[1], int(a[2]), len(data) // int(a[3]) or 1, int(a[3]))
            write_sparse(path, start, data)
            return f'written={a[0]}'
        if cmd == 'restore':
            data = http_get(a[4], a[0])
            path, start, _ = region(nodes, a[1], int(a[2]), len(data) // int(a[3]), int(a[3]))
            write_sparse(path, start, data)
            return f'restored={a[0]}'
        if cmd == 'job':
            text = fake_tablet(root, pp, a[1:])
            (pp / f'{a[0]}.log').write_text(text + '\n')
            (pp / f'{a[0]}.rc').write_text('1\n' if text.startswith('error=') else '0\n')
            return f'started={a[0]}'
        if cmd == 'job-status':
            if (pp / f'{a[0]}.rc').is_file():
                return 'rc=' + (pp / f'{a[0]}.rc').read_text().strip() + '\n' + (pp / f'{a[0]}.log').read_text()
            return 'running=1'
        if cmd == 'drop-caches':
            return 'dropped=1'
        if cmd == 'rereadpt':
            return 'reread=partx'
        if cmd == 'discard-info':
            on = os.environ.get('FAKE_NO_DISCARD') != '1'
            return f'discard_max_bytes={4 << 30 if on else 0}\ndiscard_granularity=4096\ntool=busybox-blkdiscard\ndiscard={int(on)}'
        if cmd in ('discard', 'zero'):
            # tablet.sh part_guard: a LUN 0 partition with this name, start and size (512-byte units), never the disk
            names = {'sda35': 'linux_rootfs', 'sda36': 'linux_data', 'sda37': 'esp'}
            node, name, start, size = a[0], a[1], int(a[2]), int(a[3])
            if names.get(node) != name or node not in nodes or (nodes[node][1] // 512, nodes[node][2] // 512) != (start, size):
                return f'error={node} is not the partition {name} at {start}+{size}'
            path, off, length = nodes[node]
            if cmd == 'discard' and os.environ.get('FAKE_DISCARD_KEEPS') == '1':
                return f'discarded={node} bytes={length} tool=busybox-blkdiscard'   # a device that reads old data after unmap
            for at in range(0, length, 4 * MiB):
                write_at(path, off + at, bytes(min(4 * MiB, length - at)))
            return f'{"discarded" if cmd == "discard" else "zeroed"}={node} bytes={length}'
        return f'error=unknown {cmd}'
    except Exception as e:  # noqa: BLE001
        return f'error={e}'


# ---------------------------------------------------------------------------------------------------------------------------

def test_tablet_sh(tmp):
    print('== tablet.sh on a scratch file')
    disk = tmp / 'disk.bin'
    disk.write_bytes(os.urandom(64 * B))
    env = dict(os.environ, PIANO_PP_DIR=str(tmp / 'pp'), PIANO_HOST_IP='127.0.0.1')
    dev = '../' + str(disk).lstrip('/')    # /dev/../<path>

    def run(*argv):
        r = subprocess.run(['sh', str(HERE / 'tablet.sh'), *map(str, argv)], capture_output=True, text=True, env=env, cwd=tmp)
        return dict(line.split('=', 1) for line in r.stdout.splitlines() if '=' in line)

    data = disk.read_bytes()
    check(run('hash', dev, 2, 3)['sha256'] == hashlib.sha256(data[2 * B:5 * B]).hexdigest(), 'hash DEV SKIP COUNT')
    check(run('hash', dev, 1, 2, 8192)['sha256'] == hashlib.sha256(data[8192:3 * 8192]).hexdigest(), 'hash with BS')
    check(run('peek', dev, 1, 16, 8)['hex'] == data[B + 16:B + 24].hex(), 'peek')
    check(run('zero-sha', 2)['sha256'] == hashlib.sha256(bytes(2 * B)).hexdigest(), 'zero-sha')
    expect = bytearray(data)
    expect[10 * B:30 * B] = data[40 * B:60 * B]
    run('copy', dev, 40, 10, 20)
    # BSD dd truncates of= without conv=notrunc on a regular file; the tablet writes block devices, which do not truncate
    got = disk.read_bytes()
    check(got[:30 * B] == bytes(expect[:30 * B]), 'copy (forward, within the device)')
    disk.write_bytes(data)
    (tmp / 'pp').mkdir(exist_ok=True)
    (tmp / 'pp' / 'w.bin').write_bytes(b'\xab' * (2 * B))
    run('write', 'w.bin', dev, 5, B)
    check(disk.read_bytes()[5 * B:7 * B] == b'\xab' * (2 * B), 'write FILE DEV SEEK BS')

    # The review of 2026-11-14 §6 (a runs file whose last line has no newline must still be served whole) and §2 (restore and
    # restore-list must fail when wget fails; send and send-list must fail when nc or the read fails — the tablet's shell has no
    # pipefail, so the statuses are collected in files). A local HTTP server stands in for the host's, a wget shim for the
    # tablet's busybox wget (FAKE_WGET_FAIL=1 makes it fail once), and a Python listener for the host's nc receiver.
    import threading

    import http.server

    def run_rc(*argv):
        r = subprocess.run(['sh', str(HERE / 'tablet.sh'), *map(str, argv)], capture_output=True, text=True, env=env, cwd=tmp)
        return r.returncode, dict(line.split('=', 1) for line in r.stdout.splitlines() if '=' in line)

    pp = tmp / 'pp'
    pp.joinpath('runs.txt').write_text('40 10 2\n50 20 1')   # no final newline: the last run must not be dropped
    runs_data = data[40 * B:42 * B] + data[50 * B:51 * B]
    check(run('hash-list', 'runs.txt', dev, 1)['sha256'] == hashlib.sha256(runs_data).hexdigest(),
          'hash-list: the last run of a file with no final newline is hashed')
    run('copy-list', 'runs.txt', dev)
    check(disk.read_bytes()[10 * B:12 * B] == data[40 * B:42 * B] and disk.read_bytes()[20 * B:21 * B] == data[50 * B:51 * B],
          'copy-list: the last run of a file with no final newline is copied')

    pp.joinpath('pieces@0').write_bytes(b'\xaa' * (2 * B))
    pp.joinpath('pieces@1').write_bytes(b'\xbb' * B)

    class Served(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            f = pp / self.path.lstrip('/')
            if f.is_file():
                self.send_response(200)
                self.send_header('Content-Length', str(f.stat().st_size))
                self.end_headers()
                self.wfile.write(f.read_bytes())
            else:
                self.send_error(404)

        def log_message(self, *args):
            pass

    httpd = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Served)
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    hport = httpd.server_address[1]
    shim = tmp / 'bin'
    shim.mkdir()
    shim.joinpath('wget').write_text(
        '#!/bin/sh\n'
        '# test shim of the tablet busybox wget: wget -q -O TARGET URL; FAKE_WGET_FAIL=1 fails the first fetch (rc 8)\n'
        'out=; url=; prev=\n'
        'for a in "$@"; do\n'
        '  [ "$prev" = "-O" ] && out=$a\n'
        '  case "$a" in http://*) url=$a ;; esac\n'
        '  prev=$a\n'
        'done\n'
        '[ -n "$url" ] || exit 2\n'
        'if [ -n "$FAKE_WGET_FAIL" ] && [ ! -f wget.failed ]; then : > wget.failed; exit 8; fi\n'
        'exec python3 - "$out" "$url" <<"PY"\n'
        'import sys, urllib.request\n'
        'out, url = sys.argv[1], sys.argv[2]\n'
        'data = urllib.request.urlopen(url, timeout=30).read()\n'
        'sys.stdout.buffer.write(data) if out == "-" else open(out, "wb").write(data)\n'
        'PY\n')
    shim.joinpath('wget').chmod(0o755)
    env['PIANO_PATH'] = f'{shim}{os.pathsep}/usr/sbin:/usr/bin:/sbin:/bin'   # tablet.sh exports its own PATH otherwise

    def sink():
        srv = socket.socket()
        srv.bind(('127.0.0.1', 0))
        srv.listen(1)
        box, done = {}, threading.Event()

        def take():
            c, _ = srv.accept()
            buf = b''
            while True:
                chunk = c.recv(65536)
                if not chunk:
                    break
                buf += chunk
            c.close()
            srv.close()
            box['data'] = buf
            done.set()

        threading.Thread(target=take).start()
        return srv.getsockname()[1], box, done

    disk.write_bytes(data)   # back to the original for the restore checks
    rc, v = run_rc('restore-list', 'runs.txt', dev, hport, 'pieces')
    ok = (rc == 0 and v.get('restored') == '3' and disk.read_bytes()[10 * B:12 * B] == b'\xaa' * (2 * B)
          and disk.read_bytes()[20 * B:21 * B] == b'\xbb' * B)
    check(ok, f'restore-list: every run of a file with no final newline restored (rc {rc}, {v.get("restored")})')
    rc, v = run_rc('restore', 'pieces@0', dev, 7, B, hport)
    check(rc == 0 and v.get('restored') == 'pieces@0' and disk.read_bytes()[7 * B:9 * B] == b'\xaa' * (2 * B),
          f'restore streams a served file onto the device (rc {rc})')

    env['FAKE_WGET_FAIL'] = '1'
    (tmp / 'wget.failed').unlink(missing_ok=True)   # the shim marks its one failure in its cwd (= tmp)
    rc, v = run_rc('restore-list', 'runs.txt', dev, hport, 'pieces')
    check(rc != 0 and 'wget' in v.get('error', ''), f'restore-list fails when wget fails (rc {rc}: {v.get("error")})')
    (tmp / 'wget.failed').unlink(missing_ok=True)
    rc, v = run_rc('restore', 'pieces@0', dev, 9, B, hport)
    check(rc != 0 and 'wget' in v.get('error', ''), f'restore fails when wget fails (rc {rc}: {v.get("error")})')
    del env['FAKE_WGET_FAIL']

    nport, box, done = sink()
    rc, v = run_rc('send-list', 'runs.txt', dev, nport)
    done.wait(10)
    check(rc == 0 and v.get('sent') == '0' and box.get('data') == runs_data,
          f'send-list streams every run of a file with no final newline (rc {rc}, {len(box.get("data", b""))} bytes)')
    nport, box, done = sink()
    rc, v = run_rc('send', dev, 40, 2, B, nport)
    done.wait(10)
    check(rc == 0 and v.get('sent') == '0' and box.get('data') == data[40 * B:42 * B], f'send streams its blocks (rc {rc})')
    s = socket.socket()
    s.bind(('127.0.0.1', 0))
    dead = s.getsockname()[1]
    s.close()
    rc, v = run_rc('send-list', 'runs.txt', dev, dead)
    check(rc != 0 and 'nc' in v.get('error', ''), f'send-list fails when nc fails (rc {rc}: {v.get("error")})')
    httpd.shutdown()
    # map, on a fake sysfs (a copy of tablet.sh with /sys pointing there): LUN 0 by UFS target 0, partitions by PARTNAME, LUN 0's
    # own entries (linux_*, esp) only on LUN 0 even if another LUN has a partition of the same name
    fs = tmp / 'fs'
    ufs = fs / 'sys/devices/platform/soc@0/1d84000.ufshc/host0'
    for disk, lun in (('sda', 0), ('sde', 4), ('sdf', 5)):
        target = ufs / f'target0:0:0/0:0:0:{lun}'
        target.mkdir(parents=True)
        (fs / f'sys/block/{disk}/queue').mkdir(parents=True)
        (fs / f'sys/block/{disk}/queue/logical_block_size').write_text('4096\n')
        os.symlink(target, fs / f'sys/block/{disk}/device')
    (fs / 'sys/class/block').mkdir(parents=True)
    for node, name, start, size in (('sda35', 'linux_rootfs', 448487424, 123731968), ('sda36', 'linux_data', 574316544, 422100952),
                                    ('sda37', 'esp', 572219392, 2097152), ('sde13', 'boot_a', 618800, 196608),
                                    ('sde23', 'vendor_boot_a', 970800, 196608), ('sde28', 'init_boot_a', 1438256, 16384),
                                    ('sdf13', 'boot_b', 618800, 196608), ('sde40', 'esp', 4000000, 8)):
        d = fs / 'sys/class/block' / node
        d.mkdir()
        (d / 'partition').write_text(node.lstrip('sdabcdef') + '\n')
        (d / 'uevent').write_text(f'MAJOR=8\nPARTN=1\nDEVNAME={node}\nDEVTYPE=partition\nPARTNAME={name}\n')
        (d / 'start').write_text(f'{start}\n')
        (d / 'size').write_text(f'{size}\n')
    script = tmp / 'tablet-fakesys.sh'
    script.write_text((HERE / 'tablet.sh').read_text().replace('/sys/', f'{fs}/sys/'))
    r = subprocess.run(['sh', str(script), 'map'], capture_output=True, text=True, env=env, cwd=tmp)
    got = dict(line.split('=', 1) for line in r.stdout.splitlines() if '=' in line)
    check(got.get('lun0') == 'sda' and got.get('lun0_block_size') == '4096', f'map: LUN 0 = sda, 4096-byte blocks ({got.get("lun0")})')
    check(got.get('esp') == 'sda37 572219392 2097152', f'map: esp is LUN 0\'s partition 37, not sde40 ({got.get("esp")})')
    check(got.get('boot_a') == 'sde13 618800 196608' and got.get('boot_b') == 'sdf13 618800 196608', 'map: boot_a, boot_b by name')
    check(got.get('linux_rootfs') == 'sda35 448487424 123731968', 'map: linux_rootfs')


def make_test_esp(image, *, fmt=plistlib.FMT_XML, window=0x200000000, extra_kernel=None, default='macos-diag'):
    def node(properties, children=()):
        header = struct.pack('<II', len(properties), len(children))
        return header + b''.join(struct.pack('<32sI', key, len(value)) + value + bytes(-len(value) % 4)
                                 for key, value in properties) + b''.join(children)

    chosen = node([(b'name', b'chosen\0'), (b'darwinboot-memory-size', struct.pack('<Q', window))])
    adt = node([(b'name', b'device-tree\0')], [chosen])
    menu = (f'[boot]\ndefault = "{default}"\n[[entry]]\nid = "{default}"\ntype = "xnu"\n'
            'path = "Payloads/kernel.macho"\nargs = "piano-reset-after=240"\n')
    with tempfile.TemporaryDirectory() as temp:
        efi = Path(temp) / 'EFI'
        payload = efi / 'UniXNU/Payloads'
        payload.mkdir(parents=True)
        (payload.parent / 'unixnu.toml').write_text(menu)
        (payload / 'kernel.macho').write_bytes(kc_bytes(prelink_plist(fmt=fmt)))
        (payload / 'kernel.macho.adt').write_bytes(adt)
        if extra_kernel is not None:
            (payload / 'previous').mkdir()
            (payload / 'previous/kernel.macho').write_bytes(extra_kernel)
        for path in (efi, *efi.rglob('*')):
            os.utime(path, (1262304000, 1262304000))
        env = dict(os.environ, MTOOLS_SKIP_CHECK='1', TZ='UTC', SOURCE_DATE_EPOCH='1262304000')
        subprocess.run(['mformat', '-C', '-F', '-S', '5', '-M', '4096', '-T', str(common.ESP_BLOCKS), '-h', '1', '-s', '1', '-c', '1',
                        '-H', str(common.ESP_FIRST), '-v', 'PIANOESP', '-N', '50494e4f', '-i', str(image), '::'], env=env, check=True)
        subprocess.run(['mcopy', '-i', str(image), '-s', '-Q', '-m', str(efi), '::/'], env=env, check=True)


def make_gpt(parts):
    """Build both GPT copies with the reference LUN 0 geometry and valid CRCs."""
    entries = bytearray(64 * 128)
    for index, name, first, last in parts:
        offset = index * 128
        struct.pack_into('<16s16sQQQ', entries, offset, os.urandom(16), os.urandom(16), first, last, 0)
        name = name.encode('utf-16le')
        entries[offset + 56:offset + 56 + len(name)] = name
    crc = zlib.crc32(entries)
    disk = os.urandom(16)

    def header(current, backup, at):
        h = bytearray(92)
        struct.pack_into('<8sIIIIQQQQ16sQIII', h, 0, b'EFI PART', 0x00010000, 92, 0, 0, current, backup, 6, common.DATA_LAST,
                         disk, at, 64, 128, crc)
        struct.pack_into('<I', h, 16, zlib.crc32(h))
        return bytes(h).ljust(B, b'\0')

    mbr = bytearray(B)
    mbr[510:512] = b'\x55\xaa'
    last = common.LUN0_BLOCKS - 1
    head = bytes(mbr) + header(1, last, 2) + entries + bytes(2 * B)
    tail = bytes(entries) + bytes(2 * B) + header(last, 1, last - 4)
    return head, tail


def make_install_fixtures(fixtures):
    ref = fixtures / 'ref'
    ref.mkdir(parents=True)
    head, tail = make_gpt([(common.ROOTFS_INDEX, 'linux_rootfs', common.ROOTFS_FIRST, common.ROOTFS_LAST),
                           (common.DATA_INDEX, 'linux_data', common.DATA_FIRST, common.DATA_LAST)])
    (fixtures / 'new-primary.bin').write_bytes(head)
    (fixtures / 'new-backup.bin').write_bytes(tail)
    pins = {'GPT_PRIMARY_SHA256': hashlib.sha256(head).hexdigest(), 'GPT_BACKUP_SHA256': hashlib.sha256(tail).hexdigest()}
    spec = importlib.util.spec_from_file_location('build_gpt', HERE / 'build-gpt.py')
    gpt = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(gpt)
    with patch.multiple(common, **pins):
        primary, backup, _, _, guid, *_ = gpt.build_tables(head, tail)
    (fixtures / 'gpt-head.bin').write_bytes(primary)
    (fixtures / 'gpt-tail.bin').write_bytes(backup)
    common.write_json(fixtures / 'gpt.json', {'gpt-head.bin': {'sha256': hashlib.sha256(primary).hexdigest()},
                                             'gpt-tail.bin': {'sha256': hashlib.sha256(backup).hexdigest()},
                                             'esp_guid': str(guid)})
    for name, number in (('boot_a', 13), ('vendor_boot_a', 23), ('init_boot_a', 28)):
        image = ref / f'{number}-{name}.img'
        with image.open('wb') as stream:
            stream.write(f'ANDROID! synthetic {name}'.encode())
            stream.truncate(LUN4[name][2])
        pins[f'{name.upper()}_SHA256'] = common.sha(image)
    return pins


def build_fake(tmp, fixtures=None, *, backup=None):
    fixtures = fixtures if fixtures is not None else Path(os.environ.get('PIANO_TEST_PERSIST_OUT', str(common.DEVICE / 'out/persistent')))
    backup = backup if backup is not None else common.BACKUP
    root = tmp / 'tablet'
    root.mkdir()
    lun0 = root / 'lun0.img'
    with open(lun0, 'wb') as f:
        f.truncate(common.LUN0_BLOCKS * B)
    write_at(lun0, 0, (backup / 'new-primary.bin').read_bytes())
    write_at(lun0, (common.LUN0_BLOCKS - 5) * B, (backup / 'new-backup.bin').read_bytes())
    manifest = bytearray(B)
    manifest[:8] = b'SHNGROOT'
    struct.pack_into('<IIQ', manifest, 8, 1, 2, 31 * 10 ** 9 // B * B)
    write_at(lun0, common.ROOTFS_FIRST * B, bytes(manifest))
    window = common.store_blocks(PAGES)
    identity = hashlib.sha256(b'test seed').digest()
    header = bytearray(B)
    header[:8] = b'SHNGDATA'
    struct.pack_into('<IIQ', header, 8, 1, 64, PAGES)
    header[24:56] = identity
    struct.pack_into('<I', header, 56, 7)
    struct.pack_into('<I', header, 60, zlib.crc32(bytes(header[:60])) & 0xffffffff)
    old = common.store_first(common.ROOTFS_LAST, window)
    write_at(lun0, old * B, bytes(header) + os.urandom((window - 1) * B))
    write_at(lun0, common.ESP_FIRST * B, os.urandom(3 * MiB))          # leftovers in the tail
    lun4 = root / 'lun4.img'
    with open(lun4, 'wb') as f:
        f.truncate(1 << 30)
    ref = fixtures / 'ref'   # slot A's current images (build-boot.py --verify / the zstd backups)
    for name, (_, off, size) in LUN4.items():
        source = {'boot_a': '13-boot_a', 'vendor_boot_a': '23-vendor_boot_a', 'init_boot_a': '28-init_boot_a'}.get(name)
        data = (ref / f'{source}.img').read_bytes() if source else os.urandom(size)
        assert len(data) == size
        write_at(lun4, off, data)
    out = tmp / 'out'
    out.mkdir()
    for name in ('gpt.json', 'gpt-head.bin', 'gpt-tail.bin'):
        shutil.copyfile(fixtures / name, out / name)
    esp = out / 'esp-test.img'
    make_test_esp(esp)
    rec = {'image': esp.name, 'sha256': common.sha(esp), 'default': 'macos-diag', 'profile': 'test',
           'cmdlines': {'macos-diag': 'piano-reset-after=240'}, 'seed': {'identity_sha256': identity.hex(), 'pages': PAGES},
           'store': {'window_blocks': window}}
    common.write_json(out / 'esp-test.json', rec)
    boot = out / 'boot-test-signed.img'
    boot.write_bytes(b'ANDROID!' + os.urandom(common.BOOT_PARTITION_BYTES - 8))
    common.write_json(out / 'boot.json', {'signed': {boot.name: {'sha256': common.sha(boot)}}})
    return root, out, window, old


def snapshot(root, window, old):
    lun0, lun4 = root / 'lun0.img', root / 'lun4.img'
    new = common.store_first(common.ROOTFS_NEW_LAST, window)
    return {'gpt-head': sha_region(lun0, 0, 6 * B), 'gpt-tail': sha_region(lun0, (common.LUN0_BLOCKS - 5) * B, 5 * B),
            'store-region': sha_region(lun0, new * B, (old + window - new) * B),
            'esp-region': sha_region(lun0, common.ESP_FIRST * B, common.ESP_BLOCKS * B),
            'boot_a': sha_region(lun4, LUN4['boot_a'][1], LUN4['boot_a'][2]),
            'boot_b': sha_region(lun4, LUN4['boot_b'][1], LUN4['boot_b'][2]),
            'manifest': sha_region(lun0, common.ROOTFS_FIRST * B, B)}


def fake_session(tmp, root, out, pins):
    nas, home = tmp / 'nas', tmp / 'home'
    nas.mkdir()
    stock = home / 'Downloads/XiaomiPad8Pro-Ubuntu/CRITICAL-BACKUP/android-set'
    stock.mkdir(parents=True)
    pins = dict(pins)
    for name, pin in (('boot', 'ANDROID_BOOT_A_SHA256'), ('vendor_boot', 'ANDROID_VENDOR_BOOT_SHA256'),
                      ('init_boot', 'ANDROID_INIT_BOOT_SHA256')):
        image = stock / f'{name}.img'
        image.write_text(f'synthetic stock {name}')
        pins[pin] = common.sha(image)
    env = dict(os.environ, FAKE_ROOT=str(root), PIANO_PERSIST_OUT=str(out), PIANO_MAINT_HOST='127.0.0.1',
               PIANO_BACKUP_DIR=str(nas), PIANO_SERIAL='test', PIANO_MAINT_SHELL=str(tmp / 'fake-shell.py'),
               PIANO_LOCALNET_PREFLIGHT='off', PIANO_JOB_POLL='0.2', HOME=str(home),
               PIANO_TEST_NO_REAL_DEVICE='1',   # the guard: a fake tablet's session must never run a real fastboot
               PYTHONDONTWRITEBYTECODE='1')
    (tmp / 'fake-shell.py').write_text(f'import sys; sys.path.insert(0, {str(HERE)!r}); import importlib.util\n'
                                       f'spec = importlib.util.spec_from_file_location("t", {str(Path(__file__).resolve())!r})\n'
                                       'm = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)\n'
                                       'sys.stdout.write(m.fake_shell(sys.argv[1]))\n')
    maint = HERE / 'maint-session.py'
    wrapper = tmp / 'maint-wrap.py'
    wrapper.write_text(f'import runpy, sys\nsys.path.insert(0, {str(HERE)!r})\nimport common\n'
                       f'for name, digest in {pins!r}.items():\n    setattr(common, name, digest)\n'
                       f'sys.argv[0] = {str(maint)!r}\nrunpy.run_path({str(maint)!r}, run_name="__main__")\n')
    return env, [sys.executable, str(wrapper), '--session', str(tmp / 'session')]


def test_session(tmp, fixtures, pins):
    print('== maint-session.py against a fake tablet')
    root, out, window, old = build_fake(tmp, fixtures, backup=fixtures)
    env, base = fake_session(tmp, root, out, pins)
    base += ['--esp', 'esp-test.img',
            '--esp-final', 'esp-test.img', '--boot-image', 'boot-test-signed.img', '--http-port', '18000', '--nc-port', '19000']

    def run(*steps, expect=0):
        r = subprocess.run(base + list(steps), capture_output=True, text=True, env=env, timeout=3600)
        log = r.stdout + r.stderr
        (tmp / 'session-out.txt').open('a').write(log)
        if r.returncode != expect:
            print(log[-3000:])
        check(r.returncode == expect, f'maint-session.py {" ".join(steps)} -> {r.returncode}')
        return log

    before = snapshot(root, window, old)
    run('map', 'backup')
    state = json.loads((tmp / 'session/state.json').read_text())
    check(state.get('store_plan') == 'move', 'auto: the store is bound to the ESP seed, so it moves')
    names = sorted(state.get('backups', {}))
    check(names == sorted(['lun0-gpt-primary', 'lun0-gpt-backup', 'boot_a', 'boot_b', 'vendor_boot_a', 'init_boot_a',
                           'linux_rootfs-tail-esp', 'linux_rootfs-store']), f'backups {names}')
    bdir = tmp / 'nas' / state['backup_name']
    check(all(common.sha(bdir / e['file']) == e['sha256'] for e in state['backups'].values()), 'every NAS copy hashes to its record')
    check(state['backups']['lun0-gpt-primary']['sha256'] == pins['GPT_PRIMARY_SHA256'], 'GPT backup matches the original fixture GPT')
    run('gpt', 'store', 'esp', 'check')
    lun0 = root / 'lun0.img'
    gpt = json.loads((out / 'gpt.json').read_text())
    check(sha_region(lun0, 0, 6 * B) == gpt['gpt-head.bin']['sha256'], 'GPT head on the fake disk = gpt-head.bin')
    check(sha_region(lun0, (common.LUN0_BLOCKS - 5) * B, 5 * B) == gpt['gpt-tail.bin']['sha256'], 'GPT tail = gpt-tail.bin')
    new = common.store_first(common.ROOTFS_NEW_LAST, window)
    check(read(lun0, new * B, 8) == b'SHNGDATA', f'store header at the new place {new}')
    check(sha_region(lun0, common.ESP_FIRST * B, common.ESP_BLOCKS * B) == common.sha(out / 'esp-test.img'), 'ESP region = the image')
    run('boot-a', 'check')
    check(sha_region(root / 'lun4.img', LUN4['boot_a'][1], LUN4['boot_a'][2]) == common.sha(out / 'boot-test-signed.img'), 'boot_a = the image')
    # An ESP update once installed: the store at the new place is the one its first boot opens.
    rec = json.loads((out / 'esp-test.json').read_text())
    os.link(out / 'esp-test.img', out / 'esp-other.img')
    common.write_json(out / 'esp-other.json', {**rec, 'image': 'esp-other.img', 'seed': {**rec['seed'], 'identity_sha256': 'ab' * 32}})
    log = run('map', 'esp-final', '--esp', 'esp-other.img', '--esp-final', 'esp-other.img', expect=3)
    check('is NOT the one this ESP resumes' in log and 'is not the seed of the store' in log,
          'installed: esp-final refuses an ESP of another seed (its boots would run Data volatile)')
    common.write_json(out / 'esp-other.json', {**rec, 'image': 'esp-other.img', 'seed': {**rec['seed'], 'identity_sha256': 'ab' * 32},
                                                'data_store': {'replace': 'cd' * 4}})
    run('map', 'esp-final', '--esp', 'esp-other.img', '--esp-final', 'esp-other.img')
    check(True, '... and writes it when its record says --replace-data (the owner\'s decision)')
    log = run('map', 'esp-final')
    check('IS the one this ESP resumes' in log and
          sha_region(lun0, common.ESP_FIRST * B, common.ESP_BLOCKS * B) == common.sha(out / 'esp-test.img'),
          'installed: esp-final writes an ESP of the store\'s seed')
    run('backup')   # again, after the writes: must keep the originals as the rollback sources
    state2 = json.loads((tmp / 'session/state.json').read_text())
    check(state2['backups'] == state['backups'], 'a second backup run keeps the original backups')
    # store-backup: the installed store as it is now (the owner's Data before a new ESP's first boot), and its rollback
    window_now = sha_region(lun0, new * B, window * B)
    run('map', 'store-backup')
    entry = json.loads((tmp / 'session/state.json').read_text())['backups'].get('linux_rootfs-store-now') or {}
    check(entry.get('sha256') == window_now and entry.get('skip') == new and entry.get('count') == window and
          common.sha(bdir / entry['file']) == window_now,
          'store-backup: the store window at its installed place, verified on the NAS')
    write_at(lun0, (new + 5) * B, b'macOS wrote Data since')
    log = run('map', 'store-backup', expect=3)
    check('changed since its verified backup' in log, 'store-backup again in the same set after the store changed: stops (--new-backup)')
    run('rollback', 'store-backup')
    check(sha_region(lun0, new * B, window * B) == window_now, 'rollback store-backup: the store as it was backed up')
    run('rollback', 'esp', 'store', 'gpt', 'boot-a')
    after = snapshot(root, window, old)
    for key in before:
        check(after[key] == before[key], f'after the rollbacks: {key} is as before')
    # a region that changes without this install writing it stops the session
    write_at(root / 'lun4.img', LUN4['boot_b'][1], b'changed')
    log = run('map', 'backup', expect=3)
    check('changed since its verified backup' in log, 'an unexplained change of boot_b stops the backup step')


def test_pair_rule(tmp, fixtures, pins):
    """The boot_a/ESP pair (docs/persistent-boot.md section 12): an ESP asking for a 13 GiB RAM window only after boot_a has an FD
    whose DarwinBoot takes it, and the rollbacks in the reverse order."""
    print('== maint-session.py: the boot_a FD and the ESP\'s RAM window (a fake tablet)')
    root, out, window, old = build_fake(tmp, fixtures, backup=fixtures)
    env, base = fake_session(tmp, root, out, pins)
    base += ['--http-port', '18010', '--nc-port', '19010']

    def run(*steps, expect=0):
        r = subprocess.run(base + list(steps), capture_output=True, text=True, env=env, timeout=3600)
        log = r.stdout + r.stderr
        (tmp / 'session-out.txt').open('a').write(log)
        if r.returncode != expect:
            print(log[-3000:])
        check(r.returncode == expect, f'maint-session.py {" ".join(steps)} -> {r.returncode}')
        return log

    old_boot = ['--boot-image', 'boot-test-signed.img']
    new_boot = ['--boot-image', 'boot-test5-signed.img']
    small = ['--esp', 'esp-test.img', '--esp-final', 'esp-test.img']
    big = ['--esp', 'esp-13g.img', '--esp-final', 'esp-13g.img']
    # the installed state: boot_a = an image of an FD without darwinboot/0001 (boot.json: no fd.ram_window), an 8 GiB ESP
    run('map', 'backup', 'gpt', 'store', 'esp', 'boot-a', 'check', *old_boot, *small)
    image5 = out / 'boot-test5-signed.img'
    image5.write_bytes(b'ANDROID!' + os.urandom(common.BOOT_PARTITION_BYTES - 8))
    common.write_json(out / 'boot-v5.json', {'series': 5, 'fd': {'sha256': 'ce' * 32, 'ram_window': common.DARWIN_WINDOW_MAX},
                                             'signed': {image5.name: {'sha256': common.sha(image5)}}})
    rec = json.loads((out / 'esp-test.json').read_text())
    make_test_esp(out / 'esp-13g.img', window=0x33fe00000)
    common.write_json(out / 'esp-13g.json', {**rec, 'image': 'esp-13g.img', 'sha256': common.sha(out / 'esp-13g.img'),
                                             'ram_window': 0x33fe00000})
    installed = snapshot(root, window, old)
    log = run('--dry-run', 'map', 'backup', 'esp-final', 'boot-a', 'check', *new_boot, *big)
    check('would stop a real run' in log and 'that pair never boots' in log, 'dry run, ESP before boot_a: reported as a stop')
    log = run('--dry-run', 'map', 'backup', 'boot-a', 'esp-final', 'check', *new_boot, *big)
    check('would stop a real run' not in log, 'dry run, boot_a before the ESP: clean')
    log = run('map', 'backup', 'esp-final', 'check', *old_boot, *big, '--new-backup', expect=3)
    check('that pair never boots' in log and snapshot(root, window, old)['esp-region'] == installed['esp-region'],
          'esp-final refuses a 13 GiB ESP while boot_a\'s DarwinBoot takes 8 GiB; the ESP region is untouched')
    run('map', 'boot-a', 'esp-final', 'check', *new_boot, *big)
    lun0, lun4 = root / 'lun0.img', root / 'lun4.img'
    check(sha_region(lun4, LUN4['boot_a'][1], LUN4['boot_a'][2]) == common.sha(image5) and
          sha_region(lun0, common.ESP_FIRST * B, common.ESP_BLOCKS * B) == common.sha(out / 'esp-13g.img'),
          'boot-a then esp-final: boot_a = the series 5 image, the ESP = the 13 GiB one')
    log = run('rollback', 'boot-a', *new_boot, *big, expect=3)
    check('that pair never boots' in log and sha_region(lun4, LUN4['boot_a'][1], LUN4['boot_a'][2]) == common.sha(image5),
          'rollback boot-a refuses the 8 GiB FD while the 13 GiB ESP is on the tablet; boot_a untouched')
    log = run('map', 'boot-a', *old_boot, *small, expect=3)
    check('that pair never boots' in log, 'boot-a refuses to write the 8 GiB FD under the 13 GiB ESP')
    run('rollback', 'esp-final', 'boot-a', *new_boot, *big)
    after = snapshot(root, window, old)
    check(after['boot_a'] == installed['boot_a'] and after['esp-region'] == installed['esp-region'],
          'rollback esp-final, then boot-a: both as installed (the new backup set\'s copies)')


def test_maint_attach(tmp):
    print('== maint-attach bootstrap')
    spec = importlib.util.spec_from_file_location('maint_session', HERE / 'maint-session.py')
    maint = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(maint)
    digest = common.sha(maint.TABLET_SH)
    staged = '/run/pp/tablet.sh.new'
    upload = (f'mkdir -p /run/pp && wget -q -O {staged} http://192.0.2.1:8000/tablet.sh '
              f'&& sha256sum {staged}')

    def need(condition, what):
        if not condition:
            raise maint.Stop(what)

    s = Mock(execute=True, env={'PIANO_MAINT_HOST': '192.0.2.2'})
    s.a.http_port = 8000
    s.a.maint_fast_io = None
    s.host_ip.return_value = '192.0.2.1'
    s.need.side_effect = need
    s.shell.side_effect = ['', 'host_ip=192.0.2.1\n', f'{digest}  {staged}\n', '', 'ready']
    maint.STEPS['maint-attach']['run'](s)
    check(s.wait_shell.call_args_list == [call()] and not s.fastboot.called and not s.wait.called,
          'attach waits for the maintenance shell without fastboot')
    check(s.shell.call_args_list == [
        call('piano-maint idle 3600'), call('. /etc/piano-network; echo "host_ip=$PIANO_HOST_IP"'),
        call(upload, 300), call(f'mv -f {staged} /run/pp/tablet.sh'), call('piano-maint status'),
    ], 'attach sets the idle limit, downloads and verifies tablet.sh before publishing it')
    check(s.serve.call_args_list == [call({'tablet.sh': maint.TABLET_SH})] and s.save.call_args_list == [
        call(maintenance={'source': 'attach', 'host': '192.0.2.2', 'port': 2323,
                          'idle_seconds': 3600, 'tablet_sh_sha256': digest}),
    ], 'attach serves the local helper and records the verified session')

    s.reset_mock()
    s.shell.side_effect = ['', 'host_ip=192.0.2.1\n', f'{digest}  /some/other/file\n']
    try:
        maint.maint_attach(s)
    except maint.Stop:
        check(s.shell.call_count == 3 and not s.save.called, 'attach rejects an unverified script without publishing it')
    else:
        check(False, 'attach rejects an unverified script without publishing it')

    helper = tmp / 'maint-fast-io-test-elf'
    helper.write_bytes(b'fixture')
    helper_digest = common.sha(helper)
    s.reset_mock()
    s.a.maint_fast_io = helper
    s.shell.side_effect = ['', 'host_ip=192.0.2.1\n', f'{digest}  {staged}\n', '', '', 'ready']
    maint.STEPS['maint-attach']['run'](s)
    helper_staged = '/run/pp/maint-fast-io.new'
    empty = hashlib.sha256().hexdigest()
    check(s.fetch.call_args_list == [call('maint-fast-io.new', helper, helper_digest)] and
          s.shell.call_args_list[-2] == call(f'chmod 755 {helper_staged} && got=$({helper_staged} hash /dev/null 0 0) '
                                             f'&& test "$got" = sha256={empty} && mv -f {helper_staged} /run/pp/maint-fast-io'),
          'attach can fetch, verify, and publish the optional maint-fast-io helper')


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--fake-shell', nargs=2)
    p.add_argument('--keep', type=Path)
    a = p.parse_args()
    if a.fake_shell:
        sys.stdout.write(fake_shell(a.fake_shell[0]))
        return
    tmp = Path(tempfile.mkdtemp(prefix='piano-persist-test-')) if not a.keep else a.keep
    tmp.mkdir(parents=True, exist_ok=True)
    try:
        test_maint_attach(tmp)
        test_tablet_sh(tmp)
        fixtures = tmp / 'fixtures'
        pins = make_install_fixtures(fixtures)
        test_session(tmp, fixtures, pins)
        (tmp / 'pair').mkdir()
        test_pair_rule(tmp / 'pair', fixtures, pins)
    finally:
        if not a.keep:
            shutil.rmtree(tmp, ignore_errors=True)
    print(f'\n{"PASS" if not failures else "FAIL"}: {len(failures)} failure(s)')
    sys.exit(1 if failures else 0)


if __name__ == '__main__':
    main()
