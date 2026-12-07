#!/usr/bin/env python3
"""Fail when executable tooling still contains a scrubbed local-path placeholder."""

from pathlib import Path
import sys


ROOT = Path(__file__).resolve().parents[2]
PLACEHOLDER = b"<local path>"
# Historic release snapshots are retained as evidence, not maintained tooling.
ALLOW_LIST = frozenset({
    "tooling/w49-ultimate-r5u/release.py",
    "tooling/w49-ultimate-r5u7b/release.py",
    "tooling/w49-ultimate-r5u8/release.py",
    "tooling/w49-ultimate-r5u9/release.py",
    "tooling/w49-ultimate-r5u9b/release.py",
    "tooling/w49-ultimate-r5u9c/release.py",
})


def is_test_path(relative):
    path = Path(relative)
    return "tests" in path.parts or path.name.startswith(("test_", "test-"))


def find_offenders(files):
    """Return offending names from an iterable of (relative path, bytes)."""
    offenders = []
    for relative, data in files:
        relative = str(relative)
        path = Path(relative)
        if (path.suffix not in (".py", ".sh") or is_test_path(relative)
                or relative in ALLOW_LIST or not relative.startswith("tooling/")):
            continue
        if PLACEHOLDER in data:
            offenders.append(relative)
    return sorted(offenders)


def repository_files(root=ROOT):
    tooling = root / "tooling"
    for path in tooling.rglob("*"):
        if path.is_file() and path.suffix in (".py", ".sh"):
            yield path.relative_to(root).as_posix(), path.read_bytes()


def main():
    offenders = find_offenders(repository_files())
    for path in offenders:
        print(f"ERROR: {path}: unresolved {PLACEHOLDER.decode()} placeholder", file=sys.stderr)
    if offenders:
        print("Use the local installer overlay or an environment override; do not commit maintainer paths.", file=sys.stderr)
        return 1
    print("OK: no unlisted local-path placeholders in executable tooling")
    return 0


if __name__ == "__main__":
    sys.exit(main())
