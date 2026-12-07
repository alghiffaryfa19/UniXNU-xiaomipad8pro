# CI and releases

GitHub Actions on GitHub-hosted runners only (no self-hosted runner). The draft release uses the built-in job token; optional download
headers are supplied by `PIANO_KDK_AUTH` and `PIANO_BUILD_INPUTS_AUTH`.
The official actions run on Node.js 24 (`checkout@v7`, `upload-artifact@v7`, `download-artifact@v8`).

| Workflow | When | Runner | What |
| --- | --- | --- | --- |
| [`checks.yml`](../.github/workflows/checks.yml) | every pull request, every push to `main`, by hand | ubuntu-24.04, macos-26 | privacy scan, pinned sources, self-tests |
| `dependencies.yml` | monthly (1st, 05:23 UTC), by hand | ubuntu-24.04, macos-26 | pins still fetch, pins behind upstream (report), Apple OSS pins, the IPSW index, the runner's toolchain |
| `build.yml` | by hand, or called by `release.yml` | macos-26 | the FD (hash only), the k27 native kernel, our kexts |
| `release.yml` | a pushed `v*` tag, or by hand with a tag | ubuntu-24.04 + `build.yml` | a **draft** release of our binaries, recipes, SHA-256 manifests and the install skill |

`.github/dependabot.yml` adds monthly update pull requests for the actions themselves.

## What never leaves a runner

- **Apple content.** CI fetches the pinned vma2 and mac17j kernelcache members by HTTP range from Apple. The KC bases,
  KDK headers and native header inputs live under the runner's temporary directory. Cleanup runs at the end of the job,
  including after a failure. The upload allowlist contains the two native kernels, native kext objects and build manifests.
- **The FD.** It bundles third-party DXEs from piano-uefi's `Binaries/piano`, so only its SHA-256 is uploaded and released.

## checks.yml

The workflow uses GitHub-hosted runners with read-only contents permission and cancels superseded runs on the same ref.
[Checks workflow](../.github/workflows/checks.yml)

- **Privacy, `ubuntu-24.04`, 10 min.** The job checks out full history and runs the scanner's self-test. With a valid PR base or
  push-before commit, `--diff BASE` scans added lines, commit messages and added or modified file types. The whole-tree scan runs
  regardless of base availability on a successful job. The scanner checks for private paths, network identifiers, personal e-mail,
  credentials and disallowed payload or build-output file types. Its exceptions are in the allowlist or marked `privacy-scan: ok`.
  [Scanner](../scripts/ci/privacy-scan.py) · [Scanner tests](../scripts/ci/test-privacy-scan.py) · [Allowlist](../scripts/ci/privacy-scan.allow)
- **Pinned sources, `ubuntu-24.04`, 20 min.** `scripts/fetch-pins.py --verify` checks each source and submodule commit
  in `unixnu.lock`. The kernel build verifies the ordered baseline patch digests as it consumes them.
  [Source verifier](../scripts/fetch-pins.py) · [Lockfile](../unixnu.lock) · [Baseline pins](../tooling/repro/k27-baseline-patches.json)
- **Host self-tests, `macos-26`, 60 min.** Homebrew installs `mtools` for FAT images, `llvm` for the freestanding selector
  build, and `ffmpeg` for the video host tests. The runner discovers tracked Python, shell and C/C++ host tests under
  `package/`, `tooling/`, `firmware/` and `scripts/`. It gives each command up to 1,500 seconds, an empty `HOME`, and an
  environment filtered of `PIANO_*`, `TURNIP_*`, `K27_*`, `K273_*` and `KC_*` variables. The log ends with up to ten slowest commands,
  including compilation time. The `self-tests-report` JUnit upload runs with `if: always()` and 14-day retention.
  [Self-test runner](../scripts/ci/self-tests.py)
- **Real APFS pool capture.** The same macOS job separately runs `bash tooling/pool/test-pool-capture-check.sh --real-apfs`
  after the host suite. It creates and attaches fresh APFS disk images using `hdiutil` and `diskutil`. Test discovery also
  runs the script in its default mode with simulated disk commands and fixture headers. [Pool capture test](../tooling/pool/test-pool-capture-check.sh)

### Host test inventory (2026-11-27)

On that date, `python3 scripts/ci/self-tests.py --list` reported **162 runnable entries** (68 Python, 34 shell, 60 C/C++), **49 explicit
skips**, and **97 C/C++ files without a standalone build line** (`none`). The count is of runner entries. Suites can run
multiple tests, and the real APFS step is outside this count. [Self-test runner](../scripts/ci/self-tests.py)

