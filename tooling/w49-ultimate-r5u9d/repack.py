"""Prepare a receipt-bound w49-r5u9d image (r5u9c + OSK f6ee055f + KC 70a21379, see release.py) and Data stage on the host (pad1 and pad2).

r5u9c = r5u9b no-keys (composed exactly as below) + ONE fix: the B3 en0 Wi-Fi service job file (EN0_PLIST_SHA) runs a
root-only normalisation of /private/var/piano (pad1: uid 99 _unknown -> root:wheel, go-w) before exec'ing the unchanged daemon.

r5u9b = r5u9 (composed exactly as below) + B4 (PianoMonitor executable, trust: its new CDHash), C1 (ADT macOS tail
+ piano-backlight-keys=1 unless R5U9B_BACKLIGHT_KEYS=0) and, pad2 only, the unit's speaker calibration files on the
ESP with their /chosen pins (add_esp_files, spk_pins). KC e52de43e unchanged.

r5u9 = r5u8 (composed exactly as below) + MERGE-BATCH-1 B1-B3 rows (add_batch1_rows): pad1 gains pad2's spotlight-scope
LaunchDaemon; both pads gain units piano-spotlight-index + piano-desktop-ux and the en0 Wi-Fi service LaunchDaemon.
KC and ADT unchanged; trust CDHash set unchanged (scripts and plists only), module identity w49-ultimate-r5u9-daily.

r5u8 = the r5u7 daily (KC e52de43e, r5u7's ADT, no reverse-vbus arg) + the OSK login-window userland fix
(piano-osk-watch 14ac107e, piano-osk-setup + piano-osk-first-boot from 3a622114e; pad1 also gains pad2's first-boot
LaunchDaemon) + optionally the still-wallpaper script fix (R5U8_WALLPAPER). Trust cache: + the new OSK CDHash.

r5u7 = r5u6 + ONE kernel-collection change: PianoTouch busy pace (fix-touch-busy-pace e95034ab). Same ADT, boot
configuration, trust cache (r5u6's module identity kept, so the trust cache is r5u6's byte for byte) and userland.
daily:    Round 5 daily ESP + the r5u7 KC (round 5 + PianoA830 GPU tsens sensor-fault fix + PianoTouch busy pace)
          + r5u's ADT (piano-audio-mic-quad=0 in the macOS tail) + rebuilt userland trust-cache module
          + Data stage = the Round 5 stage (old per-tool agents) with NativeAdrenoMetal and, for the ssbo-range kit,
            nam-gl-compiler swapped.
fallback: plain Round 5 (KC, ADT, boot configuration, userland byte for byte) with the same
          trust set under a distinct additive module UUID.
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
from release import GPU_ASSETS, GL_OLD_CDHASH, GL_OLD_SHA
from release import (
    INSTALLED, BASE_BINDINGS, BASE_ESP, BASE_PACKAGE, BASE_SHA, BINDINGS, BK, D, DAILY, DAILY_BINDINGS,
    DAILY_PACKAGE, EXTRA_TRUST, INS, OSK_SETUP_DEST, OSK_SETUP_OLD_SHA, SET_KEY_NEW, SET_KEY_OLD, TURNIP_CDHASH, TURNIP_DEST, TURNIP_FILE, TURNIP_OLD_CDHASH, TURNIP_SHA, OSK_CDHASH, OSK_DEST, OSK_FILE, OSK_OLD_CDHASH, OSK_SHA, KC_COMMIT, KC_FILE, KC_PROOF, KC_SHA, NAM_COMMIT, NAM_DEST, NAM_KIT, NEW_NAM, OLD_NAM,
    OLD_STAGE_INSTALLER, PACKAGE, PAD, PROOF, R5_KC, R5_KC_COMMIT, R5_PACKAGE, R5U_ESP, SOURCE, STAGE_INSTALLER, VARIANT, W,
    R5U7_ESP, R5U7B_ESP, REVERSE_VBUS_ARG, OSK_SETUP_R5U7_SHA, OSK_SETUP_FILE, OSK_SETUP_SHA, OSK_FIRST_BOOT_DEST,
    OSK_FIRST_BOOT_OLD_SHA, OSK_FIRST_BOOT_FILE, OSK_FIRST_BOOT_SHA, FIRST_BOOT_PLIST_DEST, FIRST_BOOT_PLIST_FILE,
    FIRST_BOOT_PLIST_SHA, FIRST_BOOT_PLIST_ROW, WALLPAPER_DEST, WALLPAPER_OLD_SHA, WALLPAPER_FILE, WALLPAPER_COMMIT,
    R5U8_STAGE, SCOPE_PLIST_DEST, SCOPE_PLIST_SHA, SCOPE_PLIST_ROW, SCOPE_SCRIPT_DEST, B2_UNITS, EN0_PLIST_SOURCE,
    EN0_PLIST_DEST, EN0_PLIST_SHA, EN0_PLIST_OLD_SHA, EN0_PLIST_ROW, EN0_BIN_DEST, EN0_BIN_SHA,
    MONITOR_DEST, MONITOR_OLD_SHA, MONITOR_OLD_CDHASH, MONITOR_APP, MONITOR_FILE, MONITOR_SHA, MONITOR_CDHASH,
    MONITOR_UNCHANGED, BACKLIGHT_KEYS, BACKLIGHT_ARG, SPK_PACK, SPK_FILES, PAD1_RE25_SHA,
    check_disk, diff, digest, git, inventory, load, predecessor, save, sha, verify_esp,
)

sys.path[:0] = [str(INS), str(SOURCE / "tooling/persist")]
import common
import legacy_agents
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


def read_text(path):
    return Path(path).read_text()


def stage_job_plist(source, scripts):
    """The job file bytes tooling/userland/stage.py stages for a default-on unit (its name_script rule, XML re-dump)."""
    import plistlib
    name_script = runpy.run_path(str(SOURCE / "tooling/userland/stage.py"))["name_script"]
    data = source.read_bytes()
    job = plistlib.loads(data)
    if name_script(job, scripts):
        data = plistlib.dumps(job, fmt=plistlib.FMT_XML)
    return data


def add_batch1_rows(compose):
    """MERGE-BATCH-1 B1-B3: new manifest rows + staged bytes; returns the added rows (tuples)."""
    text = (compose / "manifest.tsv").read_text()
    rows = text.splitlines()
    present = {line.split("\t")[8].casefold() for line in rows if not line.startswith("#")}
    checksums, _, problems = user.parse_checksums((compose / "SHA256SUMS").read_text())
    assert not problems
    additions = []   # (row, bytes, insert-after dest or None = append)
    # B1 (pad1): pad2 r5u8's row and bytes verbatim, at pad2's position.
    pad2_stage = R5U8_STAGE["pad2"]
    pad2_rows = (pad2_stage / "manifest.tsv").read_text().splitlines()
    pad2_row = next(line for line in pad2_rows if line.split("\t")[8:9] == [SCOPE_PLIST_DEST])
    assert tuple(pad2_row.split("\t")) == SCOPE_PLIST_ROW
    scope_bytes = (pad2_stage / SCOPE_PLIST_ROW[7]).read_bytes()
    assert sha(scope_bytes) == SCOPE_PLIST_SHA
    scope_key = SCOPE_PLIST_DEST.casefold()
    if PAD == "pad1":
        assert scope_key not in present and SCOPE_SCRIPT_DEST.casefold() in present
        before = pad2_rows[pad2_rows.index(pad2_row) - 1].split("\t")[8]
        additions.append((SCOPE_PLIST_ROW, scope_bytes, before))
    else:
        assert next(line for line in rows if line.split("\t")[8:9] == [SCOPE_PLIST_DEST]) == pad2_row
        assert checksums[SCOPE_PLIST_ROW[7]] == SCOPE_PLIST_SHA
    # B3 (both): the en0 job file, a typed pad-install overlay row placed before its binary's row.
    en0_bin = next(line.split("\t") for line in rows if line.split("\t")[8:9] == [EN0_BIN_DEST])
    assert en0_bin[0] == "pad-install" and en0_bin[6] == EN0_BIN_SHA and EN0_PLIST_DEST.casefold() not in present
    en0_bytes = EN0_PLIST_SOURCE.read_bytes()
    assert sha(en0_bytes) == EN0_PLIST_SHA
    # r5u9c: only ProgramArguments differs from r5u9b's job file; the binary path, user, labels and log paths stay.
    import plistlib
    old_job = plistlib.loads((W.parent / "w49-r5u9b-nokeys" / PAD / "userland-w49-ultimate-r5u9b/stage" / EN0_PLIST_ROW[7]).read_bytes())
    new_job = plistlib.loads(en0_bytes)
    assert sha((W.parent / "w49-r5u9b-nokeys" / PAD / "userland-w49-ultimate-r5u9b/stage" / EN0_PLIST_ROW[7]).read_bytes()) == EN0_PLIST_OLD_SHA
    assert {k: v for k, v in old_job.items() if k != "ProgramArguments"} == {k: v for k, v in new_job.items() if k != "ProgramArguments"}
    assert old_job["ProgramArguments"] == [EN0_BIN_DEST] and new_job["ProgramArguments"][:2] == ["/bin/sh", "-c"]
    assert new_job["ProgramArguments"][2].endswith("; exec " + EN0_BIN_DEST) and len(new_job["ProgramArguments"]) == 3
    subprocess.run(["/bin/sh", "-n", "-c", new_job["ProgramArguments"][2]], check=True)
    anchor = rows[rows.index("\t".join(en0_bin)) - 1].split("\t")[8]
    additions.append((EN0_PLIST_ROW, en0_bytes, anchor))
    # B2 (both): units piano-spotlight-index, piano-desktop-ux appended in toml order (script row, then job row).
    for unit, ((script_src, script_dest, script_sha), (plist_src, plist_dest, plist_sha)) in B2_UNITS.items():
        assert not [line for line in rows if line.split("\t")[0] == unit]
        assert script_dest.casefold() not in present and plist_dest.casefold() not in present
        script = (SOURCE / script_src).read_bytes()
        assert sha(script) == script_sha and script.startswith(b"#!/bin/sh\n")
        subprocess.run(["/bin/sh", "-n", SOURCE / script_src], check=True)
        job = stage_job_plist(SOURCE / plist_src, {script_dest: script.partition(b"\n")[0]})
        assert sha(job) == plist_sha, (plist_src, sha(job))
        label = Path(plist_dest).stem
        additions.append(((unit, "file", "1", "0755", "root", "wheel", script_sha, f"files/{unit}/{Path(script_dest).name}",
                           script_dest, "-"), script, None))
        additions.append(((unit, "daemon", "1", "0644", "root", "wheel", plist_sha, f"files/{unit}/{Path(plist_dest).name}",
                           plist_dest, label), job, None))
    for row, data, after in additions:
        assert sha(data) == row[6] and row[7] not in checksums and not (compose / row[7]).exists()
        target = compose / row[7]
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(data)
        line = "\t".join(row)
        if after is None:
            rows.append(line)
        else:
            index = next(i for i, other in enumerate(rows) if other.split("\t")[8:9] == [after])
            rows.insert(index + 1, line)
        checksums[row[7]] = row[6]
    text = "\n".join(rows) + "\n"
    (compose / "manifest.tsv").write_text(text)
    checksums["manifest.tsv"] = user.manifest_checksum(text)
    assert checksums["manifest.tsv"] == digest(compose / "manifest.tsv")
    (compose / "SHA256SUMS").write_text(user.checksum_text(checksums))
    parsed, errors = user.parse_manifest(text.splitlines())
    assert not errors, errors
    return [row for row, _, _ in additions]


def compose_daily_package():
    base_stage = BASE_PACKAGE / "stage"
    check_stage(base_stage, OLD_STAGE_INSTALLER)
    # The Round 5 package's stage, root and deployment are the base package's byte for byte.
    for name in ("stage", "root", "deployment.tsv"):
        assert inventory(R5_PACKAGE / name) == inventory(BASE_PACKAGE / name) if name != "deployment.tsv" else \
            digest(R5_PACKAGE / name) == digest(BASE_PACKAGE / name), name
    stage = base_stage
    # The selected NAM replaces the stage's final18-sd2 NativeAdrenoMetal. The ssbo-range kit also replaces the dp2 GL
    # compiler; an older kit's present row keeps the base package's one. Turnip is replaced below from TURNIP_FILE.
    kit = {row["tablet_path"]: row for row in table(NAM_KIT / "trust-cache.tsv")}
    nam_row = kit[NAM_DEST]
    new_nam = NAM_KIT / "root" / NAM_DEST[1:]
    assert digest(new_nam) == nam_row["sha256"] and nam_row["cdhash"] == NEW_NAM
    assert gate.signatures(new_nam) == {"arm64e": NEW_NAM}
    subprocess.run(["/usr/bin/codesign", "--verify", "--strict", "--ignore-resources", new_nam], check=True)
    gl_dest = str(PurePosixPath(NAM_DEST).with_name("nam-gl-compiler"))
    gl_row = kit[gl_dest]
    assert gl_row["lead_action"] in ("add", "present")
    replace_gl = gl_row["lead_action"] == "add"
    if replace_gl:
        gl_sha, gl_cdhash = GPU_ASSETS["nam-gl-compiler"]
        new_gl = NAM_KIT / "root" / gl_dest[1:]
        assert gl_row["previous_cdhash"] == GL_OLD_CDHASH
        assert digest(new_gl) == gl_row["sha256"] == gl_sha and gl_row["cdhash"] == gl_cdhash
        assert gate.signatures(new_gl) == {"arm64": gl_cdhash}
        subprocess.run(["/usr/bin/codesign", "--verify", "--strict", "--ignore-resources", new_gl], check=True)
    for dest, row in kit.items():
        if dest != NAM_DEST and not (dest == gl_dest and replace_gl):
            assert digest(BASE_PACKAGE / "root" / dest[1:]) == row["sha256"]
    compose = BK / "compose-stage"
    shutil.rmtree(compose, ignore_errors=True)
    shutil.copytree(stage, compose, symlinks=True)
    current = manifest(compose)[NAM_DEST.casefold()]
    assert current[6] == digest(BASE_PACKAGE / "root" / NAM_DEST[1:]) == manifest(base_stage)[NAM_DEST.casefold()][6]
    assert gate.signatures(compose / current[7]) == {"arm64e": OLD_NAM}
    change = user.File(NAM_DEST, digest(new_nam), current[3], f"{current[4]}:{current[5]}", new_nam)
    osk = manifest(compose)[OSK_DEST.casefold()]
    assert gate.signatures(compose / osk[7]) == {"arm64": OSK_OLD_CDHASH}
    assert digest(OSK_FILE) == OSK_SHA and gate.signatures(OSK_FILE) == {"arm64": OSK_CDHASH}
    subprocess.run(["/usr/bin/codesign", "--verify", "--strict", OSK_FILE], check=True)
    osk_change = user.File(OSK_DEST, OSK_SHA, osk[3], f"{osk[4]}:{osk[5]}", OSK_FILE)
    icd = manifest(compose)[TURNIP_DEST.casefold()]
    assert gate.signatures(compose / icd[7]) == {"arm64e": TURNIP_OLD_CDHASH}
    assert digest(TURNIP_FILE) == TURNIP_SHA and gate.signatures(TURNIP_FILE) == {"arm64e": TURNIP_CDHASH}
    subprocess.run(["/usr/bin/codesign", "--verify", "--strict", TURNIP_FILE], check=True)
    icd_change = user.File(TURNIP_DEST, TURNIP_SHA, icd[3], f"{icd[4]}:{icd[5]}", TURNIP_FILE)
    # The addons copy is a link row into the cryptex view of the bundle (bindfs of app-library): it carries no bytes
    # of its own and stays unchanged, so the one file row covers both views.
    links = [r for r in manifest(compose).values() if r[1] == "link" and r[8].endswith("/libvulkan_freedreno.dylib")]
    assert len(links) == 1 and (compose / links[0][7]).read_text().endswith(
        "/NativeAdrenoMetal.bundle/Contents/MacOS/libvulkan_freedreno.dylib"), links
    assert not [r for r in manifest(compose).values() if r[1] == "file" and r[8].endswith("/libvulkan_freedreno.dylib")
                and r[8] != TURNIP_DEST]
    setup = manifest(compose)[OSK_SETUP_DEST.casefold()]
    assert setup[6] == OSK_SETUP_OLD_SHA == digest(compose / setup[7])
    # r5u6/r5u7 shipped the Round 5 script with the set_key patch (53cc01dc); r5u8 ships the fix branch's script.
    body = (compose / setup[7]).read_text()
    assert body.count(SET_KEY_OLD) == 1
    assert sha(body.replace(SET_KEY_OLD, SET_KEY_NEW).encode()) == OSK_SETUP_R5U7_SHA
    assert digest(OSK_SETUP_FILE) == OSK_SETUP_SHA
    subprocess.run(["/bin/bash", "-n", OSK_SETUP_FILE], check=True)
    setup_change = user.File(OSK_SETUP_DEST, OSK_SETUP_SHA, setup[3], f"{setup[4]}:{setup[5]}", OSK_SETUP_FILE)
    first = manifest(compose)[OSK_FIRST_BOOT_DEST.casefold()]
    assert first[6] == OSK_FIRST_BOOT_OLD_SHA == digest(compose / first[7])
    assert digest(OSK_FIRST_BOOT_FILE) == OSK_FIRST_BOOT_SHA
    subprocess.run(["/bin/sh", "-n", OSK_FIRST_BOOT_FILE], check=True)
    first_change = user.File(OSK_FIRST_BOOT_DEST, OSK_FIRST_BOOT_SHA, first[3], f"{first[4]}:{first[5]}", OSK_FIRST_BOOT_FILE)
    changes = {NAM_DEST.casefold(): change, OSK_DEST.casefold(): osk_change, TURNIP_DEST.casefold(): icd_change,
               OSK_SETUP_DEST.casefold(): setup_change, OSK_FIRST_BOOT_DEST.casefold(): first_change}
    expected_uploads = {current[7], osk[7], icd[7], setup[7], first[7]}
    if replace_gl:
        gl = manifest(compose)[gl_dest.casefold()]
        assert gl[6] == GL_OLD_SHA == digest(compose / gl[7])
        assert gate.signatures(compose / gl[7]) == {"arm64": GL_OLD_CDHASH}
        changes[gl_dest.casefold()] = user.File(gl_dest, gl_sha, gl[3], f"{gl[4]}:{gl[5]}", new_gl)
        expected_uploads.add(gl[7])
    # r5u9c B4: the PianoMonitor executable only (bundle seal, Info.plist, PkgInfo, embedded agents byte-identical).
    monitor = manifest(compose)[MONITOR_DEST.casefold()]
    assert monitor[6] == MONITOR_OLD_SHA == digest(compose / monitor[7]) and monitor[2] == "1"
    assert gate.signatures(compose / monitor[7]) == {"arm64": MONITOR_OLD_CDHASH}
    assert digest(MONITOR_FILE) == MONITOR_SHA and gate.signatures(MONITOR_FILE) == {"arm64": MONITOR_CDHASH}
    subprocess.run(["/usr/bin/codesign", "--verify", "--strict", MONITOR_APP], check=True)
    ident = subprocess.run(["/usr/bin/codesign", "-dvvv", MONITOR_APP], capture_output=True, text=True).stderr
    assert "Identifier=com.unixnu.piano-monitor\n" in ident and "Signature=adhoc" in ident and "TeamIdentifier=not set" in ident
    for inside, dest in MONITOR_UNCHANGED.items():
        row = manifest(compose)[dest.casefold()]
        assert digest(MONITOR_APP / "Contents" / inside) == row[6] == digest(compose / row[7]), dest
    shipped_agents = {Path(r[8]).name: r[6] for r in manifest(compose).values()
                      if r[8].startswith("/Applications/PianoMonitor.app/Contents/Library/LaunchAgents/")}
    built_agents = {p.name: digest(p) for p in (MONITOR_APP / "Contents/Library/LaunchAgents").iterdir()}
    assert shipped_agents == built_agents, (shipped_agents, built_agents)
    ents = subprocess.run(["/usr/bin/codesign", "-d", "--entitlements", "-", "--xml", MONITOR_FILE], capture_output=True)
    assert not ents.stdout.strip(), "PianoMonitor gained entitlements"
    changes[MONITOR_DEST.casefold()] = user.File(MONITOR_DEST, MONITOR_SHA, monitor[3], f"{monitor[4]}:{monitor[5]}", MONITOR_FILE)
    expected_uploads.add(monitor[7])
    if WALLPAPER_FILE:
        paper = manifest(compose)[WALLPAPER_DEST.casefold()]
        assert paper[6] == WALLPAPER_OLD_SHA == digest(compose / paper[7]) and WALLPAPER_COMMIT
        subprocess.run(["/bin/bash", "-n", WALLPAPER_FILE], check=True)
        changes[WALLPAPER_DEST.casefold()] = user.File(WALLPAPER_DEST, digest(WALLPAPER_FILE), paper[3],
                                                       f"{paper[4]}:{paper[5]}", WALLPAPER_FILE)
        expected_uploads.add(paper[7])
    text, sums, uploads = user.merge_stage(*(read_text(compose / n) for n in STAGE_METADATA), changes)
    assert set(uploads) == expected_uploads, sorted(uploads)
    for rel, item in uploads.items():
        shutil.copyfile(item.source, compose / rel)
    (compose / "manifest.tsv").write_text(text)
    (compose / "SHA256SUMS").write_text(sums)
    plist_key = FIRST_BOOT_PLIST_DEST.casefold()
    if plist_key not in manifest(compose):
        # pad1: add pad2's first-boot LaunchDaemon row (typed daemon, staged under files/pad-install) and its bytes.
        assert PAD == "pad1" and digest(FIRST_BOOT_PLIST_FILE) == FIRST_BOOT_PLIST_SHA
        rel = FIRST_BOOT_PLIST_ROW[7]
        target = compose / rel
        assert not target.exists()
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(FIRST_BOOT_PLIST_FILE, target)
        rows = text.splitlines()
        anchor = next(i for i, line in enumerate(rows) if line.split("\t")[8:9] == [OSK_FIRST_BOOT_DEST])
        rows.insert(anchor, "\t".join(FIRST_BOOT_PLIST_ROW))   # pad2's order: the plist row precedes the script row
        text = "\n".join(rows) + "\n"
        (compose / "manifest.tsv").write_text(text)
        checksums, _, problems = user.parse_checksums(sums)
        assert not problems and rel not in checksums
        checksums[rel] = FIRST_BOOT_PLIST_SHA
        checksums["manifest.tsv"] = user.manifest_checksum(text)
        assert checksums["manifest.tsv"] == digest(compose / "manifest.tsv")
        (compose / "SHA256SUMS").write_text(user.checksum_text(checksums))
    else:
        assert PAD == "pad2" and manifest(compose)[plist_key] == list(FIRST_BOOT_PLIST_ROW)
    # r5u9: MERGE-BATCH-1 B1-B3 rows.
    batch1 = add_batch1_rows(compose)
    # The nine bundled Aqua jobs go back to plain /Library/LaunchAgents agents (legacy_agents.py).
    agents = legacy_agents.convert(compose)
    new_installer = digest(compose / "install.sh")
    assert new_installer != OLD_STAGE_INSTALLER
    normalise_modes(compose)
    check_stage(compose, new_installer)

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
                stream.write(f"{STAGE_INSTALLER}\t{new_installer}\t0755\troot:wheel\n")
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
    if replace_gl:
        assert rows[gl_dest.casefold()].sha == gl_row["sha256"]
    assert rows[STAGE_INSTALLER.casefold()].sha == new_installer
    typed = ["\t".join(new[key]) for key in sorted(overlay) if key in new and new[key][1] in ("agent", "daemon")]
    record = {"stage_rows": len(new), "deployment_rows": len(rows), "changed_stage_rows": sorted(new[k][8] for k in changed),
              "stage_checksums": check_stage(PACKAGE / "stage", new_installer), "legacy_agents": agents,
              "rollback_checksums": check_stage(PACKAGE / "rollback-stage", digest(INSTALLED[1] / "stage/install.sh")),
              "package_delta": sorted(diff(inventory(BASE_PACKAGE), inventory(PACKAGE))),
              "typed_rows": typed, "stage_installer_sha256": new_installer, "batch1_rows": ["\t".join(row) for row in batch1],
              "predecessor_stage_installer_sha256": digest(INSTALLED[1] / "stage/install.sh"),
              "nam_commit": NAM_COMMIT, "nam_cdhash": NEW_NAM, "nam_kit": str(NAM_KIT),
              "stages": {name: {f: digest(PACKAGE / name / f) for f in STAGE_METADATA}
                         for name in ("stage", "rollback-stage")}}
    save(PROOF / "userland.json", record)
    return None, typed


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
    modules, groups = parse(original, "Round 5")
    assert len(modules) == 40
    count = len(modules) - 1
    starts = struct.unpack(f"<{count}I", original[8:4 + 4 * len(modules)])
    base = struct.pack(f"<{count + 1}I", count, *(offset - (4 + len(modules[0])) for offset in starts))
    base += b"".join(modules[1:])
    additive = set(groups[0])
    assert bytes.fromhex(OLD_NAM) in additive
    assert not {bytes.fromhex(cd) for cd in added} & {cd for group in groups for cd in group}
    additive |= {bytes.fromhex(cd) for cd in added}
    builder = c179["load_helper"]("r5u7_trust", SOURCE / "tooling/k27/stage-soft-metal.py").trust_bundle
    trust, rebuilt, hashes = c179["build_trust"](builder, base, modules[1:], additive)
    if True:
        # Both variants trust every signed build across a switch. A distinct stable module ID distinguishes their
        # checksum-bound userland receipts. r5u7 daily trusts exactly r5u5's set; its own module ID keeps its ESP
        # (and so its release receipt) distinct from r5u5's, whose image it would otherwise equal byte for byte.
        # r5u8 adds the OSK 14ac107e CDHash: new contents, so a new stable module identity.
        # r5u9: same CDHash set as r5u8; its own identity keeps the ESP (release receipt) distinct from r5u8's.
        identity = uuid.uuid5(uuid.UUID(bytes=rebuilt[0][4:20]), f"w49-ultimate-r5u9d-{VARIANT}"
                                  + ("" if BACKLIGHT_KEYS == "1" else "-nokeys"))
        start = struct.unpack_from("<I", trust, 4)[0]
        trust = trust[:start + 4] + identity.bytes + trust[start + 20:]
        rebuilt, hashes = parse(trust, f"r5u7 {VARIANT}")
    assert rebuilt[1:] == modules[1:] and hashes[0] == sorted(additive)
    return trust, rebuilt, hashes


def reference(directory, checksum):
    return {"path": str(directory / "esp.img"), "record": str(directory / "esp.json"), "sha256": checksum}


def install_metadata(record, installed, typed):
    shutil.copytree(BASE_BINDINGS, BINDINGS)
    if True:
        # Target selection among stages that share one installer (see stage_transition.py).
        shutil.copyfile(Path(__file__).with_name("stage_transition.py"), BINDINGS / "stage_transition.py")
    # r5u9d: the panel pre-gate accepts either orientation (installer 82e476c = release 18dd3c375); the bindings carry the
    # same two files as the installer's release-bindings.
    for name in ("panel-pre-gate.sh", "panel_gate.py"):
        shutil.copyfile(INS / "release-bindings" / name, BINDINGS / name)
    assert "(2136, 3200)" in (BINDINGS / "panel_gate.py").read_text()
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


def spk_pins(boot_args, adt):
    """pad2: add piano-spk-{prot,re25,dolby}-pin to /chosen exactly as pad1's ADT carries them (36-byte value)."""
    root = boot_args.load(adt)
    node = boot_args.chosen(root)
    assert not [p for p in node[0] if p[0].startswith("piano-spk-")]
    rows = {}
    for path, name, prop, digest_hex in SPK_FILES:
        data = (SPK_PACK / name).read_bytes()
        assert sha(data) == digest_hex
        value = struct.pack("<I", len(data)) + bytes.fromhex(digest_hex)
        node[0].append([prop, len(value), value, None])
        rows[prop] = {"esp_path": path, "bytes": len(data), "sha256": digest_hex, "private": True}
    out = boot_args.serialize(root)
    check = {p[0]: p for p in boot_args.chosen(boot_args.load(out))[0] if p[0].startswith("piano-spk-")}
    assert set(check) == set(rows) and all(check[k][1] == 36 for k in check)
    assert boot_args.sets(out) == boot_args.sets(adt)
    assert rows["piano-spk-re25-pin"]["sha256"] != PAD1_RE25_SHA   # per-unit Re25, not pad1's
    return out, {"pins": rows, "adt_bytes_before": len(adt), "adt_bytes": len(out),
                 "source": "pad2 persist backup-20261201-231318 /audio/fsalgo_rdc.bin via tooling/audio/spk-prot-extract.py re25; "
                           "spk-prot.bin + spk-dolby.bin model-wide (= pad1's)", "pack": str(SPK_PACK)}


