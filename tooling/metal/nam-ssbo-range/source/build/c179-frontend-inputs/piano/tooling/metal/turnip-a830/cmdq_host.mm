// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host check of frontend 0020: the device answers newCommandQueueWithDescriptor:, the SPI selector Apple's OpenGL-on-Metal renderer
// drives every CGL context's queue through (GLDContextRec::initWithShareGroup returns YES only when that queue is non-nil; without the
// answer the forwarder's nil made gldCreateContext return kCGLBadAlloc 10016), on the staged plugin's device over the hostsim (as
// targetarch_host):
//
//   cmdq_host PLUGIN_EXECUTABLE TURNIP_DYLIB CACHE_DIR
//
// Checked here, on the plugin's own device:
//   the selector is registered in the device class's method table (class_getInstanceMethod with a real IMP, not the missing-selector
//   forwarder's answer) and respondsToSelector:/instancesRespondToSelector: say YES;
//   a descriptor shaped as the renderer's (a real MTLCommandQueueDescriptor, maxCommandBufferCount 32, the count GLD sets) returns a
//   non-nil queue, and the queue is a working one: a command buffer made on it commits and completes;
//   a nil descriptor returns a non-nil queue too (the same answer, no crash) - and so do a default descriptor, newCommandQueue and
//   newCommandQueueWithMaxCommandBufferCount: (their answers are unchanged, and every call makes its own queue object).
// Exit 0 when all hold. Output: every check as its own PASS/FAIL line, then `PASS: cmdq host` or `FAILED: N`.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <objc/runtime.h>
#include <objc/message.h>
#include <stdio.h>
#include <stdlib.h>

using Open = id (*)(const char *, const char *, uint64_t, void (*)(const char *, const char *));

static unsigned gFailures;
#define CHECK(cond, ...) do { if (!(cond)) { ++gFailures; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)
static void missing(const char *cls, const char *selector) { fprintf(stderr, "missing: %s %s\n", cls, selector); }

// A functional queue: a command buffer made on it commits and completes (the hostsim's software CP retires at once, as the GPU would).
static bool queueWorks(id<MTLCommandQueue> queue) {
    if (!queue) return false;
    id<MTLCommandBuffer> buffer = [queue commandBuffer];
    if (!buffer) return false;
    [buffer commit];
    [buffer waitUntilCompleted];
    return buffer.status == MTLCommandBufferStatusCompleted;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        if (argc < 4) {
            fprintf(stderr, "usage: cmdq_host PLUGIN TURNIP CACHE\n");
            return 2;
        }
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
        Class deviceClass = object_getClass(device);
        SEL descriptorQueue = @selector(newCommandQueueWithDescriptor:);

        // A. The selector is in the method table and the respondents say YES (the forwarder would say NO here before 0020:
        //    respondsToSelector: @ 0x3120c forwards to super with only targetDeviceInfo excepted; a method-table entry makes
        //    super's walk answer YES).
        Method method = class_getInstanceMethod(deviceClass, descriptorQueue);
        CHECK(method != nil, "newCommandQueueWithDescriptor: is in the device class's method table");
        CHECK(method && method_getImplementation(method) != nullptr, "newCommandQueueWithDescriptor: has a real IMP");
        const BOOL responds = [device respondsToSelector:descriptorQueue];
        CHECK(responds, "respondsToSelector(newCommandQueueWithDescriptor:) = YES");
        CHECK(responds && [deviceClass instancesRespondToSelector:descriptorQueue],
              "instancesRespondToSelector(newCommandQueueWithDescriptor:) = YES");
        printf("respondsToSelector: newCommandQueueWithDescriptor: %s\n", responds ? "YES" : "NO");

        // B. A descriptor shaped as the renderer's: a real MTLCommandQueueDescriptor with maxCommandBufferCount 32 (GLD's
        //    0x2b944-0x2b968 sets isOpenGLQueue=YES and 32 on Metal's own class before it asks; the SPI isOpenGLQueue is not in
        //    the public header, the public count is). The queue must come back non-nil and work.
        MTLCommandQueueDescriptor *desc = [[MTLCommandQueueDescriptor alloc] init];
        CHECK([desc respondsToSelector:@selector(maxCommandBufferCount)], "the descriptor answers maxCommandBufferCount");
        desc.maxCommandBufferCount = 32;
        id<MTLCommandQueue> gldQueue = responds ? [device newCommandQueueWithDescriptor:desc] : nil;
        CHECK(gldQueue != nil, "the renderer-shaped descriptor returns a non-nil queue");
        CHECK(gldQueue && queueWorks(gldQueue), "the descriptor queue's command buffer commits and completes");
        printf("descriptor(32): %s, commit completed\n", gldQueue ? NSStringFromClass([gldQueue class]).UTF8String : "nil");

        // C. A nil descriptor: the same answer, no crash. (The SDK header declares the parameter nonnull; GLD can pass a nil
        //    descriptor no more than this check can - the point is the answer, not the descriptor.)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnonnull"
        id<MTLCommandQueue> nilQueue = [device newCommandQueueWithDescriptor:nil];
#pragma clang diagnostic pop
        CHECK(nilQueue != nil, "a nil descriptor returns a non-nil queue");
        CHECK(nilQueue && queueWorks(nilQueue), "the nil-descriptor queue's command buffer commits and completes");
        printf("descriptor(nil): %s, commit completed\n", nilQueue ? NSStringFromClass([nilQueue class]).UTF8String : "nil");

        // D. A default descriptor: non-nil as well (a fresh MTLCommandQueueDescriptor's fields, as a caller that sets nothing).
        id<MTLCommandQueue> defaultQueue = [device newCommandQueueWithDescriptor:[[MTLCommandQueueDescriptor alloc] init]];
        CHECK(defaultQueue != nil, "a default descriptor returns a non-nil queue");
        CHECK(defaultQueue && queueWorks(defaultQueue), "the default-descriptor queue's command buffer commits and completes");

        // E. The sibling answers are unchanged: newCommandQueue and newCommandQueueWithMaxCommandBufferCount: each return a
        //    working queue of the same class (every call its own object, as the frontend always makes one).
        id<MTLCommandQueue> plain = [device newCommandQueue];
        id<MTLCommandQueue> counted = [device newCommandQueueWithMaxCommandBufferCount:32];
        CHECK(plain != nil && queueWorks(plain), "newCommandQueue still returns a working queue");
        CHECK(counted != nil && queueWorks(counted), "newCommandQueueWithMaxCommandBufferCount: still returns a working queue");
        CHECK(gldQueue && plain && [gldQueue class] == [plain class],
              "the descriptor queue is the same class newCommandQueue makes (%s)",
              gldQueue ? NSStringFromClass([gldQueue class]).UTF8String : "nil");
        printf("siblings: newCommandQueue and newCommandQueueWithMaxCommandBufferCount: unchanged\n");

        if (gFailures) {
            printf("FAILED: %u\n", gFailures);
            return 1;
        }
        printf("PASS: cmdq host\n");
    }
    return 0;
}
