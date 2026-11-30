/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "pogo_sm8750_backend.h"

/* Hardware references and board ownership requirements are in
 * docs/uefi-keyboard-input-analysis.md. GENI offsets/fields follow geni-se.h
 * and i2c-qcom-geni.c. TLMM fields follow pinctrl-sm8750.c and PianoPogoBoard. */
enum {
    SE6 = 0x00a98000, TLMM = 0x0f100000, GPIO_STRIDE = 0x1000,
    SE_OUTPUT = 0x024, SE_CGC = 0x028, SE_STATUS = 0x040, SE_M_CLK = 0x048,
    SE_IF_DISABLE = 0x064, SE_FW = 0x068, SE_CLK_SEL = 0x07c,
    SE_GRAN = 0x254, SE_DMA = 0x258, SE_TX_PACK0 = 0x260, SE_TX_PACK1 = 0x264,
    SE_TXLEN = 0x26c, SE_RXLEN = 0x270, SE_SCL = 0x278,
    SE_RX_PACK0 = 0x284, SE_RX_PACK1 = 0x288,
    SE_M_CMD = 0x600, SE_M_CTRL = 0x604, SE_M_IRQ = 0x610,
    SE_M_IRQ_EN = 0x614, SE_M_IRQ_CLEAR = 0x618, SE_S_IRQ = 0x640,
    SE_TX = 0x700, SE_RX = 0x780, SE_TX_STATUS = 0x800, SE_RX_STATUS = 0x804,
    SE_TX_WM = 0x80c, SE_RX_WM = 0x810, SE_RX_RFR = 0x814, SE_IOS = 0x908,
    SE_DMA_TX_IRQ = 0xc40, SE_DMA_RX_IRQ = 0xd40, SE_GSI = 0xe18, SE_IRQ = 0xe1c,
    SE_TX_HW = 0xe24, SE_RX_HW = 0xe28,
    M_ACTIVE = 1u, S_ACTIVE = 1u << 12, BUS_HIGH = 3u,
    IRQ_DONE = 1u, IRQ_CANCEL = 1u << 4, IRQ_ABORT = 1u << 5,
    IRQ_ERRORS = (7u << 1) | (0x3fu << 9) | (3u << 24) | (3u << 28),
    IRQ_WATERMARKS = (3u << 26) | (1u << 30),
    IRQ_TRANSFER = IRQ_DONE | IRQ_CANCEL | IRQ_ABORT | IRQ_ERRORS | IRQ_WATERMARKS,
    CMD_CANCEL = 4u, CMD_ABORT = 2u, STOP_STRETCH = 4u,
    OP_WRITE = 1u << 27, OP_READ = 2u << 27, OP_STOP = 7u << 27,
    TX_WORDS = 0x0fffffff, RX_WORDS = 0x01ffffff,
    GPIO_CTL = 0, GPIO_IO = 4, GPIO_IRQ_CFG = 8, GPIO_IRQ_LATCH = 12,
    GPIO_INPUT = 1u, GPIO_OUTPUT = 2u, GPIO_OE = 1u << 9,
    GPIO_EGPIO_PRESENT = 1u << 11, GPIO_EGPIO_ENABLE = 1u << 12,
    GPIO_CTL_FIELDS = 0x3ff | GPIO_EGPIO_ENABLE,
    GPIO_IRQ_ENABLE = 1u, GPIO_IRQ_RAW = 1u << 4, GPIO_IRQ_WAKE_ENABLE = 1u << 7,
    GPIO_IRQ_FIELDS = 0x1f | (7u << 8), GPIO_IRQ_RISING = GPIO_IRQ_RAW | 6u | (3u << 8),
    GPIO_HALL = 80,
    ROM_REG = 0x5c, ROM_ID = 0x04, ROM_STATE = 0x05, ROM_HEADER = 0x06,
    ROM_DATA = 0x07, ROM_VERIFY = 0x08, ROM_BOOT = 0x09,
    IMAGE_HEADER = 0x7fc0, IMAGE_CODE = 0x8000, MAX_CODE = 65536,
    HEADER_WIRE = 66, DATA_WIRE = 513, DATA_CHUNK = 503, ROM_GAP_US = 3000,
    RUNTIME_BUDGET_US = 4000, MIN_RUNTIME_US = 2200, RECOVERY_US = 1100,
    RECOVERY_PHASE_US = 250, POLL_LIMIT = 16384
};
#define RX_LAST (UINT32_C(1) << 31)

