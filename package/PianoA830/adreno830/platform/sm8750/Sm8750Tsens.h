/* SPDX-License-Identifier: MIT */
#ifndef SM8750_TSENS_H
#define SM8750_TSENS_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Read-only GPU temperature of the SM8750 (A830) and the DCVS thermal cap, ARCHITECTURE 4.16 (M11).
 *
 * gpuss-0..7 (DT qcom,tzone-names of the GPU node) are sensors 1..8 of the TSENS controller tsens2. Its first register
 * range is the TM block (0x0C22A000, 0x1FF bytes; the second range, SROT at 0x0C224000, is never touched). Per sensor
 * n, TM_Sn_STATUS = TM + 0xA0 + 4n holds the last temperature in [11:0], signed, in deci-Celsius, and VALID in bit 21
 * (Linux drivers/thermal/qcom/tsens-v2.c: TM_Sn_STATUS_OFF 0xa0, LAST_TEMP_0 [11:0], VALID_0 bit 21). VALID drops for
 * a few AHB cycles while the controller updates a sensor, so an invalid read is retried a few times (Linux
 * get_temp_tsens_valid). Nothing here writes a TSENS register: thresholds, interrupts and calibration stay as the
 * firmware left them.
 *
 * The zones and their caps (ARCHITECTURE 4.16): Hot at 85 C or more (607 MHz), Critical at 105 C or more (389 MHz); a zone
 * is left only once the hottest sensor is 5 C under its threshold. When the sensors cannot be read at all (window not
 * mapped, or VALID never set) the zone is Unknown, cap 607 MHz for as long as that lasts. Since 2026-10-30 the design
 * profile's DCVS takes only Unknown (607 MHz) and Critical (its 389 MHz emergency) from here and runs a closed loop on the
 * readings around a target temperature instead of the Hot cap (A830Dcvs); the annibale profile uses the zone and the last
 * reading for its 70/60 C rule. No allocation, no logging; hardware only through `read`. */

typedef struct Sm8750TsensIo {
    void *context;
    uint32_t (*read)(void *context, uint32_t offset);   /* 32-bit read at a byte offset of the mapped TM window */
} Sm8750TsensIo;

enum {
    Sm8750TsensOk = 0,
    Sm8750TsensArgument = -22,      /* no window (not mapped) or a null argument */
    Sm8750TsensNoData = -61,        /* no GPU sensor reported VALID */
};

enum {
    Sm8750TsensTmBytes = 0x1ff,             /* DT tsens2 reg <0xc22a000 0x1ff ...> */
    Sm8750TsensStatusBase = 0xa0,           /* TM_Sn_STATUS(n) = 0xa0 + 4n */
    Sm8750TsensStatusStride = 4,
    Sm8750TsensValidBit = 1 << 21,
    Sm8750TsensTempMask = 0xfff,            /* signed 12 bits, deci-Celsius */
    Sm8750TsensGpuFirst = 1,                /* gpuss-0 */
    Sm8750TsensGpuLast = 8,                 /* gpuss-7 */
    Sm8750TsensGpuSensors = 8,
    Sm8750TsensReadTries = 3,               /* reads of one sensor while VALID is low */

    /* Thermal cap, ARCHITECTURE 4.16 (to be tuned in M11 against measured curves). */
    Sm8750ThermalHotDeci = 850,             /* >= 85.0 C: cap 607 MHz */
    Sm8750ThermalCriticalDeci = 1050,       /* >= 105.0 C: cap 389 MHz (the vendor's gpuss passive trip on the 13T) */
    Sm8750ThermalHysteresisDeci = 50,       /* a zone is left 5.0 C under its threshold */
    Sm8750ThermalHotCapKhz = 607000,
    Sm8750ThermalCriticalCapKhz = 389000,
    Sm8750ThermalUnreadableCapKhz = 607000, /* sensors unreadable */
    Sm8750ThermalInvalidLimit = 8,          /* consecutive reads without any VALID sensor before a once-valid reading
                                               counts as lost (about 130 ms of DCVS windows) */
};

