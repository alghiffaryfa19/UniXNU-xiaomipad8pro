/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Leo Zhang.
 * piano-audio-route: list CoreAudio devices and make a Bluetooth device the default output or input (the bt-audio1 test
 * sequence). Needs no TCC grant: default-device selection is a HAL property write. Prints device IDs,
 * transport, channels and rate only (a Bluetooth device's UID and name carry the peer's address and name; neither is printed).
 *   piano-audio-route --list
 *   piano-audio-route --bt output|input|both [WAIT_SECONDS]   first Bluetooth device with that direction (waits up to 0..60 s)
 *   piano-audio-route --set output|input DEVICE_ID
 * Exit: 0 done, 2 usage, 3 no such device (within the wait), 4 the HAL refused the write. */
#include <CoreAudio/CoreAudio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "../audio-cli.h"

static OSStatus get(AudioObjectID id, AudioObjectPropertySelector key, AudioObjectPropertyScope scope, UInt32 *size, void *out)
{
    const AudioObjectPropertyAddress a = {key, scope, kAudioObjectPropertyElementMain};
    return AudioObjectGetPropertyData(id, &a, 0, NULL, size, out);
}
static UInt32 u32(AudioObjectID id, AudioObjectPropertySelector key, AudioObjectPropertyScope scope)
{
    UInt32 v = 0, n = sizeof v;
    return get(id, key, scope, &n, &v) ? 0 : v;
}
static UInt32 channels(AudioDeviceID id, AudioObjectPropertyScope scope)
{
    const AudioObjectPropertyAddress a = {kAudioDevicePropertyStreamConfiguration, scope, kAudioObjectPropertyElementMain};
    UInt32 n = 0, total = 0;
    if (AudioObjectGetPropertyDataSize(id, &a, 0, NULL, &n) || n < sizeof(AudioBufferList)) return 0;
    AudioBufferList *list = calloc(1, n);
    if (list && !AudioObjectGetPropertyData(id, &a, 0, NULL, &n, list))
        for (UInt32 i = 0; i < list->mNumberBuffers; ++i) total += list->mBuffers[i].mNumberChannels;
    free(list);
    return total;
}
static UInt32 devices(AudioDeviceID *out, UInt32 cap)
{
    const AudioObjectPropertyAddress a = {kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    UInt32 n = cap * sizeof *out;
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, &n, out)) return 0;
    return n / sizeof *out;
}
static int bluetooth(UInt32 transport)
{
    return transport == kAudioDeviceTransportTypeBluetooth || transport == kAudioDeviceTransportTypeBluetoothLE;
}
static void fourcc(UInt32 v, char out[5])
{
    for (int i = 0; i < 4; ++i) {
        const unsigned c = (v >> (24 - 8 * i)) & 255;
        out[i] = c >= 32 && c <= 126 ? (char)c : '.';
    }
    out[4] = 0;
}
static AudioDeviceID defaultDevice(AudioObjectPropertySelector key)
{
    return u32(kAudioObjectSystemObject, key, kAudioObjectPropertyScopeGlobal);
}
static int list(void)
{
    AudioDeviceID ids[64];
    const UInt32 n = devices(ids, 64);
    const AudioDeviceID out = defaultDevice(kAudioHardwarePropertyDefaultOutputDevice),
                        in = defaultDevice(kAudioHardwarePropertyDefaultInputDevice);
    for (UInt32 i = 0; i < n; ++i) {
        char t[5];
        const UInt32 transport = u32(ids[i], kAudioDevicePropertyTransportType, kAudioObjectPropertyScopeGlobal);
        Float64 rate = 0;
        UInt32 size = sizeof rate;
        (void)get(ids[i], kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, &size, &rate);
        fourcc(transport, t);
        printf("piano-audio-route device: id=%u transport=%s bluetooth=%d out_ch=%u in_ch=%u rate=%.0f default_out=%d default_in=%d "
               "alive=%u\n", (unsigned)ids[i], t, bluetooth(transport), (unsigned)channels(ids[i], kAudioObjectPropertyScopeOutput),
               (unsigned)channels(ids[i], kAudioObjectPropertyScopeInput), rate, ids[i] == out, ids[i] == in,
               (unsigned)u32(ids[i], kAudioDevicePropertyDeviceIsAlive, kAudioObjectPropertyScopeGlobal));
    }
    printf("piano-audio-route list: complete=1 devices=%u default_out=%u default_in=%u\n", (unsigned)n, (unsigned)out, (unsigned)in);
    return 0;
}
static int setDefault(int input, AudioDeviceID id)
{
    const AudioObjectPropertyAddress a = {input ? kAudioHardwarePropertyDefaultInputDevice : kAudioHardwarePropertyDefaultOutputDevice,
                                          kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    OSStatus rc = AudioObjectSetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, sizeof id, &id);
    if (!rc && !input) {   // system sounds follow too (say and alerts)
        const AudioObjectPropertyAddress s = {kAudioHardwarePropertyDefaultSystemOutputDevice, kAudioObjectPropertyScopeGlobal,
                                              kAudioObjectPropertyElementMain};
        (void)AudioObjectSetPropertyData(kAudioObjectSystemObject, &s, 0, NULL, sizeof id, &id);
    }
    const AudioDeviceID now = defaultDevice(a.mSelector);
    printf("piano-audio-route set: %s=%u status=%d now=%u\n", input ? "input" : "output", (unsigned)id, (int)rc, (unsigned)now);
    return rc || now != id ? 4 : 0;
}
/* The Bluetooth device with the most channels in that direction, then the highest rate: for output that is the A2DP device
 * (2 ch, 44.1/48 kHz), never the hands-free one (1 ch, 8/16 kHz), whose selection would open a SCO call (a2dp1-1116). */
