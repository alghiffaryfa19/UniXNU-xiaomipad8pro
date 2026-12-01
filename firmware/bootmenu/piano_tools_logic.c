/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "piano_tools_logic.h"

static bool ascii_eq(const char *a, const char *b)
{
    if (!a || !b)
        return false;
    while (*a && *b) {
        if (*a != *b)
            return false;
        ++a;
        ++b;
    }
    return *a == *b;
}

static bool ascii_starts_with(const char *s, const char *prefix)
{
    if (!s || !prefix)
        return false;
    while (*prefix) {
        if (*s != *prefix)
            return false;
        ++s;
        ++prefix;
    }
    return true;
}

static bool ascii_ends_with(const char *s, const char *suffix)
{
    if (!s || !suffix)
        return false;
    size_t slen = 0, suflen = 0;
    while (s[slen])
        ++slen;
    while (suffix[suflen])
        ++suflen;
    if (suflen > slen)
        return false;
    return ascii_eq(s + (slen - suflen), suffix);
}

enum piano_tools_key piano_tools_map_key(uint16_t scan_code, uint16_t unicode_char,
                                         unsigned *digit_out)
{
    if (digit_out)
        *digit_out = 0;

    switch (scan_code) {
    case PIANO_SCAN_UP:
    case PIANO_SCAN_LEFT:
    case PIANO_SCAN_VOLUME_UP:
        return PIANO_TKEY_UP;
    case PIANO_SCAN_DOWN:
    case PIANO_SCAN_RIGHT:
    case PIANO_SCAN_VOLUME_DOWN:
        return PIANO_TKEY_DOWN;
    case PIANO_SCAN_HOME:
        return PIANO_TKEY_HOME;
    case PIANO_SCAN_END:
        return PIANO_TKEY_END;
    case PIANO_SCAN_ESC:
        return PIANO_TKEY_BACK;
    case PIANO_SCAN_SUSPEND:
        return PIANO_TKEY_SELECT;
    case PIANO_SCAN_NULL:
        break;
    default:
        return PIANO_TKEY_NONE;
    }

    switch (unicode_char) {
    case '\r':
    case '\n':
    case ' ':
        return PIANO_TKEY_SELECT;
    case '\b':
    case 0x1B:
    case 'q':
    case 'Q':
        return PIANO_TKEY_BACK;
    case 'k':
    case 'K':
        return PIANO_TKEY_UP;
    case 'j':
    case 'J':
        return PIANO_TKEY_DOWN;
    case 'r':
    case 'R':
        return PIANO_TKEY_REFRESH;
    default:
        if (unicode_char >= '1' && unicode_char <= '9') {
            if (digit_out)
                *digit_out = (unsigned)(unicode_char - '0');
            return PIANO_TKEY_DIGIT;
        }
        return PIANO_TKEY_NONE;
    }
}

void piano_tools_decode_restart_reason(uint8_t raw, struct piano_restart_reason_info *out)
{
    if (!out)
        return;
    out->raw = raw;
    out->warm_bit = (raw & 0x01u) != 0;
    out->code = (uint8_t)((raw >> 1) & 0x7Fu);
    switch (out->code) {
    case PIANO_RESTART_REASON_NORMAL:
        out->label = "Normal";
        break;
    case PIANO_RESTART_REASON_RECOVERY:
        out->label = "Recovery";
        break;
    case PIANO_RESTART_REASON_BOOTLOADER:
        out->label = "Bootloader (Fastboot)";
        break;
    case PIANO_RESTART_REASON_RTC:
        out->label = "RTC";
        break;
    case PIANO_RESTART_REASON_DMVERITY:
        out->label = "dm-verity";
        break;
    default:
        out->label = "Custom/Other";
        break;
    }
}

void piano_tools_decode_bootflag(uint8_t raw, struct piano_bootflag_info *out)
{
    unsigned once = 0, def = 0;

    if (!out)
        return;
    out->raw = raw;
    out->owned = piano_bootflag_decode(raw, &once, &def) == 0;
    if (!out->owned) {
        out->default_android = false;
        out->once_android = false;
        out->once_macos = false;
        out->default_ubuntu = false;
        out->once_ubuntu = false;
        out->default_os = "Foreign (read-only)";
        out->oneshot_desc = "Foreign (untouched)";
        return;
    }
    out->default_android = def == PIANO_DEF_F_ANDROID;
    out->default_ubuntu = def == PIANO_DEF_F_UBUNTU;
    out->once_android = once == PIANO_ONCE_F_ANDROID;
    out->once_macos = once == PIANO_ONCE_F_MACOS;
    out->once_ubuntu = once == PIANO_ONCE_F_UBUNTU;
    /* The reserved Windows DEFAULT code is only reachable on a hand-written byte; it never
     * starts Windows today, so it displays read-only as the macOS fallback the selector uses. */
    out->default_os = out->default_android ? "HyperOS" :
        out->default_ubuntu ? "Ubuntu" :
        def == PIANO_DEF_F_WINDOWS ? "Windows (reserved, boots macOS)" : "macOS";
    out->oneshot_desc = out->once_android ? "Next boot: HyperOS (once)" :
        out->once_macos ? "Next boot: macOS (once)" :
        out->once_ubuntu ? "Next boot: Ubuntu (once)" : "None";
}

