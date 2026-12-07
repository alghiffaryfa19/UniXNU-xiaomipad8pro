"""Apply a release deployment.tsv to the installed Piano userland stage."""

from collections import Counter
from dataclasses import dataclass
import hashlib
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tarfile
import time

STAGE = "/private/var/piano/userland"
STAGE_INSTALLER = f"{STAGE}/install.sh"
HEADER = "tablet_path\tsha256\tmode\towner"
HASH = re.compile(r"[0-9a-f]{64}")
NAME = r"[a-z_][a-z0-9_]*"
MODE = re.compile(r"0[0-7][0145][0145]")
BINDFS_SOURCES = ("/private/var/ngpu/addons/", "/private/var/ngpu/app-library/",
                  "/private/var/piano/bluetooth-path1/")
DESTINATIONS = ("/Applications/", "/Library/", "/usr/local/", *BINDFS_SOURCES)
LOGIN_WINDOW_USERS = ("root", "loginwindow", "_mbsetupuser", "_windowserver")
# These jobs in the first-login stage target gui/0 even after a user logs in.
LOGIN_WINDOW_JOBS = {"com.unixnu.piano-osk-watch-loginwindow", "com.unixnu.piano-rotated-loginwindow"}
MONITOR_BUNDLE = "/Applications/PianoMonitor.app/Contents/"
# These two stage installers differ only in a LoginWindow (gui/0) OSK hook.
# A live deploy targets the user's Aqua session. Keep the recorded boot script
# and its SHA256SUMS intact, including the gui/0 hook on stages that have it.
LIVE_SCRIPT_BASES = {
    "27c83203f2a5ca1944406afd2cf716cf1eb28324e172e0fb9642c5c24afd1c15",
    "df13f774ec938d68b66a5e650a46d4c907091d203c0e7b78600846edef8b287d",
}
LIVE_SCRIPT_SHA = "ddb780ff3ed1df0f3953bedb75b91640eee9310a53c024ca6bed750bcc043ba6"
# Round 4 explicitly pinned the release script that predates the launchd wait.
# Use its fixed counterpart for live deployment of that release, while keeping
# the staged bytes pinned by its release and rollback manifests.
RELEASE_SCRIPT_BASE = "a6e1ca5c5f5ecc0bada4c566ae1ff20cb071c327e33f7c2f754bdad98bbbffb3"
RELEASE_SCRIPT_SHA = "4c3c1dbab8aa80b124c8fb947ce9f2fe9a6e0875a951fe6089dc84cc2ef29553"


@dataclass(frozen=True)
class File:
    dest: str
    sha: str
    mode: str
    owner: str
    source: Path


@dataclass(frozen=True)
class Removal:
    dest: str
    sha: str

    @property
    def staged(self):
        return f"files/pad-install{self.dest}"


def check(condition, message):
    if not condition:
        raise ValueError(message)


def sum_file(path):
    with path.open("rb") as handle:
        return hashlib.file_digest(handle, "sha256").hexdigest()


def safe_path(value):
    return re.fullmatch(r"[A-Za-z0-9._+@/-]+", value) and not (
        {".", ".."}.intersection(value.split("/")) or "//" in value or value.endswith("/")
    )


def deployment(directory, *, expected_sha=None):
    directory = directory.resolve()
    path = directory / "deployment.tsv"
    data = path.read_bytes()
    if expected_sha is not None:
        check(hashlib.sha256(data).hexdigest() == expected_sha,
              f"ESP userland deployment SHA-256 differs from its receipt: {path}")
    lines = data.decode().splitlines()
    check(lines and lines[0] == HEADER, "Invalid deployment.tsv header")
    rows = {}
    for number, line in enumerate(lines[1:], 2):
        cols = line.split("\t")
        check(len(cols) == 4, f"Malformed deployment.tsv line {number}")
        dest, sha, mode, owner = cols
        key = dest.casefold()
        check(safe_path(dest) and (dest.startswith(DESTINATIONS) or dest == STAGE_INSTALLER) and key not in rows,
              f"Invalid or duplicate deployment destination: {dest}")
        check(HASH.fullmatch(sha) and MODE.fullmatch(mode) and re.fullmatch(f"{NAME}:{NAME}", owner),
              f"Invalid SHA-256, mode or ownership for {dest}")
        check(dest != STAGE_INSTALLER or (mode, owner) == ("0755", "root:wheel"),
              "The staged installer must be root:wheel mode 0755")
        source = directory / "root" / dest[1:]
        check(source.is_file() and source.resolve() == source and sum_file(source) == sha,
              f"Deployment file is missing, linked or has the wrong SHA-256: {source}")
        rows[key] = File(dest, sha, mode, owner, source)
    check(rows, "deployment.tsv has no files")
    return rows


def parse_checksums(sums, *, include_self=False):
    checksums = {}
    locations = {}
    problems = []
    for number, line in enumerate(sums.splitlines(), 1):
        sha, sep, name = line.partition("  ")
        if not (sep and HASH.fullmatch(sha) and safe_path(name) and not name.startswith("/")
                and (include_self or name.casefold() != "sha256sums")):
            problems.append(f"SHA256SUMS:{number}: invalid checksum row {line!r}")
        elif name.casefold() in locations:
            problems.append(f"SHA256SUMS:{number}: duplicate path {name} (first on line {locations[name.casefold()]})")
        else:
            checksums[name] = sha
            locations[name.casefold()] = number
    return checksums, locations, problems


def parse_manifest(lines):
    by_dest = {}
    problems = []
    for index, line in enumerate(lines):
        if not line or line.startswith("#"):
            continue
        row = line.split("\t")
        if len(row) != 10:
            problems.append(f"manifest.tsv:{index + 1}: expected 10 fields, got {len(row)} in {line!r}")
            continue
        unit, kind, enabled, mode, owner, group, sha, rel, dest, label = row
        at = f"manifest.tsv:{index + 1} ({dest!r})"
        if (not safe_path(unit) or "/" in unit or kind not in ("file", "link", "daemon", "agent")
                or enabled not in ("0", "1") or not MODE.fullmatch(mode)
                or not re.fullmatch(f"{NAME}:{NAME}", f"{owner}:{group}")
                or not HASH.fullmatch(sha) or not safe_path(label) or "/" in label):
            problems.append(f"{at}: invalid unit, kind, launch settings, mode, ownership or SHA-256 in {line!r}")
        if not (safe_path(rel) and rel.startswith("files/") and safe_path(dest) and dest.startswith(DESTINATIONS)):
            problems.append(f"{at}: invalid staged or destination path ({rel!r}, {dest!r})")
        elif dest.casefold() in by_dest:
            first = by_dest[dest.casefold()][0] + 1
            problems.append(f"{at}: duplicate destination (first on line {first})")
        else:
            by_dest[dest.casefold()] = (index, row)
    return by_dest, problems


def manifest_checksum(manifest):
    return hashlib.sha256(manifest.encode()).hexdigest()


def checksum_text(checksums):
    return "".join(f"{sha}  {name}\n" for name, sha in sorted(checksums.items()))


def merge_stage(manifest, sums, changes):
    """Keep existing units, launch settings and checksum entries."""
    checksums, locations, problems = parse_checksums(sums)
    lines = manifest.splitlines()
    by_dest, row_problems = parse_manifest(lines)
    problems.extend(row_problems)
    actual = manifest_checksum(manifest)
    if "manifest.tsv" not in checksums:
        problems.append(f"SHA256SUMS: missing manifest.tsv entry (actual SHA-256 {actual})")
    elif checksums["manifest.tsv"] != actual:
        problems.append(f"SHA256SUMS:{locations['manifest.tsv']} (manifest.tsv): "
                        f"recorded SHA-256 {checksums['manifest.tsv']}, actual {actual}")
    if "install.sh" not in checksums:
        problems.append("SHA256SUMS: missing install.sh entry")
    for index, row in by_dest.values():
        sha, rel, dest = row[6:9]
        value = checksums.get(rel)
        if value != sha:
            entry = (f"SHA256SUMS:{locations[rel.casefold()]} records {value}"
                     if value is not None else "SHA256SUMS is missing the staged path")
            problems.append(f"manifest.tsv:{index + 1} ({dest}, staged {rel}): row SHA-256 {sha}, {entry}")
    check(not problems, "Installed userland metadata failed verification\n" + "\n".join(problems))

    occupied = {name.casefold() for name in checksums}
    references = Counter(row[7].casefold() for _, row in by_dest.values())
    uploads = {}
    for key, file in changes.items():
        if file.dest == STAGE_INSTALLER:
            check(isinstance(file, File) and (file.mode, file.owner) == ("0755", "root:wheel"),
                  "Invalid staged installer replacement")
            checksums["install.sh"] = file.sha
            uploads["install.sh"] = file
            continue
        old = by_dest.get(key)
        if isinstance(file, Removal):
            if old:
                index, row = old
                check((row[0], row[1], row[6], row[7], row[8]) ==
                      ("pad-install", "file", file.sha, file.staged, file.dest)
                      and references[file.staged.casefold()] == 1,
                      f"Rollback would delete an unrelated staged path: {file.dest}")
                lines[index] = None
                del checksums[file.staged]
            continue
        owner, group = file.owner.split(":")
        if old:
            index, row = old
            check(row[1] != "link", f"manifest.tsv:{index + 1}: deployment would replace a managed link: {file.dest}")
            rel = row[7]
            # A staged path may be shared. Keep it available to all other matching rows.
            if references[rel.casefold()] > 1:
                references[rel.casefold()] -= 1
                rel = f"files/{row[0]}/pad-install{file.dest}"
                check(rel.casefold() not in occupied, f"Staged deployment path collides: {rel}")
            row[3:8] = [file.mode, owner, group, file.sha, rel]
            lines[index] = "\t".join(row)
        else:
            rel = f"files/pad-install{file.dest}"
            check(rel.casefold() not in occupied, f"Staged deployment path collides: {rel}")
            lines.append("\t".join(("pad-install", "file", "1", file.mode, owner, group,
                                   file.sha, rel, file.dest, "-")))
        checksums[rel] = file.sha
        occupied.add(rel.casefold())
        uploads[rel] = file

    new_manifest = "\n".join(line for line in lines if line is not None) + "\n"
    checksums["manifest.tsv"] = manifest_checksum(new_manifest)
    return new_manifest, checksum_text(checksums), uploads


