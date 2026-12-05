// SPDX-License-Identifier: BSD-2-Clause-Patent
// The DXE menu and UniXNULib are independent EFI binaries. Record the call
// site through the native EE0 SDAM channel, before invoking ResetSystem.
#ifndef PIANO_FW_HALT_H
#define PIANO_FW_HALT_H
#include "halt_site.h"
static inline int PianoFwWait(volatile UINT32 *channel)
{
    for (unsigned i = 0; i < 1000; ++i) {
        UINT32 st = channel[2];
        if (st & 1) return !(st & 14);
    }
    return 0;
}
static inline void PianoFwHaltSite(unsigned code)
{
    volatile UINT32 *core = (volatile UINT32 *)0x0c400000UL;
    volatile UINT32 *cfg = (volatile UINT32 *)0x0c42d000UL;
    unsigned count = core[1] & 0x7ff;
    if ((core[0] >> 28) != 7 || count > 1024) return;
    for (unsigned i = 0; i < count; ++i) {
        if (((core[0x800+i] >> 8) & 0xfff) != 0x71 || (cfg[i]&7)) continue;
        volatile UINT32 *obs = (volatile UINT32 *)((UINTN)0x0c440000+0x20U*i);
        volatile UINT32 *owner = (volatile UINT32 *)((UINTN)0x0c500000+0x1000U*i);
        obs[0] = (1u<<27) | (PIANO_FW_SITE_OFFSET<<4);
        __asm__ volatile("dsb sy" ::: "memory");
        if (!PianoFwWait(obs)) return;
        unsigned old = obs[6]&0xff;
        if (old && !piano_fw_ours(old)) return;
        owner[4] = code;
        __asm__ volatile("dsb sy" ::: "memory");
        owner[0] = PIANO_FW_SITE_OFFSET<<4;
        __asm__ volatile("dsb sy" ::: "memory");
        (void)PianoFwWait(owner);
        return;
    }
}
#endif