def add_esp_files(Fat, image, additions, ranges):
    """Create new FAT files; return (layout, ranges incl. every byte the creation changed)."""
    before = image.read_bytes()
    fat = Fat(image)
    fat.scan()
    for path, data in additions.items():
        fat.replace_file(path, data)
    # FSInfo free-space summary in step with the allocation table (as replace_esp_payloads does).
    info_sector, backup_sector = struct.unpack_from("<HH", fat.data, 48)
    free_clusters, next_free = 0, 0xffffffff
    start = fat.fat_off[0]
    for index, (entry,) in enumerate(struct.iter_unpack("<I", fat.data[start + 8:start + 4 * (fat.clusters + 2)]), 2):
        if entry & 0x0fffffff == 0:
            free_clusters += 1
            next_free = min(next_free, index)
    for sector in (info_sector, backup_sector + info_sector):
        offset = sector * fat.sector
        if fat.data[offset:offset + 4] == b"RRaA":
            struct.pack_into("<II", fat.data, offset + 488, free_clusters, next_free)
    fat.flush()
    after = image.read_bytes()
    assert len(after) == len(before)
    changed, at, block = [], 0, 4096
    while at < len(after):
        if after[at:at + block] != before[at:at + block]:
            lo = at + next(i for i in range(block) if after[at + i] != before[at + i])
            hi = at + max(i for i in range(min(block, len(after) - at)) if after[at + i] != before[at + i]) + 1
            changed.append((lo, hi))
        at += block
    merged = sorted([*map(tuple, ranges), *changed])
    extents = []
    for lo, hi in merged:
        if extents and lo <= extents[-1][1]:
            extents[-1][1] = max(hi, extents[-1][1])
        else:
            extents.append([lo, hi])
    return {path: {"bytes": len(data), "sha256": sha(data)} for path, data in additions.items()}, extents


