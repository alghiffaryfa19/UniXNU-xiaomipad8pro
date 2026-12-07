// Shared by the device frontend and its two Rust policy consumers.
#pragma once
#import <Foundation/Foundation.h>

struct NAMRuntimeOptions {
    bool fetchOnly, libraryDescriptor, glCoreIR, glAirPrefix;
};

static const NAMRuntimeOptions &namRuntimeOptions() {
    static const NAMRuntimeOptions options = [] {
        NSArray *keys = @[@"NAM_PERF7_RASTER_ORDER_FETCH_ONLY", @"NAM_DEVICE_LIBRARY_DESCRIPTOR",
                          @"NAM_GL_COREIR", @"NAM_GL_AIR_PREFIX"];
        // Machine-wide global preferences are also available to sandboxed system clients.
        NSDictionary *machine = CFBridgingRelease(CFPreferencesCopyMultiple(
            (__bridge CFArrayRef)keys, kCFPreferencesAnyApplication,
            kCFPreferencesAnyUser, kCFPreferencesAnyHost));
        auto enabled = [&](NSString *key, bool fallback, bool descriptor = false) -> bool {
            if (const char *value = getenv(key.UTF8String))
                return descriptor ? [@(value) boolValue] : strcmp(value, "0") != 0;
            NSNumber *value = machine[key];
            if (value && CFGetTypeID((__bridge CFTypeRef)value) == CFBooleanGetTypeID())
                return value.boolValue;
            if (descriptor) {
                id preference = [[NSUserDefaults standardUserDefaults] objectForKey:key];
                if (preference) return [preference boolValue];
            }
            return fallback;
        };
        return NAMRuntimeOptions{enabled(keys[0], true), enabled(keys[1], true, true),
                                 enabled(keys[2], true), enabled(keys[3], true)};
    }();
    return options;
}
