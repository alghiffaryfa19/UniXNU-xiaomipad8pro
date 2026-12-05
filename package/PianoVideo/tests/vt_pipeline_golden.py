# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Supply independently decoded RAWs and the matching MP4 AUs to the real VT worker."""
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


def replay(worker):
    fixtures = Path(__file__).parent / 'fixtures/hevc-mixed'
    movie = fixtures / 'main10-4k.mp4'
    data = movie.read_bytes()
    ref = json.loads((fixtures / 'reference.json').read_text())
    assert hashlib.sha256(data).hexdigest() == ref['file_sha256']
    packets = json.loads(subprocess.check_output([
        'ffprobe', '-v', 'error', '-select_streams', 'v:0', '-show_packets',
        '-show_entries', 'packet=pos,size', '-of', 'json', str(movie),
    ]))['packets']
    assert len(packets) == len(ref['frames']) == 12
    with tempfile.TemporaryDirectory() as temp:
        samples = Path(temp) / 'samples'
        pixels = Path(temp) / 'pictures'
        # The pinned single-track fixture contains exactly one hvcC box.
        assert data.count(b'hvcC') == 1
        at = data.index(b'hvcC')
        size, = struct.unpack_from('>I', data, at-4)
        entries = [data[at+4:at+size-4]]
        for packet in packets:
            at, size = int(packet['pos']), int(packet['size'])
            entries.append(data[at:at+size])
        samples.write_bytes(b''.join(struct.pack('>I', len(entry)) + entry for entry in entries))
        with pixels.open('wb') as out:
            subprocess.run(['ffmpeg', '-nostdin', '-v', 'error', '-cpuflags', '0',
                            '-hwaccel', 'none', '-threads', '1', '-c:v', 'hevc', '-i', str(movie),
                            '-c:v', 'rawvideo', '-pix_fmt', 'p010le', '-threads', '1', '-f', 'rawvideo',
                            'pipe:1'], stdout=out, check=True)
        with pixels.open('rb') as source:
            for frame in ref['frames']:
                assert hashlib.sha256(source.read(ref['frame_bytes'])).hexdigest() == frame['sha256']
            assert not source.read(1)
        for mode in ('golden', 'golden-verbose'):
            subprocess.run([worker, mode, samples, pixels], check=True)


if __name__ == '__main__':
    replay(sys.argv[1])
