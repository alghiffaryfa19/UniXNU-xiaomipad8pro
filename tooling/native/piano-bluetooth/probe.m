/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026 Leo Zhang. All rights reserved. */
/* Bounded discovery; no remote-name request or keys. Two bounded connection modes reach only the harness's own Mac
 * (docs/drivers/bluetooth.md 8.5): --le-read connects to a peripheral advertising the LE test service below (le-test/le-peripheral.m),
 * reads its value and writes one back; --classic-sdp pages the one address it is given and runs an SDP query. Neither pairs or bonds,
 * and no address, name or advertisement is printed. --le-pair is --le-read plus a read of the peripheral's encryption-required
 * characteristic (le-peripheral ... secure), so bluetoothd pairs with the harness's own Mac (LE Secure Connections, Just Works) and
 * the bond is the only key it keeps. --le-rssi only scans for the test service and prints the RSSI of its reports (the RF check).
 * The test-peer modes (docs/drivers/bluetooth.md 8.9) act only on the one address given on the command line, the test peer:
 * --pair (IOBluetoothDevicePair; Just Works / numeric comparison confirmed, legacy PIN 0000, both only for that device),
 * --unpair, --paired (the paired list, each device by its last two octets), --hid-connect (page it and wait for the
 * IOHIDDevice macOS creates, or wait for the peer's own connection, or open the HID L2CAP PSMs 0x11/0x13 directly and decode the
 * reports), --hid-watch (IOKit: the input values of that device's IOHIDDevices and IOHIDSystem's HIDIdleTime; when no IOHIDDevice
 * names the address, the one Bluetooth IOHIDDevice whose Product is the device's name), and
 * --le-pair ADDRESS SECONDS (--le-pair with the peripheral's address checked when CoreBluetooth reports one). */
#import <Foundation/Foundation.h>
#import <IOBluetooth/IOBluetooth.h>
#import <CoreBluetooth/CoreBluetooth.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/hid/IOHIDLib.h>
#import <objc/message.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "probe-util.h"

@interface PianoBtProbe : NSObject <CBCentralManagerDelegate>
@property(nonatomic, strong) CBCentralManager *central;
@property(nonatomic, strong) IOBluetoothDeviceInquiry *inquiry;
@property(nonatomic, strong) NSMutableSet<NSUUID *> *leSeen;
@property(nonatomic) NSUInteger leReports;
@property(nonatomic) NSUInteger classicReports;
@property(nonatomic) BOOL leStarted;
@property(nonatomic) BOOL classicStarted;
@property(nonatomic) BOOL classicComplete;
@property(nonatomic) IOReturn classicError;
@property(nonatomic) NSUInteger classicDaemonStops;   /* completions that are not our own stop: the daemon ended a search */
@end
#define LE_TEST_SERVICE @"5484D96C-B44C-4777-BFD1-8AFE8D8B5795"
#define LE_TEST_READ @"742C0C8D-28C8-4B48-A51C-1298A09BE548"
#define LE_TEST_WRITE @"E0AFBED1-AD23-4B2A-9ADA-3AD1DB772E09"
#define LE_TEST_SECURE @"3B1C6E2A-5F0D-4C55-9C1B-7E4A0D2F6B11"

static double msSince(NSDate *t0) { return t0 ? -[t0 timeIntervalSinceNow] * 1000.0 : -1; }

/* What the controller answered, from PianoBluetooth's registry counters (bt-radio1/bt-classic2; refreshed every 5 s). The 27.3
 * IOBluetooth cannot say it: it never sends deviceInquiryStarted:, and it reports every search the daemon ends with the constant
 * error 1 (-[IOBluetoothDeviceInquiry inquiryStateChanged:]); a failed page comes back as the one status 0x0a. */
enum { kHciInquiryCmds, kHciInquiryRejects, kHciInquiryStatus, kHciInquiryCompletes, kHciClassicResults, kHciPages, kHciPageRejects,
       kHciPageStatus, kHciConnected, kHciConnectFails, kHciConnectStatus, kHciConnectRequests, kHciCount };
typedef struct { bool ok; long long v[kHciCount]; } HciCounters;
static HciCounters hciCounters(void)
{
    static const char *const keys[kHciCount] = {"piano-bt-radio-inquiry-starts", "piano-bt-radio-inquiry-rejects",
        "piano-bt-radio-inquiry-status", "piano-bt-radio-inquiries", "piano-bt-radio-classic-results", "piano-bt-radio-pages",
        "piano-bt-radio-page-rejects", "piano-bt-radio-page-status", "piano-bt-radio-connected", "piano-bt-radio-connect-fails",
        "piano-bt-radio-connect-status", "piano-bt-radio-connect-requests"};
    HciCounters c = {.ok = false};
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoBluetooth"));
    if (!service) return c;
    c.ok = true;
    for (int i = 0; i < kHciCount; ++i) {
        CFStringRef key = CFStringCreateWithCString(NULL, keys[i], kCFStringEncodingUTF8);
        CFTypeRef value = key ? IORegistryEntryCreateCFProperty(service, key, NULL, 0) : NULL;
        if (!value || CFGetTypeID(value) != CFNumberGetTypeID() || !CFNumberGetValue(value, kCFNumberLongLongType, &c.v[i])) c.ok = false;
        if (value) CFRelease(value);
        if (key) CFRelease(key);
    }
    IOObjectRelease(service);
    return c;
}
/* The counters of the window [before, now]; waits out one registry refresh first. A kext without them prints hci_counters=0. */
static void printHci(const char *mode, HciCounters before, bool inquiry)
{
    if (before.ok) [NSThread sleepForTimeInterval:6.0];
    HciCounters now = before.ok ? hciCounters() : before;
    if (!now.ok) {
        printf("piano-bt-path1 %s: hci_counters=0\n", mode);
        return;
    }
#define D(i) (now.v[i] - before.v[i])
    if (inquiry)
        printf("piano-bt-path1 %s: hci_counters=1 hci_inquiry_cmds=%lld hci_inquiry_rejects=%lld hci_inquiry_status=0x%02llx "
               "hci_inquiry_completes=%lld hci_classic_results=%lld\n", mode, D(kHciInquiryCmds), D(kHciInquiryRejects),
               (unsigned long long)now.v[kHciInquiryStatus], D(kHciInquiryCompletes), D(kHciClassicResults));
    else
        printf("piano-bt-path1 %s: hci_counters=1 hci_pages=%lld hci_page_rejects=%lld hci_page_status=0x%02llx hci_connected=%lld "
               "hci_connect_fails=%lld hci_connect_status=0x%02llx hci_connect_requests=%lld\n", mode, D(kHciPages), D(kHciPageRejects),
               (unsigned long long)now.v[kHciPageStatus], D(kHciConnected), D(kHciConnectFails),
               (unsigned long long)now.v[kHciConnectStatus], D(kHciConnectRequests));
#undef D
}

/* --le-read: one GATT round trip with the test peripheral; each step is a line, the summary names the last step reached. */
@interface PianoBtLeRead : NSObject <CBCentralManagerDelegate, CBPeripheralDelegate>
@property(nonatomic, strong) CBCentralManager *central;
@property(nonatomic, strong) CBPeripheral *peer;
@property(nonatomic, strong) NSDate *t0;
@property(nonatomic, copy) NSString *stage;
@property(nonatomic) BOOL found, connected, services, characteristics, read, written, disconnected, done;
@property(nonatomic) BOOL pair, secureRead;
@property(nonatomic) BOOL byAddress, addressMatched;
@property(nonatomic) unsigned long skippedOther, addressUnavailable;
@property(nonatomic) long error;
@property(nonatomic) unsigned long valueBytes;
@end
@implementation PianoBtLeRead {
    uint8_t _target[6];
}
- (void)setTarget:(const uint8_t *)address
{
    memcpy(_target, address, 6);
    self.byAddress = YES;
}
/* CBPeripheral's BDAddress (private, may be nil for this client): a different address is skipped, none is accepted (the scan
 * already filters on the test service). */
