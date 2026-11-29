#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 Leo Zhang. All rights reserved.
"""Host checks of piano-mic-probe without a microphone.

1. The analysis (mic-analysis.h) through the real probe's `--analyze` on synthetic WAVs: a 1 kHz tone after a quiet window passes
   (level, tone-vs-floor, tone-off control, onset/latency to +-1.5 ms); noise only, coloured noise, digital silence, a quiet tone,
   another frequency and a tone inside the control window fail with the right reason and exit status; 16/24-bit, float32
   WAVE_FORMAT_EXTENSIBLE, stereo, 44.1 kHz and extra chunks read the same; broken files exit 7.
2. The WAV writer the loopback's --save uses (mpa_wav_write16) through a small C driver, read back by Python's wave module.
3. The real probe, signed ad hoc WITHOUT the private entitlement (AMFI kills the entitled one off the tablet): every argument error
   exits 2 with empty stdout; --tcc answers without a prompt; --record stops at the authorization preflight (exit 3, no device
   opened, no file) when this Mac does not grant the microphone. --loopback and an authorized --record are never run here (they
   would open this Mac's microphone and speaker).
"""
import math
import os
import random
import struct
import subprocess
import sys
import tempfile
import unittest
import wave
from pathlib import Path

HERE = Path(__file__).resolve().parents[1]
WRITER_DRIVER = r'''
#include "mic-analysis.h"
int main(int argc, char **argv)
{
    if (argc != 2) return 2;
    static float x[48000];
    for (int i = 0; i < 48000; i++) x[i] = (float)(0.5 * sin(2 * M_PI * 1000.0 * i / 48000.0));
    x[0] = 1.5f; x[1] = -1.5f;   /* clipped to the 16-bit range */
    return mpa_wav_write16(argv[1], x, 48000, 48000.0) ? 1 : 0;
}
'''

TMP = Path(tempfile.mkdtemp(prefix='mic-probe-test-'))
PROBE = None
ENTITLED = None


def build():
    global PROBE, ENTITLED
    out = subprocess.run(['bash', str(HERE / 'build.sh'), str(TMP / 'plain'), '--plain'], capture_output=True, text=True, timeout=300)
    if out.returncode:
        raise SystemExit('build --plain failed:\n' + out.stdout + out.stderr)
    PROBE = out.stdout.strip().splitlines()[-1]
    out = subprocess.run(['bash', str(HERE / 'build.sh'), str(TMP / 'entitled')], capture_output=True, text=True, timeout=300)
    if out.returncode:
        raise SystemExit('build (entitled) failed:\n' + out.stdout + out.stderr)
    ENTITLED = out.stdout.strip().splitlines()[-1]


def run(*args, timeout=60):
    p = subprocess.run([PROBE, *map(str, args)], capture_output=True, text=True, timeout=timeout)
    return p.returncode, p.stdout, p.stderr


def lines(stdout, stage):
    """{key: value} of every `piano-mic-probe STAGE:` line, in order."""
    out = []
    for line in stdout.splitlines():
        prefix = f'piano-mic-probe {stage}: '
        if line.startswith(prefix):
            out.append(dict(kv.split('=', 1) for kv in line[len(prefix):].split() if '=' in kv))
    return out


def final(stdout, stage='analyze'):
    done = [d for d in lines(stdout, stage) if d.get('complete') == '1']
    assert len(done) == 1, stdout
    return done[0]


def window(stdout, stage, name, kind):
    """The levels (kind 'levels': has rms_dbfs, no f0) or spectrum (has f0) line of a window."""
    for d in lines(stdout, stage):
        if d.get('window') == name and (('f0' in d) == (kind == 'spectrum')):
            return d
    raise AssertionError(f'no {kind} line for window {name}:\n{stdout}')


# ---------- synthetic signals ----------

def noise(n, rms_dbfs, rng):
    s = 10 ** (rms_dbfs / 20)
    return [rng.gauss(0, s) for _ in range(n)]


def add_tone(x, rate, f, peak_dbfs, start_s, end_s, ramp_ms=0.0):
    a = 10 ** (peak_dbfs / 20)
    i0, i1, r = int(round(start_s * rate)), min(len(x), int(round(end_s * rate))), int(round(ramp_ms / 1000 * rate))
    for i in range(i0, i1):
        k = i - i0
        g = 0.5 * (1 - math.cos(math.pi * k / r)) if r and k < r else 1.0
        x[i] += a * g * math.sin(2 * math.pi * f * k / rate)
    return x


