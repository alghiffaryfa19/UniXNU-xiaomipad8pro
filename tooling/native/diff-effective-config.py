#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Diff the per-driver effective-configuration lines of two serial consoles.

The governance proof (private/host-checks/20261201-args-governance/): a boot with the full c17.2 argument
line and a boot with the governed line (qualified arguments compiled into their drivers as defaults) must
print the SAME effective values in every driver's "start:" / effective-config console line. Any difference
is a token whose removal changed behavior: the governed default is wrong, or a presence rule bit the boot.

Args governance step 2 (2026-12-01, per-unit values): every moved value prints its effective value AND its
source (source=adt|derived|arg|default) at start (NativeUfs's store/shared lines, NativeRamBlock's window
line, PianoDwc3's log-source note, PianoA830's canary). The source may differ between the two boots by
design (the installed line carries the token, the governed line derives it), so records compare with
the source tag normalized to "source=*" (--raw keeps the texts as printed).

  diff-effective-config.py OLD_CONSOLE NEW_CONSOLE [--include REGEX]... [--raw]
  diff-effective-config.py --self-test

Extraction, per console:
  - a record is a line whose head is a driver tag ("PianoDwc3: ", "NativeRamBlock: ", ...) and whose payload
    contains "start:" before any other driver tag; the payload after "start:" is the record's text;
  - the payload is cut where another complete driver tag begins (the serial console interleaves writes from
    several CPUs mid-line) and a trailing fragment that is a proper prefix of some driver tag in either
    console ("... PianoSe") is trimmed the same way;
  - --include adds whole-line regexes whose match text (parenthesis groups joined, else the whole match)
    becomes a record of its own, for config lines outside a "start:" line (an R3b ladder line, a
    "faststart:" line). A record line is shown with its rule in the diff.

