#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Origin: the stage decomposition follows yzddmr6/onepluspad-2pro-macos tools/build (kernel.py, drivers.py,
# collection.py, volumes.py) and image/ (apfs_vm.py, assemble_root.py, write_root.py), all BSD-2-Clause-Patent;
# the stage graph, the stamps and the dry-run plans are this repository's (tooling/build/content_hash.py).
"""The Linux (x86_64 + Docker) build orchestrator: plan or run every stage of the piano 27.3 line without
a Mac, skipping stages whose content-hash stamp is still fresh.

    build_linux.py build --stage preflight|sdk|kernel|kexts|kc|adt|apfs|trust|esp|all
                         --inputs DIR --output DIR [--panel boe|csot] [--hw-serial 8HEX]
                         [--unique-chip-id HEX] [--systemos-uuid UUID] [--root-volume-uuid UUID]
                         [--trust-bundle FILE] [--data-seed FILE] [--dry-run] [--force] [--json]

    build_linux.py verify-file FILE SHA256            (step helper: refuse anything but the pinned digest)
    build_linux.py assemble-root MANIFEST_DIR OUT     (the SHNGROOT windows into OUT, OUT.json write plan)
    build_linux.py make-trust STREAM... --base FILE --out FILE   (the inventory streams' trust bundle + gate)
    build_linux.py sign BUNDLE --key FILE [--entitlements PLIST] (rcodesign bundle signing, Linux codesign)

Stage graph: preflight -> sdk -> kernel -> kexts -> kc -> adt -> apfs -> trust -> esp (adt is independent,
esp takes the collection, the ADT and the trust cache). kernel/kexts/kc wire tooling/linux-build/darwin_ld.py's
Darling ld-classic link service for the XNU link (-B shim, tooling/kernel/native-make.sh); the native kexts
compile relocatable objects and the kc relink is pure Python, so they need no linker. --dry-run plans on any
host: the exact argv of every step, the linker runtime command and the stamps' freshness, nothing executed.
K27_* and PIANO_* environment variables pass through to the containers unchanged (the pinned-input contract
of tooling/kernel/build-kernel.py). Steps are never run on macOS: the live stages need Docker and, for the
APFS helper VM, /dev/kvm on Linux.
"""
import argparse
import hashlib
import json
import os
import shlex
import shutil
import subprocess
import sys
import tomllib
from dataclasses import dataclass, field
from pathlib import Path

TOOLING = Path(__file__).resolve().parent
REPO = TOOLING.parents[1]
sys.path.insert(0, str(REPO / 'tooling' / 'build'))
sys.path.insert(0, str(TOOLING))
import apfs_vm  # noqa: E402
import content_hash  # noqa: E402
import darwin_ld  # noqa: E402

PIN = tomllib.loads((REPO / 'pins/linux-build.lock.toml').read_text())
STAGES = ('preflight', 'sdk', 'kernel', 'kexts', 'kc', 'adt', 'apfs', 'trust', 'esp')
# adt is independent of the collection; the ESP takes the collection, the ADT and the trust cache; the
# single-pool APFS images take the collection (the SystemOS window carries it).
DEPENDS = {
    'preflight': (), 'sdk': (), 'kernel': ('sdk',), 'kexts': ('sdk',), 'kc': ('kernel', 'kexts'),
    'adt': (), 'apfs': ('kc',), 'trust': ('apfs',), 'esp': ('kc', 'adt', 'trust'),
}
PANELS = ('boe', 'csot')
# Environment prefixes passed through to every container (the pinned-input contract lives there).
ENV_PASS = ('K27_', 'PIANO_', 'JOBS')
# The explicit toolchain variables passed through beside them: the builder needs LD_CLASSIC pointed at
# the socket shim (its digest is verified against LD_CLASSIC_SHA256) and the Apple tool discovery env.
TOOLCHAIN_ENV = ('DEVELOPER_DIR', 'SDKROOT', 'LLVM_BIN', 'LD_CLASSIC', 'LD_CLASSIC_SHA256')
KIT_TAG = PIN['container']['image']
DARLING_TAG = PIN['darling']['image']
SOCK_MARK = '@LDSOCK@'
MIB = 1 << 20


class PlanError(Exception):
    pass


@dataclass
class Step:
    """One command of a stage plan: argv with optional @LDSOCK@ placeholders, extra env, working dir;
    sock marks the steps that need the link-request socket (they run inside darwin_ld.linker)."""
    argv: list
    desc: str = ''
    env: dict = field(default_factory=dict)
    cwd: Path = None
    sock: bool = False

    def display(self, sockdir=None):
        argv = [str(a).replace(SOCK_MARK, sockdir or SOCK_MARK) for a in self.argv]
        prefix = ''
        if self.env:
            prefix = ' '.join(f'{k}={v}' for k, v in sorted(self.env.items())) + ' '
        if self.cwd is not None:
            prefix += f'(cd {self.cwd}) '
        return prefix + shlex.join(argv)


@dataclass
class Settings:
    inputs: Path
    output: Path
    panel: str = ''
    hw_serial: str = ''
    unique_chip_id: str = ''
    systemos_uuid: str = ''
    root_volume_uuid: str = ''
    trust_bundle: Path = None
    data_seed: Path = None
    force: bool = False
    jobs: str = ''
    dry_run: bool = False


def resolve(stage):
    """The stage and its dependencies, in run order."""
    order, seen = [], set()

    def visit(name):
        if name in seen:
            return
        seen.add(name)
        for dep in DEPENDS[name]:
            visit(dep)
        order.append(name)

    if stage == 'all':
        for name in STAGES:
            visit(name)
    else:
        visit(stage)
    return order


