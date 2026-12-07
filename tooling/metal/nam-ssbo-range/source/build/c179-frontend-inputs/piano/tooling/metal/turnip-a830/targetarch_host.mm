// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host check of frontend 0019: the device's targetDeviceArchitecture and the 0xCAFEBABE device-slice containers in the library
// path, on the staged plugin's device over the hostsim (as xr10_host):
//
//   targetarch_host PLUGIN_EXECUTABLE TURNIP_DYLIB CACHE_DIR
//
// MTLAssetUpgraderD composes the archive slice id from the device's targetDeviceArchitecture (cpuType | subType << 32) and holds it
// against every device-slice metallib's fat entries; the same files arrive through newLibraryWith*, which Metal itself refuses with
// MTLLibraryErrorDomain Code=1 "This library does not have a compatible AIR slice for this device" when their fat has no AIR slice.
// Checked here, on the plugin's own device:
//   the device answers targetDeviceArchitecture with a real MTLTargetDeviceArchitecture (cpuType 0x01000013, the device-slice
//   archives' own cputype; subType 0x130, an Adreno id outside Apple's 0x53..0x252 set; driverVersion 0, versionCombined 0);
//   a 0xCAFEBABE fat built in memory around loadable library bytes (the bridge's own AIR fixture, or a library compiled from
//   source on this device) with an AIR slice (cputype 0x01000017) loads, raw as it is or unwrapped from its Mach-O
//   __TEXT,__metallib section, a GPU-ISA slice (0x01000013/0x163, the system archives' shape) ahead of it is skipped, and the
//   same load works from a file through newLibraryWithFile:;
//   a fat of twenty GPU-ISA-only slices (Apple's own subtype set, RenderBox's archive.metallib and IconRendering's
//   binary.metallib's shape) is refused with the exact error - domain, code and the byte-exact string - and so are a truncated
//   fat table, a forged slice count, a slice named beyond the file, a Mach-O AIR slice without a __metallib section and one
//   whose load commands overrun their slice: each refused without reading a byte out of bounds.
// Exit 0 when all hold. Output: every check as its own PASS/FAIL line, then `PASS: targetarch host` or `FAILED: N`.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <mach-o/loader.h>
#include <objc/runtime.h>
#include <objc/message.h>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <vector>

using Open = id (*)(const char *, const char *, uint64_t, void (*)(const char *, const char *));
using FixtureAir = const void *(*)(size_t *);

static unsigned gFailures;
#define CHECK(cond, ...) do { if (!(cond)) { ++gFailures; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)
static void missing(const char *cls, const char *selector) { fprintf(stderr, "missing: %s %s\n", cls, selector); }

// Apple's twenty device-slice subtypes, one per GPU generation (RenderBox's archive.metallib fat_archs, hex-enumerated on the
// host's 27.2 copies; cputype 0x01000013 each). The device's subType must sit outside this set, so no slice ever claims it.
static const uint32_t kAppleSubTypes[] = {0x53, 0x73, 0xa3, 0xb3, 0x113, 0x123, 0x142, 0x143, 0x153, 0x163,
                                          0x183, 0x192, 0x193, 0x1a3, 0x1b2, 0x1c3, 0x1d3, 0x1f2, 0x212, 0x252};
static const uint32_t kAirCpuType = 0x01000017, kGpuCpuType = 0x01000013;

static void put32be(std::vector<uint8_t> &out, size_t at, uint32_t v) {
    out[at] = (uint8_t)(v >> 24); out[at + 1] = (uint8_t)(v >> 16); out[at + 2] = (uint8_t)(v >> 8); out[at + 3] = (uint8_t)v;
}
static void put32le(std::vector<uint8_t> &out, size_t at, uint32_t v) {
    out[at] = (uint8_t)v; out[at + 1] = (uint8_t)(v >> 8); out[at + 2] = (uint8_t)(v >> 16); out[at + 3] = (uint8_t)(v >> 24);
}
static void put64le(std::vector<uint8_t> &out, size_t at, uint64_t v) {
    put32le(out, at, (uint32_t)v); put32le(out, at + 4, (uint32_t)(v >> 32));
}