/* One read of the eight GPU sensors. */
typedef struct Sm8750TsensSample {
    int32_t max_deci;                       /* hottest VALID sensor in deci-Celsius; 0 when valid == 0 */
    uint32_t valid;                         /* bit (n - 1) set: sensor n was VALID */
    uint32_t hottest;                       /* sensor number (1..8) of max_deci, 0 when none */
    uint32_t reads;                         /* register reads done, retries included */
    int16_t deci[Sm8750TsensGpuSensors];    /* per sensor, 0 when not VALID */
    uint32_t raw[Sm8750TsensGpuSensors];    /* last TM_Sn_STATUS read per sensor */
    uint32_t excluded;                      /* Sm8750TsensZonesFilter only: bit (n - 1) set: sensor n is a faulted zone past
                                               the staleness bound, "no data" (never set by Sm8750TsensReadGpu) */
    uint32_t held;                          /* Sm8750TsensZonesFilter only: VALID zones that carry a held (not fresh) value;
                                               they feed the temperature checks but never the quorum */
} Sm8750TsensSample;

/* Decode one TM_Sn_STATUS word: returns 1 and the sign-extended deci-Celsius value when VALID is set, else 0 (deci 0). */
int Sm8750TsensDecode(uint32_t status, int32_t *deci);

/* Read sensors 1..8 (each retried up to Sm8750TsensReadTries times while VALID is clear). Ok when at least one sensor
 * was VALID; NoData when none was; Argument without a window. `out` is always filled. */
int Sm8750TsensReadGpu(const Sm8750TsensIo *tm, Sm8750TsensSample *out);

typedef enum {
    Sm8750ThermalUnknown,                   /* no usable reading: cap Sm8750ThermalUnreadableCapKhz */
    Sm8750ThermalNormal,                    /* no cap */
    Sm8750ThermalHot,                       /* cap Sm8750ThermalHotCapKhz */
    Sm8750ThermalCritical,                  /* cap Sm8750ThermalCriticalCapKhz */
} Sm8750ThermalZone;

/* Zone tracking with hysteresis; one update per DCVS window. */
typedef struct Sm8750Thermal {
    uint32_t zone;                          /* Sm8750ThermalZone */
    uint32_t ever_valid;                    /* a reading was ever usable */
    uint32_t invalid_streak;                /* consecutive updates without a VALID sensor */
    int32_t last_deci;                      /* hottest sensor of the last usable reading */
    int32_t peak_deci;                      /* hottest reading seen */
    uint32_t samples, invalid_samples;      /* updates, updates without a usable reading */
    uint32_t transitions;                   /* zone changes */
} Sm8750Thermal;

void Sm8750ThermalInit(Sm8750Thermal *thermal);
/* Feed the result of Sm8750TsensReadGpu (Argument when there is no window) and its sample (may be NULL unless Ok).
 * Rules: Ok -> zone from the hottest sensor (enter Hot at >= 85.0 C, Critical at >= 95.0 C; leave Critical under
 * 90.0 C and Hot under 80.0 C, re-evaluated in the same update); no usable reading -> Unknown when no reading was ever
 * usable or after Sm8750ThermalInvalidLimit such updates in a row, otherwise the zone is kept. Returns the cap. */
uint32_t Sm8750ThermalUpdate(Sm8750Thermal *thermal, int read_result, const Sm8750TsensSample *sample);
/* Cap of the current zone in kHz; 0 = no cap. */
uint32_t Sm8750ThermalCapKhz(const Sm8750Thermal *thermal);

