"""Bake and verify the signed camera package on an offline pool's Data volume."""

import argparse
from contextlib import contextmanager
import importlib.util
import json
import os
from pathlib import Path
import plistlib
import stat
import subprocess
from tempfile import TemporaryDirectory


def load(name):
    path = Path(__file__).resolve().parents[1] / 'camera' / 'extension' / (name + '.py')
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


bake = load('bake-sysext')
package = load('package-camera')
APPS = ('PianoCamera.app', 'PianoCameraCapture.app')
UNIT = 'piano-camera-apps'
MANIFEST = 'private/var/piano/userland/manifest.tsv'


def disk_plist(*args):
    return plistlib.loads(subprocess.check_output(args, timeout=90))


@contextmanager
def data_volume(raw, data_uuid=None, *, writable=False):
    """Select Data from the host image by UUID, with real ownership visible."""
    raw = raw.resolve()
    if not raw.is_file():
        raise SystemExit('camera seed: expected a regular offline pool image')
    if any(Path(image['image-path']).resolve() == raw
           for image in disk_plist('hdiutil', 'info', '-plist')['images'] if image.get('image-path')):
        raise SystemExit('camera seed: detach the pool image before staging or packing')
    with TemporaryDirectory(prefix='piano-pool-mount-') as tmp:
        mount_root = Path(tmp).resolve()
        mode = ['-nomount'] if writable else ['-readonly', '-mountroot', str(mount_root)]
        attached = disk_plist('hdiutil', 'attach', '-owners', 'on', '-nobrowse',
                              '-imagekey', 'diskimage-class=CRawDiskImage',
                              *mode, '-plist', str(raw))['system-entities']
        whole = attached[0]['dev-entry']
        try:
            devices = {entry['dev-entry'].removeprefix('/dev/') for entry in attached}
            containers = disk_plist('diskutil', 'apfs', 'list', '-plist')['Containers']
            volumes = [volume for container in containers
                       if {p['DeviceIdentifier'] for p in container['PhysicalStores']} == {whole.removeprefix('/dev/')}
                       for volume in container['Volumes'] if volume['DeviceIdentifier'] in devices]
            matches = [v for v in volumes if
                       (v['APFSVolumeUUID'].upper() == data_uuid.upper() if data_uuid else
                        v['Name'] == 'Data' or 'Data' in v['Roles'] or v['Name'].startswith('PianoPool-'))]
            if len(matches) != 1:
                raise SystemExit('camera seed: cannot identify a unique Data volume in the pool image')
            data = matches[0]
            device = '/dev/' + data['DeviceIdentifier']
            if writable:
                mount = mount_root
                subprocess.run(('/sbin/mount_apfs', '-o', 'owners,nobrowse', device, str(mount)),
                               check=True, timeout=90, stdout=subprocess.DEVNULL)
            else:
                mount = next((Path(e['mount-point']) for e in attached
                              if e['dev-entry'] == device and e.get('mount-point')), None)
                if mount is None or mount.parent != mount_root:
                    raise SystemExit('camera seed: Data did not mount under the temporary directory')
            mounted = disk_plist('diskutil', 'info', '-plist', str(mount))
            if (not os.path.ismount(mount) or mounted.get('MountPoint') != str(mount)
                    or mounted.get('VolumeUUID') != data['APFSVolumeUUID']
                    or mounted.get('WritableVolume') != writable or not mounted.get('GlobalPermissionsEnabled')):
                raise SystemExit('camera seed: unexpected Data mount or ownership is disabled')
            yield mount
        finally:
            subprocess.run(('hdiutil', 'detach', whole), check=True, timeout=90, stdout=subprocess.DEVNULL)