A record whose text differs (or is present on one side only) is a difference. Exit 0: every record equal.
Exit 1: differences (listed). Exit 2: usage/nothing extracted from a console (refuse to pass an empty diff).
"""
import argparse
import re
import sys
from pathlib import Path

TAG = r'[A-Z][A-Za-z0-9_]{2,}'          # a driver tag body: PianoDwc3, NativeUfs, IONVRAM
TAG_RE = re.compile(rf'^(?P<tag>{TAG}): (?P<payload>.*)$')
OTHER_TAG_RE = re.compile(rf'\s(?P<tag>{TAG}): (?=\S)')
# a driver's own "start:" line: the payload begins with it ("PianoDwc3: start: piano-usb=2 ..."). Mid-line
# "start:" text is status or prose ("adreno830_start: 0; stage 15", "BHI identity at the start: ...") and
# carries run-varying numbers: never a config line. The built-in --include rules cover the config lines
# that live outside a start line.
START_RE = re.compile(r'^start:')
SOURCE_TAG = re.compile(r'source=\w+')   # args governance step 2: the value's source (adt/derived/arg/default)
BUILTIN_INCLUDE = (('faststart:', re.compile(r'faststart: \S+')),       # PianoCamera: faststart: 1 (machdep...)
                   ('power-kick:', re.compile(r'piano-power-kick=\d+:')))  # PianoPower: piano-power-kick=1: ...


def read_lines(path):
    text = Path(path).read_text(errors='replace')
    return text.splitlines()


def driver_tags(lines):
    return {m.group('tag') for line in lines if (m := TAG_RE.match(line))}


def cut_interleave(payload, tags):
    """The payload up to the next complete driver tag, with a trailing fragment that starts another tag gone.

    The serial console writes whole lines from several CPUs: a later write may begin inside this line's
    text ("... (piano-backlight-auto=1: PianoBacklightAmbient, PianoSe"). Everything from the interleaved
    tag on belongs to the other write; the fragment ("PianoSe") is the head of this line's own tail that
    the other write overprinted."""
    m = OTHER_TAG_RE.search(payload)
    text = payload[:m.start()] if m else payload
    return text


def trim_partial(text, tags):
    """A trailing word that is a proper prefix of a driver tag is the surviving head of an overwritten
    continuation: trim it ("... PianoSe" from PianoSe[sensors]/PianoA830). Trim greedily (the longest)."""
    while True:
        m = re.search(r'\s([A-Za-z0-9_]+)$', text)
        if not m:
            return text
        word = m.group(1)
        if word.isdigit() or not any(t.startswith(word) and t != word for t in tags):
            return text
        text = text[:m.start()]


def start_records(lines, tags):
    records = []
    for line in lines:
        m = TAG_RE.match(line)
        if not m or not START_RE.search(m.group('payload')):
            continue
        text = cut_interleave(m.group('payload'), tags)
        if not START_RE.match(text):
            continue
        records.append((m.group('tag'), trim_partial(text, tags)))
    return records


def include_records(lines, patterns, tags):
    records = []
    for rule, pattern in patterns:
        for line in lines:
            m = pattern.search(line)
            if not m:
                continue
            text = ' '.join(m.groups()) if m.groups() else m.group(0)
            records.append((rule, trim_partial(cut_interleave(text, tags), tags)))
    return records


def collect(path, patterns, raw=False):
    lines = read_lines(path)
    tags = driver_tags(lines)
    records = start_records(lines, tags) + include_records(lines, patterns, tags)
    if not records:
        raise SystemExit(f'{path}: no "start:" or --include records (wrong console?)')
    if not raw:
        # args governance step 2: the source tag may differ between the two boots by design; the values compare
        records = [(tag, SOURCE_TAG.sub('source=*', text)) for tag, text in records]
    return records


def diff(old, new):
    """[(driver, kind, text)] with kind in ('only-old', 'only-new'): the distinct record texts of one side
    the other does not have (a console may hold several boots; the multiplicity does not matter)."""
    old_by = {}
    new_by = {}
    for tag, text in old:
        old_by.setdefault(tag, set()).add(text)
    for tag, text in new:
        new_by.setdefault(tag, set()).add(text)
    out = []
    for tag in sorted(set(old_by) | set(new_by)):
        a, b = old_by.get(tag, set()), new_by.get(tag, set())
        for text in sorted(a - b):
            out.append((tag, 'only-old', text))
        for text in sorted(b - a):
            out.append((tag, 'only-new', text))
    return out


def self_test():
    tmp_a = ('PianoDwc3: start: piano-usb=2 phy=0 smmu=1 utmi=1 delay=0 shell=1 hid=1 net=1 irq=0 idle=1 '
             '(DWC3 0xa600000, SMMU stream 0x40, polled, adaptive)')
    cut_a = ('PianoBacklight: start: piano-backlight=2 (control); boot level 45 %, floor 128; automatic '
             'brightness allowed (piano-backlight-auto=1: PianoBacklightAmbient, PianoSe')
    other = 'PianoA830: board: rpmh completion the TCS\'s own IRQ_STATUS bit (piano-rpmh-irq-only=1)'
    lines_a = [tmp_a, cut_a, other,
               'PianoSensors: start: piano-sensors=4 delay=0 settle=20 bank=3 smmu=1']
    lines_b = [tmp_a.replace('delay=0', 'delay=5'), other,
               'PianoSensors: start: piano-sensors=4 delay=0 settle=20 bank=3 smmu=1',
               cut_a.replace('PianoBacklightAmbient, PianoSe', 'PianoBacklightAmbient, PianoSe')]
    tags = driver_tags(lines_a) | driver_tags(lines_b)
    assert tags == {'PianoDwc3', 'PianoBacklight', 'PianoA830', 'PianoSensors'}
    a = start_records(lines_a, tags)
    want_a = [('PianoDwc3', 'start: piano-usb=2 phy=0 smmu=1 utmi=1 delay=0 shell=1 hid=1 net=1 irq=0 idle=1 '
               '(DWC3 0xa600000, SMMU stream 0x40, polled, adaptive)'),
              ('PianoBacklight', 'start: piano-backlight=2 (control); boot level 45 %, floor 128; automatic '
               'brightness allowed (piano-backlight-auto=1: PianoBacklightAmbient,'),
              ('PianoSensors', 'start: piano-sensors=4 delay=0 settle=20 bank=3 smmu=1')]
    assert a == want_a, a
    assert 'PianoSe' not in a[1][1] and 'board:' not in a[1][1]
    b = start_records(lines_b, tags)
    d = diff(a, b)
    assert [(x[0], x[1]) for x in d] == [('PianoDwc3', 'only-old'), ('PianoDwc3', 'only-new')], d
    assert 'delay=0' in d[0][2] and 'delay=5' in d[1][2]
    # the trailing-prefix trim keeps a number and a normal word
    assert trim_partial('x 17 polls y 83436 bytes', tags) == 'x 17 polls y 83436 bytes'
    assert trim_partial('ambient PianoSe', tags) == 'ambient'
    assert trim_partial('ambient Sensor', tags) == 'ambient Sensor'   # not a tag prefix
    # args governance step 2: source= normalization (the values compare, the sources may differ)
    assert SOURCE_TAG.sub('source=*', 'store: store=macos_data source=derived') == 'store: store=macos_data source=*'
    assert (SOURCE_TAG.sub('source=*', 'store window at LBA 90734586 (data-store-lba source=arg), store bound to it')
            == 'store window at LBA 90734586 (data-store-lba source=*), store bound to it')
    print('diff-effective-config.py: self-test passed')


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('old_console', nargs='?')
    p.add_argument('new_console', nargs='?')
    p.add_argument('--include', action='append', default=[], metavar='REGEX',
                   help='extra effective-config lines to compare (a regex; its groups joined, else the whole match)')
    p.add_argument('--raw', action='store_true', help='compare the printed texts without normalizing source= tags')
    patterns_default = list(BUILTIN_INCLUDE)
    p.add_argument('--self-test', action='store_true')
    a = p.parse_args()
    if a.self_test:
        self_test()
        return
    if not a.old_console or not a.new_console:
        p.error('OLD_CONSOLE and NEW_CONSOLE, or --self-test')
    patterns = list(patterns_default) + [(r, re.compile(r)) for r in a.include]
    old = collect(a.old_console, patterns, a.raw)
    new = collect(a.new_console, patterns, a.raw)
    found = diff(old, new)
    if not found:
        print(f'identical: {len(old)} old / {len(new)} new records (start: + {len(patterns)} --include rules)')
        return
    for tag, kind, text in found:
        print(f'{tag} [{kind}]:\n  {text}')
    raise SystemExit(1)


if __name__ == '__main__':
    main()
