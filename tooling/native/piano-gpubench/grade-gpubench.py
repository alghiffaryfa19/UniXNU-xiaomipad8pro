#!/usr/bin/env python3
"""grade-gpubench.py FILE [thresholds]: PASS/FAIL lines for one PianoGpuBench output file (--out of the app).

A run is graded only when the file is whole: exactly one GPUBENCH_START as the first line, GPUBENCH_END as the last line, the
expected rc, no GPUBENCH_GPU_ERROR. A missing, empty or START-less file is VOID (exit 2), a truncated or failed one FAIL (exit 1),
so a void or truncated run is never read as a result. Thresholds (all optional):
  --mode bench3d|cadence|startup-check|modes   the START line's mode
  --expect-rc N (0)          --require-summary            --require-full (ended by time, elapsed >= requested - 1 s)
  --min-elapsed S            --min-fps F                  --min-presented N            --require-presented-time
  --max-p50-ms X  --max-p95-ms X  --max-p99-ms X  --max-max-ms X   (presented intervals; completion intervals when unavailable)
  --max-gpu-p95-ms X         --max-over33 N               --max-over16-frac F (share of intervals > 16.7 ms)
  --min-periods N            --min-period-fps F           --max-period-p99-ms X        (every 10 s period: drift, throttling)
  --require-ready            (startup-check: GPUBENCH_READY)
  --min-mode-hz HZ           (modes: a MODE line with hz >= HZ)    --min-current-hz HZ (modes: CURRENT_HZ)
Prints one PASS/FAIL line per check, a GRADE_INFO line with the numbers, and GRADE PASS|FAIL|VOID. Exit 0 pass, 1 fail, 2 void."""
import argparse
import json
import re
import sys

START = re.compile(r'^GPUBENCH_START mode=(\S+) version=(\S+) device="([^"]*)" shaders=(\S+) pid=(\d+)(?: CELLS=(\d+))?\s*$')
END = re.compile(r'^GPUBENCH_END rc=(-?\d+)\s*$')


def kv(line):
    return dict(m.groups() for m in re.finditer(r'(\w+)=(\S+)', line))