- (BOOL)acceptPeripheral:(CBPeripheral *)peripheral
{
    if (!self.byAddress) return YES;
    SEL selector = NSSelectorFromString(@"BDAddress");
    id address = [peripheral respondsToSelector:selector] ? ((id (*)(id, SEL))objc_msgSend)(peripheral, selector) : nil;
    uint8_t seen[6];
    if (![address isKindOfClass:[NSString class]] || !pbp_find_addr([address UTF8String], seen)) {
        self.addressUnavailable += 1;
        return YES;
    }
    if (memcmp(seen, _target, 6)) {
        self.skippedOther += 1;
        return NO;
    }
    self.addressMatched = YES;
    return YES;
}
- (void)step:(NSString *)stage line:(NSString *)line
{
    self.stage = stage;
    printf("piano-bt-path1 le-read: %s t_ms=%.0f\n", line.UTF8String, msSince(self.t0));
}
- (void)centralManagerDidUpdateState:(CBCentralManager *)central
{
    printf("piano-bt-path1 le-read: le_state=%ld authorization=%ld\n", (long)central.state, (long)CBManager.authorization);
}
- (void)centralManager:(CBCentralManager *)central didDiscoverPeripheral:(CBPeripheral *)peripheral
    advertisementData:(NSDictionary<NSString *, id> *)advertisementData RSSI:(NSNumber *)RSSI
{
    (void)advertisementData;
    if (self.found || ![self acceptPeripheral:peripheral]) return;
    self.found = YES;
    if (self.byAddress)
        printf("piano-bt-path1 le-pair: target_found=1 address_match=%u address_unavailable=%lu skipped_other=%lu t_ms=%.0f\n",
               self.addressMatched, self.addressUnavailable, self.skippedOther, msSince(self.t0));
    self.peer = peripheral;
    peripheral.delegate = self;
    [central stopScan];
    [self step:@"found" line:[NSString stringWithFormat:@"found=1 rssi=%ld", RSSI.longValue]];
    [central connectPeripheral:peripheral options:nil];
}
- (void)centralManager:(CBCentralManager *)central didConnectPeripheral:(CBPeripheral *)peripheral
{
    (void)central;
    self.connected = YES;
    [self step:@"connected" line:@"connected=1"];
    [peripheral discoverServices:@[[CBUUID UUIDWithString:LE_TEST_SERVICE]]];
}
- (void)centralManager:(CBCentralManager *)central didFailToConnectPeripheral:(CBPeripheral *)peripheral error:(NSError *)error
{
    (void)central; (void)peripheral;
    self.error = error.code;
    self.done = YES;
    [self step:@"connect-failed" line:[NSString stringWithFormat:@"connect_failed=1 error=%ld", (long)error.code]];
}
- (void)centralManager:(CBCentralManager *)central didDisconnectPeripheral:(CBPeripheral *)peripheral error:(NSError *)error
{
    (void)central; (void)peripheral;
    self.disconnected = YES;
    if (error && !self.error) self.error = error.code;
    self.done = YES;
    printf("piano-bt-path1 le-read: disconnected=1 error=%ld after=%s t_ms=%.0f\n", (long)error.code, self.stage.UTF8String, msSince(self.t0));
}
- (void)peripheral:(CBPeripheral *)peripheral didDiscoverServices:(NSError *)error
{
    CBService *service = nil;
    for (CBService *s in peripheral.services)
        if ([s.UUID isEqual:[CBUUID UUIDWithString:LE_TEST_SERVICE]]) service = s;
    if (error || !service) {
        self.error = error ? error.code : -1;
        [self step:@"services-failed" line:[NSString stringWithFormat:@"services_failed=1 error=%ld", self.error]];
        [self.central cancelPeripheralConnection:peripheral];
        return;
    }
    self.services = YES;
    [self step:@"services" line:@"services=1"];
    [peripheral discoverCharacteristics:@[[CBUUID UUIDWithString:LE_TEST_READ], [CBUUID UUIDWithString:LE_TEST_WRITE],
        [CBUUID UUIDWithString:LE_TEST_SECURE]] forService:service];
}
- (void)peripheral:(CBPeripheral *)peripheral didDiscoverCharacteristicsForService:(CBService *)service error:(NSError *)error
{
    CBCharacteristic *read = nil;
    for (CBCharacteristic *c in service.characteristics)
        if ([c.UUID isEqual:[CBUUID UUIDWithString:LE_TEST_READ]]) read = c;
    if (error || !read) {
        self.error = error ? error.code : -1;
        [self step:@"characteristics-failed" line:[NSString stringWithFormat:@"characteristics_failed=1 error=%ld", self.error]];
        [self.central cancelPeripheralConnection:peripheral];
        return;
    }
    self.characteristics = YES;
    [self step:@"characteristics" line:[NSString stringWithFormat:@"characteristics=%lu", (unsigned long)service.characteristics.count]];
    [peripheral readValueForCharacteristic:read];
}
- (void)peripheral:(CBPeripheral *)peripheral didUpdateValueForCharacteristic:(CBCharacteristic *)characteristic error:(NSError *)error
{
    if ([characteristic.UUID isEqual:[CBUUID UUIDWithString:LE_TEST_SECURE]]) {
        if (error) self.error = error.code;
        else self.secureRead = YES;
        [self step:error ? @"secure-read-failed" : @"secure-read" line:[NSString stringWithFormat:@"secure_read=%u error=%ld value_bytes=%lu",
            !error, (long)error.code, (unsigned long)characteristic.value.length]];
        self.done = YES;
        [self.central cancelPeripheralConnection:peripheral];
        return;
    }
    if (error || !characteristic.value) {
        self.error = error ? error.code : -1;
        [self step:@"read-failed" line:[NSString stringWithFormat:@"read_failed=1 error=%ld", self.error]];
        [self.central cancelPeripheralConnection:peripheral];
        return;
    }
    self.read = YES;
    self.valueBytes = characteristic.value.length;
    NSString *text = [[NSString alloc] initWithData:characteristic.value encoding:NSUTF8StringEncoding] ?: @"";
    NSString *nonce = @"none";
    NSRange r = [text rangeOfString:@"nonce="];
    if (r.location != NSNotFound) {
        NSString *rest = [text substringFromIndex:NSMaxRange(r)];
        NSRange sp = [rest rangeOfString:@" "];
        nonce = sp.location == NSNotFound ? rest : [rest substringToIndex:sp.location];
        if (nonce.length > 32) nonce = [nonce substringToIndex:32];
    }
    [self step:@"read" line:[NSString stringWithFormat:@"read=1 value_bytes=%lu nonce=%@ write_max=%lu", self.valueBytes, nonce,
        (unsigned long)[peripheral maximumWriteValueLengthForType:CBCharacteristicWriteWithoutResponse]]];
    CBCharacteristic *write = nil;
    for (CBCharacteristic *c in characteristic.service.characteristics)
        if ([c.UUID isEqual:[CBUUID UUIDWithString:LE_TEST_WRITE]]) write = c;
    if (!write) {
        [self.central cancelPeripheralConnection:peripheral];
        return;
    }
    NSData *reply = [[NSString stringWithFormat:@"tablet-ok nonce=%@", nonce] dataUsingEncoding:NSUTF8StringEncoding];
    [peripheral writeValue:reply forCharacteristic:write type:CBCharacteristicWriteWithResponse];
}
- (void)peripheral:(CBPeripheral *)peripheral didWriteValueForCharacteristic:(CBCharacteristic *)characteristic error:(NSError *)error
{
    (void)characteristic;
    if (error) self.error = error.code;
    else self.written = YES;
    [self step:error ? @"write-failed" : @"written" line:[NSString stringWithFormat:@"written=%u error=%ld", !error, (long)error.code]];
    CBCharacteristic *secure = nil;
    for (CBCharacteristic *c in characteristic.service.characteristics)
        if ([c.UUID isEqual:[CBUUID UUIDWithString:LE_TEST_SECURE]]) secure = c;
    if (self.pair && !error && secure) {
        [self step:@"pairing" line:@"secure_read_started=1 (encryption required: bluetoothd pairs)"];
        [peripheral readValueForCharacteristic:secure];
        return;
    }
    if (self.pair && !secure) [self step:@"no-secure" line:@"secure_characteristic=0 (peripheral not in secure mode)"];
    [self.central cancelPeripheralConnection:peripheral];
}
@end

/* --le-rssi: the RSSI of every report of the test service (no connection). */
@interface PianoBtLeRssi : NSObject <CBCentralManagerDelegate>
@property(nonatomic, strong) CBCentralManager *central;
@property(nonatomic, strong) NSMutableArray<NSNumber *> *rssi;
@end
@implementation PianoBtLeRssi
- (void)centralManagerDidUpdateState:(CBCentralManager *)central
{
    printf("piano-bt-path1 le-rssi: le_state=%ld authorization=%ld\n", (long)central.state, (long)CBManager.authorization);
}
- (void)centralManager:(CBCentralManager *)central didDiscoverPeripheral:(CBPeripheral *)peripheral
    advertisementData:(NSDictionary<NSString *, id> *)advertisementData RSSI:(NSNumber *)RSSI
{
    (void)central; (void)peripheral; (void)advertisementData;
    if (RSSI.longValue != 127) [self.rssi addObject:RSSI];
}
@end

/* --classic-sdp: a baseband connection to one given address and an SDP query; no pairing. */
@interface PianoBtClassicSdp : NSObject
@property(nonatomic) BOOL connectDone, sdpDone;
@property(nonatomic) IOReturn connectStatus, sdpStatus;
@end
@implementation PianoBtClassicSdp
- (void)connectionComplete:(IOBluetoothDevice *)device status:(IOReturn)status
{
    (void)device;
    self.connectStatus = status;
    self.connectDone = YES;
}
- (void)sdpQueryComplete:(IOBluetoothDevice *)device status:(IOReturn)status
{
    (void)device;
    self.sdpStatus = status;
    self.sdpDone = YES;
}
@end

