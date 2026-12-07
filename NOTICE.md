# NOTICE

UniXNU-piano — native macOS 27 for the Xiaomi Pad 8 Pro (SM8750).

The code in this repository is GPL-2.0-or-later, Copyright (c) 2026 Leo
Zhang, unless a package's `LICENSE`, a file's SPDX header or an `UPSTREAM`
file says otherwise (see `LICENSE`). This notice lists every vendored or
derived part with its upstream repository, pinned commit and licence, and
every exception that keeps a permissive licence. Per-directory details
(what was taken, what was changed) live in each directory's `UPSTREAM`
file; upstream licence texts are carried beside the code they cover.

Owner decisions (2026-12-01): Droid-VM/macOS-DroidVM is the owner's own
project (Copyright (c) 2026 Leo Zhang), so every part derived from it —
including the files whose upstream commit did not declare licence terms
(`tooling/k27/` glue, `tooling/k273/systemos-shims/`,
`tooling/metal/turnip-a830/plugin/`) — is the owner's code; and the
repository's own code is relicensed to GPL-2.0-or-later for
v0.1.0-dp1 (strong copyleft: whoever distributes a modified version must
publish its source; the owner may dual-license). The macOS-DroidVM-derived
files keep their UniXNU-droidvm contributors attribution and follow the
same GPL-2.0-or-later terms.

## Exceptions that keep a permissive licence

- `patches/` and `firmware/patches/` (our patch series for the UniXNU
  kernel trees, EDK2/Mu-Silicium and DarwinBoot) stay BSD-2-Clause-Patent:
  they are meant to stay upstreamable to those BSD-licensed trees and are
  compiled into the firmware image and kernel the user builds from them
  (`patches/LICENSE`, `firmware/LICENSE`).
- `firmware/selector/` and `firmware/bootmenu/` stay BSD-2-Clause-Patent:
  they are compiled into the UniXNU/EDK2 firmware image (a BSD-only build)
  (`firmware/LICENSE`).
- `dts/piano.dts` keeps its BSD-3-Clause header: it is written for
  UniXNU's `devicetree.generate`.
- The turnip-a830 Mesa patch series (`tooling/metal/turnip-a830/mesa/`) is
  meant for upstream Mesa and stays MIT like Mesa; the vendored frontend
  (`turnip-a830/frontend/`) and the NativeAdreno ABI glue
  (`NativeAdrenoABICompat.h`) are MIT.
- Mixed-provenance packages whose licences carry third-party copyright
  claims stay BSD-2-Clause-Patent entirely: `PianoA830` (board glue
  derived from UniXNU-Pagani and macOS-DroidVM), `PianoVideo` (with the
  UniXNU-sheng FatVolume/QcomMdt files taken through PianoPower), and
  `PianoVideo/vt/` (the UniXNU-droidvm-piano DEC1745 carve-out).
