# K27 tree dependency inventory

This inventory follows the standalone build and test entry points through both boot lines.
The former tree paths identify the origin of retained code and explicit input contracts.
[CI build and compatibility documentation](ci.md#the-k27-tree) · [Historical tree provenance](../patches/k27-tree/README.md)

## Migration status

**Phase 1 is complete.** UniXNU-piano owns the standalone input plan, patch and file verification, build records and
the Apple KC fetch and verification entry point. The 27.3 build checks the pinned mac17j bytes before layout, kext ABI
generation and linking. The 27.0.1 vma2 member was fetched from the Apple 26A434 IPSW using its `vma2macosap` erase
identity. Its decompressed 81,444,864 bytes matched the existing `kc27.bin` byte-for-byte. The existing mac17j fixture
also matched its 124,518,400-byte pin. [Input plan and commands](ci.md#phase-1-input-plan) · [Apple input pins](../tooling/repro/pins.json)

The ordered baseline manifest records SHA-256 values for patches 0001–0049 from macOS-DroidVM
`abcbc18f4791b9cd4a3b2a52c92ef8382435376d` under `patches/xnu-12377/`. The separate overlay entries pin the bytes in
the reconstructed tree `544f9468b660aabbc73ee24638adabd14c274671`. Patches 0050–0052 come from the tracked k27-tree
0001 delta and the transition copies of 0053–0054 come from 0002. The standalone series uses the existing local
0053–0054 files. The manifest contains paths and digests. Patch contents and notices remain with their sources.
[Baseline pins](../tooling/repro/k27-baseline-patches.json) · [Overlay provenance](../patches/k27-tree/README.md)

`tooling/repro/k27-inputs.py` is original UniXNU-piano code with an SPDX BSD-2-Clause-Patent identifier. It uses the
existing IPSW ZIP reader and kernelcache decompressor. The release recipe includes the new tool's copyright,
disclaimer and patent terms. [Input tooling license](../tooling/repro/K27-INPUTS-LICENSE)

**Phase 2 is complete.** The KC wrapper uses the local layout planner, fileset emitter, native object linker, keep list and
Mach-O inspection tools. The writer uses XML for prelink metadata and the wrapper checks it again after compaction.
The 27.3 relink writes a paired layout in its build directory. An explicit legacy `KC_BUILDER` retains the preflight and
transition compatibility. [Host verification](ci.md#phase-2-host-verification) · [Attribution](../tooling/kc/UPSTREAM)

**Phase 3** implements isolated XNU, platform, fakeroot and compile recipes for both lines. `K27_BUILD_ROOT` selects
this path, with SHA-256 verification for the XNU source, baseline patches, KDK headers and linker. Native kexts can read
the generated recipes and explicitly verified header sets. [Build inputs and host verification](ci.md#phase-3-standalone-kernel-build)

**Phase 4 implementation is complete.** The standard firmware, kernel, image, seed, SystemOS, Metal, CI and release
recipes run with explicit inputs. The retired tree pin and fetch recipe no longer participate in source fetching or CI.
The shell and Python helpers serve only deprecated overrides for existing legacy build trees.
[Overrides](ci.md#deprecated-overrides) · [Host evidence and remaining qualification](ci.md#phase-4-host-verification)

## Tree files and inputs

| Former dependency | Standalone disposition |
| --- | --- |
| XNU 0001–0049 | SHA-256 per patch, ordered at the upstream commit. Fetch individual files or supply `K27_BASELINE_DIR`. [Baseline pins](../tooling/repro/k27-baseline-patches.json) |
| Overlay XNU 0050–0054 | 0050–0052 are preserved with their original notices in `patches/k27-baseline`. The native series takes 0053 and 0054 from `patches/k27`. |
| XNU, fakeroot, platform, KDK and linker setup | The build driver verifies the separate Git source pins and KDK/linker digests. It produces the linked kernel, compile recipes and build record in the line's isolated build root. [Inputs](ci.md#phase-3-standalone-kernel-build) · [Attribution](../tooling/kernel/UPSTREAM) |
| Kext compile recipes and HID, network, graphics and storage headers | `K27_RECIPE_DIR` selects the line's generated recipes. `K27_KEXT_HEADERS` and its digest select the four prepared header sets. The storage wrappers take private XNU headers from the matching source unless given a verified override. |
| KC builders, layout, ABI declarations and keep list | The KC wrapper and ABI checks use the repository tooling and the pinned Apple base for each line. The 27.3 preparer supplies a paired layout. The final KC validator runs after LINKEDIT compaction. [KC tooling](../tooling/kc/UPSTREAM) |
| `sources/UniXNU/drivers/DarwinBoot/Test/packed_ramdisk.py` | The repository's exact copy of the packer at the independent DarwinBoot pin supports seed staging and compaction. Firmware still builds from the independently pinned bootloader and native patch series. [Packer attribution](../tooling/bootimg/darwinboot/UPSTREAM) |
| `overlay/systemos-shims/sbin/fsck` and `mount` | Local byte-identical shims. The mount wrapper preserves the boot-phase exceptions and forwards other requests to Apple's `mount.real`. [Shims and notices](../tooling/k273/systemos-shims/) |
| Root and seed inputs | `K273_BASE_TRUST` accepts a trust bundle with the reference or supplied digest. `K273_SEED` selects the local Data seed and accepts `K273_SEED_SHA256` from its producer. Root and SystemOS verification retain the pinned IPSW and file-manifest checks. |
| Metal adapter, transform, IOGPU stub and virtgpu header | The repo carries the plugin source, its patch, the frontend transform, the stub and the pinned MIT header for the dormant backend. The plugin executable always links locally. |
| Mesa, frontend, weak-bind helper and Rust bridge | Explicit paths with verified SHA-256 before patching, compilation or linking. `TURNIP_TREE` is a path shorthand. The historical bridge pin permits input verification and the final bundle path check rejects embedded build-host strings. [Metal input contract and licenses](../tooling/metal/UPSTREAM) |

## UniXNU-piano entry points

- `tooling/ci/k27-kernel.sh` builds vma2 and `tooling/k273/prepare-k27-tree.sh` builds the standalone mac17j relink.
- `tooling/k273/build-k273-image.sh` selects the relink, recipes and pinned Apple bases and hands off to `build-native-image.sh`.
- `tooling/k273/make-systemos.sh` and `make-root-image.sh` assemble the root inputs. The seed packer also supports staging,
  warming and offline inspection without a source checkout.
- `tooling/repro/fetch-and-build.sh` builds the standalone reference and relink before the image step. `--dry-run` prints the
  replay and `--check` checks existing artifacts.
- `tooling/ci/build-kexts.sh` builds the native wrapper lists for both lines and assembles the 27.3 object archive.

## Tests, release instructions and provenance

The Phase 4 host fixtures cover standalone kernel and image handoff, seed packing, SystemOS shim dispatch, Metal digest
mismatch and root inputs. The release recipe carries the scripts, independent source pins, patches, shims, packer, attribution
and license terms. The historical overlay files and results continue to identify the origin of code and test artifacts.
[Phase 4 host verification](ci.md#phase-4-host-verification) · [Install recipe](../skills/install-piano-macos/SKILL.md)
