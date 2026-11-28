/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "session.h"
#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef INNEROS_PS5
#include "console.h"
#include <ps5/klog.h>
#include <sys/syscall.h>
#endif

int main(int argc, char **argv)
{
    static Manager m = {.lock = PTHREAD_MUTEX_INITIALIZER, .changed = PTHREAD_COND_INITIALIZER};
    const char *root = IO_ROOT;
#ifndef INNEROS_PS5
    if (argc == 3 && !strcmp(argv[1],"--root")) root = argv[2];
    else if (argc != 1) { fprintf(stderr,"usage: %s [--root /path]\n",argv[0]); return 2; }
#else
    (void)argc; (void)argv;
    syscall(SYS_thr_set_name,-1,"inneros-manager");
    klog_puts("InnerOS manager: main entered");
    /* Keep ownership until exit, including while starting up or draining clients. */
    if (mkdirs(IO_ROOT "/run",0700) || ps5_manager_lock()<0) {
        klog_perror("InnerOS manager ownership");
        return 1;
    }
#endif
    if (*root != '/' || strlen(root) > 256 || strpbrk(root,"\r\n:|")) return 2;
    strcpy(m.root,root);
    const char *dirs[] = {"configs","state","run/sock","disks","logs","core","bin","native/cache","native/pulse","native/log","installer"};
    for (size_t i = 0; i < sizeof(dirs)/sizeof(*dirs); ++i) {
        char path[PATH_MAX];
        if (path_make(path,root,"%s",dirs[i]) || mkdirs(path,0700)) { perror("InnerOS directory"); return 1; }
    }
    char settings[PATH_MAX], error[IO_ERROR];
    if (path_make(settings,root,"manager.yaml")) return 1;
    struct stat st;
    bool first = lstat(settings,&st) && errno == ENOENT;
    if (first) {
        m.cfg = (Settings){.bind = "127.0.0.1",.port = IO_PORT,.wait_s = 10,.max_mib = 16,
            .dns_count = 3,.dns = {"1.1.1.1","8.8.8.8","9.9.9.9"},.open_browser = true};
        if (path_make(m.cfg.sockets,root,"run/sock") || settings_save(settings,&m.cfg)) { perror("manager.yaml"); return 1; }
    }
    if (settings_load(settings,&m.cfg,error)) { fprintf(stderr,"%s\n",error); return 1; }
#ifdef INNEROS_PS5
    if (m.cfg.port != IO_PORT) { fprintf(stderr,"manager.yaml: http.port must remain %d on the PS5\n",IO_PORT); return 1; }
#endif
    signal(SIGPIPE,SIG_IGN);
    int fd = http_listen(m.cfg.bind,m.cfg.port);
    if (fd < 0) { perror("manager bind"); return 1; }
    if (token_load(&m) || mkdirs(m.cfg.sockets,0700) || !(m.ring = ring_create(root,m.cfg.max_mib))) {
        perror("manager setup"); close(fd); return 1;
    }
    log_serve(&m);
    log_line(m.ring,"manager","info","InnerOS manager listening");
    if (platform_init(&m,first)) { log_line(m.ring,"manager","error","Platform initialization failed"); close(fd); return 1; }
    int rc = http_serve(&m,fd);
    close(fd);
    pthread_mutex_lock(&m.lock);
    m.exiting = true;
    while (m.clients) pthread_cond_wait(&m.changed,&m.lock);
    pthread_mutex_unlock(&m.lock);
    /* Resident payload owns the ring and detached log transport until exit. */
    return rc ? 1 : 0;
}
