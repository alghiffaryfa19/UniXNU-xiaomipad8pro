#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Apply 0104 to scratch XNU files and exercise the real promotion and timer policy."""

import argparse
import re
from pathlib import Path
import subprocess
import tempfile


REPO = Path(__file__).resolve().parents[2]
PATCH = REPO / "patches/k27/0104-k27-ui-critical-thread-group-timers.patch"
COALITION = "bsd/kern/sys_coalition.c"
GROUP = "osfmk/kern/thread_group.c"
FLAGS = "osfmk/kern/thread_group.h"
INTERVAL = "osfmk/kern/work_interval.c"
WI_FLAGS = "bsd/sys/work_interval.h"
TIMER = "osfmk/kern/timer_call.c"
FILES = (COALITION, GROUP, FLAGS, INTERVAL, WI_FLAGS, TIMER)


def function(source, name):
    return re.search(r"^\w[^\n]*\n" + name + r"\(.*?^}", source, re.M | re.S)[0]


def region(source, start, end):
    start = source.index(start)
    return source[start:source.index(end, start)]


def flag_definitions(sources):
    macros = re.compile(
        r"^#define (?:THREAD_GROUP_FLAGS_\w+|THREAD_GROUP_EXCLUSIVE_FLAGS_MASK|"
        r"WORK_INTERVAL_TYPE_\w+|WORK_INTERVAL_FLAG_GROUP|WORK_INTERVAL_FLAG_HAS_WORKLOAD_ID)"
        r"\s+[^\n\\]*(?:\\\n[^\n\\]*)*",
        re.M,
    )
    return "\n".join(
        macro for key in (FLAGS, WI_FLAGS) for macro in macros.findall(sources[key])
    )


STUBS = r"""
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CONFIG_THREAD_GROUPS 1
#define __kdebug_only
#define MACHDBG_CODE(a, b) 0
#define KDBG(code, id, flags, old) ((void)(old))
#define ASSERT(x) do { if (!(x)) __builtin_trap(); } while (0)
#define assert ASSERT
#define COALITION_TYPE_JETSAM 1
#define THREAD_GROUP_MAXNAME 24
#define EINVAL 22
#define EFAULT 14
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define TRUE 1
#define FALSE 0
#define BASEPRI_RTQUEUES 96
#define MINPRI_KERNEL 80
#define TH_MODE_FIXED 2
#define TH_MODE_TIMESHARE 3
#define TIMER_CALL_USER_MASK 0x30
#define TIMER_CALL_USER_CRITICAL 0x10
#define TIMER_CALL_USER_BACKGROUND 0x20
#define TIMER_CALL_USER_NORMAL 0x30
#define TIMER_CALL_SYS_BACKGROUND 0x04
#define TASK_POLICY_DARWIN_BG 1
#define TCOAL_PRIO_STAT(x) ((void)0)

struct thread_group { uint32_t tg_flags; char name[THREAD_GROUP_MAXNAME]; };
struct thread { int sched_pri, sched_mode; struct thread_group *home; };
struct work_interval {
    uint32_t wi_creator_pid, wi_default_tg_flags, wi_create_flags;
    struct thread_group *wi_group;
};
struct coalition { int type; struct thread_group *group; };
typedef struct coalition *coalition_t;
typedef struct thread *thread_t;
#define user_addr_t uintptr_t
#define user_size_t size_t
typedef int boolean_t;

static void thread_group_retain(struct thread_group *tg) { (void)tg; }
boolean_t thread_group_valid_flags(uint32_t flags);
static struct thread_group system_group, new_group;
static struct thread_group *tg_system = &system_group;
static bool launched_by_init, locked;
static unsigned machine_updates;

static void thread_group_flags_update_lock(void) { ASSERT(!locked); locked = true; }
static void thread_group_flags_update_unlock(void) { ASSERT(locked); locked = false; }
static int coalition_type(coalition_t coal) { return coal->type; }
static struct thread_group *coalition_get_thread_group(coalition_t coal) { return coal->group; }
static bool current_proc(void) { return launched_by_init; }
static bool proc_isinitproc(bool proc) { return proc; }
static int copyin(uintptr_t in, char *out, size_t count)
{
    if (!in) return EFAULT;
    memcpy(out, (const void *)in, count);
    return 0;
}
#define bzero(out, count) memset(out, 0, count)
static void thread_group_set_name(struct thread_group *tg, const char *name)
{
    snprintf(tg->name, sizeof(tg->name), "%s", name);
}
static void machine_thread_group_flags_update(struct thread_group *tg, uint32_t flags)
{
    ASSERT(locked && tg->tg_flags == flags);
    ++machine_updates;
}
static struct thread_group *thread_group_get_home_group(thread_t t) { return t->home; }
static struct thread_group *thread_group_get(thread_t t) { return t->home; }
static uint32_t thread_group_get_flags(struct thread_group *tg) { return tg->tg_flags; }
static struct thread_group *thread_group_create_and_retain(uint32_t flags)
{
    ASSERT(thread_group_valid_flags(flags));
    new_group.tg_flags = flags;
    return &new_group;
}
static bool proc_get_effective_thread_policy(thread_t t, int policy)
{
    (void)t; (void)policy;
    return false;
}
static bool tcoal_qos_adjust(thread_t t, int32_t *shift, uint64_t *max, boolean_t *limited)
{
    (void)t; (void)shift; (void)max; (void)limited;
    return false;
}
static struct {
    int32_t timer_coalesce_rt_shift, timer_coalesce_bg_shift, timer_coalesce_kt_shift;
    int32_t timer_coalesce_fp_shift, timer_coalesce_ts_shift;
    uint64_t timer_coalesce_rt_abstime_max, timer_coalesce_bg_abstime_max, timer_coalesce_kt_abstime_max;
    uint64_t timer_coalesce_fp_abstime_max, timer_coalesce_ts_abstime_max;
} tcoal_prio_params = {.timer_coalesce_ts_abstime_max = 100, .timer_coalesce_ts_shift = 3,
    .timer_coalesce_bg_abstime_max = 160};
"""


