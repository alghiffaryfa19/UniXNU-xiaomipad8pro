"""Bake and verify the signed camera package on an offline pool's Data volume."""

import importlib.util
import os
from pathlib import Path
import stat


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


def prepare(mount, approval):
    """Use the final signed package after userland staging, at its boot-time path."""
    applications = mount / 'Applications'
    manifest = mount / MANIFEST
    rows = []
    if manifest.is_file():
        rows = [line.split('\t') for line in manifest.read_text().splitlines()
                if line.startswith(UNIT + '\t')]
    has_apps = any(os.path.lexists(applications / app) for app in APPS)
    if not approval and not has_apps and not any(row[2:3] != ['0'] for row in rows):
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
    return bake.prepare(approval, applications, {'executables': executables})


def verify(mount, prepared):
    """Read back the exact database, captured modes, ownership and signed bundle files."""
    expected = prepared['modes'] | {path: mode for path, (_, mode) in prepared['tree'].items()}
    root = mount / bake.ROOT.lstrip('/')
    if (root.is_symlink() or not root.is_dir() or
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
    if (root.is_symlink() or (root.exists() and (not root.is_dir() or any(root.iterdir())))
            or (root.parent.is_symlink() or not root.parent.is_dir())):
        raise SystemExit('camera seed: expected an empty SystemExtensions tree in a fresh Data volume')
    bake.seed(mount, prepared)
    # The pack lane runs as root on an ownership-enabled mount. A pre-existing
    # SystemExtensions directory can have been created by a noowners stage.
    os.chown(root, 0, 0)
    return verify(mount, prepared)
