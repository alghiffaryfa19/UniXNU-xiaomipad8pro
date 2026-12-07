// SPDX-License-Identifier: MIT
#pragma once
#import <Foundation/Foundation.h>
#include "BrowserGpuImage.h"

enum class FamilyImage { Other, Browser, WebKit, App, GLD, Metal };

static inline bool hasPathComponent(std::string_view path, std::string_view component) {
    return path.find(component) != std::string_view::npos;
}

// Match a framework's own binary, or a particular relative path in its version.
static inline bool frameworkFile(std::string_view path, std::string_view framework, std::string_view file) {
    const auto pos = path.rfind(framework);
    if (pos == path.npos) return false;
    path.remove_prefix(pos + framework.size());
    if (path.substr(0, 9) == "Versions/") {
        path.remove_prefix(9);
        const auto end = path.find('/');
        if (end == 0 || end == path.npos) return false;
        path.remove_prefix(end + 1);
    }
    return path == file;
}

enum class BundleOwner { Unknown, ThirdPartyApp, Apple };
static inline BundleOwner bundleOwner(std::string_view path) {
    BundleOwner owner = BundleOwner::Unknown;
    // Inspect enclosing app and framework identifiers, including outer apps of nested helpers.
    // This also covers Apple apps installed under /Applications or copied into a user's home.
    for (size_t end = 1; (end = path.find('/', end)) != path.npos; ++end) {
        auto prefix = path.substr(0, end);
        bool app = end >= 4 && prefix.substr(end - 4) == ".app";
        if (!app && !(end >= 10 && prefix.substr(end - 10) == ".framework")) continue;
        NSString *name = [[NSString alloc] initWithBytes:prefix.data() length:end encoding:NSUTF8StringEncoding];
        if (!name) continue;
        NSDictionary *info = CFBridgingRelease(CFBundleCopyInfoDictionaryInDirectory(
            (__bridge CFURLRef)[NSURL fileURLWithPath:name isDirectory:YES]));
        NSString *identifier = info[@"CFBundleIdentifier"];
        if (![identifier isKindOfClass:[NSString class]]) continue;
        if ([identifier hasPrefix:@"com.apple."]) return BundleOwner::Apple;
        if (app && identifier.length) owner = BundleOwner::ThirdPartyApp;
    }
    return owner;
}

static inline FamilyImage familyImage(const char *name, bool extend) {
    if (!name || name[0] != '/') return FamilyImage::Other;
    const std::string_view path(name);
    if (extend) {
        for (auto denied : {"/Maps.app/", "/MapKit.framework/", "/VectorKit.framework/", "/RenderBox.framework/"})
            if (hasPathComponent(path, denied)) return FamilyImage::Other;
        if (frameworkFile(path, "/WebKit.framework/", "WebKit") ||
            frameworkFile(path, "/WebCore.framework/", "WebCore") ||
            frameworkFile(path, "/WebCore.framework/", "Frameworks/libANGLE-shared.dylib") ||
            frameworkFile(path, "/com.apple.WebKit.GPU.xpc/", "Contents/MacOS/com.apple.WebKit.GPU"))
            return FamilyImage::WebKit;
    }
    if (hasPathComponent(path, "/AppleMetalOpenGLRenderer.bundle/")) return FamilyImage::GLD;
    if (hasPathComponent(path, "/System/Library/Frameworks/Metal.framework/")) return FamilyImage::Metal;
    if (extend) {
        for (auto denied : {"/System/", "/usr/lib/", "/Library/Apple/", "/WebKit.framework/",
                            "/WebCore.framework/", "/WebKitLegacy.framework/", "/WebGPU.framework/",
                            "/com.apple.WebKit.GPU.xpc/"})
            if (hasPathComponent(path, denied)) return FamilyImage::Other;
        auto owner = bundleOwner(path);
        if (owner == BundleOwner::Apple) return FamilyImage::Other;
        if (owner == BundleOwner::ThirdPartyApp) return FamilyImage::App;
    }
    return browserGpuImage(name) ? FamilyImage::Browser : FamilyImage::Other;
}
