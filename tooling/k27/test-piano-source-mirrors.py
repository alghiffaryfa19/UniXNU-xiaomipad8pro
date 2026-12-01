#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Verify the source mirrors checked by the native kext build wrappers."""
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
MIRRORS = {
    'PianoWifi': ('FatVolume.c', 'FatVolume.h'),
    'PianoAudio': ('FatVolume.c', 'FatVolume.h'),
    'PianoSensors': ('FatVolume.c', 'FatVolume.h'),
    'PianoVideo': ('FatVolume.c', 'FatVolume.h', 'QcomMdt.c', 'QcomMdt.h', 'Sm8750Scm.c', 'Sm8750Scm.h'),
}
RENAMED_MIRRORS = {
    ('PianoAudio', 'SmmuStream.h'): ('PianoDwc3', ((b'namespace pianoaudio', b'namespace pianousb'),)),
    ('PianoSensors', 'SmmuStream.h'): ('PianoDwc3', ((b'namespace pianosensors', b'namespace pianousb'),)),
    ('PianoAudio', 'BitI2c.h'): ('PianoKeyboard', ((b'namespace pianoaudio', b'namespace pianokeyboard'),
                                                  (b'PIANO_AUDIO_BIT_I2C_H', b'PIANO_KEYBOARD_BIT_I2C_H'))),
}


class MirrorTests(unittest.TestCase):
    def check_mirror(self, package, name, owner_package, substitutions=()):
        mirror = Path('package', package, name)
        owner = Path('package', owner_package, name)
        with self.subTest(mirror=mirror):
            # The owner has the SPDX line. Each mirror adds two provenance lines.
            _, sep, source = (ROOT / owner).read_bytes().partition(b'\n')
            copy = (ROOT / mirror).read_bytes().split(b'\n', 3)
            self.assertTrue(sep and source, f'{owner}: missing source after SPDX line')
            self.assertTrue(len(copy) == 4 and copy[-1], f'{mirror}: missing source after three-line header')
            body = copy[-1]
            for old, new in substitutions:
                body = b'\n'.join(line.replace(old, new, 1) for line in body.split(b'\n'))
            self.assertTrue(body == source, f'{mirror} differs from {owner} after its header')

    def test_mirrors_match_piano_power(self):
        for package, names in MIRRORS.items():
            for name in names:
                self.check_mirror(package, name, 'PianoPower')

    def test_renamed_mirrors_match(self):
        for (package, name), (owner, substitutions) in RENAMED_MIRRORS.items():
            self.check_mirror(package, name, owner, substitutions)


if __name__ == '__main__':
    unittest.main()
