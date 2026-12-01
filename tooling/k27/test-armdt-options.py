#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check BH-2 publication and host preparation with and without GPU WC."""

import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from collections import defaultdict
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
PATCH = Path('patches/armdtplatform/0001-exclude-options-from-createNubs.patch')
PREPARE = Path('tooling/k273/prepare-k27-tree.sh')
CI_BUILD = Path('tooling/ci/k27-kernel.sh')
PLATFORM = Path('out/k27/src/platform/ArmDTPlatform/ArmDTPlatform.cpp')
NATIVE_OBJ = Path('out/x12377/build/xnu/k27-native-obj/DEVELOPMENT_ARM64_BCM2837')
ARM_LIB = Path('out/x12377/un/build/platform-12377-arm64e/ArmDTPlatform/libArmDTPlatform.a')
RECIPES = ('iokit/DEVELOPMENT/IOPlatformExpert.cpo.json', 'bsd/DEVELOPMENT/bsd_init.o.json')
K27_PATCHES = tuple(next(p.relative_to(ROOT) for p in (ROOT / 'patches/k27').glob(f'{tag}-*.patch'))
                    for tag in ('0075', '0076', '0077'))
K273_PATCHES = tuple(Path('patches/k273') / name for name in (
    '0001-darwin26-syscalls.patch', '0002-k273-pipe2-retval-abi.patch', '0003-k273-pipe2-clofork.patch',
))
PIPE_SOURCE = Path('bsd/kern/sys_pipe.c')
DESCRIP_SOURCE = Path('bsd/kern/kern_descrip.c')
PMAP = 'osfmk/arm/pmap/pmap.c'
SYSCTL = 'bsd/kern/kern_sysctl.c'
UVA47_MARKER = 'piano-uva47: user VA 47 bits'
BOOTARGS_MARKER = 'Piano merged boot arguments (0066 ADT tail)'
WC_MARKER = 'piano-gpu-tier-wc: Normal WC reserved runs'
FIXTURE = '''const char *ArmDTPlatform::deleteList (void)
{
  return "()";
}

const char *ArmDTPlatform::excludeList (void)
{
  return "()";
}
'''
LAYOUT_PATCH = '''diff --git a/layout b/layout
new file mode 100644
--- /dev/null
+++ b/layout
@@ -0,0 +1 @@
+layout
'''


def list_literal(source, name):
    return re.search(rf'ArmDTPlatform::{name} \(void\)\n\{{\n  return "([^\n"]+)";\n\}}', source)[1]


def patch_context(patch, *, postimage=False):
    """Yield each hunk's source lines at their declared positions."""
    for diff in re.split(r'^diff --git a/\S+ b/', patch.read_text(), flags=re.M)[1:]:
        path, _, body = diff.partition('\n')
        headers = r'^@@ -(\d+)(?:,(\d+))? \+(\d+)(?:,(\d+))? @@[^\n]*\n'
        for hunk in re.finditer(headers, body, re.M):
            start, size = hunk.group(3, 4) if postimage else hunk.group(1, 2)
            remaining = int(size or '1')
            lineno = int(start)
            for line in body[hunk.end():].splitlines():
                if not remaining:
                    break
                if line.startswith('-' if postimage else '+'):
                    continue
                yield path, lineno, line[1:]
                lineno += 1
                remaining -= 1


class Publication:
    """Model publishNVRAM followed by exclusive top-level nub publication."""

    def __init__(self, children, exclude_list):
        self.children = children
        self.exclude = set(re.findall("'([^']+)'", exclude_list))
        self.gIOOptionsEntry = ('IODTNVRAM', object())
        self.device_tree = {'options': self.gIOOptionsEntry}
        self.nubs = []

    def publish_nubs(self):
        for name in self.children:
            if name not in self.exclude:
                self.nubs.append(name)
                self.device_tree[name] = ('IOPlatformDevice', object())


class ArmDTOptionsTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix='armdt-options-')
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()

    def write(self, path, content='', executable=False):
        path = self.root / path
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content)
        if executable:
            path.chmod(0o755)
        return path

    def git(self, cwd, *args):
        return subprocess.run(['git', '-c', 'user.name=Fixture', '-c', 'user.email=fixture@example.test', *args],
                              cwd=cwd, check=True, text=True, capture_output=True, timeout=10).stdout.strip()

    def test_patch_and_publication(self):
        # The self-test runner clears PIANO_* so CI exercises the synthetic case.
        # A direct run with PIANO_K27_TREE verifies the pinned staged source.
        tree = os.environ.get('PIANO_K27_TREE')
        before = (Path(tree) / PLATFORM).read_text() if tree else FIXTURE
        path = self.write(PLATFORM.name, before)
        self.git(self.root, 'apply', '--check', str(ROOT / PATCH))
        self.git(self.root, 'apply', str(ROOT / PATCH))
        after = path.read_text()
        old_list = list_literal(before, 'excludeList')
        new_list = list_literal(after, 'excludeList')
        self.assertEqual(old_list, '()')
        self.assertEqual(new_list, "('options')")
        self.assertEqual(list_literal(after, 'deleteList'), '()')
        self.assertEqual(after, re.sub(r'(ArmDTPlatform::excludeList \(void\)\n\{\n  return )"\(\)";',
                                       rf'\g<1>"{new_list}";', before))

        neighbors = ('chosen', 'cpus', 'arm-io', 'defaults', 'product', 'buttons', 'options-extra')
        children = (*neighbors, 'options')
        baseline = Publication(children, old_list)
        baseline.publish_nubs()
        self.assertEqual(baseline.device_tree['options'][0], 'IOPlatformDevice')
        self.assertIsNot(baseline.device_tree['options'], baseline.gIOOptionsEntry)

        fixed = Publication(children, new_list)
        self.assertEqual(fixed.exclude, {'options'})
        for attempts in (1, 2):
            fixed.publish_nubs()
            self.assertListEqual(fixed.nubs, list(neighbors) * attempts)
            self.assertIs(fixed.device_tree['options'], fixed.gIOOptionsEntry)
            self.assertEqual([name for name, (kind, _) in fixed.device_tree.items() if kind == 'IODTNVRAM'],
                             ['options'])
            self.assertEqual({name: fixed.device_tree[name][0] for name in neighbors},
                             {name: 'IOPlatformDevice' for name in neighbors})

    def build_fixture(self, scripts):
        for relative in (PATCH, *scripts):
            dest = self.root / relative
            dest.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(ROOT / relative, dest)
        if PREPARE in scripts:
            verifier = Path('tooling/repro/k27-inputs.py')
            (self.root / verifier.parent).mkdir(parents=True)
            shutil.copyfile(ROOT / verifier, self.root / verifier)
            self.write(verifier.with_name('pins.json'), json.dumps({
                'kernelcache': {'size': 0, 'sha256': hashlib.sha256(b'').hexdigest()},
            }))
        tools = self.root / 'bin'
        tools.mkdir()
        (tools / 'python3').symlink_to(sys.executable)
        self.write('bin/cp', '#!/bin/sh\nif [ "$1" = -c ]; then shift; fi\nexec /bin/cp "$@"\n', executable=True)
        self.write('bin/xcrun', '''#!/bin/sh
set -eu
[ "$1 $2 $3" = 'libtool -static -o' ]
[ "$#" = 5 ]
cp "$5" "$4"
''', executable=True)
        self.write('tooling/k27/build-native-kext.py', f'''import os
import sys
from pathlib import Path
name, source, out_flag, out, include_flag, include = sys.argv[1:]
source = Path(source)
tree = Path(os.environ['PIANO_K27_TREE'])
assert (out_flag, include_flag, source.parent) == ('--out', '-I', Path(include))
for recipe in {RECIPES!r}:
    assert (tree / {str(NATIVE_OBJ)!r} / recipe).read_text().strip() == str(tree)
out = Path(out)
out.mkdir(parents=True, exist_ok=True)
(out / f'{{name}}.o').write_text(source.read_text())
''')
        env = {'PATH': os.pathsep.join((str(tools), os.defpath)), 'HOME': str(self.root), 'K27_TREE_TOP': '0076'}
        return env

    def kernel_stub(self, tree, xnu_sources=()):
        (tree / 'out/k27').mkdir(parents=True, exist_ok=True)
        self.write(tree / 'build-k27-piano.sh', f'''#!/bin/bash
set -eu
[ "$K27_VARIANT" = native ]
cd "$(dirname "$0")"
obj={NATIVE_OBJ}
archive={ARM_LIB}
if [ "${{K27_EXTRA_LD+x}}" ]; then
    for recipe in {' '.join(RECIPES)}; do
        mkdir -p "$obj/$(dirname "$recipe")"
        pwd -P > "$obj/$recipe"
    done
    exit 1
fi
mkdir -p "$obj"
cat "$archive" {' '.join(f'out/k27/xnu/{path}' for path in xnu_sources)} > "$obj/mach.development.bcm2837.unstripped.noctf"
''', executable=True)

    def run_build(self, script, env, *args):
        return subprocess.run(['bash', str(self.root / script), *args], cwd=self.root, env=env,
                              text=True, capture_output=True, timeout=20)

    def test_prepare_clone_is_opt_in_and_rejects_patched_tree(self):
        env = self.build_fixture((PREPARE, Path('tooling/k27/k27-tree.sh')))
        source = self.root / 'source'
        untouched = self.write(source / PLATFORM, FIXTURE)
        self.write(source / ARM_LIB, FIXTURE)
        self.write('tooling/kc/kc_layout.py', """import sys
from pathlib import Path
if '--write' in sys.argv:
    target = Path(sys.argv[-1])
    target.parent.mkdir(parents=True, exist_ok=True)
    target.touch()
    target.with_suffix('.json').touch()
print("layout checked")
""")
        self.write(source / 'out/k27/kernel-k27-0076-native.macho')
        self.kernel_stub(source)
        self.write('out/inputs/k273/kc/kc273-mac17j.bin')
        alternate = self.write('an explicit mac17j override.bin', 'changed')
        result = self.run_build(PREPARE, dict(env, PIANO_K27_TREE=str(source), K273_KC=str(alternate)))
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn('k273 Apple KC:', result.stderr)
        self.assertFalse((self.root / 'out/k273/k27-tree').exists())
        # Exercise the clone under a parent Git worktree, like the default location.
        self.git(self.root, 'init', '-q')
        # A cloned source can carry its own Git metadata.
        self.git(source, 'init', '-q')
        env['PIANO_K27_TREE'] = str(source)
        rows = [('0', 'k27-tree', ''), ('1', 'k27-tree-armdt-options', '-opt')]
        for flag, clone, suffix in rows:
            with self.subTest(flag=flag):
                result = self.run_build(PREPARE, dict(env, PIANO_K27_ARMDT_OPTIONS=flag), '0076')
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                kernel = self.root / 'out/k273' / clone / f'out/k27/kernel-k273-0076{suffix}-native.macho'
                self.assertEqual(result.stdout.splitlines()[-1], str(kernel))
                self.assertEqual(list_literal(kernel.read_text(), 'excludeList'), "('options')" if suffix else '()')
                self.assertEqual(untouched.read_text(), FIXTURE)
        opt_tree = self.root / 'out/k273/k27-tree-armdt-options'
        result = self.run_build(PREPARE, dict(env, PIANO_K27_ARMDT_OPTIONS='1'), '0076')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn(f'{PATCH.name}: applied already', result.stdout)
        for flag in ('0', 'true', '01', '2'):
            for override in ({'K273_TREE': str(opt_tree)},
                             {'PIANO_K27_TREE': str(opt_tree), 'K273_TREE': str(self.root / 'would-be-clone')}):
                result = self.run_build(PREPARE, dict(env, PIANO_K27_ARMDT_OPTIONS=flag, **override), '0076')
                self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                self.assertIn('patch is already present', result.stderr)
        self.assertFalse((self.root / 'would-be-clone').exists())
        result = self.run_build(PREPARE, dict(env, PIANO_K27_ARMDT_OPTIONS='1', K273_TREE=str(source)), '0076')
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn('requires a separate clone', result.stderr)

    def test_prepare_pipe2_abi_and_clofork(self):
        imported, abi_fix, clofork_fix = K273_PATCHES
        env = self.build_fixture((PREPARE, Path('tooling/k27/k27-tree.sh'), imported))
        env.update(GIT_AUTHOR_NAME='Fixture', GIT_COMMITTER_NAME='Fixture',
                   GIT_AUTHOR_EMAIL='fixture@example.test', GIT_COMMITTER_EMAIL='fixture@example.test')
        self.write('tooling/kc/kc_layout.py', 'print("layout checked")\n')
        self.write('out/inputs/k273/kc/kc273-mac17j.bin')
        source = self.root / 'source'
        self.write(source / ARM_LIB, FIXTURE)
        self.kernel_stub(source)
        relative_xnu = Path('out/k27/xnu')
        xnu = source / relative_xnu
        preimages = defaultdict(dict)
        for patch in (imported, clofork_fix):
            for path, number, line in patch_context(ROOT / patch):
                self.assertEqual(preimages[path].setdefault(number, line), line)
        for path, lines in preimages.items():
            self.write(xnu / path, ''.join(lines.get(number, '// fixture') + '\n'
                                           for number in range(1, max(lines) + 1)))
        snapshot = self.root / 'snapshot'
        shutil.copytree(source, snapshot)
        self.git(xnu, 'init', '-q')
        self.git(xnu, 'add', '.')
        self.git(xnu, 'commit', '-qm', 'Pre-overlay XNU')

        def prepare(name, base):
            clone = self.root / 'out/k273' / name
            result = self.run_build(PREPARE, dict(env, PIANO_K27_TREE=str(base), K273_TREE=str(clone)))
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            return clone / relative_xnu, result.stdout

        upgrades = (('upgrade', source), ('snapshot-upgrade', snapshot))
        for name, base in upgrades:
            prepared, log = prepare(name, base)
            self.assertIn(f'applied {imported.stem}', log)
            self.assertIn('copyout(fds, uap->fildes, sizeof(fds))', (prepared / PIPE_SOURCE).read_text())

        self.write(abi_fix, (ROOT / abi_fix).read_text())
        for name, base in upgrades:
            prepared, log = prepare(name, base)
            self.assertIn(f'applied {abi_fix.stem}', log)
            self.assertTrue(log.rstrip().endswith('-s0002-native.macho'))
            self.assertNotIn('FD_CLOFORK : 0', (prepared / DESCRIP_SOURCE).read_text())

        self.write(clofork_fix, (ROOT / clofork_fix).read_text())
        for name, base in (('fresh', source), *upgrades):
            with self.subTest(tree=name):
                prepared, log = prepare(name, base)
                if name == 'fresh':
                    order = [log.index(f'applied {patch.stem}') for patch in K273_PATCHES]
                    self.assertEqual(order, sorted(order))
                self.assertIn(f'applied {clofork_fix.stem}', log)
                self.assertTrue(log.rstrip().endswith('-s0003-native.macho'))
                handler = re.search(r'^pipe2\([^\n]*\)\n\{\n.*?^\}', (prepared / PIPE_SOURCE).read_text(),
                                    re.M | re.S)
                self.assertIsNotNone(handler)
                self.assertEqual(handler[0], '''pipe2(proc_t p, struct pipe2_args *uap, int32_t *retval)
{
	if (uap->flags & ~(O_CLOEXEC | O_CLOFORK | O_NONBLOCK)) {
		return EINVAL;
	}
	return pipe_common(p, uap->flags, retval);
}''')
                master = (prepared / 'bsd/kern/syscalls.master').read_text()
                self.assertRegex(master, r'(?m)^148\s+AUE_PIPE\s+ALL\s+\{ int pipe2\(user_addr_t fildes, int flags\); \}$')
                self.assertIn('''case F_GETFD:
		*retval = ((fp->fp_flags & FP_CLOEXEC) ? FD_CLOEXEC : 0) |
		    ((fp->fp_flags & FP_CLOFORK) ? FD_CLOFORK : 0);
		error = 0;''', (prepared / DESCRIP_SOURCE).read_text())
                _, retry_log = prepare(name, base)
                self.assertNotIn('applied 000', retry_log)

    def combined_source(self):
        source = self.root / 'source'
        xnu = source / 'out/k27/xnu'
        self.write(source / PLATFORM, FIXTURE)
        self.write(source / ARM_LIB, FIXTURE)
        self.write('tooling/kc/kc_layout.py', '''import sys
from pathlib import Path
assert Path(sys.argv[2]).is_file()
print('layout checked')
''')
        self.write(source / 'out/k27/kernel-k27-0074-native.macho')
        self.kernel_stub(source, (PMAP, SYSCTL))

        # Construct the post-0075 fixture with the context 0076 and 0077 expect.
        # Reversing the real 0075 patch gives the preparer a pre-0075 snapshot.
        sources = defaultdict(dict)
        for index, patch in enumerate(K27_PATCHES):
            for path, number, line in patch_context(ROOT / patch, postimage=index == 0):
                self.assertEqual(sources[path].setdefault(number, line), line, f'{path}:{number}')
        for path, lines in sources.items():
            self.write(xnu / path, ''.join(lines.get(number, '// fixture') + '\n'
                                           for number in range(1, max(lines) + 1)))
        # The optional patches must touch disjoint files and pass a single apply check.
        patches = (*K27_PATCHES[1:], PATCH)
        paths = [line.split('\t')[2] for patch in patches
                 for line in self.git(xnu, 'apply', '--numstat', str(ROOT / patch)).splitlines()]
        self.assertEqual(len(paths), len(set(paths)))
        platform = self.write(xnu / PLATFORM.name, FIXTURE)
        self.git(xnu, 'apply', '--check', *[str(ROOT / patch) for patch in patches])
        platform.unlink()
        self.git(xnu, 'apply', '--reverse', str(ROOT / K27_PATCHES[0]))
        return source

    def test_prepare_combined_patch_matrix(self):
        env = self.build_fixture((PREPARE, Path('tooling/k27/k27-tree.sh'), *K27_PATCHES))
        self.write('patches/k273/0001-fixture.patch', LAYOUT_PATCH)
        self.write('out/inputs/k273/kc/kc273-mac17j.bin')
        source = self.combined_source()
        env.update(PIANO_K27_TREE=str(source), K27_TREE_TOP='0074')
        trees = self.root / 'out/k273'
        combined = trees / 'k27-tree-gpu-tier-wc-armdt-options'
        before = {path: path.read_bytes() for path in source.rglob('*') if path.is_file()}
        rows = (
            ('0', '0', 'k27-tree', '0076'),
            ('1', '0', 'k27-tree-gpu-tier-wc', '0077'),
            ('0', '1', 'k27-tree-armdt-options', '0076-opt'),
            ('1', '1', combined.name, '0077-opt'),
        )
        result = self.run_build(PREPARE, dict(env, K273_TREE=str(combined)), '0074')
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn('requires a separate clone', result.stderr)
        self.assertFalse(combined.exists())

        for wc, armdt, clone, tag in rows:
            with self.subTest(wc=wc, armdt=armdt):
                flags = dict(PIANO_K27_GPU_TIER_WC=wc, PIANO_K27_ARMDT_OPTIONS=armdt)
                kernel = trees / clone / f'out/k27/kernel-k273-{tag}-s0001-native.macho'
                explicit = dict(env, **flags)
                first = env if (wc, armdt) == ('0', '0') else explicit
                for run_env in (first, explicit):
                    result = self.run_build(PREPARE, run_env, '0074')
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    self.assertEqual(result.stdout.splitlines()[-1], str(kernel))
                    markers = kernel.read_text()
                    self.assertIn(UVA47_MARKER, markers)
                    self.assertIn(BOOTARGS_MARKER, markers)
                    self.assertEqual(list_literal(markers, 'excludeList'), "('options')" if armdt == '1' else '()')
                    self.assertEqual(WC_MARKER in markers, wc == '1')

        flags = dict(PIANO_K27_GPU_TIER_WC='1', PIANO_K27_ARMDT_OPTIONS='1')
        alias = self.root / 'wc-alias'
        alias.symlink_to(trees / 'k27-tree-gpu-tier-wc', target_is_directory=True)
        for other in (source, alias, trees / 'k27-tree', trees / 'k27-tree-armdt-options'):
            result = self.run_build(PREPARE, dict(env, **flags, K273_TREE=str(other)), '0074')
            self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
            self.assertIn('requires a separate clone', result.stderr)

        custom = trees / 'prepatched-input-copy'
        result = self.run_build(PREPARE, dict(env, **flags, PIANO_K27_TREE=str(combined),
                                              K27_TREE_TOP='0077', K273_TREE=str(custom)), '0074')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(result.stdout.splitlines()[-1], str(custom / 'out/k27/kernel-k273-0077-opt-s0001-native.macho'))

        wc_tree = trees / 'k27-tree-gpu-tier-wc'
        custom_wc = Path('out/k273/prepatched-wc-copy')
        result = self.run_build(PREPARE, dict(env, PIANO_K27_GPU_TIER_WC='1', PIANO_K27_TREE=str(wc_tree),
                                              K27_TREE_TOP='0077', K273_TREE=str(custom_wc)), '0074')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(result.stdout.splitlines()[-1], str(custom_wc / 'out/k27/kernel-k273-0077-s0001-native.macho'))
        self.assertTrue((self.root / custom_wc / 'out/k27/kernel-relink.log').is_file())
        self.assertEqual({path: path.read_bytes() for path in source.rglob('*') if path.is_file()}, before)

    def test_ci_platform_and_kernel_opt_in(self):
        env = self.build_fixture((CI_BUILD,))
        self.write('bin/brew', '#!/bin/sh\ncd "$(dirname "$0")/.." && pwd -P\n', executable=True)
        sed = self.root / 'libexec/gnubin/sed'
        sed.parent.mkdir(parents=True)
        sed.symlink_to(shutil.which('sed'))
        pins = []
        for name in ('ArmDTPlatform', 'ArmCpu'):
            source = self.root / 'out/ci/src' / name
            self.write(source / f'{name}.cpp', FIXTURE if name == 'ArmDTPlatform' else '// ArmCpu fixture\n')
            self.git(source, 'init', '-q')
            self.git(source, 'add', '.')
            self.git(source, 'commit', '-qm', name)
            commit = self.git(source, 'rev-parse', 'HEAD')
            pins.append(f'[pin."{name}"]\ngit = "{source}"\ncommit = "{commit}"\n')
            shutil.copytree(source, self.root / 'out/ci-armdt-options/src-armdt-options' / name)
        self.write('unixnu.lock', '\n'.join(pins))

        for flag, work, suffix in (('0', 'ci', ''), ('1', 'ci-armdt-options', '-opt')):
            self.kernel_stub(self.root / 'out' / work / 'k27-tree')
            run_env = dict(env, PIANO_K27_ARMDT_OPTIONS=flag, K27_DIR=str(self.root / 'out' / work / 'k27-tree'))
            result = self.run_build(CI_BUILD, run_env, 'platform', 'kernel')
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            kernel = self.root / 'out' / work / 'out' / f'kernel-k27{suffix}-native.macho'
            self.assertEqual(list_literal(kernel.read_text(), 'excludeList'), "('options')" if suffix else '()')
        result = self.run_build(CI_BUILD, dict(env, PIANO_K27_ARMDT_OPTIONS='1', K27_DIR=str(self.root / 'out/ci-armdt-options/k27-tree')), 'platform')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('applied already', result.stdout)
        result = self.run_build(CI_BUILD, dict(env, WORK=str(self.root / 'out/ci-armdt-options'),
                                            K27_DIR=str(self.root / 'out/ci-armdt-options/k27-tree')), 'kernel')
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn('already selected for this tree', result.stderr)


if __name__ == '__main__':
    unittest.main()
