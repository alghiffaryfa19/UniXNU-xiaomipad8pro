// SPDX-License-Identifier: GPL-2.0-or-later
// Host tests of the TX macro's quad DMIC path (AudioTxMacro.c, mic-quad1) against register models of the VA macro's clock
// registers and the TX macro's first page with their reset values: the values (48 kHz, DEC0..3 <- DMIC0/2/4/6, the DMIC select,
// 150 Hz, Android's 0 dB gain 84, 2.4 MHz pair clocks, the DMIC reset released), the order (the VA clock part first, the TX
// macro's mclk before its FS counter, the muxes and the DMIC select before a decimator's clock, the decimators unmuted last,
// off: muted first, the VA macro's clock last), and the VA decimators' registers untouched, and the failure paths (a VA clock
// that does not stick, a TX clock that does not stick, a refused mux: torn down with the pins restorable), and the pins.
//   cc -std=c11 -Wall -Wextra -Werror txmacro_host.c ../AudioTxMacro.c ../AudioVa.c && ./a.out
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../AudioTxMacro.h"

static unsigned checks;
#define CHECK(x) do {if (!(x)) {fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1);} ++checks;} while (0)

enum {PG_VA, PG_TX};
struct Model {
    uint32_t va[0x1000 / 4], tx[0x1000 / 4];
    uint8_t page[1024];
    uint32_t log_off[1024], log_val[1024];
    uint64_t log_at[1024];
    unsigned writes;
    uint64_t now_us;
    int dead_va_clock, dead_tx_clock, bad_mux;
};
static struct Model m;

static uint32_t va_rd(void *ctx, uint32_t off)
{
    (void)ctx;
    if (off >= 0x1000 || off % 4) exit(2);
    return m.va[off / 4];
}
static void va_wr(void *ctx, uint32_t off, uint32_t v)
{
    (void)ctx;
    if (off >= 0x1000 || off % 4) exit(2);
    if (off == VA_MCLK_CONTROL && m.dead_va_clock) v &= ~1u;
    m.va[off / 4] = v;
    if (m.writes < 1024) {m.page[m.writes] = PG_VA; m.log_off[m.writes] = off; m.log_val[m.writes] = v; m.log_at[m.writes] = m.now_us;}
    m.writes++;
}
static uint32_t tx_rd(void *ctx, uint32_t off)
{
    (void)ctx;
    if (off >= 0x1000 || off % 4) exit(2);
    return m.tx[off / 4];
}
static void tx_wr(void *ctx, uint32_t off, uint32_t v)
{
    (void)ctx;
    if (off >= 0x1000 || off % 4) exit(2);
    if (off == TX_MCLK_CONTROL && m.dead_tx_clock) v &= ~1u;
    if (off == TX_ADC_MUX0_CFG0 && m.bad_mux) v &= ~0xf0u;
    m.tx[off / 4] = v;
    if (m.writes < 1024) {m.page[m.writes] = PG_TX; m.log_off[m.writes] = off; m.log_val[m.writes] = v; m.log_at[m.writes] = m.now_us;}
    m.writes++;
}
static void sl(void *ctx, uint32_t us) {(void)ctx; m.now_us += us;}
static const AudioVaIo va_io = {0, va_rd, va_wr, sl};
static const AudioTxMacroIo tx_io = {0, tx_rd, tx_wr, sl};
static AudioVaReadback vrb;
static AudioTxReadback rb;

static void reset_model(void)
{
    memset(&m, 0, sizeof m);
    m.va[VA_DMIC_CFG / 4] = 0x80;
    m.tx[TX_ADC_MUX0_CFG0 / 4] = 0;   // the muxes' reset
    for (unsigned d = 0; d < AUDIO_TX_DECS; ++d) {
        m.tx[TX_TX_CTL(d) / 4] = 0x04;
        m.tx[TX_TX_CFG0(d) / 4] = 0x10;
        m.tx[TX_TX_GATE(d) / 4] = 0x01;
    }
}