def check_settings(args):
    """The parsed options into a Settings; every problem at once, before any plan exists."""
    problems = []
    if args.panel and args.panel not in PANELS:
        problems.append(f'--panel must be one of {", ".join(PANELS)}')
    if args.hw_serial:
        serial = args.hw_serial.strip().lower()
        if len(serial) != 8 or any(c not in '0123456789abcdef' for c in serial):
            problems.append('--hw-serial must be exactly 8 hex digits (the ABL fastboot serial)')
        args.hw_serial = serial
    if args.unique_chip_id:
        chip = args.unique_chip_id.strip().lower()
        if len(chip) != 16 or any(c not in '0123456789abcdef' for c in chip):
            problems.append('--unique-chip-id must be exactly 16 hex digits')
        args.unique_chip_id = chip
    inputs, output = Path(args.inputs or ''), Path(args.output or '')
    if not args.json:
        if not args.inputs:
            problems.append('--inputs is required (the Apple downloads and the private inputs live there)')
        elif not inputs.is_dir():
            problems.append(f'inputs directory not found: {inputs}')
        if not args.output:
            problems.append('--output is required (the build tree)')
    if problems:
        raise PlanError('; '.join(problems))
    return Settings(inputs=inputs, output=output, panel=args.panel or '', hw_serial=args.hw_serial or '',
                    unique_chip_id=args.unique_chip_id or '', systemos_uuid=args.systemos_uuid or '',
                    root_volume_uuid=args.root_volume_uuid or '', trust_bundle=args.trust_bundle,
                    data_seed=args.data_seed, force=args.force, jobs=os.environ.get('JOBS', ''),
                    dry_run=args.dry_run)


def stamp_args(settings, stage):
    """The build args that participate in a stage's freshness."""
    parts = [stage]
    if stage in ('adt', 'esp'):
        parts += [f'panel={settings.panel}' if settings.panel else 'panel=',
                  f'hw-serial={settings.hw_serial}' if settings.hw_serial else 'hw-serial=']
    if stage == 'adt':
        parts += [f'unique-chip-id={settings.unique_chip_id}' if settings.unique_chip_id
                  else 'unique-chip-id=']
    if stage in ('adt', 'apfs', 'esp'):
        parts += [f'systemos-uuid={settings.systemos_uuid}' if settings.systemos_uuid else 'systemos-uuid=',
                  f'root-uuid={settings.root_volume_uuid}' if settings.root_volume_uuid else 'root-uuid=']
    parts.append(f'container={KIT_TAG}')
    return parts


def stamp_env(settings, stage):
    """The passed-through environment values that participate in the stage's freshness: every effective
    K27_*/PIANO_*/JOBS and toolchain variable (a changed LD_CLASSIC or JOBS stales the stages)."""
    return sorted(pass_env())


def stage_target(settings, stage):
    out = settings.output
    return {
        'sdk': settings.inputs / 'iPhoneOS26.5.sdk' / 'SDKSettings.json',
        'kernel': out / 'kernel' / 'kernel.macho',
        'kexts': out / 'native-kexts' / 'manifest.txt',
        'kc': out / 'kc' / 'kc.bin',
        'adt': out / 'adt' / ('piano-k273.adt' if not settings.panel else f'piano-k273-{settings.panel}.adt'),
        'apfs': out / 'apfs' / 'root.img',
        'trust': out / 'trust' / 'kernel.macho.trustcache',
        'esp': out / 'esp' / 'esp.img',
    }.get(stage)


STAMP_INPUTS = {
    'sdk': lambda s: ['pins/linux-build.lock.toml', 'tooling/linux-build/apple-sdk'],
    'kernel': lambda s: ['pins/linux-build.lock.toml', 'tooling/linux-build/Dockerfile',
                         'tooling/linux-build/darwin_ld.py', 'tooling/kernel/build-kernel.py',
                         'tooling/kernel/k27-source.py', 'tooling/kernel/native-make.sh'],
    'kexts': lambda s: ['configs/k27-native-kexts.txt', *kext_source_specs()],
    'kc': lambda s: ['pins/linux-build.lock.toml', 'tooling/kc', 'tooling/k273/compact-kc-linkedit.py',
                     *kc_product_specs(s)],
    'adt': lambda s: ['dts/piano.dts', 'configs/k273-adt.toml', 'tooling/adt/make-piano-adt.py'],
    'apfs': lambda s: ['pins/linux-build.lock.toml', 'tooling/linux-build/apfs_vm.py',
                       'tooling/linux-build/patches', 'tooling/native/make-root-manifest.py',
                       'tooling/k273/systemos-shims', *apfs_artifact_specs(s)],
    'trust': lambda s: ['tooling/linux-build/trust_gate.py', 'tooling/linux-build/macho_inventory.c',
                        *trust_artifact_specs(s)],
    'esp': lambda s: ['tooling/bootimg', *esp_artifact_specs(s)],
}


def kext_source_specs():
    """The kexts stage's actual driver sources: the whole tooling/k27 build tree (the per-driver
    build-native-*.sh scripts and the descriptors) and the package/ driver sources it compiles."""
    return ['tooling/k27', 'package']


def kc_product_specs(settings):
    """The KC stage's consumed products: the linked kernel, the kext objects and the pinned base
    collection (a rebuilt kernel, a rebuilt kext set or a different base must stale the KC)."""
    return [str(settings.output / 'kernel' / 'kernel.macho'), str(settings.output / 'native-kexts'),
            str(settings.inputs / 'apple/26C5035r/kernelcache.release.mac17j')]


def apfs_artifact_specs(settings):
    """The apfs stage's consumed artifacts: the collection, the Apple images and the private Data seed
    when one is given."""
    specs = [str(settings.output / 'kc' / 'kc.bin')]
    for name in ('OS.dmg', 'SystemOS.cryptex.dmg', 'App.cryptex.dmg'):
        specs.append(str(settings.inputs / 'apple/26C5035r' / name))
    if settings.data_seed is not None:
        specs.append(str(settings.data_seed))
    return specs


