#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Origin: adapted from yzddmr6/onepluspad-2pro-macos tools/build-support/darling.py (BSD-2-Clause-Patent).
"""The Darling linker wrapper: run the pinned Apple ld-classic for an isolated Linux cross-compiler.

`extract_cltools` unpacks the pinned Command Line Tools .pkg (xar -> pbzx -> cpio) on any host, keeping
only ld-classic and its libraries; no macOS pkgutil. `linker` is the Phase 2 wrapper: the Apple tools
run inside a Darling Docker container (SYS_ADMIN, SYS_PTRACE, seccomp=unconfined) and the Linux
compiler sends link requests over a Unix socket. The container image and its setup are Phase 2.
"""
import json
import lzma
import os
import shlex
import shutil
import socketserver
import struct
import subprocess
import sys
import tempfile
import threading
import tomllib
import zlib
from contextlib import contextmanager
from pathlib import Path
from xml.etree import ElementTree

REPO = Path(__file__).resolve().parents[2]
PIN = tomllib.loads((REPO / 'pins/linux-build.lock.toml').read_text())
CLT = 'Library/Developer/CommandLineTools/usr'


def clt_streams(stream, path):
    """(offset, length) of the pbzx 'Payload' member of the Command Line Tools xar, same walk as apple-sdk."""
    head = stream.read(28)
    if head[:4] != b'xar!':
        raise ValueError(f'{path}: not a xar archive (.pkg)')
    size, _, packed, _, _ = struct.unpack('>HHQQI', head[4:28])
    stream.seek(size)
    toc = ElementTree.fromstring(zlib.decompress(stream.read(packed)))
    heap = size + packed
    found = []
    for entry in toc.iter('file'):
        data = entry.find('data')
        if entry.findtext('name') != 'Payload' or data is None:
            continue
        style = data.find('encoding').get('style')
        if style != 'application/octet-stream':
            raise ValueError(f'{path}: Payload is stored as {style}, expected a pbzx stream')
        found.append((heap + int(data.findtext('offset')), int(data.findtext('length'))))
    if not found:
        raise ValueError(f'{path}: no Payload member')
    return found


def extract_cltools(package_path, target_dir):
    """Extract ld-classic and its libraries from the pinned CLTools .pkg into TARGET_DIR.

    The pbzx pieces are XZ-compressed or stored; they are decompressed and streamed through GNU
    cpio, which keeps only the linker files (same selection as the reference)."""
    if not shutil.which('cpio'):
        raise RuntimeError('GNU cpio is needed (Debian/Ubuntu package cpio)')
    target_dir = Path(target_dir)
    target_dir.mkdir(parents=True, exist_ok=True)
    linker = target_dir / CLT / 'bin/ld-classic'
    if linker.is_file():
        return target_dir
    members = [CLT + '/' + p for p in ('bin/ld-classic', 'lib/lib*.dylib')]
    names = members + ['./' + m for m in members]
    with package_path.open('rb') as package:
        offset, length = clt_streams(package, package_path)[0]
        package.seek(offset)
        if package.read(4) != b'pbzx':
            raise ValueError('Unexpected CLTools payload')
        flags, = struct.unpack('>Q', package.read(8))
        with tempfile.TemporaryDirectory(dir=target_dir) as temp:
            with subprocess.Popen(['cpio', '-id', '--quiet', '--no-absolute-filenames', *names],
                                  cwd=temp, stdin=subprocess.PIPE) as unpack:
                while flags & 0x1000000:
                    flags, length = struct.unpack('>QQ', package.read(16))
                    data = package.read(length)
                    unpack.stdin.write(lzma.decompress(data) if data.startswith(b'\xfd7zXZ\x00') else data)
                unpack.stdin.close()
                if unpack.wait():
                    raise ValueError('CLTools linker extraction failed')
            staged = Path(temp)
            for name in names:
                src = staged / name
                if src.is_file():
                    dest = target_dir / name
                    dest.parent.mkdir(parents=True, exist_ok=True)
                    shutil.move(str(src), str(dest))
    if not linker.is_file():
        raise ValueError('ld-classic not found in the CLTools payload')
    return target_dir


