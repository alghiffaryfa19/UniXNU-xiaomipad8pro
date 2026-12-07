/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef PIANO_POGO_UEFI_KB_H
#define PIANO_POGO_UEFI_KB_H

#include <Uefi.h>
#include <stdbool.h>

#include "apple_picker.h"

enum {
    POGO_UEFI_TRANSFER_DEFERRED = -2,
    POGO_UEFI_ADDRESS = 0x4c,
    POGO_UEFI_REGISTER = 0x4c,
    POGO_UEFI_FRAME_BYTES = 68,
    POGO_UEFI_I2C_TIMEOUT_US = 20000,
    POGO_UEFI_RESET_SETTLE_US = 10000,
    POGO_UEFI_MAX_READS = 4,
    POGO_UEFI_FALLBACK_MS = 100,
    POGO_UEFI_KEEPALIVE_MS = 12000,
    POGO_UEFI_REPEAT_DELAY_MS = 500,
    POGO_UEFI_REPEAT_PERIOD_MS = 100,
    POGO_UEFI_ARROW_KEYS = 4,
    /* Bytes 3..66 hold at most seven keyboard reports of six keys each. */
    POGO_UEFI_MAX_FRAME_KEYS = 42,
    POGO_UEFI_QUEUE_CAPACITY = POGO_UEFI_MAX_FRAME_KEYS + 8
};

struct pogo_uefi_io {
    /* Sample GPIO95 and consume the GPIO97 raw latch (sample before clearing).
     * GIC delivery stays disabled. GPIO95 changes prompt a read; vendor 0xa2
     * reports carry the actual attached bit. Return false on a sampling error. */
    bool (*sample)(void *context, bool *status_high, bool *frame_ready);

    /* One synchronous, bounded transfer. Use a repeated START before a read.
     * Return bytes received, zero for a successful write, or a negative error.
     * DEFERRED means the poll's time budget ended before issuing the command.
     * Complete STOP or abort the controller before returning on every path. */
    int (*transfer)(void *context, uint8_t address, const uint8_t *tx, size_t tx_bytes,
                    uint8_t *rx, size_t rx_bytes, unsigned timeout_us);

    /* Each stop callback reports whether it completed, including on error paths. */
    bool (*mask_clear_irq)(void *context); /* Disable and clear owned GPIO97 IRQ/latch state. */
    bool (*sleep_reset)(void *context, unsigned settle_us); /* Assert sleep, then reset, both low. */

    /* Verify the controller is idle and release SDA/SCL. Attempt all
     * restorations, including GPIO95 if changed and reverse-order clocks/rail
     * votes (L14B before L11B). Clear any residual owned latch and preserve
     * the asserted sleep/reset state. */
    bool (*release)(void *context);
};

struct pogo_uefi_key {
    EFI_INPUT_KEY key;
    enum picker_event event;
    uint8_t modifiers; /* HID modifier bitmask sampled with the event. */
};

enum pogo_uefi_state {
    POGO_UEFI_IDLE, POGO_UEFI_RUNNING, POGO_UEFI_STOPPING,
    POGO_UEFI_STOPPED, POGO_UEFI_STOP_FAILED
};

struct pogo_uefi_kb {
    const struct pogo_uefi_io *io;
    void *context;
    enum pogo_uefi_state state;
    bool sealed, attached, status_high, drain_pending, repeat_allowed, power_deferred;
    uint8_t modifiers, held;
    uint64_t last_read_ms, last_power_ms;
    unsigned power_delay_ms;
    uint64_t repeat_since[POGO_UEFI_ARROW_KEYS];
    unsigned repeat_delay[POGO_UEFI_ARROW_KEYS];
    unsigned head, count;
    struct pogo_uefi_key queue[POGO_UEFI_QUEUE_CAPACITY];
};

/* Zero-initialize before first use. The backend brings up the rails, owns the
 * pins/controller exclusively, and boots the MCU before start. The I/O table
 * and context stay live until stop. Calls and callbacks are serialized at
 * TPL_APPLICATION, with no callback reentry and no asynchronous transfers. */
bool pogo_uefi_kb_start(struct pogo_uefi_kb *kb, const struct pogo_uefi_io *io, void *context);
/* now_ms is the caller's monotonic millisecond counter. */
void pogo_uefi_kb_poll(struct pogo_uefi_kb *kb, uint64_t now_ms);
EFI_STATUS pogo_uefi_kb_read_key(struct pogo_uefi_kb *kb, struct pogo_uefi_key *key);

/* Call before entering a loader or leaving the picker. Always attempts all
 * mandatory steps. A false result blocks handoff. Power-off is best effort
 * because successful sleep/reset and release leave the controller quiescent. */
bool pogo_uefi_kb_quiesce(struct pogo_uefi_kb *kb);

/* Final ExitBootServices notification only. Hardware teardown must already
 * have succeeded. Seals the instance and returns whether it was clean. */
bool pogo_uefi_kb_exit_boot_services(struct pogo_uefi_kb *kb);

#endif