def trust_artifact_specs(settings):
    """The trust stage's consumed artifacts: the scanned images (the SystemOS window, the OS window and
    the Data seed) and the private base bundle."""
    specs = [str(settings.output / 'apfs' / 'systemos.img'),
             str(settings.inputs / 'apple/26C5035r/OS.dmg'),
             str(settings.output / 'apfs' / 'data.img')]
    if settings.trust_bundle is not None:
        specs.append(str(settings.trust_bundle))
    return specs


def esp_artifact_specs(settings):
    """The esp stage's consumed artifacts: the collection, the trust cache and the ADT."""
    return [str(settings.output / 'kc' / 'kc.bin'),
            str(settings.output / 'trust' / 'kernel.macho.trustcache'),
            str(stage_target(settings, 'adt'))]


def extra_inputs(settings, stage):
    """Stage inputs found in the tree at plan time (the user-supplied archives)."""
    if stage == 'sdk':
        return sorted(str(p) for p in settings.inputs.glob('*.xip'))
    return []


def is_fresh(settings, stage):
    target = stage_target(settings, stage)
    if target is None or not content_hash.read_stamp(target):
        return False, ['no stamp recorded']
    return content_hash.is_fresh(target, root=REPO, inputs=STAMP_INPUTS[stage](settings) + extra_inputs(settings, stage),
                                 args=stamp_args(settings, stage), env=stamp_env(settings, stage))


def record_stamp(settings, stage):
    target = stage_target(settings, stage)
    if target is None:
        return
    content_hash.record(target, root=REPO, inputs=STAMP_INPUTS[stage](settings) + extra_inputs(settings, stage),
                        args=stamp_args(settings, stage), env=stamp_env(settings, stage))


def container_tag():
    """The kit image tag: the preflight's contract, the Dockerfile's first 16 SHA-256 hex digits."""
    recipe = REPO / 'tooling/linux-build/Dockerfile'
    want = hashlib.sha256(recipe.read_bytes()).hexdigest()[:16]
    if not KIT_TAG.endswith(':' + want):
        raise PlanError(f'pins/linux-build.lock.toml [container] image must end in :{want}, the start of '
                        f'the SHA-256 of tooling/linux-build/Dockerfile')
    return KIT_TAG


def pass_env():
    """The K27_*/PIANO_*/JOBS variables the containers inherit (the pinned-input contract), plus the
    explicit toolchain variables (LD_CLASSIC, DEVELOPER_DIR, LLVM_BIN, SDKROOT)."""
    return {k: v for k, v in os.environ.items()
            if (k.startswith(ENV_PASS) or k in TOOLCHAIN_ENV) and v is not None
            and k != 'PIANO_HW_SERIAL'}


def darling_dockerfile(tag):
    """The Darling linker image recipe: the pinned deb set into the kit image, a builder home."""
    return f"""# Generated by tooling/linux-build/build_linux.py from pins/linux-build.lock.toml [darling] (do not edit:
# regenerate with build_linux.py build --stage kernel). The ld-classic host of darwin_ld.linker().
FROM {tag}
COPY debs/*.deb /tmp/
RUN dpkg -i /tmp/*.deb && rm -rf /tmp/*.deb
ENV HOME=/home/builder
WORKDIR /build
"""


def apple_clt(settings):
    """The pinned Command Line Tools package (optional input), or a plan error naming the download."""
    name = next(e for e in PIN['apple_input'] if e.get('name') == 'cltools')
    package = settings.inputs / name['filename']
    if not package.is_file():
        raise PlanError(f'{package} missing: download {name["url"]} (Apple Developer sign-in); '
                        'ld-classic is extracted from it')
    return package


def expect(settings, *names):
    """A file in the inputs directory, or a plan error naming the pinned download."""
    found = []
    for name in names:
        path = settings.inputs / name
        if not path.is_file():
            raise PlanError(f'{path} missing: an earlier stage or the pinned download provides it')
        found.append(path)
    return found


# ---- stage builders: each returns (steps, linker_needed); the target lives in stage_target() ----

def stage_preflight(settings):
    argv = [sys.executable, REPO / 'tooling/linux-build/preflight.py', '--inputs', settings.inputs,
            '--output', settings.output, '--platform', 'linux']
    for name, value in (('--trust-bundle', settings.trust_bundle), ('--data-seed', settings.data_seed)):
        if value is not None:
            argv += [name, value]
    return [Step(argv, 'the one-pass host, Docker, KVM, disk and Apple-input check')], False


def stage_sdk(settings):
    xips = extra_inputs(settings, 'sdk')
    if len(xips) != 2:
        raise PlanError(f'expected exactly two Xcode .xip files in {settings.inputs} (Xcode 26.5 for the '
                        f'iPhoneOS SDK, Xcode 26.1 for the macOS SDK); found {len(xips)}')
    argv = [sys.executable, REPO / 'tooling/linux-build/apple-sdk', '--inputs', settings.inputs, *xips]
    return [Step(argv, 'extract iPhoneOS26.5.sdk and MacOSX26.1.sdk from the .xip files (xar/pbzx/cpio)')], False


def container_run(step_args, settings, desc, linker_socket=False):
    """A docker run of the kit image: the project mounted at /project (the repo scripts write their own
    out/ tree, as on macOS), inputs at /build/inputs, the stage products at /build/out, the K27_*/PIANO_*
    environment passed through. With LINKER_SOCKET the @LDSOCK@ directory (darwin_ld.linker's) is mounted
    at /ldsock and the linker shim reaches ld-classic through it."""
    argv = ['docker', 'run', '--rm', '--platform', 'linux/amd64', '--network', 'none',
            '--memory', '16g', '--memory-swap', '24g', '--cpus', '8',
            '-v', f'{REPO}:/project', '-v', f'{settings.inputs}:/build/inputs',
            '-v', f'{settings.output}:/build/out']
    if linker_socket:
        argv += ['-v', f'{SOCK_MARK}:/ldsock', '-e', 'UNIXNU_LD_SOCKET=/ldsock/ld.sock']
    for key, value in sorted(pass_env().items()):
        argv += ['-e', f'{key}={value}']
    argv += [KIT_TAG, *step_args]
    return Step(argv, desc)


