// piano-micmode: read and set macOS's per-app microphone mode (Control Center "Mic Mode": Standard, Wide Spectrum,
// Voice Isolation) on the tablet, without the Control Center menu.
//
// macOS 26/27 offers Voice Isolation to any app that records, not only to voice-processing (VPIO) apps: the HAL client
// library in the recording process publishes the app's supported modes and, when the app's mode is Voice Isolation, asks
// every input device for the hosted voice-isolation DSP (a CPU neural network run by coreaudiod's DSP host). Control Center
// lists the app's modes and writes the chosen one into the per-app preference. This tool calls the same AVFCapture
// functions Control Center calls, so a test (or the owner) can choose Voice Isolation for an app and read back what the
// system decided: supported modes, chosen mode, active mode, whether Control Center would show the module.
//
// Usage:
//   piano-micmode status BUNDLE-ID...          one "micmode:" line per item (machine-readable key=value)
//   piano-micmode set BUNDLE-ID standard|wide|vi   choose the mode for that app, then read it back (rc=-2 refused: the mode
//                                              is not in the app's supported list, e.g. the app is not recording now)
//   piano-micmode env                          gates that do not depend on an app (MobileGestalt, feature flags, CPU)
//
// Private symbols are resolved at run time with dlsym; a missing symbol is reported as "missing", never a crash.
// Exit status: 0 when every requested call resolved (whatever it answered), 2 for usage errors, 3 when a symbol is missing.

#import <AVFoundation/AVFoundation.h>
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>

typedef NSArray *(*fn_array_for_bundle)(NSString *);
typedef NSInteger (*fn_int_for_bundle)(NSString *);
typedef BOOL (*fn_bool_for_bundle)(NSString *);
typedef BOOL (*fn_set_mode)(NSInteger, NSString *);
typedef Boolean (*fn_mg_bool)(CFStringRef);
typedef bool (*fn_feature)(const char *, const char *);

static void *g_avf, *g_mg;
static int g_missing;

static void *sym(void *lib, const char *name) {
    void *p = lib ? dlsym(lib, name) : NULL;
    if (!p) p = dlsym(RTLD_DEFAULT, name);
    if (!p) g_missing = 1;
    return p;
}

static void open_libs(void) {
    g_avf = dlopen("/System/Library/PrivateFrameworks/AVFCapture.framework/AVFCapture", RTLD_NOW);
    if (!g_avf) g_avf = dlopen("/System/Library/PrivateFrameworks/AVFCapture.framework/Versions/A/AVFCapture", RTLD_NOW);
    g_mg = dlopen("/usr/lib/libMobileGestalt.dylib", RTLD_NOW);
    printf("micmode: libs avfcapture=%s mobilegestalt=%s\n", g_avf ? "ok" : "missing", g_mg ? "ok" : "missing");
}

static const char *mode_name(NSInteger m) {
    switch (m) {
    case 0: return "standard";
    case 1: return "wide";
    case 2: return "vi";
    default: return "other";
    }
}

static NSString *modes_text(NSArray *a) {
    if (!a) return @"nil";
    NSMutableArray *out = [NSMutableArray array];
    for (id v in a) {
        if ([v respondsToSelector:@selector(integerValue)]) [out addObject:[NSString stringWithFormat:@"%ld", (long)[v integerValue]]];
        else [out addObject:@"?"];
    }
    return [NSString stringWithFormat:@"[%@]", [out componentsJoinedByString:@","]];
}

static long sysctl_long(const char *name) {
    long long v = 0;
    size_t n = sizeof v;
    if (sysctlbyname(name, &v, &n, NULL, 0) != 0) return -1;
    if (n == 4) return (long)(int)v;
    return (long)v;
}

static void env_line(void) {
    fn_mg_bool mg = (fn_mg_bool)sym(g_mg, "MGGetBoolAnswer");
    int adv = -1;
    if (mg) adv = mg(CFSTR("DeviceSupportsAdvancedVoiceProcessorChatFlavor")) ? 1 : 0;
    fn_feature fe = (fn_feature)dlsym(RTLD_DEFAULT, "_os_feature_enabled_impl");
    int ff_vp = -1, ff_hal = -1;
    if (fe) {
        ff_vp = fe("AudioDSP", "voice_isolation") ? 1 : 0;
        ff_hal = fe("VirtualAudio", "voiceisolation_all_apps") ? 1 : 0;
    }
    printf("micmode: env mg_advanced_chat_flavor=%d feature_audiodsp_voice_isolation=%d feature_virtualaudio_vi_all_apps=%d "
           "cpufamily=0x%lx cpusubfamily=%ld sme=%ld sme2=%ld\n",
           adv, ff_vp, ff_hal, (unsigned long)sysctl_long("hw.cpufamily"), sysctl_long("hw.cpusubfamily"),
           sysctl_long("hw.optional.arm.FEAT_SME"), sysctl_long("hw.optional.arm.FEAT_SME2"));
    NSInteger pref = -1, act = -1;
    if (@available(macOS 12.0, *)) {
        pref = (NSInteger)AVCaptureDevice.preferredMicrophoneMode;
        act = (NSInteger)AVCaptureDevice.activeMicrophoneMode;
    }
    printf("micmode: avcapture-self preferred=%ld active=%ld\n", (long)pref, (long)act);
}