- The UniXNU-family vendored packages stay BSD-2-Clause-Patent:
  `PianoBluetooth` (QcaBluetooth's `QbtTty.c`), `PianoKeyboard`
  (UniXNU-sheng `Wn8030`), `PianoPower` (SM8550 `Qcom*` copies),
  `PianoSensors` (UniXNU-Pagani drivers), `PianoTouch` (NativeGeniSpi),
  `PianoWifi` (the SM8550/WCN7850 path), `NativeRamBlock`, `NativeUfs`,
  `AppleKeyStoreState`, `SoftwareAES` and `tooling/bootimg/darwinboot/`
  (DarwinBoot's `packed_ramdisk.py` verbatim).
- `PianoMicNS` own code is GPL-2.0-or-later, but `PianoMicNS.c` keeps its
  BSD-2-Clause-Patent header (the UniXNU-sheng AudioServerPlugIn
  skeleton, UniXNU contributors) and `third_party/rnnoise/` keeps
  BSD-3-Clause.
- `data/*/`, `data/usb-xhci/`: the register tables (`*.tbl`) derived from
  the pinned Linux GPL-2.0 reference keep their GPL-2.0-only terms
  (`data/LICENSE`); the metadata files are the repository's own.
- `third_party/irext/` stays MIT; the Flipper-IRDB artifacts stay
  CC0-1.0 (`tooling/ir/licences/ATTRIBUTION.md`).

## Vendored and derived directories

Every directory with an `UPSTREAM` provenance file:

| Directory | Licence | Upstream (pinned commit) |
|---|---|---|
| `package/ARMPlatformStandIn/` | GPL-2.0-or-later | Droid-VM/macOS-DroidVM `11ac316b789d81fc9f734e15645456f536c05141` (`ARMPlatformStandIn.cpp` unchanged; the stand-in keys files are our own) |
| `package/AppleKeyStoreState/` | BSD-2-Clause-Patent | UniXNU/AppleKeyStoreState `58e5461ed3b751e4c91426b72d8686419abe9550` |
| `package/NativeGopDisplay/` | GPL-2.0-or-later | Droid-VM/macOS-DroidVM `11ac316b789d81fc9f734e15645456f536c05141` (`DroidVMDisplay.cpp`) |
| `package/NativeRamBlock/` | BSD-2-Clause-Patent | Droid-VM/UniXNU `2e61915` (`drivers/NativeRamBlock`) |
| `package/NativeSoftGpu/` | GPL-2.0-or-later | Droid-VM/macOS-DroidVM `11ac316b789d81fc9f734e15645456f536c05141` (`DroidVMGpuKext.cpp`) |
| `package/NativeSoftMetal/` | GPL-2.0-or-later | Droid-VM/macOS-DroidVM `11ac316b789d81fc9f734e15645456f536c05141` (`NativeAdrenoMetalPlugin.mm`) |
| `package/NativeUfs/` | BSD-2-Clause-Patent | UniXNU-Odin3 `6d58c09` (`modules/Pagani/drivers/NativeUfs`) + UniXNU/ShengUfs `b11de87c234cf4b8f80a8160fb15e6f37a8e5d0c` |
| `package/PianoA830/` (board glue) | BSD-2-Clause-Patent | our own glue around the vendored parts below (mixed provenance: board files derived from UniXNU-Pagani and macOS-DroidVM) |
| `package/PianoA830/adreno830/` | MIT | Shad0w23333/Adreno830 `1a1321056ffc5428ae925f4680093718b46ca7c2` (137 files byte-equal; GPL drivers read as the specification only, nothing copied) |
| `package/PianoA830/kits/AdrenoPM4/` | MIT | UniXNU/AdrenoPM4 `282606b528b2595bc4274ea7490b62b323f35a5f` |
| `package/PianoA830/kits/ArmSmmu4K/` | MIT | UniXNU/ArmSmmu4K `3ba92451bd44bb742d11758fbfcd3a446ecad685` |
| `package/PianoAudio/` | GPL-2.0-or-later | our own code (takes from this repository's `package/PianoWifi` only) |
| `package/PianoAuto/` | GPL-2.0-or-later | our own code; nothing copied from elsewhere |
| `package/PianoBacklight/` | GPL-2.0-or-later | our own code; design follows UniXNU-sheng `00ba90984e831e4c6ce30ec3d8a56e6434e9f1af` |
| `package/PianoBluetooth/` | BSD-2-Clause-Patent | UniXNU/QcaBluetooth `effe4ec5c57cd400a5f818b21c9903fef237edbc` (`QbtTty.c`, `qbt_transport.h`) + UniXNU-sheng `0eea3a200aa426ab282b61a956c8013deb74b68a` |
| `package/PianoCamera/` | GPL-2.0-or-later | our own code |
| `package/PianoDp/` | GPL-2.0-or-later | our own code |
| `package/PianoDpu/` | GPL-2.0-or-later | our own code |
| `package/PianoDwc3/` | GPL-2.0-or-later | our own code; re-implemented from Project-SunUEFI `4ef87402e9d58465af871e4c4f4a5de87599d81c` (facts only) |
| `package/PianoIR/` | GPL-2.0-or-later | our own code (compiles this repository's `GeniSpi.c/.h` unchanged) |
| `package/PianoInput/` | GPL-2.0-or-later | Droid-VM/macOS-DroidVM `11ac316b789d81fc9f734e15645456f536c05141` (`DroidVMInput.cpp` as `PianoHIDDevice`) |
| `package/PianoKeyboard/` | BSD-2-Clause-Patent | UniXNU-sheng `00ba90984e831e4c6ce30ec3d8a56e6434e9f1af` (`Wn8030.c/.h`) + our own |
| `package/PianoMicNS/` | GPL-2.0-or-later (own code) | UniXNU-sheng `00ba90984e831e4c6ce30ec3d8a56e6434e9f1af` (`hal/ShengAudioPlugIn.c` skeleton) + our own; `PianoMicNS.c` keeps BSD-2-Clause-Patent |
| `package/PianoMicNS/third_party/rnnoise/` | BSD-3-Clause | xiph/rnnoise `6cbfd53eb348a8d394e0757b4025c6ded34eb2b6` (v0.1.1; `COPYING`, `AUTHORS` included) |
| `package/PianoNullEthernet/` | GPL-2.0-or-later | Droid-VM/macOS-DroidVM `0855e2a` (`DroidVMEthernet.cpp`, virtio transport removed) |
| `package/PianoPolicy/` | GPL-2.0-or-later | our own code; nothing copied from anywhere |
| `package/PianoPower/` | BSD-2-Clause-Patent | UniXNU-sheng `00ba90984e831e4c6ce30ec3d8a56e6434e9f1af` (SM8550 `Qcom*` files, unchanged copies) + Adreno830 SCM client |
| `package/PianoSensors/` | BSD-2-Clause-Patent | Shad0w23333/UniXNU-Pagani-Drivers `3d570b7653bf9831def8fe49b339b42990508d83` (portable protocol code) |
| `package/PianoThermal/` | GPL-2.0-or-later | our own code over Adreno830 `1a1321056ffc5428ae925f4680093718b46ca7c2` tsens facts/files |
| `package/PianoTorch/` | GPL-2.0-or-later | our own code |
| `package/PianoTouch/` | BSD-2-Clause-Patent | Droid-VM/UniXNU `b5399b5646c4d7415deec6d887fd51715a97a024` (NativeGeniSpi copied) + macOS-DroidVM DroidVMInput + Project-SunUEFI; `TouchMatrix.h` follows piano-thp `nvt_touch_core.cpp` (Apache-2.0, facts only) |
| `package/PianoUsbHost/` | GPL-2.0-or-later | our own code |
| `package/PianoUsbHostStandIn/` | GPL-2.0-or-later | our own code |
| `package/PianoVideo/` | BSD-2-Clause-Patent | our own code (QcomIris / Sm8550VideoCc used as read-only comparisons only, not vendored; mixed provenance — see the exceptions above) |
| `package/PianoVideo/vt/` | BSD-2-Clause-Patent | UniXNU-droidvm-piano `706338e309b410a1f04d87eb3ae009612577aedf` (3-file VT frontend, the DEC1745 carve-out) |
| `package/PianoWifi/` | BSD-2-Clause-Patent | UniXNU-sheng `00ba90984e831e4c6ce30ec3d8a56e6434e9f1af` (SM8550 + WCN7850 path) + our own |
| `package/PianoXhciHost/` | GPL-2.0-or-later | our own code |
| `package/SoftwareAES/` | BSD-2-Clause-Patent | UniXNU/SoftwareAES `4a45326da5c2cd6fe6813d79ee43db20805628af` |
| `third_party/irext/` | MIT | github.com/irext/core `471f9688a6639dab16b74c7be26e02a3dbd359b2` (verbatim copy, `LICENSE.txt` included) |
| `tooling/bootimg/darwinboot/` | BSD-2-Clause-Patent | UniXNU/DarwinBoot `8544957e04bdc43e2aac9243764ac16979f15c42` (`packed_ramdisk.py` verbatim) |
| `tooling/k27/` | GPL-2.0-or-later | Droid-VM/macOS-DroidVM `11ac316b789d81fc9f734e15645456f536c05141` (`build-native-kext.py`, `NativeKextGlue.cpp`); the kext build recipes and policy headers are our own |
| `tooling/k273/systemos-shims/` | GPL-2.0-or-later | Droid-VM/macOS-DroidVM `11ac316b789d81fc9f734e15645456f536c05141` (`overlay/systemos-shims/sbin`) |
| `tooling/kc/` | GPL-2.0-or-later | our own code; Droid-VM/macOS-DroidVM `abcbc18f4791b9cd4a3b2a52c92ef8382435376d` as the behavior reference (the pinned files did not declare licence terms) |
| `tooling/kernel/` | GPL-2.0-or-later | our own build tooling over XNU `xnu-12377.121.6` (below); recipe follows Droid-VM/UniXNU and Droid-VM/macOS-DroidVM |
| `tooling/metal/` | GPL-2.0-or-later / MIT | Droid-VM/mesa `cecc0e96d7193c72356a31abb0cc589e4fc0415e` + UniXNU-turnip patch sets (digest-pinned; the Mesa tree itself is fetched at build time and never committed); `turnip-a830/frontend/` MIT (NativeMetal contributors), the Mesa patch series MIT, `turnip-a830/plugin/` GPL-2.0-or-later (macOS-DroidVM contributors, Leo Zhang) |
| `tooling/metal/nam-ssbo-range/` | GPL-2.0-or-later / MIT | our own NativeAdrenoMetal `nam-ssbo-range` source of v0.2.0-dp2 (bridge and frontend patches under per-file SPDX headers — MIT, BSD-2-Clause-Patent or GPL-2.0-or-later; per-part origins in its `NOTICE`); the adapter snapshot `source/work/adapter/` and `turnip-a830/frontend/` MIT (NativeMetal contributors); the bridge is built over steelbrain/metal2vulkan `624bab3918de5b978e1101517abca2b4fa426565` (GPL-2.0-or-later OR LGPL-3.0-or-later; fetched at build time, never committed) |
| `tooling/linux-build/` | per file: BSD-2-Clause-Patent; `apple_aea.py` and `patches/*.patch` GPL-2.0-only (headers unchanged; owner decision 2026-12-05) | yzddmr6/onepluspad-2pro-macos (`tools/apple_aea.py` at `d3fd1db2a4f42b64acdaab2bb072695a539c533d`; per-file origins in `tooling/linux-build/NOTICE.md`); `apple_aea.py` derives from GunyahVM `src/gunyahvm/macos_aea.py`, format after blacktop/ipsw `pkg/aea` (MIT, reimplemented) |
| `tooling/android/PianoBoot/` | GPL-2.0-or-later (our own app); `gradle/wrapper/gradle-wrapper.jar` Apache-2.0 | our own code; the Gradle wrapper jar is the stock Gradle Wrapper (Apache-2.0), **unmodified upstream binary**, SHA-256 `76805e32c009c0cf0dd5d206bddc9fb22ea42e84db904b764f3047de095493f3`, used with the Gradle 8.10.2 distribution (`gradle-wrapper.properties`) |

## Kernel and firmware bases (our patches only, pinned by `unixnu.lock`)

No upstream source text is committed under `patches/`, `firmware/patches/`,
`dts/` or `configs/` — they carry our own patch series and board definitions
against these pinned upstreams:

- Apple XNU `xnu-12377.121.6` — apple-oss-distributions `ac9718fb1af618d5ce8678d0dc6e8a58f252216f` (APSL-2.0; the kernel is a user-side build from the user's own sources, never shipped here).
- UniXNU/UniXNU `d830d23b0d19c9322d906c21afeca1d6c54aeffe` and IssacL04/UniXNU-sm8750-common `feaa135df4763e3c19a155402e6b17b124a12e13` (BSD-2-Clause-Patent community layers).
- Project-Silicium/Mu-Silicium `e51cd877e31c8fbb322032dc4cb6715e83d25ad3` with mu_basecore `cfb93724a06ff86ff5ba971413368a7809ee42a5` (BSD-2-Patent/BSD-3-family EDK2 layers); UniXNU/ArmDTPlatform `e8bd8d5de395c6cbc00d762c1bef57dbd15a448d`.
- xiaomi-pad-8-pro-development piano-uefi `31545f9392d5f5c2acae14cec2fa3a0aa1de51d4` (BSD-2-Clause-Patent; the selector follows its contract, and its GPL-2.0 `keys.c` is deliberately not used — see `firmware/selector/NOTICE.md`).

## Data tables (GPL-2.0-derived register data, no source text)

`data/panel/`, `data/camera/` and `data/dp/` hold register sequences
extracted from the pinned Linux reference `yzddmr6/linux-sm8750-piano`
(branch `piano/dev`; panel `83f0f89bed14a0cb7d582a26e72bced0387870f4`,
camera and DP `7f8d6bedde479a01f4a05d6d0581b43c7fd20a01`, Linux GPL-2.0).
Only numeric register tables are stored, with per-file SHA-256 in each
directory's `MANIFEST` and provenance in its `README.md` (owner data
decision of 2026-11-12); they keep their GPL-2.0-only terms
(`data/LICENSE`).

## Build-time-only inputs (fetched, never committed or shipped)

- Linux `Ath12kWifi` (GPL-2.0) — fetched at build time for the Wi-Fi comparison (`docs/drivers/wifi.md`); absent from the tree.
- Qualcomm `QcomIris` / `Sm8550VideoCc` — read-only comparison references (`package/PianoVideo/UPSTREAM`); absent from the tree.
- IRext database artifacts (MIT) and the Flipper-IRDB remote database (CC0-1.0, `d126fb1b6f1e114c52b4a8c19839ea65e3a9c24d`) — build-time fetches; terms in `tooling/ir/licences/ATTRIBUTION.md`.

## Other attributions

- `scripts/fetch-pins.py` was first written by SorasakiHinaHusband (pull request #2); it carries this repository's licence (GPL-2.0-or-later).
- `tooling/camera/extension/` is our code based on UniXNU-piano `87bc68f2` (BSD-2-Clause-Patent); it carries this repository's GPL-2.0-or-later.
- Boot-picker sprites and icons are generated from neutral self-drawn art committed in this repository; the picker's font masks are derived from rasterizations of the Apple system font.
- Toolchain outputs are built with Apple's Xcode/KDK toolchain; no Apple binary payload is committed to or distributed by this repository.
