/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "installs.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef INNEROS_PS5
#include "console.h"
#include <ps5/klog.h>
#include <sys/syscall.h>

#define PS5_RUNTIME_SOCKETS "/system_tmp/inneros"
#define PS5_OLD_RUNTIME_SOCKETS IO_ROOT "/run/sock"
#include "ps5log.h"
#define MANAGER_STARTUP_LOG_PORT 9645
#endif

static Ring *startup_ring;

static void startup_note(const char *stage, const char *detail)
{
    int saved = errno;
    char line[IO_ERROR+96];
    int n = snprintf(line,sizeof(line),"%s%s%s",stage,detail ? ": " : "",detail ? detail : "");
    if (n > 0 && (size_t)n < sizeof(line)) {
        if (startup_ring) log_line(startup_ring,"manager","info",line);
#ifdef INNEROS_PS5
        ps5log_ring("%s",line);
        klog_printf("InnerOS manager: %s\n",line);
#else
        if (!startup_ring) fprintf(stderr,"%s\n",line);
#endif
    }
    errno = saved;
}

static int startup_failed(const char *stage, const char *detail)
{
    char reason[128];
    if (!detail || !*detail) {
        int error = errno;
        snprintf(reason,sizeof(reason),"errno=%d (%s)",error,strerror(error));
        detail = reason;
    }
    startup_note(stage,detail);
#ifdef INNEROS_PS5
    ps5log_flush_wait(300);
#endif
    return 1;
}

static bool stripe_feature(json_object *features)
{
    if (!json_object_is_type(features,json_type_array)) return false;
    for (size_t i = 0; i < json_object_array_length(features); ++i) {
        json_object *v = json_object_array_get_idx(features,i);
        if (json_object_is_type(v,json_type_string) &&
            (size_t)json_object_get_string_len(v) == sizeof("disk_stripe_v1") - 1 &&
            !strcmp(json_object_get_string(v),"disk_stripe_v1")) return true;
    }
    return false;
}

int main(int argc, char **argv)
{
    static Manager m = {.lock = PTHREAD_MUTEX_INITIALIZER, .changed = PTHREAD_COND_INITIALIZER, .pc_collector = -1};
    const char *root = IO_ROOT;
#ifndef INNEROS_PS5
    if (argc == 3 && !strcmp(argv[1],"--root")) root = argv[2];
    else if (argc != 1) { fprintf(stderr,"usage: %s [--root /path]\n",argv[0]); return 2; }
#else
    (void)argc; (void)argv;
    syscall(SYS_thr_set_name,-1,"inneros-manager");
    klog_puts("InnerOS manager: main entered");
    if (ps5log_init("inneros-manager-startup",MANAGER_STARTUP_LOG_PORT))
        klog_perror("InnerOS manager startup TCP logger");
    ps5log_ring("main entered");
    /* Keep ownership until exit, including while starting up or draining clients. */
    if (mkdirs(IO_ROOT "/run",0700) || ps5_manager_lock()<0)
        return startup_failed("InnerOS manager ownership",NULL);
#endif
    if (*root != '/' || strlen(root) > 256 || strpbrk(root,"\r\n:|")) return 2;
    strcpy(m.root,root);
    signal(SIGPIPE,SIG_IGN);
    char startup_path[PATH_MAX];
    if (path_make(startup_path,root,"run") || mkdirs(startup_path,0700))
        return startup_failed("Startup directory",NULL);
    startup_note("Preparing directories",NULL);
    const char *dirs[] = {"configs","state","disks","logs","core","bin","native/cache","native/pulse","native/log","installer"};
    for (size_t i = 0; i < sizeof(dirs)/sizeof(*dirs); ++i) {
        char path[PATH_MAX];
        if (path_make(path,root,"%s",dirs[i]) || mkdirs(path,0700)) return startup_failed("InnerOS directory",NULL);
    }
    char settings[PATH_MAX], error[IO_ERROR];
    if (path_make(settings,root,"manager.yaml")) return startup_failed("Settings path",NULL);
    struct stat st;
    bool first = lstat(settings,&st) && errno == ENOENT;
    if (first) {
        startup_note("Writing default settings",NULL);
        m.cfg = (Settings){.bind = "127.0.0.1",.port = IO_PORT,.max_mib = 16,
            .mesa_cache = IO_MESA_CACHE_DEFAULT,
            .failed_unit_diag = false,
            .profiling = IO_PF_ALL,
            .dns_count = 3,.dns = {"1.1.1.1","8.8.8.8","9.9.9.9"}};
#ifdef INNEROS_PS5
        strcpy(m.cfg.sockets,PS5_RUNTIME_SOCKETS);
#else
        if (path_make(m.cfg.sockets,root,"run/sock")) return startup_failed("Socket directory path",NULL);
#endif
        if (settings_save(settings,&m.cfg)) return startup_failed("Write settings",NULL);
    }
    startup_note("Loading settings",NULL);
    if (settings_load(settings,&m.cfg,error)) return startup_failed("Load settings",error);
    char features_path[PATH_MAX];
    if (path_make(features_path,root,IO_FEATURES)) return startup_failed("Component features path",NULL);
    json_object *features = json_file(features_path);
    m.stripe_ok = stripe_feature(field(features,"core")) && stripe_feature(field(features,"frontend"));
    json_object_put(features);
#ifdef INNEROS_PS5
    if (m.cfg.port != IO_PORT) return startup_failed("Load settings","http.port does not match the PS5 manager port");
    /* The previous factory path is on /data, where PS5 Unix socket bind fails. */
    if (!strcmp(m.cfg.sockets,PS5_OLD_RUNTIME_SOCKETS)) {
        strcpy(m.cfg.sockets,PS5_RUNTIME_SOCKETS);
        startup_note("Migrating socket directory",m.cfg.sockets);
        if (settings_save(settings,&m.cfg)) return startup_failed("Save migrated socket directory",NULL);
    }
#endif
    startup_note("Binding HTTP listener",NULL);
    int fd = http_listen(m.cfg.bind,m.cfg.port);
    if (fd < 0) return startup_failed("Bind manager",NULL);
    startup_note("Loading access token",NULL);
    if (token_load(&m)) return startup_failed("Load access token",NULL);
    startup_note("Recovering and migrating shared swap",NULL);
    if (swap_migrate(&m,settings)) return startup_failed("Recover or migrate shared swap",NULL);
    startup_note("Preparing sockets and log ring",NULL);
    if (mkdirs(m.cfg.sockets,0700) || !(m.ring = ring_create()))
        return startup_failed("Initialize sockets or log ring",NULL);
    startup_ring = m.ring;
    log_serve(&m);
    pc_collector_serve(&m);
    log_line(m.ring,"manager","info","InnerOS manager listening");
    startup_note("Initializing platform",NULL);
    if (platform_init(&m,first)) {
        log_line(m.ring,"manager","error","Platform initialization failed");
        return startup_failed("Initialize platform","See the PC collector or manager ring for the platform error");
    }
    startup_note("HTTP ready",NULL);
    int rc = http_serve(&m,fd);
    close(fd);
    pthread_mutex_lock(&m.lock);
    m.exiting = true;
    pthread_cond_broadcast(&m.changed);
    while (m.clients) pthread_cond_wait(&m.changed,&m.lock);
    pthread_mutex_unlock(&m.lock);
    /* Resident payload owns the ring and detached log transport until exit. */
    return rc ? 1 : 0;
}