The snapshot includes **39 `SUITE`** entries run by another test, **6 `ARGS`** entries that need arguments from a caller, and
**4 `INPUT`** entries that need local inputs. `KNOWN-FAIL`, `HEADER` and `TOOL` each have **0** entries.
[Skip list](../scripts/ci/self-tests.skip)

The self-test job fetches the DarwinBoot pin from `unixnu.lock`. The bootloader host tests apply the repository patches in a
temporary directory and check extra-RAM and parsing against synthetic fixtures. For a local run, set `DARWINBOOT` to a checkout
containing the pin. The entries below run through test discovery.

| Area | Discovered entry points |
| --- | --- |
| Repository integrity | [`test-repo-manifests.py`](../scripts/ci/test-repo-manifests.py) checks manifests, native descriptors and build wiring, patch hygiene, and shell syntax. [`test-doc-links.py`](../scripts/ci/test-doc-links.py) checks tracked Markdown paths and heading anchors, plus driver-index coverage. |
| CI tooling | [`test-privacy-scan.py`](../scripts/ci/test-privacy-scan.py) covers scanner rules and Git diffs. [`test-fetch-pins.py`](../scripts/ci/test-fetch-pins.py) uses local Git fixtures for pin validation, fetch and recovery. [`test-self-tests.py`](../scripts/ci/test-self-tests.py) covers discovery, timeouts, JUnit output and duration reporting. |
| Boot and release | [`test-home-ram-boot.py`](../scripts/ci/test-home-ram-boot.py) checks paths and checksums with simulated fastboot. [`test-verify-ram-images.py`](../tooling/bootimg/test-verify-ram-images.py) exercises the offline image verifier. [`test-partition-safety.py`](../tooling/persist/test-partition-safety.py) covers partition and installed-identity guards with fixtures. [`test-release-assets.py`](../tooling/ci/test-release-assets.py) checks release assembly and refusal cases. |
| Kernel collection | [`test-check-kc-output.py`](../tooling/kc/tests/test-check-kc-output.py) exercises fileset, alignment, XML and override preflight checks with synthetic inputs. [`test-owned-kc.py`](../tooling/kc/tests/test-owned-kc.py) tests the owned layout and linker with synthetic collections. [`test-native-image.py`](../tooling/k27/test-native-image.py) covers the build handoff and rejects an invalid final collection after compaction. |
| Audio and power | [`PianoAudio/tests/run-audio-host.sh`](../package/PianoAudio/tests/run-audio-host.sh), [`PianoPower/tests/run-platform-host.sh`](../package/PianoPower/tests/run-platform-host.sh), and [`test-extractors.py`](../tooling/audio/test-extractors.py). |
| Camera | [`PianoCamera/tests/run-camera-host.sh`](../package/PianoCamera/tests/run-camera-host.sh), [`tooling/camera/extension/tests/run-camera-provider-host.sh`](../tooling/camera/extension/tests/run-camera-provider-host.sh), [`test-camera-parsers.py`](../tooling/camera/test-camera-parsers.py), and [`test-diagnostic-host.py`](../tooling/camera/diagnostic/test-diagnostic-host.py). |
| Graphics, video and display | [`test-metal-host.py`](../tooling/metal/test-metal-host.py), [`PianoVideo/tests/run-bringup-host.sh`](../package/PianoVideo/tests/run-bringup-host.sh), [`PianoDp/tests/run-dp-host.sh`](../package/PianoDp/tests/run-dp-host.sh), [`test-dp-phy-tables.py`](../tooling/dp/test-dp-phy-tables.py), and [`piano-frametime/run-tests.sh`](../tooling/native/piano-frametime/run-tests.sh). |
| IR, brightness and torch | [`build-native-piano-ir.sh`](../tooling/k27/build-native-piano-ir.sh) (runs `PianoIR/tests/ir_host.cpp` and `PianoIR/tests/enc_host.c` under ASan/UBSan, plus `check-pianoir-setpower.py` on the built object — every GCC-map touch in `setPowerState` gGcc-guarded — and `setpower_host.cpp`, the kOn-before-run() mocked-map test, and the FIFO-PIO TX-mode source gate: no SE DMA master, no SMMU bypass apply, no DMA buffer in `PianoIR.cpp`, GeniSpi.c sha256-pinned), [`piano-brightness-sync/tests/run-sync-host.sh`](../tooling/native/piano-brightness-sync/tests/run-sync-host.sh), and [`piano-torch/test-cli.sh`](../tooling/native/piano-torch/test-cli.sh). |

The inventory also covers UFS and durability, DPU readback and scanout, the GOP display and `gop-shot`, input and sensors,
USB, Wi-Fi and Bluetooth, long boot arguments and ADT merge, ESP tooling, and userland staging.

### Adreno830 host suite

