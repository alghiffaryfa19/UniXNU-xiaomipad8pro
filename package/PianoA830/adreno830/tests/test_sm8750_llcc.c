/* SPDX-License-Identifier: MIT */
/* host-test: platform/sm8750/Sm8750Llcc.c */
/* Model of the SM8750 LLCC v6 as Linux llcc-qcom.c drives it: four banks behind three windows. A write to the
 * broadcast OR window reaches every bank, a read returns the OR of the banks; a read of the broadcast AND window
 * returns the AND; channel 0 answers the common status (bank count). Slice (de)activation starts on ACT_CTRL written
 * with TRIG and then without it, completes after a configurable number of status polls (ACT_COMPLETE on each bank,
 * the state bits flip), and ACT_CLEAR drops ACT_COMPLETE. Any access outside the registers the sequence may touch
 * (ALGO writes, writes to the AND window or channel 0, other slices) aborts the test. Faults: failed reads,
 * writes the hypervisor ignores, banks that never complete, a state bit that never clears. The constants are checked
 * against A830Regs.h. */
#include "../platform/sm8750/Sm8750Llcc.h"
#include "../A830Regs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond, ...)                                                                                       \
    do {                                                                                                       \
        if (!(cond)) {                                                                                         \
            fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond);                                    \
            fprintf(stderr, __VA_ARGS__);                                                                      \
            fputc('\n', stderr);                                                                               \
            abort();                                                                                           \
        }                                                                                                      \
    } while (0)

enum { Banks = 4, Slices = 64, MaxLog = 4096 };

typedef struct {
    unsigned block;
    uint32_t offset, value;
    int write;
} Access;

typedef struct {
    uint32_t attr[Banks][Slices][4];
    uint32_t wrs[Banks][2], wrs_cacheable[Banks][2], algo[Banks][8];
    uint32_t state[Banks][Slices];            /* bit0 active, bit1 deactive, bit4 act_complete */
    uint32_t ctrl[Slices];                    /* last ACT_CTRL value */
    int armed[Slices];                        /* TRIG seen, waiting for the TRIG-clear write */
    int pending[Slices];                      /* polls left until the operation completes, -1 none */
    uint32_t pending_opcode[Slices];
    uint32_t version, banks;
    int latency;                              /* status polls (AND view) before completion */
    int timeout_slice;                        /* bank 3 never sets ACT_COMPLETE on activation */
    int missing_active_slice;                 /* bank 3 has neither state bit after activation */
    int stuck_deactivate_slice;               /* deactivation leaves the old state */
    uint32_t fail_write_once;
    uint32_t ignore_offset;                   /* OR writes to this offset are dropped by the hypervisor, 0 none */
    unsigned ignore_bank;                     /* ... on this bank only (Banks = every bank) */
    uint32_t fail_read_block, fail_read_offset;   /* read that fails, offset 0 = none */
    unsigned delays, surveyed;
    Access log[MaxLog];
    unsigned count;
} Model;

static Model g;
static Sm8750Llcc llcc;   /* the board's object: static storage, zero until the first probe */

static void log_access(unsigned block, uint32_t offset, uint32_t value, int write)
{
    CHECK(g.count < MaxLog, "access log full");
    g.log[g.count++] = (Access){block, offset, value, write};
}

/* Which register an OR/AND offset names: kind 0..3 ATTR0..3, 4 WRS_EN, 5 WRS_CACHEABLE_EN, 6 ACT_CTRL, 7 STATUS,
 * 8 ACT_CLEAR, 9 COMMON_HW_INFO; -1 anything else. */
