#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate the owned 4K AVC fixtures (AVC-4K.md) and their software-decoded NV12 references."""

import argparse
import hashlib
import json
import subprocess
import tempfile
from pathlib import Path

FPS, FRAMES = 30, 12
# name: (width, height, level, x264 level-idc)
CLIPS = {
    "high51-3840": (3840, 2160, "5.1"),
    "high52-4096": (4096, 2160, "5.2"),
}
REFERENCE = "reference.json"


def encode(ffmpeg, scratch, name, width, height, level, fixed=False):
    base = [ffmpeg, "-hide_banner", "-loglevel", "error", "-nostdin", "-cpuflags", "0"]
    movie = Path(scratch) / f"{name}.mp4"
    subprocess.run(base + [
        "-filter_threads", "1", "-f", "lavfi", "-i",
        f"testsrc2=size={width // 4}x{height // 4}:rate={FPS},format=yuv420p,"
        f"scale={width}:{height}:flags=neighbor+bitexact",
        "-frames:v", str(FRAMES), "-an", "-c:v", "libx264", "-preset", "medium", "-crf", "30",
        "-profile:v", "high", "-level:v", level, "-pix_fmt", "yuv420p",
        "-x264-params", "threads=1:sliced-threads=0:keyint=12:min-keyint=12:scenecut=0:open-gop=0:bframes=2:"
        "b-pyramid=none:ref=4:cabac=1:8x8dct=1:colorprim=bt709:transfer=bt709:colormatrix=bt709:range=tv" + (":force-cfr=1" if fixed else ""),
        "-color_range", "tv", "-colorspace", "bt709", "-color_primaries", "bt709", "-color_trc", "bt709",
        "-tag:v", "avc1", "-video_track_timescale", "90000", "-use_editlist", "0",
        "-fflags", "+bitexact", "-flags:v", "+bitexact", "-movflags", "+faststart", str(movie),
    ], check=True)
    encoded = movie.read_bytes()
    if not 0 < len(encoded) < 1024 * 1024:
        raise ValueError(f"{name}: MP4 outside fixture size limit ({len(encoded)} bytes)")
    frame_bytes = width * height * 3 // 2
    stream_sha = hashlib.sha256()
    frames = []
    with subprocess.Popen(base + [
        "-xerror", "-hwaccel", "none", "-threads", "1", "-c:v", "h264", "-i", str(movie), "-map", "0:v:0",
        "-filter_threads", "1", "-fps_mode", "passthrough", "-c:v", "rawvideo", "-pix_fmt", "nv12",
        "-f", "rawvideo", "pipe:1",
    ], stdout=subprocess.PIPE) as decode:
        while data := decode.stdout.read(frame_bytes):
            if len(data) != frame_bytes or len(frames) == FRAMES:
                raise ValueError(f"{name}: unexpected NV12 frame size or count")
            stream_sha.update(data)
            frames.append({"pts_90k": len(frames) * (90000 // FPS), "sha256": hashlib.sha256(data).hexdigest()})
        if decode.wait() or len(frames) != FRAMES:
            raise ValueError(f"{name}: software decode failed or produced only {len(frames)} frames")
    return movie, {
        "width": width, "height": height, "level": level, "frames": FRAMES, "fps": FPS,
        "file_bytes": len(encoded), "file_sha256": hashlib.sha256(encoded).hexdigest(),
        "frame_bytes": frame_bytes, "nv12_sha256": stream_sha.hexdigest(), "output": frames,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ffmpeg", default="ffmpeg")
    parser.add_argument("--output", type=Path, default=Path(__file__).resolve().parent)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    reference = {"format": 1, "provenance": "Leo Zhang encodes of FFmpeg-generated testsrc2; software NV12 truth; no tablet output",
                 "clips": {}}
    with tempfile.TemporaryDirectory(dir=args.output) as scratch:
        movies = []
        for name, (width, height, level) in CLIPS.items():
            movie, entry = encode(args.ffmpeg, scratch, name, width, height, level)
            reference["clips"][name] = entry
            movies.append(movie)
        out = Path(scratch) / REFERENCE
        out.write_text(json.dumps(reference, indent=2) + "\n", encoding="utf-8")
        for movie in movies:
            movie.replace(args.output / movie.name)
        out.replace(args.output / REFERENCE)


if __name__ == "__main__":
    main()
