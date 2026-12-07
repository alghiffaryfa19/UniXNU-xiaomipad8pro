#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""T-16 switcher, phase 1 (private/host-checks/20261123-switcher/DESIGN.md 3.1): maint-session.py accepts Android's slot-A pair
(vendor_boot 99ef425b + init_boot dce4a752 Magisk or ae0b5153 stock) as well as the Ubuntu-era pair of macos-set-v5, refuses an
unknown pair, and refuses map / boot-a / check while boot_a holds stock Android (17e89056). It uses test-persist.py's fake tablet
with file-backed transfers and optional PIANO_TEST_PERSIST_OUT pointing to the read-only reference/GPT fixture directory."""
import contextlib
import hashlib
import importlib.util
import io
import json
import os
import shutil
import sys
import tempfile
from pathlib import Path
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import common  # noqa: E402

spec = importlib.util.spec_from_file_location('tp', HERE / 'test-persist.py')
tp = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tp)
CB = common.BACKUP
failures = tp.failures
spec = importlib.util.spec_from_file_location('maint', HERE / 'maint-session.py')
maint = importlib.util.module_from_spec(spec)
spec.loader.exec_module(maint)


def unit():
    print('== common.slot_a_pairs / slot_a_pair_name')
    ub = (common.VENDOR_BOOT_A_SHA256, common.INIT_BOOT_A_SHA256)
    tp.check(common.slot_a_pair_name(*ub) == 'the Ubuntu-era pair (macos-set-v5)', 'the Ubuntu-era pair is known')
    tp.check('Magisk' in (common.slot_a_pair_name(common.ANDROID_VENDOR_BOOT_SHA256, common.ANDROID_INIT_BOOT_MAGISK_SHA256) or ''),
             'Android + Magisk init_boot is known')
    tp.check('stock' in (common.slot_a_pair_name(common.ANDROID_VENDOR_BOOT_SHA256, common.ANDROID_INIT_BOOT_SHA256) or ''),
             'Android stock pair is known')
    for v, i in ((common.VENDOR_BOOT_A_SHA256, common.ANDROID_INIT_BOOT_MAGISK_SHA256),
                 (common.ANDROID_VENDOR_BOOT_SHA256, common.INIT_BOOT_A_SHA256), ('0' * 64, '0' * 64)):
        tp.check(common.slot_a_pair_name(v, i) is None, f'mixed/unknown pair {v[:8]}+{i[:8]} is not known')
    for name, path, digest in (('android-set boot', CB / 'android-set/boot.img', common.ANDROID_BOOT_A_SHA256),
                               ('android-set vendor_boot', CB / 'android-set/vendor_boot.img', common.ANDROID_VENDOR_BOOT_SHA256),
                               ('android-set init_boot', CB / 'android-set/init_boot.img', common.ANDROID_INIT_BOOT_SHA256),
                               ('android-set-root Magisk init_boot', CB / 'android-set-root/init_boot-magisk-shellgrant.img',
                                common.ANDROID_INIT_BOOT_MAGISK_SHA256)):
        tp.check(path.is_file() and common.sha(path) == digest, f'{name}: the constant {digest[:16]} = the CRITICAL-BACKUP file')


def session(tmp):
    print('== maint-session.py with Android\'s slot-A pair (a fake tablet)')
    fixtures = Path(os.environ.get('PIANO_TEST_PERSIST_OUT', str(common.DEVICE / 'out/persistent')))
    root, out, _, _ = tp.build_fake(tmp, fixtures)
    nas = tmp / 'nas'
    nas.mkdir()
    env = dict(FAKE_ROOT=str(root), PIANO_BACKUP_DIR=str(nas), PIANO_LOCALNET_PREFLIGHT='off')
    base = ['maint-session.py', '--session', str(tmp / 'session'), '--esp', 'esp-test.img',
            '--esp-final', 'esp-test.img', '--boot-image', 'boot-test-signed.img']
    served = {}

    def receive(dev, skip, count, bs, dests, *, exclusive=False):
        disk, offset, length = tp.region(tp.fake_nodes(root), dev, skip, count, bs)
        digest = hashlib.sha256()
        with contextlib.ExitStack() as stack:
            src = stack.enter_context(disk.open('rb'))
            outputs = [stack.enter_context(path.open('xb' if exclusive else 'wb')) for path in dests]
            src.seek(offset)
            left = length
            while left and (chunk := src.read(min(left, 4 * tp.MiB))):
                nonzero = any(chunk)
                for dst in outputs:
                    if nonzero:
                        dst.write(chunk)
                    else:
                        dst.seek(len(chunk), os.SEEK_CUR)
                digest.update(chunk)
                left -= len(chunk)
            for dst in outputs:
                dst.truncate(length - left)
        return length - left, digest.hexdigest()

    def run(*steps, expect=0):
        output = io.StringIO()
        with (patch.dict(os.environ, env), patch.object(maint, 'OUT', out), patch.object(maint, 'JOB_POLL', 0.001),
              patch.object(sys, 'argv', base + list(steps)), contextlib.redirect_stdout(output),
              patch.object(maint.Session, 'shell', side_effect=lambda command, timeout=120: tp.fake_shell(command)),
              patch.object(maint.Session, 'serve', side_effect=served.update),
              patch.object(maint.Session, 'receive', side_effect=receive),
              patch.object(maint.Session, 'fastboot', side_effect=AssertionError('fake tablet must never call fastboot')),
              patch.object(tp, 'http_get', side_effect=lambda port, name: served[name].read_bytes())):
            code = 0
            try:
                maint.main()
            except SystemExit as exc:
                code = exc.code
        log = output.getvalue()
        (tmp / 'session-out.txt').open('a').write(log)
        if code != expect:
            print(log[-3000:])
        tp.check(code == expect, f'maint-session.py {" ".join(steps)} -> {code} (want {expect})')
        return log

    lun4 = root / 'lun4.img'

    def put(part, path):
        data = Path(path).read_bytes()
        assert len(data) == tp.LUN4[part][2], (part, len(data))
        tp.write_at(lun4, tp.LUN4[part][1], data)

    def region(part):
        return tp.sha_region(lun4, tp.LUN4[part][1], tp.LUN4[part][2])

    log = run('map')
    tp.check('the Ubuntu-era pair (macos-set-v5)' in log, 'map: the Ubuntu-era pair named (the existing path)')
    put('vendor_boot_a', CB / 'android-set/vendor_boot.img')
    put('init_boot_a', CB / 'android-set-root/init_boot-magisk-shellgrant.img')
    log = run('map', 'backup')
    tp.check('Android\'s pair with the Magisk init_boot (macos-set-v5a)' in log, 'map: Android + Magisk pair accepted and named')
    before = region('boot_a')
    run('boot-a')        # check needs the new GPT tables (test-persist's session writes them first): not this test's subject
    tp.check(region('boot_a') == common.sha(out / 'boot-test-signed.img'), 'boot-a writes boot_a with the Android pair in place')
    run('rollback', 'boot-a')
    tp.check(region('boot_a') == before, 'rollback boot-a restores the exact verified backup')
    put('init_boot_a', CB / 'android-set/init_boot.img')
    log = run('map')
    tp.check('Android\'s stock pair (android-set)' in log, 'map: Android stock pair accepted and named')
    put('init_boot_a', fixtures / 'ref/28-init_boot_a.img')   # Ubuntu init_boot + Android vendor_boot
    log = run('map', expect=3)
    tp.check('UNKNOWN' in log, 'map refuses a mixed pair (Android vendor_boot + Ubuntu init_boot)')
    log = run('boot-a', expect=3)
    tp.check('UNKNOWN' in log, 'boot-a refuses a mixed pair')
    put('init_boot_a', CB / 'android-set-root/init_boot-magisk-shellgrant.img')
    run('map')                                   # state for check (boot_a = the test macOS image)
    put('boot_a', CB / 'android-set/boot.img')
    log = run('check', expect=3)
    tp.check('boot_a holds stock Android' in log, 'check refuses while boot_a holds stock Android')
    log = run('map', expect=3)
    tp.check('boot_a holds stock Android' in log, 'map refuses while boot_a holds stock Android')
    before = region('boot_a')
    log = run('boot-a', expect=3)
    tp.check('boot_a holds stock Android' in log and region('boot_a') == before, 'boot-a refuses (boot_a untouched) while it holds Android')


def companion_pair_session(tmp):
    print('== maint-session.py companion-pair + selector boot-a + full rollback (a fake tablet)')
    fixtures = Path(os.environ.get('PIANO_TEST_PERSIST_OUT', str(common.DEVICE / 'out/persistent')))
    root, out, _, _ = tp.build_fake(tmp, fixtures)
    nas = tmp / 'nas'
    nas.mkdir()
    env = dict(FAKE_ROOT=str(root), PIANO_BACKUP_DIR=str(nas), PIANO_LOCALNET_PREFLIGHT='off')
    served = {}

    mac_boot = out / 'boot-macos-signed.img'
    mac_boot.write_bytes(b'ANDROID!' + os.urandom(common.BOOT_PARTITION_BYTES - 8))
    sel_boot = out / 'boot-selector-signed.img'
    sel_boot.write_bytes(b'ANDROID!' + maint.SELECTOR_TAG + os.urandom(common.BOOT_PARTITION_BYTES - 8 - len(maint.SELECTOR_TAG)))
    mac_sha, sel_sha = common.sha(mac_boot), common.sha(sel_boot)
    common.write_json(out / 'boot-v5.json', {
        'series': 5,
        'fd': {'sha256': 'ce' * 32, 'ram_window': common.DARWIN_WINDOW_MAX},
        'signed': {
            mac_boot.name: {'sha256': mac_sha},
            sel_boot.name: {'sha256': sel_sha},
        },
    })
    esp_rec = json.loads((out / 'esp-test.json').read_text())
    esp_rec['ram_window'] = common.DARWIN_WINDOW_MAX - 2 * tp.MiB
    common.write_json(out / 'esp-test.json', esp_rec)
    esp_sha = esp_rec['sha256']

    def receive(dev, skip, count, bs, dests, *, exclusive=False):
        disk, offset, length = tp.region(tp.fake_nodes(root), dev, skip, count, bs)
        digest = hashlib.sha256()
        with contextlib.ExitStack() as stack:
            src = stack.enter_context(disk.open('rb'))
            outputs = [stack.enter_context(path.open('xb' if exclusive else 'wb')) for path in dests]
            src.seek(offset)
            left = length
            while left and (chunk := src.read(min(left, 4 * tp.MiB))):
                nonzero = any(chunk)
                for dst in outputs:
                    if nonzero:
                        dst.write(chunk)
                    else:
                        dst.seek(len(chunk), os.SEEK_CUR)
                digest.update(chunk)
                left -= len(chunk)
            for dst in outputs:
                dst.truncate(length - left)
        return length - left, digest.hexdigest()

    def fake_fastboot(cmd, *args, **kwargs):
        if cmd != 'getvar':
            raise AssertionError(f'fake tablet must never call fastboot {cmd}')
        var = args[0]
        return f'{var}: {maint.ABL_EXPECT.get(var, "0")}'

    def run_in(session_dir, *steps, expect=0):
        base = ['maint-session.py', '--session', str(session_dir), '--esp', 'esp-test.img', '--esp-final', 'esp-test.img']
        output = io.StringIO()
        with (patch.dict(os.environ, env), patch.object(maint, 'OUT', out), patch.object(maint, 'JOB_POLL', 0.001),
              patch.object(sys, 'argv', base + list(steps)), contextlib.redirect_stdout(output),
              patch.object(maint.Session, 'shell', side_effect=lambda command, timeout=120: tp.fake_shell(command)),
              patch.object(maint.Session, 'serve', side_effect=served.update),
              patch.object(maint.Session, 'receive', side_effect=receive),
              patch.object(maint.Session, 'fastboot', side_effect=fake_fastboot),
              patch.object(tp, 'http_get', side_effect=lambda port, name: served[name].read_bytes())):
            code = 0
            try:
                maint.main()
            except SystemExit as exc:
                code = exc.code
        log = output.getvalue()
        (tmp / 'companion-session-out.txt').open('a').write(log)
        if code != expect:
            print(log[-3000:])
        tp.check(code == expect, f'maint-session.py {" ".join(steps)} -> {code} (want {expect})')
        return log

    lun0, lun4 = root / 'lun0.img', root / 'lun4.img'

    def region(part):
        return tp.sha_region(lun4, tp.LUN4[part][1], tp.LUN4[part][2])

    def snap_lun4():
        return {part: region(part) for part in ('boot_a', 'vendor_boot_a', 'init_boot_a', 'boot_b')}

    # Put the fake tablet in the installed macOS state (new GPT, ESP, signed macOS boot_a, Ubuntu-era companions).
    tp.write_at(lun0, 0, (out / 'gpt-head.bin').read_bytes())
    tp.write_at(lun0, (common.LUN0_BLOCKS - 5) * tp.B, (out / 'gpt-tail.bin').read_bytes())
    with (out / 'esp-test.img').open('rb') as src, lun0.open('r+b') as dst:
        dst.seek(common.ESP_FIRST * tp.B)
        while chunk := src.read(4 * tp.MiB):
            if any(chunk):
                dst.write(chunk)
            else:
                dst.seek(len(chunk), os.SEEK_CUR)
    tp.write_at(lun4, tp.LUN4['boot_a'][1], mac_boot.read_bytes())
    common.write_json(out / 'installed.json', {'image': esp_rec['image'], 'sha256': esp_sha, 'seed': esp_rec['seed']})
    before = snap_lun4()
    tp.check(before['boot_a'] == mac_sha and before['vendor_boot_a'] == common.VENDOR_BOOT_A_SHA256 and
             before['init_boot_a'] == common.INIT_BOOT_A_SHA256,
             'initial installed state: signed macOS boot_a + Ubuntu-era vendor_boot_a/init_boot_a')

    # Prepare valid and negative --companion-dir fixtures.
    good_dir = tmp / 'companion-v5a'
    good_dir.mkdir()
    os.symlink(CB / 'android-set/vendor_boot.img', good_dir / 'vendor_boot.img')
    os.symlink(CB / 'android-set-root/init_boot-magisk-shellgrant.img', good_dir / 'init_boot.img')
    (good_dir / 'SHA256SUMS').write_text(
        f'{"0" * 64}  boot.img\n'
        f'{common.ANDROID_INIT_BOOT_MAGISK_SHA256}  init_boot.img\n'
        f'{common.ANDROID_VENDOR_BOOT_SHA256}  vendor_boot.img\n'
    )

    tampered_dir = tmp / 'companion-tampered'
    tampered_dir.mkdir()
    os.symlink(CB / 'android-set/vendor_boot.img', tampered_dir / 'vendor_boot.img')
    os.symlink(CB / 'android-set-root/init_boot-magisk-shellgrant.img', tampered_dir / 'init_boot.img')
    bad_vb_sum = ('0' if common.ANDROID_VENDOR_BOOT_SHA256[0] != '0' else '1') + common.ANDROID_VENDOR_BOOT_SHA256[1:]
    (tampered_dir / 'SHA256SUMS').write_text(
        f'{common.ANDROID_INIT_BOOT_MAGISK_SHA256}  init_boot.img\n'
        f'{bad_vb_sum}  vendor_boot.img\n'
    )

    ubuntu_dir = tmp / 'companion-ubuntu'
    ubuntu_dir.mkdir()
    os.symlink(fixtures / 'ref/23-vendor_boot_a.img', ubuntu_dir / 'vendor_boot.img')
    os.symlink(fixtures / 'ref/28-init_boot_a.img', ubuntu_dir / 'init_boot.img')
    (ubuntu_dir / 'SHA256SUMS').write_text(
        f'{common.INIT_BOOT_A_SHA256}  init_boot.img\n'
        f'{common.VENDOR_BOOT_A_SHA256}  vendor_boot.img\n'
    )

    unknown_dir = tmp / 'companion-unknown'
    unknown_dir.mkdir()
    os.symlink(CB / 'android-set/vendor_boot.img', unknown_dir / 'vendor_boot.img')
    bad_ib = bytearray((CB / 'android-set-root/init_boot-magisk-shellgrant.img').read_bytes())
    bad_ib[0] ^= 1
    (unknown_dir / 'init_boot.img').write_bytes(bad_ib)
    bad_ib_sha = hashlib.sha256(bad_ib).hexdigest()
    (unknown_dir / 'SHA256SUMS').write_text(
        f'{bad_ib_sha}  init_boot.img\n'
        f'{common.ANDROID_VENDOR_BOOT_SHA256}  vendor_boot.img\n'
    )

    sdir = tmp / 'session-switch'
    run = lambda *args, expect=0: run_in(sdir, *args, expect=expect)  # noqa: E731

    # Negative: missing abl-check, missing --companion-dir, missing backups.
    log = run('companion-pair', '--companion-dir', str(good_dir), expect=3)
    tp.check('run abl-check' in log and snap_lun4() == before, 'companion-pair refuses before abl-check (LUN 4 untouched)')
    run('abl-check', 'map')
    log = run('companion-pair', expect=3)
    tp.check('--companion-dir' in log and snap_lun4() == before, 'companion-pair refuses missing --companion-dir')
    log = run('companion-pair', '--companion-dir', str(good_dir), expect=3)
    tp.check('no verified NAS backup' in log and snap_lun4() == before, 'companion-pair refuses missing backups')

    # Take fresh verified backups of all LUN 4 partitions + GPT + ESP.
    run('backup')
    state_after_backup = json.loads((sdir / 'state.json').read_text())

    # Negative: selector boot-a still refuses Ubuntu-era companions before companion-pair.
    log = run('boot-a', '--boot-image', sel_boot.name, '--selector-r1', sel_sha, esp_sha, expect=3)
    tp.check('Android vendor_boot_a' in log and snap_lun4() == before, 'selector boot-a refuses while Ubuntu-era companions are live')

    # Negative: tampered SHA256SUMS, Ubuntu-era companion dir, unknown companion hash.
    log = run('companion-pair', '--companion-dir', str(tampered_dir), expect=3)
    tp.check('matches SHA256SUMS' in log and snap_lun4() == before, 'companion-pair refuses tampered SHA256SUMS')
    log = run('companion-pair', '--companion-dir', str(ubuntu_dir), expect=3)
    tp.check('known Android companion pair' in log and snap_lun4() == before, 'companion-pair refuses non-Android (Ubuntu-era) pair')
    log = run('companion-pair', '--companion-dir', str(unknown_dir), expect=3)
    tp.check('known Android companion pair' in log and snap_lun4() == before, 'companion-pair refuses unknown companion hash')

    # Dry-run validates without writing.
    log = run('--dry-run', 'companion-pair', '--companion-dir', str(good_dir))
    tp.check('would stop a real run' not in log and snap_lun4() == before, 'dry-run companion-pair is clean and writes nothing')

    # Positive: write companion pair (init_boot_a first, vendor_boot_a second).
    log = run('companion-pair', '--companion-dir', str(good_dir))
    after_cp = snap_lun4()
    tp.check(after_cp['init_boot_a'] == common.ANDROID_INIT_BOOT_MAGISK_SHA256, 'companion-pair wrote exact Magisk init_boot_a')
    tp.check(after_cp['vendor_boot_a'] == common.ANDROID_VENDOR_BOOT_SHA256, 'companion-pair wrote exact Android vendor_boot_a')
    tp.check(after_cp['boot_a'] == before['boot_a'] and after_cp['boot_b'] == before['boot_b'],
             'companion-pair left boot_a and boot_b untouched')
    tp.check(log.index('init_boot.img ->') < log.index('vendor_boot.img ->'), 'companion-pair writes init_boot_a before vendor_boot_a')
    state_cp = json.loads((sdir / 'state.json').read_text())
    tp.check(state_cp.get('init_boot_a_written') == common.ANDROID_INIT_BOOT_MAGISK_SHA256 and
             state_cp.get('vendor_boot_a_written') == common.ANDROID_VENDOR_BOOT_SHA256,
             'companion-pair recorded verified written companion SHA-256 values')
    tp.check(state_cp['backups'] == state_after_backup['backups'], 'companion-pair kept original backup receipts untouched')

    # Positive: idempotent re-run skips writes and keeps original backups untouched.
    log = run('companion-pair', '--companion-dir', str(good_dir))
    tp.check('skipping write' in log and '  WRITE ' not in log and snap_lun4() == after_cp and
             json.loads((sdir / 'state.json').read_text())['backups'] == state_after_backup['backups'],
             'companion-pair re-run is idempotent and preserves original backup receipts')

    # Positive: subsequent backup keeps pre-write originals as rollback sources.
    run('backup')
    tp.check(json.loads((sdir / 'state.json').read_text())['backups'] == state_after_backup['backups'],
             'backup after companion-pair keeps original companion backups as rollback sources')

    # Positive: selector boot-a + check succeed with companion-pair in place, boot_b untouched.
    run('boot-a', 'check', '--boot-image', sel_boot.name, '--selector-r1', sel_sha, esp_sha)
    after_sel = snap_lun4()
    tp.check(after_sel['boot_a'] == sel_sha and after_sel['vendor_boot_a'] == common.ANDROID_VENDOR_BOOT_SHA256 and
             after_sel['init_boot_a'] == common.ANDROID_INIT_BOOT_MAGISK_SHA256 and after_sel['boot_b'] == before['boot_b'],
             'selector boot-a + check succeed; boot_b remains untouched')

    # Positive: full rollback (rollback boot-a + rollback companion-pair + check) restores all 3 partitions byte-for-byte.
    run('rollback', 'boot-a', '--boot-image', sel_boot.name)
    run('rollback', 'companion-pair')
    run('check')
    restored = snap_lun4()
    for part in ('boot_a', 'vendor_boot_a', 'init_boot_a', 'boot_b'):
        tp.check(restored[part] == before[part], f'after full rollback: {part} restored byte-for-byte')
    state_end = json.loads((sdir / 'state.json').read_text())
    tp.check(state_end.get('boot_a_written') is None and state_end.get('vendor_boot_a_written') is None and
             state_end.get('init_boot_a_written') is None and state_end.get('selector_write_sha256') is None and
             state_end.get('vendor_boot_a_sha256') == before['vendor_boot_a'] and
             state_end.get('init_boot_a_sha256') == before['init_boot_a'],
             'after full rollback: written flags cleared and original companion SHA-256 values restored in state')


def main():
    unit()
    for fn in (session, companion_pair_session):
        tmp = Path(tempfile.mkdtemp(prefix='piano-switch-pair-'))
        try:
            fn(tmp)
        finally:
            shutil.rmtree(tmp, ignore_errors=True)
    print(f'\n{"PASS" if not failures else "FAIL"}: {len(failures)} failure(s)')
    sys.exit(1 if failures else 0)


if __name__ == '__main__':
    main()