enum pin { SDA, SCL, RESET, SLEEP, STATUS, IRQ };
static const uint8_t pins[] = {56, 57, 188, 3, 95, 97};

enum phase {
    CLAIM, POWER, RESET_RELEASE, WAKE_RELEASE, ID_REQUEST, ID_READ,
    IDLE_REQUEST, IDLE_READ, HEADER, HEADER_REQUEST, HEADER_READ,
    DATA, VERIFY, VERIFY_REQUEST, VERIFY_READ, BOOT, ARM
};

static uint32_t read32(struct pogo_sm8750_backend *b, uintptr_t address)
{
    return b->platform->read32(b->context, address);
}

static void write32(struct pogo_sm8750_backend *b, uintptr_t address, uint32_t value)
{
    b->platform->write32(b->context, address, value);
}

static uint64_t now_us(struct pogo_sm8750_backend *b)
{
    return b->platform->now_us(b->context);
}

static uintptr_t gpio(unsigned number, unsigned offset)
{
    return TLMM + number * GPIO_STRIDE + offset;
}

static uint32_t se_read(struct pogo_sm8750_backend *b, unsigned offset)
{
    return read32(b, SE6 + offset);
}

static void se_write(struct pogo_sm8750_backend *b, unsigned offset, uint32_t value)
{
    write32(b, SE6 + offset, value);
}

static bool write_check(struct pogo_sm8750_backend *b, uintptr_t address, uint32_t value, uint32_t mask)
{
    write32(b, address, value);
    return (read32(b, address) & mask) == (value & mask);
}

static bool pin_mode(struct pogo_sm8750_backend *b, enum pin pin, uint32_t mode)
{
    uintptr_t ctl = gpio(pins[pin], GPIO_CTL);
    uint32_t saved = read32(b, ctl);
    b->pin_saved[pin] = saved;
    b->pins_changed |= 1u << pin;
    if (saved & GPIO_EGPIO_PRESENT)
        mode |= GPIO_EGPIO_ENABLE;
    return write_check(b, ctl, (saved & ~GPIO_CTL_FIELDS) | mode, GPIO_CTL_FIELDS);
}

static bool pin_drive(struct pogo_sm8750_backend *b, enum pin pin, bool high)
{
    return write_check(b, gpio(pins[pin], GPIO_IO), high ? GPIO_OUTPUT : 0, GPIO_OUTPUT);
}

static bool irq_available(struct pogo_sm8750_backend *b)
{
    /* Preserve an existing producer's interrupt and pending latch. */
    b->irq_saved = read32(b, gpio(pins[IRQ], GPIO_IRQ_CFG));
    return !(b->irq_saved & (GPIO_IRQ_ENABLE | GPIO_IRQ_RAW | GPIO_IRQ_WAKE_ENABLE)) &&
           !(read32(b, gpio(pins[IRQ], GPIO_IRQ_LATCH)) & 1u);
}

static bool setup_pins(struct pogo_sm8750_backend *b)
{
    return pin_drive(b, SLEEP, false) && pin_mode(b, SLEEP, GPIO_OE | 1u) &&
           pin_drive(b, RESET, false) && pin_mode(b, RESET, GPIO_OE) &&
           pin_mode(b, STATUS, 0) &&
           pin_mode(b, IRQ, read32(b, gpio(pins[IRQ], GPIO_CTL)) & 3u);
}

static bool quiet_irq(void *context)
{
    struct pogo_sm8750_backend *b = context;
    if (b->sealed) {
        b->stop_terms |= POGO_STOP_HARD_SEALED;
        return false;
    }
    b->poll_budget = false;
    if (!b->irq_changed)
        return true;
    b->irq_armed = false;
    bool ok = write_check(b, gpio(pins[IRQ], GPIO_IRQ_CFG), b->irq_saved, UINT32_MAX);
    if (!ok)
        b->stop_terms |= POGO_STOP_HARD_IRQ_CFG;
    bool latch = write_check(b, gpio(pins[IRQ], GPIO_IRQ_LATCH), 0, 1u);
    if (!latch)
        b->stop_terms |= POGO_STOP_SOFT_IRQ_LATCH;
    return latch && ok;
}

