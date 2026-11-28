/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "bundle.h"
#include "inneros.h"
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static bool safe(const char *name)
{
    if (!name || !*name || strspn(name,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_. /") != strlen(name)) return false;
    for (const char *p=name;*p;) {
        size_t n=strcspn(p,"/");
        if (!n || (n==1 && *p=='.') || (n==2 && !strncmp(p,"..",2))) return false;
        p+=n;
        if (*p && !*++p) return false;
    }
    return true;
}

static int matched(const char *path, const unsigned char *p, size_t n)
{
    int fd=open(path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
    if (fd<0) return errno==ENOENT ? 0 : -1;
    struct stat s;
    int same = 0;
    if (fstat(fd,&s)) same=-1;
    else if (!S_ISREG(s.st_mode)) { errno=EINVAL; same=-1; }
    else if (s.st_size>=0 && (uint64_t)s.st_size==n) {
        unsigned char b[32768];
        same=1;
        while (n) {
            size_t k=n>sizeof(b) ? sizeof(b) : n;
            if (fd_read(fd,b,k)) { same=-1; break; }
            if (memcmp(b,p,k)) { same=0; break; }
            p+=k; n-=k;
        }
    }
    int err=errno; close(fd); errno=err;
    return same;
}

int extract_resource(const char *root, const Resource *r)
{
    if (!safe(r->name) || !r->start || (uintptr_t)r->end < (uintptr_t)r->start) { errno=EINVAL; return -1; }
    char path[PATH_MAX];
    if (path_make(path,root,"%s",r->name)) return -1;
    char *slash=strrchr(path,'/'); *slash=0;
    if (mkdirs(path,0755)) return -1;
    *slash='/';
    size_t n=(size_t)((uintptr_t)r->end-(uintptr_t)r->start);
    int same=matched(path,r->start,n);
    if (same) return same > 0 ? 0 : -1;
    return atomic_write(path,r->start,n,r->mode) ? -1 : 1;
}
