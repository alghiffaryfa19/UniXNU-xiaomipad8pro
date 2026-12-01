#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The A5 class-name gate: the backlight service publishes as the native AppleARMBacklight, and stays matched by it.

A5 (private evidence notes, owner 2026-12-01): WindowServer's
sandbox profile allows iokit-set-properties of brightness/brightness-nits ONLY on iokit-registry-entry-class
"AppleARMBacklight" (com.apple.WindowServer.sb:161-164), so the service's IOKit class (C++ class + OSMetaClass +
personality IOClass + every class-matching caller) must be AppleARMBacklight while everything else stays
Piano-named. This is the CI gate for that rename:

    check-backlight-class.py [REPO]     default: this checkout; every rule below must hold
    check-backlight-class.py --self-test

- PianoBacklightClient.h: kServiceClass is "AppleARMBacklight" (kernel callers match the new class);
- PianoBacklight.cpp: exactly one OSDefineMetaClassAndStructors(AppleARMBacklight, IOService) (the macro derives
  the OSMetaClass name the sandbox rule evaluates), the "brightness-nits" key still routes to enqueueNative
  (the property the rule allows must be accepted by the renamed class), and the "PianoBacklight: " log prefix
  survives (the boot-line checks keep matching);
- PianoBacklight.json: the personality's IOClass is "AppleARMBacklight", the bundle stays
  com.unixnu.driver.PianoBacklight and IOMatchCategory stays PianoBacklight (internal, sandbox-invisible);
- no class-matching of the old name anywhere except the two userland tools' backwards-compatibility fallback
  (piano-brightness-sync, piano-brightness-control: they probe PianoBacklight first and take it only when it is
  the class with a live instance, so a kernel still running the previous KC keeps working);
- the whole repository defines the AppleARMBacklight OSMetaClass exactly once (package/ARMPlatformStandIn
  defines only AppleARMIODevice/AppleARMIISDevice/AppleARMFunction and must stay that way: a second OSMetaClass
  with this name would make the registration ambiguous).
