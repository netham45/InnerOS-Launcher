/* SPDX-License-Identifier: GPL-3.0-or-later */
/* fd_census.c: the kinfo_file parser and line formats on synthetic kern.proc.filedesc buffers (the FreeBSD record layout: kf_structsize, kf_type, kf_fd, ...
 * kf_path at 0x170), then, on Linux, the real /proc/self/fd sampler against descriptors this test opens, and the periodic report. */
#include "fd_census.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/epoll.h>
#include <sys/mman.h>
#endif

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr,"FAIL %s (line %d)\n",#cond,__LINE__); ++failures; } } while (0)

static const FdCensusLayout layout = {.type_off = 4,.fd_off = 8,.path_off = 0x170,.path_max = 1024};

typedef struct { unsigned char *data; size_t size, capacity; } Buffer;

/* The kernel packs records: structsize is the path offset plus the path and its NUL, rounded up to 8. */
static void add(Buffer *b, int type, int fd, const char *path)
{
    const size_t path_length = path ? strlen(path) : 0;
    size_t record = (layout.path_off+path_length+1+7) & ~(size_t)7;
    if (b->size+record > b->capacity) {
        b->capacity = (b->size+record)*2;
        b->data = realloc(b->data,b->capacity);
    }
    unsigned char *at = b->data+b->size;
    memset(at,0,record);
    const int structsize = (int)record;
    memcpy(at,&structsize,sizeof(structsize));
    memcpy(at+layout.type_off,&type,sizeof(type));
    memcpy(at+layout.fd_off,&fd,sizeof(fd));
    if (path) memcpy(at+layout.path_off,path,path_length);
    b->size += record;
}

static void many(Buffer *b, int type, int first_fd, unsigned count, const char *path)
{
    for (unsigned i = 0; i < count; ++i) add(b,type,first_fd+(int)i,path);
}

static void mixed(void)
{
    Buffer b = {0};
    int fd = 0;
    many(&b,FD_KF_VNODE,fd,3,"/data/b"); fd += 3;
    many(&b,FD_KF_VNODE,fd,3,"/data/a"); fd += 3;
    many(&b,FD_KF_VNODE,fd,1,"/tmp/with space=eq"); fd += 1;
    many(&b,FD_KF_VNODE,fd,1,NULL); fd += 1;           /* no path: unlinked, or not in the name cache */
    many(&b,FD_KF_SOCKET,fd,4,NULL); fd += 4;
    many(&b,FD_KF_PIPE,fd,1,NULL); fd += 1;
    many(&b,FD_KF_FIFO,fd,1,NULL); fd += 1;
    many(&b,FD_KF_KQUEUE,fd,2,NULL); fd += 2;
    many(&b,FD_KF_SHM,fd,1,NULL); fd += 1;
    many(&b,12,fd,1,NULL); fd += 1;                    /* KF_TYPE_DEV */
    many(&b,255,fd,1,NULL); fd += 1;                   /* KF_TYPE_UNKNOWN */
    add(&b,FD_KF_VNODE,-1,"/");                        /* cwd */
    add(&b,FD_KF_VNODE,-2,"/");                        /* root */
    add(&b,FD_KF_VNODE,-5,"/data/inneros/manager");    /* text */
    FdCensus c;
    CHECK(!fd_census_parse(b.data,b.size,&layout,&c));
    CHECK(c.total == 19 && c.special == 3);
    CHECK(c.kind[FD_CENSUS_VNODE] == 8 && c.kind[FD_CENSUS_SOCKET] == 4 && c.kind[FD_CENSUS_PIPE] == 2);
    CHECK(c.kind[FD_CENSUS_KQUEUE] == 2 && c.kind[FD_CENSUS_SHM] == 1 && c.kind[FD_CENSUS_OTHER] == 2);
    unsigned sum = 0;
    for (unsigned k = 0; k < FD_CENSUS_KINDS; ++k) sum += c.kind[k];
    CHECK(sum == c.total);
    CHECK(c.vnode_paths == 4 && c.top_n == 4);
    CHECK(c.top[0].count == 3 && !strcmp(c.top[0].path,"/data/a"));   /* a tie keeps path order */
    CHECK(c.top[1].count == 3 && !strcmp(c.top[1].path,"/data/b"));
    CHECK(c.top[2].count == 1 && !strcmp(c.top[2].path,"-"));         /* "" < "/tmp..." */
    CHECK(c.top[3].count == 1 && !strcmp(c.top[3].path,"/tmp/with_space_eq"));
    char line[512];
    size_t n = fd_census_format_summary(line,sizeof(line),"manager:",&c,4096);
    CHECK(!strcmp(line,"manager: own-fds status=0 total=19 vnode=8 socket=4 pipe=2 kqueue=2 shm=1 other=2 special=3 vnode_paths=4 nofile_soft=4096"));
    CHECK(n == strlen(line));
    n = fd_census_format_top(line,sizeof(line),"manager:",&c,0);
    CHECK(!strcmp(line,"manager: own-fds vnode-top rank=1 count=3 path=/data/a") && n == strlen(line));
    fd_census_format_top(line,sizeof(line),"host-memory:",&c,3);
    CHECK(!strcmp(line,"host-memory: own-fds vnode-top rank=4 count=1 path=/tmp/with_space_eq"));
    CHECK(!fd_census_format_top(line,sizeof(line),"manager:",&c,4) && !line[0]);
    fd_census_format_summary(line,sizeof(line),"manager:",&c,-1);
    CHECK(strstr(line," nofile_soft=-1"));
    free(b.data);
}

