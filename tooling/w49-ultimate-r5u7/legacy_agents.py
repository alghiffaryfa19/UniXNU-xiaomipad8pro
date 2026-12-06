"""Give the nine per-user Aqua jobs that Round 5 moved into PianoMonitor.app back as plain legacy agents.

Round 5 (fix-bg-activity-r2 e463d083) registers them through SMAppService from the ad-hoc signed bundle; on pad1 none of
them loads in gui/501 (row 48 class). Round 4 shipped them as /Library/LaunchAgents plists running programs under
/usr/local. r5u6 does the same with Round 5's own job definitions unwrapped (no BundleProgram, ProgramArguments = the
program the bundle wrapper ran; off jobs carry Disabled as stage.py writes them), Aqua only (Round 5's separate
-loginwindow agents keep the LoginWindow instances of osk-watch and rotated).

The bundled plists stay in the sealed app byte for byte (the seal covers them) but turn off (on=0), so the first-login
profile becomes the main app only and piano-first-login unregisters the bundled copies. The passd bundle row moves to
the piano-monitor-app unit as install.sh's policy check expects for an excluded passd resource. install.sh gets one
change: its retirement of pre-Piano-Monitor legacy Aqua plists skips a /Library/LaunchAgents plist the manifest itself
places (without it the installer would delete these agents as legacy).
"""
import hashlib
import plistlib
from pathlib import Path

BUNDLE = "/Applications/PianoMonitor.app/Contents/Library/LaunchAgents/"
AGENTS = "/Library/LaunchAgents/"
LABELS = ("com.unixnu.piano-aerial-idle-still", "com.unixnu.piano-camera-default", "com.unixnu.piano-coreimage-compat",
          "com.unixnu.piano-coreimage-restore", "com.unixnu.piano-login-front", "com.unixnu.piano-osk-watch",
          "com.unixnu.piano-passd-policy", "com.unixnu.piano-rotated", "com.unixnu.piano-slim-session")
FIRST_LOGIN = "/usr/local/libexec/piano-first-login"
COEXIST_OLD = '''        [ ! -e "$R/Library/LaunchAgents/${f##*/}" ] || fail "legacy job still present: ${f##*/}"
'''
COEXIST_NEW = '''        # r5u3: a bundled job the manifest turns off may run as its plain /Library/LaunchAgents agent.
        awk -F '\\t' -v p="${f#"$R"}" '$3 == 1 && $9 == p {on=1} END {exit !on}' "$manifest" || continue
        [ ! -e "$R/Library/LaunchAgents/${f##*/}" ] || fail "legacy job still present: ${f##*/}"
'''
RETIRE_OLD = '''      cut -f9 "$S/manifest.tsv" | grep -qxF "$LOGIN_JOB_DIR/$legacy_label.plist" || continue
'''
RETIRE_NEW = '''      cut -f9 "$S/manifest.tsv" | grep -qxF "$LOGIN_JOB_DIR/$legacy_label.plist" || continue
      # r5u3: a legacy agent the manifest itself places is a current job, not a leftover.
      cut -f9 "$S/manifest.tsv" | grep -qxF "$legacy_dest" && continue
'''


def sha(data):
    return hashlib.sha256(data).hexdigest()


def unwrap(data, on):
    job = plistlib.loads(data)
    args = job["ProgramArguments"]
    assert job.pop("BundleProgram") == "Contents/MacOS/PianoMonitor" and args[:2] == ["PianoMonitor", "--run-agent"]
    job["ProgramArguments"] = args[2:]
    if on == "0":
        job["Disabled"] = True
    assert job.get("RunAtLoad") is True and job["LimitLoadToSessionType"] == "Aqua"
    return plistlib.dumps(job, fmt=plistlib.FMT_XML)


def convert(stage):
    """Rewrite STAGE (manifest.tsv, files/, install.sh, SHA256SUMS) in place. Return a record of the change."""
    stage = Path(stage)
    lines = (stage / "manifest.tsv").read_text().splitlines()
    out, added, record = [], [], {}
    for line in lines:
        f = line.split("\t")
        if line.startswith("#") or len(f) != 10 or not f[8].startswith(BUNDLE):
            out.append(line)
            continue
        label = f[8][len(BUNDLE):-len(".plist")]
        assert label in LABELS and f[1] == "file" and f[9] == "-", f
        unit, on = f[0], f[2]
        body = unwrap((stage / f[7]).read_bytes(), on)
        dest = AGENTS + label + ".plist"
        staged = "files/pad-install" + dest
        target = stage / staged
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(body)
        target.chmod(0o644)
        bundle = list(f)
        bundle[2] = "0"
        if unit == "piano-passd-policy":
            bundle[0] = "piano-monitor-app"
            moved = "files/piano-monitor-app/" + Path(f[7]).name
            (stage / f[7]).rename(stage / moved)
            bundle[7] = moved
        out.append("\t".join(bundle))
        added.append("\t".join([unit, "agent", on, "0644", "root", "wheel", sha(body), staged, dest, label]))
        record[label] = {"on": on, "sha256": sha(body), "bundle_row_unit": bundle[0], "program": plistlib.loads(body)["ProgramArguments"]}
    assert set(record) == set(LABELS), sorted(set(LABELS) ^ set(record))
    (stage / "manifest.tsv").write_text("\n".join(out + added) + "\n")
    for folder in [p for p in (stage / "files").rglob("*") if p.is_dir()]:
        if not any(folder.iterdir()):
            folder.rmdir()
    # piano-first-login refuses a /Library/LaunchAgents plist named like a bundled job; only an ON bundled job conflicts.
    rows = {f.split("\t")[8]: f.split("\t") for f in (stage / "manifest.tsv").read_text().splitlines() if len(f.split("\t")) == 10}
    helper = stage / rows[FIRST_LOGIN][7]
    text = helper.read_text()
    assert text.count(COEXIST_OLD) == 1
    helper.write_text(text.replace(COEXIST_OLD, COEXIST_NEW))
    body = helper.read_bytes()
    manifest = (stage / "manifest.tsv").read_text().splitlines()
    manifest = ["\t".join(f[:6] + [sha(body)] + f[7:]) if len(f) == 10 and f[8] == FIRST_LOGIN else "\t".join(f)
                for f in (line.split("\t") for line in manifest)]
    (stage / "manifest.tsv").write_text("\n".join(manifest) + "\n")
    script = (stage / "install.sh").read_text()
    assert script.count(RETIRE_OLD) == 1
    (stage / "install.sh").write_text(script.replace(RETIRE_OLD, RETIRE_NEW))
    sums = {str(p.relative_to(stage)): sha(p.read_bytes()) for p in stage.rglob("*") if p.is_file() and p.name != "SHA256SUMS"}
    (stage / "SHA256SUMS").write_text("".join(f"{value}  {name}\n" for name, value in sorted(sums.items())))
    return record
