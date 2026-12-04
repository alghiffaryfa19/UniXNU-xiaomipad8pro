#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Encode small original UHD bars with the same macOS encoder path as ordinary client media."""
from pathlib import Path
import subprocess
import sys

out = Path(sys.argv[1])
out.mkdir(parents=True, exist_ok=True)
ff = ['ffmpeg', '-nostdin', '-v', 'error', '-y']
for codec in ('avc', 'hevc10'):
    avc = codec == 'avc'
    for fps in (30, 60):
        source = f'smptebars=size=3840x2160:rate={fps}'
        encoder = ['-c:v', 'h264_videotoolbox', '-profile:v', 'high', '-level:v', '5.1'] if avc else [
            '-c:v', 'hevc_videotoolbox', '-profile:v', 'main10']
        subprocess.run(ff + ['-f', 'lavfi', '-i', source, '-frames:v', '48', '-pix_fmt', 'nv12' if avc else 'p010le',
                             *encoder, '-b:v', '1M', '-bf', '0', '-tag:v', 'avc1' if avc else 'hvc1',
                             '-video_track_timescale', '24000', str(out / f'{codec}-{fps}.mp4')], check=True)

# Same Main10 coded pictures, four times the container cadence. Keep legal
# geometry / level for the runtime guard. Only the second control signals VUI.
for known in (False, True):
    filt = 'setts=pts=PTS/4:dts=DTS/4:duration=DURATION/4'
    if known:
        filt = 'hevc_metadata=tick_rate=240:num_ticks_poc_diff_one=1,' + filt
    target = 'hevc10-240-known.mp4' if known else 'hevc10-240.mp4'
    subprocess.run(ff + ['-i', str(out / 'hevc10-60.mp4'), '-map', '0:v:0', '-c', 'copy', '-bsf:v', filt,
                         '-tag:v', 'hvc1', '-video_track_timescale', '24000', str(out / target)], check=True)