// A minimal MH_BUNDLE: one LC_SEGMENT_64 (__TEXT) with one section, its data (the metallib bytes when hasMetallib, else a
// dummy __text) right after the load commands - the shape of every slice of the system archives, MH_BUNDLE, cputype 0x01000013.
static std::vector<uint8_t> machoWithSection(const uint8_t *data, size_t length, const char *section) {
    const uint32_t headerSize = 32, segmentSize = 72, sectionSize = 80;
    const uint32_t cmdSize = segmentSize + sectionSize, dataAt = headerSize + cmdSize;
    std::vector<uint8_t> out(dataAt + length, 0);
    put32le(out, 0, MH_MAGIC_64);          // magic
    put32le(out, 4, kGpuCpuType);          // cputype, as the system archives' slices carry
    put32le(out, 12, MH_BUNDLE);           // filetype
    put32le(out, 16, 1);                   // ncmds
    put32le(out, 20, cmdSize);             // sizeofcmds
    put32le(out, 28, 0);                   // flags (cpusubtype at 8 stays zero: the slice id lives in its fat_arch)
    put32le(out, headerSize, LC_SEGMENT_64);
    put32le(out, headerSize + 4, cmdSize);
    memcpy(out.data() + headerSize + 8, "__TEXT", strlen("__TEXT") + 1);   // segname (the vector is zero-filled: the name NUL-padded)
    put32le(out, headerSize + 64, 1);      // nsects
    memcpy(out.data() + headerSize + segmentSize, section, strlen(section) + 1);       // sectname
    memcpy(out.data() + headerSize + segmentSize + 16, "__TEXT", strlen("__TEXT") + 1); // segname
    put64le(out, headerSize + segmentSize + 40, length);              // size
    put32le(out, headerSize + segmentSize + 48, dataAt);              // offset (the section's data right after the commands)
    if (length) memcpy(out.data() + dataAt, data, length);
    return out;
}

// A 0xCAFEBABE fat over the given slices, each behind its (cputype, subtype) fat_arch, every slice 16-aligned as the archives'
// align field (2^4) says; a count override makes truncated or forged headers for the malformed-input checks.
static std::vector<uint8_t> fatOver(const std::vector<std::pair<uint32_t, uint32_t>> &archives,
                                    const std::vector<std::vector<uint8_t>> &slices, uint32_t countOverride = 0) {
    std::vector<uint8_t> out(8 + 20 * archives.size());
    put32be(out, 0, 0xCAFEBABE);
    put32be(out, 4, countOverride ? countOverride : (uint32_t)archives.size());
    size_t at = out.size();
    for (size_t i = 0; i < archives.size(); ++i) {
        at = (at + 15) & ~(size_t)15;                       // the slices 16-aligned, as real archives lay them out
        put32be(out, 8 + 20 * i, archives[i].first);        // cputype
        put32be(out, 8 + 20 * i + 4, archives[i].second);   // cpusubtype - the device slice id
        put32be(out, 8 + 20 * i + 8, (uint32_t)at);         // offset
        put32be(out, 8 + 20 * i + 12, (uint32_t)slices[i].size());
        put32be(out, 8 + 20 * i + 16, 4);                   // align 2^4
        out.resize(at + slices[i].size());
        memcpy(out.data() + at, slices[i].data(), slices[i].size());
        at += slices[i].size();
    }
    return out;
}