@implementation PianoBtProbe
- (void)centralManagerDidUpdateState:(CBCentralManager *)central
{
    printf("piano-bt-path1 probe: le_state=%ld authorization=%ld\n", (long)central.state, (long)CBManager.authorization);
}
- (void)centralManager:(CBCentralManager *)central didDiscoverPeripheral:(CBPeripheral *)peripheral
    advertisementData:(NSDictionary<NSString *, id> *)advertisementData RSSI:(NSNumber *)RSSI
{
    (void)central; (void)advertisementData; (void)RSSI;
    self.leReports += 1;
    if (peripheral.identifier) [self.leSeen addObject:peripheral.identifier];
}
- (void)deviceInquiryStarted:(IOBluetoothDeviceInquiry *)sender
{
    (void)sender;
    self.classicStarted = YES;
    puts("piano-bt-path1 probe: classic_inquiry_started=1");
}
- (void)deviceInquiryDeviceFound:(IOBluetoothDeviceInquiry *)sender device:(IOBluetoothDevice *)device
{
    (void)sender; (void)device;
    self.classicReports += 1;
}
- (void)deviceInquiryComplete:(IOBluetoothDeviceInquiry *)sender error:(IOReturn)error aborted:(BOOL)aborted
{
    (void)sender;
    self.classicComplete = YES;
    self.classicError = error;
    if (!aborted) self.classicDaemonStops += 1;
    printf("piano-bt-path1 probe: classic_complete=1 error=0x%08x aborted=%u\n", error, (unsigned)aborted);
}
@end
static void spin(double seconds)
{
    NSDate *until = [NSDate dateWithTimeIntervalSinceNow:seconds];
    while ([until timeIntervalSinceNow] > 0) {
        [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
        [NSThread sleepForTimeInterval:0.01];
    }
}
static void deadline(int signalNumber)
{
    (void)signalNumber;
    static const char line[] = "piano-bt-path1 probe: client_ipc_deadline=1\n";
    (void)write(STDERR_FILENO, line, sizeof(line) - 1);
    _exit(6);
}
static int usage(void)
{
    fputs("usage: piano-bt-probe --status | --scan SECONDS (1..30 per radio) | --le-read SECONDS (5..120)"
          " | --le-pair SECONDS (5..120) | --le-rssi SECONDS (5..120) | --classic-sdp XX-XX-XX-XX-XX-XX SECONDS (5..120)\n", stderr);
    fputs("       test peer (one address): --paired [ADDR] | --pair ADDR SECONDS (5..120) | --unpair ADDR"
          " | --hid-connect ADDR SECONDS (5..120) [page|wait|l2cap] | --hid-watch ADDR|entry=0xID SECONDS (5..300) [product=NAME]"
          " | --le-pair ADDR SECONDS (5..120)\n",
          stderr);
    return 2;
}
static long boundedSeconds(const char *text)
{
    char *end = NULL;
    long seconds = strtol(text, &end, 10);
    return end && !*end && seconds >= 5 && seconds <= 120 ? seconds : 0;
}
/* Both connection modes share the probe's preflight: a refused scoped grant ends the run before any manager exists. */
static bool authorized(const char *mode)
{
    CBManagerAuthorization a = CBManager.authorization;
    printf("piano-bt-path1 %s: started=1 initial_authorization=%ld\n", mode, (long)a);
    if (a == CBManagerAuthorizationAllowedAlways) return true;
    printf("piano-bt-path1 %s: complete=1 client_policy_unavailable=1\n", mode);
    return false;
}
static int leRssi(int argc, const char *argv[])
{
    long seconds = argc == 3 ? boundedSeconds(argv[2]) : 0;
    if (!seconds) return usage();
    signal(SIGALRM, deadline);
    alarm((unsigned)(seconds + 30));
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (!authorized("le-rssi")) return 5;
    PianoBtLeRssi *t = [PianoBtLeRssi new];
    t.rssi = [NSMutableArray array];
    t.central = [[CBCentralManager alloc] initWithDelegate:t queue:nil options:@{CBCentralManagerOptionShowPowerAlertKey:@NO}];
    NSDate *ready = [NSDate dateWithTimeIntervalSinceNow:5.0];
    while (t.central.state == CBManagerStateUnknown && [ready timeIntervalSinceNow] > 0) spin(0.05);
    if (t.central.state != CBManagerStatePoweredOn) {
        printf("piano-bt-path1 le-rssi: complete=1 le_state=%ld stage=not-powered\n", (long)t.central.state);
        return 3;
    }
    [t.central scanForPeripheralsWithServices:@[[CBUUID UUIDWithString:LE_TEST_SERVICE]]
                                      options:@{CBCentralManagerScanOptionAllowDuplicatesKey: @YES}];
    spin((double)seconds);
    [t.central stopScan];
    NSArray<NSNumber *> *v = [t.rssi sortedArrayUsingSelector:@selector(compare:)];
    unsigned long n = v.count, strong = 0;
    for (NSNumber *x in v) strong += x.longValue > -100;
    printf("piano-bt-path1 le-rssi: complete=1 reports=%lu min=%ld p10=%ld median=%ld p90=%ld max=%ld above_minus100=%lu seconds=%ld\n", n,
        n ? v[0].longValue : 0, n ? v[n / 10].longValue : 0, n ? v[n / 2].longValue : 0, n ? v[(n * 9) / 10].longValue : 0,
        n ? v[n - 1].longValue : 0, strong, seconds);
    t.central.delegate = nil;
    alarm(0);
    return n ? 0 : 4;
}
static int leRead(int argc, const char *argv[])
{
    const bool pair = !strcmp(argv[1], "--le-pair");
    const char *mode = pair ? "le-pair" : "le-read";
    const bool byAddress = pair && argc == 4;
    uint8_t target[6];
    long seconds = argc == 3 ? boundedSeconds(argv[2]) : byAddress ? boundedSeconds(argv[3]) : 0;
    if (!seconds || (byAddress && !pbp_parse_addr(argv[2], target))) return usage();
    signal(SIGALRM, deadline);
    alarm((unsigned)(seconds + 30));
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (!authorized(mode)) return 5;
    PianoBtLeRead *t = [PianoBtLeRead new];
    t.pair = pair;
    if (byAddress) [t setTarget:target];
    t.stage = @"start";
    t.central = [[CBCentralManager alloc] initWithDelegate:t queue:nil options:@{CBCentralManagerOptionShowPowerAlertKey:@NO}];
    NSDate *ready = [NSDate dateWithTimeIntervalSinceNow:5.0];
    while (t.central.state == CBManagerStateUnknown && [ready timeIntervalSinceNow] > 0) spin(0.05);
    if (t.central.state != CBManagerStatePoweredOn) {
        printf("piano-bt-path1 le-read: complete=1 le_state=%ld stage=not-powered\n", (long)t.central.state);
        return 3;
    }
    t.t0 = [NSDate date];
    [t.central scanForPeripheralsWithServices:@[[CBUUID UUIDWithString:LE_TEST_SERVICE]] options:nil];
    NSDate *until = [NSDate dateWithTimeIntervalSinceNow:(double)seconds];
    while (!t.done && [until timeIntervalSinceNow] > 0) spin(0.05);
    if (!t.found) [t.central stopScan];
    if (t.peer && !t.disconnected) {
        [t.central cancelPeripheralConnection:t.peer];
        spin(1.0);
    }
    printf("piano-bt-path1 le-read: complete=1 found=%u connected=%u services=%u characteristics=%u read=%u written=%u "
           "disconnected=%u value_bytes=%lu error=%ld stage=%s timed_out=%u t_ms=%.0f\n",
        t.found, t.connected, t.services, t.characteristics, t.read, t.written, t.disconnected, t.valueBytes, t.error,
        t.stage.UTF8String, !t.done, msSince(t.t0));
    if (pair) printf("piano-bt-path1 le-pair: complete=1 written=%u secure_read=%u error=%ld stage=%s\n", t.written, t.secureRead, t.error,
                     t.stage.UTF8String);
    if (byAddress) printf("piano-bt-path1 le-pair: address_mode=1 address_match=%u address_unavailable=%lu skipped_other=%lu\n",
                          t.addressMatched, t.addressUnavailable, t.skippedOther);
    t.peer.delegate = nil;
    t.central.delegate = nil;
    alarm(0);
    return t.read && t.written && (!pair || t.secureRead) ? 0 : 4;
}
static int classicSdp(int argc, const char *argv[])
{
    long seconds = argc == 4 ? boundedSeconds(argv[3]) : 0;
    if (!seconds || strlen(argv[2]) != 17) return usage();
    signal(SIGALRM, deadline);
    alarm((unsigned)(2 * seconds + 30));
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (!authorized("classic-sdp")) return 5;
    IOBluetoothDevice *device = [IOBluetoothDevice deviceWithAddressString:[NSString stringWithUTF8String:argv[2]]];
    if (!device) {
        puts("piano-bt-path1 classic-sdp: complete=1 bad_address=1");
        return 2;
    }
    PianoBtClassicSdp *t = [PianoBtClassicSdp new];
    HciCounters hciBefore = hciCounters();
    NSDate *t0 = [NSDate date];
    IOReturn opened = [device openConnection:t];
    printf("piano-bt-path1 classic-sdp: open=0x%08x paired=%u\n", opened, (unsigned)device.isPaired);
    NSDate *until = [NSDate dateWithTimeIntervalSinceNow:(double)seconds];
    while (opened == kIOReturnSuccess && !t.connectDone && [until timeIntervalSinceNow] > 0) spin(0.05);
    double tConnect = msSince(t0);
    printf("piano-bt-path1 classic-sdp: connected=%u status=0x%08x t_ms=%.0f\n", t.connectDone && !t.connectStatus, t.connectStatus, tConnect);
    IOReturn query = kIOReturnNotOpen;
    if (t.connectDone && !t.connectStatus) {
        query = [device performSDPQuery:t];
        until = [NSDate dateWithTimeIntervalSinceNow:(double)seconds];
        while (query == kIOReturnSuccess && !t.sdpDone && [until timeIntervalSinceNow] > 0) spin(0.05);
    }
    unsigned long services = t.sdpDone && !t.sdpStatus ? (unsigned long)device.services.count : 0;
    printf("piano-bt-path1 classic-sdp: complete=1 connected=%u connect_status=0x%08x sdp_start=0x%08x sdp_done=%u sdp_status=0x%08x "
           "services=%lu t_connect_ms=%.0f t_ms=%.0f\n", t.connectDone && !t.connectStatus, t.connectStatus, query, t.sdpDone,
           t.sdpStatus, services, tConnect, msSince(t0));
    if (device.isConnected) (void)[device closeConnection];
    spin(0.5);
    printHci("classic-sdp", hciBefore, false);
    alarm(0);
    return services ? 0 : 4;
}
/* ---- the test-peer modes: --paired, --pair, --unpair, --hid-connect, --hid-watch (docs/drivers/bluetooth.md 8.9) ----
 * Each acts only on the address given on the command line. Lines name a device by its last two octets at most. */

static int privateFlag(id object, NSString *name)
{
    SEL selector = NSSelectorFromString(name);
    if (!object || ![object respondsToSelector:selector]) return -1;
    return ((BOOL (*)(id, SEL))objc_msgSend)(object, selector) ? 1 : 0;
}
static long privateUInt16(id object, NSString *name)
{
    SEL selector = NSSelectorFromString(name);
    if (!object || ![object respondsToSelector:selector]) return -1;
    return (long)((unsigned short (*)(id, SEL))objc_msgSend)(object, selector);
}
static bool deviceIs(IOBluetoothDevice *device, const uint8_t address[6])
{
    return [device isKindOfClass:[IOBluetoothDevice class]] && pbp_text_has_addr(address, device.addressString.UTF8String);
}
static IOBluetoothDevice *deviceFor(const uint8_t address[6])
{
    char text[18];
    pbp_format_addr(address, text);
    return [IOBluetoothDevice deviceWithAddressString:[NSString stringWithUTF8String:text]];
}
static bool inPairedList(const uint8_t address[6])
{
    for (IOBluetoothDevice *d in [IOBluetoothDevice pairedDevices] ?: @[])
        if (deviceIs(d, address)) return true;
    return false;
}
static NSInteger controllerPower(const char *mode)
{
    IOBluetoothHostController *controller = [IOBluetoothHostController defaultController];
    NSInteger power = controller ? controller.powerState : -1;
    printf("piano-bt-path1 %s: default_object=%u power=%ld\n", mode, controller != nil, (long)power);
    return power;
}
/* Characters outside [A-Za-z0-9._-] become '_' so a registry value is one token of a key=value line. */
static const char *token(NSString *text, char *buffer, size_t capacity)
{
    const char *s = text.UTF8String ?: "none";
    size_t i = 0;
    for (; s[i] && i + 1 < capacity; i++)
        buffer[i] = isalnum((unsigned char)s[i]) || s[i] == '.' || s[i] == '_' || s[i] == '-' ? s[i] : '_';
    buffer[i] = '\0';
    return i ? buffer : "none";
}

/* --paired [ADDRESS] */
static int pairedList(int argc, const char *argv[])
{
    uint8_t target[6];
    const bool targeted = argc == 3;
    if (argc > 3 || (targeted && !pbp_parse_addr(argv[2], target))) return usage();
    signal(SIGALRM, deadline);
    alarm(60);
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (!authorized("paired")) return 5;
    NSArray *devices = [IOBluetoothDevice pairedDevices] ?: @[];
    unsigned long index = 0;
    bool targetPaired = false;
    for (IOBluetoothDevice *d in devices) {
        if (![d isKindOfClass:[IOBluetoothDevice class]]) continue;
        uint8_t a[6] = {0};
        char tail[6] = "none";
        if (pbp_find_addr(d.addressString.UTF8String, a) || pbp_parse_addr(d.addressString.UTF8String, a)) pbp_addr_tail(a, tail);
        const bool isTarget = targeted && deviceIs(d, target);
        targetPaired |= isTarget;
        printf("piano-bt-path1 paired: index=%lu addr_tail=%s cod=0x%06x major=%u minor=%u connected=%u favorite=%d hid_profile=%d "
               "le_paired=%d br_paired=%d target=%u\n", index++, tail, (unsigned)d.classOfDevice, (unsigned)d.deviceClassMajor,
               (unsigned)d.deviceClassMinor, d.isConnected, privateFlag(d, @"isFavorite"), privateFlag(d, @"HIDProfileSupported"),
               privateFlag(d, @"isLEPaired"), privateFlag(d, @"isBRPaired"), isTarget);
    }
    printf("piano-bt-path1 paired: complete=1 count=%lu target_given=%u target_paired=%u\n", index, targeted, targetPaired);
    alarm(0);
    return !targeted || targetPaired ? 0 : 4;
}

/* --pair ADDRESS SECONDS: every IOBluetoothDevicePairDelegate callback is a line; replies go only to the given device. */
@interface PianoBtPair : NSObject <IOBluetoothDevicePairDelegate>
@property(nonatomic, strong) NSDate *t0;
@property(nonatomic, strong) NSMutableSet<NSString *> *asked;
@property(nonatomic) BOOL finished, sspComplete;
@property(nonatomic) IOReturn error;
@property(nonatomic) unsigned callbacks, confirmReplies, pinReplies, passkeyNotifications, refused, sspStatus;
@end
@implementation PianoBtPair {
    uint8_t _target[6];
}
- (void)setTarget:(const uint8_t *)address { memcpy(_target, address, 6); }
- (bool)forTarget:(id)sender
{
    IOBluetoothDevicePair *pair = [sender isKindOfClass:[IOBluetoothDevicePair class]] ? sender : nil;
    return pair && deviceIs([pair device], _target);
}
- (void)callback:(const char *)name detail:(NSString *)detail
{
    self.callbacks += 1;
    printf("piano-bt-path1 pair: callback=%s%s%s t_ms=%.0f\n", name, detail.length ? " " : "", detail.length ? detail.UTF8String : "",
           msSince(self.t0));
}
/* The selectors IOBluetooth asks for that this delegate lacks: which callbacks the 27.3 framework would deliver. */
- (BOOL)respondsToSelector:(SEL)selector
{
    BOOL answer = [super respondsToSelector:selector];
    if (!answer) {
        NSString *name = NSStringFromSelector(selector);
        @synchronized(self) {
            if (self.asked && self.asked.count < 32 && ![self.asked containsObject:name]) {
                [self.asked addObject:name];
                printf("piano-bt-path1 pair: unhandled_query=%s t_ms=%.0f\n", name.UTF8String, msSince(self.t0));
            }
        }
    }
    return answer;
}
- (void)devicePairingStarted:(id)sender { (void)sender; [self callback:"started" detail:nil]; }
- (void)devicePairingConnecting:(id)sender { (void)sender; [self callback:"connecting" detail:nil]; }
- (void)devicePairingConnected:(id)sender { (void)sender; [self callback:"connected" detail:nil]; }
- (void)devicePairingPINCodeRequest:(id)sender
{
    if (![self forTarget:sender]) {
        self.refused += 1;
        [self callback:"pin_request" detail:@"reply=none other_device=1"];
        return;
    }
    BluetoothPINCode pin;
    memset(&pin, 0, sizeof pin);
    memcpy(pin.data, "0000", 4);
    [(IOBluetoothDevicePair *)sender replyPINCode:4 PINCode:&pin];
    self.pinReplies += 1;
    [self callback:"pin_request" detail:@"reply=0000"];
}
- (void)devicePairingUserConfirmationRequest:(id)sender numericValue:(BluetoothNumericValue)numericValue
{
    if (![self forTarget:sender]) {
        self.refused += 1;
        [(IOBluetoothDevicePair *)sender replyUserConfirmation:NO];
        [self callback:"user_confirmation" detail:[NSString stringWithFormat:@"numeric=%06u reply=no other_device=1",
                                                   (unsigned)numericValue]];
        return;
    }
    [(IOBluetoothDevicePair *)sender replyUserConfirmation:YES];
    self.confirmReplies += 1;
    [self callback:"user_confirmation" detail:[NSString stringWithFormat:@"numeric=%06u reply=yes", (unsigned)numericValue]];
}
- (void)devicePairingUserPasskeyNotification:(id)sender passkey:(BluetoothPasskey)passkey
{
    (void)sender;
    self.passkeyNotifications += 1;
    [self callback:"passkey_notification" detail:[NSString stringWithFormat:@"passkey=%06u (the peer types it)", (unsigned)passkey]];
}
- (void)devicePairingFinished:(id)sender error:(IOReturn)error
{
    (void)sender;
    self.error = error;
    self.finished = YES;
    [self callback:"finished" detail:[NSString stringWithFormat:@"error=0x%08x", error]];
}
- (void)deviceSimplePairingComplete:(id)sender status:(BluetoothHCIEventStatus)status
{
    (void)sender;
    self.sspComplete = YES;
    self.sspStatus = status;
    [self callback:"simple_pairing_complete" detail:[NSString stringWithFormat:@"status=0x%02x", (unsigned)status]];
}
@end

static int pairDevice(int argc, const char *argv[])
{
    uint8_t target[6];
    long seconds = argc == 4 ? pbp_bounded(argv[3], 5, 120) : 0;
    if (!seconds || !pbp_parse_addr(argv[2], target)) return usage();
    signal(SIGALRM, deadline);
    alarm((unsigned)(seconds + 30));
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (!authorized("pair")) return 5;
    if (controllerPower("pair") != 1) {
        puts("piano-bt-path1 pair: complete=1 controller_not_powered=1 paired=0");
        return 3;
    }
    IOBluetoothDevice *device = deviceFor(target);
    if (!device) {
        puts("piano-bt-path1 pair: complete=1 bad_address=1 paired=0");
        return 2;
    }
    const bool before = device.isPaired || inPairedList(target);
    printf("piano-bt-path1 pair: paired_before=%u connected_before=%u cod=0x%06x\n", before, device.isConnected,
           (unsigned)device.classOfDevice);
    if (before) {
        puts("piano-bt-path1 pair: complete=1 already_paired=1 paired=1 (--unpair first to pair again)");
        alarm(0);
        return 0;
    }
    PianoBtPair *d = [PianoBtPair new];
    [d setTarget:target];
    d.asked = [NSMutableSet set];
    d.t0 = [NSDate date];
    IOBluetoothDevicePair *pair = [IOBluetoothDevicePair pairWithDevice:device];
    [pair setDelegate:d];
    IOReturn started = pair ? [pair start] : kIOReturnNoMemory;
    printf("piano-bt-path1 pair: start=0x%08x page_timeout_slots=%ld t_ms=%.0f\n", started, privateUInt16(pair, @"connectionPageTimeout"),
           msSince(d.t0));
    NSDate *until = [NSDate dateWithTimeIntervalSinceNow:(double)seconds];
    while (started == kIOReturnSuccess && !d.finished && [until timeIntervalSinceNow] > 0) spin(0.05);
    const bool timedOut = started == kIOReturnSuccess && !d.finished;
    if (timedOut) [pair stop];
    spin(1.0);
    const bool listed = inPairedList(target);
    const bool paired = device.isPaired || deviceFor(target).isPaired || listed;
    printf("piano-bt-path1 pair: complete=1 start=0x%08x finished=%u error=0x%08x paired=%u in_paired_list=%u connected=%u callbacks=%u "
           "confirm_replies=%u pin_replies=%u passkey_notifications=%u refused=%u ssp_complete=%u ssp_status=0x%02x timed_out=%u t_ms=%.0f\n",
           started, d.finished, d.error, paired, listed, device.isConnected, d.callbacks, d.confirmReplies, d.pinReplies,
           d.passkeyNotifications, d.refused, d.sspComplete, d.sspStatus, timedOut, msSince(d.t0));
    [pair setDelegate:nil];
    alarm(0);
    return paired && d.finished && d.error == kIOReturnSuccess ? 0 : 4;
}

/* --unpair ADDRESS: IOBluetoothDevice's -remove (the call the Bluetooth settings' Forget makes, private), then the paired list. */
static int unpairDevice(int argc, const char *argv[])
{
    uint8_t target[6];
    if (argc != 3 || !pbp_parse_addr(argv[2], target)) return usage();
    signal(SIGALRM, deadline);
    alarm(60);
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (!authorized("unpair")) return 5;
    IOBluetoothDevice *device = deviceFor(target);
    if (!device) {
        puts("piano-bt-path1 unpair: complete=1 bad_address=1");
        return 2;
    }
    const bool before = device.isPaired, listedBefore = inPairedList(target);
    printf("piano-bt-path1 unpair: paired_before=%u in_paired_list=%u connected=%u\n", before, listedBefore, device.isConnected);
    if (!before && !listedBefore) {
        puts("piano-bt-path1 unpair: complete=1 not_paired=1 remove_sent=0 paired_after=0");
        alarm(0);
        return 0;
    }
    SEL remove = NSSelectorFromString(@"remove");
    if (![device respondsToSelector:remove]) {
        puts("piano-bt-path1 unpair: complete=1 remove_selector=0 remove_sent=0");
        alarm(0);
        return 4;
    }
    NSDate *t0 = [NSDate date];
    ((void (*)(id, SEL))objc_msgSend)(device, remove);
    bool paired = true, listed = true;
    NSDate *until = [NSDate dateWithTimeIntervalSinceNow:10.0];
    while ((paired || listed) && [until timeIntervalSinceNow] > 0) {
        spin(0.25);
        listed = inPairedList(target);
        paired = deviceFor(target).isPaired;
    }
    printf("piano-bt-path1 unpair: complete=1 remove_sent=1 paired_after=%u in_paired_list=%u t_ms=%.0f\n", paired, listed, msSince(t0));
    alarm(0);
    return paired || listed ? 4 : 0;
}

/* One registry value names the address (1 in its order, 2 byte-reversed, 0 no): a string (SerialNumber "XX:XX:XX:XX:XX:XX" as
 * 27.3 bluetoothd writes it, DeviceAddress, an address inside a longer string), six raw bytes (either order), the number of
 * LocationID (bluetoothd's last four octets; only on a Bluetooth-transport entry), or such a value one or two levels inside an
 * array or dictionary (probe-util.h). */
static int valueNames(id value, NSString *name, bool bluetooth, const uint8_t address[6], int depth)
{
    if ([value isKindOfClass:[NSString class]]) return pbp_hid_text_names_addr(address, [value UTF8String]);
    if ([value isKindOfClass:[NSData class]]) return pbp_addr_matches_bytes(address, [value bytes], [value length]) ? 1 : 0;
    if ([value isKindOfClass:[NSNumber class]])
        return bluetooth && [name isEqualToString:@"LocationID"] ? pbp_location_names_addr(address, [value longLongValue]) : 0;
    if (depth >= 2) return 0;
    if ([value isKindOfClass:[NSArray class]]) {
        for (id v in value) {
            const int m = valueNames(v, name, bluetooth, address, depth + 1);
            if (m) return m;
        }
    } else if ([value isKindOfClass:[NSDictionary class]]) {
        for (id k in value) {
            const int m = valueNames(value[k], [k description], bluetooth, address, depth + 1);
            if (m) return m;
        }
    }
    return 0;
}
/* A registry entry's properties name the address (valueNames). KEY gets the property's name, ".reversed" appended for a
 * byte-reversed match. */
static bool dictNames(NSDictionary *d, const uint8_t address[6], char *key, size_t capacity)
{
    id transport = d[@kIOHIDTransportKey];
    const bool bluetooth = [transport isKindOfClass:[NSString class]] &&
                           [transport rangeOfString:@"Bluetooth" options:NSCaseInsensitiveSearch].location != NSNotFound;
    __block bool found = false;
    [d enumerateKeysAndObjectsUsingBlock:^(id name, id value, BOOL *stop) {
        const int match = valueNames(value, [name description], bluetooth, address, 0);
        if (match) {
            char safe[48];
            snprintf(key, capacity, "%s%s", token([name description], safe, sizeof safe), match == 2 ? ".reversed" : "");
            found = true;
            *stop = YES;
        }
    }];
    return found;
}
/* The IOHIDDevices that name the address in a property of their own or of one of three ancestors (dictNames). */
static bool entryNames(io_registry_entry_t entry, const uint8_t address[6], char *key, size_t capacity)
{
    CFMutableDictionaryRef properties = NULL;
    if (IORegistryEntryCreateCFProperties(entry, &properties, kCFAllocatorDefault, 0) != KERN_SUCCESS || !properties) return false;
    return dictNames(CFBridgingRelease(properties), address, key, capacity);
}
static bool hidNames(io_service_t service, const uint8_t address[6], char *key, size_t capacity)
{
    if (entryNames(service, address, key, capacity)) return true;
    io_registry_entry_t current = service, parent = IO_OBJECT_NULL;
    IOObjectRetain(current);
    bool found = false;
    for (int depth = 1; depth <= 3 && !found; depth++) {
        if (IORegistryEntryGetParentEntry(current, kIOServicePlane, &parent) != KERN_SUCCESS) break;
        IOObjectRelease(current);
        current = parent;
        char inner[64];
        if (entryNames(current, address, inner, sizeof inner)) {
            snprintf(key, capacity, "parent%d.%s", depth, inner);
            found = true;
        }
    }
    IOObjectRelease(current);
    return found;
}
static NSString *registryString(io_registry_entry_t entry, CFStringRef key)
{
    id value = CFBridgingRelease(IORegistryEntryCreateCFProperty(entry, key, kCFAllocatorDefault, 0));
    return [value isKindOfClass:[NSString class]] ? value : nil;
}
static long registryNumber(io_registry_entry_t entry, CFStringRef key)
{
    id value = CFBridgingRelease(IORegistryEntryCreateCFProperty(entry, key, kCFAllocatorDefault, 0));
    return [value isKindOfClass:[NSNumber class]] ? [value longValue] : -1;
}
static bool bluetoothTransport(io_service_t service)
{
    NSString *transport = registryString(service, CFSTR(kIOHIDTransportKey));
    return transport && [transport rangeOfString:@"Bluetooth" options:NSCaseInsensitiveSearch].location != NSNotFound;
}
static void printHid(const char *mode, io_service_t service, const char *key, bool existing, double tMs)
{
    io_name_t className = "";
    IOObjectGetClass(service, className);
    uint64_t entry = 0;
    IORegistryEntryGetRegistryEntryID(service, &entry);
    char transport[48], name[48], tail[6];
    const char *form = pbp_addr_text_form(registryString(service, CFSTR(kIOHIDSerialNumberKey)).UTF8String, tail);
    printf("piano-bt-path1 %s: %s=1 existing=%u class=%s entry=0x%llx transport=%s usage_page=0x%lx usage=0x%lx vendor=0x%lx "
           "product=0x%lx match_key=%s t_ms=%.0f name=%s serial_form=%s serial_tail=%s\n", mode,
           strcmp(key, "none") ? "hid_device" : "bt_hid_other", existing, className, (unsigned long long)entry,
           token(registryString(service, CFSTR(kIOHIDTransportKey)), transport, sizeof transport),
           registryNumber(service, CFSTR(kIOHIDPrimaryUsagePageKey)), registryNumber(service, CFSTR(kIOHIDPrimaryUsageKey)),
           registryNumber(service, CFSTR(kIOHIDVendorIDKey)), registryNumber(service, CFSTR(kIOHIDProductIDKey)), key, tMs,
           token(registryString(service, CFSTR(kIOHIDProductKey)), name, sizeof name), form, tail);
}
/* Bluetooth-transport IOHIDDevices now, and how many of them name the target. */
static unsigned countHid(const uint8_t address[6], unsigned *targetCount)
{
    unsigned bluetooth = 0;
    *targetCount = 0;
    io_iterator_t iterator = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching(kIOHIDDeviceKey), &iterator) != KERN_SUCCESS) return 0;
    for (io_service_t s; (s = IOIteratorNext(iterator)); IOObjectRelease(s)) {
        char key[80];
        bluetooth += bluetoothTransport(s);
        *targetCount += hidNames(s, address, key, sizeof key);
    }
    IOObjectRelease(iterator);
    return bluetooth;
}
static double hidIdleMs(void)
{
    io_service_t system = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOHIDSystem"));
    if (!system) return -1;
    id value = CFBridgingRelease(IORegistryEntryCreateCFProperty(system, CFSTR("HIDIdleTime"), kCFAllocatorDefault, 0));
    IOObjectRelease(system);
    return [value isKindOfClass:[NSNumber class]] ? [value unsignedLongLongValue] / 1e6 : -1;
}

