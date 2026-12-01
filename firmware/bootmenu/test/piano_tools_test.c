/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "piano_tools_logic.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond, msg)                                                 \
    do {                                                                 \
        g_checks++;                                                      \
        if (!(cond)) {                                                   \
            fprintf(stderr, "FAIL: %s (line %d)\n", (msg), __LINE__);    \
            g_failures++;                                                \
        }                                                                \
    } while (0)

static void test_key_mapping(void)
{
    unsigned digit = 99;

    /* Volume Up (SCAN_LEFT) and Up arrow move UP; Volume Down (SCAN_RIGHT) and Down move DOWN. */
    CHECK(piano_tools_map_key(PIANO_SCAN_LEFT, 0, NULL) == PIANO_TKEY_UP, "SCAN_LEFT -> UP (Vol Up)");
    CHECK(piano_tools_map_key(PIANO_SCAN_UP, 0, NULL) == PIANO_TKEY_UP, "SCAN_UP -> UP");
    CHECK(piano_tools_map_key(PIANO_SCAN_VOLUME_UP, 0, NULL) == PIANO_TKEY_UP, "SCAN_VOLUME_UP -> UP");
    CHECK(piano_tools_map_key(PIANO_SCAN_RIGHT, 0, NULL) == PIANO_TKEY_DOWN, "SCAN_RIGHT -> DOWN (Vol Down, NOT select!)");
    CHECK(piano_tools_map_key(PIANO_SCAN_DOWN, 0, NULL) == PIANO_TKEY_DOWN, "SCAN_DOWN -> DOWN");
    CHECK(piano_tools_map_key(PIANO_SCAN_VOLUME_DOWN, 0, NULL) == PIANO_TKEY_DOWN, "SCAN_VOLUME_DOWN -> DOWN");

    /* Confirm / Back / Refresh / Digits / Home / End. */
    CHECK(piano_tools_map_key(0, '\r', NULL) == PIANO_TKEY_SELECT, "CR -> SELECT (Power/Enter)");
    CHECK(piano_tools_map_key(0, '\n', NULL) == PIANO_TKEY_SELECT, "LF -> SELECT");
    CHECK(piano_tools_map_key(0, ' ', NULL) == PIANO_TKEY_SELECT, "Space -> SELECT");
    CHECK(piano_tools_map_key(PIANO_SCAN_SUSPEND, 0, NULL) == PIANO_TKEY_SELECT, "SUSPEND -> SELECT");
    CHECK(piano_tools_map_key(PIANO_SCAN_ESC, 0, NULL) == PIANO_TKEY_BACK, "ESC -> BACK");
    CHECK(piano_tools_map_key(0, '\b', NULL) == PIANO_TKEY_BACK, "Backspace -> BACK");
    CHECK(piano_tools_map_key(0, 'q', NULL) == PIANO_TKEY_BACK, "q -> BACK");
    CHECK(piano_tools_map_key(0, 'r', NULL) == PIANO_TKEY_REFRESH, "r -> REFRESH");
    CHECK(piano_tools_map_key(0, 'k', NULL) == PIANO_TKEY_UP, "k -> UP");
    CHECK(piano_tools_map_key(0, 'j', NULL) == PIANO_TKEY_DOWN, "j -> DOWN");
    CHECK(piano_tools_map_key(PIANO_SCAN_HOME, 0, NULL) == PIANO_TKEY_HOME, "HOME -> HOME");
    CHECK(piano_tools_map_key(PIANO_SCAN_END, 0, NULL) == PIANO_TKEY_END, "END -> END");
    CHECK(piano_tools_map_key(0, '4', &digit) == PIANO_TKEY_DIGIT && digit == 4, "'4' -> DIGIT 4");
    CHECK(piano_tools_map_key(0, '0', &digit) == PIANO_TKEY_NONE && digit == 0, "'0' -> NONE");
    CHECK(piano_tools_map_key(0x0010, 0, NULL) == PIANO_TKEY_NONE, "unknown scan -> NONE");
}

