# Installed k273 ArmCpu affinity backport

The pinned ArmCpu and the installed k273 ArmCpu have different interrupt registration and SMP contracts. This patch applies the default-off affinity selection from `patches/armcpu/0001-piano-runtime-spi-affinity.patch` to the installed source. The installed ArmCpu.cpp has SHA-256 `747d9e4a51d51197bf8fe20bc3e15686c21656f69d266f3c1f6e918afed6dc6a`. It already emits the ordered barriers from ArmCpu 0002. Apply legacy patches 0001–0002, then ArmCpu 0003–0006. Legacy 0002 provides the same masked SPI registration as ArmCpu 0007.
