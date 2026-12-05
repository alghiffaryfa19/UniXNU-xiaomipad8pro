#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Verify the PianoA830 -> NativeGopDisplay hand-off in a linked KC."""

import argparse
import json
from pathlib import Path

from fileset_kc import Kernelcache
from kc_native import NativeKext

SYMBOLS = ("_native_gop_handoff_call", "_native_gop_handoff_memory", "_native_gop_handoff_closed")


def native(kc, descriptor, const_to_text):
    spec = json.loads(descriptor.read_text())
    objects = json.loads(Path(spec["objects"]).read_text())
    object_layout = NativeKext(objects, const_to_text)
    linked = {segment["name"]: segment for segment in kc.macho(spec["bundle"])["segments"]}
    segments = {name: segment["va"] for name, segment in linked.items()}
    for segment, sections in object_layout.sections.items():
        for name, offset, size, _ in sections:
            if not any(sec["name"] == name and sec["va"] == segments[segment] + offset and sec["size"] == size
                       for sec in linked[segment]["sections"]):
                raise ValueError(f"{descriptor.name}: object layout disagrees with the KC for {segment},{name}")
    return object_layout, segments


def address(layout, segments, name):
    matches = [layout.at(symbol, obj, segments) for obj in layout.objects for symbol in obj.symbols
               if symbol.name == name and symbol.type & 0xee == 0x0e]
    if len(matches) != 1:
        raise ValueError(f"{name}: expected one definition, found {len(matches)}")
    return matches[0]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("collection", type=Path)
    parser.add_argument("a830_descriptor", type=Path)
    parser.add_argument("gop_descriptor", type=Path)
    parser.add_argument("--const-to-text", action="store_true")
    args = parser.parse_args()

    try:
        kc = Kernelcache(args.collection.read_bytes())
        a830, a830_segments = native(kc, args.a830_descriptor, args.const_to_text)
        gop, gop_segments = native(kc, args.gop_descriptor, args.const_to_text)
        table = address(a830, a830_segments, "__ZL15gDisplayHandoff")
        slots = {table + 8 * index: name for index, name in enumerate(SYMBOLS)}
        sites = {site: (target, auth) for site, _, target, auth, *_ in kc.chained_sites() if site in slots}
        for site, name in slots.items():
            if any(symbol.name == name and symbol.type & 0xee == 0x0e for obj in a830.objects for symbol in obj.symbols):
                raise ValueError(f"PianoA830 still defines {name}")
            expected = address(gop, gop_segments, name)
            if sites.get(site) != (expected, True):
                raise ValueError(f"{name}: fixup at {site:#x} is {sites.get(site)}, expected {expected:#x}, authenticated")
            print(f"PianoA830 {site:#018x} -> NativeGopDisplay {expected:#018x} {name} (authenticated)")
    except (KeyError, OSError, ValueError) as error:
        parser.exit(1, f"GOP hand-off check: {error}\n")


if __name__ == "__main__":
    main()
