# BTM1: boot background-item notifications on macOS 27.3

Analysis date: 2026-11-27. Target: macOS 27.3 (`26C5035r`). Repository baseline: `5b2f22fac`.
This is host-only analysis. The installed `v13.1y12u` production plists are unchanged. Fix image **HOLD**.
OWNER-1037 keeps GitHub pushes on hold until **2026-11-30 10:37 SGT**; this branch is local only.

The verified source cause is independent legacy launchd registrations without a common owning app,
including two Core Image jobs that name the same executable. Re-announcement requires new/lost or
changed BTM state; merely starting an unchanged job each boot is **not** sufficient. The exact reason
the installed production image repeats its banners is **unknown** without its saved records and logs.
There is no supported plist key or public BTM-store pre-seed interface that silently approves arbitrary
unmanaged helpers. The supported design is a stable app identity, ordinary approval, and persistent
BTM state; managed approval additionally requires real MDM enrollment.

## Scope and evidence boundary

The reported boot notifications name `piano-rotated`, `piano-passd-policy`,
`piano-coreimage-compat` twice, `piano-camera-default`, `piano-login-front`, and other helpers.
This pass reads repository sources and local Apple 27.3 artifacts. It does not contact or lock the tablet,
run deployment scripts, change SIP/CSR/TCC/AMFI, edit an installed job, or seed a BTM database.
Apple binaries and disassembly remain outside the repository.

`ours-OK` means the repository already meets the named condition, `ours-missing` means a concrete
repository requirement is absent, and `unknown` means target runtime evidence or additional analysis is needed.
These labels do not claim a successful tablet boot test.

## Complete launch-job inventory

Discovery starts with `rg -l 'LaunchDaemons|LaunchAgents' tooling/ package/ configs/`, then parses **every**
`*.plist` in those three trees for a `Label`. The second step matters: several camera and login plists
have no literal installation-directory string. Cross-check against every job destination in
[configs/userland.toml](../../configs/userland.toml) finds **21 manifest jobs: 7 agents and 14 daemons**,
plus **one opt-in Bluetooth daemon**. No duplicate source labels or manifest job destinations exist.
App, extension, driver, and probe `Info.plist` files are not launchd jobs.

All 22 manifest jobs live under `/Library/LaunchAgents` or `/Library/LaunchDaemons`, outside an app bundle.
None supplies `AssociatedBundleIdentifiers` or `BundleProgram`; their `Label` is a service name, not an app
`CFBundleIdentifier`. Mach-O helpers use the linker's ad-hoc signature; scripts have no developer Team ID.
The common BTM exposure is legacy job discovery/registration, followed by notification eligibility for
new or changed records. `RunAtLoad`, `KeepAlive`, `LaunchOnlyOnce`, early exit behind a boot argument,
and a user disabling execution do not supply an app identity or notification approval.

The raw argv below is read from each source plist. **W** means
[stage.py:btm_stable](../../tooling/userland/stage.py) rewrites it to
`/bin/sh -c 'exec "$0" "$@"' PROGRAM ARG...` because the program belongs to the manifest.
**S** means the source already starts `/bin/sh SCRIPT`; **N** means a native system executable.
These are effective staging rules, not a readback of production files. All jobs are default-on except the
retired Core Image compatibility agent, which is still installed with `Disabled = true`.

