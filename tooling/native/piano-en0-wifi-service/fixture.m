// SPDX-License-Identifier: BSD-2-Clause-Patent
// Test executable only. Even as root, every SC session (including commit and
// apply notifications) names the caller's absolute synthetic preferences file.
#import <Foundation/Foundation.h>
#import <SystemConfiguration/SystemConfiguration.h>
#import <sys/file.h>
#import <unistd.h>

static NSString *fixture;
static int directoryFD;
static NSString *setting(NSString *key) { return NSProcessInfo.processInfo.environment[key]; }
static NSString *bootargs(void) { return setting(@"TEST_BOOTARGS"); }
static int nativeBootState(void) {
    NSString *value = setting(@"TEST_NATIVE_BOOT");
    return value ? value.intValue : -1;
}
static BOOL wifiOwnsEn0(void) {
    static NSInteger probes = 0;
    NSInteger hold = setting(@"TEST_PLACEHOLDER_PROBES").integerValue;
    ++probes;
    return hold < 0 ? probes == 1 : probes > hold;
}
static void trace(const char *call) {
    FILE *f = fopen([[fixture stringByAppendingPathComponent:@"calls"] fileSystemRepresentation], "a");
    assert(f);
    fprintf(f, "%s\n", call);
    fclose(f);
}
static Boolean fixtureLock(SCPreferencesRef prefs, Boolean wait) {
    if (geteuid() == 0) return SCPreferencesLock(prefs, wait);
    return flock(directoryFD, LOCK_EX | LOCK_NB) == 0;
}
static Boolean fixtureUnlock(SCPreferencesRef prefs) {
    Boolean ok = geteuid() == 0 ? SCPreferencesUnlock(prefs) : flock(directoryFD, LOCK_UN) == 0;
    if (ok) [NSData.data writeToFile:[fixture stringByAppendingPathComponent:@"polled"] atomically:YES];
    return ok;
}
static Boolean fixtureCommit(SCPreferencesRef prefs) {
    trace("commit");
    if (geteuid() == 0) return SCPreferencesCommitChanges(prefs);
    // macOS restricts commit to root even for a user-owned absolute path.
    // For ordinary CI, export the actual mutated SC session to the fixture.
    NSArray *keys = CFBridgingRelease(SCPreferencesCopyKeyList(prefs));
    NSMutableDictionary *values = [NSMutableDictionary dictionary];
    for (NSString *key in keys)
        values[key] = (__bridge id)SCPreferencesGetValue(prefs, (__bridge CFStringRef)key);
    NSData *data = [NSPropertyListSerialization dataWithPropertyList:values format:NSPropertyListXMLFormat_v1_0
                                                             options:0 error:nil];
    return [data writeToFile:[fixture stringByAppendingPathComponent:@"preferences.plist"] atomically:YES];
}
static Boolean fixtureApply(SCPreferencesRef prefs) {
    trace("apply");
    if (setting(@"TEST_APPLY_FAILURE")) return FALSE;
    if (geteuid() == 0) return SCPreferencesApplyChanges(prefs);
    return TRUE;
}
#define SCPreferencesLock fixtureLock
#define SCPreferencesUnlock fixtureUnlock
#define SCPreferencesCommitChanges fixtureCommit
#define SCPreferencesApplyChanges fixtureApply
#define PIANO_FIXTURE 1
#import "piano-en0-wifi-service.m"

int main(int argc, char **argv) {
    @autoreleasepool {
        fixture = setting(@"EN0_FIXTURE");
        if (!fixture.isAbsolutePath) return 2;
        directoryFD = open(fixture.fileSystemRepresentation, O_RDONLY|O_DIRECTORY);
        if (directoryFD < 0) return 2;
        prefsFile = child(fixture, @"preferences.plist");
        backupBase = child(fixture, @"piano/live-backups/en0-wifi-service");
        logFile = child(fixture, @"decision.log");
        return command(argc, argv, (__bridge CFStringRef)prefsFile, setting(@"TEST_TIMEOUT").doubleValue);
    }
}
