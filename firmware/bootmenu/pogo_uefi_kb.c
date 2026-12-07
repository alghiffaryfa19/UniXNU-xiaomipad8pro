/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "pogo_uefi_kb.h"

/* WN8030 packet layout follows package/PianoKeyboard/Wn8030Piano.h. */
enum {
    REPORT_START = 3, REPORT_END = POGO_UEFI_FRAME_BYTES - 1,
    REPORT_KEYBOARD = 0x05, KEYBOARD_BYTES = 9, KEYBOARD_FIRST_USAGE = 3,
    REPORT_VENDOR_FIRST = 0x22, COMMAND_BYTES = 67
};

static const struct {
    uint8_t usage;
    EFI_INPUT_KEY key;
} keymap[] = {
    /* Navigation keys are first so only they can repeat. */
    {0x50, {SCAN_LEFT, 0}}, {0x52, {SCAN_UP, 0}},
    {0x4f, {SCAN_RIGHT, 0}}, {0x51, {SCAN_DOWN, 0}},
    {0x28, {SCAN_NULL, '\r'}}, {0x2c, {SCAN_NULL, ' '}},
    {0x29, {SCAN_ESC, 0}}, {0x2a, {SCAN_NULL, '\b'}}
};

static void clear_input(struct pogo_uefi_kb *kb)
{
    kb->held = 0;
    kb->modifiers = 0;
    kb->repeat_allowed = false;
    kb->head = 0;
    kb->count = 0;
}

static void enqueue_key(struct pogo_uefi_kb *kb, unsigned index)
{
    EFI_INPUT_KEY key = keymap[index].key;
    struct pogo_uefi_key *entry = &kb->queue[(kb->head + kb->count) % POGO_UEFI_QUEUE_CAPACITY];
    entry->key = key;
    entry->event = picker_event_from_uefi_key(key.ScanCode, key.UnicodeChar);
    entry->modifiers = kb->modifiers;
    ++kb->count;
}

static unsigned usage_index(uint8_t usage)
{
    unsigned index;
    for (index = 0; index < sizeof keymap / sizeof keymap[0]; ++index) {
        if (keymap[index].usage == usage)
            break;
    }
    return index;
}

static void keyboard_report(struct pogo_uefi_kb *kb, const uint8_t *report, uint64_t now_ms)
{
    kb->modifiers = report[1];
    for (unsigned i = KEYBOARD_FIRST_USAGE; i < KEYBOARD_BYTES; ++i) {
        if (report[i] >= 1 && report[i] <= 3) {
            kb->repeat_allowed = false;
            return;
        }
    }

    uint8_t down = 0;
    for (unsigned i = KEYBOARD_FIRST_USAGE; i < KEYBOARD_BYTES; ++i) {
        unsigned index = usage_index(report[i]);
        if (index == sizeof keymap / sizeof keymap[0])
            continue;
        uint8_t bit = (uint8_t)(1u << index);
        if (down & bit)
            continue;
        down |= bit;
        if (!(kb->held & bit))
            enqueue_key(kb, index);
        if (index < POGO_UEFI_ARROW_KEYS && (!(kb->held & bit) || !kb->repeat_allowed)) {
            kb->repeat_since[index] = now_ms;
            kb->repeat_delay[index] = POGO_UEFI_REPEAT_DELAY_MS;
        }
    }
    kb->held = down;
    kb->repeat_allowed = true;
}

static void repeat_arrows(struct pogo_uefi_kb *kb, uint64_t now_ms)
{
    if (!kb->repeat_allowed || kb->drain_pending)
        return;
    for (unsigned i = 0; i < POGO_UEFI_ARROW_KEYS && kb->count < POGO_UEFI_QUEUE_CAPACITY; ++i) {
        if ((kb->held & (1u << i)) && now_ms - kb->repeat_since[i] >= kb->repeat_delay[i]) {
            enqueue_key(kb, i);
            kb->repeat_since[i] = now_ms;
            kb->repeat_delay[i] = POGO_UEFI_REPEAT_PERIOD_MS;
        }
    }
}

