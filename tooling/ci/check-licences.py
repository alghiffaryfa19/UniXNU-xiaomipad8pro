#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Licence coverage check for the release tree (release-readiness B6).

    python3 tooling/ci/check-licences.py [--verbose]

Asserts, over `git ls-files`:

1. A root LICENSE exists and states GPL-2.0-or-later, and a root
   NOTICE.md exists.
2. Every tracked source file carries an `SPDX-License-Identifier` header
   with a licence id on the allow-list, or is covered by the nearest
   directory licence (LICENSE / LICENCE / COPYING / a LICENSES/ directory),
   or by its directory's UPSTREAM file when that file asserts a licence
   (its own SPDX marker or a LICENSE reference), or — for the repository's
   own tooling — by the root LICENSE. A file under a directory whose
   UPSTREAM file names no licence is an error: derived parts must carry
   their own licence text (the root licence must not reach past a
   provenance boundary).
3. NOTICE.md names every tracked UPSTREAM directory.

Exit status 1 when anything fails. `--verbose` lists every file's coverage
kind; without it only errors and the per-kind counts print.
"""
import argparse
import os
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]

SOURCE_EXTS = {
    '.c', '.cc', '.cpp', '.cxx', '.h', '.hh', '.hpp', '.hxx',
    '.py', '.sh', '.m', '.mm', '.rs', '.swift', '.S',
}
LICENCE_NAME = re.compile(r'^(LICENSE|LICENCE|COPYING)(\.\w+)?$')
SPDX = re.compile(r'SPDX-License-Identifier:\s*([A-Za-z0-9.\-]+)')
UPSTREAM_LICENCE = re.compile(r'SPDX-License-Identifier|LICENSE', re.IGNORECASE)
ALLOWED_IDS = {
    'GPL-2.0-or-later',
    'BSD-2-Clause-Patent', 'BSD-2-Clause', 'BSD-3-Clause',
    'MIT', 'CC0-1.0',
}
# Per-file exceptions to ALLOWED_IDS (exact paths, each with its NOTICE.md entry):
#   tooling/linux-build/apple_aea.py: GPL-2.0-only, kept as ported (owner decision 2026-12-05 23:35); origin
#   yzddmr6/onepluspad-2pro-macos tools/apple_aea.py at d3fd1db2a4f42b64acdaab2bb072695a539c533d.
PATH_IDS = {
    'tooling/linux-build/apple_aea.py': 'GPL-2.0-only',
}
HEAD_BYTES = 4096
NOTICE_NAME = 'NOTICE.md'


def tracked():
    out = subprocess.check_output(['git', '-C', str(ROOT), 'ls-files', '-z'])
    return [os.fsdecode(p) for p in out.split(b'\0') if p]


def read_head(path):
    try:
        with open(path, 'rb') as f:
            return f.read(HEAD_BYTES).decode('utf-8', 'replace')
    except OSError as e:
        return ''


def read_whole(path):
    try:
        with open(path, 'rb') as f:
            return f.read().decode('utf-8', 'replace')
    except OSError as e:
        return ''


def spdx_of(root, relpath):
    """The SPDX licence id in the file's head, or None."""
    m = SPDX.search(read_head(Path(root) / relpath))
    return m.group(1) if m else None


def licence_files(root, directory):
    """Licence *text* files directly in directory (rel to root)."""
    d = Path(root) / directory if directory else Path(root)
    found = []
    try:
        entries = list(d.iterdir())
    except OSError:
        return found
    for e in entries:
        if e.is_file() and (LICENCE_NAME.match(e.name) or e.name == 'LICENSES'):
            if e.name == 'LICENSES':
                try:
                    if any(p.is_file() for p in e.iterdir()):
                        found.append(e)
                except OSError:
                    pass
            else:
                found.append(e)
    return found


def has_upstream(root, directory):
    return (Path(root) / directory / 'UPSTREAM' if directory
            else Path(root) / 'UPSTREAM').is_file()


