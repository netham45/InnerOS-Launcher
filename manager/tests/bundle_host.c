/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "bundle.h"
#include "inneros.h"
#include <assert.h>
#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    assert(argc==2);
    const unsigned char a[]="partial", b[]="desired bytes";
    const Resource update={"native/lib/dso.so",b,b+sizeof(b)-1,0755};
    char path[PATH_MAX]; assert(!path_make(path,argv[1],"%s",update.name));
    const Resource original={update.name,a,a+sizeof(a)-1,0755};
    assert(extract_resource(argv[1],&original)==1);
    const Resource invalid={"../escape",b,b+sizeof(b)-1,0755};
    assert(extract_resource(argv[1],&invalid)==-1 && errno==EINVAL);
    assert(extract_resource(argv[1],&update)==1);
    struct stat before, after;
    assert(!stat(path,&before) && (before.st_mode&0777)==0755);
    assert(extract_resource(argv[1],&update)==0 && !stat(path,&after) && before.st_ino==after.st_ino);
    struct rlimit limit;
    assert(!getrlimit(RLIMIT_FSIZE,&limit));
    struct rlimit short_write = limit; short_write.rlim_cur=3;
    signal(SIGXFSZ,SIG_IGN);
    assert(!setrlimit(RLIMIT_FSIZE,&short_write));
    assert(extract_resource(argv[1],&original)==-1 && errno==EFBIG);
    assert(!setrlimit(RLIMIT_FSIZE,&limit));
    size_t n;
    char *p=read_small(path,1024,&n);
    assert(p && n==sizeof(b)-1 && !memcmp(p,b,n));
    free(p);
    assert(!unlink(path) && !symlink("/dev/null",path));
    assert(extract_resource(argv[1],&update)==-1);
    return 0;
}
