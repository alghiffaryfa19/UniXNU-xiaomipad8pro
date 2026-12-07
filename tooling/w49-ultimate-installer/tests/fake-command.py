#!/usr/bin/env python3
"""Tablet and camera stand-ins. All state lives under the test fixture."""

import base64
import hashlib
import json
import os
from pathlib import Path
import plistlib
import shlex
import shutil
import struct
import sys
import tarfile
import time

root = Path(os.environ["TEST_PAD_ROOT"])
state_file = root / "state.json"
name = Path(sys.argv[0]).stem
args = sys.argv[1:]
with (root / "calls.jsonl").open("a") as handle:
    print(json.dumps([name, args, os.environ.get("PIANO_MAINT_HOST"),
                      os.environ.get("PIANO_BOOT_FD_RAM_WINDOW")]), file=handle)
state = json.loads(state_file.read_text())


def save(**changes):
    state.update(changes)
    state_file.write_text(json.dumps(state))


def next_boot():
    save(boot=state.get("boot", 0) + 1, gui_samples=0)
    if "login_window_on_boots" in state:
        pending = state["boot"] in state["login_window_on_boots"]
        save(login_window=pending, console_user="root" if pending else "leo", finder=not pending, submits=0)
    if state.get("freeze_boot") == state["boot"]:
        save(mode="abl")
    elif state.get("timeout_boot") == state["boot"]:
        save(mode="lost")
    else:
        save(mode="macos")


def boot_identity():
    return state.get("boot_epochs", {}).get(str(state["boot"]), state.get("boot_epoch", 100 + state["boot"]))


def boot_session():
    boot = 1 if state.get("stale_ssh") else state["boot"]
    return f"00000000-0000-4000-8000-{boot:012d}"


def replay_discovery():
    records = state.get("ssh_replay", {}).get(name, [])
    if state["mode"] != "macos" or not records:
        return
    index = state.get(name + "_replay_index", 0)
    if index < len(records):
        save(**{name + "_replay_index": index + 1})
        output, status = records[index]
    elif name == "ping6":
        # Even after the cached address starts answering SSH again, multicast
        # can receive only the host's own echo, as in the captured sequence.
        output, status = records[index % 2]
    else:
        output, status = records[-1]
    print(output, end="")
    sys.exit(status)


if name in ("fastboot", "adb"):
    assert args[:2] == ["-s", state["serial"]]
    args = args[2:]

if name == "fastboot":
    if args == ["devices"]:
        if state["mode"] == "lost" and "checks_before_abl" in state:
            checks = state["checks_before_abl"]
            save(checks_before_abl=checks - 1, mode="abl" if checks == 0 else "lost")
        if state["mode"] == "abl":
            print(state.get("listed_serial", state["serial"]) + "\tfastboot")
    elif args[0] == "getvar":
        defaults = {"current-slot": "a", "slot-successful:a": "yes", "slot-unbootable:a": "no",
                    "slot-retry-count:a": "3", "battery-voltage": "3700 mV"}
        var = args[1]
        print(f"(bootloader) {var}: {state.get(var, defaults[var])}", file=sys.stderr)
    elif args[0] == "boot":
        assert state["mode"] == "abl"
        save(mode="maint")
    elif args == ["reboot"]:
        assert state["mode"] == "abl"
        next_boot()
    else:
        raise AssertionError(args)
elif name == "adb":
    assert state["mode"] == "android"
    if args == ["shell", "getprop", "sys.boot_completed"]:
        print("1")
    elif args == ["reboot", "bootloader"]:
        save(mode="abl")
    else:
        raise AssertionError(args)
