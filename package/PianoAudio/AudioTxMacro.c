/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The TX macro's quad DMIC path: see AudioTxMacro.h. */
#include "AudioTxMacro.h"

static uint32_t rd(const AudioTxMacroIo *io, uint32_t off) {return io->read(io->ctx, off);}
static void wr(const AudioTxMacroIo *io, uint32_t off, uint32_t v) {io->write(io->ctx, off, v);}
static void field(const AudioTxMacroIo *io, uint32_t off, uint32_t mask, uint32_t value) {wr(io, off, (rd(io, off) & ~mask) | (value & mask));}
static void sleep_ms(const AudioTxMacroIo *io, uint32_t ms) {if (io->sleep_us) io->sleep_us(io->ctx, ms * 1000u);}

/* A TX decimator powered up: the same sequence AudioVa.c gives its two (the clock, the high-pass zero gate, the 150 Hz
 * cut-off asked for around a change request, the gate on again, the gain on the running decimator). */
static void decimator_up(const AudioTxMacroIo *io, unsigned d, uint8_t gain)
{
    field(io, TX_TX_CTL(d), 1u << 5, 1u << 5);
    field(io, TX_TX_GATE(d), 1u << 0, 0);
    sleep_ms(io, 1);
    if ((rd(io, TX_TX_CFG0(d)) >> 5 & 3u) != TX_HPF_150HZ) {
        field(io, TX_TX_CFG0(d), 3u << 5, TX_HPF_150HZ << 5);
        field(io, TX_TX_GATE(d), 1u << 1, 1u << 1);
        sleep_ms(io, 1);
        field(io, TX_TX_GATE(d), 1u << 1, 0);
    }
    sleep_ms(io, 1);
    field(io, TX_TX_GATE(d), 1u << 0, 1u << 0);
    sleep_ms(io, 6);
    wr(io, TX_TX_VOL(d), gain);
}

static void tx_clock_off(const AudioTxMacroIo *io)
{
    field(io, TX_MCLK_CONTROL, 1u, 0);
    field(io, TX_FS_CNT_CONTROL, 1u, 0);
    field(io, TX_TOP_CFG0, 1u << 1, 0);
}

/* The VA macro's clock part (AudioVa.c's own helpers are file-local there): the mclk, the FS counter, the broadcast,
 * the DMIC reset released, the pair clocks. pairs: the bit per VA_DMIC01/23/45/67_CTL. */
static void va_clock_field(const AudioVaIo *va, uint32_t off, uint32_t mask, uint32_t value)
{
    va->write(va->ctx, off, (va->read(va->ctx, off) & ~mask) | (value & mask));
}
static void va_clock_off(const AudioVaIo *va)
{
    va_clock_field(va, VA_MCLK_CONTROL, 1u, 0);
    va_clock_field(va, VA_FS_CNT_CONTROL, 1u, 0);
    va_clock_field(va, VA_TOP_CFG0, 1u << 1, 0);
}

static const uint32_t kPairCtl[] = {VA_DMIC01_CTL, VA_DMIC23_CTL, VA_DMIC45_CTL, VA_DMIC67_CTL};
static const uint32_t kQuadMux[AUDIO_TX_DECS] = {AUDIO_TX_QUAD_MUX};

unsigned audio_txmacro_pins(AudioVaPin pins[AUDIO_TX_PINS])
{
    static const unsigned clock_gpio[] = {6, 8, 12, 17};
    unsigned count = 0;
    for (unsigned p = 0; p < AUDIO_TX_DECS; ++p) {
        /* Function 1, 4 mA, no pull, with output enable on the clock: the stock dmicNN-default-state. */
        pins[count++] = (AudioVaPin){clock_gpio[p], 0x244, 1};
        pins[count++] = (AudioVaPin){clock_gpio[p] + 1, 0x044, 0};
    }
    return count;
}

unsigned audio_txmacro_pin_apply(const AudioVaPinIo *io, const AudioVaPin *pins, AudioVaPinState *state, unsigned count)
{
    return audio_va_pin_apply(io, pins, state, count);
}

unsigned audio_txmacro_pin_restore(const AudioVaPinIo *io, AudioVaPinState *state, unsigned count)
{
    return audio_va_pin_restore(io, state, count);
}

static void tx_readback(const AudioTxMacroIo *io, AudioTxReadback *rb)
{
    rb->mclk = rd(io, TX_MCLK_CONTROL);
    rb->fs_count = rd(io, TX_FS_CNT_CONTROL);
    rb->fs_broadcast = rd(io, TX_TOP_CFG0);
    for (unsigned d = 0; d < AUDIO_TX_DECS; ++d) {
        rb->mux[d] = rd(io, TX_ADC_MUX0_CFG0 + 8u * d);
        rb->src[d] = rd(io, TX_ADC_MUX0_CFG1 + 8u * d);
        rb->tx[d] = rd(io, TX_TX_CTL(d));
        rb->cfg[d] = rd(io, TX_TX_CFG0(d));
        rb->vol[d] = rd(io, TX_TX_VOL(d));
    }
}

