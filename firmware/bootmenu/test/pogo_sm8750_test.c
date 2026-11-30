/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "pogo_sm8750_backend.h"
#include "uefi_picker_glue.h"

#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>

#include <assert.h>
#include <stdio.h>
#include <string.h>

enum {
    SE = 0x00a98000, TLMM = 0x0f100000, DEPTH = 4,
    CTL = 0, IO = 1, IRQ_CFG = 2, LATCH = 3,
    SLEEP = 3, SDA = 56, SCL = 57, HALL = 80, STATUS = 95, IRQ = 97, RESET = 188,
    M_STATUS = 0x040, FW = 0x068, IF_DISABLE = 0x064, CMD = 0x600, CTRL = 0x604,
    M_IRQ = 0x610, M_CLEAR = 0x618, TX = 0x700, RX = 0x780,
    TX_STATUS = 0x800, RX_STATUS = 0x804, IOS = 0x908,
    TX_LEN = 0x26c, RX_LEN = 0x270, TX_HW = 0xe24, RX_HW = 0xe28,
    DONE = 1, NACK = 1 << 10, WRITE = 1, READ = 2, STOP = 7,
    HEADER = 0x7fc0, CODE = 0x8000, CODE_BYTES = 508,
    FRAME = POGO_UEFI_FRAME_BYTES
};

enum fault { NONE, REJECT, STALL, SHORT_READ, STUCK, NACK_RESIDUE, HELD_AFTER_STRETCH };
static const unsigned saved_offsets[] = {
    0x024, 0x028, 0x048, 0x07c, 0x254, 0x258, 0x260, 0x264, TX_LEN, RX_LEN,
    0x278, 0x284, 0x288, 0x614, 0x80c, 0x810, 0x814, 0xe18, 0xe1c
};

struct fake {
    uint32_t se[0x4000 / 4], tlmm[RESET + 1][4];
    uint64_t us, last_rom_write, rails_at, reset_at, wake_at, boot_at;
    unsigned reads, writes, claims, rail_calls, rail_restores, releases, stalls;
    unsigned commands, cancels, aborts, stops, phase, expected, tx_words, sent;
    unsigned rx_available, rx_used, rx_pop, rx_high_water;
    unsigned rom_command, rom_state, blocks, loaded, reads68, power_on, power_off;
    unsigned frame_in, frame_out, con_reads, con_at;
    uint8_t incoming[FRAME], wire[513], frames[24][FRAME], reg;
    uint8_t image[CODE + CODE_BYTES];
    enum fault next_fault, fault;
    unsigned fault_op, gran_writes, irq_en_zero_writes;
    bool held, stretch, owned, rails, running, reject_claim, reject_rails, bad_restore;
    bool reject_verify, freeze_clock;
    bool latch_sticky, ios_low_when_asleep, se_restore_mismatch, pending_se_mismatch;
    bool flip_reset_io, flip_sleep_io, flip_status_ctl, flip_irq_cfg;
    bool reject_release, fail_stall, pending_stop_fail;
    uintptr_t drop_write;
    EFI_INPUT_KEY con_key;
};

static uint32_t get32(const uint8_t *p, bool little)
{
    uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i)
        value = (value << 8) | p[little ? 3 - i : i];
    return value;
}

static uint8_t sum(const uint8_t *p, unsigned bytes)
{
    unsigned value = 0;
    for (unsigned i = 0; i < bytes; ++i)
        value += p[i];
    return (uint8_t)value;
}

static void complete_write(struct fake *f)
{
    f->reg = f->wire[0];
    if (f->stretch) {
        assert(f->expected == 1);
        f->held = true;
        return;
    }
    if (f->reg == 0x4c) {
        assert(f->running && f->expected == 67 && f->wire[7] == 0x25 && f->wire[8] == 1);
        assert(sum(f->wire + 3, 7) == f->wire[10]);
        assert(f->wire[9] <= 1);
        if (f->wire[9])
            ++f->power_on;
        else
            ++f->power_off;
        for (unsigned i = 11; i < 67; ++i)
            assert(f->wire[i] == 0);
        return;
    }
    assert(f->reg == 0x5c && !f->running && f->expected >= 2);
    assert(f->us - f->wake_at >= 50000);
    assert(!f->last_rom_write || f->us - f->last_rom_write >= 3000);
    f->last_rom_write = f->us;
    f->rom_command = f->wire[1];
    switch (f->rom_command) {
    case 0x04:
    case 0x05:
        assert(f->expected == 2);
        break;
    case 0x06: {
        assert(f->expected == 66 && f->rom_state == 0 && !memcmp(f->wire + 2, "NANO IC", 7));
        assert(get32(f->wire + 11, true) == 0x2345 && get32(f->wire + 15, true) == 0x40);
        assert(f->wire[9] == 0x40 && f->wire[10] == 0x81);
        assert(get32(f->wire + 19, true) == CODE_BYTES);
        assert(!memcmp(f->wire + 23, f->image + HEADER + 21, 10));
        uint32_t word_sum = 0;
        for (unsigned i = 0; i < CODE_BYTES; i += 4)
            word_sum += get32(f->image + CODE + i, true);
        assert(get32(f->wire + 54, true) == word_sum);
        assert(sum(f->wire + 2, 63) == f->wire[65]);
        f->rom_state = 1;
        break;
    }
    case 0x07: {
        assert(f->expected == 513 && f->rom_state == 1);
        unsigned length = f->blocks ? CODE_BYTES - 503 : 503;
        assert(get32(f->wire + 2, false) == f->loaded);
        assert(get32(f->wire + 6, false) == length);
        assert(!memcmp(f->wire + 10, f->image + CODE + f->loaded, length));
        for (unsigned i = 10 + length; i < 513; ++i)
            assert(f->wire[i] == 0);
        f->loaded += length;
        ++f->blocks;
        break;
    }
    case 0x08:
        assert(f->expected == 2 && f->loaded == CODE_BYTES);
        f->rom_state = f->reject_verify ? 2 : 3;
        break;
    case 0x09:
        assert(f->expected == 2 && f->rom_state == 3);
        f->running = true;
        f->boot_at = f->us;
        break;
    default:
        assert(false);
    }
}