int piano_tools_bootflag_set_default(uint8_t raw, enum piano_target target, uint8_t *next_out)
{
    unsigned next = 0;
    int req;

    switch (target) {
    case PIANO_TARGET_ANDROID: req = PIANO_REQ_DEFAULT_ANDROID; break;
    case PIANO_TARGET_MACOS:   req = PIANO_REQ_DEFAULT_MACOS;   break;
    case PIANO_TARGET_UBUNTU:  req = PIANO_REQ_DEFAULT_UBUNTU;  break;
    default: return -1; /* STOCK, FASTBOOT, WINDOWS and unknowns are not defaults we can set */
    }
    if (!next_out || piano_bootflag_apply(raw, req, &next) != 0)
        return -1;
    *next_out = (uint8_t)next;
    return 0;
}

int piano_tools_bootflag_toggle_default(uint8_t raw, enum piano_target *next_target_out, uint8_t *next_out)
{
    unsigned once = 0, def = 0;

    if (!next_target_out || !next_out || piano_bootflag_decode(raw, &once, &def) != 0)
        return -1;
    /* Android -> macOS -> Ubuntu -> Android; the reserved Windows code toggles to macOS. */
    switch (def) {
    case PIANO_DEF_F_ANDROID: *next_target_out = PIANO_TARGET_MACOS;   break;
    case PIANO_DEF_F_UBUNTU:  *next_target_out = PIANO_TARGET_ANDROID; break;
    case PIANO_DEF_F_WINDOWS: *next_target_out = PIANO_TARGET_MACOS;   break; /* reserved: its display is macOS */
    default:                  *next_target_out = PIANO_TARGET_UBUNTU;  break; /* PIANO_DEF_F_MACOS */
    }
    return piano_tools_bootflag_set_default(raw, *next_target_out, next_out);
}

int piano_tools_bootflag_clear_oneshot(uint8_t raw, uint8_t *next_out)
{
    unsigned next = 0;
    if (!next_out || piano_bootflag_apply(raw, PIANO_REQ_ONCE_CLEAR, &next) != 0)
        return -1;
    *next_out = (uint8_t)next;
    return 0;
}

void piano_tools_decode_bootguard(uint8_t raw, struct piano_bootguard_info *out)
{
    if (!out)
        return;
    out->raw = raw;
    out->owned = piano_bootguard_ours(raw) != 0;
    if (!out->owned) {
        out->fail_count = 0;
        out->using_rollback = false;
        out->last_failed = false;
        out->summary = "Foreign byte (read-only bypass)";
        return;
    }
    out->fail_count = piano_bootguard_count(raw);
    unsigned flags = piano_bootguard_flags(raw);
    out->using_rollback = (flags & PIANO_BOOTGUARD_FLAG_ROLLBACK) != 0;
    out->last_failed = (flags & PIANO_BOOTGUARD_FLAG_LAST_FAIL) != 0;

    if (out->fail_count == 0u) {
        out->summary = out->last_failed
            ? "Halted earlier (count=0, LAST_FAILED)"
            : "Clean / Idle (0 failed attempts)";
    } else if (out->fail_count == 1u) {
        out->summary = "Armed (1 fail -> rollback next)";
    } else {
        out->summary = out->using_rollback
            ? "Rollback active (2 fails -> halt next)"
            : "Tripped (>=2 fails -> halt next)";
    }
}

int piano_tools_bootguard_clear_target(uint8_t raw, uint8_t *next_out)
{
    unsigned next = 0;
    if (!next_out || piano_bootguard_clear_value(raw, &next) != 0)
        return -1;
    *next_out = (uint8_t)next;
    return 0;
}

bool piano_tools_bootguard_needs_manual_clear(uint8_t raw)
{
    if (!piano_bootguard_ours(raw))
        return false;
    return piano_bootguard_count(raw) >= 1u;
}

void piano_msd_guard_init(struct piano_msd_guard *g, bool msd_available, bool maint_available)
{
    if (!g)
        return;
    g->selected = PIANO_MSD_OPT_CANCEL;
    g->option_mask = (1u << PIANO_MSD_OPT_CANCEL) | (1u << PIANO_MSD_OPT_FASTBOOT);
    if (msd_available)
        g->option_mask |= (1u << PIANO_MSD_OPT_ENABLE);
    if (maint_available)
        g->option_mask |= (1u << PIANO_MSD_OPT_MAINT);
    g->armed = true;
}

static unsigned msd_step_selection(unsigned cur, unsigned mask, int dir)
{
    for (unsigned n = 0; n < PIANO_MSD_OPT_COUNT; ++n) {
        cur = (cur + (dir > 0 ? 1u : (PIANO_MSD_OPT_COUNT - 1u))) % PIANO_MSD_OPT_COUNT;
        if (mask & (1u << cur))
            return cur;
    }
    return PIANO_MSD_OPT_CANCEL;
}

