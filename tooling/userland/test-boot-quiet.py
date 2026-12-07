#!/usr/bin/env python3
"""Host unit tests for piano-boot-quiet.sh (strictly offline, stub launchctl/pmset)."""
import os
import shutil
import subprocess
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
SCRIPT = HERE / "piano-boot-quiet.sh"

MUST_KEEP = {
    "com.apple.airportd",
    "com.apple.bluetoothd",
    "com.apple.coreaudiod",
    "com.apple.audiomxd",
    "com.apple.WindowServer",
    "com.apple.loginwindow",
    "com.apple.dasd",
    "com.apple.metadata.mds",
    "com.apple.metadata.mds.index",
    "com.apple.metadata.mds.scan",
    "com.apple.photolibraryd",
    "com.apple.cloudphotod",
    "com.apple.photoanalysisd",
    # com.apple.mediaanalysisd left this set on 2026-12-01: it crashes on every GPU session on piano
    # (GUI_BROKEN in the script); it comes back when the GPU lane closes that crash.
    "com.apple.mobileassetd",
    "com.apple.cloudd",
    "com.apple.syncdefaultsd",
    "com.apple.identityservicesd",
    "com.apple.bird",
    "com.apple.analyticsd",
    "com.apple.chronod",
    # Gates 5/6 of the 2026-12-02 Apple-ecosystem REA: the safe desktop-UX daemons are never
    # quiet-policy material; piano-desktop-ux enables and loads them (docs/userland.md section 6d).
    "com.apple.GamePolicyAgent",
    "com.apple.GameController.gamecontrollerd",
    "com.apple.WindowManager.agent",   # the live label; its plist file is com.apple.WindowManager.plist
    "com.apple.usernoted",
    # Serves com.apple.siri.VoiceShortcuts.xpc; without it the Control Center Stage Manager control
    # (WindowManagerControlsExtension) crashes at every login (2026-12-01, WidgetKit ControlAction.swift:70).
    "com.apple.siriactionsd",
    "com.apple.weatherd",
    "com.apple.homed",
    "com.apple.tmp_cleaner",
    "com.apple.newsyslog",
    "com.apple.smb.preferences",
}

# The --apply pass makes ~170 launchctl stub calls. A "#!/usr/bin/env python3"
# stub pays a full interpreter startup each time (300 ms+ on a loaded hosted CI
# runner, ~50 s of wall clock for one --apply) and that scheduling-dependent
# startup is what made the subprocess timeout=45 fire in CI run 47818414934.
# A /bin/sh stub starts in a few milliseconds and does not scale with runner
# load, so the fake environment carries no wall-clock dependency.
# Line-oriented stub DB ($STUB_DB): domain <d> | override <od> <label> <state> |
# loaded <dom> <label> | powernap <n> | fail <op> | call <args...> | pmset <args...>
LAUNCHCTL_STUB = r'''#!/bin/sh
db=$STUB_DB
cmd=$1
target=$2
printf 'call %s\n' "$*" >>"$db"
first=${target%%/*}
rest=${target#*/}
case $first in
  system) dom=system; lbl=$rest ;;
  gui|user)
    seg=${rest%%/*}
    dom=$first/$seg
    case $rest in */*) lbl=${rest#*/} ;; *) lbl='' ;; esac ;;
  *) dom=$target; lbl='' ;;
esac
od=$dom
# gui/<uid> and user/<uid> share the per-UID override table on macOS.
case $dom in gui/*|user/*) od=uid/${dom#*/} ;; esac

case $cmd in
print)
  grep -qxF "domain $dom" "$db" || exit 113
  if [ -z "$lbl" ]; then printf '%s = {}\n' "$dom"; exit 0; fi
  if grep -qxF "loaded $dom $lbl" "$db"; then printf '%s/%s = { state = running }\n' "$dom" "$lbl"; exit 0; fi
  exit 113
  ;;
print-disabled)
  grep -qxF "domain $dom" "$db" || exit 113
  printf 'disabled services = {\n'
  awk -v od="$od" '$1 == "override" && $2 == od { printf "\t\"%s\" => %s\n", $3, $4 }' "$db"
  printf '}\n'
  exit 0
  ;;
disable)
  grep -qxF "fail disable:$dom/$lbl" "$db" && exit 1
  grep -qxF "domain $dom" "$db" || exit 125
  awk -v od="$od" -v l="$lbl" '$1 == "override" && $2 == od && $3 == l { next } { print } END { print "override", od, l, "disabled" }' "$db" > "$db.new" && mv -f "$db.new" "$db"
  exit 0
  ;;
enable)
  grep -qxF "fail enable:$dom/$lbl" "$db" && exit 1
  grep -qxF "domain $dom" "$db" || exit 125
  awk -v od="$od" -v l="$lbl" '$1 == "override" && $2 == od && $3 == l { next } { print } END { print "override", od, l, "enabled" }' "$db" > "$db.new" && mv -f "$db.new" "$db"
  exit 0
  ;;
bootout)
  grep -qxF "fail bootout:$dom/$lbl" "$db" && exit 1
  if grep -qxF "loaded $dom $lbl" "$db"; then
    awk -v d="$dom" -v l="$lbl" '$1 == "loaded" && $2 == d && $3 == l { next } { print }' "$db" > "$db.new" && mv -f "$db.new" "$db"
    exit 0
  fi
  exit 3
  ;;
bootstrap)
  plist=$3
  lbl=${plist##*/}
  lbl=${lbl%.plist}
  grep -qxF "fail bootstrap:$dom/$lbl" "$db" && exit 1
  { grep -qxF "domain $dom" "$db" && [ -f "$plist" ]; } || exit 5
  grep -qxF "loaded $dom $lbl" "$db" || printf 'loaded %s %s\n' "$dom" "$lbl" >>"$db"
  exit 0
  ;;
*)
  exit 2
  ;;
esac
'''

