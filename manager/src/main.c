/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "installs.h"
#include "digest.h"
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

static bool declares_feature(json_object *features, const char *name)
{
    if (!json_object_is_type(features,json_type_array)) return false;
    size_t n = strlen(name);
    for (size_t i = 0; i < json_object_array_length(features); ++i) {
        json_object *v = json_object_array_get_idx(features,i);
        if (json_object_is_type(v,json_type_string) &&
            (size_t)json_object_get_string_len(v) == n &&
            !strcmp(json_object_get_string(v),name)) return true;
    }
    return false;
}
#ifdef INNEROS_PS5
static void startup_bundle_receipt(const char *root)
{
    char path[PATH_MAX], line[IO_ERROR+96];
    if (path_make(path,root,"bundle-versions.json")) return;
    json_object *versions=json_file(path);
    if (versions) {
        const char *names[]={"launcher","kernel","loader","frontend","images"};
        for (size_t i=0;i<sizeof(names)/sizeof(*names);++i) {
            const char *tag=string_field(field(versions,names[i]),"tag");
            snprintf(line,sizeof(line),"build %s tag=%s",names[i],tag ? tag : "unknown");
            startup_note("Bundle",line);
        }
        json_object_put(versions);
    }
    if (path_make(path,root,"bundle-contents.json")) return;
    size_t manifest_size;
    char *manifest=read_small(path,1048576,&manifest_size);
    if (manifest) {
        static const char digits[]="0123456789abcdef";
        unsigned char digest[32];
        char hex[65];
        hash256(manifest,manifest_size,digest);
        for (size_t i=0;i<32;++i) {
            hex[2*i]=digits[digest[i]>>4];
            hex[2*i+1]=digits[digest[i]&15];
        }
        hex[64]=0;
        snprintf(line,sizeof(line),"staged bundle-contents.json sha256=%s path=%s",hex,path);
        startup_note("Bundle",line);
        free(manifest);
    }
    json_object *receipt=json_file(path);
    json_object *resources=field(receipt,"resources");
    if (json_object_is_type(resources,json_type_array)) {
        for (size_t i=0;i<json_object_array_length(resources);++i) {
            json_object *r=json_object_array_get_idx(resources,i);
            const char *name=string_field(r,"name");
            const char *relative=string_field(r,"path");
            const char *sha=string_field(r,"sha256");
            if (!name || !relative || !sha) continue;
            snprintf(line,sizeof(line),"staged %s sha256=%s path=%s/%s",name,sha,root,relative);
            startup_note("Bundle",line);
        }
    }
    json_object_put(receipt);
}
#endif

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
#ifdef INNEROS_PS5
    startup_bundle_receipt(root);
    startup_note("Compositor library search",IO_ROOT "/native/lib");
#endif
    signal(SIGPIPE,SIG_IGN);
    /* SDK syscall stubs that are nosys on PS5 10.60 raise SIGSYS; ignore it so they return ENOSYS instead of killing the manager. */
    signal(SIGSYS,SIG_IGN);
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
            .failed_unit_diag = false,.bfs_batch = true,
            .reserve_gib = IO_RESERVE_GIB_DEFAULT,.reserve_percent = IO_RESERVE_PERCENT_DEFAULT,
            .profiling = IO_PF_ALL,
            .pf_targets = IO_PF_TARGETS_DEFAULT,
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
    volume_reserve_set(m.cfg.reserve_gib,m.cfg.reserve_percent);
    char features_path[PATH_MAX];
    if (path_make(features_path,root,IO_FEATURES)) return startup_failed("Component features path",NULL);
    json_object *features = json_file(features_path);
    json_object *core_features = field(features,"core"), *frontend_features = field(features,"frontend");
    m.stripe_ok = declares_feature(core_features,"disk_stripe_v1") && declares_feature(frontend_features,"disk_stripe_v1");
    m.batch_ok = declares_feature(core_features,"disk_bfs_batch_v1") && declares_feature(frontend_features,"disk_bfs_batch_v1");
    m.written_ok = declares_feature(core_features,"disk_written_v1") && declares_feature(frontend_features,"disk_written_v1");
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
    {   /* Metadata-only preallocation needs BFS ioctl 0x801066a3 (priv_check) to succeed: probed once, with a scratch file next to the images, and logged either way. */
        int probe = prealloc_probe(m.root);
        char note[200];
        m.prealloc_priv = probe == 0;
        snprintf(note,sizeof(note),"prealloc probe ioctl 0x801066a3: %s (errno %d); disk.prealloc=%s written_sidecar=%s -> %s",
            probe ? "unavailable" : "privileged",probe,m.cfg.prealloc ? "on" : "off",m.written_ok ? "supported" : "not declared by core and frontend",
            prealloc_enabled(&m) ? "active" : "inactive");
        log_line(m.ring,"manager","info",note);
    }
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