def main():
    os.umask(0o077)
    free = check_disk()
    run, old_pin, installed, prior, receipt, readback = predecessor()
    base = verify_esp(BASE_ESP, BASE_SHA)
    previous = load(installed / "esp.json")
    assert base["kc_source_commit"] == R5_KC_COMMIT
    assert base["kc"]["sha256"] == digest(BASE_ESP / "kernel.macho") == R5_KC
    kc_link = load(KC_PROOF)
    new_kc = KC_FILE.read_bytes()
    assert sha(new_kc) == kc_link["sha256"] == kc_link["second_link_sha256"]
    assert set(kc_link["changed_objects"]) == {"PianoPower/ChargePolicy.o"}   # r5u9d: vs r5u7's KC e52de43e
    assert kc_link["base_kc_sha256"] == "e52de43ec12ea22999e23d2c0bd4f58c98c2a767964d2789c8589681e4e4dfc3"
    assert all(k.startswith(("PianoA830/", "PianoTouch/", "PianoPower/ChargePolicy.o")) for k in kc_link["changed_objects_vs_round5"])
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
    _, groups = c179["parse_trust"](old_cache, "Round 5")
    allow_before = {cd.hex() for group in groups for cd in group}
    base_rows = table(BASE_ESP / "userland-trust-cache.tsv")
    daily_record = load(DAILY / "esp.json") if VARIANT == "fallback" else None
    if VARIANT == "daily":
        rows, added = trust_rows(base_rows, allow_before)
    else:
        rows, added = base_rows, set(daily_record["trust"]["added_cdhashes"])
        for file in user.deployment(PACKAGE).values():
            assert set(gate.signatures(file.source).values()) <= allow_before, file.dest
    # Keep r5u's additive set (a0274dcf, final20-sd2, four Piano Monitor CDHashes) trusted, so pad2's live r5u
    # userland boots trusted under r5u7 until the deployment and either side of an r5u/r5u7 switch stays trusted.
    r5u_added = set(load(R5U_ESP / "esp.json")["trust"]["added_cdhashes"])
    assert len(r5u_added) == 6
    if VARIANT == "daily":
        added = set(added) | r5u_added | EXTRA_TRUST
    else:
        assert r5u_added <= set(added)
    monitor = sorted(set(load(R5U_ESP / "esp.json")["trust"]["monitor_cdhashes"]))
    assert NEW_NAM in added and len(monitor) == 4 and set(monitor) <= added, sorted(added)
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
    reverse_change = None
    if VARIANT == "daily":
        replacements[kc] = new_kc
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
        # Same bytes as r5u's ADT for this pad (r5u carried the identical one-byte flip).
        # r5u9: r5u's ADT was archived without its payloads; r5u7's equals it (asserted when r5u8 was built) and r5u8's
        # sealed ADT must be byte-identical.
        assert new_adt == (R5U7_ESP / "kernel.macho.adt").read_bytes() == \
            (W.parent / "w49-r5u8" / PAD / "esp-w49-ultimate-r5u8-daily/kernel.macho.adt").read_bytes()
        # r5u8: NO reverse-vbus argument (lead 18:53): the ADT is r5u7's for this pad; pad2 drops r5u7b's append.
        mic_adt, mic_tail = new_adt, new_tail
        assert REVERSE_VBUS_ARG not in mic_adt.decode("latin-1")
        if PAD == "pad2":
            r5u7b_adt = (R5U7B_ESP / "kernel.macho.adt").read_bytes()
            assert boot_args.sets(r5u7b_adt)["piano-boot-args-macos"] == mic_tail + " piano-power-reverse-vbus=1"
        # r5u9c C1: piano-backlight-keys=1 appended to the macOS tail (absent from every earlier r5u ADT).
        final_adt, final_tail = new_adt, new_tail
        assert not [w for w in new_tail.split() if w.startswith("piano-backlight-keys")]
        if BACKLIGHT_KEYS == "1":
            final_tail = new_tail + " " + BACKLIGHT_ARG
            final_adt = boot_args.with_set(new_adt, "macos", final_tail)
            assert boot_args.sets(final_adt)["piano-boot-args-macos"] == final_tail
        # r5u9c pad2: the unit's speaker pins in /chosen (pad1's layout: name, length 36 = LE32 size + SHA-256).
        spk_change = None
        if PAD == "pad2":
            final_adt, spk_change = spk_pins(boot_args, final_adt)
        else:
            pad1_pins = {p[0]: p[2] for p in boot_args.chosen(boot_args.load(new_adt))[0] if p[0].startswith("piano-spk-")}
            assert len(pad1_pins) == 3 and pad1_pins["piano-spk-re25-pin"][4:].hex() == PAD1_RE25_SHA
        replacements[adt_key] = final_adt
        menu = common.toml_loads(base_menu := (BASE_ESP / "unixnu.toml").read_text())
        merged = {}
        entry_args = {entry["id"]: entry.get("args", "") for entry in menu["entry"]}
        for entry in menu["entry"]:
            if entry["type"] == "xnu":
                before, status = boot_args.merged(entry.get("args", ""), old_adt)
                after, status_after = boot_args.merged(entry.get("args", ""), final_adt)
                assert status == status_after
                merged[entry["id"]] = (before, after, status)
        for name in ("macos-27.3", "macos-27.3-diag"):
            before, after, status = merged[name]
            assert status == "appended" and after.split().count("piano-audio-mic-quad=0") == 1
            assert [w for w in after.split() if w.startswith("piano-audio-mic-quad")][-1] == "piano-audio-mic-quad=0"
            flipped = before.replace("piano-audio-mic-quad=1", "piano-audio-mic-quad=0")
            assert after == (flipped + " " + BACKLIGHT_ARG if BACKLIGHT_KEYS == "1" else flipped), name
            assert [w for w in after.split() if w.startswith("piano-backlight-keys")] == \
                ([BACKLIGHT_ARG] if BACKLIGHT_KEYS == "1" else [])
            assert REVERSE_VBUS_ARG not in after and len(after.encode()) <= boot_args.MERGED_MAX
            assert len(entry_args[name].encode()) <= boot_args.LINE_MAX - 1
        for name, (before, after, status) in merged.items():
            if name not in ("macos-27.3", "macos-27.3-diag"):
                assert before == after, name
        reverse_change = {"arg": None, "dropped": "piano-power-reverse-vbus=1 (r5u7b pad2) not carried: lead 18:53",
                          "adt_sha256": sha(final_adt), "adt_bytes": len(final_adt),
                          "merged_bytes": {n: {"before": len(merged[n][0].encode()), "after": len(merged[n][1].encode())}
                                           for n in ("macos-27.3", "macos-27.3-diag")},
                          "merged_budget": boot_args.MERGED_MAX}
        backlight_change = {"arg": BACKLIGHT_ARG if BACKLIGHT_KEYS == "1" else None, "tail_bytes": len(final_tail),
                            "lead_must_confirm": "owner checks whether the cover brightness keys do nothing on r5u7b/r5u9 "
                                                 "(keys=0 + native=1); install the no-keys variant if macOS already steps"}
        mic_change = {"adt_tail_before": "piano-audio-mic-quad=1", "adt_tail_after": "piano-audio-mic-quad=0",
                      "merged_sha256": {name: {"before": sha(b.encode()), "after": sha(a.encode()), "status": st}
                                        for name, (b, a, st) in merged.items()}}
    layout, ranges, unchanged = replace_esp_payloads(fat_type, BASE_ESP / "esp.img", image, base["files"], replacements)
    additions = {}
    if PAD == "pad2":
        # r5u9c: the unit's speaker calibration files (new FAT entries; every other byte compared below).
        additions = {path: (SPK_PACK / name).read_bytes() for path, name, _, _ in SPK_FILES}
        assert {k: sha(v) for k, v in additions.items()} == {path: digest for path, _, _, digest in SPK_FILES}
        assert not set(additions) & set(base["files"])
        layout["additions"], ranges = add_esp_files(fat_type, image, additions, ranges)
        unchanged = image.stat().st_size - sum(hi - lo for lo, hi in ranges)
    image_sha = digest(image)
    fat = common.fat32_read(image, expected_sha=image_sha)
    assert not fat["problems"] and all(fat[key] == v for key, v in base["fat32"].items())
    payloads = fat["files"]
    file_hashes = {path: sha(data) for path, data in payloads.items()}
    assert file_hashes == {**base["files"], **{k: sha(v) for k, v in {**replacements, **additions}.items()}}
    assert diff(base["files"], file_hashes).keys() == set(replacements) | set(additions)
    changed_vs_installed = diff(previous["files"], file_hashes).keys()
    assert changed_vs_installed and changed_vs_installed <= {kc, tc, c179["ADT"], c179["CONFIG"], *additions}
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
                  method=("Round 5 daily FAT32 image with the r5u7 KC (PianoA830 tsens fix + PianoTouch busy pace), r5u's ADT "
                          "(mic-quad=0; no reverse-vbus arg; r5u9c: + piano-backlight-keys=1 unless the no-keys variant; pad2: + speaker pins and "
                          "calibration files) and the r5u9b userland trust cache (r5u9's CDHash set + the B4 PianoMonitor CDHash); r5u9c: "
                          "+ the en0 Wi-Fi service job-file fix (no Mach-O change)" if VARIANT == "daily" else
                          "Round 5 daily FAT32 image (KC, ADT and boot configuration unchanged) with the r5u7 trust set"))
    record["kc"] = {**base["kc"], "path": str(D / "kernel.macho")}
    if VARIANT == "daily":
        record["kc_source_commit"] = KC_COMMIT
        record["kc"].update(sha256=KC_SHA, bytes=len(new_kc), base_sha256=R5_KC, base_source_commit=R5_KC_COMMIT,
                            predecessor_kc_sha256=kc_link["base_kc_sha256"], branch="fix/charge-pd-fcc cb4bd433c on e95034ab", source_commit=KC_COMMIT,
                            a830_commit=kc_link["a830_commit"], changed_objects=kc_link["changed_objects_vs_round5"],
                            changed_objects_vs_predecessor=kc_link["changed_objects"], link_proof=str(KC_PROOF),
                            build_log=str(W / "logs/kc-r5u7/kernel.log"),
                            link_replay=str(W / "scripts/link-r5u7.py"))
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
        "monitor_source_commit": base["c179_userland"].get("monitor_source_commit"),
        "trust_rows": str(D / "userland-trust-cache.tsv"),
        "changed_paths": load(PROOF / "userland.json").get("changed_stage_rows", []),
    }
    record["preflight"] = {**base["preflight"], "host_driver": str(Path(__file__).with_name("dry-driver")),
                           "script": str(INS / "pad-install.sh"), "rollback_reference": old["record"],
                           "rollback_references": [old["record"]]}
    if VARIANT == "fallback":
        daily_ref = reference(DAILY, daily_record["sha256"])
        assert diff(daily_record["files"], file_hashes).keys() == {kc, tc, c179["ADT"]}  # round-5 KC and ADT (mic-quad=1)
        assert record["trust"]["additive_cdhashes"] == daily_record["trust"]["additive_cdhashes"]
        daily_cache = (DAILY / "kernel.macho.trustcache").read_bytes()
        start = struct.unpack_from("<I", cache, 4)[0]
        assert len(daily_cache) == len(cache) and daily_cache[start + 4:start + 20] != cache[start + 4:start + 20]
        assert (daily_cache[:start + 4], daily_cache[start + 20:]) == (cache[:start + 4], cache[start + 20:])
        record["expected_current_records"].append(daily_ref)
        record["rollback_by_predecessor"][DAILY.name] = daily_ref
        record["preflight"]["rollback_references"].append(daily_ref["record"])
    if mic_change:
        record["adt"] = {**base["adt"], "sha256": file_hashes[c179["ADT"]], "bytes": len(payloads[c179["ADT"]])}
        for name, row in mic_change["merged_sha256"].items():
            entry = record["boot_args"]["menu_entries"][name]
            assert entry["merged_sha256"] == row["before"], name
            entry["merged_sha256"] = row["after"]
            if name in reverse_change["merged_bytes"]:
                entry["merged_bytes"] = reverse_change["merged_bytes"][name]["after"]
                assert entry["merged_bytes"] <= entry["merged_budget"]
        record["mic_quad_change"] = mic_change
        record["reverse_vbus_change"] = reverse_change
        record["backlight_keys_change"] = backlight_change
        if spk_change:
            record["speaker_calibration"] = spk_change
    record["en0_service_fix"] = {
        "dest": EN0_PLIST_DEST, "sha256_before": EN0_PLIST_OLD_SHA, "sha256": EN0_PLIST_SHA, "binary_sha256": EN0_BIN_SHA,
        "root_cause": "pad1 /private/var/piano owned by uid 99 (_unknown; 13 Nov desktop seed; shown as 501 to non-root); privateDirectory() requires every "
                      "backup ancestor owned by euid 0 without go-w -> 'missing or unsafe backup directory', exit 1",
        "change": "job file: /bin/sh -c normalises /private/var/piano (non-recursive, not a symlink) to root:wheel go-w, then "
                  "execs the unchanged daemon"}
    save(D / "esp.json", record)
    save(D / "expect-files.json", {"files": file_hashes})
    (D / "esp.img.sha256").write_text(f"{image_sha}  esp.img\n")
    save(D / "diff-proof.json", {
        "pad": PAD, "image_sha256": image_sha, "record_sha256": digest(D / "esp.json"),
        "kc_sha256": KC_SHA, "round5_kc_sha256": R5_KC, "config_sha256": sha(payloads[c179["CONFIG"]]), "composition_base": composition,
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