STAGE_SHELL = r'''
s=/private/var/piano/userland
safe_parents() {
    parent=${1%/*}
    while [ -n "$parent" ]; do
        test ! -L "$parent" || return 1
        parent=${parent%/*}
    done
}
stage_file() {
    safe_parents "$1" && test -f "$1" && test ! -L "$1"
}
sum() {
    line=$(/usr/bin/shasum -a 256 "$1") || return 1
    printf '%s\n' "${line%% *}"
}
'''

HASH_STAGE = r'''set -eu
''' + STAGE_SHELL + r'''
rc=0
for name do
    if stage_file "$s/$name" && digest=$(sum "$s/$name"); then
        printf '%s  %s\n' "$digest" "$name"
    else
        printf 'Cannot hash userland stage file %s (missing, linked, non-regular or unreadable)\n' "$name" >&2
        rc=1
    fi
done
exit "$rc"
'''

# Recheck the boot and console owner immediately before entering a credential.
LOGGED_OUT_SHELL = r'''
logged_out() {
    [ "$(/usr/sbin/sysctl -n kern.bootsessionuuid)" = "$1" ] &&
        [ "$(/usr/bin/stat -f %u /dev/console)" = 0 ]
}
'''
# The fallback does not pretend to prove an AX account or field. It establishes
# the narrower safety property needed by the installer: only the live login UI
# can receive the HID secret, and Shift really made that UI present new frames.
LOGIN_SNAPSHOT_SHELL = LOGGED_OUT_SHELL + r'''
login_pid() { /usr/bin/pgrep -x -u 0 loginwindow; }
window_server_pid() { /usr/bin/pgrep -x WindowServer; }
login_snapshot() {
    logged_out "$1" || { echo 'focus_probe=not-at-login-window'; return 1; }
    current=$(login_pid) || { echo 'focus_probe=loginwindow-process-unavailable'; return 1; }
    server=$(window_server_pid) || { echo 'focus_probe=windowserver-process-unavailable'; return 1; }
    case "$current" in ''|0*|*[!0-9]*) echo 'focus_probe=loginwindow-process-ambiguous'; return 1;; esac
    case "$server" in ''|0*|*[!0-9]*) echo 'focus_probe=windowserver-process-ambiguous'; return 1;; esac
    sample=$(/usr/sbin/sysctl -n machdep.piano_dpu_idle_state) || {
        echo 'focus_probe=login-frames-unavailable'; return 1;
    }
    frames= content=
    for field in $sample; do
        case "$field" in
            frames=*) frames=${field#frames=};;
            content_frames=*) content=${field#content_frames=};;
        esac
    done
    case "$frames" in ''|*[!0-9]*) echo 'focus_probe=login-frames-invalid'; return 1;; esac
    case "$content" in ''|*[!0-9]*) echo 'focus_probe=login-content-frames-invalid'; return 1;; esac
    printf 'PIANO_LOGIN_SNAPSHOT\t%s\t%s\t%s\t%s\n' "$current" "$server" "$frames" "$content"
}
'''
LOGIN_WINDOW_SHELL = LOGGED_OUT_SHELL + r'''
auto_login() {
    prefs=/Library/Preferences/com.apple.loginwindow
    if setting=$(LC_ALL=C /usr/bin/defaults read "$prefs" autoLoginUser 2>&1); then
        printf '%s\n' "$setting"
    else
        # defaults uses a failing status for both absent keys and unreadable preferences.
        case "$setting" in
            *"The domain/default pair of ($prefs, autoLoginUser) does not exist" | \
            "Error: Could not find key 'autoLoginUser' in domain '$prefs'." | "Error: Domain '$prefs' not found.") ;;
            *) return 1;;
        esac
    fi
}
process_alive() {
    pids=$(/usr/bin/pgrep -x "$1") || return 1
    for pid in $pids; do
        case "$pid" in ''|*[!0-9]*) return 1;; esac
        if /bin/ps -p "$pid" -o state= | /usr/bin/grep -Eq '^[[:space:]]*[RSDIU]'; then return 0; fi
    done
    return 1
}
login_window() {
    configured=$(auto_login) || return 1
    [ -z "$configured" ] && [ "$(/usr/bin/stat -f '%Su:%u' /dev/console)" = root:0 ] &&
        [ "$(/usr/sbin/sysctl -n kern.bootsessionuuid)" = "$1" ] || return 1
    for name in WindowServer loginwindow SecurityAgent; do
        process_alive "$name" || return 1
    done
}
'''

AQUA_PROBE = r'''set -eu
''' + STAGE_SHELL + LOGIN_WINDOW_SHELL + r'''
mode=$1
# Explicit keyboard login follows the actual console on the verified GUI boot.
# A preference or a transient SecurityAgent process cannot identify its owner.
auto=
read_auto_login() {
    auto=$(auto_login) || { echo 'autoLoginUser preference unavailable' >&2; return 1; }
    case "$auto" in *[!a-zA-Z0-9_.-]*|-) echo 'Invalid autoLoginUser' >&2; return 1;; esac
}
window() {
    case "$mode" in manual|check-console|after-login) logged_out "$1";; *) login_window "$1";; esac
}
session() {
    account=$(/usr/bin/stat -f '%Su:%u' /dev/console) || return 1
    user=${account%:*}
    uid=${account##*:}
    case "$user" in ''|''' + "|".join(LOGIN_WINDOW_USERS) + r'''|*[!a-zA-Z0-9_.-]*) return 1;; esac
    case "$uid" in 0|''|*[!0-9]*) return 1;; esac
    if [ "$mode" = after-login ]; then
        [ "$uid" = 501 ] && /usr/bin/pgrep -x -u 501 Finder >/dev/null || return 1
    fi
    [ "$mode" = deploy ] || [ -z "$auto" ] || [ "$user" = "$auto" ] || return 1
    /bin/launchctl print "gui/$uid" >/dev/null 2>&1 || return 1
    printf '%s\n' "$account"
}
if [ "$mode" = deploy ]; then
    # One read-only sample. The host owns the deadline, including SSH failures.
    if [ -n "$3" ]; then
        [ "$(/usr/sbin/sysctl -n kern.bootsessionuuid)" = "$3" ] || { echo 'Boot session unavailable or changed' >&2; exit 1; }
    fi
    boot=$(/usr/sbin/sysctl -n kern.boottime) || exit 1
    now=$(/bin/date +%s) || exit 1
    printf '%s\n' "$boot" | /usr/bin/awk -v now="$now" '
        $1 == "{" && $2 == "sec" && $3 == "=" && $4 ~ /^[0-9]+,$/ {
            ok = ($4 + 0 > 0 && now - ($4 + 0) >= 45)
        } END {exit !ok}' || { echo 'Waiting for 45 s of uptime' >&2; exit 1; }
    for process in loginwindow WindowServer; do
        process_alive "$process" || { echo "Waiting for $process" >&2; exit 1; }
    done
    if ! read_auto_login; then
        auto=?
    fi
    if account=$(session); then
        state=READY
    else
        owner=$(/usr/bin/stat -f %Su /dev/console) || exit 1
        case "$owner" in
            ''' + "|".join(LOGIN_WINDOW_USERS) + r''') ;;
            *) [ -n "$owner" ] && [ -n "$auto" ] && [ "$auto" != '?' ] || exit 1;;
        esac
        state=PENDING
        account=-
    fi
    printf 'PIANO_AQUA\t%s\t%s\t%s\t%s\n' "$state" "${auto:--}" "$account" "$2"
    exit 0
fi
frames() {
    sample=$(/usr/sbin/sysctl -n machdep.piano_dpu_idle_state) || return 1
    printf '%s\n' "$sample" | /usr/bin/awk '{
        for (i=1; i<=NF; i++) if ($i ~ /^frames=[0-9]+$/) { print substr($i,8); n++ }
    } END { if (n != 1) exit 1 }'
}
case "$mode" in manual|after-login) ;; *) read_auto_login || exit 1;; esac
waited=0
state=READY
while ! account=$(session); do
    if [ -z "$auto" ] && { [ "$mode" != after-login ] || [ "$waited" -ge 180 ]; } &&
        window "$2"; then
        state=LOGINWINDOW
        account=-
        break
    fi
    if [ "$waited" -ge 180 ]; then
        printf 'PIANO_AQUA\tPENDING\t%s\t-\t%s\n' "${auto:--}" "$waited"
        exit 1
    fi
    /bin/sleep 5
    waited=$((waited + 5))
done
printf 'PIANO_AQUA\t%s\t%s\t%s\t%s\n' "$state" "${auto:--}" "$account" "$waited"
# The boot job uses this lock while writing receipts and loading agents.
lock=/private/var/db/piano-userland/install.lock
stage_file "$lock" || exit 1
exec 9< "$lock"
/usr/bin/lockf -s -t 120 9
check_session() {
    [ "$(/usr/sbin/sysctl -n kern.bootsessionuuid)" = "$1" ] || exit 1
    if [ "$state" = LOGINWINDOW ]; then
        window "$1" && return 0
        session >/dev/null || exit 1
    else
        [ "$(session)" = "$account" ] && return 0
        window "$1" || exit 1
    fi
    echo PIANO_AQUA_CHANGED
    exit 75
}
check_session "$2"
stage_file "$s/install.sh" && [ "$(sum "$s/install.sh")" = "$3" ] || exit 1
stage_file "$s/manifest.tsv" && [ "$(sum "$s/manifest.tsv")" = "$4" ] || exit 1
if [ "$state" = LOGINWINDOW ]; then before=$(frames); /bin/sleep 1; fi
rc=0
/bin/sh "$s/install.sh" --check || rc=$?
check_session "$2"
[ "$rc" -eq 0 ] || exit "$rc"
if [ "$state" = LOGINWINDOW ]; then
    after=$(frames)
    [ "$after" -gt "$before" ] || { echo 'Login window DPU frames did not advance' >&2; exit 1; }
    printf 'PIANO_LOGIN_FRAMES\t%s\t%s\n' "$before" "$after"
fi
'''