// The index of the first write to (page, off) whose value satisfies (v & mask) == want, from `from`; -1 if none.
static int find(unsigned from, uint8_t page, uint32_t off, uint32_t mask, uint32_t want)
{
    for (unsigned i = from; i < m.writes && i < 1024; ++i)
        if (m.page[i] == page && m.log_off[i] == off && (m.log_val[i] & mask) == want) return (int)i;
    return -1;
}
static int last_write(uint8_t page, uint32_t off)
{
    int at = -1;
    for (unsigned i = 0; i < m.writes && i < 1024; ++i) if (m.page[i] == page && m.log_off[i] == off) at = (int)i;
    return at;
}

static void testOn(void)
{
    reset_model();
    CHECK(audio_txmacro_on(&va_io, &tx_io, AUDIO_TX_GAIN_DEFAULT, &vrb, &rb) == 0);
    // the TX macro's final state: clocked, counting, broadcasting, the quad muxes, running and unmuted at 0 dB
    CHECK((m.tx[TX_MCLK_CONTROL / 4] & 1) && (m.tx[TX_FS_CNT_CONTROL / 4] & 3) == 1 && (m.tx[TX_TOP_CFG0 / 4] & 2));
    for (unsigned d = 0; d < AUDIO_TX_DECS; ++d) {
        CHECK(m.tx[(TX_ADC_MUX0_CFG0 + 8u * d) / 4] == 0x10u + 0x20u * d);   // DMIC0, DMIC2, DMIC4, DMIC6
        CHECK(!(m.tx[(TX_ADC_MUX0_CFG1 + 8u * d) / 4] & 1));                 // the MSM DMIC sources
        CHECK(m.tx[TX_TX_CTL(d) / 4] == (0x20 | 0x04));                      // clock on, unmuted, 48 kHz
        CHECK(m.tx[TX_TX_CFG0(d) / 4] == 0xd0);                              // DMIC select, 150 Hz, the reset's other bits
        CHECK(m.tx[TX_TX_VOL(d) / 4] == 0x00);                               // 84 = 0 dB
        CHECK(m.tx[TX_TX_GATE(d) / 4] == 0x01);                              // the zero gate off again, no change request left
    }
    // the VA macro's clock part: all four pairs at DIV4, the reset released, the mclk/FS/broadcast on
    for (unsigned p = 0; p < 4; ++p) CHECK(m.va[(VA_DMIC01_CTL + 4u * p) / 4] == 0x05);
    CHECK(!(m.va[VA_DMIC_CFG / 4] & 0x80));
    CHECK((m.va[VA_MCLK_CONTROL / 4] & 1) && (m.va[VA_FS_CNT_CONTROL / 4] & 3) == 1 && (m.va[VA_TOP_CFG0 / 4] & 2));
    // the VA decimators are NOT touched (the quad captures on the TX macro): no write to their registers at all
    for (unsigned i = 0; i < m.writes && i < 1024; ++i)
        if (m.page[i] == PG_VA)
            CHECK(m.log_off[i] == VA_MCLK_CONTROL || m.log_off[i] == VA_FS_CNT_CONTROL || m.log_off[i] == VA_TOP_CFG0 ||
                  m.log_off[i] == VA_DMIC_CFG || m.log_off[i] == VA_DMIC01_CTL || m.log_off[i] == VA_DMIC23_CTL ||
                  m.log_off[i] == VA_DMIC45_CTL || m.log_off[i] == VA_DMIC67_CTL);
    // the order: the VA clock part first (the mclk, the FS counter cleared then enabled, the broadcast, the pairs), then the TX macro
    CHECK(m.page[0] == PG_VA && m.log_off[0] == VA_MCLK_CONTROL && (m.log_val[0] & 1));
    const int va_clr = find(0, PG_VA, VA_FS_CNT_CONTROL, 3, 3), va_en = find(0, PG_VA, VA_FS_CNT_CONTROL, 3, 1);
    CHECK(va_clr > 0 && va_en > va_clr && find(0, PG_VA, VA_TOP_CFG0, 2, 2) > va_en);
    const int pairs = find(0, PG_VA, VA_DMIC01_CTL, 1, 1);
    CHECK(pairs > 0 && find(0, PG_VA, VA_DMIC67_CTL, 1, 1) > pairs);
    const int tx_mclk = find((unsigned)pairs, PG_TX, TX_MCLK_CONTROL, 1, 1);
    const int tx_clr = find((unsigned)tx_mclk, PG_TX, TX_FS_CNT_CONTROL, 3, 3), tx_en = find((unsigned)tx_mclk, PG_TX, TX_FS_CNT_CONTROL, 3, 1);
    CHECK(tx_mclk > pairs && tx_clr > tx_mclk && tx_en > tx_clr && find((unsigned)tx_en, PG_TX, TX_TOP_CFG0, 2, 2) > tx_en);
    for (unsigned d = 0; d < AUDIO_TX_DECS; ++d) {
        const int mux = find(0, PG_TX, TX_ADC_MUX0_CFG0 + 8u * d, 0xf0, 0x10u + 0x20u * d);
        const int sel = find(0, PG_TX, TX_TX_CFG0(d), 0x80, 0x80);
        const int clk = find(0, PG_TX, TX_TX_CTL(d), 0x20, 0x20);
        const int gate_on = find(0, PG_TX, TX_TX_GATE(d), 1, 0), gate_off = find((unsigned)gate_on + 1, PG_TX, TX_TX_GATE(d), 1, 1);
        const int req = find(0, PG_TX, TX_TX_GATE(d), 2, 2), req_end = find((unsigned)req + 1, PG_TX, TX_TX_GATE(d), 2, 0);
        CHECK(mux > 0 && sel > 0 && sel < clk);
        CHECK(clk >= 0 && gate_on > clk && req > gate_on && req_end > req && gate_off > req_end && gate_off < pairs + 4096);
        CHECK(m.log_at[req_end] - m.log_at[req] >= 1000 && m.log_at[gate_off] - m.log_at[gate_on] >= 3000);
        const int vol = last_write(PG_TX, TX_TX_VOL(d));
        CHECK(vol > gate_off && m.log_at[vol] - m.log_at[gate_off] >= 6000);
    }
    // unmuted last of all, after every decimator's gate dance
    for (unsigned d = 0; d < AUDIO_TX_DECS; ++d) {
        const int un = last_write(PG_TX, TX_TX_CTL(d));
        CHECK(un > 0 && !(m.log_val[un] & 0x10));
        for (unsigned e = 0; e < AUDIO_TX_DECS; ++e)
            CHECK(last_write(PG_TX, TX_TX_GATE(e)) < un || d == AUDIO_TX_DECS - 1);
    }
    CHECK(m.now_us >= 4 * 9000);
    // the readbacks agree with the model
    CHECK((rb.mclk & 1u) && (rb.fs_count & 3u) == 1u && (rb.fs_broadcast & 2u));
    CHECK(rb.mux[0] == 0x10 && rb.mux[1] == 0x30 && rb.mux[2] == 0x50 && rb.mux[3] == 0x70);
    CHECK(rb.tx[0] == 0x24 && rb.cfg[0] == 0xd0 && rb.vol[0] == 0);
    CHECK((vrb.mclk & 1u) && vrb.ctl[0] == 0x05 && vrb.ctl[3] == 0x05);
}

