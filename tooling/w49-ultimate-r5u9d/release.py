"""Paths and receipt verification for the offline w49-r5u9d release (pad1 and pad2).
r5u9d = the sealed r5u9c (composed exactly as below; never installed on its own) + (1) piano-osk-watch f6ee055f (branch
fix-osk-r5u9c: live panel state at start / unlock, fail open, 64x64 dot inside the visible frame, one-tap reopen; CDHash
95c4c11a, added to the trust cache), (2) the installer's panel pre-gate accepts either orientation (18dd3c375; installer
copy only), (3) KC 70a21379 = r5u7's link recipe with PianoPower/ChargePolicy.o rebuilt from e95034ab + the charging fix
cb4bd433c (w49-r5u9d-kc: control link = e52de43e byte for byte; only ChargePolicy.o differs).

r5u9c = the sealed NO-backlight-keys r5u9b variant (w49-r5u9b-nokeys: pad1 844d4196, pad2 ffd9b624) + ONE fix: the en0
Wi-Fi service LaunchDaemon (B3) exited 1 at every boot on pad1 ("missing or unsafe backup directory") because pad1's
/private/var/piano is owned by uid 99 (_unknown, the 13 Nov desktop seed's staged owner; non-root callers see it as their
own uid 501), and the daemon refuses any backup ancestor not owned by root. The job file now normalises that one directory (non-recursive, never through a symlink) to
root:wheel without group/other write, then execs the unchanged binary (its checks unchanged, so it still refuses on doubt).
No Mach-O change: trust CDHash set = r5u9b's. Everything else is r5u9b-nokeys (R5U9B_BACKLIGHT_KEYS defaults to 0).

r5u9b = r5u9 (composed exactly as below; KC e52de43e byte-identical, no relink) + owner-approved items (lead 20:4x):
B4 PianoMonitor signed battery/pack power (35df14c0's power label on dcce8fda's app, its piano-monitor.plist and
LoginStartup omitted; launch-at-login unchanged) -> new PianoMonitor CDHash added to the additive trust module;
C1 piano-backlight-keys=1 appended to the ADT macOS tail (R5U9B_BACKLIGHT_KEYS=0 builds the no-keys variant);
pad2 only: the unit's speaker calibration (spk-prot.bin, spk-re25.bin from pad2's own persist, spk-dolby.bin) on the
ESP under EFI/UniXNU/firmware/PianoAudio/ + their /chosen piano-spk-*-pin ADT properties (pad1's existing layout).
Predecessors: pad1 r5u9 (ac3c6860, run 203020), pad2 r5u7b (9967511e, run 182733).

r5u9 = the sealed r5u8 set of each pad (KC e52de43e and ADT byte-identical) + MERGE-BATCH-1 userland items B1-B3
(private evidence notes): B1 pad1 gains pad2's piano-spotlight-scope LaunchDaemon row;
B2 both pads stage units piano-spotlight-index + piano-desktop-ux (configs/userland.toml:261-315 at 3015ccd2, plists as
stage.py writes them); B3 both pads gain the piano-en0-wifi-service LaunchDaemon row (toml:868-871). No new Mach-O: the
trust CDHash set is r5u8's; only the additive module identity changes (w49-ultimate-r5u9-daily) so the ESP, and so the
release receipt, stays distinct from r5u8's. B4 (PianoMonitor signed power label) is NOT included.
Predecessors: pad1 r5u8 (21bd34eb, run 190001, deployed), pad2 r5u7b (9967511e, run 182733).

r5u8 = the r5u7 daily of each pad (KC e52de43e, r5u7's ADT: NO piano-power-reverse-vbus, lead 18:53: the xHCI attach
still fails, the arg only powers the hub, drains the battery and blocks sleep; so pad2 drops r5u7b's arg again)
+ the OSK login-window fix in userland (branch
fix-osk-loginwindow 0cd05d65e + 3a622114e on c8ff2993b): piano-osk-watch rebuilt (CDHash 14ac107e, added to the trust
cache), piano-osk-setup and piano-osk-first-boot from 3a622114e; pad1 also gains pad2's
/Library/LaunchDaemons/com.unixnu.piano-osk-first-boot.plist (missing from pad1's Round 5 stage). KC = r5u7's e52de43e.

r5u7b = the r5u7 pad2 daily + ONE boot-arg addition in the ADT macOS tail: piano-power-reverse-vbus=1 (USB host source
loan for a keyboard: PianoUsbHost refuses a source host without it). KC, trust cache, userland and boot menu = r5u7's.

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
# r5u9: w49-r6c-local was archived after r5u8 (records only: sol-runs/archive-records-20261206/w49-r6c-local). The two
# things read from it are rebuilt in this job under base/<pad>: bindings-r5u = r5u8's bindings files (identical in
# r5u7/r5u8) + the archived r5u userland-records.json; esp-w49-ultimate-r5u-daily/esp.json = the archived record.
R5U = W / "base"
R5U_ARCHIVE = W.parent.parent / "archive-records-20261206/w49-r6c-local"
VARIANT = os.getenv("R5U7_VARIANT", "daily")
assert VARIANT == "daily", "r5u7 builds the daily only; the fallbacks stay r5u6's"
INS = W / "installer"
SOURCE = W / "source"
RUNS = W.parent.parent / "pad-install-runs"
PAD = os.environ["SYSOPT_PAD"]
assert PAD in ("pad1", "pad2"), PAD
ONE = PAD == "pad1"
BINDINGS = W / PAD / ("bindings-r5u9d" if VARIANT == "daily" else "bindings-r5u9d-fallback")
DAILY_BINDINGS = W / PAD / "bindings-r5u9d"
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
# r5u8: pad2 runs r5u7b (run 182733, ESP written + read back, stopped at the known Aqua userland-mismatch), pad1 runs
# r5u7 (run 180945, same stop class: dark login window).
CANDIDATES = {
    "pad2": [(W.parent / "w49-r5u7b/pad2/esp-w49-ultimate-r5u7b-daily", W.parent / "w49-r5u7b/pad2/userland-w49-ultimate-r5u7b",
              "9967511e6699a5da31380c5262e3f36b1cd1954f81e323f722db77c24e975e8c", "20261206-182733-pad2-iy6scsbz"),
             # r5u9d: pad2 runs r5u9b-nokeys since run 214050 (ESP written + read back, boot 2 GUI verified 22:01)
             (W.parent / "w49-r5u9b-nokeys/pad2/esp-w49-ultimate-r5u9b-daily",
              W.parent / "w49-r5u9b-nokeys/pad2/userland-w49-ultimate-r5u9b",
              "ffd9b624af797b6eb274a87588eb06779a2c1af909596a6f51a3b96d4288698a", "20261206-214050-pad2-yf9fa1v2")],
    # pad1 runs r5u9 (run 203020: ESP written + read back, userland deployed) or, once run 210008 completed,
    # r5u9b-nokeys (844d4196). The last verified ESP receipt picks the row.
    "pad1": [(W.parent / "w49-r5u9/pad1/esp-w49-ultimate-r5u9-daily", W.parent / "w49-r5u9/pad1/userland-w49-ultimate-r5u9",
              "ac3c6860455f5288ddb3d17d470ade72316638480ccfd5088899142517bf4c01", "20261206-203020-pad1-vbugrwbp"),
             (W.parent / "w49-r5u9b-nokeys/pad1/esp-w49-ultimate-r5u9b-daily",
              W.parent / "w49-r5u9b-nokeys/pad1/userland-w49-ultimate-r5u9b",
              "844d419658e2a449805e4455d7c6401fab46351f384a004f3be652a4015d8318", "20261206-210008-pad1-ntuz3oay")],
}[PAD]


def _installed():
    sys.path.insert(0, str(INS))
    from pad_resume import last_esp_receipt
    observed = last_esp_receipt(RUNS, PAD, r"[0-9a-f]{64}")
    assert observed, "No verified ESP receipt: an install or rollback is in progress"
    return next(row for row in CANDIDATES if row[2] == observed[0])


INSTALLED = _installed()
D = W / PAD / f"esp-w49-ultimate-r5u9d-{VARIANT}"
DAILY = D.with_name("esp-w49-ultimate-r5u9d-daily")
DAILY_PACKAGE = W / PAD / "userland-w49-ultimate-r5u9d"
PACKAGE = W / PAD / ("userland-w49-ultimate-r5u9d" + ("-fallback" if VARIANT == "fallback" else ""))
BK, LOG, PROOF = (W / name / PAD / VARIANT for name in ("build", "logs", "proofs"))
R5_KC = "941840197ca331e02b47448ce847928d8b5e7fab540da13d2742f6f4b53222d3"   # round 5 daily KC, both pads
R5_KC_COMMIT = "bad10806a7f392fe45f50e189daf3cbc2126d17c"
KC_PROOF = W / "proofs/kc-charge/kc-link.json"   # r5u9d: e52de43e + ChargePolicy.o (w49-r5u9d-kc)
KC_FILE = W / "build/kc-charge/kernel.bin"
_kc = json.loads(KC_PROOF.read_text())
KC_SHA = _kc["sha256"] if VARIANT == "daily" else R5_KC
KC_COMMIT = _kc["touch_commit"] if VARIANT == "daily" else R5_KC_COMMIT
OLD_NAM = "cc2791d80c5ec1ccb408b3fde8d0fb2deaea8d11"   # final18-sd2, round 5's NAM
# A NAM kit directory holds trust-cache.tsv (the rows repack.py checks) and root/<tablet path> (the binaries). The ssbo-range
# kit is staged from the v0.2.0-dp2 release assets by tooling/metal/fetch-dp2-gpu-assets.sh (checked against GPU_ASSETS
# below); a relative R5U_NAM_KIT is taken from the repository root. The predecessor kit (nam-r6c-f1) has no public staging:
# R5U_NAM_KIT_PREVIOUS must name its directory.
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
    # r5u8: fix-osk-loginwindow 3a622114e (FIXLIST 63, the watcher runs in the LoginWindow session), built with the
    # unit's tooling/native/piano-osk/build.sh (ad hoc, com.unixnu.piano.osk.watch, SkyLight entitlement); the same
    # script at c8ff2993b reproduces the shipped b8ffcd78/eb8aef7c byte for byte (logs/osk-build-c8ff2993b.log).
    "14ac107e": (W / "osk/piano-osk-watch-3a622114", "907b32716bb9623c6c561a1f9534d6a06b3a00177f699d7c0628c3a1fe6cf8f6",
                 "14ac107e68f64fcd62248bb7ff5fad1f98e7a884", "3a622114e"),
    # r5u9d: fix-osk-r5u9c f6ee055f9 (on 3a622114e), the same build.sh (ad hoc, entitled).
    "95c4c11a": (W / "osk/piano-osk-watch-f6ee055f", "c5e440a2aa4aa2fd25824a1ab1fac0c622e42507e140d3e08d3345010920459b",
                 "95c4c11a9331bbb8f701996d6b076472a1117b21", "f6ee055f9"),
}
OSK_FILE, OSK_SHA, OSK_CDHASH, OSK_COMMIT = OSKS[os.environ.get("R5U8_OSK", "95c4c11a")]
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
TURNIP_OLD_SHA = "48f8939fe1ac9fb8d76e814af991c8f7081c0786ab9b10ad1465f33a99977083"   # that t22 ICD, the Round 5 package's row
# The GPU assets the kit stages, all ad hoc signed so the CDHashes the trust cache carries stay valid:
# name -> (SHA-256, CDHash). tooling/metal/fetch-dp2-gpu-assets.sh downloads them, checks them against these rows and
# stages the ssbo-range kit (the NAM, the GL compiler, the new ICD under root/, and trust-cache.tsv whose ICD row is
# the t22 one the base package satisfies). Their source: tooling/metal/nam-ssbo-range (NAM, GL compiler) and
# tooling/metal/build-turnip-a830.sh (the ICD). NativeAdrenoMetal and the ICD are the v0.2.0-dp2 release assets.
# nam-gl-compiler is the fix-glcompiler-inputs rebuild of the dp2 worker (GL_OLD_* below): the dp2 binary refused a
# program whose input description differed from the AIR ("input slot or MTLDataType differs from AIR"), which moved that
# program to Apple's software GL path (Firefox blank, release-notes row 41; the installed glwin2 refusal, row 6); the
# rebuild builds from the AIR metadata and names the difference. It is built byte for byte from the kit source by
# tooling/metal/nam-ssbo-range/host/glcoreir/test-glcoreir-host.sh (Xcode 27.2); the dp2 download does not match this
# row, so stage the kit from R5U_ASSET_DIR until a release carries it.
GPU_ASSETS = {
    "NativeAdrenoMetal": ("09a67a76559999b6d66a1cf4c49d0dfbdf7ff62b300599bbec5dad630524a28a", "bac0381fcd47d3657cc78990afb715f531e99aac"),
    "nam-gl-compiler": ("edb5602a6c2e94a44a7e7602b6795b319088b2d379a361a02086bcbf790e1d8c", "bd2195c634646437353323eaf605f6c261535e5f"),
    "libvulkan_freedreno.dylib": (TURNIP_SHA, TURNIP_CDHASH),
}
# The GL compiler the base package carries (the v0.2.0-dp2 asset), which the kit's GL compiler replaces as the ICD
# replaces the t22 build: the kit's trust-cache.tsv row names it as the previous CDHash of an added row.
GL_OLD_SHA = "4d83ebe23bb74713e206ac13ef87a118e9e0207fe4fb1dde14bc1a2de27aa05d"
GL_OLD_CDHASH = "b6d37a0d0547a0a339dbef56c0b162c686fa8627"
# r5u7: piano-osk-setup's set_key passed 1/0 to `defaults write -bool`, which defaults rejects (usage, exit 255); under set -e
# the --watch-session agent died before exec'ing the watcher. The fix maps 1/0 to true/false for the write only.
OSK_SETUP_DEST = "/usr/local/libexec/piano-osk-setup"
OSK_SETUP_OLD_SHA = "359c2c1cd109c8fcea0532e1d70343f2069455ff3cbadddbe37dc671ccd48c7a"
OSK_SETUP_R5U7_SHA = "53cc01dc3373be2bbd9bed77017fc50406eaeb74fb9372f9a34a28e89035cb38"   # r5u6/r5u7 patched copy
# r5u8: the fix branch's scripts replace the patched copy (functionally = c8ff2993b) and the Round 5 first-boot script.
OSK_SETUP_FILE = W / "osk/src-3a622114/piano-osk-setup.sh"
OSK_SETUP_SHA = "b76ca18e75cf86b610f0fc06c8ba075af94d62616fb605a962313567483289c9"
OSK_FIRST_BOOT_DEST = "/usr/local/libexec/piano-osk-first-boot"
OSK_FIRST_BOOT_OLD_SHA = "367705270eb883877b0b5eca5c5587a4ecd811187df8a6ff89bb27eabe344a0c"
OSK_FIRST_BOOT_FILE = W / "osk/src-3a622114/piano-osk-first-boot.sh"
OSK_FIRST_BOOT_SHA = "b50ef9d6b70a913bdfc78417ce82d5eb2e25c05ae1d14f5f237507b2b97ff149"
# pad1's Round 5 stage lacks the first-boot LaunchDaemon that pad2's carries; r5u8 adds pad2's row and bytes verbatim.
FIRST_BOOT_PLIST_DEST = "/Library/LaunchDaemons/com.unixnu.piano-osk-first-boot.plist"
FIRST_BOOT_PLIST_FILE = W / "osk/com.unixnu.piano-osk-first-boot.plist-pad2"
FIRST_BOOT_PLIST_SHA = "b0c772262957f33a1e31ca82ef95d73a5a3dff18537e7a398241dc332080d9a1"
FIRST_BOOT_PLIST_ROW = ("pad-install", "daemon", "1", "0644", "root", "wheel", FIRST_BOOT_PLIST_SHA,
                        "files/pad-install" + FIRST_BOOT_PLIST_DEST, FIRST_BOOT_PLIST_DEST, "com.unixnu.piano-osk-first-boot")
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


# The r5u7 daily of this pad (its ADT before the reverse-vbus append); pad2's r5u7b ADT must equal r5u8's.
R5U7_ESP = W.parent / "w49-r5u7" / PAD / "esp-w49-ultimate-r5u7-daily"
R5U7_PACKAGE = W.parent / "w49-r5u7" / PAD / "userland-w49-ultimate-r5u7"
R5U7B_ESP = W.parent / "w49-r5u7b/pad2/esp-w49-ultimate-r5u7b-daily"
REVERSE_VBUS_ARG = "piano-power-reverse-vbus"   # must be ABSENT from r5u8's ADT
# Optional still-wallpaper script fix (tooling/k27/still-wallpaper.sh): R5U8_WALLPAPER=<file built from the fix commit>,
# R5U8_WALLPAPER_COMMIT=<sha>. Unset = the Round 5 script stays.
WALLPAPER_DEST = "/usr/local/libexec/piano-still-wallpaper"
WALLPAPER_OLD_SHA = "2ca5f1cb2aab6481ff852b8d6f3d050aa36b4af5bf9a27ca792a09abaa1fb91d"
# r5u8 ships fix-still-default 145a45bf0 (code 79650acf8: replace an Aerial choice once per account); the Round 5
# script differs from 3a622114e's only in the SPDX line, so this is the one functional change to that file.
WALLPAPER_FILE = Path(os.environ.get("R5U8_WALLPAPER", W / "wallpaper/piano-still-wallpaper-145a45bf0"))
WALLPAPER_COMMIT = os.environ.get("R5U8_WALLPAPER_COMMIT", "145a45bf0")
WALLPAPER_SHA = "314f9dcae88b798b9ceac8d8f5eb63d02708a2ccaaab0079a874a11b23e8c521"
assert WALLPAPER_COMMIT != "145a45bf0" or digest(WALLPAPER_FILE) == WALLPAPER_SHA


# ---- r5u9: MERGE-BATCH-1 B1-B3 (userland rows only) -------------------------------------------------------------------
R5U8 = W.parent / "w49-r5u8"
R5U8_STAGE = {pad: R5U8 / pad / "userland-w49-ultimate-r5u8/stage" for pad in ("pad1", "pad2")}
# B1: pad2 r5u8's spotlight-scope daemon row and bytes, verbatim (pad1 already carries the script and the .pl helper).
SCOPE_PLIST_DEST = "/Library/LaunchDaemons/com.unixnu.piano-spotlight-scope.plist"
SCOPE_PLIST_SHA = "6974373775560ed03868ade54c76cbe108d7bcd849b03bdf06670e14e4f2fa8a"
SCOPE_PLIST_ROW = ("pad-install", "daemon", "1", "0644", "root", "wheel", SCOPE_PLIST_SHA,
                   "files/pad-install" + SCOPE_PLIST_DEST, SCOPE_PLIST_DEST, "com.unixnu.piano-spotlight-scope")
SCOPE_SCRIPT_DEST = "/usr/local/libexec/piano-spotlight-scope"
# B2: units piano-spotlight-index and piano-desktop-ux from this job's source (3015ccd2, configs/userland.toml:261-315).
# The job plists are staged as tooling/userland/stage.py writes them (name_script drops the /bin/sh argv[0] because the
# script's shebang is #!/bin/sh; default_on, so no Disabled key); the expected digests equal stage.py's output in
# btm-login-agents/out/btm/fresh/staging (5632896f, 6e4b85dd).
B2_UNITS = {
    "piano-spotlight-index": (("tooling/userland/piano-spotlight-index.sh", "/usr/local/libexec/piano-spotlight-index",
                               "59b2877cea1bc0f4ffadddd9cb90daefa8dda93f475057bfd03367b9b4332670"),
                              ("tooling/userland/com.unixnu.piano-spotlight-index.plist",
                               "/Library/LaunchDaemons/com.unixnu.piano-spotlight-index.plist",
                               "5632896fb95a4f39995576120fd95392e1581790557a56227dde5fe3f747761c")),
    "piano-desktop-ux": (("tooling/userland/piano-desktop-ux.sh", "/usr/local/libexec/piano-desktop-ux",
                          "0873c7fab6d86187f75016572e958b994a5f3c0e57b012c97250233dfda4fc41"),
                         ("tooling/userland/com.unixnu.piano-desktop-ux.plist",
                          "/Library/LaunchDaemons/com.unixnu.piano-desktop-ux.plist",
                          "6e4b85dd89043cb7ad5fec132f004d5926474e012b0c05d6aa03b968ba0182ed")),
}
# B3: the en0 Wi-Fi service daemon's job file (toml:868-871), a typed pad-install overlay row next to its binary.
EN0_PLIST_SOURCE = SOURCE / "tooling/native/piano-en0-wifi-service/com.unixnu.piano-en0-wifi-service.plist"
EN0_PLIST_DEST = "/Library/LaunchDaemons/com.unixnu.piano-en0-wifi-service.plist"
# r5u9c fix: the job file normalises /private/var/piano before exec (r5u9/r5u9b shipped 6fe09f17, which exits 1 on pad1).
EN0_PLIST_OLD_SHA = "6fe09f17d054b37b2d5a7041241a4d3f05a7aa69e8f606c42bbbb9de8896e250"
EN0_PLIST_SHA = "3b66743b76ec9e9433c2e44339a417c89f04a2515d3dc70c802a84120cfff683"
EN0_PLIST_ROW = ("pad-install", "daemon", "1", "0644", "root", "wheel", EN0_PLIST_SHA,
                 "files/pad-install" + EN0_PLIST_DEST, EN0_PLIST_DEST, "com.unixnu.piano-en0-wifi-service")
EN0_BIN_DEST = "/usr/local/libexec/piano-en0-wifi-service"
EN0_BIN_SHA = "86c88ad178f5dac9b2813e86213fc91b251db601b12406eb3ca1b42ed0a83378"


# ---- r5u9c: owner-approved items (lead 20:4x) ------------------------------------------------------------------------
# B4: PianoMonitor rebuilt with tooling/native/piano-monitor-app/build-app.sh (the unit's build; the same script at
# dcce8fda reproduces the shipped d3bbda7d binary and its Info.plist/PkgInfo/CodeResources byte for byte with this host's
# swiftc 6.4.2). Only Contents/MacOS/PianoMonitor changes; bundle id, (no) entitlements, embedded LaunchAgents, Info.plist
# and the CodeResources seal are byte-identical. piano-top already ships 35df14c0's build (a1d9a109), unchanged.
MONITOR_DEST = "/Applications/PianoMonitor.app/Contents/MacOS/PianoMonitor"
MONITOR_OLD_SHA = "3f9b881046974142cbb5f193a409d4fa31be88f785dd7f3668c4b59ede5b84cc"
MONITOR_OLD_CDHASH = "d3bbda7de73db60e985e8ae82f57ce194f73472c"
MONITOR_APP = W / "build/monitor/PianoMonitor.app"
MONITOR_FILE = MONITOR_APP / "Contents/MacOS/PianoMonitor"
MONITOR_SHA = os.environ.get("R5U9B_MONITOR_SHA", "4a55ce0dce302c6606600bb5b57cb490caa797ca4140e6db49c880b5049df778")
MONITOR_CDHASH = os.environ.get("R5U9B_MONITOR_CDHASH", "7ba21a0aa5b90849b2e810a56347a92db3a165c5")
MONITOR_UNCHANGED = {"Info.plist": "/Applications/PianoMonitor.app/Contents/Info.plist",
                     "PkgInfo": "/Applications/PianoMonitor.app/Contents/PkgInfo",
                     "_CodeSignature/CodeResources": "/Applications/PianoMonitor.app/Contents/_CodeSignature/CodeResources"}
# C1: piano-backlight-keys=1 in the ADT macOS tail (in-kernel cover brightness keys 0x6F/0x70 + Right Ctrl+1/2).
BACKLIGHT_KEYS = os.environ.get("R5U9B_BACKLIGHT_KEYS", "0")   # r5u9c = the no-keys variant
assert BACKLIGHT_KEYS in ("0", "1")
BACKLIGHT_ARG = "piano-backlight-keys=1"
# pad2 speaker calibration: per-unit pack (out of git) extracted from pad2's persist backup with
# tooling/audio/spk-prot-extract.py re25 (persist /audio/fsalgo_rdc.bin -> spk-re25.bin); spk-prot.bin and the Dolby file
# are model-wide (ACDB), identical to pad1's. Same ESP names and /chosen pin layout as pad1 (len LE32 + SHA-256, 36 bytes).
SPK_PACK = W / "pad2-calib/pack"
SPK_FILES = (  # (ESP path, pack file, ADT property, sha256)
    ("EFI/UniXNU/firmware/PianoAudio/spk-prot.bin", "spk-prot.bin", "piano-spk-prot-pin",
     "273d8650efea0fbe3922977de8821a0975c585fc5152e67ae1b28121b87e9610"),
    ("EFI/UniXNU/firmware/PianoAudio/spk-re25.bin", "spk-re25.bin", "piano-spk-re25-pin",
     os.environ.get("R5U9B_PAD2_RE25_SHA256", "per-unit, kept private")),
    ("EFI/UniXNU/firmware/PianoAudio/spk-dolby.bin", "spk-dolby-movie.bin", "piano-spk-dolby-pin",
     "b26429f84ee2a904e6e9c41586c9b5fa987b3fa9f2b83156344bc9a587036314"),
)
PAD1_RE25_SHA = os.environ.get("R5U9B_PAD1_RE25_SHA256", "per-unit, kept private")
