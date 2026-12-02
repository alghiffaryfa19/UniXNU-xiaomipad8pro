#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Origin: adapted from yzddmr6/onepluspad-2pro-macos image/apfs_vm.py (BSD-2-Clause-Patent); the
# one-volume-at-a-time helper pattern follows GunyahVM's macOS assembly helper (src/gunyahvm/macos_create.py)
# and macOS-DroidVM's scripts/make-macos-disk.py. Piano adaptation: the pinned tools and guest kernel come
# from pins/linux-build.lock.toml ([apfsprogs], [linux-apfs-rw], [apfs_guest]) with the patches vendored
# under tooling/linux-build/patches, and the jobs plan piano's single-pool root (the SHNGROOT manifest of
# tooling/native/make-root-manifest.py with the OS and SystemOS windows at 1 MiB-aligned offsets) plus the
# compacted Data seed, on plain x86_64 + KVM with no macOS hdiutil/diskutil anywhere.
"""APFS on a Linux host: the pinned apfsprogs and linux-apfs-rw in a throwaway KVM guest, and, on any
host, a checkable plan of the single-pool root and Data seed jobs.

Linux writes APFS only through the out-of-tree linux-apfs-rw module, which has crashed hosts in large
copies (macOS-DroidVM, make-macos-disk.py). So the module never loads into the build host's kernel: each
job boots the pinned helper kernel under KVM with a small initramfs (busybox, GNU tar, apfs.ko built for
that kernel) and the job's disk images as virtio disks (/dev/vda, /dev/vdb, ... in the order given), runs
one shell script and powers off. A module crash ends the guest, not the host. mkapfs and apfsck run on
the host: they only write or read a file.

    apfs_vm.py plan --systemos OUT/systemos.img --os OS.dmg --cryptex CX.dmg --app APP.dmg
                    --shims SHIMS.tar [--overlay OVERLAY.tar] [--size-mib 6144] [--uuid HEX] [--json]
    apfs_vm.py run  PLAN.json          (Linux host with /dev/kvm: every job of the plan, in order)

`plan` needs no QEMU, no Docker and no Linux: it validates the inputs it can see, emits PLAN.json (the
mkapfs/apfsck commands, the guest jobs with their disks and the root-manifest command) and exits 1 when
an input is missing, so the orchestrator can plan before anything runs.
"""
import hashlib
import json
import os
import shlex
import shutil
import struct
import subprocess
import sys
import tomllib
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
PIN = tomllib.loads((REPO / 'pins/linux-build.lock.toml').read_text())
PATCHES = Path(__file__).resolve().parent / 'patches'
OK = 'APFS-JOB-OK'
FAILED = 'APFS-JOB-FAILED'
SYSTEMOS_UUID = '8846FE78-2910-4297-AF97-D59BB6F8FC16'
DATA_UUID = '8748FE31-7E7F-4BFA-A7E2-7A4F5E14D0F6'
MIB = 1 << 20


class Failed(Exception):
    pass


class PlanError(Exception):
    pass


def run(command, **options):
    return subprocess.run([str(c) for c in command], check=True, **options)


def q(value):
    return shlex.quote(str(value))