int audio_txmacro_on(const AudioVaIo *va, const AudioTxMacroIo *tx, unsigned gain, AudioVaReadback *vrb, AudioTxReadback *rb)
{
    if (gain > AUDIO_TX_GAIN_MAX) gain = AUDIO_TX_GAIN_MAX;
    const uint8_t g = (uint8_t)((int)gain - 84);
    const uint32_t ctl = VA_DMIC_DIV4 << 1 | 1u;
    /* The VA macro clocks the shared DMIC bus: the mclk (verify), the FS counter, the broadcast, the reset, all four pairs. */
    va_clock_field(va, VA_MCLK_CONTROL, 1u, 1u);
    if (!(va->read(va->ctx, VA_MCLK_CONTROL) & 1u)) {
        va_clock_off(va);
        vrb->mclk = va->read(va->ctx, VA_MCLK_CONTROL);
        return -1;
    }
    va_clock_field(va, VA_FS_CNT_CONTROL, 3u, 3u);
    va_clock_field(va, VA_FS_CNT_CONTROL, 3u, 1u);
    va_clock_field(va, VA_TOP_CFG0, 1u << 1, 1u << 1);
    va_clock_field(va, VA_DMIC_CFG, 1u << 7, 0);
    for (unsigned p = 0; p < 4; ++p) va_clock_field(va, kPairCtl[p], 0xfu, ctl);
    /* The TX macro: mclk (verify), FS, broadcast, rate, the MSM-DMIC muxes, the DMIC select, then the decimators up. */
    field(tx, TX_MCLK_CONTROL, 1u, 1u);
    if (!(rd(tx, TX_MCLK_CONTROL) & 1u)) {
        for (unsigned p = 0; p < 4; ++p) va_clock_field(va, kPairCtl[p], 0xfu, 0);
        va_clock_field(va, VA_DMIC_CFG, 1u << 7, 1u << 7);
        va_clock_off(va);
        tx_readback(tx, rb);
        vrb->mclk = va->read(va->ctx, VA_MCLK_CONTROL);
        return -1;
    }
    field(tx, TX_FS_CNT_CONTROL, 3u, 3u);
    field(tx, TX_FS_CNT_CONTROL, 3u, 1u);
    field(tx, TX_TOP_CFG0, 1u << 1, 1u << 1);
    for (unsigned d = 0; d < AUDIO_TX_DECS; ++d) field(tx, TX_TX_CTL(d), 0xfu, TX_RATE_48K);
    for (unsigned d = 0; d < AUDIO_TX_DECS; ++d) field(tx, TX_ADC_MUX0_CFG1 + 8u * d, 1u, 0);
    for (unsigned d = 0; d < AUDIO_TX_DECS; ++d) field(tx, TX_ADC_MUX0_CFG0 + 8u * d, 0xf0u, kQuadMux[d]);
    for (unsigned d = 0; d < AUDIO_TX_DECS; ++d) {
        field(tx, TX_TX_CFG0(d), 1u << 7, 1u << 7);
        field(tx, TX_TX_CFG0(d), 3u << 1, 0);
    }
    for (unsigned d = 0; d < AUDIO_TX_DECS; ++d) decimator_up(tx, d, g);
    for (unsigned d = 0; d < AUDIO_TX_DECS; ++d) field(tx, TX_TX_CTL(d), 1u << 4, 0);

    tx_readback(tx, rb);
    vrb->mclk = va->read(va->ctx, VA_MCLK_CONTROL);
    vrb->fs_count = va->read(va->ctx, VA_FS_CNT_CONTROL);
    vrb->fs_broadcast = va->read(va->ctx, VA_TOP_CFG0);
    for (unsigned p = 0; p < 4; ++p) vrb->ctl[p] = va->read(va->ctx, kPairCtl[p]);
    int ok = (rb->mclk & 1u) && (rb->fs_count & 3u) == 1u && (rb->fs_broadcast & 2u);
    ok &= (vrb->mclk & 1u) && (vrb->fs_count & 3u) == 1u && (vrb->fs_broadcast & 2u);
    for (unsigned d = 0; d < AUDIO_TX_DECS; ++d)
        ok &= !(rb->src[d] & 1u) && (rb->mux[d] & 0xf0u) == kQuadMux[d] &&
              (rb->tx[d] & 0x3fu) == (0x20 | TX_RATE_48K) && (rb->cfg[d] & 0x80u) && (uint8_t)rb->vol[d] == g;
    for (unsigned p = 0; p < 4; ++p) ok &= (vrb->ctl[p] & 0xfu) == ctl;
    if (ok) return 0;
    AudioTxReadback stopped;
    return audio_txmacro_off(va, tx, vrb, &stopped) ? -3 : -2;
}

int audio_txmacro_off(const AudioVaIo *va, const AudioTxMacroIo *tx, AudioVaReadback *vrb, AudioTxReadback *rb)
{
    for (unsigned d = 0; d < AUDIO_TX_DECS; ++d) field(tx, TX_TX_CTL(d), 1u << 4, 1u << 4);
    for (unsigned d = 0; d < AUDIO_TX_DECS; ++d) field(tx, TX_TX_CTL(d), 1u << 5, 0);
    for (unsigned d = 0; d < AUDIO_TX_DECS; ++d) field(tx, TX_ADC_MUX0_CFG0 + 8u * d, 0xf0u, 0);
    for (unsigned p = 0; p < 4; ++p) {
        va_clock_field(va, kPairCtl[p], 1u, 0);
        va_clock_field(va, kPairCtl[p], 0xeu, 0);
    }
    va_clock_field(va, VA_DMIC_CFG, 1u << 7, 1u << 7);
    tx_clock_off(tx);
    va_clock_off(va);
    tx_readback(tx, rb);
    int ok = !((rb->mclk & 1u) || (rb->fs_broadcast & 2u));
    for (unsigned d = 0; d < AUDIO_TX_DECS; ++d) ok &= (rb->tx[d] & 0x30u) == 0x10u && !(rb->mux[d] & 0xf0u);
    vrb->mclk = va->read(va->ctx, VA_MCLK_CONTROL);
    for (unsigned p = 0; p < 4; ++p) vrb->ctl[p] = va->read(va->ctx, kPairCtl[p]);
    for (unsigned p = 0; p < 4; ++p) ok &= !(vrb->ctl[p] & 0xfu);
    ok &= !(vrb->mclk & 1u);
    return ok ? 0 : -1;
}
