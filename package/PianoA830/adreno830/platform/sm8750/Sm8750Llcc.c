/* SPDX-License-Identifier: MIT */
#include "Sm8750Llcc.h"

enum {GpuBit = 1u << Sm8750LlccSliceGpu, StateMask = Sm8750LlccStatusActive | Sm8750LlccStatusDeactive};
static const uint32_t slices[] = {Sm8750LlccSliceGpu, Sm8750LlccSliceGpuHtw};
static const uint32_t attr_bases[] = {Sm8750LlccAttr0Base, Sm8750LlccAttr1Base, Sm8750LlccAttr2Base, Sm8750LlccAttr3Base};
/* Linux sm8750_data: fixed size, priority 1, 5632/512 KiB across four banks with 64-byte cache lines. */
static const uint32_t attrs[2][4] = {{0, 0xffffffffu, 0x1100, 0x5800}, {0, 0xffffffffu, 0x1100, 0x0800}};
static const uint32_t shared_offsets[Sm8750LlccSharedCount] = {
    Sm8750LlccWrsEn, Sm8750LlccWrsCacheableEn, Sm8750LlccAlloc3,
    Sm8750LlccStaleEn, Sm8750LlccStaleCapEn, Sm8750LlccMru0, Sm8750LlccMru1,
    Sm8750LlccAlloc0, Sm8750LlccAlloc1, Sm8750LlccAlloc2,
};

static int io_valid(const Sm8750LlccIo *io)
{
    return io && io->read32 && io->write32 && io->delay_us;
}

static Sm8750LlccStatus fail(Sm8750LlccTrace *trace, Sm8750LlccStatus status, Sm8750LlccStep step,
                             uint32_t slice, unsigned block, uint32_t offset, uint32_t value, uint32_t expect)
{
    if (trace->status == Sm8750LlccOk)
        *trace = (Sm8750LlccTrace){step, slice, block, offset, value, expect, status};
    return status;
}

static Sm8750LlccStatus read_word(const Sm8750LlccIo *io, Sm8750LlccTrace *trace, Sm8750LlccStep step,
                                 uint32_t slice, uint32_t offset, Sm8750LlccWord *word)
{
    *word = (Sm8750LlccWord){0};
    if (io->read32(io->cookie, Sm8750LlccBroadcastOr, offset, &word->any))
        return fail(trace, Sm8750LlccIoError, step, slice, Sm8750LlccBroadcastOr, offset, 0, 0);
    word->valid = 1;
    if (io->read32(io->cookie, Sm8750LlccBroadcastAnd, offset, &word->all))
        return fail(trace, Sm8750LlccIoError, step, slice, Sm8750LlccBroadcastAnd, offset, 0, 0);
    word->valid = 3;
    return Sm8750LlccOk;
}

static Sm8750LlccStatus write_word(const Sm8750LlccIo *io, Sm8750LlccTrace *trace, Sm8750LlccStep step,
                                  uint32_t slice, uint32_t offset, uint32_t value)
{
    if (io->write32(io->cookie, Sm8750LlccBroadcastOr, offset, value))
        return fail(trace, Sm8750LlccIoError, step, slice, Sm8750LlccBroadcastOr, offset, 0, value);
    return Sm8750LlccOk;
}

static Sm8750LlccStatus write_checked(const Sm8750LlccIo *io, Sm8750LlccTrace *trace, Sm8750LlccStep step,
                                     uint32_t slice, uint32_t offset, uint32_t want, Sm8750LlccWord *seen)
{
    *seen = (Sm8750LlccWord){0};
    Sm8750LlccStatus status = write_word(io, trace, step, slice, offset, want);
    if (status == Sm8750LlccOk)
        status = read_word(io, trace, step, slice, offset, seen);
    if (status == Sm8750LlccOk && (seen->any != want || seen->all != want)) {
        const int or_mismatch = seen->any != want;
        status = fail(trace, Sm8750LlccReadback, step, slice, or_mismatch ? Sm8750LlccBroadcastOr : Sm8750LlccBroadcastAnd,
                      offset, or_mismatch ? seen->any : seen->all, want);
    }
    return status;
}

static uint32_t attr_offset(unsigned i, unsigned attr)
{
    return attr_bases[attr] + Sm8750LlccAttrStride * slices[i];
}

