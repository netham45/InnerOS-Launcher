/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "bundle.h"
#include "inneros.h"
#include "digest.h"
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

static void digest_hex(const unsigned char digest[32], char hex[65])
{
    static const char digits[] = "0123456789abcdef";
    for (size_t i=0;i<32;++i) {
        hex[2*i]=digits[digest[i]>>4];
        hex[2*i+1]=digits[digest[i]&15];
    }
    hex[64]=0;
}

static int matched(const char *path, const char expected[65])
{
    int fd=open(path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
    if (fd<0) return errno==ENOENT || errno==ELOOP ? 0 : -1;
    struct stat s;
    int same=-1;
    if (fstat(fd,&s)) goto done;
    if (!S_ISREG(s.st_mode)) { same=0; goto done; }
    Hash256 hash;
    hash256_init(&hash);
    unsigned char b[32768], digest[32];
    for (;;) {
        ssize_t n=read(fd,b,sizeof(b));
        if (n<0 && errno==EINTR) continue;
        if (n<0) { hash256_end(&hash,digest); goto done; }
        if (!n) break;
        hash256_add(&hash,b,(size_t)n);
    }
    hash256_end(&hash,digest);
    char hex[65];
    digest_hex(digest,hex);
    same=!strcmp(hex,expected);
done:
    { int err=errno; close(fd); errno=err; }
    return same;
}

int extract_resource(const char *root, const Resource *r)
{
    if (!safe(r->name) || !r->start || !r->sha256 ||
        (uintptr_t)r->end < (uintptr_t)r->start) { errno=EINVAL; return -1; }
    size_t n=(size_t)((uintptr_t)r->end-(uintptr_t)r->start);
    unsigned char digest[32];
    char hex[65];
    hash256(r->start,n,digest);
    digest_hex(digest,hex);
    if (strcmp(hex,r->sha256)) { errno=EBADMSG; return -1; }
    char path[PATH_MAX];
    if (path_make(path,root,"%s",r->name)) return -1;
    char *slash=strrchr(path,'/'); *slash=0;
    if (mkdirs(path,0755)) return -1;
    *slash='/';
    int same=matched(path,r->sha256);
    if (same) return same > 0 ? 0 : -1;
    if (atomic_write(path,r->start,n,r->mode)) return -1;
    same=matched(path,r->sha256);
    if (same<=0) { if (!same) errno=EBADMSG; return -1; }
    return 1;
}