TEST = r"""
static unsigned checks, failures;
#define CHECK(x) do { \
    ++checks; \
    if (!(x)) { ++failures; fprintf(stderr, "line %d: %s\n", __LINE__, #x); } \
} while (0)

static uint64_t timer_leeway(struct thread_group *tg, int urgency)
{
    struct thread t = {.sched_pri = 40, .sched_mode = TH_MODE_TIMESHARE, .home = tg};
    int32_t shift = -1;
    uint64_t maximum = UINT64_MAX;
    boolean_t limited = false;
    timer_compute_leeway(&t, urgency, &shift, &maximum, &limited);
    return maximum;
}

static int set_coalition_name(coalition_t coal, const char *name)
{
    return coalition_info_set_name_internal(coal, (uintptr_t)name, strlen(name));
}

int main(void)
{
    const uint32_t ui = THREAD_GROUP_FLAGS_CRITICAL | THREAD_GROUP_FLAGS_STRICT_TIMERS;
    const char *names[] = {"WindowServer", "com.apple.WindowServer", "backboardd",
        "com.apple.backboardd", "SpringBoard", "com.apple.SpringBoard"};
    struct thread_group tg = {};
    struct coalition coal = {.type = COALITION_TYPE_JETSAM, .group = &tg};
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        unsigned before = machine_updates;
        tg.tg_flags = THREAD_GROUP_FLAGS_DEFAULT;
        launched_by_init = false;
        CHECK(set_coalition_name(&coal, names[i]) == 0);
        CHECK(tg.tg_flags == THREAD_GROUP_FLAGS_DEFAULT && machine_updates == before);
        CHECK(strcmp(tg.name, names[i]) == 0 && timer_leeway(&tg, TIMER_CALL_USER_NORMAL) == 100);
        launched_by_init = true;
        CHECK(set_coalition_name(&coal, names[i]) == 0);
        CHECK(tg.tg_flags == ui && machine_updates == before + 1 && !locked);
        CHECK(timer_leeway(&tg, TIMER_CALL_USER_NORMAL) == 0);
        CHECK(set_coalition_name(&coal, names[i]) == 0);
        CHECK(machine_updates == before + 1);
    }
    const char near_match[] = "WindowServer.helper";
    tg.tg_flags = THREAD_GROUP_FLAGS_APPLICATION | THREAD_GROUP_FLAGS_UI_APP;
    CHECK(set_coalition_name(&coal, near_match) == 0);
    CHECK(tg.tg_flags == (THREAD_GROUP_FLAGS_APPLICATION | THREAD_GROUP_FLAGS_UI_APP));
    CHECK(coalition_info_set_name_internal(&coal, 0, 1) == EFAULT);
    coal.type = 0;
    CHECK(set_coalition_name(&coal, names[0]) == EINVAL);
    coal.type = COALITION_TYPE_JETSAM;
    coal.group = tg_system;
    CHECK(set_coalition_name(&coal, names[0]) == 0);
    CHECK(tg_system->tg_flags == THREAD_GROUP_FLAGS_DEFAULT);
    coal.group = &tg;
    CHECK(set_coalition_name(&coal, names[0]) == 0);
    CHECK(tg.tg_flags == (THREAD_GROUP_FLAGS_APPLICATION | THREAD_GROUP_FLAGS_UI_APP |
        THREAD_GROUP_FLAGS_STRICT_TIMERS));
    CHECK(timer_leeway(&tg, TIMER_CALL_USER_NORMAL) == 0);
    CHECK(timer_leeway(&tg, TIMER_CALL_SYS_BACKGROUND) == tcoal_prio_params.timer_coalesce_bg_abstime_max);

    struct thread creator = {.home = &tg};
    struct thread_group ordinary = {.tg_flags = THREAD_GROUP_FLAGS_APPLICATION};
    struct thread setter = {.home = &ordinary};
    const uint32_t render_types[] = {WORK_INTERVAL_TYPE_CA_RENDER_SERVER, WORK_INTERVAL_TYPE_FRAME_COMPOSITOR};
    for (unsigned i = 0; i < sizeof(render_types) / sizeof(render_types[0]); i++) {
        uint32_t type = render_types[i];
        CHECK(create_group(&setter, type | WORK_INTERVAL_FLAG_GROUP).wi_group->tg_flags == 0);
        CHECK(create_group(&creator, type | WORK_INTERVAL_FLAG_GROUP).wi_group->tg_flags == ui);
        struct work_interval deferred = create_group(&creator,
            type | WORK_INTERVAL_FLAG_GROUP | WORK_INTERVAL_FLAG_HAS_WORKLOAD_ID);
        CHECK(deferred.wi_group == NULL);
        CHECK(set_workload_group(&deferred, &setter, false, false, 0) == ui);
        CHECK(set_workload_group(&deferred, &setter, true, true, THREAD_GROUP_FLAGS_EFFICIENT)
            == THREAD_GROUP_FLAGS_EFFICIENT);
        CHECK(set_workload_group(&deferred, &setter, true, true, THREAD_GROUP_FLAGS_ABSENT) == ui);
        CHECK(set_workload_group(&deferred, &setter, true, false, 0) == ordinary.tg_flags);
        struct work_interval ordinary_deferred = create_group(&setter,
            type | WORK_INTERVAL_FLAG_GROUP | WORK_INTERVAL_FLAG_HAS_WORKLOAD_ID);
        CHECK(ordinary_deferred.wi_group == NULL);
        CHECK(set_workload_group(&ordinary_deferred, &creator, false, false, 0) == THREAD_GROUP_FLAGS_DEFAULT);
    }
    CHECK(create_group(&creator, WORK_INTERVAL_FLAG_GROUP).wi_group->tg_flags == THREAD_GROUP_FLAGS_STRICT_TIMERS);
    CHECK(create_group(&creator, 0).wi_group == &tg);
    creator.home = NULL;
    CHECK(create_group(&creator, WORK_INTERVAL_FLAG_GROUP).wi_group->tg_flags == THREAD_GROUP_FLAGS_DEFAULT);
    printf("UI thread groups: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
"""