| Repository source plist | Installed plist | Exact Label | Source ProgramArguments | Staging / default |
|---|---|---|---|---|
| [tooling/camera/extension/com.unixnu.piano-coreimage-compat.plist](../../tooling/native/piano-monitor-app/LaunchAgents/com.unixnu.piano-coreimage-compat.plist) | `/Library/LaunchAgents/com.unixnu.piano-coreimage-compat.plist` | `com.unixnu.piano-coreimage-compat` | `/usr/local/bin/piano-coreimage-compat --apply` | W; off / Disabled |
| [tooling/camera/extension/com.unixnu.piano-coreimage-restore.plist](../../tooling/native/piano-monitor-app/LaunchAgents/com.unixnu.piano-coreimage-restore.plist) | `/Library/LaunchAgents/com.unixnu.piano-coreimage-restore.plist` | `com.unixnu.piano-coreimage-restore` | `/usr/local/bin/piano-coreimage-compat --remove` | W; on |
| [tooling/camera/extension/com.unixnu.piano-camera-default.plist](../../tooling/native/piano-monitor-app/LaunchAgents/com.unixnu.piano-camera-default.plist) | `/Library/LaunchAgents/com.unixnu.piano-camera-default.plist` | `com.unixnu.piano-camera-default` | `/usr/local/bin/piano-camera-default --apply` | W; on |
| [tooling/userland/com.unixnu.piano-passd-policy.plist](../../tooling/native/piano-monitor-app/LaunchAgents/com.unixnu.piano-passd-policy.plist) | `/Library/LaunchAgents/com.unixnu.piano-passd-policy.plist` | `com.unixnu.piano-passd-policy` | `/usr/local/libexec/piano-passd-policy --apply` | W; on |
| [tooling/native/pianousb-shell/com.unixnu.pianousb-shell.plist](../../tooling/native/pianousb-shell/com.unixnu.pianousb-shell.plist) | `/Library/LaunchDaemons/com.unixnu.pianousb-shell.plist` | `com.unixnu.pianousb-shell` | `/usr/local/libexec/pianousb-shell /dev/pianousb /bin/zsh` | W; on |
| [tooling/native/piano-lw-quiet/com.unixnu.piano-lw-quiet.plist](../../tooling/native/piano-lw-quiet/com.unixnu.piano-lw-quiet.plist) | `/Library/LaunchDaemons/com.unixnu.piano-lw-quiet.plist` | `com.unixnu.piano-lw-quiet` | `/bin/sh /usr/local/libexec/piano-lw-quiet` | S; on |
| [tooling/native/piano-usbnet-address/com.unixnu.piano-usbnet-address.plist](../../tooling/native/piano-usbnet-address/com.unixnu.piano-usbnet-address.plist) | `/Library/LaunchDaemons/com.unixnu.piano-usbnet-address.plist` | `com.unixnu.piano-usbnet-address` | `/bin/sh /usr/local/libexec/piano-usbnet-address` | S; on |
| [tooling/native/piano-data-concurrent/com.unixnu.piano-data-concurrent.plist](../../tooling/native/piano-data-concurrent/com.unixnu.piano-data-concurrent.plist) | `/Library/LaunchDaemons/com.unixnu.piano-data-concurrent.plist` | `com.unixnu.piano-data-concurrent` | `/bin/sh /usr/local/libexec/piano-data-concurrent` | S; on |
| [tooling/native/piano-policy-agent/com.unixnu.piano-policy-agent.plist](../../tooling/native/piano-policy-agent/com.unixnu.piano-policy-agent.plist) | `/Library/LaunchDaemons/com.unixnu.piano-policy-agent.plist` | `com.unixnu.piano-policy-agent` | `/bin/sh /usr/local/libexec/piano-policy-agent` | S; on |
| [tooling/native/piano-policy-agent/com.unixnu.piano-slim-session.plist](../../tooling/native/piano-monitor-app/LaunchAgents/com.unixnu.piano-slim-session.plist) | `/Library/LaunchAgents/com.unixnu.piano-slim-session.plist` | `com.unixnu.piano-slim-session` | `/usr/bin/notifyutil -p com.unixnu.piano.slim.session` | N; on |
| [package/PianoAuto/daemon/com.unixnu.piano-rotated.plist](../../package/PianoAuto/daemon/com.unixnu.piano-rotated.plist) | `/Library/LaunchAgents/com.unixnu.piano-rotated.plist` | `com.unixnu.piano-rotated` | `/usr/local/libexec/piano-rotated` | W; on |
| [tooling/native/piano-camera-grab/com.unixnu.piano-camera-grab.plist](../../tooling/native/piano-camera-grab/com.unixnu.piano-camera-grab.plist) | `/Library/LaunchDaemons/com.unixnu.piano-camera-grab.plist` | `com.unixnu.piano-camera-grab` | `/usr/local/bin/piano-camera-grab --boot` | W; on |
| [tooling/userland/com.unixnu.piano-pmset-defaults.plist](../../tooling/userland/com.unixnu.piano-pmset-defaults.plist) | `/Library/LaunchDaemons/com.unixnu.piano-pmset-defaults.plist` | `com.unixnu.piano-pmset-defaults` | `/bin/sh /usr/local/libexec/piano-pmset-defaults` | S; on |
| [tooling/native/piano-keepawake/com.unixnu.piano-keepawake.plist](../../tooling/native/piano-keepawake/com.unixnu.piano-keepawake.plist) | `/Library/LaunchDaemons/com.unixnu.piano-keepawake.plist` | `com.unixnu.piano-keepawake` | `/usr/local/libexec/piano-keepawake --run` | W; on |
| [tooling/userland/com.unixnu.piano-keyboard-type.plist](../../tooling/userland/com.unixnu.piano-keyboard-type.plist) | `/Library/LaunchDaemons/com.unixnu.piano-keyboard-type.plist` | `com.unixnu.piano-keyboard-type` | `/bin/sh /usr/local/libexec/piano-keyboard-type` | S; on |
| [tooling/userland/piano-login-front/com.unixnu.piano-login-front.plist](../../tooling/native/piano-monitor-app/LaunchAgents/com.unixnu.piano-login-front.plist) | `/Library/LaunchAgents/com.unixnu.piano-login-front.plist` | `com.unixnu.piano-login-front` | `/usr/local/libexec/piano-login-front` | W; on |
| [tooling/userland/com.unixnu.piano-still-wallpaper.plist](../../tooling/userland/com.unixnu.piano-still-wallpaper.plist) | `/Library/LaunchDaemons/com.unixnu.piano-still-wallpaper.plist` | `com.unixnu.piano-still-wallpaper` | `/bin/sh /usr/local/libexec/piano-still-wallpaper` | S; on |
| [tooling/native/piano-wifi-controls/com.unixnu.piano-wifi-controls.plist](../../tooling/native/piano-wifi-controls/com.unixnu.piano-wifi-controls.plist) | `/Library/LaunchDaemons/com.unixnu.piano-wifi-controls.plist` | `com.unixnu.piano-wifi-controls` | `/usr/local/libexec/piano-wifi-controls` | W; on |
| [tooling/native/piano-brightness-sync/com.unixnu.piano-brightness-sync.plist](../../tooling/native/piano-brightness-sync/com.unixnu.piano-brightness-sync.plist) | `/Library/LaunchDaemons/com.unixnu.piano-brightness-sync.plist` | `com.unixnu.piano-brightness-sync` | `/usr/local/libexec/piano-brightness-sync --run` | W; on |
| [tooling/native/piano-wifi-supplicant/com.unixnu.piano-wifi-supplicant.plist](../../tooling/native/piano-wifi-supplicant/com.unixnu.piano-wifi-supplicant.plist) | `/Library/LaunchDaemons/com.unixnu.piano-wifi-supplicant.plist` | `com.unixnu.piano-wifi-supplicant` | `/usr/local/libexec/piano-wifi-supplicant` | W; on |
| [tooling/native/piano-wifi-join/com.unixnu.piano-wifi-join.plist](../../tooling/native/piano-wifi-join/com.unixnu.piano-wifi-join.plist) | `/Library/LaunchDaemons/com.unixnu.piano-wifi-join.plist` | `com.unixnu.piano-wifi-join` | `/usr/local/libexec/piano-wifi-join` | W; on |
| [tooling/userland/piano-airportd-kick/com.unixnu.piano-airportd-kick.plist](../../tooling/userland/piano-airportd-kick/com.unixnu.piano-airportd-kick.plist) | `/Library/LaunchDaemons/com.unixnu.piano-airportd-kick.plist` | `com.unixnu.piano-airportd-kick` | `/bin/sh /usr/local/libexec/piano-airportd-kick` | S; on |

