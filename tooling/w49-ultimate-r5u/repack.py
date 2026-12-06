"""Prepare a receipt-bound Round 5u image and Data stage on the host.

daily:    r6b fallback ESP (KC/ADT/boot configuration unchanged) + rebuilt userland
          trust-cache module + Data stage = fix-bg-one-tool stage with its two P1 fixes.
          The NAM stays final18-sd2 (cc2791d8), already in that stage.
fallback: the same ESP with a distinct additive module UUID, paired with the r6b
          fallback's userland byte for byte.
"""
import csv
import os
from pathlib import Path, PurePosixPath
import runpy
import shutil
import struct
import subprocess
import sys
import tarfile
import uuid

from esp_payloads import replace_esp_payloads
from release import (
    INSTALLED, BASE_ESP, BASE_PACKAGE, BASE_SHA, BG_BRANCH, BG_COMMIT, BG_JOB, BG_PACKAGE, BINDINGS, BK, D, DAILY, DAILY_BINDINGS,
    DAILY_PACKAGE, INS, KC_COMMIT, KC_SHA, NAM_COMMIT, NAM_DEST, NAM_KIT, NEW_NAM, NEW_STAGE_INSTALLER, OLD_NAM,
    OLD_STAGE_INSTALLER, PACKAGE, PAD, PROOF, R6B, R6B_NAM, SOURCE, STAGE_INSTALLER, VARIANT,
    check_disk, diff, digest, git, inventory, load, predecessor, save, sha, verify_esp,
)

sys.path[:0] = [str(INS), str(SOURCE / "tooling/persist")]
import common
import pad_userland as user
import pad_userland_gate as gate

STAGE_METADATA = ("manifest.tsv", "SHA256SUMS")
TRUST_FIELDS = ("arch", "category", "cdhash", "flags", "hash_type", "lead_action", "previous_cdhash", "sha256",
                "tablet_path")


def table(path):
    with path.open() as stream:
        return list(csv.DictReader(stream, delimiter="\t"))


def write_table(path, rows):
    with path.open("w") as stream:
        writer = csv.DictWriter(stream, fieldnames=list(TRUST_FIELDS), delimiter="\t", lineterminator="\n")
        writer.writeheader()
        writer.writerows(rows)


def manifest(stage):
    return gate.installed_manifest((stage / "manifest.tsv").read_text())


def check_stage(stage, installer):
    checksums, _, errors = user.parse_checksums((stage / "SHA256SUMS").read_text())
    assert not errors and checksums["install.sh"] == installer
    assert {str(p.relative_to(stage)) for p in stage.rglob("*") if p.is_file()} == checksums.keys() | {"SHA256SUMS"}
    assert all(digest(stage / name) == checksum for name, checksum in checksums.items())
    assert all(checksums[row[7]] == row[6] for row in manifest(stage).values())
    return len(checksums)


def stage_entry(stage):
    return {"SHA256SUMS": digest(stage / "SHA256SUMS"), "manifest.tsv": digest(stage / "manifest.tsv"),
            "directory": str(stage), "installer_sha256": digest(stage / "install.sh")}


def normalise_modes(stage):
    for folder in [stage, *stage.rglob("*")]:
        if folder.is_dir() and not folder.is_symlink():
            folder.chmod(0o755)
    (stage / "install.sh").chmod(0o755)
    for row in manifest(stage).values():
        (stage / row[7]).chmod(0o755 if int(row[3], 8) & 0o111 else 0o644)


