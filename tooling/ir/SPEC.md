# Piano Remote v1 — shared spec (irlib.bin, engine API, app, packaging)

One page so converter, engine and app agree. Pins were chosen 2026-12-01.

## 0. Sources and pins

| Source | Where | Licence | Pin |
|---|---|---|---|
| IRext decoder (C) | github.com/irext/core | MIT (LICENSE.txt) | `471f9688a6639dab16b74c7be26e02a3dbd359b2` (2026-11-20) |
| IRext binaries zip | media.githubusercontent.com/media/irext/database/master/binaries/irext-binaries_20260929.zip | MIT (data) | snapshot 20260929 |
| IRext protocol zip | .../binaries/irext-protocol_20260215.zip | MIT (data) | 20260215 (unused at runtime; kept for provenance only) |
| IRext sqlite index | .../db/irext_db_20260929_sqlite3.db (113 MB) | MIT (data) | 20260929 |
| Flipper-IRDB | github.com/Lucaslhm/Flipper-IRDB | CC0-1.0 | `d126fb1b6f1e114c52b4a8c19839ea65e3a9c24d` (2026-04-11) |

NOT bundled (licence): IRremoteESP8266 (LGPL, reference only, no code), Tasmota (GPL), probonopd/irdb (custom),
LIRC remotes (unlicensed), ysard/mi_remote_database (AGPL + proprietary). Protocol timing facts used for our own
encoders were reviewed against public protocol documentation and the Flipper firmware sources (GPL, facts only,
no code copied — clean-room note in the engine header).

## 1. irlib.bin (one little-endian container, ~2 MB)

```
u8  magic[8]   "PIRLIB\x01\x00"
u32 version    1
u32 str_count
u32 str_len            byte length of the string blob that follows
u32 rec_count          irext remotes + flipper files
u32 cmd_count          total flipper commands (stats)
u32 blob_len           byte length of the irext-binary blob (after strings+records)
u32 flip_len           byte length of the flipper data blob (after the irext blob)
u32 reserved           0
-- strings: str_count entries of { u16 len; u8 utf8[len] } laid back-to-back; refs are u32 offsets
-- records (rec_count, fixed 56 bytes each):
u8  kind               1 = irext remote, 2 = flipper file
u8  cat                irext category id 1..14 (flipper mapped onto the same ids, table below)
u8  sub                irext sub_cate (quaternary/hexadecimal); flipper 0
u8  flags              bit0: has AC capability (irext cat 1 or flipper from ACs/)
u32 cat_str            string ref, e.g. "空调"
u32 brand              display brand: zh for irext, ascii dir name for flipper
u32 brand_en           irext brand.name_en or "" (flipper: same ascii name)
u32 brand_py           lowercase pinyin of brand zh ("geli"), "" when unavailable
u32 model              display model/code name: irext protocol or "city·operator" for STB, flipper file stem
u32 city               "" when none (irext STB city_name)
u32 operator           "" when none (irext STB operator_name)
u32 md5                irext binary_md5 or ""
u32 seq                0-based per (cat, brand) sequence, irext first then flipper
u32 off                into irext blob (kind 1) or flipper blob (kind 2)
u32 len
-- irext blob: concatenated remote binaries verbatim from the zip
-- flipper blob (per record):
    u16 n_cmds
    per command:
      u32 name         button name string ref
      u8  type         0 parsed, 1 raw
      u8  proto        parsed: 1 NEC, 2 NECext, 3 Samsung32, 4 SIRC, 5 SIRC2, 6 RC5, 7 RC6, 0 unsupported
                       (SIRC/SIRC2 = 12/15-bit; 20-bit SIRC encoded as SIRC2 with bits stored in the next field)
      u8  bits         parsed: 12/15/20 for SIRC family, else 0
      u8  reserved     0
      u32 a            parsed: address (as written in the .ir, <= 0xffff)
      u32 c            parsed: command (<= 0xffff)
      raw: u16 count (u8 lo, u8 hi), u16 reserved, u32 freq Hz, u16 duty_pct, u16 reserved2,
           then count u16 durations (us, pulse first — Flipper raw data starts with the AGC burst)
-- tail: the JSON manifest (utf8, exact byte length in ... none: manifest goes to the sidecar .json only)
```

