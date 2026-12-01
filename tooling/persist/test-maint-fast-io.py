#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host-only correctness, dispatch, and throughput tests for maint-fast-io."""

import hashlib
import os
import platform
import random
import shutil
import statistics
import struct
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
OUT = HERE.parents[1] / 'out'
BUILD = HERE / 'build-maint-fast-io.sh'
TABLET = HERE / 'tablet.sh'
LINUX_IMAGE = 'python:3.12-alpine'
B = 4096
MIB = 1 << 20

# NIST CAVP byte-oriented SHA256ShortMsg.rsp supplies the 448- and 512-bit cases.
# https://csrc.nist.gov/projects/cryptographic-algorithm-validation-program/secure-hashing
VECTORS = (
    (b'', 'e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855'),
    (b'abc', 'ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad'),
    (bytes.fromhex('2d52447d1244d2ebc28650e7b05654bad35b3a68eedc7f8515306b496d75f3e73'
                   '385dd1b002625024b81a02f2fd6dffb6e6d561cb7d0bd7a'),
     'cfb88d6faf2de3a69d36195acec2e255e2af2b7d933997f348e09f6ce5758360'),
    (bytes.fromhex('5a86b737eaea8ee976a0a24da63e7ed7eefad18a101c1211e2b3650c5187c2a8a6'
                   '50547208251f6d4237e661c7bf4c77f335390394c37fa1a9f9be836ac28509'),
     '42e61e174fbb3897d6dd6cef3dd2802fe67b331953b06114a65c772859dfc1aa'),
)


def execute(*args, data=b'', env=None, timeout=30):
    return subprocess.run([str(arg) for arg in args], input=data, capture_output=True, env=env, timeout=timeout)


def sha_line(data):
    return f'sha256={hashlib.sha256(data).hexdigest()}\n'.encode()


class FastIOTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        OUT.mkdir(exist_ok=True)
        tmp = tempfile.TemporaryDirectory(prefix='test-maint-fast-io-', dir=OUT)
        cls.addClassCleanup(tmp.cleanup)
        cls.work = Path(tmp.name)
        cls.helper = cls.work / 'maint-fast-io'
        subprocess.run([BUILD, cls.helper], check=True, stdout=subprocess.DEVNULL)
        probe = execute(cls.helper, '--hardware', 'hash', '/dev/null', 0, 0)
        if probe.returncode and probe.stderr != b'error=hardware SHA-256 unavailable\n':
            raise AssertionError(probe.stderr.decode())
        cls.has_hardware = probe.returncode == 0
        cls.modes = [(), ('--scalar',)]
        if cls.has_hardware:
            cls.modes.append(('--hardware',))
        elif platform.system() == 'Darwin' and platform.machine() == 'arm64':
            raise AssertionError('Apple Silicon build must enable hardware SHA-256')

    def setUp(self):
        tmp = tempfile.TemporaryDirectory(dir=self.work)
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.disk = self.root / 'disk'
        self.runs = self.root / 'runs'

    def ok(self, result, expected):
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertEqual(result.stdout, expected)

    def rejects(self, result, message):
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(result.stdout, b'')
        self.assertIn(message.encode(), result.stderr)

    def test_sha_vectors_and_padding_boundaries(self):
        vectors = list(VECTORS)
        for size in (55, 57, 63, 65, 111, 112, 119, 120, 127, 128, 129):
            vectors.append((bytes(range(size)), None))
        for data, known in vectors:
            self.disk.write_bytes(data)
            expected = sha_line(data)
            if known:
                self.assertEqual(expected, f'sha256={known}\n'.encode())
            for mode in self.modes:
                with self.subTest(size=len(data), mode=mode):
                    self.ok(execute(self.helper, *mode, 'hash', self.disk, 0, len(data), 1), expected)

    def test_hash_unaligned_and_multiple_chunks(self):
        data = random.Random(4).randbytes(9 * MIB + 61)
        self.disk.write_bytes(data)
        for skip, count, bs in ((0, len(data), 1), (7, 2 * MIB + 5, 3), (1, 257, 8192), (3, 0, 17)):
            expected = sha_line(data[skip * bs:(skip + count) * bs])
            for mode in self.modes:
                with self.subTest(skip=skip, count=count, bs=bs, mode=mode):
                    self.ok(execute(self.helper, *mode, 'hash', self.disk, skip, count, bs), expected)

    def test_hash_large_file_offset(self):
        offset = 5 * 1024 * MIB
        data = random.Random(5).randbytes(B)
        with self.disk.open('wb') as disk:
            disk.seek(offset)
            disk.write(data)
        for mode in self.modes:
            with self.subTest(mode=mode):
                self.ok(execute(self.helper, *mode, 'hash', self.disk, offset // B, 1), sha_line(data))

    def test_hash_rejects_invalid_ranges_and_short_input(self):
        self.disk.write_bytes(bytes(B))
        for skip, count, bs, message in (
            (-1, 1, B, 'unsigned decimal'), ('1k', 1, B, 'invalid integer'),
            (0, 1, 0, 'invalid block size'), (1 << 63, 1, B, 'file offset'),
            (0, 1 << 61, B, 'file range'), (0, 1 << 61, 1, 'message length'),
            (0, 1 << 64, 1, 'integer out of range'), (0, 2, B, 'short read'),
        ):
            with self.subTest(skip=skip, count=count, bs=bs):
                self.rejects(execute(self.helper, 'hash', self.disk, skip, count, bs), message)

    def test_hash_list_both_columns(self):
        data = random.Random(6).randbytes(1200 * B)
        self.disk.write_bytes(data)
        runs = ((1050, 1100, 7), (2, 10, 1027), (15, 18, 0), (1040, 5, 3))
        self.runs.write_text('\t1050 1100 7 \r\n2 10 1027\n15 18 0\n1040 5 3')
        for column in (1, 2):
            selected = b''.join(data[run[column - 1] * B:(run[column - 1] + run[2]) * B] for run in runs)
            for mode in self.modes:
                with self.subTest(column=column, mode=mode):
                    self.ok(execute(self.helper, *mode, 'hash-list', self.runs, self.disk, column),
                            sha_line(selected))
        self.runs.write_bytes(b'')
        self.ok(execute(self.helper, 'hash-list', self.runs, self.disk, 1), sha_line(b''))

    def test_hash_list_rejects_bad_input(self):
        self.disk.write_bytes(bytes(B))
        for line, column, message in (
            (b'0 0 1\n', 3, 'column must be 1 or 2'), (b'0 0 2\n', 1, 'short read'),
            (b'0 0 1 extra\n', 1, 'expected exactly'), (b'0 0\n', 1, 'unsigned decimal'),
            (b'0 0 1\x00extra\n', 1, 'NUL in runs file'),
        ):
            with self.subTest(line=line, column=column):
                self.runs.write_bytes(line)
                self.rejects(execute(self.helper, 'hash-list', self.runs, self.disk, column), message)

    def test_write_list_round_trip(self):
        original = b'x' * (1102 * B)
        self.disk.write_bytes(original)
        self.runs.write_text('9000 1098 2\n11000 2 1031')
        data = random.Random(7).randbytes(1033 * B)
        self.ok(execute(self.helper, 'write-list', self.runs, self.disk, 2, 1100, data=data),
                f'applied_runs=2 applied_blocks=1033 bytes={len(data)}\n'.encode())
        expected = bytearray(original)
        expected[1098 * B:1100 * B] = data[:2 * B]
        expected[2 * B:1033 * B] = data[2 * B:]
        self.assertEqual(self.disk.read_bytes(), expected)
        self.ok(execute(self.helper, 'hash-list', self.runs, self.disk, 2), sha_line(data))

    def test_write_list_validates_all_runs_before_writing(self):
        original = b'x' * (8 * B)
        self.disk.write_bytes(original)
        for bad, message in (
            (b'99 1 1', 'outside allowed'), (b'99 7 1', 'outside allowed'),
            (b'99 6 2', 'outside allowed'), (b'99 3 0', 'empty'),
            (b'99 6 18446744073709551615', 'outside allowed'), (b'99 3 1 extra', 'expected exactly'),
        ):
            with self.subTest(run=bad):
                self.runs.write_bytes(b'99 2 1\n' + bad)
                self.rejects(execute(self.helper, 'write-list', self.runs, self.disk, 2, 7,
                                     data=bytes(2 * B)), message)
                self.assertEqual(self.disk.read_bytes(), original)
        self.rejects(execute(self.helper, 'write-list', self.runs, self.disk, 7, 7), 'invalid destination')

    def test_write_list_rejects_short_and_trailing_input(self):
        self.disk.write_bytes(b'x' * (3 * B))
        self.runs.write_text('99 1 1\n')
        for size, message in ((0, 'short read'), (B - 1, 'short read'), (B + 1, 'trailing bytes')):
            with self.subTest(size=size):
                self.rejects(execute(self.helper, 'write-list', self.runs, self.disk, 1, 2, data=bytes(size)),
                             message)
                self.assertEqual(self.disk.read_bytes(), b'x' * (3 * B))
        self.runs.write_bytes(b'')
        self.ok(execute(self.helper, 'write-list', self.runs, self.disk, 1, 2),
                b'applied_runs=0 applied_blocks=0 bytes=0\n')
        self.rejects(execute(self.helper, 'write-list', self.runs, self.disk, 1, 2, data=b'x'), 'trailing bytes')

    def test_tablet_helper_and_fallback(self):
        data = random.Random(8).randbytes(8 * B)
        self.disk.write_bytes(data)
        pp = self.root / 'run pp'
        pp.mkdir()
        (pp / 'runs').write_text('3 6 2\n1 0 1')
        shim = self.root / 'shim'
        shim.mkdir()
        for tool in ('dd', 'sha256sum'):
            (shim / tool).write_text('#!/bin/sh\nexit 99\n')
            (shim / tool).chmod(0o755)
        helper = pp / 'maint-fast-io'
        dev = '../' + str(self.disk).lstrip('/')
        for present in (False, True):
            env = dict(os.environ, PIANO_PP_DIR=str(pp), PIANO_PATH='/usr/sbin:/usr/bin:/sbin:/bin')
            if present:
                helper.symlink_to(self.helper)
                env['PIANO_PATH'] = f"{shim}{os.pathsep}{env['PIANO_PATH']}"
            with self.subTest(helper_present=present):
                self.ok(execute('sh', TABLET, 'hash', dev, 1, 2, 8192, env=env), sha_line(data[2*B:6*B]))
                self.ok(execute('sh', TABLET, 'hash-list', 'runs', dev, 1, env=env),
                        sha_line(data[3*B:5*B] + data[B:2*B]))
                self.ok(execute('sh', TABLET, 'hash-list', 'runs', dev, 2, env=env),
                        sha_line(data[6*B:8*B] + data[:B]))
        self.rejects(execute('sh', TABLET, 'hash', dev, 7, 2, env=env), 'short read')

    def test_benchmark_64_mib(self):
        data = random.Random(9).randbytes(64 * MIB)
        self.disk.write_bytes(data)
        expected = sha_line(data)
        modes = ['--hardware', '--scalar'] if self.has_hardware else ['--scalar']
        rates = {}
        for mode in modes:
            times = []
            for _ in range(3):
                start = time.perf_counter()
                result = execute(self.helper, mode, 'hash', self.disk, 0, len(data) // B)
                times.append(time.perf_counter() - start)
                self.ok(result, expected)
            rates[mode] = len(data) / 1_000_000 / statistics.median(times)
        hardware = f"{rates['--hardware']:,.1f} MB/s" if self.has_hardware else 'unavailable'
        print(f"64 MiB cached read + SHA-256 ({platform.machine()}): "
              f"hardware {hardware}, scalar {rates['--scalar']:,.1f} MB/s", flush=True)

    def test_linux_static_elf_and_busybox(self):
        if not shutil.which('docker'):
            self.skipTest('Docker CLI unavailable')
        try:
            docker = execute('docker', 'info', '--format', '{{.ServerVersion}}', timeout=10)
        except subprocess.TimeoutExpired:
            self.skipTest('Docker daemon did not respond')
        if docker.returncode:
            self.skipTest('Docker daemon unavailable')
        binary = self.root / 'maint-fast-io'
        subprocess.run([BUILD, '--linux-static', binary], check=True, timeout=300, stdout=subprocess.DEVNULL)
        elf = binary.read_bytes()
        self.assertEqual(elf[:6], b'\x7fELF\x02\x01')  # 64-bit, little-endian
        self.assertEqual(struct.unpack_from('<H', elf, 18)[0], 183)  # EM_AARCH64
        phoff, = struct.unpack_from('<Q', elf, 32)
        phentsize, phnum = struct.unpack_from('<HH', elf, 54)
        headers = [struct.unpack_from('<IIQQQQQQ', elf, phoff + n * phentsize) for n in range(phnum)]
        types = {header[0] for header in headers}
        self.assertIn(1, types)  # PT_LOAD
        self.assertNotIn(3, types)  # PT_INTERP
        for kind, _, offset, _, _, size, _, _ in headers:
            if kind == 2:  # PT_DYNAMIC can contain relocations for static PIE.
                tags = {tag for tag, _ in struct.iter_unpack('<qQ', elf[offset:offset + size])}
                self.assertNotIn(1, tags)  # DT_NEEDED

        self.disk.write_bytes(random.Random(10).randbytes(5 * MIB))
        shutil.copyfile(TABLET, self.root / 'tablet.sh')
        result = execute(
            'docker', 'run', '--rm', '--network', 'none', '--platform', 'linux/arm64',
            '--mount', f'type=bind,source={self.root},target=/work,readonly', '-w', '/work',
            LINUX_IMAGE, 'python3', '-c', r"""
import hashlib
import os
import shutil
import subprocess
from pathlib import Path

data = Path('disk').read_bytes()
def check(expected, *command, env=None):
    result = subprocess.check_output(command, env=env)
    assert result == f'sha256={hashlib.sha256(expected).hexdigest()}\n'.encode(), command

modes = [(), ('--scalar',)]
if any('sha2' in line.partition(':')[2].split()
       for line in Path('/proc/cpuinfo').read_text().splitlines() if line.startswith('Features')):
    modes.append(('--hardware',))
for mode in modes:
    check(data, './maint-fast-io', *mode, 'hash', 'disk', '0', str(len(data)), '1')

pp = Path('/tmp/pp')
pp.mkdir()
(pp / 'runs').write_text('2 7 3\n1 0 1')
env = dict(os.environ, PIANO_PP_DIR=str(pp))
for use_helper in (False, True):
    if use_helper:
        shutil.copy2('maint-fast-io', pp / 'maint-fast-io')
    check(data[4096:8192], 'sh', 'tablet.sh', 'hash', '../work/disk', '1', '1', env=env)
    check(data[7*4096:10*4096] + data[:4096],
          'sh', 'tablet.sh', 'hash-list', 'runs', '../work/disk', '2', env=env)
print('static AArch64 ELF and Alpine BusyBox paths verified')
""", timeout=120,
        )
        self.ok(result, b'static AArch64 ELF and Alpine BusyBox paths verified\n')


if __name__ == '__main__':
    unittest.main(verbosity=2)
