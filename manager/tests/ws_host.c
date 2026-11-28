/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "inneros.h"
#include <assert.h>
#include <signal.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

typedef struct { Manager *manager; int fd; } Viewer;

static void *serve(void *opaque)
{
    Viewer *ctx=opaque;
    ws_serve(ctx->manager,ctx->fd,false,"dGhlIHNhbXBsZSBub25jZQ==",1);
    close(ctx->fd);
    return NULL;
}

static json_object *frame(int fd)
{
    unsigned char h[2];
    assert(!fd_read(fd,h,2) && h[0]==0x81);
    unsigned n=h[1];
    if (n==126) { assert(!fd_read(fd,h,2)); n=((unsigned)h[0]<<8)|h[1]; }
    char b[4096];
    assert(n<sizeof(b) && !fd_read(fd,b,n));
    json_object *o=strict_json(b,n);
    assert(o);
    return o;
}

int main(int argc,char **argv)
{
    assert(argc==2);
    signal(SIGPIPE,SIG_IGN);
    char dir[PATH_MAX];
    assert(!path_make(dir,argv[1],"logs") && !mkdirs(dir,0700));
    Manager m={.lock=PTHREAD_MUTEX_INITIALIZER,.changed=PTHREAD_COND_INITIALIZER,.ring=ring_create(argv[1],1)};
    assert(m.ring);
    char line[1025]; memset(line,'x',1024); line[1024]=0;
    for (unsigned i=0;i<1100;++i) {
        char source[24]; snprintf(source,sizeof(source),"source-%u",i/100);
        line[0]='0'+i%10; line[1]='a'+(i/10)%26; line[3]='"'; line[4]='\\'; line[5]='\t';
        log_line(m.ring,source,"info",line);
    }
    int pair[2];
    pthread_t t;
    Viewer ctx={&m,0};
    assert(!socketpair(AF_UNIX,SOCK_STREAM,0,pair)); ctx.fd=pair[0];
    assert(!pthread_create(&t,NULL,serve,&ctx));
    char header[256]; size_t n=0;
    do { assert(n+1<sizeof(header) && !fd_read(pair[1],header+n,1)); header[++n]=0; } while (!strstr(header,"\r\n\r\n"));
    assert(strstr(header,"101 Switching Protocols"));
    json_object *gap=frame(pair[1]);
    assert(json_object_get_boolean(field(gap,"gap")) && json_object_get_int(field(gap,"from"))==101);
    json_object_put(gap);
    json_object *first=frame(pair[1]);
    assert(json_object_get_int(field(first,"seq"))==101 && strstr(string_field(first,"text"),"\"\\\t"));
    json_object_put(first);
    close(pair[1]); assert(!pthread_join(t,NULL));
    assert(!socketpair(AF_UNIX,SOCK_STREAM,0,pair)); ctx.fd=pair[0];
    assert(!pthread_create(&t,NULL,serve,&ctx));
    /* No reader: a nonblocking write must drop this peer without waiting for
     * timeout or exhausting the viewer limit. Harness runs under a deadline. */
    assert(!pthread_join(t,NULL) && m.viewers==0);
    close(pair[1]);
    ring_destroy(m.ring);
    return 0;
}
