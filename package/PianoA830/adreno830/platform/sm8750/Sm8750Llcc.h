/* SPDX-License-Identifier: MIT */
#ifndef SM8750_LLCC_H
#define SM8750_LLCC_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* SM8750 v6 LLCC, following Linux llcc-qcom.c. Bank 0 supplies the bank count. Reads from the broadcast aliases
 * aggregate all banks with OR or AND. Writes through OR reach every bank. Only the opt-in GPU path uses this API.
 * An EL2-denied raw MMIO access can abort the guest. The callback status only covers errors returned to the caller. */
enum {Sm8750LlccChannel0, Sm8750LlccBroadcastOr, Sm8750LlccBroadcastAnd, Sm8750LlccBlocks};

enum {
    Sm8750LlccChannel0Phys = 0x24800000,
    Sm8750LlccBroadcastOrPhys = 0x26800000,
    Sm8750LlccBroadcastAndPhys = 0x26c00000,
    Sm8750LlccWindowBytes = 0x200000,
    Sm8750LlccCommonHwInfo = 0x64000,
    Sm8750LlccCommonStatus0 = 0x6400c,
    Sm8750LlccVersion6 = 0x06000000,
    Sm8750LlccBankCount = 4,

    Sm8750LlccAttr0Base = 0x41000,
    Sm8750LlccAttr1Base = 0x41008,
    Sm8750LlccAttr2Base = 0x41010,
    Sm8750LlccAttr3Base = 0x41014,
    Sm8750LlccAttrStride = 64,
    Sm8750LlccStaleEn = 0x42008,
    Sm8750LlccStaleCapEn = 0x42010,
    Sm8750LlccMru0 = 0x42018,
    Sm8750LlccMru1 = 0x42020,
    Sm8750LlccAlloc0 = 0x42028,
    Sm8750LlccAlloc1 = 0x42030,
    Sm8750LlccAlloc2 = 0x42038,
    Sm8750LlccAlloc3 = 0x42040,
    Sm8750LlccWrsEn = 0x42080,
    Sm8750LlccWrsCacheableEn = 0x42088,

    Sm8750LlccActCtrlStride = 0x1000,
    Sm8750LlccStatusOffset = 4,
    Sm8750LlccActClearOffset = 8,
    Sm8750LlccActTrig = 1u << 0,
    Sm8750LlccOpcodeActivate = 1u << 1,
    Sm8750LlccOpcodeDeactivate = 2u << 1,
    Sm8750LlccStatusActive = 1u << 0,
    Sm8750LlccStatusDeactive = 1u << 1,
    Sm8750LlccStatusActComplete = 1u << 4,
    Sm8750LlccActClear = 1,
    Sm8750LlccPollUs = 100,

    Sm8750LlccSliceGpu = 9,
    Sm8750LlccSliceGpuHtw = 11,
    Sm8750LlccGpuMask = (1u << Sm8750LlccSliceGpu) | (1u << Sm8750LlccSliceGpuHtw),
};

typedef enum {
    Sm8750LlccOk,
    Sm8750LlccArgument,
    Sm8750LlccIoError,
    Sm8750LlccUnsupported,
    Sm8750LlccReadback,
    Sm8750LlccTimeout,
    Sm8750LlccPolicy,
} Sm8750LlccStatus;

typedef enum {
    Sm8750LlccStepNone,
    Sm8750LlccStepVersion,
    Sm8750LlccStepBanks,
    Sm8750LlccStepSurvey,
    Sm8750LlccStepAttributes,
    Sm8750LlccStepShared,
    Sm8750LlccStepTrigger,
    Sm8750LlccStepComplete,
    Sm8750LlccStepState,
    Sm8750LlccStepClear,
} Sm8750LlccStep;

typedef struct {
    uint32_t step, slice, block, offset, value, expect;
    Sm8750LlccStatus status;
} Sm8750LlccTrace;

typedef struct {
    uint32_t any, all;   /* OR and AND views */
    unsigned valid;     /* bit 0: OR read succeeded, bit 1: AND read succeeded */
} Sm8750LlccWord;

enum {
    Sm8750LlccSharedWrs,
    Sm8750LlccSharedWrsCacheable,
    Sm8750LlccSharedAlloc3,
    Sm8750LlccSharedCount = 10,
};

typedef struct {
    Sm8750LlccWord attr[2][4];  /* SCID 9 then 11 */
    Sm8750LlccWord shared[Sm8750LlccSharedCount];
    Sm8750LlccWord trp[2];
} Sm8750LlccSnapshot;

typedef struct {
    uint32_t version, status0, banks;
    unsigned identified, ready;
    uint32_t active, unknown, owned;   /* last verified active, uncertain current state, and driver-owned/attempted votes */
    uint32_t changed;                 /* attempted configuration writes in this transaction */
    uint32_t rollback_count;          /* cumulative number of rollback transactions */
    uint32_t rollback_slices;         /* slices deactivated or attempted by the last rollback */
    Sm8750LlccStatus rollback_status[2];
    Sm8750LlccSnapshot pre, post;
    Sm8750LlccTrace trace, rollback;
} Sm8750Llcc;

typedef struct {
    void *cookie;
    int (*read32)(void *cookie, unsigned block, uint32_t offset, uint32_t *value);
    int (*write32)(void *cookie, unsigned block, uint32_t offset, uint32_t value);
    int (*delay_us)(void *cookie, unsigned microseconds);
    void (*surveyed)(void *cookie, const Sm8750Llcc *llcc);  /* optional, before any mutation */
} Sm8750LlccIo;

/* Keep one zero-initialized record across starts. Recheck hardware and policy on every start. A successful enable
 * remains provisional until GBIF is verified. Abort restores its changes. Disable drops driver-owned votes after
 * the GPU is quiesced and leaves the validated SCT configuration available for the next start. */
Sm8750LlccStatus Sm8750LlccEnableGpu(const Sm8750LlccIo *, Sm8750Llcc *);
void Sm8750LlccCommitGpu(Sm8750Llcc *);
void Sm8750LlccAbortGpu(const Sm8750LlccIo *, Sm8750Llcc *);
Sm8750LlccStatus Sm8750LlccDisableGpu(const Sm8750LlccIo *, Sm8750Llcc *);
int Sm8750LlccGpuScid(const Sm8750Llcc *);

#ifdef __cplusplus
}
#endif
#endif