/* Advance the bus on IRQ reads. The small FIFO forces both PIO directions
 * through multiple refills and puts a tail word in the FIFO on CMD_DONE. */
static void tick_wire(struct fake *f)
{
    if (f->phase && (f->fault == REJECT || f->fault == NACK_RESIDUE)) {
        /* The error leaves a stale word queued in the TX FIFO. */
        if (f->fault == NACK_RESIDUE)
            f->tx_words = 1;
        f->se[M_IRQ / 4] |= NACK;
        return;
    }
    if (f->phase == WRITE) {
        if (f->fault == STALL || f->fault == STUCK)
            return;
        f->us += f->tx_words * 36;
        f->tx_words = 0;
        if (f->sent == f->expected) {
            complete_write(f);
            f->phase = 0;
            f->se[M_IRQ / 4] |= DONE;
        }
    } else if (f->phase == READ) {
        unsigned limit = f->expected;
        if (f->fault == SHORT_READ)
            limit -= 1;
        if (f->fault == STALL || f->fault == STUCK || f->fault == HELD_AFTER_STRETCH) {
            /* A timeout can leave unread data for recovery to drain. */
            f->rx_available = 0;
            return;
        }
        while ((f->rx_available - f->rx_used + 3) / 4 < DEPTH && f->rx_available < limit) {
            unsigned n = limit - f->rx_available;
            n = n < 4 ? n : 4;
            f->rx_available += n;
            f->us += n * 9;
        }
        unsigned level = (f->rx_available - f->rx_used + 3) / 4;
        if (level > f->rx_high_water)
            f->rx_high_water = level;
        if (f->rx_available == limit) {
            f->phase = 0;
            f->held = false;
            f->se[M_IRQ / 4] |= DONE;
        }
    }
}

static uint32_t read32(void *context, uintptr_t address)
{
    struct fake *f = context;
    assert(f->owned);
    ++f->reads;
    ++f->us;
    if (address >= TLMM) {
        unsigned delta = (unsigned)(address - TLMM);
        assert(delta / 0x1000 <= RESET && delta % 0x1000 <= 12 && delta % 4 == 0);
        uint32_t value = f->tlmm[delta / 0x1000][delta % 0x1000 / 4];
        /* Fault injections for hard stop-term coverage. */
        if (f->flip_reset_io && delta == RESET * 0x1000 + 1 * 4)
            value |= 2u;
        if (f->flip_sleep_io && delta == SLEEP * 0x1000 + 1 * 4)
            value |= 2u;
        if (f->flip_status_ctl && delta == STATUS * 0x1000)
            value ^= 2u;
        if (f->flip_irq_cfg && delta == IRQ * 0x1000 + 2 * 4)
            value ^= 0x10u;
        return value;
    }
    assert(address >= SE && address < SE + 0x4000 && address % 4 == 0);
    unsigned offset = (unsigned)(address - SE);
    switch (offset) {
    case M_STATUS: return f->se[offset / 4] | (f->phase != 0);
    case M_IRQ:
        tick_wire(f);
        break;
    case TX_STATUS: return f->tx_words;
    case RX_STATUS: {
        unsigned bytes = f->rx_available - f->rx_used;
        uint32_t last = !f->phase && bytes ? (UINT32_C(1) << 31) | ((bytes % 4) << 28) : 0;
        return last | ((bytes + 3) / 4);
    }
    case RX: {
        unsigned bytes = f->rx_available - f->rx_used;
        assert(bytes);
        ++f->rx_pop;
        uint32_t word = 0;
        for (unsigned i = 0; i < 4 && i < bytes; ++i)
            word |= (uint32_t)f->incoming[f->rx_used++] << (i * 8);
        return word;
    }
    case IOS:
        if (!f->held && f->ios_low_when_asleep && !(f->tlmm[SLEEP][IO] & 2))
            return 1u; /* Bus sinks once sleep is asserted. */
        return f->held ? 1u : f->se[offset / 4];
    default: break;
    }
    if (f->pending_se_mismatch && offset == 0x254) {
        f->pending_se_mismatch = false;
        return f->se[offset / 4] ^ 0x80000000u; /* GRAN reads back corrupted. */
    }
    return f->se[offset / 4];
}

static void start_cmd(struct fake *f, uint32_t word)
{
    assert(!f->phase);
    ++f->commands;
    f->phase = word >> 27;
    f->fault = NONE;
    if (f->phase == f->fault_op) {
        f->fault = f->next_fault;
        f->next_fault = NONE;
    }
    if (f->phase == STOP) {
        assert(!((word >> 9) & 0x7f));
        ++f->stops;
        f->phase = 0;
        if (f->pending_stop_fail) {
            /* The bus stays held: STOP never completes. */
            f->pending_stop_fail = false;
            return;
        }
        f->held = false;
        f->se[M_IRQ / 4] |= DONE;
        return;
    }
    assert(((word >> 9) & 0x7f) == 0x4c && f->rails);
    assert((f->tlmm[SDA][CTL] & 0x23c) == 4 && (f->tlmm[SCL][CTL] & 0x23c) == 4);
    assert((f->tlmm[SLEEP][IO] & 2) && (f->tlmm[RESET][IO] & 2));
    assert(f->se[0xe1c / 4] == 0 && f->se[0xe18 / 4] == 0 && !(f->se[0x258 / 4] & 1));
    if (f->phase == WRITE) {
        assert(!f->held && !f->tx_words);
        f->expected = f->se[TX_LEN / 4];
        f->sent = 0;
        f->stretch = (word & 4) != 0;
        assert(f->expected && f->expected <= sizeof f->wire);
    } else {
        assert(f->phase == READ && !(word & 4) && f->held);
        f->expected = f->se[RX_LEN / 4];
        assert(f->expected && f->expected <= sizeof f->incoming);
        f->rx_used = f->rx_available = 0;
        memset(f->incoming, 0, sizeof f->incoming);
        if (f->reg == 0x5c) {
            assert(f->expected == 1 && f->us - f->last_rom_write >= 3000);
            f->incoming[0] = f->rom_command == 0x04 ? 0xc8 : (uint8_t)f->rom_state;
        } else {
            assert(f->reg == 0x4c && f->running && f->expected == FRAME);
            assert(f->us - f->boot_at >= 50000);
            ++f->reads68;
            if (f->fault == NONE && f->frame_out < f->frame_in)
                memcpy(f->incoming, f->frames[f->frame_out++], FRAME);
        }
    }
}