The suite fetches the public `ArmSmmu4K`, `AdrenoPM4` and `AdrenoFirmware` kits with `scripts/fetch-pins.py --only`. It checks
each checkout's HEAD against `unixnu.lock` and adds PianoA830's `ArmSmmu4KPaged.c/.h` to the staged SMMU kit. The ArmSmmu4K pin
matches the driver's fixed-pool API. The kits and test binaries share a temporary directory, and the 1,500-second budget
covers the fetch, compile and run with ASan and UBSan.
[Adreno830 CI wrapper](../scripts/ci/adreno830-host.py) · [Lockfile](../unixnu.lock) · [Kit provenance](../package/PianoA830/UPSTREAM)

The suite covers the tier allocator, paged SMMU, PM4 submission, HFI votes and recovery, among other host checks.
It runs the SHA-256 test vectors and synthetic firmware tests. Validating stock gen80000 images locally requires
the stock images and the matching pin file, supplied to the runner with `--firmware` and `--pins`. The suite skips
`test_a830regs`, whose comparison needs the unpublished Mesa register export under `docs/inputs/regs`, and the
kernel-object check, which needs a built UniXNU tree. The standalone register-header checks still run. Two timing tests run
only locally: `test_a830fence` (a sliced wait of at least 40 ms) and `test_p1wire` (a parallel wiring speedup), which a loaded
3-core hosted runner cannot guarantee. [Adreno830 CI wrapper](../scripts/ci/adreno830-host.py)

Locally: `python3 scripts/ci/privacy-scan.py [--diff BASE]`, `python3 scripts/ci/self-tests.py [--list] [--only SUBSTR]`,
`python3 scripts/fetch-pins.py --verify`. To repeat the Adreno830 fetch and suite on a Mac with Xcode:

```sh
SELFTEST_TIMEOUT=1500 python3 scripts/ci/self-tests.py --only package/PianoA830/adreno830/tests/run-host-tests.py
```

## The k27 tree