def nearest_cover(root, relpath):
    """Walk from the file's directory to the root.

    Returns (kind, detail) with kind one of:
      'local'    covered by a directory licence text (detail = that file)
      'upstream' covered by a UPSTREAM file asserting a licence (detail = it)
      'boundary' an UPSTREAM provenance boundary that names no licence
                 (detail = it) — an error state for the caller
      'root'     only the root LICENSE covers it
      None       no covering licence anywhere (missing root LICENSE)
    """
    parts = relpath.split('/')[:-1]
    for i in range(len(parts), -1, -1):
        d = '/'.join(parts[:i])
        lics = licence_files(root, d)
        if lics:
            if not d:
                return 'root', str(lics[0].relative_to(root))
            return 'local', str(lics[0].relative_to(root))
        if has_upstream(root, d):
            ups = str(Path(d) / 'UPSTREAM') if d else 'UPSTREAM'
            if UPSTREAM_LICENCE.search(read_whole(Path(root) / ups)):
                return 'upstream', ups
            return 'boundary', ups
    return None, 'no covering licence'


def check(root, files, notice_text=None):
    """Run the three checks. Returns (errors, counts).

    errors: list of (path, message). counts: kind -> number of source files.
    """
    root = Path(root)
    errors = []
    counts = {'spdx': 0, 'local': 0, 'upstream': 0, 'root': 0}

    lic = root / 'LICENSE'
    if not lic.is_file():
        errors.append(('LICENSE', 'no root LICENSE'))
    elif 'GPL-2.0-or-later' not in read_head(lic):
        errors.append(('LICENSE', 'root LICENSE does not state GPL-2.0-or-later'))
    if notice_text is None:
        notice = root / NOTICE_NAME
        notice_text = notice.read_text(errors='replace') if notice.is_file() else ''
    if not notice_text:
        errors.append((NOTICE_NAME, 'no root NOTICE.md'))

    upstream_dirs = sorted({os.path.dirname(f) for f in files
                            if f.endswith('/UPSTREAM')})
    for d in upstream_dirs:
        if d not in notice_text:
            errors.append((d + '/UPSTREAM',
                           'directory not named in ' + NOTICE_NAME))

    for f in files:
        if os.path.splitext(f)[1] not in SOURCE_EXTS:
            continue
        ident = spdx_of(root, f)
        if ident is not None:
            if ident not in ALLOWED_IDS and PATH_IDS.get(f) != ident:
                errors.append((f, f'SPDX id {ident} is not on the allow-list'))
                continue
            counts['spdx'] += 1
            continue
        kind, detail = nearest_cover(root, f)
        if kind == 'boundary':
            errors.append((f, f'under provenance boundary {detail} '
                              'which names no licence'))
            continue
        if kind is None:
            errors.append((f, 'no covering licence (no root LICENSE?)'))
            continue
        counts[kind] += 1
    return errors, counts


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('--verbose', action='store_true',
                    help='list every source file and its coverage kind')
    args = ap.parse_args(argv)

    files = tracked()
    verbose_lines = []
    root = Path(ROOT)
    errors, counts = check(root, files)

    if args.verbose:
        for f in files:
            if os.path.splitext(f)[1] not in SOURCE_EXTS:
                continue
            ident = spdx_of(root, f)
            if ident is not None:
                kind, detail = 'spdx', ident
            else:
                kind, detail = nearest_cover(root, f)
            verbose_lines.append(f'{f}: {kind} ({detail})')

    for line in verbose_lines:
        print(line)
    print(f'licence coverage: {sum(counts.values())} source files '
          f'({counts["spdx"]} SPDX, {counts["local"]} dir licence, '
          f'{counts["upstream"]} UPSTREAM, {counts["root"]} root LICENSE)')
    ups = sum(1 for f in files if f.endswith('/UPSTREAM'))
    print(f'NOTICE: {ups} UPSTREAM directories checked '
          f'({ups - sum(1 for p, m in errors if m.startswith("directory not named"))} listed)')
    if errors:
        print(f'FAILED: {len(errors)} problem(s):')
        for path, msg in errors:
            print(f'  {path}: {msg}')
        return 1
    print('licence check: OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
