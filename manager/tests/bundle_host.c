/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "bundle.h"
#include "inneros.h"
#include <assert.h>
#include <arpa/inet.h>
#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *trace_path;
static unsigned mkdirs_seen, lstats_seen;

static void dir_step(const char *op, const char *path, int rc, int error)
{
    if (!strcmp(path,trace_path)) {
        if (!strcmp(op,"mkdir")) {
            assert(!mkdirs_seen ? rc == 0 && error == 0 : rc == -1 && error == EEXIST);
            ++mkdirs_seen;
        } else {
            assert(!strcmp(op,"lstat") && rc == 0 && error == 0);
            ++lstats_seen;
        }
    }
    errno = EINTR; /* The observer must not interfere with EEXIST handling. */
}

int main(int argc, char **argv)
{
    assert(argc==2);
    int listener = socket(AF_INET,SOCK_STREAM,0);
    struct sockaddr_in any = {.sin_family=AF_INET,.sin_addr.s_addr=htonl(INADDR_ANY)};
    socklen_t addrlen = sizeof(any);
    assert(listener>=0 && !bind(listener,(struct sockaddr *)&any,sizeof(any)));
    assert(!getsockname(listener,(struct sockaddr *)&any,&addrlen));
    unsigned port = ntohs(any.sin_port);
    assert(port && loop_bind_probe(port)==-1 && errno==EADDRINUSE);
    assert(!listen(listener,1));
    assert(loop_bind_probe(port)==-1 && errno==EADDRINUSE);
    assert(!close(listener) && !loop_bind_probe(port));
    char traced[PATH_MAX];
    assert(!path_make(traced,argv[1],"traced"));
    trace_path = traced;
    assert(!mkdirs_report(traced,0700,dir_step) && mkdirs_seen == 1 && !lstats_seen);
    assert(!mkdirs_report(traced,0700,dir_step) && mkdirs_seen == 2 && lstats_seen == 1);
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