enum piano_msd_step_result piano_msd_guard_handle(struct piano_msd_guard *g,
                                                  enum piano_tools_key key)
{
    if (!g || !g->armed)
        return PIANO_MSD_PENDING;

    switch (key) {
    case PIANO_TKEY_UP:
        g->selected = msd_step_selection(g->selected, g->option_mask, -1);
        return PIANO_MSD_PENDING;
    case PIANO_TKEY_DOWN:
        g->selected = msd_step_selection(g->selected, g->option_mask, +1);
        return PIANO_MSD_PENDING;
    case PIANO_TKEY_HOME:
        g->selected = PIANO_MSD_OPT_CANCEL;
        return PIANO_MSD_PENDING;
    case PIANO_TKEY_BACK:
        return PIANO_MSD_CANCELLED;
    case PIANO_TKEY_SELECT:
        switch (g->selected) {
        case PIANO_MSD_OPT_ENABLE:
            return (g->option_mask & (1u << PIANO_MSD_OPT_ENABLE))
                ? PIANO_MSD_CONFIRMED_ENABLE : PIANO_MSD_CANCELLED;
        case PIANO_MSD_OPT_MAINT:
            return (g->option_mask & (1u << PIANO_MSD_OPT_MAINT))
                ? PIANO_MSD_CHOOSE_MAINT : PIANO_MSD_CANCELLED;
        case PIANO_MSD_OPT_FASTBOOT:
            return PIANO_MSD_CHOOSE_FASTBOOT;
        case PIANO_MSD_OPT_CANCEL:
        default:
            return PIANO_MSD_CANCELLED;
        }
    default:
        return PIANO_MSD_PENDING;
    }
}

/* UEFI EFI_MEMORY_TYPE constants (UEFI Spec 2.10 Table 7-6). */
enum {
    UEFI_MEM_RESERVED = 0,
    UEFI_MEM_LOADER_CODE = 1,
    UEFI_MEM_LOADER_DATA = 2,
    UEFI_MEM_BS_CODE = 3,
    UEFI_MEM_BS_DATA = 4,
    UEFI_MEM_RT_CODE = 5,
    UEFI_MEM_RT_DATA = 6,
    UEFI_MEM_CONVENTIONAL = 7,
    UEFI_MEM_ACPI_RECLAIM = 9,
    UEFI_MEM_ACPI_NVS = 10,
    UEFI_MEM_PERSISTENT = 14
};

void piano_tools_summarize_memmap(const struct piano_mem_region *regions, size_t count,
                                  struct piano_mem_summary *out)
{
    if (!out)
        return;
    out->total_ram_bytes = 0;
    out->free_conventional_bytes = 0;
    out->boot_services_bytes = 0;
    out->runtime_bytes = 0;
    out->acpi_bytes = 0;
    out->descriptor_count = (uint32_t)count;

    if (!regions)
        return;

    for (size_t i = 0; i < count; ++i) {
        uint64_t bytes = regions[i].pages << 12;
        switch (regions[i].type) {
        case UEFI_MEM_CONVENTIONAL:
            out->free_conventional_bytes += bytes;
            out->total_ram_bytes += bytes;
            break;
        case UEFI_MEM_LOADER_CODE:
        case UEFI_MEM_LOADER_DATA:
        case UEFI_MEM_BS_CODE:
        case UEFI_MEM_BS_DATA:
            out->boot_services_bytes += bytes;
            out->total_ram_bytes += bytes;
            break;
        case UEFI_MEM_RT_CODE:
        case UEFI_MEM_RT_DATA:
            out->runtime_bytes += bytes;
            out->total_ram_bytes += bytes;
            break;
        case UEFI_MEM_ACPI_RECLAIM:
        case UEFI_MEM_ACPI_NVS:
            out->acpi_bytes += bytes;
            out->total_ram_bytes += bytes;
            break;
        case UEFI_MEM_PERSISTENT:
            out->total_ram_bytes += bytes;
            break;
        default:
            /* MMIO / Reserved / Unusable are excluded from system RAM total. */
            break;
        }
    }
}

enum piano_entry_role piano_tools_classify_entry_id(const char *id)
{
    if (!id || !id[0])
        return PIANO_ROLE_OTHER;
    if (ascii_eq(id, "macos-rollback"))
        return PIANO_ROLE_MACOS_ROLLBACK;
    if (ascii_eq(id, "maint-linux"))
        return PIANO_ROLE_MAINT_LINUX;
    if (ascii_eq(id, "fastboot"))
        return PIANO_ROLE_FASTBOOT;
    if (ascii_starts_with(id, "macos-") && ascii_ends_with(id, "-diag"))
        return PIANO_ROLE_MACOS_DIAG;
    if (ascii_eq(id, "macos") || ascii_starts_with(id, "macos-"))
        return PIANO_ROLE_MACOS_PRIMARY;
    return PIANO_ROLE_OTHER;
}
