/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "pogo_uefi_kb.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

enum { ENTER = 0x28, ESC = 0x29, BACKSPACE = 0x2a, SPACE = 0x2c,
       RIGHT = 0x4f, LEFT = 0x50, DOWN = 0x51, UP = 0x52 };

struct response {
    uint8_t bytes[POGO_UEFI_FRAME_BYTES];
    int length;
};

struct fixture {
    struct pogo_uefi_kb kb;
    struct response frames[96];
    unsigned queued, next, samples, reads, powers_on, powers_off;
    bool status_high, pending_irq, fail_sample, fail_power_on, fail_power_off;
    bool owned, irq_masked, reset_asserted, in_transfer;
    char stop_trace[5], fail_stop;
    unsigned stop_steps;
};

static bool sample(void *context, bool *status_high, bool *frame_ready)
{
    struct fixture *f = context;
    assert(f->owned && !f->irq_masked);
    ++f->samples;
    if (f->fail_sample)
        return false;
    *status_high = f->status_high;
    *frame_ready = f->pending_irq;
    f->pending_irq = false;
    return true;
}

static bool stop_step(struct fixture *f, char step)
{
    assert(f->stop_steps + 1 < sizeof f->stop_trace && f->owned && !f->in_transfer);
    f->stop_trace[f->stop_steps++] = step;
    return f->fail_stop != step;
}

static int transfer(void *context, uint8_t address, const uint8_t *tx, size_t tx_bytes,
                    uint8_t *rx, size_t rx_bytes, unsigned timeout)
{
    struct fixture *f = context;
    assert(f->owned && !f->reset_asserted && !f->in_transfer);
    assert(address == 0x4c && tx[0] == 0x4c && timeout == POGO_UEFI_I2C_TIMEOUT_US);
    if (!rx) {
        const uint8_t prefix[] = {0x4c, 0x32, 0, 0x4e, 0x31, 0x80, 0x38, 0x25, 1};
        assert(!rx_bytes && tx_bytes == 67 && memcmp(tx, prefix, sizeof prefix) == 0);
        assert(tx[9] <= 1 && tx[10] == 0x5d + tx[9]);
        for (size_t i = 11; i < tx_bytes; ++i)
            assert(tx[i] == 0);
        if (tx[9]) {
            assert(!f->irq_masked);
            ++f->powers_on;
            return f->fail_power_on ? -1 : 0;
        }
        assert(f->stop_steps == 1 && f->stop_trace[0] == 'I');
        stop_step(f, 'P');
        ++f->powers_off;
        return f->fail_power_off ? -1 : 0;
    }
    assert(!f->irq_masked && tx_bytes == 1 && rx_bytes == POGO_UEFI_FRAME_BYTES);
    ++f->reads;
    f->in_transfer = true;
    int actual = POGO_UEFI_FRAME_BYTES;
    if (f->next == f->queued) {
        memset(rx, 0xff, rx_bytes);
    } else {
        const struct response *response = &f->frames[f->next++];
        actual = response->length;
        if (actual > 0)
            memcpy(rx, response->bytes, (size_t)actual < rx_bytes ? (size_t)actual : rx_bytes);
    }
    f->in_transfer = false;
    return actual;
}

static bool mask_clear_irq(void *context)
{
    struct fixture *f = context;
    bool ok = stop_step(f, 'I');
    assert(f->stop_steps == 1);
    if (ok) {
        f->irq_masked = true;
        f->pending_irq = false;
    }
    return ok;
}

static bool sleep_reset(void *context, unsigned settle_us)
{
    struct fixture *f = context;
    assert(settle_us == 10000);
    bool ok = stop_step(f, 'S');
    f->reset_asserted = ok;
    return ok;
}

static bool release(void *context)
{
    struct fixture *f = context;
    assert(f->stop_trace[f->stop_steps - 1] == 'S');
    bool ok = stop_step(f, 'R');
    if (ok)
        f->owned = false;
    return ok;
}

static const struct pogo_uefi_io io = {sample, transfer, mask_clear_irq, sleep_reset, release};

static void start(struct fixture *f)
{
    memset(f, 0, sizeof *f);
    f->owned = true;
    assert(pogo_uefi_kb_start(&f->kb, &io, f));
}