def sha256_file(path):
    with open(path, 'rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


class Tools:
    """The pinned APFS tools and guest kernel pieces, built under WORK/tools (kept between runs)."""

    def __init__(self, work, release=None, kernel=None, headers=None):
        self.work = Path(work) / 'tools'
        self.work.mkdir(parents=True, exist_ok=True)
        self.release = release or PIN['apfs_guest']['release']
        self.kernel_image = Path(kernel) if kernel else None
        self.headers = Path(headers) if headers else None

    def source(self, name):
        """A clean checkout of the pinned commit with the pinned patches applied."""
        pin = PIN[name]
        tree = self.work / f'{name}-{pin["commit"][:8]}'
        stamp = tree / '.pinned'
        patch_ids = [sha256_file(PATCHES / p) for p in pin.get('patches', [])]
        identity = '\n'.join([pin['commit'], *patch_ids])
        if stamp.is_file() and stamp.read_text() == identity:
            return tree
        if tree.exists():
            shutil.rmtree(tree)
        archive = os.environ.get(pin.get('archive_env', ''), '')
        if archive:
            # An offline copy: `git archive --prefix=NAME-SHORT/` of the commit, checked by its digest.
            if sha256_file(archive) != pin['archive_sha256']:
                raise Failed(f'{archive}: not the pinned {name} archive')
            run(['tar', '-xzf', archive, '-C', self.work])
        else:
            run(['git', 'clone', '--quiet', '--filter=blob:none', '--no-checkout', pin['git'], tree])
            run(['git', '-C', tree, 'checkout', '--quiet', pin['commit']])
        head = subprocess.check_output(['git', '-C', tree, 'rev-parse', 'HEAD'], text=True).strip()
        if head != pin['commit']:
            raise Failed(f'{name}: checked out {head}, pinned {pin["commit"]}')
        for patch in pin.get('patches', []):
            run(['patch', '-s', '-p1', '-d', tree, '-i', PATCHES / patch])
        stamp.write_text(identity)
        return tree

    def mkapfs(self):
        tree = self.source('apfsprogs')
        binary = tree / 'mkapfs/mkapfs'
        if not binary.is_file():
            run(['make', '-s', '-C', tree / 'mkapfs'], stdout=subprocess.DEVNULL)
        return binary

    def apfsck(self):
        tree = self.source('apfsprogs')
        binary = tree / 'apfsck/apfsck'
        if not binary.is_file():
            run(['make', '-s', '-C', tree / 'apfsck'], stdout=subprocess.DEVNULL)
        return binary

    def module(self):
        tree = self.source('linux-apfs-rw')
        built = tree / f'apfs-{self.release}.ko'
        if built.is_file():
            return built
        if not self.headers or not (self.headers / 'Makefile').is_file():
            raise Failed(f'no kernel headers for {self.release} ({self.headers or "none given"}); '
                         'run apfs_vm.py with the pinned guest headers (the debs of [apfs_guest])')
        (tree / 'version.h').write_text(f'#define GIT_COMMIT "{PIN["linux-apfs-rw"]["commit"][:8]}"\n')
        run(['make', '-s', '-C', self.headers, f'M={tree}', f'-j{min(8, os.cpu_count() or 1)}', 'modules'],
            stdout=subprocess.DEVNULL)
        shutil.copy2(tree / 'apfs.ko', built)
        return built

    def kernel(self):
        if not self.kernel_image or not os.access(self.kernel_image, os.R_OK):
            raise Failed(f'supply a readable guest kernel image for {self.release}')
        return self.kernel_image


def guest_root(work, inputs):
    """The pinned helper kernel and headers, extracted from the user-supplied [apfs_guest] debs
    (dpkg-deb -x on the host, every deb checked against its lock digest first)."""
    work = Path(work)
    root = work / 'tools' / ('guest-' + PIN['apfs_guest']['release'])
    if root.is_dir():
        return root
    (work / 'tools').mkdir(parents=True, exist_ok=True)
    for pin in PIN['apfs_guest']['deb']:
        deb = work / 'tools' / pin['filename']
        if not deb.is_file():
            raise PlanError(f'{pin["filename"]} missing from {work / "tools"}: download {pin["url"]}')
        if sha256_file(deb) != pin['sha256']:
            raise PlanError(f'{deb}: not the pinned digest {pin["sha256"]}')
        run(['dpkg-deb', '-x', deb, root])
    return root


# linux_data on the unit's LUN 0 (4096-byte LBAs): tooling/persist/common.py DATA_FIRST, its size from
# the GPT (tooling/persist: 422100952 512-byte sectors). The root image is written from the first block;
# nothing else of the partition changes (tooling/k273/make-root-image.sh's record).
DATA_FIRST_LBA = 71789568
DATA_BLOCKS_4K = 422100952 // 8
# The tar options of the guest copies: file data travels decompressed; APFS compression and link
# representation stay with the source inode, policy flags go over as the archive-flags xattr.
TAR_OPTIONS = ("--xattrs --xattrs-include=trusted.apfs.archive_flags --xattrs-include=osx.* "
               "--xattrs-exclude=osx.com.apple.decmpfs --xattrs-exclude=osx.com.apple.fs.symlink "
               "--xattrs-exclude=osx.com.apple.fs.firmlink --xattrs-exclude=osx.com.apple.ResourceFork")


def systemos_script(overlay=False):
    """The SystemOS guest job: the volume the k27 kernel union-mounts read-only over / (the Linux
    counterpart of tooling/k273/make-systemos.sh). Disk order: writable SystemOS, read-only OS, read-only
    SystemOS cryptex, read-only App cryptex, read-only shims tar (tooling/k273/systemos-shims), then the
    read-only overlay tar only when OVERLAY is attached (the script references only attached disks)."""
    overlay_tar = '/usr/bin/tar -C /m -xpf /dev/vdf' if overlay else ': no overlay attached'
    return f"""# Disk order: writable SystemOS, read-only OS, SystemOS cryptex, App cryptex, shims tar, overlay tar.
set -eu
set -o pipefail
export TAR_OPTIONS={q(TAR_OPTIONS)}
mkdir /os /cx /app
mount -t apfs -o readwrite /dev/vda /m
mount -t apfs -o ro /dev/vdb /os
mount -t apfs -o ro /dev/vdc /cx
mount -t apfs -o ro /dev/vdd /app
template=/os/System/Library/Templates/Data
test -d "$template/private/var"
cd /m
copy_tree() {{
    mkdir -p "$2"
    /usr/bin/tar -C "$1" -cpf - "$3" | /usr/bin/tar -C "$2" -xpf -
}}
/usr/bin/tar -C /cx -cpf - . | /usr/bin/tar -xpf -
mkdir -p System/Volumes/Preboot/Cryptexes/App
ln -s / System/Volumes/Preboot/Cryptexes/OS
/usr/bin/tar -C /app -cpf - . | /usr/bin/tar -C System/Volumes/Preboot/Cryptexes/App -xpf -
for path in System/Library/Assets System/Library/AssetsV2 System/Library/PreinstalledAssets \\
    System/Library/PreinstalledAssetsV2 System/Library/Speech \\
    System/Library/CoreServices/CoreTypes.bundle/Contents/Library usr/libexec/cups usr/share/snmp; do
    if test -e "$template/$path"; then copy_tree "$template" /m "$path"; fi
done
for path in Library/Apple 'Library/Application Support/Apple' Library/Documentation Library/WebServer; do
    if test -e "$template/$path"; then copy_tree "$template" /m/System/Library/DroidVMData "$path"; fi
done
mkdir -p Library Users Applications Volumes cores opt pkg usr/local System/Library/Caches \\
    System/Volumes/Hardware System/Volumes/Data System/Volumes/Preboot/com.apple.security.cryptexd/Cryptexes sbin
/usr/bin/tar -C /os --no-recursion -cpf - sbin/mount | /usr/bin/tar -xpf -
mv sbin/mount sbin/mount.real
/usr/bin/tar -C /m -xpf /dev/vde
for name in var etc tmp; do mkdir -p "private/$name"; ln -s "private/$name" "$name"; done
test -x sbin/fsck
test -x sbin/mount
{overlay_tar}
cd /
umount /os /cx /app
umount /m
"""


def systemos_verify_script():
    return """mount -t apfs -o ro /dev/vda /m
cd /m
ls -ld *
mount -t apfs -o ro /dev/vdb /tmp
cmp sbin/mount.real /tmp/sbin/mount
test -x sbin/mount
test -x sbin/fsck
for name in var etc tmp; do test "$(readlink "$name")" = "private/$name"; done
test "$(readlink System/Volumes/Preboot/Cryptexes/OS)" = /
ls -l sbin/fsck sbin/mount sbin/mount.real
ls System/Volumes/Preboot/Cryptexes/App/
umount /tmp
cd /
umount /m
"""


def data_script(seed_user='', premounted_uuids='', overlay=False):
    """The Data seed guest job (the from-scratch counterpart of the installed system's compacted Data:
    tooling/k273/make-root-image.sh's scratch-data.img). Disk order: writable Data, read-only OS, then
    the read-only overlay tar only when OVERLAY is attached."""
    overlay_extract = '/usr/bin/tar -C /m -xpf /dev/vdc' if overlay else ': no overlay attached'
    return f"""# Disk order: writable Data, read-only OS, read-only overlay tar.
set -eu
set -o pipefail
export TAR_OPTIONS={q(TAR_OPTIONS)}
SEED_USER={q(seed_user)}
PREMOUNTED_UUIDS={q(premounted_uuids)}
mkdir /os
mount -t apfs -o readwrite /dev/vda /m
mount -t apfs -o ro /dev/vdb /os
template=/os/System/Library/Templates/Data
test -d "$template/private/var"
cd /m
for path in private/var private/etc Library Users Applications Volumes cores opt pkg usr/local \\
    System/Library/Caches System/Volumes/Hardware; do
    if test -d "$template/$path"; then
        /usr/bin/tar -C "$template" --exclude='Library/Apple' --exclude='Library/Application Support/Apple' \\
            --exclude='Library/Documentation' --exclude='Library/WebServer' -cpf - "$path" |
            /usr/bin/tar -xpf -
    else
        mkdir -p "$path"
    fi
done
for path in Library/Apple 'Library/Application Support/Apple' Library/Documentation Library/WebServer; do
    if test -e "$template/$path"; then
        mkdir -p "$(dirname "$path")"
        ln -s "/System/Library/DroidVMData/$path" "$path"
    fi
done
for path in tmp log run vm folders db/dslocal/nodes/Default; do mkdir -p "private/var/$path"; done
mkdir -p private/tmp
chmod 1777 private/var/tmp private/tmp Volumes
ln -s /System/Cryptexes System/Cryptexes
# XNU has already mounted these two read-only volumes when Disk Arbitration starts.
if test -n "$PREMOUNTED_UUIDS" && ! test -e private/etc/fstab; then
    for uuid in $PREMOUNTED_UUIDS; do
        printf 'UUID=%s none apfs ro,noauto 0 0\\n' "$uuid"
    done > private/etc/fstab
    chmod 644 private/etc/fstab
fi
{overlay_extract}
cd /
umount /os
umount /m
"""


def data_verify_script(overlay=False):
    """The Data seed's verification: the seed mounted read-only, plus the overlay tar only when it is
    attached as the second disk (the script references only the disks its job attaches)."""
    overlay_check = '/usr/bin/tar -df /dev/vdb' if overlay else ': no overlay attached'
    return f"""mount -t apfs -o ro /dev/vda /m
cd /m
test -d private/var/db/dslocal/nodes/Default
ls -l Library/Apple System/Cryptexes
{overlay_check}
cd /
umount /m
"""


def inventory_script():
    """The Mach-O inventory guest job (the trust stage's input): the mounted trees scanned with the
    static scanner, the expected /image/... path prefixes preserved. Disk order: SystemOS window, OS
    window, Data seed (read-only), then the raw MACHINV1 stream disk (writable, the host reads it back)."""
    return """# Disk order: SystemOS window, OS window, Data seed, raw MACHINV1 stream.
set -eu
set -o pipefail
mkdir -p /image/SystemOS /image/OS /image/Data
mount -t apfs -o ro /dev/vda /image/SystemOS
mount -t apfs -o ro /dev/vdb /image/OS
mount -t apfs -o ro /dev/vdc /image/Data
/macho_inventory /image/SystemOS /image/OS /image/Data > /dev/vdd
sync
"""


def _shims_tar(shims_dir, work):
    """The systemos-shims tar for the guest (sbin/fsck, sbin/mount), root:wheel owners, as a host command."""
    tar = work / 'shims.tar'
    return ['tar', '--owner=0', '--group=0', '-cpf', tar, '-C', shims_dir, 'sbin']


def plan(output, os_image, cryptex, app, shims, overlay=None, size_mib=6144, data_size_mib=2048,
         systemos_uuid=SYSTEMOS_UUID, data_uuid=DATA_UUID, seed_user='', root_uuid='', premounted=None):
    """The single-pool root and Data seed plan, checkable on any host: mkapfs/apfsck host commands, the
    KVM guest jobs, and the SHNGROOT root-manifest command (tooling/native/make-root-manifest.py).
    The Data seed stays a separate file (NativeUfs/NativeRamBlock expand it at boot); it is never a
    manifest window."""
    output = Path(output).resolve()
    inputs = {'os': Path(os_image), 'cryptex': Path(cryptex), 'app': Path(app), 'shims': Path(shims)}
    if overlay:
        inputs['overlay'] = Path(overlay)
    problems = []
    for name, path in inputs.items():
        if name == 'shims' and not path.is_dir():
            problems.append(f'{name} input missing: {path} (tooling/k273/systemos-shims)')
        elif name != 'shims' and not path.is_file():
            problems.append(f'{name} input missing: {path}')
    output.mkdir(parents=True, exist_ok=True)
    if problems:
        raise PlanError('; '.join(problems))
    systemos = output / 'systemos.img'
    data = output / 'data.img'
    shims_tar = output / 'shims.tar'
    for uuid in (systemos_uuid, data_uuid):
        if len(uuid) != 36 or uuid.count('-') != 4:
            raise PlanError(f'{uuid}: not a 8-4-4-4-12 volume UUID')
    host_commands = [
        ['truncate', '-s', str(size_mib * MIB), str(systemos)],
        ['truncate', '-s', str(data_size_mib * MIB), str(data)],
        [str(a) for a in _shims_tar(inputs['shims'], output)],
        [sys.executable, str(REPO / 'tooling/linux-build/apfs_vm.py'), 'mkapfs', '--label', 'SystemOS',
         '--uuid', systemos_uuid, '--size-mib', str(size_mib), str(systemos)],
        [sys.executable, str(REPO / 'tooling/linux-build/apfs_vm.py'), 'mkapfs', '--label', 'Data',
         '--uuid', data_uuid, '--size-mib', str(data_size_mib), str(data)],
    ]
    premounted_uuids = ' '.join(premounted or ())
    has_overlay = overlay is not None
    systemos_disks = [[str(systemos), True], [str(inputs['os']), False], [str(inputs['cryptex']), False],
                      [str(inputs['app']), False], [str(shims_tar), False]]
    data_disks = [[str(data), True], [str(inputs['os']), False]]
    if has_overlay:
        systemos_disks.append([str(inputs['overlay']), False])
        data_disks.append([str(inputs['overlay']), False])
    jobs = [
        dict(name='systemos', script=systemos_script(overlay=has_overlay),
             disks=systemos_disks, log=str(output / 'logs' / 'systemos.log')),
        dict(name='systemos-verify', script=systemos_verify_script(),
             disks=[[str(systemos), False], [str(inputs['os']), False]],
             log=str(output / 'logs' / 'systemos-verify.log')),
        dict(name='data', script=data_script(seed_user, premounted_uuids, overlay=has_overlay),
             disks=data_disks, log=str(output / 'logs' / 'data.log')),
        dict(name='data-verify', script=data_verify_script(overlay=has_overlay),
             disks=data_disks[:1] + ([[str(inputs['overlay']), False]] if has_overlay else []),
             log=str(output / 'logs' / 'data-verify.log')),
    ]
    manifest = output / 'manifest'
    root_command = [sys.executable, str(REPO / 'tooling/native/make-root-manifest.py'), str(manifest),
                    f'OS={inputs["os"]}', f'SystemOS={systemos}']
    record = dict(
        schema=1, release=PIN['apfs_guest']['release'], output=str(output),
        windows=['OS', 'SystemOS'],
        data_seed=dict(image=str(data), note='the compacted Data seed: NativeUfs/NativeRamBlock expand it '
                       'at boot; it is never a window of the root manifest'),
        host_commands=host_commands, jobs=jobs, root_command=root_command,
        write=dict(partition='linux_data', lun=0, lba_bytes=4096, partition_first_lba=DATA_FIRST_LBA,
                   partition_blocks=DATA_BLOCKS_4K,
                   untouched=f'linux_data blocks beyond the image (the later Data store window at its end)'),
        safety=dict(writable_per_job=1, disk_paths_must_be_regular_files=True,
                    windows_max='NativeUfs version 1 reader reads at most 4; piano uses 2'),
    )
    return record


def check_plan(record):
    """The safety guards of a plan record (also re-checked by `run`): at most one writable disk per job
    (verify jobs have none), every writable disk inside the output directory, no disk attached twice in
    one job; plans that carry windows carry exactly the single pool's two."""
    problems = []
    output = Path(record['output']).resolve()
    for entry in record['jobs']:
        writable = [disk for disk, w in entry['disks'] if w]
        if len(writable) > 1:
            problems.append(f"{entry['name']}: {len(writable)} writable disks (at most 1 expected)")
        paths = [str(Path(d).resolve()) for d, _ in entry['disks']]
        if len(paths) != len(set(paths)):
            problems.append(f"{entry['name']}: a disk image is attached twice")
        for path in writable:
            if not Path(path).resolve().is_relative_to(output):
                problems.append(f"{entry['name']}: writable disk outside the output directory: {path}")
    if 'windows' in record and record['windows'] != ['OS', 'SystemOS']:
        problems.append(f"windows are {record.get('windows')}, expected the single pool's ['OS', 'SystemOS']")
    return problems


def plan_inventory(output, systemos, os_image, data, scanner):
    """The Mach-O inventory plan (the trust stage's input, checkable on any host): one KVM job mounts the
    SystemOS window, the OS window and the Data seed read-only and scans their mounted trees with the
    static scanner (SCANNER, compiled in the kit container; injected into the job's initramfs at run
    time), writing the raw MACHINV1 stream to a writable disk the host reads back."""
    output = Path(output).resolve()
    inputs = {'systemos': Path(systemos), 'os': Path(os_image), 'data': Path(data), 'scanner': Path(scanner)}
    problems = [f'{name} input path required' for name, path in inputs.items() if str(path) == '']
    output.mkdir(parents=True, exist_ok=True)
    if problems:
        raise PlanError('; '.join(problems))
    stream = output / 'inventory.bin'
    host_commands = [['truncate', '-s', str(256 * MIB), str(stream)]]
    jobs = [dict(name='macho-inventory', script=inventory_script(),
                 tools=[str(inputs['scanner'])],
                 disks=[[str(inputs['systemos']), False], [str(inputs['os']), False],
                        [str(inputs['data']), False], [str(stream), True]],
                 log=str(output / 'logs' / 'macho-inventory.log'))]
    return dict(schema=1, release=PIN['apfs_guest']['release'], output=str(output),
                host_commands=host_commands, jobs=jobs)


def run_plan(record, work, kernel=None, headers=None):
    """Every job of the plan in order, on a Linux host with /dev/kvm; the host commands are the
    orchestrator's (mkapfs, the shims tar), not repeated here."""
    if sys.platform != 'linux':
        raise Failed('the APFS helper VM runs on a Linux host with /dev/kvm (plan anywhere, run on Linux)')
    problems = check_plan(record)
    if problems:
        raise Failed('; '.join(problems))
    work = Path(work)
    work.mkdir(parents=True, exist_ok=True)
    guest = guest_root(work, work)
    release = PIN['apfs_guest']['release']
    kernel = kernel or next(guest.rglob(f'vmlinuz-{release}'), None)
    headers = headers or next((p for p in guest.rglob(f'linux-headers-{release}') if p.is_dir()), None)
    tools = Tools(work, release, kernel, headers)
    for entry in record['jobs']:
        disks = [(disk, writable) for disk, writable in entry['disks']]
        extra = [Path(p) for p in entry.get('tools', ())]
        job(tools, entry['name'], entry['script'], disks, entry['log'], extra=extra)


def cmd_mkapfs(label, uuid, size_mib, path):
    """mkapfs on the host (it only writes a file): one empty container with the volume name and UUID."""
    binary = Tools(Path(path).resolve().parent).mkapfs()
    run([binary, '-L', label, '-u', uuid, path])


def main(argv=None):
    import argparse
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest='cmd', required=True)
    p_plan = sub.add_parser('plan', help='the single-pool root and Data seed plan (any host, no QEMU)')
    for name in ('os', 'cryptex', 'app'):
        p_plan.add_argument('--' + name, type=Path, required=True)
    p_plan.add_argument('--overlay', type=Path, help='extra files staged into SystemOS and the Data seed')
    p_plan.add_argument('--shims', type=Path, required=True, help='tooling/k273/systemos-shims directory')
    p_plan.add_argument('--output', type=Path, required=True)
    p_plan.add_argument('--size-mib', type=int, default=6144)
    p_plan.add_argument('--data-size-mib', type=int, default=2048)
    p_plan.add_argument('--systemos-uuid', default=SYSTEMOS_UUID)
    p_plan.add_argument('--data-uuid', default=DATA_UUID)
    p_plan.add_argument('--seed-user', default='')
    p_plan.add_argument('--root-uuid', default='', help='the /chosen root-matching UUID (the ADT stage gets it)')
    p_plan.add_argument('--premounted', nargs='*', default=None,
                        help='volume UUIDs for the seed fstab (root and SystemOS)')
    p_plan.add_argument('--json', action='store_true')
    p_run = sub.add_parser('run', help='run every job of a plan (Linux host with /dev/kvm)')
    p_run.add_argument('plan', type=Path)
    p_run.add_argument('--work', type=Path, required=True, help='tools/kernel/headers work directory')
    p_run.add_argument('--kernel', type=Path, help='guest kernel image (default: from the pinned debs)')
    p_run.add_argument('--headers', type=Path, help='guest headers directory (default: from the pinned debs)')
    p_mk = sub.add_parser('mkapfs', help='mkapfs on the host: one empty named container')
    p_mk.add_argument('--label', required=True)
    p_mk.add_argument('--uuid', required=True)
    p_mk.add_argument('--size-mib', type=int, required=True)
    p_mk.add_argument('path', type=Path)
    args = parser.parse_args(argv)
    if args.cmd == 'plan':
        try:
            record = plan(args.output, args.os, args.cryptex, args.app, args.shims, args.overlay,
                          args.size_mib, args.data_size_mib, args.systemos_uuid, args.data_uuid,
                          args.seed_user, args.root_uuid, args.premounted)
        except PlanError as error:
            print(f'apfs plan: {error}', file=sys.stderr)
            return 1
        text = json.dumps(record, indent=2, default=str) + '\n'
        if args.json:
            sys.stdout.write(text)
        else:
            for entry in record['jobs']:
                disks = ' '.join(f'{Path(d).name}{"(rw)" if w else "(ro)"}' for d, w in entry['disks'])
                print(f"job {entry['name']}: {disks}")
            print(f"root manifest: {' '.join(str(c) for c in record['root_command'])}")
            print(f"{len(record['jobs'])} jobs, {len(record['host_commands'])} host commands; "
                  'write plan and safety guards inside')
        return 0
    if args.cmd == 'run':
        record = json.loads(args.plan.read_text())
        run_plan(record, args.work, args.kernel, args.headers)
        print(f"jobs done: {len(record['jobs'])}")
        return 0
    cmd_mkapfs(args.label, args.uuid, args.size_mib, args.path)
    return 0


