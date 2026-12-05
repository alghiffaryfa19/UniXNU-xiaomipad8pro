// SPDX-License-Identifier: GPL-2.0-or-later
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "piano_halt_record.h"

int main(void)
{
    uint8_t bank[256], *r = bank + PH_FIRST;
    memset(bank,0xa5,sizeof(bank));
    memset(r,0,PH_BYTES);
    assert(piano_record_kind(r)==0);
    r[PH_SITE]=63;
    assert(piano_record_kind(r)==-1);
    r[PH_SITE]=0;
    r[0]=PH_CLEARING;
    assert(piano_record_kind(r)==2);
    r[1]=PH_VERSION;
    assert(piano_record_kind(r)==2);
    r[0]=PH_MAGIC;
    assert(piano_record_kind(r)==1);

    unsigned next=PH_FIRST_EVENT;
    const unsigned stages[]={PH_REBOOT,PH_GPU_SHUTDOWN,PH_PASS1,PH_PASS1_END,PH_PASS2,
                             PH_PASS2_END,PH_UFS_ISSUED,PH_UFS_DONE,PH_FINAL};
    char text[768];
    for (unsigned i=0;i<sizeof(stages)/sizeof(stages[0]);++i) {
        r[piano_event_slot(&next)]=(uint8_t)stages[i];
        for (unsigned site=PR_NONE;site<=PR_GPU_RESET+5;++site) {
            if (!strcmp(piano_site_name(site),"invalid")) continue;
            r[PH_SITE]=(uint8_t)site;
            piano_record_decode(r,text,sizeof(text));
            char expected[128];
            snprintf(expected,sizeof(expected),"last=%s resetter=%s ",piano_event_name(stages[i]),piano_site_name(site));
            assert(!strncmp(text,expected,strlen(expected)));
        }
    }
    r[PH_SITE]=PR_PE_RESET;
    piano_record_decode(r,text,sizeof(text));
    assert(!strcmp(text,"last=final-PEHaltRestart resetter=PE-reset watchdog=off trail=reboot>A830-shutdown>"
                        "pass1-start>pass1-end>pass2-start>pass2-end>ufs-sync-issued>ufs-sync-done>final-PEHaltRestart"));
    r[piano_event_slot(&next)]=PH_GPU_VETO+2;
    piano_record_decode(r,text,sizeof(text));
    assert(!strncmp(text,"last=final-PEHaltRestart ",25) && strstr(text,">A830-veto-deadline"));
    while (next<PH_LAST_EVENT) r[piano_event_slot(&next)]=PH_RAMBLOCK;
    for (unsigned i=0;i<1000;++i) r[piano_event_slot(&next)]=PH_FINAL;
    assert(r[PH_SITE]==PR_PE_RESET && r[PH_WDT]==0);
    assert(bank[0x48]==0xa5 && bank[0x49]==0xa5 && bank[0x4a]==0xa5 && bank[0x70]==0xa5 && bank[0x72]==0xa5);
    unsigned owner=PH_IDLE;
    assert(piano_halt_try_claim(&owner, PH_ORDERLY) && !piano_halt_try_claim(&owner, PH_EMERGENCY));
    puts("PASS record initialization, nine stages x all reset sites, clean order, veto, saturation, protected cells and claim");
    return 0;
}
