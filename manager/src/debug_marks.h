/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef INNEROS_DEBUG_MARKS_H
#define INNEROS_DEBUG_MARKS_H
#include "inneros.h"

/* What the PS5's kernel says of an app that is, or was, in a debugger's hands. The bits are those of sceKernelDebugGetAppStatus. */
enum { DEBUG_SUSPENDED = 1, DEBUG_GPU = 2, DEBUG_COREDUMP = 4 };

typedef struct {
    pid_t pid, parent, tracer;      /* tracer: the debugger attached now, or 0 */
    bool app_known, stopped;
    uint32_t app;                   /* 0: belongs to no app */
    char title[16], name[32];
} DebugProcess;
typedef struct { DebugProcess *list; size_t count, room; } DebugProcesses;

int debug_process_add(DebugProcesses *p, const DebugProcess *one);
/* Both only read. processes: 0 or -1 with errno; marks: 0 or the PS5's error code. */
int platform_debug_processes(Manager *m, DebugProcesses *p);
uint32_t platform_debug_marks(Manager *m, uint32_t app, uint64_t *marks);

void debug_marks_api(Manager *m, Http *r);
#endif