static uint32_t ctrl_offset(unsigned i)
{
    return Sm8750LlccActCtrlStride * slices[i];
}

static int in_state(const Sm8750LlccWord *status, uint32_t state)
{
    return status->valid == 3 && (status->all & StateMask) == state && (status->any & StateMask) == state;
}

static void record_state(Sm8750Llcc *llcc, unsigned i, const Sm8750LlccWord *status)
{
    const uint32_t bit = 1u << slices[i];
    if (in_state(status, Sm8750LlccStatusActive)) {
        llcc->active |= bit;
        llcc->unknown &= ~bit;
    } else if (in_state(status, Sm8750LlccStatusDeactive)) {
        llcc->active &= ~bit;
        llcc->unknown &= ~bit;
    } else {
        llcc->unknown |= bit;
    }
}

static void survey(const Sm8750LlccIo *io, Sm8750Llcc *llcc, Sm8750LlccSnapshot *snapshot)
{
    for (unsigned i = 0; i < 2; i++) {
        read_word(io, &llcc->trace, Sm8750LlccStepSurvey, slices[i], ctrl_offset(i) + Sm8750LlccStatusOffset,
                  &snapshot->trp[i]);
        record_state(llcc, i, &snapshot->trp[i]);
        for (unsigned a = 0; a < 4; a++)
            read_word(io, &llcc->trace, Sm8750LlccStepSurvey, slices[i], attr_offset(i, a), &snapshot->attr[i][a]);
    }
    for (unsigned i = 0; i < Sm8750LlccSharedCount; i++)
        read_word(io, &llcc->trace, Sm8750LlccStepSurvey, 0, shared_offsets[i], &snapshot->shared[i]);
}

static Sm8750LlccStatus validate(Sm8750Llcc *llcc, const Sm8750LlccSnapshot *snapshot, int final)
{
    const Sm8750LlccStatus status = final ? Sm8750LlccReadback : Sm8750LlccPolicy;
    for (unsigned i = 0; i < 2; i++) {
        const Sm8750LlccWord *trp = &snapshot->trp[i];
        const int active = in_state(trp, Sm8750LlccStatusActive);
        if ((!active && (final || !in_state(trp, Sm8750LlccStatusDeactive))) ||
            (trp->any & Sm8750LlccStatusActComplete))
            return fail(&llcc->trace, status, Sm8750LlccStepState, slices[i], Sm8750LlccBroadcastOr,
                        ctrl_offset(i) + Sm8750LlccStatusOffset, trp->any, final ? Sm8750LlccStatusActive : 0);
        for (unsigned a = 0; a < 4; a++) {
            const Sm8750LlccWord *word = &snapshot->attr[i][a];
            const uint32_t want = attrs[i][a];
            if (word->any != word->all || (word->any != want && (word->any || active)))
                return fail(&llcc->trace, status, Sm8750LlccStepAttributes, slices[i], Sm8750LlccBroadcastOr,
                            attr_offset(i, a), word->any, want);
        }
    }
    for (unsigned i = 0; i < Sm8750LlccSharedCount; i++) {
        const Sm8750LlccWord *word = &snapshot->shared[i];
        /* WRS allows clean-slate bit 9 on an inactive GPU slice. Every other GPU policy bit must match Linux. */
        const int wrs = i <= Sm8750LlccSharedWrsCacheable;
        const uint32_t allowed = wrs ? GpuBit : 0;
        const uint32_t required = wrs && (llcc->active & GpuBit) ? GpuBit : 0;
        if (word->any != word->all || (word->any & (Sm8750LlccGpuMask & ~allowed)) ||
            (word->any & required) != required)
            return fail(&llcc->trace, status, Sm8750LlccStepShared, 0, Sm8750LlccBroadcastOr, shared_offsets[i],
                        word->any, required);
    }
    return Sm8750LlccOk;
}

