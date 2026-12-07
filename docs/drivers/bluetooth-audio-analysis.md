# B9 Bluetooth audio: macOS 27.3 / WCN7860

Host-only audit, 2026-11-28, build **26C5035r**, branch `codex/b9-bt-audio-a2dp`, source baseline `4f056c57`.
**Fix-image HOLD.** The stock Classic audio implementation and our raw ACL/SCO carriage exist. No captured audio
failure establishes a missing codec, transport class, or capability-mask fix. Type0 profile admission, actual controller
buffers/features, SCO routing and sustained media timing remain unqualified. This is an implementation and evidence
blueprint, not a playback or microphone pass. No tablet, queue, running host Bluetooth service, or image was changed.

## Evidence and reproduction

The decoded external `scratch/k273-userspace/dyld` cache reports `done; bad = 0`. The external IPSW system image
`26C5035r/141-22233-021.dmg` was mounted **read-only**; its `SystemVersion.plist` confirms macOS 27.3 / 26C5035r.
Analysis used `ipsw` 3.1.745, Mach-O load commands, symbols, diagnostic-string references and ARM64 disassembly.
Only findings and identifiers belong in this repository; binaries, disassembly dumps, device identifiers and audio do not.

Addresses below are **unslid arm64e**, never arm64e.x1 or x86_64. `D` and `H` function addresses identify stripped
functions by their diagnostic references unless an Objective-C/exported symbol is explicitly given. A string reference
establishes code presence; it does not prove that Type0 reaches that code at runtime.