static void testOff(void)
{
    reset_model();
    CHECK(audio_txmacro_on(&va_io, &tx_io, AUDIO_TX_GAIN_DEFAULT, &vrb, &rb) == 0);
    const unsigned from = m.writes;
    CHECK(audio_txmacro_off(&va_io, &tx_io, &vrb, &rb) == 0);
    // muted first, then the decimators' clocks, the muxes, the pair clocks, the DMIC reset, the TX clock part, the VA clock last
    CHECK(m.page[from] == PG_TX && m.log_off[from] == TX_TX_CTL(0) && (m.log_val[from] & 0x10));
    for (unsigned d = 0; d < AUDIO_TX_DECS; ++d) CHECK(!(m.tx[TX_TX_CTL(d) / 4] & 0x20) && (m.tx[TX_TX_CTL(d) / 4] & 0x10));
    for (unsigned d = 0; d < AUDIO_TX_DECS; ++d) CHECK((m.tx[(TX_ADC_MUX0_CFG0 + 8u * d) / 4] & 0xf0) == 0);
    for (unsigned p = 0; p < 4; ++p) CHECK(m.va[(VA_DMIC01_CTL + 4u * p) / 4] == 0);
    CHECK(m.va[VA_DMIC_CFG / 4] == 0x80);
    CHECK(!(m.tx[TX_MCLK_CONTROL / 4] & 1) && !(m.tx[TX_FS_CNT_CONTROL / 4] & 1) && !(m.tx[TX_TOP_CFG0 / 4] & 2));
    CHECK(!(m.va[VA_MCLK_CONTROL / 4] & 1) && !(m.va[VA_FS_CNT_CONTROL / 4] & 1) && !(m.va[VA_TOP_CFG0 / 4] & 2));
    const int last_va_mclk = last_write(PG_VA, VA_MCLK_CONTROL);
    CHECK(last_va_mclk > (int)from);
    CHECK(last_write(PG_TX, TX_MCLK_CONTROL) < last_va_mclk && last_write(PG_VA, VA_DMIC01_CTL) < last_va_mclk);
    // the readbacks agree
    CHECK(!(rb.mclk & 1u) && !(rb.fs_broadcast & 2u));
    for (unsigned d = 0; d < AUDIO_TX_DECS; ++d) CHECK((rb.tx[d] & 0x30u) == 0x10u && !(rb.mux[d] & 0xf0u));
    CHECK(!(vrb.mclk & 1u) && !vrb.ctl[0] && !vrb.ctl[3]);
}