static id loadWithData(id<MTLDevice> device, const std::vector<uint8_t> &bytes, NSError **error) {
    dispatch_data_t data = dispatch_data_create(bytes.data(), bytes.size(), nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    return [device newLibraryWithData:data error:error];
}

static bool isExactAirRefusal(NSError *error) {
    return error && [error.domain isEqualToString:MTLLibraryErrorDomain] && error.code == MTLLibraryErrorCompileFailure &&
           [error.localizedDescription isEqualToString:@"This library does not have a compatible AIR slice for this device"];
}

// The library's own bytes (the metallib the frontend handed the bridge): NBLibrary keeps them for its functions' stitching reads.
static bool libraryBytes(id library, std::vector<uint8_t> &out) {
    Ivar bytes = class_getInstanceVariable(object_getClass(library), "_bytes");
    Ivar length = class_getInstanceVariable(object_getClass(library), "_length");
    if (!bytes || !length) return false;
    const uint8_t *p = *(const uint8_t **)((char *)(__bridge void *)library + ivar_getOffset(bytes));
    size_t n = *(size_t *)((char *)(__bridge void *)library + ivar_getOffset(length));
    if (!p || !n) return false;
    out.assign(p, p + n);
    return true;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        if (argc < 4) {
            fprintf(stderr, "usage: targetarch_host PLUGIN TURNIP CACHE\n");
            return 2;
        }
        void *plugin = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
        if (!plugin) {
            printf("FAIL: dlopen %s\n", dlerror());
            return 1;
        }
        auto open = (Open)dlsym(plugin, "native_bridge_metal_open");
        auto fixture = (FixtureAir)dlsym(plugin, "nmb_fixture_air");
        if (!open || !fixture) {
            printf("FAIL: plugin entry points\n");
            return 1;
        }
        setenv("TU_DARWIN_SERVICE", "AGXAccelerator", 1);
        setenv("METAL2VULKAN_BLOCK_MIB", "16", 0);
        setenv("NMB_LOG_STDERR", "1", 1);
        id<MTLDevice> device = open(argv[2], argv[3], 0x4e41, missing);
        if (!device) {
            printf("FAIL: no device\n");
            return 1;
        }
        printf("device: %s\n", device.name.UTF8String);

        // A. The device's targetDeviceArchitecture: the object MTLLoader's slice-id path reads (cpuType | subType << 32).
        const BOOL responds = [device respondsToSelector:@selector(targetDeviceArchitecture)];
        CHECK(responds, "the device answers targetDeviceArchitecture");
        id architecture = responds ? [device performSelector:@selector(targetDeviceArchitecture)] : nil;
        CHECK(architecture != nil, "targetDeviceArchitecture is not nil");
        if (!architecture) return 1;
        printf("architecture: %s\n", NSStringFromClass([architecture class]).UTF8String);
        CHECK([NSStringFromClass([architecture class]) isEqualToString:@"MTLTargetDeviceArchitecture"],
              "the architecture is Metal's own MTLTargetDeviceArchitecture, got %s",
              NSStringFromClass([architecture class]).UTF8String);
        const uint32_t cpuType = ((uint32_t (*)(id, SEL))objc_msgSend)(architecture, sel_registerName("cpuType"));
        const uint32_t subType = ((uint32_t (*)(id, SEL))objc_msgSend)(architecture, sel_registerName("subType"));
        const uint64_t driverVersion = ((uint64_t (*)(id, SEL))objc_msgSend)(architecture, sel_registerName("driverVersion"));
        const uint32_t versionCombined = ((uint32_t (*)(id, SEL))objc_msgSend)(architecture, sel_registerName("versionCombined"));
        CHECK(cpuType == kGpuCpuType, "cpuType = 0x%x (want 0x%x, the device-slice archives' cputype)", cpuType, kGpuCpuType);
        bool appleSubType = false;
        for (uint32_t candidate : kAppleSubTypes) appleSubType |= candidate == subType;
        CHECK(!appleSubType, "subType 0x%x is outside Apple's 0x53..0x252 slice ids", subType);
        CHECK(subType == 0x130, "subType = 0x%x (want 0x130, this Adreno's own slice id)", subType);
        CHECK(driverVersion == 0, "driverVersion = %llu (want 0, no Apple driver runs here)", (unsigned long long)driverVersion);
        CHECK(versionCombined == 0, "versionCombined = %u (want 0)", versionCombined);
        printf("targetDeviceArchitecture: cpuType 0x%x subType 0x%x driverVersion %llu versionCombined %u\n",
               cpuType, subType, (unsigned long long)driverVersion, versionCombined);

        // B. The 0xCAFEBABE walk in the library path. The slice bytes that must load: the bridge's own AIR fixture, or a library
        // compiled from source on this device (its metallib read back off the loaded library). Whatever loads first is the payload
        // of every fat built below; the control proves it loads through newLibraryWithData: unwrapped by anything.
        std::vector<uint8_t> payload;
        size_t fixtureBytes = 0;
        const void *air = fixture(&fixtureBytes);
        if (air && fixtureBytes) payload.assign((const uint8_t *)air, (const uint8_t *)air + fixtureBytes);
        NSError *error = nil;
        const char *payloadSource = "the bridge's AIR fixture";
        id<MTLLibrary> control = payload.empty() ? nil : loadWithData(device, payload, &error);
        if (!control) {
            error = nil;
            id<MTLLibrary> compiled = [device newLibraryWithSource:
                @"#include <metal_stdlib>\nusing namespace metal;\nkernel void targetarch_fixture(device float *out [[buffer(0)]])"
                @"{ out[0] = 1.0; }" options:nil error:&error];
            if (compiled && libraryBytes(compiled, payload)) {
                payloadSource = "a library compiled from source";
                error = nil;
                control = loadWithData(device, payload, &error);
            }
        }
        CHECK(control != nil, "the payload loads through newLibraryWithData: (%s): %s", payloadSource,
              error.localizedDescription.UTF8String ?: "?");
        if (!control || payload.empty()) return 1;
        printf("payload: %s, %zu bytes\n", payloadSource, payload.size());
        NSString *functionName = [control newFunctionWithName:@"scale_and_offset"] ? @"scale_and_offset"
            : ([control newFunctionWithName:@"targetarch_fixture"] ? @"targetarch_fixture" : [control.functionNames firstObject]);
        id<MTLFunction> controlFunction = functionName ? [control newFunctionWithName:functionName] : nil;
        CHECK(controlFunction != nil, "the payload's function is named");
        if (!controlFunction) return 1;
        printf("function: %s\n", functionName.UTF8String);

        // B1. A GPU-ISA device slice (0x01000013/0x163, RenderBox's fat_arch[9]) ahead of a raw AIR slice: the AIR slice is the
        // one selected, the device slice never read.
        std::vector<uint8_t> deviceSlice(64, 0);
        std::vector<uint8_t> rawFat = fatOver({{kGpuCpuType, 0x163}, {kAirCpuType, 0}}, {deviceSlice, payload});
        error = nil;
        id<MTLLibrary> raw = loadWithData(device, rawFat, &error);
        CHECK(raw != nil, "the fat with a raw AIR slice loads: %s", error.localizedDescription.UTF8String ?: "");
        CHECK(raw && [raw newFunctionWithName:functionName] != nil, "the raw AIR slice's function is named");

        // B2. The AIR slice wrapped as the system archives shape their slices, a Mach-O MH_BUNDLE with the metallib in
        // __TEXT,__metallib: unwrapped to that section, the same library loads.
        std::vector<uint8_t> macho = machoWithSection(payload.data(), payload.size(), "__metallib");
        std::vector<uint8_t> wrappedFat = fatOver({{kGpuCpuType, 0x163}, {kAirCpuType, 0}}, {deviceSlice, macho});
        error = nil;
        id<MTLLibrary> wrapped = loadWithData(device, wrappedFat, &error);
        CHECK(wrapped != nil, "the fat with a Mach-O AIR slice loads unwrapped: %s", error.localizedDescription.UTF8String ?: "");
        CHECK(wrapped && [wrapped newFunctionWithName:functionName] != nil, "the unwrapped section's function is named");

        // B3. The same through a file (newLibraryWithFile: walks the same table): the wrapped fat written to the cache dir.
        const char *cacheDir = argv[3];
        std::string fatPath = std::string(cacheDir) + "/targetarch-wrapped.metallib";
        FILE *file = fopen(fatPath.c_str(), "wb");
        CHECK(file != nullptr, "the wrapped fat is written");
        if (file) {
            fwrite(wrappedFat.data(), 1, wrappedFat.size(), file);
            fclose(file);
        }
        error = nil;
        id<MTLLibrary> fromFile = [device newLibraryWithFile:@(fatPath.c_str()) error:&error];
        CHECK(fromFile != nil, "the wrapped fat loads from a file: %s", error.localizedDescription.UTF8String ?: "");

        // C. The refusals, each exactly as Metal refuses the system archives: nil library, MTLLibraryErrorDomain Code=1, the
        // byte-exact string - and no read out of bounds.
        // C1. Twenty GPU-ISA-only slices (Apple's own subtype set, RenderBox's and IconRendering's shape).
        std::vector<std::pair<uint32_t, uint32_t>> gpuArchives;
        std::vector<std::vector<uint8_t>> gpuSlices;
        for (uint32_t candidate : kAppleSubTypes) {
            gpuArchives.push_back({kGpuCpuType, candidate});
            gpuSlices.push_back(machoWithSection(deviceSlice.data(), deviceSlice.size(), "__fragment"));
        }
        std::vector<uint8_t> gpuOnlyFat = fatOver(gpuArchives, gpuSlices);
        error = nil;
        id<MTLLibrary> refused = loadWithData(device, gpuOnlyFat, &error);
        CHECK(refused == nil && isExactAirRefusal(error), "twenty GPU-ISA slices are refused with Metal's exact error (%s / %ld: %s)",
              error.domain.UTF8String ?: "no error", (long)(error ? error.code : -1),
              error.localizedDescription.UTF8String ?: "");

        // C2. From a file, the same refusal.
        std::string gpuOnlyPath = std::string(cacheDir) + "/targetarch-gpuonly.metallib";
        file = fopen(gpuOnlyPath.c_str(), "wb");
        if (file) { fwrite(gpuOnlyFat.data(), 1, gpuOnlyFat.size(), file); fclose(file); }
        error = nil;
        refused = [device newLibraryWithFile:@(gpuOnlyPath.c_str()) error:&error];
        CHECK(refused == nil && isExactAirRefusal(error), "the GPU-ISA-only archive is refused from a file with Metal's exact error");

        // C3. A truncated table: five entries claimed, one present.
        std::vector<uint8_t> truncated = fatOver({{kGpuCpuType, 0x53}}, {deviceSlice}, 5);
        error = nil;
        refused = loadWithData(device, truncated, &error);
        CHECK(refused == nil && isExactAirRefusal(error), "a truncated fat table is refused with Metal's exact error");

        // C4. A forged count.
        std::vector<uint8_t> forged = fatOver({{kGpuCpuType, 0x53}}, {deviceSlice}, 0xFFFFFFFF);
        error = nil;
        refused = loadWithData(device, forged, &error);
        CHECK(refused == nil && isExactAirRefusal(error), "a forged slice count is refused with Metal's exact error");

        // C5. An AIR slice named beyond the file.
        std::vector<uint8_t> beyond = fatOver({{kAirCpuType, 0}}, {deviceSlice});
        put32be(beyond, 8 + 12, 0xFFFFFF00u);
        error = nil;
        refused = loadWithData(device, beyond, &error);
        CHECK(refused == nil && isExactAirRefusal(error), "an AIR slice beyond the file is refused with Metal's exact error");

        // C6. A Mach-O AIR slice without a __metallib section (a __text one, a real Mach-O shape the bridge cannot parse).
        std::vector<uint8_t> textOnly = machoWithSection(deviceSlice.data(), deviceSlice.size(), "__text");
        std::vector<uint8_t> textFat = fatOver({{kAirCpuType, 0}}, {textOnly});
        error = nil;
        refused = loadWithData(device, textFat, &error);
        CHECK(refused == nil && isExactAirRefusal(error),
              "a Mach-O AIR slice without __metallib is refused with Metal's exact error");

        // C7. A Mach-O AIR slice whose load command claims a size beyond its slice: the walk stops at the bad command, nothing is read.
        std::vector<uint8_t> overrun = machoWithSection(payload.data(), payload.size(), "__metallib");
        put32le(overrun, 36, 0x1000);   // the command's own cmdsize, beyond the slice
        std::vector<uint8_t> overrunFat = fatOver({{kAirCpuType, 0}}, {overrun});
        error = nil;
        refused = loadWithData(device, overrunFat, &error);
        CHECK(refused == nil && isExactAirRefusal(error),
              "a Mach-O AIR slice with commands beyond its slice is refused with Metal's exact error");

        if (gFailures) {
            printf("FAILED: %u\n", gFailures);
            return 1;
        }
        printf("PASS: targetarch host\n");
    }
    return 0;
}
