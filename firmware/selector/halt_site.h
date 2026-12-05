// SPDX-License-Identifier: BSD-2-Clause-Patent
// Separate from the previous XNU session. Multiple firmware boots may occur
// before another instrumented XNU boot consumes this byte.
#ifndef PIANO_FW_HALT_SITE_H
#define PIANO_FW_HALT_SITE_H
#define PIANO_FW_SITE_OFFSET 0x70u
enum piano_fw_site {
    PF_SELECTOR = 0xb1, PF_FLAG, PF_GUARD_FASTBOOT, PF_GUARD_OFF, PF_TOOLS_FASTBOOT,
    PF_UNIXNU_RESTART, PF_UNIXNU_OFF, PF_MENU_RESTART, PF_MENU_OFF, PF_FASTBOOT
};
static inline int piano_fw_ours(unsigned v) { return v >= PF_SELECTOR && v <= PF_FASTBOOT; }
#endif