static struct response *frame(struct fixture *f, uint8_t type)
{
    assert(f->queued < sizeof f->frames / sizeof f->frames[0]);
    struct response *r = &f->frames[f->queued++];
    r->length = POGO_UEFI_FRAME_BYTES;
    r->bytes[0] = 0xd7;
    r->bytes[1] = (uint8_t)(0xffu + f->queued);
    r->bytes[2] = type;
    return r;
}

static void checksum(struct response *r)
{
    uint8_t sum = 0;
    for (unsigned i = 2; i <= 66; ++i)
        sum = (uint8_t)(sum + r->bytes[i]);
    r->bytes[67] = sum;
}

static void add_attach(struct response *r, unsigned at, bool attached)
{
    assert(at + 32 <= 67);
    uint8_t *p = r->bytes + at;
    p[0] = 0x23;
    p[2] = 0x38;
    p[3] = 0x80;
    p[4] = 0xa2;
    p[5] = 4;
    p[9] = attached ? 3 : 2; /* Bit 1 is unrelated to attachment. */
}

static void add_keys(struct response *r, unsigned at, uint8_t mods, const uint8_t usages[6])
{
    assert(at + 9 <= 67);
    r->bytes[at] = 0x05;
    r->bytes[at + 1] = mods;
    memcpy(r->bytes + at + 3, usages, 6);
}

static void keys(struct fixture *f, uint8_t mods, const uint8_t usages[6])
{
    struct response *r = frame(f, 0x39);
    add_keys(r, 3, mods, usages);
    checksum(r);
}

static void attachment(struct fixture *f, bool attached)
{
    struct response *r = frame(f, 0x6c);
    add_attach(r, 3, attached);
    checksum(r);
}

static void edge_poll(struct fixture *f, uint64_t now)
{
    f->pending_irq = true;
    pogo_uefi_kb_poll(&f->kb, now);
    assert(!f->pending_irq);
}

static void expect_key(struct fixture *f, unsigned scan, unsigned unicode, enum picker_event event, uint8_t mods)
{
    struct pogo_uefi_key key;
    assert(pogo_uefi_kb_read_key(&f->kb, &key) == EFI_SUCCESS);
    assert(key.key.ScanCode == scan && key.key.UnicodeChar == unicode);
    assert(key.event == event && key.modifiers == mods);
}

static void empty_queue(struct fixture *f)
{
    struct pogo_uefi_key key;
    assert(pogo_uefi_kb_read_key(&f->kb, &key) == EFI_NOT_READY);
}

static void translation(void)
{
    struct fixture f;
    start(&f);
    struct response *r = frame(&f, 0x4a);
    add_attach(r, 3, true);
    add_keys(r, 35, 0x22, (uint8_t[6]){LEFT, UP, RIGHT, DOWN, ENTER, ESC});
    add_keys(r, 44, 0x40, (uint8_t[6]){SPACE, BACKSPACE, SPACE, 0x04, ENTER, 0});
    checksum(r);
    edge_poll(&f, 0);
    expect_key(&f, 4, 0, PICKER_PREVIOUS, 0x22);
    expect_key(&f, 1, 0, PICKER_PREVIOUS, 0x22);
    expect_key(&f, 3, 0, PICKER_NEXT, 0x22);
    expect_key(&f, 2, 0, PICKER_NEXT, 0x22);
    expect_key(&f, 0, 13, PICKER_CONFIRM, 0x22);
    expect_key(&f, 0x17, 0, PICKER_BACK, 0x22);
    expect_key(&f, 0, ' ', PICKER_CONFIRM, 0x40);
    expect_key(&f, 0, 8, PICKER_BACK, 0x40);
    assert(f.powers_on == 1);
    empty_queue(&f);

    /* Reordering and repeated usages preserve the set of pressed keys. */
    keys(&f, 0x02, (uint8_t[6]){ENTER, BACKSPACE, SPACE, BACKSPACE});
    edge_poll(&f, 20);
    assert(f.kb.modifiers == 2);
    empty_queue(&f);
    pogo_uefi_kb_poll(&f.kb, 2500);
    empty_queue(&f);
    keys(&f, 0, (uint8_t[6]){0});
    keys(&f, 0, (uint8_t[6]){ENTER, SPACE, ESC, BACKSPACE});
    edge_poll(&f, 2510);
    expect_key(&f, 0, 13, PICKER_CONFIRM, 0);
    expect_key(&f, 0, ' ', PICKER_CONFIRM, 0);
    expect_key(&f, 0x17, 0, PICKER_BACK, 0);
    expect_key(&f, 0, 8, PICKER_BACK, 0);
    assert(pogo_uefi_kb_quiesce(&f.kb));
}