The optional [Bluetooth source plist](../../tooling/native/piano-bluetooth/com.unixnu.piano-bluetooth-path1.plist)
has label `com.unixnu.piano-bluetooth-path1`, destination
`/Library/LaunchDaemons/com.unixnu.piano-bluetooth-path1.plist`, and argv
`/usr/local/libexec/piano-bluetooth-start`. `stage.py:add_bluetooth_runtime` adds it only with a verified
external `PIANO_BT_RUNTIME` package and pins its bytes, so **no W rewrite** applies. It is another legacy
daemon if included; preserving its signature report is not managed BTM approval.

The inherited seed job is `/Library/LaunchDaemons/org.droidvm.run.0.plist`.
[stage-soft-metal.py:BOOT_JOB / set_boot_commands](../../tooling/k27/stage-soft-metal.py),
[stage-boot-run.py:append_boot_commands](../../tooling/k27/stage-boot-run.py), and
[stage.py:add_boot_command](../../tooling/userland/stage.py) reuse it with `/bin/sh -c` and
`sh /private/var/settime.sh` plus staging/install commands. Its complete seed plist and actual Label are
**unknown** in this checkout; the basename alone is not proof of the Label. It is a potential additional
legacy daemon, not another copy of a Piano manifest job.

[install-piano-rotated.sh](../../package/PianoAuto/daemon/install-piano-rotated.sh) is an alternative installer
of the same rotated source into `/Library/LaunchAgents`; the directory named `daemon` in the repository
does **not** make it a LaunchDaemon. Scripts referencing Apple's system jobs (for example bootstrapping
Apple Bluetooth services) do not create additional Piano plists. A disabled override or a `launchctl`
reference is not an additional staged job.

### Why piano-coreimage-compat appears twice

The exact repository collision is **two different LaunchAgent labels sharing one helper executable**:

| Label | Plist / operation | Executable |
|---|---|---|
| `com.unixnu.piano-coreimage-compat` | `/Library/LaunchAgents/com.unixnu.piano-coreimage-compat.plist`; `--apply`; default off | `/usr/local/bin/piano-coreimage-compat` |
| `com.unixnu.piano-coreimage-restore` | `/Library/LaunchAgents/com.unixnu.piano-coreimage-restore.plist`; `--remove`; default on | `/usr/local/bin/piano-coreimage-compat` |

There is **no** Core Image LaunchDaemon or duplicate Label in the staged source inventory. The second
job intentionally restores the retired policy, as the manifest and [camera documentation](camera.md)
explain. Without app attribution, executable-based display naming can render both records as
`piano-coreimage-compat`. Disabling the first job is not the same as removing its installed plist or
its historical BTM record. After the current W rewrite, the launch executable is `/bin/sh` for both;
the old executable name in a notification can describe an older record/image. Target record UUIDs,
notified flags, installed bytes, and notification payloads have not been read, so matching these two
source records to the two observed banners remains a runtime confirmation gate.

## Apple 27.3 evidence and reproducibility