def bg_stage():
    """Unpack fix-bg-one-tool's pad stage and prove it was built on the installed stage."""
    assert git(BG_JOB, "rev-parse", BG_BRANCH) == BG_COMMIT
    assert git(BG_JOB, "status", "--porcelain", "--untracked-files=no") == ""
    assert subprocess.run(["git", "-C", BG_JOB, "merge-base", "--is-ancestor",
                           "e877b3984280779796b85eb268b79a6d9567beb2", BG_COMMIT]).returncode == 0
    sums = dict(reversed(line.split("  ", 1)) for line in (BG_PACKAGE.parent / "SHA256SUMS").read_text().splitlines())
    assert digest(BG_PACKAGE) == sums[BG_PACKAGE.name]
    out = BK / "fix-bg-one-tool"
    shutil.rmtree(out, ignore_errors=True)
    out.mkdir(parents=True)
    with tarfile.open(BG_PACKAGE) as archive:
        archive.extractall(out, filter="data")
    with tarfile.open(out / "userland-update.tar") as archive:
        archive.extractall(out / "update", filter="data")
    stage = out / "update/userland"
    assert read_text(out / "rollback.SHA256SUMS") == read_text(BASE_PACKAGE / "stage/SHA256SUMS")
    assert digest(out / "rollback.install.sh") == digest(BASE_PACKAGE / "stage/install.sh") == OLD_STAGE_INSTALLER
    check_stage(stage, NEW_STAGE_INSTALLER)
    return stage, out


def read_text(path):
    return Path(path).read_text()