def prepare(mount, approval):
    """Use the final signed package after userland staging, at its boot-time path."""
    applications = mount / 'Applications'
    manifest = mount / MANIFEST
    if any(path.is_symlink() for path in (manifest, *manifest.parents) if path.is_relative_to(mount)):
        raise SystemExit('camera seed: symlink in the staged userland manifest path')
    rows = []
    if manifest.is_file():
        rows = [line.split('\t') for line in manifest.read_text().splitlines()
                if line.startswith(UNIT + '\t')]
    has_apps = any(os.path.lexists(applications / app) for app in APPS)
    if not approval and not os.environ.get('PIANO_CAMERA_PACKAGE') and not has_apps and not any(
            row[2:3] != ['0'] for row in rows):
        return None
    if not approval:
        raise SystemExit('camera package enabled: supply --camera-approval or PIANO_CAMERA_APPROVAL')

    paths = [applications / app for app in APPS]
    if applications.is_symlink() or any(not path.is_dir() or path.is_symlink() for path in paths):
        raise SystemExit('camera package enabled: stage both signed apps in Data:/Applications before packing')
    actual = {}
    for app in paths:
        for path in app.rglob('*'):
            if path.is_symlink() or not (path.is_file() or path.is_dir()):
                raise SystemExit(f'unsupported camera package entry: {path.relative_to(mount)}')
            if path.is_file():
                actual['/' + path.relative_to(mount).as_posix()] = bake.digest(path.read_bytes())
    if rows:
        expected = {}
        for row in rows:
            if len(row) != 10 or row[1] != 'file' or row[2] != '1' or row[8] in expected:
                raise SystemExit('invalid enabled camera row in the staged userland manifest')
            expected[row[8]] = row[6]
        if actual != expected:
            raise SystemExit('camera package bytes differ from the staged userland manifest')

    executables = package.verify_package(applications)
    try:
        return bake.prepare(approval, applications, {'executables': executables})
    except OSError as error:
        raise SystemExit(f'camera approval: {error}') from None


def empty_registration(mount):
    root = mount / bake.ROOT.lstrip('/')
    if root.parent.is_symlink() or not root.parent.is_dir():
        raise SystemExit('camera seed: expected a real Library directory in Data')
    return not root.is_symlink() and (not root.exists() or (root.is_dir() and not any(root.iterdir())))


def verify(mount, prepared):
    """Read back the exact database, captured modes, ownership and signed bundle files."""
    expected = prepared['modes'] | {path: mode for path, (_, mode) in prepared['tree'].items()}
    root = mount / bake.ROOT.lstrip('/')
    if (root.parent.is_symlink() or root.is_symlink() or not root.is_dir() or
            {'/' + p.relative_to(mount).as_posix() for p in root.rglob('*')} != set(expected) - {bake.ROOT}):
        raise SystemExit('camera seed: staged registration tree is missing or differs from the approval')
    for path, mode in expected.items():
        dest = mount / path.lstrip('/')
        info = dest.lstat()
        kind = stat.S_ISREG if path in prepared['tree'] else stat.S_ISDIR
        if not kind(info.st_mode) or (info.st_uid, info.st_gid, stat.S_IMODE(info.st_mode)) != (0, 0, mode):
            raise SystemExit(f'camera seed: {path} must be root:wheel with mode {mode:04o}')
        if path in prepared['tree'] and dest.read_bytes() != prepared['tree'][path][0]:
            raise SystemExit(f'camera seed: {path} differs from the signed package or approval')
    return prepared['record']


def seed(mount, prepared):
    """Write only into the caller's disposable, ownership-enabled Data image."""
    root = mount / bake.ROOT.lstrip('/')
    if not empty_registration(mount):
        raise SystemExit('camera seed: expected an empty SystemExtensions tree in a fresh Data volume')
    bake.seed(mount, prepared)
    # The pack lane runs as root on an ownership-enabled mount. A pre-existing
    # SystemExtensions directory can have been created by a noowners stage.
    os.chown(root, 0, 0)
    return verify(mount, prepared)


def stage_image(raw, approval, data_uuid=None):
    """Stage on a disposable image after userland and before its read-only pack gate."""
    with data_volume(raw, data_uuid) as mount:
        prepared = prepare(mount, approval)
        if prepared is None:
            return None
        if not empty_registration(mount):
            return verify(mount, prepared)
    if os.geteuid() != 0:
        raise SystemExit('camera seed: stage the copied pool as root to persist root:wheel ownership')
    with data_volume(raw, data_uuid, writable=True) as mount:
        return seed(mount, prepare(mount, approval))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('raw', type=Path, help='a disposable, detached copy of the raw pool image')
    parser.add_argument('--data-uuid', help='require this Data volume UUID')
    parser.add_argument('--camera-approval', type=Path, default=os.environ.get('PIANO_CAMERA_APPROVAL') or None)
    args = parser.parse_args()
    print(json.dumps(stage_image(args.raw.resolve(), args.camera_approval, args.data_uuid), indent=2))
