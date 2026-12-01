/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Pure freestanding logic for the Xiaomi Pad 8 Pro (piano) UEFI Tools Suite.
 * Plain C11, general-purpose registers only, zero UEFI runtime dependencies so
 * every state machine, key mapping, SDAM codec, confirmation guard, and memory
 * summary helper is unit-tested on the host under ASan/UBSan and verified for
 * AArch64 -mgeneral-regs-only -mno-implicit-float.
 */
#ifndef PIANO_TOOLS_LOGIC_H
#define PIANO_TOOLS_LOGIC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef PIANO_TOOLS_UNIXNULIB
#include "../PianoBootFlag.h"
#include "../PianoBootGuardSdam.h"
#else
#include "../selector/bootflag.h"
#include "../selector/bootguard_sdam.h"
#endif

/* UEFI SimpleTextIn scan codes relevant to menu/tools navigation. */
enum {
    PIANO_SCAN_NULL = 0x0000,
    PIANO_SCAN_UP = 0x0001,
    PIANO_SCAN_DOWN = 0x0002,
    PIANO_SCAN_RIGHT = 0x0003,
    PIANO_SCAN_LEFT = 0x0004,
    PIANO_SCAN_HOME = 0x0005,
    PIANO_SCAN_END = 0x0006,
    PIANO_SCAN_ESC = 0x0017,
    PIANO_SCAN_VOLUME_UP = 0x0080,
    PIANO_SCAN_VOLUME_DOWN = 0x0081,
    PIANO_SCAN_SUSPEND = 0x0102
};

/* Logical navigation keys shared across Tools menu, plugins, and confirm prompts. */
enum piano_tools_key {
    PIANO_TKEY_NONE = 0,
    PIANO_TKEY_UP,
    PIANO_TKEY_DOWN,
    PIANO_TKEY_HOME,
    PIANO_TKEY_END,
    PIANO_TKEY_SELECT,
    PIANO_TKEY_BACK,
    PIANO_TKEY_REFRESH,
    PIANO_TKEY_DIGIT
};

/* Map a UEFI EFI_INPUT_KEY (from KeypadDxe, USB keyboard, or Pogo cover) into a
 * logical tools key. On piano, KeypadDeviceLib maps Volume Up -> SCAN_LEFT and
 * Volume Down -> SCAN_RIGHT, so SCAN_LEFT moves up/previous and SCAN_RIGHT moves
 * down/next (NEVER activates an item). If digit_out != NULL and return is
 * PIANO_TKEY_DIGIT, *digit_out is set to 1..9. */
enum piano_tools_key piano_tools_map_key(uint16_t scan_code, uint16_t unicode_char,
                                         unsigned *digit_out);

/* ABL restart reason cell: SDAM 0x7100[0x48]. */
#define PIANO_RESTART_REASON_OFFSET 0x48u
#define PIANO_RESTART_REASON_NORMAL 0x00u
#define PIANO_RESTART_REASON_RECOVERY 0x01u
#define PIANO_RESTART_REASON_BOOTLOADER 0x02u
#define PIANO_RESTART_REASON_RTC 0x03u
#define PIANO_RESTART_REASON_DMVERITY 0x04u

struct piano_restart_reason_info {
    uint8_t raw;
    uint8_t code;       /* (raw >> 1) & 0x7F */
    bool warm_bit;      /* raw & 0x01 */
    const char *label;  /* short ASCII description */
};

void piano_tools_decode_restart_reason(uint8_t raw, struct piano_restart_reason_info *out);

/* OS boot flag cell: SDAM 0x7100[0x49] (bootflag.h, encoding v2: ONCE field Android/macOS/Ubuntu,
 * DEFAULT field macOS/Android/Ubuntu with the Windows code reserved). */
struct piano_bootflag_info {
    uint8_t raw;
    bool owned;
    bool default_android;  /* DEFAULT field is Android (v1 bit 2 or v2 code 1) */
    bool once_android;     /* ONCE field is Android */
    bool once_macos;       /* ONCE field is macOS */
    bool default_ubuntu;   /* DEFAULT field is Ubuntu (v2 code 2) */
    bool once_ubuntu;      /* ONCE field is Ubuntu (v2 code 3) */
    const char *default_os;   /* "macOS", "HyperOS", "Ubuntu", "Windows (reserved, boots macOS)" or "Foreign (read-only)" */
    const char *oneshot_desc; /* "None", "Next boot: HyperOS (once)", "Next boot: macOS (once)", "Next boot: Ubuntu (once)" or "Foreign (untouched)" */
};