static void write32(void *context, uintptr_t address, uint32_t value)
{
    struct fake *f = context;
    assert(f->owned);
    ++f->writes;
    ++f->us;
    if (address == f->drop_write)
        return;
    if (address >= TLMM) {
        unsigned delta = (unsigned)(address - TLMM);
        unsigned pin = delta / 0x1000, reg = delta % 0x1000 / 4;
        assert(pin <= RESET && pin != HALL && reg < 4);
        if (reg == LATCH) {
            assert(pin == IRQ && value == 0);
            if (!f->latch_sticky)
                f->tlmm[pin][reg] = value;
            return;
        } else if (reg == IRQ_CFG) {
            assert(pin == IRQ && !(value & 1u)); /* No GIC delivery. */
        } else if (reg == IO) {
            assert(pin == RESET || pin == SLEEP);
            if (value & 2) {
                if (pin == RESET) {
                    assert(f->us - f->rails_at >= 5000);
                    f->reset_at = f->us;
                } else {
                    assert(f->us - f->reset_at >= 500000);
                    f->wake_at = f->us;
                }
            }
            value |= f->tlmm[pin][IO] & 1u;
        }
        f->tlmm[pin][reg] = value;
        return;
    }

    assert(address >= SE && address < SE + 0x4000 && address % 4 == 0);
    unsigned offset = (unsigned)(address - SE);
    switch (offset) {
    case CMD:
        start_cmd(f, value);
        return;
    case M_CLEAR:
        f->se[M_IRQ / 4] &= ~value;
        return;
    case CTRL:
        /* Cancel/abort during recovery; ABORT also contains a stuck engine
         * at release, where the sequencer may already be inactive. */
        assert(value == 2 || value == 4);
        if (value == 4)
            ++f->cancels;
        else
            ++f->aborts;
        if (value == 2 && f->fault == HELD_AFTER_STRETCH)
            f->pending_stop_fail = true;
        if (f->fault != STUCK && ((f->fault != STALL && f->fault != HELD_AFTER_STRETCH) || value == 2)) {
            if ((f->fault == STALL || f->fault == HELD_AFTER_STRETCH) && f->phase == READ)
                f->rx_available = 4;
            f->phase = 0;
            /* The stale NACK_RESIDUE word survives cancel and abort. */
            if (f->fault != NACK_RESIDUE)
                f->tx_words = 0;
        }
        return;
    case TX:
        assert(f->phase == WRITE && f->tx_words < DEPTH);
        ++f->tx_words;
        for (unsigned i = 0; i < 4; ++i) {
            uint8_t byte = (uint8_t)(value >> (8 * i));
            if (f->sent < f->expected)
                f->wire[f->sent++] = byte;
            else
                assert(byte == 0);
        }
        return;
    default:
        /* Release containment silences M_IRQ_EN with a stuck sequencer. */
        assert(!f->phase || offset == 0x80c || offset == 0x614);
        f->se[offset / 4] = value;
        if (offset == 0x614 && value == 0)
            ++f->irq_en_zero_writes;
        if (offset == 0x254 && ++f->gran_writes == 2 && f->se_restore_mismatch)
            f->pending_se_mismatch = true;
    }
}

static uint64_t now_us(void *context)
{
    const struct fake *f = context;
    return f->freeze_clock ? 0 : f->us;
}

static bool stall_us(void *context, unsigned us)
{
    struct fake *f = context;
    assert(f->owned && !(f->tlmm[RESET][IO] & 2) && !(f->tlmm[SLEEP][IO] & 2));
    assert(us == 10000);
    f->us += us;
    ++f->stalls;
    return !f->fail_stall;
}

static bool claim(void *context)
{
    struct fake *f = context;
    assert(!f->owned && !f->rails);
    ++f->claims;
    f->owned = !f->reject_claim;
    return f->owned;
}

static bool enable_rails(void *context)
{
    struct fake *f = context;
    assert(f->owned && !f->rails);
    assert((f->tlmm[RESET][CTL] & 0x200) && (f->tlmm[SLEEP][CTL] & 0x200));
    assert(!(f->tlmm[RESET][IO] & 2) && !(f->tlmm[SLEEP][IO] & 2));
    ++f->rail_calls;
    f->rails = true; /* Exercise restore even if only part of the vote took. */
    f->rails_at = f->us;
    return !f->reject_rails;
}

static bool restore_rails(void *context)
{
    struct fake *f = context;
    assert(f->owned && f->rails && f->stalls && !(f->tlmm[IRQ][IRQ_CFG] & 0x11));
    ++f->rail_restores;
    f->rails = false;
    return !f->bad_restore;
}

static bool release_claim(void *context)
{
    struct fake *f = context;
    assert(f->owned && !f->rails);
    f->owned = false;
    ++f->releases;
    return !f->reject_release;
}

static const struct pogo_sm8750_platform platform = {
    read32, write32, now_us, stall_us, claim, enable_rails, restore_rails, release_claim
};

