#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the governed boot-argument defaults: every removed token's compiled default equals its installed value.

Args governance (private evidence notes, owner 2026-12-01): a boot argument that was
qualified on the installed c17.x line becomes its reader's compiled default and leaves the ESP line. This is
the CI gate for that: tooling/k27/args-governed-defaults.txt carries one row per governed token,

    name|class|installed-value|reader[:line]|needle[|note]

- class A (compiled default replaces the token), E (the installed value already was the default; the row
  pins it), P (the value comes from the GPU Android-curve preset, PianoGpuAndroidPreset.h; the row pins
  the preset entry), or V (args governance step 2, 2026-12-01: the token is DERIVED at boot - the store
  partition by its GPT name, the window binding, the shared_data partition, the RTC-invalid clock floor
  in the ADT - and the row pins the derivation site), with the reader file (optionally :line of the parse
  or the initializer) and NEEDLE, a regex that must match within a window around the named reader line
  and whose FIRST GROUP is the default: a numeric (decimal or hex) or string literal, or an identifier
  the checker resolves one hop (`#define ID n` / `constexpr ... ID = n` / `enum { ... ID = n ... }`) and
  compares against the installed value (numerically when both sides parse as integers). Class A and V
  rows must additionally carry the argument's name literal near the reader (the parse site moved -> fix
  the row); E/P rows pin values at initializers and preset tables, so only their needle must hold;
