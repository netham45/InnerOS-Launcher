/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "console.h"
#include "ps5log.h"
#include <signal.h>
#include <string.h>
#include <unistd.h>

static int kill_owned(const struct kinfo_proc *p, void *context)
{
    const uint32_t *app = context;
    struct AppInfo info = {0};
    if (p->ki_pid > 1 && p->ki_pid != getpid() && !sceKernelGetAppInfo(p->ki_pid,&info) &&
        info.app_id == *app && !strncmp(info.title_id,CONTAINER_TITLE,sizeof(info.title_id))) {
        int rc = kill(p->ki_pid,SIGKILL);
        ps5log("Owned compositor pid=%d SIGKILL rc=%d",p->ki_pid,rc);
    }
    return 0;
}

static int close_owned(void)
{
    uint32_t app = sceLncUtilGetAppIdOfRunningBigApp();
    char title[32] = {0};
    if (!app || app == UINT32_MAX) return 0;
    int rc = sceLncUtilGetAppTitleId(app,title);
    if (rc) return -1;
    if (strcmp(title,CONTAINER_TITLE)) return 0; /* Linux is not what is running. */
    ps5log("Suspend owned compositor app=0x%x rc=0x%x",app,sceLncUtilSuspendApp(app));
    sleep(2);
    if (ps5_process_walk(kill_owned,&app)) return -1;
    /* A killed session first writes its data to the disk, for up to half a minute. */
    for (unsigned i=0;i<600;++i) {
        if (i%50 == 0) ps5log("Kill owned compositor app=0x%x rc=0x%x",app,sceLncUtilKillApp(app));
        if (sceLncUtilGetAppIdOfRunningBigApp()!=app) return 0;
        usleep(100000);
    }
    return -1;
}

int main(void)
{
    ps5log_init("inneros-close",9642);
    int rc = sceUserServiceInitialize(NULL) || close_owned() ? 1 : 0;
    if (rc) ps5_notify("Linux is still closing. Try again in a moment.");
    ps5log("EXIT %d",rc);
    ps5log_flush_wait(500);
    return rc;
}
