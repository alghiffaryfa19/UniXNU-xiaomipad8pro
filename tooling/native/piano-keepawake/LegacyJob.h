// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The hand-installed job piano-keepawake replaces (host-tested by tests/keepawake_legacy_host.c). On 2026-11-17 the installed
// tablet got /Library/LaunchDaemons/com.unixnu.piano.keepawake.plist by hand, never in the manifest: /usr/bin/caffeinate -dims,
// RunAtLoad and KeepAlive. Its PreventSystemSleep kept `pmset sleepnow` in dark wake on AC (2026-11-29), and on battery it kept
// the tablet from idle sleep. piano-keepawake retires it, once, after its own first evaluation (a debug session keeps an assertion
// throughout):
//   1. the file must be that job: a regular file of at most 64 KiB, a property list whose Label is com.unixnu.piano.keepawake and
//      whose program (Program, or ProgramArguments[0]) is /usr/bin/caffeinate. Anything else is left alone, and said so.
//   2. a copy goes to /private/var/db/piano-keepawake/legacy/com.unixnu.piano.keepawake.plist: written, synced, renamed, read back
//      and compared. An earlier copy with other bytes stops here (nothing is removed).
//   3. launchctl bootout system/com.unixnu.piano.keepawake (caffeinate exits, powerd drops its assertions); launchctl print must
//      then fail (not loaded). Still loaded: the file stays and the daemon tries again later.
//   4. the file is removed, its directory synced, one line appended to /private/var/db/piano-keepawake/legacy.txt.
// A job still loaded without its file (removed by hand) is booted out too. With neither file nor job nothing happens.
#ifndef PIANO_KEEPAWAKE_LEGACY_H
#define PIANO_KEEPAWAKE_LEGACY_H
#include <CoreFoundation/CoreFoundation.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define KA_LEGACY_LABEL "com.unixnu.piano.keepawake"
#define KA_LEGACY_PLIST "/Library/LaunchDaemons/com.unixnu.piano.keepawake.plist"
#define KA_LEGACY_PROGRAM "/usr/bin/caffeinate"
#define KA_STATE_DIR "/private/var/db/piano-keepawake"
#define KA_LEGACY_DIR KA_STATE_DIR "/legacy"
#define KA_LEGACY_COPY KA_LEGACY_DIR "/com.unixnu.piano.keepawake.plist"
#define KA_LEGACY_NOTE KA_STATE_DIR "/legacy.txt"
enum { KA_LEGACY_MAX = 64 * 1024, KA_SPAWN_WAIT_MS = 30000 };

enum ka_legacy { KA_LEGACY_NONE = 0, KA_LEGACY_RETIRED = 1, KA_LEGACY_LEFT = 2, KA_LEGACY_FAILED = 3 };

struct ka_legacy_env {
  const char *root;        // "" on the tablet; a scratch directory standing for / in the host tests
  const char *launchctl;   // /bin/launchctl; a stand-in in the host tests
  char message[640];       // what happened, one line
};