def coloured(n, rms_dbfs, rng):
    """Roughly 1/f noise: a sum of leaky integrators of white noise, scaled to rms_dbfs."""
    y, states = [], [0.0, 0.0, 0.0]
    poles = (0.9, 0.99, 0.999)
    for _ in range(n):
        w = rng.gauss(0, 1)
        v = w
        for j, p in enumerate(poles):
            states[j] = p * states[j] + (1 - p) * w * (10 ** j)
            v += states[j]
        y.append(v)
    m = sum(y) / n
    y = [v - m for v in y]
    rms = math.sqrt(sum(v * v for v in y) / n)
    s = 10 ** (rms_dbfs / 20) / rms
    return [v * s for v in y]


def pcm(x, bits):
    full = 2 ** (bits - 1)
    out = bytearray()
    for v in x:
        q = max(-full, min(full - 1, int(round(v * full))))
        out += q.to_bytes(bits // 8, 'little', signed=True)
    return bytes(out)


def write_wav(path, chans, rate, bits=16, fmt='pcm', extensible=False, extra_chunks=(), data_size=None):
    """chans: list of channel sample lists (equal length). fmt 'pcm' (int) or 'float' (32-bit)."""
    n = len(chans[0])
    frames = bytearray()
    for i in range(n):
        for c in chans:
            frames += struct.pack('<f', c[i]) if fmt == 'float' else pcm([c[i]], bits)
    nch, bps = len(chans), (32 if fmt == 'float' else bits)
    tag = 3 if fmt == 'float' else 1
    if extensible:
        guid = struct.pack('<H', tag) + bytes.fromhex('000000001000800000aa00389b71')
        body = struct.pack('<HHIIHHHHI', 0xFFFE, nch, rate, rate * nch * bps // 8, nch * bps // 8, bps, 22, bps, 0) + guid
    else:
        body = struct.pack('<HHIIHH', tag, nch, rate, rate * nch * bps // 8, nch * bps // 8, bps)
    chunks = b'fmt ' + struct.pack('<I', len(body)) + body
    for cid, payload in extra_chunks:
        chunks += cid + struct.pack('<I', len(payload)) + payload + (b'\0' if len(payload) & 1 else b'')
    chunks += b'data' + struct.pack('<I', len(frames) if data_size is None else data_size) + bytes(frames)
    Path(path).write_bytes(b'RIFF' + struct.pack('<I', 4 + len(chunks)) + b'WAVE' + chunks)
    return path


RATE = 48000
DUR = 5.2
TONE_START = 1.5
LAT = 0.0375
STD_ARGS = ['--quiet', '0.15', '1.45', '--window', '1.85', '4.95', '--tone-start', str(TONE_START)]


def base_signal(rate=RATE, f=1000.0, peak=-30.0, noise_db=-65.0, seed=1, lat=LAT, ramp=0.0, whole=False):
    rng = random.Random(seed)
    x = noise(int(DUR * rate), noise_db, rng)
    return add_tone(x, rate, f, peak, 0.0 if whole else TONE_START + lat, DUR - 0.1, ramp)


class Analysis(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.base = base_signal()
        write_wav(TMP / 'pass.wav', [cls.base], RATE)
        cls.rc, cls.out, cls.err = run('--analyze', TMP / 'pass.wav', *STD_ARGS)

    def test_pass_tone(self):
        self.assertEqual(self.rc, 0, self.out + self.err)
        d = final(self.out)
        self.assertEqual((d['pass'], d['reason']), ('1', 'ok'))
        self.assertGreaterEqual(float(d['snr_db']), 40)
        self.assertAlmostEqual(float(d['tone_rms_dbfs']), -33.0, delta=0.5)
        self.assertLess(float(d['control_snr_db']), 10)
        self.assertAlmostEqual(float(d['peak_hz']), 1000, delta=2)
        spec = window(self.out, 'analyze', 'tone', 'spectrum')
        self.assertAlmostEqual(float(spec['tone_dbfs']), -33.0, delta=0.5)
        self.assertGreater(int(spec['segments']), 20)
        quiet = window(self.out, 'analyze', 'quiet', 'levels')
        self.assertAlmostEqual(float(quiet['rms_dbfs']), -65.0, delta=1.0)
        onset = [l for l in lines(self.out, 'analyze') if 'onset' in l][0]
        self.assertEqual(onset['onset'], '1')
        self.assertAlmostEqual(float(onset['latency_ms']), LAT * 1000, delta=1.5)
        self.assertGreater(float(onset['contrast_db']), 20)

    def test_ramped_onset(self):
        x = base_signal(lat=0.020, ramp=5.0)
        write_wav(TMP / 'ramp.wav', [x], RATE)
        rc, out, _ = run('--analyze', TMP / 'ramp.wav', *STD_ARGS, '--ramp-ms', '5')
        self.assertEqual(rc, 0, out)
        onset = [l for l in lines(out, 'analyze') if 'onset' in l][0]
        self.assertAlmostEqual(float(onset['latency_ms']), 20.0, delta=1.5)

    def test_noise_only(self):
        rng = random.Random(2)
        write_wav(TMP / 'noise.wav', [noise(int(DUR * RATE), -45, rng)], RATE)
        rc, out, _ = run('--analyze', TMP / 'noise.wav', *STD_ARGS)
        self.assertEqual(rc, 6, out)
        d = final(out)
        self.assertEqual((d['pass'], d['reason']), ('0', 'tone_below_floor'))
        self.assertLess(float(d['snr_db']), 8)
        onset = [l for l in lines(out, 'analyze') if 'onset' in l][0]
        self.assertEqual(onset['onset'], '0')

    def test_coloured_noise_floor_is_local(self):
        rng = random.Random(3)
        write_wav(TMP / 'pink.wav', [coloured(int(DUR * RATE), -40, rng)], RATE)
        rc, out, _ = run('--analyze', TMP / 'pink.wav', *STD_ARGS)
        self.assertEqual(rc, 6, out)
        d = final(out)
        self.assertLess(float(d['snr_db']), 8, 'the local floor (0.5..1.9 f0) keeps coloured noise from looking like a tone')
        self.assertLess(float(d['control_snr_db']), 10)

    def test_digital_silence(self):
        write_wav(TMP / 'zero.wav', [[0.0] * int(DUR * RATE)], RATE)
        rc, out, _ = run('--analyze', TMP / 'zero.wav', *STD_ARGS)
        self.assertEqual(rc, 5, out)
        d = final(out)
        self.assertEqual(d['reason'], 'digital_silence')
        self.assertEqual(window(out, 'analyze', 'all', 'levels')['zero_pct'], '100.00')

    def test_quiet_tone_fails_on_rms(self):
        x = base_signal(peak=-58.0, noise_db=-85.0)
        write_wav(TMP / 'quiet-tone.wav', [x], RATE)
        rc, out, _ = run('--analyze', TMP / 'quiet-tone.wav', *STD_ARGS)
        self.assertEqual(rc, 6, out)
        d = final(out)
        self.assertEqual(d['reason'], 'rms_too_low')
        self.assertGreaterEqual(float(d['snr_db']), 20)

    def test_other_frequency(self):
        x = base_signal(f=1250.0)
        write_wav(TMP / 'f1250.wav', [x], RATE)
        rc, out, _ = run('--analyze', TMP / 'f1250.wav', *STD_ARGS)
        self.assertEqual(rc, 6, out)
        d = final(out)
        self.assertEqual(d['reason'], 'tone_below_floor')
        self.assertAlmostEqual(float(d['peak_hz']), 1250, delta=2)
        rc2, out2, _ = run('--analyze', TMP / 'f1250.wav', *STD_ARGS, '--tone', '1250')
        self.assertEqual(rc2, 0, out2)

    def test_control_window_with_tone(self):
        x = base_signal(whole=True)
        write_wav(TMP / 'always.wav', [x], RATE)
        rc, out, _ = run('--analyze', TMP / 'always.wav', *STD_ARGS)
        self.assertEqual(rc, 6, out)
        self.assertEqual(final(out)['reason'], 'control_has_tone')

    def test_formats_read_the_same(self):
        ref = float(final(self.out)['snr_db'])
        half = [v * 0.5 for v in self.base]
        cases = {
            '24-bit stereo': write_wav(TMP / 's24.wav', [self.base, half], RATE, bits=24),
            'float32 extensible': write_wav(TMP / 'f32x.wav', [self.base], RATE, fmt='float', extensible=True),
            '16-bit + LIST/JUNK chunks': write_wav(TMP / 'chunks.wav', [self.base], RATE,
                                                   extra_chunks=[(b'LIST', b'INFOISFT\x05\x00\x00\x00test\x00'), (b'JUNK', b'\0' * 7)]),
            '44.1 kHz': write_wav(TMP / 'r441.wav', [base_signal(rate=44100)], 44100),
        }
        for name, path in cases.items():
            with self.subTest(name):
                rc, out, _ = run('--analyze', path, *STD_ARGS)
                self.assertEqual(rc, 0, out)
                self.assertAlmostEqual(float(final(out)['snr_db']), ref, delta=4)
                read = lines(out, 'analyze')[0]
                self.assertEqual(read['read'], '1')
                if name == '24-bit stereo':
                    a, b = map(float, read['ch_rms_dbfs'].split(','))
                    self.assertEqual((read['channels'], read['bits']), ('2', '24'))
                    self.assertAlmostEqual(a - b, 6.02, delta=0.1)
                if name == 'float32 extensible':
                    self.assertEqual((read['float'], read['format_tag']), ('1', '3'))
                if name == '44.1 kHz':
                    self.assertEqual(read['rate'], '44100')

    def test_bad_files(self):
        (TMP / 'text.wav').write_text('not a wav file at all\n')
        no_data = TMP / 'nodata.wav'
        no_data.write_bytes(b'RIFF' + struct.pack('<I', 28) + b'WAVEfmt ' + struct.pack('<IHHIIHH', 16, 1, 1, 48000, 96000, 2, 16))
        adpcm = TMP / 'adpcm.wav'
        adpcm.write_bytes(b'RIFF' + struct.pack('<I', 40) + b'WAVEfmt ' + struct.pack('<IHHIIHH', 16, 2, 1, 48000, 24000, 256, 4) +
                          b'data' + struct.pack('<I', 4) + b'\0' * 4)
        for path, why in ((TMP / 'text.wav', 'not_riff_wave'), (no_data, 'no_data_chunk'), (adpcm, 'unsupported_format_tag_2'),
                          (TMP / 'missing.wav', 'open_failed')):
            with self.subTest(why):
                rc, out, _ = run('--analyze', path)
                self.assertEqual(rc, 7, out)
                self.assertEqual(lines(out, 'analyze')[0].get('error'), why)
                self.assertEqual(final(out)['reason'], 'bad_wav')

    def test_oversized_data_chunk_is_clamped(self):
        n = int(DUR * RATE)
        write_wav(TMP / 'grow.wav', [self.base], RATE, data_size=0xFFFFFFF0)   # a writer killed before it fixed the size
        rc, out, _ = run('--analyze', TMP / 'grow.wav', *STD_ARGS)
        self.assertEqual(rc, 0, out)
        read = lines(out, 'analyze')[0]
        self.assertEqual((read['data_clamped'], read['frames']), ('1', str(n)))


class Writer(unittest.TestCase):
    def test_wav_write16(self):
        src, exe, wav = TMP / 'writer.c', TMP / 'writer', TMP / 'written.wav'
        src.write_text(WRITER_DRIVER)
        subprocess.run(['xcrun', 'clang', '-O2', '-Wall', '-Wextra', '-Werror', '-I', str(HERE), str(src), '-o', str(exe)], check=True,
                       timeout=120)
        subprocess.run([str(exe), str(wav)], check=True, timeout=30)
        with wave.open(str(wav)) as w:
            self.assertEqual((w.getnchannels(), w.getsampwidth(), w.getframerate(), w.getnframes()), (1, 2, 48000, 48000))
            data = w.readframes(48000)
        s = struct.unpack('<48000h', data)
        self.assertEqual((s[0], s[1]), (32767, -32768))
        self.assertAlmostEqual(s[12], 0.5 * math.sin(2 * math.pi * 1000 * 12 / 48000) * 32768, delta=1)
        rc, out, _ = run('--analyze', wav)
        self.assertEqual(rc, 0, out)
        self.assertAlmostEqual(float(window(out, 'analyze', 'all', 'levels')['rms_dbfs']), -9.03, delta=0.1)


class EngineGraph(unittest.TestCase):
    """The loopback's AVAudioEngine graph on this Mac's default devices, built with -DPIANO_MIC_PROBE_DRY: the tap, the source node,
    the connections and prepare (AudioUnitInitialize) for both topologies; no IO is started, nothing is captured or played."""

    def test_dry_graph(self):
        if subprocess.run(['pgrep', '-x', 'ffmpeg'], capture_output=True).returncode == 0:
            self.skipTest('a recorder (ffmpeg) is running on this Mac: not touching its audio devices')
        exe = TMP / 'dry' / 'piano-mic-probe'
        exe.parent.mkdir(exist_ok=True)
        subprocess.run(['xcrun', '--sdk', 'macosx', 'clang', '-arch', 'arm64', '-mmacosx-version-min=14.0', '-fobjc-arc', '-fblocks', '-O2',
                        '-Wall', '-Wextra', '-Werror', '-DPIANO_MIC_PROBE_DRY', '-I', str(HERE), str(HERE / 'piano-mic-probe.m'),
                        '-framework', 'Foundation', '-framework', 'AVFoundation', '-framework', 'CoreAudio', '-o', str(exe)],
                       check=True, timeout=300)
        for extra in ([], ['--dual']):
            with self.subTest(extra=extra):
                p = subprocess.run([str(exe), '--loopback', '4', *extra], capture_output=True, text=True, timeout=60)
                self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
                d = final(p.stdout, 'loopback')
                self.assertEqual((d['pass'], d['dry'], d['topology']), ('1', '1', 'dual' if extra else 'single'))
                fmt = [l for l in lines(p.stdout, 'loopback') if 'in_rate' in l][0]
                self.assertGreater(float(fmt['in_rate']), 0)
                self.assertNotIn('exception=1', p.stdout)


class Cli(unittest.TestCase):
    def test_usage_errors(self):
        bad = [[], ['--bogus'], ['--record'], ['--record', '0', 'x.wav'], ['--record', '5'], ['--record', '5', 'x.wav', '--save', 'y'],
               ['--loopback'], ['--loopback', '2'], ['--loopback', '61'], ['--loopback', '5', '--quiet', '0', '1'],
               ['--loopback', '5', '--tone-dbfs', '0'], ['--analyze'], ['--analyze', 'x.wav', '--tone', '50'],
               ['--analyze', 'x.wav', '--window', '2', '1'], ['--tcc', '--force'], ['--devices', '--dual'],
               ['--loopback', '5', '--tone']]
        for args in bad:
            with self.subTest(args=args):
                rc, out, err = run(*args)
                self.assertEqual((rc, out), (2, ''), err)
                self.assertIn('usage: piano-mic-probe', err)

    def test_tcc_preflight(self):
        rc, out, _ = run('--tcc')
        self.assertIn(rc, (0, 3), out)
        probe = lines(out, 'probe')[0]
        self.assertEqual((probe['mode'], probe['version']), ('tcc', '1'))
        self.assertIn('responsible', probe)
        self.assertEqual(final(out, 'tcc')['pass'], '1' if rc == 0 else '0')

    def test_record_stops_at_preflight(self):
        rc, out, _ = run('--tcc')
        if rc == 0:
            self.skipTest('this Mac grants the microphone to the test: not opening its input')
        target = TMP / 'never.wav'
        rc, out, _ = run('--record', '2', target, timeout=30)
        self.assertEqual(rc, 3, out)
        d = final(out, 'record')
        self.assertEqual((d['reason'], d['opened_device']), ('tcc_not_authorized', '0'))
        self.assertFalse(target.exists())

    def test_entitled_build(self):
        """The shipped file carries exactly the two entitlements; off the tablet's trust cache AMFI may refuse to run it."""
        ent = subprocess.run(['codesign', '-d', '--entitlements', '-', '--xml', ENTITLED], capture_output=True, timeout=30).stdout
        import plistlib
        e = plistlib.loads(ent)
        self.assertEqual(e, {'com.apple.private.security.no-container': True,
                             'com.apple.private.tcc.allow': ['kTCCServiceMicrophone']})
        info = subprocess.run(['codesign', '-dvvv', ENTITLED], capture_output=True, text=True, timeout=30).stderr
        self.assertIn('Identifier=com.unixnu.piano.mic.probe', info)
        self.assertIn('flags=0x2(adhoc)', info)
        self.assertIn('Format=Mach-O thin (arm64)', info)
        p = subprocess.run([ENTITLED, '--tcc'], capture_output=True, text=True, timeout=30)
        print(f'\n   (entitled build on this Mac: rc {p.returncode}'
              f'{" = SIGKILL, AMFI refused the restricted entitlement as expected" if p.returncode == -9 else ""})', file=sys.stderr)


if __name__ == '__main__':
    build()
    print('probe (plain):', PROBE, file=sys.stderr)
    unittest.main(verbosity=2)
