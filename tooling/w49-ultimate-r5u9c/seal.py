"""Seal a release after its host checks and publish its readiness receipt."""
import os
from pathlib import Path
import stat
import subprocess

from release import (
    BASE_ESP, BINDINGS, D, INS, KC_FILE, KC_SHA, NEW_NAM, NAM_COMMIT, PACKAGE, PAD, PROOF, R5_KC, VARIANT, W,
    check_disk, digest, git, load, save,
)


def verify_installer():
    # The installer is the r6b installer plus the two r6c fixes, committed in its own repository.
    assert git(INS, "status", "--porcelain", "--untracked-files=no") == "", "Uncommitted installer changes"
    commit = git(INS, "rev-parse", "HEAD")
    exported = git(INS, "ls-files", "-z")
    paths = [Path(name) for name in exported.split("\0") if name]
    assert len(paths) >= 20 and Path("pad_install.py") in paths
    blobs = git(INS, "ls-files", "-s").splitlines()
    for line in blobs:
        meta, name = line.split("\t", 1)
        assert git(INS, "hash-object", name) == meta.split()[1], name
    return len(paths), commit


def verify_replay(path, expected, prior):
    replay = load(path)
    assert replay["candidate"] == expected and replay["predecessor"] == prior and replay["devices_accessed"] == 0
    assert replay["installer_hash"] == digest(INS / "pad_install.py")
    keys = ("forward", "repaired_userland", "first_boot_failure_rollback", "post_deploy_failure_rollback")
    assert all(replay[key]["files_byte_identical"] for key in keys)
    assert replay["forward"]["esp_readback"] == expected
    assert all(replay[key]["esp_readback"] == prior for key in keys[2:])
    return replay, len(keys)


def main():
    # r6c2 order (lead, 11:3x): pad1 daily first while pad2's predecessor run settles.
    if VARIANT == "fallback":
        assert (PROOF.parent / "daily/ready.json").is_file()
    image = D / "esp.img"
    proof = load(D / "diff-proof.json")
    record = load(D / "esp.json")
    image_sha = record["sha256"]
    assert digest(image) == image_sha == proof["image_sha256"]
    assert digest(D / "esp.json") == proof["record_sha256"]
    assert digest(D / "kernel.macho") == record["kc"]["sha256"] == KC_SHA
    if VARIANT == "daily":
        assert KC_SHA == digest(KC_FILE) != digest(BASE_ESP / "kernel.macho") == R5_KC
    else:
        assert KC_SHA == digest(BASE_ESP / "kernel.macho") == R5_KC
    assert digest(D / "unixnu.toml") == digest(BASE_ESP / "unixnu.toml") == proof["config_sha256"]
    if VARIANT == "daily":
        assert digest(D / "kernel.macho.adt") == record["adt"]["sha256"] != digest(BASE_ESP / "kernel.macho.adt")
        assert record["mic_quad_change"]["adt_tail_after"] == "piano-audio-mic-quad=0"
        assert record["reverse_vbus_change"]["arg"] is None and "piano-power-reverse-vbus" not in (D / "kernel.macho.adt").read_bytes().decode("latin-1")
    else:
        assert digest(D / "kernel.macho.adt") == digest(BASE_ESP / "kernel.macho.adt")
    assert digest(PACKAGE / "deployment.tsv") == record["c179_userland"]["deployment_sha256"]
    assert digest(PACKAGE / "SHA256SUMS") == record["c179_userland"]["sums_sha256"]
    assert all(digest(PACKAGE / rel) == checksum
               for checksum, rel in (line.split("  ", 1) for line in (PACKAGE / "SHA256SUMS").read_text().splitlines()))
    assert not list(D.glob("backup-before-*"))
    prior = proof["installed"]
    replay, cases = verify_replay(D / "host-preflight.json", image_sha, prior["sha256"])
    assert replay["installed_receipt"] == prior["data_receipt"]
    if VARIANT == "fallback":
        daily_sha = load(D.with_name("esp-w49-ultimate-r5u9c-daily") / "esp.json")["sha256"]
        _, count_out = verify_replay(PROOF / "from_daily.json", image_sha, daily_sha)
        _, count_back = verify_replay(PROOF / "return_daily.json", daily_sha, image_sha)
        cases += count_out + count_back
    count, installer_commit = verify_installer()
    assert not (PROOF / "ready.json").exists()
    image.chmod(0o444)
    os.chflags(image, image.stat().st_flags | stat.UF_IMMUTABLE)
    assert image.stat().st_flags & stat.UF_IMMUTABLE
    save(PROOF / "ready.json", {
        "esp": str(D), "sha256": image_sha, "userland": str(PACKAGE), "kc_sha256": KC_SHA,
        "config_sha256": proof["config_sha256"], "esp_record_sha256": proof["record_sha256"],
        "userland_sums_sha256": record["c179_userland"]["sums_sha256"],
        "predecessor": prior, "installer_commit": installer_commit, "installer_files_verified": count,
        "bindings_sha256": {path.name: digest(path) for path in sorted(BINDINGS.iterdir()) if path.is_file()},
        "replay_cases_passed": cases, "nam_cdhash": record["nam_release"]["cdhash"], "disk_free_bytes": check_disk(), "immutable_esp": True,
    })
    print(f"{PAD.upper()} {VARIANT.upper()} READY {D} {PACKAGE} ({cases} local installer replays)")


if __name__ == "__main__":
    main()
