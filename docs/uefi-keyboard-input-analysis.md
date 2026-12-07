# UEFI keyboard input: USB HID and the Piano Pogo cover

The 2026-11-28 audit started on `codex/uefi-pogo-kb-analysis` (base
`23f263ca`). The follow-up on `codex/uefi-pogo-kb-driver` exercises USB HID
through mocked `ConIn` and the WN8030 through synthetic I2C replies in the same
picker. USB host role and console routing still need board qualification.
The SM8750 follow-up adds board transport and staged MCU bring-up. The
shipping menu still needs a platform owner to supply native clock and rail
operations and the pinned MCU image. All new verification was host-only.

## Evidence boundary

The original audit used the revisions in [unixnu.lock](../unixnu.lock): UniXNU
`d830d23b`, Mu Basecore/edk2 `cfb93724`, Mu-Silicium `e51cd877`, piano-uefi
`31545f93`, and Project-SunUEFI `4ef87402`. Applied board/core changes match the
tracked [firmware patches](../firmware/patches/) used by
[setup-mu.sh](../tooling/firmware/setup-mu.sh). The three SunUEFI Pogo source
hashes also match [PianoKeyboard/UPSTREAM](../package/PianoKeyboard/UPSTREAM).

The original audit inspected `codex/switch-apple-ui` snapshot
`44304bda7d6184ce8ed4fbbfecacdd84928a2422`. The driver branch contains the
picker and its UniXNULib menu integration. The menu patch calls the `ConIn`
entry point. The board can opt in through the SM8750 picker entry point once
it can supply the platform ownership contract. [UniXNULib menu integration](../firmware/patches/unixnu/0004-UniXNULib-graphical-picker.patch)

