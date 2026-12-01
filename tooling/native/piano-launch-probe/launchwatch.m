// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// launchwatch: time an app launch to its first window, with the window's CG layer, without any TCC grant (CGWindowList bounds,
// layer and owner pid need no screen-recording permission; names are never read). Part of piano-launch-probe
// (the release analysis).
//
//   launchwatch [-t SEC] [-i MS] [-W PX] [-H PX] [-s] -a APP -p PROC [-- OPENARGS...]
//       runs `/usr/bin/open -a APP [OPENARGS...]` itself (t = 0 is the spawn), finds the NEW process whose executable path ends
//       in /Contents/MacOS/PROC (started at or after the spawn, so a stale instance never counts), polls its windows every MS
//       (default 50) up to SEC (default 30). Stops at the first normal window unless -s (keep watching to the deadline).
//   launchwatch -n ... -p PROC        attach: no spawn (someone else launches; t = 0 is the start of launchwatch).
//   launchwatch -r FILE [-W PX] [-H PX]
//       replay recorded events (host tests): lines "T pid PID" | "T win ID PID LAYER W H" | "T gone" | "T end".
//
// Output (stdout, TSV): one "EV" line per event (pid found, each new window id with layer/bounds/alpha/onscreen, process gone),
// then one RESULT line: app, proc, pid, t_pid, t_first, first_layer, first_size, t_normal, t_modal, windows, verdict.
// Exit: 0 ok (normal window), 1 modal-only, 2 windowless, 3 exited, 4 no-process, 64 usage, 65 replay file error.
#import <CoreFoundation/CoreFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#include <errno.h>
#include <libproc.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/proc_info.h>
#include <sys/time.h>
#include <unistd.h>

#include "launch_verdict.h"

extern char **environ;

static double
now_s(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec + (double)tv.tv_usec / 1e6;
}

static int
verdict_exit(LvVerdict v)
{
    switch (v) {
    case LV_OK: return 0;
    case LV_MODAL_ONLY: return 1;
    case LV_WINDOWLESS: return 2;
    case LV_EXITED: return 3;
    case LV_NO_PROCESS: return 4;
    default: return 2;
    }
}

static void
print_result(const LvState *s, const char *app, const char *proc)
{
    printf("RESULT\tapp=%s\tproc=%s\tpid=%d\tt_pid=%.3f\tt_first=%.3f\tfirst_layer=%d\tfirst_size=%.0fx%.0f\tt_normal=%.3f"
           "\tt_modal=%.3f\twindows=%d\tgone=%.3f\tverdict=%s\n",
        app, proc, s->pid, s->t_pid, s->t_first_any, s->first_layer, s->first_w, s->first_h, s->t_first_normal,
        s->t_first_modal, s->windows_seen, s->t_gone, lv_verdict_name(s->verdict));
    fflush(stdout);
}

// ---- replay (host tests) ----

static int
replay(const char *path, double min_w, double min_h)
{
    FILE *f = fopen(path, "r");
    char line[512];
    LvState s;
    int ids[512];
    int nids = 0;
    if (!f) {
        fprintf(stderr, "launchwatch: cannot open %s\n", path);
        return 65;
    }
    lv_init(&s, min_w, min_h);
    while (fgets(line, sizeof line, f)) {
        double t, w, h;
        int pid, id, layer;
        char kind[16];
        if (line[0] == '#' || line[0] == '\n') {
            continue;
        }
        if (sscanf(line, "%lf %15s", &t, kind) != 2) {
            fprintf(stderr, "launchwatch: bad replay line: %s", line);
            fclose(f);
            return 65;
        }
        if (!strcmp(kind, "pid") && sscanf(line, "%lf %15s %d", &t, kind, &pid) == 3) {
            lv_pid(&s, pid, t);
            printf("EV\t%.3f\tpid\t%d\n", t, pid);
        } else if (!strcmp(kind, "win") && sscanf(line, "%lf %15s %d %d %d %lf %lf", &t, kind, &id, &pid, &layer, &w, &h) == 7) {
            int seen = 0;
            for (int i = 0; i < nids; i++) {
                seen |= ids[i] == id;
            }
            if (!seen && nids < (int)(sizeof ids / sizeof ids[0])) {
                ids[nids++] = id;
            }
            int counted = lv_window(&s, pid, layer, w, h, !seen, t);
            if (!seen) {
                printf("EV\t%.3f\twin\t%d\tpid=%d\tlayer=%d\tsize=%.0fx%.0f\tcounted=%d\n", t, id, pid, layer, w, h, counted);
            }
        } else if (!strcmp(kind, "gone")) {
            lv_gone(&s, t);
            printf("EV\t%.3f\tgone\n", t);
        } else if (!strcmp(kind, "end")) {
            break;
        } else {
            fprintf(stderr, "launchwatch: bad replay line: %s", line);
            fclose(f);
            return 65;
        }
    }
    fclose(f);
    lv_finish(&s);
    print_result(&s, "replay", path);
    return verdict_exit(s.verdict);
}

