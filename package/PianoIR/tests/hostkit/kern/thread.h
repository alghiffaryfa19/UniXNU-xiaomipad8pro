// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-test mock of kern/thread.h: the thread calls the kext TU links (start/terminate/name) as no-ops.
#pragma once
#include <stdint.h>

typedef struct thread *thread_t;
typedef struct task *task_t;
typedef int wait_result_t;
typedef int kern_return_t;
#define KERN_SUCCESS 0
#define THREAD_UNINT 1

extern thread_t current_thread(void);
kern_return_t kernel_thread_start(void (*)(void *, wait_result_t), void *, thread_t *);
void thread_deallocate(thread_t);
void thread_set_thread_name(thread_t, const char *);
void thread_terminate(thread_t);
#define kernel_task ((task_t)0)