def stage_kernel(settings):
    """The kit image, the Darling linker image, ld-classic extraction, then the XNU build with the link
    service: build-kernel.py's -B shim (native-make.sh) becomes the socket client, ld-classic runs in the
    Darling container."""
    steps = [
        Step(['docker', 'build', '--platform', 'linux/amd64', '-f', REPO / 'tooling/linux-build/Dockerfile',
              '-t', KIT_TAG, REPO], 'the kit image (tag = the Dockerfile digest, cache hits make this fast)'),
        Step([sys.executable, TOOLING / 'darwin_ld.py', 'extract', apple_clt(settings)],
             'extract ld-classic and its libraries from the pinned CLTools package', cwd=settings.output),
        Step(['curl', '-fL', '-o', settings.output / 'downloads' / PIN['darling']['filename'],
              PIN['darling']['url']], 'download the pinned Darling debs'),
        Step([sys.executable, TOOLING / 'build_linux.py', 'verify-file',
              settings.output / 'downloads' / PIN['darling']['filename'],
              PIN['darling']['sha256']], 'check the Darling debs against the lock digest'),
        Step([sys.executable, '-m', 'zipfile', '-e', settings.output / 'downloads' / PIN['darling']['filename'],
              settings.output / 'darling' / 'debs'], 'unpack the Darling debs'),
        Step(['docker', 'build', '--platform', 'linux/amd64', '-f', settings.output / 'darling' / 'Dockerfile',
              '-t', DARLING_TAG, settings.output / 'darling'],
             'the Darling linker image (darwin_ld.linker runs ld-classic inside it)'),
    ]
    build = [container_run(
        ['bash', '-c',
         'mkdir -p /build/out/kernel && cp /project/tooling/linux-build/ld-client /build/out/ld && '
         'chmod 755 /build/out/ld && '
         'K27_BUILD_ROOT=/build/out/kernel-root K27_GNU_SED_BIN=/usr/bin '
         'LD_CLASSIC=/build/out/ld LD_CLASSIC_SHA256=$(sha256sum /build/out/ld | cut -d" " -f1) '
         'python3 /project/tooling/kernel/build-kernel.py --line k273'],
        settings, 'the XNU build in the kit container: the -B linker shim (native-make.sh) is ld-client, '
                  'the link requests go to the Darling container over /ldsock', linker_socket=True)]
    build[-1].sock = True
    build.append(container_run(
        ['bash', '-c',
         'kernel=$(K27_BUILD_ROOT=/build/out/kernel-root K27_GNU_SED_BIN=/usr/bin '
         'python3 /project/tooling/kernel/build-kernel.py --line k273 --kernel-path) && '
         'mkdir -p /build/out/kernel && cp "$kernel" /build/out/kernel/kernel.macho'],
        settings, 'the linked kernel as the stage target (the builder --kernel-path, the versioned root)'))
    return steps + build, True


def stage_kexts(settings):
    """The native kext objects: the repo's own loop (PIANO_STOP_AFTER=kexts) in the kit container; the
    drivers compile as relocatable objects, so no link service is needed."""
    step = container_run(['bash', '-c',
                          'PIANO_STOP_AFTER=kexts KC_LINE=k273 '
                          'KC_BASE=/build/inputs/apple/26C5035r/kernelcache.release.mac17j '
                          'bash /project/tooling/k27/build-native-image.sh && '
                          'mkdir -p /build/out/native-kexts && '
                          'find /project/out/native-kexts -type f | sort > /build/out/native-kexts/manifest.txt'],
                         settings, 'the native kext objects (out/native-kexts of the mounted output)')
    return [step], False


def stage_kc(settings):
    """The mac17j kernel-collection relink: the descriptors of configs/k27-native-kexts.txt staged with
    the output tree in place of @OUT@, then the repo's pure-Python collection builder (no link service:
    it reads the linked kernel and the kext objects) and the __LINKEDIT compaction."""
    base = expect(settings, 'apple/26C5035r/kernelcache.release.mac17j')[0]
    kernel = settings.output / 'kernel' / 'kernel.macho'
    if not kernel.is_file():
        raise PlanError(f'{kernel} missing: the kernel stage provides it')
    staged = settings.output / 'kc' / 'kext'
    steps = [
        Step([sys.executable, TOOLING / 'build_linux.py', 'stage-descriptors', '--output', settings.output],
             'stage the kext descriptors with @OUT@ rewritten to this build tree'),
        Step(['bash', '-c',
              'KC_LINE=k273 KC_BASE=%s bash /project/tooling/kc/build-kc-k27.sh %s %s %s/' %
              (shlex.quote(str(base)), shlex.quote(str(kernel)), shlex.quote(str(settings.output / 'kc' / 'kc.bin')),
               shlex.quote(str(staged)))],
             'the k273 collection at the mac17j segment addresses (the repo builder, pure Python)'),
        Step([sys.executable, REPO / 'tooling/k273/compact-kc-linkedit.py',
              settings.output / 'kc' / 'kc.bin', settings.output / 'kc' / 'kc.compact.bin'],
             'compact the collection __LINKEDIT'),
        Step(['mv', settings.output / 'kc' / 'kc.compact.bin', settings.output / 'kc' / 'kc.bin'],
             'the compacted collection is the stage target'),
    ]
    return steps, False


