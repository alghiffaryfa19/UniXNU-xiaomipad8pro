#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Content-hash build stamps: ask any build step "is the output fresh and exact?" in well under 200 ms,
and when it is not, print exactly WHICH input file, env variable or build arg changed.

    python3 tooling/build/content_hash.py record       --target out/kc/kc.bin --input configs/k27-native-kexts.txt --glob 'tooling/k27/**/*.py' [--git] [--env NAME] [--arg VALUE] [--tool clang]
    python3 tooling/build/content_hash.py check        --target out/kc/kc.bin [same input flags]   # exit 0 fresh, 1 stale (reasons printed)
    python3 tooling/build/content_hash.py explain-diff --target out/kc/kc.bin [same input flags]   # what changed since the stamp

A `.stamp.json` is written next to the target artifact recording the content hash of every declared input
(file or directory trees, glob matches, git HEAD plus worktree status, whitelisted env variables, recorded
build args and tool version strings) together with the SHA-256 of the target itself. `check` recomputes the
input state and compares it with the stamp; the staleness safety gate refuses an output whose own SHA-256
does not match the recorded one even when the inputs are unchanged, so a corrupt or mixed-worktree artifact
is never flashed as fresh. Inputs are hashed in sorted order and the combined state is canonical JSON, so
the hash is independent of traversal order.

