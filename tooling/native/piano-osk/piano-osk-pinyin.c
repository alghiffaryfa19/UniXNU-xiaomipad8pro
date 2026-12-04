// SPDX-License-Identifier: BSD-2-Clause-Patent
// Per-user first login. TIS requires a mode's parent input method to be
// enabled first. Enabling adds a choice and preserves the selected layout.
#include <Carbon/Carbon.h>
#include <stdio.h>

static int enable_source(CFStringRef id)
{
  const void *key = kTISPropertyInputSourceID;
  const void *value = id;
  CFDictionaryRef filter = CFDictionaryCreate(NULL, &key, &value, 1,
                                              &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  CFArrayRef matches = TISCreateInputSourceList(filter, true);  // includes installed, disabled modes
  CFRelease(filter);
  int ok = 0;
  if (matches && CFArrayGetCount(matches)) {
    TISInputSourceRef source = (TISInputSourceRef)CFArrayGetValueAtIndex(matches, 0);
    ok = TISGetInputSourceProperty(source, kTISPropertyInputSourceIsEnabled) == kCFBooleanTrue ||
         TISEnableInputSource(source) == noErr;
  }
  if (matches) CFRelease(matches);
  return ok;
}

int main(void)
{
  if (enable_source(CFSTR("com.apple.inputmethod.SCIM")) &&
      enable_source(CFSTR("com.apple.inputmethod.SCIM.ITABC"))) return 0;
  fputs("Simplified Pinyin input source unavailable\n", stderr);
  return 69;
}