static AudioDeviceID findBluetooth(int input)
{
    AudioDeviceID ids[64], best = 0;
    UInt32 bestCh = 0;
    Float64 bestRate = 0;
    const UInt32 n = devices(ids, 64);
    for (UInt32 i = 0; i < n; ++i) {
        if (!bluetooth(u32(ids[i], kAudioDevicePropertyTransportType, kAudioObjectPropertyScopeGlobal))) continue;
        const UInt32 ch = channels(ids[i], input ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput);
        Float64 rate = 0;
        UInt32 size = sizeof rate;
        (void)get(ids[i], kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, &size, &rate);
        if (ch && (ch > bestCh || (ch == bestCh && rate > bestRate))) {
            best = ids[i];
            bestCh = ch;
            bestRate = rate;
        }
    }
    if (best) printf("piano-audio-route bt: %s candidate=%u ch=%u rate=%.0f\n", input ? "input" : "output", (unsigned)best,
                     (unsigned)bestCh, bestRate);
    return best;
}
int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc == 2 && !strcmp(argv[1], "--list")) return list();
    if ((argc == 3 || argc == 4) && !strcmp(argv[1], "--bt")) {
        const int out = !strcmp(argv[2], "output") || !strcmp(argv[2], "both"), in = !strcmp(argv[2], "input") || !strcmp(argv[2], "both");
        long wait = 0;
        if ((!out && !in) || (argc == 4 && !audio_parse_long(argv[3], 0, 60, &wait))) goto usage;
        int rc = 0;
        for (int pass = 0; pass < 2; ++pass) {
            const int input = pass == 1;
            if (input ? !in : !out) continue;
            AudioDeviceID id = 0;
            for (long t = 0; !(id = findBluetooth(input)) && t < wait * 10; ++t) usleep(100000);
            if (!id) {
                printf("piano-audio-route bt: %s=none waited_s=%ld\n", input ? "input" : "output", wait);
                rc = 3;
                continue;
            }
            const int r = setDefault(input, id);
            if (r) rc = r;
        }
        return rc;
    }
    if (argc == 4 && !strcmp(argv[1], "--set") && (!strcmp(argv[2], "output") || !strcmp(argv[2], "input"))) {
        long id = 0;
        if (!audio_parse_long(argv[3], 1, 0x7fffffff, &id)) goto usage;
        return setDefault(!strcmp(argv[2], "input"), (AudioDeviceID)id);
    }
usage:
    fprintf(stderr, "usage: piano-audio-route --list | --bt output|input|both [WAIT_SECONDS 0..60] | --set output|input DEVICE_ID\n");
    return 2;
}