elif name == "maint-shell":
    command = args[0]
    if "MAINT_ READY" in command:
        if (state["mode"] != "maint" or "androidboot.serialno=" in command
                and f'androidboot.serialno={state.get("maintenance_serial", state["serial"])} ' not in command):
            sys.exit(125)
        print("MAINT_READY")
    elif state["mode"] != "maint":
        raise AssertionError(command)
    elif command.startswith("dd if=/dev/sda bs=4096 ") and command.endswith("| /bin/busybox sha256sum"):
        print(state["esp_sha"] + "  -")
    elif "SDAM_OK" in command:
        assert "seek=72" not in command
        assert "seek=74" in command
        save(once_android="seek=73" in command)
        if state.get("sdam_error"):
            sys.exit(1)
        print("SDAM_OK")
    elif command.startswith("od "):
        print("00" if not state.get("flag_stuck") else "a1")
    elif command == "sync; reboot -f":
        if state.get("once_android"):
            save(mode="android", once_android=False)
        else:
            next_boot()
        sys.exit(124)
    elif command == "sync; piano-maint fastboot":
        save(mode="abl")
        sys.exit(125)
    elif "PIANO_XNU_ BEGIN" in command:
        assert '"$reader" | /bin/busybox base64' in command
        argv = shlex.split(command)
        elf = base64.b64decode(argv[argv.index("%s") + 1], validate=True)
        assert elf[:5] == b"\x7fELF\x02" and b"/dev/mem\0" in elf
        if state.get("mailbox_unreadable"):
            sys.exit(1)
        panic = b"panic(cpu 2 caller 0x1234): retained fixture panic\n"
        ring = struct.pack("<4sII", b"DBGC", len(panic), len(panic)) + panic
        print("PIANO_XNU_BEGIN")
        print(base64.b64encode(ring.ljust(0x700000, b"\0")).decode())
        print("PIANO_XNU_END")
    else:
        assert command == "piano-maint idle 3600", command
elif name.startswith("writer"):
    assert state["mode"] == "maint"

    def arg(flag):
        return args[args.index(flag) + 1]

    def phase(marker):
        with Path(arg("--log")).open("a") as log:
            print(f"00:00:00 {marker}", file=log)

    if "install" in args:
        if state.get("writer_error"):
            sys.exit(1)
        phase("ESP_PREWRITE")
        if state.get("writer_prewrite_error"):
            print("STOP: backup files = the record")
            sys.exit(1)
        if state.get("already"):
            print("ALREADY: the tablet ESP is the new image; nothing written")
        else:
            backup = Path(arg("--backup-dir")) / "esp before fixture.img"
            shutil.copyfile(root / "original.img", backup)
            shutil.copyfile(root / "original.fixture", backup.with_suffix(".fixture"))
            sha = hashlib.sha256(backup.read_bytes()).hexdigest()
            if state.get("bad_backup"):
                sha = "a" * 64
            phase("ESP_WRITE_STARTED")
            if state.get("writer_started_error"):
                sys.exit(4)
            save(esp_sha=arg("--new-sha"))
            print(f"ESP_WRITE_OK new={arg('--new-sha')} backup={backup} backup_sha={sha}")
    else:
        assert "rollback" in args and arg("--to-sha") == hashlib.sha256((root / "original.img").read_bytes()).hexdigest()
        save(rollback_written=True, esp_sha=arg("--to-sha"))
        if state.get("already_rollback"):
            print("ALREADY: the tablet ESP is the rollback image")
        else:
            print(f"ESP_ROLLBACK_OK {arg('--to-sha')}")
elif name == "usb-console":
    logdir = Path(args[args.index("--log-dir") + 1])
    assert state["serial"].upper() in args[args.index("--device") + 1]
    if "--send" in args:
        command = args[args.index("--send") + 1]
        assert command in ("reset fastboot", "log")
        logdir.mkdir()
        if state["mode"] not in ("macos", "macos-no-ssh"):
            print("Fixture USB console unavailable", file=sys.stderr)
            sys.exit(1)
        if command == "log":
            data = "PianoDwc3: retained kernel log\npanic(cpu 2): retained console fixture\n"
            (logdir / "kernel-port0.txt").write_text(data)
            print(data, end="")
            sys.exit(0)
        print("PianoDwc3: reset fastboot")
        if not state.get("gui_reset_failure"):
            save(mode="abl")
        sys.exit(0)
    (logdir / "kernel-port0.txt").write_text("launchd\nlast kernel line\n")
    capture = logdir / "fixture.pid"
    capture.write_text(str(os.getpid()))
    if state.get("check_capture_lifetime"):
        save(capture_pid_file=str(capture))
    print("[usb-console] waiting for the tablet ...", file=sys.stderr, flush=True)
    time.sleep(30)
