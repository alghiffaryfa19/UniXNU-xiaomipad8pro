// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// vol-floor1 (AudioLive.h audio_volume_floor_select): the master volume's floor. Pins the fixed-point curve generator bit
// for bit: floor -36 regenerates today's squared-curve table exactly (the regression), floor -60 (the default) and -72 pin
// the report points; every floor keeps 50% at -9 dB and 100% at unity, 0% silent; deeper floors are quieter below 50% and
// within a dB of the old curve above it; the select/getter contract; the control and the MIPLAY pregain follow the table.
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include "../AudioLive.h"
#include "../AudioSpkProt.h"

static unsigned checks;
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); return 1; } ++checks; } while (0)

// Today's shipped table: AudioLive.c's initial data, floor -36 (k = 2: dB(p) = -36 x (1-p/100)^2).
static const int16_t kLegacy[101] = {
    0, 564, 612, 663, 719, 778, 841, 909, 982, 1059, 1141, 1229, 1323, 1422, 1528, 1640, 1759, 1885, 2019, 2160,
    2309, 2466, 2632, 2807, 2991, 3184, 3387, 3599, 3822, 4056, 4300, 4555, 4821, 5098, 5387, 5688, 6000, 6324, 6661, 7009,
    7369, 7742, 8127, 8523, 8932, 9353, 9785, 10229, 10684, 11150, 11626, 12113, 12610, 13116, 13632, 14156, 14688, 15227, 15773, 16325,
    16882, 17444, 18010, 18579, 19149, 19721, 20293, 20865, 21435, 22002, 22565, 23124, 23676, 24222, 24760, 25289, 25808, 26316, 26811, 27293,
    27761, 28213, 28649, 29068, 29468, 29849, 30210, 30550, 30869, 31164, 31437, 31685, 31909, 32108, 32282, 32429, 32550, 32645, 32713, 32753, 32767};

// The curve in double, for the non-pinned floors' sanity: dB(p) = floor x s^k, k = log2(|floor|/9).
static double curve_db(int floor, int p)
{
    const double s = 1.0 - p / 100.0;
    return (double)floor * pow(s, log2((double)-floor / 9.0));
}
static int curve_q15(int floor, int p)
{
    if (p <= 0) return 0;
    if (p >= 100) return AUDIO_Q15_ONE;
    return (int)(32767.0 * pow(10.0, curve_db(floor, p) / 20.0) + 0.5);
}
static int table_ok(const int floor)
{
    for (int p = 0; p <= 100; ++p) {
        const int32_t q = audio_volume_q15(p);
        if (p == 50 && q != 11626) return 0;                        // the -9 dB anchor, every floor
        if (p != 50 && q != curve_q15(floor, p)) return 0;
        if (p && (audio_volume_q15(p - 1) > q)) return 0;           // monotonic
    }
    return 1;
}