static void init_fake(struct fake *f)
{
    memset(f, 0, sizeof *f);
    f->se[FW / 4] = 0x301;
    f->se[TX_HW / 4] = f->se[RX_HW / 4] = (32u << 24) | (DEPTH << 16);
    f->se[IOS / 4] = 3;
    for (unsigned i = 0; i < sizeof saved_offsets / sizeof saved_offsets[0]; ++i)
        f->se[saved_offsets[i] / 4] = i + 1;
    for (unsigned pin = 0; pin <= RESET; ++pin)
        f->tlmm[pin][CTL] = 0x2842u | (1u << 11);
    f->tlmm[IRQ][IRQ_CFG] = 0x104;
    f->tlmm[HALL][IO] = 1;
    memcpy(f->image + HEADER, "NANO IC", 7);
    for (unsigned i = 21; i <= 30; ++i)
        f->image[HEADER + i] = (uint8_t)i;
    unsigned byte_sum = 0;
    for (unsigned i = 0; i < CODE_BYTES; ++i) {
        f->image[CODE + i] = (uint8_t)(i * 11);
        byte_sum += f->image[CODE + i];
    }
    for (unsigned i = 0; i < 4; ++i) {
        f->image[HEADER + 48 + i] = (uint8_t)(CODE_BYTES >> (8 * i));
        f->image[HEADER + 52 + i] = (uint8_t)(byte_sum >> (8 * i));
    }
}

static void begin(struct fake *f, struct pogo_sm8750_backend *b)
{
    assert(pogo_sm8750_begin(b, &platform, f, 19200000, f->image, sizeof f->image));
    assert(!f->claims);
}

static void prepare(struct fake *f, struct pogo_sm8750_backend *b, enum pogo_sm8750_state goal)
{
    begin(f, b);
    for (unsigned i = 0; i < 100 && b->state == POGO_SM8750_PREPARING; ++i) {
        (void)pogo_sm8750_step(b);
        unsigned writes = f->writes, commands = f->commands;
        if (b->delay_us && b->state == POGO_SM8750_PREPARING) {
            (void)pogo_sm8750_step(b);
            assert(f->writes == writes && f->commands == commands);
            f->us += b->delay_us;
        }
    }
    assert(b->state == goal);
    if (goal == POGO_SM8750_READY) {
        assert(f->running && f->blocks == 2 && !f->phase && !f->held);
        assert((f->tlmm[IRQ][IRQ_CFG] & 0x71f) == 0x316);
    }
}

static void check_clean(const struct fake *f)
{
    assert(!f->owned && !f->rails && !f->phase && !f->held && !f->se[M_IRQ / 4]);
    assert(!f->tx_words && f->rx_used == f->rx_available);
    assert(f->releases == 1 && f->rail_restores == 1 && f->stalls == 1);
    for (unsigned i = 0; i < sizeof saved_offsets / sizeof saved_offsets[0]; ++i)
        assert(f->se[saved_offsets[i] / 4] == i + 1);
    assert(f->tlmm[SDA][CTL] == 0x2842 && f->tlmm[SCL][CTL] == 0x2842);
    assert(f->tlmm[STATUS][CTL] == 0x2842 && f->tlmm[IRQ][CTL] == 0x2842);
    assert(f->tlmm[IRQ][IRQ_CFG] == 0x104 && !f->tlmm[IRQ][LATCH]);
    assert((f->tlmm[RESET][CTL] & 0x200) && (f->tlmm[SLEEP][CTL] & 0x200));
    assert(!(f->tlmm[RESET][IO] & 2) && !(f->tlmm[SLEEP][IO] & 2));
}

static void add_frame(struct fake *f, int attach, uint8_t first, uint8_t second)
{
    assert(f->frame_in < sizeof f->frames / sizeof f->frames[0]);
    uint8_t *frame = f->frames[f->frame_in++];
    frame[0] = 0x57;
    frame[1] = (uint8_t)f->frame_in;
    frame[2] = 0x39;
    unsigned at = 3;
    if (attach >= 0) {
        frame[at] = 0x22;
        frame[at + 2] = 0x38;
        frame[at + 3] = 0x80;
        frame[at + 4] = 0xa2;
        frame[at + 9] = (uint8_t)attach;
        at += 16;
    }
    if (attach != 0) {
        frame[at] = 5;
        frame[at + 3] = first;
        frame[at + 4] = second;
    }
    frame[FRAME - 1] = sum(frame + 2, FRAME - 3);
    f->tlmm[IRQ][LATCH] = 1;
}

static void test_lifecycle(void)
{
    struct fake f;
    init_fake(&f);
    struct pogo_sm8750_backend b = {0};
    prepare(&f, &b, POGO_SM8750_READY);
    struct pogo_uefi_kb *kb = pogo_sm8750_keyboard(&b);
    assert(kb && !kb->attached);
    bool closed;
    assert(pogo_sm8750_lid_closed(&b, &closed) && !closed);
    f.tlmm[HALL][IO] = 0;
    assert(pogo_sm8750_lid_closed(&b, &closed) && closed && !kb->attached);

    /* No attached report, even though status changes and the hall is closed. */
    f.tlmm[STATUS][IO] = 1;
    uint64_t start = f.us;
    pogo_uefi_kb_poll(kb, 0);
    assert(f.us - start < 5000 && !kb->attached && !f.power_on);
    add_frame(&f, 1, 0x50, 0x4f);
    pogo_uefi_kb_poll(kb, 1);
    assert(kb->attached && !f.tlmm[IRQ][LATCH] && f.rx_high_water == DEPTH);
    struct pogo_uefi_key key;
    assert(pogo_uefi_kb_read_key(kb, &key) == EFI_SUCCESS && key.key.ScanCode == SCAN_LEFT);
    assert(pogo_uefi_kb_read_key(kb, &key) == EFI_SUCCESS && key.key.ScanCode == SCAN_RIGHT);
    assert(f.power_on == 1);

    pogo_uefi_kb_poll(kb, 12001);
    assert(f.power_on == 2);
    add_frame(&f, -1, 0x28, 0);
    add_frame(&f, 0, 0, 0);
    pogo_uefi_kb_poll(kb, 12002);
    assert(!kb->attached && pogo_uefi_kb_read_key(kb, &key) == EFI_NOT_READY);
    add_frame(&f, 1, 0, 0);
    pogo_uefi_kb_poll(kb, 12003);
    assert(kb->attached && f.power_on == 3);

    assert(pogo_sm8750_stop(&b) && f.power_off == 1);
    check_clean(&f);
    unsigned writes = f.writes, reads = f.reads;
    assert(pogo_sm8750_stop(&b) && pogo_sm8750_exit_boot_services(&b));
    assert(pogo_sm8750_exit_boot_services(&b) && !pogo_sm8750_keyboard(&b));
    assert(!pogo_sm8750_lid_closed(&b, &closed));
    assert(!pogo_sm8750_begin(&b, &platform, &f, 19200000, f.image, sizeof f.image));
    pogo_uefi_kb_poll(kb, 30000);
    assert(f.writes == writes && f.reads == reads);
}

