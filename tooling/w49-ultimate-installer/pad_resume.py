"""Read durable installer checkpoints and the receipts left by older releases."""

import json
import os
from pathlib import Path
import re

from pad_gui_alive import BootIdentity
from pad_userland import check, sum_file


def save(path, data):
    temporary = path.with_suffix(".tmp")
    with temporary.open("w") as stream:
        json.dump(data, stream, indent=2)
        stream.write("\n")
        stream.flush()
        os.fsync(stream.fileno())
    temporary.replace(path)


def text(path):
    return path.read_text() if path.is_file() else ""


def last_esp_receipt(runs, pad, sha_pattern):
    write_started = re.compile(r"^\d\d:\d\d:\d\d (?:ESP_WRITE_STARTED$|  write |WRITE FAILED )", re.M)
    for run in sorted(runs.glob(f"????????-??????-{pad}-*"), reverse=True):
        if not run.is_dir():
            continue
        try:
            rollback = re.search(r"^\d\d:\d\d:\d\d ESP rollback readback verified: (" + sha_pattern + r")$",
                                 text(run / "run.log"), re.M)
            if rollback:
                return rollback[1], run / "run.log"
            rollback_log = text(run / "esp-rollback.log")
            restored = re.search(r"^\d\d:\d\d:\d\d ESP_ROLLBACK_OK (" + sha_pattern + r")$", rollback_log, re.M)
            if restored:
                return restored[1], run / "esp-rollback.log"
            if write_started.search(rollback_log):
                return None
            write_log = text(run / "esp-install.log")
            written = re.search(r"^\d\d:\d\d:\d\d ESP_WRITE_OK new=(" + sha_pattern + r") backup=", write_log, re.M)
            if written:
                return written[1], run / "esp-install.log"
            if write_started.search(write_log):
                # An unverified write may have invalidated older receipts.
                return None
            for name in ("install-complete.json", "rollback.json"):
                path = run / name
                if path.is_file():
                    receipt = json.loads(path.read_text())
                    if receipt.get("pad", pad) == pad and re.fullmatch(sha_pattern, receipt.get("sha", "")):
                        return receipt["sha"], path
        except (OSError, ValueError, TypeError, AttributeError):
            return None
    return None


def configuration(original, image, pad, attempts, stage):
    intent = original / "install-intent.json"
    if intent.exists():
        config = json.loads(intent.read_text())
        check(config["pad"] == pad and config["image"] == str(image), "Install intent differs from ESP receipt")
        return config

    # Legacy runs recorded their release launcher and payload in the build.
    release = image.parent / "install-commands.json"
    latest = attempts[max(attempts)] if attempts else original
    checkpoint = latest / "resume.json"
    pinned = json.loads(checkpoint.read_text()) if checkpoint.exists() else {}
    if not release.exists() and pinned and stage:
        # The first resume implementation recorded the actual launcher and gate
        # after deployment, including for direct installs with no release CLI.
        return {"python": pinned["python"], "panel": pinned["panel"], "boots": 2, "userland": None,
                "manifest_matches": True, "once_android": False}
    commands = json.loads(release.read_text())

    def option(argv, key, default=None):
        if key not in argv:
            return default
        check(argv.count(key) == 1 and argv.index(key) + 1 < len(argv), f"Invalid install option {key}")
        return argv[argv.index(key) + 1]

    candidates = [argv for argv in commands["commands"]
                  if option(argv, "--pad") == pad and option(argv, "--esp") == str(image.parent)]
    # Some releases list several acceptable predecessor ESPs. Require their
    # continuation options to agree; the pre-write --expect-record is spent.
    options = {(option(argv, "--userland"), int(option(argv, "--boots", 1)),
                "--once-android" in argv, "--check-pad2-panel" in argv) for argv in candidates}
    check(len(options) == 1, "Missing or ambiguous release install command")
    userland, boots, android, panel = options.pop()
    return {"python": pinned.get("python", commands["environment"].get("PAD_INSTALL_PYTHON", "")),
            "panel": pinned.get("panel", panel), "boots": boots, "userland": userland, "once_android": android,
            "manifest_matches": " Pre-write userland manifest matches\n" in text(original / "run.log")}


