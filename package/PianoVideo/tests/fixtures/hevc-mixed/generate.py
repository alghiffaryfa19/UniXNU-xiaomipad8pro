#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate the 4K Main10 MP4 and its software-decoded P010 references."""

import argparse
import hashlib
import json
import subprocess
import tempfile
from pathlib import Path


WIDTH, HEIGHT, FPS, FRAMES = 3840, 2160, 30, 12
FRAME_BYTES = WIDTH * HEIGHT * 3
MOVIE = "main10-4k.mp4"
REFERENCE = "reference.json"


def generate(ffmpeg, output):
    base = [ffmpeg, "-hide_banner", "-loglevel", "error", "-nostdin", "-cpuflags", "0"]
    with tempfile.TemporaryDirectory(dir=output) as scratch:
        movie = Path(scratch) / MOVIE
        subprocess.run(base + [
            "-filter_threads", "1", "-f", "lavfi", "-i",
            f"testsrc2=size=960x540:rate={FPS},format=yuv420p10le,"
            f"scale={WIDTH}:{HEIGHT}:flags=neighbor+bitexact",
            "-frames:v", str(FRAMES), "-an", "-c:v", "libx265",
            "-preset", "fast", "-crf", "26", "-profile:v", "main10",
            "-x265-params", "asm=0:pools=none:frame-threads=1:wpp=0:"
            "keyint=30:min-keyint=30:scenecut=0:open-gop=0:bframes=0:ref=5:"
            "level-idc=5.0:high-tier=0:repeat-headers=0:info=0:"
            "colorprim=bt709:transfer=bt709:colormatrix=bt709:range=limited",
            "-pix_fmt", "yuv420p10le", "-color_range", "tv", "-colorspace", "bt709",
            "-color_primaries", "bt709", "-color_trc", "bt709", "-tag:v", "hvc1",
            "-video_track_timescale", "90000", "-use_editlist", "0",
            "-fflags", "+bitexact", "-movflags", "+faststart", str(movie),
        ], check=True)
        encoded = movie.read_bytes()
        if not 0 < len(encoded) < 1024 * 1024:
            raise ValueError(f"MP4 outside fixture size limit ({len(encoded)} bytes)")

        stream_sha = hashlib.sha256()
        frames = []
        with subprocess.Popen(base + [
            "-xerror", "-hwaccel", "none", "-threads", "1", "-c:v", "hevc",
            "-i", str(movie), "-map", "0:v:0", "-filter_threads", "1",
            "-fps_mode", "passthrough", "-c:v", "rawvideo", "-threads", "1",
            "-pix_fmt", "p010le", "-f", "rawvideo", "pipe:1",
        ], stdout=subprocess.PIPE) as decode:
            while data := decode.stdout.read(FRAME_BYTES):
                if len(data) != FRAME_BYTES or len(frames) == FRAMES:
                    raise ValueError("unexpected P010 frame size or count")
                stream_sha.update(data)
                frames.append({
                    "pts_90k": len(frames) * (90000 // FPS),
                    "sha256": hashlib.sha256(data).hexdigest(),
                })
            if decode.wait() or len(frames) != FRAMES:
                raise ValueError(f"software decode failed or produced only {len(frames)} frames")

        reference = Path(scratch) / REFERENCE
        reference.write_text(json.dumps({
            "file_bytes": len(encoded),
            "file_sha256": hashlib.sha256(encoded).hexdigest(),
            "frame_bytes": FRAME_BYTES,
            "p010_sha256": stream_sha.hexdigest(),
            "frames": frames,
        }, indent=2) + "\n", encoding="utf-8")
        movie.replace(output / MOVIE)
        reference.replace(output / REFERENCE)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ffmpeg", default="ffmpeg")
    parser.add_argument("--output", type=Path, default=Path(__file__).resolve().parent)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    generate(args.ffmpeg, args.output)


if __name__ == "__main__":
    main()