static unsigned report_size(uint8_t id, unsigned remaining)
{
    switch (id) {
    case 0x02: return 8;
    case REPORT_KEYBOARD: return KEYBOARD_BYTES;
    case 0x06: return 5;
    case 0x19: return 27;
    case 0x22: return 16;
    case 0x23: return 32;
    case 0x24:
    case 0x26: return remaining;
    default: return 0;
    }
}

static void attach_report(struct pogo_uefi_kb *kb, const uint8_t *report, unsigned length)
{
    if (length < 12 || report[2] != 0x38 || report[3] != 0x80 || report[4] != 0xa2)
        return;
    bool attached = (report[9] & 1u) != 0;
    if (attached != kb->attached) {
        clear_input(kb);
        kb->attached = attached;
        kb->power_delay_ms = 0;
        kb->power_deferred = false;
    }
}

enum frame_result { FRAME_INVALID, FRAME_EMPTY, FRAME_REPORTS };

static enum frame_result decode_frame(struct pogo_uefi_kb *kb, const uint8_t *frame, uint64_t now_ms)
{
    if (frame[0] == 0x00 || frame[0] == 0xff)
        return FRAME_EMPTY;
    if ((frame[0] & 0x7f) != 0x57)
        return FRAME_INVALID;
    uint8_t type = frame[2];
    if (type == 0)
        return FRAME_EMPTY;
    if (type != 0x39 && type != 0x4a && type != 0x5b && type != 0x6c)
        return FRAME_INVALID;

    /* Validate the whole frame before committing input or attachment changes. */
    uint8_t sum = 0;
    for (unsigned i = 2; i < REPORT_END; ++i)
        sum = (uint8_t)(sum + frame[i]);
    if (sum != frame[REPORT_END])
        return FRAME_INVALID;

    unsigned end = REPORT_START;
    while (end < REPORT_END && frame[end]) {
        unsigned size = report_size(frame[end], REPORT_END - end);
        if (!size || size > REPORT_END - end)
            return FRAME_INVALID;
        end += size;
    }
    for (unsigned at = REPORT_START; at < end;) {
        unsigned size = report_size(frame[at], REPORT_END - at);
        if (frame[at] == REPORT_KEYBOARD && kb->attached)
            keyboard_report(kb, frame + at, now_ms);
        else if (frame[at] >= REPORT_VENDOR_FIRST)
            attach_report(kb, frame + at, size);
        at += size;
    }
    return end == REPORT_START ? FRAME_EMPTY : FRAME_REPORTS;
}

static int keyboard_power(const struct pogo_uefi_kb *kb, bool on)
{
    /* Register byte, control packet, sum of packet bytes 2..8, then padding. */
    static const uint8_t command[2][COMMAND_BYTES] = {
        {POGO_UEFI_REGISTER, 0x32, 0, 0x4e, 0x31, 0x80, 0x38, 0x25, 1, 0, 0x5d},
        {POGO_UEFI_REGISTER, 0x32, 0, 0x4e, 0x31, 0x80, 0x38, 0x25, 1, 1, 0x5e}
    };
    return kb->io->transfer(kb->context, POGO_UEFI_ADDRESS, command[on], COMMAND_BYTES,
                            NULL, 0, POGO_UEFI_I2C_TIMEOUT_US);
}

static void refresh_power(struct pogo_uefi_kb *kb, uint64_t now_ms)
{
    int result = keyboard_power(kb, true);
    kb->power_deferred = result == POGO_UEFI_TRANSFER_DEFERRED;
    if (!kb->power_deferred) {
        kb->last_power_ms = now_ms;
        kb->power_delay_ms = result == 0 ? POGO_UEFI_KEEPALIVE_MS : POGO_UEFI_FALLBACK_MS;
    }
}

bool pogo_uefi_kb_start(struct pogo_uefi_kb *kb, const struct pogo_uefi_io *io, void *context)
{
    if (kb->sealed || (kb->state != POGO_UEFI_IDLE && kb->state != POGO_UEFI_STOPPED) ||
        !io || !io->sample || !io->transfer || !io->mask_clear_irq || !io->sleep_reset || !io->release)
        return false;

    clear_input(kb);
    kb->io = io;
    kb->context = context;
    kb->attached = false;
    kb->status_high = false;
    kb->drain_pending = true; /* Pick up a frame that predates GPIO97 arming. */
    kb->last_read_ms = 0;
    kb->last_power_ms = 0;
    kb->power_delay_ms = 0;
    kb->power_deferred = false;
    kb->state = POGO_UEFI_RUNNING;
    return true;
}