The local IPSW `BuildManifest.plist` and extracted `System/Library/CoreServices/SystemVersion.plist`
both say `ProductVersion = 27.3`, `ProductBuildVersion = 26C5035r`. The decoded cache reports macOS
27.3, 4,142 images, 81 subcaches, UUID `8B1E17C6-72D6-3017-91A4-916022E3612E`;
its existing `DYLD-DECODED` marker reports zero bad decodes. The older partial `root/` pull contains
only unrelated launchers, and `binaries.tar` is truncated: neither supplies the daemon used here.

| Apple artifact read | Identity / scope |
|---|---|
| Decoded cache `BackgroundTaskManagement.framework/Versions/A/BackgroundTaskManagement` | version 104; UUID `AC10EC9C-21C9-3F9B-A59C-70F0F9B86F9A` |
| Decoded cache `ServiceManagement.framework/Versions/A/ServiceManagement` | version `3298.60.14`; UUID `4B662B6A-C1B9-3A36-9904-62CF970F7D74` |
| OS image `System/Library/PrivateFrameworks/BackgroundTaskManagement.framework/Versions/A/Resources/backgroundtaskmanagementd` | arm64e UUID `A9E58887-8627-3DFF-B266-D0D5BEF88C0D`; universal-file SHA-256 `7e294913c2c1aa843c49b0768c14fdf7e783705b840fb066131aa41e840dd21a` |
| OS image `System/Library/PrivateFrameworks/BackgroundTaskManagement.framework/Support/BackgroundTaskManagementAgent.app/Contents/MacOS/BackgroundTaskManagementAgent` | arm64e UUID `4D7B7C7C-566E-30C7-ACBD-F673BC921C38`; universal-file SHA-256 `4d81d736855987de7e334dbf50f78c29844bfac17f733111d0a600d166b15f34` |
| OS image `usr/share/man/man5/launchd.plist.5`, BTM feature flags, BTM launch plist and `/sbin/launchd` | read-only supporting checks; no execution of extracted Apple programs |

The OS image `~/ExtSSD-mirror/k273/26C5035r/141-22233-021.dmg` is already decoded APFS.
`~/bin/7zz` 26.03 reads it as APFS, despite warning that its `.dmg` name is not a DMG container.
It extracted the selected files successfully; they are nonempty Mach-O/plist/man files and needed no
resource-fork reconstruction. Extraction, symbol caches and disassembly went only to a task directory
under `/private/tmp`, never the repository or the source artifact directories. Analysis selected
**arm64e** explicitly from the three-slice executables. All addresses below are **unslid virtual addresses**.

Reproduce with the local tools, without mounting or modifying the source images:

```sh
BTM_DSC=~/ExtSSD-mirror/scratch/k273-userspace/dyld/dyld_shared_cache_arm64e
BTM_OS=~/ExtSSD-mirror/k273/26C5035r/141-22233-021.dmg
BTM_WORK=$(mktemp -d /private/tmp/btm1-analysis.XXXXXX)
~/bin/ipsw dyld info "$BTM_DSC"
~/bin/ipsw dyld macho "$BTM_DSC" BackgroundTaskManagement -n
~/bin/ipsw dyld macho "$BTM_DSC" ServiceManagement -n
~/bin/7zz x -y -o"$BTM_WORK/os" "$BTM_OS" \
  'System/Library/CoreServices/SystemVersion.plist' \
  'System/Library/PrivateFrameworks/BackgroundTaskManagement.framework/Versions/A/Resources/backgroundtaskmanagementd' \
  'System/Library/PrivateFrameworks/BackgroundTaskManagement.framework/Support/BackgroundTaskManagementAgent.app/Contents/MacOS/BackgroundTaskManagementAgent' \
  'usr/share/man/man5/launchd.plist.5'
BTM_DAEMON="$BTM_WORK/os/System/Library/PrivateFrameworks/BackgroundTaskManagement.framework/Versions/A/Resources/backgroundtaskmanagementd"
~/bin/ipsw macho info "$BTM_DAEMON" --arch arm64e -o
~/bin/ipsw macho disass "$BTM_DAEMON" --arch arm64e \
  --cache "$BTM_WORK/daemon.a2s" > "$BTM_WORK/daemon.dis.txt"
~/bin/ipsw dyld disass "$BTM_DSC" --image BackgroundTaskManagement \
  --cache "$BTM_WORK/dyld.a2s" > "$BTM_WORK/framework.dis.txt"
```

These commands inspect binaries; they do not invoke the daemon, `sfltool`, launchd registration,
the installer, or a tablet transport. Do not omit `--cache`: disassembly tools can otherwise create
their address cache beside the input, contrary to the read-only source boundary.

## Verified registration and notification decision path

### Legacy registration, identity and change detection