static void test_restart_reason(void)
{
    struct piano_restart_reason_info info;
    piano_tools_decode_restart_reason(0x00, &info);
    CHECK(info.code == 0 && !info.warm_bit && strcmp(info.label, "Normal") == 0, "0x00 -> Normal");

    piano_tools_decode_restart_reason(0x05, &info);
    CHECK(info.code == 2 && info.warm_bit && strcmp(info.label, "Bootloader (Fastboot)") == 0, "0x05 -> Bootloader + warm");

    piano_tools_decode_restart_reason(0x02, &info);
    CHECK(info.code == 1 && !info.warm_bit && strcmp(info.label, "Recovery") == 0, "0x02 -> Recovery");

    piano_tools_decode_restart_reason(0x20, &info);
    CHECK(info.code == 0x10 && strcmp(info.label, "Custom/Other") == 0, "0x20 -> Custom/Other");
}

static void test_bootflag_helpers(void)
{
    struct piano_bootflag_info info;
    uint8_t next = 0xFF;
    enum piano_target target = PIANO_TARGET_STOCK;

    /* Factory 0x00 -> default macOS; toggle cycles macOS -> Ubuntu (0xE8). */
    piano_tools_decode_bootflag(0x00, &info);
    CHECK(info.owned && !info.default_android && !info.default_ubuntu &&
          !info.once_android && !info.once_macos && !info.once_ubuntu, "0x00 owned macOS");
    CHECK(strcmp(info.default_os, "macOS") == 0, "0x00 label macOS");
    CHECK(strcmp(info.oneshot_desc, "None") == 0, "0x00 no one-shot");

    CHECK(piano_tools_bootflag_toggle_default(0x00, &target, &next) == 0, "toggle 0x00 ok");
    CHECK(target == PIANO_TARGET_UBUNTU && next == 0xE8u, "0x00 -> 0xE8 (default Ubuntu)");

    /* Cycle Ubuntu -> Android (0xE4) -> macOS (0x00 factory). */
    CHECK(piano_tools_bootflag_toggle_default(0xE8, &target, &next) == 0, "toggle 0xE8 ok");
    CHECK(target == PIANO_TARGET_ANDROID && next == 0xE4u, "0xE8 -> 0xE4 (default Android)");
    CHECK(piano_tools_bootflag_toggle_default(0xE4, &target, &next) == 0, "toggle 0xE4 ok");
    CHECK(target == PIANO_TARGET_MACOS && next == 0x00u, "0xE4 -> 0x00 (factory macOS)");

    /* set_default maps to the three PIANO_REQ_DEFAULT_* requests of v2. */
    CHECK(piano_tools_bootflag_set_default(0x00, PIANO_TARGET_ANDROID, &next) == 0 && next == 0xE4u, "0x00 set Android -> 0xE4");
    CHECK(piano_tools_bootflag_set_default(0x00, PIANO_TARGET_MACOS, &next) == 0 && next == 0x00u, "0x00 set macOS -> 0x00");
    CHECK(piano_tools_bootflag_set_default(0x00, PIANO_TARGET_UBUNTU, &next) == 0 && next == 0xE8u, "0x00 set Ubuntu -> 0xE8");
    next = 0xEE;
    CHECK(piano_tools_bootflag_set_default(0x00, PIANO_TARGET_STOCK, &next) == -1 && next == 0xEE, "refuse non-default target");

    /* Legacy v1 input still decodes and still gets a v2 write. 0xA4 (default Android) -> macOS 0x00. */
    piano_tools_decode_bootflag(0xA4, &info);
    CHECK(info.owned && info.default_android && strcmp(info.default_os, "HyperOS") == 0, "0xA4 HyperOS");
    CHECK(piano_tools_bootflag_toggle_default(0xA4, &target, &next) == 0, "toggle 0xA4 ok");
    CHECK(target == PIANO_TARGET_MACOS && next == 0x00u, "0xA4 -> 0x00 (factory macOS)");

    /* Toggle and set_default preserve the pending one-shot. */
    piano_tools_decode_bootflag(0xA1, &info);
    CHECK(info.owned && !info.default_android && info.once_android, "0xA1 decoded");
    CHECK(piano_tools_bootflag_set_default(0xA1, PIANO_TARGET_UBUNTU, &next) == 0 && next == 0xE9u, "0xA1 set default Ubuntu -> 0xE9");
    CHECK(piano_tools_bootflag_toggle_default(0xE5, &target, &next) == 0 &&
          target == PIANO_TARGET_MACOS && next == 0xE1u, "0xE5 toggle -> macOS keeping once Android -> 0xE1");
    CHECK(piano_tools_bootflag_clear_oneshot(0xE5, &next) == 0 && next == 0xE4u, "0xE5 clear once -> 0xE4");
    CHECK(piano_tools_bootflag_clear_oneshot(0xA1, &next) == 0 && next == 0x00u, "0xA1 clear once -> 0x00");

    /* v2 decode across the three OSes: ONCE field and DEFAULT field. */
    piano_tools_decode_bootflag(0xE1, &info);
    CHECK(info.owned && info.once_android && !info.default_ubuntu &&
          strcmp(info.default_os, "macOS") == 0 &&
          strcmp(info.oneshot_desc, "Next boot: HyperOS (once)") == 0, "0xE1 once Android");
    piano_tools_decode_bootflag(0xE2, &info);
    CHECK(info.owned && info.once_macos && !info.default_android &&
          strcmp(info.oneshot_desc, "Next boot: macOS (once)") == 0, "0xE2 once macOS");
    piano_tools_decode_bootflag(0xE3, &info);
    CHECK(info.owned && info.once_ubuntu && strcmp(info.default_os, "macOS") == 0 &&
          strcmp(info.oneshot_desc, "Next boot: Ubuntu (once)") == 0, "0xE3 once Ubuntu");
    piano_tools_decode_bootflag(0xE8, &info);
    CHECK(info.owned && info.default_ubuntu && strcmp(info.default_os, "Ubuntu") == 0 &&
          strcmp(info.oneshot_desc, "None") == 0, "0xE8 default Ubuntu");
    piano_tools_decode_bootflag(0xE9, &info);
    CHECK(info.owned && info.default_ubuntu && info.once_android &&
          strcmp(info.default_os, "Ubuntu") == 0 &&
          strcmp(info.oneshot_desc, "Next boot: HyperOS (once)") == 0, "0xE9 Ubuntu default + once Android");

    /* v1 frozen family keeps its meaning: 0xA2 once macOS, 0xA6 default Android + once macOS. */
    piano_tools_decode_bootflag(0xA2, &info);
    CHECK(info.owned && info.once_macos && strcmp(info.default_os, "macOS") == 0, "0xA2 v1 once macOS");
    piano_tools_decode_bootflag(0xA6, &info);
    CHECK(info.owned && info.default_android && info.once_macos &&
          strcmp(info.default_os, "HyperOS") == 0 &&
          strcmp(info.oneshot_desc, "Next boot: macOS (once)") == 0, "0xA6 v1 Android default + once macOS");

    /* The reserved Windows DEFAULT code (hand-written 0xEC) displays read-only as the macOS fallback. */
    piano_tools_decode_bootflag(0xEC, &info);
    CHECK(info.owned && !info.default_android && !info.default_ubuntu &&
          strcmp(info.default_os, "Windows (reserved, boots macOS)") == 0 &&
          strcmp(info.oneshot_desc, "None") == 0, "0xEC reserved Windows display");
    CHECK(piano_tools_bootflag_toggle_default(0xEC, &target, &next) == 0 &&
          target == PIANO_TARGET_MACOS && next == 0x00u, "0xEC toggle -> macOS 0x00");

    /* Foreign bytes (0x01, both-once 0xA3/0xA7, 0xA8 reserved bit 3, 0xFF) MUST be refused! */
    static const uint8_t foreign[] = {0x01, 0x55, 0xA3, 0xA7, 0xA8, 0xB0, 0xFF};
    for (size_t i = 0; i < sizeof(foreign); ++i) {
        piano_tools_decode_bootflag(foreign[i], &info);
        CHECK(!info.owned, "foreign bootflag marked !owned");
        next = 0xEE;
        CHECK(piano_tools_bootflag_set_default(foreign[i], PIANO_TARGET_ANDROID, &next) == -1 && next == 0xEE, "refuse set_default on foreign");
        CHECK(piano_tools_bootflag_toggle_default(foreign[i], &target, &next) == -1, "refuse toggle on foreign");
        CHECK(piano_tools_bootflag_clear_oneshot(foreign[i], &next) == -1, "refuse clear_oneshot on foreign");
    }
}