def harness(sources):
    groups = sources[GROUP]
    intervals = sources[INTERVAL]
    marker = "thread_group_mark_ui_critical"
    defaults = "work_interval_default_thread_group_flags"
    create_group = region(intervals, "\tstruct thread_group *tg;\n\tif (", "\n\t/* Capture the tg_id")
    workload_fallback = region(intervals, "\t\tif (!wc_avail) {\n\t\t\ttg_flags", "\n#endif")
    workload_create = region(intervals, "\t\t\ttg = thread_group_create_and_retain(tg_flags", "\n\n\t\t\tchar tgname")
    return "\n".join((
        flag_definitions(sources), STUBS, function(groups, "thread_group_valid_flags"),
        function(groups, marker) if marker in groups else "",
        function(sources[COALITION], "coalition_info_set_name_internal"),
        function(sources[TIMER], "timer_compute_leeway"),
        function(intervals, defaults) if defaults in intervals else "",
        "static struct work_interval create_group(thread_t thread, uint32_t create_flags) {",
        "\tstruct work_interval interval = {}, *work_interval = &interval;",
        "\tconst uint64_t work_interval_id = 1;",
        create_group,
        "\treturn interval;\n}",
        "static uint32_t set_workload_group(struct work_interval *work_interval,",
        "    thread_t setter, bool wc_avail, bool found, uint32_t tg_flags) {",
        "\t(void)work_interval;",
        "\tstruct thread_group *tg;",
        "\tif (!found) {",
        workload_fallback.replace("current_thread()", "setter"),
        "\t}",
        workload_create,
        "\treturn tg->tg_flags;\n}",
        TEST,
    ))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("xnu", type=Path, help="read-only k27 source before patch 0104")
    parser.add_argument("--parent", action="store_true", help="run the same tests without applying 0104")
    args = parser.parse_args()
    baseline = {name: (args.xnu / name).read_bytes() for name in FILES}

    with tempfile.TemporaryDirectory(prefix="k27-ui-critical-") as tmp:
        scratch = Path(tmp)
        for name, data in baseline.items():
            path = scratch / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)
        apply = ["git", "--git-dir=/dev/null", "apply", "--whitespace=error-all"]
        if not args.parent:
            subprocess.run([*apply, PATCH], cwd=scratch, check=True)
        sources = {name: (scratch / name).read_text() for name in FILES}
        if not args.parent:
            subprocess.run([*apply, "--reverse", PATCH], cwd=scratch, check=True)
            for name, data in baseline.items():
                if (scratch / name).read_bytes() != data:
                    raise RuntimeError(f"patch reversal changed {name}")
            print("Patch round trip: byte-identical", flush=True)

        code = scratch / "host.c"
        code.write_text(harness(sources))
        binary = scratch / "host"
        subprocess.run(
            ["clang", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", code, "-o", binary],
            cwd=scratch, check=True,
        )
        return subprocess.run([binary], cwd=scratch).returncode


if __name__ == "__main__":
    raise SystemExit(main())
