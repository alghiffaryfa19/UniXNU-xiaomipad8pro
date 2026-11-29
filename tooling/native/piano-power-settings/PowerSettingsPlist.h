// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The settings plist (/Library/Preferences/com.unixnu.piano.plist): read as a file (not through cfprefsd, whose cache could be stale for
// a root daemon) and written atomically (a temporary file in the same directory, fsync, rename), keeping every other key it holds.
#ifndef PIANO_POWER_SETTINGS_PLIST_H
#define PIANO_POWER_SETTINGS_PLIST_H

#include "PowerSettingsModel.h"
#include <CoreFoundation/CoreFoundation.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

enum ps_plist_state { PS_PLIST_ABSENT, PS_PLIST_OK, PS_PLIST_BAD };

static inline CFStringRef ps_cf(const char *s) { return CFStringCreateWithCString(kCFAllocatorDefault, s, kCFStringEncodingUTF8); }

// The plist's dictionary, a mutable copy (an empty one when the file is absent or not a dictionary); *state says which.
static inline CFMutableDictionaryRef ps_plist_read(const char *path, enum ps_plist_state *state)
{
  CFMutableDictionaryRef out = CFDictionaryCreateMutable(kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  *state = PS_PLIST_ABSENT;
  FILE *f = fopen(path, "rb");
  if (!f) return out;
  *state = PS_PLIST_BAD;
  CFMutableDataRef data = CFDataCreateMutable(kCFAllocatorDefault, 0);
  unsigned char buf[4096];
  size_t n;
  size_t total = 0;
  while ((n = fread(buf, 1, sizeof buf, f)) > 0 && total < (1u << 20)) {
    CFDataAppendBytes(data, buf, (CFIndex)n);
    total += n;
  }
  fclose(f);
  CFPropertyListRef plist = CFPropertyListCreateWithData(kCFAllocatorDefault, data, kCFPropertyListImmutable, NULL, NULL);
  CFRelease(data);
  if (plist && CFGetTypeID(plist) == CFDictionaryGetTypeID()) {
    CFRelease(out);
    out = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, (CFDictionaryRef)plist);
    *state = PS_PLIST_OK;
  }
  if (plist) CFRelease(plist);
  return out;
}

// The settings in DICT: a key that is missing takes its default; one that is not a string or not one of its two values also does, and
// BAD counts those (0 also for a missing plist or missing keys: the defaults' case, not an error).
static inline struct ps_settings ps_plist_settings(CFDictionaryRef dict, int *bad)
{
  struct ps_settings s = ps_defaults();
  *bad = 0;
  for (int k = 0; k < PS_NKEYS; ++k) {
    CFStringRef key = ps_cf(ps_key_names[k]);
    CFTypeRef v = CFDictionaryGetValue(dict, key);
    CFRelease(key);
    if (!v) continue;
    char text[32] = "";
    int value = -1;
    if (CFGetTypeID(v) == CFStringGetTypeID() && CFStringGetCString((CFStringRef)v, text, sizeof text, kCFStringEncodingUTF8))
      value = ps_value_parse_for(k, text);
    if (value < 0) ++*bad;
    else s.v[k] = value;
  }
  return s;
}

// Writes SETTINGS into the plist at PATH, other keys kept; 0 or -errno. As root the file is root:wheel 0644.
static inline int ps_plist_write(const char *path, const struct ps_settings *settings)
{
  enum ps_plist_state state;
  CFMutableDictionaryRef dict = ps_plist_read(path, &state);
  for (int k = 0; k < PS_NKEYS; ++k) {
    CFStringRef key = ps_cf(ps_key_names[k]), val = ps_cf(ps_value_name(k, settings->v[k]));
    CFDictionarySetValue(dict, key, val);
    CFRelease(key);
    CFRelease(val);
  }
  CFDataRef xml = CFPropertyListCreateData(kCFAllocatorDefault, dict, kCFPropertyListXMLFormat_v1_0, 0, NULL);
  CFRelease(dict);
  if (!xml) return -EINVAL;
  char tmp[1100];
  snprintf(tmp, sizeof tmp, "%s.new.%d", path, (int)getpid());
  int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644);
  int err = 0;
  if (fd < 0) err = -errno;
  else {
    const unsigned char *p = CFDataGetBytePtr(xml);
    CFIndex left = CFDataGetLength(xml);
    while (left > 0) {
      ssize_t w = write(fd, p, (size_t)left);
      if (w < 0 && errno == EINTR) continue;
      if (w <= 0) { err = -errno; break; }
      p += w;
      left -= w;
    }
    if (!err && fchmod(fd, 0644)) err = -errno;
    if (!err && geteuid() == 0 && fchown(fd, 0, 0)) err = -errno;
    if (!err && fsync(fd)) err = -errno;
    if (close(fd) && !err) err = -errno;
  }
  CFRelease(xml);
  if (!err && rename(tmp, path)) err = -errno;
  if (err) unlink(tmp);
  return err;
}

#endif