static void top_five(void)
{
    Buffer b = {0};
    int fd = 0;
    static const struct { const char *path; unsigned count; } files[] = {
        {"/f/g",2},{"/f/a",7},{"/f/e",2},{"/f/c",9},{"/f/d",1},{"/f/b",5},{"/f/f",3},{"/f/h",2}};
    for (unsigned i = 0; i < sizeof(files)/sizeof(*files); ++i) { many(&b,FD_KF_VNODE,fd,files[i].count,files[i].path); fd += (int)files[i].count; }
    FdCensus c;
    CHECK(!fd_census_parse(b.data,b.size,&layout,&c));
    CHECK(c.total == 31 && c.vnode_paths == 8 && c.top_n == FD_CENSUS_TOP);
    static const char *const want[FD_CENSUS_TOP] = {"/f/c","/f/a","/f/b","/f/f","/f/e"};   /* 9 7 5 3 2: of the three 2s the first path is kept */
    static const unsigned count[FD_CENSUS_TOP] = {9,7,5,3,2};
    for (unsigned i = 0; i < FD_CENSUS_TOP; ++i) CHECK(c.top[i].count == count[i] && !strcmp(c.top[i].path,want[i]));
    free(b.data);
}

static void empty_and_special_only(void)
{
    FdCensus c;
    CHECK(!fd_census_parse("",0,&layout,&c));
    CHECK(!c.total && !c.top_n && !c.vnode_paths);
    char line[256];
    fd_census_format_summary(line,sizeof(line),"manager:",&c,0);
    CHECK(strstr(line,"total=0 ") && strstr(line,"vnode_paths=0 nofile_soft=0"));
    Buffer b = {0};
    add(&b,FD_KF_VNODE,-1,"/");
    CHECK(!fd_census_parse(b.data,b.size,&layout,&c) && !c.total && c.special == 1 && !c.top_n);
    free(b.data);
}

static void paths(void)
{
    Buffer b = {0};
    char longest[600];
    memset(longest,'x',sizeof(longest)-1);
    longest[0] = '/';
    longest[sizeof(longest)-1] = 0;
    add(&b,FD_KF_VNODE,0,longest);
    add(&b,FD_KF_VNODE,1,"/tab\tname");
    FdCensus c;
    CHECK(!fd_census_parse(b.data,b.size,&layout,&c) && c.vnode_paths == 2);
    CHECK(!strcmp(c.top[0].path,"/tab_name"));                                         /* control bytes read '_' ; "/t" sorts before "/x" */
    CHECK(strlen(c.top[1].path) == FD_CENSUS_PATH-1 && c.top[1].path[0] == '/' && c.top[1].path[1] == 'x');
    free(b.data);
    /* A path that fills the whole record has no NUL: the walk stays inside the record and kf_path's declared size. */
    FdCensusLayout small = {.type_off = 4,.fd_off = 8,.path_off = 16,.path_max = 4};
    unsigned char raw[24];
    memset(raw,'q',sizeof(raw));
    const int size = sizeof(raw), type = FD_KF_VNODE, fd = 3;
    memcpy(raw,&size,4); memcpy(raw+4,&type,4); memcpy(raw+8,&fd,4);
    CHECK(!fd_census_parse(raw,sizeof(raw),&small,&c) && c.top_n == 1 && !strcmp(c.top[0].path,"qqqq"));
    small.path_max = 64;
    CHECK(!fd_census_parse(raw,sizeof(raw),&small,&c) && !strcmp(c.top[0].path,"qqqqqqqq"));   /* bounded by the record, not by path_max */
}