static void test_recovery(void)
{
    struct fake f;
    init_fake(&f);
    struct pogo_sm8750_backend b = {0};
    prepare(&f, &b, POGO_SM8750_READY);
    struct pogo_uefi_kb *kb = pogo_sm8750_keyboard(&b);
    struct pogo_uefi_key key;
    const enum fault faults[] = {REJECT, STALL, SHORT_READ};
    for (unsigned i = 0; i < sizeof faults / sizeof faults[0]; ++i) {
        unsigned pops = f.rx_pop;
        f.next_fault = faults[i];
        f.fault_op = READ;
        add_frame(&f, 1, 0x50, 0);
        uint64_t start = f.us;
        pogo_uefi_kb_poll(kb, 200 * i);
        assert(f.us - start < 5000 && !b.broken && !f.phase && !f.held);
        assert(!f.se[M_IRQ / 4] && f.rx_used == f.rx_available);
        assert(f.stops == i + 1 && !kb->attached);
        assert(pogo_uefi_kb_read_key(kb, &key) == EFI_NOT_READY);
        if (faults[i] == STALL)
            assert(f.cancels == 2 && f.aborts == 1 && f.rx_pop == pops + 1);
        f.frame_out = f.frame_in; /* Drop the failed read's synthetic reply. */
    }
    f.next_fault = REJECT;
    f.fault_op = WRITE;
    f.tlmm[IRQ][LATCH] = 1;
    pogo_uefi_kb_poll(kb, 800);
    assert(!b.broken && !f.held && !f.phase && f.stops == 4);
    add_frame(&f, 1, 0x28, 0);
    pogo_uefi_kb_poll(kb, 801);
    assert(pogo_uefi_kb_read_key(kb, &key) == EFI_SUCCESS && key.key.UnicodeChar == '\r');
    assert(pogo_sm8750_stop(&b));
    check_clean(&f);
}

static void test_poll_budget(void)
{
    struct fake f;
    init_fake(&f);
    struct pogo_sm8750_backend b = {0};
    prepare(&f, &b, POGO_SM8750_READY);
    struct pogo_uefi_kb *kb = pogo_sm8750_keyboard(&b);
    add_frame(&f, 1, 0, 0);
    for (unsigned i = 0; i < 9; ++i)
        add_frame(&f, -1, 0, 0);
    uint64_t start = f.us;
    pogo_uefi_kb_poll(kb, 0);
    assert(f.us - start < 5000 && kb->drain_pending && kb->power_deferred);
    assert(kb->attached && !f.power_on && f.frame_out < f.frame_in);
    start = f.us;
    pogo_uefi_kb_poll(kb, 10);
    assert(f.us - start < 5000 && f.power_on == 1 && !kb->power_deferred);
    for (unsigned i = 0; i < 10 && kb->drain_pending; ++i)
        pogo_uefi_kb_poll(kb, 20 + i * 10);
    assert(!kb->drain_pending && f.frame_out == f.frame_in);
    assert(pogo_sm8750_stop(&b));
    check_clean(&f);
}

