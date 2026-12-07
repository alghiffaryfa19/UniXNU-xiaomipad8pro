# PianoDp

piano's USB-C DisplayPort Alt Mode for native macOS 27 (backlog B8): the DP controller at `af54000`, the DP half of the QMP USB3/DP
combo PHY, HPD and the alt-mode state from the DSP's USB-C port notifications, the DPU's second CTL/LM path. The IOService is inert without `piano-dp`
(0: its probe declines); the installed default is `piano-dp=2` with training, the live provider and the desktop stream on, and nothing is admitted
until a DP partner's notification arrives. Nothing DP has run on the tablet yet (2026-12-07): the wire side is the attended session of
`docs/drivers/displayport.md` (Fix-image gate); the analysis of what was left: `private/host-checks/20261207-dp/REA-dp-altmode.md`.

- `piano-dp=1`, **D1**: a read-only survey. PianoDpu's display gate first (nothing of DISPCC without GCC's display AHB, nothing of
  MDSS/DPU without its GDSC, AHB and MDP clocks); DISPCC's DP branches and RCGs; the DP controller block by block, each only with
  its own clocks on (ahb + aux with the AUX clock, link with LINK + LINK_INTF, p0 with PIXEL0; the AUX FIFO and the HPD acknowledge
  register never); the QMP PHY's DP_COM and DP half (revision, power-down, mode, status, AUX configuration as found) only with the
  PHY's power domain and clocks on; the DPU's DP side (every CTL and LM, MERGE_3D, INTF0/INTF3, the TOP words) and what of it is
  free; the orientation and DIO4485 pins. Every MMIO access is a load.
- `piano-dp=1`, **D2**: the port events. Registered with PianoPower's client contract (`piano_port_events`,
  `package/include/PianoAdspContract.h`; the fan-out is `package/PianoPower/PortEvents.c`), every port notification the DSP sends
  (PianoPower at level 2) is decoded and its changes logged per port: attach, detach, DisplayPort entry and exit, pin assignment,
  orientation, HPD up/down, IRQ_HPD, and what a plug would program (logged, never written). Event-driven: the thread sleeps until a
  notification arrives.
- **D6**: the macOS-side probe (`DpFake.h`): NativeGopDisplay publishes a second, RAM-backed display on its nub with `piano-dp=1
  piano-dp-fake=S` (or `piano-dp-fake-boot=1`), hot-plugged on a timer, to see whether WindowServer extends the desktop. No hardware;
  this kext only logs the configuration.
- `piano-dp=2 piano-dp-train=1 piano-dp-live=1`, **D3**. Discover DPCD and EDID and train up to HBR2 on port 0.
  The write-enabled profile requires system sleep disabled, the fake display off and native USB takeover and role swaps off.
  PianoPower must own UCSI status and have the PAN enable acknowledged. A fresh connector sample after PAN and agreement with
  GPIO61 admit the route. C/E uses an exclusive four-lane lease. D/F requires an already-initialized USB3 PHY of the same
  orientation and holds its state while two DP lanes are active. After an alt-mode entry the receiver caps are re-read up to 15 times,
  150 ms apart (a hub re-attaching its upstream link, the reverse orientation). On a `piano-sleep=1` boot the service admits routes
  when it is in the power tree with `piano-sleep-cancel=1`: a suspend closes a live route on its worker and an unclosed one cancels the
  suspend (`DpSleepGate.h`). This profile awaits physical qualification.

- **D4** (`piano-dp-stream=1`) offers 1080p60 bars. **D5** (`piano-dp-stream=2`) offers a removable physical IOMFB
  on k27.3, with one admitted EDID mode per connection. Both add `piano-dpu-dp=1 piano-dpu=2 piano-dpu-flip=4
  piano-dpu-smmu=3 native-gop-display-flip=0` to the D3 profile and require fixed 120 Hz on both DSI links.
  PianoDpu reserves two guarded IOVA slots under the primary B1b root. Connect and disconnect update those leaf entries
  with address-scoped invalidation. Teardown acknowledges the external VBIF halt, stops INTF_0, clears its routes and
  synchronizes the external PTE invalidations before releasing DMA backing and allowing the link to close. A DP pipe carries the
  cursor plane's words and sits on its mixer's first numbered stage under an opaque blend (`DpuDpScanout.h`); the lease never takes
  the cursor plane's pipe while that plane is enabled, so a two-pipe (4K) mode needs `native-gop-display-cursor-plane=0`.
  Physical qualification is pending.

Design, facts, the expected lines and the tablet test list: `docs/drivers/displayport.md`.

| File | What |
|---|---|
| `PianoDp.cpp` | the IOService on IOPlatformExpertDevice: the thread, MMIO pages mapped on demand (loads only), the report, the port-event client and its ring, the per-port log, the registry properties |
| `DpHw.h` | the facts, each with its source (DP controller blocks and registers, DISPCC's DP clocks, the QMP DP half, the notification layout, the DIO4485 words, the link cap) |
| `DpSurvey.h` | portable: D1's reads behind their gates, the decoders, the DPU path verdict; no store |
| `DpPort.h` | portable: D2's notification decoder, the pin-assignment table, the link budget, the HPD state machine, the plug plan |
| `DpComboPhy.h`, `DpComboPhy.cpp` | shared route lease, DIO4485 and USB PIPE switch, DP PHY tuning and rollback |
| `DpConnector.h` | strict PAN admission, UCSI epoch and orientation checks, cancellation across USB-C reconnects |
| `DpSm8750.cpp`, `DpSm8750Kernel.cpp` | SM8750 board gates, clock and MMCX votes, GENI FIFO I²C, polled DP0 IRQ status and verified restoration |
| `DpAuxEngine.h`, `DpAuxEngine.cpp`, `DpLinkRegs.h` | bounded DP register transport, E-DDC reads, mainlink training and ready polls |
| `DpStream.h`, `DpSession.h` | DP0 pixel-clock and TU encoding, admitted sink identity and the connector-gated scanout generation |
| `DpFake.h` | portable: D6's arguments and plug schedule, shared with NativeGopDisplay |
| `tests/dp_host.cpp` | host tests: the gates on a register model (the hardware-gated display AHB rule included), the decoders, the path verdict, the notification decoder, the pin table and budget, the state machine on plug sequences, D6's configuration and schedule, the sleep gate and its rule |
| `tests/dp_aux_combo_phy_host.cpp` | stateful register fixture for AUX replies, EDID, CR/EQ, fallback, in-flight HPD loss, the default-off gate, and the trained-link to scanout and IOMFB teardown lifecycle |
| `tests/dp_sm8750_host.cpp` | production provider with simulated gates, GPIO and GENI/DIO registers, inherited USB3, PIXEL0/P0, MSA and TU setup, and rollback faults |

Build with `tooling/k27/build-native-piano-dp.sh` for six sanitizer-enabled DP host suites, the read-only survey check, generated PHY tables, arm64e objects and the import check.
Run all DP host tests with `python3 scripts/ci/self-tests.py --only package/PianoDp/tests/`.
PianoDp links after PianoPower for connector and combo lease state and PianoA830 for the shared GCC, SPMI and MMCX helpers. It includes PianoDpu's, PianoUsbHost's
and PianoDwc3's fact and survey headers (not copied). Sources and licences: `UPSTREAM`, `LICENSE` (BSD-2-Clause-Patent).
