/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "bundle.h"
#include "console.h"
#include "inneros.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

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
        if (fd>=0) close(fd);
        else if (errno!=ECONNREFUSED) return -1;
        if ((fd>=0)==running) return 0;
        poll(NULL,0,200);
    } while (mono_ms()<end);
    errno=ETIMEDOUT; return -1;
}

int main(void)
{
    signal(SIGPIPE,SIG_IGN);
    if (mkdirs(IO_ROOT "/run",0755)) return 1;
    int lock=open(IO_ROOT "/run/bundle.lock",O_WRONLY|O_CREAT|O_NOFOLLOW,0600);
    if (lock<0) return 1;
    int rc=1;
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
    if (ps5_elfldr(IO_ROOT "/bin/inneros-manager.elf") || wait_port(true,15000)) {
        ps5_notify("InnerOS manager did not start"); goto end;
    }
    rc=0;
end:
    close(lock);
    return rc;
}
