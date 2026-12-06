"""Paths and receipt verification for the offline Round 5u release.

Round 6c keeps the Round 6b fallback ESP's kernel collection, ADT and boot
configuration byte for byte and changes only the userland trust-cache module
and the Data stage: fix-bg-one-tool e877b398 plus its two P1 fixes (3f010f49).
NAM = nam-r6c-f1 (a0274dcf); r6c3 = r6c2 with only the NAM changed.
"""
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

W = Path(__file__).resolve().parents[3]
SCRIPTS = Path(__file__).resolve().parent
R5 = W.parent / "w49-round5"
R6 = W.parent / "w49-round6"
R6B = W.parent / "w49-r6b"
BG_JOB = W / "bg-src"
VARIANT = os.getenv("R5U_VARIANT", "daily")
assert VARIANT in ("daily", "fallback")
INS = W / "installer"
SOURCE = W / "source"
RUNS = W.parent.parent / "pad-install-runs"
PAD = os.environ["SYSOPT_PAD"]
assert PAD in ("pad2", "pad1")
ONE = PAD == "pad1"
BINDINGS = W / PAD / ("bindings-r5u" if VARIANT == "daily" else "bindings-r5u-fallback")
DAILY_BINDINGS = W / PAD / "bindings-r5u"
# Composition base: the r6b fallback ESP (KC, ADT and boot configuration kept byte for byte).
BASE_ESP = R5 / PAD / "esp-w49-ultimate-r5-daily"
BASE_PACKAGE = R6B / PAD / "userland-w49-ultimate-r6b-fallback"
BASE_SHA = {
    "pad1": "0a47f6e3d9c074a46314c6ffdf8a9b24ef63cac91161af20bed2f973c3467097",
    "pad2": "c5faa05482593c7075ed03ef542ca459b4c80e638218e961967daa8791e4207e",
}[PAD]
# The ESP each pad may run now, with the run that wrote and read it back. pad2's
# r6b daily retest (run 112508) decides between its first two rows; the newest
# verified receipt selects the row.
CANDIDATES = {
    "pad2": [(W / "pad2/esp-w49-ultimate-r6c3-daily", W / "pad2/userland-w49-ultimate-r6c3",
              "04a1e55d31b81fc9d0bdf99dab54109d2ff9eb2b5d10ca1aa65078bf920b0aba", "20261206-114809-pad2-k16gbbip")],
    "pad1": [(R5 / "pad1/esp-w49-ultimate-r5-daily", R5 / "pad1/userland-w49-ultimate-r5",
              "0a47f6e3d9c074a46314c6ffdf8a9b24ef63cac91161af20bed2f973c3467097", "20261206-064955-pad1-ie3ujtr8")],
}[PAD]


def _installed():
    sys.path.insert(0, str(INS))
    from pad_resume import last_esp_receipt
    observed = last_esp_receipt(RUNS, PAD, r"[0-9a-f]{64}")
    assert observed, "No verified ESP receipt: an install or rollback is in progress"
    # A rollback receipt names the restored ESP; its data receipt is the run that installed it.
    row = next(row for row in CANDIDATES if row[2] == observed[0])
    return row


INSTALLED = _installed()
D = W / PAD / f"esp-w49-ultimate-r5u-{VARIANT}"
DAILY = D.with_name("esp-w49-ultimate-r5u-daily")
DAILY_PACKAGE = W / PAD / "userland-w49-ultimate-r5u"
PACKAGE = W / PAD / ("userland-w49-ultimate-r5u" + ("-fallback" if VARIANT == "fallback" else ""))
R5U = W / "r5u"
BK, LOG, PROOF = (R5U / name / PAD / VARIANT for name in ("build", "logs", "proofs"))
KC_SHA = "941840197ca331e02b47448ce847928d8b5e7fab540da13d2742f6f4b53222d3"  # round 5 daily KC, both pads
KC_COMMIT = "bad10806a7f392fe45f50e189daf3cbc2126d17c"  # round 5 KC source
NAM_COMMIT = "nam-r6c-f1"
NEW_NAM = "a0274dcf1730886048942c9fa9a2fd8efdbcb414"   # nam-r6c-f1 (compat lane fix of shadercache-names)
NAM_KIT = Path("<local path>") / PAD / "userland-r6c-f1"
BG_COMMIT = "3f010f4976b2e1b11abe74f859ed6a09ff3b1c35"  # e877b398 + the two P1 fixes
BG_BRANCH = "sol/fix-bg-one-tool-r6c2"
OLD_NAM = "cc2791d80c5ec1ccb408b3fde8d0fb2deaea8d11"   # final18-sd2, the r6b fallback's NAM
R6B_NAM = "9193c6edc0cebf78fa913e8010cf4a8b44026235"   # final20-sd2, the r6b daily's NAM
NAM_DEST = "/private/var/ngpu/app-library/Frameworks/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal"
BG_PACKAGE = BG_JOB / "out/qualification" / f"piano-monitor-{PAD}.tar.gz"
STAGE_INSTALLER = "/private/var/piano/userland/install.sh"
OLD_STAGE_INSTALLER = "4c3c1dbab8aa80b124c8fb947ce9f2fe9a6e0875a951fe6089dc84cc2ef29553"
NEW_STAGE_INSTALLER = "3b74dafe3a1778b0ceace572b7832c825c11cee1ec7682464db757ccb9872853"  # install.sh with the 30 s lock wait