Category ids (irext `t_remote_category`): 1 AC 空调, 2 TV 电视机, 3 STB 机顶盒, 4 BOX 网络盒子, 5 IPTV,
6 DVD, 7 FAN 风扇, 8 PROJECTOR 投影仪, 9 STEREO 音响, 10 LIGHT 灯, 11 BSTB 机顶盒, 12 CLEANING_ROBOT
扫地机器人, 13 AIR_CLEANER 空气净化器, 14 DYSON. Flipper dir map: ACs→1, TVs→2, Cable_Boxes→3,
Streaming→4, Projectors→8, Fans→7, DVD→6, Blu-Ray→6, CD_Players→6, SoundBars→9, Audio_and_Video_
Receivers→9, LED_Lighting→10, Air_Purifiers→13. Everything else skipped (counted in the manifest).

irext record selection (from remote_index): rows status=1. One record per row EXCEPT: rows that only
differ by city/operator stay separate (STB); rows with identical (category, brand, remote_map, city,
operator) collapse to one. STB display: brand = city_name, model = operator_name. Others: brand =
brand_name, model = protocol (plus remote_map disambiguator when a brand has several identical
protocols). 3414 distinct binaries, ~7041 rows → ~5.5k records after collapse.

Sort order (both the converter and the app rely on it): records grouped by cat, then brand (zh-name
brands (any CJK char) before ascii brands, each group sorted by name, zh by UTF-8 bytes ascending),
then seq. Brand pinyin: `pypinyin==0.55.0` `lazy_pinyin` joined without separators, lowercase; missing
module → empty string + warning (en-name search still works).

Manifest sidecar `irlib.json`: source urls, pins (commit hashes, zip names), sha256 of every download,
counts per category and source, skipped flipper dirs with counts, pinyin availability, build time.

## 2. Engine (C, in the app; also a host-test target)

