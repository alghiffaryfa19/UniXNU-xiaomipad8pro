# ArmDTPlatform options publication

[`0001-exclude-options-from-createNubs.patch`](0001-exclude-options-from-createNubs.patch)
targets the ArmDTPlatform source pinned in [`unixnu.lock`](../../unixnu.lock) at
`e8bd8d5de395c6cbc00d762c1bef57dbd15a448d`. It excludes `options` from top-level
`createNubs()` so `IODeviceTree:/options` resolves to the `IODTNVRAM` entry
published by `IODTPlatformExpert::publishNVRAM()`. The other top-level entries
and the existing NVRAM validation and permissions keep their current behavior.

The [BH-2 analysis](../../docs/drivers/power-bh2-powerd-analysis.md#verified-platform-publication-site-armdtplatformexcludelist)
describes the publication order and the evidence for the shadowing nub.

Set `PIANO_K27_ARMDT_OPTIONS=1` for the [27.3 kernel preparer](../../tooling/k273/prepare-k27-tree.sh)
to build in `out/k273/k27-tree-armdt-options` and produce
`kernel-k273-<KTAG>-opt-s0001-native.macho`. A custom `K273_TREE` must select a
separate clone. The [CI platform stage](../../tooling/ci/k27-kernel.sh) uses the
same flag and defaults to `out/ci-armdt-options` for its build. Use a dedicated
CI tree for the opt-in stages. Omit the flag or set it to `0` for daily builds.

Run the [host regression](../../tooling/k27/test-armdt-options.py) with
`python3 tooling/k27/test-armdt-options.py`. Set `PIANO_K27_TREE` to test the
pinned source directly. With the variable unset, the test uses a synthetic
source fixture. Kernel boot and battery-health behavior still require RAM
qualification.