def read(path):
    return Path(path).read_bytes()


def load(path):
    return json.loads(read(path))


def save(path, value):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(value, sort_keys=True, indent=2) + "\n")


def sha(data):
    return hashlib.sha256(data).hexdigest()


def digest(path):
    with Path(path).open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def check_disk():
    free = shutil.disk_usage(W).free
    assert free >= 100_000_000_000, f"Available disk space: {free:,} bytes"
    return free


def esp_readback():
    sys.path.insert(0, str(INS))
    from pad_resume import last_esp_receipt

    observed = last_esp_receipt(RUNS, PAD, r"[0-9a-f]{64}")
    assert observed, observed
    if observed[1].name == "esp-install.log":
        rollback = observed[1].parent / "rollback.json"
        assert not rollback.is_file() or load(rollback)["sha"] == observed[0], "Rollback read-back is pending"
        return observed
    # A verified rollback restored the r6b fallback: keep its original write receipt.
    assert observed[1].name in ("run.log", "esp-rollback.log") and observed[0] == INSTALLED[2], observed
    write = RUNS / INSTALLED[3] / "esp-install.log"
    return observed[0], write


def predecessor():
    """Verify the installed ESP's receipt. Return (run, sha, esp dir, package, installed stage, readback)."""
    esp, package, pin, expected_run = INSTALLED
    got, readback = esp_readback()
    run = readback.parent
    assert got == pin and run.name == expected_run, (got, run)
    log = readback.read_text()
    assert re.search(rf"^\d\d:\d\d:\d\d   ok    READ-BACK: tablet ESP = new {pin[:16]} \(got {pin[:16]}\)$", log, re.M)
    assert re.search(rf"^\d\d:\d\d:\d\d ESP_WRITE_OK new={pin} backup=", log, re.M)
    intent = load(run / "install-intent.json")
    assert (intent["pad"], intent["sha"], Path(intent["image"])) == (PAD, pin, esp / "esp.img")
    assert Path(intent["userland"]) == package
    verify_esp(esp, pin)
    assert digest(package / "deployment.tsv") == intent["deployment_sha256"]
    text = (run / "run.log").read_text()
    assert "ESP write and backup verified" in text
    if (run / "deployed.json").exists():
        stage = run / "userland"
        assert load(run / "deployed.json") == {"sha": pin, "stage": "userland"}
        assert "Userland deployment verified" in text
        for name in ("manifest.tsv", "SHA256SUMS"):
            assert read(stage / name) == read(esp / f"target-installed-{name}")
    else:
        # The r6b fallback carried the Round 5 stage unchanged, so no deployment ran.
        # Boot 1 verified the live userland; the stop was the old Aqua registration check.
        stage = package / "stage"
        assert not (run / "deployed.json").exists()
        assert "Userland verified at 81 live paths against the ESP manifest and trust cache" in text
        assert text.rstrip().splitlines()[-1].endswith("STOP: Boot 1: FAIL userland-mismatch")
        # The pre-write manifest read over SSH is the stage this ESP expects.
        assert read(run / "installed-manifest.tsv") == read(stage / "manifest.tsv") == read(esp / "target-installed-manifest.tsv")
        assert read(stage / "SHA256SUMS") == read(esp / "target-installed-SHA256SUMS")
    return run, pin, esp, package, stage, readback


def verify_esp(base, pin):
    record = load(base / "esp.json")
    assert record["pad"] == PAD and record["image"] == "esp.img" and record["sha256"] == pin
    assert (base / "esp.img.sha256").read_text().split() == [pin, "esp.img"]
    assert (base / "esp.img").stat().st_size == record["bytes"]
    assert digest(base / "esp.img") == pin
    return record


def inventory(tree):
    return {str(path.relative_to(tree)): (path.lstat().st_mode,
             os.readlink(path) if path.is_symlink() else digest(path) if path.is_file() else None)
            for path in tree.rglob("*")}


def diff(before, after):
    return {key: {"before": before.get(key), "after": after.get(key)}
            for key in sorted(before.keys() | after.keys()) if before.get(key) != after.get(key)}


def git(tree, *args):
    return subprocess.check_output(["git", "-C", tree, *args], text=True).strip()
