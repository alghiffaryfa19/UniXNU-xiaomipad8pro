#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the governed boot-argument defaults: every removed token's compiled default equals its installed value.

Args governance (private/host-checks/20261201-args-governance/, owner 2026-12-01): a boot argument that was
qualified on the installed c17.x line becomes its reader's compiled default and leaves the ESP line. This is
the CI gate for that: tooling/k27/args-governed-defaults.txt carries one row per governed token,

    name|class|installed-value|reader[:line]|needle[|note]

- class A (compiled default replaces the token), E (the installed value already was the default; the row
  pins it), or P (the value comes from the GPU Android-curve preset, PianoGpuAndroidPreset.h; the row pins
  the preset entry), with the reader file (optionally :line of the parse or the initializer) and NEEDLE, a
  regex that must match within a window around the named reader line and whose FIRST GROUP is the default: a
  numeric literal, or an identifier the checker resolves one hop (`#define ID n` / `constexpr ... ID = n` /
  `enum { ... ID = n ... }`) and compares against the installed value. Class A rows must additionally carry
  the argument's name literal near the reader (the parse site moved -> fix the row); E/P rows pin values at
  initializers and preset tables, so only their needle must hold;
- other rows (B/C/D: the token stays on the line) carry reader "-" and are not checked here.

  check-args-defaults.py [REPO]    default: this checkout; every governed row must hold
  check-args-defaults.py --self-test

The needle sits AT the default: the PE_parse_boot_argn fallback argument, the field initializer, or the
`?:` fallback that replaces absence. When a reader moves, the row moves with it: a stale row fails here,
not on the tablet. The builders consume the same file's first column: build-k273-esp.py --drop-args-file.
"""
import argparse
import re
import sys
import tempfile
from pathlib import Path

GOVERNED = Path(__file__).resolve().parents[1] / 'k27/args-governed-defaults.txt'
WINDOW = 8              # lines of context around the reader line the needle may match in
IDENT = r'[A-Za-z_][A-Za-z0-9_]*'


def rows(text):
    """[(lineno, name, cls, value, reader, needle, note)] of the non-comment rows."""
    out = []
    for n, raw in enumerate(text.splitlines(), 1):
        body = raw.split('#', 1)[0].strip()
        if not body:
            continue
        fields = [f.strip() for f in body.split('|')]
        if len(fields) < 5:
            raise SystemExit(f'{GOVERNED.name}:{n}: want name|class|value|reader|needle[,note], got {raw.strip()!r}')
        name, cls, value, reader, needle = fields[:5]
        note = fields[5] if len(fields) > 5 else ''
        if not re.fullmatch(r'[a-z0-9-]+', name) or '=' in name:
            raise SystemExit(f'{GOVERNED.name}:{n}: bad name {name!r}')
        if cls not in 'ABCDEP' or len(cls) != 1:
            raise SystemExit(f'{GOVERNED.name}:{n}: class {cls!r} is not one of A B C D E P')
        if cls in 'AEP':
            if reader in ('', '-'):
                raise SystemExit(f'{GOVERNED.name}:{n}: class {cls} needs reader:line')
            try:
                re.compile(needle)
            except re.error as error:
                raise SystemExit(f'{GOVERNED.name}:{n}: bad needle {needle!r}: {error}')
            if re.compile(needle).groups < 1 and value != '-':
                raise SystemExit(f'{GOVERNED.name}:{n}: needle {needle!r} has no capture group to carry the default '
                                 '(a site-pin row declares value -)')
        elif reader not in ('', '-'):
            raise SystemExit(f'{GOVERNED.name}:{n}: class {cls} rows are not checked here: reader must be "-"')
        out.append((n, name, cls, value, reader, needle, note))
    return out


def resolve_ident(repo, ident):
    """The integer an identifier denotes, one hop: #define, constexpr/=, or an enum entry."""
    pat = re.compile(rf'^\s*(?:#\s*define\s+{ident}\s+(\d+)|(?:constexpr[^=]*|static\s+const[^=]*|int(?:32_t|64_t)?\s+)?{ident}\s*=\s*(\d+)\s*[,;])', re.M)
    for path in sorted(repo.rglob('*')):
        if path.suffix not in ('.h', '.hpp', '.c', '.cpp'):
            continue
        m = pat.search(path.read_text(errors='replace'))
        if m:
            return int(m.group(1) or m.group(2)), path
    return None, None


