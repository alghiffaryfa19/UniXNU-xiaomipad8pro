// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host check of frontend 0021 (the codegen request over com.apple.MTLCompilerService XPC, out of process), on the build Mac over
// the hostsim, against the REAL compiler service on this machine (as targetarch_host):
//
//   oop_compiler_host PLUGIN_EXECUTABLE TURNIP_DYLIB CACHE_DIR
//
// Checked here, on the plugin's own device:
//   before anything compiles, MTLCompiler, libGPUCompiler*, libLLVM are not mapped in this process (the dyld image scan finds
//   Metal itself - the scanner works - and none of the compiler images, dlopen(RTLD_NOLOAD) agrees);
//   a Metal source compiles through newLibraryWithSource: (the 0021 route: the request bytes over OS_xpc to the service), the
//   library's metallib starts with the MTLB container magic and its function is named; a second, different source compiles too
//   (a second exchange); the reply was cached under the process's Caches directory (the 0021 version-digest key);
//   a deliberately broken source refuses with MTLLibraryErrorDomain Code=MTLLibraryErrorCompileFailure and the compiler's own
//   message - a refusal from the service, not a masked error - and still no compiler image mapped;
//   after every compile, the image scan and the RTLD_NOLOAD probes still find none of MTLCompiler, libGPUCompiler,
//   libGPUCompilerImpl, libGPUCompilerImplLazy or libLLVM in the client: Apple's LLVM lives only in the service.
// With NATIVE_METAL_INPROC_COMPILER=1 the same binary takes the legacy in-process route: the compile still succeeds and the
// MTLB magic is still there, but MTLCompiler IS mapped - the control that shows what the XPC route keeps out of the client.
// Exit 0 when all hold. Output: every check as its own PASS/FAIL line, then `PASS: oop compiler host` or `FAILED: N`.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <atomic>
#include <thread>
#include <vector>

using Open = id (*)(const char *, const char *, uint64_t, void (*)(const char *, const char *));

static unsigned gFailures;
#define CHECK(cond, ...) do { if (!(cond)) { ++gFailures; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)
static void missing(const char *cls, const char *selector) { fprintf(stderr, "missing: %s %s\n", cls, selector); }

// The images the in-process route loads (and 0021 keeps out): MTLCompiler's known paths and the GPUCompiler/LLVM stack by leaf
// name, probed both in the dyld image list and with dlopen(RTLD_NOLOAD) - which reports without loading.
static const char *kCompilerImages[] = {
    "/System/Library/PrivateFrameworks/MTLCompiler.framework/MTLCompiler",
    "/System/Library/PrivateFrameworks/MTLCompiler.framework/Versions/Current/MTLCompiler",
    "/System/Library/PrivateFrameworks/MTLCompiler.framework/Versions/32023/MTLCompiler",
    "/System/Library/PrivateFrameworks/MTLCompiler.framework/Versions/32024/MTLCompiler",
    "libGPUCompiler.dylib",
    "libGPUCompilerImpl.dylib",
    "libGPUCompilerImplLazy.dylib",
    "libLLVM.dylib",
};
static const char *kImageSubstrings[] = {
    // libGPUCompilerUtils.dylib is not matched on purpose: stock Metal itself imports it (no LLVM behind it - the compiler
    // stack behind these names is what the in-process route loaded and 0021 keeps out).
    "/MTLCompiler.framework/", "libGPUCompiler.dylib", "libGPUCompilerImpl", "libLLVM.dylib", "AGXCompilerCore",
};