static void malformed(void)
{
    Buffer b = {0};
    add(&b,FD_KF_SOCKET,0,NULL);
    add(&b,FD_KF_SOCKET,1,NULL);
    FdCensus c;
    CHECK(!fd_census_parse(b.data,b.size,&layout,&c) && c.total == 2);
    CHECK(fd_census_parse(b.data,b.size-8,&layout,&c) == EPROTO && !c.total);          /* the last record runs past the buffer */
    CHECK(fd_census_parse(b.data,b.size-(b.size/2)+3,&layout,&c) == EPROTO);
    CHECK(fd_census_parse(b.data,5,&layout,&c) == EPROTO);                             /* a partial header */
    int zero = 0;
    memcpy(b.data,&zero,sizeof(zero));
    CHECK(fd_census_parse(b.data,b.size,&layout,&c) == EPROTO);                        /* a zero-length record must not loop */
    int tiny = 8;
    memcpy(b.data,&tiny,sizeof(tiny));
    CHECK(fd_census_parse(b.data,b.size,&layout,&c) == EPROTO);                        /* shorter than kf_fd */
    int negative = -1;
    memcpy(b.data,&negative,sizeof(negative));
    CHECK(fd_census_parse(b.data,b.size,&layout,&c) == EPROTO);
    free(b.data);
    char line[128];
    fd_census_format_failure(line,sizeof(line),"manager:",ENOMEM,123456);
    CHECK(!strcmp(line,"manager: own-fds status=12 required=123456"));
}

static void truncation_and_scale(void)
{
    char line[40];
    FdCensus c = {.total = 4096};
    const size_t n = fd_census_format_summary(line,sizeof(line),"manager:",&c,1 << 20);
    CHECK(n == sizeof(line)-1 && strlen(line) == n);
    CHECK(!fd_census_format_summary(line,0,"x",&c,0));
    Buffer b = {0};
    char path[32];
    for (int i = 0; i < 6000; ++i) {
        snprintf(path,sizeof(path),"/data/p%d",i % 300);
        add(&b,i % 7 ? FD_KF_VNODE : FD_KF_SOCKET,i,i % 7 ? path : NULL);
    }
    CHECK(!fd_census_parse(b.data,b.size,&layout,&c) && c.total == 6000 && c.kind[FD_CENSUS_SOCKET] == 858);
    CHECK(c.kind[FD_CENSUS_VNODE] == 5142 && c.vnode_paths == 300 && c.top_n == FD_CENSUS_TOP);
    for (unsigned i = 1; i < c.top_n; ++i) CHECK(c.top[i-1].count >= c.top[i].count);
    free(b.data);
}

/* ---- the manager's log ring, replaced by a recorder ---- */
static char logged[64][512];
static unsigned logged_count;
void log_line(Ring *r, const char *source, const char *level, const char *text)
{
    (void)r;
    CHECK(!strcmp(source,"manager") && !strcmp(level,"info"));
    if (logged_count < 64) snprintf(logged[logged_count++],sizeof(logged[0]),"%s",text);
}

