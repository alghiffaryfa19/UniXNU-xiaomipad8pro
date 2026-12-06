/* SPDX-License-Identifier: MIT */
#include "Sm8750Tsens.h"
#include <stddef.h>

int Sm8750TsensDecode(uint32_t status, int32_t *deci)
{
    int32_t value = (int32_t)(status & Sm8750TsensTempMask);
    if (value & 0x800)
        value -= 0x1000;    /* sign-extend bit 11 (Linux sign_extend32(temp, 11)) */
    if (!(status & Sm8750TsensValidBit)) {
        if (deci)
            *deci = 0;
        return 0;
    }
    if (deci)
        *deci = value;
    return 1;
}

int Sm8750TsensReadGpu(const Sm8750TsensIo *tm, Sm8750TsensSample *out)
{
    if (!out)
        return Sm8750TsensArgument;
    Sm8750TsensSample sample = {0};
    if (!tm || !tm->read) {
        *out = sample;
        return Sm8750TsensArgument;
    }
    for (unsigned n = Sm8750TsensGpuFirst; n <= Sm8750TsensGpuLast; ++n) {
        const unsigned i = n - Sm8750TsensGpuFirst;
        const uint32_t offset = Sm8750TsensStatusBase + Sm8750TsensStatusStride * n;
        int32_t deci = 0;
        int valid = 0;
        for (unsigned attempt = 0; attempt < Sm8750TsensReadTries && !valid; ++attempt) {
            sample.raw[i] = tm->read(tm->context, offset);
            ++sample.reads;
            valid = Sm8750TsensDecode(sample.raw[i], &deci);
        }
        if (!valid)
            continue;
        sample.deci[i] = (int16_t)deci;
        if (!sample.valid || deci > sample.max_deci) {
            sample.max_deci = deci;
            sample.hottest = n;
        }
        sample.valid |= 1u << i;
    }
    *out = sample;
    return sample.valid ? Sm8750TsensOk : Sm8750TsensNoData;
}

void Sm8750ThermalInit(Sm8750Thermal *thermal)
{
    if (!thermal)
        return;
    const Sm8750Thermal initial = {Sm8750ThermalUnknown, 0, 0, 0, 0, 0, 0, 0};
    *thermal = initial;
}

static uint32_t zoneFor(uint32_t zone, int32_t deci)
{
    /* Leave a zone only 5 C under its threshold; enter a hotter one at its threshold. */
    if (zone == Sm8750ThermalCritical && deci >= Sm8750ThermalCriticalDeci - Sm8750ThermalHysteresisDeci)
        return Sm8750ThermalCritical;
    if (deci >= Sm8750ThermalCriticalDeci)
        return Sm8750ThermalCritical;
    if ((zone == Sm8750ThermalHot || zone == Sm8750ThermalCritical) &&
        deci >= Sm8750ThermalHotDeci - Sm8750ThermalHysteresisDeci)
        return Sm8750ThermalHot;
    if (deci >= Sm8750ThermalHotDeci)
        return Sm8750ThermalHot;
    return Sm8750ThermalNormal;
}

uint32_t Sm8750ThermalUpdate(Sm8750Thermal *thermal, int read_result, const Sm8750TsensSample *sample)
{
    if (!thermal)
        return Sm8750ThermalUnreadableCapKhz;
    ++thermal->samples;
    const uint32_t before = thermal->zone;
    if (read_result == Sm8750TsensOk && sample && sample->valid) {
        thermal->invalid_streak = 0;
        if (!thermal->ever_valid || sample->max_deci > thermal->peak_deci)
            thermal->peak_deci = sample->max_deci;
        thermal->ever_valid = 1;
        thermal->last_deci = sample->max_deci;
        /* From Unknown the reading decides directly (no hysteresis to honour). */
        thermal->zone = zoneFor(before == Sm8750ThermalUnknown ? Sm8750ThermalNormal : before, sample->max_deci);
    } else {
        ++thermal->invalid_samples;
        if (thermal->invalid_streak < 0xffffffffu)
            ++thermal->invalid_streak;
        if (!thermal->ever_valid || thermal->invalid_streak >= Sm8750ThermalInvalidLimit)
            thermal->zone = Sm8750ThermalUnknown;
    }
    if (thermal->zone != before)
        ++thermal->transitions;
    return Sm8750ThermalCapKhz(thermal);
}

