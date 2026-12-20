/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The requests a newly started bundle sends to a manager that is already running (loopback port 9640, no access code). */
#include "upgrade_request.h"
#include "inneros.h"
#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

static int post(int fd, const char *request, size_t length)
{
    struct timeval timeout = {.tv_sec=2};
    setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout));
    setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof(timeout));
    if (fd_write(fd,request,length)) return -1;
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

int manager_request_upgrade(int fd)
{
    static const char request[] = "POST /api/upgrade HTTP/1.1\r\nHost: 127.0.0.1:9640\r\nX-InnerOS: 1\r\n"
        "Content-Length: 14\r\nConnection: close\r\n\r\n{\"defer\":true}";
    return post(fd,request,sizeof(request)-1);
}

/* A newer bundle replaces the running manager: its session is asked to end the way the dashboard's Shutdown does (SIGTERM to the compositor, which shuts the guest down)
 * or, if that did not finish, the way Force does (SIGUSR1), so the deferred upgrade can proceed instead of waiting for the user to end the game. */
int manager_request_session_end(int fd, int force)
{
    static const char shutdown_request[] = "POST /api/shutdown HTTP/1.1\r\nHost: 127.0.0.1:9640\r\nX-InnerOS: 1\r\n"
        "Content-Length: 0\r\nConnection: close\r\n\r\n";
    static const char force_request[] = "POST /api/force HTTP/1.1\r\nHost: 127.0.0.1:9640\r\nX-InnerOS: 1\r\n"
        "Content-Length: 0\r\nConnection: close\r\n\r\n";
    return force ? post(fd,force_request,sizeof(force_request)-1) : post(fd,shutdown_request,sizeof(shutdown_request)-1);
}
