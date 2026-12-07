# nam-ssbo-range NativeAdrenoMetal (the v0.2.0-dp2 reference build)

This directory is the source of the `NativeAdrenoMetal` executable and the `nam-gl-compiler` of the v0.2.0-dp2 reference build, carried verbatim from the build job tree of the `nam-ssbo-range` line (head `d8c337824924068a2da4e283e0eb4e6901ec2c4c` on the base `293b05c2`, a lineage that is not on GitHub). The bridge is metal2vulkan at `624bab3918de5b978e1101517abca2b4fa426565` from [steelbrain/metal2vulkan](https://github.com/steelbrain/metal2vulkan) (mirror [UniXNU/metal2vulkan](https://github.com/UniXNU/metal2vulkan), GPL-2.0-or-later OR LGPL-3.0-or-later; fetched at build time, never committed) under the NativeMetal adapter snapshot in `source/work/adapter/` (MIT). That snapshot is **not** the `../c179/adapter` one: `NativeBridgeMetalFrontend.mm`, `bridge/NativeMetalObjects.h` and `bridge/NativeMetalObjects.rs` carry later changes (indirect command buffers, mesh pipelines, depth clip), and the manifest's tree digest covers `AGENTS.md` and the `NativeMetalObjects.rs.orig` backup as well. See [UPSTREAM](../UPSTREAM) for the component chain and [NOTICE](NOTICE) for the per-part licences of this tree.

## Layout

| Path | Content |
| --- | --- |
| `source/bridge-inputs/bridge-manifest.json` | the ordered 116-patch series with SHA-256 per patch, the two base trees (repository + commit, tree digest), the target spec and the Cargo lock |
| `source/bridge-inputs/patches/` | the 116 manifest patches and four companions (two sidecar `.sha256` files, `frontend-abi-0001-indirect-command-buffers.patch`, `macos-0002-lowering-access.patch`) |
| `source/work/adapter/` | the adapter base tree the manifest digests (`dbdda767…`), 107 files |
| `source/build/c179-frontend-inputs/AdrenoMetal/` | the frontend base tree `relink-plugin.sh` digests (`e3f80382…`), 106 files |
| `source/build/c179-frontend-inputs/piano/tooling/metal/turnip-a830/` | the plugin and frontend series of this build: `plugin/*.patch` 0012–0017, `frontend/*.patch` 0001–0147 (85 files; the public `../turnip-a830/` carries 22 of them), the five frontend headers (`BrowserGpuImage.h`, `FamilyCallerPolicy.h`, `GLCoreIRProtocol.h`, `GLDrawableBroker.h`, `NAMRuntimeOptions.h`) and the host sources they are compiled with |
| `source/build/c179-frontend-inputs/piano/package/NativeSoftMetal/frameworks/` | the `IOGPU.tbd` stub the link reads with `-F` |
| `source/relink-plugin.sh`, `host/glcoreir/nam-gl-compiler.mm` | the link recipe and the GL compiler source |
| `build-bridge.sh`, `build-final3.sh` … `build-final8d.sh` | the bridge build + link entry points (`build-final8d.sh` is the last: `build-final7.sh` with `runtime-windowserver-va-spares.patch` applied to the translator) |
| `source/tooling/metal/build-metal-bridge.py` | the bridge builder of this line; unlike `../build-metal-bridge.py` it compiles with `--cfg=nam_frontend` |
| `NOTICE`, `NOTICE.md`, `SWITCHES.md` | licences and the runtime switch defaults |

Not carried: the job tree's `host/` (host paths and unit evidence; only the GL compiler source above is a build input), `logs/`, `build-final2.py` and `build-final4-images.py` (they assemble ESP images for the reference units from private predecessor artifacts and are no part of this build), `build-gap-candidate.sh`, and the snapshot copies of `package/include` and `package/PianoA830` (the repository's own `package/` tree, read by no build step).

