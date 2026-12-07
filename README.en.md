[简体中文](README.md) | English

# UniXNU-piano

**Native macOS 27.3 on the Xiaomi Pad 8 Pro (Snapdragon 8 Elite, SM8750).** XNU runs directly on the tablet at EL1 (Gunyah
stays at EL2), with drivers written for this hardware: no virtual machine, no emulation. Repository:
https://github.com/lenzhang/UniXNU-xiaomipad8pro (local checkout name UniXNU-piano), a [UniXNU](https://github.com/UniXNU/UniXNU)
device repository.

> [!WARNING]
> **v0.2.0-dp2 developer preview (source only).** Experimental, not for daily use, not for non-developers. Installing needs an
> unlocked bootloader (which wipes the tablet) and a disk install can lose data; installing to the disk of a unit other than the
> developers' two reference units is **not supported yet**. Read the [install guide](docs/INSTALL.en.md) and the disclaimer at
> the end of this page first.

<p align="center">
  <img src="docs/media/r5u6-02-about.jpg" width="49%" alt="About This Mac">
  <img src="docs/media/r5u6-07-stk-race.jpg" width="49%" alt="SuperTuxKart race">
</p>
<p align="center"><sub>SuperTuxKart (GPL-3.0, supertuxkart.net)</sub></p>

## Highlights

- **Native macOS 27.3 (26C5035r) boots from the tablet's own storage** as Mac17,11; a boot selector next to Android, and it
  boots without the keyboard cover.
- **120/60 Hz dynamic refresh on the desktop:** 101.5 Hz with an 8.3 ms median frame time after a reboot (unit 1, 2026-12-06,
  frame-time sampler).
- **Adreno 830 GPU acceleration:** a Metal driver on Vulkan (Turnip); GPU acceleration and WebGPU in Chrome and Safari.
- **4K60 AVC and HEVC Main10 hardware decode:** 59.99 fps, 0 late frames (unit 2, 2026-12-05, decode benchmark).
- **Drivers for touch, keyboard cover and trackpad, Wi-Fi, speakers, built-in microphone, cameras and USB-PD charging** (state of
  each in the table below).

## Screenshots / 截图

Taken on unit 2 with `w49-r5u6`, 2026-12-06, unless noted. The GIFs are captured at about 10-12 fps, slower than the panel. Sources and privacy edits: [docs/media/SOURCES.md](docs/media/SOURCES.md).

<table>
  <tr>
    <td align="center" width="50%"><img src="docs/media/r5u6-01-desktop.jpg" alt="Desktop"><br>Desktop, Dock and widgets</td>
    <td align="center" width="50%"><img src="docs/media/r5u6-03-vscode.jpg" alt="VS Code"><br>VS Code (Electron, GPU process on)</td>
  </tr>
  <tr>
    <td align="center" width="50%"><img src="docs/media/r5u6-04-ghostty.jpg" alt="Ghostty"><br>Ghostty terminal</td>
    <td align="center" width="50%"><img src="docs/media/r5u6-05-chrome-webgl.jpg" alt="Chrome WebGL2"><br>Chrome WebGL2 test page, ~60 fps</td>
  </tr>
  <tr>
    <td align="center" width="50%"><img src="docs/media/r5u6-06-safari.jpg" alt="Safari"><br>Safari on Wikipedia</td>
    <td align="center" width="50%"><img src="docs/media/r5u6-08-video-4k.jpg" alt="4K video"><br>QuickTime decoding 4K60 video in hardware<br><sub>Big Buck Bunny © 2008 Blender Foundation, CC BY 3.0, blender.org</sub></td>
  </tr>
  <tr>
    <td align="center" width="50%"><img src="docs/media/r5u6-09a-osk-lockscreen.jpg" alt="On-screen keyboard at the lock screen"><br>On-screen keyboard at the lock screen, no keyboard cover (unit 1)</td>
    <td align="center" width="50%"><img src="docs/media/r5u6-09b-osk-textedit.jpg" alt="On-screen keyboard in TextEdit"><br>On-screen keyboard in TextEdit (unit 1)</td>
  </tr>
  <tr>
    <td align="center" width="50%"><img src="docs/media/r5u6-10-settings.jpg" alt="System Settings"><br>System Settings › General</td>
    <td align="center" width="50%"><img src="docs/media/r5u6-t1-testufo-chrome.jpg" alt="TestUFO"><br>TestUFO in Chrome: 120 fps at 120 Hz (Safari caps pages at 60 fps by default)</td>
  </tr>
</table>

