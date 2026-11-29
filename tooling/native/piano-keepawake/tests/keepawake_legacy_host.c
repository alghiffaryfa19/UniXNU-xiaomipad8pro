// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Host tests of LegacyJob.h (run by run-keepawake-host.sh): a scratch directory stands for /, a launchctl stand-in records its
// calls and keeps the "loaded" state in a file.
//   cc -std=c11 -Wall -Wextra -Werror keepawake_legacy_host.c -framework CoreFoundation -o /tmp/kl && /tmp/kl
#include "../LegacyJob.h"
#include <assert.h>

static char gDir[512], gRootDir[600];

static void spath(char *out, size_t size, const char *rel)
{
  snprintf(out, size, "%s%s", gRootDir, rel);
}

static void put(const char *path, const char *text)
{
  FILE *f = fopen(path, "w");
  assert(f);
  fputs(text, f);
  assert(!fclose(f));
}

static int exists(const char *path)
{
  struct stat st;
  return !lstat(path, &st);
}

static char *slurp(const char *path)
{
  static char buf[70000];
  FILE *f = fopen(path, "r");
  if (!f) return NULL;
  size_t n = fread(buf, 1, sizeof buf - 1, f);
  fclose(f);
  buf[n] = 0;
  return buf;
}

static void flag(const char *name, int on)
{
  char p[700];
  snprintf(p, sizeof p, "%s/%s", gDir, name);
  if (on) put(p, "1\n");
  else unlink(p);
}

static const char *calls(void)
{
  char p[700];
  snprintf(p, sizeof p, "%s/calls", gDir);
  const char *c = slurp(p);
  return c ? c : "";
}

static void reset_calls(void)
{
  char p[700];
  snprintf(p, sizeof p, "%s/calls", gDir);
  unlink(p);
}

