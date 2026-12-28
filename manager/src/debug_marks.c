/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "debug_marks.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

int debug_process_add(DebugProcesses *p, const DebugProcess *one)
{
    if (p->count == p->room) {
        size_t room = p->room ? 2*p->room : 128;
        DebugProcess *list = realloc(p->list,room*sizeof(*list));
        if (!list) return -1;
        p->list = list;
        p->room = room;
    }
    p->list[p->count++] = *one;
    return 0;
}

/* By app, those whose app could not be read last. */
static int by_app(const void *left, const void *right)
{
    const DebugProcess *a = left, *b = right;
    if (a->app_known != b->app_known) return b->app_known-a->app_known;
    if (a->app_known && a->app != b->app) return a->app < b->app ? -1 : 1;
    return (a->pid > b->pid)-(a->pid < b->pid);
}

static json_object *process_json(const DebugProcesses *p, const DebugProcess *one)
{
    json_object *o = json_object_new_object();
    json_object_object_add(o,"pid",json_object_new_int(one->pid));
    json_object_object_add(o,"parent",json_object_new_int(one->parent));
    json_object_object_add(o,"name",json_object_new_string(one->name));
    json_object_object_add(o,"stopped",json_object_new_boolean(one->stopped));
    json_object *tracer = NULL;
    if (one->tracer) {
        tracer = json_object_new_object();
        json_object_object_add(tracer,"pid",json_object_new_int(one->tracer));
        for (size_t i = 0; i < p->count; ++i)
            if (p->list[i].pid == one->tracer) json_object_object_add(tracer,"name",json_object_new_string(p->list[i].name));
    }
    json_object_object_add(o,"tracer",tracer);
    return o;
}

/* The kernel answers per app, so the marks are the app's and its processes are listed under it. marks is null where they could not be read. */
static json_object *app_json(Manager *m, const DebugProcesses *p, size_t first, size_t end)
{
    const DebugProcess *one = &p->list[first];
    json_object *o = json_object_new_object(), *marks = NULL, *processes = json_object_new_array();
    json_object_object_add(o,"app_id",one->app_known ? json_object_new_int64(one->app) : NULL);
    json_object_object_add(o,"title_id",json_object_new_string(one->title));
    if (one->app_known) {
        uint64_t bits = 0;
        uint32_t error = platform_debug_marks(m,one->app,&bits);
        if (error) {
            char code[16];
            snprintf(code,sizeof(code),"0x%08x",error);
            json_object_object_add(o,"error",json_object_new_string(code));
        } else {
            marks = json_object_new_array();
            if (bits & DEBUG_SUSPENDED) json_object_array_add(marks,json_object_new_string("suspended"));
            if (bits & DEBUG_GPU) json_object_array_add(marks,json_object_new_string("gpu"));
            if (bits & DEBUG_COREDUMP) json_object_array_add(marks,json_object_new_string("coredump"));
        }
    }
    json_object_object_add(o,"marks",marks);
    for (size_t i = first; i < end; ++i) json_object_array_add(processes,process_json(p,&p->list[i]));
    json_object_object_add(o,"processes",processes);
    return o;
}

void debug_marks_api(Manager *m, Http *r)
{
    DebugProcesses p = {0};
    log_line(m->ring,"manager","info","Reading the PS5's debug marks");
    if (platform_debug_processes(m,&p)) {
        char error[IO_ERROR];
        snprintf(error,sizeof(error),"Could not list the PS5's processes: %s",strerror(errno));
        api_error(r,500,error);
        free(p.list);
        return;
    }
    if (p.count) qsort(p.list,p.count,sizeof(*p.list),by_app);
    json_object *o = json_object_new_object(), *apps = json_object_new_array();
    for (size_t i = 0, end; i < p.count; i = end) {
        for (end = i+1; end < p.count && p.list[end].app_known == p.list[i].app_known &&
                        (!p.list[i].app_known || p.list[end].app == p.list[i].app); ++end) {}
        json_object_array_add(apps,app_json(m,&p,i,end));
    }
    free(p.list);
    log_line(m->ring,"manager","info","The PS5's debug marks are read");
    json_object_object_add(o,"apps",apps);
    api_json(r,200,o);
}