static void testDeadVaClock(void)
{
    reset_model();
    m.dead_va_clock = 1;
    CHECK(audio_txmacro_on(&va_io, &tx_io, AUDIO_TX_GAIN_DEFAULT, &vrb, &rb) == -1);
    // nothing but the VA clock's enable and its undo, nothing on the TX page, the DMICs held in reset
    for (unsigned i = 0; i < m.writes && i < 1024; ++i) {
        CHECK(m.page[i] == PG_VA);
        CHECK(m.log_off[i] == VA_MCLK_CONTROL || m.log_off[i] == VA_FS_CNT_CONTROL || m.log_off[i] == VA_TOP_CFG0);
    }
    CHECK(m.va[VA_DMIC_CFG / 4] == 0x80);
    for (unsigned p = 0; p < 4; ++p) CHECK(m.va[(VA_DMIC01_CTL + 4u * p) / 4] == 0);
    CHECK(!(m.tx[TX_MCLK_CONTROL / 4] & 1));
}

static void testDeadTxClock(void)
{
    reset_model();
    m.dead_tx_clock = 1;
    CHECK(audio_txmacro_on(&va_io, &tx_io, AUDIO_TX_GAIN_DEFAULT, &vrb, &rb) == -1);
    // the quad clock part is torn down: the pair clocks stopped, the DMICs held, both macros' clocks off
    for (unsigned p = 0; p < 4; ++p) CHECK(m.va[(VA_DMIC01_CTL + 4u * p) / 4] == 0);
    CHECK(m.va[VA_DMIC_CFG / 4] == 0x80);
    CHECK(!(m.va[VA_MCLK_CONTROL / 4] & 1) && !(m.tx[TX_MCLK_CONTROL / 4] & 1));
    // no decimator was powered up, none unmuted
    for (unsigned d = 0; d < AUDIO_TX_DECS; ++d) CHECK(!(m.tx[TX_TX_CTL(d) / 4] & 0x30u));
}

