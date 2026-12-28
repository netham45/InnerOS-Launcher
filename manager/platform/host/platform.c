/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "session.h"
#include "debug_marks.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern char **environ;

int platform_init(Manager *m, bool first)
{
    (void)m; (void)first;
    return signal(SIGCHLD,SIG_IGN) == SIG_ERR ? -1 : 0;
}

void platform_diagnostics_info(json_object *system)
{
    json_object_object_add(system,"platform",json_object_new_string("host"));
}

int platform_boot_id(char id[32])
{
    FILE *f = fopen("/proc/stat","r");
    if (!f) return -1;
    unsigned long long boot = 0;
    char b[512];
    while (fgets(b,sizeof(b),f)) if (sscanf(b,"btime %llu",&boot) == 1) break;
    fclose(f);
    if (!boot) { errno = EIO; return -1; }
    snprintf(id,32,"%llu",boot);
    return 0;
}

int platform_processes(Manager *m, Processes *p)
{
    *p = (Processes){0};
    char loader[PATH_MAX], compositor[PATH_MAX], discover[PATH_MAX], helper[PATH_MAX];
    path_make(helper,m->root,"bin/usbipd.elf");
    path_make(loader,m->root,"bin/loader.elf");
    path_make(compositor,m->root,"native/bin/ps5wl-compositor.elf");
    path_make(discover,m->root,"bin/discover.elf");
    DIR *proc = opendir("/proc");
    if (!proc) return -1;
    for (struct dirent *d; (d = readdir(proc));) {
        if (*d->d_name < '1' || *d->d_name > '9' || strspn(d->d_name,"0123456789") != strlen(d->d_name)) continue;
        char name[128];
        if (snprintf(name,sizeof(name),"/proc/%s/cmdline",d->d_name) >= (int)sizeof(name)) continue;
        int fd = open(name,O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        char b[2*PATH_MAX];
        ssize_t len = read(fd,b,sizeof(b)-1);
        close(fd);
        if (len <= 0) continue;
        b[len] = 0;
        const char *second = b+strlen(b)+1;
        bool l = !strcmp(b,loader) || (second < b+len && !strcmp(second,loader));
        bool c = !strcmp(b,compositor) || (second < b+len && !strcmp(second,compositor));
        if (l) { p->loader = (pid_t)atoi(d->d_name); ++p->loaders; }
        if (c) { p->compositor = (pid_t)atoi(d->d_name); ++p->compositors; }
        if (!strcmp(b,discover) || (second < b+len && !strcmp(second,discover))) ++p->discoverers;
        if (!strcmp(b,helper) || (second < b+len && !strcmp(second,helper))) { p->helper = (pid_t)atoi(d->d_name); ++p->helpers; }
    }
    closedir(proc);
    return 0;
}

/* A file stands in for the PS5's kernel: "process PID PARENT TRACER APP STOPPED TITLE NAME" (APP -1: unreadable, TITLE -: none) and "app ID MARKS ERROR". */
static FILE *debug_marks_file(Manager *m)
{
    char path[PATH_MAX];
    return path_make(path,m->root,"run/debug-marks") ? NULL : fopen(path,"r");
}
int platform_debug_processes(Manager *m, DebugProcesses *p)
{
    FILE *f = debug_marks_file(m);
    if (!f) return -1;
    char line[256];
    int rc = 0;
    while (!rc && fgets(line,sizeof(line),f)) {
        DebugProcess one = {0};
        long long app;
        int stopped;
        if (sscanf(line,"process %d %d %d %lld %d %15s %31[^\n]",&one.pid,&one.parent,&one.tracer,&app,&stopped,one.title,one.name) != 7) continue;
        if ((one.app_known = app >= 0)) one.app = (uint32_t)app;
        one.stopped = stopped;
        if (!strcmp(one.title,"-")) *one.title = 0;
        rc = debug_process_add(p,&one);
    }
    fclose(f);
    return rc;
}
uint32_t platform_debug_marks(Manager *m, uint32_t app, uint64_t *marks)
{
    FILE *f = debug_marks_file(m);
    if (!f) return 1;
    char line[256];
    unsigned id, bits, error = 0;
    while (fgets(line,sizeof(line),f))
        if (sscanf(line,"app %u %x %x",&id,&bits,&error) == 3 && id == app) { *marks = bits; break; }
        else error = 0;
    fclose(f);
    return error;
}

int platform_load(const char *path, bool confirm_spawn)
{
    (void)confirm_spawn; /* posix_spawn does not return before exec on Linux. */
    pid_t p;
    char *argv[] = {(char *)path,NULL};
    int rc = posix_spawn(&p,path,NULL,NULL,argv,environ);
    if (rc) { errno = rc; return -1; }
    return 0;
}
pid_t platform_compositor(const Launch *l, bool dashboard, char error[IO_ERROR])
{
    (void)dashboard; (void)error;
    char config[PATH_MAX+32], runtime[PATH_MAX+32];
    char cache[sizeof("PS5WL_MESA_CACHE_NAME=")+IO_MESA_CACHE_MAX];
    char pf[IO_PF_ENV_SIZE];
    profiling_env(pf,l->profiling);
    char pf_targets[IO_PF_TARGETS_ENV_SIZE];
    snprintf(config,sizeof(config),"PS5WL_SESSION_CONFIG=%s",l->config);
    snprintf(runtime,sizeof(runtime),"PS5WL_RUNTIME_DIR=%s",l->runtime);
    char *argv[] = {(char *)l->target,NULL};
    char *env[] = {config,runtime,
        launch_cpus_env(l),pf,
        "PS5WL_LOG_WAIT_MS=500","PATH=/usr/bin:/bin","PS5WL_LAUNCHER_VERSION=" INNEROS_LAUNCHER_VERSION,NULL,NULL,NULL,NULL};
    size_t n = sizeof(env)/sizeof(*env)-4;
    if (strcmp(l->mesa_cache,IO_MESA_CACHE_DEFAULT)) {
        snprintf(cache,sizeof(cache),"PS5WL_MESA_CACHE_NAME=%s",l->mesa_cache);
        env[n++] = cache;
    }
    if (profiling_targets_env(pf_targets,l->pf_targets)) env[n++] = pf_targets;
    env[n] = NULL;
    pid_t p = fork();
    if (!p) { execve(l->target,argv,env); _exit(127); }
    return p;
}
int platform_alive(pid_t pid) { return pid > 0 && (!kill(pid,0) || errno == EPERM); }
int platform_close(Manager *m, pid_t pid) { (void)m; return kill(pid,SIGKILL); }

/* A folder and a list stand in for the PS5's apps and its dashboard. */
int platform_title(Manager *m, const char *title, const char *link, const char *name, const char *icon)
{
    char apps[PATH_MAX];
    return path_make(apps,m->root,"app") || title_files(m,apps,title,link,name,icon) ? -1 : 0;
}
int platform_untitle(Manager *m, const char *title)
{
    char apps[PATH_MAX];
    if (path_make(apps,m->root,"app")) return -1;
    title_files_remove(apps,title);
    return 0;
}
static int shell(Manager *m, const char *what)
{
    char path[PATH_MAX];
    if (path_make(path,m->root,"run/shell")) return -1;
    int fd = open(path,O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC,0600);
    if (fd < 0) return -1;
    int rc = fd_write(fd,what,strlen(what));
    close(fd);
    return rc;
}
int platform_show(Manager *m, pid_t pid, char error[IO_ERROR]) { (void)pid; (void)error; return shell(m,"linux\n"); }
int platform_home(Manager *m) { return shell(m,"dashboard\n"); }
int platform_open(Manager *m) { return shell(m,"manager\n"); }
int platform_autoload(int request) { (void)request; errno = ENOTSUP; return -1; }