def esp_receipt(original, pad, sha_pattern):
    path = original / "rollback.json"
    intent = original / "install-intent.json"
    plan = json.loads((path if path.exists() else intent).read_text())
    check(plan["pad"] == pad and re.fullmatch(sha_pattern, plan["sha"]), "Invalid ESP receipt for the selected unit")
    writer = text(original / "esp-install.stdout")
    # The writer flushes its own receipt before the parent collects stdout.
    if writer.splitlines()[-1:] != ["[exit 0]"] and intent.exists():
        writer = text(original / "esp-install.log")
    else:
        check(writer.splitlines()[-1:] == ["[exit 0]"], "Missing verified ESP write")
    matches = re.findall(r"^(?:\d\d:\d\d:\d\d )?ESP_WRITE_OK new=(" + sha_pattern + r") backup=(.+) backup_sha=("
                         + sha_pattern + r")$", writer, re.M)
    check(len(matches) == 1 and matches[0][0] == plan["sha"], "Missing verified ESP write")
    _, backup, backup_sha = matches[0]
    if path.exists():
        check((backup, backup_sha) == (plan["backup"], plan["backup_sha"]), "Missing verified ESP write")
    else:
        check(Path(backup).parent == Path(plan["image"]).parent / f"backup-before-{original.name}"
              and sum_file(Path(backup)) == backup_sha, "Missing verified ESP backup")
        plan = {key: plan[key] for key in ("pad", "image", "sha")}
        plan.update(backup=backup, backup_sha=backup_sha)
        save(path, plan)
    return plan


def boot_identity(folder, sha, uuid, previous=None):
    if folder is None:
        return None
    receipt = folder / "resume.json"
    if receipt.is_file():
        row = json.loads(receipt.read_text())
        check(row["sha"] == sha and uuid.fullmatch(row["session"]) and type(row["epoch"]) is int and row["epoch"] > 0,
              "Invalid qualification receipt")
        identity = BootIdentity(row["session"], row["epoch"])
        check(identity != previous, "Qualification receipt repeats the previous boot session")
        return identity
    matches = set(re.findall(r"^\{ sec = ([0-9]+), usec = [0-9]+ \}[^\n]*\n(" + uuid.pattern
                             + r")\n\[exit 0\]$", text(folder / "ssh.log"), re.M))
    if previous:
        # Polling a reboot can record the preceding session before the new one.
        matches = {(epoch, session) for epoch, session in matches if session != previous.session}
    check(len(matches) <= 1, "Missing or ambiguous stopped boot identity")
    return next((BootIdentity(session, int(epoch)) for epoch, session in matches), None)


def boot_attempts(original):
    latest = {}
    for folder in original.glob("boot-*"):
        m = re.fullmatch(r"boot-([0-9]{2,})(?:-retry-([1-9][0-9]*))?", folder.name)
        check(m and folder.is_dir() and int(m[1]) > 0, f"Unexpected boot evidence: {folder}")
        number, attempt = int(m[1]), int(m[2] or 0)
        if number not in latest or attempt > latest[number][0]:
            latest[number] = (attempt, folder)
    check(sorted(latest) == list(range(1, max(latest, default=0) + 1)), "Missing intermediate boot evidence")
    return {n: value[1] for n, value in latest.items()}


def deployment_stages(original):
    return [original / "userland", *original.glob("boot-01-retry-*/userland")]


def deployed_stage(original, sha):
    receipt = original / "deployed.json"
    if receipt.exists():
        row = json.loads(receipt.read_text())
        check(row["sha"] == sha and re.fullmatch(r"(?:boot-01-retry-[1-9][0-9]*/)?userland", row["stage"]),
              "Invalid userland deployment receipt")
        return original / row["stage"]
    # A remote apply marker is written after live file/mode/owner checks.
    # A partial archive or a pre-deployment manifest alone proves no deployment.
    verified = [root for root in deployment_stages(original) if re.search(
        r"^PIANO_DEPLOY_VERIFIED_AT\t[0-9]+$", text(root / "ssh.log"), re.M)]
    check(len(verified) <= 1, "Ambiguous verified userland deployment")
    host = re.search(r"^\d\d:\d\d:\d\d Userland deployment verified for [1-9][0-9]* files\.", text(original / "run.log"), re.M)
    check(not host or verified, "Missing verified userland deployment")
    return verified[0] if verified else None