/* gpu-thermal-latch (2026-12-06, pad1 round 5: 26-28 Hz composition with the GPU at 160 MHz after ~5 h): per-zone validity
 * of the eight gpuss zones, the way Linux handles them. On Linux each gpuss-N is its own thermal zone (sm8750.dtsi gpuss0..7,
 * each mapped to the GPU cooling device); a failed read only skips THAT zone's update and re-checks it with a growing delay
 * (thermal_core.c __thermal_zone_device_update -> thermal_zone_recheck, 250 ms up to 120 s), then disables the broken zone
 * ("Unable to get temperature, disabling!"), while the other zones keep driving the GPU's mitigation. Before this filter every
 * consumer here required all eight sensors VALID in every sample: one zone that stopped reporting held the GPU at 160 MHz (the
 * R3b guard's hard cap / Sensor latch, the annibale hold) for the rest of the boot.
 *
 * Rules, per zone, applied by one owner per thread (the guard and the DCVS service each keep their own state):
 *  - a good reading (VALID, not below -40.0 C) refreshes the zone; a VALID reading above 125.0 C is kept as is (the consumers'
 *    plausibility check and the 105 C unsafe exit still see it);
 *  - a zone without a good reading keeps its last good value for Sm8750ZoneStaleMs (held: still VALID in the output);
 *  - past that bound the zone is "no data" (bit in `excluded`, not VALID) - unless its last good value AND the hottest zone
 *    reading now are both at or above Sm8750ZoneKeepDeci: a zone that vanished hot keeps its last value while the GPU it sits
 *    on still reads hot, so a hot GPU is never released by a dead sensor, and is dropped once the live zones cooled;
 *  - no zone reads at all in an update: nothing is held or excluded (the consumers' "no usable reading" rule at once);
 *  - a zone that never read is pending (neither VALID nor excluded: the consumers still see an incomplete sample and hold) for
 *    the same bound from the first update, then excluded;
 *  - Sm8750TsensZonesUsable: at least Sm8750ZoneQuorum zones reading FRESH now (held values never count), every other zone
 *    VALID (held) or excluded; fewer, or a pending zone, is the old "no usable reading" hold;
 *  - an excluded zone forgets its last value and is never held again until it reads fresh (no stale hot value comes back).
 * max_deci / hottest are recomputed over the VALID (fresh or held) zones. No allocation, no logging. */
enum {
    Sm8750ZoneStaleMs = 2000,               /* a held value is trusted this long (20 guard rounds, Linux's first recheck steps) */
    Sm8750ZoneQuorum = 4,                   /* at least half of the gpuss zones must read */
    Sm8750ZoneKeepDeci = 600,               /* a zone last seen at >= 60.0 C (the hold's release point) is never excluded */
};
typedef struct Sm8750TsensZones {
    uint64_t first_ns;                      /* the first update (0 before it) */
    uint64_t good_ns[Sm8750TsensGpuSensors];/* the last good reading per zone (0 never) */
    int16_t last_deci[Sm8750TsensGpuSensors];
    uint32_t missing;                       /* zones without a good reading in the last update */
    uint32_t excluded;                      /* zones "no data" after the last update */
    uint32_t updates;
    uint32_t episodes;                      /* fault episodes: a zone going from good (or start) to missing */
    uint32_t exclusions;                    /* zones that crossed the staleness bound */
    uint32_t recoveries;                    /* excluded zones that read again */
    uint32_t held_rounds;                   /* updates that used at least one held value */
} Sm8750TsensZones;
void Sm8750TsensZonesInit(Sm8750TsensZones *zones);
/* Fold one Sm8750TsensReadGpu sample in at `now_ns` and write the effective sample to `out` (may alias `in`). */
void Sm8750TsensZonesFilter(Sm8750TsensZones *zones, uint64_t now_ns, const Sm8750TsensSample *in, Sm8750TsensSample *out);
/* The consumers' completeness rule: every zone VALID or excluded, at least Sm8750ZoneQuorum VALID. A raw sample (excluded 0)
 * is usable exactly when all eight sensors are VALID, the rule before this filter. Inline: header-only consumers link it. */
static inline int Sm8750TsensZonesUsable(const Sm8750TsensSample *sample)
{
    if (!sample)
        return 0;
    const uint32_t all = (1u << Sm8750TsensGpuSensors) - 1u;
    if ((sample->valid & sample->excluded) || ((sample->valid | sample->excluded) & all) != all)
        return 0;
    unsigned count = 0;
    const uint32_t live = sample->valid & ~sample->held;   /* review P0: held values never count toward the quorum */
    for (unsigned i = 0; i < Sm8750TsensGpuSensors; ++i)
        count += (live >> i) & 1u;
    return count >= Sm8750ZoneQuorum;
}

#ifdef __cplusplus
}
#endif
#endif