PMSET_STUB = r'''#!/bin/sh
db=$STUB_DB
printf 'pmset %s\n' "$*" >>"$db"
case "$*" in
-g\ custom)
  printf 'Battery Power:\n powernap             0\nAC Power:\n'
  awk '$1 == "powernap" { printf " powernap             %s\n", $2 }' "$db"
  exit 0
  ;;
-c\ powernap\ ?*)
  grep -qxF "fail pmset:fail" "$db" && exit 1
  awk -v v="$3" '$1 == "powernap" { print "powernap", v; next } { print }' "$db" > "$db.new" && mv -f "$db.new" "$db"
  exit 0
  ;;
esac
exit 2
'''

NOTIFYUTIL_STUB = r'''#!/bin/sh
session=com.unixnu.piano.slim.session
sync=com.unixnu.piano.boot-quiet.sync
[ "$#" -eq 6 ] && [ "$1" = -w ] && [ "$2" = "$session" ] && [ "$3" = -w ] && [ "$4" = "$sync" ] \
  && [ "$5" = -p ] && [ "$6" = "$sync" ] || exit 1
grep -qxF "domain gui/501" "$STUB_DB" || printf 'domain gui/501\n' >>"$STUB_DB"
printf '%s\n' "$BOOT_QUIET_EVENT"
'''