- a V row with value "-" is a SITE-PIN row: the derived value is computed (the store window's LBA) or is
  a property name; only the needle must match;
- other rows (B/C/D/X: the token stays on the line) carry reader "-" and are not checked here.

  check-args-defaults.py [REPO]    default: this checkout; every governed row must hold
  check-args-defaults.py --self-test

The needle sits AT the default: the PE_parse_boot_argn fallback argument, the field initializer, or the
`?:` fallback that replaces absence. When a reader moves, the row moves with it: a stale row fails here,
not on the tablet. The builders consume classes and matching values in the same file: build-k273-esp.py --drop-args-file.
"""
import argparse
from functools import lru_cache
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
        if not re.fullmatch(r'[a-z0-9_-]+', name) or '=' in name:
            raise SystemExit(f'{GOVERNED.name}:{n}: bad name {name!r}')
        if cls not in 'ABCDEPVX' or len(cls) != 1:
            raise SystemExit(f'{GOVERNED.name}:{n}: class {cls!r} is not one of A B C D E P V X')
        if cls in 'AEPV':
            if reader in ('', '-'):
                # a documented V row (droidvm-tz: the OS image's own /etc/localtime) has no repo reader to pin
                if not (cls == 'V' and needle in ('', '-')):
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


def as_int(text):
    """The integer the literal denotes (decimal or hex), else None."""
    try:
        return int(text, 0)
    except ValueError:
        return None


@lru_cache(maxsize=None)
def resolve_ident(repo, ident):
    """The integer an identifier denotes, one hop: #define, constexpr/=, or an enum entry."""
    pat = re.compile(rf'^\s*(?:#\s*define\s+{ident}\s+(\d+|0[xX][0-9a-fA-F]+)|(?:constexpr[^=]*|static\s+const[^=]*|int(?:32_t|64_t)?\s+)?{ident}\s*=\s*(\d+|0[xX][0-9a-fA-F]+)\s*[,;])', re.M)
    header = repo / 'package/include/PianoDriverDefaults.h'
    paths = [header] if ident.startswith('kDefault') and ident.endswith('Level') and header.is_file() else sorted(repo.rglob('*'))
    for path in paths:
        if path.suffix not in ('.h', '.hpp', '.c', '.cpp'):
            continue
        m = pat.search(path.read_text(errors='replace'))
        if m:
            return int(m.group(1) or m.group(2), 0), path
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
    if at and cls in ('A', 'V') and not re.search(rf'["\']?{re.escape(name)}["\']?', window_text):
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
    if re.fullmatch(IDENT, got) and as_int(value) is not None:
        resolved, where = resolve_ident(repo, got)
        if resolved is None:
            return f'{GOVERNED.name}:{n}: {name}: needle default {got!r} not resolvable to a number'
        got, reader = str(resolved), f'{reader} ({where.relative_to(repo)} {got})'
    # a hex or decimal default and a hex or decimal value compare numerically; anything else is a string
    want_number, got_number = as_int(value), as_int(got)
    if want_number is not None and got_number is not None:
        got, value = str(got_number), str(want_number)
    if got != value:
        return (f'{GOVERNED.name}:{n}: {name}: compiled default {got} != the removed token\'s installed value {value} '
                f'({reader}): the governed boot would change behavior')
    return None


def self_test():
    with tempfile.TemporaryDirectory() as tmp:
        repo = Path(tmp)
        (repo / 'drv.h').write_text('#define kFallback 243\nconstexpr uint64_t kBase = 0x9cb00000;\n')
        (repo / 'drv.cpp').write_text(
            'bool on = PE_parse_boot_argn("piano-x", &v, sizeof v) ? v : 1;\n'     # line 1: default literal 1
            'uint32_t gain = bootArg("piano-gain", kFallback);\n'                  # line 2: ident default
            'int s = PE_parse_boot_argn("piano-s", &v, sizeof v) && v <= 1 ? v : -1;\n'   # line 3: sentinel
            'uint64_t b = pick("piano-b", kBase);\n'                               # line 4: hex ident default
            'PE_parse_boot_arg_str("data-store-part", part, sizeof part); strlcpy(part, "macos_data", sizeof part);\n')  # line 5: derived
        rows_txt = ('\n# comment\n'
                    'piano-x|A|1|drv.cpp:1|"piano-x", &v, sizeof v\\) \\? v : (\\d+)\n'
                    'piano-gain|A|243|drv.cpp:2|(kFallback)|\n'
                    'piano-bad|A|7|drv.cpp:2|bootArg\\("piano-bad", (\\d+)\\)|\n'
                    'piano-b|A|0x9cb00000|drv.cpp:4|pick\\("piano-b", (kBase)\\)|\n'
                    'data-store-part|V|macos_data|drv.cpp:5|strlcpy\\(part, "(macos_data)"|\n'
                    'droidvm-tz|V|-|-|-|documented: no repo reader\n')
        rows_out = rows(rows_txt)
        assert [r[1] for r in rows_out] == ['piano-x', 'piano-gain', 'piano-bad', 'piano-b', 'data-store-part', 'droidvm-tz']
        assert check_row(repo, *rows_out[0][:-1]) is None
        assert check_row(repo, *rows_out[1][:-1]) is None
        assert check_row(repo, *rows_out[3][:-1]) is None   # hex ident resolves and compares numerically
        assert check_row(repo, *rows_out[4][:-1]) is None   # a derived string compares as a string
        bad = check_row(repo, *rows_out[2][:-1])
        assert bad and ('does not match' in bad or 'literal' in bad), bad
        for broken in ('piano-x|Z|1|drv.cpp:1|x|',
                       'piano-x|A|1|-|-|',
                       'piano-x|A|1|drv.cpp:1|no-group-here',
                       'piano-x|B|0|drv.cpp:1|x|',
                       'piano-b|A|0x9cb00000|-|-|'):
            try:
                rows(' '.join([broken]) + '\n')
            except SystemExit:
                continue
            raise AssertionError(f'row {broken!r} must be refused')
        header = repo / 'package/include/PianoDriverDefaults.h'
        header.parent.mkdir(parents=True)
        header.write_text('namespace pianoboot {\nconstexpr unsigned kDefaultWifiLevel = 8;\n}\n')
        (repo / 'level.cpp').write_text('auto level = bootArg("piano-wifi", pianoboot::kDefaultWifiLevel);\n')
        level = rows(r'piano-wifi|A|8|level.cpp:1|bootArg\("piano-wifi", pianoboot::(kDefaultWifiLevel)\)|driver level')[0]
        assert check_row(repo, *level[:-1]) is None
        wrong_level = (*level[:3], '2', *level[4:])
        assert 'compiled default 8' in check_row(repo, *wrong_level[:-1])
        assert rows('native_legacy|C|1|-|-\npiano-exp|X|1|-|-')[1][2] == 'X'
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
        if row[2] not in 'AEPV' or row[4] in ('', '-'):
            continue
        checked += 1
        problem = check_row(a.repo.resolve(), *row[:-1])
        if problem:
            print(problem, file=sys.stderr)
            failures += 1
    print(f'args-governed-defaults: {checked} governed defaults checked, {failures} failed, '
          f'{len(parsed) - checked} rows kept on the line or documented (B/C/D/X and the reader-less V rows)')
    if failures:
        raise SystemExit(1)


if __name__ == '__main__':
    main()