elif name == "imagesnap":
    Path(args[-1]).write_bytes(b"fake C920 frame")
elif name == "ifconfig":
    iface = state["ssh_iface"]
    assert args == [iface]
    replay_discovery()
    print(f"\tinet6 FE80:0:0:0:0:0:0:1%{iface} prefixlen 64")
elif name == "ping6":
    iface = state["ssh_iface"]
    assert args == ["-c", "2", "-I", iface, "ff02::1"]
    if state["mode"] != "macos":
        sys.exit(2)
    replay_discovery()
    address = state["ssh_addresses"][str(state["boot"])]
    print(f"PING6(56=40+8+8 bytes) fe80::99%{iface} --> ff02::1")
    for peer in (f"fe80::1%{iface}", "fe80::3%other", f"fe80::2%{iface}", f"{address}%{iface}", address):
        print(f"16 bytes from {peer}, icmp_seq=0 hlim=64 time=0.1 ms")
elif name == "piano-input":
    assert Path.cwd() == root / "repo"
    assert all(os.path.samestat(os.fstat(fd), os.stat(os.devnull)) for fd in (1, 2))
    data = sys.stdin.buffer.read()
    with (root / "keyboard.jsonl").open("a") as handle:
        print(json.dumps([args, hashlib.sha256(data).hexdigest()]), file=handle)
    sys.stdout.buffer.write(data)
    sys.stderr.buffer.write(data)
    if args[-2:] == ["key", "shift"]:
        save(login_frames=state.get("login_frames", 100) + 1)
    if "--stdin" in args:
        submits = state.get("submits", 0) + 1
        save(submits=submits)
        if state.get("keyboard_error"):
            sys.exit(1)
        if submits == state.get("login_on_submit", 1):
            save(login_window=False, console_user="leo", finder=True)
