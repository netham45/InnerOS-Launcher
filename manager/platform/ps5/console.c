/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "inneros.h"
#include "console.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <unistd.h>

int ps5_elfldr(const char *path, bool confirm_spawn)
{
    char uri[PATH_MAX+24];
    if (*path != '/' || strpbrk(path,"\r\n?#") ||
        snprintf(uri,sizeof(uri),"file://%s?pipe=0\n",path) >= (int)sizeof(uri)) { errno=EINVAL; return -1; }
    int fd = loop_connect(9021,500);
    if (fd < 0) return -1;
    struct timeval timeout = {.tv_sec=2};
    setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof(timeout));
    int rc = fd_write(fd,uri,strlen(uri));
    if (!rc && shutdown(fd,SHUT_WR) && confirm_spawn) rc = -1;
    if (!rc && confirm_spawn) {
        /* With pipe=0 elfldr closes the socket when it finishes handling
         * the launch, rather than forwarding the payload's output. */
        struct timeval spawn_timeout = {.tv_sec=5};
        rc = setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&spawn_timeout,sizeof(spawn_timeout));
        if (!rc) {
            char reply;
            ssize_t n = read(fd,&reply,1);
            if (n > 0) errno = EIO;
            rc = n ? -1 : 0;
        }
    }
    int saved = errno;
    close(fd);
    errno = saved;
    return rc;
}

int ps5_elfldr_raw(const char *path)
{
    int in = open(path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    if (in<0) return -1;
    int rc = -1, fd = loop_connect(9021,500);
    if (fd>=0) {
        struct timeval timeout = {.tv_sec=2};
        if (!setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof(timeout))) {
            unsigned char buf[16384];
            for (;;) {
                ssize_t n = read(in,buf,sizeof(buf));
                if (n<0 && errno==EINTR) continue;
                if (n<=0) { rc = n<0 ? -1 : 0; break; }
                if (fd_write(fd,buf,(size_t)n)) break;
            }
        }
    }
    int saved = errno;
    if (fd>=0) close(fd);
    close(in);
    errno = saved;
    return rc;
}

int ps5_manager_lock(void)
{
    int fd = open(IO_ROOT "/run/manager.lock",O_WRONLY|O_CREAT|O_NOFOLLOW|O_CLOEXEC,0600);
    if (fd<0 || !flock(fd,LOCK_EX|LOCK_NB)) return fd;
    int saved = errno;
    close(fd);
    errno = saved;
    return -1;
}

void ps5_notify(const char *text)
{
    /* Request shape from Payload Manager v0.5.2 include/notification.h. */
    struct { char header[45], message[3075]; } n = {0};
    extern int sceKernelSendNotificationRequest(int, void *, size_t, int);
    snprintf(n.message,sizeof(n.message),"%s",text);
    sceKernelSendNotificationRequest(0,&n,sizeof(n),0);
}

int ps5_process_walk(int (*visit)(const struct kinfo_proc *, void *), void *context)
{
    int mib[] = {CTL_KERN,KERN_PROC,KERN_PROC_PROC,0};
    size_t size = 0;
    if (sysctl(mib,4,NULL,&size,NULL,0)) return -1;
    if (!size || size > 16*1024*1024) { errno=EIO; return -1; }
    unsigned char *p = malloc(size);
    if (!p) return -1;
    int rc = sysctl(mib,4,p,&size,NULL,0);
    if (rc) goto end;
    for (size_t at=0;at<size;) {
        if (size-at < sizeof(struct kinfo_proc)) { errno=EIO; rc=-1; break; }
        const struct kinfo_proc *k = (const void *)(p+at);
        if (k->ki_structsize < (int)sizeof(*k) || (size_t)k->ki_structsize > size-at) { errno=EIO; rc=-1; break; }
        if ((rc = visit(k,context))) break;
        at += (size_t)k->ki_structsize;
    }
end:
    free(p);
    return rc;
}
