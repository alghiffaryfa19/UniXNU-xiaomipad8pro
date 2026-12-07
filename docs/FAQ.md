# Frequently asked questions

Status date: 2026-12-01. The short answers, then the long stories. The full open-problem list lives in
[known-issues.md](known-issues.md); per-feature status is [STATUS.md](STATUS.md).

## The basics

**What is this?**
Native macOS 27.3 booting on the Xiaomi Pad 8 Pro ("piano", Snapdragon 8 Elite SM8750) — a full macOS desktop at
EL1 on the tablet's own hardware: its display, touch screen, Wi-Fi, cameras, speakers, battery and charging. No
virtual machine, no emulation; the tablet runs macOS the way a Mac does.

**Which devices does this work on?**
Only the one reference unit (a 16 GB/512 GB Xiaomi Pad 8 Pro) has an installed, verified system. **Installing on
any other unit is not supported yet.** You can already build everything and do a zero-write RAM boot on your own
unit (see [quick-start.md](quick-start.md)), but the write-to-disk step is pinned to the reference unit's
geometry and is owner-assisted for now. A second unit (24 GB/1 TB) is prepared but its disk has never been
written. Buying check: the tablet must be the SM8750 ("Snapdragon 8 Elite") model, not SM8950. A unit with 8 GB or
12 GB of RAM has a RAM profile of its own (the "RAM SKUs" table in [INSTALL.md](INSTALL.md)): defined and covered
by host tests, **not verified on a real unit**; the tooling refuses any size that is not 8, 12 or 16 GB.

**Can I just download and install it?**
This is a source-only developer preview. The release carries our sources, build recipes and (from CI) our own
kernels and kext binaries — never Apple's files, never a system image. You build the system yourself from Apple's
freely downloadable 27.3 IPSW on your own Mac. There is no installer today, and no one-click path.

**Is my tablet's data safe?**
The tooling never writes the firmware partitions, the other boot slot, or Android's data — those are hard rules
checked by the tooling itself, with verified backups and read-back before and after every authorized write. But
this is early software: keep full backups (the Ubuntu prerequisite step creates them) before anything touches the
disk. See the safety block in [quick-start.md](quick-start.md).

**Does Android survive?**
Yes. Android stays installed and untouched, and it is your charging fallback: macOS does not charge the battery
from a powered-off state the way Android does, so an intact Android side matters. Going back is documented in
[USING.md](USING.md) §Recover and [persistent-boot.md](persistent-boot.md).

## Things you will notice

**Why does the clock show a date ~12 days in the past after boot?**
The tablet's hardware RTC counter restarted at zero during a full battery drain on November 23, and the boot
dated itself from that stale count plus a fixed offset. Nothing stored the corrected offset when the clock was
set, so every boot since then starts about 12 days early until the network time daemon corrects it roughly a
minute after boot — which is why file timestamps made in that first minute can look wrong. A fix is in the line
(the driver keeps the true offset in a writable PMIC cell and the boot dates from it); it is built but not yet
proven on the tablet.

**Why are `akd`/Apple account services pinning a CPU core?**
Known bug (diagnosed 2026-11-30). When the Wi-Fi transmit ring fills up (128 slots), the driver's refusals reach
Apple's network stack as bare "buffer full" errors with no flow-control advisory, so the stack and its QUIC
retries spin in a tight loop instead of waiting. A clock-step-triggered burst of overdue account work is the
known trigger — which is why it tends to appear right after the wrong-date boot above. Rebooting clears it; the
real fix (making a full ring backpressure the sender) is not implemented yet.

**Why is my Wi-Fi slow?**
Connecting works, but the link currently caps at 20 MHz width on modern routers regardless of the configured
mode (verified 2026-12-01). Also, reaching other machines on your LAN requires granting the app access under
Settings ▸ Privacy & Security ▸ Local Network — that is a normal macOS prompt behaving normally on this port.

**Why does the GPU feel slow after sleep or heavy load?**
Two known issues (both verified 2026-12-01): after the GPU runs hot it can latch at a low 342 MHz until reboot,
and after a long sleep it can stay capped near 342 MHz until reboot. Guards for both are installed but their
on-tablet checks have not run yet. Rebooting clears either state.

**Sleep seems broken?**
Partially. Use `pmset -b relative wake N` for battery sleep; closing the lid does not sleep yet, and after the
display sleeps the panel can wake grey until reboot (2026-11-30). Idle drain is higher than it should be (~1,100
wake-ups/s, 2026-12-01).

**Why won't VLC / Blender / Telegram / Zoom / IINA run?**
Each has a known, separate cause on this port — the missing OpenGL/CGL surface for VLC, a Metal crash for
Blender, refused Metal libraries for Telegram/Zoom, and a stall for IINA (all verified 2026-11-30). Built-in
apps, Safari, Chrome and Edge largely work; Chromium-family helpers can crash because they assume 16 KiB memory
pages and this kernel uses 4 KiB.

**Charging behaves oddly sometimes?**
Plug-in and charging work, with three known edge cases (all verified 2026-12-01): the battery can sit at
"AC attached; not charging" after unplugging, the 67 W fast charger can fail under load, and some chargers never
negotiate USB-PD at all. The old 80 % charge cap was retired — the battery charges to full now.

**The IR blaster doesn't send anything?**
Correct as of 2026-12-01. The receive driver comes up clean and reports ready, but an actual reception has not
been captured on hardware yet; transmit does nothing — its fix is in the release-candidate build, which is not
yet installed on the reference unit.

## Release mechanics

**What exactly is in the release?**
Sources and recipes for everything, CI-built kernel and kext binaries (our own code only), SHA-256 manifests,
and the agent install guide. The 20.9 GB macOS root image, the kernel collection and the firmware (FD) are
always built on your side from your own IPSW. Release assets come only from the clean CI build
([ci.md](ci.md)).

**What do the developers run daily?**
Both tablets run `w49-r5u6` (2026-12-06), the v0.2.0-dp2 reference build. It is the round-5 kernel with the GPU
temperature-sensor fix, the microphone fix and a new userland. What was checked on it is at the top of [STATUS.md](STATUS.md)
and in the [release notes](release-notes/v0.2.0-dp2.en.md).

**How do I report or check a problem?**
Start with [known-issues.md](known-issues.md) and the [release notes](release-notes/v0.2.0-dp2.en.md) — if it is listed,
it is known. Otherwise open an issue with the issue form (release tag, build host, the step of
[INSTALL.en.md](INSTALL.en.md), the exact command and the console capture). Remove your serial number, MAC
addresses, calibration files and keys before posting.

**What licence?**
Our code is GPL-2.0-or-later (a root `LICENSE` and `NOTICE.md` ship with the release) — a strong copyleft: distributing
a modified version means publishing its corresponding source. Third-party parts keep their own licences, and the
exceptions listed in `NOTICE.md` (our patch series for the BSD-licensed UniXNU/EDK2 trees, the vendored parts) keep
theirs; Apple's payloads and vendor firmware are never distributed — you fetch those yourself.
