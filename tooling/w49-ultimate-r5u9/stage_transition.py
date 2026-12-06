"""Use the pad's checksum-bound stage transition inside the installer transaction."""
from pathlib import Path

from pad_userland import (
    STAGE_INSTALLER, File, Removal, check, manifest_checksum, parse_checksums, parse_manifest, sum_file,
)

NAMES = ("manifest.tsv", "SHA256SUMS")


def load_stage(entry):
    directory = Path(entry["directory"])
    metadata = tuple((directory / name).read_text() for name in NAMES)
    check(all(manifest_checksum(data) == entry[name] for data, name in zip(metadata, NAMES, strict=True)),
          f"Released stage metadata differs from its receipt: {directory}")
    sums, _, problems = parse_checksums(metadata[1])
    parsed, errors = parse_manifest(metadata[0].splitlines())
    rows = {key: row for key, (_, row) in parsed.items()}
    check(not problems and not errors and sums.get("manifest.tsv") == entry["manifest.tsv"]
          and "install.sh" in sums and all(sums.get(row[7]) == row[6] for row in rows.values()),
          f"Released stage has inconsistent rows: {directory}")
    return directory, metadata, rows, sums


def transition(releases, metadata, changes):
    target_file = changes.get(STAGE_INSTALLER)
    check(isinstance(target_file, File), "Release stage installer is missing from deployment")
    stages = [load_stage(entry) for entry in releases]
    # Several released stages can share one stage installer (r6b daily and r6b fallback
    # differ only in NativeAdrenoMetal). Select the one whose rows the deployment names.
    def agrees(stage):
        desired = stage[2]
        for key, row in changes.items():
            if key == STAGE_INSTALLER or isinstance(row, Removal):
                continue
            want = desired.get(key)
            if not want or (row.dest, row.sha, row.mode, row.owner) != (want[8], want[6], want[3], f"{want[4]}:{want[5]}"):
                return False
        return True

    candidates = [stage for stage in stages if stage[3]["install.sh"] == target_file.sha]
    check(candidates, "No released stage carries the deployment's stage installer")
    matching = [stage for stage in candidates if agrees(stage)]
    if len(matching) > 1:
        # r5u9: a stage that only ADDS rows to another (r5u9 = r5u8 + new jobs, one installer) agrees with the smaller
        # stage's deployment too. Every row a stage carries beyond the others must be named by the deployment; keep the
        # stages without such unexplained extra rows (still refused below unless exactly one remains).
        def unexplained(stage):
            return {key for key, row in stage[2].items() if row[1] != "link" and key not in changes
                    and any(other[2].get(key) != row for other in matching if other is not stage)}
        matching = [stage for stage in matching if not unexplained(stage)]
    check(len(matching) == 1 or len(candidates) == 1,
          "Release stage disagrees with deployment or is ambiguous for its stage installer")
    target = matching[0] if len(matching) == 1 else candidates[0]
    check(tuple(metadata) in [stage[1] for stage in stages], "Installed stage differs from the verified release receipts")
    origin, = [stage for stage in stages if stage[1] == tuple(metadata)]
    directory, target_metadata, desired, sums = target
    _, _, installed, installed_sums = origin

    for key, row in changes.items():
        if key == STAGE_INSTALLER or isinstance(row, Removal):
            continue
        want = desired.get(key)
        check(want and (row.dest, row.sha, row.mode, row.owner) ==
              (want[8], want[6], want[3], f"{want[4]}:{want[5]}"),
              f"Release stage disagrees with deployment for {row.dest}")

    updates = {}
    for rel, digest in sums.items():
        source = directory / rel
        check(source.is_file() and source.resolve() == source and sum_file(source) == digest,
              f"Released stage file differs from its receipt: {source}")
        if rel == "manifest.tsv" or installed_sums.get(rel) == digest:
            continue
        if rel == "install.sh":
            updates[rel] = File(STAGE_INSTALLER, digest, "0755", "root:wheel", source)
            continue
        row = next((row for row in desired.values() if row[7] == rel), None)
        check(row and row[1] != "link", f"Unexpected staged link or unreferenced payload: {rel}")
        updates[rel] = File(row[8], digest, row[3], f"{row[4]}:{row[5]}", source)

    changed = set(installed) | set(desired)
    snapshots = sorted((desired.get(key) or installed[key])[8] for key in changed
                       if desired.get(key) != installed.get(key))
    discards = sorted((rel, installed_sums[rel]) for rel in installed_sums.keys() - sums)
    retired = sorted(installed[key][8] for key in installed.keys() - desired.keys())
    return (*target_metadata, updates, snapshots, discards, retired)