| ID | External image / identity |
| --- | --- |
| D | `/usr/sbin/bluetoothd`; UUID `01204E5C-F295-35D8-9ED6-62ECF79D62DF`; arm64e SHA-256 `82e244d5dcafbc150e820416ac7037debc9def106eae043ee51ed4e2c84e7721`, identical to the [patcher's input pin](../../tooling/native/piano-bluetooth/patcher/native_macos27.py#L20). |
| H | `/System/Library/Audio/Plug-Ins/HAL/BTAudioHALPlugin.driver/Contents/MacOS/BTAudioHALPlugin`; UUID `14ADA198-0BD8-3CC0-801A-30B309A4A81B`. Standalone bundle, absent from the shared-cache image map. |
| B | `/usr/sbin/bluetoothaudiod`; UUID `A608422D-8D01-3000-AEA7-16F4D05DFB9A`. |
| C | Shared-cache `CoreAudio.framework/Versions/A/CoreAudio`; UUID `1A0B1853-FC00-35F3-8C79-B70482BD49CB`. `/usr/sbin/coreaudiod` arm64e UUID `F93FDA34-0EA0-35E8-A251-66E81C4C4915`. |
| I | Shared-cache `IOBluetooth.framework/Versions/A/IOBluetooth`; UUID `A8B6F331-DAA8-3F34-8D23-2AE87B3DA187`. |
| K | `/System/Library/Components/AudioCodecs.component/Contents/MacOS/AudioCodecs`; UUID `A6DEED24-39C0-37AD-A0F2-FC29153115DF`. |

To reproduce, set `BT_SYSTEM` to that external read-only system root and `BT_DYLD` to the decoded cache file.
Keep tool symbol caches outside both the checkout and the input mount. These commands inspect files, never run daemons:

```sh
plutil -p "$BT_SYSTEM/System/Library/CoreServices/SystemVersion.plist"
ipsw macho info "$BT_SYSTEM/usr/sbin/bluetoothd" --arch arm64e --strings
ipsw macho disass "$BT_SYSTEM/usr/sbin/bluetoothd" --arch arm64e --cache /tmp/b9-bluetoothd.a2s --vaddr 0x100409744 --count 42
ipsw macho disass "$BT_SYSTEM/System/Library/Audio/Plug-Ins/HAL/BTAudioHALPlugin.driver/Contents/MacOS/BTAudioHALPlugin" --arch arm64e --cache /tmp/b9-hal.a2s --vaddr 0x4f0ac --count 103
ipsw dyld macho "$BT_DYLD" IOBluetooth --symbols --demangle
ipsw dyld macho "$BT_DYLD" CoreAudio --symbols --demangle
```

## End-to-end ownership

### Discovery, publication and stereo playback

1. **BR/EDR discovery, pairing and SDP belong to `bluetoothd`.** A headset's Audio Sink service (`0x110b`) and
   AVDTP endpoints are discovered over Classic ACL; qualification also requires pairing/encryption. LE advertisements
   or a powered controller do not establish this gate. D `0x10058395c` detects A2DP support; D `0x1001475dc` connects AVDTP,
   `0x100147c4c` discovers endpoints and `0x1004c67c0` handles all-capabilities confirmation.
2. **The daemon publishes audio endpoints to the HAL.** D `0x1004c0c14` publishes the A2DP device;
   `BT::AudioDevice::publish()` at `0x10035b4f8` has both Skywalk and non-Skywalk paths. The latter creates an
   `XpcAudioPluginDevice` through `AudioDeviceManager` (`0x10035bd48`–`0x10035bd8c`). Thus Apple PCIe/Skywalk
   audio is not the only implementation in this build; successful Type0 selection of the fallback is still unknown.
3. **`coreaudiod` loads `BTAudioHALPlugin`.** C `HALS_PlugInManager::LoadPlugIns()` at `0x1a47338bc` and
   `CreatePlugIn(__CFURL const*, unsigned int)` at `0x1a4734e18` implement HAL loading. H exports
   `AudioServerPlugIn_Create` at `0x56d50`; its bundle `Info.plist` names that factory and allows
   `com.apple.BTAudioHALPlugin.xpc`. H `0x4f0ac` creates that connection and registers method `0x0d` at `0x4f1f4`.
   D `-[AudioDeviceManager configureXPCListener]` at `0x100409744` creates the listener; the stock
   `com.apple.bluetoothd.plist:MachServices` owns its name. H `0x52604` recognizes published A2DP and HFP devices.
4. **Application PCM reaches the HAL's software codecs and packetized rings.** H `0x37af8` loads K with
   `dlopen` and resolves `ACSBCEncoderFactory`; K exports it at `0x2d4f54` and `ACSBCDecoderFactory` at `0x90b44`.
   K also exports `ACMP4AACLowComplexityEncoderFactory` at `0xaa0`. H's codec-selection branch has SBC and AAC-LC
   encoder creation diagnostics at `0x8e928` and `0x8e8f4`; its converter path at `0x236b4` calls
   `AudioConverterFillComplexBuffer`. H `0x10fa4` wraps optional output/input memory with `xpc_shmem_create` and
   sends Start method `5` (`0x110b8`). These establish host codec/IPC facilities, not a negotiated codec or a fully
   reconstructed shared-memory ABI. Retain Apple's matched HAL/daemon pair; no replacement ring ABI is needed here.
5. **AVDTP configuration and media stay in userspace.** D `0x100148148`, `0x1001486b8` and `0x100148974`
   implement SetConfig, Open and Start. D's media sender `0x1004c1768` calls `0x10014a6ec` at `0x1004c1a78`;
   that routine builds the media header/payload and submits the media channel at `0x10014a7bc` to `0x1001f5820`.
   Protocol interpretation: AVDTP signaling/media use L2CAP, then BR/EDR ACL, then HCI ACL **H4 `0x02`**.
   The signaling PSM is `0x0019`; distinguish its negotiated media CID from signaling and AVRCP control traffic.
6. **Our driver only moves the HCI stream.** Daemon HCI send `0x1001932d0` calls transport dispatch
   `0x10016d740`; its table offset `0x30` resolves through H4 table `0x100ba5598` to `0x1000d7584`.
   That function encodes packet type/header and submits the bytes (`0x1000d77bc`). The POSIX endpoint then follows
   `QbtTty` → `PianoBluetooth::pump` → GENI SE6 → WCN7860, with events/data returning along the reverse path.

SBC is mandatory and AAC optional in [A2DP §4.2](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/a2dp_v1-4-1_1752513648/A2DP_v1.4.1/out/en/index-en.html).
The software encoder means WCN7860 needs working Classic ACL and packet credits, not an advertised controller AAC
encoder. Establish SBC first; record the actual configuration before grading AAC. A2DP alone provides no headset mic.

### HFP microphone and duplex

The tablet is the Audio Gateway; the headset is Hands-Free. SDP and RFCOMM establish the service-level connection
over ACL, with feature/codec negotiation before a separate SCO/eSCO link. Grade CVSD narrowband first, then mSBC
wideband. HFP mSBC and A2DP SBC have different framing and operation; A2DP AAC-LC is also distinct from Apple's
AAC-ELD voice extensions. [HFP specification](https://www.bluetooth.com/specifications/specs/hands-free-profile-1-10/)

- H reports CVSD/mSBC availability in `0x3e9d0` and requests eSCO creation/teardown in `0x415f0`.
  D publishes HFP in `0x1005da938`, configures its sender in `0x1005dc698`, and receives mic packets through
  `HandsfreeGateway::ScoReceiveDataCB` at `0x1005d8934`. The latter's HCI receive predecessor is
  `0x1001ac638`, with synchronous packet event handling at `0x10018f620`.
- D's SCO sender `0x1001ad844` reaches the same HCI send routine with type **`3`** at `0x1001adb18`–`0x1001adb20`.
  H4 writer `0x1000d7584` uses five header bytes for ACL and four for other command/SCO frames. SCO therefore
  has a native in-band implementation; it need not use PCM pins merely because the radio is Qualcomm.
- D `0x1005f0400` explicitly separates HCI, AP I2S 8/16 kHz and baseband PCM sources. Its HCI branch at
  `0x1005f0514` selects internal route **2** and reaches synchronous setup `0x1005ed204` at `0x1005f0800`.
  **Internal route 2 is not HCI `Input_Data_Path=2`.** Enhanced HCI setup/accept must specify paths **`0x00/0x00`**
  for HCI voice; other logical paths are vendor-specific. Legacy setup instead needs the actual voice setting and
  controller routing established. [HCI synchronous commands](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Core-61/out/en/host-controller-interface/host-controller-interface-functional-specification.html)
- There is a further model gate: `0x1003e3214` dispatches internal HCI route 2 through model slot `0x1430`;
  the locked model vtable resolves it to `0x1003ab89c`. The result controls caching of the route at `0x1003e3328`.
  This audit does not establish its effective Type0 outcome or the controller's resulting path. Neither that symbol
  nor a successful eSCO connection proves H4 voice packets. Require both directions, valid lengths/status and cadence.

## Our transport and patch boundaries

`IOBluetoothHostControllerUARTTransport` is **not implemented or matched by PianoBluetooth**. The current driver
is an `IOService`, publishes a plain `bluetooth` service and the `PianoBluetoothStack` resource, and registers the
POSIX cdev ([PianoBluetooth.cpp:971](../../package/PianoBluetooth/PianoBluetooth.cpp#L971),
[:1058](../../package/PianoBluetooth/PianoBluetooth.cpp#L1058), [:1099](../../package/PianoBluetooth/PianoBluetooth.cpp#L1099)).
The [KC recipe](../../tooling/k27/kext/PianoBluetooth.json) retains IOBluetoothFamily with gated personalities;
the [closure checker:55](../../tooling/k27/check-bluetooth-stack.py#L55) requires its real controller singleton.
The 26C5035r `AppleBluetoothModule.kext/Contents/Info.plist:IOKitPersonalities` instead matches `AppleARMIODevice`
or `AppleOnboardSerialSync`. Those Apple hardware bindings do not supply our UART or a headset PCM path.
I `+[IOBluetoothAudioManager addAudioDevice:]` at `0x1c45f88c4` still calls legacy service
`com.apple.bluetoothaudiod` (`0x1c45f8978`); an API's existence alone does not establish that this legacy route runs.

B's inspected protocols/classes include `ConnectionManager startLEAudioServer`, `LEAudioXPCListener` and
`BluetoothdInterface createISODataPathWithOptions:`. This establishes an **LE Audio/CIG/CIS** role, not a required
Classic A2DP media hop. The Classic path proven above is H ↔ D. H4 **`0x05` ISO** carriage is a separate LE Audio
question; it is not a prerequisite for SBC/AAC A2DP or HFP SCO.

| Boundary | What the tracked implementation actually does |
| --- | --- |
| Line | Level 5 forces **3,200,000 baud, IBS off**, with worker-owned hardware settings; termios/IOSSIOSPEED do not reprogram it. [PianoBluetooth.cpp:123](../../package/PianoBluetooth/PianoBluetooth.cpp#L123), [QbtTty.c:5](../../package/PianoBluetooth/QbtTty.c#L5). Startup is 115200 8N1; QCA setup switches baud, then restores flow. [QcaCodec.h:519](../../package/PianoBluetooth/QcaCodec.h#L519). |
| Flow and queues | GENI honors CTS and drives automatic RFR, deasserting two FIFO words before full. [GeniUart.h:485](../../package/PianoBluetooth/GeniUart.h#L485). Tty RX/TX are each 8 KiB ([BtUartRing.h:12](../../package/PianoBluetooth/BtUartRing.h#L12)); the worker retains 16 KiB RX and takes at most 512 TX bytes per pump ([PianoBluetooth.cpp:1151](../../package/PianoBluetooth/PianoBluetooth.cpp#L1151), [:1292](../../package/PianoBluetooth/PianoBluetooth.cpp#L1292)). A full staging buffer leaves GENI unread. [BtBringup.h:237](../../package/PianoBluetooth/BtBringup.h#L237). |
| Timing | One synchronous `portSend(..., 1000)` per pump polls RX while waiting for CTS/TX completion; a timeout makes the endpoint unavailable. [BtBringup.h:310](../../package/PianoBluetooth/BtBringup.h#L310), [PianoBluetooth.cpp:1307](../../package/PianoBluetooth/PianoBluetooth.cpp#L1307). The loop then calls `IOSleep(1)`; it is not a real-time 1 ms guarantee. [:1550](../../package/PianoBluetooth/PianoBluetooth.cpp#L1550). No packet-aware SCO priority or IRQ/DMA streaming path is implemented. |
| Framing | CMD/ACL/SCO/EVT/ISO indicators are `01/02/03/04/05`; header lengths `3/4/3/2/4` exclude the indicator. SCO's payload length is one byte; ISO masks to 14 bits. [HciH4.h:15](../../package/PianoBluetooth/HciH4.h#L15), [:110](../../package/PianoBluetooth/HciH4.h#L110). The observer's 1024-byte ACL/ISO limit skips **observation**, not raw delivery: `pump` forwards `gStream` independently. [:1246](../../package/PianoBluetooth/PianoBluetooth.cpp#L1246), [:1281](../../package/PianoBluetooth/PianoBluetooth.cpp#L1281). |
| Type0 | Patches select chipset/controller zero, avoid the VM skip, admit registration zero and clear vendor backend hooks. [native_macos27.py:170](../../tooling/native/piano-bluetooth/patcher/native_macos27.py#L170). The adapter selects LE capabilities from real supported commands/features; it does not add A2DP/HFP codecs or synthesize Classic SCO/eSCO bits. [Type0.c:140](../../tooling/native/piano-bluetooth/userland/Type0.c#L140), [capability slots:295](../../tooling/native/piano-bluetooth/patcher/native_macos27.py#L295). |
| Masks and credits | `bt-lemask1` changes LE opcode `0x2001`, not the Classic event mask or ACL credits. [HciH4.h:139](../../package/PianoBluetooth/HciH4.h#L139). The patches tolerate Host Buffer Size / Controller-to-Host Flow Control / erroneous-reporting failures; they do not remove Host-to-Controller completed-packet accounting. [native_macos27.py:191](../../tooling/native/piano-bluetooth/patcher/native_macos27.py#L191). D `0x100196468` stores actual ACL/SCO limits/counts and initializes `OI_HCIFlow_Init` at `0x100196538`. Acceptance and effective flow mode still need a trace. |
| Firmware routing | NVM modifications handle address metadata, transport baud/IBS tag 17 and deep-sleep tag 27. They do not configure an audio PCM/I2S path. [QcaCodec.h:298](../../package/PianoBluetooth/QcaCodec.h#L298). Other firmware audio defaults are opaque. |
| Services and security | The runtime preserves the original daemon identifier/entitlements and restarts stock launch jobs, retaining the audio Mach service. [build-runtime.py:127](../../tooling/native/piano-bluetooth/build-runtime.py#L127), [start-runtime.sh:41](../../tooling/native/piano-bluetooth/start-runtime.sh#L41). Volatile-root-key patches are not evidence of persistent Classic bonds. [native_macos27.py:261](../../tooling/native/piano-bluetooth/patcher/native_macos27.py#L261). |

**Bandwidth inference, not a measurement:** 3.2 Mbaud with 8N1 permits at most **320,000 bytes/s per direction**.
An illustrative 345 kbit/s SBC stream is 43,125 payload bytes/s before protocol overhead, well below that ceiling.
A full 512-byte send costs at least 1.6 ms on the line; adding the nominal 1 ms sleep gives about 197 kB/s before
other costs, so quoting the raw ceiling as achieved throughput would be wrong. Headroom still appears plausible.
An illustrative 60-byte voice payload every 7.5 ms costs about 8.53 kB/s per direction including H4 headers.
Queue latency and scheduling, rather than nominal baud alone, can therefore break duplex. RTS/CTS preserves bytes
but cannot restore expired synchronous audio. The [UART specification](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Core-54/out/en/host-controller-interface/uart-transport-layer.html)
also requires recovery after lost synchronization; a resync counter alone is not audio-loss recovery.

## Gate ledger

`ours-OK` means the required host implementation/recipe is present, bounded by the evidence stated; it does not
mean hardware qualification. `ours-missing` identifies absent project work. `unknown` requires a runtime or
controller observation. The [November 17 result](../results-2026-11-17-bluetooth.md) stopped before controller setup;
the [later readiness baseline](bluetooth.md#daily-status-2026-11-27) supersedes that for startup only.

| Gate | Verdict | Exact anchor and remaining pass evidence |
| --- | --- | --- |
| Power, firmware, service, tty and controller publication | **ours-OK** | `PianoBluetooth.cpp:1058,1099,1165`; recorded daily preflight 32/32. Recheck intended build/boot in any future authorized session. |
| Native controller/vendor routing and stock Mach service preservation | **ours-OK** | `native_macos27.py:170`; `build-runtime.py:127`; D `-[AudioDeviceManager configureXPCListener]`. No audio-specific patch is present. |
| BR/EDR RF discovery and link establishment | **unknown** | D `0x10058395c`; [radio history](bluetooth.md#86-radio-health-bt-radio1-2026-11-26-host-tested-tablet-result-pending) records zero Classic inquiry results in the cited session. Need actual headset discovery, successful ACL connection, remote features and acceptable RF/coexistence. |
| Pairing, encryption and persistent reconnect | **unknown** | Root-key patch is scoped as above; [owner HID gate](bluetooth.md#fix-image-gate) is still open. Require Classic authentication/encryption and headset reconnect, with keys kept private. |
| Controller Classic command/feature masks | **unknown** | D local-feature callback `0x100195bd8`; actual `0x1002/0x1003/0x1004` replies, BR/EDR/EDR and applicable SCO/eSCO/CVSD/transparent-data features. Type0 LE publication supplies none of these observations. |
| ACL sizes, fragmentation and packet credits | **unknown** | D `0x100196468`; decode `0x1005` ACL length/count and `0x13` completed packets, correlate outstanding packets and negotiated L2CAP MTU. No unbounded or fictitious credits. |
| ACL/SCO byte carriage and software backpressure | **ours-OK** | `PianoBluetooth.cpp:1236`; `bt_nvm_uart_unit_host.cpp:163` checks 2400 mixed packets, SCO lengths through 255, split reads, wraps and stalls. It models RX; it does not certify live TX or voice deadlines. |
| HAL, codec and non-Skywalk implementation availability | **ours-OK** | H factory `0x56d50`, registration `0x4f0ac`, SBC loader `0x37af8`, K factories and D `0x10035b4f8`. Files/code exist in the inspected IPSW; installed plugin load and Type0 path selection remain unknown. |
| SDP / AVDTP admission and codec intersection | **unknown** | D `0x100147c4c,0x1004c67c0,0x100148148`. Need Audio Sink SDP, accepted SBC configuration, then optional AAC; distinguish no endpoint, reject and timeout. |
| HAL device, Start, media and audible stereo | **unknown** | H `0x52604,0x10fa4`; D `0x100148974,0x1004c1768`. Require a selectable stereo output, accepted Start, advancing media/credits and both channels audible. |
| HFP service-level connection / codec negotiation | **unknown** | D `HandsfreeGateway::ScoReceiveDataCB`, H `0x3e9d0`. Require headset Hands-Free service, RFCOMM SLC, feature exchange and agreed CVSD/mSBC; a generic Connected row is insufficient. |
| Synchronous HCI support and routing | **unknown** | D `0x1005f0400,0x1003e3214,0x1005ed204`; real `0x1005` synchronous length/count, applicable synchronous setup/accept support, actual voice/path parameters and successful `0x2c` event. Zero synchronous buffers would block HCI voice, not A2DP. |
| SCO pacing, credits, packet status and duplex HAL I/O | **unknown** | D `0x1005dc698,0x1001ad844,0x1001ac638`; require valid bidirectional H4 `03`, synchronous flow mode, sustained cadence, input/output devices and a real mic capture. |
| PCM/I2S board alternative | **ours-missing** | NVM patch `QcaCodec.h:298` and raw `pump` contain no board audio route. Conditional blocker only if HCI voice cannot be selected/supported; no basis to add PCM for A2DP. |
| Audio-specific privacy-safe diagnostics | **ours-OK** | The host decoder correlates controller replies, Classic audio signaling, media headers and capture-clock cadence. The kernel counters remain aggregate H4 statistics. [Host capture decoder](#host-capture-decoder) |
| Sustained playback, Wi-Fi coexistence and recovery | **unknown** | `PianoBluetooth.cpp:1307,1550,1557`; [coexistence analysis](wifi-bt-coex.md). Need bounded queues, no framing/TX faults, load comparison and clean suspend/reconnect. Hardware reload on wake is not an audio resume pass. |
| Mic-open profile switch and stereo restoration | **unknown** | H `0x415f0` requests eSCO teardown; verify real input, close it, then accepted A2DP restart and audible stereo without daemon restart. |

## Implementation sequence and acceptance contract

All hardware steps here are **future gates**, not instructions executed by this audit. Preserve the existing HID hold.

1. **Use the passive host capture decoder.** The decoder and synthetic regressions have landed. Use the marked
   capture window to correlate controller capabilities and packet credits with AVDTP negotiation, A2DP media
   and bidirectional SCO. A cadence defect unresolved in the daemon trace needs a later passive worker-timing
   comparison. [Host capture decoder](#host-capture-decoder)
2. **Qualify SBC stereo first.** After HID passes, require Classic pairing/encryption → SDP → capabilities → accepted
   SetConfig/Open/Start → published stereo HAL output → advancing ACL media/credits → audible left/right. Sustain
   a defined 10-minute run, recording underruns, daemon restarts, H4 faults, queue growth and Wi-Fi state/load.
   Repeat with an AAC-capable peer and record AAC-LC negotiation separately; codec strings alone are not a pass.
3. **Qualify HFP separately.** Require SLC and CVSD, real synchronous buffers, selected HCI path, successful setup
   completion, paced bidirectional SCO and CoreAudio mic/playback for a defined 5-minute duplex run. Repeat with
   mSBC, including negotiated voice coding and framing. Confirm capture content locally and report only the outcome.
   Mic privacy consent is a separate app gate; distinguish refusal from an absent audio device or missing SCO.
4. **Choose a fix only at the first failed boundary.** Missing HAL device with working SDP directs inspection to
   D publication/H registration and non-Skywalk policy. Rejected codec configuration directs it to the negotiated
   intersection. Wrong SCO path directs it to the Type0 model route and accepted HCI parameters. Growing ACL queues,
   stalled credits or SCO lateness direct it to credit accounting, polling/priority or RF evidence respectively.
   Never insert SCO bytes inside an in-flight ACL frame; any future priority implementation must preserve H4 packet
   boundaries. A non-HCI-only controller would require a separately designed PCM/audio bridge. No unconditional mask
   spoof, baud increase, DMA conversion or new audio driver is justified by this audit.

## Host capture decoder

The [session capture helper](../../tooling/native/bt-session-capture.sh) includes the audio observations in
`hci.txt` alongside the existing link/HID summary. The standalone decoder reads a file or stdin and accepts
big-endian PacketLogger or BTSnoop version 1 with H4 link type 1002. Each H4 capture record supplies a timestamp,
direction and one framed packet. Run the decoder on an existing local trace or pipe records from a source that
already collects them. Use `python3 -u` to see signaling as it arrives. Stream summaries are emitted when a
stream ends or the input reaches EOF. [Decoder](../../tooling/native/piano-bluetooth/decode-capture.py) ·
[BTSnoop H4 framing](https://github.com/wireshark/wireshark/blob/master/wiretap/btsnoop.c)

```sh
python3 tooling/native/piano-bluetooth/decode-capture.py < /path/to/private/trace.pklg
python3 tooling/native/piano-bluetooth/decode-capture.py --format btsnoop-h4 < /path/to/private/trace.btsnoop
```

Use `--start` and `--end` with UTC epoch seconds to select an inclusive window. Earlier records in the same
input establish channel and controller context. In-window media packets drive the timing summaries.
`before_window` labels initialization replies read before the window. `audio_time_origin_utc` anchors the
relative audio timestamps to the rest of the capture. `partial_trace` with exit 3 means the
container was invalid or ended inside a record. Exit 4 means the window lacked valid HCI records, or lacked
events when the session helper required event coverage.

| Output | Evidence it supplies |
| --- | --- |
| Controller replies and synchronous setup | Reads `0x1002`–`0x1005` for audio-related command bits, Classic/EDR and synchronous feature bits, extended pages, and advertised ACL/SCO lengths and counts. Shows Classic event mask, voice setting, data paths, flow control, setup/accept status, `0x2c/0x2d` link type/interval/lengths and overflow. [HCI reference](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Core-61/out/en/host-controller-interface/host-controller-interface-functional-specification.html) · [LMP feature tables](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Core-54/out/en/br-edr-controller/link-manager-protocol-specification.html) |
| Packet credits and channels | Relates `0x13` completions to observed host traffic by handle and pool. Outstanding packets are estimates from the available records. Unmatched completions, disabled synchronous flow and capture loss affect their interpretation. Bounded ACL reassembly supplies L2CAP channel and MTU context, audio SDP UUIDs, and allowlisted HFP RFCOMM feature, indicator and codec exchanges. |
| A2DP | Matches AVDTP requests and responses, including fragmented signaling. Associates a media CID through accepted configuration and Open, then summarizes RTP header lengths, payload types, sequence gaps, SBC frame/fragment counts, and AAC LATM marker counts. Captures that miss the channel negotiation can leave media unclassified. Non-Basic L2CAP and multiplexed, reporting or recovery transports are outside the media decoder. Content protection limits inspection to RTP headers. [AVDTP](https://www.bluetooth.com/specifications/specs/a-v-distribution-transport-protocol-1-3/) · [A2DP](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/a2dp_v1-4-1_1752513648/A2DP_v1.4.1/out/en/index-en.html) · [AAC LATM RTP mapping](https://datatracker.ietf.org/doc/html/rfc6416#section-6) |
| SCO and ISO | Counts H4 `0x03` in each direction with the four SCO status values and H2/mSBC framing and sequence observations. Handles H4 `0x05` ISO's 14-bit length, SDU boundaries, optional timestamp fields and controller status flags. ISO is reported independently of Classic profiles. |
| Cadence | Reports packet counts, payload lengths, rates and interarrival min/mean/max and population standard deviation. `underrun_proxy_gaps` counts intervals over 1.5 times an available protocol interval, alongside the number of comparable intervals. SBC uses the sample clock and frame count, AAC uses the LATM RTP default clock, and eSCO comparisons require consecutive HCI lengths that match the negotiated link. RTP sequence gaps and SCO loss statuses provide separate observations. |

The decoder emits protocol labels and metadata, including ephemeral handles and CIDs. Raw logs, device addresses,
names, keys, media and voice stay out of its output. Keep raw inputs private. Timing comes from the capture clock
and measures host-side arrivals. It cannot verify GENI wire timing, locate a packet loss within the path, measure a
CoreAudio underrun or establish successful playback or microphone I/O. The WCN7860 feature masks and buffer replies
in the tests are synthetic. Actual controller replies remain a hardware gate.

The host regressions cover SBC and AAC negotiation and media, eSCO and mSBC, H4 SCO and ISO, malformed and
truncated input, privacy, and the session helper with a local mock trace. [Synthetic capture tests](../../tooling/native/piano-bluetooth/tests/test-audio-capture.py)

## Fix-image gate

Path: **HOLD** — CoreAudio/HAL ↔ BTAudioHALPlugin ↔ bluetoothd profiles/L2CAP ↔ POSIX H4 ↔ PianoBluetooth/GENI ↔ WCN7860; A2DP uses ACL `02`, HFP control uses ACL and HCI voice would use SCO `03`.

Checks: **ours-OK** host transport, patch, stock audio facilities and passive capture diagnostics. **Ours-missing** conditional board PCM alternative. **Unknown** Classic headset link, Type0 audio admission, actual masks/buffers, selected synchronous path, media/duplex timing and recovery. Existing HID qualification remains required.

Root cause: **No audio-specific root cause established.** Nominal UART bandwidth and stock codec availability do not prove playback; LE readiness does not prove Classic discovery; byte-perfect SCO transport does not prove HCI routing or microphone timing. The first failing audio boundary has not been observed.

ONE change: **Landed the passive host audio capture decoder in step 1.** Keep the fix-image gate on HOLD. After HID qualifies, collect the Classic audio evidence to identify the first failing boundary before selecting an isolated, reversible fix.
