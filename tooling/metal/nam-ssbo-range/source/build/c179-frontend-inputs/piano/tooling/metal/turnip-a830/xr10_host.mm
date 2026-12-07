// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host check of frontend 0017: the extended-range 10-bit formats (MTLPixelFormatBGRA10_XR, BGRA10_XR_sRGB, BGR10_XR, BGR10_XR_sRGB)
// as a client and as the render server see them on the staged plugin's device, over the hostsim (as family_host):
//   xr10_host PLUGIN_EXECUTABLE TURNIP_DYLIB CACHE_DIR
// Prints `supportsExtendedXR10Formats = 0|1`, per format whether a render-target texture and a texture over an IOSurface of the
// format's surface code are made, and what CAMetalLayer's own check says (`layer FORMAT = accepted` or `= raised NAME: REASON`:
// QuartzCore asks the layer's device and raises CAMetalLayerInvalid "unsupported extended range format" on NO; Weather's astronomy
// view sets such a format without asking and the app aborted). The answer depends on the process's name, so the script runs copies
// of this program under several names (test-xr10-host.sh).
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <dlfcn.h>
#include <objc/message.h>

using Open = id (*)(const char *, const char *, uint64_t, void (*)(const char *, const char *));
static void missing(const char *cls, const char *selector) { fprintf(stderr, "missing: %s %s\n", cls, selector); }

int main(int argc, char **argv)
{
    @autoreleasepool {
        if (argc < 4) {
            fprintf(stderr, "usage: xr10_host PLUGIN TURNIP CACHE\n");
            return 2;
        }
        void *plugin = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
        if (!plugin) {
            printf("FAIL: dlopen %s\n", dlerror());
            return 1;
        }
        auto open = (Open)dlsym(plugin, "native_bridge_metal_open");
        setenv("TU_DARWIN_SERVICE", "AGXAccelerator", 1);
        setenv("METAL2VULKAN_BLOCK_MIB", "16", 0);
        id<MTLDevice> device = open ? open(argv[2], argv[3], 0x4e41, missing) : nil;
        if (!device) {
            printf("FAIL: no device\n");
            return 1;
        }
        printf("process %s\n", getprogname());
        printf("supportsExtendedXR10Formats = %d\n", ((BOOL (*)(id, SEL))objc_msgSend)(device, sel_registerName("supportsExtendedXR10Formats")));
        const struct {
            const char *name;
            MTLPixelFormat format;
            uint32_t surface;
            int bytes;
        } formats[] = {
            {"BGRA10_XR", MTLPixelFormatBGRA10_XR, 'w40a', 8}, {"BGRA10_XR_sRGB", MTLPixelFormatBGRA10_XR_sRGB, 'w40a', 8},
            {"BGR10_XR", MTLPixelFormatBGR10_XR, 'w30r', 4},   {"BGR10_XR_sRGB", MTLPixelFormatBGR10_XR_sRGB, 'w30r', 4},
            {"BGRA8Unorm", MTLPixelFormatBGRA8Unorm, 'BGRA', 4},   // the control: accepted for every process
        };
        for (const auto &f : formats) {
            MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f.format width:256 height:256 mipmapped:NO];
            d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            d.storageMode = MTLStorageModePrivate;
            id<MTLTexture> own = [device newTextureWithDescriptor:d];
            NSDictionary *properties = @{(id)kIOSurfaceWidth : @256, (id)kIOSurfaceHeight : @256, (id)kIOSurfaceBytesPerElement : @(f.bytes),
                                         (id)kIOSurfacePixelFormat : @(f.surface)};
            IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
            d.storageMode = MTLStorageModeShared;
            id<MTLTexture> over = surface ? [device newTextureWithDescriptor:d iosurface:surface plane:0] : nil;
            printf("texture %s = %s, over its surface = %s\n", f.name, own ? "made" : "refused", over ? "made" : "refused");
            if (surface)
                CFRelease(surface);
            @try {
                CAMetalLayer *layer = [CAMetalLayer layer];
                layer.device = device;
                layer.pixelFormat = f.format;
                printf("layer %s = accepted\n", f.name);
            } @catch (NSException *e) {
                printf("layer %s = raised %s: %s\n", f.name, e.name.UTF8String, e.reason.UTF8String);
            }
        }
        printf("DONE\n");
    }
    return 0;
}