static void test_refusal_and_failure(void)
{
    struct fake f;
    struct pogo_sm8750_backend b = {0};
    init_fake(&f);
    assert(!pogo_sm8750_begin(&b, NULL, &f, 19200000, f.image, sizeof f.image));
    assert(!pogo_sm8750_begin(&b, &platform, &f, 19200000, NULL, 0));
    f.image[CODE] ^= 1;
    assert(!pogo_sm8750_begin(&b, &platform, &f, 19200000, f.image, sizeof f.image));
    assert(!f.claims && !f.reads && !f.writes);
    assert(pogo_sm8750_exit_boot_services(&b));

    for (unsigned condition = 0; condition < 7; ++condition) {
        b = (struct pogo_sm8750_backend){0};
        init_fake(&f);
        switch (condition) {
        case 0: f.reject_claim = true; break;
        case 1: f.se[FW / 4] = 0; break;
        case 2: f.se[IF_DISABLE / 4] = 1; break;
        case 3: f.se[M_STATUS / 4] = 1u << 12; break;
        case 4: f.se[M_IRQ / 4] = DONE; break;
        case 5: f.rx_available = 4; break;
        case 6: f.tlmm[IRQ][LATCH] = 1; break;
        }
        prepare(&f, &b, POGO_SM8750_UNAVAILABLE);
        assert(!f.writes && !f.rail_calls && !f.commands);
        assert(pogo_sm8750_stop(&b) && f.releases == (condition != 0));
    }
    b = (struct pogo_sm8750_backend){0};
    init_fake(&f);
    f.drop_write = SE + 0x260;
    prepare(&f, &b, POGO_SM8750_UNAVAILABLE);
    assert(!f.commands && !f.rail_calls);
    assert(pogo_sm8750_stop(&b));
    for (unsigned i = 0; i < sizeof saved_offsets / sizeof saved_offsets[0]; ++i)
        assert(f.se[saved_offsets[i] / 4] == i + 1);

    b = (struct pogo_sm8750_backend){0};
    init_fake(&f);
    f.reject_rails = true;
    prepare(&f, &b, POGO_SM8750_UNAVAILABLE);
    assert(!f.commands && f.rail_calls == 1 && pogo_sm8750_stop(&b));
    check_clean(&f);

    b = (struct pogo_sm8750_backend){0};
    init_fake(&f);
    f.reject_verify = true;
    prepare(&f, &b, POGO_SM8750_UNAVAILABLE);
    assert(!f.running && f.rom_state == 2 && pogo_sm8750_stop(&b));
    check_clean(&f);

    b = (struct pogo_sm8750_backend){0};
    init_fake(&f);
    prepare(&f, &b, POGO_SM8750_READY);
    f.drop_write = SE + 0x048;
    /* The dropped SE config restore is a soft miss now: contained, degraded. */
    assert(pogo_sm8750_stop(&b) && b.state == POGO_SM8750_STOPPED && b.degraded);
    assert((b.stop_terms & POGO_STOP_SOFT_SE_RESTORE) && !(b.stop_terms & POGO_STOP_HARD));
    assert(f.rail_restores == 1 && f.releases == 1);
    unsigned writes = f.writes;
    assert(pogo_sm8750_stop(&b) && !pogo_sm8750_exit_boot_services(&b) && f.writes == writes);

    b = (struct pogo_sm8750_backend){0};
    init_fake(&f);
    prepare(&f, &b, POGO_SM8750_READY);
    f.next_fault = STUCK;
    f.fault_op = READ;
    f.freeze_clock = true;
    pogo_uefi_kb_poll(pogo_sm8750_keyboard(&b), 0);
    assert(b.broken && f.phase == READ && f.cancels == 1 && f.aborts == 1);
    /* Stuck sequencer: contained (abort + silenced M_IRQ_EN), degraded. */
    f.freeze_clock = false;
    assert(pogo_sm8750_stop(&b) && b.state == POGO_SM8750_STOPPED && b.degraded);
    assert((b.stop_terms & POGO_STOP_SOFT_BROKEN) && (b.stop_terms & POGO_STOP_SOFT_M_ACTIVE));
    assert(!(b.stop_terms & POGO_STOP_HARD));
    assert(f.aborts == 2 && f.irq_en_zero_writes == 1);
    assert(f.releases == 1 && f.rail_restores == 1);
    assert(!pogo_sm8750_exit_boot_services(&b)); /* kb core stays STOP_FAILED. */

    b = (struct pogo_sm8750_backend){0};
    init_fake(&f);
    prepare(&f, &b, POGO_SM8750_READY);
    struct pogo_uefi_kb *kb = pogo_sm8750_keyboard(&b);
    writes = f.writes;
    unsigned reads = f.reads;
    assert(!pogo_sm8750_exit_boot_services(&b) && !pogo_sm8750_exit_boot_services(&b));
    assert(!pogo_sm8750_stop(&b) && !pogo_sm8750_keyboard(&b));
    pogo_uefi_kb_poll(kb, 0);
    assert(f.writes == writes && f.reads == reads && !f.releases);
}

static struct fake *picker_fake;
static struct pogo_sm8750_backend *picker_async_stop;

UINT64 GetPerformanceCounter(void)
{
    return picker_fake->us;
}

UINT64 GetTimeInNanoSecond(UINT64 ticks)
{
    return ticks * 1000;
}

static EFI_STATUS picker_stall(UINTN us)
{
    picker_fake->us += us;
    if (picker_async_stop) {
        struct pogo_sm8750_backend *backend = picker_async_stop;
        picker_async_stop = NULL;
        assert(pogo_sm8750_stop(backend) == !picker_fake->bad_restore);
    }
    return EFI_SUCCESS;
}

static EFI_STATUS read_con(EFI_SIMPLE_TEXT_INPUT_PROTOCOL *input, EFI_INPUT_KEY *key)
{
    (void)input;
    struct fake *f = picker_fake;
    if (++f->con_reads != f->con_at)
        return EFI_NOT_READY;
    *key = f->con_key;
    return EFI_SUCCESS;
}

static EFI_SIMPLE_TEXT_INPUT_PROTOCOL con = {read_con};
static EFI_SYSTEM_TABLE system_table = {.ConIn = &con};
static EFI_BOOT_SERVICES boot_services = {
    .RaiseTPL = mock_raise_tpl,
    .RestoreTPL = mock_restore_tpl,
    .Stall = picker_stall
};
EFI_SYSTEM_TABLE *gST = &system_table;
EFI_BOOT_SERVICES *gBS = &boot_services;

static EFI_STATUS pick(struct fake *f, struct pogo_sm8750_backend *b, enum picker_action *action)
{
    static uint8_t pixels[320 * 232 * 4];
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION info = {
        .HorizontalResolution = 320, .VerticalResolution = 232,
        .PixelsPerScanLine = 320, .PixelFormat = PixelBlueGreenRedReserved8BitPerColor
    };
    EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE mode = {
        .Info = &info, .FrameBufferBase = (uintptr_t)pixels, .FrameBufferSize = sizeof pixels
    };
    EFI_GRAPHICS_OUTPUT_PROTOCOL gop = {.Mode = &mode};
    picker_fake = f;
    return uefi_picker_run_with_sm8750(&gop, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS,
                                       3000, action, b);
}

