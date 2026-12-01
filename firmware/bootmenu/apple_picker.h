/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef PIANO_APPLE_PICKER_H
#define PIANO_APPLE_PICKER_H

#include <stddef.h>
#include <stdint.h>

enum picker_item {
    PICKER_MACOS = 0, PICKER_ANDROID, PICKER_UBUNTU, PICKER_WINDOWS, PICKER_OPTIONS
};

enum picker_event {
    PICKER_TICK, PICKER_PREVIOUS, PICKER_NEXT, PICKER_CONFIRM, PICKER_BACK, PICKER_IGNORE
};

enum picker_button {
    PICKER_BUTTON_VOLUME_UP, PICKER_BUTTON_VOLUME_DOWN, PICKER_BUTTON_POWER
};

enum picker_action {
    PICKER_NO_ACTION = 0, PICKER_BOOT_MACOS, PICKER_BOOT_ANDROID,
    PICKER_BOOT_UBUNTU, PICKER_BOOT_WINDOWS, PICKER_FASTBOOT, PICKER_TOOLS, PICKER_SHUTDOWN, PICKER_RESTART
};

enum {
    PICKER_AVAIL_MACOS = 1u << PICKER_MACOS,
    PICKER_AVAIL_ANDROID = 1u << PICKER_ANDROID,
    PICKER_AVAIL_UBUNTU = 1u << PICKER_UBUNTU,
    PICKER_AVAIL_WINDOWS = 1u << PICKER_WINDOWS,
    PICKER_AVAIL_ALL = PICKER_AVAIL_MACOS | PICKER_AVAIL_ANDROID | PICKER_AVAIL_UBUNTU |
                       PICKER_AVAIL_WINDOWS,
    PICKER_MAX_COUNTDOWN_MS = 9000,
    PICKER_MAX_DIMENSION = 32768,
    PICKER_ALL_OPTIONS = (1u << (PICKER_RESTART + 1)) - (1u << PICKER_FASTBOOT)
};

struct picker_state {
    enum picker_item selected;
    uint32_t duration_ms, remaining_ms;
    unsigned available_mask, option, option_actions;
    int in_options;
};

struct picker_rect { int x, y, width, height; };

struct picker_surface {
    uint8_t *pixels;                /* Byte order B, G, R, FF (GOP reserved byte). */
    size_t bytes, stride_bytes;
    int width, height;              /* 1 through 32768, with square pixels. */
};

/* Select the preferred OS when available, otherwise the first OS or Options.
 * The countdown only runs when an OS is selected and countdown_ms is positive.
 * option_actions contains bits indexed by picker_action. */
enum picker_item picker_default_item(enum picker_item preferred, unsigned available_mask);
void picker_init(struct picker_state *state, enum picker_item preferred,
                 unsigned available_mask, unsigned option_actions, uint32_t countdown_ms);

/* Pass the ScanCode and UnicodeChar fields of EFI_INPUT_KEY from Simple Text
 * Input or Simple Text Input Ex. Unmapped keys return PICKER_IGNORE. */
enum picker_event picker_event_from_uefi_key(uint16_t scan_code, uint16_t unicode_char);

/* Translate a debounced platform button, including the tablet's power key. */
enum picker_event picker_event_from_button(enum picker_button button);

/* Caller supplies elapsed monotonic time for ticks and debounced events for keys.
 * Mapped input cancels the timer. Expiration produces one action, leaving dispatch to the caller. */
enum picker_action picker_handle(struct picker_state *state, enum picker_event event,
                                 uint32_t elapsed_ms);

/* Full surface on initial paint (before == NULL) or on entering/leaving Options. */
struct picker_rect picker_dirty(const struct picker_surface *surface,
                                const struct picker_state *before,
                                const struct picker_state *after);

/* Paints just the intersection of clip and surface, including the black background.
 * A null clip requests the whole surface. Returns 0 for an invalid surface/state. */
int picker_render(const struct picker_surface *surface, const struct picker_state *state,
                  const struct picker_rect *clip);

#endif