// ---- live ----

static int
path_matches(const char *path, const char *proc)
{
    char want[PATH_MAX];
    size_t lp = strlen(path), lw;
    snprintf(want, sizeof want, "/Contents/MacOS/%s", proc);
    lw = strlen(want);
    return lp >= lw && !strcmp(path + lp - lw, want);
}

// The newest process whose executable is .../Contents/MacOS/PROC and that started at or after `since` (epoch seconds).
static int
find_pid(const char *proc, double since)
{
    static pid_t pids[8192];
    int n = proc_listallpids(pids, (int)sizeof pids); // a count of pids (libproc divides the byte count)
    int best = 0;
    double best_start = -1;
    for (int i = 0; i < n && i < (int)(sizeof pids / sizeof pids[0]); i++) {
        char path[PROC_PIDPATHINFO_MAXSIZE];
        struct proc_bsdinfo bi;
        double start;
        if (pids[i] <= 0 || proc_pidpath(pids[i], path, sizeof path) <= 0 || !path_matches(path, proc)) {
            continue;
        }
        if (proc_pidinfo(pids[i], PROC_PIDTBSDINFO, 0, &bi, sizeof bi) != (int)sizeof bi) {
            continue;
        }
        start = (double)bi.pbi_start_tvsec + (double)bi.pbi_start_tvusec / 1e6;
        if (start + 0.001 < since || start < best_start) {
            continue;
        }
        best = pids[i];
        best_start = start;
    }
    return best;
}

static int
alive(int pid)
{
    return kill(pid, 0) == 0 || errno == EPERM;
}

static int
num_int(CFDictionaryRef d, CFStringRef key, int dflt)
{
    int v = dflt;
    CFNumberRef n = CFDictionaryGetValue(d, key);
    if (n) {
        CFNumberGetValue(n, kCFNumberIntType, &v);
    }
    return v;
}

static double
num_double(CFDictionaryRef d, CFStringRef key, double dflt)
{
    double v = dflt;
    CFNumberRef n = CFDictionaryGetValue(d, key);
    if (n) {
        CFNumberGetValue(n, kCFNumberDoubleType, &v);
    }
    return v;
}

static void
usage(void)
{
    fprintf(stderr,
        "usage: launchwatch [-t SEC] [-i MS] [-W PX] [-H PX] [-s] [-n] -a APP -p PROC [-- OPENARGS...]\n"
        "       launchwatch -r FILE [-W PX] [-H PX]\n");
}

