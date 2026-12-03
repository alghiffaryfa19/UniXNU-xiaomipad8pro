# c17.8 and c17.9 NativeAdrenoMetal

The installed c17.8 bridge uses metal2vulkan at `624bab3918de5b978e1101517abca2b4fa426565` from [steelbrain/metal2vulkan](https://github.com/steelbrain/metal2vulkan). The c17.9 candidate adds the bounded texture-handle fix for GravityMark. Both use the checked-in adapter snapshot and the frontend recipe at UniXNU-piano `5673e143`. See [UPSTREAM](../UPSTREAM) for component licenses and the dependency chain.

The release manifests preserve the original ordered patch hashes and therefore the original runtime IDs. The bridge and fork patches apply directly to the pinned upstream. `recover-c178.patch` captures the effective app series and the additional changes recovered from the exact c17.8 tree, including the copied-buffer lifetime and unknown module flags fixes. The preparer then applies the original YCbCr plane patch. For c17.9 it applies the GravityMark patch next. Each final tree is verified against its release digest. The frontend uses the adapter snapshot with the bridge-only render memory barrier change reversed.

Run from the UniXNU-piano root. Use Xcode 27.2 (27B52), macOS SDK 27.2 (26B118), LLVM 23.1.6 and Rust nightly 2026-11-15 with `rust-src`. Set `LLVM_AS` to the pinned assembler if needed. The separate Turnip dylib uses the in-tree Mesa 0001–0019 build.

```sh
release=c178
translator_repo=/path/to/metal2vulkan
build_dir="$PWD/out/metal-$release"
mkdir -p out
tooling/metal/c179/prepare-bridge.sh "$release" "$translator_repo" "$build_dir"
python3 tooling/metal/build-metal-bridge.py "$build_dir/bridge-inputs/$release.json" "$build_dir/bridge.a"
tooling/metal/c179/relink-plugin.sh "$build_dir" "$build_dir/bridge.a"
codesign --verify --strict "$build_dir/NativeAdrenoMetal"
```

| Release | Translator tree SHA-256 | Runtime ID | Recorded bridge archive SHA-256 | Recorded executable SHA-256 | CDHash |
| --- | --- | --- | --- | --- | --- |
| c17.8 | `2339edba98a6c1c52e48008ead98504de14d2a30651acfa53df26a3e9765ac35` | `ff08220c6eddefe6333725c0db9ca475` | `a6163652c2e298a8693aab64b7944c91d38e2176627d6c72c98b2c957df45c5c` | `f2ef16448c1cf1d11798323f9dd598971403d62fadc08e5c93e3003584c0db09` | `4e9ba50b2e08bd6b33cc92e3c32fbd9314e76eca` |
| c17.9 | `a965bb1ef6e2cb9ee86d33438c3c76dffc703130bd55d5f206bce88661232375` | `41f8fa2fd273a93991cf37fb6c05fe90` | `2e5f39e6c216006a0297f67da6ee6271b204c54b259ff0bfbb1c0fe4cfe51211` | `7d115c8cfd1df4e5dc9fdd7354319838989ede5b8f15c252dcc171f15c746983` | `d672cf1f4b33924b377a49ff32a7f366880b4a2c` |

Cargo includes absolute path-dependency identities in crate metadata. A clean build in a relocated workspace can produce different archive and executable hashes with the same verified source. For an exact c17.8 relink, pass the archive matching the recorded SHA-256 to `relink-plugin.sh`. The archival c17.8 source rebuild used the original Cargo manifest paths under a read-only sandbox, with Rust compiler and build-script paths redirected to the digest-checked translator and adapter. For a new signature, derive the CDHash from the final linked bytes before packaging.

The c17.9 release pairs this executable with Turnip 0019 SHA-256 `121f738113a056ac2c75b2fba8c4cc964fbb922e98b06eec7ea32e9c8e754637`. Install both inside the bundle’s `Contents/MacOS`. The GravityMark fixture checksums are in `bridge-inputs/fixtures/gmark-deferred/SHA256SUMS`.