static int decode(uint32_t offset, uint32_t *slice)
{
    *slice = 0;
    if (offset == Sm8750LlccCommonHwInfo)
        return 9;
    if (offset >= Sm8750LlccAttr0Base && offset < Sm8750LlccAttr0Base + Slices * Sm8750LlccAttrStride) {
        const uint32_t rel = offset - Sm8750LlccAttr0Base;
        *slice = rel / Sm8750LlccAttrStride;
        switch (rel % Sm8750LlccAttrStride) {
        case 0x0: return 0;
        case 0x8: return 1;
        case 0x10: return 2;
        case 0x14: return 3;
        default: return -1;
        }
    }
    if (offset == Sm8750LlccWrsEn || offset == Sm8750LlccWrsEn + 4) {
        *slice = (offset - Sm8750LlccWrsEn) / 4;
        return 4;
    }
    if (offset == Sm8750LlccWrsCacheableEn || offset == Sm8750LlccWrsCacheableEn + 4) {
        *slice = (offset - Sm8750LlccWrsCacheableEn) / 4;
        return 5;
    }
    if (offset >= Sm8750LlccStaleEn && offset <= Sm8750LlccAlloc3 && offset % 8 == 0) {
        *slice = (offset - Sm8750LlccStaleEn) / 8;
        return 10;
    }
    if (offset < Slices * Sm8750LlccActCtrlStride) {
        *slice = offset / Sm8750LlccActCtrlStride;
        switch (offset % Sm8750LlccActCtrlStride) {
        case 0: return 6;
        case 4: return 7;
        case 8: return 8;
        default: return -1;
        }
    }
    return -1;
}

static uint32_t bank_value(unsigned b, int kind, uint32_t slice)
{
    switch (kind) {
    case 0: case 1: case 2: case 3: return g.attr[b][slice][kind];
    case 4: return g.wrs[b][slice];
    case 5: return g.wrs_cacheable[b][slice];
    case 7: return g.state[b][slice];
    case 9: return g.version;
    case 10: return g.algo[b][slice];
    default: return 0;
    }
}

/* An operation in flight completes once the AND view has been polled `latency` times. */
static void advance(uint32_t s)
{
    if (g.pending[s] < 0)
        return;
    if (g.pending[s] > 0) {
        g.pending[s]--;
        return;
    }
    g.pending[s] = -1;
    const int activate = g.pending_opcode[s] == Sm8750LlccOpcodeActivate;
    for (unsigned b = 0; b < g.banks; b++) {
        const int last_bank = b == Banks - 1;
        if (!activate || !last_bank || (int)s != g.timeout_slice)
            g.state[b][s] |= Sm8750LlccStatusActComplete;
        if (!activate && (int)s == g.stuck_deactivate_slice)
            continue;
        const uint32_t state = activate ? Sm8750LlccStatusActive : Sm8750LlccStatusDeactive;
        g.state[b][s] = (g.state[b][s] & Sm8750LlccStatusActComplete) |
                        (activate && last_bank && (int)s == g.missing_active_slice ? 0 : state);
    }
}

static int model_read(void *cookie, unsigned block, uint32_t offset, uint32_t *value)
{
    (void)cookie;
    CHECK(block < Sm8750LlccBlocks && !(offset & 3), "read block %u offset %#x", block, offset);
    log_access(block, offset, 0, 0);
    if (g.fail_read_offset && block == g.fail_read_block && offset == g.fail_read_offset)
        return -1;
    if (block == Sm8750LlccChannel0) {
        CHECK(offset == Sm8750LlccCommonStatus0, "channel 0 read of %#x", offset);
        *value = g.banks << 28 | 0x00a5;
        return 0;
    }
    uint32_t slice;
    const int kind = decode(offset, &slice);
    CHECK(kind >= 0 && kind != 6 && kind != 8, "read of %#x", offset);
    if (block == Sm8750LlccBroadcastAnd) {
        if (kind == 7)
            advance(slice);
        uint32_t v = 0xffffffffu;
        for (unsigned b = 0; b < g.banks; b++)
            v &= bank_value(b, kind, slice);
        *value = v;
        return 0;
    }
    if (kind == 9) {                  /* common register: one value, whatever the bank count says */
        *value = g.version;
        return 0;
    }
    uint32_t v = 0;
    for (unsigned b = 0; b < g.banks; b++)
        v |= bank_value(b, kind, slice);
    *value = v;
    return 0;
}

