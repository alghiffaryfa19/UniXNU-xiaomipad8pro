/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Engine-internal glue shared by pr_irlib.c / pr_encode.c / pr_irx.c / pr_tx.c and the host
 * test harness. Not part of the app-facing API (PrRemoteEngine.h holds exactly SPEC §2).
 */
#ifndef PR_INTERNAL_H
#define PR_INTERNAL_H

#include <stdint.h>
#include "PrRemoteEngine.h"

/* Wire list length cap, matching PianoIrTxIn.durationsUs. */
#define PR_MAX_ENTRIES 1024u

/* The single global tx entry, installed by pr_tx_open() in pr_tx.c and cleared by pr_tx_close().
   us = durations (pulse first, odd), count = entries, carrier/duty = 0 → driver defaults. */
typedef int (*pr_tx_fn)(const uint32_t *us, uint32_t count, uint32_t carrier, uint32_t duty);
extern pr_tx_fn pr_tx_fn_ptr;

/* errno-style PianoIR out->err → zh reason (used by the pr_send_* entry points). */
const char *pr_tx_errstr(int err);

/* Shape-checked send through the installed tx fn (defined in pr_encode.c): fills err on
   failure, returns the errno-style code (0 ok). */
int pr_tx_send(const uint32_t *us, uint32_t count, uint32_t carrier, uint32_t duty,
               char *err, size_t cap);

/* --- image access (pr_irlib.c) --- */
typedef struct PrRec {
  uint8_t  kind;     /* 1 irext, 2 flipper */
  uint8_t  cat;      /* 1..14 */
  uint8_t  sub;      /* irext sub_cate; flipper 0 */
  uint8_t  flags;    /* bit0 AC capable */
  uint32_t cat_str, brand, brand_en, brand_py, model, city, operator_, md5;
  uint32_t seq;      /* 0-based per (cat, brand) */
  uint32_t off;      /* into irext blob (kind 1) or flipper blob (kind 2) */
  uint32_t len;
} PrRec;

/* Resolve a string ref from the image; NULL when the ref is not a valid entry start. */
const char *pr_str_at(uint32_t ref);
/* Number of records in the image. */
unsigned pr_rec_count(void);
/* Record i (NULL when out of range). */
const PrRec *pr_rec_at(unsigned i);
/* Brand-group index of model (cat, b, m) as seen through the API; NULL when unknown. */
const PrRec *pr_find_model(int cat, int b, int m);
/* Pointer into the irext blob for a kind-1 record; NULL when the image is closed/unknown. */
const unsigned char *pr_irext_blob(const PrRec *r);

/* --- flipper command access (pr_irlib.c) --- */
typedef struct PrCmd {
  const char *name;
  uint8_t  type;     /* 0 parsed, 1 raw */
  uint8_t  proto;    /* 1 NEC 2 NECext 3 Samsung32 4 SIRC 5 SIRC2 6 RC5 7 RC6 0 unsupported */
  uint8_t  bits;     /* SIRC family: 12/15/20, else 0 */
  uint32_t a;        /* parsed address (.ir bytes, byte0 = low byte for multi-byte fields) */
  uint32_t c;        /* parsed command */
  uint32_t freq;     /* raw */
  uint32_t duty;     /* raw, percent */
  const unsigned char *raw_bytes; /* raw durations, LE u16 each (count below) */
  uint32_t raw_count;
} PrCmd;

/* Read the i-th raw duration out of a PrCmd (byte-wise: no alignment assumptions). */
#define PR_RAW_US(cmd, i) \
  ((uint32_t)(cmd)->raw_bytes[2u * (size_t)(i)] | ((uint32_t)(cmd)->raw_bytes[2u * (size_t)(i) + 1u] << 8))

/* Fetch flipper command c of a model into *cmd; 0 ok, negative errno-style. */
int pr_cmd_at(int cat, int b, int m, int c, PrCmd *cmd);

/* --- host TX stub bookkeeping (pr_tx.c, PR_HOST_TX build only) --- */
#ifdef PR_HOST_TX
extern uint32_t pr_host_tx_last[1024];
extern uint32_t pr_host_tx_last_count;
extern uint32_t pr_host_tx_last_carrier;
extern uint32_t pr_host_tx_last_duty;
#endif

/* TxIn shape check (SPEC §2 / PianoIrMsg.h): count 1..1024, odd, pulse first (the list is
   pulse-first by construction), every duration 1..500000. Returns 1 when OK. */
int pr_shape_ok(const uint32_t *us, uint32_t count);

/* Encode a raw protocol value directly (test/analytic use; the app path goes through
   pr_encode_cmd). proto per SPEC §3 (1 NEC 2 NECext 3 Samsung32 4 SIRC 5 SIRC2 6 RC5 7 RC6),
   a = address field, c = command field, bits = SIRC width (12/15/20, else 0),
   toggle = RC5/RC6 toggle bit. Returns the entry count or negative errno-style. */
int pr_encode_proto(unsigned proto, unsigned a, unsigned c, unsigned bits, unsigned toggle,
                    uint32_t *us, int cap);

#endif /* PR_INTERNAL_H */