@dataclass(frozen=True)
class AquaSession:
    auto_user: str
    domain: str | None
    output: str
    # Accepted, logged and recorded findings (never a silent pass).
    warnings: tuple = ()
    # Console uid whose Piano Monitor main-app registration was still pending.
    # check_agents accepts it only when every required per-user agent is loaded.
    registration_pending_uid: str | None = None


REGISTRATION_PENDING = re.compile(r"(?:^|: )piano-first-login: registration pending for uid [1-9][0-9]*$", re.MULTILINE)
REGISTRATION_WAIT = 120
REGISTRATION_POLL = 10
REGISTRATION_UID = re.compile(r"(?:^|: )piano-first-login: registration pending for uid ([1-9][0-9]*)$", re.MULTILINE)
# Output a --check may print when its only failure is the pending main-app registration.
# Job rows are matched to the manifest later; file, seal and policy failures never match.
REGISTRATION_ONLY_LINE = re.compile(
    r"PIANO_AQUA\t.*"
    r"|piano-userland: [A-Za-z0-9][\w.-]*: .*"
    r"|piano-userland: --check done: failed \(changed:\)"
    r"|piano-passd-policy: PASS .*"
    r"|Piano Monitor: queued for first login of uid [1-9][0-9]*"
    r"|(?:piano-userland: Piano Monitor --check: )?piano-first-login: registration pending for uid [1-9][0-9]*"
    r"|")
CHECK_DEFERRED_AGENT = "an agent; nobody is logged in: the next login window or login loads it"
DEFERRED_AGENT = re.compile(r"^piano-userland: (\S+): an agent; nobody is logged in:", re.MULTILINE)
FRAMES_STALLED = "Login window DPU frames did not advance"
# Rechecks of a stalled login window, each with pointer nudges during the probe.
FRAME_RETRIES = 2
NUDGE_INTERVAL = 1.5

AQUA_ROW = re.compile(r"^PIANO_AQUA\t(READY|PENDING|LOGINWINDOW)\t(\?|[\w.-]+)\t(-|[\w.-]+:[1-9]\d*)\t(\d+)$",
                      re.MULTILINE | re.ASCII)


DEPLOY_WAIT = 180
DEPLOY_PROBE_TIMEOUT = 10
# After a typed login, keep sampling long enough for the new console session to appear.
DEPLOY_AFTER_LOGIN = 60
# The deployment probe's HID login: tooling/native/desk-login.sh with its own --timeout budget (two submissions at
# most); its last ssh read and camera frame may outlast that budget by the grace before the host stops it.
DESK_LOGIN = "tooling/native/desk-login.sh"
DESK_LOGIN_TIMEOUT = 150
DESK_LOGIN_GRACE = 30


def deployment_session(run, log, boot_session="", login=None):
    started = time.monotonic()
    deadline = started + DEPLOY_WAIT
    login_tried = False
    while True:
        waited = round(time.monotonic() - started)
        command = shlex.join(["/bin/sh", "-c", AQUA_PROBE, "pad-aqua", "deploy", str(waited), boot_session])
        try:
            # Every sample gets the full probe timeout. A sample squeezed into the
            # last second of the window always timed out and failed the deploy (exit 124/69).
            result = run.remote(command, log, timeout=DEPLOY_PROBE_TIMEOUT, sudo=True, gui_probe=True)
        except (OSError, subprocess.SubprocessError) as error:
            with log.open("a") as stream:
                print(f"[deployment probe unavailable: {type(error).__name__}]", file=stream)
            result = subprocess.CompletedProcess([], 1, "", "")
        rows = AQUA_ROW.findall(result.stdout) if result.returncode == 0 else []
        pending = False
        if len(rows) == 1:
            state, auto, account, waited = rows[0]
            if state == "READY" and account != "-":
                user, uid = account.rsplit(":", 1)
                if user not in LOGIN_WINDOW_USERS:
                    run.log(f"Aqua READY for console user {user} in gui/{uid} after {waited} s.")
                    # Where apply uses an owner constraint, pin the qualified console user.
                    return AquaSession("" if auto == "-" else user, f"gui/{uid}", result.stdout)
            pending = state == "PENDING" and account == "-"
            # The probe reports PENDING with auto "-" or "?" only while a login-window
            # user owns the console. Without auto-login nobody else will log in:
            # type the HID login (desk_login: the installer's SSH transport and input
            # device) instead of waiting it out.
            if pending and auto in ("-", "?") and login is not None and not login_tried:
                login_tried = True
                run.log("Console at the login window without a confirmed auto-login user. "
                        "Typing the HID login before live deployment.")
                logged_in = False
                try:
                    logged_in = login()
                except (OSError, ValueError, subprocess.SubprocessError) as error:
                    run.log(f"HID login before deployment did not complete ({type(error).__name__}).")
                if logged_in:
                    run.log("Aqua: logged in through HID")
                deadline = max(deadline, time.monotonic() + DEPLOY_AFTER_LOGIN)
                continue
            if pending and auto == "-":
                break
        # Give configured auto-login its full grace period. A failed last sample
        # cannot qualify a desktop just because an earlier sample saw one.
        remaining = deadline - time.monotonic()
        if remaining <= 5:
            time.sleep(max(0, remaining))
            waited = round(time.monotonic() - started)
            check(pending, f"Cannot verify the console Aqua session after {waited} s "
                           f"(exit {result.returncode}). See {log}")
            break
        time.sleep(5)
    target = {"-": "manual login", "?": "login window, auto-login preference unavailable"}.get(auto, f"auto-login user {auto}")
    run.log(f"Aqua PENDING after {waited} s ({target}). Deploying files and system jobs. Per-user plists load at login.")
    return AquaSession("" if auto == "-" else auto, None, result.stdout)


def registration_pending(result):
    """True when --check failed only because the first-login worker has not yet registered a user."""
    if result.returncode == 0:
        return False
    text = (result.stdout or "") + "\n" + (getattr(result, "stderr", "") or "")
    return bool(REGISTRATION_PENDING.search(text))


def result_text(result):
    return (result.stdout or "") + "\n" + (getattr(result, "stderr", "") or "")


def pending_registration_uid(result, uid):
    """The console uid when the main-app registration is the --check's only reported failure.

    The --check exits 1, says "done: failed", and prints nothing but job rows, the
    passd PASS line and registration-pending lines for this console uid. Job rows are
    matched to the manifest (every required agent loaded) by check_agents.
    """
    text = result_text(result)
    uids = set(REGISTRATION_UID.findall(text))
    if (result.returncode != 1 or uids != {uid}
            or not re.search(r"^piano-userland: --check done: failed \(changed:\)$", result.stdout, re.M)):
        return None
    if not all(REGISTRATION_ONLY_LINE.fullmatch(line.strip()) for line in text.splitlines()):
        return None
    return uid


def frames_stalled(result):
    """True when --check passed at the login window and only the DPU frame count stood still."""
    return (result.returncode == 1 and FRAMES_STALLED in result_text(result)
            and bool(re.search(r"^PIANO_AQUA\tLOGINWINDOW\t", result.stdout, re.M))
            and bool(re.search(r"^piano-userland: --check done: ok ", result.stdout, re.M)))


class PanelNudges:
    """Net-zero pointer nudges while a login-window probe counts DPU frames.

    A dark login window composes no frames until input arrives (the same reason the
    GUI gate wakes the panel). One nudge goes out before the probe, then one every
    NUDGE_INTERVAL s while it runs, so input lands inside its frame window.
    """

    def __init__(self, run, log):
        import threading
        self.run, self.log = run, log
        self.sent = 0
        self.stop = threading.Event()
        self.thread = threading.Thread(target=self.loop, daemon=True)

    def nudge(self):
        import pad_gui_alive
        if pad_gui_alive.wake_panel(self.run, self.log):
            self.sent += 1

    def loop(self):
        while not self.stop.wait(NUDGE_INTERVAL):
            self.nudge()

    def __enter__(self):
        self.nudge()
        self.thread.start()
        return self

    def __exit__(self, *exc):
        self.stop.set()
        self.thread.join(timeout=30)
        return False