def check_row(repo, n, name, cls, value, reader, needle):
    path_text = reader.split(':')
    path = repo / path_text[0]
    if not path.is_file():
        return f'{GOVERNED.name}:{n}: {name}: reader {reader} does not exist'
    at = int(path_text[1]) if len(path_text) > 1 and path_text[1].isdigit() else 0
    lines = path.read_text(errors='replace').splitlines()
    lo, hi = max(0, at - 1 - WINDOW), min(len(lines), at + WINDOW)
    window_text = '\n'.join(lines[lo:hi])
    if at and cls == 'A' and not re.search(rf'["\']?{re.escape(name)}["\']?', window_text):
        return f'{GOVERNED.name}:{n}: {name}: no "{name}" literal within {WINDOW} lines of {reader}'
    m = re.search(needle, window_text)
    if not m:
        return (f'{GOVERNED.name}:{n}: {name}: needle {needle!r} does not match near {reader} '
                '(the compiled default moved: update the row, or the default is wrong)')
    if value == '-':
        return None   # a site-pin row: the default is symbolic (e.g. kGapDefault = kGapAll); the inventory carries the chain
    got = m.group(1)
    if got == 'true':
        got = '1'
    elif got == 'false':
        got = '0'
    if re.fullmatch(IDENT, got):
        resolved, where = resolve_ident(repo, got)
        if resolved is None:
            return f'{GOVERNED.name}:{n}: {name}: needle default {got!r} not resolvable to a number'
        got, reader = str(resolved), f'{reader} ({where.relative_to(repo)} {got})'
    if got != value:
        return (f'{GOVERNED.name}:{n}: {name}: compiled default {got} != the removed token\'s installed value {value} '
                f'({reader}): the governed boot would change behavior')
    return None


def self_test():
    with tempfile.TemporaryDirectory() as tmp:
        repo = Path(tmp)
        (repo / 'drv.h').write_text('#define kFallback 243\n')
        (repo / 'drv.cpp').write_text(
            'bool on = PE_parse_boot_argn("piano-x", &v, sizeof v) ? v : 1;\n'     # line 1: default literal 1
            'uint32_t gain = bootArg("piano-gain", kFallback);\n'                  # line 2: ident default
            'int s = PE_parse_boot_argn("piano-s", &v, sizeof v) && v <= 1 ? v : -1;\n')  # line 3: sentinel
        rows_txt = ('\n# comment\n'
                    'piano-x|A|1|drv.cpp:1|"piano-x", &v, sizeof v\\) \\? v : (\\d+)\n'
                    'piano-gain|A|243|drv.cpp:2|(kFallback)|\n'
                    'piano-bad|A|7|drv.cpp:2|bootArg\\("piano-bad", (\\d+)\\)|\n'
                    'piano-keep|B|0|-|-|note\n')
        rows_out = rows(rows_txt)
        assert [r[1] for r in rows_out] == ['piano-x', 'piano-gain', 'piano-bad', 'piano-keep']
        assert check_row(repo, *rows_out[0][:-1]) is None
        assert check_row(repo, *rows_out[1][:-1]) is None
        bad = check_row(repo, *rows_out[2][:-1])
        assert bad and ('does not match' in bad or 'literal' in bad), bad
        for broken in ('piano-x|Z|1|drv.cpp:1|x|',
                       'piano-x|A|1|-|-|',
                       'piano-x|A|1|drv.cpp:1|no-group-here',
                       'piano-x|B|0|drv.cpp:1|x|'):
            try:
                rows(' '.join([broken]) + '\n')
            except SystemExit:
                continue
            raise AssertionError(f'row {broken!r} must be refused')
    print('check-args-defaults.py: self-test passed')


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('repo', nargs='?', type=Path, default=Path(__file__).resolve().parents[2],
                   help='the checkout the reader paths are relative to (default: this one)')
    p.add_argument('--self-test', action='store_true')
    a = p.parse_args()
    if a.self_test:
        self_test()
        return
    parsed = rows(GOVERNED.read_text())
    checked = failures = 0
    for row in parsed:
        if row[2] not in 'AEP':
            continue
        checked += 1
        problem = check_row(a.repo.resolve(), *row[:-1])
        if problem:
            print(problem, file=sys.stderr)
            failures += 1
    print(f'args-governed-defaults: {checked} governed defaults checked, {failures} failed, '
          f'{len(parsed) - checked} rows kept on the line (B/C/D)')
    if failures:
        raise SystemExit(1)


if __name__ == '__main__':
    main()