/* IOKit arrival/removal of IOHIDDevices that name the target. */
@interface PianoBtHidWatcher : NSObject
@property(nonatomic, copy) NSString *mode;
@property(nonatomic, strong) NSDate *t0;
@property(nonatomic) uint64_t targetEntry;  /* nonzero: select this registry entry ID instead of the address */
@property(nonatomic) unsigned arrived, existing, removed, otherBluetoothArrived;
@property(nonatomic, strong) NSMutableSet<NSNumber *> *entries;
@property(nonatomic, copy) void (^onTarget)(io_service_t service, bool existing);
/* --hid-watch by address: no IOHIDDevice names it -> the one Bluetooth IOHIDDevice whose Product is nameSource()'s name */
@property(nonatomic) bool allowFallback;
@property(nonatomic, copy) NSString *(^nameSource)(const char **source);
@property(nonatomic) unsigned bluetoothSeen, fallbackCandidates;
@property(nonatomic) bool fallbackUsed, fallbackReported, fallbackAsked;
@property(nonatomic, copy) NSString *fallbackName;
@property(nonatomic) const char *fallbackSource;   /* a string literal of nameSource's */
@property(nonatomic, strong) NSMutableSet<NSNumber *> *seen;
@property(nonatomic, strong) NSMutableArray<NSDictionary *> *bluetoothOthers;   /* entry, product, existing */
- (bool)armWithTarget:(const uint8_t *)address;
- (void)disarm;
@end
@implementation PianoBtHidWatcher {
    uint8_t _target[6];
    IONotificationPortRef _port;
    io_iterator_t _added, _gone;
}
- (bool)selects:(io_service_t)service entry:(uint64_t)entry key:(char *)key capacity:(size_t)capacity
{
    if (self.targetEntry) {
        snprintf(key, capacity, "entry");
        return entry == self.targetEntry;
    }
    return hidNames(service, _target, key, capacity);
}
- (void)drain:(io_iterator_t)iterator existing:(bool)existing
{
    for (io_service_t s; (s = IOIteratorNext(iterator)); IOObjectRelease(s)) {
        char key[80];
        uint64_t entry = 0;
        IORegistryEntryGetRegistryEntryID(s, &entry);
        if ([self.seen containsObject:@(entry)]) continue;
        [self.seen addObject:@(entry)];
        const bool bluetooth = bluetoothTransport(s);
        self.bluetoothSeen += bluetooth;
        if (![self selects:s entry:entry key:key capacity:sizeof key]) {
            /* A Bluetooth HID device that names no address (already there, or appearing during the window): printed with its
             * entry ID, name and SerialNumber shape, so --hid-watch entry=0x... can select it if the HID host keeps the address
             * out of the registry; kept for the Product fallback. */
            if (bluetooth) {
                if (!existing) self.otherBluetoothArrived += 1;
                printHid(self.mode.UTF8String, s, "none", existing, msSince(self.t0));
                NSString *product = registryString(s, CFSTR(kIOHIDProductKey)) ?: @"";
                [self.bluetoothOthers addObject:@{@"entry": @(entry), @"product": product, @"existing": @(existing)}];
            }
            continue;
        }
        if ([self.entries containsObject:@(entry)]) continue;
        [self.entries addObject:@(entry)];
        if (existing) self.existing += 1;
        else self.arrived += 1;
        printHid(self.mode.UTF8String, s, key, existing, msSince(self.t0));
        if (self.onTarget) self.onTarget(s, existing);
    }
}
- (void)gone:(io_iterator_t)iterator
{
    for (io_service_t s; (s = IOIteratorNext(iterator)); IOObjectRelease(s)) {
        uint64_t entry = 0;
        IORegistryEntryGetRegistryEntryID(s, &entry);
        if (![self.entries containsObject:@(entry)]) continue;
        self.removed += 1;
        printf("piano-bt-path1 %s: hid_device_gone=1 entry=0x%llx t_ms=%.0f\n", self.mode.UTF8String, (unsigned long long)entry,
               msSince(self.t0));
    }
}
/* No IOHIDDevice names the address: the one Bluetooth IOHIDDevice whose Product is the target's name (pbp_hid_fallback_ok). */
- (void)tryFallback
{
    if (!self.allowFallback || self.fallbackUsed || self.existing + self.arrived > 0) return;
    if (!self.bluetoothOthers.count) {
        if (!self.fallbackReported)
            printf("piano-bt-path1 %s: fallback=0 name_source=skipped candidates=0 bt_hid_seen=%u t_ms=%.0f\n", self.mode.UTF8String,
                   self.bluetoothSeen, msSince(self.t0));
        self.fallbackReported = true;
        return;
    }
    if (!self.fallbackAsked && self.nameSource) {
        const char *source = "none";
        self.fallbackName = self.nameSource(&source);
        self.fallbackSource = source;
    }
    self.fallbackAsked = true;
    NSString *want = self.fallbackName;
    const char *source = self.fallbackSource ?: "none";
    unsigned candidates = 0;
    NSDictionary *pick = nil;
    for (NSDictionary *d in self.bluetoothOthers) {
        if (pbp_product_matches([d[@"product"] UTF8String], want.UTF8String)) {
            candidates += 1;
            pick = d;
        }
    }
    self.fallbackCandidates = candidates;
    char name[48];
    if (!pbp_hid_fallback_ok(self.existing + self.arrived, candidates)) {
        if (!self.fallbackReported || candidates > 1)
            printf("piano-bt-path1 %s: fallback=0 name_source=%s name=%s candidates=%u bt_hid_seen=%u t_ms=%.0f%s\n", self.mode.UTF8String,
                   source, token(want, name, sizeof name), candidates, self.bluetoothSeen, msSince(self.t0),
                   candidates > 1 ? " (several: select one with entry=0x...)" : "");
        self.fallbackReported = true;
        return;
    }
    const uint64_t entry = [pick[@"entry"] unsignedLongLongValue];
    const bool existing = [pick[@"existing"] boolValue];
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IORegistryEntryIDMatching(entry));
    if (!s) {
        printf("piano-bt-path1 %s: fallback=0 name_source=%s candidates=1 entry=0x%llx gone=1 t_ms=%.0f\n", self.mode.UTF8String, source,
               (unsigned long long)entry, msSince(self.t0));
        return;
    }
    self.fallbackUsed = true;
    self.fallbackReported = true;
    [self.entries addObject:@(entry)];
    if (existing) self.existing += 1;
    else self.arrived += 1;
    printf("piano-bt-path1 %s: fallback=1 name_source=%s name=%s candidates=1 entry=0x%llx t_ms=%.0f\n", self.mode.UTF8String, source,
           token(want, name, sizeof name), (unsigned long long)entry, msSince(self.t0));
    printHid(self.mode.UTF8String, s, "fallback.product", existing, msSince(self.t0));
    if (self.onTarget) self.onTarget(s, existing);
    IOObjectRelease(s);
}
static void hidAdded(void *context, io_iterator_t iterator)
{
    PianoBtHidWatcher *w = (__bridge PianoBtHidWatcher *)context;
    [w drain:iterator existing:false];
    [w tryFallback];
}
static void hidGone(void *context, io_iterator_t iterator) { [(__bridge PianoBtHidWatcher *)context gone:iterator]; }
- (bool)armWithTarget:(const uint8_t *)address
{
    if (address) memcpy(_target, address, 6);
    else memset(_target, 0, 6);
    self.entries = [NSMutableSet set];
    self.seen = [NSMutableSet set];
    self.bluetoothOthers = [NSMutableArray array];
    _port = IONotificationPortCreate(kIOMainPortDefault);
    if (!_port) return false;
    CFRunLoopAddSource(CFRunLoopGetCurrent(), IONotificationPortGetRunLoopSource(_port), kCFRunLoopDefaultMode);
    kern_return_t a = IOServiceAddMatchingNotification(_port, kIOFirstMatchNotification, IOServiceMatching(kIOHIDDeviceKey), hidAdded,
                                                       (__bridge void *)self, &_added);
    kern_return_t g = IOServiceAddMatchingNotification(_port, kIOTerminatedNotification, IOServiceMatching(kIOHIDDeviceKey), hidGone,
                                                       (__bridge void *)self, &_gone);
    if (a == KERN_SUCCESS) [self drain:_added existing:true];
    if (g == KERN_SUCCESS) [self gone:_gone];
    /* The registered IOHIDDevices once more (one still matching is not in the first-match list yet); each entry is taken once. */
    io_iterator_t all = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching(kIOHIDDeviceKey), &all) == KERN_SUCCESS) {
        [self drain:all existing:true];
        IOObjectRelease(all);
    }
    [self tryFallback];
    return a == KERN_SUCCESS;
}
- (void)disarm
{
    if (_added) IOObjectRelease(_added);
    if (_gone) IOObjectRelease(_gone);
    if (_port) {
        CFRunLoopRemoveSource(CFRunLoopGetCurrent(), IONotificationPortGetRunLoopSource(_port), kCFRunLoopDefaultMode);
        IONotificationPortDestroy(_port);
    }
    _added = _gone = IO_OBJECT_NULL;
    _port = NULL;
    self.onTarget = nil;
}
@end