def aqua_session(run, log, mode, *pins, login=None):
    if mode == "deploy":
        return deployment_session(run, log, *pins, login=login)
    command = shlex.join(["/bin/sh", "-c", AQUA_PROBE, "pad-aqua", mode, *pins])
    changed = False
    pending_deadline = None
    frame_retries = 0
    wakes = 0
    nudges = None
    while True:
        if nudges is not None:
            with nudges:
                result = run.remote(command, log, timeout=480, sudo=True, gui_probe=True)
            wakes += nudges.sent
            nudges = None
        else:
            result = run.remote(command, log, timeout=480, sudo=True, gui_probe=True)
        if (result.returncode == 75 and "PIANO_AQUA_CHANGED" in result.stdout.splitlines()
                and not changed):
            changed = True
            run.log("Console session changed during qualification. Rechecking the stage in the current session.")
            continue
        if frames_stalled(result) and frame_retries < FRAME_RETRIES:
            frame_retries += 1
            run.log(f"Login window DPU frames did not advance (dark panel?). Waking the panel and rechecking "
                    f"({frame_retries}/{FRAME_RETRIES}).")
            nudges = PanelNudges(run, log.parent / "panel-wake.log")
            continue
        if not registration_pending(result):
            break
        # The first-login worker registers Piano Monitor's login items after the
        # console user's GUI domain appears. Older stages' --check reports that
        # queue as a failure while it is still in progress.
        now = time.monotonic()
        if pending_deadline is None:
            pending_deadline = now + REGISTRATION_WAIT
            run.log(f"First-login registration in progress. Rechecking for up to {REGISTRATION_WAIT} s.")
        if now >= pending_deadline:
            run.log(f"First-login registration still pending after {REGISTRATION_WAIT} s.")
            break
        time.sleep(max(0, min(REGISTRATION_POLL, pending_deadline - now)))
    rows = AQUA_ROW.findall(result.stdout)
    check(len(rows) == 1 and rows[0][1] != "?" and ((rows[0][0] == "READY") == (rows[0][2] != "-")),
          f"Cannot verify the console Aqua session (exit {result.returncode}). See {log}")
    state, auto, account, waited = rows[0]
    domain = None
    warnings = []
    pending_uid = None
    gate_frames = False
    if state == "READY":
        user, uid = account.rsplit(":", 1)
        check(user not in LOGIN_WINDOW_USERS and (auto == "-" or user == auto), f"Unexpected console user. See {log}")
        domain = f"gui/{uid}"
        run.log(f"Aqua READY for console user {user} in gui/{uid} after {waited} s.")
        pending_uid = pending_registration_uid(result, uid)
        if pending_uid:
            warnings.append(f"Piano Monitor main-app login item registration still pending for uid {uid} "
                            f"after {REGISTRATION_WAIT} s (ad-hoc signed SMAppService registration, FIXLIST 48); "
                            f"accepted because every required per-user agent is loaded in gui/{uid}")
    elif state == "PENDING":
        target = "manual login" if auto == "-" else f"auto-login user {auto}"
        run.log(f"Aqua PENDING after {waited} s ({target}). Cannot qualify per-user agents.")
    elif frames_stalled(result) and pins and getattr(run, "gui_verified_session", None) == pins[0]:
        # The main GUI gate measured advancing panel frames on this boot moments ago.
        gate_frames = True
        warnings.append(f"Login window DPU frames did not advance during the Aqua check after {wakes} panel "
                        f"wake(s); accepted on the panel scanout the GUI gate verified on this boot")
    check(result.returncode == 0 or pending_uid or gate_frames,
          f"Userland {mode} Aqua verification failed. See {log}")
    check(pending_uid or re.search(r"^piano-userland: --check done: ok ", result.stdout, re.M),
          f"Incomplete userland --check. See {log}")
    if state == "LOGINWINDOW":
        frames = re.findall(r"^PIANO_LOGIN_FRAMES\t(\d+)\t(\d+)$", result.stdout, re.M)
        check(auto == "-" and (gate_frames or (len(frames) == 1 and int(frames[0][1]) > int(frames[0][0]))),
              f"Incomplete manual login window evidence. See {log}")
        if frames and wakes:
            run.log(f"Login window DPU frames advanced after {wakes} panel wake(s).")
    else:
        loaded = re.findall(r"^piano-userland: (\S+): loaded in gui/(\d+)$", result.stdout, re.M)
        # LoginWindow agents stay deferred while a user owns the console (no gui/0 domain).
        deferred = [label for label in DEFERRED_AGENT.findall(result.stdout) if label not in LOGIN_WINDOW_JOBS]
        check(state == "READY" and not deferred
              and ": PENDING " not in result.stdout
              and all(job_uid == ("0" if label in LOGIN_WINDOW_JOBS else uid) for label, job_uid in loaded),
              f"Incomplete userland Aqua verification. See {log}")
    return AquaSession("" if auto == "-" else auto, domain, result.stdout, tuple(warnings), pending_uid)


def qualify_jobs(manifest, session):
    rows, errors = parse_manifest(manifest.splitlines())
    check(not errors, "Invalid qualification manifest")
    # --check emits job rows in manifest order. A label can exist in both system and Aqua.
    jobs = {}
    for _, row in rows.values():
        if row[1] == "daemon" or (row[1] == "agent" and (row[2] == "1" or session.domain is not None)):
            jobs.setdefault(row[9], []).append((row[1], row[2]))
    deferred = {"PENDING no console user session; plist loads at next login",
                "an agent; nobody is logged in: the next login window or login loads it"}
    policy = "piano-passd-policy: PENDING gui/501 absent; check again after login"
    # Later stages register the Monitor's bundled agents at first login.
    # Older stages can have the same files without this registration job.
    bundled = []
    if ("daemon", "1") in jobs.get("com.unixnu.piano-first-login", ()):
        prefix = MONITOR_BUNDLE + "Library/LaunchAgents/"
        for _, row in rows.values():
            if row[1:3] == ["file", "1"]:
                if row[8].startswith(prefix) and row[8].endswith(".plist"):
                    bundled.append(Path(row[8]).stem)
                elif row[8] == MONITOR_BUNDLE + "MacOS/PianoMonitor":
                    bundled.append("PianoMonitor (login item)")
    passd_job = "com.unixnu.piano-passd-policy"
    check_policy = ("agent", "1") in jobs.get(passd_job, ()) or passd_job in bundled
    pending = []
    for line in session.output.splitlines():
        match = re.fullmatch(r"piano-userland: (\S+): (.*)", line)
        if not match or match[1] not in jobs:
            if line == policy and check_policy and session.domain is None:
                pending.append("gui/501/com.apple.passd policy")
            else:
                check(": PENDING " not in line and ": an agent; nobody is logged in:" not in line,
                      f"Unexpected unverified userland item: {line}")
            continue
        label, detail = match.groups()
        kind, on = jobs[label].pop(0)
        if not jobs[label]:
            del jobs[label]
        domain = "system" if kind == "daemon" else (session.domain or "gui/0")
        confirmed = set()
        if label in LOGIN_WINDOW_JOBS and kind == "agent":
            domain = "gui/0"
            # --check's own deferral when launchd has no gui/0 (LoginWindow) domain to load it in.
            confirmed.add(CHECK_DEFERRED_AGENT)
        confirmed.add(f"loaded in {domain}")
        if on == "1":
            confirmed.update(("on in the manifest, turned off by the owner (launchctl disable)",
                              "a run-once job (LaunchOnlyOnce): launchd drops it after its run"))
        else:
            confirmed.add(f"off (launchctl enable {domain}/{label} turns it on)")
        if kind == "agent" and label not in LOGIN_WINDOW_JOBS and session.domain is None:
            # Some stages also check the OSK agent in gui/0. Its user's domain still awaits login.
            check(detail in deferred or detail in confirmed, f"Unexpected agent state: {line}")
            pending.append("gui/UID/" + label)
        else:
            check(detail in confirmed, f"Unverified {domain} job: {line}")
    check(not jobs, "Missing job evidence from userland --check: " + ", ".join(jobs))
    if session.domain is not None:
        return None
    pending.extend("gui/UID/" + label for label in bundled)
    return pending


def at_login_window(run, session, log):
    probe = LOGGED_OUT_SHELL + '\nlogged_out "$1" && echo PIANO_LOGIN_WINDOW'
    command = shlex.join(["/bin/sh", "-c", probe, "pad-login-window", session])
    result = run.remote(command, log, timeout=10)
    return result.returncode == 0 and result.stdout.strip() == "PIANO_LOGIN_WINDOW"


def read_login_secret(path):
    secret = path.read_bytes()
    check(re.fullmatch(rb"[ -~]+(?:\r?\n)?", secret), "Login secret must contain one nonempty line of US keyboard text")
    return secret


def parse_login_snapshot(lines):
    snapshots = [match.groups() for line in lines if (match := re.fullmatch(
        r"PIANO_LOGIN_SNAPSHOT\t([1-9][0-9]*)\t([1-9][0-9]*)\t([0-9]+)\t([0-9]+)", line))]
    return snapshots[0] if len(snapshots) == 1 else None


