#!/usr/bin/env python3
"""Host test of grade-gpubench.py.

  test-grade-gpubench.py                      synthetic outputs: whole runs PASS, void/truncated/failed ones never do
  test-grade-gpubench.py --real FILE ARGS...  also a real output: it must PASS with ARGS (grader thresholds, one string), and every
                                              truncation of it (25/50/75/90/99 % of its lines, a cut inside the last line, the END
                                              line dropped) must not PASS
Exit 0 when every case behaves; prints one line per case."""
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
GRADER = os.path.join(HERE, 'grade-gpubench.py')


def run(text, args):
    with tempfile.NamedTemporaryFile('w', suffix='.txt', delete=False) as f:
        f.write(text)
        p = f.name
    try:
        r = subprocess.run([sys.executable, GRADER, p] + args, capture_output=True, text=True)
        return r.returncode, r.stdout
    finally:
        os.unlink(p)


def bench3d(fps=60.0, periods=3, rc=0, ended='time', p99=16.9, period_fps=None, gpu_error=False, presented=True):
    iv = 1000.0 / fps
    out = ['GPUBENCH_START mode=bench3d version=1.0 device="Test GPU" shaders=runtime pid=42 CELLS=16',
           'GPUBENCH_CONFIG os="x" seconds=%d' % (periods * 10), 'SHADERS path=runtime load_ms=1.0', 'GPUBENCH_RUN warmup_s=2.0']
    for k in range(1, periods + 1):
        f = (period_fps[k - 1] if period_fps else fps)
        out.append('GPUBENCH_PERIOD t=%.1f fps=%.2f p50=%.2f p95=%.2f p99=%.2f max=%.2f gpu_p50=3.00 gpu_p95=4.00 gpu_p99=5.00 '
                   'dl_p50=%.2f dl_p95=%.2f src=%s submitted=%d' % (k * 10, f, iv, iv, p99, p99 + 1, iv, iv,
                                                                   'present' if presented else 'completion', int(f * 10)))
    if gpu_error:
        out.append('GPUBENCH_GPU_ERROR kind=hang frame=77 pending_s=5.10 inflight=3')
    n = int(fps * periods * 10)
    out.append('GPUBENCH_TOTAL t=%d fps=%.2f' % (periods * 10, fps))
    summ = ('{"mode":"bench3d","rc":%d,"ended":"%s","requested_s":%d,"elapsed_s":%d,"fps":%.3f,"interval_source":"%s",'
            '"presented_time":"%s","presented":%d,"completed":%d,"submitted":%d,"over_33_3":0,"over_16_7":%d,'
            '"present_ms":{"n":%d,"p50":%.3f,"p95":%.3f,"p99":%.3f,"max":%.3f},'
            '"completion_interval_ms":{"n":%d,"p50":%.3f,"p95":%.3f,"p99":%.3f,"max":%.3f},"gpu_ms":{"p95":4.0}}') % (
        rc, ended, periods * 10, periods * 10, fps, 'present' if presented else 'completion',
        'available' if presented else 'unavailable', n if presented else 0, n, n, 0 if p99 <= 16.7 else n // 50,
        n if presented else 0, iv, iv, p99, p99 + 1, n, iv, iv, p99, p99 + 1)
    out += ['PRESENTED_TIME=%s' % ('available' if presented else 'unavailable'), 'GPUBENCH_SUMMARY ' + summ, 'GPUBENCH_END rc=%d' % rc]
    return '\n'.join(out) + '\n'


B3 = ['--mode', 'bench3d', '--require-summary', '--require-full', '--min-fps', '55', '--max-p99-ms', '25', '--min-presented', '1000',
      '--min-periods', '3', '--min-period-fps', '50']