static Sm8750LlccStatus configure(const Sm8750LlccIo *io, Sm8750Llcc *llcc)
{
    for (unsigned i = 0; i < 2; i++)
        for (unsigned a = 0; a < 4; a++) {
            const uint32_t want = attrs[i][a];
            if (llcc->pre.attr[i][a].any == want)
                continue;
            llcc->changed |= 1u << (4 * i + a);
            const Sm8750LlccStatus status = write_checked(io, &llcc->trace, Sm8750LlccStepAttributes, slices[i],
                                                         attr_offset(i, a), want, &llcc->post.attr[i][a]);
            if (status != Sm8750LlccOk)
                return status;
        }
    for (unsigned i = 0; i <= Sm8750LlccSharedWrsCacheable; i++) {
        const uint32_t before = llcc->pre.shared[i].any;
        if (before & GpuBit)
            continue;
        Sm8750LlccWord current;
        Sm8750LlccStatus status = read_word(io, &llcc->trace, Sm8750LlccStepShared, 0, shared_offsets[i], &current);
        if (status != Sm8750LlccOk)
            return status;
        if (current.any != before || current.all != before)
            return fail(&llcc->trace, Sm8750LlccPolicy, Sm8750LlccStepShared, 0, Sm8750LlccBroadcastOr,
                        shared_offsets[i], current.any, before);
        llcc->changed |= 1u << (8 + i);
        status = write_checked(io, &llcc->trace, Sm8750LlccStepShared, 0, shared_offsets[i], before | GpuBit,
                               &llcc->post.shared[i]);
        if (status != Sm8750LlccOk)
            return status;
    }
    return Sm8750LlccOk;
}

static Sm8750LlccStatus poll(const Sm8750LlccIo *io, Sm8750LlccTrace *trace, Sm8750LlccStep step, uint32_t slice,
                             unsigned block, uint32_t offset, uint32_t mask, uint32_t want)
{
    for (unsigned waited = 0;; waited++) {
        uint32_t value;
        if (io->read32(io->cookie, block, offset, &value))
            return fail(trace, Sm8750LlccIoError, step, slice, block, offset, 0, want);
        if ((value & mask) == want)
            return Sm8750LlccOk;
        if (waited == Sm8750LlccPollUs)
            return fail(trace, Sm8750LlccTimeout, step, slice, block, offset, value, want);
        if (io->delay_us(io->cookie, 1))
            return fail(trace, Sm8750LlccIoError, step, slice, block, offset, value, want);
    }
}

static Sm8750LlccStatus change_state(const Sm8750LlccIo *io, Sm8750LlccTrace *trace, unsigned i, int activate,
                                     Sm8750LlccWord *seen)
{
    const uint32_t ctrl = ctrl_offset(i), reg = ctrl + Sm8750LlccStatusOffset, slice = slices[i];
    const uint32_t opcode = activate ? Sm8750LlccOpcodeActivate : Sm8750LlccOpcodeDeactivate;
    const uint32_t want = activate ? Sm8750LlccStatusActive : Sm8750LlccStatusDeactive;
    const uint32_t opposite = StateMask ^ want;
    Sm8750LlccStatus status = Sm8750LlccOk;
    /* An aborted command can leave completion latched. Clear it before issuing a compensating command. */
    if (!activate) {
        uint32_t value;
        if (!io->read32(io->cookie, Sm8750LlccBroadcastOr, reg, &value) && (value & Sm8750LlccStatusActComplete)) {
            status = write_word(io, trace, Sm8750LlccStepClear, slice, ctrl + Sm8750LlccActClearOffset, Sm8750LlccActClear);
            if (status == Sm8750LlccOk)
                status = poll(io, trace, Sm8750LlccStepClear, slice, Sm8750LlccBroadcastOr, reg, Sm8750LlccStatusActComplete, 0);
        }
    }
    if (status == Sm8750LlccOk)
        status = write_word(io, trace, Sm8750LlccStepTrigger, slice, ctrl, opcode | Sm8750LlccActTrig);
    if (status == Sm8750LlccOk)
        status = write_word(io, trace, Sm8750LlccStepTrigger, slice, ctrl, opcode);
    if (status == Sm8750LlccOk)
        status = poll(io, trace, Sm8750LlccStepComplete, slice, Sm8750LlccBroadcastAnd, reg,
                      Sm8750LlccStatusActComplete, Sm8750LlccStatusActComplete);
    if (status == Sm8750LlccOk)
        status = poll(io, trace, Sm8750LlccStepState, slice, Sm8750LlccBroadcastOr, reg, opposite, 0);
    if (status == Sm8750LlccOk)
        status = poll(io, trace, Sm8750LlccStepState, slice, Sm8750LlccBroadcastAnd, reg, want, want);
    if (status == Sm8750LlccOk)
        status = write_word(io, trace, Sm8750LlccStepClear, slice, ctrl + Sm8750LlccActClearOffset, Sm8750LlccActClear);
    if (status == Sm8750LlccOk)
        status = poll(io, trace, Sm8750LlccStepClear, slice, Sm8750LlccBroadcastOr, reg, Sm8750LlccStatusActComplete, 0);

    /* Even a failed command may have changed hardware state. Capture both views for the caller. */
    const Sm8750LlccStatus read = read_word(io, trace, Sm8750LlccStepState, slice, reg, seen);
    if (status == Sm8750LlccOk)
        status = read;
    if (status == Sm8750LlccOk && !in_state(seen, want))
        status = fail(trace, Sm8750LlccReadback, Sm8750LlccStepState, slice, Sm8750LlccBroadcastOr, reg, seen->any, want);
    return status;
}

