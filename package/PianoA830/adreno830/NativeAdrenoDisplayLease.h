/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_DISPLAY_LEASE_H
#define NATIVE_ADRENO_DISPLAY_LEASE_H

#include "../../include/PianoDisplayProducer.h"

namespace adrenodisplay {

/* The swap watermark alone can precede another writer. Certify a drained
 * ring with its issue lock held, then publish the BO exclusion under it. */
inline bool canAcquire(const pianodisplay::Fence &now,const pianodisplay::Fence &target)
{
    return now.completed==now.issued && now.covers(target);
}

class BackingLease {
    bool held_=false;
    bool retiring_=false;
public:
    // Acquisition/release and writers are serialized by the VM lock.
    bool begin()
    {
        if(held_)return false;
        __atomic_store_n(&retiring_,false,__ATOMIC_RELAXED);
        __atomic_store_n(&held_,true,__ATOMIC_RELEASE);
        return true;
    }
    bool held() const {return __atomic_load_n(&held_,__ATOMIC_ACQUIRE);}
    void requestRetire() {__atomic_store_n(&retiring_,true,__ATOMIC_RELEASE);}
    bool effective() const {return held() && !__atomic_load_n(&retiring_,__ATOMIC_ACQUIRE);}
    void end() {__atomic_store_n(&held_,false,__ATOMIC_RELEASE);}
};

}  // namespace adrenodisplay
#endif