def _map_path(value):
    """Rewrite host build/project paths into the container's mount points (same rule as the reference)."""
    for prefix in ('', '-F', '-L'):
        if value.startswith(prefix + '/build/') or value.startswith(prefix + '/project/'):
            return prefix + '/Volumes/SystemRoot' + value[len(prefix):]
    return value


def runtime_command(tools, output, image, inputs=None):
    """The docker run argv of the Darling linker container (pure, so build_linux can plan it on any host):
    ld-classic and the Linux compiler share the same mount points (the output tree at /build/out, the
    inputs at /build/inputs, the project sources at /project), so a rewritten link-request path names
    the exact same file in both containers; the link-request socket and the Docker daemon socket stay
    on the host."""
    mounts = [f'{tools}:/opt/apple:ro', f'{output}:/build/out']
    if inputs is not None:
        mounts.append(f'{inputs}:/build/inputs:ro')
    mounts.append(f'{REPO}:/project:ro')
    return [
        'docker', 'run', '--rm', '-d', '--platform', 'linux/amd64', '--network', 'none', '--memory', '4g',
        '--memory-swap', '6g', '--cpus', '3', '--cap-add', 'SYS_ADMIN', '--cap-add', 'SYS_PTRACE',
        '--security-opt', 'seccomp=unconfined', '--security-opt', 'apparmor=unconfined',
        '--ulimit', 'nofile=524288:524288', '--tmpfs', f'/home/builder:rw,uid={os.getuid()},size=768m',  # privacy-scan: ok (builder home inside the container)
        *[arg for mount in mounts for arg in ('-v', mount)], str(image)
    ]


@contextmanager
def linker(tools, output, image, inputs=None):
    """Phase 2: run the pinned ld-classic inside the Darling container and answer link requests
    from the Linux cross-compiler over a Unix socket. Yields the directory holding ld.sock; the
    kit container mounts that directory and points UNIXNU_LD_SOCKET at the socket (tooling/linux-build/ld-client
    is the client side)."""
    runtime = subprocess.check_output(runtime_command(tools, output, image, inputs), text=True).strip()

    class Handler(socketserver.StreamRequestHandler):
        def handle(self):
            try:
                cwd, args = json.loads(self.rfile.readline())
                clt = '/Volumes/SystemRoot/opt/apple/' + CLT
                command = (f'cd {shlex.quote(_map_path(cwd))} && DYLD_LIBRARY_PATH={clt}/lib exec ' +
                           shlex.join([clt + '/bin/ld-classic', *(_map_path(a) for a in args)]))
                process = subprocess.run(['docker', 'exec', '-i', runtime, 'darling', 'shell', '/bin/bash',
                                          '--noprofile', '--norc', '-c', command], text=True,
                                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
                result = [process.returncode, process.stdout]
            except Exception as exc:
                result = [1, f'ld-classic: {exc}\n']
            self.wfile.write(json.dumps(result).encode())

    try:
        with tempfile.TemporaryDirectory(prefix='unixnu-ld-') as directory:
            with socketserver.UnixStreamServer(str(Path(directory) / 'ld.sock'), Handler) as server:
                thread = threading.Thread(target=server.serve_forever)
                thread.start()
                try:
                    yield directory
                finally:
                    server.shutdown()
                    thread.join()
    finally:
        subprocess.run(['docker', 'stop', '-t', '3', runtime], check=True, stdout=subprocess.DEVNULL)


if __name__ == '__main__':
    if len(sys.argv) == 3 and sys.argv[1] == 'extract':
        name = next((e for e in PIN.get('apple_input', []) if e.get('name') == 'cltools'), None)
        if name is None:
            sys.exit('pins/linux-build.lock.toml has no [[apple_input]] cltools entry')
        print(extract_cltools(Path(sys.argv[2]), Path('cltools')))
    else:
        print(__doc__)
