/* SPDX-License-Identifier: MIT */
#pragma once
#include "../../include/PianoHaltTrace.h"
#include "A830ExitTrace.h"

// Returning true means both firmware calls returned. The board panics then.
// The claim is held across the fallback so an orderly halt cannot start in
// between. There are no allocations or power/HFI locks on this path.
template<class Claim, class Stage, class Record, class Issue>
bool a830Emergency(A830ExitOrigin origin, Claim claim, Stage stage, Record record, Issue issue)
{
    if (!claim(PH_EMERGENCY)) {
        stage(PH_GPU_VETO + unsigned(origin));
        return false;
    }
    record(PR_GPU_OFF + unsigned(origin));
    issue(0x84000008u);
    record(PR_GPU_RESET + unsigned(origin));
    issue(0x84000009u);
    record(PR_NONE);
    return true;
}
