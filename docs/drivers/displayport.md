# USB-C DisplayPort Alt Mode (B8): design

## Status as of 2026-12-07

**B8 ships on. The hold is lifted (owner 2026-12-07). No DP register has been written on the tablet yet: the wire side is one attended session.**
The native kext carries the whole chain. `PianoDp` starts at its default level (`piano-dp=2`): the D1 survey, the D2 port events, the D3
SM8750 board provider (GENI I2C to the DIO4485, the QMP DP half, DISPCC's AUX/LINK/PIXEL0 clocks, the MMCX vote), the D4 AUX/EDID/training
engine and the stream; `PianoDpu` owns the D5 scanout (the DP arena: INTF_0, CTL1, LM4/LM5, MERGE_3D_2, two guarded SMMU slots on the panel's
stream 0x800); `NativeGopDisplay` publishes the D6 physical head (the `piano-dp-physical` IOMFB, hot-plug, generation-checked swaps).
The structural terms (`piano-dp-train`, `piano-dp-live`, `piano-dp-stream=2`, `piano-dpu-dp`, `piano-dpu-smmu=3`) are the defaults since
`188512301` (2026-12-06). Without a DP partner nothing is admitted and no DP register is touched; `piano-dp=0` (or the level switch below)
keeps the port USB. The analysis of what was left: `private/host-checks/20261207-dp/REA-dp-altmode.md`.
[Fix-image gate](#fix-image-gate) · [PHY tables](../../data/dp/README.md) · [Hardware backlog, B8](../BACKLOG-hardware.md#2-backlog-b1b15)

The daily baseline uses PianoDpu flips, fixed 120 Hz dual-link panel scanout and Night Shift routing. Use those same panel
and USB settings in the control and candidates. [Installed baseline](../results-2026-11-27.md#installed-v131y12u-esp-only-update-and-reboot-check) · [Support status](../STATUS.md)

## Dock concurrency (stage C0, 2026-11-29; host-tested only)

The DP live and stream profiles keep only their structural terms (`piano-dp=2 piano-dp-train=1 piano-dp-live=1`, no fake display; the
stream's DPU display profile). USB, host-loan and UOR exclusions are run-time admissions: 4-lane DP claims the PHY beside a
running controller when QSCRATCH already selects UTMI as PIPE (no USB register is written; under the USB2 host lease a PIPE switch is
refused), the level comes from `machdep.piano_usbc.dp` (0 off, 1 DPCD+EDID only, 2 training, 3 stream), `machdep.piano_usbc.lanes`
filters pins, `machdep.piano_usbc.dio_usb` (default 1) keeps the DIO4485 USB pair on in pin C/E (ENABLE 0xf8, SELECT 0x18 / 0x78).
A switch change re-admits the last route of the same ticket without a new PAN. Sleep (2026-12-07): a service in the power tree with
`piano-sleep-cancel=1` (the daily line) admits routes on a `piano-sleep=1` boot; a suspend closes a live route on PianoDp's worker before
the freeze and a route that did not close cancels the suspend (X6, `DpSleepGate.h`). Without the join or without the cancel, the
2026-11-28 rule stands: a route is admitted only while sleep is disabled at run time. See `docs/drivers/usb-host.md` (dock concurrency)
for the arbiter and the switch table.

## End-to-end check status

`ours-OK` means the named code or model passed on the host. `needs-live-check` means the gate needs live evidence (nothing DP has
run on the tablet). Wire facts re-checked on 2026-12-07 against the pinned Ubuntu kernel are named in the rows.

| Gate | Status | Evidence or dependency |
|---|---|---|
| D1 default-on service and clock-gated survey | `ours-OK` (host), `needs-live-check` | The service starts at `piano-dp=2`; the survey issues zero DP stores and skips AUX FIFO, HPD ACK and unclocked blocks. Since 2026-12-07 it reads DISPCC behind GCC's enabled and hardware-gated display AHB under PianoDpu's `piano-dpu-ahb-vote=1` rule (the 12-06 consoles read nothing there: `gcc disp ahb 88000003`). The stage line names the rule in force. |
| D1 matched RAM control and survey | `needs-live-check` | On the daily image: `survey done: N MMIO loads, 0 stores`, DISPCC's DP branches off, INTF0's timing engine off, the panel's path and the USB console as the control. |
| D2 PianoPower PAN codec, ACK and routing | `ours-OK` | PianoPower queues the per-port ACK before fan-out. Port 0 requires DP SVID, HPD, known orientation, and a matching mux. C/E route four lanes and USB2. D/F route two lanes and USB3. A/B and mismatches are rejected. The latest hardware event survives diagnostic ring overflow, route changes cancel stale work, and duplicate highs preserve a pending IRQ. The enable is answered on the daily line (`mca: USB-C port notifications enabled: owner 0x800c answered the enable`, 2026-12-06). |
| D2 PAN/PPM on the connector | `needs-live-check` | No DP plug has happened on the tablet: identify the firmware's actual DP Alt Mode entry and exit, port, orientation, pin, mux and HPD in both plug orientations. Confirm registration precedes the plug because the PAN fan-out has no replay. |
| D2 UCSI witness handoff | `ours-OK` (host), `needs-live-check` (wire) | The live worker binds a strictly framed PAN to the PianoPower owner's epoch, then requires a later committed attached sample and matching GPIO61 and UCSI orientation when available. Detach, role changes, link loss and expiry revoke discovery and sink I/O. |
| D3 shared combo-PHY contract and SM8750 tables | `ours-OK` | The lease excludes a second DP client. The fixture covers both orientations and all four supported pins, a safe SBU switch, per-orientation lane power, USB3+DP, C/E UTMI-as-PIPE, and exact restoration of inherited switch and PIPE state. Compile-time offset checks tie the active engine to the manifest-generated layout, common/rate/TX tables, AUX bytes and drive matrices. The board caps the PHY at HBR2. |
| D3 board resource provider | `ours-OK` (host), `needs-live-check` (wire) | Phase 2A connects the SM8750 provider to the service. It checks shared rails and parent gates, owns the DIO4485 GENI FIFO transaction, QMP and DP0 clocks, MMCX vote and DP0 resets, and leaves the parent MDSS interrupt to the panel. D/F requires a verified preinitialized USB3 PHY. The isolated profile disarms USB role switching and sleep. |
| D3 native AUX and EDID | `ours-OK` (fixture), `needs-live-check` (wire) | Up to 16 bytes per transfer, 250 ms completion bound, four native attempts on DEFER or timeout. DDC uses at most four attempts per block, with STOP recovery and segment/offset replay. NACK and short transfers end retries. Base and extended DPCD, single-sink branch topology, and up to four checksummed EDID blocks are checked. Confirm NACK/DEFER FIFO encoding, DDC framing and clock/reset sequencing on the monitor and dock. |
| D3 sink-caps retry window | `ours-OK` (host), `needs-live-check` | After an alt-mode entry a hub may re-attach its upstream link and leave AUX silent for a few hundred milliseconds with HPD high (the reverse orientation): the caps read is retried up to 15 times, 150 ms apart, while the route's witness holds (the reference driver's window). A lost route ends it before anything more reaches the wire; caps the sink answered but that do not parse are not retried. The D3 line prints `receiver caps after N retries`. |
| D4 CR/EQ, link budget and HPD IRQ | `ours-OK` (fixture), `needs-live-check` (wire) | TPS1–TPS4, shared drive requests from all active lanes, five CR polls per swing at most, five EQ polls at most, rate and lane fallback, and HPD loss in CR, EQ and PHY setup are covered. A healthy high IRQ reads DPCD 0x200–0x207 without disturbing the link. Lost lock or a branch topology change reprobes, and zero or multiple downstream sinks park the link. Mode admission uses the trained payload and RGB8 timing limits. The link configuration words match the reference (`dp_reg.h`, `dp_ctrl.c`: lanes 5:4, the 8 bpc code at 9:8, ASSR bit 10, LSCLK/4 at 13:14, flush mode 23:24). Live lock and fallback remain unverified. |
| D4 unplug and USB restore | `ours-OK` (fixture), `needs-live-check` (wire) | A stale route cannot retire a newer link. The engine stops mainlink and AUX before releasing PHY/clocks, preserves the shared claim on restore failure, and the worker schedules bounded retries. Verify real USB2 during C/E, USB3 during D/F, and USB and gadget recovery after exit. |
| D5 panel coexistence and resource admission | `ours-OK` (snapshot/model), `needs-live-check` | PianoDpu's arena leases CTL1, LM4/LM5, their ping-pongs, MERGE_3D_2, the DP pipes and INTF0 against a live occupancy snapshot (CTL, LM, INTF and pending-flush words), reserves two guarded IOVA slots under the panel's B1b root, and retires them with the VBIF halt acknowledged. The 120 Hz panel's live claims and bandwidth headroom with DP are unmeasured. |
| D5 visible 1080p60, then 4K60 | `ours-OK` (host), `needs-live-check` | Built end to end: DISPCC PIXEL0 M/N/D, the link's MSA, MVID/NVID and TU words, INTF_0's wide-bus timing, CTL flush and latch on INTF_0's frame counter, fetch through the SMMU slots. The order and the words match the reference (`dp_ctrl.c`, `dpu_hw_ctl.c`, `dpu_hw_intf.c`, `dpu_encoder_phys_vid.c`). At HBR2 RGB8 4K60 needs pins C/E and four trained lanes, the MDP clock at its 575 MHz OPP, and both DP pipes. |
| D5 SSPP and mixer words | `ours-OK` (host; the reference and the live DMA4 cursor) | A DP pipe carries the panel's cursor words (SRC_FORMAT 0x236ff, unpack B,G,R,X, SRC_OP_MODE bit 31) and a zero software pixel extension with the source size as its window, and sits on its mixer's first numbered stage under the opaque blend (0x100, 0x03ff0000): the base stage and the stages above blend nothing, as in the reference and ABL's panel path. The lease saves each mixer's found words and the unwind puts them back, the two source selects at "none". |
| D5 pipe ownership with the cursor plane | `ours-OK` (host) | The cursor plane holds DMA4 between two cursor-only swaps with no CTL bit to show it. The DP lease never chooses that pipe while the plane is enabled (`native-gop-display-cursor-plane`, default 1): a one-pipe mode takes DMA5, a two-pipe (4K) mode is refused and the next admitted mode is tried. A lease publishes the pipes it routes and the cursor plane refuses DMA4 while a DP lease holds it (the cursor is then composed). 4K60 therefore needs the cursor plane off at boot. |
| D5 refused connects | `ours-OK` (host) | One `D5: WxH@Hz refused (try n of 4): ...` line per mode tried names the DPU's answer (timing, a taken path, budget, a provider failure, a held lease); a failure after the acquire tries the next admitted mode, a bounded number of times per trained link. |
| D6 macOS publication | `ours-OK` (adoption proven with the RAM display; the physical head host-tested), `needs-live-check` (on DP) | The fake second IOMFB extended the desktop on hardware (dp-fake1, 2026-11-21: 5/5 plugs). The physical head starts disconnected, publishes the sink's EDID attributes and one admitted mode per generation, `hotPlug_notify(1)`, and routes generation-checked swaps to PianoDpu's arena; unplug cancels stale swaps. The swap-wait failures seen on the fake path (20 in dp-fake1) remain open. |
| D6 WindowServer and physical hot-plug | `needs-live-check` | Prove real extended scanout, disconnect/replug, stale-swap rejection, panel continuity and suspend with a live route. |
| Reachable on the daily line | `ours-OK` (host), `needs-live-check` | The 2026-11-28 sleep refusal pinned the live level at 0 on every `piano-sleep=1` boot. Since 2026-12-07 the refusal applies only without the power-tree join or without `piano-sleep-cancel=1`; the boot line says which rule is in force. |
| Sleep with a live route (X6) | `ours-OK` (host), `needs-live-check` | `setPowerState(kOff)` blocks admissions, wakes the worker, which closes the route with its own ladder, and waits bounded; an unclosed route cancels the suspend. PianoDpu is not in the power tree, so the close keeps the MDSS clocks. After wake the ladder re-admits the last route of a still-current ticket; otherwise the next PAN does. |

[PianoPower PAN fan-out](../../package/PianoPower/PortEvents.c) · [B7 connector path](usb-host.md) · [DPU and SMMU](dpu.md) · [D6 RAM backend](../../package/NativeGopDisplay/NativeGopDisplay.cpp) · [D6 head state](../../package/NativeGopDisplay/GopDpHead.h) · [D2/D6 handoff fixture](../../package/PianoDp/tests/dp_d6_handoff_host.cpp) · [Register fixture](../../package/PianoDp/tests/dp_aux_combo_phy_host.cpp) · [DP scanout model](../../package/PianoDpu/tests/dpu_dp_scanout_host.cpp)

The register reference supplies the address of `AUX_STATUS` without a field layout. The engine records that word and polls AHB status.
The fixture interprets the leading RX FIFO byte on the combined NACK/DEFER interrupt as a wire reply. Confirm this interpretation
and the DDC framing on SM8750. [Linux MSM AUX implementation](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/msm/dp/dp_aux.c) · [DP wire reply codes](https://github.com/torvalds/linux/blob/master/include/drm/display/drm_dp.h)

## Fix-image gate

**Status: the hold is lifted (owner 2026-12-07). The host side is closed; the wire side is the attended session below.** No image was built
for the 2026-12-07 change-set (`feat/dp-altmode`): build the daily image from a tree that carries it and keep the installed ESP as the
rollback. Host checks on that branch (2026-12-07): the six PianoDp suites under ASan/UBSan with warnings as errors (dp_host, dp_d0,
dp_edid_aux_stress, the Phase 2D end-to-end model 1,132,304 checks, aux/combo/connector 1,207,264, dp_sm8750 56,698, dp_d6_handoff; 0
failures), PianoDpu's suites (the DP scanout model 3,634 checks, the shared MDSS SMMU model 469,178, the flip suite with the cursor
refusal), the arm64e objects of both kexts and their import checks against the pinned 27.3 kernel (0 unresolved).

1. **Control (unattended, the daily image, nothing plugged).** `PianoDp: start: piano-dp=2: D3 discovery requested ...`, `stage 1: D1
   survey (... an enabled and hardware-gated GCC display AHB counts as on ...)`, `gate: MDSS powered, AHB and MDP clocks on`, the DISPCC
   DP branches off, `dpu verdict: ...`, `survey done: N MMIO loads, 0 stores`, `D3: SM8750 combo-PHY provider armed`,
   `D3: power tree joined with suspend cancel`, and `NativeGopDisplay: AppleParavirtGPU nub on gop-display, 2 display ports (USB-C
   DisplayPort)`. The panel at 120 Hz, the USB console and charging as without it. One display port means the stream profile refused
   a structural term: read the `PianoDpu: start` and `B1b` lines.
2. **First live pass (attended; the control channel is Wi-Fi ssh or the pstore dump: with a monitor on the port there is no USB
   console).** Boot on the Mac cable with `machdep.piano_usbc.dp=0`, wait for `PianoPower: mca: USB-C port notifications enabled: owner
   0x800c answered the enable` and `PianoDp: port events: registered with PianoPower (slot N)`, then swap the cable for a USB-C monitor
   or a USB-C-to-DP adapter (pins C/E). Per plug: `PianoDp: event #n: 32 bytes: ...`, `port 0: SVID 0xff01 DisplayPort, mux ..., orientation
   normal, pin C, HPD high`, `port 0: attach`, `port 0: DisplayPort alt mode entered: pin C (4 lanes, USB 2 only)`, `port 0: HPD high`. This
   is D2; a missing `PianoDp: event` while PianoPower logs notifications is the fan-out.
3. **Staged with the level switch (same boot, no replug needed: a switch change re-admits the last route).**
   `machdep.piano_usbc.dp=1`: `D3: probed at machdep.piano_usbc.dp=1: DPCD 0x12, EDID N blocks (no link training); route restored` proves the
   DIO4485, the QMP DP half and AUX (D3). `=2`: `D3: CR/EQ and alignment, 4 lanes at 540000 kHz after n attempts; DPCD ..., EDID ..., N RGB8
   timings` proves the link (D4); `receiver caps after n retries` marks the hub case. `=3`: `D5: generation 1, INTF_0 latched 1920x1080 at
   148500 kHz`, `NativeGopDisplay-ext: DP generation 1 connected, EDID 0x....:0x...., 1920x1080, INTF_0 frame n`,
   `NativeGopDisplay-ext: display on`, `first swap submitted`: the monitor shows an extended desktop (D5, D6). A refused mode names its
   reason (`D5: 3840x2160@60 refused (try 1 of 4): the DPU path is taken ...` is the cursor plane's pipe: boot with
   `native-gop-display-cursor-plane=0` for 4K60). Then the plug turned over (`orientation reverse`, the same ladder), a powered USB3 dock
   (pin D, two lanes; refused until the USB3 PHY is up), unplug (`port 0: HPD low: unplug 1`, `DP stream: generation 1 retired before link
   release`, `D3: mainlink and AUX stopped, shared route restored`), the USB console or the gadget back, 20 plug cycles.
4. **Release criteria.** D5 panel-safe scanout and USB coexistence, D6 WindowServer evidence for an extended desktop, 4K60 with
   `native-gop-display-cursor-plane=0` on a negotiated four-lane C/E route, and a suspend with a live route (the route closes: `DP stream:
   generation n retired`, `D3: mainlink and AUX stopped`; else `DP suspend cancelled`). Stop on a panic, a panel stall or a new underrun,
   an unreleased DPU/SMMU resource (`D3: shared route restore retry limit reached, lease retained`), or a failed USB recovery. Rollback at
   once with `machdep.piano_usbc.dp=0` (the ladder closes the route), by a boot with `piano-dp=0`, or the previous ESP. Keep the control
   and candidate hashes, merged arguments and boot identities with locally retained evidence. Share only sanitized diagnostics.

[DP diagnostic image builder](../../tooling/k27/build-dp-test-images.sh) · [DP native build](../../tooling/k27/build-native-piano-dp.sh)

## Original DisplayPort design and bring-up plan (2026-11-11 to 2026-11-12)

Status, 2026-11-11: **design, and the first slices built offline** (host-tested and linked, not run): `package/PianoDp` level 1
(D1 the read-only survey, D2 the DSP's port notifications through PianoPower's new read-only fan-out) and D6 (a fake second display
in NativeGopDisplay, no hardware), all inert without `piano-dp=N` (§8.1); the batched tablet test list is §8.2. No DP register is
written. Backlog item B8 (`../BACKLOG-hardware.md`); it builds on B1 (the DPU, `dpu.md`) and B7 (the Type-C port, `usb-host.md`).
Template: `README.md`.

### 1. Purpose and gate

Ubuntu v0.6.0 drives an external display over the USB-C port: both plug orientations, hot-plug, a 4K 60 Hz extended desktop;
v1.1.0 recovers USB after a DisplayPort-only unplug. Natively nothing drives DP: the boot stages never light it, so every register is
programmed from scratch. Gate: daily use with a monitor or a dock. Not on any login milestone, after B1b (zero-copy flips and the
display SMMU window) and B7's Type-C half (the DSP's port notifications decoded).

### 2. Hardware facts

Sources: the piano boot DT ("DT"); the Ubuntu piano kernel piano/dev 7f8d6bed (GPL, facts only): `drm/msm/dp/*`, the DPU 12.0
catalog `dpu_12_0_sm8750.h`, `phy-qcom-qmp-combo.c`, `dispcc-sm8750.c`, `pmic_glink_altmode.c`, `fsa4480.c`, `dwc3-qcom.c` ("msm",
"qmp", "glink"); `dpu.md` and `usb-host.md` for what is already established.

| Item | Value | Source | State |
|---|---|---|---|
| Controller | `displayport-controller@af54000`, `qcom,sm8750-dp` (driver data = sm8650's: controller 0, wide bus): ahb `af54000` (0x104), aux `af54200` (0xc0: HPD + AUX), link `af55000` (0x770), p0 `af56000` (0x9c), p1 `af57000` (MST, unused); MDSS hwirq 12 (MDSS = SPI 83); power domain MMCX; OPPs 270/540/810 MHz link = low_svs/svs_l1/nom; no SMMU stream of its own (it masters nothing) | DT, msm | verified (source); `status = okay` in the boot DT, nothing programmed: needs-boot |
| Endpoint | `data-lanes = <0 1 2 3>`, **`link-frequencies` 1.62/2.7/5.4 GHz: piano's stock limit is HBR2** ("stock limits the DP link clock to 540000 kHz") → at most 4 × 5.4 Gbit/s (17.28 Gbit/s of payload) | DT, Ubuntu dts K:b364e5a90e68 | verified |
| Graph | DPU INTF0 → DP → QMP DP input → connector SS port; DIO4485 on the connector's SBU port | DT | verified |
| DISPCC | AHB (6), DPTX0 AUX (16, TCXO 19.2 MHz, rcg 0x8234), LINK (19, src rcg 0x81e8 ← QMP `link_clk`), LINK_INTF (22, divider 0x8200), PIXEL0 (23, MND rcg 0x8204 ← QMP `vco_div_clk`), PIXEL1 (25, MST); branches 0x804c/0x8054/0x805c/0x8060/0x8064 | DT, dispcc-sm8750.c | verified (source) |
| Registers | aux: HPD_CTRL 0x00, HPD_INT_STATUS 0x04 (state b31:29), ACK 0x08, MASK 0x0c, REFTIMER 0x18, AUX_CTRL 0x30, AUX_DATA 0x34, AUX_TRANS_CTRL 0x38 (I2C 0x100, GO 0x200), AUX_STATUS 0x44; ahb: HW_VERSION 0x00 (major 31:28, minor 27:16, step 15:0; read once after a controller reset), SW_RESET 0x10, PHY_CTRL 0x14, INTR_STATUS 0x20/0x24/0x2c; link: MAINLINK_CTRL 0x00, STATE_CTRL 0x04 (TPS1..4 = b0..3, SEND_VIDEO b7, PUSH_IDLE b8), CONFIGURATION_CTRL 0x08 (lanes − 1 in 5:4), lane map 0x38, MAINLINK_READY 0x40; p0: TIMING_ENGINE_EN 0x10, INTF_CONFIG 0x14 | msm `dp_reg.h`, `dp_ctrl.c` | verified (source) |
| Clocked access | msm enables the core clocks (MDSS AHB + DPTX0 AUX) before any ahb/aux access, the link clocks (LINK + LINK_INTF) before the link block, PIXEL0 before p0; `msm_dp_snapshot` reads nothing while DP is off "to avoid crash due to unclocked access". The DPU's own snapshot (`dpu_kms_mdp_snapshot`) reads every CTL, LM and INTF (INTF0/3 included) with only the MDSS clocks on. AUX_DATA is the transaction FIFO (a read has an effect) | msm `dp_ctrl.c`, `dp_display.c`, `dpu_kms.c` | verified (source) |
| QMP DP part | v8 offsets: DP serdes +0x3000, TX A/B +0x3400/+0x3800, DP_PHY +0x3c00 (PD_CTL +0x18, MODE +0x1c, AUX_CFG0..9 +0x20..0x44); DP_COM (shared with USB3): PHY_MODE_CTRL +0 (b1 DP, b0 USB3), TYPEC_CTRL +0x10 (b1 software select, b0 reverse); AUX init PD_CTL 0x67, AUX_CFG = 00 13 a4 00 0a 26 0a 03 b7 03; rates 1.62/2.7/5.4/8.1 by serdes tables, VCO_DIV 1/1/2/0, vco_div_clk 810 MHz (RBR) / 1350 MHz; swing/pre-emphasis tables per rate band; supplies L2D 0.88 V, L3G 1.2 V; GDSC USB3_PHY. Read-only words (D1): DP_PHY REVISION_ID0..3 +0x00..0x0c, CFG +0x10, CFG_1 +0x14; sm8750's layout takes the v6 DP_PHY words VCO_DIV +0x70, AUX_INTERRUPT_STATUS +0xe0, STATUS +0xe4 (b0 tsync done, b1 PHY ready); DP serdes CMN_STATUS +0x2c8 (b0 freq done, b1 PLL locked), C_READY_STATUS +0x2f0 (b0); PD_CTL bits (1 = powered) PWRDN 0, PSR 1, AUX 2, LANE_0_1 3, LANE_2_3 4, PLL 5, CLAMP 6 (msm's power-off value 0x02) | qmp | verified (source) |
| Orientation | DP_COM TYPEC_CTRL reverse bit; DP_PHY MODE 0x4c reversed / 0x5c normal; with 2 DP lanes (pin D) the unused pair is powered down by orientation | qmp | verified (source) |
| DIO4485 | I2C3 (`i2c@a8c000`) 0x42: DP only (pins C/E) ENABLE 0xe0, SELECT 0x00 / 0x60 reversed; DP + USB (D/F) 0xf8, 0x18 / 0x78; USB 0x98, 0x18; SBU off + 35 µs before a change, 15 µs after | fsa4480.c | verified (source) |
| HPD | **from the DSP**, not a pin: PAN owner 0x800c, notification opcode 0x16 (SVID in opcode b31:16), payload @12 port, @13 orientation (0 normal, 1 reverse, else none), @14 mux (0 no connection, 1 USB3, 2 DP 4 lanes, 3 USB3 + DP, 4 tunnel), @15 reserved, @16 VID, @18 SVID (le16 each), @20 b5:0 pin assignment (0 none, 1 = A .. 6 = F), b6 HPD state, b7 IRQ_HPD (tunnelling: speed/cable bits), @28 reserved: exactly 32 bytes (Linux drops any other length); SVID DP with mux 0 = the safe state (an HPD-low report); enable = write request 0x15 cmd 0x10, ack = 0x15 cmd 0x11 arg port after every notification; `pan_ack` acks piano's two ports without a connector node (3 ports, 1 connector: `connector@0`, so port 0) | glink, DT, `usb-host.md` §2.3 | verified (source); PianoPower enables/acks PAN and, since 2026-11-11, hands each notification read-only to its port-event clients (PianoDp decodes) |
| Pin assignments | C, E: DP on four lanes, no USB 3 (USB 2 only): QMP "DP only", DIO4485 C/E words; D, F: two DP lanes + USB 3: QMP "USB3 + DP"; A, B (legacy): fsa4480 refuses them, msm's QMP mux takes any non-C/E DP state as USB3 + DP. At piano's HBR2 cap only four lanes carry 4K60 (12.8 of 17.28 Gbit/s; two lanes: 8.64, i.e. 1440p60 or 4K30): **4K60 needs pins C/E, and then USB 2 only** | qmp `qmp_combo_typec_mux_set`, fsa `fsa4480_set`, DT | verified (source) |
| USB in DP-only modes | pins C/E take all four lanes: USB3 is gone, USB2 continues with the UTMI clock as PIPE clock (QSCRATCH GENERAL_CFG +0x08), else the next xHCI reset times out (K:68d28640e1d1) | dwc3-qcom.c | verified (source) |
| DPU path | INTF0 `+0x34000` = DP (INTF3 `+0x37000` its MST pair); 6 CTLs, 8 LMs (pairs; **DSPP only on LM0–3**), PP0–7 (PP2/3 → MERGE_3D_1 `+0x4f000`), max mixer width 2560 (4K needs two LMs + MERGE_3D); the panel holds CTL0, LM0/1, PP0/1, MERGE_3D_0, DSC; INTF0 underrun/vsync = TOP0 bits 24/25 | catalog, `dpu.md` §2 | verified (source); the panel's allocation: needs-boot (B1a) |
| SMMU | all MDSS fetch uses stream 0x800 (`iommus = <0x800 0x2>`): an external display's pipes use **the same bank as the panel**, i.e. B1b's windows | DT, `dpu.md` §4.2 | verified |
| Bandwidth | MDSS interconnects `mdp0-mem` (MDP → EBI1) and `cpu-cfg`; no `mdp1-mem` on piano; 4K60 ARGB fetch ≈ 2.0 GB/s on top of the panel's 3.28 | DT | verified (DT); the vote path natively: open |

### 3. Ubuntu as the specification

- **Bring-up** (`dp_display.c` plug, `dp_ctrl.c`, `dp_aux.c`, `dp_panel.c`, `dp_link.c`): plug → runtime PM on → AUX on → PHY init (DP
  mode, orientation) → DPCD receiver caps (0x000–0x00f, LTTPR) → EDID over I2C-over-AUX (address 0x50, 128-byte blocks) → link
  training → stream. Training: CONFIGURATION_CTRL, DPCD 0x107/0x108 (downspread, 8b/10b), per LTTPR then sink; TPS1 with scrambling
  off (≤ 4 tries at a swing level, the counter reset when the swing changes, fail at swing 3), then TPS4/3/2 by sink capability
  (≤ 6 tries), swing ≤ 3 and pre-emphasis ≤ 3 − swing, using the largest requests across active lanes. CR failure lowers the rate
  (8.1 → 5.4 → 2.7 → 1.62) and halves the lanes at RBR. EQ failure halves the lanes, or lowers the rate if CR was lost. The
  reference driver makes at most four attempts.
  Stream: MSA and TU parameters, STATE_CTRL = SEND_VIDEO, READY_FOR_VIDEO within 500 ms.
- **Ubuntu's own fixes** (behaviour to keep): HPD state updates serialised (K:e48b1df708c6); no "trained" after a reinit
  (K:ed4c4df5093c); PHY powered off before it is torn down, only taken link resources released (K:6ccaa73e98d1, K:bb5b7685c75c); one
  runtime PM reference per plugged state, link caps reset on every DPCD read, PHY power-on and DPCD status returns checked
  (K:e0809dab97a5, K:6d3ee7df5868, K:095e64bebff3); DIO4485 and altmode route failures honoured (K:93dcfedee755).
- **Open in Ubuntu**: DP (and the hub) after resume: the DP link clock fails to enable (device.md issue #21). Natively: unplug the
  stream before s2idle and re-train on wake; never carry DP across a sleep at first.

### 4. Design

**4.1 Owners.** A new kext **PianoDp** owns the DP controller, the DP half of the QMP PHY and the DIO4485's DP states. **PianoDpu**
owns every DPU register (dpu.md §4.1) and grows an "external path" API. **PianoPower** owns the DSP and hands PianoDp each port
event through the DSP client contract (`package/include/PianoAdspContract.h` "USB-C port events": `piano_port_events` /
`piano_port_seen`, next to its channels and QRTR ports; **built 2026-11-11** as a read-only fan-out in a new file,
`package/PianoPower/PortEvents.c`, with one hook where PianoMca.c's codec takes a notification). Under the contract's rules: called on
PianoPower's thread (`piano-power`, which runs the charger), after the acknowledgement is queued, the bytes as received; the client
copies the event and wakes its own thread; PianoDp is listed after PianoPower. The decoding is the client's (`package/PianoDp/DpPort.h`),
PianoPower stays the only one that sends anything to the port owner. The combo PHY's shared
DP_COM block (mode, orientation, reset, power-down) gets **one** owner shared by PianoUsbHost's USB3 mode (B7 H7) and PianoDp: a small
header-level "combo PHY" state machine in PianoUsbHost that PianoDp calls (mode USB3 / USB3+DP / DP, orientation), so a mode change
never races. NativeGopDisplay grows the second IOMFB instance (4.5).

**4.2 HPD and the port.** On a DP SVID notification: orientation → DIO4485 SELECT (SBU → AUX lanes) → DP_COM mode by the pin
assignment (C/E: DP only, and PianoDwc3/PianoUsbHost's UTMI-as-PIPE; D/F: USB3 + DP 2 lanes) → PianoDp's plug. HPD state 1 → plug
(4.3), 0 → unplug, IRQ_HPD → read DPCD 0x200–0x205 (sink count, IRQ vector, lane status) and re-train if CR/EQ/symbol lock was lost.
Every notification is acked (PianoPower already does). Serialised on one work thread (Ubuntu's K:e48b1df708c6 race).

**4.3 Link.** PHY: GDSC + aux/com_aux/ref clocks (GCC, PianoUsbHost's checks), DP_COM mode, AUX init (§2 values), DISPCC AUX clock;
AUX transactions through AUX_DATA/AUX_TRANS_CTRL (16-byte native AUX, I2C-over-AUX for EDID, DDC segment pointer 0x30 for blocks
above 1); training as §3 with the serdes table of the chosen rate, VCO_DIV, DISPCC LINK rcg parent = QMP link clock (its frequency
is the rate / 10), swing tables. The rate is capped at HBR2 (DT). **Lanes**: pin C/E → 4 (4K60 8 bpc RGB: 533.25 MHz × 24 = 12.8
Gbit/s < 17.28); pin D → 2 (8.64 Gbit/s: 4K30 or 1440p60 at most); mode choice from EDID against that budget.

**4.4 Stream and the DPU's second path.** From EDID the preferred mode that fits the link: DISPCC PIXEL0 MND from `vco_div_clk`
(1350 MHz at HBR2) to the pixel clock (wide bus: INTF0 runs at pixel / 2); INTF0 timing from scratch (dpu.md's INTF fields); MSA +
TU programming; CTL1 (video mode, INTF0 active), LM2 (+ LM3 and MERGE_3D_1 above 2560 wide), PP2/PP3, one DMA pipe (multirect for
the two halves) or VIG2/VIG3 (QSEED for a scaled mirror), DSPP2/3 only for Night Light on the external display (optional). Fetch
addresses from B1b's SMMU window allocator on stream 0x800 (a 4K ARGB surface is 33.2 MB: one 32 MiB-window slot of 8100 pages just
fits; a 5K surface would need two slots). Vblank: TOP0 bit 25 (INTF0 vsync), the same SPI 83 dispatcher B1b adds. MDP clock and
MMCX corner: the panel's 120 Hz path plus a 4K60 path may need a higher MDP clock than ABL left (B1a measures the current one);
DDR: +2 GB/s needs a bus vote (open: RPMh BCM path natively).

**4.5 The macOS side.** Facts from `native-gop-display.md` §2: WindowServer's IOMobileFramebuffer.framework finds the
`paravirtualizedgraphics,gpu` arm-io node, sums the `DisplayPortCount` of its `AppleParavirtGPU` services and waits for that many
IOMobileFramebuffer services; NativeGopDisplay is one `IOMobileFramebufferLegacy` subclass (27.0.1 ABI generated at build time)
that reports one timing and `hotPlug_notify(1)`. Design: `DisplayPortCount = 2` on the nub; **a second NativeGopDisplay instance**
(the same class, a second matching category, a "DPU flip" backend instead of the GOP copy: there is no GOP framebuffer for DP, and
even a CPU copy needs the SMMU window because XNU's RAM is above 4 GiB; for D7 a leaf class of its own, so the drivers that look the
panel's display up by class name keep finding the panel) that starts **disconnected** (`hotPlug_notify(0)`) and on
PianoDp's "link up" publishes the EDID modes as its timings and the EDID (manufacturer, product, physical size) as display
attributes, then `hotPlug_notify(1)`; unplug → `hotPlug_notify(0)`, pipes parked. Swaps of that instance go to PianoDpu's external
flip. Whether WindowServer turns a paravirt-type IOMFB's hot-plug into an extended desktop is **unknown** (the VM's displays are
fixed at boot): D6 below tests it before any DP code exists (built 2026-11-11, §8.1: the second instance with a RAM surface where the
"DPU flip" backend will be, its own match category and UUID, `hotPlug_notify` on a timer). Fallback if it does not: a **hardware mirror** (D5b): the external path
scans the panel's current surface through a VIG pipe's scaler, no macOS change at all; or, last, two displays fixed from boot (the
external one dark until plugged).

**4.6 Power.** DP lit ≈ the QMP PHY + DP controller + a second DPU path + its DDR traffic: *inferred* 0.4–0.8 W at 4K60; nothing when
unplugged (PHY powered down, DISPCC DP clocks off, CTL1 idle). Unplug before s2idle (§3 open issue).

### 5. Dependencies

- **B1b** (hard): the SMMU bank of stream 0x800 reprogrammed in place with IOVA windows, the flip path and vblank IRQ; B1a's
  allocation of CTL/LM/PP/MERGE_3D on the panel.
- **B7** (hard): H2 (PAN payload decoded in PianoPower), the combo PHY owner, the UTMI-as-PIPE switch for pins C/E, the role lock
  (K:9834284b801f: Type-C clock updates share the dwc3 role lock); the DSP up (PianoPower level 2 healthy).
- I2C to the DIO4485 (QUP1 SE3 pins gpio44/45: bit-banged as PianoBacklight's `BitI2c.h`, or a GENI I2C helper).
- An RPMh/ICC path for the MMCX corner and the DDR bandwidth vote (shared need with B10 video, B11 camera).

### 6. Boot args

Built (2026-11-11). The table shows the arguments; the installed defaults since 2026-12-06 are `piano-dp=2`, `piano-dp-train=1`,
`piano-dp-live=1` and `piano-dp-stream=2` (desktop), with `piano-dpu-dp=1` and `piano-dpu-smmu=3` on PianoDpu; `piano-dp=0` turns the
service away in probe(). The run-time switches are the arbiter's (`machdep.piano_usbc.*`, the dock concurrency section):

| Arg | Default | Effect |
|---|---|---|
| `piano-dp=1` | 0 | Read-only D1 survey and D2 port events, which require `piano-power=2`. |
| `piano-dp-train=1` | 0 | D3 DPCD and EDID discovery and SST link training. Requires `piano-dp>1` and `piano-dp-live=1`. |
| `piano-dp-live=1` | 0 | Arm the Phase 2A board provider in the isolated profile. Requires fake display and system sleep off, `piano-usb<2`, `piano-usbhost<5`, and zero USB host handoff and UOR. |
| `piano-dp-survey=0` | 1 | Skip the survey. At level 1 this leaves D2/D6 without DP MMIO. |
| `piano-dp-raw=N` | 16 | the bytes of the first N port notifications logged (0..1000) |
| `piano-dp-delay=S` | 0 | wait S s before the survey |
| `piano-dp-fake=S` | 0 | **D6** (NativeGopDisplay, with `piano-dp>=1`): the nub reports 2 display ports, a second display backed by RAM starts disconnected and is hot-plugged S s after its start (1..3600) |
| `piano-dp-fake-boot=1` | 0 | D6: the second display connected from its start instead (the "fixed from boot" fallback) |
| `piano-dp-fake-unplug=U` | 0 | D6: then unplug and plug again every U s (5..3600) |
| `piano-dp-fake-cycles=N` | 1 | D6 with U: N plugs in all (1..50), ending plugged |
| `piano-dp-fake-mode=WxH@Hz` | 1920x1080@60 | D6: its one timing (640..3840 × 480..2160, 24..120 Hz, W even) |
| `piano-dp-fake-mm=WxH` | 527x296 | D6: its physical size in mm (a 24-inch 16:9 monitor) |
| `piano-dp-fake-primary=N` | 0 | D6: its `primary` property (the panel's is 0; 1 is the variant to try if D6a fails) |

Planned beyond D3: test pattern, mirror, extended; `piano-dp-rate=1620|2700|5400`
(cap below HBR2), `piano-dp-lanes=1|2|4`, `piano-dp-mode=WxH@Hz` (override EDID).

### 7. Kernel collection

Built: `package/PianoDp` (`PianoDp.cpp`; portable `DpHw.h`, `DpSurvey.h`, `DpPort.h`, `DpFake.h`; `tests/dp_host.cpp`),
`tooling/k27/build-native-piano-dp.sh` (host tests, a store check of the portable headers and of the kext source, the objects, the
import check: PianoPower's `piano_port_*` / `piano_adsp_health` come from PianoPower), `tooling/k27/kext/PianoDp.json` (library
`com.unixnu.driver.PianoPower`), in `configs/k27-native-kexts.txt` after PianoPower. PianoPower gains `PortEvents.c` (+ its host test
`tests/port_events_host.cpp` in `build-native-piano-power.sh`); NativeGopDisplay gains D6 (the personality `NativeGopDisplayExternal` in
`NativeGopDisplay.json`, the vtable check unchanged). Linked 2026-11-11: PianoDp ≈ 30 KB of code and strings, 2.7 KB `__DATA,__const`
(its vtable), 1.2 KB `__bss` (the page table).

The kext object build generates the PHY headers and compiles `DpComboPhy.cpp` and `DpAuxEngine.cpp` with the survey. The
arbiter owns the route from acquisition to restore. It restores the saved DIO4485 configuration. In C/E it also restores the saved PIPE selection before releasing the USB owner.
In D/F it leaves QSCRATCH alone. The provider supplies shared-resource votes, clock readiness and the DIO4485 bus lease. The
engine stops mainlink and AUX before powering off the DP PHY and dropping its votes. If a shared restore fails, the lease stays
held for a retry. P0 timing (`DpSm8750::startStream`: DISPCC PIXEL0, the P0 and link stream words) and the DPU scanout
(`PianoDpu/DpuDpScanout.cpp`: INTF_0, CTL1, LM4/LM5, MERGE_3D_2, the DP pipes, the SMMU slots) are built (2026-11-28).
[Combo-PHY contract](../../package/PianoDp/DpComboPhy.h) · [Native object build](../../tooling/k27/build-native-piano-dp.sh)

For D3/D4 the boot-lifetime SM8750 provider uses the latest admitted port 0 PAN independently of the diagnostic ring. Pending
IRQs survive repeated HPD highs on that route. PianoPower revokes the witness on receipt of a route edge, and admission requires
a committed UCSI status requested after the PAN was delivered. The ticket checks the PAN generation, PianoPower's connector epoch,
committed UCSI status and GPIO61 during AUX and training-ready polls. Teardown parks mainlink, stops AUX and restores the shared
route. DP clock branches must halt before the provider restores their sources. The provider borrows the enabled MDSS AHB clock
and keeps the MMCX vote at or above the panel's NOM_L1 floor. The worker retries restoration up to three times at 100 ms intervals.
The service logs the trained link and first admitted RGB8 timing when one fits.
[D3 service](../../package/PianoDp/PianoDp.cpp) · [AUX engine](../../package/PianoDp/DpAuxEngine.cpp)

The trainer reads the base and advertised extended DPCD receiver caps. It starts at the highest rate and lane count allowed by the
source, sink and pin assignment. On CR or EQ failure it tries lower rates down to RBR before halving the lane count and restarting
at the highest permitted rate. Each attempt starts at zero swing and pre-emphasis. CR polls up to five times at each voltage swing,
including when pre-emphasis changes or the sink returns to a previous swing. A failed poll at maximum swing ends CR. EQ polls up
to five times and requires CR, channel EQ and symbol lock on every active lane, plus interlane alignment. Both phases take the
largest swing and pre-emphasis requests across the active lanes and clamp the pair to `swing + pre-emphasis <= 3`. HPD loss
aborts training and parks the source pattern without further sink transactions. [Training and stream model](../../package/PianoDp/DpLinkTrain.h) · [Upstream facts and source pins](../../package/PianoDp/UPSTREAM)

The QMP lookup uses the manifest-generated v6 drive matrices at RBR/HBR and the v5 matrices at HBR2/HBR3. The host runner tests
every legal drive pair, the per-rate serdes selection and fallback across 1, 2 and 4 lanes. HBR3 is exercised by explicitly
raising the source cap in synthetic tests. Native training, PHY lookup and timing admission default to Piano's DT cap of HBR2.
[PHY lookup](../../package/PianoDp/DpQmpPhy.h) · [QMP data provenance](../../data/dp/README.md) · [Host runner](../../package/PianoDp/tests/run-dp-host.sh)

The hotplug model consumes serialized HPD events for one SST sink. A branch must report one downstream sink before the model
reads EDID. An active IRQ records the service vector and checks the sink count, downstream-change flag and trained lanes.
Loss of lane lock or alignment triggers a fresh probe and training. A change behind an occupied branch refreshes EDID, and an
empty or multi-sink branch parks the stream. The model retries each 16-byte EDID read up to four attempts total on DEFER or
timeout. The adapter owns stream, PHY and AUX cleanup. [Hotplug model](../../package/PianoDp/DpHotplug.h)

The EDID parser checks the declared block count and every 128-byte checksum, including CTA-861 extensions. It decodes CTA SVDs
and audio flags, HDMI VSDB video codes, and DisplayID Type I and VII timings and tile topology. The timing builder returns up to
16 distinct progressive RGB 8 bpc timings in detailed-timing order followed by video-code order. It filters out 4:2:0-only
entries and multi-tile displays, and applies the 3840×2160 raster and 594 MHz pixel-clock limits. CTA UHD60 (VIC 97/107) uses
594 MHz × 24 bits = 14.256 Gbit/s. Four HBR2 lanes supply 17.28 Gbit/s before the two-symbol reserve per 64-symbol TU. Two HBR3
lanes supply only 12.96 Gbit/s even before that reserve. The host suite verifies CTA UHD60 on four HBR2 and HBR3 lanes,
1080p60 on two HBR lanes, and rejection of corrupt blocks, 8K60 and over-budget timings. All six DP binaries build with
`-Wall -Wextra -Werror` and ASan/UBSan. The read-only level 1 survey defaults off and issues zero MMIO stores.
[EDID model](../../package/PianoDp/DpEdid.h) · [External timing builder](../../package/PianoDp/DpExternalModes.h) · [Mode and training fixture](../../package/PianoDp/tests/dp_d0_host.cpp)

### 8. Ladder and effort (RAM boots, owner present with a monitor and a USB-C/DP cable or dock)

Status 2026-12-07: D0–D8 are built and host-tested (the rows below are the 2026-11-11 plan with its effort estimates); none of the
hardware rows has run. D6's macOS adoption was proven on the tablet with the RAM display (dp-fake1). The next step is the attended
session in the [Fix-image gate](#fix-image-gate).

| Step | What | Pass | Effort |
|---|---|---|---|
| D0 | offline register map, decoders, EDID/CTA, link budget, AUX/DPCD training model, MSA/TU | DP host suite passes under ASan/UBSan | completed offline |
| D1 | survey (`piano-dp=1`, read only, **unattended**): the DP gates, the controller and PHY when clocked, the DPU's DP side | the survey lines through `survey done`, no stall or reset; the gates and the DPU verdict as found | built; 1 boot |
| D2 | port events (`piano-dp=1`, PianoPower level 2, read only, **attended**): plug a monitor both ways, with a dock | orientation/mux/pin/HPD per plug match Ubuntu's | built; 1 session |
| D3 | DIO4485, DP_COM and AUX in both plug orientations | DPCD caps and checksummed EDID on 2- and 4-lane routes | Native provider built, needs live qualification |
| D4 | SST link training up to HBR2 | CR/EQ and alignment at the reported rate and lane count | Register engine built, needs live qualification |
| D5 | 1080p60 test pattern from a kernel buffer, then mirror through a VIG pipe | visible advancing frames and panel continuity | 1–2 weeks |
| D6 | macOS: a second NativeGopDisplay instance with a fake connected 1080p display (no DP) | Settings shows two displays, windows move across (unattended: the second display's swaps and thumbnails) | built; 1–4 boots (independent of D1–D5) |
| D7 | extended desktop on DP: EDID modes, hot-plug → `hotPlug_notify` | arrange, plug/unplug 20× without a hang | 1–2 weeks |
| D8 | 4K60 (two LMs + MERGE_3D_1, pins C/E, USB2 continues), clocks and DDR vote | 3840×2160@60 stable 30 min, USB keyboard still works | 1 week |
| D9 | robustness: teardown order, unplug while streaming, USB back after unplug (v1.1.0), s2idle with/without DP | no reset, USB3 back after a DP-only unplug | 1 week |

**Verdict:** feasible on the hardware side (Ubuntu proved every piece; nothing needs firmware or a vendor blob); the macOS-side
extended desktop is the real unknown (D6 settles it early and cheaply). Total ≈ **9–13 weeks** of work after B1b and B7 H2, about
half of it attended. A mirror (D0–D5) is ≈ 5–7 weeks and needs no macOS change.

#### 8.1 The first slices as built (2026-11-11, offline: host-tested and linked, not run)

**D1, the survey** (`piano-dp=1`; `package/PianoDp/DpSurvey.h`, every access a load, no store in the file or in the kext). Order and
gates: PianoDpu's display gate (GCC display AHB → DISPCC; MDSS GDSC, AHB, MDP); DISPCC's DP branches and RCGs (only DISPCC's own
gate: GCC display AHB); the controller as msm clocks it: ahb + aux only with the MDSS gate open **and** DPTX0 AUX on, link only with
LINK + LINK_INTF on too, p0 only with PIXEL0 on too, AUX_DATA and HPD_INT_ACK never, p1 (MST) never; the QMP PHY by PianoUsbHost's
rule (USB3_PHY_GDSC on, aux and com_aux on): DP_COM, the USB3 PCS words, the DP half's revision/CFG/PD_CTL/MODE/AUX_CFG0..9 (as
found, logged, not used)/VCO_DIV/STATUS and the DP serdes status; with the MDSS gate open the DPU's DP side: every CTL (the panel's
path from INTF1/INTF2), every LM, MERGE_3D 0..3, INTF0 and INTF3, TOP's interface and interrupt words, then the verdict (a free CTL
from CTL1, the LM pair from LM2/LM3, MERGE_3D_1, INTF0: "the 4K path is available" or what is taken); the TLMM words of gpio61
(orientation) and gpio44/45 (the DIO4485's bus; the DIO4485 itself is not read: an I2C read takes the pins). Expected on a native
boot (needs-boot where marked):

```
PianoDp: start: piano-dp=1: read only: the D1 survey (...), then the port events (D2: needs piano-power=2, whose DSP sends them); nothing is written
PianoDp: stage 1: D1 survey (read only; every block behind its clock gate)
PianoDp: gate: MDSS powered, AHB and MDP clocks on (gcc disp ahb ..., dispcc mdss gdsc 8....... ahb ... mdp ...)
PianoDp: dispcc dp branches: aux 8....... (off) link 8....... (off) link_intf ... (off) pixel0 ... (off) ...      <- expected: ABL never lit DP
PianoDp: dispcc dp rcgs: aux .../... (root on|off, source N, half-divider N) link ... pixel0 ... (M N D) pixel1 ... link divider ...
PianoDp: dp controller: DPTX0 AUX clock off (the controller's core clocks): not read (nothing natively lights DP)
PianoDp: qmp: not read (the PHY's power domain or its aux/com_aux clock is off: ...)    | or: qmp dp_com: mode ... (USB3 only) ...  (needs-boot, §10.4)
PianoDp: dpu top: ...; dpu ctl0: ... intf 0x6, lm 0x3 ...; dpu ctl1: ... (free); dpu lmN: ...; dpu merge_3d: ...
PianoDp: dpu intf0 (DP): en 00000000 (timing engine off), ...; dpu intf3 (DP MST): ...
PianoDp: dpu: the panel's path is ctlN (intf 0x6, lm ..., merge_3d ...); busy: ...                                      (needs-boot, B1a)
PianoDp: dpu verdict: ctl1, lm2/lm3, merge_3d 1 and intf0 appear idle in the snapshot
PianoDp: pins: gpio61 (Type-C orientation) cfg ... io ...: in N (...), pull ...; gpio44/gpio45 (DIO4485 I2C) function N/N, in N/N; ...
PianoDp: summary: dp not clocked; qmp ...; panel ctlN lm ...; dp ctl1 lm pair 1 merge_3d1 free intf0 free
PianoDp: survey done: N MMIO loads, 0 stores; N pages mapped, 0 map failures
```

**D2, the port events** (`piano-dp=1` with `piano-power=2`; `DpPort.h`). PianoPower's new fan-out (`PortEvents.c`, one hook after its
codec took a notification and queued the acknowledgement) hands each notification's bytes to PianoDp on PianoPower's thread; PianoDp
copies it into a 16-entry ring and wakes its own thread, which sleeps otherwise (no polling; one status line 3 minutes in when nothing
came). Decoded as Linux does (exactly 32 bytes, port < 3, SVID from the opcode word) and run through a per-port state machine; each
change is one line, plus the raw bytes of the first `piano-dp-raw` (16) notifications. A plug's would-be writes are logged as a plan
(the DIO4485 words, the QMP mode, the lanes and the standard modes they carry at HBR2), nothing is written. The first HPD high
re-reads the survey's gates (still read only) to show that nothing lit the path. Expected per event:

```
PianoPower: mca: USB-C port notification (port 0): acknowledged
PianoDp: event #N: 32 bytes: 0c800000 02000000 1600 01ff 00010300 0000 01ff ...                       (the bytes as received)
PianoDp: port 0: SVID 0xff01 DisplayPort, mux 3 (USB3 + DP), orientation reverse, pin D, HPD high, IRQ_HPD 0 (vid ..., payload svid 0xff01, ext 44)
PianoDp: port 0: attach (USB3 + DP, reverse)
PianoDp: port 0: DisplayPort alt mode entered: pin D (2 lanes + USB 3)
PianoDp: port 0: plan (nothing written at level 1): DIO4485 enable 0xf8 select 0x78, QMP USB3 + DP (2 lanes), DP 2 lanes; at HBR2 8 bpc: 2560x1440@60, 3840x2160@30, 1920x1080@60
PianoDp: port 0: HPD high: a sink is there (plug 1); level 2 (not built) would read DPCD and EDID, level 3 train
PianoDp: after the first HPD high, read again: dispcc dp aux off link off pixel0 off; dp controller not clocked; qmp ...; intf0 off
PianoDp: port 0: IRQ_HPD: the sink asks for attention (...)  |  HPD low: unplug 1 (...)  |  DisplayPort alt mode left (...)  |  detach
PianoDp: port 0: orientation normal -> reverse  |  pin assignment C -> D (...)  |  mux ... -> ...  |  no change (a repeat)
PianoDp: port 0: pin A is not driven (...)  |  pin C (4 lanes) does not match mux USB3 + DP      (flags worth a note in the run's record)
```

The registry gets `piano-dp-port0` (attached/DisplayPort/detached, mux, orientation, pin, HPD, counts) and `piano-dp-survey`.

**D6, the fake second display** (NativeGopDisplay with `piano-dp=1` and `piano-dp-fake=S` or `piano-dp-fake-boot=1`; `DpFake.h`). The
nub reports `DisplayPortCount = 2`; the personality `NativeGopDisplayExternal` (own match category, `NativeGopDisplayRole`
"piano-dp-fake") makes a second instance of the same class on the same nub; its probe refuses silently without the arguments. It maps
no framebuffer: a RAM surface (1920x1080x4 by default, 8.3 MB) takes its copies, from which its statistics and thumbnails come. Its
own timing (the same CVT-RB-style blanking), size (527x296 mm), `IOMFBUUID` (`4E474F50-4449-5350-0001-0000000000D6`) and product
(`PianoDp test display`, product 0xd6); none of the panel's callouts (backlight, PianoDpu), no refresh copies, the boot console left
alone. `hotPlug_notify(0)` at its start (1 with `-boot`), then a work-loop timer walks the schedule (plug at S, then with `-unplug=U`
alternately every U s, `-cycles` plugs, ending plugged); its VBL timer stops while it is unplugged. If its start fails, the nub's count
goes back to 1. No register, no DMA, no hardware. It publishes no `piano-display-power` (that property and its messages are the
panel's). Caveat: PianoBacklight, PianoKeyboard, PianoPolicy, PianoSensors and PianoTouch find the panel's display by the class
name `NativeGopDisplay`, which the second instance shares, so with D6 armed such a lookup may return it; the D6 images run none of
them (and D7's real external display gets a class of its own, §4.5). Its lines say `NativeGopDisplay-ext:` (the panel's are
unchanged), so `boot-timeline.py`'s login-frame match stays the panel's:

```
NativeGopDisplay: AppleParavirtGPU nub on gop-display, 2 display ports (piano-dp-fake: the second is D6's RAM-backed test display)
NativeGopDisplay-ext: probe on AppleParavirtGPU (ADT gop-display): taking it
NativeGopDisplay-ext: D6 (piano-dp-fake): a second display 1920x1080@60, 527x296 mm, primary 0, disconnected until its plug timer; RAM-backed, no hardware touched
NativeGopDisplay-ext: D6: drivers that look NativeGopDisplay up by class may find this instance: test it without them
NativeGopDisplay-ext: RAM surface 1920x1080 row 7680 (8294400 bytes): frames are copied there and never scanned out
NativeGopDisplay-ext: display attributes published (one 1920x1080@60 timing, 8-bit SDR sRGB)
NativeGopDisplay-ext: hardware started (VBL timer 60 Hz while connected, power states registered, hot plug 0; plugged in 180 s)
NativeGopDisplay-ext: started, display 1920x1080 at 60 Hz, 527x296 mm, no refresh copies, thumbnail every 30 s (at most 8, 0: no limit)
NativeGopDisplay-ext: hot plug 1, 180 s after the start (piano-dp-fake: connection 1 of 1); the schedule is done
NativeGopDisplay-ext: display on                                     <- WindowServer powered the second display
NativeGopDisplay-ext: first swap submitted / first frame (swap N): WindowServer draws on the second display
NativeGopDisplay-ext: thumb frame N: 1920x1080 'BGRA', P% non-black, ...  + 27 thumbnail rows      <- the screenshot check
NativeGopDisplay-ext: N swaps submitted, N shown, ...                                                (every ~10 s while swaps arrive)
```

What answers §10.1: **extended** = after the plug, `display on` and swaps on the `-ext` instance with a non-black thumbnail (the
desktop picture or a window; the panel's thumbnails of the same run for comparison); **ignored** = `hot plug 1` and no `display on`/swap on `-ext`
while the panel's swaps go on; **broken** = WindowServer restarts (a second `display on` of the panel, `first swap submitted` again) or
a panic. `PianoDp: D6 fake display (...)` repeats the configuration in PianoDp's log.

#### 8.2 The batched tablet test list

Unattended boots first, then one attended session. RAM boots only, each from `fastboot boot` with `piano-reset-after` as the backstop
(Ubuntu and ABL return on the next boot), the USB console capturing (`tooling/native/usb-console.py --capture SECS`) and the pstore
mailbox read by the dump image (`tooling/native/native-loop.sh IMAGE out/ram-dp-dump/boot-piano-macos-ram-A-bundled.img`). Build
(main checkout, after the merge): `PIANO_GPU=2 PIANO_VMM_PRESENT=0 tooling/k27/build-native-image.sh` (the KC with PianoDp and
PianoA830, the Turnip stage, the vmm-present 0 ADT), then `tooling/k27/build-dp-test-images.sh` → `out/ram-dp-<name>/` and
`out/ram-dp-dump/`. Every image carries the GPU profile (`piano-gpu=2 piano-gpu-delay=20 panic_on_crash_disabled=1`), `piano-usb=2`
and `PIANO_FAST_BOOT=1`. The D6 images use `piano-dp-survey=0`, so they touch no DP hardware at all.

| # | Image | Boot args (beyond the profile) | Owner | What the log must show | If it fails |
|---|---|---|---|---|---|
| 1 | `d1` (300 s) | `piano-power=1 piano-dp=1` | unattended | §8.1's D1 lines through `survey done: ... 0 stores`, then `stage 2` and the 3-minute status line; the login screen as without it | a stall after `gate:` or `qmp`: the last line names the block; boot 2–5 do not depend on it (they skip the survey) |
| 2 | `d6a` (480 s) | `piano-power=1 piano-dp=1 piano-dp-survey=0 piano-dp-fake=180` + thumbnails | unattended | the nub's `2 display ports`; the `-ext` start lines; `hot plug 1, 180 s after the start`; then the verdict of §8.1 (extended / ignored / broken) and the `-ext` thumbnails | ignored → boot 3; broken → boot 3 too, then stop (the hot-plug path itself is the problem) |
| 3 | `d6b` (420 s) | `... piano-dp-fake-boot=1` + thumbnails | unattended | two displays from WindowServer's start: `-ext` `display on` and swaps; extended or mirrored on the thumbnails | ignored here too → boot 4 (`primary`); works here but not in 2 → hot-plug needs more than `hotPlug_notify` (the fallback of §4.5: two displays fixed from boot) |
| 4 | `d6c` (480 s) | `... piano-dp-fake=180 piano-dp-fake-primary=1` + thumbnails | unattended | as boot 2, with `primary 1` in the `-ext` D6 line | still ignored: the paravirt-type IOMFB may not extend at all → the hardware mirror (D5b) is the plan, §10.1 answered "no" |
| 5 | `d6d` (660 s) | `... piano-dp-fake=180 piano-dp-fake-unplug=30 piano-dp-fake-cycles=5` + thumbnails | unattended, only after 2 or 3 passed | five `hot plug 1` and four `hot plug 0`, the `-ext` swaps stopping and resuming, the panel's swaps throughout, no WindowServer restart | the cycle that broke and what the panel did (D7's robustness question, early) |
| 6 | `d2` (1200 s) | `piano-power=2 piano-power-write=0 piano-dp=1` | **attended**: the owner, a USB-C monitor (pin C/E), a USB-C dock with power (pin D) or a USB-C-to-DP adapter | booted on the Mac's cable (`mca: USB-C port notifications enabled`, perhaps a first USB-only event), then within the 20 minutes: Mac cable out; monitor in, out; monitor in turned over; dock in (charging through it), out; adapter in, out; Mac cable back before the reset so the loop reads the dump. Per plug: attach, `DisplayPort alt mode entered: pin X`, `HPD high`, the orientation; per unplug: `HPD low`, detach. Compare with Ubuntu's `pmic_glink_altmode` view of the same plugs (orientation, pin, HPD) | `port notifications NO ANSWER` → the owner is not served (charging.md §5e); no `PianoDp: event` while PianoPower logs notifications → the fan-out; `not decoded: not 32 bytes` → record the bytes (the firmware's layout differs from Linux's) |

D1 and the D6 boots are independent: D6 needs neither D1 nor any DP code, and runs first if the session is short. With a monitor on
the port there is no USB console: boot 6 is read from the dump image (the pstore mailbox), and the tablet runs from its battery except
on the dock (`piano-power-write=0`: the DSP keeps its own input limit, as image G2 showed about 400 mA drawn, so a dock barely charges).

### 9. Fallback

Without `piano-dp` nothing is touched; the port stays USB (PianoDwc3 / PianoUsbHost). Any failure parks the external path (CTL1 off,
PHY down, DIO4485 back to USB) and leaves the panel untouched; the panel path never depends on DP. As built: PianoDp declines in
probe() without `piano-dp` (no thread, no mapping, no client registration); PianoPower's fan-out costs one atomic load per port
notification without a client; NativeGopDisplay's second personality refuses silently without D6's arguments, the nub reports one
display port and the panel's lines are what they were; a D6 display that cannot start puts the nub back to one port.

### 10. Open questions

1. Does WindowServer accept a hot-plugged second paravirt-type IOMFB as an extended display? → **yes on hardware** (dp-fake1,
   2026-11-21: five hot-plugs, every plug extended the desktop, same WindowServer). Open: the same through the physical DP head.
2. The panel's DPU allocation (which CTL/LM/PP/MERGE_3D/DSC are free) → B1a.
3. MDP clock and MMCX corner with both paths lit; who votes them natively (DISPCC RCG + RPMh) → D8.
4. The QMP PHY's state after the boot stages (USB3 mode? powered?) → B7 H1 survey.
5. Does the DSP send PAN notifications without UCSI being set up (Ubuntu runs both)? → D2 (§8.2 boot 6; PianoPower only reads the
   UCSI buffer once).
6. DP audio: not in Ubuntu's notes; not planned.
7. Is the DSP's notification exactly Linux's 32-byte `usbc_notify`, and does the header's SVID match the copy at @18? → D2 (the raw
   bytes of the first 16 notifications are logged; a different length is logged as "not decoded").
8. In pins C/E fsa4480 turns the DIO4485's USB switch off, yet USB 2 continued under Ubuntu in DP-only mode (K:68d28640e1d1): do
   piano's D+/D- pass through the DIO4485 at all? → the USB-only words come first at level 2, and D8's "USB keyboard still works".
9. What does WindowServer take `primary` to mean on a second paravirt-type display (an index, or a flag)? → D6 boots 2 and 4.

### 11. Licence note

The msm DP/DPU drivers, the QMP combo PHY, DISPCC, pmic_glink_altmode, fsa4480 and dwc3-qcom (GPL-2.0) supply the register
and sequencing facts used in the design. Under the owner's **2026-11-12** decision, `data/dp/` holds the extracted QMP
DP tuning data in the project's own format with the pinned kernel commit and source file hashes. It contains the common serdes table,
four rate tables, shared TX writes, ten AUX init values and four swing and pre-emphasis matrices. HBR3 is present in the
SM8750 data and piano's DT caps the link at HBR2. The host test checks the manifest and compiles a consumer of the generated header.
The extraction carries no Linux functions, comments or C structures. [Owner decision](../BACKLOG-hardware.md#4-owner-decisions) · [Data and provenance](../../data/dp/README.md)

D1 reads and logs the existing AUX_CFG0..9 as part of its read-only survey. D6 uses the IOMFB ABI NativeGopDisplay already
generates from the framework behaviour observed in the VM. The provenance of these slices is recorded in
[`package/PianoDp/UPSTREAM`](../../package/PianoDp/UPSTREAM).
