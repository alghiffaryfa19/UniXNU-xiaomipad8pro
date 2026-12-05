// SPDX-License-Identifier: BSD-2-Clause-Patent
#import <Foundation/Foundation.h>
#import <SystemConfiguration/SystemConfiguration.h>
#import <IOKit/IOBSD.h>
#import <IOKit/IOKitLib.h>
#import <CommonCrypto/CommonDigest.h>
#import <os/log.h>
#import <fcntl.h>
#import <sys/stat.h>
#import <sys/sysctl.h>
#import <time.h>
#import <unistd.h>

static NSString *const name = @"piano-en0-wifi-service";
static NSString *prefsFile = @"/Library/Preferences/SystemConfiguration/preferences.plist";
static NSString *backupBase = @"/private/var/piano/live-backups/en0-wifi-service";
static NSString *logFile = @"/private/var/log/piano-en0-wifi-service.log";

static void require(BOOL ok, NSString *reason) {
    if (!ok) @throw [NSException exceptionWithName:@"RepairError" reason:reason userInfo:nil];
}

static void checkSC(Boolean ok, NSString *operation) {
    if (!ok) require(NO, [NSString stringWithFormat:@"%@ failed (SC error %d)", operation, SCError()]);
}

static NSString *child(NSString *dir, NSString *file) {
    return [dir stringByAppendingPathComponent:file];
}

static BOOL dict(id value) {
    return [value isKindOfClass:NSDictionary.class];
}

static BOOL component(id value) {
    return [value isKindOfClass:NSString.class] && [value length] &&
           [value rangeOfString:@"/"].location == NSNotFound &&
           ![value isEqual:@"."] && ![value isEqual:@".."];
}

// Never traverse a preferences link while editing a dictionary. The sole link
// we need (current-set membership) is checked explicitly below.
static NSDictionary *branch(NSDictionary *parent, NSString *key) {
    id value = parent[key];
    require(!value || (dict(value) && !value[@"__LINK__"]), @"refused malformed preferences branch");
    return value;
}

static NSString *currentSet(NSDictionary *tree) {
    NSString *path = tree[@"CurrentSet"];
    if (!path) return nil;
    require([path isKindOfClass:NSString.class] && [path hasPrefix:@"/Sets/"] &&
            component([path substringFromIndex:6]), @"refused malformed CurrentSet");
    return [path substringFromIndex:6];
}

// A missing service or membership can be transient while configd is naming en0.
static NSString *serviceID(NSDictionary *tree, NSString *setID) {
    NSDictionary *services = branch(tree, @"NetworkServices");
    NSString *found = nil;
    for (NSString *key in services) {
        NSDictionary *service = branch(services, key);
        if (![branch(service, @"Interface")[@"DeviceName"] isEqual:@"en0"]) continue;
        require(!found && component(key), @"refused ambiguous en0 services");
        found = key;
    }
    if (!setID || !found) return nil;
    NSDictionary *set = branch(branch(tree, @"Sets"), setID);
    NSDictionary *links = branch(branch(set, @"Network"), @"Service");
    NSString *target = [@"/NetworkServices/" stringByAppendingString:found];
    for (NSString *key in links) {
        id link = links[key];
        require(dict(link) && [link[@"__LINK__"] isEqual:
                [@"/NetworkServices/" stringByAppendingString:key]] && services[key],
                @"refused unexpected current-set service link");
        if (![key isEqual:found])
            require(![services[key][@"UserDefinedName"] isEqual:@"Wi-Fi"],
                    @"refused another Wi-Fi service in the current set");
    }
    return [links[found][@"__LINK__"] isEqual:target] ? found : nil;
}

static NSArray *joinPath(NSString *setID) {
    return @[@"Sets", setID, @"Network", @"Interface", @"en0", @"AirPort", @"JoinMode"];
}

static id leaf(NSDictionary *tree, NSArray *path) {
    for (NSUInteger i = 0; i + 1 < path.count; i++) tree = branch(tree, path[i]);
    return tree[path.lastObject];
}

static BOOL same(id a, id b) { return a == b || [a isEqual:b]; }

static id joinMode(NSDictionary *tree, NSArray *path) {
    id mode = leaf(tree, path);
    require(!mode || [mode isEqual:@"Automatic"], @"refused existing en0 join policy");
    return mode;
}

// Number of existing path components, including the leaf if present.
static NSUInteger existingDepth(NSDictionary *tree, NSArray *path) {
    NSUInteger depth = 0;
    for (NSString *key in path) {
        if (!tree[key]) break;
        if (++depth < path.count) tree = branch(tree, key);
    }
    return depth;
}