def stage_adt(settings):
    """The piano ADT for the k273 line: the repo's generator with the per-unit hw serial; the panel
    variant (BOE or CSOT, the GPIO100 panel id) is recorded in the stamp and passed on in PIANO_PANEL."""
    output = stage_target(settings, 'adt')
    argv = [sys.executable, REPO / 'tooling/adt/make-piano-adt.py', output,
            '--unique-chip-id', settings.unique_chip_id, '--identity', REPO / 'configs/k273-adt.toml',
            '--data', '--trust']
    if settings.hw_serial:
        argv += ['--hw-serial', settings.hw_serial]
    if settings.systemos_uuid:
        argv += ['--systemos-uuid', settings.systemos_uuid]
    if settings.root_volume_uuid:
        argv += ['--root-volume-uuid', settings.root_volume_uuid]
    env = {'PIANO_PANEL': settings.panel} if settings.panel else {}
    return [Step(argv, 'the k114cap piano ADT (BOE/CSOT panel variant recorded)', env=env)], False


def stage_descriptors(settings):
    """tooling/k27/kext/NAME.json with @OUT@ rewritten to this build tree (build-native-image.sh's rule):
    the descriptors' object paths point at the kext objects the kexts stage linked into the repo's out/."""
    out_json = json.dumps(str(REPO / 'out'))[1:-1]
    staged = stage_target_parent(settings, 'kc') / 'kext'
    staged.mkdir(parents=True, exist_ok=True)
    written = []
    for name in kext_list():
        text = (REPO / 'tooling/k27/kext' / f'{name}.json').read_text()
        (staged / f'{name}.json').write_text(text.replace('@OUT@', out_json))
        written.append(str(staged / f'{name}.json'))
    return written


def kext_list():
    """configs/k27-native-kexts.txt: the names, comments dropped (build-native-image.sh's awk rule)."""
    names = []
    for line in (REPO / 'configs/k27-native-kexts.txt').read_text().splitlines():
        name = line.split('#')[0].strip()
        if name:
            names.append(name)
    return names


def stage_target_parent(settings, stage):
    return stage_target(settings, stage).parent


# ---- step helper subcommands (the steps invoke build_linux.py itself) ----

def cmd_verify_file(path, expected):
    import hashlib as _hashlib
    path = Path(path)
    with path.open('rb') as stream:
        digest = _hashlib.file_digest(stream, 'sha256').hexdigest()
    if digest != expected:
        sys.exit(f'{path}: sha256 {digest} is not the pinned {expected}')


def cmd_assemble_root(manifest_dir, out):
    """The SHNGROOT root image: the 4096-byte manifest at byte 0, every window of the layout at its
    1 MiB-aligned offset, each checked against its layout digest, then the image digest and the write
    plan (tooling/k273/make-root-image.sh's record)."""
    import hashlib
    manifest_dir, out = Path(manifest_dir), Path(out)
    layout = json.loads((manifest_dir / 'layout.json').read_text())
    windows = layout['windows']
    total = max(w['offset'] + w['size'] for w in windows)
    if total % MIB:
        raise SystemExit(f'layout does not end 1 MiB-aligned: {total}')
    manifest_bytes = (manifest_dir / 'manifest.bin').read_bytes()
    with out.open('wb') as image:
        image.truncate(total)
        image.seek(0)
        image.write(manifest_bytes)
        for window in windows:
            source = Path(window['image'])
            digest = hashlib.sha256()
            image.seek(window['offset'])
            with source.open('rb') as stream:
                while chunk := stream.read(64 << 20):
                    digest.update(chunk)
                    image.write(chunk)
            if digest.hexdigest() != window['sha256']:
                sys.exit(f"{source}: sha256 {digest.hexdigest()} is not the layout's {window['sha256']}")
            print(f"{window['name']}: {window['size']} bytes at {window['offset']:#x}")
    with out.open('rb') as stream:
        root_sha = hashlib.file_digest(stream, 'sha256').hexdigest()
    record = dict(image_bytes=total, image_sha256=root_sha,
                  manifest_sha256=hashlib.sha256(manifest_bytes).hexdigest(),
                  windows=[{k: w[k] for k in ('name', 'offset', 'size', 'sha256')} for w in windows])
    Path(str(out) + '.json').write_text(json.dumps(record, indent=2) + '\n')
    out.chmod(0o600)
    print(f'{out}: {total} bytes, sha256 {root_sha}')


def cmd_make_trust(streams, base, out):
    """The trust bundle from Mach-O inventory streams: trust_gate.make_trust (the own module prepended to
    the base), then the coverage gate; an unsigned signable record fails the stage, and an unexpectedly
    empty inventory (a mounted-tree scan that found nothing) fails it too."""
    import trust_gate
    records = []
    for stream in streams:
        records += trust_gate.inventory_records(stream)
    if not records:
        sys.exit('the inventory streams hold no Mach-O records: refusing an empty trust bundle '
                 '(the mounted-tree scan found nothing)')
    try:
        bundle = trust_gate.make_trust(records, Path(base).read_bytes())
    except ValueError as error:
        sys.exit(f'{error}')
    absent = trust_gate.coverage(dict(records=records), bundle)
    Path(out).write_bytes(bundle)
    Path(str(out) + '.inventory.json').write_text(json.dumps(dict(records=records), indent=2) + '\n')
    if absent:
        sys.exit(1)


def cmd_sign(bundle, key, entitlements=None, rcodesign=None):
    """rcodesign bundle signing (the Linux replacement of macOS codesign; the lock pins the release)."""
    binary = rcodesign or shutil.which('rcodesign') or None
    if binary is None:
        staged = REPO / 'out' / 'sign' / 'rcodesign'
        binary = staged if staged.is_file() else None
    if binary is None:
        sys.exit('rcodesign not found: run the esp stage (it stages the pinned release) or pass --rcodesign')
    argv = [str(binary), 'sign', '--key', str(key)]
    if entitlements:
        argv += ['--entitlements-files', str(entitlements)]
    argv += [str(bundle)]
    subprocess.run(argv, check=True)


