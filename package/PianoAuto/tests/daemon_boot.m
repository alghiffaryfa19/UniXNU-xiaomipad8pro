// SPDX-License-Identifier: GPL-2.0-or-later
// Synthetic boot arguments, preferences, display and cover. Never load the real rotation backend.
#define main rotated_main
#define sysctlbyname fixture_sysctlbyname
#define dlopen unexpected_dlopen
#define clock_gettime_nsec_np fixture_clock
#define CGGetOnlineDisplayList fixture_display_list
#define CGDisplayVendorNumber fixture_display_vendor
#define CGDisplayModelNumber fixture_display_model
#define CGDisplayIsBuiltin fixture_display_builtin
#define CGDisplayRotation fixture_display_rotation
#define CGDisplayIsAsleep fixture_display_asleep
#define CGSessionCopyCurrentDictionary fixture_console
#define CFPreferencesAppSynchronize fixture_sync
#define CFPreferencesCopyAppValue fixture_preference
#define CFPreferencesGetAppBooleanValue fixture_lock
#define IORegistryEntryCreateCFProperty fixture_property
#define IORegistryEntrySetCFProperty unexpected_touch_write
#define notify_register_dispatch fixture_notify
#define notify_post fixture_post
#include "../daemon/piano-rotated.m"
#undef main
#include <math.h>
#include <unistd.h>
#include "check.h"

static char merged[PIANO_BOOT_ARGS_MAX];
static const char *legacy;
static int merged_error, legacy_reads;
static int panel_online, panel_mode;   // exact ID, builtin fallback, non-builtin fallback, duplicate fallback, mixed, duplicate exact
static CGDirectDisplayID panel_id = 2;
static double panel_angle;
static uint64_t time_ms;
static int panel_asleep, display_queries, angle_queries, cover_attached, locked, rotation_requests;
static CFPropertyListRef published_edge, cached_edge;
static notify_handler_t preference_handler, display_handler;
// machdep.piano_audio_miplay_rot, modeled as the kext implements it (AudioDsp.cpp miplayRotControl, AudioLive.c
// audio_live_miplay_rotation_request/select): the fixture holds the full MIPLAY request in force (PianoAudio's governed boot
// default 1, the stock MIPLAY at Android's rotation), answers reads with the rotation in force alone (-1 while MIPLAY is off)
// and takes a write of a rotation 0..3 by keeping the request's perf and pregain bits. CTLFLAG_ANYBODY: writes succeed in the
// user session this test runs in (a refusal is audio_refuses); audio_absent is the sysctl not registered at all (no PianoAudio).
static int audio_miplay = 1, audio_absent, audio_refuses, audio_writes, audio_attempts, audio_reads;

// AudioSpkProt.c's decode of a request (the rotation field's r, Android's 1 when the field is empty), for the assertions.
static int audio_rotation(int request)
{
    return request > 0 && request >> 4 ? (int)((request >> 4) - 1) & 3 : 1;
}

// spk_miplay_valid, mirrored from AudioSpkProt.h's documented encoding: the requests the kext could have accepted.
static int audio_request_valid(int request)
{
    return request > 0 && request < 128 && ((request & 3) == 1 || (request & 3) == 2) && !(request & 8) && (request >> 4) <= 4;
}

uint64_t fixture_clock(clockid_t clock)
{
    CHECK(clock == CLOCK_UPTIME_RAW);
    return time_ms * 1000000;
}

boolean_t fixture_display_asleep(CGDirectDisplayID display)
{
    CHECK(display == panel_id);
    return panel_asleep;
}

