// PianoSnap — console-session display capture agent for the piano dev tablets.
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Bundled Aqua agent. Only the same login account may connect, and capture
// requires Screen Recording permission from macOS.
// PING replies PONG piano-snap. OUT /abs/out.png captures the main display.

#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreVideo/CoreVideo.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <ImageIO/ImageIO.h>
#import <pthread.h>
#import <stdarg.h>
#import <sys/socket.h>
#import <sys/stat.h>
#import <sys/un.h>
#import <unistd.h>

#import "SnapSocket.h"

static const NSTimeInterval kCaptureTimeout = 20.0;

static void PSLog(NSString *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    NSString *line = [[NSString alloc] initWithFormat:fmt arguments:ap];
    va_end(ap);
    NSLog(@"PianoSnap: %@", line);

}

// PNG file from a CGImage; returns YES on success (published only after encoding finishes).
static BOOL writePNG(CGImageRef image, NSString *path, NSString **error) {
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *tmp = [path stringByAppendingFormat:@".%@.partial", NSUUID.UUID.UUIDString];
    NSURL *url = [NSURL fileURLWithPath:tmp];
    CGImageDestinationRef dest = CGImageDestinationCreateWithURL((__bridge CFURLRef)url,
                                                                 (CFStringRef)@"public.png", 1, NULL);
    BOOL ok = NO;
    if (dest) {
        CGImageDestinationAddImage(dest, image, NULL);
        ok = CGImageDestinationFinalize(dest);
        CFRelease(dest);
    }
    if (!ok) {
        if (error) *error = @"png finalize failed";
        [fm removeItemAtPath:tmp error:NULL];
        return NO;
    }
    if (![fm moveItemAtPath:tmp toPath:path error:NULL]) {
        if (error) *error = [NSString stringWithFormat:@"could not publish %@", path];
        [fm removeItemAtPath:tmp error:NULL];
        return NO;
    }
    return YES;
}

// Pixel dimensions of the current main display mode (native; no scale assumptions).
static void mainDisplayPixels(size_t *w, size_t *h) {
    *w = CGDisplayPixelsWide(CGMainDisplayID());
    *h = CGDisplayPixelsHigh(CGMainDisplayID());
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(CGMainDisplayID());
    if (mode) {
        size_t pw = CGDisplayModeGetPixelWidth(mode), ph = CGDisplayModeGetPixelHeight(mode);
        if (pw && ph) { *w = pw; *h = ph; }
        CGDisplayModeRelease(mode);
    }
}

// ScreenCaptureKit capture of the whole main display (composited frame, menu bar included).
// Completion handlers run on the main queue: the main thread runs dispatch_main(), this
// waits on semaphores from the socket thread. The CGImage is caller-owned (release once).
// NULL on failure with *error set.
static CGImageRef captureScreenCaptureKit(NSString **error) {
    __block SCShareableContent *content = nil;
    __block NSString *contentError = nil;
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    [SCShareableContent getShareableContentWithCompletionHandler:^(SCShareableContent *c, NSError *e) {
        content = c;
        contentError = e.localizedDescription;
        dispatch_semaphore_signal(sem);
    }];
    if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(kCaptureTimeout * NSEC_PER_SEC))) != 0) {
        if (error) *error = @"shareable content timed out";
        return NULL;
    }
    if (!content) {
        if (error) *error = [NSString stringWithFormat:@"no shareable content: %@", contentError ?: @"?"];
        return NULL;
    }
    SCDisplay *target = nil;
    CGDirectDisplayID main = CGMainDisplayID();
    for (SCDisplay *d in content.displays) {
        if (d.displayID == main) { target = d; break; }
    }
    if (!target && content.displays.count) target = content.displays[0];
    if (!target) {
        if (error) *error = @"no display in shareable content";
        return NULL;
    }
    SCContentFilter *filter = [[SCContentFilter alloc] initWithDisplay:target excludingWindows:@[]];

    size_t pw, ph;
    mainDisplayPixels(&pw, &ph);
    SCStreamConfiguration *cfg = [[SCStreamConfiguration alloc] init];
    cfg.width = pw;
    cfg.height = ph;
    cfg.pixelFormat = kCVPixelFormatType_32BGRA;

    __block id captured = nil;
    __block NSError *shotError = nil;
    dispatch_semaphore_t sem2 = dispatch_semaphore_create(0);
    [SCScreenshotManager captureImageWithFilter:filter configuration:cfg
                              completionHandler:^(CGImageRef image, NSError *e) {
        captured = (__bridge id)image;
        shotError = e;
        dispatch_semaphore_signal(sem2);
    }];
    if (dispatch_semaphore_wait(sem2, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(kCaptureTimeout * NSEC_PER_SEC))) != 0) {
        if (error) *error = @"screenshot timed out";
        return NULL;
    }
    CGImageRef shot = (__bridge CGImageRef)captured;
    if (shot && (CGImageGetWidth(shot) == 0 || CGImageGetHeight(shot) == 0)) {
        shot = NULL;
        if (error) *error = @"screenshot returned empty 0x0 image";
    }
    if (!shot) {
        if (error) *error = [NSString stringWithFormat:@"screenshot failed: %@", shotError.localizedDescription ?: @"?"];
        return NULL;
    }
    return shot ? CGImageRetain(shot) : NULL;
}

