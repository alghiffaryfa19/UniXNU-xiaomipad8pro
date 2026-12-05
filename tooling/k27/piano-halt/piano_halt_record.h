// SPDX-License-Identifier: GPL-2.0-or-later
// PMK8550 SID 0, PPID 0x071. Single-byte atomic records. Neither selector
// byte (49/4a), ABL's reason (48), nor the RTC offset (72..75) overlaps.
#ifndef PIANO_HALT_RECORD_H
#define PIANO_HALT_RECORD_H
#include <stdint.h>
#include "piano_halt_trace.h"
enum { PH_FIRST = 0x50, PH_BYTES = 32, PH_FIRST_EVENT = 2, PH_LAST_EVENT = 29, PH_WDT = 30,
       PH_SITE = 31, PH_MAGIC = 0xd7, PH_VERSION = 0x31, PH_CLEARING = 0xd6 };
static inline const char *piano_event_name(unsigned e)
{
    static const char *const names[] = {"idle","reboot","pass1-start","pass1-end","pass2-start","pass2-end",
        "A830-shutdown","ufs-sync-issued","ufs-sync-done","final-PEHaltRestart","usb-host-priority",
        "NativeRamBlock","NativeUfs","PianoWifi","PianoBluetooth","PianoPower","PianoIR","PianoTorch",
        "console-restart","thermal-halt","halt-timeout","panic","console-panic","quick-reboot","guard-no-ping","console-fastboot"};
    static const char *const veto[] = {"A830-veto-raw105","A830-veto-deadline","A830-veto-strict-off",
        "A830-veto-restart-reoff","A830-veto-lost-off"};
    if (e < sizeof(names)/sizeof(names[0])) return names[e];
    if (e > PH_GPU_VETO && e <= PH_GPU_VETO + 5) return veto[e-PH_GPU_VETO-1];
    return "invalid";
}
static inline const char *piano_site_name(unsigned s)
{
    static const char *const names[] = {"none-recorded","timed-PSCI","guard-stuck-CPU","guard-no-exec",
        "guard-test-watchdog-armed","PE-reset","PE-off","halt-fallback-reset","halt-fallback-off",
        "panic-PE-reset","panic-PE-off","panic-fallback-reset","panic-fallback-off","USB-PE-reset","USB-fastboot-PE-reset"};
    static const char *const off[] = {"A830-off-raw105","A830-off-deadline","A830-off-strict-off",
        "A830-off-restart-reoff","A830-off-lost-off"};
    static const char *const reset[] = {"A830-reset-raw105","A830-reset-deadline","A830-reset-strict-off",
        "A830-reset-restart-reoff","A830-reset-lost-off"};
    if (s < sizeof(names)/sizeof(names[0])) return names[s];
    if (s > PR_GPU_OFF && s <= PR_GPU_OFF+5) return off[s-PR_GPU_OFF-1];
    if (s > PR_GPU_RESET && s <= PR_GPU_RESET+5) return reset[s-PR_GPU_RESET-1];
    return "invalid";
}
// 0 virgin, 1 previous boot, 2 interrupted clearing, -1 foreign.
static inline int piano_record_kind(const uint8_t *r)
{
    if (r[0] == PH_MAGIC && r[1] == PH_VERSION) return 1;
    if (r[0] == PH_CLEARING && (!r[1] || r[1] == PH_VERSION)) return 2;
    for (unsigned i=0; i<PH_BYTES; ++i) if (r[i]) return -1;
    return 0;
}
static inline unsigned piano_event_slot(unsigned *next)
{
    // Preserve the prefix and the latest event in an exceptionally long walk.
    return *next < PH_LAST_EVENT ? (*next)++ : PH_LAST_EVENT;
}
static inline void piano_record_decode(const uint8_t *r, char *buf, unsigned size)
{
    unsigned last=0, used=0;
    for (unsigned i=PH_FIRST_EVENT; i<=PH_LAST_EVENT && r[i]; ++i)
        if (r[i] < PH_GPU_VETO) last=r[i];
    static const char *const watchdog[] = {"off","timer","guard","timer+guard","sleep","timer+sleep","guard+sleep","timer+guard+sleep"};
    int n=snprintf(buf,size,"last=%s resetter=%s watchdog=%s trail=",piano_event_name(last),
                   piano_site_name(r[PH_SITE]),r[PH_WDT]<8?watchdog[r[PH_WDT]]:"invalid");
    if (n<0 || (unsigned)n>=size) return;
    used=(unsigned)n;
    for (unsigned i=PH_FIRST_EVENT; i<=PH_LAST_EVENT && r[i]; ++i) {
        n=snprintf(buf+used,size-used,"%s%s",i==PH_FIRST_EVENT?"":">",piano_event_name(r[i]));
        if (n<0 || (unsigned)n>=size-used) return;
        used+=(unsigned)n;
    }
}
#endif