static void rollover_and_repeat(void)
{
    struct fixture f;
    start(&f);
    attachment(&f, true);
    keys(&f, 2, (uint8_t[6]){RIGHT, ENTER});
    edge_poll(&f, 0);
    expect_key(&f, 3, 0, PICKER_NEXT, 2);
    expect_key(&f, 0, 13, PICKER_CONFIRM, 2);
    pogo_uefi_kb_poll(&f.kb, 499);
    empty_queue(&f);
    pogo_uefi_kb_poll(&f.kb, 500);
    expect_key(&f, 3, 0, PICKER_NEXT, 2);
    pogo_uefi_kb_poll(&f.kb, 599);
    empty_queue(&f);
    pogo_uefi_kb_poll(&f.kb, 600);
    expect_key(&f, 3, 0, PICKER_NEXT, 2);
    for (uint8_t error = 1; error <= 3; ++error) {
        keys(&f, 0x80, (uint8_t[6]){LEFT, 0, error, SPACE});
        edge_poll(&f, 600 + error * 300);
        assert(f.kb.modifiers == 0x80);
        empty_queue(&f);
    }
    keys(&f, 0x10, (uint8_t[6]){RIGHT, ENTER, UP});
    edge_poll(&f, 1600);
    expect_key(&f, 1, 0, PICKER_PREVIOUS, 0x10);
    empty_queue(&f);
    pogo_uefi_kb_poll(&f.kb, 2099);
    empty_queue(&f);
    pogo_uefi_kb_poll(&f.kb, 2200); /* Missed periods never create a burst of repeats. */
    expect_key(&f, 1, 0, PICKER_PREVIOUS, 0x10);
    expect_key(&f, 3, 0, PICKER_NEXT, 0x10);
    empty_queue(&f);
    keys(&f, 0, (uint8_t[6]){0});
    edge_poll(&f, 2300);
    pogo_uefi_kb_poll(&f.kb, 3000);
    empty_queue(&f);
    assert(pogo_uefi_kb_quiesce(&f.kb));
}

static void invalid_frames(void)
{
    struct fixture f;
    start(&f);
    attachment(&f, true);
    keys(&f, 4, (uint8_t[6]){UP});
    edge_poll(&f, 0);
    expect_key(&f, 1, 0, PICKER_PREVIOUS, 4);

    for (int length = -1; length <= 69; ++length) {
        if (length == 68)
            continue;
        keys(&f, 0xff, (uint8_t[6]){ENTER});
        f.frames[f.queued - 1].length = length;
        edge_poll(&f, (uint64_t)(length + 2) * 10);
        empty_queue(&f);
    }
    struct response *r = frame(&f, 0x39);
    add_keys(r, 3, 0xff, (uint8_t[6]){SPACE});
    add_attach(r, 12, false);
    checksum(r);
    r->bytes[67] ^= 1;
    edge_poll(&f, 750);

    r = frame(&f, 0x4a);
    add_attach(r, 3, false);
    r->bytes[35] = 0x99; /* Unknown ID invalidates the earlier detach report. */
    checksum(r);
    edge_poll(&f, 760);
    r = frame(&f, 0x5b);
    add_keys(r, 3, 0xff, (uint8_t[6]){ENTER});
    r->bytes[12] = 0x23;
    r->bytes[44] = 0x19; /* 27-byte touchpad report crosses the trailer. */
    checksum(r);
    edge_poll(&f, 770);
    r = frame(&f, 0x38);
    add_keys(r, 3, 0xff, (uint8_t[6]){ENTER});
    checksum(r);
    edge_poll(&f, 780);
    r = frame(&f, 0x39);
    r->bytes[0] = 0x58;
    add_keys(r, 3, 0xff, (uint8_t[6]){ENTER});
    checksum(r);
    edge_poll(&f, 790);
    assert(f.kb.attached && f.kb.modifiers == 4);
    empty_queue(&f);

    keys(&f, 0, (uint8_t[6]){UP, ENTER});
    edge_poll(&f, 800);
    expect_key(&f, 0, 13, PICKER_CONFIRM, 0); /* UP stayed held. */
    empty_queue(&f);
    assert(pogo_uefi_kb_quiesce(&f.kb));
}

