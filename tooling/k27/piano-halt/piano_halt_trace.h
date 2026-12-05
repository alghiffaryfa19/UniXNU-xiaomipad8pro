// SPDX-License-Identifier: GPL-2.0-or-later
// Board ABI shared with XNU's arm64/piano_halt_trace.h.
#ifndef PIANO_HALT_TRACE_H
#define PIANO_HALT_TRACE_H
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif
enum piano_halt_event {
    PH_REBOOT = 1, PH_PASS1, PH_PASS1_END, PH_PASS2, PH_PASS2_END, PH_GPU_SHUTDOWN,
    PH_UFS_ISSUED, PH_UFS_DONE, PH_FINAL, PH_USBHOST, PH_RAMBLOCK, PH_UFS,
    PH_WIFI, PH_BT, PH_POWER, PH_IR, PH_TORCH, PH_USB, PH_THERMAL, PH_TIMEOUT,
    PH_PANIC, PH_USB_PANIC, PH_QUICK, PH_GUARD_NOPING, PH_USB_FASTBOOT, PH_GPU_VETO = 32 /* + A830ExitOrigin, 1..5 */
};
enum piano_reset_site {
    PR_NONE, PR_TIMER, PR_GUARD_CPU, PR_GUARD_EXEC, PR_GUARD_TEST,
    PR_PE_RESET, PR_PE_OFF, PR_FALLBACK_RESET, PR_FALLBACK_OFF,
    PR_PANIC_PE_RESET, PR_PANIC_PE_OFF, PR_PANIC_FALLBACK_RESET, PR_PANIC_FALLBACK_OFF,
    PR_USB_PE, PR_USB_FASTBOOT_PE, PR_GPU_OFF = 32, PR_GPU_RESET = 48 /* + A830ExitOrigin */
};
enum piano_halt_owner { PH_IDLE, PH_ORDERLY, PH_EMERGENCY, PH_CONSOLE, PH_CONSOLE_FASTBOOT };
// A single commit point orders concurrent orderly, timer, console and GPU requests.
static inline int piano_halt_try_claim(unsigned *word, unsigned owner)
{
    unsigned idle = PH_IDLE;
    return __atomic_compare_exchange_n(word, &idle, owner, false, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED);
}
void piano_halt_stage(unsigned event);
int piano_halt_claim(unsigned owner);
void piano_halt_release(unsigned owner);
void piano_halt_reset_site(unsigned site);
void piano_halt_set_gpu_shutdown(void (*callback)(void));
#ifdef __cplusplus
}
#endif
#endif