static inline void ka_say(struct ka_legacy_env *e, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static inline void ka_say(struct ka_legacy_env *e, const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(e->message, sizeof e->message, fmt, ap);
  va_end(ap);
}

static inline int ka_path(const struct ka_legacy_env *e, const char *path, char *out, size_t size)
{
  int n = snprintf(out, size, "%s%s", e->root, path);
  return n > 0 && (size_t)n < size ? 0 : -1;
}

// ARGV through posix_spawn, output to /dev/null, bounded: its exit status, -1 when it could not run or was killed after 30 s.
static inline int ka_run(char *const argv[])
{
  posix_spawn_file_actions_t fa;
  if (posix_spawn_file_actions_init(&fa)) return -1;
  posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
  posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
  posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
  pid_t pid = 0;
  int err = posix_spawn(&pid, argv[0], &fa, NULL, argv, environ);
  posix_spawn_file_actions_destroy(&fa);
  if (err) return -1;
  int status = 0;
  for (int waited = 0;; waited += 10) {
    pid_t r = waitpid(pid, &status, WNOHANG);
    if (r == pid) break;
    if (r < 0 && errno != EINTR) return -1;
    if (waited >= KA_SPAWN_WAIT_MS) {
      kill(pid, SIGKILL);
      while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
      return -1;
    }
    usleep(10000);
  }
  return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

// 1 loaded, 0 not, -1 launchctl did not answer.
static inline int ka_legacy_loaded(const struct ka_legacy_env *e)
{
  char *argv[] = {(char *)e->launchctl, (char *)"print", (char *)"system/" KA_LEGACY_LABEL, NULL};
  int r = ka_run(argv);
  return r < 0 ? -1 : r == 0;
}

static inline int ka_bootout(const struct ka_legacy_env *e)
{
  char *argv[] = {(char *)e->launchctl, (char *)"bootout", (char *)"system/" KA_LEGACY_LABEL, NULL};
  return ka_run(argv);
}

// PATH's bytes (a regular file, no symbolic link, at most MAX): 0, or -1 with errno (EFBIG too large, EFTYPE not a file).
static inline int ka_read(const char *path, size_t max, uint8_t **data, size_t *length)
{
  *data = NULL;
  *length = 0;
  int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return -1;
  struct stat st;
  int bad = fstat(fd, &st) ? errno : !S_ISREG(st.st_mode) ? EFTYPE : st.st_size < 0 || (uint64_t)st.st_size > max ? EFBIG : 0;
  if (bad) {
    close(fd);
    errno = bad;
    return -1;
  }
  uint8_t *buf = malloc((size_t)st.st_size + 1);
  size_t got = 0;
  while (buf && got < (size_t)st.st_size) {
    ssize_t n = read(fd, buf + got, (size_t)st.st_size - got);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    got += (size_t)n;
  }
  close(fd);
  if (!buf || got != (size_t)st.st_size) {
    free(buf);
    errno = EIO;
    return -1;
  }
  *data = buf;
  *length = got;
  return 0;
}

static inline int ka_cfstr_is(CFTypeRef v, const char *want)
{
  if (!v || CFGetTypeID(v) != CFStringGetTypeID()) return 0;
  char buf[256];
  return CFStringGetCString((CFStringRef)v, buf, sizeof buf, kCFStringEncodingUTF8) && !strcmp(buf, want);
}

// The bytes are the hand-installed job: Label com.unixnu.piano.keepawake, program /usr/bin/caffeinate.
static inline int ka_is_legacy_job(const uint8_t *data, size_t length)
{
  CFDataRef d = CFDataCreate(kCFAllocatorDefault, data, (CFIndex)length);
  if (!d) return 0;
  CFPropertyListRef p = CFPropertyListCreateWithData(kCFAllocatorDefault, d, kCFPropertyListImmutable, NULL, NULL);
  CFRelease(d);
  if (!p) return 0;
  int ok = 0;
  if (CFGetTypeID(p) == CFDictionaryGetTypeID()) {
    CFDictionaryRef job = (CFDictionaryRef)p;
    CFTypeRef program = CFDictionaryGetValue(job, CFSTR("Program"));
    CFTypeRef argv = CFDictionaryGetValue(job, CFSTR("ProgramArguments"));
    if (!program && argv && CFGetTypeID(argv) == CFArrayGetTypeID() && CFArrayGetCount((CFArrayRef)argv) > 0)
      program = CFArrayGetValueAtIndex((CFArrayRef)argv, 0);
    ok = ka_cfstr_is(CFDictionaryGetValue(job, CFSTR("Label")), KA_LEGACY_LABEL) && ka_cfstr_is(program, KA_LEGACY_PROGRAM);
  }
  CFRelease(p);
  return ok;
}

static inline int ka_mkdir(const char *path, mode_t mode)
{
  if (!mkdir(path, mode)) return 0;
  struct stat st;
  return errno == EEXIST && !lstat(path, &st) && S_ISDIR(st.st_mode) ? 0 : -1;
}

static inline int ka_sync_dir(const char *file)
{
  char dir[1024];
  snprintf(dir, sizeof dir, "%s", file);
  char *slash = strrchr(dir, '/');
  if (!slash) return -1;
  *slash = 0;
  int fd = open(dir[0] ? dir : "/", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return -1;
  int r = fsync(fd);
  close(fd);
  return r;
}

// DATA at PATH: 0 written (or already there with these bytes), -2 a file with other bytes is there, -1 an error.
static inline int ka_keep_copy(const char *path, const uint8_t *data, size_t length)
{
  uint8_t *old = NULL;
  size_t old_length = 0;
  if (!ka_read(path, KA_LEGACY_MAX, &old, &old_length)) {
    int same = old_length == length && !memcmp(old, data, length);
    free(old);
    return same ? 0 : -2;
  }
  if (errno != ENOENT) return errno == EFBIG || errno == EFTYPE ? -2 : -1;
  char tmp[1100];
  snprintf(tmp, sizeof tmp, "%s.new", path);
  unlink(tmp);
  int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
  if (fd < 0) return -1;
  size_t put = 0;
  while (put < length) {
    ssize_t n = write(fd, data + put, length - put);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    put += (size_t)n;
  }
  int ok = put == length && !fsync(fd);
  ok = !close(fd) && ok;
  if (!ok || rename(tmp, path)) {
    unlink(tmp);
    return -1;
  }
  ka_sync_dir(path);
  if (ka_read(path, KA_LEGACY_MAX, &old, &old_length)) return -1;
  int same = old_length == length && !memcmp(old, data, length);
  free(old);
  return same ? 0 : -1;
}

static inline void ka_note(const struct ka_legacy_env *e, const char *line)
{
  char path[1024];
  if (ka_path(e, KA_LEGACY_NOTE, path, sizeof path)) return;
  int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0644);
  if (fd < 0) return;
  char stamp[32] = "?";
  time_t now = time(NULL);
  struct tm tm;
  if (gmtime_r(&now, &tm)) strftime(stamp, sizeof stamp, "%Y-%m-%dT%H:%M:%SZ", &tm);
  dprintf(fd, "%s %s\n", stamp, line);
  fsync(fd);
  close(fd);
}

static inline enum ka_legacy ka_legacy_retire(struct ka_legacy_env *e)
{
  char plist[1024], dir[1024], sub[1024], copy[1024];
  if (ka_path(e, KA_LEGACY_PLIST, plist, sizeof plist) || ka_path(e, KA_STATE_DIR, dir, sizeof dir) ||
      ka_path(e, KA_LEGACY_DIR, sub, sizeof sub) || ka_path(e, KA_LEGACY_COPY, copy, sizeof copy)) {
    ka_say(e, "legacy: path too long");
    return KA_LEGACY_FAILED;
  }
  struct stat st;
  if (lstat(plist, &st)) {
    if (errno != ENOENT) {
      ka_say(e, "legacy: %s: %s; left", KA_LEGACY_PLIST, strerror(errno));
      return KA_LEGACY_FAILED;
    }
    int loaded = ka_legacy_loaded(e);
    if (loaded == 0) {
      e->message[0] = 0;
      return KA_LEGACY_NONE;
    }
    if (loaded < 0) {
      ka_say(e, "legacy: launchctl print system/" KA_LEGACY_LABEL " did not answer; tried again later");
      return KA_LEGACY_FAILED;
    }
    ka_bootout(e);
    if (ka_legacy_loaded(e) != 0) {
      ka_say(e, "legacy: system/" KA_LEGACY_LABEL " (no job file) still loaded after launchctl bootout; tried again later");
      return KA_LEGACY_FAILED;
    }
    ka_say(e, "legacy: system/" KA_LEGACY_LABEL " was loaded without its job file: booted out");
    ka_note(e, e->message);
    return KA_LEGACY_RETIRED;
  }
  uint8_t *data = NULL;
  size_t length = 0;
  if (ka_read(plist, KA_LEGACY_MAX, &data, &length)) {
    ka_say(e, "legacy: %s is not a readable job file of at most 64 KiB (%s); left alone", KA_LEGACY_PLIST, strerror(errno));
    return KA_LEGACY_LEFT;
  }
  if (!ka_is_legacy_job(data, length)) {
    free(data);
    ka_say(e, "legacy: %s is not the hand-installed caffeinate job (Label " KA_LEGACY_LABEL ", " KA_LEGACY_PROGRAM "); left alone",
           KA_LEGACY_PLIST);
    return KA_LEGACY_LEFT;
  }
  if (ka_mkdir(dir, 0755) || ka_mkdir(sub, 0755)) {
    free(data);
    ka_say(e, "legacy: cannot make %s (%s); the job stays", KA_LEGACY_DIR, strerror(errno));
    return KA_LEGACY_FAILED;
  }
  int kept = ka_keep_copy(copy, data, length);
  free(data);
  if (kept == -2) {
    ka_say(e, "legacy: %s already holds other bytes; nothing removed (compare the two by hand)", KA_LEGACY_COPY);
    return KA_LEGACY_LEFT;
  }
  if (kept) {
    ka_say(e, "legacy: the copy %s could not be written and verified; the job stays", KA_LEGACY_COPY);
    return KA_LEGACY_FAILED;
  }
  int loaded = ka_legacy_loaded(e);
  if (loaded < 0) {
    ka_say(e, "legacy: launchctl print system/" KA_LEGACY_LABEL " did not answer; the job stays");
    return KA_LEGACY_FAILED;
  }
  if (loaded) {
    ka_bootout(e);
    if (ka_legacy_loaded(e) != 0) {
      ka_say(e, "legacy: system/" KA_LEGACY_LABEL " still loaded after launchctl bootout; its job file stays (copy %s)",
             KA_LEGACY_COPY);
      return KA_LEGACY_FAILED;
    }
  }
  if (unlink(plist)) {
    ka_say(e, "legacy: %s could not be removed (%s)%s", KA_LEGACY_PLIST, strerror(errno),
           loaded ? "; booted out until the next boot" : "");
    return KA_LEGACY_FAILED;
  }
  ka_sync_dir(plist);
  ka_say(e, "legacy: the hand-installed " KA_LEGACY_LABEL " (caffeinate -dims) %s and its job file removed; copy at %s",
         loaded ? "booted out" : "was not loaded", KA_LEGACY_COPY);
  ka_note(e, e->message);
  return KA_LEGACY_RETIRED;
}

#endif
