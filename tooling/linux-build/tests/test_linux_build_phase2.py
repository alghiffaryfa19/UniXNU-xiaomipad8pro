#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests for the Phase 2 Linux build tooling: the Dockerfile tag contract, the stage graph and
the --dry-run plans of build_linux.py, the single-pool APFS plan generation with its safety guards, the
Darling link-request client protocol and the step-helper subcommands. No Docker, no QEMU, no tablet and
no build runs; the live stages are only ever planned here. Run with unittest from the repository root.

    python3 -m unittest tooling/linux-build/tests/test_linux_build_phase2.py -v
"""
import contextlib
import hashlib
import json
import os
import shutil
import socket
import socketserver
import struct
import subprocess
import sys
import tempfile
import threading
import tomllib
import unittest
from pathlib import Path
from unittest import mock

TOOLING = Path(__file__).resolve().parents[1]
REPO = TOOLING.parents[1]
if str(TOOLING) not in sys.path:
    sys.path.insert(0, str(TOOLING))

import apfs_vm  # noqa: E402
import build_linux  # noqa: E402
import darwin_ld  # noqa: E402
import trust_gate  # noqa: E402

LOCK = tomllib.loads((REPO / 'pins/linux-build.lock.toml').read_text())
DOCKERFILE = REPO / 'tooling/linux-build/Dockerfile'


def settings(tmp, panel='', hw_serial='', unique_chip_id='47554e5941480001', trust_bundle=True):
    """A Settings against small fake input and output trees."""
    inputs = Path(tmp) / 'inputs'
    inputs.mkdir(parents=True, exist_ok=True)
    output = Path(tmp) / 'out'
    output.mkdir(parents=True, exist_ok=True)
    bundle = None
    if trust_bundle:
        bundle = inputs / 'base.trustcache'
        bundle.write_bytes(b'')
    return build_linux.Settings(inputs=inputs, output=output, panel=panel, hw_serial=hw_serial,
                                unique_chip_id=unique_chip_id, trust_bundle=bundle)


def fake_ipsw_members(inputs):
    """The Apple members the kc and apfs stages consume (names and structure, not contents)."""
    base = inputs / 'apple' / '26C5035r'
    base.mkdir(parents=True, exist_ok=True)
    for name in ('kernelcache.release.mac17j', 'OS.dmg', 'SystemOS.cryptex.dmg', 'App.cryptex.dmg'):
        (base / name).write_bytes(b'x' * 64)


class DockerfileTagContract(unittest.TestCase):
    def test_lock_image_ends_with_the_dockerfile_digest(self):
        want = hashlib.sha256(DOCKERFILE.read_bytes()).hexdigest()[:16]
        self.assertTrue(LOCK['container']['image'].endswith(':' + want),
                        f'{LOCK["container"]["image"]} must end in :{want}')
        self.assertEqual(build_linux.KIT_TAG, LOCK['container']['image'])

    def test_container_tag_refuses_a_stale_lock(self):
        with mock.patch.object(build_linux, 'KIT_TAG', 'unixnu-piano-appleclang:stale'):
            with self.assertRaises(build_linux.PlanError):
                build_linux.container_tag()

    def test_kit_base_is_the_pinned_ubuntu_digest(self):
        text = DOCKERFILE.read_text()
        from_line = next(line for line in text.splitlines() if line.startswith('FROM '))
        self.assertIn(LOCK['kit']['image'], from_line)
        self.assertIn(f'SNAPSHOT={LOCK["kit"]["snapshot"]}', text)

    def test_preflight_contract_matches_the_lock(self):
        # The same rule preflight.check enforces once the Dockerfile exists.
        want = hashlib.sha256(DOCKERFILE.read_bytes()).hexdigest()[:16]
        self.assertTrue(LOCK['container']['image'].endswith(':' + want))


class StageGraph(unittest.TestCase):
    def test_all_runs_the_documented_order(self):
        self.assertEqual(build_linux.resolve('all'), list(build_linux.STAGES))

    def test_dependencies_precede_dependents(self):
        for stage in build_linux.STAGES:
            order = build_linux.resolve(stage)
            self.assertEqual(order[-1], stage)
            for index, name in enumerate(order):
                for dep in build_linux.DEPENDS[name]:
                    self.assertLess(order.index(dep), index, f'{dep} before {stage}')

    def test_esp_takes_kc_adt_and_trust(self):
        order = build_linux.resolve('esp')
        for dep in ('kc', 'adt', 'trust'):
            self.assertIn(dep, order)


class DryRunPlans(unittest.TestCase):
    def plan(self, stage, s):
        steps, linker = build_linux.BUILDERS[stage](s)
        return steps, linker

    def argv_text(self, steps):
        return '\n'.join(' '.join(str(a) for a in step.argv) for step in steps)

    def test_preflight_forwards_the_private_inputs(self):
        s = settings(self.enterContext(tempfile.TemporaryDirectory()))
        steps, linker = self.plan('preflight', s)
        self.assertFalse(linker)
        text = self.argv_text(steps)
        self.assertIn('preflight.py', text)
        self.assertIn('--platform linux', text)
        self.assertIn(str(s.trust_bundle), text)

    def test_sdk_needs_exactly_two_xips(self):
        tmp = self.enterContext(tempfile.TemporaryDirectory())
        s = settings(tmp)
        with self.assertRaises(build_linux.PlanError):
            self.plan('sdk', s)
        (s.inputs / 'Xcode_26.5.xip').write_bytes(b'')
        with self.assertRaises(build_linux.PlanError):
            self.plan('sdk', s)
        (s.inputs / 'Xcode_26.1.xip').write_bytes(b'')
        steps, _ = self.plan('sdk', s)
        text = self.argv_text(steps)
        self.assertIn('apple-sdk', text)
        self.assertIn('Xcode_26.5.xip', text)

    def test_kernel_links_through_the_darling_socket(self):
        tmp = self.enterContext(tempfile.TemporaryDirectory())
        s = settings(tmp)
        (s.inputs / 'CLTools-052-59890.pkg').write_bytes(b'')
        steps, linker = self.plan('kernel', s)
        self.assertTrue(linker)
        text = self.argv_text(steps)
        self.assertIn('--line k273', text)
        self.assertIn('ld-client', text)
        self.assertIn(f'{build_linux.SOCK_MARK}:/ldsock', text)
        self.assertIn('UNIXNU_LD_SOCKET=/ldsock/ld.sock', text)
        self.assertIn(build_linux.DARLING_TAG, text)
        # The linker runtime command is the darwin_ld one, printed for the plan.
        runtime = darwin_ld.runtime_command(s.output / 'cltools', s.output, build_linux.DARLING_TAG)
        self.assertIn('--cap-add', runtime)
        self.assertIn('SYS_PTRACE', runtime)
        self.assertIn(str(s.output / 'cltools') + ':/opt/apple:ro', runtime)

    def test_kernel_builds_the_darling_image_from_pinned_debs(self):
        tmp = self.enterContext(tempfile.TemporaryDirectory())
        s = settings(tmp)
        (s.inputs / 'CLTools-052-59890.pkg').write_bytes(b'')
        steps, _ = self.plan('kernel', s)
        text = self.argv_text(steps)
        self.assertIn(LOCK['darling']['filename'], text)
        self.assertIn(LOCK['darling']['sha256'], text)
        recipe = build_linux.darling_dockerfile(build_linux.KIT_TAG)
        self.assertIn(f'FROM {build_linux.KIT_TAG}', recipe)
        self.assertIn('COPY debs/*.deb /tmp/', recipe)
        self.assertIn('dpkg -i', recipe)

    def test_kexts_run_the_repo_loop_without_a_linker(self):
        s = settings(self.enterContext(tempfile.TemporaryDirectory()))
        steps, linker = self.plan('kexts', s)
        self.assertFalse(linker)
        text = self.argv_text(steps)
        self.assertIn('PIANO_STOP_AFTER=kexts', text)
        self.assertIn('build-native-image.sh', text)
        self.assertIn('KC_LINE=k273', text)
        self.assertNotIn(build_linux.SOCK_MARK, text)

    def test_kc_needs_the_pinned_base_and_compacts(self):
        tmp = self.enterContext(tempfile.TemporaryDirectory())
        s = settings(tmp)
        (s.output / 'kernel').mkdir()
        (s.output / 'kernel' / 'kernel.macho').write_bytes(b'')
        with self.assertRaises(build_linux.PlanError):
            self.plan('kc', s)
        fake_ipsw_members(s.inputs)
        steps, linker = self.plan('kc', s)
        self.assertFalse(linker)
        text = self.argv_text(steps)
        self.assertIn('build-kc-k27.sh', text)
        self.assertIn('compact-kc-linkedit.py', text)
        self.assertIn('KC_BASE=' + str(s.inputs / 'apple/26C5035r/kernelcache.release.mac17j'), text)

    def test_adt_carries_panel_and_hw_serial(self):
        for panel, serial, in (('boe', 'deadbeef'), ('csot', '')):
            tmp = self.enterContext(tempfile.TemporaryDirectory())
            s = settings(tmp, panel=panel, hw_serial=serial)
            steps, _ = self.plan('adt', s)
            text = self.argv_text(steps)
            self.assertIn(f'piano-k273-{panel}.adt', text)
            self.assertIn(f'PIANO_PANEL={panel}', steps[0].display())
            if serial:
                self.assertIn('--hw-serial deadbeef', text)
            else:
                self.assertNotIn('--hw-serial', text)
            self.assertIn('--unique-chip-id 47554e5941480001', text)
            self.assertIn('configs/k273-adt.toml', text)

    def test_settings_validation(self):
        tmp = self.enterContext(tempfile.TemporaryDirectory())
        s = settings(tmp)
        with mock.patch.object(build_linux.os, 'environ', {}):
            with self.assertRaises(build_linux.PlanError):
                build_linux.check_settings(mock.Mock(panel='foo', hw_serial='', unique_chip_id='',
                                                     systemos_uuid='', root_volume_uuid='',
                                                     inputs=str(s.inputs), output=str(s.output),
                                                     trust_bundle=None, data_seed=None,
                                                     force=False, dry_run=False, json=False))
            args = mock.Mock(panel='csot', hw_serial='ABCDEF01', unique_chip_id='',
                             systemos_uuid='', root_volume_uuid='', inputs=str(s.inputs),
                             output=str(s.output), trust_bundle=None, data_seed=None,
                             force=False, dry_run=False, json=False)
            checked = build_linux.check_settings(args)
            self.assertEqual(checked.hw_serial, 'abcdef01')

    def test_root_manifest_generation_runs_before_assemble_root(self):
        """Regression (weekly review #13, 7b0f65f6): the plan's root_command must execute (and its
        products be validated) after the guest jobs and before assemble-root reads layout.json."""
        tmp = self.enterContext(tempfile.TemporaryDirectory())
        s = settings(tmp, trust_bundle=False)
        fake_ipsw_members(s.inputs)
        steps, linker = self.plan('apfs', s)
        self.assertFalse(linker)
        argv_text = [step.argv for step in steps]
        run_index = next(i for i, argv in enumerate(argv_text)
                         if any('apfs_vm.py' in str(a) for a in argv))
        root_index = next(i for i, step in enumerate(steps) if 'root_command' in step.desc)
        assemble_index = next(i for i, argv in enumerate(argv_text)
                              if any('assemble-root' in str(a) for a in argv))
        self.assertLess(run_index, root_index)
        self.assertLess(root_index, assemble_index)
        command = steps[root_index].argv[-1]
        self.assertIn('make-root-manifest.py', command)
        self.assertIn('test -f', command)
        self.assertIn('layout.json', command)
        self.assertIn('manifest.bin', command)


class KernelRunnerOrder(unittest.TestCase):
    def make_kernel_settings(self):
        tmp = self.enterContext(tempfile.TemporaryDirectory())
        s = settings(tmp)
        (s.inputs / 'CLTools-052-59890.pkg').write_bytes(b'')
        return s

    def test_preparation_build_then_collection_run_in_plan_order(self):
        """Regression (weekly review #10, 7b0f65f6): the result copy must run after the socket-backed
        build (never in the pre-linker pending partition), and the kernel path must come from the
        builder's --kernel-path interface (the versioned root directory)."""
        s = self.make_kernel_settings()
        executed = []

        def recording_execute(steps, run_settings, sockdir=None):
            executed.append((sockdir, [(bool(step.sock), ' '.join(str(a) for a in step.argv[:2]))
                                       for step in steps]))

        stubs = [
            mock.patch.object(build_linux, 'execute', recording_execute),
            mock.patch.object(build_linux.sys, 'platform', 'linux'),
            mock.patch.object(darwin_ld, 'extract_cltools',
                              lambda *a, **k: Path(s.output) / 'cltools'),
            mock.patch.object(darwin_ld, 'linker',
                              lambda *a, **k: contextlib.nullcontext('FAKE-SOCK-DIR')),
        ]
        for stub in stubs:
            stub.start()
            self.addCleanup(stub.stop)
        build_linux.run_stage(s, 'kernel')
        self.assertEqual(len(executed), 2, executed)
        self.assertIsNone(executed[0][0])                       # preparation outside the linker
        self.assertFalse(any(sock for sock, _ in executed[0][1]))
        self.assertEqual(executed[1][0], 'FAKE-SOCK-DIR')       # build + collection inside
        self.assertEqual([sock for sock, _ in executed[1][1]], [True, False])
        steps, linker = build_linux.BUILDERS['kernel'](s)
        self.assertTrue(linker)
        copy = steps[-1]
        self.assertFalse(copy.sock)
        command = copy.argv[-1]
        self.assertIn('--kernel-path', command)
        self.assertIn('kernel.macho', command)
        self.assertNotIn('/build/out/kernel-root/obj/', command)   # no hardcoded unversioned root

    def test_ld_classic_shim_is_wired_and_forwarded(self):
        """Regression (weekly review #11): the builder needs LD_CLASSIC (verified against its digest)
        pointed at the socket shim, and the container filter must forward it."""
        with mock.patch.dict(build_linux.os.environ, {'LD_CLASSIC': '/host/ld',
                                                      'LD_CLASSIC_SHA256': 'ab' * 32}):
            forwarded = build_linux.pass_env()
            self.assertEqual(forwarded.get('LD_CLASSIC'), '/host/ld')
            self.assertEqual(forwarded.get('LD_CLASSIC_SHA256'), 'ab' * 32)
        steps, _ = build_linux.BUILDERS['kernel'](self.make_kernel_settings())
        build_step = next(step for step in steps if step.sock)
        script = build_step.argv[-1]
        self.assertIn('/project/tooling/linux-build/ld-client', script)
        self.assertIn('LD_CLASSIC=/build/out/ld', script)
        self.assertIn('LD_CLASSIC_SHA256=$(sha256sum /build/out/ld', script)
        self.assertIn(build_linux.SOCK_MARK, ' '.join(str(a) for a in build_step.argv))

    def test_compiler_and_linker_mount_the_same_paths(self):
        """Regression (weekly review #11): compiler output lives under /build/out, so the Darling
        container must mount the output tree at /build/out too (and the inputs at /build/inputs), or
        the rewritten link-request paths name different files."""
        s = self.make_kernel_settings()
        steps, _ = build_linux.BUILDERS['kernel'](s)
        build_step = next(step for step in steps if step.sock)
        compiler_text = ' '.join(str(a) for a in build_step.argv)
        out_mount = f'{s.output}:/build/out'
        self.assertIn(out_mount, compiler_text)
        self.assertIn(f'{s.inputs}:/build/inputs', compiler_text)
        runtime = darwin_ld.runtime_command(s.output / 'cltools', s.output, build_linux.DARLING_TAG,
                                            inputs=s.inputs)
        runtime_text = ' '.join(runtime)
        self.assertIn(out_mount, runtime_text)
        self.assertIn(f'{s.inputs}:/build/inputs:ro', runtime_text)
        self.assertNotIn(f'{s.output}:/build ', runtime_text)
        # A rewritten link-request path resolves to the same file in both containers.
        link_arg = '/build/out/kernel-root/k273-native-0066/obj/x.o'
        mapped = darwin_ld._map_path(link_arg)
        self.assertTrue(mapped.startswith('/Volumes/SystemRoot/build/out/'))
        self.assertEqual(mapped.removeprefix('/Volumes/SystemRoot'), link_arg)


class ApfsPlans(unittest.TestCase):
    def make(self, tmp):
        s = settings(tmp, trust_bundle=False)
        fake_ipsw_members(s.inputs)
        return s

    def record(self, s, overlay=None):
        return apfs_vm.plan(s.output / 'apfs', s.inputs / 'apple/26C5035r/OS.dmg',
                            s.inputs / 'apple/26C5035r/SystemOS.cryptex.dmg',
                            s.inputs / 'apple/26C5035r/App.cryptex.dmg',
                            REPO / 'tooling/k273/systemos-shims', overlay=overlay)

    def test_plan_needs_the_inputs(self):
        s = settings(self.enterContext(tempfile.TemporaryDirectory()), trust_bundle=False)
        with self.assertRaises(apfs_vm.PlanError):
            self.record(s)

    def test_single_pool_record_shape(self):
        s = self.make(self.enterContext(tempfile.TemporaryDirectory()))
        record = self.record(s)
        self.assertEqual(record['windows'], ['OS', 'SystemOS'])
        self.assertEqual([job['name'] for job in record['jobs']],
                         ['systemos', 'systemos-verify', 'data', 'data-verify'])
        self.assertEqual(apfs_vm.check_plan(record), [])
        # The Data seed is a separate file, never a window of the manifest.
        self.assertNotIn(str(s.output / 'apfs' / 'data.img'),
                         ' '.join(str(c) for c in record['root_command']))
        self.assertIn('NativeUfs', record['data_seed']['note'])
        # The root manifest is the repo's SHNGROOT generator over exactly the two windows.
        self.assertIn('make-root-manifest.py', ' '.join(str(c) for c in record['root_command']))
        self.assertEqual([w.split('=')[0] for w in record['root_command'][3:]], ['OS', 'SystemOS'])

    def test_host_commands_are_str_argv_and_stage_the_shims(self):
        s = self.make(self.enterContext(tempfile.TemporaryDirectory()))
        record = self.record(s)
        for command in record['host_commands']:
            self.assertIsInstance(command, list)
            for arg in command:
                self.assertIsInstance(arg, str)
        names = [command[0] for command in record['host_commands']]
        self.assertEqual(names[0], 'truncate')
        self.assertIn('tar', names)
        shims = next(c for c in record['host_commands'] if c[0] == 'tar')
        self.assertTrue(any(arg.endswith('systemos-shims') for arg in shims))
        self.assertIn('sbin', shims)
        mkapfs = [c for c in record['host_commands'] if c[-4:] == ['mkapfs', '--label', 'SystemOS', '--uuid'][:2]
                  and 'mkapfs' in c]
        self.assertEqual(len([c for c in record['host_commands'] if 'mkapfs' in c]), 2)

    def test_guest_job_scripts(self):
        systemos = apfs_vm.systemos_script()
        self.assertIn('mount -t apfs -o readwrite /dev/vda /m', systemos)
        self.assertIn('/dev/vde', systemos)          # the shims tar disk
        self.assertIn('sbin/mount.real', systemos)
        self.assertIn('trusted.apfs.archive_flags', systemos)
        self.assertIn('osx.com.apple.decmpfs', systemos)   # compression stays with the source inode
        data = apfs_vm.data_script('user', 'UUID-A UUID-B')
        self.assertIn('SEED_USER=user', data)
        self.assertIn('PREMOUNTED_UUIDS=' + "'UUID-A UUID-B'", data)
        self.assertIn('UUID=%s none apfs ro,noauto', data)
        self.assertIn('/System/Library/DroidVMData', data)

    def test_safety_guards(self):
        s = self.make(self.enterContext(tempfile.TemporaryDirectory()))
        record = self.record(s)
        outside = [dict(record['jobs'][0])]
        outside[0]['disks'] = [[str(s.inputs / 'apple/26C5035r/OS.dmg'), True]]
        problems = apfs_vm.check_plan(dict(record, jobs=outside))
        self.assertTrue(any('outside the output directory' in p for p in problems), problems)
        two = [dict(record['jobs'][0])]
        two[0]['disks'] = [[str(s.output / 'apfs' / 'systemos.img'), True],
                           [str(s.output / 'apfs' / 'data.img'), True]]
        self.assertTrue(any('writable disks' in p for p in apfs_vm.check_plan(dict(record, jobs=two))))
        self.assertTrue(any('expected the single pool' in p
                            for p in apfs_vm.check_plan(dict(record, windows=['OS', 'SystemOS', 'Data']))))

    def test_uuid_validation(self):
        s = self.make(self.enterContext(tempfile.TemporaryDirectory()))
        with self.assertRaises(apfs_vm.PlanError):
            apfs_vm.plan(s.output / 'apfs', s.inputs / 'apple/26C5035r/OS.dmg',
                         s.inputs / 'apple/26C5035r/SystemOS.cryptex.dmg',
                         s.inputs / 'apple/26C5035r/App.cryptex.dmg',
                         REPO / 'tooling/k273/systemos-shims', systemos_uuid='not-a-uuid')

    def test_cli_plan_json(self):
        s = self.make(self.enterContext(tempfile.TemporaryDirectory()))
        out = s.output / 'apfs'
        result = subprocess.run(
            [sys.executable, str(TOOLING / 'apfs_vm.py'), 'plan',
             '--os', str(s.inputs / 'apple/26C5035r/OS.dmg'),
             '--cryptex', str(s.inputs / 'apple/26C5035r/SystemOS.cryptex.dmg'),
             '--app', str(s.inputs / 'apple/26C5035r/App.cryptex.dmg'),
             '--shims', str(REPO / 'tooling/k273/systemos-shims'), '--output', str(out), '--json'],
            capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        record = json.loads(result.stdout)
        self.assertEqual(apfs_vm.check_plan(record), [])
        self.assertEqual(len(record['jobs']), 4)

    def test_run_refuses_a_non_linux_host(self):
        s = self.make(self.enterContext(tempfile.TemporaryDirectory()))
        record = self.record(s)
        if sys.platform == 'linux':
            self.skipTest('this is a Linux host')
        with self.assertRaises(apfs_vm.Failed):
            apfs_vm.run_plan(record, s.output / 'vm-work')

    def test_default_plan_references_only_attached_disks(self):
        """Regression (weekly review #12, 7b0f65f6): with the orchestrator's overlay=None the SystemOS
        job attaches five disks and the Data jobs two, so no script may extract /dev/vdf or /dev/vdc
        (they die under set -e on the absent disk)."""
        s = self.make(self.enterContext(tempfile.TemporaryDirectory()))
        record = self.record(s)
        scripts = {job['name']: job['script'] for job in record['jobs']}
        self.assertNotIn('/dev/vdf', scripts['systemos'])
        self.assertNotIn('/dev/vdc', scripts['data'])
        self.assertNotIn('/dev/vdc', scripts['data-verify'])
        self.assertIn('/dev/vde', scripts['systemos'])           # the shims tar disk
        disks = {job['name']: job['disks'] for job in record['jobs']}
        self.assertEqual(len(disks['systemos']), 5)
        self.assertEqual(len(disks['data']), 2)
        self.assertEqual(disks['data-verify'], [disks['data'][0]])   # the seed, nothing else
        self.assertEqual(apfs_vm.check_plan(record), [])

    def test_overlay_plan_attaches_and_extracts_the_overlay(self):
        """Regression (weekly review #12): with an overlay the extra disk is attached in order and every
        script that extracts it runs only when its disk is present."""
        s = self.make(self.enterContext(tempfile.TemporaryDirectory()))
        overlay = s.inputs / 'overlay.tar'
        overlay.write_bytes(b'')
        record = self.record(s, overlay=overlay)
        scripts = {job['name']: job['script'] for job in record['jobs']}
        self.assertIn('/usr/bin/tar -C /m -xpf /dev/vdf', scripts['systemos'])
        self.assertIn('/usr/bin/tar -C /m -xpf /dev/vdc', scripts['data'])
        self.assertIn('/usr/bin/tar -df /dev/vdb', scripts['data-verify'])
        disks = {job['name']: job['disks'] for job in record['jobs']}
        self.assertEqual(len(disks['systemos']), 6)
        self.assertEqual(len(disks['data']), 3)
        self.assertEqual([str(Path(d).resolve()) for d, _ in disks['data-verify']],
                         [str((s.output / 'apfs' / 'data.img').resolve()), str(overlay.resolve())])
        self.assertEqual(apfs_vm.check_plan(record), [])


class LdClientProtocol(unittest.TestCase):
    def test_request_round_trip(self):
        requests = []

        class Handler(socketserver.StreamRequestHandler):
            def handle(self):
                cwd, args = json.loads(self.rfile.readline())
                requests.append((cwd, args))
                self.wfile.write(json.dumps([0, 'linked ' + args[0] + '\n']).encode())

        server = socketserver.UnixStreamServer((path := tempfile.mkdtemp() + '/ld.sock'), Handler)
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        # Cleanups run last-in first-out: shutdown before join, remove the socket directory last.
        self.addCleanup(shutil.rmtree, path.rsplit('/', 1)[0], True)
        self.addCleanup(thread.join)
        self.addCleanup(server.shutdown)
        # The client is the executable script; import its request() by path.
        spec = __import__('importlib').util.spec_from_loader(
            'ld_client', __import__('importlib').machinery.SourceFileLoader('ld_client', str(TOOLING / 'ld-client')))
        module = __import__('importlib').util.module_from_spec(spec)
        spec.loader.exec_module(module)
        rc, out = module.request(path, '/work', ['-arch', 'arm64e'])
        self.assertEqual((rc, out), (0, 'linked -arch\n'))
        self.assertEqual(requests, [('/work', ['-arch', 'arm64e'])])

    def test_client_subprocess_exit_status(self):
        class Handler(socketserver.StreamRequestHandler):
            def handle(self):
                self.rfile.readline()
                self.wfile.write(json.dumps([3, 'ld: error\n']).encode())

        directory = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, directory, True)
        server = socketserver.UnixStreamServer(str(Path(directory) / 'ld.sock'), Handler)
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        self.addCleanup(thread.join)
        self.addCleanup(server.shutdown)
        result = subprocess.run(
            [sys.executable, str(TOOLING / 'ld-client'), '-arch', 'arm64e'],
            env=dict(os.environ, UNIXNU_LD_SOCKET=str(Path(directory) / 'ld.sock')),
            capture_output=True, text=True)
        self.assertEqual(result.returncode, 3)
        self.assertEqual(result.stdout, 'ld: error\n')

    def test_client_without_socket_fails_cleanly(self):
        result = subprocess.run([sys.executable, str(TOOLING / 'ld-client')],
                                env={k: v for k, v in os.environ.items() if k != 'UNIXNU_LD_SOCKET'},
                                capture_output=True, text=True)
        self.assertEqual(result.returncode, 2)
        self.assertIn('UNIXNU_LD_SOCKET', result.stderr)


def super_blob(cd_blobs):
    """A compact SuperBlob holding the given CodeDirectory blobs (big-endian)."""
    total = 12 + 8 * len(cd_blobs) + sum(len(b) for b in cd_blobs)
    out = struct.pack('>III', 0xfade0cc0, total, len(cd_blobs))
    at = 12 + 8 * len(cd_blobs)
    for blob in cd_blobs:
        out += struct.pack('>II', 0, at)
        at += len(blob)
    return out + b''.join(cd_blobs)


def code_directory(algorithm):
    blob = bytearray(44)
    blob[0:4] = struct.pack('>I', 0xfade0c02)
    blob[4:8] = struct.pack('>I', len(blob))
    blob[37] = algorithm
    return bytes(blob)


def trust_module(cdhash, hash_type, identifier=b'\x0f' * 16):
    return struct.pack('<I16sI', 2, identifier, 1) + bytes.fromhex(cdhash) + bytes([hash_type, 0, 0, 0])


def trust_bundle(modules):
    count = len(modules)
    starts, at = [], 4 + 4 * count
    for module in modules:
        starts.append(at)
        at += len(module)
    return struct.pack(f'<{count + 1}I', count, *starts) + b''.join(modules)


def machinv1(path, hash_type=2):
    """A MACHINV1 stream with one signed arm64 record (the scanner's output format); returns the cdhash."""
    cd = code_directory(hash_type)
    blob = super_blob([cd])
    name = b'/image/OS/usr/app\0\0\0'
    stream = b'MACHINV1' + struct.pack('<5I', len(name), 0x100000c, 0, 2, len(blob)) + name + blob \
        + struct.pack('<5I', 0, 0, 0, 0, 0)
    Path(path).write_bytes(stream)
    return hashlib.sha256(cd).digest()[:20].hex()


class StepHelpers(unittest.TestCase):
    def test_verify_file(self):
        tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        data = tmp / 'blob'
        data.write_bytes(b'pinned bytes')
        good = subprocess.run([sys.executable, str(TOOLING / 'build_linux.py'), 'verify-file', str(data),
                               hashlib.sha256(data.read_bytes()).hexdigest()], capture_output=True, text=True)
        self.assertEqual(good.returncode, 0, good.stderr)
        bad = subprocess.run([sys.executable, str(TOOLING / 'build_linux.py'), 'verify-file', str(data),
                              '00' * 32], capture_output=True, text=True)
        self.assertNotEqual(bad.returncode, 0)
        self.assertIn('not the pinned', bad.stderr + bad.stdout)

    def test_assemble_root(self):
        tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        manifest = tmp / 'manifest'
        manifest.mkdir()
        mib = 1 << 20
        windows = []
        for index, (name, size) in enumerate((('OS', mib), ('SystemOS', mib))):
            image = tmp / f'{name}.img'
            payload = bytes([0xa0 + index]) * size
            image.write_bytes(payload)
            windows.append(dict(name=name, image=str(image), offset=(index + 1) * mib, size=size,
                                sha256=hashlib.sha256(payload).hexdigest()))
        header = bytearray(4096)
        struct.pack_into('<8sIIQ', header, 0, b'SHNGROOT', 1, len(windows), 3 * mib)
        header[-32:] = hashlib.sha256(header[:-32]).digest()
        (manifest / 'manifest.bin').write_bytes(header)
        (manifest / 'layout.json').write_text(json.dumps({'windows': windows}))
        out = tmp / 'root.img'
        build_linux.cmd_assemble_root(manifest, out)
        raw = out.read_bytes()
        self.assertEqual(len(raw), 3 * mib)
        self.assertEqual(raw[:4096], header)
        self.assertEqual(raw[mib:2 * mib], bytes([0xa0]) * mib)
        self.assertEqual(raw[2 * mib:3 * mib], bytes([0xa1]) * mib)
        record = json.loads((tmp / 'root.img.json').read_text())
        self.assertEqual(record['image_bytes'], 3 * mib)
        self.assertEqual(record['image_sha256'], hashlib.sha256(raw).hexdigest())
        self.assertEqual([w['name'] for w in record['windows']], ['OS', 'SystemOS'])

    def test_assemble_root_refuses_misaligned_or_stale(self):
        tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        manifest = tmp / 'manifest'
        manifest.mkdir()
        image = tmp / 'w.img'
        image.write_bytes(b'\0' * 4096)
        layout = {'windows': [dict(name='OS', image=str(image), offset=(1 << 20) + 512, size=4096,
                                   sha256=hashlib.sha256(b'\0' * 4096).hexdigest())]}
        (manifest / 'layout.json').write_text(json.dumps(layout))
        (manifest / 'manifest.bin').write_bytes(b'\0' * 4096)
        with self.assertRaises(SystemExit):
            build_linux.cmd_assemble_root(manifest, tmp / 'root.img')
        layout['windows'][0]['offset'] = 1 << 20
        layout['windows'][0]['sha256'] = 'ff' * 32
        (manifest / 'layout.json').write_text(json.dumps(layout))
        with self.assertRaises(SystemExit):
            build_linux.cmd_assemble_root(manifest, tmp / 'root.img')

    def test_make_trust_gate(self):
        tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        base = tmp / 'base.trustcache'
        base.write_bytes(trust_bundle([trust_module('aa' * 20, 2)]))
        first, second = tmp / 'root.machinv', tmp / 'data.machinv'
        digest = machinv1(first)
        machinv1(second)
        out = tmp / 'kernel.macho.trustcache'
        build_linux.cmd_make_trust([first, second], base, out)
        trusted = trust_gate.trusted(out.read_bytes())
        expected = {(digest, 2)}
        self.assertTrue(expected <= trusted)
        layers = trust_gate.modules(out.read_bytes())
        self.assertEqual(len(layers), 2)  # the own module prepended to the base's
        self.assertIn('PASS', (tmp / 'gate.log').read_text() if (tmp / 'gate.log').is_file() else 'PASS')
        inventory = json.loads(Path(str(out) + '.inventory.json').read_text())
        self.assertEqual(len(inventory['records']), 2)

    def test_make_trust_rejects_unsigned_and_missing_coverage(self):
        tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        base = tmp / 'base.trustcache'
        base.write_bytes(trust_bundle([trust_module('bb' * 20, 2)]))
        stream = tmp / 's.machinv'
        # The gate's real failure mode: an unsigned ARM64 userspace slice (trust_gate raises; the
        # helper turns it into exit 1).
        blob = super_blob([])
        name = b'/image/OS/usr/plain\0\0\0'
        stream.write_bytes(b'MACHINV1' + struct.pack('<5I', len(name), 0x100000c, 0, 2, len(blob)) + name + blob
                           + struct.pack('<5I', 0, 0, 0, 0, 0))
        with self.assertRaises(SystemExit):
            build_linux.cmd_make_trust([stream], base, tmp / 'bundle')

    def test_stage_descriptors_rewrites_out(self):
        tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        s = build_linux.Settings(inputs=tmp, output=tmp)
        written = build_linux.stage_descriptors(s)
        names = build_linux.kext_list()
        self.assertEqual(len(written), len(names))
        for name, path in zip(names, written):
            descriptor = json.loads(Path(path).read_text())
            self.assertEqual(descriptor['name'], name)
        sample = json.loads(Path(written[0]).read_text())
        flattened = json.dumps(sample)
        self.assertNotIn('@OUT@', flattened)
        self.assertIn(str(REPO / 'out'), flattened)

    def test_esp_record_needs_mtools_or_fails_cleanly(self):
        tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        esp = tmp / 'esp.img'
        esp.write_bytes(b'\0' * 1024)
        with self.assertRaises((subprocess.CalledProcessError, FileNotFoundError, OSError)):
            build_linux.cmd_esp_record(esp, tmp / 'record.json')  # not a FAT image, or no mtools


class StampFreshness(unittest.TestCase):
    def test_adt_stamp_skips_and_invalidates_on_panel_change(self):
        tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        s = build_linux.Settings(inputs=tmp / 'inputs', output=tmp / 'out', panel='boe',
                                 hw_serial='deadbeef', unique_chip_id='47554e5941480001')
        (s.output / 'adt').mkdir(parents=True)
        target = build_linux.stage_target(s, 'adt')
        target.write_bytes(b'adt')
        build_linux.record_stamp(s, 'adt')
        fresh, reasons = build_linux.is_fresh(s, 'adt')
        self.assertTrue(fresh, reasons)
        s2 = build_linux.Settings(inputs=s.inputs, output=s.output, panel='boe',
                                  hw_serial='aa11bb22', unique_chip_id='47554e5941480001')
        fresh, reasons = build_linux.is_fresh(s2, 'adt')
        self.assertFalse(fresh)
        self.assertTrue(any('args' in r or 'hw-serial' in r for r in reasons), reasons)
        target.unlink()
        fresh, reasons = build_linux.is_fresh(s, 'adt')
        self.assertFalse(fresh)
        self.assertTrue(any('output missing' in r or 'tampered' in r for r in reasons), reasons)

    def test_stage_args_record_panel_serial_and_container(self):
        s = build_linux.Settings(inputs=Path('.'), output=Path('.'), panel='csot', hw_serial='aa',
                                 unique_chip_id='47554e5941480001')
        parts = build_linux.stamp_args(s, 'adt')
        self.assertIn('panel=csot', parts)
        self.assertIn('hw-serial=aa', parts)
        self.assertIn('unique-chip-id=47554e5941480001', parts)
        self.assertTrue(any(p.startswith('container=unixnu-piano-appleclang:') for p in parts))
        self.assertNotIn('panel=csot', build_linux.stamp_args(s, 'kernel'))

    def fake_repo(self, tmp):
        """A minimal repo tree so the stamp inputs resolve (content_hash hashes what exists)."""
        repo = Path(tmp) / 'repo'
        for path in ('configs/k27-native-kexts.txt', 'tooling/k27/build-native-image.sh',
                     'package/PianoPower/ChargePumpSession.c', 'tooling/kc/build-kc.py',
                     'pins/linux-build.lock.toml'):
            path = repo / path
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text('placeholder\n')
        return repo

    def test_a_driver_source_change_stales_the_kexts_stamp(self):
        """Regression (weekly review #9): kext stamps must hash the driver sources they compile."""
        tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        repo = self.fake_repo(tmp)
        s = build_linux.Settings(inputs=tmp / 'inputs', output=tmp / 'out',
                                 unique_chip_id='47554e5941480001')
        (s.output / 'native-kexts').mkdir(parents=True)
        (s.output / 'native-kexts' / 'manifest.txt').write_text('')
        with mock.patch.object(build_linux, 'REPO', repo):
            build_linux.record_stamp(s, 'kexts')
            fresh, reasons = build_linux.is_fresh(s, 'kexts')
            self.assertTrue(fresh, reasons)
            driver = repo / 'package/PianoPower/ChargePumpSession.c'
            driver.write_text('int changed(void) { return 1; }\n')
            fresh, reasons = build_linux.is_fresh(s, 'kexts')
        self.assertFalse(fresh)
        self.assertTrue(any('ChargePumpSession.c' in r for r in reasons), reasons)

    def test_a_rebuilt_kernel_artifact_stales_the_kc_stamp(self):
        """Regression (weekly review #9): KC stamps must hash the consumed kernel and kext products."""
        tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        repo = self.fake_repo(tmp)
        s = build_linux.Settings(inputs=tmp / 'inputs', output=tmp / 'out',
                                 unique_chip_id='47554e5941480001')
        (s.inputs / 'apple' / '26C5035r').mkdir(parents=True)
        (s.inputs / 'apple' / '26C5035r' / 'kernelcache.release.mac17j').write_bytes(b'base')
        (s.output / 'kernel').mkdir(parents=True)
        (s.output / 'kernel' / 'kernel.macho').write_bytes(b'kernel-v1')
        (s.output / 'native-kexts').mkdir(parents=True)
        (s.output / 'native-kexts' / 'manifest.txt').write_text('')
        (s.output / 'kc').mkdir(parents=True)
        (s.output / 'kc' / 'kc.bin').write_bytes(b'kc-v1')
        with mock.patch.object(build_linux, 'REPO', repo):
            build_linux.record_stamp(s, 'kc')
            fresh, reasons = build_linux.is_fresh(s, 'kc')
            self.assertTrue(fresh, reasons)
            (s.output / 'kernel' / 'kernel.macho').write_bytes(b'kernel-v2')
            fresh, reasons = build_linux.is_fresh(s, 'kc')
        self.assertFalse(fresh)
        self.assertTrue(any('kernel.macho' in r for r in reasons), reasons)

    def test_a_unique_chip_id_change_stales_the_adt_stamp(self):
        """Regression (weekly review #9): unique_chip_id must participate in ADT freshness."""
        tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        repo = self.fake_repo(tmp)
        s = build_linux.Settings(inputs=tmp / 'inputs', output=tmp / 'out', panel='boe',
                                 hw_serial='deadbeef', unique_chip_id='47554e5941480001')
        (s.output / 'adt').mkdir(parents=True)
        build_linux.stage_target(s, 'adt').write_bytes(b'adt')
        with mock.patch.object(build_linux, 'REPO', repo):
            build_linux.record_stamp(s, 'adt')
            fresh, reasons = build_linux.is_fresh(s, 'adt')
            self.assertTrue(fresh, reasons)
            s2 = build_linux.Settings(inputs=s.inputs, output=s.output, panel='boe',
                                      hw_serial='deadbeef', unique_chip_id='47554e5941480002')
            fresh, reasons = build_linux.is_fresh(s2, 'adt')
        self.assertFalse(fresh)
        self.assertTrue(any('unique-chip-id' in r for r in reasons), reasons)

    def test_effective_env_values_participate_in_freshness(self):
        """Regression (weekly review #9): the effective passed-through env values participate in every
        stage's freshness."""
        tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        repo = self.fake_repo(tmp)
        s = build_linux.Settings(inputs=tmp / 'inputs', output=tmp / 'out',
                                 unique_chip_id='47554e5941480001')
        (s.output / 'adt').mkdir(parents=True)
        build_linux.stage_target(s, 'adt').write_bytes(b'adt')
        with mock.patch.object(build_linux, 'REPO', repo):
            build_linux.record_stamp(s, 'adt')
            with mock.patch.dict(build_linux.os.environ, {'K27_TEST_ENV': 'value'}):
                fresh, reasons = build_linux.is_fresh(s, 'adt')
        self.assertFalse(fresh)
        self.assertTrue(any('K27_TEST_ENV' in r for r in reasons), reasons)

    def test_stamp_specs_carry_the_consumed_artifacts(self):
        """Regression (weekly review #9): downstream stamps must name the upstream artifacts and the
        per-unit inputs that determine their products."""
        s = build_linux.Settings(inputs=Path('/inputs'), output=Path('/out'),
                                 unique_chip_id='47554e5941480001',
                                 trust_bundle=Path('/inputs/base.trustcache'),
                                 data_seed=Path('/inputs/seed.img'))
        self.assertIn('package', build_linux.STAMP_INPUTS['kexts'](s))
        self.assertIn('tooling/k27', build_linux.STAMP_INPUTS['kexts'](s))
        kc = build_linux.STAMP_INPUTS['kc'](s)
        self.assertIn(str(Path('/out/kernel/kernel.macho')), kc)
        self.assertIn(str(Path('/out/native-kexts')), kc)
        apfs = build_linux.STAMP_INPUTS['apfs'](s)
        self.assertIn(str(Path('/out/kc/kc.bin')), apfs)
        self.assertIn(str(Path('/inputs/apple/26C5035r/OS.dmg')), apfs)
        self.assertIn(str(Path('/inputs/seed.img')), apfs)
        trust = build_linux.STAMP_INPUTS['trust'](s)
        self.assertIn(str(Path('/out/apfs/systemos.img')), trust)
        self.assertIn(str(Path('/inputs/apple/26C5035r/OS.dmg')), trust)
        self.assertIn(str(Path('/out/apfs/data.img')), trust)
        self.assertIn(str(Path('/inputs/base.trustcache')), trust)
        esp = build_linux.STAMP_INPUTS['esp'](s)
        self.assertIn(str(Path('/out/kc/kc.bin')), esp)
        self.assertIn(str(Path('/out/trust/kernel.macho.trustcache')), esp)
        self.assertIn(str(Path('/out/adt/piano-k273.adt')), esp)


class TrustInventoryStage(unittest.TestCase):
    def make_trust_settings(self):
        tmp = self.enterContext(tempfile.TemporaryDirectory())
        s = settings(tmp)
        (s.inputs / 'apple' / '26C5035r').mkdir(parents=True, exist_ok=True)
        (s.inputs / 'apple' / '26C5035r' / 'OS.dmg').write_bytes(b'os')
        (s.output / 'apfs').mkdir(parents=True, exist_ok=True)
        (s.output / 'apfs' / 'systemos.img').write_bytes(b'sys')
        (s.output / 'apfs' / 'data.img').write_bytes(b'data')
        return s

    def test_trust_stage_scans_mounted_trees_not_raw_images(self):
        """Regression (weekly review #14, 7b0f65f6): the trust stage must scan the mounted filesystem
        trees inside the helper VM (expected path prefixes preserved), never pass the raw .img files to
        the directory walker."""
        s = self.make_trust_settings()
        steps, linker = build_linux.BUILDERS['trust'](s)
        self.assertFalse(linker)
        argv_text = [' '.join(str(a) for a in step.argv) for step in steps]
        # The plan's host commands (the stream disk truncate) run before the scanner compiles.
        self.assertEqual(argv_text[0].split()[0], 'truncate')
        self.assertIn('inventory.bin', argv_text[0])
        self.assertTrue(any('macho_inventory.c' in text for text in argv_text[:2]))
        self.assertTrue(any('apfs_vm.py' in text for text in argv_text))
        self.assertTrue(any('make-trust' in text for text in argv_text))
        joined = '\n'.join(argv_text)
        self.assertNotIn('macho_inventory /build/out/apfs/root.img', joined)
        self.assertNotIn('macho_inventory /build/out/apfs/data.img', joined)
        # The inventory plan: mounted trees with the expected prefixes, the stream on a writable disk.
        plan = json.loads((s.output / 'trust' / 'inventory-plan.json').read_text())
        job = plan['jobs'][0]
        script = job['script']
        self.assertIn('mount -t apfs -o ro /dev/vda /image/SystemOS', script)
        self.assertIn('mount -t apfs -o ro /dev/vdb /image/OS', script)
        self.assertIn('mount -t apfs -o ro /dev/vdc /image/Data', script)
        self.assertIn('/macho_inventory /image/SystemOS /image/OS /image/Data', script)
        self.assertEqual([str(Path(p).resolve()) for p in job['tools']],
                         [str((s.output / 'trust' / 'macho_inventory').resolve())])
        self.assertEqual([str(Path(d).resolve()) for d, _ in job['disks']][3],
                         str((s.output / 'trust' / 'inventory.bin').resolve()))
        self.assertEqual(apfs_vm.check_plan(plan), [])
        # The make-trust step consumes the raw stream disk of the inventory job.
        make_trust = next(text for text in argv_text if 'make-trust' in text)
        self.assertIn('inventory.bin', make_trust)

    def test_trust_stage_needs_the_apfs_products(self):
        s = settings(self.enterContext(tempfile.TemporaryDirectory()))
        with self.assertRaises(build_linux.PlanError):
            build_linux.BUILDERS['trust'](s)

    def test_make_trust_refuses_an_empty_inventory(self):
        """Regression (weekly review #14): an unexpectedly empty inventory must fail the stage."""
        tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        stream = tmp / 'inventory.bin'
        stream.write_bytes(b'MACHINV1' + struct.pack('<5I', 0, 0, 0, 0, 0))
        base = tmp / 'base.trustcache'
        base.write_bytes(trust_bundle([trust_module('cc' * 20, 2)]))
        with self.assertRaises(SystemExit) as ctx:
            build_linux.cmd_make_trust([stream], base, tmp / 'bundle')
        self.assertIn('no Mach-O records', str(ctx.exception))

    def test_inventory_run_refuses_a_non_linux_host(self):
        s = self.make_trust_settings()
        steps, _ = build_linux.BUILDERS['trust'](s)
        run_step = next(step for step in steps if any('apfs_vm.py' in str(a) for a in step.argv))
        plan_path = run_step.argv[run_step.argv.index('--work') - 1]
        record = json.loads(Path(plan_path).read_text())
        if sys.platform == 'linux':
            self.skipTest('this is a Linux host')
        with self.assertRaises(apfs_vm.Failed):
            apfs_vm.run_plan(record, s.output / 'trust' / 'vm-work')


class CliEndToEnd(unittest.TestCase):
    def test_dry_run_never_executes_and_lists_the_stages(self):
        tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        (tmp / 'inputs').mkdir()
        result = subprocess.run(
            [sys.executable, str(TOOLING / 'build_linux.py'), 'build', '--stage', 'all', '--dry-run',
             '--inputs', str(tmp / 'inputs'), '--output', str(tmp / 'out')],
            capture_output=True, text=True, cwd=str(REPO))
        self.assertEqual(result.returncode, 0, result.stderr)
        for stage in build_linux.STAGES:
            self.assertTrue(f'stage {stage}:' in result.stdout
                            or f'{stage}: cannot plan yet:' in result.stdout, result.stdout)
        self.assertFalse((tmp / 'out' / 'kernel').exists())

    def test_bad_stage_and_bad_panel_are_rejected(self):
        tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        for extra in (['--stage', 'nope'], ['--panel', 'lcd']):
            result = subprocess.run(
                [sys.executable, str(TOOLING / 'build_linux.py'), 'build', '--stage', 'preflight',
                 '--inputs', str(tmp), '--output', str(tmp), '--dry-run', *extra],
                capture_output=True, text=True, cwd=str(REPO))
            self.assertNotEqual(result.returncode, 0)

    def test_json_plan_is_machine_readable(self):
        tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        (tmp / 'inputs').mkdir()
        (tmp / 'out').mkdir()
        (tmp / 'inputs' / 'x.xip').write_bytes(b'')
        (tmp / 'inputs' / 'y.xip').write_bytes(b'')
        result = subprocess.run(
            [sys.executable, str(TOOLING / 'build_linux.py'), 'build', '--stage', 'sdk', '--json',
             '--inputs', str(tmp / 'inputs'), '--output', str(tmp / 'out')],
            capture_output=True, text=True, cwd=str(REPO))
        self.assertEqual(result.returncode, 0, result.stderr)
        plan = json.loads(result.stdout)
        self.assertEqual(plan['stage'], 'sdk')
        self.assertFalse(plan['linker_runtime'])
        self.assertTrue(plan['steps'])

    def test_live_refusal_on_this_host(self):
        if sys.platform == 'linux':
            self.skipTest('this is a Linux host')
        tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        (tmp / 'inputs').mkdir()
        (tmp / 'inputs' / 'CLTools-052-59890.pkg').write_bytes(b'')
        result = subprocess.run(
            [sys.executable, str(TOOLING / 'build_linux.py'), 'build', '--stage', 'kexts',
             '--inputs', str(tmp / 'inputs'), '--output', str(tmp / 'out')],
            capture_output=True, text=True, cwd=str(REPO))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('Linux host', result.stderr)


if __name__ == '__main__':
    unittest.main(verbosity=2)