#ifdef __linux__
static void live(void)
{
    FdCensus before, after;
    size_t required;
    CHECK(!fd_census_sample(&before,&required));
    char path[] = "/tmp/fd-census-XXXXXX";
    int file = mkstemp(path), file2 = dup(file), file3 = dup(file);
    int pipes[2], pair[2];
    CHECK(file >= 0 && file2 >= 0 && file3 >= 0 && !pipe(pipes) && !socketpair(AF_UNIX,SOCK_STREAM,0,pair));
    int poller = epoll_create1(0), memory = memfd_create("fd-census",0);
    CHECK(poller >= 0 && memory >= 0);
    CHECK(!fd_census_sample(&after,&required));
    CHECK(after.total-before.total == 9);
    CHECK(after.kind[FD_CENSUS_VNODE]-before.kind[FD_CENSUS_VNODE] == 3);
    CHECK(after.kind[FD_CENSUS_PIPE]-before.kind[FD_CENSUS_PIPE] == 2);
    CHECK(after.kind[FD_CENSUS_SOCKET]-before.kind[FD_CENSUS_SOCKET] == 2);
    CHECK(after.kind[FD_CENSUS_KQUEUE]-before.kind[FD_CENSUS_KQUEUE] == 1);
    CHECK(after.kind[FD_CENSUS_SHM]-before.kind[FD_CENSUS_SHM] == 1);
    CHECK(after.kind[FD_CENSUS_OTHER] == before.kind[FD_CENSUS_OTHER]);
    bool found = false;
    for (unsigned i = 0; i < after.top_n; ++i) found |= after.top[i].count >= 3 && !strcmp(after.top[i].path,path);
    CHECK(found);
    /* the fstat sweep (the fallback where kern.proc.filedesc is refused) sees the same descriptors; sockets bucket by listener path */
    char sock_path[] = "/tmp/fd-sweep-XXXXXX";
    int tmp = mkstemp(sock_path);
    CHECK(tmp >= 0);
    close(tmp);
    unlink(sock_path);
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    strcpy(address.sun_path,sock_path);
    int listener = socket(AF_UNIX,SOCK_STREAM,0), client = socket(AF_UNIX,SOCK_STREAM,0);
    CHECK(listener >= 0 && client >= 0 && !bind(listener,(struct sockaddr *)&address,sizeof(address)) && !listen(listener,2));
    CHECK(!connect(client,(struct sockaddr *)&address,sizeof(address)));
    int accepted = accept(listener,NULL,NULL);
    CHECK(accepted >= 0);
    FdCensus swept, whole;
    CHECK(!fd_census_sample(&whole,&required));
    CHECK(!fd_census_sweep(&swept,&required));
    CHECK(swept.swept >= 1024 && required == swept.total);
    CHECK(swept.total == whole.total && swept.kind[FD_CENSUS_SOCKET] == whole.kind[FD_CENSUS_SOCKET] && swept.kind[FD_CENSUS_PIPE] == whole.kind[FD_CENSUS_PIPE]);
    char want_label[FD_CENSUS_PATH], peer_label[FD_CENSUS_PATH];
    snprintf(want_label,sizeof(want_label),"sock:%s",sock_path);
    snprintf(peer_label,sizeof(peer_label),"sock:peer:%s",sock_path);
    bool listener_bucket = false, peer_bucket = false;
    for (unsigned i = 0; i < swept.top_n; ++i) {
        listener_bucket |= swept.top[i].count == 2 && !strcmp(swept.top[i].path,want_label);   /* the listener and the accepted socket */
        peer_bucket |= swept.top[i].count == 1 && !strcmp(swept.top[i].path,peer_label);       /* the client end names only its peer */
    }
    CHECK(listener_bucket && peer_bucket);
    close(accepted); close(client); close(listener);
    unlink(sock_path);
    struct rlimit limit;
    CHECK(!getrlimit(RLIMIT_NOFILE,&limit));
    CHECK(fd_nofile_soft() == (limit.rlim_cur == RLIM_INFINITY ? -1 : (long long)limit.rlim_cur));
    /* the report: one summary line, then one line per rank, all from one sample; the tick is rate limited */
    logged_count = 0;
    CHECK(fd_census_report(NULL) == 0);   /* a good sample returns 0; a failed one returns its errno and the tick stops sampling */
    CHECK(logged_count >= 2 && logged_count == 1+after.top_n);
    char want[512];
    fd_census_format_summary(want,sizeof(want),"manager:",&after,fd_nofile_soft());
    CHECK(!strcmp(logged[0],want));
    for (unsigned i = 0; i < after.top_n; ++i) {
        fd_census_format_top(want,sizeof(want),"manager:",&after,i);
        CHECK(!strcmp(logged[1+i],want));
    }
    logged_count = 0;
    fd_census_tick(NULL);
    const unsigned first = logged_count;
    CHECK(first == 1+after.top_n);
    fd_census_tick(NULL);
    CHECK(logged_count == first);   /* the second tick is inside the 15 s window */
    close(memory); close(poller); close(pair[0]); close(pair[1]); close(pipes[0]); close(pipes[1]);
    close(file3); close(file2); close(file);
    unlink(path);
    CHECK(!fd_census_sample(&after,&required));
    CHECK(after.total == before.total);   /* what the test opened is gone again: a leak would show here */
}
#endif

int main(void)
{
    mixed();
    top_five();
    empty_and_special_only();
    paths();
    malformed();
    truncation_and_scale();
#ifdef __linux__
    live();
#endif
    if (failures) { fprintf(stderr,"fd-census: %d failure(s)\n",failures); return 1; }
    puts("fd-census: all checks passed");
    return 0;
}