static void test_picker(void)
{
    struct fake f;
    struct pogo_sm8750_backend b = {0};
    enum picker_action action;
    init_fake(&f);
    prepare(&f, &b, POGO_SM8750_READY);
    /* Left wraps to Options, Enter opens it, Esc returns. Two Right presses
     * separated by a release then select Android and Enter chooses it. */
    add_frame(&f, 1, 0x50, 0x28);
    add_frame(&f, -1, 0x29, 0x4f);
    add_frame(&f, -1, 0, 0);
    add_frame(&f, -1, 0x4f, 0x28);
    assert(pick(&f, &b, &action) == EFI_SUCCESS && action == PICKER_BOOT_ANDROID);
    assert(f.frame_out == f.frame_in && f.con_reads && f.power_off == 1);
    check_clean(&f);
    assert(pogo_sm8750_exit_boot_services(&b));
    unsigned con_reads = f.con_reads;
    assert(pick(&f, &b, &action) == EFI_DEVICE_ERROR && action == PICKER_NO_ACTION);
    assert(f.con_reads == con_reads);

    b = (struct pogo_sm8750_backend){0};
    init_fake(&f);
    prepare(&f, &b, POGO_SM8750_READY);
    add_frame(&f, 1, 0x29, 0);
    assert(pick(&f, &b, &action) == EFI_ABORTED && action == PICKER_NO_ACTION);
    check_clean(&f);

    b = (struct pogo_sm8750_backend){0};
    init_fake(&f);
    prepare(&f, &b, POGO_SM8750_READY);
    f.con_at = 1;
    f.con_key = (EFI_INPUT_KEY){SCAN_RIGHT, 0}; /* Volume Down on Piano. */
    add_frame(&f, 1, 0x28, 0);
    assert(pick(&f, &b, &action) == EFI_SUCCESS && action == PICKER_BOOT_ANDROID);
    check_clean(&f);

    b = (struct pogo_sm8750_backend){0};
    init_fake(&f);
    assert(pick(&f, &b, &action) == EFI_SUCCESS && action == PICKER_BOOT_MACOS);
    assert(f.us >= 3000000 && f.us < 3010000 && !f.claims && !f.writes && !f.reads);

    b = (struct pogo_sm8750_backend){0};
    init_fake(&f);
    prepare(&f, &b, POGO_SM8750_READY);
    add_frame(&f, 0, 0, 0);
    uint64_t start = f.us;
    assert(pick(&f, &b, &action) == EFI_SUCCESS && action == PICKER_BOOT_MACOS);
    assert(f.us - start >= 3010000 && f.us - start < 3021000 && !f.power_on);
    check_clean(&f);

    b = (struct pogo_sm8750_backend){0};
    init_fake(&f);
    prepare(&f, &b, POGO_SM8750_READY);
    f.next_fault = STALL;
    f.fault_op = READ;
    f.con_at = 1;
    f.con_key = (EFI_INPUT_KEY){0, '\r'}; /* Power on Piano. */
    start = f.us;
    assert(pick(&f, &b, &action) == EFI_SUCCESS && action == PICKER_BOOT_MACOS);
    assert(f.us - start < 15000 && f.con_reads == 1); /* Includes 10 ms shutdown. */
    check_clean(&f);

    b = (struct pogo_sm8750_backend){0};
    init_fake(&f);
    prepare(&f, &b, POGO_SM8750_READY);
    f.bad_restore = true;
    add_frame(&f, 1, 0x28, 0);
    assert(pick(&f, &b, &action) == EFI_DEVICE_ERROR && action == PICKER_NO_ACTION);
    assert(!pogo_sm8750_exit_boot_services(&b));

    for (int stop_fails = 0; stop_fails <= 1; ++stop_fails) {
        b = (struct pogo_sm8750_backend){0};
        init_fake(&f);
        prepare(&f, &b, POGO_SM8750_READY);
        f.bad_restore = stop_fails;
        picker_async_stop = &b;
        assert(pick(&f, &b, &action) == (stop_fails ? EFI_DEVICE_ERROR : EFI_ABORTED));
        assert(action == PICKER_NO_ACTION && !picker_async_stop);
        assert(b.state == (stop_fails ? POGO_SM8750_STOP_FAILED : POGO_SM8750_STOPPED));
    }
}

static void check_contained(const struct fake *f)
{
    /* The MCU is in reset and every SoC resource is back where it started.
     * SE6 engine state is checked separately: a non-idle stop skips the
     * config restore and runs the ABORT/M_IRQ_EN containment instead. */
    assert(!f->owned && !f->rails && f->releases == 1 && f->rail_restores == 1 && f->stalls == 1);
    assert(!(f->tlmm[RESET][IO] & 2) && !(f->tlmm[SLEEP][IO] & 2));
    assert((f->tlmm[RESET][CTL] & 0x200) && (f->tlmm[SLEEP][CTL] & 0x200));
    assert(f->tlmm[IRQ][IRQ_CFG] == 0x104);
    assert(f->tlmm[SDA][CTL] == 0x2842 && f->tlmm[SCL][CTL] == 0x2842);
    assert(f->tlmm[STATUS][CTL] == 0x2842 && f->tlmm[IRQ][CTL] == 0x2842);
}

static void check_se_restored(const struct fake *f)
{
    for (unsigned i = 0; i < sizeof saved_offsets / sizeof saved_offsets[0]; ++i)
        assert(f->se[saved_offsets[i] / 4] == i + 1);
}