// Build copies along just the edited path. During revert, prune only empty
// containers that this transaction created. Retain any new siblings.
static NSDictionary *put(NSDictionary *tree, NSArray *path, NSUInteger i, id value, NSUInteger keepDepth) {
    NSMutableDictionary *copy = tree ? [tree mutableCopy] : [NSMutableDictionary dictionary];
    NSString *key = path[i];
    if (i + 1 == path.count) {
        copy[key] = value;
    } else {
        NSDictionary *sub = put(branch(tree, key), path, i + 1, value, keepDepth);
        copy[key] = sub.count || i < keepDepth ? sub : nil;
    }
    return copy;
}

static BOOL wifiLabels(NSDictionary *tree, NSString *sid) {
    NSDictionary *service = tree[@"NetworkServices"][sid];
    NSDictionary *interface = service[@"Interface"];
    require([interface[@"Type"] isEqual:@"Ethernet"], @"refused unexpected en0 interface type");
    if ([interface[@"Hardware"] isEqual:@"AirPort"] &&
        [interface[@"UserDefinedName"] isEqual:@"Wi-Fi"] &&
        [service[@"UserDefinedName"] isEqual:@"Wi-Fi"]) return YES;
    require([interface[@"Hardware"] isEqual:@"Ethernet"] &&
            [interface[@"UserDefinedName"] isEqual:@"Ethernet"] &&
            [service[@"UserDefinedName"] isEqual:@"Ethernet"], @"refused unexpected en0 service hardware or name");
    return NO;
}

static NSDictionary *retype(NSDictionary *tree, NSString *sid, NSArray *join, NSUInteger priorDepth, BOOL revert) {
    NSArray *path = @[@"NetworkServices", sid];
    NSArray *interface = [path arrayByAddingObject:@"Interface"];
    NSString *display = revert ? @"Ethernet" : @"Wi-Fi";
    tree = put(tree, [interface arrayByAddingObject:@"Hardware"], 0, revert ? @"Ethernet" : @"AirPort", 0);
    tree = put(tree, [interface arrayByAddingObject:@"UserDefinedName"], 0, display, 0);
    tree = put(tree, [path arrayByAddingObject:@"UserDefinedName"], 0, display, 0);
    id mode = !revert || priorDepth == join.count ? @"Automatic" : nil;
    return same(leaf(tree, join), mode) ? tree : put(tree, join, 0, mode, priorDepth);
}