static void test_bootguard_helpers(void)
{
    struct piano_bootguard_info info;
    uint8_t next = 0xFF;

    piano_tools_decode_bootguard(0x00, &info);
    CHECK(info.owned && info.fail_count == 0 && !info.using_rollback && !info.last_failed, "0x00 clean");
    CHECK(!piano_tools_bootguard_needs_manual_clear(0x00), "0x00 needs no manual clear");

    piano_tools_decode_bootguard(0x51, &info);
    CHECK(info.owned && info.fail_count == 1 && !info.using_rollback, "0x51 count=1");
    CHECK(piano_tools_bootguard_needs_manual_clear(0x51), "0x51 must clear before manual boot");
    CHECK(piano_tools_bootguard_clear_target(0x51, &next) == 0 && next == 0x00, "clear 0x51 -> 0x00");

    piano_tools_decode_bootguard(0x56, &info);
    CHECK(info.owned && info.fail_count == 2 && info.using_rollback && !info.last_failed, "0x56 count=2 rollback");
    CHECK(piano_tools_bootguard_needs_manual_clear(0x56), "0x56 must clear before manual boot");
    CHECK(piano_tools_bootguard_clear_target(0x56, &next) == 0 && next == 0x00, "clear 0x56 -> 0x00");

    piano_tools_decode_bootguard(0x58, &info);
    CHECK(info.owned && info.fail_count == 0 && info.last_failed, "0x58 LAST_FAILED count=0");
    CHECK(!piano_tools_bootguard_needs_manual_clear(0x58), "0x58 needs no manual clear");
    CHECK(piano_tools_bootguard_clear_target(0x58, &next) == 0 && next == 0x00, "clear 0x58 -> 0x00");

    /* Foreign bytes MUST NEVER be written. */
    static const uint8_t foreign[] = {0x01, 0x40, 0x60, 0xA0, 0xFF};
    for (size_t i = 0; i < sizeof(foreign); ++i) {
        piano_tools_decode_bootguard(foreign[i], &info);
        CHECK(!info.owned, "foreign bootguard marked !owned");
        CHECK(!piano_tools_bootguard_needs_manual_clear(foreign[i]), "foreign needs no manual clear");
        next = 0xEE;
        CHECK(piano_tools_bootguard_clear_target(foreign[i], &next) == -1 && next == 0xEE, "refuse clear foreign 0x4A");
    }
}

