# ArmCpu idle and interrupt patches

The ArmCpu checkout retains its BSD-2-Clause-Patent source header and LICENSE.
The patches adapt the following commits from the
[UniXNU/ArmCpu repository](https://github.com/UniXNU/ArmCpu).

| Patch | Source |
| --- | --- |
| `0002-darwin-inline-asm.patch` | `4168c1711decb7011db7cde566583f1fc60efff2` |
| `0003-idle-latency.patch` and k27 `0102` | `b8829e22d1cb81b8825c68184a04d3d425f80b86` (registration and near-deadline behavior) |
| `0004-timer-ppi-priority.patch` | `60d4145b8f8816ecc006362189d57dea6afe65ab` (virtual timer priority only) |
| `0005-atomic-ipi-counts.patch` | `d90e457b8392623853ec85c860feef546c767621` (lost aggregate counts) and `60d4145b8f8816ecc006362189d57dea6afe65ab` (atomic sent count) |
| `0006-timer-lateness-stats.patch` and k27 `0103` | `b8829e22d1cb81b8825c68184a04d3d425f80b86` (timer lateness bins and idle attribution) |