static Sm8750LlccStatus drop_votes(const Sm8750LlccIo *io, Sm8750Llcc *llcc, Sm8750LlccTrace *trace, int rollback)
{
    Sm8750LlccStatus result = Sm8750LlccOk;
    for (unsigned i = 0; i < 2; i++) {
        const uint32_t bit = 1u << slices[i];
        if (!(llcc->owned & bit))
            continue;
        const Sm8750LlccStatus status = change_state(io, trace, i, 0, &llcc->post.trp[i]);
        record_state(llcc, i, &llcc->post.trp[i]);
        if (rollback) {
            llcc->rollback_slices |= bit;
            llcc->rollback_status[i] = status;
        }
        if (status == Sm8750LlccOk)
            llcc->owned &= ~bit;
        else {
            /* A command with no verified completion can still change state after the snapshot. */
            llcc->unknown |= bit;
            if (result == Sm8750LlccOk)
                result = status;
        }
    }
    return result;
}

static void restore_words(const Sm8750LlccIo *io, Sm8750Llcc *llcc)
{
    for (unsigned i = 0; i < 2; i++) {
        if ((llcc->active | llcc->unknown) & (1u << slices[i]))
            continue;
        for (unsigned a = 0; a < 4; a++) {
            const uint32_t mask = 1u << (4 * i + a);
            if ((llcc->changed & mask) &&
                write_checked(io, &llcc->rollback, Sm8750LlccStepAttributes, slices[i], attr_offset(i, a),
                              llcc->pre.attr[i][a].any, &llcc->post.attr[i][a]) == Sm8750LlccOk)
                llcc->changed &= ~mask;
        }
    }
    if ((llcc->active | llcc->unknown) & GpuBit)
        return;
    for (unsigned i = 0; i <= Sm8750LlccSharedWrsCacheable; i++) {
        const uint32_t mask = 1u << (8 + i);
        if (!(llcc->changed & mask))
            continue;
        Sm8750LlccWord current;
        if (read_word(io, &llcc->rollback, Sm8750LlccStepShared, 0, shared_offsets[i], &current))
            continue;
        if ((current.any ^ current.all) & ~((uint32_t)GpuBit)) {
            fail(&llcc->rollback, Sm8750LlccPolicy, Sm8750LlccStepShared, 0, Sm8750LlccBroadcastOr,
                 shared_offsets[i], current.any, current.all);
            continue;
        }
        /* Only bit 9 was changed. Restore that bit while preserving the current unrelated bits. */
        if (write_checked(io, &llcc->rollback, Sm8750LlccStepShared, 0, shared_offsets[i], current.any & ~((uint32_t)GpuBit),
                          &llcc->post.shared[i]) == Sm8750LlccOk)
            llcc->changed &= ~mask;
    }
}

void Sm8750LlccAbortGpu(const Sm8750LlccIo *io, Sm8750Llcc *llcc)
{
    llcc->ready = 0;
    if (!llcc->identified || !(llcc->changed | llcc->owned))
        return;
    llcc->rollback_count++;
    drop_votes(io, llcc, &llcc->rollback, 1);
    restore_words(io, llcc);
}

