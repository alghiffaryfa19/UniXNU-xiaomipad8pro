#!/usr/bin/env python3
"""Exercise the camera pack gate and inspect a real pack on a restored APFS image."""
import argparse
from contextlib import nullcontext
import hashlib
import json
import os
from pathlib import Path
import plistlib
import shutil
import sys
from tempfile import TemporaryDirectory
from unittest.mock import patch

import camera_seed
import pack_store


def refuse(action, message):
    try:
        action()
    except SystemExit as error:
        assert message in str(error), str(error)
    else:
        raise AssertionError(f'expected refusal: {message}')


def check_gate():
    fixture = camera_seed.load('test-bake-sysext').fixture
    with TemporaryDirectory() as directory:
        work = Path(directory)
        capture, apps, _, package = fixture(work)
        mount = work / 'Data'
        mount.mkdir()
        raw = work / 'pool.img'
        raw.touch()
        out = work / 'pack'
        manifest = mount / camera_seed.MANIFEST
        manifest.parent.mkdir(parents=True)
        manifest.write_text('piano-camera-apps\tfile\t0\n')
        with patch.dict('os.environ', {'PIANO_CAMERA_PACKAGE': '', 'PIANO_CAMERA_APPROVAL': ''}), \
                patch.object(camera_seed, 'data_volume', side_effect=lambda *_: nullcontext(mount)):
            with pack_store.checked_image(raw, out, None, None) as (_, _, record):
                assert record is None
            manifest.write_text('piano-camera-apps\tfile\t1\n')
            with patch.dict('os.environ', {'PIANO_TEST_NO_REAL_DEVICE': '1'}):
                with pack_store.checked_image(raw, out, None, None) as (_, _, record):
                    assert record is None
                raw.write_bytes(bytes(32) + b'NXSB')
                refuse(lambda: list_checked_image(raw, out), 'camera package enabled')
            raw.write_bytes(b'')
            argv = ['pack_store.py', str(raw), str(out), '--profile', 'fixture.json']
            geo = {'logical': 0}
            with patch.object(sys, 'argv', argv), patch.object(pack_store, 'geometry_of', return_value=geo):
                refuse(pack_store.main, 'camera package enabled')
                assert not out.exists()
            refuse(lambda: camera_seed.prepare(mount, capture), 'stage both signed apps')
            manifest.unlink()
            apps.rename(mount / 'Applications')
            (mount / 'Applications/PianoCameraCapture.app').mkdir()
            (mount / 'Library').mkdir()
            with patch.object(camera_seed.package, 'verify_package', return_value=package['executables']), \
                    patch.object(pack_store.os, 'geteuid', return_value=501):
                argv += ['--camera-approval', str(capture)]
                with patch.object(sys, 'argv', argv), patch.object(pack_store, 'geometry_of', return_value=geo):
                    refuse(pack_store.main, 'registration is missing')
                    assert not out.exists()
                prepared = camera_seed.prepare(mount, capture)
                camera_seed.bake.seed(mount, prepared)
                db = mount / 'Library/SystemExtensions/db.plist'
                db.chmod(0o600)
                refuse(lambda: camera_seed.verify(mount, prepared), 'must be root:wheel')
    print('PASS disabled camera, enabled manifest, missing signed apps, missing database, and wrong metadata')


def check_copy():
    with TemporaryDirectory() as directory:
        work = Path(directory)
        raw = work / 'pool.img'
        raw.write_bytes(b'unmodified input')
        mount = work / 'Data'
        approval = work / 'capture'
        out = work / 'pack'
        record = {'database_sha256': 'fixture'}

        def copy(command, **kwargs):
            shutil.copyfile(command[-2], command[-1])

        with patch.object(camera_seed, 'data_volume', return_value=nullcontext(mount)), \
                patch.object(camera_seed, 'prepare', return_value={'record': record}), \
                patch.object(camera_seed, 'empty_registration', return_value=True), \
                patch.object(camera_seed, 'stage_image') as stage, \
                patch.object(camera_seed, 'verify', return_value=record), \
                patch.object(pack_store.subprocess, 'run', side_effect=copy), \
                patch.object(pack_store.os, 'geteuid', return_value=0):
            with pack_store.checked_image(raw, out, approval, None) as (image, checked, result):
                assert image != raw and image.read_bytes() == raw.read_bytes()
                assert checked == pack_store.image_state(image.stat()) and result == record
                stage.assert_called_once_with(image, approval, None)
            assert not image.exists() and raw.read_bytes() == b'unmodified input'
    print('PASS fresh bake selected on a disposable copy with the original retained')


def list_checked_image(raw, out):
    with pack_store.checked_image(raw, out, None, None):
        pass


def check_archive(pack, restored, approval, data_uuid):
    receipt = json.loads((pack / 'receipt.json').read_text())
    expected = receipt['camera_approval']
    assert expected and receipt['raw_sha256'] == receipt['round_trip_sha256']
    for name in (pack_store.SEED, pack_store.HEAD, pack_store.RUNS, pack_store.HEADER):
        assert pack_store.hash_file(pack / name) == receipt['files'][name]['sha256']
    total = 0
    stream_hash = hashlib.sha256()
    fd = os.open(restored, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, 'wb') as image, (pack / pack_store.STREAM).open('rb') as stream:
        image.truncate(receipt['logical_bytes'])
        for line in (pack / pack_store.RUNS).read_text().splitlines():
            source, dest, count = map(int, line.split())
            assert source == dest and dest >= receipt['data_lba']
            image.seek((dest - receipt['data_lba']) * pack_store.PAGE)
            remaining = count * pack_store.PAGE
            while remaining:
                data = stream.read(min(remaining, pack_store.CHUNK))
                assert data, 'short packed page stream'
                stream_hash.update(data)
                image.write(data)
                remaining -= len(data)
            total += count
        assert not stream.read(1) and total == receipt['stream_pages']
        assert stream_hash.hexdigest() == receipt['files'][pack_store.STREAM]['sha256']

    with camera_seed.data_volume(restored, data_uuid) as mount:
        prepared = camera_seed.prepare(mount, approval)
        assert camera_seed.verify(mount, prepared) == expected
        db = plistlib.loads((mount / 'Library/SystemExtensions/db.plist').read_bytes())
        entry, = db['extensions']
        assert entry['state'] == 'activated_enabled'
        assert entry['identifier'] == camera_seed.bake.EXT and entry['teamID'] == camera_seed.bake.TEAM
        assert entry['stagedBundleURL']['relative'].rstrip('/') == 'file://' + expected['staged_path']
        assert set(entry['stagedCdhashes']) == {expected['staged_cdhash']}
        for path in sorted(prepared['modes'].keys() | prepared['tree'].keys()):
            info = (mount / path.lstrip('/')).lstat()
            print(f'{info.st_uid}:{info.st_gid} {info.st_mode & 0o7777:04o} {path}')
    print('PASS reconstructed pack Data volume has the approved database and signed, root:wheel staged bundle')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--pack', type=Path)
    parser.add_argument('--restored', type=Path)
    parser.add_argument('--camera-approval', type=Path)
    parser.add_argument('--data-uuid')
    args = parser.parse_args()
    check_gate()
    check_copy()
    if args.pack or args.restored or args.camera_approval:
        if not (args.pack and args.restored and args.camera_approval):
            parser.error('--pack, --restored and --camera-approval are required together')
        check_archive(args.pack, args.restored, args.camera_approval, args.data_uuid)


if __name__ == '__main__':
    main()
