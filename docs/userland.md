# Userland: what this repository installs on the tablet's macOS, and how

## Installed baseline (2026-11-27)

**v13.1y12q** booted with the owner's Data store and the daily userland layer. The manifest records staged files and job
defaults. Current staging gives Aqua jobs a signed app owner.
[Userland manifest](../configs/userland.toml) · [Background Task Management](#3a-background-items-and-first-login) ·
[November 27 results](results-2026-11-27.md)

- **Login and debug.** `piano-lw-quiet` holds `audiomxd` until login, removing the roughly 1.3-core retry loop at the login
  window. Kernel 0076 exposes the full merged arguments through `kern.piano_bootargs` for the USB shell, USB network address,
  rotation and brightness sync helpers. [Support status](STATUS.md) · [November 26 results](results-2026-11-26.md#v131y12o-installed)
- **Chrome and Metal.** Kernel 0074's read-only App cryptex bindfs view exposes the GPU plug-in through the path used by
  Chrome's GPU sandbox. On v13.1y12q, Chrome ran without GPU, WebGPU or sandbox flags. WebGPU opened 6/6 contexts on Adreno
  with correct compute and pixel readback. All 17 Chrome processes reported secure V8 sandbox mode with a 1152 GB reservation
  on the 47-bit user address space from patch 0075. [27.3 kernel and profile](k273-line.md#current-line-2026-11-27) ·
  [Installed Chrome results](results-2026-11-27.md#chrome)
- **Bluetooth runtime.** Installed `piano-bt=5` reached `BT_PREFLIGHT READY`, 32/32 checks after 48 s. All four runtime hashes
  verified. `bluetoothd` was running, LE event mask bits 6 and 11 were set, and the controller published and reported power on.
  Keyboard and mouse pairing remain attended checks. [Bluetooth preflight](results-2026-11-27.md#bluetooth-preflight)
- **Audio inputs.** The installed line exposes raw `Mic` as the default and `Mic (noise reduced)` through RNNoise. The latest
  installed audio check confirmed the daily timing and readiness read-only. Active duplex testing is pending. [Support status](STATUS.md) ·
  [Audio duplex baseline](results-2026-11-27.md#audio-duplex-baseline)
- **Rotation.** The `piano-rotated` LaunchAgent is staged by default and exits without a `piano-rotate` opt-in. RAM qualification
  passed the accelerometer stream and the boot-argument read past 1024 bytes. Daily auto-rotation stays off.
  [RAM qualification](results-2026-11-27.md#ram-qualification) · [Support status](STATUS.md)

### Historical first staging (2026-11-11)

The first offline staging run passed 125 host checks, including a 64 MiB APFS seed and installer runs under `/bin/sh` and
`/bin/dash`. It replaced hand-written `stage-soft-metal.py --file/--boot-run` entries with a manifest, a staging tool and an
installer. The original tablet test matrix is preserved in §9.

## 1. The pieces (`configs/userland.toml`)

This table describes the manifest's defaults. The installed observations above have their own test evidence.
[Userland manifest](../configs/userland.toml)

| Unit | Installed files (all root:wheel) | Manifest default | Activation or role | Trust cache |
|---|---|---|---|---|
| `pianousb-shell` | `/usr/local/libexec/pianousb-shell` 0755, `/Library/LaunchDaemons/com.unixnu.pianousb-shell.plist` 0644 | on | `piano-usb-shell=1` (without it, it exits at once with status 0 and launchd leaves it stopped) | its CDHash |
| `piano-lw-quiet` | `/usr/local/libexec/piano-lw-quiet` 0755, `/Library/LaunchDaemons/com.unixnu.piano-lw-quiet.plist` 0644 | on | Stops `audiomxd` with `SIGSTOP` while logged out and continues it at login. `piano-lw-quiet=0` opts out. | none (a script) |
| `piano-data-concurrent` | `/usr/local/libexec/piano-data-concurrent` 0755 (shell script), `/Library/LaunchDaemons/com.unixnu.piano-data-concurrent.plist` 0644 (once per load) | on | Switches a mounted, resumed Data store from single-gate mode to concurrent admission. [Concurrent mode at boot](data-store.md#concurrent-mode-at-boot-piano-data-concurrent-2026-11-26) | none (a script) |
| `piano-policy-agent` | `/usr/local/libexec/piano-policy-agent` 0755 (the shell script), `/Library/LaunchDaemons/com.unixnu.piano-policy-agent.plist` 0644 | on | PianoPolicy (`piano-policy=N`) for the sysctl; the clamshell state for display sleep. One idle `notifyutil -w`, no polling | none (a script) |
| `piano-battery-saver` | `/usr/local/libexec/piano-battery-saver` 0755 (the shell script), `/Library/LaunchDaemons/com.unixnu.piano-battery-saver.plist` 0644 | on | macOS's power source; `piano-still-wallpaper`'s files for the still choice | On battery: still desktop instead of an Aerial, Data indexing paused if enabled, named processes deferred; all back on external power; kill switch `battery-saver/off` (`policy.md` section 4.2). Not run on the tablet yet |
| `piano-rotated` | `/usr/local/libexec/piano-rotated` 0755, bundled Aqua job and a LoginWindow-only plist | on | `piano-rotate=N` (exits 0 without it; `KeepAlive SuccessfulExit false`) | its CDHash |
| `piano-torch` | `/usr/local/bin/piano-torch` 0755 | installed (a command) | PianoTorch at `piano-torch=2` | its CDHash |
| `piano-pmset-defaults` | `/usr/local/libexec/piano-pmset-defaults` 0755, `/Library/LaunchDaemons/com.unixnu.piano-pmset-defaults.plist` 0644 (one-shot) | on | sets each power source's timers once, unless the owner set them first (section 6) | none |
| `piano-keepawake` | `/usr/local/libexec/piano-keepawake` 0755, `/Library/LaunchDaemons/com.unixnu.piano-keepawake.plist` 0644 | on | Holds `PreventUserIdleSystemSleep` only on external power with the USB debug link up; nothing on battery or without the link. Retires the hand-installed `com.unixnu.piano.keepawake` job (section 6a) | its CDHash |
| `piano-power-settings` | `/usr/local/libexec/piano-power-settings` 0755, `/Library/LaunchDaemons/com.unixnu.piano-power-settings.plist` 0644 | on | The cover and power-button choices (`docs/policy.md` section 13): plist `/Library/Preferences/com.unixnu.piano.plist` to PianoPolicy's live sysctls, the Mach service `com.unixnu.piano.power-settings` (root or admin peers), `pmset displaysleepnow` for the power key's display-off request (section 6b) | its CDHash |
| `piano-tablet-settings-pane` | `/Library/PreferencePanes/PianoTablet.prefPane/Contents/MacOS/PianoTablet` 0755, `.../Contents/Info.plist` 0644 | on (no job) | System Settings > Cover & Power Button, a legacy preference pane that only sends requests to `piano-power-settings` (section 6b) | the Mach-O's CDHash |
| `piano-tablet-settings-app` | `/Applications/PianoTabletSettings.app/Contents/...` | planned | The same view as an app, the pane's fallback: staged only if a tablet check shows that 27.3 System Settings does not host the pane | - |
| `piano-keyboard-type` | `/usr/local/libexec/piano-keyboard-type` 0755, `/Library/LaunchDaemons/com.unixnu.piano-keyboard-type.plist` 0644 (one-shot) | on | nothing: once a boot it adds the missing keys of loginwindow's `/Library/Preferences/com.apple.keyboardtype.plist` for the keyboard cover (20555), the touch screen (20564), the USB debug keyboard (20565) and 4178 (VendorID 6900, CountryCode 0) as 40 (ANSI), with `defaults`; an existing key keeps its value. Without them a fresh Data store (a RAM image, a reinstall from the seed) opened Keyboard Setup Assistant when the cover was attached (2026-11-21) | none (a script) |
| `piano-still-wallpaper` | `/usr/local/libexec/piano-still-wallpaper` 0755 (`tooling/k27/still-wallpaper.sh`), its three files in `/usr/local/share/piano/wallpaper/` 0644 (`still.png`, `Metadata.plist`, `Index.plist`: `tooling/k27/still-wallpaper.py`), `/Library/LaunchDaemons/com.unixnu.piano-still-wallpaper.plist` 0644 (one run a boot) | on | nothing: once a boot it converts the system volume's stock `DefaultDesktop.heic` (one-colour fallback) for the login window and desktop; it writes absent choices and replaces only our earlier `UniXNU Still` or generated choices, never the user's (`drivers/gpu-userspace.md`, the test images' still wallpaper; added 2026-11-12 for the installed system, whose seed is never restaged) | none (a script and data) |
| `piano-usbnet-address` | `/usr/local/libexec/piano-usbnet-address` 0755, `/usr/local/libexec/piano-bootargs.sh` 0644, `/Library/LaunchDaemons/com.unixnu.piano-usbnet-address.plist` 0644 | on | With `piano-usb-net`, keeps the USB network's link-local address through `configd` configuration and rechecks it for 600 s. | none (scripts) |
| `piano-wifi` | `/usr/local/bin/piano-wifi` | planned | the CLI of `drivers/wifi.md` §13.1 (not written: `status = "planned"`, listed and skipped) | — |
| `piano-passd-policy` | `/usr/local/libexec/piano-passd-policy` 0755, bundled Aqua job | on, UID 501 only | disables and unloads `com.apple.passd`; restores the original effective override on removal (below) | none (shell) |
| `piano-boot-quiet` | `/usr/local/libexec/piano-boot-quiet.sh` 0755, `/Library/LaunchDaemons/com.unixnu.piano-boot-quiet.plist` 0644 | on, system and UID 501 | applies receipt-backed boot storm policy and AC Power Nap settings. Weather and desktop widgets stay enabled. | none (shell) |
| `piano-spotlight-index` | `/usr/local/libexec/piano-spotlight-index` 0755, `/Library/LaunchDaemons/com.unixnu.piano-spotlight-index.plist` 0644 (one-shot) | on | once a boot it clears the VM-era seed's launchd disable of the Spotlight indexers and turns the per-volume indexing flag on; battery and the battery-saver's pause respected, deferred flags recorded in `spotlight-index/init.deferred` for the next AC run (section 6c) | none (a script) |
| `piano-desktop-ux` | `/usr/local/libexec/piano-desktop-ux` 0755, `/Library/LaunchDaemons/com.unixnu.piano-desktop-ux.plist` 0644 (one-shot) | on | once a boot it enables and loads the safe desktop-UX daemons and agents (Game Mode, gamepads, Stage Manager, Notification Center, Focus); they were never disabled by our policy, only unlaunched (section 6d) | none (a script) | |
| `piano-brightness-sync` | `/usr/local/libexec/piano-brightness-sync` 0755, `/Library/LaunchDaemons/com.unixnu.piano-brightness-sync.plist` 0644 | on | Native automatic brightness. Reports user moves to PianoBacklight and syncs CoreBrightness to the settled automatic level. | its CDHash |

The manifest also defines these units. It records each destination, owner, mode and build recipe.
[Userland manifest](../configs/userland.toml)

| Area | Units and defaults |
| --- | --- |
| Core Image | `piano-coreimage-compat` off. `piano-coreimage-restore` on to remove the retired legacy policy at Aqua login. |
| Camera | `piano-camera-default` on to choose the front camera while preserving an existing choice. `piano-camera-runtime` is an installed CDHash-check command. `piano-camera-grab` is staged by default and its boot job requires the camera and capture boot arguments. |
| Session | `piano-login-front` and `piano-slim-session` on. `piano-login-readiness` is the installed secure-field readiness helper. |
| Wi-Fi | `piano-wifi-controls`, `piano-wifi-supplicant`, `piano-wifi-join` and `piano-airportd-kick` on. |
| Audio | `piano-mic-probe` is an installed command in `/usr/local/libexec` (the app-level microphone check, [drivers/audio.md](drivers/audio.md) section 15). It carries a private TCC entitlement, so it runs only from the trust cache. |

Two changes to existing pieces came with this. `pianousb-shell` now exits at once (status 0) on `/dev/pianousb` when the kernel
argument `piano-usb-shell` is missing, and its job is `KeepAlive SuccessfulExit false`. Before, it retried the open every 2 s
forever. `piano-policy-agent` got a LaunchDaemon plist instead of the `launchctl submit` line. Since 2026-11-12 evening
`pianousb-shell` waits with `select()`. Its `poll()` got `POLLNVAL` from `/dev/pianousb` at once, every call, so it spun and never
read ([drivers/usb-device-debug.md](drivers/usb-device-debug.md) §6). Its host test is
`tooling/native/pianousb-shell/test_pianousb_shell.py`.

## 2. The manifest

### Historical passd policy investigation (2026-11-18)

**Confirmed from the decoded 27.3 binaries and earlier tablet samples:** Safari's synchronous Apple Pay availability query can
reach `passd` before its payment coordinator is initialized. Piano lacks the AppleKeyStore unlock contract needed by that
initialization. The handler sends to the absent coordinator without invoking its reply block. Removing the loaded service
released the sampled Safari wait. **Inferred:** persistently preventing that service from loading makes the client return false
through its XPC connection failure path. A cold Safari timing test is still required; this policy does not implement Apple Pay.

The installer runs `piano-passd-policy --install` synchronously. It prepares a private state directory owned by UID 501, then
drops privileges to that account before using its state. With `gui/501` present it records `print-disabled`'s original true,
false or absent state once, executes `launchctl disable gui/501/com.apple.passd`, verifies it, then bootouts the loaded service.
With no GUI it records PENDING; the Aqua RunAtLoad agent does the same at first login. Other UIDs exit without changing services.
Subsequent installs retain the original record. The supported launchctl override survives reboot; no Apple plist, binary,
launchd database or system volume is edited. There is no respawn denial loop.

`/private/var/db/piano-userland/passd-policy/status` must contain
`PASS disabled=true loaded=false uid=501 policy=passd1` before testing Safari. `--check` verifies the live disabled/unloaded
state. Removing the unit (including the empty-layer rollback), or turning it off in the manifest, restores the saved effective
state. An absent or false original is restored with `launchctl enable`, then the original system LaunchAgent is bootstrapped;
the absent override becomes explicit false, with the same effective enabled behavior. An originally disabled service stays
disabled. If a recorded policy cannot be restored, including when GUI 501 is absent, removal fails and the installer keeps the
whole unit and receipt for retry after login. It never reports a successful removal while leaving an untracked override.

Disabling this Apple job also disables its Wallet card management, virtual-card services and remote iPhone/Watch payment
handoff. Ordinary Safari password/address/credit-card AutoFill is a separate path and remains a tablet regression check;
Wallet virtual cards are expected to be unavailable. The policy deliberately covers only UID 501.

Host rehearsal: `python3 tooling/userland/test-passd-policy.py` exercises the real staged installer and receipt-based removal,
GUI present/absent, loaded/unloaded service, original true/false/absent override, repeated installation, non-501 login, off
profile, command failures, and deferred removal. `passd-probe.html` is a Safari test page: it requires a secure context and the
real ApplePaySession API, measures three synchronous calls, and requires false in under 1000 ms for every call. A missing API
or an exception is a failure. A separate HID click increments the page title after the calls; an outer SSH timeout and process
sample detect a stuck page without relying on a timeout scheduled on its blocked JavaScript thread. If a local file does not
expose that API, the result is an unqualified context, requiring a trusted local HTTPS fixture before the API gate can pass.

### Boot quiet policy

The system job applies on load. If UID 501's GUI domain is still absent, it
waits for the existing `piano-slim-session` Aqua notification, applies the GUI
policy, and exits. The helper accepts `--dry-run` and `--status`. Its policy
receipts live in `/private/var/db/piano-userland/boot-quiet/`.

Two loops are in the lists that both profiles apply (2026-12-01):

- `system/com.apple.fairplayd` (SYS_BROKEN). Piano has no FairPlay kernel side:
  FairPlayIOKit is not in the KC, there is no AvpFairPlay device, no FairPlay
  keystore and no activation. fairplayd exits at start, and launchd demands it
  again every 10 s for a client message that is never received (360 spawns an
  hour, each with a kernel shared-region unnest line). Once the job is disabled,
  clients fail at once instead of waiting. FairPlay does not work before or after.
- `gui/501/com.apple.mediaanalysisd` (GUI_BROKEN). With no ANE, its models run
  on the GPU path (NativeAdrenoMetal on PianoA830), and the process dies by a
  signal within seconds of every GPU session. There were 204 crash reports on
  2026-11-29, each with a ReportCrash run. Photos analysis crashes today either
  way. The label leaves the list when the GPU lane closes that crash; the receipt
  then restores the user's original state.

`gui/501/com.apple.siriactionsd` left GUI_BLOAT on 2026-12-01. It serves
`com.apple.siri.VoiceShortcuts.xpc`. Without it, the Control Center Stage Manager
control (`WindowManagerControlsExtension`) cannot serialize `StageManagerToggleIntent`
and stops in `WidgetKit/ControlAction.swift:70` at every login. That gave 2-3 crash
reports per login: 7 on 11-17/18 while the old seed trim had it off, then 62 from
11-29 to 12-01 after this policy turned it off on 11-28.

Taking a label out of a list undoes it on installed systems too. On `--apply` and
`--boot`, a receipt entry that no list names any more gets its recorded original
back (and is loaded again in a live domain), then leaves the receipt. Without a user
domain it waits for the login pass. `--dry-run` shows it as `RETIRE`, and
`--status` as `RETIRE pending`.

To retire the policy, stage the next layer with `--off piano-boot-quiet` or
remove the unit from the manifest. The installer unloads the job, reverts its
recorded effective overrides and AC Power Nap value, then retires any removed
files. A failed revert retains the helper and receipts for retry. If both user
domains are absent during rollback, retry after UID 501 logs in. For manual
rollback, disable and boot out the system job before invoking `--rollback`.

### Manifest fields

`configs/userland.toml` (format 1; its header documents every key):

- `staging = "/private/var/piano/userland"`: where the files are carried on Data.
- `[[unit]]` has `name`, `about`, `default_on`, and optionally `status = "planned"`. A planned unit may omit its files.
  A unit has at most one launchd job. A ready unit without a job is a command-line tool and is always installed.
- `[[unit.file]]` has `dest`, `owner` (default `root:wheel`), `mode`, and `build`:
  - `copy`
  - `cc`: `xcrun clang -arch arm64|arm64e -mmacosx-version-min=14.0 -O2 -Wall -Wextra -Werror`, with `cflags` and `frameworks`. The
    output is named as `dest`, because the linker's ad hoc signature names the file and so enters the CDHash.
  - `script`: a command and its `output`, with the `inputs` its stamp covers. `piano-rotated` builds through
    `tooling/k27/build-piano-rotated.sh`, which runs PianoAuto's host tests first.
  - `trust` (default true) puts a Mach-O's CDHash into the trust cache. A fat Mach-O (`arch = "arm64e+arm64"`) has no single
    CDHash: every slice's is derived from the staged file (`macho_cdhash` per slice) and cached, so a re-sign of either slice
    moves the cache's hash with it, never a carried pin from a previous line.

`stage.py` refuses each of these, and every refusal is host-tested:

- a destination outside `/Library/LaunchDaemons`, `/Library/LaunchAgents`, `/usr/local/bin`, `/usr/local/libexec`,
  `/usr/local/share/piano/wallpaper` (data files only, since 2026-11-12) and a Metal plugin bundle's files (`--gpu-bundle`);
- a mode writable by group or others;
- a job file that is not `<Label>.plist` root:wheel 0644 (launchd refuses any other);
- two jobs in one unit, or `default_on = false` without a job;
- a duplicate destination, an unknown key, a missing source;
- a job whose program the manifest does not install, or that names a `/usr/local` path the manifest does not install;
- `Disabled` written by hand in a job file;
- a build output that is not a Mach-O, or a trusted fat Mach-O whose slices are not each signed thin Mach-Os (a fat file is
  trusted per slice, never as a whole).

## 3. Staging into the seed: `tooling/userland/stage.py`

```sh
python3 tooling/userland/stage.py --plan            # the manifest, checked, as a table
python3 tooling/userland/stage.py                   # out/turnip-a830/stage/{scratch-data.img,kernel.macho.trustcache} -> out/userland/stage
python3 tooling/userland/stage.py --off piano-pmset-defaults   # one build with a unit's job off (or --on); the record says so
```

What a run does:

1. **Builds** each file. A build is skipped when its stamp is unchanged: its sources' bytes, its command, and the toolchain
   (`clang --version`, the SDK path and version, `ld -v`). The builds are reproducible anyway: verified, with `pianousb-shell`,
   `piano-torch` and `piano-rotated` built 2-4 times to byte-identical files. ld's `__objc_stubs` ordering, which
   `build-turnip-a830.sh` works around, did not show in `piano-rotated`'s four links.
2. **Checks** each launchd job against the manifest (section 2). For a unit that is off in this build, it writes its plist with
   `Disabled = true`.
3. **Renders** the staging directory: `install.sh`, `manifest.tsv` (one line per file: unit, kind, on, mode, owner, group,
   sha256, staged path, destination, label), `SHA256SUMS`, and `files/<unit>/<name>`.
4. **Trust cache**: the input trust cache plus the missing CDHashes. A full 40-module cache merges those hashes into the reproducible Piano release module. This is
   `stage-soft-metal.py`'s `trust_bundle`. CDHashes already present are not added again.
5. **Seed**: `stage-soft-metal.py`'s mechanics, imported and not changed. `build-native-image.sh`'s stamp hashes that script, so
   editing it would restage the Turnip seed, which means a new identity. The steps:
   - unpack the DBRDISK1 seed to a sparse raw file in the output directory;
   - `hdiutil attach -nomount`, then `diskutil mount` the volume named Data (no sudo: ownership is ignored, so files are stored
     as uid/gid 99 with their modes);
   - make the staging directory exactly the rendered tree (stale files are removed);
   - add the boot command;
   - unmount, detach, and pack again.
6. **The boot job**: the seed's one boot job (`stage-soft-metal.py` `BOOT_JOB`, which runs `settime.sh`) is rewritten in place,
   so it keeps its owner. `sh /private/var/piano/userland/install.sh --boot` goes right after `settime.sh`, once. Commands
   already there stay after it: a `--log-errors` loop never ends, so a command appended at the end would never run.
7. **Writes** `userland.json` (inputs, every file with its sha256 and CDHash, outputs, identities) and `stamp`.

Idempotent:

- The staging stamp covers the input seed's and trust cache's sha256, every staged file's sha256 and mode, the boot command, and
  `FORMAT`. When it is unchanged, the outputs are left byte for byte as they were, and the seed keeps its identity
  (host-tested).
- A restage always starts from the input seed. Its result has the same files, the same trust cache and the command once.
- The input seed and trust cache are only read, and `--out` over them is refused.

### Historical staging measurements (2026-11-11)

Measured on a copy of `out/turnip-a830/stage` (23:29, 12 s):

- input identity `8f3331104e03c970`, output `2b6eb91fab2d8a9f`;
- 9 files;
- 3 CDHashes added: pianousb-shell `83876bc9…`, piano-rotated `c401d51b…`, piano-torch `f386f217…`;
- trust cache 5 → 6 modules;
- the boot job: `sleep 0; sh /private/var/settime.sh; sh /private/var/piano/userland/install.sh --boot`.

The second run printed `up to date ... seed identity 2b6eb91fab2d8a9f unchanged`.

The trust cache modules:

| Fact | State | Source |
|---|---|---|
| The boot loads the payload's trust cache modules from the device tree's `chosen/memory-map` `TrustCache` range. Module 0 is static (a failure panics), module 1 the second static, the others engineering (only when the runtime allows them) | verified (source) | k27 `bsd/kern/kern_trustcache.c` `load_static_trust_cache` |
| On piano every module loads: `attempting to load 5 external trust cache modules`, `loaded external trust cache module: 0` … `4`, and never `skipping engineering trust cache module`, in 37 native boots | verified (logs) | `logs/native-runs/*/xnu-console.txt` |
| A sixth module (ours first, the Turnip module second, the OS's after) is therefore loaded the same way | inferred; needs-boot (U1) | — |

### GPU files in fresh seeds

Seed mode can place GPU bundle files at their final `/Library/GPUBundles` paths before packing. WindowServer may load Metal
before the independent boot installer runs; replacing the executable later with `install -S` leaves that process using its old
mapping. The staged and final copies share APFS extents, and `userland.json` lists these files under `seed_gpu_files`. A delta
bundle preserves omitted backend files. Other userland files still use the boot installer; live layers keep the existing rollback
behavior. The RAM image's final GPU path and trust cache must be verified together before submission.

## 3a. Background items and first login

Piano Monitor owns its menu-bar login item and the Aqua agents in its signed
`Contents/Library/LaunchAgents` directory. The system first-login job consumes
one request per account. The installer queues the factory owner and other local login
accounts at install or boot. When that account's GUI domain is ready,
the helper runs the bundle executable as the user. It registers the requested services
with Service Management and opens the menu-bar app once. Completion survives reboot.
The app's **Launch at login** toggle controls the menu-bar item independently of the agents. Apple documents the per-user registration and subsequent launches in [SMAppService.register()](https://developer.apple.com/documentation/servicemanagement/smappservice/register%28%29).

The two loose jobs end in `-loginwindow`. Rotation and the cover-aware keyboard
need their own LoginWindow instances before a user's Service Management domain exists.
The other jobs require the user's preferences, Finder, wallpaper store, or login event.
The root keyboard feature setup and other boot policies use their existing system daemons.
A script job names its executable script directly when its shebang selects the required
interpreter. The retired Core Image experiment is bundled and off by default.

The boot and live installers also retire the checksummed loose Aqua wrappers
from the final14 overlay before queuing Service Management registration. A
loaded wrapper is identified by its launchd plist path so a bundled service
with the same label can keep running. Edited wrappers remain in place and
cause the installer check to report the conflict.

For an existing installation, prepare the complete replacement from its checksummed staging copy on the host:

```sh
python3 tooling/userland/login-items/prepare.py INSTALLED-STAGING OUTPUT --installed-trust INSTALLED-TRUSTCACHE
```

For a release carried forward as an overlay, prepare the login layer from the composed
stage. Replacing `install.sh` alone leaves the old launch-agent rows in the manifest
and omits the first-login job. The prepared stage drops those rows, adds the typed
first-login and LoginWindow jobs, and uses the existing sealed Monitor bundle when
it matches the release's resources. The output manifest keeps the installed login profile.

In the transferred OUTPUT directory run `sudo sh live-apply-item.sh` or
`sudo sh live-revert-item.sh`. Both use the install lock, verify the staging identity,
and finish with the installer check. Keep the saved `userland.btm-before` directory.
Revert needs the GUI domain of each account already enrolled. It restores the prior
manifest and payloads. For the kext12 overlay it also teaches the prior installer's
path validator to accept the four released job aliases. For a packaged update the
stager adds the rebuilt Monitor CDHash to the existing release trust module when
the ESP already has 40 modules.

## 4. The seed identity and the Data store (`data-store.md`)

Every restage makes a new seed identity, because APFS writes times and transaction ids. `stage.py` prints what that means:

| The tablet's store | An ESP or RAM image with `out/userland/stage`'s seed |
|---|---|
| the installed seed's, not flattened (2026-11-14: `9bd6f902…`, 200 GiB over `linux_data`, LBA 71859642, 52430401 blocks) | **kept untouched, Data volatile**. The installer installs everything at every boot, and it is all gone at the next. `build-esp.py --replace-data <8 hex>` starts the store over from this seed and **drops the owner's Data changes** |
| flattened (self-contained) | resumed. The seed is **not read**: none of these files reach Data. Use the live update (section 7) |
| blank, `data-store-replace`, `sheng-data-reset` | a new store from this seed: everything installed at its first boot, then kept |
| RAM test images (`build-ram-images.py`: another seed → `data-persist=0`) | volatile Data with the files, the store untouched: the tablet tests of section 9 |

So **the seed path serves test images and fresh stores**. The owner's existing Data gets the userland through the live update
(section 7). That update keeps the installed seed, or comes after a flatten. `build-esp.py` and `build-ram-images.py` still
refuse `data-persist=2` for a seed of another size (`data-store.md` §8). The 64 MiB test seed prints that note.

## 5. The installer on the tablet: `install.sh`

The boot job runs `sh /private/var/piano/userland/install.sh --boot` as root, at every boot from such a seed. A live update runs
the same script with `--live`, and `--check` changes nothing.

- **Files**: a staged file whose sha256 is not the manifest's (a torn copy) is not installed, and the run fails. A file is
  replaced only when its bytes differ, by `install -S`: a new file renamed over the old one, so a running program keeps its
  pages. Owner and mode are set as the manifest says, also on an unchanged file. A missing `/usr/local/bin` or
  `/usr/local/libexec` is made root:wheel 0755.
- **Jobs**:
  - A job that is on is loaded (`launchctl bootstrap system`; agents into the console user's `gui/<uid>`) when it is not loaded.
  - A loaded job whose files changed is restarted: `kickstart -k`, or bootout and bootstrap when its plist changed. A job that
    has just become off is booted out.
  - A job that is off has `Disabled` in its plist and is never loaded by the installer.
  - With nobody logged in, an agent waits for the next login window or login. Installed before loginwindow starts, the
    login-window session takes it.
- **The owner decides**:
  - `launchctl disable system/<label>` (kept in launchd's override database on Data) makes launchd refuse the installer's
    bootstrap. The installer leaves the job off and says so.
  - `launchctl enable system/<label>` (an agent: `gui/<uid>/<label>`) turns an off job on for good. The override wins over the
    plist's `Disabled`.
  - Verified on macOS 26.6 with a test agent: a plist with `Disabled` is refused by `launchctl bootstrap` and never loaded;
    without it, it loads. The override's precedence is stock launchd behaviour, needs-boot (U9).
- **Historical job experiments (2026-11-12).** The desktop test images recorded launchd overrides in a copy of the seed,
  including an `audiomxd` override in the `quiet` image. The historical record also compares those overrides with the
  kernel's deny-exec path and its respawn retries. The installed `piano-lw-quiet` job holds `audiomxd` only at the login
  window. [Desktop bring-up](attended-desktop.md#2-changes-2026-11-12-this-branch) · [Support status](STATUS.md)
- **Removal**: `/private/var/db/piano-userland/receipt.tsv` lists what the installer put in place. A file the manifest no longer
  has is removed, its job booted out, when it is unchanged since. Anything else is left (host-tested).
- **Files it did not put there** (2026-11-12, for the system layer of `data-store.md` §9): before the installer first takes over
  a file that is in place but not in its receipt (the base seed's Metal plugin, an owner's file), whether it replaces it or adopts
  the same bytes, it copies it to `/private/var/db/piano-userland/prev/<path>`. It never replaces that copy. When the manifest drops
  the file, the copy goes back instead of the file being removed. A file whose copy cannot be made is not taken over (host-tested).
- **SIGHUP is ignored**. Through the USB root shell, a restart of `pianousb-shell` ends that shell but not the installer, and
  the receipt is written before any job is touched.
- **Lines** go to stdout, which is the kernel log with `stderr-log=1`: `fd1: pid N sh: piano-userland: ...`. They also go to
  the system log (`logger -t piano-userland`) and to `/private/var/db/piano-userland/last.txt`.

## 6. The pmset defaults (`piano-pmset-defaults`)

`policy.md` §7's timers:

- **Battery Power**: `sleep 5 displaysleep 2 hibernatemode 0 standby 0 powernap 0 tcpkeepalive 0`;
- **AC Power**: `sleep 0 displaysleep 10` (plugged in, it never sleeps).

The one-shot LaunchDaemon (`RunAtLoad`, `LaunchOnlyOnce`) runs at every boot. It returns at once once both power sources are
settled. Its state is `/private/var/db/piano-userland/pmset-defaults`.

- **Already set by the owner**: that source's dictionary in `/Library/Preferences/com.apple.PowerManagement*.plist` holds a
  `System Sleep Timer` or `Display Sleep Timer` that the script did not write. The files' sha256 after its own writes is kept.
  Such a source is never touched, then or later. That includes a change the owner makes after a partial run (host-tested).
  Verified on a Mac (macOS 26.6): powerd keeps the settings in those files, with exactly those key names per source.
- **A source pmset does not offer** is tried again at the next boot. The early RAM recipe in §9 expected the `Battery Power:`
  section to be absent. The installed daily system shows battery percentage and power state. [Support status](STATUS.md)
- **A key not listed for the source** is left out and named. Applying each key on its own means one unsupported key cannot fail
  the rest.
- The daily line arms the cover and power-key sleep policy. Suspend-to-idle, timer wake and simulated lid and power-key
  events passed in RAM qualification. The physical cover and key actions remain on the attended checklist.
  [Sleep status](STATUS.md) · [RAM qualification](results-2026-11-27.md#ram-qualification)

## 6a. Keep awake on the debug link (`piano-keepawake`, 2026-11-29)

A root LaunchDaemon (`RunAtLoad`, restarted on failure). It holds `PreventUserIdleSystemSleep` only while both conditions hold:

- **External power.** `IOPSGetProvidingPowerSourceType` answers `AC Power`. `Battery Power`, `UPS Power`, or no answer from powerd
  counts as no external power.
- **The USB debug link.** `PianoUsbNet`'s `IOLinkStatus` (the standard `IONetworkController` property) is valid and active.
  `PianoUsbNet` is the provider of the Ethernet interface that `piano-usb-net=1` publishes. The link comes up when the Mac selects
  the NCM data interface. It goes down at a disconnect, a bus reset, or when the Mac leaves the interface. A charger or a boot
  without `piano-usb-net` counts as no link.

On battery or without the link it holds nothing, so macOS's own idle sleep applies (`piano-pmset-defaults`: 5 min on battery).
`PreventUserIdleSystemSleep` only stops idle sleep. The cover, the power key and `pmset sleepnow` still put the tablet to sleep,
and the assertion has no effect in dark wake (IOPMLib.h). It never takes `PreventSystemSleep`, which keeps a requested sleep in
dark wake on AC. The daemon evaluates at start, on every IOPS power-source notification and every 10 s.

Two files change the rule. Neither is installed by the unit:

| File | Effect |
|---|---|
| `/private/var/piano/keepawake.force` | the four assertions of `caffeinate -dims`, always, on battery too (the old behaviour; `pmset sleepnow` on AC then stays in dark wake) |
| `/private/var/piano/keepawake.display` | adds `PreventUserIdleDisplaySleep` while the debug link holds, for example for a webcam-watched session |

It replaces a job installed by hand on 2026-11-17 and never in the manifest:
`/Library/LaunchDaemons/com.unixnu.piano.keepawake.plist`, running `/usr/bin/caffeinate -dims` with `RunAtLoad` and `KeepAlive`.
After its own first evaluation, so a debug session keeps an assertion throughout, the daemon retires that job once:

1. It checks that the file is that job: a regular file of at most 64 KiB whose `Label` is `com.unixnu.piano.keepawake` and whose
   program is `/usr/bin/caffeinate`. Anything else is left alone and logged.
2. It copies the file to `/private/var/db/piano-keepawake/legacy/com.unixnu.piano.keepawake.plist` and reads the copy back.
3. It runs `launchctl bootout system/com.unixnu.piano.keepawake`, then checks that `launchctl print` fails. If the job is still
   loaded, the file stays and the daemon retries every 60 s.
4. It removes the file and adds a line to `/private/var/db/piano-keepawake/legacy.txt`.

State: `/private/var/db/piano-keepawake/status` (`power=`, `usb_link=`, `mode=`, `held=`, `legacy=`), rewritten on every change.
`piano-keepawake --check` prints the inputs, the decision, the old job's state and that file, and changes nothing. Lines go to the
system log (`log show --predicate 'process == "piano-keepawake"'`). Host tests:
[`tests/run-keepawake-host.sh`](../tooling/native/piano-keepawake/tests/run-keepawake-host.sh) cover the rule for every
combination of inputs and the legacy retirement against a `launchctl` stand-in. They also run the daemon with simulated power
and link states and real IOPM assertions, checked in `pmset -g assertions`.

## 6b. Cover and power-button choices (`piano-power-settings`, 2026-11-29; host-tested, not run on the tablet)

Source `tooling/native/piano-power-settings/`; the policy is `docs/policy.md` section 13.

| Piece | What it does |
|---|---|
| `piano-power-settings --run` (root LaunchDaemon, RunAtLoad, KeepAlive, Mach service `com.unixnu.piano.power-settings`) | Reads `/Library/Preferences/com.unixnu.piano.plist` at start and when it changes (a vnode watch and the `com.unixnu.piano.power-settings.changed` notification; a once-a-minute retry only while PianoPolicy's sysctls are missing), writes `machdep.piano_policy_lid_sleep_batt`, `_lid_sleep_ac` and `_powerkey_action` when they differ, and serves PianoPolicy's display-off requests (`pmset displaysleepnow`, then `machdep.piano_policy_display_sleep_served`). A missing plist is the defaults (battery sleep, power display off, key display off); an invalid value is its key's default, logged |
| Mach service (XPC, `get` and `set KEY VALUE`) | Peers with euid 0 or in the admin group only; unknown keys, values and operations are refused with a message; `set` writes the plist atomically (other keys kept, root:wheel 0644) and applies at once. The UI never writes the plist or a sysctl |
| `piano-power-settings --check` / `--get` / `--set KEY VALUE` | read-only check of plist, effective settings, sysctls (exit 1 on a mismatch) and counters; the settings; set (root) |
| `PianoTablet.prefPane` | the settings view; `--check` of the fallback `PianoTabletSettings.app` prints the daemon's answer |

Host tests: `tooling/native/piano-power-settings/tests/run-power-settings-host.sh` (model and plist, the installed build, the daemon as a launchd
job of the test user with sysctl and pmset stand-ins: defaults, hand edits, bad values, retries, the service, a refused peer, the counter,
SIGTERM) and `pane/tests/run-pane-host.sh` (model, view against a stand-in transport, bundles, the app against a live daemon).

## 6c. Spotlight indexing on by default (`piano-spotlight-index`, 2026-12-02; host-tested, not run on the tablet yet)

Source `tooling/userland/piano-spotlight-index.sh`, job `com.unixnu.piano-spotlight-index` (LaunchDaemon, one run a boot).
The VM-era seed staging (`stage-piano.sh --disable-job`, an input artifact, not this repository) put `com.apple.metadata.mds`,
`.index` and `.scan` into the seed's launchd override database, so no indexer ever runs and `mdutil -s /` reports
"Indexing disabled." (boot-time.md section 4; the 2026-11-29 results). This unit is the first-boot undo:

1. `launchctl enable system/<label>` for the three indexer labels — this clears the seed's disable in the override database
   (a persistent write, the same mechanism the seed used, in the opposite direction; the unit never issues a `disable`), then
2. `launchctl bootstrap system <job file>` for one whose job file exists in `/System/Library/LaunchDaemons` and which launchd
   has not loaded (a missing job file is skipped with a log line), then
3. `mdutil -i on` for each of `/` and `/System/Volumes/Data` whose `mdutil -s` does not already say "Indexing enabled".

The battery saver pauses indexing on Data if it was enabled and restores it on external power (section 4.2 of policy.md).
On battery or while the saver's `spotlight.volumes` file exists, the boot unit leaves the volume flags alone.
The indexer jobs can still start. Indexing that needs initialization is recorded in
`/private/var/db/piano-userland/spotlight-index/init.deferred`. The saver can initialize Data on external power.
The index unit handles an outstanding boot-volume request on its next AC run. Its kill switch is
`/private/var/db/piano-userland/spotlight-index/off`. Use `--status` to read its state.
Host tests in `tooling/userland/test-spotlight-index.py` cover AC initialization, idempotence, battery and pause guards,
a retried `mdutil -i on` failure, a missing job file, a volume already indexing, `--status`, the kill switch, and the limits —
never a disable, never `mdutil -i off`).

The `piano-spotlight-scope` first-boot job locates the boot plist under
`/private/var/db/Spotlight-V100/CopiedVolumes/<root volume UUID>/` and the Data plist under
`/System/Volumes/Data/.Spotlight-V100/`. The boot store covers `/System/Applications`. The Data store
covers `/Applications` and owner homes. The 04:49 device 2 capture supplies both complete test fixtures.
Apply checks both plists against their captured layouts, including the volume roles, default configuration
type, and UUID-keyed store with its root path and read/write policy. It appends missing absolute paths to
each top-level `Exclusions` array. Existing privacy entries keep their order. Both original files are saved
in one snapshot under `/private/var/piano/live-backups`. A completed snapshot ends first-boot edits,
including after a manual revert.

Both captured `ConfigurationModificationVersion` strings identify the OS build. Each
`ConfigurationModificationDate` matches the corresponding store's `PolicyDate` for `mdutil`.
The `mdutil(1)` manual and Apple's Search Privacy instructions give no rule for updating those keys
on a direct edit. Apply preserves their bytes. [Apple’s Search Privacy guide](https://support.apple.com/en-ie/guide/mac-help/mchl1bb43b84/27/mac/27)

For manual use, keep `live-apply-item.sh`, `live-revert-item.sh` and `piano-spotlight-plist.pl`
together. The editor uses the system Perl and its `XML::Parser` module. Save the snapshot path on the
last line of a successful apply. On the first live run, read both arrays immediately and again after
the next mds rewrite, using `plutil -extract Exclusions json -o - "$plist"` as root for each file.
The boot array should retain `/Users`, `/Applications`, `/private/var`, `/Volumes`, `/System/Volumes/Data`,
`/private/var/ngpu` and `/private/var/piano`. Data should retain `/private/var`, `/.Spotlight-V100`
and `/.fseventsd`. Both should still include any previously private paths.

## 6d. The safe desktop-UX daemons (`piano-desktop-ux`, 2026-12-02; host-tested, not run on the tablet yet)

Source `tooling/userland/piano-desktop-ux.sh`, job `com.unixnu.piano-desktop-ux` (LaunchDaemon, one run a boot). The 2026-12-02
Apple-ecosystem audit (Gates 5/6) found that none of the five desktop-UX jobs below was ever *disabled by our policy* — the
boot-quiet buckets do not list them, `install.sh` does not turn them off, no `k27-deny-exec` default names them — they were
simply unlaunched on piano. The unit gives them the stock-Mac treatment, once per boot: `launchctl enable` (the override
database) plus `launchctl bootstrap` for a job whose job file exists and which launchd has not loaded; the GUI labels are
enabled for the account (uid 501, `PIANO_DESKTOP_UX_UID` overrides) so they load at its next login, and bootstrapped at once
only when that GUI domain already exists. A missing job file is skipped with a log line. Each entry in the unit names its
launchd label and its plist file separately (`label:plist-stem`), so enable/print address the label and bootstrap the exact
plist path even where the two differ (WindowManager; the 2026-12-02 Codex pass also moved Game Mode's agent to the gui domain
where it lives).

| Label (domain) | Plist file | What it serves |
|---|---|---|
| `com.apple.GameController.gamecontrollerd` (system) | `com.apple.GameController.gamecontrollerd.plist` | USB/BT gamepads (`GCController`); BT pads wait for Bluetooth bring-up |
| `com.apple.GamePolicyAgent` (gui/501) | `com.apple.GamePolicyAgent.plist` | Game Mode (a gui LaunchAgent, not a system daemon) |
| `com.apple.WindowManager.agent` (gui/501) | `com.apple.WindowManager.plist` | Stage Manager / Spaces (the live label and the plist file name differ) |
| `com.apple.usernoted` (gui/501) | `com.apple.usernoted.plist` | Notification Center |
| `com.apple.chronod` (gui/501) | `com.apple.chronod.plist` | Focus modes and the widgets core (owner policy keeps it on, like weatherd) |

All five are event-driven user-facing services with no idle timer of their own. The genuinely noisy, broken or useless jobs keep
their suppression, before and after: `passd` (piano-passd-policy), `mobileactivationd` (force-enabled bootout), `siriappintentsd`,
`suggestd`, `duetexpertd` and the rest of the boot-quiet buckets, `PerfPowerServices` and `xprotectd` (the desktop images'
disable list and `k27-deny-exec`), `fairplayd` and `mediaanalysisd` (2026-12-01). The boot-quiet test now pins all five labels
(and the three Spotlight indexers) in its must-keep set, so a future policy edit that plans one fails the host tests.
Kill switch: `/private/var/db/piano-userland/desktop-ux/off`; `--status` reads without changing anything. Host tests:
`tooling/userland/test-desktop-ux.py` (stub `launchctl`: the fresh run with and without a GUI session, idempotence, a missing job
file, another uid, `--status`, the kill switch, and the limits — never a disable or bootout).

## 7. Live update

The installed line has used both ESP-only and layer updates. An ESP-only update leaves the layer in place. Use the
daily rollback guidance when an update also changes Data-side files or requires new CDHashes.
[November 26 results](results-2026-11-26.md) · [Daily update and rollback](install-esp-v3.md#daily-update-and-rollback)

### 7.1 What can change without a reboot

| Fact | State | Source |
|---|---|---|
| The static and engineering trust cache modules are read once, at boot, from the payload's range in the device tree (§3) | verified (source) | `kern_trustcache.c` `load_static_trust_cache` |
| A trust cache loaded at run time must be an Image4 object (payload and manifest), validated by AppleImage4 through AMFI's `TrustCache.load`. The static, engineering and legacy types are refused at run time; the typed ones also need the caller's `com.apple.private.pmap.load-trust-cache` entitlement; no trust cache is ever unloaded (`xnu_unload_trust_cache`: not supported) | verified (source) | `load_trust_cache_with_type`, `xnu_load_trust_cache` |
| A bare module (`load_legacy_trust_cache`) is accepted only where the runtime allows legacy caches, which is bridgeOS | verified (source) | `trust_cache_runtime_init`, `XNU_HAS_LEGACY_TRUST_CACHE_LOADING` |
| `sysctl security.codesigning.trustcaches.{num_static,num_engineering,num_loadable}` count them | verified (source) | the same file |
| The kernel reports `AMFI: developer mode is force enabled on this platform` | verified (logs) | native runs |
| Ad hoc signed code outside the trust cache runs on stock macOS (every self-built tool does); natively, on this AMFI configuration | needs-boot (L1) | — |

So **no CDHash can be added to the running kernel** without an Apple-signed Image4 payload or a kernel change (the collection is
not changed here). What a live update can do:

| Change | Live (no reboot) |
|---|---|
| scripts and job files (no CDHash: the policy agent, the pmset defaults, every plist) | yes |
| a Mach-O whose CDHash the boot's trust cache already has (unchanged, or trusted ahead by an ESP) | yes |
| a Mach-O with a new CDHash | only if L1 shows untrusted ad hoc code runs. Then it runs as ordinary (non-platform) code, which is enough for these tools but not for code loaded into a platform process, such as the Metal plugin. Otherwise: **a new ESP with a trust cache that has it, and a reboot** |

The ESP step keeps the seed identity rules. The trust cache is its own payload file (`EFI/UniXNU/Payloads/kernel.macho.trustcache`).
An ESP can therefore change it and keep the **installed seed**: the same identity, so the store resumes and the owner's Data is
kept. `stage.py --live` writes exactly that trust cache: the installed one plus a module of the new CDHashes. It is a superset,
so `build-esp.py`'s missing-CDHash check (`data-store.md` §4) stays quiet. After a flatten, any seed may go with it.

### 7.2 The bundle: `stage.py --live DIR [--installed-trust FILE] [--gpu-bundle BUNDLE]`

The same build and staging tree as section 3, without a seed. `--gpu-bundle out/turnip-a830/NativeAdrenoMetal.bundle` adds the Metal
plugin as one more unit, `gpu-nativeadrenometal`: every file of the bundle at `/Library/GPUBundles/NativeAdrenoMetal.bundle/...`,
root:wheel, its Mach-Os trusted. That is the system layer of `data-store.md` §9. `live.json` records the sha256 of the trust cache it
was made against, which `build-esp.py --layer DIR` checks.

**Carried addons (`--carry STAGING`, 2026-11-29).** Some installed units are not built from `configs/userland.toml`: the Metal
plugin in its app2 layout (`gpu-nativeadrenometal`), the signed camera apps (`piano-camera-apps`), the `PianoMicNS` HAL plug-in
(`audio-pianomicns`) the v13.1 diagnostics (`piano-v131-diagnostics`) and, without `PIANO_BT_RUNTIME`, the Bluetooth runtime
(`piano-bluetooth-path1`). The manifest lists them as `addons`. A layer without them
makes `install.sh --live` remove them, since they are in its receipt but not in the new manifest. The v10 daily update did that, and
they were restored by hand. `--live` therefore refuses a manifest with `addons` unless it gets `--carry` or an explicit `--no-carry`.
`--carry` takes a copy of the installed `/private/var/piano/userland`, checks it against its `SHA256SUMS` and copies each addon's
manifest rows and staged files unchanged. `install.sh` then finds the same bytes in place and writes nothing. Any other installed unit
that the plan lacks is refused unless `--drop UNIT` names it. A plan unit with an addon's name, such as `PIANO_CAMERA_PACKAGE`'s
`piano-camera-apps`, replaces the carried rows. Carried Mach-Os keep their installed trust: their CDHashes are recorded in `live.json`
and never added. `--carry-unit UNIT` carries one more installed unit. `--exclude UNIT` leaves a manifest unit out of the build.
Host tests: `test-stage.py` part 7b.

- `DIR/staging/`;
- `DIR/userland-update.tar`: deterministic, root:wheel, time 0, the same bytes on every run (host-tested);
- `DIR/apply-update.sh`;
- `DIR/live.json`.

The trust check compares each Mach-O's CDHash with the installed ESP's trust cache. That is `--installed-trust`, or the
`inputs.trust` of the ESP record that `PIANO_INSTALLED_SEED=<record>.json` names. Each one is listed as live, or as **NOT in the
installed trust cache**. When any is new, the command also writes `DIR/kernel.macho.trustcache` and prints the `build-esp.py`
line with the installed seed.

`apply-update.sh` runs on the tablet, as root. It:

1. checks the archive's sha256 (written into the script);
2. unpacks it to `/private/var/piano/userland.new` and verifies `SHA256SUMS`;
3. verifies the current staging directory, keeps it as `userland.prev` and moves the new one into place. Reapplying the same
   verified archive keeps `userland.prev`;
4. runs `install.sh --live` under `nohup`, detached, with its log in `/private/var/db/piano-userland/live.log`.

### 7.3 Transports

- **The USB network** (`piano-usb-net=1`, `drivers/usb-device-debug.md` §14): the preferred path for files. On the Mac,
  `python3 -m http.server 8000 --bind <the Mac's address on the link>` in `out/userland/live`. After macOS has been up for two
  minutes and `configd` has taken over the link, run on the tablet
  `curl -O http://<that address>:8000/userland-update.tar -O http://<that address>:8000/apply-update.sh`. Or scp, once Remote
  Login is on. Retry an interrupted transfer and verify the archive SHA-256 before proceeding.
- **The user pipe shell** (`piano-usb-shell=1`, `pianousb-shell`, `usb-console.py --port 1`): commands. Files go through it only
  as a base64 here-document in lines under the terminal's 1024-byte line limit. `usb-console.py` has no file mode yet, so this
  is still to build (section 7.6).

### 7.4 The procedure

The commands in steps 1–3 record the original 27.0.1 layer procedure. Use the current 27.3 ESP and install references for
the installed line. The ordering still applies when the layer requires new CDHashes.
[Daily update and rollback](install-esp-v3.md#daily-update-and-rollback) · [27.3 line](k273-line.md#current-line-2026-11-27)

1. Run `python3 tooling/userland/stage.py --live out/userland/live --installed-trust <the installed ESP's trust cache>`. That is
   the pinned base's, `"$(python3 tooling/persist/base-seed.py path trust)"` (`data-store.md` §9). Add `--gpu-bundle
   out/turnip-a830/NativeAdrenoMetal.bundle` when the plugin changed.
2. If the report lists Mach-Os that are not in the installed trust cache, and L1 said untrusted code is refused:
   1. Build the ESP with `python3 tooling/persist/build-esp.py --profile daily --default macos --layer out/userland/live ...`
      (the daily profile takes the pinned base's seed; `--layer` its trust cache, which build-esp.py checks was made against
      the base's).
   2. Install it (`USING.md` §5) and reboot. The old files keep working (their modules are kept), and the new CDHashes are
      trusted from this boot on.
   3. Then go on to step 3. This order leaves no moment with an installed binary the kernel does not trust.
3. Transport (7.3), then on the tablet run `sudo sh apply-update.sh`, then `cat /private/var/db/piano-userland/live.log`, then
   `sudo sh /private/var/piano/userland/install.sh --check`.
4. Rollback: `cd /private/var/piano && sudo mv userland userland.bad && sudo mv userland.prev userland && sudo sh
   userland/install.sh --live`. Files the bad update added are removed through the receipt. If restoring a saved original
   fails its SHA-256 check, the original and its receipt stay available for recovery. The first update has no
   `userland.prev`; it is undone by the empty layer instead: `python3 tooling/userland/stage.py --manifest
   configs/userland-none.toml --live out/layer-none` on the Mac, then its two files to the tablet and `sudo sh apply-update.sh` as
   in step 3. Its install.sh takes every unit out (jobs booted out, the files it installed removed when unchanged, every file it
   had taken over put back from `/private/var/db/piano-userland/prev/`), which gives the base's Metal plugin back byte for byte
   (host-tested: `test-stage.py` part 7).

### 7.5 Historical first-install rehearsal (2026-11-12)

The early 27.0.1 profile lacked both USB transports and the installed shell. The rehearsal called for the owner to apply the
first layer from Terminal. The current daily build has the USB console, root shell and SSH over the cable. [Support status](STATUS.md)

1. Build an ESP with the installed seed, the trust cache of 7.4 step 2, and the daily profile's arguments plus
   `piano-usb-net=1`. It changes only arguments and the trust cache: the same seed, so no Data consequence. Or, without a new ESP,
   a RAM boot of the installed payload plus `piano-usb-net=1` with `PIANO_DATA_PERSIST=2` (`persistent-boot.md` §11.6).
2. After its boot, with the owner logged in, run in Terminal: `curl` the two files (7.3), then `sudo sh apply-update.sh`. The
   Mac can type the commands (`piano-input.py`, since the daily profile has `piano-usb-hid=1`). The owner types the password
   (`piano-input.py type --secret`).
3. From then on `pianousb-shell` is on Data. An ESP with `piano-usb-shell=1` gives the root shell for later updates, without
   the owner at the keyboard.

The alternative is a fresh Data from `out/userland/stage`'s seed (`build-esp.py --replace-data <installed 8 hex>`): everything is
installed at its first boot, and the owner's Data changes are lost. It is not recommended.

### 7.6 Historical transport work list (2026-11-12)

- A host step that pushes the bundle through the user pipe (`usb-console.py --port 1` with a file mode, and the here-document
  above), with a read-back of the sha256.
- A host step that runs 7.4 end to end over NCM.

## 8. Historical host-test record (2026-11-11/12)

```sh
python3 tooling/userland/test-stage.py            # 125 checks, about 2 minutes (hdiutil, the real units' builds)
python3 tooling/userland/test-stage.py --quick    # parts 1-3 (no k27 tree, no disk images): seconds
python3 package/PianoAuto/tests/run-host-tests.py # (piano-rotated's own, run by its build)
```

The parts:

1. The manifest and every refusal.
2. `install.sh` under `/bin/sh` and `/bin/dash`, on a scratch root with launchctl and logger stand-ins:
   - the first install, and a second run that touches nothing;
   - `--check` and tampering, a torn staged file;
   - a changed program (kickstart), a changed job file (bootout and bootstrap), a loaded job turned off and on again;
   - the owner's disable, an off job, nobody logged in;
   - the receipt's removals.
3. `piano-pmset-defaults.sh` with a pmset stand-in that writes powerd's settings file:
   - both sources set, in order, once;
   - a key this model lacks;
   - the battery appearing later;
   - the owner's timers first;
   - the owner's change after a partial run.
   `piano-keyboard-type.sh` with the real `defaults` (under `/tmp`): the four keys into an absent file, nothing on a second run,
   the owner's other keyboards and an owner's own type for the cover kept, a non-dictionary `keyboardtype` refused.
4. `add_trust`.
5. `cdhash` against codesign's CDHash.
6. The seed, on a 64 MiB bare APFS container image made with `hdiutil create -layout NONE -fs APFS -volname Data`, converted to
   raw and packed:
   - the files, modes and sha256s on the volume;
   - a stale file removed;
   - the boot command placed after `settime.sh` and before an endless loop;
   - `Disabled` in the off job, the trust cache, the record;
   - up to date on the second run, `--force`, `--out` refused, `--on`/`--off`;
   - `install.sh` run from the output seed's staging directory (end to end).
7. `--live`:
   - the trust report and its ESP trust cache;
   - the archive's determinism and `SHA256SUMS`;
   - `configs/userland.toml` itself: all three Mach-Os thin arm64 with CDHashes, reproducible, installed on a scratch root with
     the four daemons and the agent loaded, the still picture in `/usr/local/share/piano/wallpaper`, and `--check` clean;
   - the same with a plugin bundle over a base's plugin, then the empty layer (`configs/userland-none.toml`): every unit out,
     every job booted out, the base's plugin back byte for byte.

## 9. Historical tablet test list (2026-11-11/12, volatile RAM boots)

Build, on the Mac, from a checkout with these commits:

```sh
PIANO_GPU=2 PIANO_VMM_PRESENT=0 K273_KERNEL=<prepared kernel-k273-...-native.macho> tooling/k273/build-k273-image.sh  # KC and Turnip stage; root-layout caveat in k273-line.md §4
python3 tooling/userland/test-stage.py && python3 tooling/userland/stage.py   # out/userland/stage (prints its identity)
PIANO_SEED=out/userland/stage/scratch-data.img PIANO_TRUST=out/userland/stage/kernel.macho.trustcache PIANO_GPU=2 PIANO_VMM_PRESENT=0 \
  PIANO_RESET_AFTER=1200 PIANO_EXTRA_ARGS="panic_on_crash_disabled=1 piano-usb=2 piano-usb-hid=1 piano-usb-shell=1 piano-power=1 piano-policy=1 stderr-log=1" \
  K273_KERNEL=<prepared kernel-k273-...-native.macho> tooling/k273/build-k273-image.sh                       # image U (out/ram; 27.3 only)
tooling/native/native-loop.sh out/ram/boot-piano-macos-ram-A-bundled.img
python3 tooling/native/usb-console.py --port 1                                # the root shell, from U2 on
```

The image's seed is not the installed one, so `build-ram-images.py` gives it `data-persist=0`. Data is volatile: the files are
installed at each boot of the image and gone afterwards.

| # | Step (root shell unless said) | Pass | On failure |
|---|---|---|---|
| U1 | boot; `grep -E 'trust cache module|piano-userland' logs/native-runs/<ts>-loop/xnu-console.txt` | `attempting to load 6 external trust cache modules`, `loaded ... module: 0` to `5`; `piano-userland: /usr/local/libexec/pianousb-shell: installed ...` for the 9 files; `com.unixnu.pianousb-shell: loaded in system` (and policy-agent, pmset-defaults); `--boot done: ok` | no `piano-userland` lines: the boot job did not run it (`stderr-log=1`? `/private/var/db/piano-userland/last.txt` from the shell, if there is one); a module not loaded: report, and keep the trust cache to 5 modules |
| U2 | `usb-console.py --port 1` | `pianousb-shell: a new shell on the tablet`: the chain seed → boot job → installer → launchd → trust cache → AMFI works | no prompt: `/var/log/pianousb-shell.log`; from the GUI (HID keyboard, Terminal): `launchctl print system/com.unixnu.pianousb-shell` |
| U3 | `launchctl list \| grep com.unixnu`; `ls -l /usr/local/bin /usr/local/libexec /Library/LaunchDaemons/com.unixnu.* /Library/LaunchAgents/com.unixnu.*`; `cat /private/var/db/piano-userland/last.txt` | pianousb-shell and piano-policy-agent with a PID, piano-pmset-defaults `-  0`; every file root wheel, 755/644 | a job missing: `launchctl print system/<label>` (its last exit reason) |
| U4 | `sysctl security.codesigning.trustcaches`; `piano-torch status; echo $?`; `codesign -dv /usr/local/libexec/pianousb-shell 2>&1 \| grep CDHash` | static + engineering = 6; `piano-torch: no PianoTorch service (boot with piano-torch=2)`, status 2 (it ran); the CDHash is the record's | `Killed: 9` on piano-torch: AMFI refused it in spite of the trust cache (report the console's AMFI lines) |
| U5 | `log show --last 10m --predicate 'process == "logger"' \| grep piano-policy-agent`; `sysctl machdep.piano_policy_lpm`; `notifyutil -s com.apple.system.lowpowermode 1; notifyutil -p com.apple.system.lowpowermode; sleep 1; sysctl machdep.piano_policy_lpm`; then the same with 0 | `started (pid N)`, `Low Power Mode 0: machdep.piano_policy_lpm=0`; after the post `machdep.piano_policy_lpm: 1` and `Low Power Mode 1: ...=1`; the console's `PianoPolicy: ... profile Power Saver (Low Power Mode)` (level 1: logged only) | no `started`: the job (U3); the sysctl unchanged: the notify name's state (`notifyutil -g com.apple.system.lowpowermode`) |
| U6 | after logging in: `launchctl print gui/$(stat -f %u /dev/console)/com.unixnu.piano-rotated \| grep -E 'state\|last exit'`; `launchctl asuser $(stat -f %u /dev/console) /usr/local/libexec/piano-rotated --probe` | the agent loaded, not running, last exit 0 (inert without `piano-rotate`); `--probe` prints its level-0 line, the displays, the setter, `canChangeOrientation` and changes nothing | not loaded: the login-window race (section 5); `--probe` killed: as U4 |
| U7 | `cat /private/var/db/piano-userland/pmset-defaults`; `pmset -g custom`; the logger lines of piano-pmset-defaults | `ac applied sleep 0 displaysleep 10`; `Battery Power: not offered by pmset yet` (no `piano-power-ps=1`); AC Power shows sleep 0, displaysleep 10 | `skipped ... the owner's ...` on a fresh volatile Data: powerd wrote timers by itself; note which keys (`plutil -p /Library/Preferences/com.apple.PowerManagement*.plist`) |
| U8 | `sh /private/var/piano/userland/install.sh --live`; `... --check; echo $?`; `cd /private/var/piano/userland && shasum -a 256 -c -s SHA256SUMS; echo $?` | `--live done: ok (changed:)`; `--check` status 0; SHA256SUMS 0 | a difference: the line names the file |
| U9 | `launchctl disable system/com.unixnu.piano-policy-agent; launchctl bootout system/com.unixnu.piano-policy-agent; sh .../install.sh --live`, then `launchctl enable ...` and `install.sh --live` again | `turned off by the owner (launchctl disable): left off`, then `loaded in system` | — |
| U10 | (before the pmset defaults go to the daily profile) `pmset displaysleepnow`; 5 s; `python3 tooling/native/piano-input.py key shift` from the Mac | the panel goes dark and comes back with the login window or the desktop | it stays dark: keep the unit off for the daily profile (`stage.py --off piano-pmset-defaults`) and file it against NativeGopDisplay (`drivers/backlight.md` §5) |

Image L: the same build with `piano-usb-net=1` added to `PIANO_EXTRA_ARGS`, once U passed and the NCM link of
`usb-device-debug.md` §14.5 is up (Internet Sharing, or self-assigned addresses).

| # | Step | Pass | On failure |
|---|---|---|---|
| L1 | Mac: `printf 'int main(void){return 42;}\n' \| xcrun clang -arch arm64 -mmacosx-version-min=14.0 -x c - -o out/userland/adhoc-probe` and serve `out/userland`; tablet: `curl -o /private/tmp/adhoc-probe http://<mac>:8000/adhoc-probe && chmod 755 /private/tmp/adhoc-probe && /private/tmp/adhoc-probe; echo $?` | **42**: untrusted ad hoc code runs. Live updates of these tools need no ESP step (section 7.1). Write the result into this page | `Killed: 9`: they need the ESP step (7.4 step 2); keep that order |
| L2 | Mac: `stage.py --off piano-pmset-defaults --live out/userland/live --installed-trust out/userland/stage/kernel.macho.trustcache`, serve `out/userland/live`; tablet: `cd /private/tmp && curl -O .../userland-update.tar -O .../apply-update.sh && sh apply-update.sh; sleep 5; cat /private/var/db/piano-userland/live.log; sh /private/var/piano/userland/install.sh --check` | the report says every CDHash is live (this image's trust cache has them); `com.unixnu.piano-pmset-defaults: off now: booted out of system`; `--live done: ok`; `--check` status 0 | `not the archive this script was made for`: the transfer (compare `shasum -a 256`) |
| L3 | rollback (7.4 step 4) | `userland.prev` back in place, `com.unixnu.piano-pmset-defaults: loaded in system` | — |

Then the owner's system: section 7.5, with the owner present.

## 10. Historical design risks (2026-11-11/12)

1. **The boot job is the only root hook on a seed.** If a seed's boot job is not the expected shape, `stage.py` refuses: it does
   not write a new plist, which would be uid 99 and refused by launchd. The installer runs after `settime.sh`, before any later
   boot-job command.
2. **A new seed identity per staging run**: a daily ESP built from `out/userland/stage` would run the owner's Data volatile (or,
   with `--replace-data`, drop it). Section 4; `stage.py` prints it, and `build-esp.py` prints its own loud note. Use 7.5 for the
   owner's system.
3. **Trust cache module 0 is ours.** A malformed module 0 panics the boot, a risk the GPU staging already carries. `trust_bundle`
   sorts and formats it the same way, and U1 checks the sixth module loads.
4. **Platform binaries.** Our three Mach-Os are in the trust cache, so the kernel treats them as platform code. They link only
   system frameworks. A future unit that loads a non-system library would be refused by library validation.
5. **Disabled and the override database**: stock launchd semantics, verified for `Disabled` on macOS 26.6, the override's
   precedence needs-boot (U9).
6. **pmset**:
   - "Set by the owner" is inferred from powerd's settings file. If powerd writes timers by itself on a fresh Data, the defaults
     are skipped, which is conservative (U7 shows it).
   - The 2-minute display sleep on battery acts once a battery is published (`piano-power-ps=1`). Display wake natively is U10.
7. **Agents and the login window**: an agent installed after loginwindow started reaches only the next login window or login.
   The installer runs early in the boot job, which in the native boots starts well before WindowServer, so this is a corner case.
8. **The live path has no host step for the user pipe yet** (7.6). Its first use on the owner's system needs the owner's password
   (7.5).
9. **The planned `piano-wifi`** can be staged once its source and file entry are added and `status = "planned"` is removed.

## 11. Files

- `configs/userland.toml`;
- `tooling/userland/stage.py`, `install.sh`, `piano-pmset-defaults.sh`, `com.unixnu.piano-pmset-defaults.plist`,
  `piano-keyboard-type.sh`, `com.unixnu.piano-keyboard-type.plist`, `test-stage.py`;
- `tooling/native/piano-policy-agent/com.unixnu.piano-policy-agent.plist`;
- `tooling/native/pianousb-shell/pianousb-shell.c` (the boot-argument check), `com.unixnu.pianousb-shell.plist`;
- for test seeds, outside the manifest: `tooling/k27/stage-boot-run.py` (a copy of a staged seed with `--file`, `--boot-run` and
  `--disable-job` added; the trust cache unchanged) and `tooling/k27/cpu-reports.sh` (the CPU-resource reports and the busiest
  processes to the console, `power.md` §6.5).

The outputs are `out/userland/{build,stage,live}` (ignored).

### Camera approval in volatile test seeds

With `PAD_USERLAND=1` and `PIANO_CAMERA_PACKAGE` selecting a final verified package
from the current worktree, `PIANO_CAMERA_APPROVAL` can select a private directory
captured immediately after genuine system-extension approval. This opt-in needs
`sysext-db.xml`, `sysext-staged-tree.txt`, `sysext-changed-files.txt`,
`sysext-marker.txt` and `sysext-before.txt`; incomplete or unfamiliar state is
refused. The complete database and signed staged bundle are seeded together,
with hash/version/UUID fields derived from the final signed package. The origin
apps are also present before daemon startup. Host staging persists and reads
back root:wheel ownership on the copied APFS seed using noninteractive sudo.

The database is not managed by the live userland installer; this option is
refused for `--live`. It preserves B-TC signing and the existing CSR policy.
Camera TCC consent remains a separate interactive step. A successful host audit
is not evidence that the provider started on a tablet boot.

Run `python3 tooling/camera/extension/test-bake-sysext.py` for synthetic contract
checks. With `--capture CAPTURE --package PACKAGE --record AUDIT`, the same check
verifies the genuine capture against the final signatures and records every
preserved and derived field. `piano-camera-runtime PID EXPECTED_CDHASH` reads
`CS_OPS_CDHASH` from the live extension process, independently of disk codesign
metadata.