def compose_daily_package():
    stage, bg = bg_stage()
    base_stage = BASE_PACKAGE / "stage"
    check_stage(base_stage, OLD_STAGE_INSTALLER)
    # NAM nam-r6c-f1 replaces the stage's final18 NativeAdrenoMetal; Turnip t22 and the GL compiler stay.
    kit = {row["tablet_path"]: row for row in table(NAM_KIT / "trust-cache.tsv")}
    nam_row = kit[NAM_DEST]
    new_nam = NAM_KIT / "root" / NAM_DEST[1:]
    assert digest(new_nam) == nam_row["sha256"] and nam_row["cdhash"] == NEW_NAM
    assert gate.signatures(new_nam) == {"arm64e": NEW_NAM}
    subprocess.run(["/usr/bin/codesign", "--verify", "--strict", "--ignore-resources", new_nam], check=True)
    for dest, row in kit.items():
        if dest != NAM_DEST:
            assert digest(BASE_PACKAGE / "root" / dest[1:]) == row["sha256"]
    compose = BK / "compose-stage"
    shutil.rmtree(compose, ignore_errors=True)
    shutil.copytree(stage, compose, symlinks=True)
    current = manifest(compose)[NAM_DEST.casefold()]
    assert current[6] == digest(BASE_PACKAGE / "root" / NAM_DEST[1:]) == manifest(base_stage)[NAM_DEST.casefold()][6]
    assert gate.signatures(compose / current[7]) == {"arm64e": OLD_NAM}
    change = user.File(NAM_DEST, digest(new_nam), current[3], f"{current[4]}:{current[5]}", new_nam)
    text, sums, uploads = user.merge_stage(*(read_text(compose / n) for n in STAGE_METADATA),
                                           {NAM_DEST.casefold(): change})
    assert set(uploads) == {current[7]}
    for rel, item in uploads.items():
        shutil.copyfile(item.source, compose / rel)
    (compose / "manifest.tsv").write_text(text)
    (compose / "SHA256SUMS").write_text(sums)
    normalise_modes(compose)
    check_stage(compose, NEW_STAGE_INSTALLER)

    assert not PACKAGE.exists()
    shutil.copytree(BASE_PACKAGE, PACKAGE, symlinks=True)
    assert inventory(PACKAGE / "rollback-stage") == inventory(base_stage)
    installed_stage = INSTALLED[1] / "stage"
    if INSTALLED[1] != BASE_PACKAGE:
        # Roll back to the stage the predecessor actually installed.
        shutil.rmtree(PACKAGE / "rollback-stage")
        shutil.copytree(installed_stage, PACKAGE / "rollback-stage", symlinks=True)
    shutil.rmtree(PACKAGE / "stage")
    shutil.copytree(compose, PACKAGE / "stage", symlinks=True)
    # The release overlay is defined against the round-5 stage, whatever the predecessor runs.
    new, old = manifest(PACKAGE / "stage"), manifest(BASE_PACKAGE / "stage")
    assert old.keys() <= new.keys(), sorted(old.keys() - new.keys())
    for key, row in old.items():
        if row[1] == "link":
            assert new[key] == row
    prior_rows = user.deployment(BASE_PACKAGE)
    changed = {k for k, row in new.items() if row != old.get(k) and row[1] != "link"}
    overlay = set(prior_rows) | changed
    for key in sorted(overlay - {STAGE_INSTALLER.casefold()}):
        if key not in new:
            assert digest(PACKAGE / "root" / prior_rows[key].dest[1:]) == prior_rows[key].sha
            continue
        row = new[key]
        dest, mode = row[8], row[3]
        path = PACKAGE / "root" / dest.lstrip("/")
        if key in prior_rows and prior_rows[key].sha == row[6]:
            assert digest(path) == row[6]
            continue
        for parent in reversed([p for p in path.parents if p.is_relative_to(PACKAGE / "root") and not p.exists()]):
            parent.mkdir()
            parent.chmod(0o755)
        if path.exists():
            path.chmod(0o644)
        shutil.copyfile(PACKAGE / "stage" / row[7], path)
        path.chmod(int(mode, 8))
    installer = PACKAGE / "root" / STAGE_INSTALLER.lstrip("/")
    installer.chmod(0o644)
    shutil.copyfile(PACKAGE / "stage/install.sh", installer)
    installer.chmod(0o755)
    with (PACKAGE / "deployment.tsv").open("w") as stream:
        stream.write(user.HEADER + "\n")
        for key in sorted(overlay):
            if key == STAGE_INSTALLER.casefold():
                stream.write(f"{STAGE_INSTALLER}\t{NEW_STAGE_INSTALLER}\t0755\troot:wheel\n")
            elif key in new:
                _, _, _, mode, owner, group, value, _, dest, _ = new[key]
                stream.write(f"{dest}\t{value}\t{mode}\t{owner}:{group}\n")
            else:
                item = prior_rows[key]
                stream.write(f"{item.dest}\t{item.sha}\t{item.mode}\t{item.owner}\n")
    index = PACKAGE / "SHA256SUMS"
    index.write_text("".join(f"{digest(p)}  {p.relative_to(PACKAGE)}\n"
                             for p in sorted(PACKAGE.rglob("*")) if p.is_file() and p != index))
    rows = user.deployment(PACKAGE)
    assert rows[NAM_DEST.casefold()].sha == nam_row["sha256"]
    assert rows[STAGE_INSTALLER.casefold()].sha == NEW_STAGE_INSTALLER
    typed = ["\t".join(new[key]) for key in sorted(overlay) if key in new and new[key][1] in ("agent", "daemon")]
    record = {"stage_rows": len(new), "deployment_rows": len(rows), "changed_stage_rows": sorted(new[k][8] for k in changed),
              "stage_checksums": check_stage(PACKAGE / "stage", NEW_STAGE_INSTALLER),
              "rollback_checksums": check_stage(PACKAGE / "rollback-stage", digest(INSTALLED[1] / "stage/install.sh")),
              "package_delta": sorted(diff(inventory(BASE_PACKAGE), inventory(PACKAGE))),
              "typed_rows": typed, "stage_installer_sha256": NEW_STAGE_INSTALLER,
              "predecessor_stage_installer_sha256": digest(INSTALLED[1] / "stage/install.sh"), "bg_package": str(BG_PACKAGE),
              "bg_package_sha256": digest(BG_PACKAGE), "bg_commit": BG_COMMIT, "nam_commit": NAM_COMMIT,
              "stages": {name: {f: digest(PACKAGE / name / f) for f in STAGE_METADATA}
                         for name in ("stage", "rollback-stage")}}
    save(PROOF / "userland.json", record)
    return bg, typed