def _binaries():
    """GNU tar and its libraries (busybox's tar keeps neither every owner nor every hard link)."""
    files = {shutil.which('tar')}
    for line in subprocess.check_output(['ldd', shutil.which('tar')], text=True).splitlines():
        for part in line.split():
            if part.startswith('/'):
                files.add(part)
    return sorted(Path(f) for f in files if f)


INIT = f"""#!/bin/busybox sh
/bin/busybox --install -s /bin
export PATH=/usr/bin:/bin
mount -t proc proc /proc
mount -t sysfs sys /sys
mount -t devtmpfs dev /dev
mkdir -p /tmp /m
mount -t tmpfs tmp /tmp
insmod /apfs.ko || {{ echo {FAILED} insmod; poweroff -f; }}
echo 3 > /proc/sys/kernel/printk
sh -e /job.sh
status=$?
sync
echo
if [ $status = 0 ]; then echo {OK}; else echo "{FAILED} $status"; fi
poweroff -f
"""


def initramfs(tools, script, path, extra=()):
    """The job initramfs: static busybox, GNU tar and its libraries, apfs.ko, init, the job script, and
    the job's EXTRA binaries (e.g. the trust stage's static scanner) at the initramfs root."""
    root = path.with_suffix('.d')
    if root.exists():
        shutil.rmtree(root)
    for directory in ('bin', 'dev', 'proc', 'sys', 'tmp', 'm', 'usr/bin'):
        (root / directory).mkdir(parents=True, exist_ok=True)
    busybox = shutil.which('busybox')
    if not busybox or 'statically linked' not in subprocess.check_output(['file', '-L', busybox], text=True):
        raise Failed('a static busybox is needed (Debian/Ubuntu: busybox-static)')
    shutil.copy2(busybox, root / 'bin/busybox')
    for binary in extra:
        binary = Path(binary)
        if not binary.is_file():
            raise Failed(f'job tool missing: {binary} (the trust stage compiles it first)')
        shutil.copy2(binary, root / binary.name)
        os.chmod(root / binary.name, 0o755)
    for binary in _binaries():
        target = root / str(binary).lstrip('/')
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(binary, target)
    shutil.copy2(tools.module(), root / 'apfs.ko')
    (root / 'init').write_text(INIT)
    (root / 'job.sh').write_text(script)
    os.chmod(root / 'init', 0o755)
    listing = subprocess.check_output(['find', '.', '-print0'], cwd=root)
    with open(path, 'wb') as out:
        subprocess.run(['cpio', '--quiet', '-o', '-H', 'newc', '-R', '0:0', '-0'], cwd=root, input=listing,
                       stdout=out, check=True)
    shutil.rmtree(root)
    return path