static bool sample(void *context, bool *status_high, bool *frame_ready)
{
    struct pogo_sm8750_backend *b = context;
    if (b->sealed || b->state != POGO_SM8750_READY || !b->irq_armed || b->broken)
        return false;
    b->poll_since = now_us(b);
    b->poll_budget = true;
    *status_high = (read32(b, gpio(pins[STATUS], GPIO_IO)) & GPIO_INPUT) != 0;
    bool edge = (read32(b, gpio(pins[IRQ], GPIO_IRQ_LATCH)) & 1u) != 0;
    *frame_ready = edge || (read32(b, gpio(pins[IRQ], GPIO_IO)) & GPIO_INPUT);
    if (edge)
        write32(b, gpio(pins[IRQ], GPIO_IRQ_LATCH), 0);
    return true;
}

static bool se_idle(struct pogo_sm8750_backend *b)
{
    return !(se_read(b, SE_STATUS) & (M_ACTIVE | S_ACTIVE)) &&
           !(se_read(b, SE_TX_STATUS) & TX_WORDS) && !(se_read(b, SE_RX_STATUS) & RX_WORDS);
}

/* IRQ routing is disabled first and restored last. Command, FIFO and W1C
 * registers are strobes, so only idle engines with no pending work qualify. */
static const uint16_t se_config[] = {
    SE_IRQ, SE_GSI, SE_OUTPUT, SE_CGC, SE_DMA, SE_CLK_SEL, SE_M_CLK, SE_SCL,
    SE_TX_PACK0, SE_TX_PACK1, SE_RX_PACK0, SE_RX_PACK1, SE_GRAN, SE_TX_WM,
    SE_RX_WM, SE_RX_RFR, SE_M_IRQ_EN, SE_TXLEN, SE_RXLEN
};
_Static_assert(sizeof se_config / sizeof se_config[0] ==
               sizeof ((struct pogo_sm8750_backend *)0)->se_saved / sizeof(uint32_t),
               "SE snapshot size");

static bool open_se(struct pogo_sm8750_backend *b)
{
    if (((se_read(b, SE_FW) >> 8) & 0xff) != 3 || (se_read(b, SE_IF_DISABLE) & 1u) ||
        !se_idle(b) || se_read(b, SE_M_IRQ) || se_read(b, SE_S_IRQ) ||
        se_read(b, SE_DMA_TX_IRQ) || se_read(b, SE_DMA_RX_IRQ))
        return false;
    uint32_t tx = se_read(b, SE_TX_HW), rx = se_read(b, SE_RX_HW);
    b->tx_depth = (tx >> 16) & 0xff;
    b->rx_depth = (rx >> 16) & 0xff;
    if (((tx >> 24) & 0x3f) != 32 || ((rx >> 24) & 0x3f) != 32 ||
        b->tx_depth < 4 || b->tx_depth > 64 || b->rx_depth < 4 || b->rx_depth > 64)
        return false;

    /* Fast-mode Plus timing at the two known source rates, four LSB-first
     * bytes per FIFO word. Leave one RX slot above the flow-control mark. */
    bool clk32 = b->source_hz == 32000000;
    const uint32_t values[] = {
        0, 0, se_read(b, SE_OUTPUT) | 0x7f, se_read(b, SE_CGC) | 0x7f,
        se_read(b, SE_DMA) & ~1u, 0, clk32 ? 0x21 : 0x11,
        clk32 ? (3u << 20) | (5u << 10) | 15u : (2u << 20) | (8u << 10) | 18u,
        0x0007f8fe, 0x000ffefe, 0x0007f8fe, 0x000ffefe, 0, 0,
        b->rx_depth - 2, b->rx_depth - 1, IRQ_TRANSFER, 0, 0
    };
    _Static_assert(sizeof values / sizeof values[0] == sizeof se_config / sizeof se_config[0],
                   "SE settings");
    for (unsigned i = 0; i < sizeof se_config / sizeof se_config[0]; ++i) {
        unsigned offset = se_config[i];
        b->se_saved[b->se_count++] = se_read(b, offset);
        if (!write_check(b, SE6 + offset, values[i], UINT32_MAX))
            return false;
    }
    return true;
}

static bool wait_inactive(struct pogo_sm8750_backend *b, uint64_t start, unsigned limit)
{
    uint64_t phase_start = now_us(b);
    for (unsigned n = 0; n < POLL_LIMIT; ++n) {
        if (!(se_read(b, SE_STATUS) & M_ACTIVE))
            return true;
        uint64_t now = now_us(b);
        if (now - start >= limit || now - phase_start >= RECOVERY_PHASE_US)
            break;
    }
    return false;
}