The cache's `BTMRegistrar` client and the daemon's `BTMManagerService`/`Registrar` implement registration.
`-[BTMManagerService registerLaunchItemWithAuditToken:parentURL:type:relativeURL:configuration:uid:reply:]`
starts at `0x10000457c`; `-[Registrar registerLaunchItem:withBundleURL:type:relativeURL:configuration:uid:]`
at `0x10000cdc4` calls the internal registrar with notification requested. The effective-disposition
lookup can also register an item. This is launchd/service registration bookkeeping, not a requirement
that the helper run for a minimum duration.

`_BTMItemIdentifierWithRegistrationInfo` (`0x1b7f7a244`) composes legacy agent/daemon identity from
type and configuration Label (or a URL fallback), within the selected UID record set. It does **not**
deduplicate two different Labels merely because they use the same executable. That explains the
compat/restore collision and why LoginWindow/Aqua execution of rotated alone is not proof of two jobs.

`-[Registrar _registerLaunchItem:withBundleURL:type:relativeURL:configuration:shouldNotify:uid:]`
(`0x10000b688`) finds the existing item, checks type compatibility, then handles legacy updates:

1. At `0x10000b854`, compare plist modification date, executable modification date, and item URL.
   If they match, retain the existing item; a reboot alone does not create a replacement.
2. At `0x10000b894`, a changed legacy job is reconstructed. If old and new non-null lightweight code
   requirements (LWCRs) match, the branch beginning `0x10000b924` updates metadata on the existing item,
   including its container. It preserves the existing notification/approval state rather than always
   replacing the record.
3. Otherwise, with an executable present, the `0x10000c2f4` branch preserves the old allowed state,
   removes the old item, adds the reconstructed item, and schedules notification when requested.
   Missing-executable handling can retain an existing record instead.
4. A previously unseen legacy job takes the construction/add/schedule path at `0x10000be20`.
   The framework's legacy constructor (`0x1b7f748f0`) sets the initial disposition to `3`
   (enabled/allowed, without notified), then the store applies management and container rules.

The framework records the configuration SHA-256, argv, executable path, code identity and dates in
`-[BTMItem setPropertiesWithBTMConfig:]` (`0x1b7f762d8`). The two filesystem-date comparison methods
are at `0x1b7f797e8` and `0x1b7f798b8`. **The inspected legacy-update gate compares dates and URL;
the mere presence of a stored SHA-256 does not prove that this gate compares file contents.**

### Attribution, signatures and plist keys

The framework legacy constructor calls `_ItemNameForLaunchdPlist` (`0x1b7f6b7b0`): it considers an
enclosing app and falls back to the executable basename, then Label. Its configuration processing
uses `BTMCodeSignInfo`, associated identifiers and Apple's curated attribution resources.
`-[BTMCodeSignInfo isSystemApp]` (`0x1b7f70c8c`) checks a signing identifier beginning `com.apple.`
**and** validates the Apple anchor requirement; a lookalike Label or identifier is insufficient.

The 27.3 `launchd.plist(5)` documents `AssociatedBundleIdentifiers` as a string or string array for
Login Items attribution. It documents `BundleProgram` as a bundle-relative executable path supported
only for plists installed with `SMAppService`. A made-up `BundleIdentifier` key in a legacy launchd
plist is not either mechanism. `CFBundleIdentifier` belongs to the app's `Info.plist`; the executable's
signing identifier and certificate Team ID are separate attributes.