def job(tools, name, script, disks, log, memory_mib=4096, cpus=4, timeout=7200, ranges=None, extra=()):
    """Run SCRIPT with DISKS [(path, writable)] as /dev/vda...; console goes to LOG.

    RANGES optionally maps a disk index to an (offset, size) byte window; EXTRA are binaries copied
    into the initramfs root (the job's tools).
    """
    work = tools.work.parent
    image = initramfs(tools, script, work / f'{name}.initramfs', extra)
    command = ['qemu-system-x86_64', '-enable-kvm', '-cpu', 'host', '-m', str(memory_mib), '-smp', str(cpus),
               '-kernel', tools.kernel(), '-initrd', image, '-append', 'console=ttyS0 panic=-1 loglevel=3',
               '-nographic', '-no-reboot', '-nodefaults', '-serial', 'stdio']
    for index, (path, writable) in enumerate(disks):
        if not Path(path).is_file():
            raise Failed(f'guest disks must be regular image files: {path}')
        filename = str(Path(path).resolve()).replace(',', ',,')
        window = (f',offset={ranges[index][0]},size={ranges[index][1]}' if ranges and index in ranges else '')
        command += ['-drive', f'file={filename},format=raw{window},if=virtio,cache=writeback,aio=threads,'
                              f'readonly={"off" if writable else "on"},discard=unmap']
    print(f'helper {name}: ' + ' '.join(f'{Path(p).name}{"" if w else "(ro)"}' for p, w in disks), flush=True)
    with open(log, 'w') as out:
        try:
            result = subprocess.run([str(c) for c in command], stdin=subprocess.DEVNULL, stdout=out,
                                    stderr=subprocess.STDOUT, timeout=timeout, check=False)
        except subprocess.TimeoutExpired:
            raise Failed(f'helper {name}: no result in {timeout} s (log {log})') from None
    image.unlink()
    text = Path(log).read_text(errors='replace')
    if result.returncode or OK not in text.splitlines():
        tail = '\n'.join(text.splitlines()[-25:])
        raise Failed(f'helper {name} failed (log {log}):\n{tail}')
    return text


if __name__ == '__main__':
    sys.exit(main())