def log_login_proof(log, lines):
    # remote(sudo=True) suppresses stdout because the transport carries a
    # credential on stdin. Preserve only this helper's non-secret proof grammar.
    safe = re.compile(r"(?:ax_trusted=(?:yes|no)|focus_probe=[a-z0-9-]+(?: ax=-?[0-9]+)?|"
                      r"selected_login_account=yes|focused_password_field=yes|"
                      r"PIANO_LOGIN_(?:SNAPSHOT|FOCUS_PID)\t[0-9\t]+)")
    with log.open("a") as handle:
        for line in lines:
            if safe.fullmatch(line):
                handle.write(line + "\n")


def login_window_snapshot(run, session, log):
    command = shlex.join(["/bin/sh", "-c", LOGIN_SNAPSHOT_SHELL + '\nlogin_snapshot "$1"',
                          "pad-login-snapshot", session])
    result = run.remote(command, log, timeout=15, sudo=True)
    lines = result.stdout.splitlines()
    log_login_proof(log, lines)
    return parse_login_snapshot(lines) if result.returncode == 0 else None


def login_focus(run, session, log, mode, pid="", baseline=None):
    probe = LOGIN_SNAPSHOT_SHELL + r'''
logged_out "$1" || exit 1
current=$(login_pid) || { echo 'focus_probe=loginwindow-process-unavailable'; exit 1; }
case "$current" in ''|0*|*[!0-9]*) echo 'focus_probe=loginwindow-process-ambiguous'; exit 1;; esac
[ -z "$3" ] || [ "$current" = "$3" ] || { echo 'focus_probe=loginwindow-process-changed'; exit 1; }
status=0
/usr/local/libexec/piano-login-readiness "$2" 501 "$current" || status=$?
# AX denial has a separate status. A wrong account, a non-secure field or any
# other failed proof still fails closed rather than selecting the fallback.
[ "$status" -eq 0 ] || [ "$status" -eq 3 ] || exit "$status"
logged_out "$1" && [ "$(login_pid)" = "$current" ] || { echo 'focus_probe=loginwindow-session-changed'; exit 1; }
login_snapshot "$1" || exit $?
printf 'PIANO_LOGIN_FOCUS_PID\t%s\n' "$current"
'''
    command = shlex.join(["/bin/sh", "-c", probe, "pad-login-focus", session, mode, pid])
    result = run.remote(command, log, timeout=15, sudo=True)
    lines = result.stdout.splitlines()
    log_login_proof(log, lines)
    pids = [match[1] for line in lines if (match := re.fullmatch(r"PIANO_LOGIN_FOCUS_PID\t([1-9][0-9]*)", line))]
    proof = ("selected_login_account=yes", "focused_password_field=yes")
    if result.returncode or len(pids) != 1:
        return None
    if all(lines.count(marker) == 1 for marker in proof):
        return pids[0]
    snapshot = parse_login_snapshot(lines)
    ax_unavailable = lines.count("ax_trusted=no") == 1 and lines.count("focus_probe=ax-not-trusted") == 1
    if (ax_unavailable and baseline and snapshot and pids[0] == baseline[0] and
            snapshot[:2] == baseline[:2] and int(snapshot[2]) > int(baseline[2]) and
            int(snapshot[3]) > int(baseline[3])):
        return pids[0]
    return None


def keyboard_login(run, session, log):
    command = [sys.executable, "-B", run.repo / "tooling/native/piano-input.py", "--device", run.args.input_device]

    def send(*args, password=None):
        # Input errors and USB replies can include typed data. Discard both child streams.
        subprocess.run([*command, *args], input=password, stdin=None if password else subprocess.DEVNULL,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, cwd=run.repo, timeout=120, check=True)

    secret = read_login_secret(run.args.login_secret)
    if not at_login_window(run, session, log):
        return False
    baseline = login_window_snapshot(run, session, log)
    if not baseline:
        return False
    send("key", "shift")
    time.sleep(6)
    login_pid = login_focus(run, session, log, "prepare", baseline=baseline)
    if not login_pid:
        return False
    send("key", "cmd+a")
    send("key", "delete")
    time.sleep(1)
    if login_focus(run, session, log, "ready", login_pid, baseline=baseline) != login_pid:
        return False
    send("--delay", "40", "type", "--stdin", "--enter", password=secret)
    return True


def finder_ready(run, session, log, timeout):
    probe = '''[ "$(/usr/sbin/sysctl -n kern.bootsessionuuid)" = "$1" ] &&
        [ "$(/usr/bin/stat -f %u /dev/console)" = 501 ] && /usr/bin/pgrep -x -u 501 Finder >/dev/null'''
    command = shlex.join(["/bin/sh", "-c", probe, "pad-login-ready", session])
    return run.remote(command, log, timeout=timeout).returncode == 0


def login_with_retry(run, session, log):
    for attempt in (1, 2):
        if attempt == 2:
            run.log("Keyboard login unconfirmed. Waiting 20 s before retry.")
            time.sleep(20)
            if finder_ready(run, session, log, 5):
                return True
        run.log(f"Attempting keyboard login ({attempt}/2).")
        try:
            if keyboard_login(run, session, log):
                run.log("HID reports acknowledged after login-window readiness proof. Waiting for console UID 501 and Finder.")
            else:
                run.log(f"Login window or secure field unconfirmed. Password withheld. See {log}.")
        except (ValueError, OSError, subprocess.SubprocessError):
            run.log("Keyboard helper did not complete. Checking the console and Finder.")
        deadline = time.monotonic() + 45
        while (remaining := deadline - time.monotonic()) > 0:
            if finder_ready(run, session, log, min(5, remaining)):
                return True
            time.sleep(max(0, min(2, deadline - time.monotonic())))
    run.log("Keyboard login unconfirmed after two attempts. Per-user qualification awaits login.")
    return False


def desk_login(run, log, timeout=DESK_LOGIN_TIMEOUT):
    """One HID login through tooling/native/desk-login.sh: this installer's SSH transport and the run's input device.

    True when the script proved a new Finder of the login UID on the console (it exits 0 only then). The 12-07 pad1
    install sat 180 s at the login window with --login-secret and --input-device given: the manual script reached only
    the default tablet, so nothing was typed. The secret is handed over as a file (--secret) and goes to
    piano-input.py on stdin, never argv; the script's own output carries nothing of piano-input's, so all of it may
    be logged.
    """
    target = run.resolve_ssh_target(log, time.monotonic() + 10)
    check(target is not None, "No SSH destination for the HID login")
    words = [str(word) for word in (*run.ssh_args, target)]
    # desk-login.sh splits --ssh on whitespace and evaluates nothing: a word that needs quoting cannot go through.
    check(all(re.fullmatch(r"[^\s'\"`\\$]+", word) for word in words),
          "The SSH transport is not whitespace-separated plain words")
    # --now: the Aqua probe is this installer's readiness (uptime, loginwindow and WindowServer up, the console at the
    # window); the script still reads the state itself before typing and proves the Finder afterwards.
    command = ["/bin/bash", str(run.repo / DESK_LOGIN), "--ssh", " ".join(words), "--device", str(run.args.input_device),
               "--secret", str(run.args.login_secret), "--now", "--timeout", str(int(timeout))]
    try:
        result = subprocess.run(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                text=True, errors="replace", cwd=run.repo, env=getattr(run, "env", None),
                                timeout=timeout + DESK_LOGIN_GRACE)
    except subprocess.TimeoutExpired:
        result = subprocess.CompletedProcess(command, 124, "desk-login.sh did not end within its budget\n", "")
    with log.open("a") as handle:
        handle.write(result.stdout or "")
        print(f"[exit {result.returncode}]", file=handle)
    return result.returncode == 0


def required_agents_loaded(manifest, session):
    """Every enabled per-user agent of the manifest reports "loaded in" the console domain,
    and every job row of the --check output belongs to the manifest."""
    rows, errors = parse_manifest(manifest.splitlines())
    check(not errors, "Invalid qualification manifest")
    labels = {row[9] for _, row in rows.values() if row[1] in ("daemon", "agent")}
    required = {row[9] for _, row in rows.values()
                if row[1] == "agent" and row[2] == "1" and row[9] not in LOGIN_WINDOW_JOBS}
    lines = re.findall(r"^piano-userland: ([A-Za-z0-9][\w.-]*): (.*)$", session.output, re.M)
    reported = {label for label, _ in lines}
    loaded = {label for label, detail in lines if detail == f"loaded in {session.domain}"}
    return session.domain is not None and reported <= labels and required <= loaded


def record_warning(run, log, message):
    run.log(f"WARNING: {message}")
    with log.open("a") as handle:
        print(f"[warning] {message}", file=handle)
    folder = getattr(run, "run", None)
    if isinstance(folder, Path) and folder.is_dir():
        with (folder / "warnings.log").open("a") as handle:
            print(f"{time.strftime('%H:%M:%S')} {log.parent.name}: {message}", file=handle)


def qualify_session(run, manifest, session, log):
    if session.registration_pending_uid is not None:
        check(required_agents_loaded(manifest, session),
              "Userland Aqua verification failed: Piano Monitor registration pending and a required per-user "
              f"agent is not loaded in {session.domain}. See {log}")
    pending = qualify_jobs(manifest, session)
    for label in sorted(set(DEFERRED_AGENT.findall(session.output)) & LOGIN_WINDOW_JOBS):
        run.log(f"{label}: deferred by --check (no LoginWindow gui/0 domain); the next login window loads it.")
    for message in session.warnings:
        record_warning(run, log, message)
    return pending