static NSString *checksum(NSData *data) {
    require(data && data.length <= UINT32_MAX, @"could not read preferences backup");
    unsigned char bytes[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(data.bytes, (CC_LONG)data.length, bytes);
    NSMutableString *hex = [NSMutableString string];
    for (size_t i = 0; i < sizeof(bytes); i++) [hex appendFormat:@"%02x", bytes[i]];
    return hex;
}

static void privateDirectory(NSString *dir, BOOL create) {
    const char *path = dir.fileSystemRepresentation;
    if (create) require(mkdir(path, 0700) == 0 || errno == EEXIST, @"could not create backup directory");
    struct stat info;
    require(lstat(path, &info) == 0 && S_ISDIR(info.st_mode) && info.st_uid == geteuid() &&
            !(info.st_mode & 0022), @"missing or unsafe backup directory");
}

static NSDictionary *readReceipt(void) {
    NSString *parent = backupBase.stringByDeletingLastPathComponent;
    struct stat info;
    for (NSString *dir in @[parent.stringByDeletingLastPathComponent, parent, backupBase]) {
        if (lstat(dir.fileSystemRepresentation, &info) != 0 && errno == ENOENT) return nil;
        privateDirectory(dir, NO);
    }
    NSString *path = child(backupBase, @"transaction.plist");
    if (lstat(path.fileSystemRepresentation, &info) != 0) {
        require(errno == ENOENT, @"could not inspect repair receipt");
        return nil;
    }
    require(S_ISREG(info.st_mode) && info.st_uid == geteuid() && !(info.st_mode & 0077),
            @"unsafe repair receipt");
    NSDictionary *receipt = [NSDictionary dictionaryWithContentsOfURL:[NSURL fileURLWithPath:path] error:nil];
    require([receipt[@"id"] isKindOfClass:NSString.class] && [[NSUUID alloc] initWithUUIDString:receipt[@"id"]] &&
            [receipt[@"state"] isKindOfClass:NSString.class] &&
            [@[@"applying", @"applied", @"reverting", @"reverted"] containsObject:receipt[@"state"]],
            @"invalid repair receipt");
    return receipt;
}

static void syncPath(NSString *path) {
    int fd = open(path.fileSystemRepresentation, O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    BOOL ok = fd >= 0 && fsync(fd) == 0;
    if (fd >= 0) close(fd);
    require(ok, @"could not sync repair backup or receipt");
}

static void saveReceipt(NSDictionary *receipt, NSString *state) {
    NSMutableDictionary *record = [receipt mutableCopy];
    record[@"state"] = state;
    NSData *data = [NSPropertyListSerialization dataWithPropertyList:record format:NSPropertyListXMLFormat_v1_0
                                                             options:0 error:nil];
    NSString *path = child(backupBase, @"transaction.plist");
    require([data writeToFile:path options:NSDataWritingAtomic error:nil], @"could not publish repair receipt");
    syncPath(path);
    syncPath(backupBase);
}

static NSString *snapshotDir(NSDictionary *receipt) {
    return child(backupBase, receipt[@"id"]);
}

static NSDictionary *savedTree(NSDictionary *receipt) {
    NSString *snap = snapshotDir(receipt);
    privateDirectory(snap, NO);
    NSData *data = [NSData dataWithContentsOfFile:child(snap, @"preferences.plist")];
    require([checksum(data) isEqual:receipt[@"sha256"]], @"preferences backup digest mismatch");
    id tree = [NSPropertyListSerialization propertyListWithData:data options:0 format:NULL error:nil];
    require(dict(tree), @"invalid preferences backup");
    return tree;
}

static NSDictionary *snapshot(NSDictionary *tree, NSUInteger joinDepth) {
    // These Data directories can precede the boot installer on a fresh unit.
    privateDirectory(backupBase.stringByDeletingLastPathComponent.stringByDeletingLastPathComponent, YES);
    privateDirectory(backupBase.stringByDeletingLastPathComponent, YES);
    privateDirectory(backupBase, YES);
    NSString *uuid = NSUUID.UUID.UUIDString;
    NSString *snap = child(backupBase, uuid);
    require(mkdir(snap.fileSystemRepresentation, 0700) == 0, @"could not allocate backup");
    NSData *bytes = [NSData dataWithContentsOfFile:prefsFile];
    NSDictionary *receipt = @{@"id": uuid, @"sha256": checksum(bytes), @"networkJoinDepth": @(joinDepth)};
    require([bytes writeToFile:child(snap, @"preferences.plist") options:NSDataWritingWithoutOverwriting error:nil],
            @"could not save preferences backup");
    syncPath(child(snap, @"preferences.plist"));
    syncPath(snap);
    NSDictionary *saved = savedTree(receipt);
    for (NSString *key in tree)
        require([saved[key] isEqual:tree[key]], @"backup does not match locked preferences");
    saveReceipt(receipt, @"applying");
    return receipt;
}

static BOOL nativeBoot(NSString *args, int effective) {
    NSArray *words = [args componentsSeparatedByCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
    return ![words containsObject:@"piano-wifi-en0=0"] &&
           (effective < 0 ? [words containsObject:@"piano-wifi-native-boot=1"] : effective == 1);
}

#ifndef PIANO_FIXTURE
static int nativeBootState(void) {
    int value;
    size_t size = sizeof(value);
    if (sysctlbyname("machdep.piano_wifi_native_boot", &value, &size, NULL, 0) != 0 || size != sizeof(value))
        return -1;
    return value == 0 || value == 1 ? value : -1;
}

static NSString *bootargs(void) {
    char buf[4096] = {0};
    size_t size = sizeof(buf);
    if (sysctlbyname("kern.piano_bootargs", buf, &size, NULL, 0) != 0) {
        size = sizeof(buf);
        require(sysctlbyname("kern.bootargs", buf, &size, NULL, 0) == 0, @"could not read boot arguments");
    }
    return [NSString stringWithUTF8String:buf];
}

static BOOL wifiOwnsEn0(void) {
    io_service_t device = IOServiceGetMatchingService(kIOMainPortDefault,
                              IOBSDNameMatching(kIOMainPortDefault, 0, "en0"));
    if (!device) return NO;
    io_registry_entry_t parent = IO_OBJECT_NULL;
    BOOL ready = IOObjectConformsTo(device, "IONetworkInterface") &&
                 IORegistryEntryGetParentEntry(device, kIOServicePlane, &parent) == KERN_SUCCESS &&
                 IOObjectConformsTo(parent, "IO80211Controller");
    if (parent) IOObjectRelease(parent);
    IOObjectRelease(device);
    return ready;
}

#endif

static NSDictionary *readTree(SCPreferencesRef prefs) {
    NSMutableDictionary *tree = [NSMutableDictionary dictionary];
    for (NSString *key in @[@"CurrentSet", @"Sets", @"NetworkServices"])
        tree[key] = (__bridge id)SCPreferencesGetValue(prefs, (__bridge CFStringRef)key);
    return tree;
}

static void store(SCPreferencesRef prefs, NSDictionary *old, NSDictionary *next) {
    for (NSString *key in @[@"Sets", @"NetworkServices"]) {
        if (![old[key] isEqual:next[key]])
            checkSC(SCPreferencesSetValue(prefs, (__bridge CFStringRef)key, (__bridge CFPropertyListRef)next[key]), key);
    }
    checkSC(SCPreferencesCommitChanges(prefs), @"commit");
}

// Return nil only while waiting for configd. The caller holds the SCPreferences
// lock from discovery through backup, commit, apply and receipt publication.
static NSString *repair(SCPreferencesRef prefs, NSString *revert, NSString *__strong *backup) {
    NSDictionary *tree = readTree(prefs);
    NSString *setID = currentSet(tree);
    NSString *sid = serviceID(tree, setID);
    if (!sid) return nil;
    BOOL wifi = wifiLabels(tree, sid);
    NSArray *join = joinPath(setID);
    id mode = joinMode(tree, join);
    NSDictionary *receipt = readReceipt();
    NSString *state = receipt[@"state"];
    BOOL active = receipt && ![state isEqual:@"reverted"];

    if (revert) {
        require(receipt && [snapshotDir(receipt) isEqual:revert], @"refused unknown or superseded backup");
        if (!active) return @"already reverted";
    } else if (wifi && !active) {
        require(mode != nil, @"refused incomplete en0 join policy");
        return @"already correct";
    }

    if (!active) receipt = snapshot(tree, existingDepth(tree, join));
    *backup = snapshotDir(receipt);
    NSDictionary *original = savedTree(receipt);
    require([currentSet(original) isEqual:setID] && [serviceID(original, setID) isEqual:sid] &&
            !wifiLabels(original, sid), @"refused changed service or current set since backup");

    if (!revert) require(![state isEqual:@"reverting"], @"interrupted revert; use the saved backup");
    // Unversioned receipts belong to the unit that wrote outside Network.
    // Keep its backup and recover only the keys its write added, even when
    // the owner has since added siblings or already set the effective policy.
    NSNumber *savedDepth = receipt[@"networkJoinDepth"];
    BOOL legacy = savedDepth == nil;
    require(legacy || ([savedDepth isKindOfClass:NSNumber.class] && savedDepth.unsignedIntegerValue <= join.count),
            @"invalid repair receipt");
    NSUInteger priorDepth = legacy ? existingDepth(tree, join) : savedDepth.unsignedIntegerValue;
    BOOL migrating = legacy || [receipt[@"legacyJoinPending"] boolValue];
    NSDictionary *next = tree;
    if (migrating) {
        NSArray *oldPath = @[@"Sets", setID, @"Interface", @"en0", @"AirPort", @"JoinMode"];
        id saved = joinMode(original, oldPath);
        id old = leaf(tree, oldPath);
        if (wifi && [old isEqual:@"Automatic"]) {
            if (!saved) next = put(tree, oldPath, 0, nil, existingDepth(original, oldPath));
        } else {
            // An interrupted migration can already have committed the new path.
            require(same(old, saved) && (!wifi || (!legacy && mode)), @"refused legacy en0 join policy drift");
        }
    } else if (wifi) {
        require(mode != nil, @"refused en0 join policy drift since backup");
    }
    if (!wifi && active) {
        id beforeMode = priorDepth == join.count ? @"Automatic" : nil;
        if (legacy) beforeMode = joinMode(original, join);
        require(![state isEqual:@"applied"] && same(mode, beforeMode),
                @"refused en0 service drift since backup");
    }
    if (!revert && !migrating && [state isEqual:@"applied"]) return @"already correct";

    next = retype(next, sid, join, priorDepth, revert != nil);
    NSMutableDictionary *record = [receipt mutableCopy];
    if (legacy) {
        // Native parents or JoinMode may have appeared since the old snapshot.
        // Record exactly where this migration starts creating keys before commit.
        record[@"networkJoinDepth"] = @(priorDepth);
        record[@"legacyJoinPending"] = @YES;
    }
    if (legacy || revert) saveReceipt(record, revert ? @"reverting" : @"applying");
    if (![next isEqual:tree]) store(prefs, tree, next);
    // A prior process may have committed and died before notifying configd.
    checkSC(SCPreferencesApplyChanges(prefs), @"apply");
    [record removeObjectForKey:@"legacyJoinPending"];
    saveReceipt(record, revert ? @"reverted" : @"applied");
    return revert ? @"reverted en0 service" : @"retyped en0 service";
}

static int run(NSString *revert, BOOL live, CFStringRef prefsID, NSTimeInterval timeout, NSString *__strong *decision, NSString *__strong *backup) {
    int effective = nativeBootState();
    if (!nativeBoot(bootargs(), effective)) {
        *decision = @"skipped: native en0 Wi-Fi boot is disabled";
        return live ? 1 : 0;
    }
    NSTimeInterval end = NSProcessInfo.processInfo.systemUptime + timeout;
    NSString *waiting = @"IEEE80211 en0";
    do {
        @autoreleasepool {
            if (wifiOwnsEn0()) {
                SCPreferencesRef prefs = SCPreferencesCreate(NULL, (__bridge CFStringRef)name, prefsID);
                require(prefs != NULL, @"could not open system preferences");
                @try {
                    if (SCPreferencesLock(prefs, FALSE)) {
                        @try {
                            if (wifiOwnsEn0()) {
                                NSString *result = repair(prefs, revert, backup);
                                if (result) {
                                    NSString *source = effective == 1 ? @"machdep.piano_wifi_native_boot" : @"boot argument";
                                    *decision = [NSString stringWithFormat:@"%@; native boot confirmed by %@", result, source];
                                    return 0;
                                }
                                waiting = @"current-set en0 service";
                            }
                        } @finally { SCPreferencesUnlock(prefs); }
                    } else {
                        int status = SCError();
                        require(status == kSCStatusPrefsBusy || status == kSCStatusStale,
                                [NSString stringWithFormat:@"could not lock preferences (SC error %d)", status]);
                        waiting = @"preferences lock";
                    }
                } @finally { CFRelease(prefs); }
            } else {
                waiting = @"IEEE80211 en0";
            }
        }
        NSTimeInterval remaining = end - NSProcessInfo.processInfo.systemUptime;
        if (remaining <= 0) break;
        [NSThread sleepForTimeInterval:MIN(1.0, remaining)];
    } while (YES);
    *decision = [NSString stringWithFormat:@"deferred: %@ unavailable; retry next boot", waiting];
    return live ? 1 : 0;
}

static int command(int argc, char **argv, CFStringRef prefsID, NSTimeInterval timeout) {
    @autoreleasepool {
        umask(0077);
        BOOL apply = argc == 2 && strcmp(argv[1], "--live-apply") == 0;
        BOOL undo = argc == 3 && strcmp(argv[1], "--live-revert") == 0;
        if (!(argc == 1 || apply || undo)) return 2;
        NSString *revert = undo ? [NSString stringWithUTF8String:argv[2]] : nil;
        NSString *decision = nil, *backup = nil;
        int fd = open(logFile.fileSystemRepresentation, O_WRONLY|O_CREAT|O_APPEND|O_NOFOLLOW|O_CLOEXEC, 0600);
        int status = 1;
        @try {
            require(fd >= 0, @"could not open decision log");
            if ([revert isEqual:@"none"]) { decision = @"no live change to revert"; status = 0; }
            else status = run(revert, apply || undo, prefsID, timeout, &decision, &backup);
        } @catch (NSException *e) { decision = e.reason; }
        NSString *line = backup ? [NSString stringWithFormat:@"%@; backup %@", decision, backup] : decision;
        os_log_with_type(os_log_create("com.unixnu.piano-en0-wifi-service", "repair"),
                         OS_LOG_TYPE_DEFAULT, "%{public}s", line.UTF8String);
        if (fd >= 0) {
            dprintf(fd, "%lld %s\n", (long long)time(NULL), line.UTF8String);
            close(fd);
        }
        if ((apply || undo || fd < 0) && status != 0) fprintf(stderr, "%s\n", line.UTF8String);
        if (apply && !status) puts((backup ?: @"none").fileSystemRepresentation);
        return status;
    }
}

#ifndef PIANO_FIXTURE
int main(int argc, char **argv) {
    if (geteuid() != 0) { fputs("run as root\n", stderr); return 1; }
    return command(argc, argv, NULL, 120);
}
#endif
