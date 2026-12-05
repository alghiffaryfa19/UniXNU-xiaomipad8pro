#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 Leo Zhang.
# AVC-4K.md: the owned 4K H.264 clips through actual CoreMedia demux/ImageDescriptions and our admission, normalization of every
# sample, the 1080p envelope's decline, and independent software NV12 pictures. No decoder session on the tablet or host.
import hashlib
import json
from pathlib import Path
import re
import runpy
import tempfile
import subprocess
import sys

audit = sys.argv[1]
folder = Path(__file__).parent / 'fixtures' / 'avc-4k'
reference = json.loads((folder / 'reference.json').read_text())
assert set(reference['clips']) == {'high51-3840', 'high52-4096'}
for name, clip in reference['clips'].items():
    movie = folder / (name + '.mp4')
    data = movie.read_bytes()
    assert len(data) == clip['file_bytes'] and hashlib.sha256(data).hexdigest() == clip['file_sha256']
    # The 1080p envelope (no wide reservation) declines at admission, before any sample.
    narrow = subprocess.run([audit, '--all', str(movie.resolve())], capture_output=True, text=True)
    assert narrow.returncode == 1, narrow.stdout
    assert re.search(r'V8_AUDIT_REJECT stage=avc-native-envelope dimensions=%dx%d' % (clip['width'], clip['height']), narrow.stdout)
    untimed = subprocess.run([audit, '--all', '--wide', str(movie.resolve())], capture_output=True, text=True)
    assert untimed.returncode == 0 and f"V8_AUDIT_PASS samples={clip['frames']}" in untimed.stdout
    # Keep the original pixel references. Re-encode the same pattern with a declared fixed VUI.
    with tempfile.TemporaryDirectory() as scratch:
        encode = runpy.run_path(str(folder / 'generate.py'))['encode']
        timed, ref = encode('ffmpeg', scratch, name, clip['width'], clip['height'], clip['level'], fixed=True)
        assert ref['output'] == clip['output']
        wide = subprocess.run([audit, '--all', '--wide', str(timed)], capture_output=True, text=True, check=True)
    fmt = re.search(r'V8_FORMAT active=(\d+)x(\d+) coded=(\d+)x(\d+) crop=\S+ profile=(\d+) level=(\d+) refs=(\d+) reorder=(\d+) dpb=(\d+)', wide.stdout)
    assert fmt, wide.stdout
    width, height, coded_w, coded_h, profile, level, refs, reorder, dpb = map(int, fmt.groups())
    assert (width, height, coded_w, profile) == (clip['width'], clip['height'], clip['width'], 100)
    assert level == int(clip['level'].replace('.', '')) and coded_h in (2160, 2176) and refs <= 5 and dpb <= 5
    packets = re.findall(r'V8_PACKET index=(\d+) bytes=(\d+) compressed_sha=[0-9a-f]+ normalized_bytes=(\d+)', wide.stdout)
    assert len(packets) == clip['frames'] and f"V8_AUDIT_PASS samples={clip['frames']} no_VT_session=1" in wide.stdout
    largest = max(int(p[1]) for p in packets)
    assert all(int(p[2]) <= 1 << 20 for p in packets)
    frame = clip['frame_bytes']
    pixels = subprocess.check_output(['ffmpeg', '-nostdin', '-v', 'error', '-hwaccel', 'none', '-i', str(movie), '-pix_fmt', 'nv12',
                                      '-f', 'rawvideo', '-'])
    assert len(pixels) == clip['frames'] * frame
    for i, truth in enumerate(clip['output']):
        assert hashlib.sha256(pixels[i * frame:(i + 1) * frame]).hexdigest() == truth['sha256']
    print(f'AVC_4K_FILES_PASS {name} {width}x{height} coded {coded_w}x{coded_h} level {level} refs {refs} dpb {dpb} '
          f'samples={len(packets)} largest_au={largest} narrow=avc-native-envelope software_NV12={clip["frames"]} no_VT_session=1')

# Ordinary hardware-encoder streams without a coded clock, plus the same
# Main10 pictures at 240 fps with container-only and explicit HEVC timing.
fixtures = sorted((folder.parent / 'untimed-uhd').glob('*.mp4'))
assert {m.stem for m in fixtures} == {'avc-30', 'avc-60', 'hevc10-30', 'hevc10-60', 'hevc10-240', 'hevc10-240-known'}
for movie in fixtures:
    result = subprocess.run([audit, '--all', '--wide', '--cadence', movie.resolve()], capture_output=True, text=True)
    if movie.stem.endswith('known'):
        assert result.returncode == 1 and 'stage=coded-rate-high' in result.stdout
    else:
        assert 'START_RATE 0/0 none' in result.stdout, result.stdout
        if movie.stem.endswith('240'):
            assert result.returncode == 1 and 'stage=declined-rate-measured frame=33' in result.stdout
        else:
            assert result.returncode == 0 and 'AUDIT_PASS samples=48' in result.stdout
    print('UHD_CADENCE_FIXTURE_PASS', movie.stem)