def check_agents(run, manifest, checksums, identity, log, *, mode="check", try_login=False):
    sums, _, errors = parse_checksums(checksums)
    check(not errors and sums.get("manifest.tsv") == manifest_checksum(manifest) and "install.sh" in sums,
          "Cannot verify the saved stage manifest and installer checksums")
    pins = (identity.session, sums["install.sh"], sums["manifest.tsv"])
    if run.args.login_secret and mode == "check":
        mode = "manual"
    session = aqua_session(run, log, mode, *pins)
    pending = qualify_session(run, manifest, session, log)
    if pending is not None and try_login and login_with_retry(run, identity.session, log):
        run.ensure_keep_awake(log)
        session = aqua_session(run, log, "after-login", *pins)
        pending = qualify_session(run, manifest, session, log)
    if pending is None:
        run.log("Userland --check passed in the console user's Aqua session"
                + (" with warnings." if session.warnings else "."))
    elif not run.args.login_secret:
        run.log("Keyboard login not requested.")
    return pending


def check_deployed_agents(run, root, identity, log, *, mode="check", try_login=False):
    return check_agents(run, (root / "manifest.tsv").read_text(), (root / "SHA256SUMS").read_text(), identity, log,
                        mode=mode, try_login=try_login)


# The active installer takes this same lock. Check the new stage before swapping it.
# SSH can become ready while the boot-time installer still holds the lock.
APPLY = r'''
set -eu
exec 2>&1
umask 077
trap '' HUP
in=$1
want=$2
manifest_sha=$3
sums_sha=$4
mode=${5:-deploy}
preserve_on_error=${6:-0}
export PAD_INSTALL_AUTO_USER=${7:-}
want_installer=${8:-}
state=/private/var/db/piano-userland
''' + STAGE_SHELL + r'''
bindfs_snapshot() {
    while IFS= read -r path; do
        safe_parents "$path"
        if [ -e "$path" ] || [ -L "$path" ]; then
            /usr/bin/stat -f '%d:%i:%p:%u:%g' "$path"
            if [ -f "$path" ] && [ ! -L "$path" ]; then
                sum "$path"
            fi
        else
            printf 'absent\n'
        fi
    done < "$work/bindfs-paths"
}
safe_parents "$s"
safe_parents "$state/install.lock"
test -d "$s" && test ! -L "$s" && test ! -L "$state/install.lock"
mkdir -p "$state"
exec 9>> "$state/install.lock"
echo "Waiting up to 120 seconds for the userland installer lock: $state/install.lock"
/usr/bin/lockf -s -t 120 9 || {
    rc=$?
    if [ "$rc" -eq 75 ]; then
        echo "Timed out waiting for the userland installer lock: $state/install.lock"
    else
        echo "Cannot acquire the userland installer lock (exit $rc): $state/install.lock"
    fi
    exit "$rc"
}
stage_file "$s/manifest.tsv" && stage_file "$s/SHA256SUMS" &&
    test "$(sum "$s/manifest.tsv")" = "$manifest_sha" &&
    test "$(sum "$s/SHA256SUMS")" = "$sums_sha" ||
    { echo 'Installed manifest.tsv or SHA256SUMS changed since it was read'; exit 1; }
if [ "$mode" = deploy ]; then
    (cd "$s" && /usr/bin/shasum -a 256 -c --quiet SHA256SUMS)
fi
work=$(/usr/bin/mktemp -d "${s%/*}/.pad-install.XXXXXXXX")
saved=$(/usr/bin/mktemp -d "${s%/*}/userland-rollback.XXXXXXXX")
cleanup() {
    rc=$?
    trap - EXIT
    if [ "$rc" -ne 0 ] && [ -d "$saved/stage" ]; then
        if [ ! -d "$s" ]; then
            # The stage swap stopped between renames. The live installer has not run.
            /bin/mv "$saved/stage" "$s" || exit "$rc"
        elif [ "$preserve_on_error" = 1 ]; then
            # Reapplying the previous stage can replace code trusted by the running ESP.
            echo "Keeping the verified release stage and live files for the running ESP after a deployment error"
        else
            /bin/mv "$s" "$saved/failed-stage" || exit "$rc"
            /bin/cp -pR "$saved/stage" "$work/restore" && /bin/mv "$work/restore" "$s" || exit "$rc"
            if [ "$mode" = deploy ]; then
                PIANO_USERLAND_LOCK_HELD="$state/install.lock" /bin/sh "$s/install.sh" --live || true
            fi
            while IFS= read -r dest; do
                original="$saved/live$dest"
                if [ -f "$original" ] || [ -L "$original" ]; then
                    safe_parents "$dest" || exit "$rc"
                    tmp=$(/usr/bin/mktemp "$dest.tmp.XXXXXXXX") || exit "$rc"
                    /bin/rm -f "$tmp" &&
                        /bin/cp -pPR "$original" "$tmp" && /bin/mv -fh "$tmp" "$dest" || exit "$rc"
                fi
            done < "$work/upload/destinations"
            if [ -f "$saved/live-absent" ]; then
                while IFS= read -r dest; do
                    safe_parents "$dest" && /bin/rm -f "$dest" || exit "$rc"
                done < "$saved/live-absent"
            fi
        fi
    fi
    /bin/rm -rf "$work"
    echo "Userland rollback folder: $saved"
    exit "$rc"
}
trap cleanup EXIT
trap 'exit 1' INT TERM
/bin/cp "$in" "$work/update.tar"
test "$(sum "$work/update.tar")" = "$want"
mkdir "$work/upload"
/usr/bin/tar -xf "$work/update.tar" -C "$work/upload"
if [ "$mode" = repair ]; then
    test ! -s "$work/upload/updates.tsv" && test ! -s "$work/upload/destinations" ||
        { echo 'Metadata repair archive contains payload updates'; exit 1; }
    while IFS= read -r line; do
        name=${line#*  }
        stage_file "$s/$name" || { echo "Userland stage file changed since the preview: $name"; exit 1; }
    done < "$work/upload/SHA256SUMS"
fi
# Snapshot live files independently of the existing installer's receipt.
while IFS= read -r dest; do
    safe_parents "$dest"
    if [ -L "$dest" ] || [ -f "$dest" ]; then
        original="$saved/live$dest"
        mkdir -p "${original%/*}"
        /bin/cp -pPR "$dest" "$original"
    else
        test ! -e "$dest"
        printf '%s\n' "$dest" >> "$saved/live-absent"
    fi
done < "$work/upload/destinations"
/bin/cp -pR "$s" "$work/staged"
tab=$(printf '\t')
if [ -f "$work/upload/stage-discards.tsv" ]; then
    test "$mode" = deploy
    while IFS="$tab" read -r rel sha; do
        case "$rel" in files/*) ;; *) exit 1 ;; esac
        case "/$rel/" in */../*|*/./*|*//*) exit 1 ;; esac
        retired="$work/staged/$rel"
        stage_file "$retired" && test "$(sum "$retired")" = "$sha"
        /bin/rm "$retired"
        parent=${retired%/*}
        while [ "$parent" != "$work/staged/files" ]; do
            /bin/rmdir "$parent" 2>/dev/null || break
            parent=${parent%/*}
        done
    done < "$work/upload/stage-discards.tsv"
fi
if [ -f "$work/upload/removals.tsv" ]; then
    test "$mode" = deploy
    while IFS="$tab" read -r rel dest sha; do
        test "$rel" = "files/pad-install$dest"
        retired="$work/staged/$rel"
        safe_parents "$retired" && safe_parents "$dest"
        for file in "$retired" "$dest"; do
            if [ -e "$file" ] || [ -L "$file" ]; then
                test -f "$file" && test ! -L "$file" && test "$(sum "$file")" = "$sha"
            fi
        done
        /bin/rm -f "$retired"
        parent=${retired%/*}
        while [ "$parent" != "$work/staged/files" ]; do
            /bin/rmdir "$parent" 2>/dev/null || break
            parent=${parent%/*}
        done
    done < "$work/upload/removals.tsv"
fi
while IFS="$tab" read -r rel file_mode owner dest sha; do
    to="$work/staged/$rel"
    safe_parents "$to"
    test ! -d "$to"
    (umask 022; mkdir -p "${to%/*}")
    tmp=$(/usr/bin/mktemp "$to.tmp.XXXXXXXX")
    /bin/cp "$work/upload/$rel" "$tmp"
    /usr/sbin/chown "$owner" "$tmp"
    /bin/chmod "$file_mode" "$tmp"
    /bin/mv -fh "$tmp" "$to"
done < "$work/upload/updates.tsv"
for name in manifest.tsv SHA256SUMS; do
    tmp=$(/usr/bin/mktemp "$work/staged/$name.tmp.XXXXXXXX")
    /usr/bin/install -o root -g wheel -m 0644 "$work/upload/$name" "$tmp"
    /bin/mv -fh "$tmp" "$work/staged/$name"
done
(cd "$work/staged" && /usr/bin/shasum -a 256 -c --quiet SHA256SUMS)
if [ "$mode" = deploy ]; then
    live="$s/install.sh"
    candidate="$work/staged/install.sh"
    export PAD_INSTALL_LEGACY_LIVE=1
    if [ -f "$work/upload/live-install.sh" ]; then
        live="$work/upload/live-install.sh"
        candidate="$live"
    fi
    stage_file "$candidate"
    installer_sha=$(sum "$candidate")
    [ -z "$want_installer" ] || test "$installer_sha" = "$want_installer" || {
        echo 'Live installer SHA-256 differs from the planned script'; exit 1;
    }
    if [ "$candidate" = "$work/upload/live-install.sh" ]; then
        case "$installer_sha" in
            ''' + LIVE_SCRIPT_SHA + r''') PAD_INSTALL_LEGACY_LIVE=0;;
            ''' + RELEASE_SCRIPT_SHA + r''') ;;
            *) echo 'Unrecognized live installer'; exit 1;;
        esac
    fi
    # The installed script treats console UID 0 as no GUI session. At the login
    # window _windowserver can own the console with no usable gui/88 domain.
    # Apply that same deferral to the console UID lookup in this invocation only.
    /bin/mkdir "$work/bin"
    /bin/cat > "$work/bin/stat" <<'PAD_INSTALL_STAT'
#!/bin/sh
if [ "$#" = 3 ] && [ "$1" = -f ] && [ "$2" = %u ] && [ "$3" = /dev/console ]; then
    account=$(/usr/bin/stat -f '%Su:%u' "$3") || exit 1
    owner=${account%:*}
    uid=${account##*:}
    case "$owner" in
        ''' + "|".join(LOGIN_WINDOW_USERS) + r''') printf '0\n'; exit 0 ;;
    esac
    if [ -n "$PAD_INSTALL_AUTO_USER" ] && [ "$owner" != "$PAD_INSTALL_AUTO_USER" ]; then
        printf '0\n'; exit 0
    fi
    # Keep other stage versions' own installers. Expose their normal no-login
    # path only when launchd confirms the GUI domain is absent.
    if [ "$PAD_INSTALL_LEGACY_LIVE" = 1 ]; then
        detail=$(LC_ALL=C launchctl print "gui/$uid" 2>&1 >/dev/null) || {
            case "$?:$detail" in
                112:*|125:*|*"Could not find domain for user gui:"*|*"Could not print domain: 125:"*) printf '0\n'; exit 0;;
            esac
        }
    fi
    printf '%s\n' "$uid"; exit 0
fi
exec /usr/bin/stat "$@"
PAD_INSTALL_STAT
    /bin/chmod 0700 "$work/bin/stat"

    # The stage installer can repair unchanged manifest rows and retire rows
    # from its receipt. Include those paths as well as explicit updates.
    receipt=/dev/null
    if [ -f "$state/receipt.tsv" ]; then receipt="$state/receipt.tsv"; fi
    /usr/bin/awk -F '\t' -v sources=''' + shlex.quote(" ".join(BINDFS_SOURCES)) + r''' '
        BEGIN { n = split(sources, roots, " ") }
        FILENAME == ARGV[1] { dest = $0 }
        FILENAME != ARGV[1] { if (NF != 10 || $1 ~ /^#/) next; dest = $9 }
        !seen[dest]++ {
            for (i = 1; i <= n; i++)
                if (index(dest, roots[i]) == 1) { print dest; break }
        }
    ' "$work/upload/destinations" "$s/manifest.tsv" "$work/staged/manifest.tsv" "$receipt" > "$work/bindfs-paths"
    refresh=0
    dirty="$state/bindfs-refresh-boot"
    test ! -L "$dirty"
    if [ -e "$dirty" ]; then test -f "$dirty"; fi
    boot=$(/usr/sbin/sysctl -n kern.bootsessionuuid)
    test -n "$boot"
    if [ -f "$dirty" ] && [ "$(/bin/cat "$dirty")" = "$boot" ]; then
        refresh=1
    elif [ -s "$work/bindfs-paths" ]; then
        bindfs_snapshot > "$work/bindfs-before"
        # Record uncertainty before the live write so a retry on this boot
        # also refreshes the views if the apply is interrupted.
        marker=$(/usr/bin/mktemp "$dirty.XXXXXXXX")
        printf '%s\n' "$boot" > "$marker"
        /bin/mv -fh "$marker" "$dirty"
    fi
fi
/bin/mv "$s" "$saved/stage"
/bin/mv "$work/staged" "$s"
if [ "$mode" = deploy ]; then
    printf 'PIANO_DEPLOY_INSTALLER_SHA256\t%s\n' "$installer_sha"
    PATH="$work/bin:$PATH" PIANO_USERLAND_LOCK_HELD="$state/install.lock" PIANO_USERLAND_STAGE="$s" /bin/sh "$live" --live
    while IFS="$tab" read -r rel file_mode owner dest sha; do
        test -f "$dest" && test ! -L "$dest" && test "$(sum "$dest")" = "$sha"
        test "$(/usr/bin/stat -f '%Su:%Sg 0%Lp' "$dest")" = "$owner $file_mode"
    done < "$work/upload/updates.tsv"
    if [ -f "$work/upload/removals.tsv" ]; then
        while IFS="$tab" read -r rel dest sha; do
            safe_parents "$dest"
            if [ -e "$dest" ] || [ -L "$dest" ]; then
                test -f "$dest" && test ! -L "$dest" && test "$(sum "$dest")" = "$sha"
                /bin/rm "$dest"
            fi
            test ! -e "$dest" && test ! -L "$dest" && test ! -e "$s/$rel" && test ! -L "$s/$rel"
        done < "$work/upload/removals.tsv"
    fi
    if [ -f "$work/upload/retired-destinations" ]; then
        while IFS= read -r dest; do
            safe_parents "$dest" && test ! -e "$dest" && test ! -L "$dest" ||
                { echo "Retired launch item still present: $dest"; exit 1; }
        done < "$work/upload/retired-destinations"
    fi
    if [ "$refresh" = 0 ] && [ -s "$work/bindfs-paths" ]; then
        bindfs_snapshot > "$work/bindfs-after"
        if /usr/bin/cmp -s "$work/bindfs-before" "$work/bindfs-after"; then
            /bin/rm -f "$dirty"
        else
            refresh=1
        fi
    fi
    printf 'PIANO_BINDFS_REFRESH_REQUIRED\t%s\n' "$refresh"
    if verified_at=$(/bin/date +%s); then
        printf 'PIANO_DEPLOY_VERIFIED_AT\t%s\n' "$verified_at"
    fi
fi
'''