The manifest's runtime ID is the SHA-256 of the translator commit line followed by the 116 patch bytes in manifest order: `40846e9abdf920bb0ab1e518ff9d69db`, the string the shipped executable carries. The patches are therefore byte-pinned: `bridge-supportsBC.patch` names a job-tree path in its `---` header, and rewriting that line would change the manifest hash and the runtime ID, so the line is allow-listed in `scripts/ci/privacy-scan.allow` instead (as is the adapter's Rust `private()` method call on `device` that four patches quote, which the scan reads as a host name).

## Build

Run from this directory. Use Xcode 27.2, macOS SDK 27.2, LLVM 23.1.6 (`llvm-as`) and Rust `nightly-2026-11-15` with `rust-src` (the bridge is built with `-Zbuild-std`). The translator base is fetched, then the manifest's translator-side patches are applied in place; `build-metal-bridge.py` refuses to compile until both base trees match the manifest digests. `source/tooling/kernel` is this repository's `tooling/kernel` (the builder imports its verifier and `relink-plugin.sh` uses its `--hash-tree`).

```sh
git clone https://github.com/steelbrain/metal2vulkan source/work/translator
git -C source/work/translator checkout 624bab3918de5b978e1101517abca2b4fa426565
# apply the translator-side entries of bridge-manifest.json to source/work/translator, in manifest order;
# build-final*.sh add runtime-gl-shareable.patch (and final8d runtime-windowserver-va-spares.patch) themselves
ln -s ../../../../kernel source/tooling/kernel
python3 -B source/tooling/metal/build-metal-bridge.py source/bridge-inputs/bridge-manifest.json --check-inputs
bash build-final8d.sh                      # build/final8d/libnative_metal_bridge.a, NativeAdrenoMetal, nam-gl-compiler
codesign --verify --strict build/final8d/NativeAdrenoMetal
```

`build-bridge.sh` is the same recipe with the bridge under `build/libnative_metal_bridge-final2.a`; `build-final3/4/5/7.sh` write `build/<label>/` and are kept because each was the shipped candidate of its round. Cargo records path-dependency identities in crate metadata and the recipe remaps them, so a rebuild in a relocated workspace can still produce another archive hash and CDHash with the same verified inputs; the runtime ID is the identity to compare, and a new signature derives its CDHash from the linked bytes before packaging.

| File | SHA-256 | CDHash | Bytes |
| --- | --- | --- | --- |
| `NativeAdrenoMetal` | `09a67a76559999b6d66a1cf4c49d0dfbdf7ff62b300599bbec5dad630524a28a` | `bac0381fcd47d3657cc78990afb715f531e99aac` | 23,506,512 |
| `nam-gl-compiler` | `4d83ebe23bb74713e206ac13ef87a118e9e0207fe4fb1dde14bc1a2de27aa05d` | `b6d37a0d0547a0a339dbef56c0b162c686fa8627` | 54,080 |
| `libvulkan_freedreno.dylib` | `8a49a71d514ef88d8c118b482e5ac092a39489e592858fee63cb31e614ceccd8` | `de15736cefb76879f858627b2bcaefe77336ba85` | 17,731,328 |

The two executables of this tree are ad hoc signed, so the CDHashes the trust cache carries stay valid; the Turnip dylib of the same build comes from `../build-turnip-a830.sh`. All three are the release assets of v0.2.0-dp2, fetched and checked by `../fetch-dp2-gpu-assets.sh`. The `test-*.sh` and `tests/` scripts inside the `turnip-a830` snapshot are the host checks of that tree at the snapshot's state; `test-cache-fallback-host.sh` and `test-family-host.sh` need a built bundle argument.

## Note on reproducing the shipped binary byte for byte

One pinned patch (`source/bridge-inputs/patches/bridge-supportsBC.patch`) carried the maintainer's local build path in its `---`
header. For the public copy that path prefix was replaced with the same tree-relative path as its `+++` line (`nam/source/work/...`), which exists inside the tree; patch applies with `-p1` as before, and `bridge-manifest.json` carries the new SHA-256.
The patch applies the same code; but the manifest digest feeds the runtime ID, so a rebuild from this tree reports a different
runtime ID than the shipped `NativeAdrenoMetal` (CDHash `bac0381f…`, attached to the release). Use the attached binary when the
trust-cache identity matters; use this source to read, modify and rebuild.