static bool cancel_owned(struct pogo_sm8750_backend *b, uint64_t start, unsigned limit)
{
    uint32_t active = se_read(b, SE_STATUS);
    if (active & S_ACTIVE)
        return false;
    if (active & M_ACTIVE) {
        if (!b->command_owned)
            return false;
        se_write(b, SE_M_CTRL, CMD_CANCEL);
        if (!wait_inactive(b, start, limit)) {
            se_write(b, SE_M_CTRL, CMD_ABORT);
            if (!wait_inactive(b, start, limit))
                return false;
        }
    }
    b->command_owned = false;
    se_write(b, SE_TX_WM, 0);
    for (unsigned n = 0; n < b->rx_depth && (se_read(b, SE_RX_STATUS) & RX_WORDS); ++n)
        (void)se_read(b, SE_RX);
    se_write(b, SE_M_IRQ_CLEAR, UINT32_MAX);
    return !se_read(b, SE_M_IRQ) && se_idle(b);
}

static bool recover(struct pogo_sm8750_backend *b, uint64_t start, unsigned limit)
{
    if (!cancel_owned(b, start, limit))
        return false;
    if (!b->bus_held && (se_read(b, SE_IOS) & BUS_HIGH) == BUS_HIGH)
        return true;

    /* A failed repeated START can leave the bus held after the write ended.
     * Issue the firmware's STOP opcode even when M_ACTIVE is already clear. */
    se_write(b, SE_M_CMD, OP_STOP);
    b->command_owned = true;
    bool stopped = false;
    uint64_t stop_start = now_us(b);
    for (unsigned n = 0; n < POLL_LIMIT; ++n) {
        uint32_t irq = se_read(b, SE_M_IRQ);
        if (irq & (IRQ_ERRORS | IRQ_CANCEL | IRQ_ABORT))
            break;
        if ((irq & IRQ_DONE) && !(se_read(b, SE_STATUS) & M_ACTIVE)) {
            stopped = true;
            break;
        }
        uint64_t now = now_us(b);
        if (now - start >= limit || now - stop_start >= RECOVERY_PHASE_US)
            break;
    }
    bool idle = cancel_owned(b, start, limit);
    bool clean = stopped && idle && (se_read(b, SE_IOS) & BUS_HIGH) == BUS_HIGH;
    b->bus_held = !clean;
    return clean;
}

static bool fifo_write(struct pogo_sm8750_backend *b, const uint8_t *data,
                       size_t bytes, size_t *sent)
{
    unsigned used = se_read(b, SE_TX_STATUS) & TX_WORDS;
    if (used > b->tx_depth)
        return false;
    for (unsigned free = b->tx_depth - used; free && *sent < bytes; --free) {
        uint32_t word = 0;
        for (unsigned shift = 0; shift < 32 && *sent < bytes; shift += 8)
            word |= (uint32_t)data[(*sent)++] << shift;
        se_write(b, SE_TX, word);
    }
    if (*sent == bytes)
        se_write(b, SE_TX_WM, 0);
    return true;
}

static bool fifo_read(struct pogo_sm8750_backend *b, uint8_t *data, size_t bytes, size_t *received)
{
    uint32_t status = se_read(b, SE_RX_STATUS);
    unsigned words = status & RX_WORDS;
    if (words > b->rx_depth)
        return false;
    for (; words; --words) {
        unsigned valid = words == 1 && (status & RX_LAST) ? (status >> 28) & 7u : 0;
        if (!valid)
            valid = 4;
        if (valid > 4 || valid > bytes - *received)
            return false;
        uint32_t word = se_read(b, SE_RX);
        for (unsigned byte = 0; byte < valid; ++byte)
            data[(*received)++] = (uint8_t)(word >> (byte * 8));
    }
    return true;
}

static bool run_phase(struct pogo_sm8750_backend *b, uint32_t command, const uint8_t *tx,
                      uint8_t *rx, size_t bytes, uint64_t start, unsigned limit)
{
    size_t transferred = 0;
    if (now_us(b) - start >= limit)
        return false;
    se_write(b, tx ? SE_TXLEN : SE_RXLEN, (uint32_t)bytes);
    if (command & STOP_STRETCH)
        b->bus_held = true;
    se_write(b, SE_M_CMD, command);
    b->command_owned = true;
    if (tx)
        se_write(b, SE_TX_WM, 1);
    for (unsigned n = 0; n < POLL_LIMIT && now_us(b) - start < limit; ++n) {
        uint32_t irq = se_read(b, SE_M_IRQ);
        if (irq & (IRQ_ERRORS | IRQ_CANCEL | IRQ_ABORT))
            break;
        if (rx && !fifo_read(b, rx, bytes, &transferred))
            break;
        if (irq & IRQ_DONE) {
            if (transferred != bytes)
                break;
            if (!se_idle(b))
                continue;
            se_write(b, SE_M_IRQ_CLEAR, irq);
            b->command_owned = false;
            return true;
        }
        if (tx && transferred < bytes && !fifo_write(b, tx, bytes, &transferred))
            break;
        if (irq & IRQ_WATERMARKS)
            se_write(b, SE_M_IRQ_CLEAR, irq & IRQ_WATERMARKS);
    }
    return false;
}