static int model_write(void *cookie, unsigned block, uint32_t offset, uint32_t value)
{
    (void)cookie;
    CHECK(block == Sm8750LlccBroadcastOr, "write to block %u offset %#x (only the broadcast OR window)", block, offset);
    log_access(block, offset, value, 1);
    uint32_t slice;
    const int kind = decode(offset, &slice);
    CHECK(g.surveyed && kind >= 0 && kind != 7 && kind < 9, "write of %#x", offset);
    if (offset == g.fail_write_once) {
        g.fail_write_once = 0;
        return -1;
    }
    if (kind == 6) {
        CHECK(slice == Sm8750LlccSliceGpu || slice == Sm8750LlccSliceGpuHtw, "ACT_CTRL of slice %u", slice);
        if (value & Sm8750LlccActTrig) {
            g.armed[slice] = 1;
        } else {
            CHECK(g.armed[slice] && (g.ctrl[slice] & ~(uint32_t)Sm8750LlccActTrig) == value, "trigger sequence of slice %u",
                  slice);
            g.armed[slice] = 0;
            g.pending[slice] = g.latency;
            g.pending_opcode[slice] = value;
        }
        g.ctrl[slice] = value;
        return 0;
    }
    if (kind == 8) {
        CHECK(value == Sm8750LlccActClear, "ACT_CLEAR value %#x", value);
        for (unsigned b = 0; b < g.banks; b++)
            g.state[b][slice] &= ~(uint32_t)Sm8750LlccStatusActComplete;
        return 0;
    }
    if (kind <= 3)
        CHECK(slice == Sm8750LlccSliceGpu || slice == Sm8750LlccSliceGpuHtw, "attribute write to slice %u", slice);
    for (unsigned b = 0; b < g.banks; b++) {
        if (offset == g.ignore_offset && (g.ignore_bank == Banks || g.ignore_bank == b))
            continue;
        switch (kind) {
        case 0: case 1: case 2: case 3: g.attr[b][slice][kind] = value; break;
        case 4: g.wrs[b][slice] = value; break;
        case 5: g.wrs_cacheable[b][slice] = value; break;
        default: break;
        }
    }
    return 0;
}

static int model_delay(void *cookie, unsigned us)
{
    (void)cookie;
    CHECK(us == 1, "delay of %u us", us);
    g.delays++;
    return 0;
}

static void model_surveyed(void *cookie, const Sm8750Llcc *record)
{
    (void)cookie;
    CHECK(record->version == 0x06000000 && record->banks == 4, "survey follows identity gate");
    CHECK(record->pre.shared[Sm8750LlccSharedAlloc3].any ==
          (g.algo[0][7] | g.algo[1][7] | g.algo[2][7] | g.algo[3][7]), "pre-write ALLOC3 evidence");
    g.surveyed++;
}

static const Sm8750LlccIo io = {NULL, model_read, model_write, model_delay, model_surveyed};

static void reset_model(void)
{
    memset(&g, 0, sizeof(g));
    memset(&llcc, 0, sizeof(llcc));
    g.version = 0x06000000;
    g.banks = Banks;
    g.latency = 2;
    g.timeout_slice = g.missing_active_slice = g.stuck_deactivate_slice = -1;
    for (unsigned s = 0; s < Slices; s++) {
        g.pending[s] = -1;
        for (unsigned b = 0; b < Banks; b++)
            g.state[b][s] = Sm8750LlccStatusDeactive;
    }
}

static unsigned writes_to(uint32_t offset)
{
    unsigned n = 0;
    for (unsigned i = 0; i < g.count; i++)
        n += g.log[i].write && g.log[i].offset == offset;
    return n;
}

static int first_index(unsigned block, uint32_t offset, int write)
{
    for (unsigned i = 0; i < g.count; i++)
        if (g.log[i].block == block && g.log[i].offset == offset && g.log[i].write == write)
            return (int)i;
    return -1;
}

static void check_slice_attrs(uint32_t s, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3)
{
    for (unsigned b = 0; b < g.banks; b++)
        CHECK(g.attr[b][s][0] == a0 && g.attr[b][s][1] == a1 && g.attr[b][s][2] == a2 && g.attr[b][s][3] == a3,
              "slice %u bank %u attributes %#x %#x %#x %#x", s, b, g.attr[b][s][0], g.attr[b][s][1], g.attr[b][s][2],
              g.attr[b][s][3]);
}

static void check_no_writes(void)
{
    for (unsigned i = 0; i < g.count; i++)
        CHECK(!g.log[i].write, "write before policy validation: %#x", g.log[i].offset);
}

static void check_inactive(void)
{
    for (unsigned b = 0; b < Banks; b++)
        CHECK(g.state[b][9] == Sm8750LlccStatusDeactive && g.state[b][11] == Sm8750LlccStatusDeactive,
              "bank %u has an active or pending vote", b);
    CHECK(!llcc.owned && !llcc.active && !llcc.unknown && Sm8750LlccGpuScid(&llcc) == -1, "software agrees");
}