"""
import json
import re
import sys
import tempfile
from pathlib import Path

SOURCES = ('.cpp', '.h', '.m', '.mm', '.c', '.py', '.sh', '.json')
SKIP_DIRS = {'.git', 'out', 'node_modules'}
OLD_MATCH = re.compile(r'(?:IOService::serviceMatching|IOServiceMatching)\(\s*"PianoBacklight"\s*\)')
FALLBACKS = ('tooling/native/piano-brightness-sync/piano-brightness-sync.m',
             'tooling/native/piano-brightness-control/main.cpp')


def check_texts(client_h, cpp, native_h, personality, sources):
    """The rules on the given texts; sources maps a repo-relative path to its text. Returns the failures."""
    bad = []
    if 'constexpr const char *kServiceClass = "AppleARMBacklight";' not in client_h:
        bad.append('PianoBacklightClient.h: kServiceClass is not "AppleARMBacklight"')
    meta = cpp.count('OSDefineMetaClassAndStructors(AppleARMBacklight, IOService)')
    if meta != 1:
        bad.append(f'PianoBacklight.cpp: OSDefineMetaClassAndStructors(AppleARMBacklight, IOService) x{meta} (want 1)')
    if 'OSDefineMetaClassAndStructors(PianoBacklight' in cpp:
        bad.append('PianoBacklight.cpp: an OSDefineMetaClassAndStructors still names PianoBacklight')
    if 'd->getObject(kNativeRequest)) return enqueueNative' not in cpp:
        bad.append('PianoBacklight.cpp: setProperties no longer routes kNativeRequest to enqueueNative')
    if 'constexpr char kNativeRequest[] = "brightness-nits";' not in native_h:
        bad.append('NativeBrightness.h: kNativeRequest is not "brightness-nits" (the property the rule allows)')
    if 'IOLog("PianoBacklight: ' not in cpp:
        bad.append('PianoBacklight.cpp: the "PianoBacklight: " log prefix is gone (boot-line checks match it)')
    spec = json.loads(personality)
    pers = spec.get('personalities', {}).get('PianoBacklight', {})
    if pers.get('IOClass') != 'AppleARMBacklight':
        bad.append(f'PianoBacklight.json: personality IOClass is {pers.get("IOClass")!r} (want "AppleARMBacklight")')
    if pers.get('IOMatchCategory') != 'PianoBacklight' or pers.get('CFBundleIdentifier') != 'com.unixnu.driver.PianoBacklight':
        bad.append('PianoBacklight.json: IOMatchCategory/bundle must stay PianoBacklight (internal names)')
    for rel, text in sources.items():
        for m in OLD_MATCH.finditer(text):
            if rel not in FALLBACKS:
                bad.append(f'{rel}:{text[:m.start()].count(chr(10)) + 1}: class-matches the old PianoBacklight name')
    meta_elswhere = [rel for rel, text in sources.items() if rel != 'package/PianoBacklight/PianoBacklight.cpp'
                     and 'OSDefineMetaClassAndStructors(AppleARMBacklight' in text]
    if meta_elswhere:
        bad.append(f'a second AppleARMBacklight OSMetaClass: {", ".join(sorted(meta_elswhere))}')
    return bad


def main():
    self_test = '--self-test' in sys.argv
    repo = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 and not self_test else Path(__file__).resolve().parents[2]
    if self_test:
        ok_client = '#include <stdint.h>\nconstexpr const char *kServiceClass = "AppleARMBacklight";\n'
        ok_cpp = ('IOLog("PianoBacklight: %s\\n", line);\n'
                  'OSDefineMetaClassAndStructors(AppleARMBacklight, IOService)\n'
                  'IOReturn AppleARMBacklight::setProperties(OSObject *properties)\n{\n'
                  '  if (OSObject *native = d->getObject(kNativeRequest)) return enqueueNative(*d, native);\n}\n')
        ok_native = 'constexpr char kNativeRequest[] = "brightness-nits";\n'
        ok_json = json.dumps({'personalities': {'PianoBacklight': {
            'CFBundleIdentifier': 'com.unixnu.driver.PianoBacklight', 'IOClass': 'AppleARMBacklight',
            'IOMatchCategory': 'PianoBacklight'}}})
        other = 'IOService *s = IOService::copyMatchingService(IOService::serviceMatching(pianobacklight::kServiceClass));\n'
        good = check_texts(ok_client, ok_cpp, ok_native, ok_json,
                           {'package/NativeGopDisplay/NativeGopDisplay.cpp': other,
                            'tooling/native/piano-brightness-control/main.cpp': 'IOServiceMatching("PianoBacklight")'})
        bad_client = ok_client.replace('"AppleARMBacklight"', '"PianoBacklight"')
        bad_json = ok_json.replace('"AppleARMBacklight"', '"PianoBacklight"')
        bad = check_texts(bad_client,
                          ok_cpp.replace('getObject(kNativeRequest)) return enqueueNative', 'getObject("x")) return enqueueNative')
                          + 'OSDefineMetaClassAndStructors(PianoBacklight, IOService)',
                          ok_native.replace('"brightness-nits"', '"brightness"'), bad_json,
                          {'package/X.cpp': 'IOService::serviceMatching("PianoBacklight")'})
        want = 6  # kServiceClass, IOClass, IOMatchCategory/bundle, brightness routing, old matcher, double structors
        if good or len(bad) != want:
            print(f'self-test FAILED: good={good} bad({len(bad)})={bad}', file=sys.stderr)
            return 1
        print('check-backlight-class self-test: passed')
        return 0
    if not repo.is_dir():
        print(f'Error: {repo} is not a directory', file=sys.stderr)
        return 2
    read = lambda rel: (repo / rel).read_text()
    sources = {}
    for path in sorted(repo.rglob('*')):
        if path.suffix in SOURCES and not (set(path.parts) & SKIP_DIRS) and path.is_file() \
                and str(path.relative_to(repo)) != 'tooling/k27/check-backlight-class.py':
            sources[str(path.relative_to(repo))] = path.read_text(errors='replace')
    bad = check_texts(read('package/PianoBacklight/PianoBacklightClient.h'),
                      read('package/PianoBacklight/PianoBacklight.cpp'),
                      read('package/PianoBacklight/NativeBrightness.h'),
                      read('tooling/k27/kext/PianoBacklight.json'), sources)
    for line in bad:
        print(f'Error: {line}', file=sys.stderr)
    print(f'check-backlight-class: {len(bad)} failed' if bad else
          f'check-backlight-class: ok (kServiceClass/IOClass/OSMetaClass AppleARMBacklight, {len(sources)} sources scanned)')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