static void test_msd_confirmation_guard(void)
{
    struct piano_msd_guard g;

    /* Default selection is ALWAYS Cancel so an accidental Enter/Power cannot enable MSD! */
    piano_msd_guard_init(&g, true, true);
    CHECK(g.selected == PIANO_MSD_OPT_CANCEL, "MSD guard defaults to Cancel");
    CHECK(piano_msd_guard_handle(&g, PIANO_TKEY_SELECT) == PIANO_MSD_CANCELLED, "immediate Select -> Cancel");

    /* Explicit Down -> Enable -> Select confirms MSD. */
    piano_msd_guard_init(&g, true, true);
    CHECK(piano_msd_guard_handle(&g, PIANO_TKEY_DOWN) == PIANO_MSD_PENDING && g.selected == PIANO_MSD_OPT_ENABLE, "Down -> Enable");
    CHECK(piano_msd_guard_handle(&g, PIANO_TKEY_SELECT) == PIANO_MSD_CONFIRMED_ENABLE, "Select on Enable -> CONFIRMED");

    /* Down x2 -> Maint OS, Down x3 -> Fastboot, Back always cancels. */
    piano_msd_guard_init(&g, true, true);
    CHECK(piano_msd_guard_handle(&g, PIANO_TKEY_DOWN) == PIANO_MSD_PENDING, "step 1");
    CHECK(piano_msd_guard_handle(&g, PIANO_TKEY_DOWN) == PIANO_MSD_PENDING && g.selected == PIANO_MSD_OPT_MAINT, "step 2 -> Maint");
    CHECK(piano_msd_guard_handle(&g, PIANO_TKEY_SELECT) == PIANO_MSD_CHOOSE_MAINT, "Select Maint");
    CHECK(piano_msd_guard_handle(&g, PIANO_TKEY_DOWN) == PIANO_MSD_PENDING && g.selected == PIANO_MSD_OPT_FASTBOOT, "step 3 -> Fastboot");
    CHECK(piano_msd_guard_handle(&g, PIANO_TKEY_SELECT) == PIANO_MSD_CHOOSE_FASTBOOT, "Select Fastboot");
    CHECK(piano_msd_guard_handle(&g, PIANO_TKEY_BACK) == PIANO_MSD_CANCELLED, "Back -> Cancelled");

    /* When MSD and Maint are unavailable, Down skips directly from Cancel to Fastboot. */
    piano_msd_guard_init(&g, false, false);
    CHECK(piano_msd_guard_handle(&g, PIANO_TKEY_DOWN) == PIANO_MSD_PENDING && g.selected == PIANO_MSD_OPT_FASTBOOT, "skips unavailable options");
    CHECK(piano_msd_guard_handle(&g, PIANO_TKEY_UP) == PIANO_MSD_PENDING && g.selected == PIANO_MSD_OPT_CANCEL, "wraps back to Cancel");
}