def copy_fallback_package():
    assert not PACKAGE.exists()
    shutil.copytree(BASE_PACKAGE, PACKAGE, symlinks=True)
    assert inventory(PACKAGE) == inventory(BASE_PACKAGE)
    for line in (PACKAGE / "SHA256SUMS").read_text().splitlines():
        checksum, rel = line.split("  ", 1)
        assert digest(PACKAGE / rel) == checksum, rel
    check_stage(PACKAGE / "stage", OLD_STAGE_INSTALLER)
    save(PROOF / "userland.json", {"package_delta": [], "copied_from": str(BASE_PACKAGE),
                                   "deployment_rows": len(user.deployment(PACKAGE)),
                                   "stages": {name: {f: digest(PACKAGE / name / f) for f in STAGE_METADATA}
                                              for name in ("stage", "rollback-stage")}})


def trust_rows(base_rows, allow_before):
    """The package's executables and their trust rows; returns (rows, newly trusted CDHashes)."""
    rows, added = [], set()
    by_path = {row["tablet_path"]: row for row in base_rows}
    for file in sorted(user.deployment(PACKAGE).values(), key=lambda f: f.dest):
        signed = gate.signatures(file.source)
        for arch, cdhash in sorted(signed.items()):
            old = by_path.get(file.dest)
            previous = old["cdhash"] if old else ""
            action = "present" if cdhash in allow_before and (old is None or old["cdhash"] == cdhash) else "add"
            if cdhash not in allow_before:
                added.add(cdhash)
            if old or cdhash not in allow_before:
                rows.append(dict(arch=arch, category="0", cdhash=cdhash, flags="0", hash_type="2", lead_action=action,
                                 previous_cdhash=previous or cdhash, sha256=file.sha, tablet_path=file.dest))
    return rows, added


def rebuild_trust(c179, original, added):
    parse = c179["parse_trust"]
    modules, groups = parse(original, "r6b fallback")
    assert len(modules) == 40
    count = len(modules) - 1
    starts = struct.unpack(f"<{count}I", original[8:4 + 4 * len(modules)])
    base = struct.pack(f"<{count + 1}I", count, *(offset - (4 + len(modules[0])) for offset in starts))
    base += b"".join(modules[1:])
    additive = set(groups[0])
    assert bytes.fromhex(OLD_NAM) in additive
    assert not {bytes.fromhex(cd) for cd in added} & {cd for group in groups for cd in group}
    additive |= {bytes.fromhex(cd) for cd in added}
    builder = c179["load_helper"]("r5u_trust", SOURCE / "tooling/k27/stage-soft-metal.py").trust_bundle
    trust, rebuilt, hashes = c179["build_trust"](builder, base, modules[1:], additive)
    if VARIANT == "fallback":
        # Both variants trust every signed build across a switch. A distinct stable
        # module ID distinguishes their checksum-bound userland receipts.
        identity = uuid.uuid5(uuid.UUID(bytes=rebuilt[0][4:20]), "w49-ultimate-r5u-fallback")
        start = struct.unpack_from("<I", trust, 4)[0]
        trust = trust[:start + 4] + identity.bytes + trust[start + 20:]
        rebuilt, hashes = parse(trust, "Round 5u fallback")
    assert rebuilt[1:] == modules[1:] and hashes[0] == sorted(additive)
    return trust, rebuilt, hashes


def reference(directory, checksum):
    return {"path": str(directory / "esp.img"), "record": str(directory / "esp.json"), "sha256": checksum}


