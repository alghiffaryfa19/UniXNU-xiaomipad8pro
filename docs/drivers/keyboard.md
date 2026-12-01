# Keyboard cover: Nanosic WN8030 over bit-banged I2C (PianoKeyboard), and the folio hall sensor

## Daily status (2026-11-27)

- **Installed v13.1y12q.** Typing and the trackpad work, and the login window recognizes the cover. The cover and trackpad
  were checked hands-on on installed v12 on November 19 and checked again on v13.1y12l on November 26. PianoPolicy has
  armed the cover and power-key policy on the daily line since v13.1y12m.
  [Support status](../STATUS.md) · [November 26 policy results](../results-2026-11-26.md#also-on-the-daily-line)
- **RAM qualification, `v131y12t-qual1`, November 27.** Suspend-to-idle with timer wake and the simulated power-key and
  lid policies passed. The earlier v13.1y12m RAM check covered locking without suspend on charger power and simulated
  power-key sleep and wake.
  [November 26 policy results](../results-2026-11-26.md#also-on-the-daily-line) · [November 27 RAM results](../results-2026-11-27.md#ram-qualification)
- **Attended checks pending.** Closing the cover on battery and using the physical power key still need hands-on checks.
  [Hardware backlog, B2](../BACKLOG-hardware.md#2-backlog-b1b15)

## Historical bring-up notes

The design, boot arguments, test plans and measurements below describe the builds under test at the time.

Status, 2026-11-11: built and linked (inert without `piano-keyboard`). Level 1 ran once on the tablet (240 s, nobody typed):
MCU booted, cover attached, commands acknowledged. No key or touchpad report seen yet; level 2, the hall sensor and the
DRV-2 lock not run. 2026-11-12 (offline, host-tested, not run): the touchpad tuned for macOS (§6a), the battery work (§6b), the
gpio97 interrupt (opt-in, §6b), the panel's brightness keys and the state other drivers watch (§6c). 2026-11-11 (host-tested,
linked, not run): the power policy parts of `docs/policy.md` §5.4 and the system-sleep contract of `docs/power.md` §4 (§6d).
In the kext list (`configs/k27-native-kexts.txt`) since 2026-11-12; before, only `PIANO_EXTRA_KEXTS` linked it, and the attend5
and desk1 images had none ([attended-desktop.md](../attended-desktop.md) §1.6).
Sources: `package/PianoKeyboard` (design and boot arguments at the top of `PianoKeyboard.cpp`, the codec in `Wn8030Piano.h`, the
descriptors in `HidDescriptors.h`, provenance in `UPSTREAM`). Template: `README.md`.

### 1. Purpose and gate

The magnetic keyboard cover with touchpad as a macOS keyboard (with consumer keys) and pointer: the quickest way to type the
login password natively (plan §4(d).3; touch, `touch.md`, comes later). It gates "login typed on the tablet itself". The USB
HID from the Mac (`usb-device-debug.md` §12) is the fallback in the same image.

### 2. Hardware facts

| Item | Value | Source | State |
|---|---|---|---|
| Controller | Nanosic WN8030 MCU, I2C client 0x4c on `i2c@a98000` (QUP1 SE6); driven here by software I2C on its pins, QUP not touched | boot DT `keyboard@4c` (`nanosic,wn8030-piano`) | verified (ran) |
| Pins | SDA gpio56, SCL gpio57, data/IRQ gpio97 (rising edge per frame), status gpio95, reset gpio188 and sleep gpio3 (active low) | boot DT; Project-SunUEFI PianoPogoBoard.c | verified (ran) |
| Supplies | `ldob11` 1.8 V (vddio) then `ldob14` 3.3 V (dvdd), RPMh active votes from apps DRV-2 (cmd-db 0x40a00 / 0x41900 on this unit) | boot DT; capture | verified (ran) |
| Firmware | `MCU_Upgrade.bin` (stock 303, 83,436 bytes, pinned SHA-256, never committed) into RAM at each power-up: 101 blocks, ~7 s | build script; capture | verified (ran) |
| Frames | 68 bytes from register 0x4c: `57 seq type` (0x39/0x4a/0x5b/0x6c), reports packed from byte 3, ID 0 ends; byte 67 = sum of bytes 2..66 | v1.1.0 module; capture | verified (capture), the sum *inferred* |
| Reports | 05 keyboard 9 B, 06 consumer 5 B (3 used), 02 mouse 8 B, 19 touchpad 27 B (buttons, 3 x {flags, id, -, X, Y}, count), 22/23 vendor 16/32 B, 24/26 to the frame end | v1.1.0 module, newer port's descriptors | key/touch *needs-boot* |
| Touchpad | X 0..3199 over 94 mm, Y 0..2135 over 42 mm (34 / 51 counts per mm); flags bit 0 tip, 1 in range, 2 confidence; Windows-8 digitizer | newer port's descriptor | *inferred* (Ubuntu works) |
| Vendor | `{id, 31, 38, 80, kind, len, payload, sum}`; a2 attach (byte 9 bit 0 = on; seen 0x23), 64 accelerometer, 24/31/32 auth, f0 `{cmd, status}` ack, 21/25/2e `{value}` state, a4/28/01 unknown | v1.1.0 module; capture | verified (capture), meanings of f0/21/25/2e *inferred* |
| Commands | `32 00 4e 31 80 38 cmd 01 value sum` to register 0x4c: 25 keyboard power (repeated every 12 s), 2e LEDs (fd/fc Caps, f7/f3 mic), 21 touchpad on, 23 backlight 0..100 | v1.1.0 module; capture (acks) | verified (ran) |
| Hall sensor | folio lid switch, TLMM gpio80, gpio-keys `switch-lid`, SW_LID, active low (low = closed); separate from the attach bit | v1.1.0 `piano-boot.dtb` | *needs-boot* |

### 3. Ubuntu as the specification

`drivers/hid/hid-nanosic-wn8030.c` (GPL-2.0), read as behaviour only: the v1.1.0 module piano's Ubuntu runs (`UPSTREAM`
pins it), and the newer port with the touchpad made at attach (embedded in Project-SunUEFI's 7.3 patch set). Per path:
- **read**: `read_frame` checks byte 0 (& 0x7f = 0x57), the type, then packs reports by ID; read again while a frame had
  reports. PianoKeyboard does the same, polling gpio97's latched edge (no GIC interrupt).
- **attach** (`dispatch` kind a2): bit 0 on → keyboard device, then the input-state work: touchpad on (21), Caps LED, mic LED,
  backlight; keyboard power (25) from the 12 s worker. Bit 0 off → devices removed (here: everything released). Tablet mode
  is its inverse.
- **keyboard**: passed through (v1.1.0); Linux's HID core ignores an ErrorRollOver array, so `Keys` keeps the previous keys.
  The newer port maps Right Ctrl + 1..0 - = to F1..F12; here opt-in (`piano-keyboard-fnrow=1`). Mic key 0x6f passes.
- **touchpad**: given to hid-multitouch, which reads the first `contact count` slots and scales by the physical size; here
  `Pointer` does that and makes a relative mouse (macOS has no driver for a third-party touchpad's finger collections).
  Linux sends no mode command but the touchpad enable (21); its transport has no feature reports.
- **auth**: 24 (request, value 00/01 first, 64 repeated) → init "MIAUTH" only with the helper open; 31 (UID) → offline s3t1;
  32 (challenge) → the helper's token. Ubuntu runs without the helper, so nothing is answered by default.
- **hall**: Linux turns input off while SW_LID is closed (touchpad 0, LEDs off, reports dropped). Not done here.

### 4. UniXNU template

UniXNU-sheng's WN8030 driver (`Wn8030.c`, `KeyboardCover.cpp`) for the boot ROM protocol and the touchpad-as-pointer design;
PianoInput's IOHIDDevice pattern; PianoPower's software I2C and RPMh vote; PianoA830's DRV-2 lock. Details in `UPSTREAM`.

### 5. IOKit family / ABI

Two `PianoKeyboardHID` (IOHIDDevice) under the service, vendor 0x1af4 product 0x504b: "Piano Keyboard Cover" (keyboard report 5
+ consumer report 6, LED output report 5 → Caps LED; also the gestures' Control + arrow) and "Piano Keyboard Touchpad" (7-byte
relative mouse: three buttons, X, Y, wheel, AC Pan, with physical extents that declare its resolutions, §6a).
`tooling/k27/kext/PianoKeyboard.json`'s codeless IOHIDEventDriver personality binds them. The DRV-2 owner word comes from PianoA830
(a library of the descriptor). PianoDwc3's USB keyboard/pointer share `HidDescriptors.h`'s keyboard and plain pointer descriptors,
which are unchanged.

### 6. Boot args

| Argument | Default | Meaning |
|---|---|---|
| `piano-keyboard` | 0 | 1: steps 1-6, reports logged raw and decoded, nothing to macOS; 2: also the HID devices (key contents not logged) |
| `piano-keyboard-stop=N` | 0 | stop before step N (2: the read-only survey; the hall sensor is still polled) |
| `piano-keyboard-trace=1` | 0 | level 2 logs contents too (types the password into the log: never at the login) |
| `piano-keyboard-auth=1` | 0 | answer the authentication as Linux with its helper (init, s3t1); UID and challenge never logged |
| `piano-keyboard-fnrow=1` | 0 | Right Ctrl + 1..0 - = are F1..F12 |
| `piano-keyboard-hall=0` | 1 | do not read gpio80 |
| `piano-keyboard-hall-pull=1\|3` | 0 | opt-in TLMM pull override for gpio80 (1 down, 3 up); 0 preserves the DT value (the cover3 probe uses 3) |
| `piano-keyboard-hall-active-low=0` | 1 | Ubuntu DT polarity: 1 means raw low is closed and high is open; 0 inverts it |
| `piano-keyboard-hall-trace=1` | 0 | log every gpio80 poll as raw level, logical level, edge-latch state and accepted state |
| `piano-keyboard-hall-sim=1` | 0 | registers `machdep.piano_keyboard_hall_sim` (root writes 0 closed, 1 open, -1 the sensor): a test's cover, accepted and published like gpio80's (PianoPolicy and the clamshell see a close/open), real samples ignored while set; a system wake gives the cover back to the sensor (`HallSim.h`, `keyboard_host` `testHallSim`). Without the argument the sysctl does not exist. What only a physical close adds: the magnet, gpio80 and the kernel's cover-open wake |
| `piano-keyboard-hall2=1` | 0 | the cover's table hall (gpio11, `sns_oem_hall.json`'s `.table_hall`): a read-only survey — one CTL/IO/INTR_CFG line at start, every edge logged with its time next to gpio80's accepted state (the fold/unfold log records the polarity). No property, no rule: nothing but the log changes |
| `piano-keyboard-lid=1` / `2` | 0 | tell IOPMrootDomain the hall state as a clamshell: 1 with clamshell sleep disabled first, 2 with it allowed |
| `piano-keyboard-touchpad=V` | 1 | touchpad command value on attach (2: not sent) |
| `piano-keyboard-dpi=N` | 400 | pointer resolution declared to macOS (120..4000); lower = faster |
| `piano-keyboard-divide=D` | 1 | touchpad counts per pointer count |
| `piano-keyboard-scroll=C` | 5 | touchpad counts per wheel / AC Pan count; higher = slower scrolling |
| `piano-keyboard-scroll-res=R` | 90 | scroll resolution declared to macOS (10..900; 0 none: macOS's 9) |
| `piano-keyboard-scroll-invert=1` | 0 | scroll against macOS's natural setting |
| `piano-keyboard-gestures=1` | 0 | three-finger swipes as Control + arrow (Mission Control, App Exposé, Spaces) |
| `piano-keyboard-tap=0` | 1 | no tap-to-click (on: 1 finger left, 2 right, 3 middle; no drag lock) |
| `piano-keyboard-typing=MS` | 250 | touches starting within MS of a key going down are ignored (0: off) |
| `piano-keyboard-resting=0` | 1 | count a thumb resting in the bottom fifth (§6a) |
| `piano-keyboard-tap-ms=MS` / `-tap-travel=C` | 220 / 150 | the longest tap and its travel in X counts (180 / 85 before 2026-11-12) |
| `piano-keyboard-tap-veto=0` | 1 | send a tap even while a finger is on the touch screen (§6a) |
| `piano-keyboard-backlight=P` | 0 | keyboard backlight on attach, 0..100 (over 100: not sent) |
| `piano-keyboard-backlight-idle=S` | 0 | backlight off after S s without a key or touch, back at the next |
| `piano-keyboard-poll=MS` / `-idle-poll=MS` / `-slow-poll=MS` | 4 / 30 / 200 | latch poll while reports flow / idle / detached or closed |
| `piano-keyboard-irq=0` | 1 | wait for gpio97 polled (the 4/30/200 ms latch polls) instead of by the TLMM summary interrupt (§6b); with the interrupt live, polled again after 3 misses or a storm. Default flipped to the interrupt 2026-12-01 (the private evidence notes), behind the touch flag's TLMM delivery run |
| `piano-keyboard-lid-drop=1` | 0 | key and touchpad reports dropped while the hall reads closed (§6d); only after the hall polarity is verified (§10.3) |
| `piano-keyboard-blank=1` | 0 | the MCU's power follows the display and a system sleep (0x25 = 0 + the sleep line; §6d) |
| `piano-backlight-keys=1` | 0 | (PianoBacklight's) the cover's 0x6F/0x70 and Right Ctrl + 1 / 2 also step the panel backlight |
| `piano-keyboard-raw=0`, `-invert=B`, `-mouse=0`, `-halfbit=US`, `-rails=0` | | see `PianoKeyboard.cpp` |

### 6a. The touchpad on macOS (2026-11-12)

macOS (IOHIDFamily, read as a reference) takes a HID pointer's resolutions from the descriptor: `IOHIDEventService::
determineResolution` divides the relative X element's and the Wheel's logical range by their physical range (counts per inch;
400 and 9 when no extents are given), and the HID event system's pointer and scroll acceleration work in those units.
`IOHIDEventDriver` reads Wheel and AC Pan as whole counts and does not implement the Resolution Multiplier feature. So:
- **Speed.** One pointer count per touchpad count (865 per inch of finger travel) declared as 400 dpi: macOS's mouse
  acceleration with 2.2 times a mouse's travel, for a 94 mm pad. System Settings' tracking speed applies; boot-time tuning is
  `piano-keyboard-dpi` (lower = faster).
- **Scrolling.** Two fingers; one wheel count per 5 touchpad counts (~0.15 mm) declared at 90 per inch: macOS's former line
  step comes in ten parts at the same speed (smooth, not line-by-line). Direction: fingers up = wheel up, which under macOS's
  "natural scrolling" (on by default, one setting for every device) moves content with the fingers, as a Mac trackpad does; with
  natural scrolling off it is the traditional direction, again as on a Mac. `piano-keyboard-scroll-invert=1` flips both axes. The
  axis locks after 1.2 mm when one is at least twice the other (straight vertical scrolling, no sideways drift); a diagonal start
  stays free. No inertia (the risk of a runaway scroll without a way to stop it).
- **Clicks.** Taps on: one finger left, two right, three middle; a press is left, or right when it starts with two fingers; the
  pad's second button right. No drag lock. 50 ms without motion after a press changes (a clickpad moves under the press).
- **A resting thumb** (2026-11-12, host-tested, not run): a contact in the pad's bottom fifth (Y past 1708 of 2135, the edge nearest
  the user) while another contact is above it is not counted at all: a press with it is a left click, one finger moving above it
  moves the pointer instead of scrolling, and it does not move the fingers' mean. Two fingers pressing more than 45 mm apart are
  one pressing and one resting: the left button. attend4 had 9 two-finger presses among 31, all without motion and several with a
  contact at Y 1800-1914: right clicks where left ones were meant ("clicks that did nothing"). `piano-keyboard-resting=0` counts the
  thumb again.
- **Taps' limits and the screen** (2026-11-12): a tap may take 220 ms and 150 counts (~4.4 mm) of travel (180 ms and 85 before:
  attend4's 181 ms two-finger tap and attend1's 116 ms one with 110 counts were lost). A tap while a finger is on the touch screen,
  or within 60 ms of one, is dropped (`PianoTouchClient.h`, `piano-keyboard-tap-veto=0` keeps it): attend1's three cover taps
  (33-56 ms) each came inside a screen tap, 11-16 ms before the screen's click, so one click became a double click. The gesture
  line names the press's button (`pressed (left)` / `pressed (right)`), `a resting thumb left out` and `tap dropped (a finger on the
  screen)`; the alive line is two lines now (the console cut the first at ~255 characters) with the vetoed taps and the LED
  requests; every LED request from macOS (`LED request N from macOS: 0x02 (Caps Lock on)`) and every 0x2e command is logged.
- **Typing.** A touch that starts within 250 ms of a key going down is ignored (palm or thumb while typing); its press still clicks.
- **Gestures.** Three fingers moving 9 mm along one axis, once per touch: up Mission Control (Control+Up), down App Exposé
  (Control+Down), left the Space to the right (Control+Right), right the Space to the left (Control+Left), sent through the
  keyboard device (Control, Control+arrow, Control, release). **Off by default**: the touchpad has sent no frame yet, so whether
  its contact count is reliable is only inferred (Linux's hid-multitouch needs it to be). With gestures off three fingers
  scroll, and every touch line still names a recognised swipe (`three-finger swipe up (...)`): when tonight's (a) shows three
  fingers counted cleanly, `piano-keyboard-gestures=1` (and later the default) is safe. Four fingers: not done (three slots).

### 6b. Battery (2026-11-12)

The serving loop has no interrupt; it sleeps, then reads gpio97's latch, which keeps an edge that comes during the sleep. It
sleeps 4 ms while reports flow (2 s after the last frame or edge), 30 ms while the cover is attached and open (the first
keystroke after a pause waits at most that), 200 ms while it is detached or the hall sensor says closed; the insurance read
without an edge goes to 5 s / 10 s idle / slow. A minute of the model with 10 s of typing: ~4,600 wakeups instead of 15,000;
detached: 300. `PianoKeyboard: idle: N wakeups in 60 s (...)` every minute for five minutes, then every tenth. The wait is one
function (`waitForEdge`), so a GPIO interrupt (a shared TLMM helper) replaces only it. A read without an edge now needs gpio97
seen low at the previous wakeup (a line that idles high made every 4 ms poll an I2C read). The hall sensor is sampled every
500 ms. The backlight is off unless `piano-keyboard-backlight=P` (Linux's `nanosic::kbd_backlight`, 0..100); the cover's
keyboard-brightness keys, if it sends consumer 0x79/0x7a/0x7c, step it by 10; `piano-keyboard-backlight-idle=S` turns it off when
idle. Display sleep is not used (natively only NativeGopDisplay knows it). The mic-mute LED stays off (nothing in macOS drives it).

**The interrupt** (`piano-keyboard-irq=1`; the default since 2026-12-01's `piano-keyboard-irq` flip, `=0` the polled form;
`docs/power-irq.md` §6). gpio97 goes to the TLMM summary line (SPI 208, INTID 240) through `package/common/PianoIrq.h`'s `tlmm::Pin`, the table PianoTouch's
gpio162 shares (the second opener takes slot 1); its INTR_CFG keeps the PDC wake bit clear, so gpio97 is never a wake source.
`waitForEdge` arms the pin, waits for the handler (which masks it) or a timeout of min(read-every, 500 ms), masks, then reads and
clears the latch as before; an LED report from IOHIDFamily ends the wait early. At rest that is 2 wakeups a second instead of 33,
and the first keystroke after a pause is read on its edge. A wait that timed out with the edge latched is a miss; three in a row,
or the line's storm guard, and the loop polls again (logged once). The wake-up line reads `idle: N wakeups in 60 s, irq M (...)`.

### 6c. The panel's brightness keys and state for other drivers

With PianoBacklight's `piano-backlight-keys=1` the cover's display-brightness usages (consumer 0x6F up, 0x70 down) and Right Ctrl +
1 / 2 step the panel backlight (`package/PianoBacklight/PianoBacklightClient.h`'s KeyWatch, fed the report as the cover sent it,
before the Fn row); the reports still go to macOS. The cover's own keyboard-brightness usages (0x79/0x7a/0x7c) stay with its
backlight (§6b).

Properties of the PianoKeyboard service, set on each change, with a `kIOMessageServicePropertyChange` to its interested clients
and the counter `piano-keyboard-changes`: `piano-keyboard-attached` (0/1, the MCU's attach bit), `piano-keyboard-hall` (0 closed,
1 open; PianoBacklight's `piano-backlight-lid=1` reads it), `piano-keyboard-status` (gpio95's level: the MCU's status / wake
request line). Awake polling reads gpio95 and logs its transitions (`status gpio95 now 1 (change N, attached)`). The OSK
watcher `piano-osk-watch` (attended-desktop.md "Login and the cover-aware on-screen keyboard") consumes `piano-keyboard-attached`
the same way: it shows/hides the Accessibility Keyboard on the attach bit's property-change edges only, no polling.

Native s2idle polls GPIO80 for lid wake and GPIO95 for a latched keyboard wake. GPIO97 serves frame reads. The separate Ubuntu
PDC reference routes GPIO80 via PDC 122 → SPI 633 and GPIO95 via PDC 128 → SPI 639. [Ubuntu kernel history](../ubuntu-history/kernel.md)

### 6d. Power: the closed cover, the MCU following the display, system sleep (2026-11-11)

`CoverPower.h` (portable, host-tested in `tests/keyboard_host.cpp` `testCoverPower`), wired in `PianoKeyboard.cpp`:

- **With PianoPolicy** (`docs/policy.md` §5.4): `piano-keyboard-lid` stays 0, so PianoPolicy is the only clamshell controller
  (`piano-policy-lid=1`); this driver keeps publishing `piano-keyboard-hall`, `-attached` and `-status` with a property-change
  message each (PianoPolicy counts gpio95's rises from them). Its lid mode stays for tests without PianoPolicy.
- **The closed cover** (`piano-keyboard-lid-drop=1`, default 0 until the hall polarity is verified): while the hall reads closed,
  key, consumer, touchpad and mouse reports are dropped (Linux's input-off-while-closed: a closed cover pressed in a bag neither types
  nor wakes the display through HID); at the closing every key and button is released once; attach messages and acks still pass.
  Lines: `hall: cover closed: key and touchpad input dropped until it opens ...`, `hall: cover open: input again (N reports dropped
  while it was closed)`.
- **The MCU's power follows the display** (`piano-keyboard-blank=1`, default 0; Ubuntu's driver, the stock offsets, K:64f228ab0389):
  NativeGopDisplay's `piano-display-power` (its message, a read every 2 s as the fallback) off → `0x25 = 0`, then the sleep line
  (gpio3, active low) asserted, no 12 s keep-alive, no frame read, LED and backlight changes kept for later, the loop at its slow
  tier; on → the sleep line released, gpio97 high awaited (polled every 1 ms for at most 100 ms, 5 ms more if it had to wait), the
  pending frames drained (dispatched as always, so the key that woke it reaches macOS), then the attach set (`0x25 = 1`, Caps LED,
  touchpad, mic LED, backlight). gpio95 rising while blanked (the MCU's wake request) wakes the MCU early only when the display may
  wake now: an acting PianoPolicy's `now` after its display-off hold-off (`"piano-policy-keyboard-wake"`, param2), else the own rule (attached, the cover not read
  closed); a cover close or 10 s with the display still off blanks the MCU again. The display wake itself is PianoPolicy's (from the
  `-status` message) or macOS's own (the drained key as HID input). Lines: `blank N (display off): keyboard power 0x25 = 0 sent, sleep
  line asserted; ...`, `unblank N (display on): sleep line released, gpio97 high at once, K frames drained, keyboard power 0x25 = 1
  sent (with the LEDs and the backlight)`, `status gpio95 rising while blanked: the MCU wakes (PianoPolicy's answer)`.
- **System sleep** ([power.md](../power.md) §4): PianoKeyboard is in the power tree (`pianopower::join`). `setPowerState(off)`
  asks the serving thread to park (the interrupt and polled waits are both kicked, with a 900 ms acknowledgement budget), and the thread, which owns the
  bus and the pins: with `piano-keyboard-blank=1` blanks the MCU (if the display had not); masks gpio97 when its interrupt is live
  (never a wake source); sets gpio95's INTR_CFG for k27 0062's keyboard wake (bit 16): armed (raw status, rising edge, polarity
  high, enable off, the other bits as found) only when an acting PianoPolicy says so (`"piano-policy-keyboard-wake"`, param1; at
  level 1 its answer is not taken), else by the own rule (attached, the cover not read closed); not armed = raw status off, so the
  kernel leaves bit 16 out. The worker clears INTR_STATUS before it arms the new latch, so an edge after arming survives to the
  kernel's first poll. Then no I2C until the wake. `on`: gpio95's latch read and cleared, its INTR_CFG put
  back as found, and its level sampled as the new awake baseline. The hall is read again (a change while frozen is accepted at once,
  published, and given to the gate), the display read
  again, and with `piano-keyboard-blank=1` the MCU unblanked only when the display is on or not known (a resume without a display-on
  sends nothing; the display-on that follows the full wake unblanks it). Lines: `sleep N: scanning stopped, MCU running
  (piano-keyboard-blank=0) | blanked; gpio95 latch ARMED | off (<why>): INTR_CFG ... -> ...`, `wake N: serving again; gpio95 rose |
  did not rise while suspended, now L; cover open; MCU running | blanked (the display is off)`. Every few minutes, when any of this
  is on: `power at N s: input passed | DROPPED (...); MCU running | blanked (...); N system sleeps`.
- Without these arguments and without a system sleep nothing changes: no lookup of PianoPolicy or NativeGopDisplay, no gpio95
  write; the power-tree join only answers.

`piano-policy-lid-arm` controls whether a close can request sleep through clamshell policy. On an accepted sleep request the
kernel independently arms lid wake from the raw GPIO80 level at entry. An already-open raw sample cancels a lid-triggered
attempt even when driver vetoes are disabled. The keyboard worker's `kOn` recovery resamples Hall and restores the GPIO95
configuration after either a wake or a cancellation.
See the tested boundaries and the owner checklist in the [sleep/wake audit](sleep-wake-audit.md#b2-host-verification-2026-11-27).

### 7. Build, kernel collection, RAM image

`tooling/k27/build-native-piano-keyboard.sh` runs the host tests (`tests/keyboard_host.cpp`: the captured frames, key/touch/
attach/auth frames of the same shape, the pointer, the I2C engine, cmd-db, descriptors), stages the pinned image, builds the
objects and prints `out/k27/kext/PianoKeyboard.json` for `PIANO_EXTRA_KEXTS` (after the kext list, so PianoA830 links first).

`python3 scripts/ci/self-tests.py --only package/PianoKeyboard/tests/` also runs the standalone ASan/UBSan
[cover HID suite](../../package/PianoKeyboard/tests/cover_hid_gestures_model_host.cpp). It exercises the keyboard and consumer
reports, Caps Lock LED commands, clickpad gestures, and input release on detach, fold and suspend. Four- and five-contact packets
exercise the three primary slots and the ignored continuation. Strict additive-checksum rejection, coordinate clamping and
UART-style resynchronization of replayed I²C frames are policies of the offline fixture.

Goal 3 hardware verification remains **HOLD** for the physical brightness keys, Caps Lock LED and hall fold state pending
hands-on checks. Daily boot defaults are unchanged.

### 8. Hardware test plan (tonight, owner present, cable to the Mac, RAM boots only)

Build all three images first (each `build-native-image.sh` rewrites `out/ram` and `out/ram-dump`, so copy each away):

```sh
KB=$(tooling/k27/build-native-piano-keyboard.sh | tail -1)
# (a) level 1: keys and swipes logged raw, nothing to macOS
PIANO_EXTRA_KEXTS=$KB PIANO_RESET_AFTER=600 PIANO_EXTRA_ARGS="panic_on_crash_disabled=1 piano-usb=2 piano-keyboard=1" \
  tooling/k27/build-native-image.sh && python3 tooling/bootimg/verify-ram-images.py out/ram/build-A-bundled.json
rm -rf out/ram-kbd-raw && cp -R out/ram out/ram-kbd-raw
# (b) the login: GPU, Mac HID, PianoPower level 1, the cover as macOS keyboard and pointer
PIANO_EXTRA_KEXTS=$KB PIANO_GPU=2 PIANO_VMM_PRESENT=0 PIANO_RESET_AFTER=1200 \
  PIANO_EXTRA_ARGS="panic_on_crash_disabled=1 piano-usb=2 piano-usb-hid=1 piano-power=1 piano-keyboard=2" \
  tooling/k27/build-native-image.sh && python3 tooling/bootimg/verify-ram-images.py out/ram/build-A-bundled.json
rm -rf out/ram-kbd-login && cp -R out/ram out/ram-kbd-login
# (c) the same with the authentication answered
PIANO_EXTRA_KEXTS=$KB PIANO_GPU=2 PIANO_VMM_PRESENT=0 PIANO_RESET_AFTER=1200 \
  PIANO_EXTRA_ARGS="panic_on_crash_disabled=1 piano-usb=2 piano-usb-hid=1 piano-power=1 piano-keyboard=2 piano-keyboard-auth=1" \
  tooling/k27/build-native-image.sh && python3 tooling/bootimg/verify-ram-images.py out/ram/build-A-bundled.json
rm -rf out/ram-kbd-auth && cp -R out/ram out/ram-kbd-auth
# (d) the login image with the three-finger gestures on (2026-11-12 touchpad and battery work)
PIANO_EXTRA_KEXTS=$KB PIANO_GPU=2 PIANO_VMM_PRESENT=0 PIANO_RESET_AFTER=1200 \
  PIANO_EXTRA_ARGS="panic_on_crash_disabled=1 piano-usb=2 piano-usb-hid=1 piano-power=1 piano-keyboard=2 piano-keyboard-gestures=1" \
  tooling/k27/build-native-image.sh && python3 tooling/bootimg/verify-ram-images.py out/ram/build-A-bundled.json
rm -rf out/ram-kbd-touchpad && cp -R out/ram out/ram-kbd-touchpad
```

Each run: terminal 1 `python3 tooling/native/usb-console.py --capture 1500` (live log, saved in `logs/usb-console/`);
terminal 2 `tooling/native/native-loop.sh out/ram-kbd-raw/boot-piano-macos-ram-A-bundled.img` (then `ram-kbd-login`,
`ram-kbd-auth`, `ram-kbd-touchpad`). Afterwards `grep -a PianoKeyboard logs/usb-console/<newest>-port0.txt`.

**(a) level 1.** After "cover ATTACHED" (~10 s after the kext starts): type `a`, Shift+`a`, `1`, Caps Lock, a volume/brightness
key, Right Ctrl+`1`; then one-finger swipes left/right/up/down, a tap, a two-finger tap, a two-finger scroll, a press; close the
folio and open it again; detach the cover and attach it again. Proof:
- keys: `key 1: 05 00 00 04 00 00 00 00 00 -> mods 00 keys 04`, then `key 2: ... -> mods 00 keys none`; Shift `mods 02`;
  a media key `consumer N: 06 e9 00 ... (usage 0xe9)`.
- touchpad: `touchpad detected (first report 0x19)`, `touch N: 19 00 07 ...` lines (flags 07, byte 26 the count), and per
  touch `touch gesture N: 1 finger, 400 ms, (x0,y0) -> (x1,y1), travel T, M moves, 0 scrolls`; a tap ends `, TAP (left click)`,
  a two-finger tap `, TAP (right click)`, a scroll `2 fingers ... 0 moves, S scrolls`.
- `command ack N: command 0x21 status 0` and `command state N: command 0x21 = 01` (touchpad on taken).
- hall: `hall: gpio80 ...: cover open at start`, then `hall: cover closed (gpio80 0, ...)` and `hall: cover open (...)`.
- detach: `attach message: state byte 0x.. (bit 0 0 ...)`, `cover detached (attach message)`; re-attach: `cover ATTACHED`
  and the five commands again.

**(b) login.** At the login window type the password on the cover and Return; move the pointer, click. Proof:
`HID device Piano Keyboard Cover: vendor 0x1af4 product 0x504b ...` and `... Touchpad ...`, `event service IOHIDEventDriver
published on Piano Keyboard Cover: macOS has it` (and on the Touchpad), `key report 1 to macOS: handleReport ok`,
`pointer report 1 to macOS: handleReport ok`, `touch gesture` lines, and the desktop appearing. With the GPU: `rails: ldob11:
DRV-2 lock taken (tag 'KBRD') after N waits` (a wait for `0x41383330 ('A830')` is fine).

**(c) auth.** `auth request (answered as Linux with its helper)`, `auth: sent auth init (MIAUTH): ok`; if the cover goes on:
`auth init ... (not logged)`, `auth: sent auth s3t1 ...`, `auth challenge ...`, `auth: the cover's challenge ...: not sent`.
Pass = keys and pointer still work after it (the exchange ends unanswered).

**(d) the touchpad features** (in (b), or an image with `piano-keyboard-gestures=1` added to (b)'s `PIANO_EXTRA_ARGS`): the
start line `touchpad: 400 dpi declared (1 counts per pointer count), scroll 5 counts per wheel count at 90 per inch, natural
scrolling, taps on, typing guard 250 ms, ...`; a two-finger scroll moves page content with the fingers in small steps; three
fingers up/down/left/right give `touch gesture N: 3 fingers, ... three-finger swipe up (Mission Control, Control+Up)` and, with
gestures on, `gesture N: three-finger swipe up (...): sent` and Mission Control on the panel; a tap clicks, two fingers right-click;
touching while typing gives `ignored (typing)`. Battery: `idle: N wakeups in 60 s (... idle at 30 ms ...)` with N about 2,000
while idle and about 300 with the cover detached or closed (15,000 before).

**(e) the interrupt** (an image with `piano-keyboard-irq=1` added to (b)'s `PIANO_EXTRA_ARGS`; with `piano-touch=2 piano-touch-irq=1`
as well for the shared line): `serving: gpio97 interrupt on the TLMM summary (SPI 208, INTID 240): slot 0` (slot 1 when PianoTouch
opened first); `idle: N wakeups in 60 s, irq M (...)` with N about 120 at rest; typing after a pause loses no first key; Caps Lock's LED follows at
once. Fallback lines: `gpio97 interrupt NOT used (...)`, `gpio97 latched but no interrupt in 3 waits in a row: polled from now
on`, `the TLMM summary line went away (state 2): polled from now on`. State: `ioreg -l -w0 -c PianoKeyboard | grep piano-keyboard`
shows `piano-keyboard-attached`, `-hall`, `-status`, `-changes`; with `piano-backlight=2 piano-backlight-keys=1`, the cover's
brightness keys move the panel.

Failure lines and what they mean:
- `rails: ldob11: the DRV-2 lock stayed held by 0x... ('A830') for 2 s` → the GPU kept the lock (its own hang); run (a) first.
- `boot ROM: id 0xffffffff` / `nack address` → MCU unpowered or the bus wrong (rails, reset/sleep levels in the `pins:` lines).
- `firmware: header not taken` / `block N ... nack` → bus errors: try `piano-keyboard-halfbit=4`.
- `frame N: trailer checksum ...` (many) → bus corruption: `piano-keyboard-halfbit=4`. `bad frame type` / `unknown report id` /
  `report past the frame` → a frame layout not seen yet: keep the raw line.
- Typing gives no `key` line but frames arrive → check `command state ... 0x25 = 01` and the hall state (closed covers may
  stop the keyboard); no frames at all → `edges` stays 0 in `alive` lines (gpio97 not rising).
- `mouse N: 02 ...` instead of `touch` → the MCU sends its own mouse reports: the pointer still works from them.
- `touch` lines but gestures with `0 moves` → contact count or flags differ from the descriptor: keep the raw `touch` lines.
- `HID device: init/attach/IOHIDDevice::start` (step -6), or no `event service ... published` → the HID personality did not
  bind; `handleReport 0x...` → IOHIDFamily refused the report.
- `key report ... handleReport ok` but nothing typed → macOS side (HID event system); the Mac's keyboard (`piano-usb-hid=1`)
  tells whether the login field takes input at all.
- `hall: cover closed` with the folio open → polarity; never run `piano-keyboard-lid=1` before that is right.

### 9. Fallback

Without `piano-keyboard` the service does not probe. The Mac's keyboard and pointer over USB (`piano-usb-hid=1`), then the
volume/power keys (PianoInput). A hang is a reset (`piano-reset-after`, the Gunyah watchdog) back to ABL.

### 10. Open questions

1. Key and touchpad reports on the wire (shape, type byte, contact count): tonight's (a).
2. Whether the cover needs authentication for anything (backlight?): (c).
3. The hall sensor's level and polarity, and whether a closed folio presses keys: (a).
4. Kinds a4, 28, 01 and bit 1 of the attach byte: more captures.
5. Clamshell (`piano-keyboard-lid`) and Linux's input-off-while-closed policy: PianoPolicy owns the clamshell; the input gate is
   `piano-keyboard-lid-drop=1` (§6d), opt-in until the hall polarity (3) is known.
6. Whether 400 dpi / 5 counts per wheel count feel right, and the scroll direction under natural scrolling: (d), then the
   defaults move.
7. Whether the contact count is clean enough for gestures on by default: (a)'s three-finger lines.
8. Whether the cover sends keyboard-brightness consumer usages at all: (a)'s `consumer` lines.
9. Native interrupt delivery on the summary line, and whether gpio97's edges ever miss it: (e), then `piano-keyboard-irq` on.
10. What gpio95 does while the cover is in use (its transitions in (a)/(b)), and whether it rises on a key press with the MCU blanked
    (`piano-keyboard-blank=1`) and with it running: the keyboard wake (0062 bit 16, §6d) depends on it.
11. Does the MCU come back from the sleep line with its RAM image (no firmware reload) and answer `0x25 = 1` after the unblank? (§6d,
    the first `piano-keyboard-blank=1` run: `unblank ... gpio97 high ..., keyboard power 0x25 = 1 sent`, then keys.)

### 11. Licence note

The Linux driver (GPL-2.0) is a specification only; nothing of it is in this repository. PianoKeyboard is BSD-2-Clause-Patent
(`package/PianoKeyboard/LICENSE`); the MCU image is Xiaomi/Nanosic's, never committed.

### 12. B2 host audit (2026-11-28)

| Area | Finding and fix |
|---|---|
| AC lock, battery sleep, rapid reopen | PianoPolicy keeps the real AC state and disables clamshell sleep before reporting AC on the lock-only path. The policy agent asks `pmset displaysleepnow` when powerd reports a closed lid that does not cause system sleep. On battery the policy requires an observed open, the arm, system sleep and lid wake. A coalesced open and reclose still posts both clamshell transitions to invalidate the previous attempt. The explicit display wake now requires that the lid is still open. Matching notifications retain only the first publisher for each input so overlapping matches cannot overwrite the watched service. |
| Physical power key | A short press that starts with the display off requests a display wake even if the framebuffer comes on before release. A fresh press on the lit display takes the usual sleep path. Long presses still use HID. A bad PON sample can release a stuck HID report, but cannot request policy sleep or turn a continuously held key into another press. The GPIO6 transaction no longer overrides a good PON sample. At resume the first valid sample with Power released arms the next press immediately. If that first sample is down, the key remains suppressed until a valid debounced release. |
| Backlight | The 1 s display-property fallback now compares against the last state applied from either source. It recovers a missed display-on callout even when the last property poll also read on. The power worker samples the lid and display while both ICs are still blanked, applies queued brightness, then restores BL_EN only when both inputs allow it. It parks without a periodic timer during system sleep and stops polling ALS while dark. The optional closed-lid gate still holds the panel dark with the cover shut. |
| Keyboard and GPIO95 | The serving loop samples Hall before reports and wake decisions, and ends an early MCU wake when the lid closes. Both wait modes accept a sleep kick, including the 1 s read-error backoff that could exceed the 900 ms PM budget. On resume a level already high on GPIO95 cannot become a new awake rise. The kernel accepts an edge latched after kOff armed GPIO95. PianoPolicy tags awake rises with the display generation so a prior cycle's edge cannot wake the current one. An on/off cycle coalesced into a single worker turn gets a fresh hold-off and wake allowance. Early MCU wake observes the same hold-off before it can drain HID reports. The shared display follower serializes its first property read with notifications, so the optional dark key-poll tier does not use an overwritten initial state. |
| Kernel wake sources | A mapped PON observer with a failed first read is retried on the existing kernel poll. Its first successful sample establishes the level and only a subsequent rising edge wakes. A timed-out or cancelled CPU park clears the last-attempt duration. The 0064 veto still stays open through CPU park and closes atomically at freeze. |

Display-off and system sleep have different power costs. PianoInput's awake polling remains 10 ms while busy and 40 ms idle by
default. Its optional dark tier can miss a tap shorter than its sample interval plus debounce. The backlight still reads Hall
when opted in and checks display power for missed callouts. The default keyboard MCU keeps running in display-only idle.
`piano-keyboard-blank=1` stops frame reads and the 12 s keepalive while blanked. During system sleep the serving thread parks, and
PianoTouch's system-off path releases contacts and its latency hold, masks gpio162 and parks. In display-only idle the touch
fallback mutes and paces reads, while successful panel parking stops SPI. The frozen kernel's wake poll and watchdog are
intentional. Actual residency, current draw, optical wake and Wi-Fi reassociation require hardware evidence. [Power contract](../power.md#4-the-driver-contract-packageincludepianopowercontracth)

The host pass ran all 13 B2 C++ suites in optimized and ASan/UBSan builds with `-Wall -Wextra -Werror`, plus both C PM
suites and the kernel header-mirror check. The arm64e build compiled the four kexts and the patched `piano_pm.c` object.
Imports resolved against the existing 27.3 kernel and its collection libraries. The offline link reported zero problem
slots for the PianoInput and PianoKeyboard HID vtables.

## Fix-image gate

- Path: Linux's `sm8750-xiaomi-piano.dts` GPIO80 and PMIC key wiring, Ubuntu's WN8030 `0x25` blank/unblank and sheng's dual-KTZ8866
  sequence lead to PianoKeyboard and PianoInput, PianoPolicy, XNU `IOPMrootDomain`, macOS 27.3 powerd and WindowServer through the
  clamshell notification, policy agent and framebuffer power messages, then the 0062/0064 PreSleep, park and PostResume path and
  the driver `kOn` handoffs. [Policy trace](../policy.md) · [Sleep/wake source audit](sleep-wake-audit.md) · [Backlight sequence](backlight.md)
- Checks: **ours-OK** for host-model AC lock and battery admission, reopen/reclose ordering, power-key classification and resume,
  missed backlight callout recovery, cover MCU blank/unblank, GPIO95 and PON baselines, CPU park and cancellation. **ours-missing**
  for interrupt-driven PON wake. **unknown** for this revision's physical lid and button timings, charging continuity, optical
  wake, Wi-Fi recovery and measured idle/suspend drain.
- Root cause: the old workers used stale display or pin observations across asynchronous PM callbacks. The wake loop also treated
  a transient PON error or an early GPIO95 edge as reason to drop the source for the whole suspend. The findings above name the
  affected state transitions and their host regressions.
- ONE change: apply the B2 handoff fixes together with the existing boot-argument defaults. Hardware fix-image gate **HOLD**
  under OWNER-1037. Host qualification covers the policy, input, backlight, keyboard and s2idle fixtures, the arm64e compile and
  ABI checks.


### Cover compatibility policy

The one-byte `/chosen/piano-cover-auth` ADT property takes the value 1 for a unit pack that enables the cover authentication replies. Unset properties and other values use the standard attach policy. `piano-keyboard-auth=0|1` remains an explicit diagnostic override. The driver publishes the resolved value as `piano-cover-auth-effective`. Neither the unit serial nor the pad name selects an attach sequence. Retry and Android-compatible link recovery follow the bridge's reported attach state.
