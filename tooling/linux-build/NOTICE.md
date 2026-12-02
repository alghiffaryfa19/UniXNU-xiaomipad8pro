# Origin of `tooling/linux-build` (Linux build, Phase 1)

The architecture and the ported tools come from `yzddmr6/onepluspad-2pro-macos`, the proven Linux build
of the same 27.3 line. Every file here is adapted to piano paths and inputs; each file keeps its SPDX
license and an `Origin:` line naming the source file there.

| File here | Source in `onepluspad-2pro-macos` | License |
| --- | --- | --- |
| `preflight.py` | `tools/build-support/preflight.py` | BSD-2-Clause-Patent |
| `apple_aea.py` | `tools/apple_aea.py` | GPL-2.0-only |
| `apple-sdk` | `tools/apple-sdk` | BSD-2-Clause-Patent |
| `trust_gate.py` | `image/trust_gate.py` | BSD-2-Clause-Patent |
| `macho_inventory.c` | `image/macho_inventory.c` | BSD-2-Clause-Patent |
| `tests/test_linux_build_phase1.py` | new host unit tests for the ported pieces | BSD-2-Clause-Patent |

`apple_aea.py` itself derives from GunyahVM's macOS input code (`src/gunyahvm/macos_aea.py`); its format
and key derivation follow blacktop/ipsw's `pkg/aea` (MIT), reimplemented. The pinned URLs, commits and
SHA-256 values in `pins/linux-build.lock.toml` are the ones that repository pins for the 27.3 line
(the kit build image, Darling, rcodesign, Command Line Tools, KDK and SDK digests); piano's own kernel
-collection base and IPSW members are pinned by this repository in `tooling/repro/pins.json`.
