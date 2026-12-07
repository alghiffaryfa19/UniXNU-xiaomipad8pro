// SPDX-License-Identifier: MIT
#pragma once
#include <string_view>

// dladdr returns the loaded image containing the caller's return address.
static inline bool browserGpuImage(const char *imagePath) {
    using std::string_view;
    if (!imagePath || imagePath[0] != '/') return false;
    const string_view path(imagePath);
    // Apple ships a separate libANGLE-shared with WebKit. Also handle an
    // app/framework copied outside /System (as in the host fixtures).
    for (auto component : {"/System/Library/", "/System/Applications/", "/usr/lib/",
                           "/Maps.app/", "/MapKit.framework/", "/VectorKit.framework/",
                           "/WebKit.framework/", "/WebKitLegacy.framework/", "/WebCore.framework/",
                           "/WebGPU.framework/", "/com.apple.WebKit.GPU.xpc/"}) {
        if (path.find(component) != string_view::npos) return false;
    }
    const auto leaf = path.substr(path.rfind('/') + 1);
    for (auto library : {"libGLESv2.dylib", "libANGLE-shared.dylib", "libANGLE.dylib", "libwebgpu_dawn.dylib"}) {
        if (leaf == library) return true;
    }
    // Match the framework's own binary. Helpers and unrelated dylibs can
    // live inside the same framework directory and have their own answers.
    const auto marker = path.rfind(".framework/");
    if (marker == string_view::npos) return false;
    const auto owner = path.substr(0, marker);
    if (owner.substr(owner.rfind('/') + 1) != leaf) return false;
    auto relative = path.substr(marker + sizeof(".framework/") - 1);
    if (relative.substr(0, 9) == "Versions/") {
        relative.remove_prefix(9);
        const auto endVersion = relative.find('/');
        if (endVersion == 0 || endVersion == string_view::npos) return false;
        relative.remove_prefix(endVersion + 1);
    }
    if (relative != leaf) return false;
    for (auto binary : {"Google Chrome Framework", "Chromium Framework", "Chromium Embedded Framework",
                        "Microsoft Edge Framework", "Brave Browser Framework", "Electron Framework"}) {
        if (leaf == binary) return true;
    }
    return false;
}