uint32_t Sm8750ThermalCapKhz(const Sm8750Thermal *thermal)
{
    if (!thermal)
        return Sm8750ThermalUnreadableCapKhz;
    switch (thermal->zone) {
    case Sm8750ThermalNormal:
        return 0;
    case Sm8750ThermalHot:
        return Sm8750ThermalHotCapKhz;
    case Sm8750ThermalCritical:
        return Sm8750ThermalCriticalCapKhz;
    default:
        return Sm8750ThermalUnreadableCapKhz;
    }
}

void Sm8750TsensZonesInit(Sm8750TsensZones *zones)
{
    if (!zones)
        return;
    const Sm8750TsensZones initial = {0};
    *zones = initial;
}

void Sm8750TsensZonesFilter(Sm8750TsensZones *zones, uint64_t now_ns, const Sm8750TsensSample *in, Sm8750TsensSample *out)
{
    if (!in || !out)
        return;
    Sm8750TsensSample s = *in;
    s.excluded = 0;
    s.held = 0;
    if (!zones) {
        *out = s;
        return;
    }
    if (!zones->updates)
        zones->first_ns = now_ns ? now_ns : 1;
    ++zones->updates;
    const uint64_t stamp = now_ns ? now_ns : 1;
    const uint64_t stale = (uint64_t)Sm8750ZoneStaleMs * 1000000ull;
    /* Pass 1: the zones with a good reading now and their hottest value. */
    uint32_t fresh = 0;
    int32_t fresh_max = 0;
    for (unsigned i = 0; i < Sm8750TsensGpuSensors; ++i) {
        if ((in->valid & (1u << i)) && in->deci[i] >= -400) {
            if (!fresh || in->deci[i] > fresh_max)
                fresh_max = in->deci[i];
            fresh |= 1u << i;
        }
    }
    const uint32_t missing = ((1u << Sm8750TsensGpuSensors) - 1u) & ~fresh;
    for (unsigned i = 0; i < Sm8750TsensGpuSensors; ++i) {
        const uint32_t bit = 1u << i;
        if ((missing & bit) && (!(zones->missing & bit) || zones->updates == 1))
            ++zones->episodes;
    }
    zones->missing = missing;
    if (!fresh) {
        /* No zone reads at all: no data to fall back on - the consumers' "no usable reading" rule applies at once, as before
         * (nothing held, nothing excluded). The held values keep their age; the next good reading starts from them. */
        zones->excluded = 0;
        *out = s;
        return;
    }
    uint32_t excluded = 0, valid = 0, heldMask = 0;
    for (unsigned i = 0; i < Sm8750TsensGpuSensors; ++i) {
        const uint32_t bit = 1u << i;
        if (fresh & bit) {
            /* A good reading; a VALID reading above 125 C is passed on untouched for the consumers' own checks. */
            zones->good_ns[i] = stamp;
            zones->last_deci[i] = in->deci[i];
            if (zones->excluded & bit)
                ++zones->recoveries;
            valid |= bit;
            continue;
        }
        s.deci[i] = 0;
        if (zones->good_ns[i] && !(zones->excluded & bit)) {
            const uint64_t age = now_ns > zones->good_ns[i] ? now_ns - zones->good_ns[i] : 0;
            /* Held within the bound; past it only while both its own last value and the live zones are still warm (a zone
             * that vanished hot is not dropped while the GPU it sits on still reads hot). */
            if (age < stale || (zones->last_deci[i] >= Sm8750ZoneKeepDeci && fresh_max >= Sm8750ZoneKeepDeci)) {
                s.deci[i] = zones->last_deci[i];
                valid |= bit;
                heldMask |= bit;
                continue;
            }
        } else if ((now_ns > zones->first_ns ? now_ns - zones->first_ns : 0) < stale) {
            continue;                              /* never read, within the bound: pending (the sample stays incomplete) */
        }
        excluded |= bit;
        /* review P1: an excluded zone forgets its value; only a fresh reading brings it back */
        zones->good_ns[i] = 0;
        zones->last_deci[i] = 0;
        if (!(zones->excluded & bit))
            ++zones->exclusions;
    }
    zones->excluded = excluded;
    if (heldMask)
        ++zones->held_rounds;
    s.valid = valid;
    s.excluded = excluded;
    s.held = heldMask;
    s.max_deci = 0;
    s.hottest = 0;
    for (unsigned i = 0; i < Sm8750TsensGpuSensors; ++i) {
        if (!(valid & (1u << i)))
            continue;
        if (!s.hottest || s.deci[i] > s.max_deci) {
            s.max_deci = s.deci[i];
            s.hottest = i + Sm8750TsensGpuFirst;
        }
    }
    *out = s;
}