def install_metadata(record, installed, typed):
    shutil.copytree(R6B / PAD / "bindings-fallback", BINDINGS)
    if True:
        # Target selection among stages that share one installer (see stage_transition.py).
        shutil.copyfile(Path(__file__).with_name("stage_transition.py"), BINDINGS / "stage_transition.py")
    registry_file = BINDINGS / "userland-records.json"
    if VARIANT == "fallback":
        shutil.copyfile(DAILY_BINDINGS / "userland-records.json", registry_file)
    registry = load(registry_file)
    if VARIANT == "daily":
        entries = []
        for stage in (PACKAGE / "rollback-stage", BASE_PACKAGE / "stage", PACKAGE / "stage"):
            # Installed stage, the round-5 stage (fallback and its return path), the release stage;
            # identical stages (pad2 already runs this userland) are listed once.
            if all(digest(stage / "manifest.tsv") != entry["manifest.tsv"] for entry in entries):
                entries.append(stage_entry(stage))
        registry["stage_transitions"] = entries
    else:
        manifests = {entry["manifest.tsv"] for entry in registry["stage_transitions"]}
        assert {digest(DAILY_PACKAGE / n / "manifest.tsv") for n in ("rollback-stage", "stage")} <= manifests
        assert digest(PACKAGE / "stage/manifest.tsv") in manifests
    installed_sha = INSTALLED[2]
    if not any(installed_sha in row["esp_sha256"] for row in registry["releases"]):
        # The predecessor's own release record (rollback needs its checksum-bound deployment).
        found = [row for path in sorted(INSTALLED[0].parent.glob("bindings*/userland-records.json"))
                 for row in load(path)["releases"] if installed_sha in row["esp_sha256"]]
        assert found and all(row == found[0] for row in found), installed_sha
        registry["releases"].append(found[0])
    base_release = next(row for row in registry["releases"] if BASE_SHA in row["esp_sha256"])
    entry = {**base_release, "esp_sha256": [record["sha256"]], "deployment": str(PACKAGE / "deployment.tsv"),
             "deployment_sha256": digest(PACKAGE / "deployment.tsv")}
    if VARIANT == "daily":
        entry["typed_rows"] = typed
    registry["releases"].append(entry)
    save(registry_file, registry)
    commands = load(BASE_ESP / "install-commands.json")
    environment = {**commands["environment"], "PAD_INSTALL_PYTHON": str(BINDINGS / "with-bindings")}
    forward = list(commands["commands"][0])
    for option, value in (("--esp", D), ("--expect-record", installed / "esp.json"), ("--userland", PACKAGE)):
        forward[forward.index(option) + 1] = str(value)
    forward[0] = str(INS / "pad-install.sh")
    rollback = list(commands["rollback"])
    rollback[0] = str(INS / "pad-install.sh")
    result = {"commands": [forward], "environment": environment, "rollback": rollback}
    if VARIANT == "fallback":
        from_daily = forward.copy()
        from_daily[forward.index("--expect-record") + 1] = str(DAILY / "esp.json")
        return_daily = load(DAILY / "install-commands.json")["commands"][0]
        return_daily[return_daily.index("--expect-record") + 1] = str(D / "esp.json")
        result.update(from_daily=from_daily, return_daily=return_daily)
        for name in STAGE_METADATA:
            shutil.copyfile(DAILY / f"target-installed-{name}", D / f"daily-installed-{name}")
    save(D / "install-commands.json", result)