static void test_stop_terms(void)
{
    struct fake f;
    struct pogo_sm8750_backend b = {0};
    struct pogo_uefi_key key;

    /* 1. A runtime frame read NACKs and leaves a stale TX word: broken, the
     * stop contained everything, and the session ends STOPPED (degraded). */
    init_fake(&f);
    prepare(&f, &b, POGO_SM8750_READY);
    f.next_fault = NACK_RESIDUE;
    f.fault_op = READ;
    pogo_uefi_kb_poll(pogo_sm8750_keyboard(&b), 0);
    assert(b.broken && f.tx_words == 1);
    assert(pogo_sm8750_stop(&b) && b.state == POGO_SM8750_STOPPED && b.degraded);
    assert((b.stop_terms & POGO_STOP_SOFT_BROKEN) && (b.stop_terms & POGO_STOP_SOFT_TX_WORDS));
    assert(!(b.stop_terms & POGO_STOP_HARD));
    check_contained(&f);
    assert(f.se[0x614 / 4] == 0); /* containment silenced M_IRQ_EN */

b = (struct pogo_sm8750_backend){0};
    /* 2. A stretched write leaves the bus held and STOP never completes:
     * degraded with bus-held (the active-sequencer twin is the STUCK case in
     * test_refusal_and_failure). */
    init_fake(&f);
    prepare(&f, &b, POGO_SM8750_READY);
    f.next_fault = HELD_AFTER_STRETCH;
    f.fault_op = READ;
    pogo_uefi_kb_poll(pogo_sm8750_keyboard(&b), 0);
    assert(b.broken && f.stops == 1);
    assert(pogo_sm8750_stop(&b) && b.state == POGO_SM8750_STOPPED && b.degraded);
    assert((b.stop_terms & POGO_STOP_SOFT_BUS_HELD) && !(b.stop_terms & POGO_STOP_HARD));
    check_contained(&f);
    check_se_restored(&f); /* engines idle: full config restore, no containment */

b = (struct pogo_sm8750_backend){0};
    /* 3. gpio97's latch reads 1 right after the W1C: soft irq-latch only. */
    init_fake(&f);
    prepare(&f, &b, POGO_SM8750_READY);
    f.latch_sticky = true;
    f.tlmm[IRQ][LATCH] = 1; /* a latched edge pending on gpio97 */
    pogo_uefi_kb_poll(pogo_sm8750_keyboard(&b), 0);
    assert(pogo_sm8750_stop(&b) && b.state == POGO_SM8750_STOPPED && b.degraded);
    assert(b.stop_terms == POGO_STOP_SOFT_IRQ_LATCH);
    check_se_restored(&f);
    check_contained(&f);

b = (struct pogo_sm8750_backend){0};
    /* 4. The bus sinks once sleep is asserted: soft ios-low only. */
    init_fake(&f);
    prepare(&f, &b, POGO_SM8750_READY);
    f.ios_low_when_asleep = true;
    pogo_uefi_kb_poll(pogo_sm8750_keyboard(&b), 0);
    assert(pogo_sm8750_stop(&b) && b.state == POGO_SM8750_STOPPED && b.degraded);
    assert(b.stop_terms == POGO_STOP_SOFT_IOS_LOW);
    check_se_restored(&f);
    check_contained(&f);

b = (struct pogo_sm8750_backend){0};
    /* 5. One SE config register reads back wrong at restore: soft. */
    init_fake(&f);
    prepare(&f, &b, POGO_SM8750_READY);
    f.se_restore_mismatch = true;
    pogo_uefi_kb_poll(pogo_sm8750_keyboard(&b), 0);
    assert(pogo_sm8750_stop(&b) && b.state == POGO_SM8750_STOPPED && b.degraded);
    assert(b.stop_terms == POGO_STOP_SOFT_SE_RESTORE);
    check_se_restored(&f);
    check_contained(&f);

    /* 6. Every hard term keeps the stop failing, sticky. */
    static const struct {
        const char *name;
        uint32_t term;
        void (*inject)(struct fake *f);
    } hard[] = {
        {"sleep", POGO_STOP_HARD_SLEEP, NULL},
        {"reset", POGO_STOP_HARD_RESET, NULL},
        {"pins", POGO_STOP_HARD_PINS, NULL},
        {"irq-cfg", POGO_STOP_HARD_IRQ_CFG, NULL},
        {"rails", POGO_STOP_HARD_RAILS, NULL},
        {"clocks", POGO_STOP_HARD_CLOCKS, NULL},
        {"settle", POGO_STOP_HARD_SETTLE, NULL},
    };
    for (unsigned i = 0; i < sizeof hard / sizeof hard[0]; ++i) {
        b = (struct pogo_sm8750_backend){0};
        init_fake(&f);
        prepare(&f, &b, POGO_SM8750_READY);
        switch (hard[i].term) {
        case POGO_STOP_HARD_SLEEP: f.flip_sleep_io = true; break;
        case POGO_STOP_HARD_RESET: f.flip_reset_io = true; break;
        case POGO_STOP_HARD_PINS: f.flip_status_ctl = true; break;
        case POGO_STOP_HARD_IRQ_CFG: f.flip_irq_cfg = true; break;
        case POGO_STOP_HARD_RAILS: f.bad_restore = true; break;
        case POGO_STOP_HARD_CLOCKS: f.reject_release = true; break;
        case POGO_STOP_HARD_SETTLE: f.fail_stall = true; break;
        }
        assert(!pogo_sm8750_stop(&b) && b.state == POGO_SM8750_STOP_FAILED && !b.degraded);
        assert((b.stop_terms & POGO_STOP_HARD) == hard[i].term);
        (void)hard[i].name;
        assert(!pogo_sm8750_stop(&b) && !pogo_sm8750_exit_boot_services(&b));
    }

b = (struct pogo_sm8750_backend){0};
    /* 7. Control: attached cover, key delivered, clean stop as in v11. */
    init_fake(&f);
    prepare(&f, &b, POGO_SM8750_READY);
    struct pogo_uefi_kb *kb = pogo_sm8750_keyboard(&b);
    add_frame(&f, 1, 0x50, 0x28);
    pogo_uefi_kb_poll(kb, 0);
    assert(kb->attached && f.power_on == 1);
    assert(pogo_uefi_kb_read_key(kb, &key) == EFI_SUCCESS && key.key.ScanCode == SCAN_LEFT);
    assert(pogo_sm8750_stop(&b) && b.state == POGO_SM8750_STOPPED);
    assert(b.stop_terms == 0 && !b.degraded);
    check_clean(&f);
    assert(pogo_sm8750_exit_boot_services(&b));
}

int main(void)
{
    test_lifecycle();
    test_recovery();
    test_poll_budget();
    test_refusal_and_failure();
    test_picker();
    test_stop_terms();
    puts("PASS: SM8750 GENI/TLMM transport, MCU lifecycle, stop terms and picker handoff");
    return 0;
}