For legacy association, Apple requires a Launch Services-known owning app and matching Team IDs on
that app and the **actual Program/ProgramArguments executable**. Merely adding identifiers to the
current ad-hoc helpers cannot establish that identity. Keeping the W launcher would make `/bin/sh`
the executable used for those checks; Apple's shell cannot be represented as our team-signed helper.
Association provides a meaningful owner, not a silent-consent flag.
[Apple helper migration and attribution requirements](https://developer.apple.com/documentation/servicemanagement/updating-helper-executables-from-earlier-versions-of-macos)

### Notification state and the exact banner title

`-[DaemonNotificationManager shouldNotifyUpdatingItem:uid:forApproval:]` (`0x10001bacc`) checks type,
rate limits, internal preferences, migration state, management, the item's notified state, and its
container's notified/aggregate-notified state. With no container or an Unknown Developer container,
it uses the individual item's notified state (`0x10001be90` onward); one unknown helper does not
provide a useful common approved app identity for every other helper. With an attributed container,
container state can suppress redundant advisories. Approval and advisory calls take different branches.

`postCoalescedNotificationForItemWithIdentifier:uid:` (`0x10001e3ec`) walks the family and can fall back
to per-item advisories for unknown-developer records. `setNotifiedFlagOnItems:uid:` (`0x10001df18`)
persists notification state through record updates. The daemon calls the per-user notification agent
over XPC. The agent's `NotificationManager` advisory-title methods contain the localization key for
**App Background Activity** (for example `getAdvisoryTitle:body:forContainer:`, `0x10000e854`). Thus the
reported wording is consistent with ordinary legacy-item advisories; it is not evidence that TCC,
camera permission, or the newer app-keeps-running-after-quit approval is failing.

### /Library versus /System/Library

Our job paths are all in the documented third-party legacy locations under `/Library`; no Piano
manifest job uses `/System/Library/LaunchAgents` or `/System/Library/LaunchDaemons`.
The daemon's internal legacy registration function above has **no blanket `/System/Library/Launch*`
prefix early return**. Explicit `/System/Library` exclusions are verified in the separate
`checkTasksAllowedInBackground:forAppURL:...` path (`0x10000df2c`) and background-app-refresh path
(`0x10000e538`); these examine **app URLs**, not arbitrary legacy plist locations.

Apple launchd also recognizes system roots and trusted services: the extracted `/sbin/launchd`
classifies paths under `/System/Library/<directory>` at `0x1000544a4` and has separate BTM handling
for untrusted services. This pass does not establish every caller-side system-job exemption:
the universal claim that BTM ignores every file under `/System/Library/Launch*` is **unknown**,
and does not follow from the two app-URL exclusions. Moving our files there is not an Apple-supported
third-party installation design and would cross the protected-system boundary. Neither a `com.apple.`
name, `ProcessType = Background`, nor the shell rewrite grants Apple system-app identity.

## BTM store on this build: schema 18, private keyed archives

`+[BTMStore currentSchemaVersion]` (`0x10001f2d8`) delegates to
`-[ServiceDefaults databaseSchemaVersion]` (`0x10002e3a4`), which returns **`0x12` = 18**.
Do not infer the current version from the surviving `BTMStoreV16` class or `newV17StoreFromV16...`
method names: those are migration support. The upgrader also has a version-17-specific branch.

`ServiceDefaults.defaultStoreDirectory` (`0x10002e260`) supplies
`/var/db/com.apple.backgroundtaskmanagement`. `BTMStore` generates these names:

- Global metadata: `BackgroundItems-v18.btm` (`storeNameForDatabaseVersion:`, `0x10001f31c`).
- Separate user stores: `BackgroundItems-v18-<userIdentifier>.btm`
  (`userStoreNameForDatabaseVersion:userIdentifier:`, `0x10001f350`). The identifier is not assumed to
  be the numeric login UID; the store maintains a user-identity/UID mapping and a global record set.

The global encoder (`_encodeRootDataWithError:`, `0x100020484`) uses `NSKeyedArchiver` with secure coding,
encoding integer `version` and objects `mdmPayloadsByIdentifier` and `infoByUserIdentifier`. Its decoder
checks the stored version against the expected version and reports a mismatch. Per-user saving
(`_saveStoreForUserIdentifier:error:`, `0x100022b00`) securely archives a `BTMUserStore` under `userStore`.
That object's encoder (`0x100008d40`) contains `userIdentifier`, `records`, `userSettings`, `lastUsedDate`.
`ItemRecord.encodeWithCoder:` (`0x100013f68`) includes UUID/identifier/generation, flags, type,
disposition, URLs/bookmarks, SHA-256/dates, executable/argv, signing requirements, bundle/team identity,
and parent/child relationships. This is an object graph with private classes, not a public flat plist
of Labels and approval booleans. No target `.btm` file was captured here; its exact outer bytes/header
and installed user-store contents remain unmeasured.

**No supported pre-seed format was found.** An implementation's readable archive schema is not a
supported provisioning API. Copying a donor store or manufacturing notified/allowed flags would depend
on private classes, correct user identities, bookmarks, requirements, dates and migration state, while
overriding the user's choices. Do not write such a seed or reset/delete the database to hide banners;
resetting also discards the very notification history needed to prevent repeats.

## Managed rules: supported only through real device management

`BTMStore.checkMDMRulesForRecord:` (`0x100022368`) iterates payload `Rules` and implements exact/prefix
bundle matching, legacy Label matching, and Team ID matching. Label rules use the legacy record's base
identifier; bundle rules use its bundle identifier. An optional Team ID constraint must also match.
The binary additionally recognizes an internal lightweight-requirement field; it is not part of the
public payload schema and is not a proposed configuration key.

`UserRecordSet._updateManagedStatusForItemTree:` (`0x1000178a8`) applies matched management and allowed
state to items/containers. The daemon defers managed notification decisions to the agent; the agent's
`postManagedItemNotificationForItem:container:` (`0x100010cf4`) checks the existing managed notice and
snooze expiration. Managed items therefore can still cause a consolidated organization notice.

The public payload is `com.apple.servicemanagement` with `Rules` dictionaries containing `RuleType`,
`RuleValue`, optional `Comment`, and optional `TeamIdentifier`. Its five public rule types are
`BundleIdentifier`, `BundleIdentifierPrefix`, `Label`, `LabelPrefix`, `TeamIdentifier`. It is device-channel,
requires user-approved MDM, permits multiple payloads, and **disallows manual installation** and user
enrollment. A hand-installed `.mobileconfig`, preferences file, or copied managed-directory plist is
not equivalent. [Apple's authoritative payload schema](https://github.com/apple/device-management/blob/release/mdm/profiles/com.apple.servicemanagement.yaml)

If this machine is legitimately enrolled in future, an administrator can match the signed owner bundle
and constrain its Team ID, or use an exact allowlist of the required legacy Labels from the inventory.
Avoid approving all of `com.unixnu.` just for cosmetics, especially opt-in debug jobs. Label matching
can manage legacy jobs without inventing a Team ID, but does not prove the code's publisher. The newer
post-quit background-task alert specifically needs app bundle/team rules, not merely service Label rules.
Managed notice coalescing and that distinction are documented by
[Apple Platform Deployment](https://support.apple.com/en-gb/guide/deployment/depdca572563/1/web/1.0).
Enrollment status and any installed management payloads on production are **unknown** in this pass.

## Why repeats occur, and what is already correct

| Condition / decision | Status | Evidence and consequence |
|---|---|---|
| Valid, distinct launchd service Labels and supported `/Library` locations | ours-OK | Parsed inventory; each is still an independently discoverable legacy item |
| Two Core Image registrations share one fallback executable name | ours-OK (cause located) | Compat/apply and restore/remove; different Labels, no daemon twin |
| Common installed app owner, matching certificate Team IDs, LS registration | ours-missing | No owner bundle or associated identifiers for these jobs; ad-hoc/trust-cache acceptance supplies no publisher certificate |
| Public SMAppService lifecycle for these jobs | ours-missing | Current manifest stages loose plists; API exists on 27.3, adoption absent |
| Avoid replacing identical installed files | ours-OK | `install.sh` uses `cmp -s` and skips replacement; boot alone need not change dates |
| Stable executable workaround | ours-OK, limited | `stage.py:btm_stable` exists; S/N jobs already use system programs; optional Bluetooth is pinned |
| Production actually contains that rewrite and retained notified records | unknown | No production readback or `sfltool` output; source HEAD is not proof of installed bytes |
| Fresh/volatile Data re-discovers jobs | ours-OK (mechanism), unknown for reported production boot | Seed/store behavior documented in [userland §4](../userland.md#4-the-seed-identity-and-the-data-store-data-storemd); new Data loses later BTM history |
| Plist/date/URL change replaces every legacy item unconditionally | not true on 27.3 | Equal non-null LWCR branch updates in place; missing executable also has special handling |
| Production BTM writes survive reboot and match this user's identity | unknown | Needs two read-only snapshots across an unchanged authorized boot |
| Real MDM profile matching these jobs | unknown | No management inspection on production; manual profile provisioning is unsupported |
| Public, supported BTM archive provisioning API | ours-missing | Only private secure-archive implementation located; no approval-seeding contract |

The existing [userland §3a](../userland.md#3a-background-items-and-first-login)
and `btm_stable` docstring explain a useful executable-date workaround but overstate two points if read
as a complete 27.3 contract: not every changed record loses notified state (same-LWCR exception), and
the stored SHA-256 is not the inspected date-comparison gate. Their description of fresh RAM seeds
explains repeats on disposable Data, not proof that installed `v13.1y12u` has disposable Data.
This analysis leaves executable staging and existing production policy unchanged.

For the reported **every-boot** behavior, the remaining alternatives are: a fresh/reverted Data seed;
actual plist/program/date or identity changes; a failed/mismatched per-user store save/load; or a different
notification/approval path. A persistent unchanged job with retained notified state is expected to remain
quiet. The source-level cause of the duplicate name is exact; choosing among these runtime repetition
causes without the target's records would be speculation.

## Minimal supported design and ONE change

The supported target design is one identifiable **Piano Support.app** owner with a real, stable
`CFBundleIdentifier` (for example `com.unixnu.piano.support`) and consistently signed helpers. Keep
stable identifiers across updates. Consolidate same-context one-shot work into one Aqua helper where
ordering, failure isolation and user choices can be preserved. Root services and pre-login work remain
separate privilege/session contexts: do not elevate the Aqua tasks or merge all long-running daemons
merely to reduce a list count. Rotated's LoginWindow behavior and the pinned Bluetooth runtime require
their own qualification before any packaging change.

Prefer app-contained `Contents/Library/LaunchAgents` and `Contents/Library/LaunchDaemons` plists with
bundle-relative `BundleProgram`, registered with public `SMAppService`; inspect status and honor the
normal user/admin approval. The API is present in the local ServiceManagement image (agent/daemon
constructors at `0x247803ca8` / `0x247803d0c`, registration at `0x247804158`). Legacy jobs that must remain
loose can instead use verified matching-Team-ID `AssociatedBundleIdentifiers` and a registered owner app.
Both designs still require retained per-user BTM state. They reduce redundant ownership/notifications;
neither promises zero initial disclosure on a newly seeded unmanaged system.
[Apple SMAppService API](https://developer.apple.com/documentation/servicemanagement/smappservice)

For a bundle containing a daemon, Apple documents registering the daemon first: its user authorization
also approves the bundle's other helper executables, reducing approval interactions. This is a supported
reason to consolidate ownership while keeping privilege contexts distinct.
[Apple helper authorization order](https://developer.apple.com/documentation/servicemanagement/updating-helper-executables-from-earlier-versions-of-macos)

**ONE change recommended for the first separately authorized fix-image experiment:** stop staging
`/Library/LaunchAgents/com.unixnu.piano-coreimage-compat.plist`, the retired default-off `--apply` job.
Retain `/usr/local/bin/piano-coreimage-compat` and the active restore agent's `--remove` behavior, including
its choice-preserving receipt. This removes the redundant legacy registration at its source without
changing all helpers' launch semantics. The existing installer's receipt-based removal path must be
reviewed for this migration; an old owner-modified plist or historical BTM record may remain, so do not
claim instant removal of an existing banner. Do not combine this experiment with the app migration,
signing changes, a store reset, or other production fixes.

First establish why unchanged production state repeats. Then choose a separately reviewed app-ownership
migration if meaningful grouping is still needed. A valid signing identity and any MDM enrollment must
exist in reality; their availability is not established here. If the actual source of repeats is a
disposable Data seed, the fix is to retain normally generated state in an authorized persistent test
environment, or accept first-discovery notices in disposable tests. There is no supported silent
pre-approval shortcut to substitute for that persistence.

## Fix-image gate

**HOLD.** This analysis authorizes no image build, installation, profile enrollment, BTM store write,
production plist edit, or tablet access. Any future experiment must preserve SIP/CSR/TCC/AMFI and
normal user/admin approval. There is no authorization to push before the OWNER-1037 deadline.

Before a future image is authorized, require these independent gates:

1. **Read-only evidence first, separately authorized.** Obtain installed plist paths/Labels/argv/dates,
   `sfltool dumpbtm` records (including user identity, UUID, generation, container, disposition/notified),
   installer receipt and Data persistence/seed identity. Compare before/after one unchanged attended boot.
   Read existing BTM subsystem logs for registration, same-LWCR/replacement, store save/load and agent
   notification decisions. This is a future collection plan; none of those target commands ran here.
2. **Duplicate proof.** Map the two Core Image banners to their record UUIDs and the two Labels. Distinguish
   an installed default-off job from an old historical record, and a direct-helper plist from the W form.
3. **One-variable RAM trial.** Only after explicit owner authorization, qualify removal of the retired job
   on an isolated test image. Verify active restore still honors receipts and changes nothing without one;
   then check that an unchanged second boot on the same retained test Data does not re-announce the
   remaining job. A fresh volatile boot cannot test retention. Keep production untouched.
4. **Separate ownership migration.** If pursued later, review signing/team/LS checks, SMAppService approval,
   root/Aqua/LoginWindow boundaries, rollback, and notification behavior. Test both denial and approval,
   reboot and helper update; keep camera/TCC consent independent. Never forge Apple's identity, modify
   curated attribution resources, write a private BTM store, change daemon notification preferences,
   or move helpers into protected system paths to suppress notices.

Pass criteria: one retained active restore registration; no redundant Core Image apply job; no loss of
the active helpers' behavior or ordinary user control; no repeat advisory on an unchanged retained-state
boot. An initial legitimate approval/advisory or managed organization notice remains allowed. Failure
keeps the image on HOLD and returns to the unchanged installed profile; archive the read-only comparison,
not an edited database. No tablet test is implied by the host checks below.

## Host audit for Gates 1 and 2

The [manifest invariant test](../../tooling/userland/test-btm-manifest.py) audits tracked launchd plists and
exercises the layer generator's `/bin/sh` rewrite in memory. The sole shared-helper exception is the
retired default-off `--apply` agent and the active `--remove` agent above. The host self-test runner discovers
the manifest and [parser tests](../../tooling/userland/test-btm-audit.py) automatically.

The [read-only snapshot parser](../../tooling/userland/btm-audit.py) takes saved `sfltool dumpbtm` text and emits JSON.

```sh
python3 tooling/userland/btm-audit.py parse before.txt
python3 tooling/userland/btm-audit.py diff before.txt after.txt
```

Gate 1 compares disposition, notified and allowed state by item UUID within each user store and reports
added, removed and changed records. `unchanged` means the captured state was stable. Confirm a quiet boot
with attended observation and the existing BTM logs. Gate 2 lists duplicate labels, Piano display names
and helper basenames, and lists the Core Image records with their UUIDs, labels and reported executables.
Use the installed plist argv and logs to distinguish direct launches, shell wrappers and historical records.
The JSON omits unrelated records and store UUIDs and redacts personal or unrelated paths in retained entries.
The tests use synthetic snapshots. Target evidence for both gates remains pending under **HOLD**.

## Validation

The original analysis parsed all launch plists and checked manifest paths/labels;
Apple decision paths were inspected statically against the identities above; every cited virtual address
was cross-checked against the selected disassembly/symbol output. Required repository checks passed:

- `python3 scripts/ci/test-doc-links.py`: zero errors; 62/62 driver index entries.
- `python3 scripts/ci/privacy-scan.py`: zero hits and zero refused files.
- `git diff --check`: clean.

No launchd jobs, generated payloads, profiles, images, source binaries, or production files changed.