elif name == "ssh":
    command = args[-1]
    assert (command == "true") == ("-n" in args)
    assert "BatchMode=yes" in args
    if "ssh_addresses" in state:
        address = state["ssh_addresses"].get(str(state.get("boot")))
        if args[-2] != f'leo@{address}%{state["ssh_iface"]}':
            sys.exit(255)
    else:
        assert args[-2] == "leo@fake-tablet"
    if command == "/bin/cat /private/var/piano/userland/manifest.tsv" and "hold_preflight" in state:
        ready, release = map(Path, state["hold_preflight"])
        ready.touch()
        while not release.exists():
            time.sleep(0.01)
    if state["mode"] != "macos":
        sys.exit(255)
    if command == "true":
        assert sys.stdin.buffer.read() == b""
        sample = state.get("gui_samples", 0)
        failed = state.get("gui_rechecks_failed", [])
        if state.get("live_scan_complete") and sample in state.get("gui_recheck_losses", []) and sample not in failed:
            save(gui_rechecks_failed=[*failed, sample])
            print("ssh: connect to host: Operation timed out", file=sys.stderr)
            sys.exit(255)
        sys.exit(0)
    elif command == "/usr/sbin/diskutil list -plist internal physical":
        if "live_esp_sha" not in state:
            sys.exit(1)
        plist = {"AllDisksAndPartitions": [{"Partitions": [
            {"DeviceIdentifier": "disk3s4", "Size": 1 << 20},
            {"DeviceIdentifier": "disk3s8", "Size": 1 << 20},
        ]}]}
        sys.stdout.buffer.write(plistlib.dumps(plist))
    elif command.startswith("/usr/sbin/diskutil info -plist /dev/"):
        lba = 37187584 if state["serial"] == "0c0d0093" else 90139648
        offset = lba * 4096 if command.endswith("disk3s8") else 0
        sys.stdout.buffer.write(plistlib.dumps({"TotalSize": 1 << 20, "PartitionMapPartitionOffset": offset}))
    elif command == "/usr/bin/sudo -S -p '' /usr/bin/shasum -a 256 /dev/rdisk3s8":
        assert sys.stdin.buffer.read() == b"fake-test-secret\n"
        if state["live_esp_sha"] is None:
            sys.exit(1)
        print(state["live_esp_sha"] + "  /dev/rdisk3s8")
    elif command == "/bin/sh -s":
        assert state.get("panel_fixture")
        script = sys.stdin.buffer.read()
        assert b"CGGetOnlineDisplayList" in script
        (root / "desktop-panel-script").write_bytes(script)
        if state.get("login_window") or state.get("bindfs_changed_on_boot") == state["boot"]:
            print("panel pre-gate FAIL: panel check: expected one online display, found 0", file=sys.stderr)
            sys.exit(1)
        print("fixture displayID=1 pixels=3200x2136 modes=25 hz=120")
        print("panel pre-gate PASS")
    elif command.startswith("/bin/sh -s -- "):
        assert state.get("panel_fixture") and state.get("login_window")
        assert shlex.split(command)[-1] == boot_session()
        script = sys.stdin.buffer.read()
        assert b"machdep.piano_dpu_idle_state" in script and b"CGGetOnlineDisplayList" not in script
        print("panel pre-gate PASS")
    elif "pad-login-window" in command:
        assert sys.stdin.buffer.read() == b""
        assert shlex.split(command)[-1] == boot_session()
        if not state.get("login_window"):
            sys.exit(1)
        print("PIANO_LOGIN_WINDOW")
    elif "pad-login-snapshot" in command:
        assert sys.stdin.buffer.read() == b"fake-test-secret\n"
        assert shlex.split(command)[-1] == boot_session()
        if not state.get("login_window"):
            sys.exit(1)
        frames = state.get("login_frames", 100)
        print("PIANO_LOGIN_SNAPSHOT", 166, 165, frames, frames, sep="\t")
    elif "pad-login-focus" in command:
        assert sys.stdin.buffer.read() == b"fake-test-secret\n"
        session, mode, pid = shlex.split(command)[-3:]
        assert session == boot_session() and (mode, pid) in (("prepare", ""), ("ready", "166"))
        if not state.get("login_window"):
            sys.exit(1)
        if state.get("login_ax_trusted", True):
            print("ax_trusted=yes")
            print("focus_probe=secure-focus-confirmed\nselected_login_account=yes\nfocused_password_field=yes")
        else:
            print("ax_trusted=no\nfocus_probe=ax-not-trusted")
        frames = state.get("login_frames", 100)
        print("PIANO_LOGIN_SNAPSHOT", 166, 165, frames, frames, sep="\t")
        print("PIANO_LOGIN_FOCUS_PID\t166")
    elif "pad-login-ready" in command:
        assert shlex.split(command)[-1] == boot_session()
        assert "stat -f %u /dev/console" in command and "pgrep -x -u 501 Finder" in command
        sys.exit(0 if state.get("console_user") == "leo" and state.get("finder") else 1)
    elif "pad-aqua" in command:
        assert sys.stdin.buffer.read() == b"fake-test-secret\n"
        argv = shlex.split(command)
        assert argv[:6] == ["/usr/bin/sudo", "-S", "-p", "", "/bin/sh", "-c"]
        assert argv[7] == "pad-aqua"
        mode = argv[8]
        if mode in ("check", "manual", "check-console", "after-login"):
            assert argv[9] == boot_session()
            assert len(argv[10:]) == 2
        elif mode != "deploy":
            raise AssertionError(mode)
        ready = state.get("aqua_" + mode, not state.get("login_window"))
        if mode != "deploy" and not ready and state.get("login_window"):
            if state.get("auto_user") == "?" and mode not in ("manual", "after-login"):
                sys.exit("autoLoginUser preference unavailable")
            print("PIANO_AQUA", "LOGINWINDOW", "-", "-", 0, sep="\t")
            for label in state.get("pending_agents", []):
                print(f"piano-userland: {label}: an agent; nobody is logged in: the next login window or login loads it")
            if state.get("system_job_missing"):
                print("piano-userland: fixture.daemon: on in the manifest but not loaded in system")
                sys.exit(1)
            print("piano-userland: fixture.daemon: loaded in system")
            print("piano-userland: --check done: ok (changed:)")
            print("PIANO_LOGIN_FRAMES", 100, 110, sep="\t")
            sys.exit(0)
        auto_user = "-" if mode in ("manual", "after-login") else state.get("auto_user", "-")
        print("PIANO_AQUA", "READY" if ready else "PENDING", auto_user, "leo:501" if ready else "-",
              0 if ready else 180, sep="\t")
        if mode != "deploy":
            if not ready or state.get("agent_missing"):
                sys.exit(1)
            for label in state.get("pending_agents", []):
                print(f"piano-userland: {label}: loaded in gui/501")
            if state.get("pending_agents"):
                print("piano-userland: fixture.daemon: loaded in system")
            print("piano-userland: --check done: ok (changed:)")
    elif "pad-gui-alive" in command:
        assert sys.stdin.buffer.read() == b"fake-test-secret\n"
        argv = shlex.split(command)
        assert argv[:6] == ["/usr/bin/sudo", "-S", "-p", "", "/bin/sh", "-c"]
        assert argv[7] == "pad-gui-alive"
        probe, session, boot = argv[8:11]
        assert session == boot_session()
        assert int(boot) == boot_identity()
        scenario = state.get("gui_by_boot", {}).get(str(state["boot"]), state.get("gui", "healthy"))
        pid = state.get("gui_pid", 420)

        def report(key, value):
            print("PIANO_GUI", key, value, sep="\t")

        if probe == "reports":
            end = int(argv[11])
            for filename, birth in state.get("crash_reports", []):
                if int(boot) <= birth <= end:
                    report("REPORT", filename)
            report("REPORTS", "complete")
            sys.exit(0)
        if probe == "panel":
            n = state.get("panel_samples", 0) + 1
            save(panel_samples=n)
            stalled = state.get("panel_stalled") and not state.get("rollback_written")
            report("WS", f"{pid} {boot}")
            report("DPU", "state=refused armed=0")
            report("FLIPS", 100 if stalled else 100 + 10 * n)
            sys.exit(0)
        for filename, birth in state.get("crash_reports", []):
            if birth >= int(boot):
                report("DEAD", f"new WindowServer crash report {filename}")
                sys.exit(0)
        if probe == "sample":
            if state.get("check_capture_lifetime"):
                capture = Path(state["capture_pid_file"])
                os.kill(int(capture.read_text()), 0)
            n = state.get("gui_samples", 0) + 1
            save(gui_samples=n)
            if state.get("gui_abl_boot") == state["boot"] and n == 2:
                save(mode="lost", checks_before_abl=state.get("gui_abl_delay", 0),
                     listed_serial=state.get("late_listed_serial", state["serial"]))
                sys.exit(255)
            if scenario == "unavailable" or (scenario == "lost-after-sample" and n > 1):
                if n % 3 == 1:
                    report("WS", "-")  # Partial output on failure is unusable.
                    report("DPU", "-")
                    print("root SSH disconnected (fake-test-secret)", file=sys.stderr)
                    sys.exit(255)
                if n % 3 == 2:
                    print("root SSH command timed out", file=sys.stderr)
                    sys.exit(124)
                sys.exit(0)  # Exited successfully without any output.
            print("fake-test-secret")  # Sudo echo must be redacted from GUI diagnostics.
            if scenario == "missing":
                report("WS", "-")
                report("DPU", "-")
                sys.exit(0)
            if scenario == "crash-report" and n == 3:
                report("DEAD", "new WindowServer crash report WindowServer-2026-12-04-013300.ips")
                sys.exit(0)
            start = int(boot)
            if scenario == "crash-loop":
                changes = (n - 1) // 3
                pid += changes
                start += changes
            if scenario == "pid-reuse":
                start += (n - 1) // 3
            report("WS", f"{pid} {start}")
            frames = 0 if scenario in ("flat", "content-only") else n * 5
            if scenario == "then-idle":
                frames = min(n, 2) * 5
            content = 1 if scenario == "content-only" else 0
            report("DPU", f"target=120 frames={frames} content_frames={content} fail_frames=10/50")
            if scenario in ("gop-copy", "gop-submissions"):
                report("SWAPS", f"{n * 5} {int(scenario == 'gop-copy')}")
            else:
                report("FLIPS", frames)
        else:
            assert probe == "final"
            assert argv[11:13] == [str(pid), boot]
            assert argv[13] == ("/System/Volumes/Preboot/Cryptexes/App/System/Library/Frameworks/"
                                "NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal")
            if scenario == "final-retry" and not state.get("gui_final_failed"):
                save(gui_final_failed=True)
                sys.exit(0)
            messages = {"metal-absent": "No suitable Metal devices present",
                        "metal-initially-absent": "Metal device initially absent"}
            if scenario in messages:
                report("LOG", json.dumps({"eventMessage": messages[scenario]}))
            if scenario != "truncated-log":
                report("LOG", json.dumps({"count": int(scenario in messages), "finished": 1}))
            cdhash_key = "rollback_cdhash" if state.get("rollback_written") else "install_cdhash"
            report("CDHASH", "ba" * 20 if scenario == "untrusted" else state.get(cdhash_key, "ab" * 20))
            if state.get("abl_during_settle") and not state.get("rollback_written"):
                save(mode="lost", checks_before_abl=1)
    elif command == "cd /private/var/piano/userland && /usr/bin/shasum -a 256 manifest.tsv SHA256SUMS":
        for name in ("manifest.tsv", "SHA256SUMS"):
            print(hashlib.sha256((root / ("applied-" + name)).read_bytes()).hexdigest() + "  " + name)
    elif "kern.boottime" in command:
        assert command == "/usr/sbin/sysctl -n kern.boottime kern.bootsessionuuid"
        if state.get("unreadable_boot_identity"):
            print("sysctl: unknown oid 'kern.boottime'")
            sys.exit(1)
        identity = state.get("boot_identity_output", f"{{ sec = {boot_identity()}, usec = 0 }}")
        print("{ sec = 101, usec = 0 }" if state.get("stale_ssh") else identity)
        print(boot_session())
    elif "pad-userland-live" in command:
        arguments = shlex.split(command)
        if arguments[0] == "/usr/bin/sudo":
            assert sys.stdin.buffer.read() == b"fake-test-secret\n"
            arguments = arguments[4:]
        assert arguments[3] == "pad-userland-live"
        live = dict(state.get("live_userland", {}))
        live.update(state.get("live_by_boot", {}).get(str(state["boot"]), {}))
        for dest, _ in zip(arguments[4::2], arguments[5::2]):
            if dest in live:
                print("PIANO_LIVE", dest, *live[dest], sep="\t")
        save(live_scan_complete=True)
    elif command.startswith("/usr/bin/sudo"):
        assert sys.stdin.buffer.read() == b"fake-test-secret\n"
        print("fake-test-secret")  # Prove sudo output cannot put credentials in host logs.
        if command.endswith("/sbin/reboot"):
            if state.get("orderly_reboot_stalls"):
                sys.exit(0)
            next_boot()
            sys.exit(0 if "ssh_addresses" in state else 255)
        argv = shlex.split(command)
        assert argv[7] == "pad-install" and argv[12] in ("deploy", "repair")
        if argv[12] == "deploy":
            if state.get("deploy_error"):
                sys.exit(1)
            with tarfile.open(root / "uploaded.tar") as bundle:
                for name in ("manifest.tsv", "SHA256SUMS"):
                    (root / ("applied-" + name)).write_bytes(bundle.extractfile(name).read())
                live = state.get("live_userland", {})
                bindfs_changed = state.get("bindfs_changed_on_boot") == state["boot"]
                for line in bundle.extractfile("updates.tsv").read().decode().splitlines():
                    _, _, _, dest, sha = line.split("\t")
                    if (dest.startswith(("/private/var/ngpu/addons/", "/private/var/ngpu/app-library/",
                                         "/private/var/piano/bluetooth-path1/"))
                            and live.get(dest, [None, None])[1] != sha):
                        bindfs_changed = True
                    key = "rollback_deployment_cdhash" if state.get("rollback_written") else "deployment_cdhash"
                    live[dest] = ["-", sha, state.get(key, state.get("deployment_cdhash", "-"))]
                save(live_userland=live, deployment_applied=not state.get("deploy_error_after_apply"),
                     bindfs_changed_on_boot=state["boot"] if bindfs_changed else None)
                if state.get("deploy_error_after_apply"):
                    sys.exit(1)
    elif "CGSSessionScreenIsLocked" in command and "pgrep -x SecurityAgent" in command:
        # desk-login.sh's own session read (no sudo): the state line "C=<uid> U=1 L=0 S=<n> F=<pids>".
        assert sys.stdin.buffer.read() == b""
        assert "/usr/bin/stat -f %u /dev/console" in command and "pgrep -u 501 -x Finder" in command
        logged_in = state.get("console_user") == "leo" and state.get("finder")
        print(f"C={501 if logged_in else 0} U=1 L=0 S={0 if logged_in else 1} F={81 if logged_in else ''}",
              end=",\n" if logged_in else "\n")
    elif "/dev/console" in command:
        if state.get("abl_at_final_state") and not state.get("rollback_written"):
            save(mode="abl")
            sys.exit(255)
        print(state.get("console_user", "leo"))
    elif "pgrep -x caffeinate" in command:
        assert "/usr/bin/nohup /usr/bin/caffeinate -dims </dev/null >/dev/null 2>&1 &" in command
        if not state.get("caffeinate"):
            save(caffeinate=True)
        print("123")
    elif "caffeinate -d -u" in command:
        # The panel gate's display hold: start it bounded, report its PID, stop it when the gate ends.
        assert state.get("panel_fixture")
        assert command.startswith("/usr/bin/nohup /usr/bin/caffeinate -d -u -t ") and command.endswith("& echo $!")
        save(gate_caffeinate=456)
        print("456")
    elif command.startswith("/bin/kill 456"):
        assert state.get("gate_caffeinate") == 456
        save(gate_caffeinate=None)
    elif command.startswith("/bin/cat /private/var/piano/userland/"):
        print((root / command.rsplit("/", 1)[1]).read_text(), end="")
    elif command.startswith("/bin/sh -c ") and "pad-install-hash" in command:
        arguments = shlex.split(command)
        assert arguments[3] == "pad-install-hash"
        for name in arguments[4:]:
            print(f"{hashlib.sha256((root / name).read_bytes()).hexdigest()}  {name}")
    elif "mktemp" in command:
        print("/private/var/tmp/pad-install.abcde")
    elif command.startswith("/bin/cat >"):
        (root / "uploaded.tar").write_bytes(sys.stdin.buffer.read())
    elif command.endswith("/apply.log"):
        if state.get("deployment_applied"):
            print("PIANO_BINDFS_REFRESH_REQUIRED", int(state.get("bindfs_changed_on_boot") == state["boot"]), sep="\t")
            print("PIANO_DEPLOY_VERIFIED_AT", state.get("deployment_epoch", boot_identity() + 1), sep="\t")
        print("Userland rollback folder: /private/var/piano/userland-rollback.test")
    else:
        assert command.startswith("/bin/rm -f "), command
else:
    raise AssertionError(name)