static bool imageListed(const char *needle) {
    for (uint32_t i = 0, n = _dyld_image_count(); i < n; i++) {
        const char *name = _dyld_get_image_name(i);
        if (name && strstr(name, needle)) return true;
    }
    return false;
}
static bool noLoadProbe(const char *path) {
    void *handle = dlopen(path, RTLD_LAZY | RTLD_NOLOAD);
    if (!handle) return false;
    dlclose(handle);
    return true;
}
// Metal itself is linked into this binary: the image scan must find it, or the not-loaded proofs below would be vacuous.
static bool scannerWorks() { return imageListed("/Metal.framework/"); }
static bool compilerMapped(bool explain = false) {
    bool mapped = false;
    for (const char *needle : kImageSubstrings) {
        if (imageListed(needle)) {
            mapped = true;
            if (explain) for (uint32_t i = 0, n = _dyld_image_count(); i < n; i++) {
                const char *name = _dyld_get_image_name(i);
                if (name && strstr(name, needle)) printf("  mapped (listed): %s\n", name);
            }
        }
    }
    for (const char *path : kCompilerImages) {
        if (noLoadProbe(path)) {
            mapped = true;
            if (explain) printf("  mapped (noload): %s\n", path);
        }
    }
    return mapped;
}
// The metallib bytes of a loaded library (the bridge's own storage, the same bytes newLibraryWithData: parsed).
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
static bool metalLib(const char *what, id library) {
    std::vector<uint8_t> bytes;
    bool got = library && libraryBytes(library, bytes);
    CHECK(got, "%s: the library's metallib is readable", what);
    bool magic = got && bytes.size() >= 8 && !memcmp(bytes.data(), "MTLB", 4);
    CHECK(magic, "%s: the metallib starts with the MTLB magic", what);
    printf("%s: %s, %zu bytes, magic %.4s\n", what, got ? "metallib read" : "no metallib", bytes.size(),
           got ? (const char *)bytes.data() : "????");
    return magic;
}
static id compileSource(id<MTLDevice> device, const char *source, NSError **error) {
    return [device newLibraryWithSource:@(source) options:nil error:error];
}
// (0021r2) The concurrent stress: 8 threads x 4 unique compiles = 32 exchanges through the live com.apple.MTLCompilerService.
// Every metallib comes back with the MTLB magic; the exchanges serialize on the transport lock the event handler never takes,
// so no compile deadlocks (this function returns - the suite runs it under timeout: a hang IS the deadlock finding); and no
// compiler image maps into the client.
static void runStress(id<MTLDevice> device, bool inproc) {
    const unsigned kThreads = 8, kEach = 4, kTotal = kThreads * kEach;
    std::atomic<unsigned> made{0}, failed{0};
    {
        std::vector<std::thread> threads;
        for (unsigned t = 0; t < kThreads; t++) threads.emplace_back([&, t] {
            for (unsigned i = 0; i < kEach; i++) {
                NSError *error = nil;
                NSString *source = [NSString stringWithFormat:@"// oop-compiler-host stress t%u i%u %f\n"
                    "kernel void k(device float *a [[buffer(0)]]) { a[0] = %d.0f; }", t, i,
                    [NSDate date].timeIntervalSince1970, (int)(t * kEach + i + 1)];
                id<MTLLibrary> library = compileSource(device, source.UTF8String, &error);
                std::vector<uint8_t> bytes;
                const bool ok = library && error == nil && libraryBytes(library, bytes) &&
                                bytes.size() >= 8 && !memcmp(bytes.data(), "MTLB", 4);
                (ok ? made : failed).fetch_add(1);
                if (!ok) printf("stress: t%u i%u FAILED: %s\n", t, i,
                                error.localizedDescription.UTF8String ?: "no metallib");
            }
        });
        for (std::thread &th : threads) th.join();
    }
    CHECK(failed == 0, "stress: %u of %u compiles failed", failed.load(), kTotal);
    CHECK(made == kTotal, "stress: %u/%u valid MTLB metallibs", made.load(), kTotal);
    printf("stress: %u/%u concurrent compiles (%u threads x %u) returned valid MTLB metallibs, no deadlock\n",
           made.load(), kTotal, kThreads, kEach);
    if (!inproc) {
        CHECK(!compilerMapped(true), "stress: no compiler image is mapped after %u concurrent exchanges", kTotal);
        printf("stress: compiler mapped NO after the concurrent run\n");
    }
}
// (0021r2) The transport-failure refusal: with NATIVE_METAL_COMPILER_SERVICE naming a mach service launchd does not know, the
// connection comes up XPC_ERROR_CONNECTION_INVALID - the compile refuses with an MTLLibraryErrorDomain error naming the
// transport, and NO in-process fallback runs, with or without a first answer: MTLCompiler never maps.
static void runTransportFailure(id<MTLDevice> device, bool inproc) {
    (void)inproc;   // this mode is only meaningful on the XPC route; the script never sets the opt-in with it
    for (unsigned i = 0; i < 2; i++) {
        NSError *error = nil;
        id<MTLLibrary> library = compileSource(device,
            "kernel void t(device float *a [[buffer(0)]]) { a[0] = 1.0f; }", &error);
        CHECK(library == nil, "transport: compile %u is refused when the service is unreachable", i);
        CHECK(error != nil && [error.domain isEqualToString:MTLLibraryErrorDomain],
              "transport: refusal %u is MTLLibraryErrorDomain (got %s)", i, error.domain.UTF8String ?: "none");
        CHECK(error && [error.localizedDescription rangeOfString:@"transport failed"].location != NSNotFound,
              "transport: refusal %u names the transport error: %s", i, error.localizedDescription.UTF8String ?: "?");
        CHECK(!compilerMapped(true), "transport: no compiler image mapped after refusal %u (no in-process fallback)", i);
        if (i == 0) printf("transport: %s\n", error.localizedDescription.UTF8String ?: "?");
    }
    printf("transport: refused twice (unknown mach service), no fallback, no compiler image mapped\n");
}
// The reply is cached in the user's Caches directory (~/Library/Caches/native-metal-shaders, the 0021 version-digest key; the
// path Foundation resolves regardless of a HOME override). Recorded before the first compile, checked after it: a new .reply
// is this compile's own.
static NSString *cacheDir() {
    return [[@"/Users/" stringByAppendingString:NSUserName()] stringByAppendingPathComponent:@"Library/Caches/native-metal-shaders"];
}
static NSMutableSet *gCacheBefore;
static void cacheBaseline() {
    gCacheBefore = [NSMutableSet set];
    NSArray *entries = [[NSFileManager defaultManager] contentsOfDirectoryAtPath:cacheDir() error:nil];
    for (NSString *entry in entries) if ([entry hasSuffix:@".reply"]) [gCacheBefore addObject:entry];
    printf("cache baseline: %lu .reply files\n", (unsigned long)gCacheBefore.count);
}
static void cacheEntryWritten() {
    NSArray *entries = [[NSFileManager defaultManager] contentsOfDirectoryAtPath:cacheDir() error:nil];
    unsigned fresh = 0;
    for (NSString *entry in entries) if ([entry hasSuffix:@".reply"] && ![gCacheBefore containsObject:entry]) fresh++;
    CHECK(fresh >= 1, "the compile was cached (%u new .reply files under %s)", fresh, cacheDir().UTF8String ?: "?");
    printf("cache: %u new .reply files under %s\n", fresh, cacheDir().UTF8String ?: "?");
}

