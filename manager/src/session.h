/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef INNEROS_SESSION_H
#define INNEROS_SESSION_H
#include "inneros.h"

#define LOADER_PORT 9634
#define SESSION_LOG_PORT 9530
#define IO_RECIPE_CAPACITY 131072

typedef struct {
    pid_t loader, compositor, helper;           /* helper: usbipd.elf */
    unsigned loaders, compositors, discoverers, helpers;
} Processes;

typedef struct {
    pid_t pid;
    int status;
} AckResult;

typedef struct {
    char config[PATH_MAX], runtime[PATH_MAX], target[PATH_MAX];
    char recipe[IO_RECIPE_CAPACITY];
    size_t size;
    bool all_cpus;
    char mesa_cache[IO_MESA_CACHE_MAX+1];
    unsigned profiling;
    char pf_targets[IO_PF_TARGETS_MAX+1];
} Launch;

static inline char *launch_cpus_env(const Launch *launch)
{
    return launch->all_cpus ? "PS5WL_CPUS=all" : "PS5WL_CPUS=game";
}

int operation_reserve(Manager *m, const char *id, const char *operation, char error[IO_ERROR]);

int platform_init(Manager *m, bool first);
int platform_boot_id(char id[32]);
int platform_processes(Manager *m, Processes *p);
/* confirm_spawn lets the caller check the process list immediately after success. */
int platform_load(const char *path, bool confirm_spawn);
/* On failure, the backend may supply a user-facing reason in error. */
pid_t platform_compositor(const Launch *launch, bool dashboard, char error[IO_ERROR]);
int platform_alive(pid_t pid);
int platform_close(Manager *m, pid_t pid);
/* A dashboard tile that opens link, a path of the manager's page; icon is the file with its picture. */
int platform_title(Manager *m, const char *title, const char *link, const char *name, const char *icon);
int platform_untitle(Manager *m, const char *title);
/* Its files in the apps folder of either platform. */
int title_files(Manager *m, const char *apps, const char *title, const char *link, const char *name, const char *icon);
void title_files_remove(const char *apps, const char *title);
/* Brings the running session (its compositor) to the front, or the dashboard; the session goes on either way. */
int platform_show(Manager *m, pid_t pid, char error[IO_ERROR]);
int platform_home(Manager *m);
/* Puts the manager's page, the one its dashboard tile opens, on the screen; the session goes on. */
int platform_open(Manager *m);
int platform_autoload(int request); /* -1=query, 0=disable, 1=enable; returns enabled or -1 */

int loader_request(const char *blob, const char *config);
int loader_accept_pc(Ring *ring, unsigned port, unsigned wait_ms);
/* m (optional): its status message shows the loader waiting for the previous session's core to stop. */
int loader_collect(Manager *m,Ring *ring,unsigned port,int *pc_fd,bool want_pc,unsigned connect_ms,unsigned silence_ms,AckResult *out,char error[IO_ERROR]);
void loader_status_text(int status, char out[IO_ERROR]);
int session_recipe(Manager *m, json_object *c, json_object *state, bool install, Launch *launch, char error[IO_ERROR]);
int session_reserve(Manager *m, const char *id, char error[IO_ERROR]);
void session_release(Manager *m);
int session_run_reserved(Manager *m, const char *id, bool install, bool dashboard, char error[IO_ERROR]);
int session_start(Manager *m, const char *id, bool dashboard, char error[IO_ERROR]);
int session_signal(Manager *m, const char *action, char error[IO_ERROR]);
#endif