static int transfer(void *context, uint8_t address, const uint8_t *tx, size_t tx_bytes,
                    uint8_t *rx, size_t rx_bytes, unsigned timeout_us)
{
    struct pogo_sm8750_backend *b = context;
    if (b->sealed || b->broken || b->se_count != sizeof se_config / sizeof se_config[0] ||
        (b->state != POGO_SM8750_PREPARING && b->state != POGO_SM8750_READY) ||
        address != POGO_UEFI_ADDRESS || (!tx_bytes && !rx_bytes) || tx_bytes > DATA_WIRE ||
        rx_bytes > POGO_UEFI_FRAME_BYTES || (tx_bytes && !tx) || (rx_bytes && !rx) ||
        timeout_us <= RECOVERY_US)
        return -1;

    uint64_t start = now_us(b);
    if (b->state == POGO_SM8750_READY) {
        uint64_t used = b->poll_budget ? start - b->poll_since : 0;
        if (used > RUNTIME_BUDGET_US - MIN_RUNTIME_US)
            return POGO_UEFI_TRANSFER_DEFERRED;
        unsigned remaining = RUNTIME_BUDGET_US - (unsigned)used;
        if (timeout_us > remaining)
            timeout_us = remaining;
    }
    if (!se_idle(b)) {
        b->broken = true;
        return -1;
    }
    if ((se_read(b, SE_IOS) & BUS_HIGH) != BUS_HIGH)
        return -1;

    se_write(b, SE_M_IRQ_CLEAR, UINT32_MAX);
    unsigned work_us = timeout_us - RECOVERY_US;
    uint32_t target = (uint32_t)address << 9;
    bool ok = true;
    if (tx_bytes)
        ok = run_phase(b, OP_WRITE | target | (rx_bytes ? STOP_STRETCH : 0),
                       tx, NULL, tx_bytes, start, work_us);
    if (ok && rx_bytes)
        ok = run_phase(b, OP_READ | target, NULL, rx, rx_bytes, start, work_us);
    if (ok && (se_read(b, SE_IOS) & BUS_HIGH) == BUS_HIGH) {
        b->bus_held = false;
        return (int)rx_bytes;
    }
    if (!recover(b, start, timeout_us))
        b->broken = true;
    return -1;
}

static bool sleep_reset(void *context, unsigned settle_us)
{
    struct pogo_sm8750_backend *b = context;
    if (b->sealed) {
        b->stop_terms |= POGO_STOP_HARD_SEALED;
        return false;
    }
    bool sleep_ok = !(b->pins_changed & (1u << SLEEP)) || pin_drive(b, SLEEP, false);
    if (!sleep_ok)
        b->stop_terms |= POGO_STOP_HARD_SLEEP;
    bool reset_ok = !(b->pins_changed & (1u << RESET)) || pin_drive(b, RESET, false);
    if (!reset_ok)
        b->stop_terms |= POGO_STOP_HARD_RESET;
    bool settled = !b->rails_attempted || b->platform->stall_us(b->context, settle_us);
    if (!settled)
        b->stop_terms |= POGO_STOP_HARD_SETTLE;
    return sleep_ok && reset_ok && settled;
}