/* --hid-connect ADDRESS SECONDS [page|wait|l2cap] */
@interface PianoBtHidConnect : NSObject
@property(nonatomic, strong) NSDate *t0;
@property(nonatomic) BOOL connectDone, ctrlDone, intrDone;
@property(nonatomic) IOReturn connectStatus, ctrlStatus, intrStatus;
@property(nonatomic, strong) IOBluetoothL2CAPChannel *ctrl, *intr;
@property(nonatomic) unsigned long ctrlPackets, closed;
@end
@implementation PianoBtHidConnect {
@public
    struct pbp_hid_state _hid;
}
- (void)connectionComplete:(IOBluetoothDevice *)device status:(IOReturn)status
{
    (void)device;
    self.connectStatus = status;
    self.connectDone = YES;
    printf("piano-bt-path1 hid-connect: connection_complete=1 status=0x%08x t_ms=%.0f\n", status, msSince(self.t0));
}
- (void)l2capChannelOpenComplete:(IOBluetoothL2CAPChannel *)channel status:(IOReturn)error
{
    const unsigned psm = channel.PSM;
    if (psm == kBluetoothL2CAPPSMHIDControl) { self.ctrlStatus = error; self.ctrlDone = YES; }
    if (psm == kBluetoothL2CAPPSMHIDInterrupt) { self.intrStatus = error; self.intrDone = YES; }
    printf("piano-bt-path1 hid-connect: l2cap_open=1 psm=0x%02x status=0x%08x mtu=%u t_ms=%.0f\n", psm, error,
           (unsigned)channel.outgoingMTU, msSince(self.t0));
}
- (void)l2capChannelData:(IOBluetoothL2CAPChannel *)channel data:(void *)data length:(size_t)length
{
    char hex[2 * 16 + 1] = "";
    for (size_t i = 0; i < length && i < 16; i++) snprintf(hex + 2 * i, 3, "%02x", ((const uint8_t *)data)[i]);
    if (channel.PSM == kBluetoothL2CAPPSMHIDInterrupt) {
        pbp_hid_report(&_hid, data, length);
        if (_hid.reports <= 8)
            printf("piano-bt-path1 hid-connect: report=%lu bytes=%zu hex=%s t_ms=%.0f\n", _hid.reports, length, hex, msSince(self.t0));
    } else {
        self.ctrlPackets += 1;
        printf("piano-bt-path1 hid-connect: control_rx=%lu bytes=%zu hex=%s t_ms=%.0f\n", self.ctrlPackets, length, hex, msSince(self.t0));
    }
}
- (void)l2capChannelClosed:(IOBluetoothL2CAPChannel *)channel
{
    self.closed += 1;
    printf("piano-bt-path1 hid-connect: l2cap_closed=1 psm=0x%02x t_ms=%.0f\n", (unsigned)channel.PSM, msSince(self.t0));
}
@end