Sm8750LlccStatus Sm8750LlccEnableGpu(const Sm8750LlccIo *io, Sm8750Llcc *llcc)
{
    if (!llcc || !io_valid(io))
        return Sm8750LlccArgument;
    llcc->ready = llcc->identified = 0;
    if (llcc->changed || (llcc->owned & llcc->unknown))
        return Sm8750LlccPolicy;  /* keep unresolved rollback evidence */
    llcc->version = llcc->banks = llcc->status0 = 0;
    llcc->trace = llcc->rollback = (Sm8750LlccTrace){0};
    llcc->rollback_slices = 0;
    llcc->rollback_status[0] = llcc->rollback_status[1] = Sm8750LlccOk;
    llcc->pre = llcc->post = (Sm8750LlccSnapshot){0};
    if (io->read32(io->cookie, Sm8750LlccBroadcastOr, Sm8750LlccCommonHwInfo, &llcc->version))
        return fail(&llcc->trace, Sm8750LlccIoError, Sm8750LlccStepVersion, 0, Sm8750LlccBroadcastOr,
                    Sm8750LlccCommonHwInfo, 0, Sm8750LlccVersion6);
    if (llcc->version != Sm8750LlccVersion6)
        return fail(&llcc->trace, Sm8750LlccUnsupported, Sm8750LlccStepVersion, 0, Sm8750LlccBroadcastOr,
                    Sm8750LlccCommonHwInfo, llcc->version, Sm8750LlccVersion6);
    if (io->read32(io->cookie, Sm8750LlccChannel0, Sm8750LlccCommonStatus0, &llcc->status0))
        return fail(&llcc->trace, Sm8750LlccIoError, Sm8750LlccStepBanks, 0, Sm8750LlccChannel0, Sm8750LlccCommonStatus0, 0, 4);
    llcc->banks = llcc->status0 >> 28;
    if (llcc->banks != Sm8750LlccBankCount)
        return fail(&llcc->trace, Sm8750LlccUnsupported, Sm8750LlccStepBanks, 0, Sm8750LlccChannel0, Sm8750LlccCommonStatus0,
                    llcc->banks, Sm8750LlccBankCount);
    llcc->identified = 1;

    survey(io, llcc, &llcc->pre);
    llcc->post = llcc->pre;
    if (io->surveyed)
        io->surveyed(io->cookie, llcc);
    llcc->owned &= llcc->active | llcc->unknown;
    Sm8750LlccStatus status = llcc->trace.status;
    if (status == Sm8750LlccOk)
        status = validate(llcc, &llcc->pre, 0);
    if (status != Sm8750LlccOk)
        return status;
    status = configure(io, llcc);
    for (unsigned i = 0; i < 2 && status == Sm8750LlccOk; i++) {
        const uint32_t bit = 1u << slices[i];
        if (llcc->active & bit)
            continue;
        llcc->owned |= bit;   /* even a failed trigger or poll can leave a vote live */
        status = change_state(io, &llcc->trace, i, 1, &llcc->post.trp[i]);
        record_state(llcc, i, &llcc->post.trp[i]);
    }
    if (status == Sm8750LlccOk) {
        survey(io, llcc, &llcc->post);
        status = llcc->trace.status;
        if (status == Sm8750LlccOk)
            status = validate(llcc, &llcc->post, 1);
    }
    if (status != Sm8750LlccOk) {
        Sm8750LlccAbortGpu(io, llcc);
        return status;
    }
    llcc->ready = 1;
    return Sm8750LlccOk;
}

void Sm8750LlccCommitGpu(Sm8750Llcc *llcc)
{
    llcc->changed = 0;
}

Sm8750LlccStatus Sm8750LlccDisableGpu(const Sm8750LlccIo *io, Sm8750Llcc *llcc)
{
    if (!llcc || !io_valid(io))
        return Sm8750LlccArgument;
    llcc->ready = 0;
    if (!llcc->owned)
        return Sm8750LlccOk;
    if (!llcc->identified)
        return Sm8750LlccUnsupported;
    Sm8750LlccTrace trace = {0};
    const Sm8750LlccStatus status = drop_votes(io, llcc, &trace, 0);
    if (status != Sm8750LlccOk)
        llcc->rollback = trace;
    return status;
}

int Sm8750LlccGpuScid(const Sm8750Llcc *llcc)
{
    return llcc && llcc->ready ? Sm8750LlccSliceGpu : -1;
}