void piano_tools_decode_bootflag(uint8_t raw, struct piano_bootflag_info *out);

/* Compute the request and next SDAM 0x49 byte for a persistent default OS: target
 * PIANO_TARGET_ANDROID -> HyperOS, PIANO_TARGET_MACOS -> macOS (the factory state),
 * PIANO_TARGET_UBUNTU -> Ubuntu (bootflag.h PIANO_REQ_DEFAULT_*). Any other target is
 * refused. Returns 0 on success, -1 if raw is foreign or the target is unknown
 * (caller must NEVER write). */
int piano_tools_bootflag_set_default(uint8_t raw, enum piano_target target, uint8_t *next_out);

/* Cycle the persistent default Android -> macOS -> Ubuntu -> Android; the reserved
 * Windows DEFAULT code toggles to macOS, matching its "boots macOS" display. Returns
 * 0 on success, -1 if raw is foreign or an output is null; *next_target_out is the new
 * default target. A pending one-shot survives. */
int piano_tools_bootflag_toggle_default(uint8_t raw, enum piano_target *next_target_out, uint8_t *next_out);
int piano_tools_bootflag_clear_oneshot(uint8_t raw, uint8_t *next_out);

/* Bootloop guard cell: SDAM 0x7100[0x4A] (bootguard_sdam.h). */
struct piano_bootguard_info {
    uint8_t raw;
    bool owned;
    unsigned fail_count;
    bool using_rollback;
    bool last_failed;
    const char *summary;
};

void piano_tools_decode_bootguard(uint8_t raw, struct piano_bootguard_info *out);

/* Compute clear value (0x00) for SDAM 0x4A. Returns 0 if owned, -1 if foreign. */
int piano_tools_bootguard_clear_target(uint8_t raw, uint8_t *next_out);

/* True if manual recovery boot should first clear 0x4A so PianoBootGuardPrepare
 * does not immediately halt (owned && fail_count >= PIANO_BOOTGUARD_MAX_FAILS). */
bool piano_tools_bootguard_needs_manual_clear(uint8_t raw);

/* Explicit confirmation guard for USB Mass Storage Mode (UFS LUN 0). */
enum piano_msd_option {
    PIANO_MSD_OPT_CANCEL = 0,
    PIANO_MSD_OPT_ENABLE = 1,
    PIANO_MSD_OPT_MAINT = 2,
    PIANO_MSD_OPT_FASTBOOT = 3,
    PIANO_MSD_OPT_COUNT = 4
};

enum piano_msd_step_result {
    PIANO_MSD_PENDING = 0,
    PIANO_MSD_CANCELLED,
    PIANO_MSD_CONFIRMED_ENABLE,
    PIANO_MSD_CHOOSE_MAINT,
    PIANO_MSD_CHOOSE_FASTBOOT
};

struct piano_msd_guard {
    unsigned selected;      /* Always starts at PIANO_MSD_OPT_CANCEL. */
    unsigned option_mask;   /* Bitmask of enabled enum piano_msd_option entries. */
    bool armed;             /* Must observe a quiet period / non-stale key before confirm. */
};

void piano_msd_guard_init(struct piano_msd_guard *g, bool msd_available, bool maint_available);
enum piano_msd_step_result piano_msd_guard_handle(struct piano_msd_guard *g,
                                                  enum piano_tools_key key);

/* UEFI memory map summary (matches EFI_MEMORY_TYPE numeric values). */
struct piano_mem_region {
    uint32_t type;
    uint64_t pages;
};

struct piano_mem_summary {
    uint64_t total_ram_bytes;
    uint64_t free_conventional_bytes;
    uint64_t boot_services_bytes;
    uint64_t runtime_bytes;
    uint64_t acpi_bytes;
    uint32_t descriptor_count;
};

void piano_tools_summarize_memmap(const struct piano_mem_region *regions, size_t count,
                                  struct piano_mem_summary *out);

/* Entry role classification for unixnu.toml entries. */
enum piano_entry_role {
    PIANO_ROLE_OTHER = 0,
    PIANO_ROLE_MACOS_PRIMARY,
    PIANO_ROLE_MACOS_ROLLBACK,
    PIANO_ROLE_MACOS_DIAG,
    PIANO_ROLE_MAINT_LINUX,
    PIANO_ROLE_FASTBOOT
};

enum piano_entry_role piano_tools_classify_entry_id(const char *id);

#endif