Vendored IRext decoder: `third_party/irext/` — only what compiles: decoder/src/*.c (minus *_jni/*_test),
decoder/src/include/*.h, LICENSE.txt verbatim. Compile with `-DBOARD_PC -DIR_PRINT=noop` style defines;
ir_defs.h DEBUG prints go through `noprint` (already in the file) when BOARD_PC is set without DEBUG.
Global state: one remote open at a time (`ir_binary_open` → `ir_decode` → `ir_close` per send; serialise
with a lock in the engine).

Our files under `tooling/native/piano-remote/engine/`:

- `PrRemoteEngine.h` — the API below (C-clean, no IOKit types).
- `pr_irlib.c` — reader/lookup for irlib.bin (reads the whole file once into memory; bounds-checked).
- `pr_encode.c` — flipper protocol encoders (facts in §3) + raw passthrough + the TxIn shape checks.
- `pr_irx.c` — irext glue: open blob entry, key maps per category, AC state application.
- `pr_tx.c` — PianoIR user client (IOKit): service open/close, `IOConnectCallStructMethod` selector 0
  with PianoIrTxIn/Out (include `package/PianoIR/PianoIrMsg.h`), errno strings. Host builds stub it.

API (names must match exactly; the app imports through a bridging header):

```c
typedef struct PrAcState { int power; int mode; int temp; int swing; int fan; } PrAcState;
// power: 0 on / 1 off; mode: 0 cool 1 heat 2 auto 3 fan 4 dry; temp: 16..30; swing: 0 on 1 off; fan: 0 auto 1 low 2 mid 3 high

int  pr_open(const char *path, char *err, size_t errcap);        // load irlib.bin
void pr_close(void);
int  pr_category_count(void);                                    // distinct cats present, ascending
int  pr_category_id(int i);                                      // 1..14
const char *pr_category_name(int i);                             // zh display
int  pr_brand_count(int cat);
const char *pr_brand_name(int cat, int i);                       // display (zh or ascii)
const char *pr_brand_en(int cat, int i);                         // ascii/"" 
const char *pr_brand_py(int cat, int i);                         // pinyin/""
int  pr_model_count(int cat, int brand_i);
const char *pr_model_name(int cat, int b, int m);
int  pr_model_kind(int cat, int b, int m);                       // 1 irext, 2 flipper
int  pr_model_flags(int cat, int b, int m);                      // bit0 AC
int  pr_cmd_count(int cat, int b, int m);                        // flipper only; irext 0
const char *pr_cmd_name(int cat, int b, int m, int c);
// irext key sets (per cat, the app builds its layout from these)
int  pr_key_count(int cat);                                      // irext cats only
const char *pr_key_name(int cat, int k);                         // zh button label
// AC capability probes (irext, cat 1): mode bits / temp range of the OPENED remote — see pr_send_ac_probe
int  pr_ac_probe(int cat, int b, int m, int mode, int *tmin, int *tmax, unsigned *mode_mask,
                 unsigned *fan_mask, unsigned *swing_mask);      // 0 ok; masks bit i = level i supported
// encode + send; return 0 ok, negative errno-style; err gets a zh/plain reason
int  pr_send_irx_key(int cat, int b, int m, int key, char *err, size_t cap);
int  pr_send_ac(int cat, int b, int m, const PrAcState *st, int function, char *err, size_t cap);
     // function: 0 power 1 mode 2 temp-up 3 temp-down 4 fan 5 swing (irext AC_FUNCTION_*)
int  pr_send_cmd(int cat, int b, int m, int c, char *err, size_t cap);          // flipper command
int  pr_send_raw(const unsigned *us, int count, unsigned carrier, unsigned duty); // direct
int  pr_encode_cmd(int cat, int b, int m, int c, unsigned *us, int cap);        // dry-run, returns count
// driver
int  pr_driver_ready(void);                                      // PianoIR service present
int  pr_tx_open(void); void pr_tx_close(void);                   // IOKit connect (stub on host)
const char *pr_tx_last_summary(void);                            // "N us at H Hz, mode X" of the last send
```

Engine call flow per send: look up record → (irext) `ir_binary_open(cat, sub, blob+off, len)`, set
`t_remote_ac_status` from PrAcState (AC_POWER_ON/AC_MODE_COOL/AC_TEMP_16+temp-16/AC_SWING_ON/AC_WS_AUTO),
`ir_decode(function_key, ud, &st)` (TV: `ir_decode(key, ud, NULL)`), `ir_close()`; map ud → PianoIrTxIn
(count ≤ 1024, odd, pulse-first — irext output already is; refuse otherwise), fill carrier 0/duty 0
(driver defaults 38 kHz/40 %). Flipper: parsed → encode (§3), raw → durations verbatim with its freq/duty.
Theirext AC FUNCTION mapping: key_code 0=power 1=mode 2/7=temp+ 3/8=temp- 9=fan 10=swing.

AC UX truth (verified on Gree fixture irda_new_ac_10727): each send composes the FULL frame from the
passed state (279 durations for power-on cool 26 auto); `get_temperature_range(AC_MODE_COOL,...)`
returns indices 0..14 → temp 16..30.

## 3. Flipper protocol encoders — Flipper-firmware wire semantics (facts, clean-room)

Flipper stores bits LSB-first per byte and transmits stored bit 0 of byte 0 first. IRDB parsed
values are Flipper-decode semantics (address bytes are bit-reversed vs the physical MSB-first code).
Reproduce exactly:

- NEC (proto 1): preamble 9000/4500; bit = 560 mark + (560 space | 1690 space); bytes = addr, ~addr,
  cmd, ~cmd; then a final 560 mark. Wire bit order LSB-first per byte.
- NECext (2): same timings; 16-bit addr LE (bytes addr_lo, addr_hi, cmd, ~cmd; the .ir command field is
  16-bit LE: low byte first). No inversion of address. Final 560 mark.
- Samsung32 (3): preamble 4500/4500; bit = 550 mark + (550|1650 space); bytes = addr, addr, cmd, ~cmd
  (address TWICE, not inverted); LSB-first per byte; final 550 mark.
- SIRC (4, 12 bit) / SIRC2 (5, 15 or 20 bit): preamble 2400/600; bit = (600|1200) mark + 600 space —
  bits are LSB-first VALUE order (standard SIRC): command 7 bits then address (5/8/13 bits) LSB first;
  trailing 600 mark. Choose 12 bits unless address > 0x1f (15) or > 0xff (20, store proto 5 bits=20).
- RC5 (6): 14 cells, half-bit 889 µs; stream = S1(1), S2(1), toggle(starts 0), addr 5 bits MSB-first,
  cmd 6 bits MSB-first; cell for bit=1 is space-then-mark, bit=0 is mark-then-space; leading space of
  the first cell is dropped (wire must start with a pulse).
- RC6 mode 0 (7): preamble 2666 mark/889 space; half-bit 444; cells = start(1), mode 000, toggle
  (double-width halves 888), addr 8 MSB, cmd 8 MSB; cell for bit=1 space-then-mark, bit=0 mark-then-space;
  toggle halves doubled. Drop a leading space.
- parsed proto 0 or unknown protocol names → keep in irlib.bin but the app shows 未知协议 and refuses.

Duty: flipper duty_cycle 0.33 → 33 (%). Frequency: use the .ir frequency for the send; 0 → driver default.

## 4. App (SwiftUI, arm64, ad hoc)

`tooling/native/piano-remote/app/`: `PianoRemoteApp.swift` (entry, About), `Library.swift` (engine
bridge: categories/brands/models/search), `RemoteViews.swift` (TV/STB-style layout: power, d-pad,
vol/ch ±, mute, menu, back, OK, number row where the key set has it; irext cats by `pr_key_*`, flipper
command grids), `AcView.swift` (power toggle, mode segmented 制冷/制热/自动/送风/除湿 (masked by
pr_ac_probe), temp stepper 16..30, fan 自动/低速/中速/高速, swing), `Favourites.swift` (我的遥控器,
UserDefaults JSON), `SendButton.swift` (shared send + error alerts).
Chinese-first UI: zh labels, brand search matches zh substring / en prefix / pinyin prefix or initials;
zh brands first (the converter already orders). Driver absent (`pr_driver_ready()==0`): banner
"未检测到 PianoIR 驱动（需以 piano-ir=1 启动后重试）"; sends pop an alert with the errno reason.
About page: counts per category, source pins, licence texts (Resources/LICENCES.txt).
No network at runtime. Favourites store (cat, brand index) only — model stepping re-resolves at open.

## 5. Packaging

- Build: `tooling/native/piano-remote/build-piano-remote.sh` → `out/userland-build/piano-remote/PianoRemote.app`
  (Contents/MacOS/PianoRemote arm64 min macOS 14, Info.plist, Resources/irlib.bin, Resources/LICENCES.txt),
  codesign --sign - --force the bundle; prints the executable's CDHash. Inputs: app sources, engine,
  third_party/irext, irlib.bin path via env `IR_LIB` (default `out/ir/irlib.bin`, falls back to
  `out/ir/irlib-mini.bin` with a loud note).
- userland unit `piano-remote-app` in configs/userland.toml (files: the exe, Info.plist, both Resources;
  dest /Applications/PianoRemote.app/...), stage.py gains a PianoRemote.app dest pattern (Info.plist,
  MacOS/<name>, Resources/<name>), the exe trusted (CDHash → trust cache).
- Licence texts committed: tooling/ir/licences/irext-LICENSE.txt (MIT, from core@pin), flipper-IRDB-LICENSE
  (CC0-1.0), ATTRIBUTION.md quoting the research text (§Sources).

## 6. Tests

- `tooling/ir/test-build-irlib.py`: fixture .ir parsing (Vizio/Sencor/Philips/Samsung/Mitsubishi vectors),
  mini-container build → byte-level re-read (python), record/count expectations. Fixtures committed under
  tooling/ir/tests/fixtures/ (6 irext binaries + 6 flipper .ir, copied at the pinned sources 2026-12-01).
- `tooling/native/piano-remote/tests/run-engine-host.sh`: compiles engine + vendored decoder verbatim;
  golden irext vectors (TV m50560 key 7 = 114 entries `8400 4200 520 530 520 1580 ...` full list
  committed as .txt regenerated by the same run; AC Gree 10727 power/cool/26/auto = 279 entries
  `9000 4500 610 1680 610 580 ...`; Midea/Haier runs must decode >50 entries); analytic vectors per §3
  (hand-computed expected duration arrays for NEC(0x04,0x0E), Samsung32(0x07,0x02), SIRC(12-bit,cmd
  0x0E addr 0x01), RC5(addr 0x00 cmd 0x0B toggle 0), RC6 mode0(addr 0x00 cmd 0x00 toggle 0)); round-trip
  decode in the test recovers addr/cmd; cross-checks against package/PianoIR/IrEncoders.h (its NEC is
  LSB-first like ours: engine NEC(a,c) == ir_nec_frame(a,c) exactly, 67 entries; its RC5 matches Flipper
  semantics: engine RC5(a,c,toggle 0) == ir_rc5_frame(a,c) with the leading/trailing space dropped;
  its ir_sony_frame is transposed mark/space — do NOT cross-check SIRC against it); TxIn shape checks
  (odd count, ≤1024, ≤500000, pulse first); mini-irlib read
  (counts, names, AC probe on Gree fixture).
- `tests/run-app-host.sh`: build the app (IR_LIB=irlib-mini.bin), check bundle layout, arm64 slice,
  ad hoc signature, CDHash printed; the binary links IOKit.
- Everything runs under `timeout 300` and prints N/N passed.