static void testBadMux(void)
{
    reset_model();
    m.bad_mux = 1;
    CHECK(audio_txmacro_on(&va_io, &tx_io, AUDIO_TX_GAIN_DEFAULT, &vrb, &rb) == -2);
    // the readback names the failure (DEC0's mux never took, the other three had when the verify ran, the decimators were up)
    CHECK(rb.mux[0] == 0 && rb.mux[1] == 0x30 && rb.mux[2] == 0x50 && rb.mux[3] == 0x70 && (rb.tx[0] & 0x30u) == 0x20u);
    // and the cleanup tore it all down again (the model's final registers): the decimators muted and clockless, the muxes
    // cleared, the pair clocks stopped, the DMICs held, both macros' clock parts off
    for (unsigned d = 0; d < AUDIO_TX_DECS; ++d) {
        CHECK((m.tx[TX_TX_CTL(d) / 4] & 0x30u) == 0x10u);
        CHECK(!(m.tx[(TX_ADC_MUX0_CFG0 + 8u * d) / 4] & 0xf0u));
    }
    CHECK(!(m.tx[TX_MCLK_CONTROL / 4] & 1) && !(m.tx[TX_TOP_CFG0 / 4] & 2));
    CHECK(!(m.va[VA_MCLK_CONTROL / 4] & 1) && !(m.va[VA_TOP_CFG0 / 4] & 2));
    for (unsigned p = 0; p < 4; ++p) CHECK(m.va[(VA_DMIC01_CTL + 4u * p) / 4] == 0);
    CHECK(m.va[VA_DMIC_CFG / 4] == 0x80);
}

static void testGainAndPins(void)
{
    // the UCM scale centred at 84 (0 dB), clamped like the VA's
    reset_model();
    CHECK(audio_txmacro_on(&va_io, &tx_io, 200, &vrb, &rb) == 0);
    for (unsigned d = 0; d < AUDIO_TX_DECS; ++d) CHECK(m.tx[TX_TX_VOL(d) / 4] == 0x28);   // clamped to +40 dB
    reset_model();
    CHECK(audio_txmacro_on(&va_io, &tx_io, 100, &vrb, &rb) == 0);
    for (unsigned d = 0; d < AUDIO_TX_DECS; ++d) CHECK(m.tx[TX_TX_VOL(d) / 4] == 0x10);

    // all four pairs' pins: the clock gpios with output enable, the data gpios without
    AudioVaPin pins[AUDIO_TX_PINS];
    CHECK(audio_txmacro_pins(pins) == 8);
    static const unsigned gpio[8] = {6, 7, 8, 9, 12, 13, 17, 18};
    for (unsigned i = 0; i < 8; ++i) {
        CHECK(pins[i].gpio == gpio[i] && pins[i].drive == !(i % 2));
        CHECK(pins[i].cfg == (i % 2 ? 0x044u : 0x244u));
    }
}

static uint32_t pin_regs[8][2];
static uint32_t pin_read(void *ctx, unsigned pin, unsigned off) {(void)ctx; return pin_regs[pin][off / 4];}
static void pin_write(void *ctx, unsigned pin, unsigned off, uint32_t value)
{
    if (ctx && pin == 1 && !off && value == 0x044) return;   // one refused claim, when asked
    pin_regs[pin][off / 4] = value;
}

static void testPinApply(void)
{
    for (unsigned fail = 0; fail < 2; ++fail) {
        AudioVaPinIo pin_io = {fail ? &m : NULL, pin_read, pin_write};
        AudioVaPin pins[AUDIO_TX_PINS];
        AudioVaPinState state[AUDIO_TX_PINS];
        const unsigned count = audio_txmacro_pins(pins);
        for (unsigned i = 0; i < count; ++i) {
            pin_regs[i][0] = 0x300 + i;
            pin_regs[i][1] = i % 2 ? 0 : 2;
        }
        CHECK(audio_txmacro_pin_apply(&pin_io, pins, state, count) == fail);
        CHECK(state[0].value == 2 && state[3].cfg == 0x044);   // clocks driven, data left input
        CHECK(audio_txmacro_pin_restore(&pin_io, state, count) == 0);
        for (unsigned i = 0; i < count; ++i)
            CHECK(pin_regs[i][0] == 0x300 + i && pin_regs[i][1] == (i % 2 ? 0u : 2u));
    }
}

int main(void)
{
    testOn();
    testOff();
    testDeadVaClock();
    testDeadTxClock();
    testBadMux();
    testGainAndPins();
    testPinApply();
    printf("PASS txmacro: %u checks\n", checks);
    return 0;
}
