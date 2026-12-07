#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the byte-for-byte copy of a host policy header added by a kernel patch (and changed by later ones, applied in order)."""
import argparse
import subprocess
import tempfile
from pathlib import Path


def body(data):
    # The same text is BSD-2-Clause-Patent in the kernel tree (patches/ stays BSD) and GPL-2.0-or-later in package/
    # (relicensed 2026-12-01), so a leading `// SPDX-License-Identifier:` line is not part of the comparison; everything
    # after it must still match byte for byte.
    return b'\n'.join(data.split(b'\n')[1:]) if data.startswith(b'// SPDX-License-Identifier:') else data


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('destination', help='header path in the patch')
    parser.add_argument('header', type=Path, help='host test header')
    parser.add_argument('patch', type=Path, nargs='+', help='the patch that adds it, then those that change it')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='piano-policy-') as scratch:
        root = Path(scratch).resolve()
        # Keep Git in this scratch directory even when TMPDIR is inside a checkout.
        for patch in args.patch:
            result = subprocess.run(['git', f'--git-dir={root / ".git"}', 'apply', '--no-index',
                                     f'--include={args.destination}', '--whitespace=nowarn', str(patch.resolve())],
                                    cwd=root, capture_output=True, text=True)
            if result.returncode:
                raise SystemExit(f'{patch.name}: {result.stderr.strip()}')
        names = ' + '.join(p.name for p in args.patch)
        header = root / args.destination
        if not header.is_file() or body(header.read_bytes()) != body(args.header.read_bytes()):
            raise SystemExit(f'{names}: does not give {args.header.name} byte for byte')
    print(f'{names}: gives {args.header.name} byte for byte')


if __name__ == '__main__':
    main()