class Harness:
    def __init__(self, tmp: Path):
        self.root = tmp / "root"
        self.bin = tmp / "bin"
        self.bin.mkdir()
        (self.root / "System/Library/LaunchDaemons").mkdir(parents=True)
        (self.root / "System/Library/LaunchAgents").mkdir(parents=True)
        self.db_path = tmp / "db.json"
        for name, body in (("launchctl", LAUNCHCTL_STUB), ("pmset", PMSET_STUB), ("notifyutil", NOTIFYUTIL_STUB),
                           ("logger", "#!/bin/sh\nexit 0\n")):
            p = self.bin / name
            p.write_text(body)
            p.chmod(0o755)
        # No-op logger so host log stays clean.
        lg = self.bin / "logger"
        lg.write_text("#!/bin/sh\nexit 0\n")
        lg.chmod(0o755)
        self.reset_db()

    def reset_db(self, *, gui=True, user=True, disabled=None, loaded=None, ac_powernap=1, fail_ops=None):
        domains = ["system"]
        if gui:
            domains.append("gui/501")
        if user:
            domains.append("user/501")
        self.save({
            "domains": domains,
            "disabled": disabled or {
                "system": {"com.apple.mobileactivationd": "disabled"},
                "uid/501": {"com.apple.tipsd": "disabled", "com.apple.duetexpertd": "enabled"},
            },
            "loaded": loaded or {
                "system": [
                    "com.apple.mobileactivationd",
                    "com.apple.prngseedd",
                    "com.apple.lskdd",
                    "com.apple.nfcd",
                    "com.apple.accessoryupdaterd",
                    "com.apple.SubmitDiagInfo",
                    "com.apple.fairplayd",
                ],
                "gui/501": [
                    "com.apple.duetexpertd",
                    "com.apple.weatherd",
                    "com.apple.ap.adprivacyd",
                    "com.apple.mediaanalysisd",
                ],
            },
            "ac_powernap": ac_powernap,
            "fail_ops": fail_ops or [],
            "calls": [],
            "pmset_calls": [],
        })
        # Create dummy plists for all loaded/common targets so bootstrap tests work.
        for l in (
            "com.apple.prngseedd", "com.apple.lskdd", "com.apple.nfcd",
            "com.apple.accessoryupdaterd", "com.apple.SubmitDiagInfo",
            "com.apple.usbctelemetryd", "com.apple.csrutil.report",
            "com.apple.logkextloadsd", "com.apple.systemstats.daily",
            "com.apple.powerdatad", "com.apple.fairplayd",
        ):
            (self.root / "System/Library/LaunchDaemons" / f"{l}.plist").write_text("<plist/>")
        for l in (
            "com.apple.ap.adprivacyd", "com.apple.pluginkit.pkreporter",
            "com.apple.appleseed.seedusaged", "com.apple.loginwindow.LWWeeklyMessageTracer",
            "com.apple.parsec-fbf", "com.apple.duetexpertd", "com.apple.weatherd",
            "com.apple.tipsd", "com.apple.chronod", "com.apple.homed",
            "com.apple.mediaanalysisd", "com.apple.siriactionsd",
        ):
            (self.root / "System/Library/LaunchAgents" / f"{l}.plist").write_text("<plist/>")

    def save(self, db):
        lines = [f"domain {d}" for d in db["domains"]]
        for od, table in db["disabled"].items():
            for label, state in table.items():
                lines.append(f"override {od} {label} {state}")
        for dom, labels in db["loaded"].items():
            for label in labels:
                lines.append(f"loaded {dom} {label}")
        lines.append(f"powernap {db['ac_powernap']}")
        for op in db["fail_ops"]:
            lines.append(f"fail {op}")
        for args in db["calls"]:
            lines.append("call " + " ".join(args))
        for args in db["pmset_calls"]:
            lines.append("pmset " + " ".join(args))
        self.db_path.write_text("\n".join(lines) + "\n")

    def db(self):
        data = {"domains": [], "disabled": {}, "loaded": {}, "ac_powernap": None,
                "fail_ops": [], "calls": [], "pmset_calls": []}
        for line in self.db_path.read_text().splitlines():
            kind, *rest = line.split(" ")
            if kind == "domain":
                data["domains"].append(rest[0])
            elif kind == "override":
                data["disabled"].setdefault(rest[0], {})[rest[1]] = rest[2]
            elif kind == "loaded":
                data["loaded"].setdefault(rest[0], []).append(rest[1])
            elif kind == "powernap":
                data["ac_powernap"] = int(rest[0])
            elif kind == "fail":
                data["fail_ops"].append(rest[0])
            elif kind == "call":
                data["calls"].append(rest)
            elif kind == "pmset":
                data["pmset_calls"].append(rest)
        # The python stub kept empty per-domain lists via setdefault; a line-oriented
        # DB only has keys that were written, so seed the same shape here.
        for dom in data["domains"]:
            data["loaded"].setdefault(dom, [])
        return data

    def run(self, *args, shell="/bin/sh", event="com.unixnu.piano.slim.session"):
        env = dict(os.environ)
        env["PATH"] = f"{self.bin}:/usr/bin:/bin"
        env["PIANO_USERLAND_ROOT"] = str(self.root)
        env["PIANO_BOOT_QUIET_NO_ROOT"] = "1"
        env["STUB_DB"] = str(self.db_path)
        env["BOOT_QUIET_EVENT"] = event
        return subprocess.run([shell, str(SCRIPT), *args], env=env, capture_output=True, text=True, timeout=45)