def cmd_esp_record(esp, out, panel=''):
    """The ESP build record: the payload files read back through mtools (independent of the writer), their
    digests, and the ESP's own. No per-unit value is recorded."""
    esp, out = Path(esp), Path(out)
    import hashlib as _hashlib
    payloads = {}
    for dest in ('Payloads/k273/kernel.macho', 'Payloads/k273/kernel.macho.adt',
                 'Payloads/k273/kernel.macho.trustcache'):
        result = subprocess.run(['mcopy', '-i', str(esp), '::' + dest, '-'], capture_output=True, check=True)
        payloads[dest] = _hashlib.sha256(result.stdout).hexdigest()
    record = dict(esp=str(esp), esp_sha256=_hashlib.file_digest(esp.open('rb'), 'sha256').hexdigest(),
                  payloads=payloads, line='k273', panel=panel or 'default',
                  entry='Payloads/k273 (DarwinBoot loads PATH, PATH.adt and PATH.trustcache per entry)')
    out.write_text(json.dumps(record, indent=2) + '\n')
    print(f'{out}: {len(payloads)} payload files, esp sha256 {record["esp_sha256"][:16]}...')


def stage_apfs(settings):
    """The single-pool APFS products: plan (any host), then the mkapfs host commands, the KVM helper jobs
    (SystemOS window, Data seed) and the SHNGROOT root manifest, all through tooling/linux-build/apfs_vm.py.
    The plan record is written beside the stage's steps; --dry-run regenerates it, nothing else runs."""
    os_img = settings.inputs / 'apple/26C5035r/OS.dmg'
    cryptex = settings.inputs / 'apple/26C5035r/SystemOS.cryptex.dmg'
    app = settings.inputs / 'apple/26C5035r/App.cryptex.dmg'
    work = settings.output / 'apfs'
    try:
        record = apfs_vm.plan(work, os_img, cryptex, app, REPO / 'tooling/k273/systemos-shims',
                              size_mib=6144, data_size_mib=2048,
                              systemos_uuid=settings.systemos_uuid or apfs_vm.SYSTEMOS_UUID,
                              premounted=[settings.root_volume_uuid, settings.systemos_uuid] if
                              (settings.root_volume_uuid and settings.systemos_uuid) else None)
    except apfs_vm.PlanError as error:
        raise PlanError(str(error)) from None
    problems = apfs_vm.check_plan(record)
    if problems:
        raise PlanError('; '.join(problems))
    plan_path = work / 'apfs-plan.json'
    plan_path.write_text(json.dumps(record, indent=2, default=str) + '\n')
    steps = [Step(['cat', plan_path], 'the plan record (host commands, jobs, root manifest)')]
    for argv in record['host_commands']:
        steps.append(Step(argv, 'mkapfs / shims staging on the Linux host'))
    steps.append(Step([sys.executable, TOOLING / 'apfs_vm.py', 'run', plan_path, '--work', work / 'vm-work'],
                      'the KVM helper jobs: SystemOS window and Data seed (plan anywhere, run on Linux)'))
    steps.append(root_command_step(record, work))
    steps.append(Step([sys.executable, TOOLING / 'build_linux.py', 'assemble-root', work / 'manifest',
                       work / 'root.img'], 'the SHNGROOT manifest and its two windows as the root image'))
    return steps, False


def root_command_step(record, work):
    """The plan's root_command as a step: the SHNGROOT manifest generation executed after the guest jobs,
    validated (layout.json and manifest.bin must exist) before assemble-root reads them."""
    manifest = Path(work) / 'manifest'
    command = ' '.join(shlex.quote(str(c)) for c in record['root_command'])
    validate = f'test -f {shlex.quote(str(manifest / "layout.json"))} && ' \
               f'test -f {shlex.quote(str(manifest / "manifest.bin"))}'
    return Step(['bash', '-c', f'{command} && {validate}'],
                'the plan root_command: the SHNGROOT manifest generation (layout.json + manifest.bin)')


def stage_trust(settings):
    """The full Mach-O scan of the final images and the trust cache: the static scanner compiled in the
    kit container, run inside the isolated APFS helper VM over the mounted SystemOS, OS and Data trees
    (the expected /image/... path prefixes preserved; the raw image files are never directory-walked),
    then the own module prepended to the private base bundle and the coverage gate (any unsigned ARM64
    userspace slice fails the stage)."""
    base = settings.inputs / 'apple/26C5035r/OS.dmg'
    images = [settings.output / 'apfs' / 'systemos.img', base, settings.output / 'apfs' / 'data.img']
    for path in images:
        if not path.is_file():
            raise PlanError(f'{path} missing: the apfs stage provides it')
    if not settings.trust_bundle:
        raise PlanError('--trust-bundle is required for the trust stage (the private 27.0.1 base bundle)')
    work = settings.output / 'trust'
    scanner = work / 'macho_inventory'
    stream = work / 'inventory.bin'
    try:
        record = apfs_vm.plan_inventory(work, images[0], images[1], images[2], scanner)
    except apfs_vm.PlanError as error:
        raise PlanError(str(error)) from None
    problems = apfs_vm.check_plan(record)
    if problems:
        raise PlanError('; '.join(problems))
    plan_path = work / 'inventory-plan.json'
    plan_path.write_text(json.dumps(record, indent=2, default=str) + '\n')
    steps = [Step(argv, 'stage the raw MACHINV1 stream disk on the Linux host')
             for argv in record['host_commands']]
    steps += [
        container_run(['bash', '-c',
                       'mkdir -p /build/out/trust && '
                       'cc -O2 -static -std=c11 /project/tooling/linux-build/macho_inventory.c '
                       '-o /build/out/trust/macho_inventory'],
                      settings, 'the static Mach-O inventory scanner compiled in the kit container'),
        Step([sys.executable, TOOLING / 'apfs_vm.py', 'run', plan_path, '--work', work / 'vm-work'],
              'the KVM inventory job: the mounted SystemOS, OS and Data trees scanned in the helper VM'),
        Step([sys.executable, TOOLING / 'build_linux.py', 'make-trust', stream,
              '--base', settings.trust_bundle, '--out', stage_target(settings, 'trust')],
             'the trust bundle: own module + base, then the coverage gate'),
    ]
    return steps, False