// The job exactly as it was installed by hand on 2026-11-17 (QUEUE-tablet.md 2026-11-29 13:3x).
static const char kLegacy[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
    "<plist version=\"1.0\"><dict>\n"
    "<key>Label</key><string>com.unixnu.piano.keepawake</string>\n"
    "<key>ProgramArguments</key><array><string>/usr/bin/caffeinate</string><string>-dims</string></array>\n"
    "<key>RunAtLoad</key><true/>\n<key>KeepAlive</key><true/>\n</dict></plist>\n";

static enum ka_legacy retire(struct ka_legacy_env *e)
{
  enum ka_legacy r = ka_legacy_retire(e);
  printf("  %d %s\n", (int)r, e->message);
  return r;
}

int main(void)
{
  snprintf(gDir, sizeof gDir, "%s/ka-legacy-XXXXXX", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
  assert(mkdtemp(gDir));
  snprintf(gRootDir, sizeof gRootDir, "%s/root", gDir);
  char p[800], lc[700], plist[800], copy[800], note[800];
  snprintf(p, sizeof p, "%s/Library/LaunchDaemons", gRootDir);
  assert(!mkdir(gRootDir, 0755));
  snprintf(lc, sizeof lc, "%s/Library", gRootDir);
  assert(!mkdir(lc, 0755) && !mkdir(p, 0755));
  snprintf(lc, sizeof lc, "%s/private", gRootDir);
  assert(!mkdir(lc, 0755));
  snprintf(lc, sizeof lc, "%s/private/var", gRootDir);
  assert(!mkdir(lc, 0755));
  snprintf(lc, sizeof lc, "%s/private/var/db", gRootDir);
  assert(!mkdir(lc, 0755));
  spath(plist, sizeof plist, KA_LEGACY_PLIST);
  spath(copy, sizeof copy, KA_LEGACY_COPY);
  spath(note, sizeof note, KA_LEGACY_NOTE);
  // the launchctl stand-in
  snprintf(lc, sizeof lc, "%s/launchctl", gDir);
  char script[2048];
  snprintf(script, sizeof script,
           "#!/bin/sh\n"
           "D='%s'\n"
           "echo \"$*\" >> \"$D/calls\"\n"
           "case \"$1\" in\n"
           "  print) [ -e \"$D/loaded\" ] && exit 0; exit 113 ;;\n"
           "  bootout) [ -e \"$D/stuck\" ] && exit 5; rm -f \"$D/loaded\"; exit 0 ;;\n"
           "esac\n"
           "exit 64\n",
           gDir);
  put(lc, script);
  assert(!chmod(lc, 0755));
  struct ka_legacy_env e = {gRootDir, lc, {0}};

  printf("1. nothing there\n");
  assert(retire(&e) == KA_LEGACY_NONE && !e.message[0]);
  assert(!strcmp(calls(), "print system/com.unixnu.piano.keepawake\n"));
  spath(p, sizeof p, KA_STATE_DIR);
  assert(!exists(p));   // nothing is made when there is nothing to retire

  printf("2. the hand-installed job, loaded: copied, booted out, removed\n");
  reset_calls();
  put(plist, kLegacy);
  flag("loaded", 1);
  assert(retire(&e) == KA_LEGACY_RETIRED);
  assert(!exists(plist) && exists(copy) && !strcmp(slurp(copy), kLegacy));
  assert(!strcmp(calls(), "print system/com.unixnu.piano.keepawake\nbootout system/com.unixnu.piano.keepawake\n"
                          "print system/com.unixnu.piano.keepawake\n"));
  assert(strstr(slurp(note), "booted out and its job file removed"));
  assert(strstr(e.message, KA_LEGACY_COPY));

  printf("3. again: nothing to do\n");
  reset_calls();
  assert(retire(&e) == KA_LEGACY_NONE);
  assert(!strcmp(calls(), "print system/com.unixnu.piano.keepawake\n"));

  printf("4. the job file back by hand (the same bytes), not loaded: removed without a bootout, the copy reused\n");
  reset_calls();
  put(plist, kLegacy);
  assert(retire(&e) == KA_LEGACY_RETIRED && !exists(plist) && strstr(e.message, "was not loaded"));
  assert(!strstr(calls(), "bootout"));

  printf("5. bootout does not take: the job file stays; later it does\n");
  reset_calls();
  put(plist, kLegacy);
  flag("loaded", 1);
  flag("stuck", 1);
  assert(retire(&e) == KA_LEGACY_FAILED && exists(plist) && strstr(e.message, "still loaded"));
  flag("stuck", 0);
  assert(retire(&e) == KA_LEGACY_RETIRED && !exists(plist));

  printf("6. loaded without its job file: booted out\n");
  reset_calls();
  flag("loaded", 1);
  assert(retire(&e) == KA_LEGACY_RETIRED && strstr(e.message, "without its job file"));
  assert(strstr(calls(), "bootout system/com.unixnu.piano.keepawake"));
  flag("loaded", 1);
  flag("stuck", 1);
  assert(retire(&e) == KA_LEGACY_FAILED);
  flag("stuck", 0);
  flag("loaded", 0);

  printf("7. not that job: left alone, never booted out\n");
  const char *foreign[] = {
      // same label, another program (the owner's own variant)
      "<plist version=\"1.0\"><dict><key>Label</key><string>com.unixnu.piano.keepawake</string>"
      "<key>ProgramArguments</key><array><string>/usr/local/bin/mine</string></array></dict></plist>",
      // caffeinate under another label
      "<plist version=\"1.0\"><dict><key>Label</key><string>com.example.keepawake</string>"
      "<key>ProgramArguments</key><array><string>/usr/bin/caffeinate</string></array></dict></plist>",
      // not a property list
      "caffeinate -dims\n",
      // an array, not a job
      "<plist version=\"1.0\"><array><string>com.unixnu.piano.keepawake</string></array></plist>",
      // empty arguments
      "<plist version=\"1.0\"><dict><key>Label</key><string>com.unixnu.piano.keepawake</string>"
      "<key>ProgramArguments</key><array/></dict></plist>",
  };
  for (unsigned i = 0; i < sizeof foreign / sizeof foreign[0]; ++i) {
    reset_calls();
    put(plist, foreign[i]);
    flag("loaded", 1);
    assert(retire(&e) == KA_LEGACY_LEFT && exists(plist) && !strcmp(slurp(plist), foreign[i]));
    assert(!strstr(calls(), "bootout") && strstr(e.message, "left alone"));
  }
  flag("loaded", 0);

  printf("8. Program instead of ProgramArguments: still that job\n");
  put(plist, "<plist version=\"1.0\"><dict><key>Label</key><string>com.unixnu.piano.keepawake</string>"
             "<key>Program</key><string>/usr/bin/caffeinate</string></dict></plist>");
  assert(!unlink(copy));
  assert(retire(&e) == KA_LEGACY_RETIRED && !exists(plist) && strstr(slurp(copy), "<key>Program</key>"));

  printf("9. a different earlier copy: nothing removed\n");
  put(plist, kLegacy);
  flag("loaded", 1);
  reset_calls();
  assert(retire(&e) == KA_LEGACY_LEFT && exists(plist) && strstr(e.message, "other bytes"));
  assert(!strstr(calls(), "bootout"));
  assert(!unlink(copy));
  assert(retire(&e) == KA_LEGACY_RETIRED && !strcmp(slurp(copy), kLegacy));

  printf("10. a symbolic link, a directory, a file over 64 KiB: left alone\n");
  snprintf(p, sizeof p, "%s/elsewhere.plist", gDir);
  put(p, kLegacy);
  assert(!symlink(p, plist));
  assert(retire(&e) == KA_LEGACY_LEFT && exists(plist));
  assert(!unlink(plist));
  assert(!mkdir(plist, 0755));
  assert(retire(&e) == KA_LEGACY_LEFT);
  assert(!rmdir(plist));
  {
    static char big[KA_LEGACY_MAX + 2];
    memset(big, ' ', sizeof big - 1);
    memcpy(big, kLegacy, sizeof kLegacy - 1);   // valid XML, then blanks past the limit
    put(plist, big);
    assert(retire(&e) == KA_LEGACY_LEFT && exists(plist));
    assert(!unlink(plist));
  }

  printf("11. launchctl does not run: tried again later, the job file stays\n");
  put(plist, kLegacy);
  struct ka_legacy_env gone = {gRootDir, "/nonexistent/launchctl", {0}};
  assert(retire(&gone) == KA_LEGACY_FAILED && exists(plist) && strstr(gone.message, "did not answer"));
  assert(retire(&e) == KA_LEGACY_RETIRED && !exists(plist));

  printf("12. the state directory cannot be made: the job stays\n");
  put(plist, kLegacy);
  struct ka_legacy_env bad = {gDir, lc, {0}};   // a root without private/var/db
  snprintf(p, sizeof p, "%s%s", gDir, "/Library");
  assert(!mkdir(p, 0755));
  snprintf(p, sizeof p, "%s%s", gDir, "/Library/LaunchDaemons");
  assert(!mkdir(p, 0755));
  snprintf(p, sizeof p, "%s%s", gDir, KA_LEGACY_PLIST);
  put(p, kLegacy);
  assert(retire(&bad) == KA_LEGACY_FAILED && exists(p) && strstr(bad.message, "cannot make"));
  assert(retire(&e) == KA_LEGACY_RETIRED);

  char cmd[700];
  snprintf(cmd, sizeof cmd, "rm -rf '%s'", gDir);
  assert(!system(cmd));
  printf("keepawake_legacy_host: ok\n");
  return 0;
}
