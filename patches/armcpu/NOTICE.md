# ArmCpu patch provenance

- ArmCpu `16040839b17e55e01ab1ec0c2b0f73f431fd472b` (BSD-2-Clause-Patent). Patch 0001 adapts the pinned registration path and preserves the source header.
- Linux `linux-sm8750-piano@51d28211803b`, `sm8750.dtsi` CPU, MDSS, GIC, PCIe0 and UFS nodes supply the affinities and interrupts. The GICv3 irqchip driver provides the reference order for fixed routing. The port uses ArmCpu's existing masked registration sequence.
