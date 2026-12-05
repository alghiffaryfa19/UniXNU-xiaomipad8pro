/* SPDX-License-Identifier: MIT */
#ifndef A830_BV_PROGRESS_H
#define A830_BV_PROGRESS_H
#include "A830Regs.h"

/* Gen8 exposes the BV ring pointer globally. Its IB registers use the BV pipe aperture. */
struct A830BvProgress {
    uint32_t rptr,ib1_lo,ib1_hi,ib1_rem,ib2_lo,ib2_hi,ib2_rem;

    template<typename ReadPipe>
    bool readIbs(ReadPipe read)
    {
        return read(A8XX_CP_IB1_BASE,ib1_lo) && read(A8XX_CP_IB1_BASE_HI,ib1_hi) && read(A8XX_CP_IB1_REM_SIZE,ib1_rem) &&
               read(A8XX_CP_IB2_BASE,ib2_lo) && read(A8XX_CP_IB2_BASE_HI,ib2_hi) && read(A8XX_CP_IB2_REM_SIZE,ib2_rem);
    }

    bool changed(const A830BvProgress &last) const
    {
        return rptr!=last.rptr || ib1_lo!=last.ib1_lo || ib1_hi!=last.ib1_hi || ib1_rem!=last.ib1_rem ||
               ib2_lo!=last.ib2_lo || ib2_hi!=last.ib2_hi || ib2_rem!=last.ib2_rem;
    }
};
#endif