int main(void)
{
    const uint32_t ctrl9 = 0x9000, ctrl11 = 0xb000;
    const uint32_t gpu_bit = 1u << 9, island_bit = 1u << 12;
    const uint32_t offsets[] = {Sm8750LlccAttr0Base, Sm8750LlccAttr1Base, Sm8750LlccAttr2Base, Sm8750LlccAttr3Base};

    CHECK(Sm8750LlccChannel0Phys == SM8750_LLCC0_PHYS && Sm8750LlccBroadcastOrPhys == SM8750_LLCC_BCAST_OR_PHYS &&
          Sm8750LlccBroadcastAndPhys == SM8750_LLCC_BCAST_AND_PHYS && Sm8750LlccWindowBytes == SM8750_LLCC_WINDOW_BYTES &&
          Sm8750LlccCommonHwInfo == SM8750_LLCC_V6_COMMON_HW_INFO && Sm8750LlccCommonStatus0 == SM8750_LLCC_V6_COMMON_STATUS0 &&
          Sm8750LlccAttr0Base + 64u * 9 == SM8750_LLCC_V6_ATTR0(9) && Sm8750LlccAttr1Base + 64u * 9 == SM8750_LLCC_V6_ATTR1(9) &&
          Sm8750LlccAttr2Base + 64u * 11 == SM8750_LLCC_V6_ATTR2(11) &&
          Sm8750LlccAttr3Base + 64u * 11 == SM8750_LLCC_V6_ATTR3(11) && Sm8750LlccWrsEn == SM8750_LLCC_V6_WRS_EN &&
          Sm8750LlccWrsCacheableEn == SM8750_LLCC_V6_WRS_CACHEABLE_EN, "SM8750 LLCC offsets");

    const uint32_t wrong_versions[] = {0u, 0x05000000, 0x06000001, 0x06010000, 0x07000000, 0xffffffffu};
    for (unsigned i = 0; i < sizeof(wrong_versions) / sizeof(wrong_versions[0]); i++) {
        reset_model();
        g.version = wrong_versions[i];
        CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccUnsupported && llcc.version == g.version &&
              llcc.trace.step == Sm8750LlccStepVersion && g.count == 1, "exact version gate");
    }
    for (unsigned banks = 0; banks <= 15; banks++) {
        if (banks == Banks)
            continue;
        reset_model();
        g.banks = banks;
        CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccUnsupported && llcc.banks == banks &&
              llcc.trace.step == Sm8750LlccStepBanks && g.count == 2, "exact bank count gate");
    }

    for (unsigned slice = 9; slice <= 11; slice += 2) {
        for (unsigned a = 0; a < 4; a++) {
            reset_model();
            for (unsigned b = 0; b < Banks; b++)
                g.attr[b][slice][a] = 1;
            CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccPolicy && llcc.trace.slice == slice &&
                  llcc.trace.offset == offsets[a] + 64 * slice &&
                  llcc.pre.attr[(slice - 9) / 2][a].any == 1, "unapproved attribute");
            check_no_writes();
        }
    }
    reset_model();
    g.attr[0][11][1] = 0xffffffffu;   /* OR appears exact */
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccPolicy &&
          llcc.pre.attr[1][1].any == 0xffffffffu && !llcc.pre.attr[1][1].all, "reject hidden ATTR skew");
    check_no_writes();

    for (unsigned i = 0; i < 8; i++) {
        reset_model();
        for (unsigned b = 0; b < Banks; b++)
            g.algo[b][i] = i == 7 ? 0xffffffffu : 1u << 11;
        CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccPolicy &&
              llcc.trace.offset == Sm8750LlccStaleEn + 8 * i, "reject non-Linux GPU ALGO policy");
        check_no_writes();
    }
    reset_model();
    g.wrs[0][0] = island_bit;
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccPolicy && llcc.trace.offset == Sm8750LlccWrsEn,
          "reject unrelated shared-bank skew");
    check_no_writes();
    reset_model();
    g.wrs_cacheable[0][0] = gpu_bit;
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccPolicy && llcc.trace.offset == Sm8750LlccWrsCacheableEn,
          "reject partial WRS enable");
    check_no_writes();
    reset_model();
    for (unsigned b = 0; b < Banks; b++)
        g.wrs[b][0] = 1u << 11;
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccPolicy, "reject unexpected SCID 11 WRS bit");
    check_no_writes();

    reset_model();
    g.state[0][9] = Sm8750LlccStatusActive;
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccPolicy && llcc.unknown == gpu_bit, "reject partial active slice");
    check_no_writes();
    reset_model();
    for (unsigned b = 0; b < Banks; b++)
        g.state[b][9] = Sm8750LlccStatusActive;
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccPolicy && llcc.active == gpu_bit && !llcc.owned,
          "reject active firmware slice with unprogrammed attributes");
    check_no_writes();

    reset_model();
    for (unsigned b = 0; b < Banks; b++) {
        g.wrs[b][0] = island_bit;
        g.wrs_cacheable[b][0] = island_bit;
        g.algo[b][7] = 1u << 30;
        g.attr[b][12][0] = 0x7fffffff;
        g.attr[b][11][2] = 0x1100;  /* a mixture of clean-slate and exact words on an inactive slice */
    }
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccOk && Sm8750LlccGpuScid(&llcc) == 9 &&
          llcc.active == Sm8750LlccGpuMask && llcc.owned == Sm8750LlccGpuMask && !llcc.unknown, "joint activation");
    CHECK(llcc.pre.shared[Sm8750LlccSharedWrs].all == island_bit && llcc.pre.shared[Sm8750LlccSharedAlloc3].all == 1u << 30 &&
          llcc.post.shared[Sm8750LlccSharedWrs].all == (island_bit | gpu_bit) &&
          llcc.post.shared[Sm8750LlccSharedWrsCacheable].all == (island_bit | gpu_bit), "survey and exact shared readback");
    CHECK(llcc.post.attr[0][3].all == 0x5800 && llcc.post.attr[1][3].all == 0x800 &&
          llcc.post.trp[0].all == Sm8750LlccStatusActive && llcc.post.trp[1].all == Sm8750LlccStatusActive, "post evidence");
    check_slice_attrs(9, 0, 0xffffffffu, 0x1100, 0x5800);
    check_slice_attrs(11, 0, 0xffffffffu, 0x1100, 0x0800);
    check_slice_attrs(12, 0x7fffffff, 0, 0, 0);
    CHECK(!writes_to(Sm8750LlccAlloc3) && !writes_to(offsets[2] + 64 * 11) && g.delays == 4, "owned words only");
    CHECK(first_index(Sm8750LlccBroadcastAnd, offsets[3] + 64 * 11, 0) <
          first_index(Sm8750LlccBroadcastOr, offsets[1] + 64 * 9, 1), "both SCT rows surveyed before any configuration");
    CHECK(first_index(Sm8750LlccBroadcastOr, ctrl9, 1) < first_index(Sm8750LlccBroadcastOr, ctrl11, 1), "pair order");
    Sm8750LlccCommitGpu(&llcc);
    CHECK(Sm8750LlccDisableGpu(&io, &llcc) == Sm8750LlccOk, "quiesced release");
    check_inactive();
    check_slice_attrs(9, 0, 0xffffffffu, 0x1100, 0x5800);
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccOk && g.surveyed == 2 &&
          writes_to(ctrl9) == 6 && writes_to(ctrl11) == 6, "revalidate and reacquire on restart");
    Sm8750LlccCommitGpu(&llcc);

    reset_model();
    g.ignore_offset = offsets[3] + 64 * 11;
    g.ignore_bank = Banks - 1;
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccReadback && llcc.trace.block == Sm8750LlccBroadcastAnd &&
          llcc.trace.slice == 11 && !writes_to(ctrl9) && !writes_to(ctrl11), "partial write detected before either trigger");
    check_slice_attrs(9, 0, 0, 0, 0);
    check_slice_attrs(11, 0, 0, 0, 0);
    CHECK(llcc.rollback_count == 1 && !llcc.changed, "configuration restored");

    for (unsigned fault = 0; fault < 3; fault++) {
        reset_model();
        for (unsigned b = 0; b < Banks; b++)
            g.wrs[b][0] = island_bit;
        if (fault == 0)
            g.timeout_slice = 11;
        else if (fault == 1)
            g.missing_active_slice = 11;   /* OR DEACTIVE clears but AND ACTIVE never sets */
        else
            g.fail_write_once = ctrl11 + Sm8750LlccActClearOffset;
        CHECK(Sm8750LlccEnableGpu(&io, &llcc) == (fault == 2 ? Sm8750LlccIoError : Sm8750LlccTimeout) &&
              llcc.trace.slice == 11, "SCID 11 fails after SCID 9 activates");
        if (fault == 1)
            CHECK(llcc.trace.step == Sm8750LlccStepState && llcc.trace.block == Sm8750LlccBroadcastAnd &&
                  llcc.trace.expect == Sm8750LlccStatusActive, "positive AND ACTIVE test");
        CHECK(llcc.rollback_count == 1 && llcc.rollback_slices == Sm8750LlccGpuMask &&
              llcc.rollback_status[0] == Sm8750LlccOk && llcc.rollback_status[1] == Sm8750LlccOk &&
              writes_to(ctrl9) == 4 && writes_to(ctrl11) == 4 && !llcc.changed, "both attempted votes rolled back");
        check_inactive();
        check_slice_attrs(9, 0, 0, 0, 0);
        check_slice_attrs(11, 0, 0, 0, 0);
        for (unsigned b = 0; b < Banks; b++)
            CHECK(g.wrs[b][0] == island_bit && !g.wrs_cacheable[b][0], "restore only owned WRS bits");
    }

    reset_model();
    g.missing_active_slice = 9;
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccTimeout && !writes_to(ctrl11) &&
          llcc.rollback_slices == gpu_bit, "stop on first slice failure");
    check_inactive();

    reset_model();
    g.timeout_slice = 11;
    g.stuck_deactivate_slice = 9;
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccTimeout && llcc.active == gpu_bit && llcc.owned == gpu_bit &&
          llcc.unknown == gpu_bit && llcc.rollback_status[0] == Sm8750LlccTimeout &&
          llcc.rollback_status[1] == Sm8750LlccOk && llcc.rollback.slice == 9 && llcc.changed &&
          Sm8750LlccGpuScid(&llcc) == -1, "failed rollback retains live/unknown vote and separate error");
    check_slice_attrs(9, 0, 0xffffffffu, 0x1100, 0x5800);
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccPolicy && llcc.rollback_count == 1, "unresolved transaction blocks retries");

    reset_model();
    for (unsigned b = 0; b < Banks; b++) {
        g.state[b][9] = Sm8750LlccStatusActive;
        g.attr[b][9][1] = 0xffffffffu;
        g.attr[b][9][2] = 0x1100;
        g.attr[b][9][3] = 0x5800;
        g.wrs[b][0] = g.wrs_cacheable[b][0] = gpu_bit;
    }
    g.timeout_slice = 11;
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccTimeout && llcc.active == gpu_bit && !llcc.owned &&
          llcc.rollback_slices == 1u << 11 && !writes_to(ctrl9) && Sm8750LlccGpuScid(&llcc) == -1,
          "never release a pre-existing vote on pair failure");
    g.timeout_slice = -1;
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccOk && Sm8750LlccGpuScid(&llcc) == 9, "reuse validated firmware vote");
    Sm8750LlccAbortGpu(&io, &llcc);  /* e.g. CP GBIF failure */
    CHECK(llcc.active == gpu_bit && !llcc.owned && !writes_to(ctrl9) && !llcc.changed, "abort preserves firmware vote");

    reset_model();
    g.fail_read_offset = offsets[2] + 64 * 11;
    g.fail_read_block = Sm8750LlccBroadcastAnd;
    CHECK(Sm8750LlccEnableGpu(&io, &llcc) == Sm8750LlccIoError && llcc.pre.attr[1][2].valid == 1, "failed preflight read");
    check_no_writes();
    CHECK(Sm8750LlccEnableGpu(NULL, &llcc) == Sm8750LlccArgument && Sm8750LlccEnableGpu(&io, NULL) == Sm8750LlccArgument,
          "invalid API arguments");
    puts("PASS Sm8750Llcc: exact identity, SCT and ALGO/WRS policy, all-bank state and readback, ownership and rollback");
    return 0;
}