int
main(int argc, char **argv)
{
    const char *app = NULL, *proc = NULL, *replay_path = NULL;
    double timeout = 30.0, min_w = 200, min_h = 200;
    int interval_ms = 50, settle = 0, attach = 0, opt;
    while ((opt = getopt(argc, argv, "a:p:t:i:W:H:snr:")) != -1) {
        switch (opt) {
        case 'a': app = optarg; break;
        case 'p': proc = optarg; break;
        case 't': timeout = atof(optarg); break;
        case 'i': interval_ms = atoi(optarg); break;
        case 'W': min_w = atof(optarg); break;
        case 'H': min_h = atof(optarg); break;
        case 's': settle = 1; break;
        case 'n': attach = 1; break;
        case 'r': replay_path = optarg; break;
        default: usage(); return 64;
        }
    }
    if (replay_path) {
        return replay(replay_path, min_w, min_h);
    }
    if (!proc || (!attach && !app) || timeout <= 0 || interval_ms < 5) {
        usage();
        return 64;
    }

    LvState s;
    int ids[1024];
    int nids = 0;
    lv_init(&s, min_w, min_h);
    double t0 = now_s();
    printf("START\tepoch=%.3f\tapp=%s\tproc=%s\ttimeout=%.1f\tinterval_ms=%d\tattach=%d\n", t0, app ? app : "-", proc, timeout,
        interval_ms, attach);
    fflush(stdout);
    if (!attach) {
        char *args[64];
        int na = 0;
        pid_t opener;
        args[na++] = "open";
        args[na++] = "-a";
        args[na++] = (char *)app;
        for (int i = optind; i < argc && na < 63; i++) {
            args[na++] = argv[i];
        }
        args[na] = NULL;
        int rc = posix_spawn(&opener, "/usr/bin/open", NULL, NULL, args, environ);
        if (rc != 0) {
            fprintf(stderr, "launchwatch: posix_spawn open: %s\n", strerror(rc));
            return 64;
        }
        // `open` is reaped below without blocking the poll.
    }

    for (;;) {
        double t = now_s() - t0;
        int status;
        while (waitpid(-1, &status, WNOHANG) > 0) {
        }
        if (s.pid == 0) {
            int pid = find_pid(proc, t0 - (attach ? 0.0 : 0.5));
            if (pid) {
                lv_pid(&s, pid, t);
                printf("EV\t%.3f\tpid\t%d\n", t, pid);
                fflush(stdout);
            }
        }
        if (s.pid != 0) {
            if (!alive(s.pid)) {
                lv_gone(&s, t);
                printf("EV\t%.3f\tgone\n", t);
                break;
            }
            CFArrayRef list = CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements,
                kCGNullWindowID);
            if (list) {
                for (CFIndex i = 0; i < CFArrayGetCount(list); i++) {
                    CFDictionaryRef d = CFArrayGetValueAtIndex(list, i);
                    int pid = num_int(d, kCGWindowOwnerPID, 0), id, layer, seen = 0;
                    CGRect r = CGRectZero;
                    CFDictionaryRef b;
                    if (pid != s.pid) {
                        continue;
                    }
                    id = num_int(d, kCGWindowNumber, -1);
                    layer = num_int(d, kCGWindowLayer, -1);
                    b = CFDictionaryGetValue(d, kCGWindowBounds);
                    if (b) {
                        CGRectMakeWithDictionaryRepresentation(b, &r);
                    }
                    for (int k = 0; k < nids; k++) {
                        seen |= ids[k] == id;
                    }
                    if (!seen && nids < (int)(sizeof ids / sizeof ids[0])) {
                        ids[nids++] = id;
                    }
                    int counted = lv_window(&s, pid, layer, r.size.width, r.size.height, !seen, t);
                    if (!seen) {
                        printf("EV\t%.3f\twin\t%d\tpid=%d\tlayer=%d\tsize=%.0fx%.0f\torigin=%.0f,%.0f\talpha=%.2f\tonscreen=%d"
                               "\tcounted=%d\n",
                            t, id, pid, layer, r.size.width, r.size.height, r.origin.x, r.origin.y,
                            num_double(d, kCGWindowAlpha, -1), num_int(d, kCGWindowIsOnscreen, -1), counted);
                        fflush(stdout);
                    }
                }
                CFRelease(list);
            } else {
                printf("EV\t%.3f\terror\tCGWindowListCopyWindowInfo returned NULL (no window server session?)\n", t);
            }
        }
        if (s.verdict == LV_OK && !settle) {
            break;
        }
        if (t >= timeout) {
            break;
        }
        usleep((useconds_t)interval_ms * 1000);
    }
    lv_finish(&s);
    print_result(&s, app ? app : "-", proc);
    return verdict_exit(s.verdict);
}