CASES = [
    # name, text, args, want rc (0 pass, 1 fail, 2 void)
    ('whole bench3d run', bench3d(), B3, 0),
    ('empty file', '', B3, 2),
    ('no START (foreign file)', 'hello\nworld\n', B3, 2),
    ('END dropped', bench3d().replace('GPUBENCH_END rc=0\n', ''), B3, 1),
    ('cut before the summary', bench3d().split('PRESENTED_TIME')[0], B3, 1),
    ('cut inside the END line', bench3d()[:-4], B3, 1),
    ('two runs in one file', bench3d() + bench3d(), B3, 1),
    ('GPU hang, rc 3', bench3d(rc=3, ended='hang', gpu_error=True), B3, 1),
    ('GPU hang graded as rc 3 still fails (error line)', bench3d(rc=3, ended='hang', gpu_error=True), B3 + ['--expect-rc', '3'], 1),
    ('SIGTERM-ended run is not full', bench3d(rc=143, ended='sigterm'), B3 + ['--expect-rc', '143'], 1),
    ('low fps', bench3d(fps=40), B3, 1),
    ('p99 above the limit', bench3d(p99=30), B3, 1),
    ('a throttled period', bench3d(period_fps=[60, 60, 31]), B3, 1),
    ('no presentedTime but required', bench3d(presented=False), B3 + ['--require-presented-time'], 1),
    ('no presentedTime, completion fallback allowed', bench3d(presented=False), B3, 0),
    ('startup READY', 'GPUBENCH_START mode=startup-check version=1.0 device="T" shaders=runtime pid=1 CELLS=16\n'
     'GPUBENCH_READY frames=3 presented=2\nGPUBENCH_END rc=0\n', ['--mode', 'startup-check', '--require-ready'], 0),
    ('startup without READY', 'GPUBENCH_START mode=startup-check version=1.0 device="T" shaders=runtime pid=1 CELLS=16\n'
     'GPUBENCH_READBACK_FAIL frames=3 lit_pct=0.00\nGPUBENCH_END rc=4\n', ['--mode', 'startup-check', '--require-ready'], 1),
    ('wrong mode', bench3d(), ['--mode', 'cadence'], 1),
    ('modes with a 120 Hz mode', 'GPUBENCH_START mode=modes version=1.0 device="T" shaders=none pid=1 CELLS=0\n'
     'MODE w=1600 h=1068 pw=3200 ph=2136 hz=60.000 flags=0x0 current=1\nMODE w=1600 h=1068 pw=3200 ph=2136 hz=120.000 flags=0x0 current=0\n'
     'CURRENT_HZ=60.000\nGPUBENCH_END rc=0\n', ['--mode', 'modes', '--min-mode-hz', '120'], 0),
    ('modes without 120 Hz', 'GPUBENCH_START mode=modes version=1.0 device="T" shaders=none pid=1 CELLS=0\n'
     'MODE w=1600 h=1068 pw=3200 ph=2136 hz=60.000 flags=0x0 current=1\nCURRENT_HZ=60.000\nGPUBENCH_END rc=0\n',
     ['--mode', 'modes', '--min-mode-hz', '120'], 1),
]


def main():
    bad = 0
    for name, text, args, want in CASES:
        rc, out = run(text, args)
        ok = rc == want
        bad += not ok
        print('%s synthetic: %s (grader rc %d, want %d)%s' % ('ok ' if ok else 'BAD', name, rc, want,
                                                               '' if ok else '\n' + out))
    argv = sys.argv[1:]
    while argv:
        if argv[0] != '--real' or len(argv) < 3:
            print('usage: test-grade-gpubench.py [--real FILE "GRADER ARGS"]...')
            return 2
        path, args = argv[1], argv[2].split()
        argv = argv[3:]
        text = open(path, errors='replace').read()
        rc, out = run(text, args)
        ok = rc == 0
        bad += not ok
        print('%s real: %s passes %s (grader rc %d)%s' % ('ok ' if ok else 'BAD', os.path.basename(path), ' '.join(args), rc,
                                                          '' if ok else '\n' + out))
        lines = text.rstrip('\n').split('\n')
        cuts = [('%d %% of the lines' % p, '\n'.join(lines[:max(1, len(lines) * p // 100)]) + '\n') for p in (25, 50, 75, 90, 99)]
        cuts += [('cut inside the last line', text.rstrip('\n')[:-3]), ('END line dropped', '\n'.join(lines[:-1]) + '\n')]
        for cname, ctext in cuts:
            if ctext == text:
                continue
            rc, out = run(ctext, args)
            ok = rc != 0
            bad += not ok
            print('%s real: %s truncated (%s) does not pass (grader rc %d)' % ('ok ' if ok else 'BAD', os.path.basename(path), cname, rc))
    print('TEST %s: %d bad case(s)' % ('PASS' if not bad else 'FAIL', bad))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