def main():
    os.umask(0o077)
    free = check_disk()
    run, old_pin, installed, prior, receipt, readback = predecessor()
    base = verify_esp(BASE_ESP, BASE_SHA)
    previous = load(installed / "esp.json")
    assert base["kc_source_commit"] == KC_COMMIT
    assert base["kc"]["sha256"] == digest(BASE_ESP / "kernel.macho") == KC_SHA
    # The installed Data stage is the predecessor package's stage.
    assert all(digest(receipt / n) == digest(INSTALLED[1] / "stage" / n) for n in STAGE_METADATA)
    if VARIANT == "daily":
        _, typed = compose_daily_package()
    else:
        assert (DAILY / "esp.json").is_file()
        copy_fallback_package()
        typed = None
    D.mkdir(parents=True)
    c179 = runpy.run_path(str(SOURCE / "tooling/persist/c179/mk-esp-c179.py"))
    fat_type = runpy.run_path(str(SOURCE / "tooling/persist/payload_update.py"))["Fat32Image"]
    kc, tc = c179["KC"], c179["TRUST"]
    old_cache = (BASE_ESP / "kernel.macho.trustcache").read_bytes()
    assert sha(old_cache) == base["files"][tc]
    _, groups = c179["parse_trust"](old_cache, "r6b fallback")
    allow_before = {cd.hex() for group in groups for cd in group}
    base_rows = table(BASE_ESP / "userland-trust-cache.tsv")
    daily_record = load(DAILY / "esp.json") if VARIANT == "fallback" else None
    if VARIANT == "daily":
        rows, added = trust_rows(base_rows, allow_before)
    else:
        rows, added = base_rows, set(daily_record["trust"]["added_cdhashes"])
        for file in user.deployment(PACKAGE).values():
            assert set(gate.signatures(file.source).values()) <= allow_before, file.dest
    # Keep r6b daily's final20 NAM trusted too, so r5u trusts every CDHash r6c3 trusts.
    added = set(added) | {R6B_NAM}
    monitor = sorted(added - {NEW_NAM, R6B_NAM})
    assert NEW_NAM in added and len(monitor) == 4, sorted(added)
    D.joinpath("userland-trust-cache.tsv").parent.mkdir(parents=True, exist_ok=True)
    write_table(D / "userland-trust-cache.tsv", rows)
    cache, modules, hashes = rebuild_trust(c179, old_cache, added)
    allow = {cd.hex() for group in hashes for cd in group}
    assert allow == allow_before | added
    for file in user.deployment(PACKAGE).values():
        assert set(gate.signatures(file.source).values()) <= allow, file.dest
    image = D / "esp.img"
    adt_key = c179["ADT"]
    replacements = {tc: cache}
    mic_change = None
    if VARIANT == "daily":
        # Mic digital silence (REA-mic-digital-silence.md): round 5's ADT tail turns the 4-mic quad capture on. The kernel
        # appends the ADT tail after the menu line and PianoAudio's parser takes the last mention, so the switch is
        # flipped in the tail itself (same length; the KC is unchanged).
        boot_args = c179["load_helper"]("r5u_boot_args", SOURCE / "tooling/adt/boot_args.py")
        old_adt = (BASE_ESP / "kernel.macho.adt").read_bytes()
        tail = boot_args.sets(old_adt)["piano-boot-args-macos"]
        words = tail.split()
        assert words.count("piano-audio-mic-quad=1") == 1 and not [w for w in words if w.startswith("piano-audio-mic-quad") and w != "piano-audio-mic-quad=1"]
        new_tail = " ".join("piano-audio-mic-quad=0" if w == "piano-audio-mic-quad=1" else w for w in words)
        new_adt = boot_args.with_set(old_adt, "macos", new_tail)
        assert len(new_adt) == len(old_adt) and sum(a != b for a, b in zip(old_adt, new_adt)) == 1
        replacements[adt_key] = new_adt
        menu = common.toml_loads(base_menu := (BASE_ESP / "unixnu.toml").read_text())
        merged = {}
        for entry in menu["entry"]:
            if entry["type"] == "xnu":
                before, status = boot_args.merged(entry.get("args", ""), old_adt)
                after, status_after = boot_args.merged(entry.get("args", ""), new_adt)
                assert status == status_after
                merged[entry["id"]] = (before, after, status)
        for name in ("macos-27.3", "macos-27.3-diag"):
            before, after, status = merged[name]
            assert status == "appended" and after.split().count("piano-audio-mic-quad=0") == 1
            assert [w for w in after.split() if w.startswith("piano-audio-mic-quad")][-1] == "piano-audio-mic-quad=0"
            assert before.replace("piano-audio-mic-quad=1", "piano-audio-mic-quad=0") == after
        mic_change = {"adt_tail_before": "piano-audio-mic-quad=1", "adt_tail_after": "piano-audio-mic-quad=0",
                      "merged_sha256": {name: {"before": sha(b.encode()), "after": sha(a.encode()), "status": st}
                                        for name, (b, a, st) in merged.items()}}
    layout, ranges, unchanged = replace_esp_payloads(fat_type, BASE_ESP / "esp.img", image, base["files"], replacements)
    image_sha = digest(image)
    fat = common.fat32_read(image, expected_sha=image_sha)
    assert not fat["problems"] and all(fat[key] == v for key, v in base["fat32"].items())
    payloads = fat["files"]
    file_hashes = {path: sha(data) for path, data in payloads.items()}
    assert file_hashes == {**base["files"], **{k: sha(v) for k, v in replacements.items()}}
    assert diff(base["files"], file_hashes).keys() == set(replacements)
    changed_vs_installed = diff(previous["files"], file_hashes).keys()
    assert changed_vs_installed and changed_vs_installed <= {kc, tc, c179["ADT"], c179["CONFIG"]}
    assert kc not in changed_vs_installed or PAD == "pad2"
    assert common.check_esp_payloads(payloads, base) == base["ram_window"]
    for key in (kc, tc, c179["ADT"], c179["CONFIG"]):
        data = payloads[key]
        target = D / PurePosixPath(key).name
        target.write_bytes(data)
        assert subprocess.check_output(["mtype", "-i", image, "::/" + key]) == data
        if key not in replacements:
            assert digest(target) == digest(BASE_ESP / target.name)
    assert digest(D / "kernel.macho") == KC_SHA
    fsck = subprocess.check_output(["/sbin/fsck_msdos", "-n", image], stderr=subprocess.STDOUT, text=True)
    assert "not correct" not in fsck and "Fix?" not in fsck
    old = reference(installed, old_pin)
    composition = reference(BASE_ESP, BASE_SHA)
    _, installed_groups = c179["parse_trust"]((installed / "kernel.macho.trustcache").read_bytes(), "installed")
    installed_allow = {cd.hex() for group in installed_groups for cd in group}
    assert sha((installed / "kernel.macho.trustcache").read_bytes()) == previous["files"][tc]
    assert installed_allow <= allow
    trust_over_installed = sorted(allow - installed_allow)
    changes = {name: {"before_sha256": row["before"], "sha256": row["after"]}
               for name, row in diff(previous["files"], file_hashes).items()}
    record = dict(base)
    record.update(variant=D.name, sha256=image_sha, files=file_hashes, base_esp=old, composition_base=composition,
                  rollback=old, rollback_by_predecessor={installed.name: old}, expected_current_record=old["record"],
                  expected_current_records=[old], replacements=changes, diff_proof=str(D / "diff-proof.json"),
                  method="r6b fallback FAT32 image (KC, ADT and boot configuration unchanged) with rebuilt userland trust cache")
    record["kc"] = {**base["kc"], "path": str(D / "kernel.macho")}
    record["trust"] = {**base["trust"], "sha256_before": sha(old_cache), "sha256": sha(cache),
                       "added_cdhashes": sorted(added), "removed_cdhashes": [],
                       "additive_cdhashes": [cd.hex() for cd in hashes[0]],
                       "additive_uuid": str(uuid.UUID(bytes=modules[0][4:20])), "unique_cdhashes": len(allow),
                       "hashes_per_module": list(map(len, hashes)), "unchanged_modules": 39,
                       "monitor_cdhashes": monitor}
    nam = next(row for row in rows if row["tablet_path"] == NAM_DEST)
    record["nam_release"] = nam
    binaries = []
    deployed = {f.dest: f for f in user.deployment(PACKAGE).values()}
    for dest, file in sorted(deployed.items()):
        signed = gate.signatures(file.source)
        if signed:
            binaries.append({"path": str(file.source), "tablet_path": dest, "sha256": file.sha,
                             "slices": [{"arch": arch, "cdhash": cd} for arch, cd in sorted(signed.items())]})
    record["binaries"] = binaries
    stages = {name: {key: digest(PACKAGE / name / key) for key in STAGE_METADATA}
              for name in ("stage", "rollback-stage")}
    record["installed_manifest"] = {**base["installed_manifest"], "sha256": stages["rollback-stage"]["manifest.tsv"],
                                    "sums_sha256": stages["rollback-stage"]["SHA256SUMS"]}
    record["deployment_stage"] = {"install_sh_sha256": digest(PACKAGE / "stage/install.sh"),
                                  "manifest_sha256": stages["stage"]["manifest.tsv"],
                                  "sums_sha256": stages["stage"]["SHA256SUMS"]}
    for prefix, stage in (("prior", "rollback-stage"), ("target", "stage")):
        for name in STAGE_METADATA:
            shutil.copyfile(PACKAGE / stage / name, D / f"{prefix}-installed-{name}")
    deployment = PACKAGE / "deployment.tsv"
    record["c179_userland"] = {
        **base["c179_userland"], "deployment": str(deployment), "deployment_rows": len(deployed),
        "deployment_sha256": digest(deployment), "sums_sha256": digest(PACKAGE / "SHA256SUMS"),
        "checksum_rows": len((PACKAGE / "SHA256SUMS").read_text().splitlines()), "nam_sha256": nam["sha256"],
        "nam_source_commit": NAM_COMMIT if VARIANT == "daily" else "8ec6f3e8",
        "monitor_source_commit": BG_COMMIT if VARIANT == "daily" else base["c179_userland"]["monitor_source_commit"],
        "trust_rows": str(D / "userland-trust-cache.tsv"),
        "changed_paths": load(PROOF / "userland.json").get("changed_stage_rows", []),
    }
    record["preflight"] = {**base["preflight"], "host_driver": str(Path(__file__).with_name("dry-driver")),
                           "script": str(INS / "pad-install.sh"), "rollback_reference": old["record"],
                           "rollback_references": [old["record"]]}
    if VARIANT == "fallback":
        daily_ref = reference(DAILY, daily_record["sha256"])
        assert diff(daily_record["files"], file_hashes).keys() == {tc, c179["ADT"]}  # the fallback keeps the round-5 ADT (mic-quad=1)
        assert record["trust"]["additive_cdhashes"] == daily_record["trust"]["additive_cdhashes"]
        daily_cache = (DAILY / "kernel.macho.trustcache").read_bytes()
        start = struct.unpack_from("<I", cache, 4)[0]
        assert len(daily_cache) == len(cache) and daily_cache[start + 4:start + 20] != cache[start + 4:start + 20]
        assert (daily_cache[:start + 4], daily_cache[start + 20:]) == (cache[:start + 4], cache[start + 20:])
        record["expected_current_records"].append(daily_ref)
        record["rollback_by_predecessor"][DAILY.name] = daily_ref
        record["preflight"]["rollback_references"].append(daily_ref["record"])
    if mic_change:
        record["adt"] = {**base["adt"], "sha256": file_hashes[c179["ADT"]]}
        for name, row in mic_change["merged_sha256"].items():
            entry = record["boot_args"]["menu_entries"][name]
            assert entry["merged_sha256"] == row["before"], name
            entry["merged_sha256"] = row["after"]
        record["mic_quad_change"] = mic_change
    save(D / "esp.json", record)
    save(D / "expect-files.json", {"files": file_hashes})
    (D / "esp.img.sha256").write_text(f"{image_sha}  esp.img\n")
    save(D / "diff-proof.json", {
        "pad": PAD, "image_sha256": image_sha, "record_sha256": digest(D / "esp.json"),
        "kc_sha256": KC_SHA, "config_sha256": sha(payloads[c179["CONFIG"]]), "composition_base": composition,
        "changed_trust_modules": [0], "trust_module_count": len(modules), "fsck_msdos": fsck,
        "payload_layout": layout, "modified_ranges": ranges, "identical_bytes_outside_ranges": unchanged,
        "installed": {**old, "data_receipt": str(run), "verified_esp_readback": str(readback), "esp_changes": changes,
                      "trust_added": trust_over_installed, "release_trust_added": sorted(added), "trust_removed": [], "prior_stage_sha256": stages["rollback-stage"]},
        "deployment_stage_sha256": stages["stage"], "free_bytes": free,
    })
    save(PROOF / "predecessor-receipt.json", {
        "sha256": old_pin, "directory": str(installed), "data_receipt": str(run), "data_stage": str(receipt),
        "verified_esp_readback": str(readback), "package": str(prior),
    })
    install_metadata(record, installed, typed)
    print(f"{PAD} {VARIANT} {image_sha} composed against installed {old_pin}; KC {KC_SHA}")


if __name__ == "__main__":
    main()
