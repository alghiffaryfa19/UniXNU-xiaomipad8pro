# Build identities and corrections (v0.2.0-dp2)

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
