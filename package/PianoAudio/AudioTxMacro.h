/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Level 10, mic-quad1 (piano-audio-mic-quad=1): the LPASS TX macro's four decimators (Android parity: TX DEC0..DEC3 <-
 * DMIC0/2/4/6 on CODEC_DMA-LPAIF_RXTX-TX-3, the stock quad record surface). The TX macro (0x06ae0000, first page) has no
 * clock of its own to vote: the quad route reuses the held PRM votes and the 19.2 MHz TX core mclk the VA plan already
 * requests, and the four LPI DMIC pairs stay clocked by the VA macro (VA_DMIC01..67_CTL at VA_DMIC_DIV4, the shared
 * fan-out: every stock DMIC line reaches both macros; the TX macro's SWR_DMICn_CTL dividers serve soundwire DMICs only
 * and stay untouched). Register facts from Linux lpass-tx-macro.c (read as a specification) and sm8750.dtsi; the decimator
 * bring-up mirrors AudioVa.c's (the macros share the register block design). Access only while the PRM macro and dcodec
 * votes and TX core MCLK hold. VA-side write set: the mclk, the FS counter, the FS broadcast, the DMIC reset and the four
 * DMIC pair clocks — the VA decimators and their muxes are NOT touched (the mic plan captures on the TX macro).
 * Host-tested against register models in tests/txmacro_host.c. */
#ifndef PIANO_AUDIO_TXMACRO_H
#define PIANO_AUDIO_TXMACRO_H
#include <stdint.h>
#include "AudioVa.h"
#ifdef __cplusplus
extern "C" {
#endif

/* The TX macro's registers (offsets from 0x06ae0000, all in its first page). */
#define TX_MCLK_CONTROL 0x000u            /* bit 0: MCLK enable (from the held TX core mclk vote) */
#define TX_FS_CNT_CONTROL 0x004u          /* bit 0: FS counter enable, bit 1: clear */
#define TX_TOP_CFG0 0x080u                /* bit 1: FS broadcast enable */
#define TX_ADC_MUX0_CFG0 0x100u           /* DEC0's DMIC: bits 7:4 = n + 1 for DMIC n, 0 none */
#define TX_ADC_MUX0_CFG1 0x104u           /* DEC0's source: bit 0 = 0 the MSM DMICs (1: SoundWire) */
#define TX_ADC_MUX1_CFG0 0x108u
#define TX_ADC_MUX1_CFG1 0x10cu
#define TX_ADC_MUX2_CFG0 0x110u
#define TX_ADC_MUX2_CFG1 0x114u
#define TX_ADC_MUX3_CFG0 0x118u
#define TX_ADC_MUX3_CFG1 0x11cu
#define TX_TX_CTL(d) (0x400u + 0x80u * (d))      /* bits 3:0 the rate (4: 48 kHz), bit 4 mute, bit 5 the decimator's clock */
#define TX_TX_CFG0(d) (0x404u + 0x80u * (d))     /* bit 7 DMIC select, bits 6:5 the high-pass cut-off (2: 150 Hz), bits 2:1 ADC mode */
#define TX_TX_VOL(d) (0x40cu + 0x80u * (d))      /* the decimator's gain: signed dB (84 = 0 dB, Android's quad volume) */
#define TX_TX_GATE(d) (0x418u + 0x80u * (d))     /* bit 0 the high-pass zero gate off, bit 1 a cut-off change request */
#define TX_RATE_48K VA_RATE_48K
#define TX_HPF_150HZ VA_HPF_150HZ
#define AUDIO_TX_DECS 4u                  /* the quad's decimators: DEC0..DEC3 <- DMIC0/2/4/6 */
/* The quad decimators run at Android's 0 dB (the UCM scale's 84): the ADSP does the level management; the raw +40 dB
 * headroom stays the VA path's (an open live check, quad vs mic-gain1). */
#define AUDIO_TX_GAIN_DEFAULT 84u
#define AUDIO_TX_GAIN_MAX AUDIO_VA_GAIN_MAX

/* All four DMIC muxes at once: DMIC0, DMIC2, DMIC4, DMIC6 (the stock overlay's quad map). */
#define AUDIO_TX_QUAD_MUX 0x10u, 0x30u, 0x50u, 0x70u

typedef struct {
    void *ctx;
    uint32_t (*read)(void *ctx, uint32_t offset);
    void (*write)(void *ctx, uint32_t offset, uint32_t value);
    void (*sleep_us)(void *ctx, uint32_t us);
} AudioTxMacroIo;

typedef struct {
    uint32_t mux[4], src[4], tx[4], cfg[4], vol[4];
    uint32_t mclk, fs_count, fs_broadcast;
} AudioTxReadback;

/* At most eight distinct clock/data pin pairs: quad claims all four (gpio 6/7, 8/9, 12/13, 17/18, function 1, 4 mA,
 * no pull, output enable on the clock). The caller maps every selected page before changing pins and retains all
 * mappings through restore. */
#define AUDIO_TX_PINS (2u * AUDIO_TX_DECS)
unsigned audio_txmacro_pins(AudioVaPin pins[AUDIO_TX_PINS]);
unsigned audio_txmacro_pin_apply(const AudioVaPinIo *io, const AudioVaPin *pins, AudioVaPinState *state, unsigned count);
unsigned audio_txmacro_pin_restore(const AudioVaPinIo *io, AudioVaPinState *state, unsigned count);

/* The quad route, on: the VA macro's clock part (the mclk, the FS counter, the broadcast, the DMIC reset released, all
 * four pair clocks at 2.4 MHz), then the TX macro's decimators (the mclk bit, the FS counter, the broadcast, DMIC
 * muxes 0x10/0x30/0x50/0x70, each decimator powered up with the gate sequence and its gain, unmuted last). gain: the
 * UCM-scale register (84 = 0 dB). Returns 0, -1 for a failed clock, -2 for a failed readback after cleanup, -3 if the
 * cleanup readback also failed. The VA readback names the clock part's registers (mux/src/tx/cfg untouched). */
int audio_txmacro_on(const AudioVaIo *va, const AudioTxMacroIo *tx, unsigned gain, AudioVaReadback *vrb, AudioTxReadback *rb);
/* Off: the TX decimators muted, then clockless, their muxes cleared, the DMIC pair clocks stopped, the TX macro's clock
 * part off, the VA macro's clock part off last. 0, or -1 when a readback disagrees. */
int audio_txmacro_off(const AudioVaIo *va, const AudioTxMacroIo *tx, AudioVaReadback *vrb, AudioTxReadback *rb);

#ifdef __cplusplus
}
#endif
#endif