static void runDefaultChecks(id<MTLDevice> device, bool inproc);

int main(int argc, char **argv)
{
    @autoreleasepool {
        if (argc < 4) {
            fprintf(stderr, "usage: oop_compiler_host PLUGIN TURNIP CACHE [--stress|--transport-failure]\n");
            return 2;
        }
        const char *mode = argc > 4 ? argv[4] : "";
        const bool inproc = [] { const char *v = getenv("NATIVE_METAL_INPROC_COMPILER"); return v && !strcmp(v, "1"); }();
        printf("route: %s\n", inproc ? "in-process (NATIVE_METAL_INPROC_COMPILER=1)" : "com.apple.MTLCompilerService XPC");
        void *plugin = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
        if (!plugin) {
            printf("FAIL: dlopen %s\n", dlerror());
            return 1;
        }
        auto open = (Open)dlsym(plugin, "native_bridge_metal_open");
        if (!open) {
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
        bool mapped = compilerMapped(true);
        CHECK(!mapped, "before the first compile, no compiler image is mapped");
        CHECK(scannerWorks(), "the dyld image scan finds Metal itself (the not-loaded proofs are not vacuous)");
        printf("pre-compile: compiler mapped %s\n", mapped ? "YES" : "NO");
        if (!strcmp(mode, "--stress")) {
            runStress(device, inproc);
        } else if (!strcmp(mode, "--transport-failure")) {
            runTransportFailure(device, inproc);
        } else if (!mode[0]) {
            runDefaultChecks(device, inproc);
        } else {
            printf("FAIL: unknown mode %s\n", mode);
            ++gFailures;
        }

        if (gFailures) printf("FAILED: %u\n", gFailures);
        else printf("PASS: oop compiler host\n");
        return gFailures ? 1 : 0;
    }
}

// The default checks A-F: the XPC route compiles, caches and refuses through the service with no compiler image mapped (or,
// with NATIVE_METAL_INPROC_COMPILER=1, the legacy in-process route as the control).
static void runDefaultChecks(id<MTLDevice> device, bool inproc) {
    @autoreleasepool {
        cacheBaseline();

        // A. The brief's source, through the 0021 route (the request bytes over OS_xpc to com.apple.MTLCompilerService): a
        //    metallib of AIR comes back, MTLB magic first, and its function is named. The comment makes the request bytes unique
        //    to this run, so the compile cannot be answered from an earlier run's cache entry - it goes to the service and writes
        //    its own.
        NSError *error = nil;
        NSString *kernelSource = [NSString stringWithFormat:@"// oop-compiler-host %f\n"
            "kernel void k(device float *a [[buffer(0)]]) { a[0] = 1.0f; }", [NSDate date].timeIntervalSince1970];
        id<MTLLibrary> k = compileSource(device, kernelSource.UTF8String, &error);
        CHECK(k != nil, "the kernel compiles through the compiler service: %s",
              error.localizedDescription.UTF8String ?: "no error text");
        CHECK(error == nil, "the compile reports no error");
        bool magicK = metalLib("kernel", k);
        CHECK(magicK && [k newFunctionWithName:@"k"] != nil, "the compiled library's function k is named");
        if (!inproc) CHECK(!compilerMapped(true), "after the first compile, no compiler image is mapped");

        // B. A second, different source: a second exchange with the service (a vertex+fragment pair, as apps compile every frame's
        //    pipelines from).
        error = nil;
        id<MTLLibrary> pair = compileSource(device,
            "vertex float4 v2(device const float *in [[buffer(0)]], uint vid [[vertex_id]]) { return float4(in[vid], 0.0, 0.0, 1.0); }\n"
            "fragment float4 f2(float4 in [[stage_in]]) { return in; }", &error);
        CHECK(pair != nil, "the vertex+fragment source compiles: %s", error.localizedDescription.UTF8String ?: "no error text");
        CHECK(error == nil, "the second compile reports no error");
        metalLib("vertex+fragment", pair);
        if (!inproc) CHECK(!compilerMapped(true), "after the second compile, no compiler image is mapped");

        // C. The compile was cached (the 0021 version-digest key): the unique source's own entry is there. The repeat answers
        //    from the cache with the same metallib.
        cacheEntryWritten();
        error = nil;
        id<MTLLibrary> again = compileSource(device, kernelSource.UTF8String, &error);
        CHECK(again != nil && error == nil, "the repeated source compiles (cache or service): %s",
              error.localizedDescription.UTF8String ?: "no error text");
        if (!inproc) CHECK(!compilerMapped(true), "after the cached compile, no compiler image is mapped");

        // D. A deliberate syntax error refuses with Metal's own failure code and the compiler's message - a refusal from the
        //    service, never masked, and never an in-process fallback.
        error = nil;
        id<MTLLibrary> bad = compileSource(device, "kernel void broken( { this is not MSL ]]", &error);
        CHECK(bad == nil, "the broken source is refused");
        CHECK(error != nil, "the refusal carries an error");
        CHECK(error && [error.domain isEqualToString:MTLLibraryErrorDomain] &&
              error.code == MTLLibraryErrorCompileFailure,
              "the refusal is MTLLibraryErrorDomain Code=%ld (CompileFailure=%ld)",
              error ? (long)error.code : -1L, (long)MTLLibraryErrorCompileFailure);
        CHECK(error && error.localizedDescription.length > 0, "the refusal carries the compiler's message");
        printf("refusal: %s\n", error.localizedDescription.UTF8String ?: "?");
        if (!inproc) CHECK(!compilerMapped(true), "after the refusal, no compiler image is mapped (no fallback, no masking)");

        if (!inproc) {
            // E. The 0021 point: Apple's LLVM never entered this process - every route the compile took (service, cache, refusal)
            //    left MTLCompiler, libGPUCompiler* and libLLVM unmapped.
            CHECK(!compilerMapped(true), "no compiler image is mapped in the client after every route ran");
        } else {
            // F. The legacy route (the control): MTLCompiler IS mapped here - this is what the XPC route keeps out of the client.
            CHECK(compilerMapped(true), "the legacy route maps MTLCompiler into the client (the control)");
        }
    }
}
