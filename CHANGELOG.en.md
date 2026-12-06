[简体中文](CHANGELOG.md) | English

# Changelog

Format after [Keep a Changelog](https://keepachangelog.com/en/1.1.0/); versions are `MAJOR.MINOR.PATCH-dpN` (dp = developer
preview). Each entry says where it was checked: **verified on the tablet** (unit and date), **host / out-of-process only**, or
**pending tablet verification**. Full notes in `docs/release-notes/`.

## [v0.2.0-dp2] — 2026-12-06 (candidate, pre-release, source only)

Reference build `w49-r5u5`. Details: [docs/release-notes/v0.2.0-dp2.en.md](docs/release-notes/v0.2.0-dp2.en.md).

### Added
- **Both reference units on one source tree** (16 GB/512 GB and 24 GB/1 TB); each unit reads its own Wi-Fi MAC (verified on the
  tablet, 12-05/12-06).
- **Install guide** [docs/INSTALL.en.md](docs/INSTALL.en.md) (prepare / install / upgrade / recover, with what new users cannot do
  yet), issue forms, `CONTRIBUTING.md`, `SECURITY.md`, `VERSION`.
- **Settings-file contract:** SKILL §1.4 lists every key of `~/.config/piano/env`.
- 4K60 AVC and HEVC Main10 hardware decode (unit 2, 59.99 fps, 12-05); zero-copy DPU flips and 120/60 Hz dynamic refresh
  (rounds 4-5).

### Fixed
- **GPU stuck at 160 MHz after hours:** a failed temperature zone is dropped; at least 4 fresh zones required (clean boot
  verified; soak pending tablet verification).
- **Built-in microphone silence:** `piano-audio-mic-quad=0` (verified on unit 2, 12-06).
- **On-screen keyboard missing:** the 9 user agents are plain LaunchAgents again (verified on unit 2); the new no-keyboard rules
  are pending tablet verification.
- **Metal driver NAM `bac0381f`:** Electron GPU acceleration, shader cache across launches, SuperTuxKart 3D (out-of-process
  verified; app matrix pending tablet verification).
- **Turnip null-device crash:** `0023-turnip-darwin-null-cs-device.patch` (out-of-process verified).
- **Install tooling:** a real session without a serial stops instead of calling fastboot with a placeholder; SKILL §4 boots the
  macOS RAM image.
- `tooling/linux-build/apple_aea.py`, lost in the replay, restored from its origin commit (licence exception and NOTICE entry).
- The doc-link check passes with 0 errors; `check-host.sh` checks the firmware build's `nasm`/`mtoc`/`iasl`.

### Changed
- Our own code is GPL-2.0-or-later (patch series and firmware parts stay BSD-2-Clause-Patent, see `NOTICE.md`).
- The maintainer's storage-volume paths became `PIANO_SCRATCH_ROOT` (default `out/scratch`).
- README is Chinese first (`README.md`) with an English version (`README.en.md`); the status table marks ✅ only what passed on the
  tablet.

### Known issues
- Bluetooth pairing with peripherals fails; volume keys do not change the speaker level; `pmset sleepnow` wakes after ~2 s; IR
  cannot transmit; automatic brightness does nothing (checked 12-06).
- New users: four build inputs are not public yet; disk install on the reference units only; no Linux build host.

## [v0.1.0-dp1] — not published

The first developer preview, prepared 2026-12-01 to 12-05 and never published; its content is part of v0.2.0-dp2's history. See
[docs/release-notes/v0.1.0-dp1.md](docs/release-notes/v0.1.0-dp1.md).

[v0.2.0-dp2]: https://github.com/lenzhang/UniXNU-xiaomipad8pro/releases/tag/v0.2.0-dp2