def run_tests():
    # 0. Syntax check under /bin/sh (and dash if available).
    for sh in ("/bin/sh", shutil.which("dash")):
        if not sh:
            continue
        r = subprocess.run([sh, "-n", str(SCRIPT)], capture_output=True, text=True)
        assert r.returncode == 0, f"{sh} -n failed: {r.stderr}"

    with tempfile.TemporaryDirectory(prefix="test-boot-quiet-") as td:
        tmp = Path(td)
        h = Harness(tmp)

        # 1. Dry-run makes zero changes and touches zero must-keep services.
        r = h.run("--dry-run")
        assert r.returncode == 0, r.stdout + r.stderr
        assert "DRY-RUN complete" in r.stdout
        assert not (h.root / "private/var/db/piano-userland/boot-quiet/receipt.tsv").exists()
        for keep in MUST_KEEP:
            assert f" {keep} " not in r.stdout, f"MUST_KEEP leaked into default plan: {keep}"
        assert "com.apple.prngseedd" in r.stdout
        assert "com.apple.lskdd" in r.stdout
        assert "com.apple.ap.adprivacyd" in r.stdout
        assert "com.apple.duetexpertd" in r.stdout
        assert "force-enabled" in r.stdout and "com.apple.mobileactivationd" in r.stdout
        # 2026-12-01: the two respawn/crash loops are planned in the default profile ...
        assert " system     com.apple.fairplayd " in r.stdout, r.stdout
        assert " gui/501    com.apple.mediaanalysisd " in r.stdout, r.stdout
        assert h.db()["ac_powernap"] == 1
        # ... and in the minimal one (broken buckets are not optional), with nothing else of the photo stack.
        r_min = h.run("--profile", "minimal", "--dry-run")
        assert r_min.returncode == 0, r_min.stdout + r_min.stderr
        assert "com.apple.fairplayd" in r_min.stdout and "com.apple.mediaanalysisd" in r_min.stdout
        for keep in ("com.apple.photoanalysisd", "com.apple.photolibraryd", "com.apple.cloudphotod", "com.apple.fairplaydeviceidentityd"):
            assert keep not in r_min.stdout and keep not in r.stdout, keep

        # 2. Apply (recommended): disables + boots out all targets, sets powernap=0, handles mobileactivationd bootout.
        r = h.run("--apply")
        assert r.returncode == 0, r.stdout + r.stderr
        assert "PASS applied=" in r.stdout
        assert "com.apple.mobileactivationd=booted_out" in r.stdout
        db = h.db()
        assert db["ac_powernap"] == 0
        assert db["disabled"]["system"]["com.apple.prngseedd"] == "disabled"
        assert db["disabled"]["system"]["com.apple.lskdd"] == "disabled"
        assert db["disabled"]["system"]["com.apple.nfcd"] == "disabled"
        assert db["disabled"]["uid/501"]["com.apple.duetexpertd"] == "disabled"
        assert db["disabled"]["uid/501"]["com.apple.ap.adprivacyd"] == "disabled"
        for call in db["calls"]:
            if call[0] in {"disable", "bootout", "enable"}:
                assert call[1].rsplit("/", 1)[-1] not in MUST_KEEP, call
        assert "com.apple.prngseedd" not in db["loaded"]["system"]
        assert "com.apple.duetexpertd" not in db["loaded"]["gui/501"]
        assert "com.apple.mobileactivationd" not in db["loaded"]["system"]
        assert db["disabled"]["system"]["com.apple.fairplayd"] == "disabled"
        assert db["disabled"]["uid/501"]["com.apple.mediaanalysisd"] == "disabled"
        assert "com.apple.fairplayd" not in db["loaded"]["system"]
        assert "com.apple.mediaanalysisd" not in db["loaded"]["gui/501"]
        assert ["disable", "system/com.apple.fairplayd"] in db["calls"]
        assert ["bootout", "system/com.apple.fairplayd"] in db["calls"]
        assert ["disable", "gui/501/com.apple.mediaanalysisd"] in db["calls"]
        assert ["bootout", "gui/501/com.apple.mediaanalysisd"] in db["calls"]
        # Receipt recorded original states accurately (tipsd was true, duetexpertd was false, prngseedd was default).
        receipt = (h.root / "private/var/db/piano-userland/boot-quiet/receipt.tsv").read_text()
        assert "system\tcom.apple.prngseedd\tdefault\n" in receipt
        assert "gui/501\tcom.apple.tipsd\ttrue\n" in receipt
        assert "gui/501\tcom.apple.duetexpertd\tfalse\n" in receipt
        assert "system\tcom.apple.fairplayd\tdefault\n" in receipt
        assert "gui/501\tcom.apple.mediaanalysisd\tdefault\n" in receipt
        assert "com.apple.mobileactivationd" not in receipt  # force-enabled never in persistent receipt

        # 3. Repeated --apply is idempotent and preserves original receipt values!
        r2 = h.run("--apply")
        assert r2.returncode == 0, r2.stdout + r2.stderr
        receipt2 = (h.root / "private/var/db/piano-userland/boot-quiet/receipt.tsv").read_text()
        assert receipt2 == receipt, "Repeated --apply clobbered original receipt!"

        # 4. --status passes when compliant, fails on drift.
        rs = h.run("--status")
        assert rs.returncode == 0 and "PASS ok=" in rs.stdout, rs.stdout + rs.stderr
        # Simulate drift: re-enable prngseedd.
        d = h.db()
        d["disabled"]["system"]["com.apple.prngseedd"] = "enabled"
        h.save(d)
        rs_drift = h.run("--status")
        assert rs_drift.returncode != 0 and "DRIFT system/com.apple.prngseedd" in rs_drift.stdout

        # 5. --rollback restores exact prior state (tipsd stays disabled, duetexpertd & prngseedd enabled + bootstrapped, powernap=1).
        rb = h.run("--rollback")
        assert rb.returncode == 0 and "RESTORED count=" in rb.stdout, rb.stdout + rb.stderr
        db = h.db()
        assert db["ac_powernap"] == 1
        assert db["disabled"]["uid/501"]["com.apple.tipsd"] == "disabled"
        assert db["disabled"]["uid/501"]["com.apple.duetexpertd"] == "enabled"
        assert db["disabled"]["system"]["com.apple.prngseedd"] == "enabled"
        assert "com.apple.prngseedd" in db["loaded"]["system"]
        assert "com.apple.duetexpertd" in db["loaded"]["gui/501"]
        # The two loop labels come back exactly as they were (no override before -> enabled, loaded again).
        assert db["disabled"]["system"]["com.apple.fairplayd"] == "enabled"
        assert db["disabled"]["uid/501"]["com.apple.mediaanalysisd"] == "enabled"
        assert "com.apple.fairplayd" in db["loaded"]["system"]
        assert "com.apple.mediaanalysisd" in db["loaded"]["gui/501"]
        assert not (h.root / "private/var/db/piano-userland/boot-quiet/receipt.tsv").exists()

        # 6. Pre-login apply (gui/501 absent) -> PENDING for GUI, system applied; then GUI login completes apply;
        #    rollback without gui/501 succeeds via user/501 fallback!
        h.reset_db(gui=False, user=True)
        r_pre = h.run("--profile", "minimal", "--apply")
        assert r_pre.returncode == 0 and "PENDING applied=11 gui_pending=6" in r_pre.stdout, r_pre.stdout + r_pre.stderr
        assert h.db()["disabled"]["system"]["com.apple.fairplayd"] == "disabled"
        assert "com.apple.mediaanalysisd" not in h.db()["disabled"].get("uid/501", {})
        r_status = h.run("--status")
        assert r_status.returncode == 0 and "PENDING" in r_status.stdout, r_status.stdout + r_status.stderr
        # Now GUI logs in:
        d = h.db()
        d["domains"].append("gui/501")
        h.save(d)
        r_post = h.run("--profile", "minimal", "--apply")
        assert r_post.returncode == 0 and "PASS applied=17" in r_post.stdout, r_post.stdout + r_post.stderr
        assert h.db()["disabled"]["uid/501"]["com.apple.mediaanalysisd"] == "disabled"
        # Now log out (gui/501 absent, user/501 present) and rollback:
        d = h.db()
        d["domains"].remove("gui/501")
        h.save(d)
        r_rb = h.run("--rollback")
        assert r_rb.returncode == 0 and "RESTORED count=17" in r_rb.stdout, r_rb.stdout + r_rb.stderr
        assert h.db()["disabled"]["uid/501"]["com.apple.ap.adprivacyd"] == "enabled"
        assert h.db()["disabled"]["uid/501"]["com.apple.mediaanalysisd"] == "enabled"
        assert h.db()["disabled"]["system"]["com.apple.fairplayd"] == "enabled"

        # 7. force-enabled mobileactivationd bootout refusal does NOT fail --apply.
        h.reset_db(fail_ops=["bootout:system/com.apple.mobileactivationd"])
        r_fe = h.run("--profile", "minimal", "--apply")
        assert r_fe.returncode == 0 and "com.apple.mobileactivationd=force_enabled_kept" in r_fe.stdout, r_fe.stdout + r_fe.stderr

        # 8. Failure during rollback retains unrestored entry in receipt (no silent drop).
        d = h.db()
        d["fail_ops"] = ["enable:system/com.apple.prngseedd"]
        h.save(d)
        r_fail = h.run("--rollback")
        assert r_fail.returncode != 0
        rem = (h.root / "private/var/db/piano-userland/boot-quiet/receipt.tsv").read_text()
        assert rem.strip() == "system\tcom.apple.prngseedd\tdefault"
        # Retry after transient failure clears:
        d = h.db()
        d["fail_ops"] = []
        h.save(d)
        r_retry = h.run("--rollback")
        assert r_retry.returncode == 0 and "RESTORED count=1" in r_retry.stdout

        # 9. Home is opt-in; the old widget switch can no longer disable chronod.
        h.reset_db()
        r_opt = h.run("--profile", "minimal", "--include-home", "--dry-run")
        assert r_opt.returncode == 0
        assert "com.apple.chronod" not in r_opt.stdout and "com.apple.homed" in r_opt.stdout
        assert h.run("--include-widgets", "--apply").returncode == 2

        # 10. The daemon finishes after login, including a login racing registration.
        for event in ("com.unixnu.piano.slim.session", "com.unixnu.piano.boot-quiet.sync"):
            h.reset_db(gui=False)
            r_boot = h.run("--profile", "minimal", "--boot", event=event)
            assert r_boot.returncode == 0 and "PENDING applied=11" in r_boot.stdout and "PASS applied=6" in r_boot.stdout, r_boot.stdout + r_boot.stderr
            assert h.db()["pmset_calls"] == [["-g", "custom"], ["-c", "powernap", "0"]]
            assert h.db()["disabled"]["uid/501"]["com.apple.ap.adprivacyd"] == "disabled"
            assert h.db()["disabled"]["uid/501"]["com.apple.mediaanalysisd"] == "disabled"
            assert h.run("--rollback").returncode == 0

        # 11. An unwritable Power Nap receipt must prevent any change to the setting.
        h.reset_db()
        (h.root / "private/var/db/piano-userland/boot-quiet/powernap.orig.new").mkdir()
        r_receipt = h.run("--profile", "minimal", "--apply")
        assert r_receipt.returncode == 1 and "could not save AC Power Nap receipt" in r_receipt.stdout
        assert h.db()["ac_powernap"] == 1

        # 12. A reboot while the installer is retiring the unit leaves policy alone.
        h.reset_db(gui=False)
        (h.root / "private/var/db/piano-userland/boot-quiet/retiring").touch()
        r_retiring = h.run("--boot")
        assert r_retiring.returncode == 0 and "paused for installer rollback" in r_retiring.stdout
        assert not h.db()["calls"] and not h.db()["pmset_calls"]

        # 13. A label taken out of the lists (com.apple.siriactionsd, 2026-12-01) is retired on an installed system:
        #     its recorded original comes back, it leaves the receipt, the listed entries stay; dry-run and status show it
        #     first; with no user domain it waits for the login pass; rollback afterwards never touches it.
        state = h.root / "private/var/db/piano-userland/boot-quiet"
        stale = "gui/501\tcom.apple.siriactionsd\tfalse\n"
        kept = "system\tcom.apple.prngseedd\tdefault\n"

        def installed_with_stale(**kw):
            shutil.rmtree(state, ignore_errors=True)
            state.mkdir(parents=True)
            (state / "receipt.tsv").write_text(kept + stale)
            h.reset_db(disabled={"system": {"com.apple.prngseedd": "disabled"},
                                 "uid/501": {"com.apple.siriactionsd": "disabled"}},
                       loaded={"system": ["com.apple.SubmitDiagInfo"], "gui/501": ["com.apple.weatherd"]}, **kw)

        installed_with_stale()
        r_dry = h.run("--dry-run")
        assert r_dry.returncode == 0 and "RETIRE gui/501" in r_dry.stdout and "com.apple.siriactionsd" in r_dry.stdout, r_dry.stdout
        assert " PLAN  gui/501    com.apple.siriactionsd " not in r_dry.stdout
        r_st = h.run("--status")
        assert r_st.returncode == 0 and "RETIRE pending gui/501/com.apple.siriactionsd" in r_st.stdout, r_st.stdout + r_st.stderr
        assert h.db()["disabled"]["uid/501"]["com.apple.siriactionsd"] == "disabled"  # dry-run/status change nothing
        r_ret = h.run("--apply")
        assert r_ret.returncode == 0 and "retired gui/501/com.apple.siriactionsd" in r_ret.stdout and "retired=1" in r_ret.stdout, r_ret.stdout
        db = h.db()
        assert db["disabled"]["uid/501"]["com.apple.siriactionsd"] == "enabled"
        assert "com.apple.siriactionsd" in db["loaded"]["gui/501"]  # bootstrapped back into the live GUI domain
        receipt = (state / "receipt.tsv").read_text()
        assert "siriactionsd" not in receipt and kept in receipt, receipt
        assert ["disable", "gui/501/com.apple.siriactionsd"] not in db["calls"]
        rs13 = h.run("--status")
        assert rs13.returncode == 0 and "PASS ok=" in rs13.stdout and "RETIRE" not in rs13.stdout, rs13.stdout
        r_rb13 = h.run("--rollback")
        assert r_rb13.returncode == 0
        assert not [c for c in h.db()["calls"][len(db["calls"]):] if "siriactionsd" in " ".join(c)]

        # No user domain yet (boot before login): the retire waits, the rest applies, then the login pass retires it.
        installed_with_stale(gui=False, user=False)
        r_wait = h.run("--profile", "minimal", "--apply")
        assert r_wait.returncode == 0 and "PENDING" in r_wait.stdout and "retired" not in r_wait.stdout, r_wait.stdout
        assert stale in (state / "receipt.tsv").read_text()
        assert h.db()["disabled"]["uid/501"]["com.apple.siriactionsd"] == "disabled"
        d = h.db()
        d["domains"] += ["gui/501", "user/501"]
        h.save(d)
        r_login = h.run("--profile", "minimal", "--apply")
        assert r_login.returncode == 0 and "retired gui/501/com.apple.siriactionsd" in r_login.stdout, r_login.stdout
        assert "PASS applied=17" in r_login.stdout, r_login.stdout
        assert h.db()["disabled"]["uid/501"]["com.apple.siriactionsd"] == "enabled"
        assert "siriactionsd" not in (state / "receipt.tsv").read_text()

        # The boot path: the system pass leaves the retire pending, the Aqua notification pass completes it.
        installed_with_stale(gui=False)
        r_bt = h.run("--profile", "minimal", "--boot")
        assert r_bt.returncode == 0 and "retired gui/501/com.apple.siriactionsd" in r_bt.stdout, r_bt.stdout + r_bt.stderr
        assert h.db()["disabled"]["uid/501"]["com.apple.siriactionsd"] == "enabled"
        assert h.run("--rollback").returncode == 0

    print("ALL 13 HOST UNIT TESTS PASSED (piano-boot-quiet.sh)")


if __name__ == "__main__":
    run_tests()