static void status_line(NSString *bundle) {
    fn_array_for_bundle sup = (fn_array_for_bundle)sym(g_avf, "AVControlCenterMicrophoneModesModuleGetSupportedMicrophoneModesForBundleID");
    fn_array_for_bundle hid = (fn_array_for_bundle)sym(g_avf, "AVControlCenterMicrophoneModesModuleGetHiddenMicrophoneModesForBundleID");
    fn_int_for_bundle get = (fn_int_for_bundle)sym(g_avf, "AVControlCenterMicrophoneModesModuleGetMicrophoneModeForBundleID");
    fn_int_for_bundle act = (fn_int_for_bundle)sym(g_avf, "AVControlCenterMicrophoneModesModuleGetActiveMicrophoneModeForBundleID");
    fn_bool_for_bundle byp = (fn_bool_for_bundle)sym(g_avf, "AVControlCenterMicrophoneModesModuleIsVoiceProcessingBypassedForBundleID");
    fn_bool_for_bundle shown = (fn_bool_for_bundle)sym(g_avf, "AVControlCenterMicrophoneModuleShouldBeShownForBundleID");
    fn_bool_for_bundle modes_shown = (fn_bool_for_bundle)sym(g_avf, "AVControlCenterMicrophoneModuleMicrophoneModesShouldBeShownForBundleID");
    fn_bool_for_bundle any_shown = (fn_bool_for_bundle)sym(g_avf, "AVControlCenterModulesShouldBeShownForBundleID");
    NSString *s = sup ? modes_text(sup(bundle)) : @"missing";
    NSString *h = hid ? modes_text(hid(bundle)) : @"missing";
    long mode = get ? (long)get(bundle) : -9;
    long active = act ? (long)act(bundle) : -9;
    printf("micmode: status bundle=%s supported=%s hidden=%s mode=%ld(%s) active=%ld(%s) bypassed=%d module_shown=%d "
           "modes_shown=%d modules_shown=%d\n",
           bundle.UTF8String, s.UTF8String, h.UTF8String, mode, mode_name(mode), active, mode_name(active),
           byp ? (int)byp(bundle) : -1, shown ? (int)shown(bundle) : -1, modes_shown ? (int)modes_shown(bundle) : -1,
           any_shown ? (int)any_shown(bundle) : -1);
}

static int set_mode(NSString *bundle, const char *word) {
    NSInteger m;
    if (!strcmp(word, "standard")) m = 0;
    else if (!strcmp(word, "wide")) m = 1;
    else if (!strcmp(word, "vi")) m = 2;
    else { fprintf(stderr, "piano-micmode: mode must be standard, wide or vi\n"); return 2; }
    fn_set_mode set = (fn_set_mode)sym(g_avf, "AVControlCenterMicrophoneModesModuleSetMicrophoneModeForBundleID");
    fn_int_for_bundle get = (fn_int_for_bundle)sym(g_avf, "AVControlCenterMicrophoneModesModuleGetMicrophoneModeForBundleID");
    // AVFCapture throws (NSInvalidArgumentException) when the mode is not in the app's supported list: the HAL publishes that
    // list only while the app records (and the app has the microphone), so a refusal is an answer, not a tool failure.
    int rc = -1;
    NSString *why = @"";
    if (set) {
        @try {
            rc = (int)set(m, bundle);
        } @catch (NSException *e) {
            rc = -2;
            why = [NSString stringWithFormat:@" refused=%@", e.name];
        }
    }
    // The preference write and its notification are asynchronous to readers in other processes; give it a moment.
    [NSThread sleepForTimeInterval:0.3];
    long back = get ? (long)get(bundle) : -9;
    printf("micmode: set bundle=%s want=%ld(%s) rc=%d readback=%ld(%s) %s%s\n", bundle.UTF8String, (long)m, mode_name(m), rc, back,
           mode_name(back), back == m ? "MATCH" : "DIFFERS", why.UTF8String);
    return 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0);
        if (argc < 2) {
            fprintf(stderr, "usage: piano-micmode status BUNDLE...|set BUNDLE standard|wide|vi|env\n");
            return 2;
        }
        open_libs();
        int rc = 0;
        if (!strcmp(argv[1], "env")) {
            env_line();
        } else if (!strcmp(argv[1], "status") && argc >= 3) {
            for (int i = 2; i < argc; i++) status_line([NSString stringWithUTF8String:argv[i]]);
        } else if (!strcmp(argv[1], "set") && argc == 4) {
            rc = set_mode([NSString stringWithUTF8String:argv[2]], argv[3]);
            if (rc == 0) status_line([NSString stringWithUTF8String:argv[2]]);
        } else {
            fprintf(stderr, "usage: piano-micmode status BUNDLE...|set BUNDLE standard|wide|vi|env\n");
            return 2;
        }
        printf("micmode: done missing=%d\n", g_missing);
        if (rc) return rc;
        return g_missing ? 3 : 0;
    }
}
