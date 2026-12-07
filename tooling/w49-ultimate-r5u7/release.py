"""Paths and receipt verification for the offline w49-r5u7 release.

r5u7 = r5u6 + ONE kernel-collection change: the PianoTouch busy pace (branch fix-touch-busy-pace, e95034ab on
6f6d5635). The KC is r5u6's link recipe (round 5 objects + the PianoA830 tsens fix) with PianoTouch.o rebuilt;
ADT, boot configuration, trust cache and userland are r5u6's. The predecessor is the installed r5u6 daily.
Only the daily variant is built: r5u6's fallbacks are kept.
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
R6B = W.parent / "w49-r6b"
R5U = W.parent / "w49-r6c-local"
VARIANT = os.getenv("R5U7_VARIANT", "daily")
assert VARIANT == "daily", "r5u7 builds the daily only; the fallbacks stay r5u6's"
INS = W / "installer"
SOURCE = W / "source"
RUNS = W.parent.parent / "pad-install-runs"
PAD = os.environ["SYSOPT_PAD"]
assert PAD in ("pad2", "pad1")
ONE = PAD == "pad1"
BINDINGS = W / PAD / ("bindings-r5u7" if VARIANT == "daily" else "bindings-r5u7-fallback")
DAILY_BINDINGS = W / PAD / "bindings-r5u7"
BASE_BINDINGS = R5U / PAD / "bindings-r5u"   # r5u daily bindings: r5u + round-5 + r6c3 release records and stage transitions
# Composition base: the Round 5 daily ESP.
BASE_ESP = R5 / PAD / "esp-w49-ultimate-r5-daily"
# Round 5's userland: the r6b fallback package carries the Round 5 stage, root and deployment byte for byte
# (only its rollback-stage differs); r5u's fallback used it too.
BASE_PACKAGE = W / PAD / "round5-userland-base"   # verbatim copy of the r6b-fallback package (via r5u2's fallback; r6b was archived)
R5_PACKAGE = R5 / PAD / "userland-w49-ultimate-r5"
BASE_SHA = {
    "pad1": "0a47f6e3d9c074a46314c6ffdf8a9b24ef63cac91161af20bed2f973c3467097",
    "pad2": "c5faa05482593c7075ed03ef542ca459b4c80e638218e961967daa8791e4207e",
}[PAD]
# The ESP each pad runs now, with the run that wrote and read it back.
CANDIDATES = {
    "pad2": [(W.parent / "w49-r5u6/pad2/esp-w49-ultimate-r5u6-daily", W.parent / "w49-r5u6/pad2/userland-w49-ultimate-r5u6",
              "dd4e8657ede6254d2c8e2cb0412ae0ad47077aafe883f4f689cd9b9868216f94", "20261206-163011-pad2-84i6zi24")],
    "pad1": [(W.parent / "w49-r5u6/pad1/esp-w49-ultimate-r5u6-daily", W.parent / "w49-r5u6/pad1/userland-w49-ultimate-r5u6",
              "19b33cdca8b6d8a9984a51af01e65d77cae506f2d949eab7fc8d87dd647dcb91", "20261206-161114-pad1-ya1v2ohe")],
}[PAD]


def _installed():
    sys.path.insert(0, str(INS))
    from pad_resume import last_esp_receipt
    observed = last_esp_receipt(RUNS, PAD, r"[0-9a-f]{64}")
    assert observed, "No verified ESP receipt: an install or rollback is in progress"
    return next(row for row in CANDIDATES if row[2] == observed[0])


INSTALLED = _installed()
D = W / PAD / f"esp-w49-ultimate-r5u7-{VARIANT}"
DAILY = D.with_name("esp-w49-ultimate-r5u7-daily")
DAILY_PACKAGE = W / PAD / "userland-w49-ultimate-r5u7"
PACKAGE = W / PAD / ("userland-w49-ultimate-r5u7" + ("-fallback" if VARIANT == "fallback" else ""))
BK, LOG, PROOF = (W / name / PAD / VARIANT for name in ("build", "logs", "proofs"))
R5_KC = "941840197ca331e02b47448ce847928d8b5e7fab540da13d2742f6f4b53222d3"   # round 5 daily KC, both pads
R5_KC_COMMIT = "bad10806a7f392fe45f50e189daf3cbc2126d17c"
KC_PROOF = W / "proofs/kc-r5u7/kc-link.json"
KC_FILE = W / "build/kc-r5u7/kernel.bin"
_kc = json.loads(KC_PROOF.read_text())
KC_SHA = _kc["sha256"] if VARIANT == "daily" else R5_KC
KC_COMMIT = _kc["touch_commit"] if VARIANT == "daily" else R5_KC_COMMIT
OLD_NAM = "cc2791d80c5ec1ccb408b3fde8d0fb2deaea8d11"   # final18-sd2, round 5's NAM
# A NAM kit directory holds trust-cache.tsv (the rows repack.py checks) and root/<tablet path> (the binaries). The ssbo-range
# kit is staged from the v0.2.0-dp2 release assets by tooling/metal/fetch-dp2-gpu-assets.sh (checked against the GPU_ASSETS
# rows of tooling/w49-ultimate-r5u9d/release.py); a relative R5U_NAM_KIT is taken from the repository root. The predecessor
# kit (nam-r6c-f1) has no public staging: R5U_NAM_KIT_PREVIOUS must name its directory.
REPO = Path(__file__).resolve().parents[2]
NAM_KITS = {
    "a0274dcf1730886048942c9fa9a2fd8efdbcb414": ("nam-r6c-f1", Path(os.environ.get("R5U_NAM_KIT_PREVIOUS", "out/nam-r6c-f1/kit"))),
    "bac0381fcd47d3657cc78990afb715f531e99aac": ("nam-ssbo-range", Path(os.environ.get("R5U_NAM_KIT", "out/nam-ssbo-range/kit"))),
}
NAMS = {cdhash: (name, REPO / path) for cdhash, (name, path) in NAM_KITS.items()}
NEW_NAM = os.environ.get("R5U7_NAM", "bac0381fcd47d3657cc78990afb715f531e99aac")
NAM_COMMIT, NAM_KIT = NAMS[NEW_NAM]
# r5u's additive trust set beyond round 5 (a0274dcf, final20-sd2 9193c6ed, four Piano Monitor CDHashes) stays trusted,
# so pad2's r5u live userland and every r5u/r5u7 switch remain trusted; r5u7's NAM is added on top.
R5U_ESP = R5U / PAD / "esp-w49-ultimate-r5u-daily"
# piano-osk-watch (fix-osk-cannot-close). Default = the final build 917ee889 (eb8aef7c); R5U7_OSK=3f587a09 selects 040bdb07.
# Round 5's dec10606 and the other build stay trusted (additive) so the live copy and the alternative build both run.
OSK_DEST = "/usr/local/libexec/piano-osk-watch"
OSK_OLD_CDHASH = "dec10606e02e6b68496ea3bbb0104d9d3495023b"
OSKS = {
    "eb8aef7c": (W / "osk/piano-osk-watch-917ee889", "b8ffcd7865e58b44c51c77a608e09ca844c71516cf85028cccb8ad04079f3b0a",
                 "eb8aef7cd99a9b189aedea1ce337ae1f12e37b5e", "917ee889"),
    "3f587a09": (W / "osk/piano-osk-watch", "cc6e35e655ccba4479a85bf6a2f47266b5798cfc5cdc97ec8bc5846e337bf8aa",
                 "3f587a091025e5892e17469282ba9094e71faa19", "040bdb07"),
}
OSK_FILE, OSK_SHA, OSK_CDHASH, OSK_COMMIT = OSKS[os.environ.get("R5U7_OSK", "eb8aef7c")]
EXTRA_TRUST = {row[2] for row in OSKS.values()} - {OSK_CDHASH}
# Turnip row-50 ICD, reproducible build (its unpatched build re-signs to the shipped t22 b54a3215; the patch adds 12 bytes
# of code); requalified on pad1. t22 b54a3215 stays trusted (additive). The earlier local rebuild 761031f4 is NOT shipped.
TURNIP_DEST = "/private/var/ngpu/app-library/Frameworks/NativeAdrenoMetal.bundle/Contents/MacOS/libvulkan_freedreno.dylib"
TURNIP_FILE = W / "turnip/repro/libvulkan_freedreno.dylib"
if not TURNIP_FILE.is_file():   # a clean checkout: the release asset the fetch script staged in the ssbo-range kit
    TURNIP_FILE = NAMS["bac0381fcd47d3657cc78990afb715f531e99aac"][1] / "root" / TURNIP_DEST[1:]
TURNIP_SHA = "8a49a71d514ef88d8c118b482e5ac092a39489e592858fee63cb31e614ceccd8"
TURNIP_CDHASH = "de15736cefb76879f858627b2bcaefe77336ba85"
TURNIP_OLD_CDHASH = "b54a32150b3653d5e2eeed590c955873effd9811"
# The three v0.2.0-dp2 release assets (SHA-256, CDHash) live in tooling/w49-ultimate-r5u9d/release.py (GPU_ASSETS); the
# NAM and the GL compiler of this release are the same binaries.
# r5u7: piano-osk-setup's set_key passed 1/0 to `defaults write -bool`, which defaults rejects (usage, exit 255); under set -e
# the --watch-session agent died before exec'ing the watcher. The fix maps 1/0 to true/false for the write only.
OSK_SETUP_DEST = "/usr/local/libexec/piano-osk-setup"
OSK_SETUP_OLD_SHA = "359c2c1cd109c8fcea0532e1d70343f2069455ff3cbadddbe37dc671ccd48c7a"
SET_KEY_OLD = '''    run "$DEFAULTS_BIN" write "$domain" "$key" -bool "$value"
'''
SET_KEY_NEW = '''    # defaults accepts -bool true/false/yes/no only; read_key returns 1/0, so map for the write.
    case "$value" in 1) bool=true ;; 0) bool=false ;; *) bool=$value ;; esac
    run "$DEFAULTS_BIN" write "$domain" "$key" -bool "$bool"
'''
NAM_DEST = "/private/var/ngpu/app-library/Frameworks/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal"
STAGE_INSTALLER = "/private/var/piano/userland/install.sh"
OLD_STAGE_INSTALLER = "4c3c1dbab8aa80b124c8fb947ce9f2fe9a6e0875a951fe6089dc84cc2ef29553"   # round 5 stage installer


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
        deployed = load(run / "deployed.json")   # the stage folder of the boot that deployed (boot-01-retry-1/userland on a retry)
        assert deployed["sha"] == pin and set(deployed) == {"sha", "stage"}
        stage = run / deployed["stage"]
        assert stage.is_relative_to(run) and stage.name == "userland"
        assert "Userland deployment verified" in text
        for name in ("manifest.tsv", "SHA256SUMS"):
            assert read(stage / name) == read(esp / f"target-installed-{name}")
    else:
        # pad2 r5u: no deployment ran (r6c3 had deployed the same stage); boot 1 verified the live
        # userland and the GUI; the stop was the Aqua registration check.
        stage = package / "stage"
        assert not (run / "deployed.json").exists()
        assert re.search(r"Userland verified at \d+ live paths against the ESP manifest and trust cache", text)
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