static void test_memmap_and_entries(void)
{
    const struct piano_mem_region regions[] = {
        {7, 262144}, /* 1024 MiB Conventional */
        {4, 16384},  /* 64 MiB BS Data */
        {6, 4096},   /* 16 MiB RT Data */
        {9, 256},    /* 1 MiB ACPI Reclaim */
        {11, 65536}, /* MMIO (ignored in RAM total) */
        {0, 4096},   /* Reserved (ignored in RAM total) */
    };
    struct piano_mem_summary s;
    piano_tools_summarize_memmap(regions, sizeof(regions) / sizeof(regions[0]), &s);
    CHECK(s.descriptor_count == 6, "memmap descriptor count");
    CHECK(s.free_conventional_bytes == (1024ULL << 20), "free conventional = 1024 MiB");
    CHECK(s.boot_services_bytes == (64ULL << 20), "boot services = 64 MiB");
    CHECK(s.runtime_bytes == (16ULL << 20), "runtime = 16 MiB");
    CHECK(s.acpi_bytes == (1ULL << 20), "acpi = 1 MiB");
    CHECK(s.total_ram_bytes == (1105ULL << 20), "total RAM excludes MMIO/Reserved");

    CHECK(piano_tools_classify_entry_id("macos-27.3") == PIANO_ROLE_MACOS_PRIMARY, "macos-27.3 -> PRIMARY");
    CHECK(piano_tools_classify_entry_id("macos") == PIANO_ROLE_MACOS_PRIMARY, "macos -> PRIMARY");
    CHECK(piano_tools_classify_entry_id("macos-rollback") == PIANO_ROLE_MACOS_ROLLBACK, "macos-rollback -> ROLLBACK");
    CHECK(piano_tools_classify_entry_id("macos-27.3-diag") == PIANO_ROLE_MACOS_DIAG, "macos-27.3-diag -> DIAG");
    CHECK(piano_tools_classify_entry_id("maint-linux") == PIANO_ROLE_MAINT_LINUX, "maint-linux -> MAINT_LINUX");
    CHECK(piano_tools_classify_entry_id("fastboot") == PIANO_ROLE_FASTBOOT, "fastboot -> FASTBOOT");
    CHECK(piano_tools_classify_entry_id("reset") == PIANO_ROLE_OTHER, "reset -> OTHER");
    CHECK(piano_tools_classify_entry_id(NULL) == PIANO_ROLE_OTHER, "NULL -> OTHER");
}

int main(void)
{
    test_key_mapping();
    test_restart_reason();
    test_bootflag_helpers();
    test_bootguard_helpers();
    test_msd_confirmation_guard();
    test_memmap_and_entries();

    if (g_failures) {
        fprintf(stderr, "FAIL: piano_tools_test (%d/%d checks failed)\n", g_failures, g_checks);
        return 1;
    }
    printf("PASS: piano_tools_test (%d checks)\n", g_checks);
    return 0;
}