static bool release(void *context)
{
    struct pogo_sm8750_backend *b = context;
    if (b->sealed) {
        b->stop_terms |= POGO_STOP_HARD_SEALED;
        return false;
    }
    bool ok = !b->broken;
    if (b->broken)
        b->stop_terms |= POGO_STOP_SOFT_BROKEN;
    if (b->se_count) {
        bool m_idle = !(se_read(b, SE_STATUS) & (M_ACTIVE | S_ACTIVE));
        bool rx_idle = !(se_read(b, SE_RX_STATUS) & RX_WORDS);
        bool tx_idle = !(se_read(b, SE_TX_STATUS) & TX_WORDS);
        bool idle = m_idle && rx_idle && tx_idle && !b->command_owned;
        if (!m_idle)
            b->stop_terms |= POGO_STOP_SOFT_M_ACTIVE;
        if (!rx_idle)
            b->stop_terms |= POGO_STOP_SOFT_RX_WORDS;
        if (!tx_idle)
            b->stop_terms |= POGO_STOP_SOFT_TX_WORDS;
        if (b->command_owned)
            b->stop_terms |= POGO_STOP_SOFT_CMD_OWNED;
        bool ios_high = (se_read(b, SE_IOS) & BUS_HIGH) == BUS_HIGH;
        if (!ios_high)
            b->stop_terms |= POGO_STOP_SOFT_IOS_LOW;
        ok = idle && !b->bus_held && ios_high && ok;
        if (b->bus_held)
            b->stop_terms |= POGO_STOP_SOFT_BUS_HELD;
        /* Restoring configuration under an active sequencer is unsafe. */
        if (idle) {
            se_write(b, SE_M_IRQ_CLEAR, UINT32_MAX);
            bool irq_ok = !se_read(b, SE_M_IRQ);
            if (!irq_ok)
                b->stop_terms |= POGO_STOP_SOFT_M_IRQ;
            ok = irq_ok && ok;
            for (unsigned i = b->se_count; i > 0; --i) {
                if (!write_check(b, SE6 + se_config[i - 1], b->se_saved[i - 1], UINT32_MAX)) {
                    b->stop_terms |= POGO_STOP_SOFT_SE_RESTORE;
                    ok = false;
                }
            }
        } else {
            /* Contain what we still own before the clocks drop: abort the
             * master sequencer and silence its interrupts. Best effort; the
             * residue is safe because the MCU is in reset and XNU's keyboard
             * driver drives the bus in software and never touches the QUP. */
            se_write(b, SE_M_CTRL, CMD_ABORT);
            se_write(b, SE_M_IRQ_EN, 0);
            se_write(b, SE_M_IRQ_CLEAR, UINT32_MAX);
        }
        b->se_count = 0;
    }

    if (b->rails_attempted) {
        bool rails_ok = b->platform->restore_rails(b->context);
        if (!rails_ok)
            b->stop_terms |= POGO_STOP_HARD_RAILS;
        ok = rails_ok && ok;
        b->rails_attempted = false;
    }
    bool irq = quiet_irq(b);
    ok = irq && ok;
    b->irq_changed = false;

    /* Restore shared bus/inputs. Park the dedicated reset and sleep outputs
     * low so another owner starts with a stopped MCU. */
    for (unsigned i = sizeof pins; i > 0; --i) {
        unsigned pin = i - 1;
        if ((b->pins_changed & (1u << pin)) && pin != RESET && pin != SLEEP) {
            bool pin_ok = write_check(b, gpio(pins[pin], GPIO_CTL), b->pin_saved[pin], GPIO_CTL_FIELDS);
            if (!pin_ok)
                b->stop_terms |= POGO_STOP_HARD_PINS;
            ok = pin_ok && ok;
        }
    }
    b->pins_changed = 0;
    if (b->claimed) {
        bool released = b->platform->release(b->context);
        if (!released)
            b->stop_terms |= POGO_STOP_HARD_CLOCKS;
        ok = released && ok;
        b->claimed = false;
    }
    return ok;
}

static const struct pogo_uefi_io keyboard_io = {sample, transfer, quiet_irq, sleep_reset, release};

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put32(uint8_t *p, uint32_t value, bool little_endian)
{
    for (unsigned i = 0; i < 4; ++i)
        p[i] = (uint8_t)(value >> (8 * (little_endian ? i : 3 - i)));
}