def stage_esp(settings):
    """The ESP payload: the collection, the panel-variant ADT and the trust cache into a FAT image
    (mtools), the pinned rcodesign staged for bundle signing, a record with every digest."""
    adt = stage_target(settings, 'adt')
    for path in (settings.output / 'kc' / 'kc.bin',
                 settings.output / 'trust' / 'kernel.macho.trustcache', adt):
        if not path.is_file():
            raise PlanError(f'{path} missing: the kc, adt and trust stages provide it')
    esp = stage_target(settings, 'esp')
    signer_name = PIN['signer']['filename']
    payload = [('Payloads/k273/kernel.macho', settings.output / 'kc' / 'kc.bin'),
               ('Payloads/k273/kernel.macho.adt', adt),
               ('Payloads/k273/kernel.macho.trustcache', settings.output / 'trust' / 'kernel.macho.trustcache')]
    copy = ' && '.join(f'mcopy -i {shlex.quote(str(esp))} {shlex.quote(str(src))} ::{dest}'
                       for dest, src in payload)
    steps = [
        Step(['curl', '-fL', '-o', settings.output / 'downloads' / signer_name, PIN['signer']['url']],
             'download the pinned rcodesign (apple-platform-rs)'),
        Step([sys.executable, TOOLING / 'build_linux.py', 'verify-file',
              settings.output / 'downloads' / signer_name, PIN['signer']['sha256']],
             'check rcodesign against the lock digest'),
        Step(['tar', '-xzf', settings.output / 'downloads' / signer_name, '-C', settings.output / 'sign',
              '--strip-components=1'], 'stage the rcodesign binary (build_linux.py sign uses it)'),
        Step(['mformat', '-C', '-i', esp, '::'], 'the ESP FAT image'),
        Step(['bash', '-c', f'mmd -i {shlex.quote(str(esp))} ::Payloads && '
                            f'mmd -i {shlex.quote(str(esp))} ::Payloads/k273 && ' + copy],
             'the entry payload: the collection, the ADT and the trust cache'),
        Step([sys.executable, TOOLING / 'build_linux.py', 'esp-record', esp,
              '--out', settings.output / 'esp' / 'build-esp.json'],
             'the ESP record: every payload file, its digest and the line'),
    ]
    return steps, False


# ---- runner ----

BUILDERS = {
    'preflight': stage_preflight, 'sdk': stage_sdk, 'kernel': stage_kernel, 'kexts': stage_kexts,
    'kc': stage_kc, 'adt': stage_adt, 'apfs': stage_apfs, 'trust': stage_trust, 'esp': stage_esp,
}
# Stages that run containers or the APFS helper VM: on a non-Linux host they refuse live execution
# (plan with --dry-run there; docs/linux-build.md).
LIVE_ONLY = ('kernel', 'kexts', 'apfs', 'trust', 'esp')


def execute(steps, settings, sockdir=None):
    """Run the steps of a stage (live): @LDSOCK@ placeholders become the link-request socket directory."""
    for step in steps:
        argv = [str(a).replace(SOCK_MARK, sockdir) if sockdir else str(a) for a in step.argv]
        env = dict(os.environ, **{k: str(v) for k, v in step.env.items()}) if step.env else None
        print('+', shlex.join(argv), flush=True)
        subprocess.run(argv, check=True, env=env, cwd=step.cwd)


def plan_text(stage, steps, settings, fresh, reasons):
    """The --dry-run rendering: every step, the linker runtime when the stage uses the link service."""
    lines = [f'stage {stage}: target {stage_target(settings, stage) or "-"} '
             f'({"fresh" if fresh else "stale: " + "; ".join(reasons)})']
    for step in steps:
        lines.append('  ' + step.display())
    if any(SOCK_MARK in str(a) for step in steps for a in step.argv):
        lines.append('  linker runtime (darwin_ld.linker, the ld-classic Darling container):')
        lines.append('    ' + shlex.join(darwin_ld.runtime_command(settings.output / 'cltools',
                                                                   settings.output, DARLING_TAG,
                                                                   inputs=settings.inputs)))
        lines.append('    UNIXNU_LD_SOCKET=<the generated socket>/ld.sock (tooling/linux-build/ld-client answers)')
        for line in darling_dockerfile(KIT_TAG).splitlines():
            lines.append('    | ' + line)
    return '\n'.join(lines)