void pogo_uefi_kb_poll(struct pogo_uefi_kb *kb, uint64_t now_ms)
{
    if (kb->state != POGO_UEFI_RUNNING)
        return;

    bool status_high, frame_ready;
    if (!kb->io->sample(kb->context, &status_high, &frame_ready)) {
        kb->repeat_allowed = false;
        return;
    }
    if (frame_ready || status_high != kb->status_high || now_ms - kb->last_read_ms >= POGO_UEFI_FALLBACK_MS)
        kb->drain_pending = true;
    kb->status_high = status_high;

    /* A steady stream of frames can exhaust the board's per-poll budget. */
    if (kb->attached && kb->power_deferred)
        refresh_power(kb, now_ms);
    const uint8_t reg = POGO_UEFI_REGISTER;
    uint8_t frame[POGO_UEFI_FRAME_BYTES];
    for (unsigned reads = 0; reads < POGO_UEFI_MAX_READS && kb->drain_pending; ++reads) {
        /* Leave the unread frame pending until there is room for all its edges. */
        if (kb->count > POGO_UEFI_QUEUE_CAPACITY - POGO_UEFI_MAX_FRAME_KEYS)
            break;
        int length = kb->io->transfer(kb->context, POGO_UEFI_ADDRESS, &reg, 1,
                                     frame, sizeof frame, POGO_UEFI_I2C_TIMEOUT_US);
        if (length == POGO_UEFI_TRANSFER_DEFERRED)
            break;
        kb->last_read_ms = now_ms;
        enum frame_result result = length == POGO_UEFI_FRAME_BYTES ? decode_frame(kb, frame, now_ms) : FRAME_INVALID;
        kb->drain_pending = result == FRAME_REPORTS;
        if (result == FRAME_INVALID)
            kb->repeat_allowed = false;
    }
    if (kb->attached && !kb->power_deferred && now_ms - kb->last_power_ms >= kb->power_delay_ms)
        refresh_power(kb, now_ms);
    repeat_arrows(kb, now_ms);
}

EFI_STATUS pogo_uefi_kb_read_key(struct pogo_uefi_kb *kb, struct pogo_uefi_key *key)
{
    if (kb->state != POGO_UEFI_RUNNING || !kb->count)
        return EFI_NOT_READY;
    *key = kb->queue[kb->head];
    kb->head = (kb->head + 1) % POGO_UEFI_QUEUE_CAPACITY;
    --kb->count;
    return EFI_SUCCESS;
}

bool pogo_uefi_kb_quiesce(struct pogo_uefi_kb *kb)
{
    if (kb->state != POGO_UEFI_RUNNING)
        return kb->state == POGO_UEFI_STOPPED || kb->state == POGO_UEFI_IDLE;

    kb->state = POGO_UEFI_STOPPING;
    clear_input(kb);
    kb->drain_pending = false;

    bool irq = kb->io->mask_clear_irq(kb->context);
    if (kb->attached)
        (void)keyboard_power(kb, false);
    bool reset = kb->io->sleep_reset(kb->context, POGO_UEFI_RESET_SETTLE_US);
    bool released = kb->io->release(kb->context);
    kb->attached = false;
    kb->state = irq && reset && released ? POGO_UEFI_STOPPED : POGO_UEFI_STOP_FAILED;
    return kb->state == POGO_UEFI_STOPPED;
}

bool pogo_uefi_kb_exit_boot_services(struct pogo_uefi_kb *kb)
{
    kb->sealed = true;
    if (kb->state == POGO_UEFI_RUNNING || kb->state == POGO_UEFI_STOPPING) {
        clear_input(kb);
        kb->attached = false;
        kb->drain_pending = false;
        kb->state = POGO_UEFI_STOP_FAILED;
    }
    return kb->state == POGO_UEFI_STOPPED || kb->state == POGO_UEFI_IDLE;
}