bool pogo_sm8750_begin(struct pogo_sm8750_backend *b, const struct pogo_sm8750_platform *p,
                       void *context, uint32_t source_hz, const uint8_t *image, size_t image_bytes)
{
    if (b->sealed || b->state != POGO_SM8750_OFF || !p ||
        !p->read32 || !p->write32 || !p->now_us || !p->stall_us || !p->claim ||
        !p->enable_rails || !p->restore_rails || !p->release ||
        (source_hz != 19200000 && source_hz != 32000000) || !image || image_bytes < IMAGE_CODE + 4)
        return false;
    const uint8_t *header = image + IMAGE_HEADER;
    static const uint8_t magic[] = {'N', 'A', 'N', 'O', ' ', 'I', 'C'};
    for (unsigned i = 0; i < sizeof magic; ++i) {
        if (header[i] != magic[i])
            return false;
    }
    uint32_t bytes = le32(header + 48), byte_sum = 0, word_sum = 0;
    if (!bytes || (bytes & 3) || bytes > MAX_CODE || bytes > image_bytes - IMAGE_CODE)
        return false;
    const uint8_t *code = image + IMAGE_CODE;
    for (uint32_t i = 0; i < bytes; i += 4) {
        byte_sum += (uint32_t)code[i] + code[i + 1] + code[i + 2] + code[i + 3];
        word_sum += le32(code + i);
    }
    if (byte_sum != le32(header + 52))
        return false;
    b->platform = p;
    b->context = context;
    b->image = image;
    b->code_bytes = bytes;
    b->code_sum = word_sum;
    b->source_hz = source_hz;
    b->state = POGO_SM8750_PREPARING;
    return true;
}

static bool rom_write(struct pogo_sm8750_backend *b, const uint8_t *wire, size_t bytes)
{
    return transfer(b, POGO_UEFI_ADDRESS, wire, bytes, NULL, 0, POGO_UEFI_I2C_TIMEOUT_US) == 0;
}

static bool rom_command(struct pogo_sm8750_backend *b, uint8_t command)
{
    const uint8_t wire[] = {ROM_REG, command};
    return rom_write(b, wire, sizeof wire);
}

static bool rom_expect(struct pogo_sm8750_backend *b, uint8_t expected)
{
    const uint8_t reg = ROM_REG;
    uint8_t value;
    return transfer(b, POGO_UEFI_ADDRESS, &reg, 1, &value, 1, 4000) == 1 && value == expected;
}

/* Stock image and ROM wire layouts follow package/PianoKeyboard/Wn8030Piano.h. */
static bool send_header(struct pogo_sm8750_backend *b)
{
    uint8_t wire[HEADER_WIRE];
    for (unsigned i = 0; i < sizeof wire; ++i)
        wire[i] = 0;
    uint8_t *packet = wire + 1;
    const uint8_t *header = b->image + IMAGE_HEADER;
    wire[0] = ROM_REG;
    packet[0] = ROM_HEADER;
    for (unsigned i = 0; i < 7; ++i)
        packet[i + 1] = header[i];
    packet[8] = 0x40;
    packet[9] = 0x81;
    put32(packet + 10, 0x2345, true);
    put32(packet + 14, 0x40, true);
    put32(packet + 18, b->code_bytes, true);
    for (unsigned i = 0; i < 4; ++i) {
        packet[22 + i] = header[21 + i];
        packet[26 + i] = header[25 + i];
    }
    packet[30] = header[29];
    packet[31] = header[30];
    put32(packet + 53, b->code_sum, true);
    for (unsigned i = 1; i < 64; ++i)
        packet[64] = (uint8_t)(packet[64] + packet[i]);
    return rom_write(b, wire, sizeof wire);
}

static bool send_data(struct pogo_sm8750_backend *b)
{
    uint8_t wire[DATA_WIRE];
    uint32_t remain = b->code_bytes - b->code_offset;
    unsigned bytes = remain < DATA_CHUNK ? remain : DATA_CHUNK;
    wire[0] = ROM_REG;
    wire[1] = ROM_DATA;
    put32(wire + 2, b->code_offset, false);
    put32(wire + 6, bytes, false);
    for (unsigned i = 0; i < DATA_WIRE - 10; ++i)
        wire[10 + i] = i < bytes ? b->image[IMAGE_CODE + b->code_offset + i] : 0;
    if (!rom_write(b, wire, sizeof wire))
        return false;
    b->code_offset += bytes;
    return true;
}