static CGImageRef captureFallback(void) {
    return CGDisplayCreateImage(CGMainDisplayID());
}

static void handleLine(int fd, NSString *line) {
    char buffer[128];
    if ([line isEqualToString:@"PING"]) {
        const char *reply = "PONG piano-snap\n";
        write(fd, reply, strlen(reply));
        return;
    }
    if (![line hasPrefix:@"OUT "]) { write(fd, "ERR bad request\n", 16); return; }
    NSString *path = [[line substringFromIndex:4] stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
    if (![path hasPrefix:@"/"] || path.length < 6) { write(fd, "ERR bad path\n", 13); return; }

    if (!CGPreflightScreenCaptureAccess()) {
        const char *reply = "ERR Screen Recording permission required\n";
        write(fd, reply, strlen(reply));
        return;
    }

    NSString *error = nil;
    CGImageRef img = captureScreenCaptureKit(&error);
    BOOL usedFallback = NO;
    if (!img) {                       // SCK failed (session/permission/timing): deprecated path
        PSLog(@"SCK capture failed (%@); trying CGDisplayCreateImage fallback", error ?: @"unknown");
        img = captureFallback();
        usedFallback = img != NULL;
        if (!img) {
            PSLog(@"CG fallback also failed — screen access not granted or no display");
            NSString *m = [NSString stringWithFormat:@"ERR capture failed: %@\n", error ?: @"unknown"];
            write(fd, m.UTF8String, strlen(m.UTF8String));
            return;
        }
    }
    PSLog(@"captured via %@: %zux%zu", usedFallback ? @"CG" : @"SCK",
          CGImageGetWidth(img), CGImageGetHeight(img));
    NSString *writeError = nil;
    BOOL ok = writePNG(img, path, &writeError);
    CGImageRelease(img);
    if (!ok) {
        PSLog(@"write failed: %@", writeError ?: @"?");
        NSString *m = [NSString stringWithFormat:@"ERR write failed: %@\n", writeError ?: @"?"];
        write(fd, m.UTF8String, strlen(m.UTF8String));
        return;
    }
    NSDictionary *attrs = [[NSFileManager defaultManager] attributesOfItemAtPath:path error:NULL];
    unsigned long long size = [attrs fileSize];
    PSLog(@"wrote %@ (%llu bytes)", path, size);
    snprintf(buffer, sizeof(buffer), "OK %s %llu\n", usedFallback ? "CG" : "SCK", size);
    write(fd, buffer, strlen(buffer));
}

static void *socketThread(void *arg) {
    int listener = (int)(intptr_t)arg;
    for (;;) {
        int fd = accept(listener, NULL, NULL);
        if (fd < 0) { if (errno == EINTR) continue; PSLog(@"accept failed: %s", strerror(errno)); break; }
        uid_t peer;
        gid_t group;
        if (getpeereid(fd, &peer, &group) != 0 || peer != getuid()) {
            close(fd);
            continue;
        }
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
        struct timeval tv = { .tv_sec = 30, .tv_usec = 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        @autoreleasepool {
            char request[4096];
            size_t length = 0;
            while (length < sizeof(request) && read(fd, &request[length], 1) == 1) {
                if (request[length] == '\n') {
                    NSString *line = [[NSString alloc] initWithBytes:request length:length encoding:NSUTF8StringEncoding];
                    handleLine(fd, line ?: @"");
                    break;
                }
                length++;
            }
        }
        close(fd);
    }
    return NULL;
}

int main(void) {
    @autoreleasepool {
        struct sockaddr_un addr = { .sun_family = AF_UNIX };
        if (snap_socket_path(addr.sun_path, sizeof(addr.sun_path)) != 0) return 1;
        if (unlink(addr.sun_path) != 0 && errno != ENOENT) return 1;
        umask(077);
        int listener = socket(AF_UNIX, SOCK_STREAM, 0);
        if (listener < 0) { PSLog(@"socket failed: %s", strerror(errno)); return 1; }
        if (bind(listener, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
            PSLog(@"bind failed: %s", strerror(errno));
            return 1;
        }
        if (listen(listener, 8) < 0) { PSLog(@"listen failed: %s", strerror(errno)); return 1; }
        pthread_t worker;
        if (pthread_create(&worker, NULL, socketThread, (void *)(intptr_t)listener) != 0) return 1;
        PSLog(@"listening (session uid %d, pid %d)", getuid(), getpid());
        dispatch_main();
    }
}