def run_stage(settings, stage, want_json=False):
    """Plan the stage, then print the plan (--dry-run) or run it (Linux host; stamp skips fresh stages)."""
    if not settings.dry_run and not want_json and stage in LIVE_ONLY and sys.platform != 'linux':
        raise PlanError(f'{stage} runs its containers/helper VM only on a Linux host; on this host use '
                        '--dry-run to plan (docs/linux-build.md)')
    steps, linker = BUILDERS[stage](settings)
    target = stage_target(settings, stage)
    fresh, reasons = (False, ['no stamp recorded']) if target is None else is_fresh(settings, stage)
    if settings.dry_run or want_json:
        if want_json:
            print(json.dumps(dict(stage=stage, target=str(target) if target else None, fresh=fresh,
                                  stale_reasons=reasons,
                                  steps=[dict(argv=[str(a) for a in s.argv], desc=s.desc, env=s.env)
                                          for s in steps], linker_runtime=linker), indent=2))
            return
        print(plan_text(stage, steps, settings, fresh, reasons))
        return
    if fresh and not settings.force:
        print(f'{stage}: fresh (stamp {content_hash.stamp_path(target).name}); skip (--force rebuilds)')
        return
    if linker:
        tools = darwin_ld.extract_cltools(apple_clt(settings), settings.output / 'cltools')
        (settings.output / 'darling' / 'debs').mkdir(parents=True, exist_ok=True)
        (settings.output / 'darling' / 'Dockerfile').write_text(darling_dockerfile(KIT_TAG))
        # Exact stage order preserved: the preparation runs before the linker service exists, then every
        # step from the first socket-marked one onward (compilation, then the result collection) runs
        # inside the linker context, in plan order.
        first = next((index for index, step in enumerate(steps) if step.sock), None)
        if first is None:
            execute(steps, settings)
        else:
            execute(steps[:first], settings)
            with darwin_ld.linker(tools, settings.output, DARLING_TAG,
                                  inputs=settings.inputs) as sockdir:
                execute(steps[first:], settings, sockdir=sockdir)
    else:
        execute(steps, settings)
    if target is not None and Path(target).is_file():
        record_stamp(settings, stage)
        print(f'{stage}: done, stamp {content_hash.stamp_path(target).name}')


def cmd_build(args):
    settings = check_settings(args)
    stages = resolve(args.stage)
    if not settings.dry_run and not args.json and sys.platform != 'linux':
        live = [stage for stage in stages if stage in LIVE_ONLY]
        if live:
            raise PlanError(f'{", ".join(live)} run their containers/helper VM only on a Linux host; '
                            'on this host use --dry-run to plan (docs/linux-build.md)')
    for stage in stages:
        try:
            run_stage(settings, stage, want_json=args.json)
        except PlanError as error:
            if settings.dry_run or args.json:
                print(f'{stage}: cannot plan yet: {error}')
                continue
            raise


UTILITY = {
    'verify-file': lambda a: cmd_verify_file(a.path, a.expected),
    'assemble-root': lambda a: cmd_assemble_root(a.manifest_dir, a.out),
    'make-trust': lambda a: cmd_make_trust(a.streams, a.base, a.out),
    'sign': lambda a: cmd_sign(a.bundle, a.key, a.entitlements, a.rcodesign),
    'esp-record': lambda a: cmd_esp_record(a.esp, a.out, os.environ.get('PIANO_PANEL', '')),
}


def parse_utility(argv):
    name, rest = argv[0], argv[1:]
    ap = argparse.ArgumentParser(prog=f'build_linux.py {name}')
    if name == 'verify-file':
        ap.add_argument('path'); ap.add_argument('expected')
    elif name == 'assemble-root':
        ap.add_argument('manifest_dir'); ap.add_argument('out')
    elif name == 'make-trust':
        ap.add_argument('streams', nargs='+'); ap.add_argument('--base', required=True); ap.add_argument('--out', required=True)
    elif name == 'sign':
        ap.add_argument('bundle'); ap.add_argument('--key', required=True)
        ap.add_argument('--entitlements'); ap.add_argument('--rcodesign')
    elif name == 'esp-record':
        ap.add_argument('esp'); ap.add_argument('--out', required=True)
    elif name == 'stage-descriptors':
        ap.add_argument('--output', required=True)
        args = ap.parse_args(rest)
        return name, stage_descriptors(Settings(inputs=Path('.'), output=Path(args.output)))
    return name, UTILITY[name](ap.parse_args(rest))


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    if sys.version_info < (3, 12):
        sys.exit(f'Python 3.12 or newer is required; this is {sys.version.split()[0]}')
    if argv and argv[0] in (*UTILITY, 'stage-descriptors'):
        parse_utility(argv)
        return 0
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('command', nargs='?', default='build', choices=('build',), help=argparse.SUPPRESS)
    parser.add_argument('--stage', default='all', help='one stage or all (default all)')
    parser.add_argument('--inputs', help='inputs directory (Apple downloads and private inputs)')
    parser.add_argument('--output', help='build output directory')
    parser.add_argument('--panel', default='', help='BOE or CSOT (the GPIO100 panel id variant of the ADT)')
    parser.add_argument('--hw-serial', default='', help='the unit 8-hex ABL fastboot serial')
    parser.add_argument('--unique-chip-id', default=os.environ.get('PIANO_UNIQUE_CHIP_ID', ''),
                        help='the unit 16-hex unique chip id (the ADT requires one)')
    parser.add_argument('--systemos-uuid', default=os.environ.get('PIANO_SYSTEMOS_UUID', ''),
                        help='the SystemOS volume UUID the apfs stage formats and the ADT names')
    parser.add_argument('--root-volume-uuid', default=os.environ.get('PIANO_ROOT_VOLUME_UUID', ''),
                        help='the OS volume UUID the ADT root-matching names')
    parser.add_argument('--trust-bundle', type=Path, help='the private 27.0.1 base trust bundle')
    parser.add_argument('--data-seed', type=Path, help='the private Data seed (else the apfs stage makes one)')
    parser.add_argument('--dry-run', action='store_true', help='print the plan, run nothing')
    parser.add_argument('--force', action='store_true', help='rebuild even when the stamp is fresh')
    parser.add_argument('--json', action='store_true', help='machine-readable plan of the requested stage')
    args = parser.parse_args(argv)
    if args.stage not in STAGES and args.stage != 'all':
        parser.error(f'--stage must be one of {", ".join(STAGES)}, all')
    cmd_build(args)
    return 0


if __name__ == '__main__':
    sys.exit(main())