def num(v):
    try:
        return float(v)
    except (TypeError, ValueError):
        return None


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('file')
    ap.add_argument('--mode')
    ap.add_argument('--expect-rc', type=int, default=0)
    ap.add_argument('--require-summary', action='store_true')
    ap.add_argument('--require-full', action='store_true')
    ap.add_argument('--min-elapsed', type=float)
    ap.add_argument('--min-fps', type=float)
    ap.add_argument('--min-presented', type=int)
    ap.add_argument('--require-presented-time', action='store_true')
    for k in ('p50', 'p95', 'p99', 'max'):
        ap.add_argument('--max-%s-ms' % k, type=float, dest='max_%s' % k)
    ap.add_argument('--max-gpu-p95-ms', type=float)
    ap.add_argument('--max-over33', type=int)
    ap.add_argument('--max-over16-frac', type=float)
    ap.add_argument('--min-periods', type=int)
    ap.add_argument('--min-period-fps', type=float)
    ap.add_argument('--max-period-p99-ms', type=float)
    ap.add_argument('--require-ready', action='store_true')
    ap.add_argument('--min-mode-hz', type=float)
    ap.add_argument('--min-current-hz', type=float)
    a = ap.parse_args()

    results = []

    def check(name, ok, detail):
        results.append((name, bool(ok)))
        print('%s %s: %s' % ('PASS' if ok else 'FAIL', name, detail))

    try:
        raw = open(a.file, 'rb').read().decode('utf-8', 'replace')
    except OSError as e:
        print('FAIL void: cannot read %s (%s)' % (a.file, e.strerror))
        print('GRADE VOID file=%s' % a.file)
        return 2
    lines = [l.rstrip('\r') for l in raw.split('\n')]
    while lines and not lines[-1].strip():
        lines.pop()
    body = [l for l in lines if l.strip()]
    starts = [l for l in body if l.startswith('GPUBENCH_START ')]
    if not body or not starts:
        print('FAIL void: %s' % ('empty file' if not body else 'no GPUBENCH_START line (not a PianoGpuBench output, or it never started)'))
        print('GRADE VOID file=%s' % a.file)
        return 2
    sm = START.match(starts[0])
    check('start-first', body[0].startswith('GPUBENCH_START ') and sm is not None, body[0][:120])
    check('single-run', len(starts) == 1, '%d GPUBENCH_START line(s)' % len(starts))
    mode = sm.group(1) if sm else '?'
    if a.mode:
        check('mode', mode == a.mode, 'START mode=%s, want %s' % (mode, a.mode))
    em = END.match(body[-1])
    check('end-last', em is not None, 'last line: %s' % body[-1][:120] if em is None else body[-1])
    rc = int(em.group(1)) if em else None
    check('rc', rc == a.expect_rc, 'rc=%s, want %d' % (rc, a.expect_rc))
    errs = [l for l in body if l.startswith('GPUBENCH_GPU_ERROR')]
    check('no-gpu-error', not errs, errs[0][:160] if errs else 'none')
    other = [l for l in body if l.startswith('GPUBENCH_ERROR') or l.startswith('GPUBENCH_USAGE_ERROR')]
    if other:
        check('no-setup-error', False, other[0][:160])

    summ = None
    sl = [l for l in body if l.startswith('GPUBENCH_SUMMARY ')]
    if sl:
        try:
            summ = json.loads(sl[-1][len('GPUBENCH_SUMMARY '):])
        except ValueError as e:
            check('summary-json', False, 'unparsable: %s' % e)
    needs_summary = a.require_summary or a.require_full or any(v is not None for v in (
        a.min_elapsed, a.min_fps, a.min_presented, a.max_p50, a.max_p95, a.max_p99, a.max_max, a.max_gpu_p95_ms, a.max_over33,
        a.max_over16_frac)) or a.require_presented_time
    if needs_summary:
        check('summary', summ is not None, 'GPUBENCH_SUMMARY %s' % ('present' if summ is not None else 'missing'))
    if summ is not None:
        check('summary-consistent', summ.get('mode') == mode and summ.get('rc') == rc,
              'summary mode=%s rc=%s vs START mode=%s END rc=%s' % (summ.get('mode'), summ.get('rc'), mode, rc))
        src = summ.get('interval_source')
        pres = summ.get('present_ms') if src == 'present' else summ.get('completion_interval_ms')
        pres = pres or {}
        if a.require_presented_time:
            check('presented-time', summ.get('presented_time') == 'available',
                  'presented_time=%s (interval source %s)' % (summ.get('presented_time'), src))
        if a.require_full:
            el, rq = num(summ.get('elapsed_s')), num(summ.get('requested_s'))
            check('full-run', summ.get('ended') == 'time' and el is not None and rq is not None and el >= rq - 1,
                  'ended=%s elapsed %s of %s s' % (summ.get('ended'), el, rq))
        if a.min_elapsed is not None:
            el = num(summ.get('elapsed_s'))
            check('min-elapsed', el is not None and el >= a.min_elapsed, 'elapsed %s s, want >= %s' % (el, a.min_elapsed))
        if a.min_fps is not None:
            f = num(summ.get('fps'))
            check('min-fps', f is not None and f >= a.min_fps, 'fps %s (%s), want >= %s' % (f, src, a.min_fps))
        if a.min_presented is not None:
            p = summ.get('presented') if src == 'present' else summ.get('completed')
            check('min-presented', p is not None and p >= a.min_presented,
                  '%s %s, want >= %d' % ('presented' if src == 'present' else 'completed (no presentedTime)', p, a.min_presented))
        for k in ('p50', 'p95', 'p99', 'max'):
            lim = getattr(a, 'max_' + k)
            if lim is not None:
                v = num(pres.get(k))
                check('max-%s' % k, v is not None and v <= lim, '%s interval %s %s ms, want <= %s' % (src, k, v, lim))
        if a.max_gpu_p95_ms is not None:
            v = num((summ.get('gpu_ms') or {}).get('p95'))
            check('max-gpu-p95', v is not None and v <= a.max_gpu_p95_ms, 'GPU time p95 %s ms (gpu_time %s), want <= %s' % (
                v, summ.get('gpu_time'), a.max_gpu_p95_ms))
        if a.max_over33 is not None:
            v = summ.get('over_33_3')
            check('max-over33', v is not None and v <= a.max_over33, '%s intervals > 33.3 ms, want <= %d' % (v, a.max_over33))
        if a.max_over16_frac is not None:
            n = pres.get('n') or 0
            v = summ.get('over_16_7')
            frac = (v / n) if (v is not None and n) else None
            check('max-over16-frac', frac is not None and frac <= a.max_over16_frac,
                  '%s of %s intervals > 16.7 ms (%s), want <= %s' % (v, n, None if frac is None else round(frac, 4), a.max_over16_frac))

    periods = [kv(l) for l in body if l.startswith('GPUBENCH_PERIOD ')]
    if a.min_periods is not None:
        ts = [num(p.get('t')) for p in periods]
        mono = all(x is not None for x in ts) and all(ts[i] < ts[i + 1] for i in range(len(ts) - 1))
        check('min-periods', len(periods) >= a.min_periods and mono, '%d period line(s)%s, want >= %d' % (
            len(periods), '' if mono else ' (t not increasing)', a.min_periods))
    if a.min_period_fps is not None:
        bad = [p for p in periods if (num(p.get('fps')) or 0) < a.min_period_fps]
        check('min-period-fps', periods and not bad, '%d of %d periods below %s fps%s' % (
            len(bad), len(periods), a.min_period_fps, (': first t=%s fps=%s' % (bad[0].get('t'), bad[0].get('fps'))) if bad else ''))
    if a.max_period_p99_ms is not None:
        bad = [p for p in periods if num(p.get('p99')) is None or num(p.get('p99')) > a.max_period_p99_ms]
        check('max-period-p99', periods and not bad, '%d of %d periods with p99 above %s ms%s' % (
            len(bad), len(periods), a.max_period_p99_ms, (': first t=%s p99=%s' % (bad[0].get('t'), bad[0].get('p99'))) if bad else ''))
    if a.require_ready:
        r = [l for l in body if l.startswith('GPUBENCH_READY ')]
        check('ready', bool(r), r[0][:160] if r else 'no GPUBENCH_READY line')
    if a.min_mode_hz is not None or a.min_current_hz is not None:
        modes = [kv(l) for l in body if l.startswith('MODE ')]
        if a.min_mode_hz is not None:
            hz = sorted({num(m.get('hz')) or 0 for m in modes})
            check('min-mode-hz', modes and hz[-1] >= a.min_mode_hz - 0.5, '%d MODE lines, rates %s, want one >= %s' % (
                len(modes), hz, a.min_mode_hz))
        if a.min_current_hz is not None:
            c = [num(l.split('=', 1)[1]) for l in body if l.startswith('CURRENT_HZ=')]
            check('min-current-hz', c and c[0] is not None and c[0] >= a.min_current_hz - 0.5, 'CURRENT_HZ=%s, want >= %s' % (
                c[0] if c else None, a.min_current_hz))

    if summ is not None:
        pm = summ.get('present_ms') if summ.get('interval_source') == 'present' else summ.get('completion_interval_ms')
        pm = pm or {}
        print('GRADE_INFO mode=%s fps=%s src=%s p50=%s p95=%s p99=%s max=%s gpu_p95=%s presented=%s submitted=%s over33=%s elapsed=%s periods=%d' % (
            mode, summ.get('fps'), summ.get('interval_source'), pm.get('p50'), pm.get('p95'), pm.get('p99'), pm.get('max'),
            (summ.get('gpu_ms') or {}).get('p95'), summ.get('presented'), summ.get('submitted'), summ.get('over_33_3'),
            summ.get('elapsed_s'), len(periods)))
    failed = [n for n, ok in results if not ok]
    if failed:
        print('GRADE FAIL file=%s (%d of %d checks failed: %s)' % (a.file, len(failed), len(results), ' '.join(failed)))
        return 1
    print('GRADE PASS file=%s (%d checks)' % (a.file, len(results)))
    return 0


if __name__ == '__main__':
    sys.exit(main())
