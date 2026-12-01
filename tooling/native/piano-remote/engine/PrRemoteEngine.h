/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Piano Remote engine API (tooling/ir/SPEC.md §2). The SwiftUI app imports this through a
 * bridging header; names must match the spec exactly. C-clean: no IOKit types here.
 * Clean-room note: the protocol timing facts of our encoders (pr_encode.c) were reviewed
 * against public protocol documentation and the Flipper firmware sources (GPL, facts only,
 * no code copied). The vendored IRext decoder lives in third_party/irext (MIT).
 */
#ifndef PR_REMOTE_ENGINE_H
#define PR_REMOTE_ENGINE_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PR_API extern

/* AC state the app composes; a full irext frame is generated from it on every send.
   power: 0 on / 1 off; mode: 0 cool 1 heat 2 auto 3 fan 4 dry; temp: 16..30;
   swing: 0 on 1 off; fan: 0 auto 1 low 2 mid 3 high */
typedef struct PrAcState { int power; int mode; int temp; int swing; int fan; } PrAcState;

/* Load irlib.bin (whole file, bounds-checked). 0 ok, negative errno-style on failure; err gets a zh reason. */
PR_API int pr_open(const char *path, char *err, size_t errcap);
/* Release the loaded library image. */
PR_API void pr_close(void);
/* Number of distinct categories present in the image, ascending order. */
PR_API int pr_category_count(void);
/* The i-th category id, 1..14. */
PR_API int pr_category_id(int i);
/* The i-th category's zh display name ("" when unknown). */
PR_API const char *pr_category_name(int i);
/* Number of brand groups in a category (record order: zh brands first, per the converter). */
PR_API int pr_brand_count(int cat);
/* Brand display name of group i: zh (irext/STB city) or ascii (flipper dir). */
PR_API const char *pr_brand_name(int cat, int i);
/* Brand ascii name, "" when none. */
PR_API const char *pr_brand_en(int cat, int i);
/* Brand lowercase pinyin, "" when unavailable. */
PR_API const char *pr_brand_py(int cat, int i);
/* Number of models (remotes) under brand group b. */
PR_API int pr_model_count(int cat, int b);
/* Model display name (irext protocol / operator for STB / flipper file stem). */
PR_API const char *pr_model_name(int cat, int b, int m);
/* 1 = irext binary, 2 = flipper file. */
PR_API int pr_model_kind(int cat, int b, int m);
/* Record flags, bit0 = has AC capability. */
PR_API int pr_model_flags(int cat, int b, int m);
/* Flipper command count (irext models report 0). */
PR_API int pr_cmd_count(int cat, int b, int m);
/* Flipper button name of command c ("" when not a flipper model or out of range). */
PR_API const char *pr_cmd_name(int cat, int b, int m, int c);
/* Number of standard irext keys exposed for a category (irext cats only; 0 otherwise). */
PR_API int pr_key_count(int cat);
/* zh button label of key k of a category ("" when out of range). */
PR_API const char *pr_key_name(int cat, int k);
/* Probe the opened irext AC remote for mode `mode`: temp index range (0 = 16 C) and support
   masks (bit i = level i supported). 0 ok, negative errno-style on failure. */
PR_API int pr_ac_probe(int cat, int b, int m, int mode, int *tmin, int *tmax, unsigned *mode_mask,
                       unsigned *fan_mask, unsigned *swing_mask);
/* Send an irext key of model (cat, b, m): 0 ok, negative errno-style; err gets a zh/plain reason. */
PR_API int pr_send_irx_key(int cat, int b, int m, int key, char *err, size_t cap);
/* Send a full AC frame composed from st; function: 0 power 1 mode 2 temp-up 3 temp-down 4 fan 5 swing. */
PR_API int pr_send_ac(int cat, int b, int m, const PrAcState *st, int function, char *err, size_t cap);
/* Send flipper command c of a model (parsed → §3 encode, raw → verbatim durations). */
PR_API int pr_send_cmd(int cat, int b, int m, int c, char *err, size_t cap);
/* Send a raw durations list directly (us, pulse first, alternating, pulse last). */
PR_API int pr_send_raw(const unsigned *us, int count, unsigned carrier, unsigned duty);
/* Dry-run encode of flipper command c into us (cap entries); returns the count or negative errno-style. */
PR_API int pr_encode_cmd(int cat, int b, int m, int c, unsigned *us, int cap);
/* 1 when the PianoIR service is present (host stub always says 1). */
PR_API int pr_driver_ready(void);
/* Open/close the PianoIR user client (stub on host builds); sets the engine's tx function. */
PR_API int pr_tx_open(void);
PR_API void pr_tx_close(void);
/* Summary of the last send: "N us at H Hz, mode X". */
PR_API const char *pr_tx_last_summary(void);

#ifdef __cplusplus
}
#endif

#endif /* PR_REMOTE_ENGINE_H */