static bool waitFor(BOOL (^done)(void), NSDate *until)
{
    while (!done() && [until timeIntervalSinceNow] > 0) spin(0.05);
    return done();
}
static int hidConnect(int argc, const char *argv[])
{
    uint8_t target[6];
    long seconds = argc == 4 || argc == 5 ? pbp_bounded(argv[3], 5, 120) : 0;
    const char *how = argc == 5 ? argv[4] : "page";
    const bool l2cap = !strcmp(how, "l2cap"), waitOnly = !strcmp(how, "wait");
    if (!seconds || !pbp_parse_addr(argv[2], target) || (!l2cap && !waitOnly && strcmp(how, "page"))) return usage();
    signal(SIGALRM, deadline);
    alarm((unsigned)(seconds + 40));
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (!authorized("hid-connect")) return 5;
    if (controllerPower("hid-connect") != 1) {
        puts("piano-bt-path1 hid-connect: complete=1 controller_not_powered=1 hid_devices=0");
        return 3;
    }
    IOBluetoothDevice *device = deviceFor(target);
    if (!device) {
        puts("piano-bt-path1 hid-connect: complete=1 bad_address=1 hid_devices=0");
        return 2;
    }
    printf("piano-bt-path1 hid-connect: mode=%s paired=%u connected=%u hid_profile=%d configured_hid=%d reconnect_initiate=%d "
           "normally_connectable=%d virtual_cable=%d boot_device=%d services=%lu\n", how, device.isPaired, device.isConnected,
           privateFlag(device, @"HIDProfileSupported"), privateFlag(device, @"isConfiguredHIDDevice"),
           privateFlag(device, @"HIDReconnectInitiate"), privateFlag(device, @"HIDNormallyConnectable"),
           privateFlag(device, @"HIDSupportsVirtualCable"), privateFlag(device, @"HIDBootDevice"), (unsigned long)device.services.count);
    unsigned targetBefore = 0, targetAfter = 0;
    const unsigned bluetoothBefore = countHid(target, &targetBefore);
    printf("piano-bt-path1 hid-connect: bt_hid_before=%u target_hid_before=%u\n", bluetoothBefore, targetBefore);
    PianoBtHidConnect *h = [PianoBtHidConnect new];
    h.t0 = [NSDate date];
    PianoBtHidWatcher *watcher = [PianoBtHidWatcher new];
    watcher.mode = @"hid-connect";
    watcher.t0 = h.t0;
    const bool armed = [watcher armWithTarget:target];
    NSDate *until = [NSDate dateWithTimeIntervalSinceNow:(double)seconds];
    IOReturn opened = kIOReturnNotOpen;
    const bool wasConnected = device.isConnected;
    if (waitOnly || wasConnected) {
        h.connectDone = wasConnected;
    } else {
        /* Page timeout in 0.625 ms slots, at most 0xffff (40.96 s); the radio's open problem is the reason for the long page. */
        const BluetoothHCIPageTimeout slots = (BluetoothHCIPageTimeout)MIN(0xffffL, seconds * 1600L);
        opened = [device openConnection:h withPageTimeout:slots authenticationRequired:YES];
        printf("piano-bt-path1 hid-connect: open=0x%08x page_timeout_slots=%u t_ms=%.0f\n", opened, (unsigned)slots, msSince(h.t0));
        if (opened == kIOReturnSuccess) waitFor(^BOOL { return h.connectDone; }, until);
    }
    const bool linked = (h.connectDone && h.connectStatus == kIOReturnSuccess) || device.isConnected;
    printf("piano-bt-path1 hid-connect: linked=%u connect_status=0x%08x already_connected=%u t_ms=%.0f\n", linked, h.connectStatus,
           wasConnected, msSince(h.t0));
    IOReturn ctrlStart = kIOReturnNotOpen, intrStart = kIOReturnNotOpen;
    if (l2cap && linked) {
        IOBluetoothL2CAPChannel *channel = nil;
        ctrlStart = [device openL2CAPChannelAsync:&channel withPSM:kBluetoothL2CAPPSMHIDControl delegate:h];
        h.ctrl = channel;
        if (ctrlStart == kIOReturnSuccess) waitFor(^BOOL { return h.ctrlDone; }, until);
        if (h.ctrlDone && h.ctrlStatus == kIOReturnSuccess) {
            channel = nil;
            intrStart = [device openL2CAPChannelAsync:&channel withPSM:kBluetoothL2CAPPSMHIDInterrupt delegate:h];
            h.intr = channel;
            if (intrStart == kIOReturnSuccess) waitFor(^BOOL { return h.intrDone; }, until);
        }
        printf("piano-bt-path1 hid-connect: ctrl_start=0x%08x ctrl_status=0x%08x intr_start=0x%08x intr_status=0x%08x t_ms=%.0f\n",
               ctrlStart, h.ctrlStatus, intrStart, h.intrStatus, msSince(h.t0));
        if (h.intrDone && h.intrStatus == kIOReturnSuccess) {
            puts("piano-bt-path1 hid-connect: l2cap_ready=1 (send the peer's reports now)");
            while ([until timeIntervalSinceNow] > 0) spin(0.05);
        }
    } else if (linked || waitOnly) {
        /* macOS's HID host owns the channels: wait for its IOHIDDevice, then 2 s for a second one (keyboard + mouse). */
        if (waitFor(^BOOL { return watcher.arrived > 0 || (watcher.existing > 0 && device.isConnected); }, until))
            waitFor(^BOOL { return NO; }, [NSDate dateWithTimeIntervalSinceNow:MIN(2.0, MAX(0.0, [until timeIntervalSinceNow]))]);
    }
    const unsigned bluetoothAfter = countHid(target, &targetAfter);
    const struct pbp_hid_state *s = &h->_hid;
    printf("piano-bt-path1 hid-connect: complete=1 mode=%s armed=%u paired=%u linked=%u connected=%u open=0x%08x connect_status=0x%08x "
           "hid_arrived=%u hid_existing=%u hid_gone=%u bt_hid_other_arrived=%u bt_hid_after=%u target_hid_after=%u l2cap_ctrl=0x%08x "
           "l2cap_intr=0x%08x "
           "input_reports=%lu keyboard_reports=%lu key_downs=%lu text=%s mouse_reports=%lu dx=%ld dy=%ld buttons=%lu t_ms=%.0f\n",
           how, armed, device.isPaired, linked, device.isConnected, opened, h.connectStatus, watcher.arrived, watcher.existing,
           watcher.removed, watcher.otherBluetoothArrived, bluetoothAfter, targetAfter, h.ctrlDone ? h.ctrlStatus : ctrlStart, h.intrDone ? h.intrStatus : intrStart,
           s->reports, s->keyboard_reports, s->key_downs, s->text, s->mouse_reports, s->dx, s->dy, s->button_presses, msSince(h.t0));
    if (l2cap) {
        if (h.intr) [h.intr closeChannel];
        if (h.ctrl) [h.ctrl closeChannel];
        spin(0.5);
        if (!wasConnected && device.isConnected) (void)[device closeConnection];
        spin(0.5);
    }
    /* Otherwise the link stays up: it belongs to macOS's HID host now (--hid-watch reads it). */
    [watcher disarm];
    alarm(0);
    if (l2cap) return h.intrDone && h.intrStatus == kIOReturnSuccess ? 0 : 4;
    return watcher.arrived || (watcher.existing && device.isConnected) ? 0 : 4;
}