CFDictionaryRef fixture_console(void)
{
    const void *keys[] = {kCGSessionOnConsoleKey}, *values[] = {kCFBooleanTrue};
    return CFDictionaryCreate(NULL, keys, values, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
}

Boolean fixture_sync(CFStringRef app)
{
    CHECK(CFEqual(app, CFSTR(APP)));
    if (cached_edge) CFRelease(cached_edge);
    cached_edge = published_edge ? CFRetain(published_edge) : NULL;
    return true;
}

CFPropertyListRef fixture_preference(CFStringRef key, CFStringRef app)
{
    CHECK(CFEqual(app, CFSTR(APP)) && CFEqual(key, CFSTR("TestEdge")));
    return cached_edge ? CFRetain(cached_edge) : NULL;
}

Boolean fixture_lock(CFStringRef key, CFStringRef app, Boolean *valid)
{
    CHECK(CFEqual(app, CFSTR(APP)) && CFEqual(key, CFSTR("Locked")));
    *valid = true;
    return locked;
}

CFTypeRef fixture_property(io_registry_entry_t service, CFStringRef key, CFAllocatorRef allocator, IOOptionBits options)
{
    CHECK(service == 1 && CFEqual(key, CFSTR(COVER_PROPERTY)) && !options);
    return CFNumberCreate(allocator, kCFNumberIntType, &cover_attached);
}

kern_return_t unexpected_touch_write(io_registry_entry_t service, CFStringRef key, CFTypeRef value)
{
    (void)service; (void)key; (void)value;
    CHECK(!"levels 1 and 2 must never write to PianoTouch");
    return KERN_FAILURE;
}

uint32_t fixture_notify(const char *name, int *token, dispatch_queue_t queue, notify_handler_t handler)
{
    CHECK(queue == dispatch_get_main_queue());
    if (!strcmp(name, PREFS_NOTIFICATION)) {
        *token = 1;
        preference_handler = handler;
    } else {
        CHECK(!strcmp(name, DISPLAY_NOTIFICATION));
        *token = 2;
        display_handler = handler;
    }
    return NOTIFY_STATUS_OK;
}

uint32_t fixture_post(const char *name)
{
    CHECK(!strcmp(name, DISPLAY_NOTIFICATION) && display_handler);
    dispatch_async(dispatch_get_main_queue(), ^{ display_handler(2); });
    return NOTIFY_STATUS_OK;
}

@interface FixtureDisplay : NSObject
- (BOOL)canChangeOrientation;
- (void)setOrientation:(int)degrees;
@end

@implementation FixtureDisplay
- (BOOL)canChangeOrientation { return YES; }
- (void)setOrientation:(int)degrees
{
    CHECK(par_valid_degrees(degrees));
    ++rotation_requests;
    panel_angle = degrees;
}
@end

@interface FixtureDisplayManager : NSObject
+ (instancetype)sharedMgr;
- (FixtureDisplay *)displayWithID:(int)display;
@end

@implementation FixtureDisplayManager
+ (instancetype)sharedMgr { return [self new]; }
- (FixtureDisplay *)displayWithID:(int)display
{
    CHECK((CGDirectDisplayID)display == panel_id);
    return [FixtureDisplay new];
}
@end

int fixture_sysctlbyname(const char *name, void *out, size_t *size, void *new_value, size_t new_size)
{
    if (!strcmp(name, AUDIO_MIPLAY_ROT_SYSCTL)) {
        if (new_value) {   // the agent's write of a rotation alone: sysctlbyname's out and size are NULL here
            CHECK(!out && !size && new_size == sizeof(int));
            const int v = *(int *)new_value;
            CHECK(v >= 0 && v <= 3);   // the rotation alone; the perf and pregain bits are the kext's business
            ++audio_attempts;
            if (audio_absent) {
                errno = ENOENT;
                return -1;
            }
            if (audio_refuses || audio_miplay <= 0 || !audio_request_valid(audio_miplay)) {
                errno = EPERM;   // MIPLAY off (never turned on here), an unusable request in force, or the modeled refusal
                return -1;
            }
            audio_miplay = (audio_miplay & 7) | (16 * (v + 1));   // audio_live_miplay_rotation_request: the bits kept
            ++audio_writes;
            return 0;
        }
        CHECK(out && *size >= sizeof(int));
        ++audio_reads;
        if (audio_absent) {
            errno = ENOENT;
            return -1;
        }
        const int k = audio_miplay > 0 ? audio_miplay >> 4 : 0;
        *(int *)out = audio_miplay > 0 ? (k ? (k - 1) & 3 : 1) : -1;   // the rotation in force, -1 while MIPLAY is off
        *size = sizeof(int);
        return 0;
    }
    CHECK(!new_value && !new_size);
    const char *line = merged;
    if (!strcmp(name, "kern.piano_bootargs")) {
        if (merged_error) {
            errno = merged_error;
            return -1;
        }
    } else {
        CHECK(!strcmp(name, "kern.bootargs"));
        ++legacy_reads;
        line = legacy;
    }
    const size_t bytes = strlen(line) + 1;
    CHECK(*size >= bytes);
    memcpy(out, line, bytes);
    *size = bytes;
    return 0;
}

void *unexpected_dlopen(const char *path, int mode)
{
    (void)path;
    (void)mode;
    CHECK(!"disabled agent entered the rotation backend");
    return NULL;
}

CGError fixture_display_list(uint32_t max, CGDirectDisplayID *ids, uint32_t *count)
{
    CHECK(max >= 2);
    ++display_queries;
    ids[0] = 1;
    ids[1] = panel_id;
    *count = panel_online ? 2 : 1;
    return kCGErrorSuccess;
}

uint32_t fixture_display_vendor(CGDirectDisplayID display)
{
    if (panel_mode == 1 || panel_mode == 2) return display == panel_id ? kBuiltinPanelVendor : 0;
    if (panel_mode == 3) return kBuiltinPanelVendor;
    if (panel_mode == 4) return display == panel_id ? kPanelVendor : kBuiltinPanelVendor;
    if (panel_mode == 5) return kPanelVendor;
    return display == panel_id ? kPanelVendor : 0;
}
uint32_t fixture_display_model(CGDirectDisplayID display)
{
    if (panel_mode == 1 || panel_mode == 2) return display == panel_id ? kBuiltinPanelModel : 0;
    if (panel_mode == 3) return kBuiltinPanelModel;
    if (panel_mode == 4) return display == panel_id ? kPanelModel : kBuiltinPanelModel;
    if (panel_mode == 5) return kPanelModel;
    return display == panel_id ? kPanelModel : 0;
}
boolean_t fixture_display_builtin(CGDirectDisplayID display)
{
    if (panel_mode == 1) return display == panel_id;
    if (panel_mode == 3) return 1;
    if (panel_mode == 4) return display == 1;
    return 0;
}
double fixture_display_rotation(CGDirectDisplayID display)
{
    CHECK(display == panel_id);
    ++angle_queries;
    return panel_angle;
}

static void expect_off(void)
{
    char *argv[] = {"piano-rotated", NULL};
    CHECK(rotated_main(1, argv) == 0 && gLevel == 0);
}

static void publish_test_edge(int edge, int notify)
{
    if (published_edge) CFRelease(published_edge);
    published_edge = CFNumberCreate(NULL, kCFNumberIntType, &edge);
    if (notify) preference_handler(1);
}

static void fire_policy_timer(void)
{
    CFRunLoopTimerSetNextFireDate(gTimer, CFAbsoluteTimeGetCurrent());
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
}

static void expect_policy_idle(void)
{
    CHECK(!gCoverReadbackAt && CFRunLoopTimerGetNextFireDate(gTimer) > CFAbsoluteTimeGetCurrent() + 3600);
    const int queries = display_queries;
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
    CHECK(display_queries == queries);
}

static void test_agent(void)
{
    strcpy(gBootArgs, "piano-rotate-test=1 piano-rotate-cover=0");
    gTestEdges = 0;
    ParConfig config;
    configure(&config);
    CHECK(gTestEdges && config.cover_lock == PAR_LOCK_IGNORE);
    par_init(&gAgent, &config);
    gDisplayOverride = 0;
    panel_angle = 0;
    time_ms = 10000;
    gKeyboard.service = 1;
    gTouch.service = 2;
    gMp.ready = 1;
    gMp.mgr = [FixtureDisplayManager class];
    gMp.shared = @selector(sharedMgr);
    gMp.withID = @selector(displayWithID:);
    gMp.can = @selector(canChangeOrientation);
    gMp.set = @selector(setOrientation:);
    gTimer = CFRunLoopTimerCreateWithHandler(NULL, CFAbsoluteTimeGetCurrent() + 1e9, 1e9, 0, 0, ^(CFRunLoopTimerRef timer) {
        (void)timer;
        runPolicy();
    });
    CFRunLoopAddTimer(CFRunLoopGetMain(), gTimer, kCFRunLoopDefaultMode);
    gRunning = 1;
    CHECK(watchNotification(PREFS_NOTIFICATION, ^{ prefsChanged(); }) == 1 && preference_handler);
    CHECK(watchNotification(DISPLAY_NOTIFICATION, ^{ runPolicy(); }) == 2 && display_handler);

    gLevel = 1;
    publish_test_edge(1, 1);
    time_ms += 600;
    runPolicy();
    CHECK(gLastWant == 90 && panel_angle == 0 && rotation_requests == 0);
    CHECK(par_deadline(&gAgent, time_ms, 0) == 0);

    gLevel = 2;
    publish_test_edge(0, 1);
    CHECK(gAgent.edge == PS_EDGE_TOP && panel_angle == 0);
    CHECK(audio_writes == 0 && audio_miplay == 1);   // level 1 never steers; the shown 0 is the stock request's rotation already
    const int audio_before = audio_writes;
    for (int i = 1; i <= 24; ++i) {  // the four angles, through the same agent for the stability sequence
        time_ms += 4000;
        const int edge = i % 4;
        const int requests = rotation_requests;
        publish_test_edge(edge, 1);
        time_ms += 599;
        runPolicy();
        CHECK(rotation_requests == requests);
        ++time_ms;
        runPolicy();
        CHECK(rotation_requests == requests + 1 && gAgent.shown == edge * 90);
        CHECK(audio_writes == audio_before + i && audio_rotation(audio_miplay) == par_audio_rotation(gAgent.shown));
    }
    time_ms += 4000;
    publish_test_edge(1, 1);
    time_ms += 600;
    runPolicy();
    CHECK(gAgent.shown == 90);
    CHECK(audio_writes == audio_before + 25 && audio_miplay == 17 && audio_rotation(audio_miplay) == 0);
    const int requests = rotation_requests;
    publish_test_edge(-1, 1);
    time_ms += 4000;
    runPolicy();
    CHECK(gAgent.edge == PS_EDGE_NONE && gAgent.shown == 90 && rotation_requests == requests && audio_writes == audio_before + 25);

    for (int i = 0; i < 6; ++i) {
        publish_test_edge(i % 2 ? 1 : 3, 1);
        time_ms += 300;
    }
    publish_test_edge(-1, 1);
    time_ms += 600;
    runPolicy();
    CHECK(gAgent.shown == 90 && rotation_requests == requests);

    publish_test_edge(3, 1);
    time_ms += 599;
    publish_test_edge(4, 0);  // new value is visible before its notification gets the main queue
    ++time_ms;
    runPolicy();
    CHECK(gAgent.edge == PS_EDGE_NONE && rotation_requests == requests);
    CFRelease(published_edge);
    const double fractional = 1.5;
    published_edge = CFNumberCreate(NULL, kCFNumberDoubleType, &fractional);
    preference_handler(1);
    CHECK(gAgent.edge == PS_EDGE_NONE);
    CFRelease(published_edge);
    published_edge = CFSTR("3");
    preference_handler(1);
    CHECK(gAgent.edge == PS_EDGE_NONE && rotation_requests == requests);

    publish_test_edge(3, 1);
    time_ms += 599;
    panel_asleep = 1;
    runPolicy();
    CHECK(gAgent.shown == -1 && gAgent.edge == PS_EDGE_NONE && rotation_requests == requests && audio_writes == audio_before + 25);
    time_ms += 10000;
    panel_asleep = 0;
    runPolicy();
    CHECK(gAgent.shown == 90 && rotation_requests == requests && par_deadline(&gAgent, time_ms, 1) == time_ms + 600);
    CHECK(audio_writes == audio_before + 25 && audio_miplay == 17);   // the wake-up push finds the rotation already steered

    config.cover_lock = PAR_LOCK_HOLD;
    par_init(&gAgent, &config);
    cover_attached = 1;
    panel_angle = 0;
    locked = 1;
    publish_test_edge(1, 1);
    CHECK(gCoverReadbackAt == time_ms + 1000);
    CHECK(audio_writes == audio_before + 26 && audio_miplay == 33);   // the shown 0 steers the landscape's rotation 1
    time_ms += 1000;
    fire_policy_timer();
    expect_policy_idle();
    for (int edge = 1; edge <= 3; ++edge) {
        publish_test_edge(edge, 1);
        time_ms += 4000;
        runPolicy();
        CHECK(gAgent.cover == PAR_COVER_ATTACHED && gAgent.shown == 0 && rotation_requests == requests &&
              audio_writes == audio_before + 26);
    }
    expect_policy_idle();
    char why[80];
    CHECK(applyRotation(panel_id, 90, why, sizeof why) && panel_angle == 90);
    reconfigured(panel_id, kCGDisplaySetModeFlag, NULL);
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
    CHECK(gAgent.manual_changes == 1 && gAgent.shown == 90 && rotation_requests == requests + 1);
    CHECK(audio_writes == audio_before + 27 && audio_miplay == 17);   // a rotation made by someone else is steered too
    CHECK(par_deadline(&gAgent, time_ms, 1) == time_ms + 1000);
    CHECK(CFRunLoopTimerGetNextFireDate(gTimer) < CFAbsoluteTimeGetCurrent() + 1.1);
    time_ms += 999;
    runPolicy();
    CHECK(rotation_requests == requests + 1);
    ++time_ms;
    fire_policy_timer();
    CHECK(gAgent.shown == 0 && rotation_requests == requests + 2 && audio_writes == audio_before + 28 && audio_miplay == 33);
    CHECK(gAgent.applies == 1 && gAgent.confirmed == 1 && gAgent.failures == 0);
    CHECK(par_deadline(&gAgent, time_ms, 1) == 0);
    expect_policy_idle();

    // The configuration starts but its completion callback is delayed.
    const int queries = display_queries;
    reconfigured(panel_id, kCGDisplayBeginConfigurationFlag, NULL);
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
    const uint64_t readback = time_ms + 1000;
    CHECK(gCoverReadbackAt == readback && display_queries == queries);
    time_ms += 500;
    reconfigured(panel_id, kCGDisplayBeginConfigurationFlag, NULL);
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
    CHECK(gCoverReadbackAt == readback && display_queries == queries);
    CHECK(applyRotation(panel_id, 180, why, sizeof why));
    time_ms = readback;
    fire_policy_timer();
    CHECK(gAgent.shown == 180 && gAgent.manual_changes == 2 && rotation_requests == requests + 3 &&
          audio_writes == audio_before + 29 && audio_miplay == 65);
    time_ms += 999;
    runPolicy();
    CHECK(panel_angle == 180 && rotation_requests == requests + 3);
    ++time_ms;
    fire_policy_timer();
    CHECK(gAgent.shown == 0 && panel_angle == 0 && rotation_requests == requests + 4 && audio_miplay == 33 &&
          audio_writes == audio_before + 30);
    CHECK(gAgent.applies == 2 && gAgent.confirmed == 2 && gAgent.failures == 0);
    reconfigured(panel_id, kCGDisplaySetModeFlag, NULL);
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
    CHECK(rotation_requests == requests + 4);
    expect_policy_idle();

    // --set publishes its read-back even when neither CoreGraphics callback arrives.
    CHECK(setOnce(270, 0) == 0 && panel_angle == 270 && gAgent.shown == 0);
    CHECK(audio_writes == audio_before + 31 && audio_miplay == 49);   // --set steers too
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
    CHECK(gAgent.shown == 270 && gAgent.manual_changes == 3 && rotation_requests == requests + 5);
    CHECK(audio_writes == audio_before + 31);   // the read-back's push finds the rotation already steered
    time_ms += config.rot.min_interval_ms;
    fire_policy_timer();
    CHECK(gAgent.shown == 0 && rotation_requests == requests + 6 && gAgent.confirmed == 3 && audio_miplay == 33 &&
          audio_writes == audio_before + 32);
    expect_policy_idle();

    // A replacement display must not confirm the old ID's pending request.
    par_applied(&gAgent, 90, 1, time_ms);
    time_ms += config.rot.min_interval_ms;
    reconfigured(panel_id, kCGDisplayRemoveFlag, NULL);
    panel_id = 3;
    panel_angle = 90;
    reconfigured(panel_id, kCGDisplayAddFlag, NULL);
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
    CHECK(gLastDisplay == panel_id && gAgent.shown == 0 && rotation_requests == requests + 7);
    CHECK(gAgent.asked == -1 && gAgent.confirmed == 4 && gAgent.failures == 0);
    CHECK(gCoverReadbackAt == time_ms + 1000);

    const int angles = angle_queries;
    panel_asleep = 1;
    runPolicy();
    CHECK(gAgent.shown == -1 && angle_queries == angles);
    expect_policy_idle();
    panel_asleep = 0;
    runPolicy();
    CHECK(gCoverReadbackAt == time_ms + 1000);
    gLevel = 1;
    runPolicy();
    expect_policy_idle();
    gLevel = 2;
    gAgent.cfg.cover_lock = PAR_LOCK_AT_ATTACH;
    reconfigured(panel_id, kCGDisplayBeginConfigurationFlag, NULL);
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
    expect_policy_idle();

    gAgent.cfg.cover_lock = PAR_LOCK_HOLD;
    panel_angle = 90;
    reconfigured(panel_id, kCGDisplaySetModeFlag, NULL);
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
    CHECK(gAgent.shown == 90 && par_deadline(&gAgent, time_ms, 1) == time_ms + config.rot.min_interval_ms);
    // The timer sees the detached property even before the cover notification can run.
    cover_attached = 0;
    publish_test_edge(-1, 0);
    time_ms += config.rot.min_interval_ms;
    fire_policy_timer();
    CHECK(gAgent.cover == PAR_COVER_DETACHED && panel_angle == 90 && rotation_requests == requests + 7);
    time_ms += config.detach_hold_ms;
    fire_policy_timer();
    expect_policy_idle();

    // Fail-safe: MIPLAY off (the read answers -1: the agent never turns it on), an unusable request in force and a refused
    // write (one line and a retry at the next rotation: a refusal does not disable the agent), and the sysctl absent (no
    // PianoAudio: latched for the run) — each gets one look per shown change, a line at most, and the rotations go on.
    const int safe_writes = audio_writes, safe_reads = audio_reads, safe_attempts = audio_attempts;
    panel_angle = 180;
    audio_miplay = 0;   // MIPLAY off
    reconfigured(panel_id, kCGDisplaySetModeFlag, NULL);
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
    CHECK(gAgent.shown == 180 && audio_writes == safe_writes && audio_reads == safe_reads + 1 && audio_attempts == safe_attempts);
    panel_angle = 270;
    reconfigured(panel_id, kCGDisplaySetModeFlag, NULL);
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
    CHECK(gAgent.shown == 270 && audio_writes == safe_writes && audio_reads == safe_reads + 1);   // off: latched after the first look
    gAudioOff = 0;   // white-box: the next failure kind in a fresh agent run
    audio_miplay = 9;   // an unusable request in force: the read still decodes a rotation (Android's 1), the write is refused
    panel_angle = 0;
    reconfigured(panel_id, kCGDisplaySetModeFlag, NULL);
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
    CHECK(gAgent.shown == 0 && audio_writes == safe_writes && audio_reads == safe_reads + 2 && audio_attempts == safe_attempts);
    panel_angle = 180;
    reconfigured(panel_id, kCGDisplaySetModeFlag, NULL);
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
    CHECK(gAgent.shown == 180 && audio_writes == safe_writes && audio_reads == safe_reads + 3 && audio_attempts == safe_attempts + 1);
    panel_angle = 270;
    reconfigured(panel_id, kCGDisplaySetModeFlag, NULL);
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
    CHECK(gAgent.shown == 270 && audio_writes == safe_writes && audio_reads == safe_reads + 4 && audio_attempts == safe_attempts + 2);
    audio_miplay = 33;
    audio_refuses = 1;
    panel_angle = 0;
    reconfigured(panel_id, kCGDisplaySetModeFlag, NULL);
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
    CHECK(gAgent.shown == 0 && audio_writes == safe_writes && audio_reads == safe_reads + 5 && audio_attempts == safe_attempts + 2);
    panel_angle = 180;
    reconfigured(panel_id, kCGDisplaySetModeFlag, NULL);
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
    CHECK(gAgent.shown == 180 && audio_writes == safe_writes && audio_reads == safe_reads + 6 && audio_attempts == safe_attempts + 3);
    audio_refuses = 0;
    panel_angle = 270;
    reconfigured(panel_id, kCGDisplaySetModeFlag, NULL);
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
    CHECK(gAgent.shown == 270 && audio_writes == safe_writes + 1 && audio_miplay == 49);
    audio_absent = 1;
    panel_angle = 0;
    reconfigured(panel_id, kCGDisplaySetModeFlag, NULL);
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
    CHECK(gAgent.shown == 0 && audio_writes == safe_writes + 1 && audio_reads == safe_reads + 8);
    panel_angle = 90;
    reconfigured(panel_id, kCGDisplaySetModeFlag, NULL);
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
    CHECK(gAgent.shown == 90 && audio_writes == safe_writes + 1 && audio_reads == safe_reads + 8);   // absent: latched too
    expect_policy_idle();

    gRunning = 0;
    CFRunLoopTimerInvalidate(gTimer);
    CFRelease(gTimer);
    gTimer = NULL;
    CFRelease(published_edge);
    CFRelease(cached_edge);
    puts("PASS daemon policy: preferences, four angles, edge bounce, cover recovery, display replacement, detach race, idle and "
         "the audio steering (rotation follows shown, idempotent, MIPLAY off/unusable/refused/absent fail-safes)");
}

static void test_stop_signal(int sig)
{
    struct sigaction previous, restored;
    dispatch_source_t source = watchSignal(sig, &previous);
    CHECK(source);
    CFRunLoopTimerRef timer = CFRunLoopTimerCreateWithHandler(NULL, CFAbsoluteTimeGetCurrent() + 0.05, 0, 0, 0,
        ^(CFRunLoopTimerRef timer) {
            (void)timer;
            CHECK(kill(getpid(), sig) == 0);
        });
    CHECK(timer);
    gRunning = 1;
    CFRunLoopAddTimer(CFRunLoopGetMain(), timer, kCFRunLoopDefaultMode);
    CHECK(CFRunLoopRunInMode(kCFRunLoopDefaultMode, 2, false) == kCFRunLoopRunStopped && !gRunning);
    unwatchSignal(source, sig, &previous);
    CHECK(sigaction(sig, NULL, &restored) == 0 && restored.sa_handler == previous.sa_handler);
    CFRunLoopTimerInvalidate(timer);
    CFRelease(timer);
}

int main(void)
{
    strcpy(merged, "piano-auto-rotate=0 piano-rotated=3 piano-rotate-test=1");
    expect_off();
    strcpy(merged, "piano-rotate=2 piano-rotate=0");
    expect_off();
    strcpy(merged, "piano-rotate=2junk");
    expect_off();
    strcpy(merged, "piano-rotate=99999999999999999999999999999");
    expect_off();

    // A full, near-limit line with the real keys after the legacy clip.
    for (unsigned i = 0; i < 3900; i += 10) memcpy(merged + i, "padding=1 ", 10);
    strcpy(merged + 3900, "piano-rotate=0\tpiano-rotate=2 piano-rotated=3 piano-rotate-map=0,270,180,90");
    readBootArgs();
    CHECK(bootNumber("piano-rotate", 0, 0, 3) == 2 && legacy_reads == 0);
    ParConfig config;
    configure(&config);
    CHECK(config.rot.degrees[PS_EDGE_LEFT] == 270 && config.rot.degrees[PS_EDGE_RIGHT] == 90);
    strcpy(merged + 3900, "piano-rotate=0 piano-rotate=1 piano-rotate-test=1");
    readBootArgs();
    configure(&config);
    CHECK(bootNumber("piano-rotate", 0, 0, 3) == 1 && gTestEdges && legacy_reads == 0);
    strcpy(merged + 3900, "piano-rotate=2 piano-rotate=0 piano-rotate-map=0,270,180,90junk");
    expect_off();
    configure(&config);
    CHECK(config.rot.degrees[PS_EDGE_LEFT] == 90 && config.rot.degrees[PS_EDGE_RIGHT] == 270);

    legacy = "piano-rotate";
    merged_error = ENOENT;
    readBootArgs();
    CHECK(bootNumber("piano-rotate", 0, 0, 3) == 1 && legacy_reads == 1);
    merged_error = EPERM;
    expect_off();
    CHECK(legacy_reads == 1);                  // a failing merged read cannot enable the agent via legacy args

    CHECK(panelDisplay() == 0);               // external-only configuration
    char why[100];
    CHECK(!applyRotation(panelDisplay(), 90, why, sizeof why) && strstr(why, "panel display is unavailable"));
    panel_online = 1;
    panel_mode = 2;                           // non-builtin 0x610/0x756e6b6e must not match
    CHECK(panelDisplay() == 0);
    panel_mode = 3;                           // ambiguous duplicate builtin 0x610/0x756e6b6e fails closed
    CHECK(panelDisplay() == 0);
    panel_mode = 1;                           // unique SkyLight builtin fallback 0x610/0x756e6b6e matches
    CHECK(panelDisplay() == 2);
    panel_mode = 4;                           // explicit 0x61a9/0x8750 takes precedence over builtin fallback
    CHECK(panelDisplay() == 2);
    panel_mode = 5;                           // duplicate explicit IDs are ambiguous too
    CHECK(panelDisplay() == 0);
    panel_mode = 0;
    CHECK(panelDisplay() == 2);
    panel_angle = -90;
    CHECK(degreesShown(panelDisplay()) == 270);
    panel_angle = 360;
    CHECK(degreesShown(panelDisplay()) == 0);
    panel_angle = 45;
    CHECK(degreesShown(panelDisplay()) == -1);
    panel_angle = NAN;
    CHECK(degreesShown(panelDisplay()) == -1);
    gDisplayOverride = 1;
    CHECK(panelDisplay() == 1);
    printf("PASS daemon: default-off before backend setup, exact late arguments, legacy fallback, panel selection and read-back\n");
    test_agent();
    test_stop_signal(SIGTERM);
    test_stop_signal(SIGINT);
    printf("PASS daemon signals: clean run-loop stop and restored dispositions (%u total daemon checks)\n", checks);
    return 0;
}