Both native lines use the standalone build under `K27_BUILD_ROOT`, which defaults to `out/kernel-build` for
local builds. The original macOS-DroidVM commit remains the origin of baseline patches 0001–0049. The driver reads only those
pinned files from that commit or an explicitly supplied `K27_BASELINE_DIR`. The old patched tree is documented for provenance.
[Standalone inputs](#phase-3-standalone-kernel-build) · [Historical delta](../patches/k27-tree/README.md)

### Deprecated overrides

An explicitly exported `PIANO_K27_TREE` can select existing kernel objects and headers when `K27_RECIPE_DIR` is unset.
`K27_BUILD_ROOT` selects standalone kernel builds even when the legacy variable is present. For a legacy relink, export
`PIANO_K27_TREE` and supply the old patch tag to `prepare-k27-tree.sh`. `K273_TREE` can select an existing legacy
relink for `build-k273-image.sh`. The legacy CI stages can take `K27_DIR` pointing to a prepared legacy tree.
`KC_BUILDER` can still select an explicit standalone script or a builder inside an explicitly selected legacy tree.
Standalone paths and environment overrides take priority over legacy defaults.

### Kernel collection tools

`tooling/kc/build-kc-k27.sh` uses the repo-owned linker, layout checker and keep list. Pass an explicit `KC_BASE` and linked
kernel. The standalone path verifies the vma2 pin for `KC_LINE=k27` and the mac17j pin for `KC_LINE=k273` before layout and linking. The wrapper uses
`KC_NATIVE_PLACEMENT=best-fit` by default and accepts `first-fit` for compatibility. Set `KC_NATIVE_CONST_TO_TEXT=1` to move
relocation-free constants into `__TEXT`. The linker binds AMFI's `_PAGE_SHIFT_CONST` reference against the new kernel by
symbol and carries the pointer's authentication fields forward. [KC tools](../tooling/kc/) · [Attribution](../tooling/kc/UPSTREAM)

The collection writer always serializes `__PRELINK_INFO,__info` with `plistlib.FMT_XML`. The final validator checks the arm64
fileset header, load command bounds, 16 KiB segment alignment and that section's XML and expected bundle IDs after any LINKEDIT
compaction. An explicit `KC_BUILDER` can select a legacy builder. Tree-relative overrides use the tree's working directory,
layout and keep list. The two legacy wrapper names require the tree serializer's preflight. An override named
`kc-build273-piano.py` also selects the mac17j pin automatically. [KC validator](../tooling/kc/check-kc-output.py)

```sh
KC_LINE=k273 KC_BASE="$MAC17J" KC_COMPACT_LINKEDIT=1 \
  bash tooling/kc/build-kc-k27.sh "$LINKED_KERNEL" "$OUTPUT" "$DESCRIPTOR"
python3 tooling/kc/kc_layout.py "$MAC17J" "$REFERENCE_KERNEL" --natives tooling/k27/kext --write "$BUILD_DIR/segaddrs.sh"
python3 tooling/kc/check-kc-output.py "$OUTPUT" "$DESCRIPTOR"
```

The layout command writes matching linker flags and JSON with the SHA-256 of the base and reference kernel. The linker
takes its top-level data starts from the base and linked kernel. It checks an explicit `KC_SEGADDRS_JSON` for matching starts.
The standalone relink writes the pair in its build directory and supplies the shell file to the native XNU recipe.
The 27.3 build record includes the hashes of the owned layout sources and keep list. Records from Phase 1 can still be
verified against the original layout patch digest. [Layout planner](../tooling/kc/kc_layout.py) · [Input plan](#phase-1-input-plan)

### Phased migration

[Backlog section 3 item 3](BACKLOG-hardware.md#3-order-does-not-preempt-the-power-work) tracks removal of the macOS-DroidVM build dependency.
The [file-by-file inventory](k27-tree-audit.md) records the direct and transitive consumers, existing replacements,
owned-script candidates and inputs that need independent verification.

1. **Pin the inputs — complete.** The [input plan](#phase-1-input-plan) verifies external files and the producing build's
   record. `unixnu.lock` pins the public git sources, the baseline manifest pins individual patch bytes in order, and
   `tooling/repro/pins.json` pins both Apple KC bases. The 27.3 layout, native image and KC build entry points verify mac17j
   before consumption, including path overrides. Host fixtures cover missing inputs, wrong variants, changed bytes,
   retargeted symlinks and patch order, along with the KC's XML requirement.
2. **Own the KC linker and inspection helpers — complete.** The repo owns the KC linker, top-level fileset emitter, native
   object linker, layout planner and read-only Mach-O, vtable, disassembly and framebuffer ABI tooling. These replace the
   two release-specific tree wrappers. The implementations preserve the behavior of the original paths and the three KC
   patches. The tree copies with undeclared license terms served as comparison inputs. The release recipe archives the
   local tools with their copyright, redistribution terms, disclaimer and patent grant. The native image and every listed
   ABI caller use the local tools. [Test evidence](#phase-2-host-verification) · [Attribution](../tooling/kc/UPSTREAM) · [License](../tooling/kc/LICENSE)
3. **Build XNU independently.** `K27_BUILD_ROOT` selects the standalone recipe through the CI kernel, 27.3 relink and
   CI kext entry points. Each line and variant gets its own XNU checkout, object directory and platform archives. The
   ordered series verifies upstream 0001–0049 and local 0050–0052, takes 0053 onward from `patches/k27/`, and inserts the
   27.3 relink delta at the selected base patch level. The compile-recipe handoff supports the explicit header sets used by
   the native wrappers. [Standalone inputs and verification](#phase-3-standalone-kernel-build)
4. **Remove the side dependencies and cut over — implementation complete.** Seed tools use the packer from the
   independent DarwinBoot pin. SystemOS installs the byte-identical local shims. Metal builds the plugin locally with
   the repository adapter, frontend transform and IOGPU stub, plus verified external Mesa, frontend, bind-helper
   and bridge inputs. CI, release recipes and the install guides use the standalone paths.
   [Phase 4 verification](#phase-4-host-verification) · [Metal provenance](../tooling/metal/UPSTREAM)

### Phase 4 host verification

Run the host fixture suite with an empty home and `PIANO_K27_TREE` unset. It covers seed packing, the installed
SystemOS shim bytes and command dispatch, explicit Metal input digest refusals, root seed and trust pins, and the
27.3 image handoff. The userland suite ran its APFS seed, trust and staging cases with the same packer.

```sh
env -u PIANO_K27_TREE python3 tooling/repro/test-phase4.py
env -u PIANO_K27_TREE python3 tooling/k27/test-native-image.py
env -u PIANO_K27_TREE python3 tooling/userland/test-stage.py
```

The standalone vma2 and mac17j kernels passed their independent layout checks on Xcode 27.2.
All 27 default kext wrappers produced objects on each line in an empty-home run with verified local inputs.
The combined local replay was terminated after object production. The separate mac17j relink used a verified vma2
0065 reference. All 27 kexts linked, LINKEDIT compaction passed, and the resulting fileset, XML and Bluetooth
metadata checks passed. The 27.3 object archive passed its file allowlist.

A four-kext vma2 collection passed the final fileset and XML checks. The full vma2 image trial stopped in DWC3's
temporary collection link. The current A830 object needs `0x3bc10` bytes of contiguous native `__DATA`, while the
largest gap was `0x29a1c`.

Two cold Metal builds linked byte-identical Turnip and plugin binaries with the historical pinned Rust bridge.
Both stopped at the bundle path gate because that archive embeds build-host paths. The independent bridge producer
has host fixtures for its input manifest. Its Rust compilation and a full bundle check with a path-remapped bridge
remain to be verified. The hosted workflow still needs the input provisioning below. Tablet qualification is pending.

### Phase 2 host verification

The synthetic suite builds both one-page and two-page filesets with relocated native and codeless bundles, checks AMFI
rebinding and pointer authentication, and compares SHA-256 values against the legacy linker for three placement settings.
It verifies the generated layout pair and XML and checks
that an extra top-level segment can be dropped only when it contains no retained or linked segment. The native-image
handoff test covers the default builder, an explicit legacy override, mac17j pin enforcement and rejection of malformed
or binary metadata after compaction. [Synthetic linker tests](../tooling/kc/tests/test-owned-kc.py) · [Handoff tests](../tooling/k27/test-native-image.py)

The fixture comparator takes Apple bases, linked kernels, native descriptors and a legacy tree as read-only inputs. It stages
just the legacy scripts and patch deltas, compares the linked collections and native symbol maps, and can compare the
relink flags and the compacted 27.3 output. The flags and JSON addresses matched on both lines. Native class ABI checks
covered Audio2 on each line, the mac17j xHCI vtable and all three GOP display classes. The framebuffer header generated from
vma2 had the same C++ declarations, slot numbers, diversities and instance size as the legacy header. Its introductory
comments identify the new generator. [Fixture comparator](../tooling/kc/tests/compare-kc-fixtures.py)

The cases below matched byte for byte, including native and codeless metadata, fileset entries, AMFI rebinds and other fixups.
The native symbol maps matched too. The 27.0.1 fixtures used the 0065 kernel and USB-host A1. The 27.3 fixtures used the
0077 WC + ArmDTPlatform-options kernel and USB-host A2. Both used the pinned Apple bases and existing host-built objects.
The 27.0.1 fixture omitted the Wi-Fi pair to fit 0065's legacy data region and omitted PianoTouch in first-fit mode.
Bluetooth and USB-host metadata checks passed on each output.

| Line | Placement | Const to text | PianoIR | Linked KC SHA-256 | Compacted KC SHA-256 |
| --- | --- | --- | --- | --- | --- |
| 27.0.1 | first-fit | off | out | `8a39c3a400e9eedba924a733bca742a5aac94c799a3579e88e543ee1506975d5` | — |
| 27.0.1 | best-fit | on | out | `1eca1080a1ee10db519c352defb0b0df7df43316ba1b79d0919affa265c87974` | — |
| 27.0.1 | best-fit | off | in | `642c6f7fefdd4c3cc4c272bd00e4f8987f575cbe44f134879b77d0b413a2af7d` | — |
| 27.3 | best-fit | off | out | `08b2a223b3fc3d334e33c52eae84e1cd69c3143a7fa3d75a7fff647c5faa4193` | `8e178795d77087b9a3f8721cf3705d79120db57fe00204e58a1d3f92e56c00cf` |
| 27.3 | best-fit | on | out | `870f79cd35558c0689a6ab234abb8133e7a188ba2c8c963ada29e143a9adb526` | `e4c2bb963d06517f667dd5d65ab1c1ec670b8c5eb31adc8fd1f3375d30aad391` |
| 27.3 | best-fit | off | in | `4975ab5b301489a8c15d934e4d9bafa9f9ea9f6e219eaa1bf2d4ce69c2b8cd89` | `2e5aca7d60b91351822cfe212734f5c6d2101e30aa14e1702baea305513b2169` |

Explicit-base wrapper runs with an empty home directory reproduced the 27.0.1 best-fit and 27.3 compacted const-off digests.
Offline RAM verification passed for the 27.3 output in a temporary image with a synthetic seed. The 27.0.1 fixture passed
the payload hash checks. The verifier's current-root policy rejected its vma2 ADT.

```sh
python3 tooling/kc/tests/test-owned-kc.py
python3 tooling/kc/tests/compare-kc-fixtures.py k273 --legacy-tree "$LEGACY_TREE" \
  --base "$MAC17J" --kernel "$LINKED_KERNEL" --reference "$REFERENCE_KERNEL" --compact \
  "$NATIVE_DESCRIPTOR" "$CODELESS_DESCRIPTOR"
python3 tooling/bootimg/test-verify-ram-images.py
```

### Phase 3 standalone kernel build

Set `K27_BUILD_ROOT` to a dedicated scratch directory. The build creates `k27-native-0066` or `k273-native-0066`
under it, with distinct roots for WC and ArmDTPlatform-options builds. The 27.0.1 build defaults to the fixed vma2
layout. The 27.3 relink and the 27.0.1 WC build measure a 27.0.1 reference kernel and calculate the segment layout
against their pinned Apple base. The final layout verifier runs on every linked kernel. The driver reports the kernel
path on stdout and writes `kernel.build-record.json` with the source tree, ordered patches, toolchain, input and
archive digests, layout and recipe hashes. Compile recipes embed absolute paths. Build again in a new root after
moving the build or changing its inputs. [XNU content pin](../tooling/kernel/xnu.json) · [Attribution](../tooling/kernel/UPSTREAM)

| Input | Standalone contract |
| --- | --- |
| XNU | Apple `xnu-12377.121.6` at the `unixnu.lock` commit. The source verifier hashes the Git paths, modes and blob bytes before applying patches. `K27_SOURCE_REPO` can point to a read-only Git mirror. |
| Baseline patches | The driver fetches just 0001–0049 at the pinned commit, or reads them from `K27_BASELINE_DIR`. It verifies each SHA-256 before applying. The tracked 0050–0052 retain the original mail headers and hashes. |
| KDK and linker | Set `K27_KDK_HEADERS` and `K27_KDK_HEADERS_SHA256` for the prepared header subset with Tightbeam excluded. Set `LD_CLASSIC` and `LD_CLASSIC_SHA256` for the executable. Use `DEVELOPER_DIR` to select Xcode, `K27_GNU_SED_BIN` for GNU sed if needed and `JOBS` to limit parallelism. |
| Fakeroot | The driver builds headers and firehose from `unixnu.lock` sources in its scratch root. `K27_FAKEROOT` and `K27_FAKEROOT_SHA256` can select a verified prebuilt fakeroot. |
| Apple bases and layout | Set `K27_KC` for vma2 and `K273_KC` for mac17j. For 27.3 or WC, set `K27_REFERENCE_KERNEL` and `K27_REFERENCE_KERNEL_SHA256` for the reference used to size the layout. |
| Variants | `K27_TREE_TOP` sets the k27 base patch level. `PIANO_K27_GPU_TIER_WC=1` adds 0077 and makes it the default 27.0.1 patch level. `PIANO_K27_ARMDT_OPTIONS=1` adds the BH-2 patch to the pinned ArmDTPlatform source. |
| Native kext headers | Set `K27_KEXT_HEADERS` and `K27_KEXT_HEADERS_SHA256` for `inc-hid`, `inc-net-piano`, `inc-gfx` and `storage-abi/include`. Stage these as self-contained directories. The storage wrappers use the build's patched XNU `osfmk` by default. Set `K27_XNU_PRIVATE_HEADERS` and `K27_XNU_PRIVATE_HEADERS_SHA256` for an alternate compatible header set. |

`--hash-tree` and `--hash-kext-headers` on [the build driver](../tooling/kernel/build-kernel.py) compute content digests
for a producer. Take expected hashes from a trusted input manifest. `xnu` runs only the source stage. `--dry-run`
prints the ordered plan and target path without writing files or fetching sources. For example, with the inputs above set:

```sh
bash tooling/ci/k27-kernel.sh --dry-run
bash tooling/ci/k27-kernel.sh xnu
K27_REFERENCE_KERNEL=$(bash tooling/ci/k27-kernel.sh kernel)
export K27_REFERENCE_KERNEL
export K27_REFERENCE_KERNEL_SHA256=$(shasum -a 256 "$K27_REFERENCE_KERNEL" | cut -d' ' -f1)
KERNEL=$(bash tooling/k273/prepare-k27-tree.sh)
K27_RECIPE_DIR="${KERNEL%/*}" K27_KERNEL="$KERNEL" KC_LINE=k273 KC_BASE="$K273_KC" \
  IOMFB_ABI_REFERENCE_KC="$K27_KC" PIANO_STOP_AFTER=kexts bash tooling/k27/build-native-image.sh
```

On Xcode 27.2 with verified local KDK and fakeroot fixtures, normal and combined WC/options builds on both lines passed
the independent layout check. The 27.0.1 WC link uses generated segment addresses to allow for the larger text segment.
A separate 27.0.1 build passed with a fresh fakeroot and an arm64e firehose archive built from the three Apple OSS pins.

The normal 27.3 build and a fresh build in a relocated directory produced matching layout JSON, platform archives and
PianoIR arm64e objects. PianoIR's kernel import check found zero unresolved symbols. The exported kernel symbol sets
matched. The whole-kernel digests and `__TEXT_EXEC,__text` bytes differed. XNU embeds the build time and object root.

The host regression suite covers ordered patches, dirty tree refusal, failed application and retry, header digest checks
and compile-recipe handoff. PianoIR's short DMA receive test now expects `GENI_ERR_IO` and checks that the receive buffer
stays untouched. The 626 portable checks and 17 CLI argument checks also passed under ASan and UBSan. [Phase 3 host tests](../tooling/kernel/test-k27-kernel.py)

Phase 4 synchronized the four private FAT source copies with PianoPower's shared implementation and provisioned a
pinned boot DTB for PianoA830 on CI. The header sets and linker still come from explicit verified inputs.

### Phase 1 input plan

`tooling/repro/k27-inputs.py` requires a local JSON plan with a build line (`k27` or `k273`) and variant
(`native`, `native-wc`, `native-options` or `native-wc-options`). Set `schema` to 1 and `base_series_top` to the
last k27 patch in the source kernel, as a decimal integer such as 66. For a 27.3 relink the record orders the k273
series after that base and before any later k27 patches. Set `toolchain` to the producer's Xcode, SDK, compiler and
ld-classic versions. Paths for `baseline`, `build_root` and external files can be absolute or relative to the plan.

| Plan field | Required values |
| --- | --- |
| `baseline` | Directory holding pinned patches 0001–0052. A reconstructed transition tree can also supply its pinned overlay versions of 0053–0054. Set `standalone` to JSON `true` to supply upstream 0001–0049 only and take 0050–0052 from the repository. |
| `inputs` | A `path` and `sha256` for each of `base_kc`, `kdk_dmg` and `ld_classic`. For k273 also supply `gop_reference_kc` (the pinned vma2 base). Supply `metal_bridge` for a build that uses the archive. |
| `products` | Lists of paths relative to `build_root` for `kernel` (one linked file), `xnu`, `kdk_headers`, `headers` (generated include trees), `fakeroot`, `recipes` and `archives`. For k273 also list `layout_reference_kernel` and `layout` (the paired segment address files). Include the two platform archives and the firehose archive across these groups. |

Run `check` before using the declared external inputs, then capture the produced files with `record`. To capture
directly from a transition build, set `K27_INPUT_PLAN` for `tooling/ci/k27-kernel.sh` or `K273_INPUT_PLAN` for
`tooling/k273/prepare-k27-tree.sh`. The producer writes a `.build-record.json` sidecar and reports its SHA-256.
The recipe group for these producers points to the native object directory. Its JSON files are bound to the absolute
build root because compile commands embed paths. A relocated build needs fresh recipes and a fresh record.

```sh
python3 tooling/repro/k27-inputs.py check "$PLAN" --line k273 --variant native
python3 tooling/repro/k27-inputs.py record "$PLAN" "$RECORD" --line k273 --variant native
python3 tooling/repro/k27-inputs.py verify "$PLAN" "$RECORD" --line k273 --variant native --record-sha256 "$PRODUCER_SHA256"
```

Take the expected external file digests and `PRODUCER_SHA256` from a trusted build or pin source. Verification checks the
record's digest, source pins, ordered patch digests and the current files and symlink targets. Keep plans, build records
and input payloads local. The release recipe includes the verifier, pins and applicable license text.

```sh
python3 tooling/repro/k27-inputs.py fetch-k27 out/inputs/k27/kc27.bin
python3 tooling/repro/k27-inputs.py kc k273 "$K273_KC"
python3 tooling/repro/k27-inputs.py baseline "$UPSTREAM_PATCH_DIR"
```

`fetch-k27` checks Apple's CDN size and digest metadata, the BuildManifest, the vma2 member and the decoded fileset.
It fetches only ZIP ranges for the directory, manifest and member. `baseline` checks a directory of upstream 0001–0049.
[Apple input pins](../tooling/repro/pins.json) · [Baseline pins](../tooling/repro/k27-baseline-patches.json) · [Input tooling license](../tooling/repro/K27-INPUTS-LICENSE)

## build.yml

**fd**: `scripts/fetch-pins.py --only` (the UEFI pins) into `$RUNNER_TEMP/unixnu-research`, then `tooling/firmware/build-fd.sh`;
uploads `fd.sha256` and the build log.

**kernel-kexts** runs the standalone vma2 kernel build and 27.3 relink, then builds both lines' native kexts.
The runner fetches XNU, ArmDTPlatform, ArmCpu and Apple OSS fakeroot sources at their pins. It extracts the pinned Piano
boot DTB from the Ubuntu maintenance image for the A830 board validation. CI omits locally supplied GPU, keyboard and touch firmware and MiPPS keys.
The independent kernel layout check runs for both builds. Object-only runs skip the temporary DWC3 collection link.
Image builds run that trial link and validate the final KC on the user's side. [Kernel build](../tooling/kernel/build-kernel.py) · [CI orchestration](../tooling/ci/build-kexts.sh)

| Repository variable | Contents |
| --- | --- |
| `PIANO_KDK_URL`, `PIANO_KDK_DMG_SHA256` | Authorized Apple KDK disk-image URL and SHA-256. `PIANO_KDK_AUTH` can supply an HTTP request header. |
| `PIANO_KDK_HEADERS_SHA256` | Tree digest of the extracted header subset, using the standalone kernel driver's `--hash-tree`. [Extractor](../tooling/ci/stage-kdk-headers.sh) |
| `PIANO_KEXT_HEADERS_URL`, `PIANO_KEXT_HEADERS_ARCHIVE_SHA256` | Authorized tar.gz of the four self-contained native header sets, with the archive digest. |
| `PIANO_KEXT_HEADERS_SHA256` | Content digest of the extracted header sets, using the driver's `--hash-kext-headers`. |
| `PIANO_LD_CLASSIC_SHA256`, `PIANO_LD_CLASSIC_URL` | Trusted linker digest and optional authorized download URL. The runner can use its installed ld-classic if the digest matches. |

`PIANO_BUILD_INPUTS_AUTH` can supply an HTTP header for the header archive and linker. Keep the source notices with the
header sets and follow the upstream and Apple terms when provisioning them. Obtain the expected digests from a trusted
producer. CI deletes the inputs after the job.

The `kernel-kexts` artifact contains the vma2 and mac17j native kernels, 27.3 kext objects and descriptors,
`SHA256SUMS` and `BUILD-INFO.txt` with the source tree IDs, kernel digests and Xcode version.

### `libfirehose_kernel.a`: built from source

The kernel links `-lfirehose_kernel` from the fakeroot (`build-k27-piano.sh`: `-L$FR/usr/local/lib/kernel`). The local tree's copy
came from UniXNU's bootstrap of the 12377 environment (Droid-VM/UniXNU `wip/droidvm`, `scripts/build-firehose.sh`), which builds the
`libfirehose_kernel` target of Apple's open-source libdispatch (`src/firehose/firehose_buffer.c`, APSL) with `xcodebuild`; the
archive's debug strings name that source file in the bootstrap's `libdispatch-work` checkout (libdispatch-1542.100.32, `701f4d1a`).
It is not an Apple binary download. `k27-kernel.sh fakeroot` builds it the same way: on a desk Mac (Xcode 27.2) the result has the
same object, the same exported and undefined symbols and the same machine code (`otool -tv`) as the local archive.

## release.yml

A release is made only by hand, after the tablet qualification: push a tag `v*` that is on `main` (or run the workflow with the tag).
It never runs on a push to `main`. The `guard` job refuses a tag that is not `v*` or not on `main`; `build.yml` builds the tag;
`tooling/ci/release-assets.sh` adds the recipes (`piano-recipes.tar.gz`: pins, patches, build scripts), the install skill
(`skills/install-piano-macos`, refused when the tag lacks it unless `ALLOW_NO_SKILL=1`), `FD-SHA256.txt`, notes and one
`SHA256SUMS`, checks that the kernels are plain kernel Mach-Os (no fileset collection), and `gh release create --draft`. The
maintainer reviews the draft and publishes it. The root image and the kernel collection are built on the user's side by the install
skill from the user's own IPSW.

**Release binaries come only from the clean CI build.** Release-candidate builds made on the development host must never be
published: the host kext build carries unit-pinned inputs (its logs mark them "never published"), so kext objects published as
release assets must be the objects that the hosted `build.yml` job produced from the public pins — never a host build copied
into `out/`. The `SHA256SUMS` and `BUILD-INFO.txt` in the release identify the CI run they came from; when in doubt, rebuild
the assets by re-running the workflow on the tag rather than reusing local artifacts. The kernel Mach-Os, recipes tar, install
skill and `FD-SHA256.txt` in a release are the complete whitelist — anything else in `out/` stays local.

## Open items

1. **Hosted input provisioning.** The hosted kernel job needs the authorized KDK, native header and linker settings above.
   Apple's KDK download requires an Apple Account. Xcode 27 may require the separately supplied ld-classic.
2. **Hosted workflow execution.** The standalone cutover and release assembly have host fixtures. A complete hosted build and
   release run still need verification.
3. **Metal.** Build hosts need a path-remapped arm64e Rust bridge with a trusted digest to pass the bundle path gate.
   [Metal inputs and notices](../tooling/metal/UPSTREAM)
4. **Adreno830 local checks.** The local wrapper uses the pinned AdrenoFirmware vote reference and stays on the skip list as
   `SUITE` because CI runs the shared suite. The local wrapper also runs the macOS build mode, board checks, timing tests and
   optional stock firmware checks. [Local wrapper](../tooling/k27/run-a830-host-tests.py) · [Skip list](../scripts/ci/self-tests.skip)