**GIFs / 动图**

<table>
  <tr>
    <td align="center" width="50%"><img src="docs/media/r5u6-g2-mission-control.gif" alt="Mission Control"><br>Mission Control</td>
    <td align="center" width="50%"><img src="docs/media/r5u6-g3-safari-scroll.gif" alt="Safari scroll"><br>Scrolling in Safari</td>
  </tr>
  <tr>
    <td align="center" width="50%"><img src="docs/media/r5u6-g4-stk-race.gif" alt="SuperTuxKart"><br>SuperTuxKart 比赛<br><sub>SuperTuxKart (GPL-3.0, supertuxkart.net)</sub></td>
    <td align="center" width="50%"><img src="docs/media/r5u6-g5-video-4k.gif" alt="4K video"><br>4K60 video playback<br><sub>Big Buck Bunny © 2008 Blender Foundation, CC BY 3.0, blender.org</sub></td>
  </tr>
</table>

## Support status

✅ only for what passed on the tablet (the note names unit and build); 🟡 partial; ❌ failed or never run on the tablet. Reference
build `w49-r5u9d` (installed on both units). Per-check results and dates: [docs/STATUS.md](docs/STATUS.md) (up to `w49-r5u6`); later
changes are in the [release notes](docs/release-notes/v0.2.0-dp2.en.md).

| Status | Feature | Notes |
|---|---|---|
| ✅ | Boot from disk | the release kernel collection: 5 of 7 boots clean on both units (2026-12-06); now and then a boot freezes early and returns to fastboot by itself — reboot from fastboot or hold the power button (3 in about 50 boots on 12-06) |
| ✅ | Boot selector / no-cover boot | the selector on `boot_a` picks the OS at power-on; boots without the cover (2026-12-01) |
| ✅ | Display and refresh | 120/60 Hz dynamic, 101.5 Hz and p50 8.3 ms after a reboot (unit 1, 12-06); TestUFO in Chrome at 120 fps (12-06); the GPU used to latch at 160 MHz after hours, the fix is in this release, soak pending |
| ✅ | Brightness (manual) | set value and panel reading agree (unit 1, 12-06) |
| ❌ | Automatic brightness | no ambient-light reading (unit 1, 12-06); no high-brightness mode |
| ✅ | Touch screen | dead touch fixed (the driver slowed its reads while the controller was still scanning): the owner's 19 taps on unit 1 all registered (12-06); gestures not re-run on this build |
| ✅ | Keyboard cover and trackpad | typing and the brightness keys work (unit 1, 12-06); trackpad verified 2026-11-26 |
| ✅ | On-screen keyboard | appears without a keyboard, minimizes, cannot be closed without a keyboard (back within 1 s); hides 0.44 s after a Bluetooth keyboard connects, reappears 0.36 s after it disconnects (unit 1, 12-06); also at the login window after boot (unit 1, two cold boots, 12-06); a 64 pt draggable dot inside the visible frame, off the Dock (unit 2, 12-06) |
| ✅ | Wi-Fi | rejoin 11.5 s after off/on (unit 1), works after wake (unit 2, 12-06); per-unit MAC; 20 MHz on VHT routers, power save off, WPA3 not enabled |
| ✅ | Bluetooth | SSP pairing, Bluetooth keyboard and mouse work (both units, 12-06); Bluetooth headphones not re-tested on this release; after sleep, pairing a **new** device can fail — reboot first |
| ✅ | Speakers and volume keys | test tone ~50 dB above the floor; the volume keys change the loudness (both units, microphone-measured, 12-06); speaker protection on for unit 2 (12-06) |
| ✅ | Built-in microphone | two test tones 21.6 / 15.4 dB over the silent take (unit 2) and 26.2 / 12.4 dB (unit 1) (12-06) |
| 🟡 | Cameras | Photo Booth works, hardware pixel path 1080p30 (installed system, 11-29; not re-checked on this release); FaceTime and rear-camera daylight focus not verified |
| ✅ | Hardware video decode | 4K60 AVC/HEVC Main10 at 59.99 fps (unit 2, 12-05); AVC with 0 errors and VTDecoder at 0 % CPU (unit 1, 12-06); some 4K60 AVC film sources still fall back to software; Chrome decodes 4K VP9/AV1 in software |
| ✅ | Metal (Adreno 830) | verified on the installed system; heavy 3D is slow |
| ✅ | Chrome / Safari GPU acceleration | Chrome back on the GPU with the system driver (unit 2, 12-05); Safari WebGPU 37-48 fps (round 2) |
| ✅ | Electron apps on the GPU | VS Code, Chrome, Edge, Discord, Kimi Code, Antigravity: GPU process up in 11 of 12 launches, 0 crashes (unit 2, 12-06); some apps still recompile shaders on the 2nd launch |
| ✅ | Vulkan games | SuperTuxKart races in full 3D (unit 2, 12-06) |
| ❌ | Firefox | the window stays blank, no crash (unit 2, 12-06); use Safari or Chrome |
| ❌ | Windowed OpenGL apps | crash at their first buffer swap (unit 2, 12-06) |
| 🟡 | OpenCL | simple kernels are correct; kernels with non-constant intrinsic immediates fail to build (unit 2, 12-06) |
| ✅ | Charging (5 V) and battery level | verified on the installed system; charges to full (the 80 % hold is retired) |
| 🟡 | Fast charging (USB-PD 9 V) | a direct PD charger negotiates 9 V (unit 2, Apple 140 W, 12-06); charging stuck at ~0.2 A after a renegotiation is fixed (host replay; tablet re-check pending); the charge pump is off by default; a computer USB port gives limited power |
| ❌ | Sleep / wake | `pmset sleepnow` wakes after ~2 s (unit 2, 12-06); lid and power-button sleep not yet checked |
| ✅ | Auto-rotate | owner hands-on on the installed system (2026-11-30) |
| ❌ | IR remote transmit | refused safely (unit 2, 12-06); reception unconfirmed |
| ❌ | USB host / OTG | the port is powered, but USB keyboards, mice and hubs fail to enumerate (unit 1, 12-06); in progress, ships later as a patch |
| ❌ | External display, stylus, fingerprint, NPU | not supported in this release |