def read_stage(run, root):
    log = root / "ssh.log"
    metadata = []
    for name in ("manifest.tsv", "SHA256SUMS"):
        result = run.remote(f"/bin/cat {STAGE}/{name}", log)
        check(result.returncode == 0, f"Cannot read installed userland {name}")
        metadata.append(result.stdout)
        (root / f"before-{name}").write_text(result.stdout)
    return metadata


def upload_stage(run, root, metadata, manifest, sums, updates, destinations, mode, *, preserve_on_error=False,
                 auto_user="", boot_session="", removals=(), stage_discards=(), retired_destinations=()):
    log = root / "ssh.log"
    (root / "manifest.tsv").write_text(manifest)
    (root / "SHA256SUMS").write_text(sums)
    (root / "updates.tsv").write_text("".join(
        f"{name}\t{file.mode}\t{file.owner}\t{file.dest}\t{file.sha}\n" for name, file in updates.items()))
    # The stage swap already snapshots and restores install.sh with its checksums.
    (root / "destinations").write_text("".join(dest + "\n" for dest in destinations if dest != STAGE_INSTALLER))
    archive = root / "deployment.tar"
    installer_sha = ""
    live = None
    if mode == "deploy":
        installer_sha = parse_checksums(sums)[0]["install.sh"]
        sources = ()
        if installer_sha in LIVE_SCRIPT_BASES:
            sources = (Path(__file__).with_name("tablet") / "install.sh",)
            installer_sha = LIVE_SCRIPT_SHA
        elif installer_sha == RELEASE_SCRIPT_BASE:
            release_script = Path("tooling/userland/install.sh")
            sources = (Path(__file__).with_name("tablet") / "install-release.sh",
                       Path(__file__).resolve().parents[1] / release_script, run.repo / release_script)
            installer_sha = RELEASE_SCRIPT_SHA
        if sources:
            live = next((path for path in sources if path.is_file() and not path.is_symlink()
                         and sum_file(path) == installer_sha), None)
            check(live is not None, f"Missing live installer with SHA-256 {installer_sha}: "
                  + ", ".join(str(path) for path in sources))
    with tarfile.open(archive, "w") as bundle:
        if live is not None:
            bundle.add(live, arcname="live-install.sh")
        for name in ("manifest.tsv", "SHA256SUMS", "updates.tsv", "destinations"):
            bundle.add(root / name, arcname=name)
        if removals:
            retired = root / "removals.tsv"
            retired.write_text("".join(f"{item.staged}\t{item.dest}\t{item.sha}\n" for item in removals))
            bundle.add(retired, arcname=retired.name)
        if stage_discards:
            discards = root / "stage-discards.tsv"
            discards.write_text("".join(f"{rel}\t{sha}\n" for rel, sha in stage_discards))
            bundle.add(discards, arcname=discards.name)
        if retired_destinations:
            retired_live = root / "retired-destinations"
            retired_live.write_text("".join(dest + "\n" for dest in retired_destinations))
            bundle.add(retired_live, arcname=retired_live.name)
        for name, file in updates.items():
            bundle.add(file.source, arcname=name)
    result = run.remote("umask 077; /usr/bin/mktemp -d /private/var/tmp/pad-install.XXXXXXXX", log)
    upload = result.stdout.strip()
    check(result.returncode == 0 and re.fullmatch(r"/private/var/tmp/pad-install\.[A-Za-z0-9]+", upload),
          "Cannot allocate tablet upload directory")
    clean = True
    try:
        remote_tar = upload + "/deployment.tar"
        with archive.open("rb") as source:
            result = run.remote(f"/bin/cat > {shlex.quote(remote_tar)}", log, timeout=300, source=source)
        check(result.returncode == 0, "Userland upload failed")
        hashes = [manifest_checksum(data) for data in metadata]
        # Upload can outlast the sampled session. Pin the boot again in the
        # process that will acquire the stage lock and apply the archive.
        script = APPLY
        if boot_session:
            script = ('[ "$(/usr/sbin/sysctl -n kern.bootsessionuuid)" = ' + shlex.quote(boot_session)
                      + ' ] || { echo "Boot changed before userland application" >&2; exit 1; }\n' + script)
        action = shlex.join(["/bin/sh", "-c", script, "pad-install", remote_tar, sum_file(archive), *hashes, mode,
                             str(int(preserve_on_error)), auto_user, installer_sha])
        result = run.remote(f"{action} > {shlex.quote(upload + '/apply.log')}", log, timeout=600, sudo=True)
        clean = result.returncode not in (124, 255)
        evidence = run.remote(f"/bin/cat {shlex.quote(upload + '/apply.log')}", log)
        for line in evidence.stdout.splitlines():
            if line.startswith("piano-userland: ") and ": PENDING " in line:
                run.log(line)
            elif line.startswith("piano-userland: ") and ": an agent; nobody is logged in:" in line:
                label = line.split(": an agent;", 1)[0]
                run.log(f"{label}: PENDING no console user session; plist loads at next login")
        check(result.returncode == 0, f"Userland {mode} failed. See {log} for details.")
        return evidence.stdout if evidence.returncode == 0 else ""
    finally:
        if clean:
            run.remote(f"/bin/rm -f {shlex.quote(upload + '/deployment.tar')} {shlex.quote(upload + '/apply.log')}; "
                       f"/bin/rmdir {shlex.quote(upload)}", log)
        else:
            run.log(f"Userland SSH completion was uncertain. Tablet upload and apply log kept at {upload}.")