/* --hid-watch ADDRESS|entry=0xID SECONDS: IOKit only. Opens (not seizes) the IOHIDDevices that name the address, or the one
 * registry entry (a bt_hid_other line of --hid-connect: a Bluetooth HID device without the address in the registry), and counts
 * their input values: keyboard key downs decoded to text (US layout), mouse X/Y/wheel sums and button presses. Also polls IOHIDSystem's
 * HIDIdleTime (reset by any HID event) as the GUI-free known-positive. */
@interface PianoBtHidWatch : NSObject
@property(nonatomic, strong) NSDate *t0;
@property(nonatomic, strong) NSMutableArray *devices;
@property(nonatomic) unsigned opened, refused;
@property(nonatomic) IOReturn lastOpen;
@property(nonatomic) unsigned long values, keyDowns, mouseValues, buttonPresses;
@property(nonatomic) long dx, dy, wheel;
@property(nonatomic) int shift;
@end
@implementation PianoBtHidWatch {
@public
    char _text[256];
}
- (void)page:(uint32_t)page usage:(uint32_t)usage value:(CFIndex)value
{
    self.values += 1;
    if (page == kHIDPage_KeyboardOrKeypad) {
        if (usage == kHIDUsage_KeyboardLeftShift || usage == kHIDUsage_KeyboardRightShift) {
            self.shift = value ? self.shift | (usage == kHIDUsage_KeyboardLeftShift ? 1 : 2)
                               : self.shift & ~(usage == kHIDUsage_KeyboardLeftShift ? 1 : 2);
        } else if (usage >= 0x04 && usage <= 0x65 && value == 1) {
            self.keyDowns += 1;
            int ch = pbp_usage_char(usage, self.shift != 0);
            if (ch) pbp_text_append(_text, sizeof _text, ch);
        }
    } else if (page == kHIDPage_GenericDesktop) {
        if (usage == kHIDUsage_GD_X) { self.dx += value; self.mouseValues += 1; }
        if (usage == kHIDUsage_GD_Y) { self.dy += value; self.mouseValues += 1; }
        if (usage == kHIDUsage_GD_Wheel) self.wheel += value;
    } else if (page == kHIDPage_Button && value) {
        self.buttonPresses += 1;
    }
}
@end
static void hidValue(void *context, IOReturn result, void *sender, IOHIDValueRef value)
{
    (void)result; (void)sender;
    IOHIDElementRef element = IOHIDValueGetElement(value);
    [(__bridge PianoBtHidWatch *)context page:IOHIDElementGetUsagePage(element) usage:IOHIDElementGetUsage(element)
                                          value:IOHIDValueGetIntegerValue(value)];
}
static int hidWatch(int argc, const char *argv[])
{
    uint8_t target[6];
    uint64_t entry = 0;
    long seconds = argc == 4 || argc == 5 ? pbp_bounded(argv[3], 5, 300) : 0;
    NSString *productArg = nil;
    if (argc == 5) {
        if (strncmp(argv[4], "product=", 8) || !argv[4][8] || strlen(argv[4] + 8) > 64) return usage();
        productArg = [NSString stringWithUTF8String:argv[4] + 8];
        if (!productArg) return usage();
    }
    if (seconds && !strncmp(argv[2], "entry=0x", 8)) {
        char *end = NULL;
        entry = strtoull(argv[2] + 8, &end, 16);
        if (!end || *end || !entry || productArg) return usage();
    } else if (!seconds || !pbp_parse_addr(argv[2], target)) {
        return usage();
    }
    signal(SIGALRM, deadline);
    alarm((unsigned)(seconds + 30));
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("piano-bt-path1 hid-watch: started=1 seconds=%ld by=%s\n", seconds, entry ? "entry" : "address");
    PianoBtHidWatch *w = [PianoBtHidWatch new];
    w.t0 = [NSDate date];
    w.devices = [NSMutableArray array];
    PianoBtHidWatcher *watcher = [PianoBtHidWatcher new];
    watcher.mode = @"hid-watch";
    watcher.t0 = w.t0;
    watcher.targetEntry = entry;
    watcher.allowFallback = entry == 0;
    /* The target's name, asked only when no IOHIDDevice names the address and a Bluetooth one exists: product=NAME, else
     * IOBluetooth's cached name for the address (no remote-name request), only with the Bluetooth grant (no TCC dialog). */
    NSData *targetBytes = entry ? nil : [NSData dataWithBytes:target length:6];
    watcher.nameSource = ^NSString *(const char **source) {
        if (productArg) { *source = "argument"; return productArg; }
        if (!targetBytes) { *source = "none"; return nil; }
        if (CBManager.authorization != CBManagerAuthorizationAllowedAlways) { *source = "unauthorized"; return nil; }
        NSString *name = deviceFor(targetBytes.bytes).name;
        *source = name.length ? "bluetooth" : "bluetooth-unnamed";
        return name;
    };
    __weak PianoBtHidWatch *weak = w;
    watcher.onTarget = ^(io_service_t service, bool existing) {
        (void)existing;
        PianoBtHidWatch *watch = weak;
        IOHIDDeviceRef hid = IOHIDDeviceCreate(kCFAllocatorDefault, service);
        if (!watch || !hid) return;
        IOReturn r = IOHIDDeviceOpen(hid, kIOHIDOptionsTypeNone);
        watch.lastOpen = r;
        printf("piano-bt-path1 hid-watch: open=0x%08x not_permitted=%u t_ms=%.0f\n", r, r == kIOReturnNotPermitted, msSince(watch.t0));
        if (r != kIOReturnSuccess) {
            watch.refused += 1;
            CFRelease(hid);
            return;
        }
        watch.opened += 1;
        IOHIDDeviceRegisterInputValueCallback(hid, hidValue, (__bridge void *)watch);
        IOHIDDeviceScheduleWithRunLoop(hid, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
        [watch.devices addObject:CFBridgingRelease(hid)];
    };
    const bool armed = [watcher armWithTarget:entry ? NULL : target];
    const double idleStart = hidIdleMs();
    double idleMin = idleStart, idlePrevious = idleStart;
    unsigned long idleResets = 0;
    NSDate *until = [NSDate dateWithTimeIntervalSinceNow:(double)seconds];
    while ([until timeIntervalSinceNow] > 0) {
        spin(0.1);
        const double idle = hidIdleMs();
        if (idle >= 0 && (idleMin < 0 || idle < idleMin)) idleMin = idle;
        if (idle >= 0 && idlePrevious >= 0 && idle + 50 < idlePrevious) idleResets += 1;
        idlePrevious = idle;
    }
    for (id device in w.devices) {
        IOHIDDeviceRef hid = (__bridge IOHIDDeviceRef)device;
        IOHIDDeviceRegisterInputValueCallback(hid, NULL, NULL);
        IOHIDDeviceUnscheduleFromRunLoop(hid, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
        IOHIDDeviceClose(hid, kIOHIDOptionsTypeNone);
    }
    [watcher disarm];
    printf("piano-bt-path1 hid-watch: complete=1 armed=%u devices=%u opened=%u refused=%u last_open=0x%08x values=%lu key_downs=%lu "
           "text=%s mouse_values=%lu dx=%ld dy=%ld wheel=%ld buttons=%lu idle_start_ms=%.0f idle_min_ms=%.0f idle_resets=%lu seconds=%ld"
           " fallback=%u bt_hid_seen=%u\n",
           armed, watcher.existing + watcher.arrived, w.opened, w.refused, w.lastOpen, w.values, w.keyDowns, w->_text, w.mouseValues, w.dx,
           w.dy, w.wheel, w.buttonPresses, idleStart, idleMin, idleResets, seconds, watcher.fallbackUsed, watcher.bluetoothSeen);
    alarm(0);
    return w.values ? 0 : 4;
}
int main(int argc, const char *argv[])
{
    @autoreleasepool {
        if (argc >= 3 && (!strcmp(argv[1], "--le-read") || !strcmp(argv[1], "--le-pair"))) return leRead(argc, argv);
        if (argc >= 3 && !strcmp(argv[1], "--le-rssi")) return leRssi(argc, argv);
        if (argc >= 4 && !strcmp(argv[1], "--classic-sdp")) return classicSdp(argc, argv);
        if (argc >= 2 && !strcmp(argv[1], "--paired")) return pairedList(argc, argv);
        if (argc >= 3 && !strcmp(argv[1], "--pair")) return pairDevice(argc, argv);
        if (argc >= 3 && !strcmp(argv[1], "--unpair")) return unpairDevice(argc, argv);
        if (argc >= 4 && !strcmp(argv[1], "--hid-connect")) return hidConnect(argc, argv);
        if (argc >= 4 && !strcmp(argv[1], "--hid-watch")) return hidWatch(argc, argv);
        bool scan = argc == 3 && !strcmp(argv[1], "--scan");
        if (!scan && !(argc == 2 && !strcmp(argv[1], "--status"))) return usage();
        char *end = NULL;
        long seconds = scan ? strtol(argv[2], &end, 10) : 0;
        if (scan && (!end || *end || seconds < 1 || seconds > 30)) return usage();
        /* Also bound any synchronous framework initialization waiting for daemon IPC. */
        signal(SIGALRM, deadline);
        alarm((unsigned)(2 * seconds + 40));
        setvbuf(stdout, NULL, _IOLBF, 0);
        printf("piano-bt-path1 probe: started=1 scan=%u\n", scan);
        // Preflight before defaultController: its coordinator allocates managers
        // too. If this process's scoped grant is refused, never open a grant dialog.
        CBManagerAuthorization initialAuthorization = CBManager.authorization;
        printf("piano-bt-path1 probe: initial_authorization=%ld\n", (long)initialAuthorization);
        if (initialAuthorization != CBManagerAuthorizationAllowedAlways) {
            puts("piano-bt-path1 probe: le_skipped_client_policy=1 client_initialization_skipped=1");
            if (scan) puts("piano-bt-path1 scan: complete=1 client_policy_unavailable=1 classic_reports=0 le_reports=0");
            return 5;
        }
        IOBluetoothHostController *controller = [IOBluetoothHostController defaultController];
        NSInteger power = controller ? controller.powerState : -1;
        printf("piano-bt-path1 probe: default_object=%u power=%ld\n", controller != nil, (long)power);
        if (!scan) return power == 1 ? 0 : 3;
        if (power != 1) {
            puts("piano-bt-path1 scan: complete=1 controller_not_powered=1 classic_reports=0 le_reports=0");
            return 3;
        }
        PianoBtProbe *probe = [PianoBtProbe new];
        probe.leSeen = [NSMutableSet set];
        probe.inquiry = [IOBluetoothDeviceInquiry inquiryWithDelegate:probe];
        probe.inquiry.updateNewDeviceNames = NO;
        probe.inquiry.inquiryLength = (uint8_t)seconds;
        HciCounters hciBefore = hciCounters();
        IOReturn started = [probe.inquiry start];
        printf("piano-bt-path1 probe: classic_start=0x%08x window_s=%ld\n", started, seconds);
        /* Do not conclude early: native inquiry completion may be throttled. */
        spin((double)seconds);
        if (started == kIOReturnSuccess && !probe.classicComplete) (void)[probe.inquiry stop];
        spin(0.2);
        CBManagerAuthorization authorization = CBManager.authorization;
        bool leAuthorized = authorization == CBManagerAuthorizationAllowedAlways;
        if (leAuthorized) {
            probe.central = [[CBCentralManager alloc] initWithDelegate:probe queue:nil
                options:@{CBCentralManagerOptionShowPowerAlertKey:@NO}];
            NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:5.0];
            while (probe.central.state == CBManagerStateUnknown && [deadline timeIntervalSinceNow] > 0) spin(0.05);
            if (probe.central.state == CBManagerStatePoweredOn) {
                [probe.central scanForPeripheralsWithServices:nil options:@{CBCentralManagerScanOptionAllowDuplicatesKey:@YES}];
                probe.leStarted = YES;
                spin((double)seconds);
                [probe.central stopScan];
            }
        } else {
            /* In particular, do not open an unattended TCC grant dialog. */
            printf("piano-bt-path1 probe: le_authorization=%ld le_skipped_client_policy=1\n", (long)authorization);
        }
        /* classic_started and classic_error are kept for older parsers: on 27.3 they are always 0 and 1 (see hciCounters). Whether
         * the search ran is classic_api_start (the framework took it), classic_daemon_stops and the hci_* line below. */
        printf("piano-bt-path1 scan: complete=1 classic_started=%u classic_reports=%lu classic_error=0x%08x le_started=%u le_reports=%lu le_unique=%lu client_authorized=%u"
               " classic_api_start=0x%08x classic_daemon_stops=%lu\n",
            (unsigned)probe.classicStarted, (unsigned long)probe.classicReports, probe.classicError,
            (unsigned)probe.leStarted, (unsigned long)probe.leReports, (unsigned long)probe.leSeen.count, (unsigned)leAuthorized,
            started, (unsigned long)probe.classicDaemonStops);
        printHci("scan", hciBefore, true);
        probe.inquiry.delegate = nil;
        probe.central.delegate = nil;
        alarm(0);
        return probe.classicReports || probe.leReports ? 0 : leAuthorized ? 4 : 5;
    }
}
