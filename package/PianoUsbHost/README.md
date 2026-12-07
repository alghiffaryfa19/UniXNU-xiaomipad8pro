# PianoUsbHost

USB host mode and the Type-C port of piano for native macOS 27: the DWC3 at `usb@a600000` as an xHCI (its first 32 KiB), the
QMP USB3/DP combo PHY's Type-C mux, the DIO4485 SBU switch, the PMIH010x Type-C block, and the DSP's UCSI client and port
notifications (levels 3 and 4, over PianoPower's USB-C relay). Separate from PianoDwc3 (the device-mode debug console keeps the
controller unless a host level is asked for, or both sides' hand-off switches are on).

- `piano-usbhost=1`: the Type-C state (PMIC Type-C block and the eUSB2 repeater, over the SPMI observer channel), the orientation
  line gpio61 and the DIO4485's bus pins, the USB power domains and clocks, the DWC3 role (GCTL.PRTCAPDIR) and glue words, the
  xHCI capability words (only when the core is powered and clocked), the xHCI operational/port/extended-capability words (only in
  host or OTG mode), the QMP PHY's DP_COM/PCS words (only when the PHY is powered and clocked), the orientation witnesses and the
  role the policy would choose. Every MMIO access is a load; the only store is the SPMI observer's read command.
- `piano-usbhost=2`: the same, then a watch of the port (a line for each plug, unplug or orientation change).
- `piano-usbhost=3` / `=4` (H3/H4; needs `piano-power=2`): the survey, then the port manager: the DSP's port notifications through
  PianoPower's port events (3), and our UCSI client too on PianoPower's USB-C relay (4, `package/include/PianoUsbcContract.h`: PPM_RESET, the notification
  enable, GET_CAPABILITY, GET_CONNECTOR_CAPABILITY, GET_CONNECTOR_STATUS at every change). The role (device with nothing attached,
  host for a UFP), whether we source VBUS, and the orientation with its witnesses (UCSI 2.x, the port notification, gpio61) are
  published as `piano-usbhost-*` properties. At level 4, `piano-usbhost-handoff=5|6` (default 0) borrows the controller and DMA
  route from PianoDwc3 (`piano-usb-handoff=1`) using a valid UCSI role and VBUS witness. The probe (5) uses `-back` as its loan
  budget, falling back to `-watch` or 300 seconds. Apple's xHCI (6) requires nonzero `-back` and the shared S1 domain. When
  PianoPower owns UCSI, its read-only snapshot is rechecked after the gadget releases the controller.
- `piano-usbhost=5` (H5, writes): the survey, then host mode with our own minimal xHCI probe: stream 0x40 through an SMMU bypass
  bank, the DWC3 switched to host (glue stores only with the clocks re-read on), halt + HCRST, rings in a non-cacheable DMA region,
  a No-Op command, the root ports' connection (and with `-reset=1` a USB 2 port reset), a port watch; `-back=S` returns to device
  mode. Polled. Refused while PianoDwc3 owns the controller (`piano-usb>=2`), except a timed hand-off.
- `piano-usbhost=6` (H6 preparation, path A1, writes): the same switch and probe, stream 0x40 identity-mapped write-back, then
  Apple's `AppleUSBXHCI` on `PianoUsbHostNub` through the codeless personality of `tooling/k27/kext/PianoUsbHostStack.json`. Needs
  a collection built with `PIANO_USBHOST_STACK=1`; refused with `piano-usb>=2`.

Design, hardware facts, the macOS-side verdict, the bring-up ladder, the test images and their expected lines:
`docs/drivers/usb-host.md`.

| File | What |
|---|---|
| `PianoUsbHost.cpp` | the IOService on IOPlatformExpertDevice; the survey thread, its log lines, the watch, the `piano-usbhost-survey` property; levels 3 and 4 (the relay client, the port manager's loop, the properties, the live host session and PianoDwc3's hand-off); levels 5 and 6 (KernelHal, DMA region, SMMU route, `PianoUsbHostNub` and its interrupt, the Apple-stack watch, `piano-usbhost-host`) |
| `Ucsi.h` | portable: UCSI's framing on GLINK, the mailbox, CCI, the commands, GET_CAPABILITY / CONNECTOR_CAPABILITY / CONNECTOR_STATUS / ERROR_STATUS, the supported-notifications rule, the port notification |
| `UcsiClient.h` | portable: the UCSI client (init, commands with their acknowledgements, connector changes, the poll fallback, failures and retries, SET_UOR as a test switch) |
| `PortRole.h` | portable: the port's witnesses together (role, power direction, orientation) and the role switch (debounce, device at once, no retry after a failure) |
| `UsbHostSurvey.h` | portable: what level 1 loads and under which gate (no store in the file), the decoders (DWC3, xHCI, QMP, PMIC Type-C), the orientation witnesses, the role policy |
| `XhciHost.h` | portable: the host switch and back, the xHCI probe (reset, rings, run, No-Op, ports, stop), every store through a Hal |
| `SmmuIdentity.h` | portable: stream 0x40 through an identity-mapped write-back stage 1 context bank (after QcomDwc3) |
| `UsbHostHw.h` | the facts, each block with its source |
| `tests/usbhost_host.cpp` | host tests of the survey against register models (what is and is never loaded, the gates, the decoders, the walk's bounds, the policy) |
| `tests/xhcihost_host.cpp` | host tests of level 5 against a model of the core, the glue, the GCC gates and an xHCI executing its rings (gates, order, hi-lo, No-Op, wraps, ports) |
| `tests/smmu_identity_host.cpp` | host tests of the identity map against a model of piano's apps SMMU |
| `tests/ucsi_host.cpp` | host tests of the UCSI client, the witnesses and the switch against a simulated PPM (1.10 and 2.0; plugs, the Mac, a dock's swap, unplugs, no notifications, BUSY, stuck and refused writes, a generation's end, SET_UOR accepted/unsupported/rejected, a change storm, a bogus connector) |

Build: `tooling/k27/build-native-piano-usbhost.sh` (the sanitized host tests, a store check of the survey headers, the objects, the import
check). PianoUsbHost is in `configs/k27-native-kexts.txt` after PianoPower (it links the relay's `piano_usbc_*` and the port events'
`piano_port_*` functions by name;
its descriptor names `com.unixnu.driver.PianoPower`) and inert without `piano-usbhost`. It includes
`package/PianoDwc3/{PianoUsbHw.h,SmmuStream.h,UsbHandoff.h}`, `package/PianoPower/{SpmiObserver.h,ChargerPmic.h}`,
`package/include/PianoUsbcContract.h` and `package/common/PianoIrq.h` (not copied). Apple's host stack for level 6: `PIANO_USBHOST_STACK=1 tooling/k27/build-native-image.sh`
(`package/PianoUsbHostStandIn`, `tooling/k27/kext/PianoUsbHostStack.json`, `tooling/k27/check-usbhost-stack.py`). Sources and
licences: `UPSTREAM`, `LICENSE` (BSD-2-Clause-Patent).

A2b uses `piano-usbhost=4 piano-usbhost-handoff=6 piano-usb-handoff=1
piano-usbhost-smmu=2 piano-usb-smmu=2 piano-usbhost-back=60` with the A2 stack
linked. PianoDwc3 is the only SID 0x40 initializer, before gadget DMA; it keeps
the 36-bit WB identity table pinned across both roles. The borrower checks the
route, ASID, bank and valid faults before lending. Required SCTLR bits are 0x27;
ASIDPNE and observed TCR2 TBI readback are reported without false rejection.

The loan budget starts before the host switch. Unplug, role loss, relay loss or
deadline ends it; the same connection cannot re-enter after expiry. Device halt,
Apple stop, xHCI reset, device role and gadget reclaim must each be confirmed.
An unconfirmed stop pins DMA/controller ownership for the image's boot guard.
The gadget then enumerates CDC and its network function afresh and replays its
console. Their recovery is a tablet acceptance condition, not implied by host
model tests.

With the additional diagnostic-only `piano-usbhost-test-loan=1`, root writes
`kern.piano_usbhost_loan=1` once after confirming console and ssh. This bypasses
the partner/VBUS entry policy to test an empty root port; it does not assert VBUS
negotiation or source power. The deadline still applies even with no partner,
no port event, or no further control-channel traffic. Normal role entry is
suppressed in this diagnostic mode. Host uses the polled path, retaining the
gadget's SPI handler. Tests: `tests/smmu_identity_host.cpp` covers hardware-shaped
readback, ownership changes, rollback and bounded loan decisions.

With `piano-power-policy=1`, PianoPower alone drives the UCSI mailbox.
PianoUsbHost reads its locked connector snapshot through the USB-C relay;
it never attaches a command client or sends reset/ACK/SET_UOR in this profile.
The snapshot preserves the accepted status layout (including UCSI 2.x
orientation) and expires independently of publisher progress. Pending
notifications, link loss and observer failure revoke the role witness.
The diagnostic loan waits for a fresh snapshot, but does not claim a VBUS
source or request a role swap. The A2 class is checked before releasing CDC.

The Apple DMA readback gate checks DCBAAP, ERSTBA and ERDP against the identity
window. CRCR is status evidence only: xHCI 5.4.5, Table 5-24 specifies that its
command-ring pointer always reads zero. Checking that value as a DMA address
rejected usb-a2c after the DWC3 host switch and H5 No-Op had already succeeded.
`AppleDmaReadback.h` keeps the readable-pointer checks and reports which one
failed; loan-start failures log their step before cleanup. This gate does not
prove Apple's command DMA or peripheral enumeration. The existing deadline,
Apple stop, callback drain and gadget reclaim requirements still apply.

### Active-device loan opt-ins

Each boot argument defaults to `0`.

- `piano-usbhost-teardown-v2=1` gives Apple's subtree up to 2 seconds to terminate
  while nub callbacks can still deliver xHCI completions. The host then latches and
  drains the callback gate. Confirmed detach and drain permit xHCI reset and device
  return. A failed wait or drain holds the controller and DMA for the boot guard.
- `piano-usbhost-strict-gate=1` requires a USB-data-capable partner, a 32-byte
  PAN with a USB-capable mux received in the current generation within 30 seconds,
  and an independent orientation witness that agrees with PAN. The gate is
  checked before release, after release, and during the loan, including for
  diagnostic requests. During the loan, PORTSC.OCA/OCC and valid faults in the
  pinned SMMU bank end the session. PianoDwc3 acknowledges latched SMMU faults
  after confirmed xHCI stop and device-mode return, then verifies the bank before
  restarting the gadget.
- `piano-usbhost-repeater=1` uses the repeater's SPMI owner channel to force the
  19.2 MHz clock after gadget release. The host verifies the force bits and
  restores their pre-loan values before gadget reclaim. An unconfirmed restore
  holds the loan for the boot guard.