## Install

**[docs/INSTALL.en.md](docs/INSTALL.en.md)** ([中文](docs/INSTALL.md)): prepare (tablet, computers and inputs, what gets written and
what never does), install (a read-only RAM-boot preview first), upgrade, recover (back to Android). In short:

1. Install the companion Ubuntu port first ([xiaomipad-8pro-mainline](https://github.com/yzddmr6/xiaomipad-8pro-mainline)): it
   unlocks, backs up, partitions and collects your unit's own data.
2. Build on an Apple-silicon Mac (macOS 27.2 + Xcode 27.2): `bash tooling/repro/check-host.sh`, then
   `bash tooling/repro/fetch-and-build.sh --dry-run`.
3. RAM-boot with `fastboot boot` (nothing written).
4. Disk install: reference units only in this release.

**Not possible yet:** a complete build still needs four inputs that are not public; units other than the reference units cannot
be written; no Linux build host. Details: INSTALL.en.md, "Not yet in place". Nothing from Apple and no vendor firmware is in this
repository or its releases: the root image and kernel collection are built on your own Mac from the IPSW you download from Apple.
What is attached to a release and what can be rebuilt from the source: [How to build](#how-to-build).

## How to build

**What is downloadable.** No binary for installation is attached to a release, and none will be: an image carries Apple software
(macOS, the kernel collection, the trust cache), Microsoft boot files, vendor firmware and per-unit calibration, none of which may
be redistributed, so every user builds those on their own Mac from their own IPSW and their own tablet. The only binaries attached
to `v0.2.0-dp2` are the three GPU driver bundle files, `NativeAdrenoMetal`, `nam-gl-compiler` and `libvulkan_freedreno.dylib` with
`SHA256SUMS`: the trust cache identifies a driver by its CDHash, so the reference build's driver identities should be checkable.
`tooling/metal/fetch-dp2-gpu-assets.sh` downloads them and checks each against the rows in `tooling/w49-ultimate-r5u9d/release.py`.

What can be rebuilt, in three tiers:

| Tier | What | Needs | Recipe |
|---|---|---|---|
| T1 | every userland tool and app; the Turnip Vulkan driver; the Metal driver (`NativeAdrenoMetal`) and its GL compiler | the tag and public sources the scripts fetch | `tooling/userland/stage.py` with `configs/userland.toml`; `tooling/metal/build-turnip-a830.sh` (Mesa `cecc0e96`, Droid-VM/UniXNU `527b8b7a`, the macOS-DroidVM patches and 0001–0023, `MESA_PIN 72651a5e`); [tooling/metal/nam-ssbo-range/README.md](tooling/metal/nam-ssbo-range/README.md) |
| T2 | the kernel collection | T1 plus Apple's files you supply yourself: the KDK, `ld-classic`, the kext header sets and the IPSW's base kernel collection | [docs/building.md](docs/building.md) |
| T3 | a bootable image | not yet: the KDK headers and `ld-classic`, the base trust bundle and a clean Data seed are not public (the fourth gap, the GPU driver inputs, is closed by T1) | [docs/INSTALL.en.md](docs/INSTALL.en.md#not-yet-in-place-for-new-users) |

The Metal driver of the reference build was not public before; its complete source (the bridge manifest with its 116 byte-pinned
patches, the adapter and frontend trees, the plugin and frontend series, the link recipe and the GL compiler) is now under
`tooling/metal/nam-ssbo-range/`. The kernel collection of the reference build was linked from the developers' private tree, not
from the tag (second correction below).

**Build identities.** The commit hashes quoted in the tree's docstrings, records and the v0.2.0-dp2 message belong to the
developers' private lineage and resolve to nothing on GitHub. The same changes are on `main` under these public commits; where a
row says *private build record*, the source of that binary is not in the public tree.

| Quoted (private) | What it is | On GitHub |
|---|---|---|
| `e95034ab` | PianoTouch busy pace (the touch fix) | `291e4a530` |
| `cb4bd433c` | PianoPower 9 V charge current (the charge fix) | in the tag (`ChargePolicy.c`) |
| `8675d22a` | per-zone tsens (the A830 source of the kernel link) | `3a6cdb6d3` |
| `67fd68dc` (`e95034ab` + `cb4bd433c`) | the reference kernel collection's own source tree | private build record: the tag is not this tree |
| `f6ee055f9`, `3a622114e`, `c8ff2993b` | the on-screen keyboard watcher line | `1777a5ac6` |
| `35df14c0`, `dcce8fda` | Piano Monitor's signed power readout | `84cf488df` |
| `18dd3c375` | the installer's panel pre-gate | `81cefb3af` |
| `145a45bf0`, `3015ccd2` | the still wallpaper, the userland manifest rows | content in the tag |
| `bffac679` | Turnip's null `cs` to device guard | `tooling/metal/turnip-a830/mesa/0023-turnip-darwin-null-cs-device.patch` |
| `d8c33782`, `f94fec00`, `293b05c2` | the Metal driver line (head and two bases) | private build record; the source is `tooling/metal/nam-ssbo-range/` |
| `624bab39` | the metal2vulkan translator base | public: steelbrain/metal2vulkan |

Two corrections to earlier text:

- The tag is **not** the reference kernel's source tree. The kernel collection of `w49-r5u9d` was linked from a private tree
  (`67fd68dc`) that differs from the tag in 427 compiled-source files; the tag carries the later `main` content, which includes
  the same three fixes.
- The maintenance image is pinned to v1.1.0 of the companion Ubuntu port, while that project now serves v1.6.4 to v1.6.7. The
  reference build's copies under `EFI/UniXNU/Payloads/maint/` hash to `7051dc04` (`Image`), `67a8e4d5` (`initrd.gz`) and
  `50636eff` (`piano.dtb`); a later release of the port has not been tried.

## FAQ

| Device | Variant | Firmware | State |
|---|---|---|---|
| Xiaomi Pad 8 Pro (`piano`), 25091RP04C | 16 GB / 512 GB | HyperOS OS3.0.303.0, China, slot A | reference unit 1 |
| Xiaomi Pad 8 Pro (`piano`) | 24 GB / 1 TB | HyperOS OS3.0.303.0, slot A | reference unit 2 |
| Xiaomi Pad 8 Pro | 256 GB, other regions or firmware | | not supported (layout and firmware locks) |
| Xiaomi Pad 8 Pro, SM8950 model | | | not supported (different SoC) |

- **Why is there no image to download?** Apple's software may not be redistributed, and an image carries per-unit calibration.
  Everyone downloads the IPSW from Apple and builds on their own Mac.
- **iCloud, App Store, system updates?** The project pins macOS 27.3 (26C5035r); system updates are not supported; Apple account
  services: [docs/FAQ.md](docs/FAQ.md).
- **Can it damage the tablet? Can I go back to Android?** The project never writes firmware, calibration or any `_b` partition;
  you can go back to Android at any time with your own Android boot set (INSTALL.en.md, "Recover").
- More: [docs/FAQ.md](docs/FAQ.md), [docs/known-issues.md](docs/known-issues.md), [release notes](docs/release-notes/v0.2.0-dp2.en.md).

## How it works

ABL → BootShim → UEFI firmware (Mu-Silicium / piano-uefi's `pianoPkg` with this repository's deltas) → the UniXNU payload and menu
→ DarwinBoot → XNU 27.3 (the k27 source tree + `patches/k27`, `patches/k273`) with this repository's native kexts. The kernel
collection links only this repository's kexts (`configs/k27-native-kexts.txt`, checked before and after the link by
`tooling/k27/check-native-kexts.py`). UniXNU, Mu-Silicium, piano-uefi, DarwinBoot and the SoC module are pinned dependencies
(`unixnu.lock`, `feeds.toml`), not forks. Architecture: [docs/architecture.md](docs/architecture.md); boot chain and debugging
without a screen: [docs/bringup-debugging.md](docs/bringup-debugging.md); repository map: [docs/PROJECT-MAP.md](docs/PROJECT-MAP.md);
drivers: [docs/drivers/README.md](docs/drivers/README.md); building: [docs/building.md](docs/building.md); CI and releases:
[docs/ci.md](docs/ci.md).

| Path | What |
|---|---|
| `package/` | the native kexts (each inert without its boot argument) |
| `patches/`, `firmware/` | the k27/k273 kernel series; the deltas to the UEFI, Mu-Silicium and UniXNU |
| `configs/`, `dts/` | the kext list, the ADT identity and display node, the kernel config; the hardware description for the ADT |
| `tooling/` | builds, RAM images, the install (`persist/`), the test loop (`native/`), reproduction (`repro/`), the experimental Linux build (`linux-build/`) |
| `skills/install-piano-macos/` | the command-level install guide for a coding agent |
| `private/`, `out/` | ignored by git: keys, per-unit data; build outputs |

A RAM boot image is at most 250,000,000 bytes (ABL loads the whole image into a 256 MiB region; `IMAGE_MAX_BYTES` in
`tooling/bootimg/build-ram-images.py`).

## Contributing and reporting

[CONTRIBUTING.md](CONTRIBUTING.md); security issues: [SECURITY.md](SECURITY.md). Use the issue forms and remove serial numbers, MAC
addresses, calibration files, keys and Wi-Fi network names before posting. Changes: [CHANGELOG.en.md](CHANGELOG.en.md).

## Credits

UniXNU, Mu-Silicium and piano-uefi, DarwinBoot, macOS-DroidVM, Mesa/Turnip, metal2vulkan and AdrenoMetal, the companion Ubuntu port,
and every project listed with its licence in [NOTICE.md](NOTICE.md). `scripts/fetch-pins.py` was first written by
SorasakiHinaHusband (pull request #2).

## Licence and disclaimer

GPL-2.0-or-later, Copyright (c) 2026 Leo Zhang, unless a file's SPDX header, a package's `LICENSE` or an `UPSTREAM` file says
otherwise; our patch series for the BSD-licensed UniXNU/EDK2 trees stay BSD-2-Clause-Patent; every exception is in
[NOTICE.md](NOTICE.md). Vendor firmware, Apple software, partition images, keys, per-unit calibration and local network or
storage details are never in this repository; what you build from Apple's files is for your own device and may not be
redistributed.

This project is not affiliated with, endorsed by or sponsored by Apple, Qualcomm or Xiaomi. macOS and Mac are trademarks of
Apple Inc.; Snapdragon is a trademark of Qualcomm; Xiaomi is a trademark of Xiaomi. Use at your own risk; no warranty. Using
macOS is subject to Apple's software licence agreement.

## 关注与支持 / Follow & Support

欢迎在小红书关注作者：**爸爸的魔法工坊**（小红书号：947800577），分享项目进展和折腾日常。

Follow the author on Xiaohongshu (RED): 爸爸的魔法工坊 (ID 947800577) for project updates.

如果这个项目对你有帮助，欢迎扫码请作者喝杯咖啡，完全自愿，感谢支持！

If this project helps you, you can support the author with a small tip via WeChat Pay or Alipay. Entirely optional — thank you!

<table align="center">
  <tr>
    <td align="center"><img src="docs/media/follow-xiaohongshu.png" width="200" alt="Xiaohongshu"><br>小红书 Xiaohongshu</td>
    <td align="center"><img src="docs/media/support-wechat.png" width="200" alt="WeChat Pay"><br>微信支付 WeChat Pay</td>
    <td align="center"><img src="docs/media/support-alipay.png" width="200" alt="Alipay"><br>支付宝 Alipay</td>
  </tr>
</table>

感谢赞助：Accelerator、内陆卡卡

Thanks to our sponsors: Accelerator, 内陆卡卡
