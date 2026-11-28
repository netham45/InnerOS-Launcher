/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "bundle.h"
#include "console.h"
#include "inneros.h"
#include "ps5log.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <ps5/klog.h>
#include <signal.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <unistd.h>

#define STARTUP_LOG_PORT 9644

static void startup_step(const char *operation, const char *path, int rc, int error)
{
    const int saved = errno;
    const char *space = path ? " " : "";
    const char *target = path ? path : "";
    klog_printf("InnerOS bundle: %s%s%s rc=%d errno=%d\n",operation,space,target,rc,error);
    ps5log_ring("%s%s%s rc=%d errno=%d",operation,space,target,rc,error);
    errno = saved;
}

static int upgrade(int fd)
{
    struct timeval timeout = {.tv_sec=2};
    setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout));
    setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof(timeout));
    const char request[] = "POST /api/upgrade HTTP/1.1\r\nHost: 127.0.0.1:9640\r\nX-InnerOS: 1\r\n"
        "Content-Length: 14\r\nConnection: close\r\n\r\n{\"defer\":true}";
    if (fd_write(fd,request,sizeof(request)-1)) return -1;
    char b[1200]; size_t n=0;
    do {
        ssize_t k=read(fd,b+n,sizeof(b)-n-1);
        if (k<0 && errno==EINTR) continue;
        if (k<=0) return -1;
        n+=(size_t)k; b[n]=0;
        if (strstr(b,"\r\n\r\n")) return !strncmp(b,"HTTP/1.1 202 ",13) && strstr(b,"\r\nX-InnerOS-Manager: 1\r\n") ? 0 : -1;
    } while (n<sizeof(b)-1);
    return -1;
}

static int wait_port(bool running, unsigned timeout_ms)
{
    const uint64_t end=mono_ms()+timeout_ms;
    do {
        int fd=loop_connect(IO_PORT,150);
        if (fd>=0) {
            close(fd);
            if (running) return 0;
        } else if (errno==ECONNREFUSED) {
            if (!running) return 0;
        } else if (errno!=ETIMEDOUT) return -1;
        poll(NULL,0,200);
    } while (mono_ms()<end);
    errno=ETIMEDOUT; return -1;
}

int main(void)
{
    /* Match the existing PS5 installer: leave a process-list receipt before logging. */
    syscall(SYS_thr_set_name,-1,"inneros-bundle.elf");
    klog_puts("InnerOS bundle: main entered");
    bool signal_failed = signal(SIGPIPE,SIG_IGN) == SIG_ERR;
    int signal_error = signal_failed ? errno : 0;
    klog_printf("InnerOS bundle: signal(SIGPIPE) rc=%d errno=%d\n",signal_failed ? -1 : 0,signal_error);
    klog_puts("InnerOS bundle: starting ps5log");
    int log_rc = ps5log_init("inneros-bundle",STARTUP_LOG_PORT);
    int log_error = log_rc ? errno : 0;
    klog_printf("InnerOS bundle: ps5log_init rc=%d errno=%d\n",log_rc,log_error);
    /* Replay the markers that preceded the TCP listener without touching stderr. */
    ps5log_ring("main entered");
    ps5log_ring("signal(SIGPIPE) rc=%d errno=%d",signal_failed ? -1 : 0,signal_error);
    ps5log_ring("starting ps5log");
    ps5log_ring("ps5log_init rc=%d errno=%d",log_rc,log_error);

    int rc = 1;
    startup_step("mkdirs begin",IO_ROOT "/run",0,0);
    if (mkdirs_report(IO_ROOT "/run",0755,startup_step)) {
        startup_step("mkdirs",IO_ROOT "/run",-1,errno);
        goto done;
    }
    startup_step("mkdirs",IO_ROOT "/run",0,0);
    int lock=open(IO_ROOT "/run/bundle.lock",O_WRONLY|O_CREAT|O_NOFOLLOW,0600);
    startup_step("open",IO_ROOT "/run/bundle.lock",lock < 0 ? -1 : 0,lock < 0 ? errno : 0);
    if (lock<0) goto done;
    if (flock(lock,LOCK_EX|LOCK_NB)) { ps5_notify("Another InnerOS bundle is already active"); goto end; }
    int existing=loop_connect(IO_PORT,150);
    if (existing>=0) {
        int accepted=upgrade(existing);
        close(existing);
        if (accepted) { ps5_notify("Could not request an InnerOS upgrade"); goto end; }
        ps5_notify("InnerOS will upgrade after the current session ends");
        if (wait_port(false,20*60*1000)) { ps5_notify("InnerOS is still busy. Launch the bundle again once idle."); goto end; }
    } else if (errno!=ECONNREFUSED) { ps5_notify("Could not check whether the InnerOS manager is running"); goto end; }
    for (const Resource *r=resources;r->name;++r) {
        if (extract_resource(IO_ROOT,r)<0) {
            char error[240]; snprintf(error,sizeof(error),"Could not extract InnerOS asset %.140s: %s",r->name,strerror(errno));
            ps5_notify(error); goto end;
        }
    }
    const char *manager = IO_ROOT "/bin/inneros-manager.elf";
    int start_rc = ps5_elfldr(manager);
    startup_step("elfldr request",manager,start_rc,start_rc ? errno : 0);
    if (!start_rc) {
        start_rc = wait_port(true,15000);
        startup_step("manager listen",NULL,start_rc,start_rc ? errno : 0);
    }
    if (start_rc) { ps5_notify("InnerOS manager did not start"); goto end; }
    rc=0;
end:
    close(lock);
done:
    startup_step("exit",NULL,rc,0);
    if (!log_rc) ps5log_flush_wait(500);
    return rc;
}