int main(void)
{
    CHECK(PIANO_AUDIO_VOLUME_FLOOR_MIN_DB == -72 && PIANO_AUDIO_VOLUME_FLOOR_MAX_DB == -36);
    CHECK(PIANO_AUDIO_VOLUME_FLOOR_DEFAULT_DB == -60);
    CHECK(audio_volume_floor_db() == PIANO_AUDIO_VOLUME_FLOOR_MAX_DB);   // the module's initial floor: the legacy curve
    for (int p = 0; p <= 100; ++p) CHECK(audio_volume_q15(p) == kLegacy[p]);   // regression: today's values, all 101
    CHECK(audio_volume_q15(0) == 0 && audio_volume_q15(100) == AUDIO_Q15_ONE && audio_volume_q15(-5) == 0 &&
          audio_volume_q15(101) == AUDIO_Q15_ONE);                       // 0% silent, unity pinned, out of range clamped

    // The default floor: -60 (the boot argument's default). The report points, before and after (dB from the gain).
    CHECK(audio_volume_floor_select(PIANO_AUDIO_VOLUME_FLOOR_DEFAULT_DB) == 0 && audio_volume_floor_db() == -60);
    static const struct { int p, q; } k60[] = {{1, 40}, {6, 96}, {25, 1414}, {50, 11626}, {60, 18668}, {75, 28050}, {90, 32355}};
    for (unsigned i = 0; i < sizeof k60 / sizeof *k60; ++i) CHECK(audio_volume_q15(k60[i].p) == k60[i].q);
    static const struct { int p; double db; } k60db[] = {{1, -58.372}, {6, -50.653}, {25, -27.302}, {50, -9.0}, {75, -1.350}};
    for (unsigned i = 0; i < sizeof k60db / sizeof *k60db; ++i) {
        const double db = 20.0 * log10(audio_volume_q15(k60db[i].p) / 32767.0);
        CHECK(fabs(db - k60db[i].db) < 0.3);   // 1%: -58.4 dB vs today's -35.3 (23 dB down); 50%: today's -9 exactly
    }
    CHECK(table_ok(-60));   // every entry on the anchored power law, monotonic
    for (int p = 1; p <= 50; ++p) CHECK(audio_volume_q15(p) <= kLegacy[p]);    // quieter below the anchor
    for (int p = 50; p <= 100; ++p) CHECK(audio_volume_q15(p) >= kLegacy[p]);  // at or above it above (50% equal)
    for (int p = 51; p < 100; ++p)                                             // the top half audibly unchanged: within 1.05 dB
        CHECK(fabs(20.0 * log10(audio_volume_q15(p) / (double)kLegacy[p])) < 1.05);   // the max is ~1.03 at ~66%

    // A/B back to today's floor, then the extreme: the anchor holds there too.
    CHECK(audio_volume_floor_select(-36) == 0 && audio_volume_floor_db() == -36);
    for (int p = 0; p <= 100; ++p) CHECK(audio_volume_q15(p) == kLegacy[p]);
    CHECK(audio_volume_floor_select(-72) == 0 && audio_volume_floor_db() == -72);
    static const struct { int p, q; } k72[] = {{1, 11}, {6, 34}, {25, 992}, {50, 11626}};
    for (unsigned i = 0; i < sizeof k72 / sizeof *k72; ++i) CHECK(audio_volume_q15(k72[i].p) == k72[i].q);
    CHECK(table_ok(-72));
    CHECK(audio_volume_floor_select(-36) == 0);
    for (int p = 0; p <= 100; ++p) CHECK(audio_volume_q15(p) == kLegacy[p]);

    // Invalid floors change nothing.
    static const int bad[] = {-35, -73, -74, 0, 36, 60, 72, 1000000};
    for (unsigned i = 0; i < sizeof bad / sizeof *bad; ++i) {
        CHECK(audio_volume_floor_select(bad[i]) == -1);
        CHECK(audio_volume_floor_db() == -36 && audio_volume_q15(6) == 841 && audio_volume_q15(25) == 3184);
    }
    CHECK(audio_volume_floor_select(-36) == 0);   // the same floor: still 0, still the legacy table
    for (int p = 0; p <= 100; ++p) CHECK(audio_volume_q15(p) == kLegacy[p]);

    // The control path reads the live table (the shared state's initial gain comes from it too).
    static int16_t out[AUDIO_LIVE_RING * 2], in[AUDIO_LIVE_MIC_RING * 2];
    AudioLiveShared sh;
    CHECK(audio_volume_floor_select(-60) == 0);
    audio_live_shared_init(&sh, out, in, audio_volume_q15(6));
    CHECK(sh.volume_q15 == 96 && sh.zero_volume_seen == 0);
    audio_live_control(&sh, 25, -1);
    CHECK(sh.volume_q15 == 1414 && !sh.muted);
    audio_live_control(&sh, 0, 1);
    CHECK(sh.volume_q15 == 0 && sh.muted == 1 && sh.zero_volume_seen == 1);   // 0% silent, mute separate
    audio_live_control(&sh, 200, -1);   // out of range: unchanged
    CHECK(sh.volume_q15 == 0 && sh.muted == 1);
    audio_live_control(&sh, 6, -1);
    CHECK(sh.volume_q15 == 96 && sh.muted == 1);   // the volume follows the floor's curve; -1 leaves the mute
    audio_live_control(&sh, 6, 0);
    CHECK(sh.volume_q15 == 96 && !sh.muted);

    // The MIPLAY pregain follows the same numbers (+4 mode reads sh->volume_q15 through spk_preg_q4).
    CHECK(spk_preg_q4(audio_volume_q15(50)) == -144);                          // -9 dB x 16
    CHECK(spk_preg_q4(96) <= spk_preg_q4(841));                                // floor -60's 6% deeper than -36's
    CHECK(spk_preg_q4(40) < spk_preg_q4(96) && spk_preg_q4(40) > SPK_PREG_MUTE);
    CHECK(audio_volume_floor_select(-36) == 0);
    CHECK(spk_preg_q4(audio_volume_q15(6)) == spk_preg_q4(841));               // A/B: the pregain tracks the floor

    printf("audio volfloor host: %u checks (floor -36 exact, -60 and -72 tables, anchor, A/B, control, pregain)\n", checks);
    return 0;
}