static void mixed_reports_and_bounds(void)
{
    struct fixture f;
    start(&f);
    attachment(&f, true);
    struct response *r = frame(&f, 0x5b);
    r->bytes[3] = 0x02; /* Mouse, consumer and touchpad precede the keyboard. */
    r->bytes[11] = 0x06;
    r->bytes[16] = 0x19;
    add_keys(r, 43, 0, (uint8_t[6]){ENTER});
    r->bytes[52] = 0x24;
    r->bytes[54] = 0x38;
    r->bytes[55] = 0x80;
    r->bytes[56] = 0x31; /* An unrelated vendor report is ignored. */
    checksum(r);
    r = frame(&f, 0x6c);
    r->bytes[3] = 0x22;
    r->bytes[19] = 0x23;
    r->bytes[51] = 0x02;
    r->bytes[59] = 0x26; /* Terminal vendor report is too short to carry attach. */
    checksum(r);
    for (unsigned i = 0; i < POGO_UEFI_MAX_READS; ++i) {
        r = frame(&f, 0x39);
        r->bytes[3] = 0x06;
        checksum(r);
    }
    edge_poll(&f, 0);
    assert(f.reads == POGO_UEFI_MAX_READS && f.kb.attached);
    expect_key(&f, 0, 13, PICKER_CONFIRM, 0);
    pogo_uefi_kb_poll(&f.kb, 10);
    assert(f.reads == 2 * POGO_UEFI_MAX_READS && f.next == f.queued);
    pogo_uefi_kb_poll(&f.kb, 11);
    assert(f.reads == 2 * POGO_UEFI_MAX_READS);
    empty_queue(&f);

    /* Fill the pending-key queue so the next frame must wait for the consumer. */
    r = frame(&f, 0x39);
    for (unsigned i = 0; i < 7; ++i)
        add_keys(r, 3 + 9 * i, 0, (i & 1) ? (uint8_t[6]){0} : (uint8_t[6]){LEFT, SPACE});
    checksum(r);
    keys(&f, 8, (uint8_t[6]){RIGHT, DOWN, UP, BACKSPACE, ESC, ENTER});
    keys(&f, 9, (uint8_t[6]){0});
    unsigned reads = f.reads;
    edge_poll(&f, 20);
    assert(f.reads == reads + 2 && f.next < f.queued);
    for (unsigned i = 0; i < 4; ++i) {
        expect_key(&f, 4, 0, PICKER_PREVIOUS, 0);
        expect_key(&f, 0, ' ', PICKER_CONFIRM, 0);
    }
    pogo_uefi_kb_poll(&f.kb, 21);
    assert(f.next == f.queued);
    expect_key(&f, 3, 0, PICKER_NEXT, 8);
    expect_key(&f, 2, 0, PICKER_NEXT, 8);
    expect_key(&f, 1, 0, PICKER_PREVIOUS, 8);
    expect_key(&f, 0, 8, PICKER_BACK, 8);
    expect_key(&f, 0x17, 0, PICKER_BACK, 8);
    expect_key(&f, 0, 13, PICKER_CONFIRM, 8);
    empty_queue(&f);
    assert(pogo_uefi_kb_quiesce(&f.kb));
}