enum pogo_sm8750_state pogo_sm8750_step(struct pogo_sm8750_backend *b)
{
    if (b->sealed || b->state != POGO_SM8750_PREPARING || now_us(b) - b->phase_since < b->delay_us)
        return b->state;
    unsigned next = b->phase + 1, delay = 0;
    bool ok = false;
    switch (b->phase) {
    case CLAIM:
        b->claimed = b->platform->claim(b->context);
        ok = b->claimed && irq_available(b) && open_se(b) && setup_pins(b);
        break;
    case POWER:
        b->rails_attempted = true;
        ok = b->platform->enable_rails(b->context) &&
             pin_mode(b, SDA, 1u << 2) && pin_mode(b, SCL, 1u << 2);
        delay = 5000;
        break;
    case RESET_RELEASE:
        ok = pin_drive(b, RESET, true);
        delay = 500000;
        break;
    case WAKE_RELEASE:
        ok = pin_drive(b, SLEEP, true);
        delay = 50000;
        break;
    case ID_REQUEST:
        ok = rom_command(b, ROM_ID);
        delay = ROM_GAP_US;
        break;
    case ID_READ:
        ok = rom_expect(b, 0xc8);
        break;
    case IDLE_REQUEST:
    case HEADER_REQUEST:
    case VERIFY_REQUEST:
        ok = rom_command(b, ROM_STATE);
        delay = ROM_GAP_US;
        break;
    case IDLE_READ:
        ok = rom_expect(b, 0);
        break;
    case HEADER:
        ok = send_header(b);
        delay = ROM_GAP_US;
        break;
    case HEADER_READ:
        ok = rom_expect(b, 1);
        break;
    case DATA:
        ok = send_data(b);
        if (b->code_offset < b->code_bytes)
            next = DATA;
        delay = ROM_GAP_US;
        break;
    case VERIFY:
        ok = rom_command(b, ROM_VERIFY);
        delay = ROM_GAP_US + 10000;
        break;
    case VERIFY_READ:
        ok = rom_expect(b, 3);
        break;
    case BOOT:
        ok = rom_command(b, ROM_BOOT);
        delay = ROM_GAP_US + 50000;
        break;
    case ARM:
        b->irq_changed = true;
        ok = write_check(b, gpio(pins[IRQ], GPIO_IRQ_CFG),
                         (b->irq_saved & ~GPIO_IRQ_FIELDS) | GPIO_IRQ_RISING, UINT32_MAX);
        if (ok) {
            /* An earlier latched edge is covered by the core's initial read. */
            write32(b, gpio(pins[IRQ], GPIO_IRQ_LATCH), 0);
            b->irq_armed = true;
            ok = pogo_uefi_kb_start(&b->keyboard, &keyboard_io, b);
        }
        if (ok) {
            b->image = NULL;
            b->state = POGO_SM8750_READY;
            return b->state;
        }
        break;
    }
    if (!ok) {
        b->image = NULL;
        b->state = POGO_SM8750_UNAVAILABLE;
    } else {
        b->phase = next;
        b->delay_us = delay;
        b->phase_since = now_us(b);
    }
    return b->state;
}

bool pogo_sm8750_lid_closed(struct pogo_sm8750_backend *b, bool *closed)
{
    if (b->sealed || b->state != POGO_SM8750_READY || !closed)
        return false;
    *closed = !(read32(b, gpio(GPIO_HALL, GPIO_IO)) & GPIO_INPUT);
    return true;
}

struct pogo_uefi_kb *pogo_sm8750_keyboard(struct pogo_sm8750_backend *b)
{
    return !b->sealed && b->state == POGO_SM8750_READY && b->keyboard.state == POGO_UEFI_RUNNING
           ? &b->keyboard : NULL;
}

bool pogo_sm8750_stop(struct pogo_sm8750_backend *b)
{
    if (b->state == POGO_SM8750_STOPPED || b->state == POGO_SM8750_OFF)
        return true;
    if (b->sealed || b->state == POGO_SM8750_STOP_FAILED)
        return false;

    bool ok;
    if (b->state == POGO_SM8750_READY) {
        ok = pogo_uefi_kb_quiesce(&b->keyboard);
    } else {
        bool irq = quiet_irq(b);
        bool reset = sleep_reset(b, POGO_UEFI_RESET_SETTLE_US);
        ok = release(b) && irq && reset;
    }
    b->image = NULL;
    /* A stop that executed the full containment but could not verify the
     * SE6 engine or gpio97 latch state (soft terms only) is degraded, not
     * unsafe: the MCU is in reset and cannot drive the bus, and XNU's
     * keyboard driver never touches the QUP. Only a hard term blocks. */
    if (ok || !(b->stop_terms & POGO_STOP_HARD)) {
        b->degraded = !ok;
        b->state = POGO_SM8750_STOPPED;
        return true;
    }
    b->state = POGO_SM8750_STOP_FAILED;
    return false;
}

bool pogo_sm8750_exit_boot_services(struct pogo_sm8750_backend *b)
{
    b->sealed = true;
    bool clean = b->state == POGO_SM8750_OFF || b->state == POGO_SM8750_STOPPED;
    return pogo_uefi_kb_exit_boot_services(&b->keyboard) && clean;
}