[fv-modules.txt](../logs/fd/fv-modules.txt) proves module inclusion, not dispatch,
binding or peripheral enumeration. Its surrounding [reproducibility record](../logs/fd/reproducibility.txt)
is dated November 10. The [November 27 switcher audit](uefi-switch-y12t-rebase.md#host-results)
distinguishes the existing and replacement FDs, but supplies no keyboard/host-role
acceptance result. The current tablet FD and electrical state remain unobserved.

`ours-OK` below means the specified source/build fact is established;
`ours-missing` means required integration is absent; `unknown` means runtime
evidence is needed. Source presence never means hardware PASS.

## Shared consumer: where both paths must meet

Pinned UniXNU's [`Main.c`](https://github.com/UniXNU/UniXNU/blob/d830d23b0d19c9322d906c21afeca1d6c54aeffe/package/UniXNUPkg/Library/UniXNULib/Main.c#L78-L112)
calls `UniXNUConnectAll()`, then injects configured EFI drivers before opening
the UI. [`Inject.c`](https://github.com/UniXNU/UniXNU/blob/d830d23b0d19c9322d906c21afeca1d6c54aeffe/package/UniXNUPkg/Library/UniXNULib/Inject.c#L27-L48)
recursively connects existing handles; this does not select USB host mode.

Pinned UniXNU's full menu waits on a 100 ms timer and `gST->ConIn->WaitForKey`, then reads
`EFI_INPUT_KEY` with `ReadKeyStroke()`. It selects with Up/Down, `k/j`, Home/End;
Enter/LF/Space **or Right** launches the selection. Left does not move it.
Esc only has the generic first-key effect of stopping countdown/rotation; it
does not implement picker Back. Confirmation choices separately accept only
Up/Down and Enter/LF. This remains the behavior of the full-menu fallback.
[Pinned UniXNU Menu.c](https://github.com/UniXNU/UniXNU/blob/d830d23b0d19c9322d906c21afeca1d6c54aeffe/package/UniXNUPkg/Library/UniXNULib/Menu.c)

`CountInputDevices()` counts SimpleTextIn handles with a DevicePath, excluding
the virtual splitter. It does not verify that those handles feed `ConIn`, and
its result is sampled once per menu invocation. A zero timeout boots before
reading input; a late Pogo initialization must not be mistaken for no keyboard.
Keep an intentional zero-timeout policy, but use an interruptible qualification
configuration when testing input.

The graphical picker maps both sources with `picker_event_from_uefi_key()`.
`EFI_SIMPLE_TEXT_INPUT_PROTOCOL` is sufficient for these keys. The HID
usages and EFI tuples follow the reference translation.
[SunUEFI TranslateKey](https://github.com/slwyts/Project-SunUEFI/blob/4ef87402e9d58465af871e4c4f4a5de87599d81c/uefi/core/PianoPogoReport.c#L52-L89)

| Key | HID keyboard usage | `EFI_INPUT_KEY {ScanCode, UnicodeChar}` | Picker event |
| --- | --- | --- | --- |
| Left | `0x50` | `{SCAN_LEFT=0x04, 0}` | `PICKER_PREVIOUS` |
| Right | `0x4f` | `{SCAN_RIGHT=0x03, 0}` | `PICKER_NEXT` |
| Up | `0x52` | `{SCAN_UP=0x01, 0}` | `PICKER_PREVIOUS` |
| Down | `0x51` | `{SCAN_DOWN=0x02, 0}` | `PICKER_NEXT` |
| Enter | `0x28` | `{SCAN_NULL, CHAR_CARRIAGE_RETURN=0x0d}` | `PICKER_CONFIRM` |
| Space | `0x2c` | `{SCAN_NULL, 0x20}` | `PICKER_CONFIRM` |
| Esc | `0x29` | `{SCAN_ESC=0x17, 0}` | `PICKER_BACK` |
| Backspace | `0x2a` | `{SCAN_NULL, 0x08}` | `PICKER_BACK` |

Mapped input cancels the picker timer. Esc or Backspace leaves Options or
requests the full menu with countdown disabled when pressed on the main screen.
Left/Up and Right/Down wrap through both lists. Unmapped input leaves the timer
running. The picker consumes each event once and preserves the tablet's
Left/Right/CR mapping for volume-up/volume-down/power.
[Keypad device mapping](https://github.com/xiaomi-pad-8-pro-development/android_device_xiaomi_piano-uefi/blob/31545f9392d5f5c2acae14cec2fa3a0aa1de51d4/uefi/pianoPkg/Library/KeypadDeviceLib/KeypadDeviceLib.c#L256-L267)

## Path A: USB HID keyboard

Required path:

```text
UsbInitDxe / UsbConfigDxe + actual host role, PHY and VBUS
 -> XhciPciEmulation -> XhciDxe (USB2_HC) -> UsbBusDxe (USB_IO)
 -> UsbKbDxe (SimpleTextIn) -> ConPlatformDxe -> ConSplitter / gST->ConIn
 -> UniXNULib Menu.c -> picker_event_from_uefi_key() -> picker_handle()
```

| Gate | Verdict | Evidence and limit |
| --- | --- | --- |
| Required modules packaged | **ours-OK** | FD inventory includes UsbInit/Config, XhciPciEmulation/Xhci, UsbBus/Kb, ConPlatform/ConSplitter and HiiDatabase. The pinned board's `Include/DXE.inc` includes them. |
| Controller-start hook | **ours-OK** | Board `DeviceBootManagerOnDemandConInConnect()` signals `gUsbControllerInitGuid`. Signalling this event alone does not prove the selected role. |
| Explicit menu host-role policy | **ours-missing** | No board/menu host-session transition was found. `DeviceBootManagerAfterConsole()` calls `PianoFastbootStart()` before `StartEspLoader()`. The former signals controller init and calls USB **device** `StartEx()`. Actual success/role at menu entry is **unknown**. |
| Type-C host/data role, orientation, PHY, source/VBUS and adapter/hub | **unknown** | No host keyboard attachment trace at this menu. A powered hub does not by itself prove data-role ownership. UsbfnDwc3Dxe/UsbDeviceDxe provide the peripheral/fastboot leg, not host HID input. |
| xHCI binding, usable DMA/SMMU and host-controller protocol | **unknown** | Inclusion of XhciPciEmulation/XhciDxe is not a running host controller. Need bound controller/USB2_HC and successful port enumeration. |
| USB bus enumeration and HID binding | **unknown** | Need USB_IO for the keyboard interface and successful UsbKbDxe Start. The pinned driver supports HID **boot subclass / keyboard protocol**, not arbitrary report-only/NKRO interfaces. |
| HID-to-EFI translation | **ours-OK** | Pinned Mu [`UsbKbDxe/EfiKey.c`](https://github.com/microsoft/mu_basecore/blob/cfb93724a06ff86ff5ba971413368a7809ee42a5/MdeModulePkg/Bus/Usb/UsbKbDxe/EfiKey.c#L320-L340) installs SimpleTextIn and Input Ex; [`KeyBoard.c`](https://github.com/microsoft/mu_basecore/blob/cfb93724a06ff86ff5ba971413368a7809ee42a5/MdeModulePkg/Bus/Usb/UsbKbDxe/KeyBoard.c) selects boot protocol and translates arrows/Enter/Esc. Conditional on the previous gates. |
| Default USB console registration | **ours-missing** | Selected Silicium `BootManagerLib/BootManager.c` adds only `KeypadDevicePath` to `ConIn`. No USB keyboard short-form registration was found in this board/core path. Runtime `ConIn` contents are **unknown**. |
| Splitter and menu read | **ours-OK** | The graphical picker reads `gST->ConIn` and maps keys with the shared translator. Host tests use the merged console interface. Actual delivery from a USB handle is **unknown**. |

Board-role evidence: pinned [`DeviceBootManager.c`](https://github.com/xiaomi-pad-8-pro-development/android_device_xiaomi_piano-uefi/blob/31545f9392d5f5c2acae14cec2fa3a0aa1de51d4/uefi/pianoPkg/Library/DeviceBootManagerLib/DeviceBootManager.c#L126-L182)
and [`PianoFastbootStart()`](https://github.com/xiaomi-pad-8-pro-development/android_device_xiaomi_piano-uefi/blob/31545f9392d5f5c2acae14cec2fa3a0aa1de51d4/uefi/pianoPkg/Library/DeviceBootManagerLib/PianoFastboot.c#L711-L756).
Read-only inspection of the local UsbConfig binary finds both host and device
initialization paths, so it would be incorrect to call the entire FD device-only.
It would equally be incorrect to claim host initialization from the inventory.

Console evidence: [`Silicium BootManager.c`](https://github.com/Project-Silicium/Mu-Silicium/blob/e51cd877e31c8fbb322032dc4cb6715e83d25ad3/Silicon/Silicium/SiliciumPkg/Library/BootManagerLib/BootManager.c#L39-L57),
Mu Basecore [`ConPlatform.c`](https://github.com/microsoft/mu_basecore/blob/cfb93724a06ff86ff5ba971413368a7809ee42a5/MdeModulePkg/Universal/Console/ConPlatformDxe/ConPlatform.c#L217-L307)
and [`ConSplitter.c`](https://github.com/microsoft/mu_basecore/blob/cfb93724a06ff86ff5ba971413368a7809ee42a5/MdeModulePkg/Universal/Console/ConSplitterDxe/ConSplitter.c).
ConPlatform installs `gEfiConsoleInDeviceGuid` when a physical path matches
`ConIn`; ConSplitter binds that marker. Add a USB HID boot-keyboard short-form
path to the board console policy and reconnect matching handles when implementing
this route. `LocateProtocol(SimpleTextIn)` can return the wrong device, and
counting physical handles cannot substitute for routing. Read the merged console
only, avoiding duplicate reads from its physical children.

## Path B: WN8030 magnetic Pogo cover

Required path:

```text
supplies -> exclusive TLMM/I2C ownership -> reset + ROM RAM firmware load
 -> GPIO97 frame readiness -> 68-byte packed WN8030 reports -> HID usage edges
 -> EFI_INPUT_KEY -> shared picker dispatcher
```

| Gate | Verdict | Evidence and limit |
| --- | --- | --- |
| Board description and MMIO windows | **ours-OK** | [Keyboard hardware facts](drivers/keyboard.md#2-hardware-facts), PianoKeyboard and SunUEFI agree on the board. Pinned `MemoryMapLib.c` maps QUP and TLMM as `NS_DEVICE`; mappings alone do not confer hardware ownership. |
| Clock references and rail votes | **ours-OK (host)** | Native UEFI owner ([`pogo_uefi_platform.c`](../firmware/bootmenu/pogo_uefi_platform.c)) dynamically locates `EFI_CLOCK_PROTOCOL` (`0x1000b`), `RpmhDxe` (`0x10001`), and `CmdDbDxe` (`0x10000`), initializes/holds the five QUP1/SE6 clocks, votes L11B 1.8 V then L14B 3.296 V preserving prior DRV-2 votes, and restores in reverse order. Hardware runtime verification on tablet is still **unknown**. |
| Pin and transport configuration | **ours-OK (host)** | TLMM and GENI PIO use ordered MMIO (`MmioRead32`/`MmioWrite32` + `MemoryFence()`). The backend checks for idle I2C firmware, FIFO capability and clean IRQ/FIFO state before programming SE6. The tablet state is **unknown**. |
| ROM bring-up and MCU image delivery | **ours-OK (host)** | Staged reset, wake, ROM ID/state, checksummed header, chunk upload, verification and boot pass against a synthetic MCU. Runtime ESP loader reads `\EFI\UniXNU\firmware\PianoKeyboard\MCU_Upgrade.bin` from `Config->Volume` (or GPT ESP fallback) with graceful `ConIn`-only fallback if absent. |
| Packed-frame codec | **ours-OK** | Host tests validate exact lengths and report boundaries, the inferred trailer sum, attachment and rollover. [UEFI decoder](../firmware/bootmenu/pogo_uefi_kb.c) · [macOS codec](../package/PianoKeyboard/Wn8030Piano.h) |
| EFI key queue / menu polling | **ours-OK (host)** | Fake GENI FIFO bytes reach `picker_handle()` through the platform owner, backend, decoder and picker glue. Wired into `UniXNULib/Menu.c` via [`0007-UniXNULib-wire-sm8750-pogo-platform.patch`](../firmware/patches/unixnu/0007-UniXNULib-wire-sm8750-pogo-platform.patch) with a 4 s prepare bound and graceful `ConIn` fallback. |
| Pre-handoff stop/reset and OS reacquisition | **ours-OK (host)** | The picker clears the action on mandatory failure and blocks auto-boot on `STOP_FAILED`. Host tests verify register and pin restoration, IRQ quiet, reverse-order rail/clock release, and `ExitBootServices` sealing via a module-lifetime notification. Physical release and reacquisition remain **unknown**. |

### Board and transport contract

L11B (`ldob11`, vddio) needs 1.8 V before L14B (`ldob14`, dvdd), nominally
3.3 V (3296 mV in both implementations). These are RPMh VRM resource votes:
look up cmd-db addresses and preserve existing consumers' votes. Do not assume
the rails are on or directly overwrite PMIC LDO registers. SunUEFI's
[`PianoPogoBoard.c`](https://github.com/slwyts/Project-SunUEFI/blob/4ef87402e9d58465af871e4c4f4a5de87599d81c/uefi/components/pogo-product/PianoPogoBoard.c)
uses the native Rpmh/CmdDb protocols, validates their ABI, votes voltage/enable/mode
through apps DRV-2, and restores prior votes in reverse order. The macOS driver
instead uses raw TCS requests under its shared DRV-2 lock; do not transplant that
ownership mechanism into live UEFI firmware.

| GPIO | Purpose | Minimal GPIO polling configuration |
| --- | --- | --- |
| 56 | SDA | Function 1 for SE6 PIO. After the rail vote, select the bus mux and release the GPIO output driver. |
| 57 | SCL | Same as SDA. |
| 80 | Hall / lid | Read-only, active low. Lid position and attachment are separate signals. |
| 97 | Frame IRQ/data-ready | Input, preserve pull; rising-edge raw TLMM latch, GIC delivery disabled; clear latch after sampling and drain coalesced reports. |
| 95 | Status/wake request | Input; inspect for status only, no wake-source programming needed for the menu. |
| 188 | Reset, active low | Set output value low before enabling output; hold through supply startup. |
| 3 | Sleep, active low | Initially output low with pull-down; release after reset/ROM startup. |

TLMM is `0x0f100000 + gpio*0x1000`; CTL/IO/INTR_CFG/INTR_STATUS are
`+0/+4/+8/+0xc`. Preserve unrelated CTL bits and claim application eGPIO control
where present (present bit 11, enable bit 12). The existing macOS
[`setupPins()` / line callbacks](../package/PianoKeyboard/PianoKeyboard.cpp)
and [BitI2c.h](../package/PianoKeyboard/BitI2c.h) provide the GPIO approach.
It avoids programming QUP clocks/firmware/DMA, but still requires exclusive
ownership of the bus pins. Never run GPIO bit-banging concurrently with SE6.

The backend uses SE6 at `0x00a98000` (a 16 KiB window)
in FIFO/PIO mode. It uses the 1 MHz timing table at 19.2 MHz or 32 MHz and
requires the platform to hold the five QUP1 wrapper/SE6 clocks. The SE needs
preloaded I2C firmware and a usable FIFO interface. GENI register offsets, IRQ
and FIFO fields, address packing, STOP-stretch and SCL timing follow the Linux
register definitions and the BSD SunUEFI implementation. The TLMM pin
fields come from the SM8750 pinctrl description and the board GPIO assignments
from the Piano DT and SunUEFI board. Linux is used as a hardware specification.
[SunUEFI GENI PIO](https://github.com/slwyts/Project-SunUEFI/blob/4ef87402e9d58465af871e4c4f4a5de87599d81c/uefi/core/PianoGeniI2cPio.c) ·
[GENI register fields](https://github.com/yzddmr6/linux-sm8750-piano/blob/b5100d5f2e0bb80e1191d521a48596674608eb3d/include/linux/soc/qcom/geni-se.h) ·
[GENI I2C timing and commands](https://github.com/yzddmr6/linux-sm8750-piano/blob/b5100d5f2e0bb80e1191d521a48596674608eb3d/drivers/i2c/busses/i2c-qcom-geni.c) ·
[SM8750 TLMM](https://github.com/yzddmr6/linux-sm8750-piano/blob/b5100d5f2e0bb80e1191d521a48596674608eb3d/drivers/pinctrl/qcom/pinctrl-sm8750.c) ·
[PianoKeyboard provenance](../package/PianoKeyboard/UPSTREAM)

### Boot and frame contract

[`PianoPogoMcu.c`](https://github.com/slwyts/Project-SunUEFI/blob/4ef87402e9d58465af871e4c4f4a5de87599d81c/uefi/components/pogo-product/PianoPogoMcu.c)
and [`PianoPogoService.c`](https://github.com/slwyts/Project-SunUEFI/blob/4ef87402e9d58465af871e4c4f4a5de87599d81c/uefi/components/pogo-product/PianoPogoService.c)
corroborate the existing package's sequence:

1. Assert reset/sleep, establish rails, then release reset; wait 500 ms,
   release sleep and wait 50 ms. Query ROM register `0x5c` at I2C address `0x4c`:
   commands `0x04/0x05` must return ID `0xc8` and idle state `0`.
2. Load checked MCU RAM firmware: 66-byte header transaction, 503-byte code
   chunks in 513-byte wire transactions, 3 ms after ROM writes. Check header
   acceptance (state `1`), verify with `0x08` (state `3`), and boot with
   `0x09`. Supply the pinned stock image locally. Image bytes and generated
   firmware arrays stay outside the repository.
3. Read 68 bytes from runtime register `0x4c` using repeated START. Validate
   `(frame[0] & 0x7f)==0x57`; byte 1 is sequence, byte 2 is type
   `0x39/0x4a/0x5b/0x6c` (zero means empty). Parse reports from byte 3 through
   byte 66; ID zero terminates. Known lengths are `05:9`, `06:5`, `02:8`,
   `19:27`, `22:16`, `23:32`, and `24/26:remaining`. Respect every length even
   when ignoring a non-keyboard report. Reject unknown IDs/overruns before dispatch.
4. Keyboard report `05` is `{id, modifiers, reserved, six usages}`. Emit new
   press edges using the mapping above, retain previous keys on usages `1..3`
   (rollover/errors), suppress duplicate held usages, and clear state on detach.
   Use deliberate arrow repeat; do not repeatedly confirm from held Enter.
5. Vendor kind `0xa2`, report byte 9 bit 0, indicates attachment. Send keyboard
   power `0x25=1` on attach and every 12 s. Runtime commands are 67-byte wire
   writes including register `0x4c`: `32 00 4e 31 80 38 cmd 01 value sum`,
   padded with zeros. Authentication remains unanswered as in the default driver.

Byte 67 carries the inferred sum of bytes 2..66. The UEFI decoder rejects a
mismatched sum or malformed report anywhere in a nonempty frame before applying
state changes. The macOS package counts mismatches for diagnostics. A 68-byte
read starting with `0x00` or `0xff`, or with valid magic and type zero,
follows the documented empty-read handling. The UEFI path records no keystrokes,
authentication payloads or raw frames.

## SM8750 backend and clean handoff

`pogo_sm8750_begin()` requires an explicit platform table and validates the
stock image magic, length and byte sum before any MMIO. The platform supplies
the pinned image identity, ordered MMIO, monotonic timing, an exclusive
clock/pin claim, and reversible native rail operations. The cold-start claim
requires both MCU rails off. `pogo_sm8750_step()` advances a single operation
at a time, with deadlines for the reset pulse, boot-ROM wake, ROM command gaps
and runtime settle. Pump it ahead of the picker at `TPL_APPLICATION` and retire
failed or abandoned preparation with `pogo_sm8750_stop()`.
[Board backend contract](../firmware/bootmenu/pogo_sm8750_backend.h)

The poll samples status GPIO95 and reads the GPIO97 raw latch and input with
GIC delivery disabled. GPIO95 changes prompt a read. Vendor report `0xa2`
sets attachment and starts the keyboard-power command and 12 s keepalive.
Detach clears held usages, modifiers and pending input. Each poll can drain
up to four 68-byte frames and uses a 100 ms fallback read for missed edges.
SM8750 budgets 4 ms of bus work per picker poll, including recovery. When
the remaining budget is too short, pending reads and keepalives resume on
the next poll. ROM transfers use their own pre-picker deadlines. Rollover,
malformed frames and I/O errors pause arrow repeat until a trustworthy report
arrives. Confirm and Back are press-edge events.

`uefi_picker_run_with_sm8750()` polls an already-ready backend alongside
`ConIn` at `TPL_APPLICATION`. The picker runs on `ConIn` while preparation
is absent, incomplete or unavailable and retires any owned session before
returning. A detached cover produces no input, while the running MCU can
still report a later attach. The picker clock starts after its first paint
and includes poll time. Default UniXNULib wiring remains `ConIn` only.
[Picker adapter](../firmware/bootmenu/uefi_picker_glue.c) ·
[UniXNULib source integration](../firmware/patches/unixnu/0006-UniXNULib-include-sm8750-pogo-backend.patch)

A reusable DXE can instead install SimpleTextIn, a vendor DevicePath and the
console-in marker, then connect ConSplitter. `ReadKeyStroke()` consumes a bounded
FIFO, returns `EFI_NOT_READY` when empty, and `WaitForKey` signals only for queued
keys. SunUEFI's [`PianoPogoDxe.c`](https://github.com/slwyts/Project-SunUEFI/blob/4ef87402e9d58465af871e4c4f4a5de87599d81c/uefi/components/pogo-product/PianoPogoDxe.c)
already illustrates protocol publication, application-level pumping and explicit
stop. Its broader pointer/Input Ex implementation is unnecessary for six keys.
Keep one producer route to avoid reading the same keys through both a private
backend and ConSplitter. Hardware/formats can follow the BSD references; retain
the existing provenance distinction for Linux behavior used as specification.

**Stop before invoking the OS loader, while boot services fully work.** The
combined picker stops polling and clears the input state on every exit.
After any synchronous transfer returns, the core masks and clears the owned
IRQ via the backend, attempts one bounded keyboard power-off while attached,
then asks the backend to assert sleep and reset low and wait 10 ms. The backend
verifies that the sequencer and FIFOs are idle, clears its GENI IRQ state
and restores each writable SE configuration register with readback. It asks
the platform to restore the prior rail votes (L14B before L11B), restores
SDA/SCL and input pin settings, clears the residual GPIO97 latch and gives
back only the acquired clock references. The dedicated sleep/reset pins stay
asserted. Error recovery cancels and then aborts only a command issued by
this backend, drains RX and issues STOP if needed. Mandatory teardown
continues on error. An active sequencer prevents SE register restoration
and the picker returns `EFI_DEVICE_ERROR` with no action. The caller must
block loader entry on that result.

For DXE, disconnect the producer from ConSplitter before uninstalling protocols
and closing events. Check all teardown results and return to the picker on an
unclean handoff; if a loader returns, reinitialize explicitly. SunUEFI's
`PianoPogoStop()` / `PianoPogoBoardRelease()` are teardown references, not a
certification of our handoff. PIO also requires SE register restoration and
dropping only the clock references acquired by this owner.

Use `pogo_sm8750_exit_boot_services()` at the final EBS notification. It
checks the board teardown result, seals the board and the keyboard core, and
uses neither MMIO nor Boot Services. Complete teardown before the loader's
final memory-map acquisition.
[UEFI boot-services §§7.1.2 and 7.4.6](https://uefi.org/specs/UEFI/2.11/07_Services_Boot_Services.html)

macOS [`PianoKeyboard::run()`](../package/PianoKeyboard/PianoKeyboard.cpp)
already configures pins, votes rails, resets the MCU, loads firmware and arms its
own input path. Preserve that fresh-start assumption and its boot arguments;
do not make the kext inherit a UEFI queue, protocol, firmware pointer or RPMh
owner. Zero regression requires later attended typing/trackpad and detach/reattach
checks after each OS handoff; host analysis alone cannot establish that result.

## Verification and remaining acceptance

In the original audit, the existing `keyboard_host.cpp` suite passed under ASan/UBSan
with `--no-firmware` (synthetic image and I2C target model; 20,124 I2C waits).
The sibling's committed picker host suite also passed under ASan/UBSan, including
six-key translation, Options, countdown and rendering checks, using temporary
copies of that Git object's public sources.

On the driver branch, `make -C firmware/bootmenu clean all test` passed.
The strict C11 ASan/UBSan suites exercised all eight mappings and both input
sources, rollover, held keys, checksum and report-length rejection, bounded
drain and fallback reads, attach/detach, keepalive, teardown failure and the
final EBS guard. The AArch64 COFF objects passed the disassembly check with
`-ffreestanding -fno-builtin -mgeneral-regs-only`. The UniXNULib INF patch
series applied to the pinned source on the host.
[WN8030 host tests](../firmware/bootmenu/test/pogo_uefi_kb_test.c) ·
[Combined picker tests](../firmware/bootmenu/test/uefi_picker_test.c)

The SM8750 ASan/UBSan suite exercises multi-refill TX and RX, partial words,
ROM image verification, NACK and timeout recovery, STOP after repeated-START
failure, register restoration, attachment and hot detach, power keepalive,
and the EBS seal. Left, Right, Enter and Esc reach the picker from fake GENI
RX FIFO frames. Cases with missing preparation, a detached cover and a timed
out read cover countdown and console fallback. The new backend participates
in the freestanding AArch64 COFF no-FP/SIMD disassembly check.
[SM8750 host tests](../firmware/bootmenu/test/pogo_sm8750_test.c)

Hardware acceptance must establish USB role/VBUS/enumeration/ConIn delivery,
Pogo rail and ROM bring-up and hot attachment, and keyboard/trackpad
reacquisition after EBS in macOS, HyperOS and Ubuntu.

## Fix-image gate

```text
Path: USB role/PHY/VBUS -> xHCI -> UsbBus -> UsbKb -> ConIn;
      Pogo rails/TLMM/I2C -> ROM firmware -> frames -> EFI_INPUT_KEY;
      both -> UniXNULib -> picker_event_from_uefi_key() -> picker_handle().
Checks: Path B (WN8030 Pogo) platform owner, runtime ESP firmware load,
        Clock/RPMh/CmdDb protocol integration, bounded prepare, picker wiring,
        and EBS teardown pass on host (ASan/UBSan + AArch64 no-FP/SIMD) and
        build into the piano UEFI FD. Path A (USB HID host role) stays separate
        because PianoFastbootStart() binds USB0 in peripheral mode.
Remaining: Stage \EFI\UniXNU\firmware\PianoKeyboard\MCU_Upgrade.bin on the ESP,
           then qualify SE6 PIO, rail restoration, hot attach and OS
           reacquisition (macOS/HyperOS/Ubuntu) on the tablet.
```