static void attachment_and_keepalive(void)
{
    struct fixture f;
    start(&f);
    keys(&f, 0, (uint8_t[6]){ENTER});
    pogo_uefi_kb_poll(&f.kb, 0);
    empty_queue(&f);
    assert(f.reads == 2 && !f.kb.attached && !f.powers_on);
    struct response *r = frame(&f, 0x39);
    r->bytes[0] = 0;
    pogo_uefi_kb_poll(&f.kb, 99);
    assert(f.reads == 2);
    pogo_uefi_kb_poll(&f.kb, 100);
    assert(f.reads == 3);
    r = frame(&f, 0);
    r->bytes[0] = 0x57;
    r->bytes[67] = 0xff; /* Type zero is an empty marker. */
    edge_poll(&f, 110);
    assert(f.reads == 4 && !f.kb.attached);

    attachment(&f, true);
    f.status_high = true;
    f.fail_power_on = true;
    pogo_uefi_kb_poll(&f.kb, 120);
    assert(f.kb.attached && f.powers_on == 1);
    pogo_uefi_kb_poll(&f.kb, 219);
    assert(f.powers_on == 1);
    f.fail_power_on = false;
    pogo_uefi_kb_poll(&f.kb, 220);
    assert(f.powers_on == 2);
    pogo_uefi_kb_poll(&f.kb, 12219);
    assert(f.powers_on == 2);
    pogo_uefi_kb_poll(&f.kb, 12220);
    assert(f.powers_on == 3);

    f.status_high = false;
    pogo_uefi_kb_poll(&f.kb, 12230);
    assert(f.kb.attached); /* GPIO95 is a wake hint even when it falls. */
    keys(&f, 2, (uint8_t[6]){LEFT, SPACE});
    edge_poll(&f, 12240);
    attachment(&f, false);
    f.status_high = true;
    f.fail_sample = true;
    pogo_uefi_kb_poll(&f.kb, 12250);
    assert(f.kb.attached && f.kb.count == 2);
    f.fail_sample = false;
    pogo_uefi_kb_poll(&f.kb, 12251);
    assert(!f.kb.attached && f.kb.modifiers == 0);
    empty_queue(&f);
    pogo_uefi_kb_poll(&f.kb, 25000);
    assert(f.powers_on == 3);
    attachment(&f, true);
    keys(&f, 0, (uint8_t[6]){LEFT, SPACE});
    edge_poll(&f, 25010);
    expect_key(&f, 4, 0, PICKER_PREVIOUS, 0);
    expect_key(&f, 0, ' ', PICKER_CONFIRM, 0);
    assert(f.powers_on == 4);
    assert(pogo_uefi_kb_quiesce(&f.kb));
}

static void stop_tests(void)
{
    struct fixture f;
    const char failures[] = {0, 'I', 'S', 'R'};
    for (unsigned i = 0; i < sizeof failures; ++i) {
        start(&f);
        assert(!pogo_uefi_kb_start(&f.kb, &io, &f));
        attachment(&f, true);
        keys(&f, 4, (uint8_t[6]){LEFT, ENTER});
        edge_poll(&f, 0);
        f.pending_irq = true;
        f.fail_stop = failures[i];
        f.fail_power_off = true; /* The reset/release sequence still has to run. */
        assert(pogo_uefi_kb_quiesce(&f.kb) == !failures[i]);
        assert(strcmp(f.stop_trace, "IPSR") == 0 && f.powers_off == 1);
        if (!failures[i])
            assert(!f.owned && !f.pending_irq && f.irq_masked && f.reset_asserted);
        unsigned samples = f.samples;
        pogo_uefi_kb_poll(&f.kb, 20000);
        empty_queue(&f);
        assert(f.kb.modifiers == 0 && !f.kb.attached && f.samples == samples && f.powers_on == 1);
        assert(pogo_uefi_kb_quiesce(&f.kb) == !failures[i]);
        assert(pogo_uefi_kb_exit_boot_services(&f.kb) == !failures[i]);
        assert(pogo_uefi_kb_exit_boot_services(&f.kb) == !failures[i]);
        assert(f.stop_steps == 4 && !pogo_uefi_kb_start(&f.kb, &io, &f));
    }
    start(&f);
    assert(pogo_uefi_kb_quiesce(&f.kb) && strcmp(f.stop_trace, "ISR") == 0 && f.powers_off == 0);
    f.owned = true;
    f.irq_masked = f.reset_asserted = false;
    assert(pogo_uefi_kb_start(&f.kb, &io, &f)); /* Explicit startup after a loader returns. */
    const unsigned steps = f.stop_steps;
    assert(!pogo_uefi_kb_exit_boot_services(&f.kb)); /* Too late to touch hardware. */
    pogo_uefi_kb_poll(&f.kb, 0);
    assert(!pogo_uefi_kb_quiesce(&f.kb) && !pogo_uefi_kb_start(&f.kb, &io, &f));
    assert(f.stop_steps == steps && !f.samples && !f.reads);
    empty_queue(&f);
}

int main(void)
{
    translation();
    rollover_and_repeat();
    invalid_frames();
    mixed_reports_and_bounds();
    attachment_and_keepalive();
    stop_tests();
    puts("PASS: WN8030 framing, eight EFI keys, rollover, repeat, polling, attachment and quiesce");
    return 0;
}
