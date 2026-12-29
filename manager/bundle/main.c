/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "bundle.h"
#include "console.h"
#include "inneros.h"
#include "upgrade_request.h"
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

/* The manager that is running (it may be an older launcher's, busy with a game) is asked to end its session; the deferred upgrade it already accepted then lets it exit. */
static void end_running_session(int force)
{
    int fd = loop_connect(IO_PORT,150);
    if (fd<0) return;
    (void)manager_request_session_end(fd,force);
    close(fd);
}

static int claim_idle_manager(unsigned timeout_ms)
{
    const uint64_t end = mono_ms()+timeout_ms;
    for (;;) {
        int lock = ps5_manager_lock();
        if (lock>=0) {
            if (!loop_bind_probe(IO_PORT)) return lock;
            int error = errno;
            close(lock);
            errno = error;
            if (error!=EADDRINUSE) return -1;
        } else if (errno!=EWOULDBLOCK) return -1;
        if (!timeout_ms) return -1;
        if (mono_ms()>=end) { errno=ETIMEDOUT; return -1; }
        poll(NULL,0,200);
    }
}

static int wait_manager(unsigned timeout_ms)
{
    const uint64_t end=mono_ms()+timeout_ms;
    do {
        int fd=loop_connect(IO_PORT,150);
        if (fd>=0) { close(fd); return 0; }
        if (errno!=ECONNREFUSED && errno!=ETIMEDOUT) return -1;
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
    ps5log_ring("build tags %s",bundle_build_tags);
    klog_printf("InnerOS bundle: build tags %s\n",bundle_build_tags);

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
    int owner = -1;
    if (flock(lock,LOCK_EX|LOCK_NB)) { ps5_notify("Another InnerOS bundle is already active"); goto end; }
    ps5_notify("InnerOS " INNEROS_LAUNCHER_VERSION " is starting");
    int existing=loop_connect(IO_PORT,150);
    int probe_error = existing<0 ? errno : 0;
    startup_step("manager connection probe",NULL,existing<0 ? -1 : 0,probe_error);
    if (existing>=0) {
        int accepted=manager_request_upgrade(existing);
        close(existing);
        if (accepted) { ps5_notify("Could not request an InnerOS upgrade"); goto end; }
        ps5_notify("InnerOS is ending the running session to upgrade");
        end_running_session(0);
    }
    /* A manager that is already exiting no longer answers on 9640 but still
     * holds its lock while its clients drain: wait for it as well.  A session
     * that did not end by itself (the guest shutdown hung) is forced after two minutes. */
    owner = claim_idle_manager(existing>=0 ? 120*1000 : 30000);
    startup_step("manager idle claim",NULL,owner<0 ? -1 : 0,owner<0 ? errno : 0);
    if (owner<0 && existing>=0) {
        ps5_notify("The InnerOS session did not end in time; forcing it");
        end_running_session(1);
        owner = claim_idle_manager(5*60*1000);
        startup_step("manager idle claim after force",NULL,owner<0 ? -1 : 0,owner<0 ? errno : 0);
    }
    if (owner<0) {
        ps5_notify(existing>=0 ? "InnerOS is still busy. Launch the bundle again once idle." :
                                 "Could not confirm the InnerOS manager is stopped");
        goto end;
    }
    /* Invalidate the old component capabilities before replacing any binaries.
     * The new record is extracted after both components. */
    const char *features = IO_ROOT "/" IO_FEATURES;
    int cleared = unlink(features);
    if (cleared ? errno != ENOENT : sync_parent(features)) {
        ps5_notify("Could not clear the installed InnerOS component features");
        goto end;
    }
    for (const Resource *r=resources;r->name;++r) {
        int staged=extract_resource(IO_ROOT,r);
        if (staged<0) {
            char error[240]; snprintf(error,sizeof(error),"Could not extract InnerOS asset %.140s: %s",r->name,strerror(errno));
            ps5_notify(error); goto end;
        }
        ps5log_ring("staged %s sha256=%s path=" IO_ROOT "/%s %s",
                    r->name,r->sha256,r->name,staged ? "replaced" : "verified");
    }
    const char *manager = IO_ROOT "/bin/inneros-manager.elf";
    close(owner);
    owner = -1;
    int start_rc = ps5_elfldr_raw(manager);
    startup_step("elfldr raw transfer",manager,start_rc,start_rc ? errno : 0);
    if (!start_rc) {
        start_rc = wait_manager(15000);
        startup_step("manager listen",NULL,start_rc,start_rc ? errno : 0);
    }
    if (start_rc) { ps5_notify("InnerOS manager did not start"); goto end; }
    rc=0;
end:
    if (owner>=0) close(owner);
    close(lock);
done:
    startup_step("exit",NULL,rc,0);
    if (!log_rc) ps5log_flush_wait(500);
    return rc;
}