Origin: adopted from yzddmr6/onepluspad-2pro-macos (op2 study #3: the <name>-inputs.sha256 build stamps in
its tools/build skip rebuilds when the input version matches, and build-support/preflight.py lists every
problem up front instead of one step at a time); generalized here into a stamp with explain-diff.
"""
import hashlib
import json
import os
import subprocess
import sys
from datetime import datetime, timezone
from pathlib import Path

TOOL = 'content_hash/1'
STAMP_VERSION = 1


def sha256_file(path):
    with open(path, 'rb') as fh:
        return hashlib.file_digest(fh, 'sha256').hexdigest()


def _root(root):
    return Path(root).resolve() if root else Path.cwd().resolve()


def _abs(root, spec):
    p = Path(spec)
    return p.resolve() if p.is_absolute() else (root / spec).resolve()


def _display(root, path):
    try:
        return path.relative_to(root).as_posix()
    except ValueError:
        return str(path)


def tree_files(root, path):
    """Every regular file under a directory, sorted, relative-displayed (an input tree)."""
    out = {}
    for f in sorted(path.rglob('*')):
        if f.is_file():
            out[_display(root, f)] = sha256_file(f)
    return out


def collect_files(root, inputs, globs):
    """{display_path: sha256} for explicit inputs (files or trees) and every glob match, sorted."""
    files = {}
    for spec in inputs:
        p = _abs(root, spec)
        if p.is_dir():
            files.update(tree_files(root, p))
        elif p.is_file():
            files[_display(root, p)] = sha256_file(p)
        else:
            files[_display(root, p)] = None  # recorded as missing: explain-diff reports it removed
    for pattern in globs:
        matches = sorted(root.glob(pattern))
        for f in matches:
            if f.is_file():
                files[_display(root, f)] = sha256_file(f)
    return files


def git_state(root):
    def git(*args):
        r = subprocess.run(['git', '-C', str(root), *args], capture_output=True, text=True)
        if r.returncode != 0:
            raise SystemExit(f'git {" ".join(args)} failed in {root}: {r.stderr.strip()}')
        return r.stdout.strip()
    return {'head': git('rev-parse', 'HEAD'), 'status': sorted(git('status', '--porcelain').splitlines())}


def tool_version(name):
    if name in ('python', 'python3'):
        return ' '.join(sys.version.split()[:3])
    r = subprocess.run([name, '--version'], capture_output=True, text=True)
    if r.returncode != 0:
        raise SystemExit(f'tool {name} not runnable for --tool: {r.stderr.strip()}')
    return (r.stdout + r.stderr).strip()


def compute_state(root='.', inputs=(), globs=(), use_git=False, env=(), args=(), tools=()):
    """The deterministic input state: files, glob patterns, git, env, build args, tool versions."""
    root = _root(root)
    state = {'files': collect_files(root, inputs, globs), 'globs': sorted(globs)}
    state['git'] = git_state(root) if use_git else None
    state['env'] = {name: os.environ.get(name) for name in sorted(env)}
    state['args'] = list(args)
    state['tools'] = {name: tool_version(name) for name in sorted(tools)}
    return state


def state_hash(state):
    return hashlib.sha256(json.dumps(state, sort_keys=True).encode()).hexdigest()


def stamp_path(target):
    return target.parent / (target.name + '.stamp.json')


def read_stamp(target):
    p = stamp_path(target)
    if not p.is_file():
        return None
    return json.loads(p.read_text())


def record(target, root='.', inputs=(), globs=(), use_git=False, env=(), args=(), tools=()):
    """Hash the inputs and the output and write the .stamp.json next to the target."""
    target = Path(target)
    if not target.is_file():
        raise SystemExit(f'target to record does not exist: {target}')
    state = compute_state(root, inputs, globs, use_git, env, args, tools)
    stamp = {'version': STAMP_VERSION, 'tool': TOOL, 'target': str(target),
             'state': state, 'state_hash': state_hash(state), 'target_sha256': sha256_file(target),
             'recorded_at': datetime.now(timezone.utc).isoformat()}
    p = stamp_path(target)
    p.write_text(json.dumps(stamp, indent=1, sort_keys=True) + '\n')
    return p


def explain(stamp, current):
    """Lines naming every input that changed since the stamp (files, globs, git, env, args, tools). Missing
    inputs are recorded as None entries, so a declared-missing input swapped for another declared-missing one
    changes the state hash without any present-file diff: the missing list itself is compared too."""
    lines = []
    old_files, new_files = stamp['state'].get('files', {}), current.get('files', {})
    for path in sorted(set(old_files) | set(new_files)):
        old, new = old_files.get(path), new_files.get(path)
        if old is not None and new is None:
            lines.append(f'removed  {path}')
        elif old is None and new is not None:
            lines.append(f'added    {path}')
        elif old is not None and new is not None and old != new:
            lines.append(f'changed  {path}')
    old_missing = {path for path, v in old_files.items() if v is None}
    new_missing = {path for path, v in new_files.items() if v is None}
    if old_missing != new_missing:
        lines.append(f'missing inputs changed: {sorted(old_missing)} -> {sorted(new_missing)}')
    for key in ('globs', 'args'):
        if stamp['state'].get(key) != current.get(key):
            lines.append(f'{key} changed: {stamp["state"].get(key)!r} -> {current.get(key)!r}')
    old_git, new_git = stamp['state'].get('git'), current.get('git')
    if old_git != new_git:
        if not old_git and new_git:
            lines.append('git tracking enabled since the stamp')
        elif old_git and not new_git:
            lines.append('git tracking disabled since the stamp')
        elif old_git['head'] != new_git['head']:
            lines.append(f'git HEAD changed: {old_git["head"][:12]} -> {new_git["head"][:12]}')
        elif old_git['status'] != new_git['status']:
            lines.append(f'git worktree status changed ({len(old_git["status"])} -> {len(new_git["status"])} dirty paths)')
    old_env, new_env = stamp['state'].get('env', {}), current.get('env', {})
    for name in sorted(set(old_env) | set(new_env)):
        if old_env.get(name) != new_env.get(name):
            lines.append(f'env {name}: {old_env.get(name)!r} -> {new_env.get(name)!r}')
    old_tools, new_tools = stamp['state'].get('tools', {}), current.get('tools', {})
    for name in sorted(set(old_tools) | set(new_tools)):
        if old_tools.get(name) != new_tools.get(name):
            lines.append(f'tool {name}: {old_tools.get(name)!r} -> {new_tools.get(name)!r}')
    return lines


def is_fresh(target, root='.', inputs=(), globs=(), use_git=False, env=(), args=(), tools=()):
    """(fresh, reasons): the recomputed input state hash EQUALS the stamp's hash AND the output digest matches
    the stamp. Hash equality is the verdict's direct prerequisite — explanations are help text, never the
    test (the weekly-review P2 #17 regression: a state change no explanation covered returned fresh)."""
    target = Path(target)
    stamp = read_stamp(target)
    if stamp is None:
        return False, [f'no stamp recorded for {target}']
    reasons = []
    current = compute_state(root, inputs, globs, use_git, env, args, tools)
    hash_equal = state_hash(current) == stamp['state_hash']
    if not hash_equal:
        reasons.extend(explain(stamp, current))
    if not target.is_file():
        reasons.append(f'output missing: {target}')
    elif sha256_file(target) != stamp['target_sha256']:
        reasons.append(f'output tampered: {target} digest does not match the recorded stamp')
    return hash_equal and not reasons, reasons


def _add_input_flags(p):
    p.add_argument('--target', required=True, help='output artifact the stamp is recorded next to')
    p.add_argument('--root', default=None, help='root for relative paths and git (default: cwd)')
    p.add_argument('--input', action='append', default=[], metavar='PATH',
                   help='input file or directory tree to hash (repeatable)')
    p.add_argument('--glob', action='append', default=[], metavar='GLOB',
                   help='glob pattern relative to --root whose matches are hashed (repeatable)')
    p.add_argument('--git', action='store_true', help='hash git HEAD and worktree status')
    p.add_argument('--env', action='append', default=[], metavar='NAME',
                   help='env variable whose value participates in freshness (repeatable)')
    p.add_argument('--arg', action='append', default=[], metavar='VALUE',
                   help='build arg/flag that participates in freshness (repeatable)')
    p.add_argument('--tool', action='append', default=[], metavar='NAME',
                   help='compiler/tool whose --version output participates in freshness (repeatable)')


def _state_from_args(a):
    return compute_state(a.root, a.input, a.glob, a.git, a.env, a.arg, a.tool)


def main(argv=None):
    import argparse
    ap = argparse.ArgumentParser(prog='content_hash.py', description=__doc__.splitlines()[0])
    sub = ap.add_subparsers(dest='cmd', required=True)
    p_check = sub.add_parser('check', help='exit 0 when the output is fresh and exact')
    p_record = sub.add_parser('record', help='hash inputs plus output and write the stamp')
    p_explain = sub.add_parser('explain-diff', help='print which inputs changed since the stamp')
    for p in (p_check, p_record, p_explain):
        _add_input_flags(p)
    a = ap.parse_args(argv)
    target = Path(a.target)
    if a.cmd == 'record':
        p = record(target, a.root, a.input, a.glob, a.git, a.env, a.arg, a.tool)
        print(f'recorded {p} (state {state_hash(_state_from_args(a))[:12]})')
        return 0
    if a.cmd == 'check':
        fresh, reasons = is_fresh(target, a.root, a.input, a.glob, a.git, a.env, a.arg, a.tool)
        if fresh:
            print(f'fresh: {target}')
            return 0
        print(f'stale: {target}')
        for line in reasons:
            print(f'  {line}')
        return 1
    stamp = read_stamp(target)
    if stamp is None:
        sys.exit(f'no stamp recorded for {target}')
    lines = explain(stamp, _state_from_args(a))
    if not lines:
        print(f'inputs unchanged since the stamp; output freshness is decided by check')
    for line in lines:
        print(line)
    return 0


if __name__ == '__main__':
    sys.exit(main())