def bindfs_refresh_required(evidence):
    # Older or incomplete deployment evidence cannot establish that the views
    # are fresh. The existing post-deploy reboot still qualifies them.
    return re.findall(r"^PIANO_BINDFS_REFRESH_REQUIRED\t([01])$", evidence, re.MULTILINE) != ["0"]


def deploy(run, changes, *, root=None, preserve_on_error=False, boot_session="", stage_plan=None, login=None):
    if root is None:
        root = run.run / "userland"
    root.mkdir()
    run.log("Checking the console Aqua session before live deployment (45 s minimum uptime, retry up to 180 s).")
    # login: optional callable that types the HID login when the console sits at the login window.
    session = aqua_session(run, root / "aqua.log", "deploy", boot_session, login=login)
    metadata = read_stage(run, root)
    if stage_plan:
        manifest, sums, updates, snapshots, discards, retired = stage_plan(metadata, changes)
        removals = []
    else:
        manifest, sums, updates = merge_stage(*metadata, changes)
        removals = [file for file in changes.values() if isinstance(file, Removal)]
        snapshots = [file.dest for file in changes.values()]
        discards, retired = (), ()
    evidence = upload_stage(run, root, metadata, manifest, sums, updates, snapshots, "deploy",
                            preserve_on_error=preserve_on_error and not removals,
                            auto_user=session.auto_user, boot_session=boot_session, removals=removals,
                            stage_discards=discards, retired_destinations=retired)
    run.log(f"Userland deployment verified for {len(changes)} files. Rollback path in {root / 'ssh.log'}.")
    verified_at = re.findall(r"^PIANO_DEPLOY_VERIFIED_AT\t([0-9]+)$", evidence, re.MULTILINE)
    return (int(verified_at[0]) if len(verified_at) == 1 else None, bindfs_refresh_required(evidence))


def repair_stage(manifest, sums, changes, hash_files):
    """Use staged bytes and the release to reconcile existing rows without replacing payloads."""
    old, _, problems = parse_checksums(sums)
    lines = manifest.splitlines()
    by_dest, row_problems = parse_manifest(lines)
    problems.extend(row_problems)
    check(not problems, "Cannot repair ambiguous installed userland metadata\n" + "\n".join(problems))

    staged_names = {row[7] for _, row in by_dest.values()}
    names = set(old) | staged_names | {"install.sh", "manifest.tsv", "SHA256SUMS"}
    actual = hash_files(sorted(names))
    check(actual.keys() == names, "Incomplete userland stage checksums")
    check(actual["manifest.tsv"] == manifest_checksum(manifest) and actual["SHA256SUMS"] == manifest_checksum(sums),
          "Installed manifest.tsv or SHA256SUMS changed while reading the stage")
    del actual["SHA256SUMS"]
    installer = changes.get(STAGE_INSTALLER)
    for name in sorted(names - staged_names - {"manifest.tsv", "SHA256SUMS"}):
        release_installer = name == "install.sh" and installer and actual[name] == installer.sha
        if actual[name] != old.get(name) and not release_installer:
            problems.append(f"Unverified stage file {name}: SHA256SUMS records {old.get(name, 'no digest')}, "
                            f"actual {actual[name]}")

    changed_rows = []
    pending = []
    for key, (index, row) in by_dest.items():
        sha, rel, dest = row[6:9]
        value = actual[rel]
        file = changes.get(key)
        if file and row[1] == "link":
            problems.append(f"manifest.tsv:{index + 1} ({dest}): deployment.tsv would replace a managed link")
        elif file and value == file.sha:
            owner, group = file.owner.split(":")
            fields = [file.mode, owner, group, value]
            if row[3:7] != fields:
                changed_rows.append(f"manifest.tsv:{index + 1} ({dest}): "
                                    f"{row[3]} {row[4]}:{row[5]} {sha} -> {file.mode} {file.owner} {value}")
                row[3:7] = fields
                lines[index] = "\t".join(row)
        elif value != sha or old.get(rel, sha) != sha:
            problems.append(f"manifest.tsv:{index + 1} ({dest}, staged {rel}): "
                            f"actual SHA-256 {value}, manifest {sha}, SHA256SUMS {old.get(rel, 'missing')}, "
                            f"deployment.tsv {file.sha if file else 'no matching destination'}")
        elif file:
            pending.append(f"{dest}: staged SHA-256 {value}, deployment.tsv {file.sha}")
    pending.extend(f"{file.dest}: no installed manifest row" for key, file in changes.items()
                   if key not in by_dest and key != STAGE_INSTALLER)
    if installer and actual["install.sh"] != installer.sha:
        pending.append(f"{STAGE_INSTALLER}: staged SHA-256 {actual['install.sh']}, deployment.tsv {installer.sha}")
    check(not problems, "Cannot safely repair installed userland metadata\n" + "\n".join(problems))

    updated_manifest = "\n".join(lines) + "\n" if changed_rows else manifest
    actual["manifest.tsv"] = manifest_checksum(updated_manifest)
    updated_sums = checksum_text(actual)
    changed_sums = [
        f"SHA256SUMS ({name}): {old.get(name, 'missing')} -> {sha}"
        for name, sha in sorted(actual.items()) if old.get(name) != sha
    ]
    if updated_sums != sums and not changed_sums:
        changed_sums.append("SHA256SUMS: normalize checksum row order and formatting")
    return updated_manifest, updated_sums, changed_rows + changed_sums + [
        f"Pending regular deployment for {note}" for note in pending
    ]


def repair_metadata(run, changes, apply):
    root = run.run / "userland"
    root.mkdir()
    metadata = read_stage(run, root)
    log = root / "ssh.log"

    def hash_files(names):
        action = shlex.join(["/bin/sh", "-c", HASH_STAGE, "pad-install-hash", *names])
        result = run.remote(action, log, timeout=300)
        if result.returncode:
            details = [line for line in result.stdout.splitlines() if line.startswith("Cannot hash userland stage file ")]
            raise ValueError("Cannot read hashes from the installed userland stage. "
                             f"See {log}.\n" + "\n".join(details))
        # This scan also hashes SHA256SUMS to bind the preview to the snapshot.
        values, _, problems = parse_checksums(result.stdout, include_self=True)
        check(not problems, "Invalid userland stage scan\n" + "\n".join(problems))
        return values

    manifest, sums, preview = repair_stage(*metadata, changes, hash_files)
    (root / "manifest.tsv").write_text(manifest)
    (root / "SHA256SUMS").write_text(sums)
    run.log(f"Userland metadata repair dry run. Proposed files in {root}.")
    for line in preview:
        run.log(line)
    if [manifest, sums] == metadata:
        run.log("Installed userland metadata is already consistent.")
    elif not apply:
        run.log("Preview complete.")
    else:
        upload_stage(run, root, metadata, manifest, sums, {}, (), "repair")
        run.log(f"Userland metadata repair verified. Rollback path in {log}.")
