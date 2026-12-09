/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "inneros.h"
#include "ps5log.h"
#include <assert.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <zlib.h>

int http_listen(const char *ip, unsigned port)
{
    int fd = socket(AF_INET,SOCK_STREAM,0);
    struct sockaddr_in a = {.sin_family=AF_INET,.sin_port=htons((uint16_t)port)};
    assert(fd >= 0 && inet_pton(AF_INET,ip,&a.sin_addr)==1);
    assert(!bind(fd,(struct sockaddr *)&a,sizeof(a)) && !listen(fd,4));
    return fd;
}

static void put_le(unsigned char *p, uint64_t value, unsigned size)
{
    for (unsigned i = 0; i < size; ++i) p[i] = (unsigned char)(value >> (8*i));
}

static void flight_record(int fd, off_t off, unsigned magic, uint32_t seq,
                          unsigned run, const char *line, bool torn)
{
    unsigned char b[128] = {0};
    size_t prefix = run ? 16 : 0, len = strlen(line)+prefix;
    assert(len <= sizeof(b)-12);
    if (run) put_le(b+12+8,run,8);
    memcpy(b+12+prefix,line,len-prefix);
    put_le(b,magic,2); put_le(b+2,len,2); put_le(b+4,seq,4);
    put_le(b+8,crc32(crc32(0,b+2,6),b+12,len) ^ torn,4);
    assert(pwrite(fd,b,len+12,off) == (ssize_t)(len+12));
}

static void test_flight(Manager *m, const char *root, uint64_t *seq)
{
    enum { HDR = 4096, RING = 16*1024*1024, SLOT = 4096 };
    char path[PATH_MAX];
    assert(strlen(root) < sizeof(m->root));
    strcpy(m->root,root);
    assert(!path_make(path,root,"log") && !mkdirs(path,0700));
    assert(!path_make(path,root,"log/flight.bin"));
    int fd = open(path,O_CREAT | O_RDWR | O_TRUNC,0600);
    assert(fd >= 0 && !ftruncate(fd,HDR+RING+16*SLOT));
    unsigned char header[80] = "PS5FLT01";
    put_le(header+8,HDR,4); put_le(header+12,RING,4);
    put_le(header+16,16,4); put_le(header+20,SLOT,4);
    put_le(header+48,300,8); put_le(header+64,2,8);
    assert(pwrite(fd,header,sizeof(header),0) == (ssize_t)sizeof(header));
    /* A higher monotonic time from a prior console boot is not this run. */
    flight_record(fd,HDR+RING-512,0xf17e,UINT32_MAX-2,0,"[900 ms] prior run\n",false);
    flight_record(fd,HDR+RING-256,0xf17e,UINT32_MAX-1,0,"[300 ms] flight: run 2 starts, x\n",false);
    flight_record(fd,HDR+RING-120,0xf17e,UINT32_MAX,0,"[301 ms] last before wrap\n",false);
    flight_record(fd,HDR,0xf17e,0,0,"[302 ms] across wrap\n",false);
    flight_record(fd,HDR+256,0xf17e,1,0,"[303 ms] incomplete\n",true);
    for (unsigned i = 0; i < 17; ++i)
        flight_record(fd,HDR+512+i*128,0xf17e,2+i,0,
                      "[304 ms] ps5wl-compositor: pfb core w=1 n=1 AAAA\n",false);
    flight_record(fd,HDR+RING,0xf17d,0,1,"old fatal\n",false);
    flight_record(fd,HDR+RING+SLOT,0xf17d,0,2,"current fatal\n",false);
    flight_record(fd,HDR+RING+2*SLOT,0xf17d,1,2,"torn fatal\n",true);
    close(fd);
    LogLine l;
    assert(log_flight_run(m) == 2);
    log_flight_recover(m,2);
    assert(ring_next(m->ring,seq,&l) == 0);
    log_flight_recover(m,1);
    for (const char *lines[] = {"[300 ms] flight: run 2 starts, x","[301 ms] last before wrap",
                                 "[302 ms] across wrap","current fatal",NULL}, **p = lines; *p; ++p)
        assert(ring_next(m->ring,seq,&l) == 1 && !strcmp(l.source,"compositor-flight") && !strcmp(l.text,*p));
    assert(ring_next(m->ring,seq,&l) == 0);
}

int main(int argc, char **argv)
{
    assert(argc == 2 || argc == 3);
    char dir[PATH_MAX];
    assert(!path_make(dir,argv[1],"logs") && !mkdirs(dir,0700));
    Manager m = {.ring = ring_create(argv[1],1), .pc_collector = -1};
    assert(m.ring);
    for (unsigned i = 0; i < 1200; ++i) {
        char src[24], text[30];
        snprintf(src,sizeof(src),"load%u",i/100);
        snprintf(text,sizeof(text),"line %u",i);
        log_line(m.ring,src,"info",text);
    }
    LogLine l;
    uint64_t seq = 1;
    assert(ring_next(m.ring,&seq,&l) == 2 && seq == 201);
    for (unsigned i = 201; i <= 1200; ++i) assert(ring_next(m.ring,&seq,&l) == 1 && l.seq == i);
    assert(ring_next(m.ring,&seq,&l) == 0);
    log_line(m.ring,"repeat","info","x");
    for (int i = 0; i < 200; ++i) log_line(m.ring,"repeat","info","x");
    log_line(m.ring,"repeat","info","y");
    assert(ring_next(m.ring,&seq,&l) == 1 && !strcmp(l.text,"x"));
    assert(ring_next(m.ring,&seq,&l) == 1 && strstr(l.text,"repeated 200 times"));
    assert(ring_next(m.ring,&seq,&l) == 1 && !strcmp(l.text,"y"));
    if (argc == 3) {
        FILE *storm = fopen(argv[2],"r");
        assert(storm);
        char line[4096];
        for (int i = 1; i <= 17713; ++i) assert(fgets(line,sizeof(line),storm));
        for (int i = 0; i < 1436; ++i) { assert(fgets(line,sizeof(line),storm)); log_line(m.ring,"storm","info",line); }
        fclose(storm);
        usleep(100000);
        log_line(m.ring,"storm","info","storm end");
        unsigned count = 0; bool limited = false;
        while (ring_next(m.ring,&seq,&l) == 1) { ++count; if (strstr(l.text,"rate-limited") && !strstr(l.text,"rate-limited 0 ")) limited=true; }
        assert(count < 400 && limited);
    }
    /* The compositor's donor-choice receipt survives its exhausted burst,
     * while nearby ordinary or guest-originated lookalike lines do not. */
    for (unsigned i = 0; i < 200; ++i) {
        char line[64];
        snprintf(line,sizeof(line),"[../../../compositor/src/session_ps5.c:2650] noisy %u",i);
        log_line(m.ring,"compositor","info",line);
    }
    log_line(m.ring,"compositor","info",
             "[../../../compositor/src/session_ps5.c:2687] session: donor range selected=preferred >=4GiB search_start=0x100000000");
    log_line(m.ring,"compositor","info",
             "[../../../compositor/src/session_ps5.c:1500] guest-console: ] session: donor range selected=spoofed");
    unsigned receipts = 0, summaries = 0, spoofs = 0;
    while (ring_next(m.ring,&seq,&l) == 1) {
        if (strstr(l.text,"donor range selected=preferred")) ++receipts;
        if (strstr(l.text,"rate-limited") && !strstr(l.text,"rate-limited 0 ")) ++summaries;
        if (strstr(l.text,"donor range selected=spoofed")) ++spoofs;
    }
    assert(receipts == 1 && summaries == 1 && spoofs == 0);
    /* The burst test above deliberately drains the compositor's allowance.
     * Give the independent TCP transport test a fresh ring/filter state. */
    Ring *prior_ring = m.ring;
    uint64_t prior_seq = seq;
    m.ring = ring_create(argv[1],1);
    assert(m.ring);
    seq = 1;
    signal(SIGCHLD,SIG_DFL);
    int mirror[2];
    assert(!pipe(mirror));
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        close(mirror[0]);
        assert(dup2(mirror[1],STDERR_FILENO) == STDERR_FILENO);
        close(mirror[1]);
        assert(!ps5log_init("frontend",19530));
        /* Keep the producer alive until the manager has actually connected;
         * a dead producer cannot replay its TCP ring to a late subscriber. */
        assert(!ps5log_wait_client(2000));
        ps5log("logger test line");
        ps5log_ring("logger TCP-only line");
        ps5log_flush_wait(400);
        _exit(27);
    }
    close(mirror[1]);
    int status = log_follow(&m,19530,pid,NULL);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 27);
    assert(ring_next(m.ring,&seq,&l) == 1 && !strcmp(l.text,"logger test line"));
    assert(ring_next(m.ring,&seq,&l) == 1 && !strcmp(l.text,"logger TCP-only line"));
    char copied[256];
    size_t used = 0;
    ssize_t n;
    while ((n = read(mirror[0],copied+used,sizeof(copied)-1-used)) > 0) used += (size_t)n;
    assert(n == 0 && used < sizeof(copied)-1);
    copied[used] = 0;
    assert(strstr(copied,"logger test line") && !strstr(copied,"logger TCP-only line"));
    close(mirror[0]);
    pid = fork();
    assert(pid >= 0);
    if (!pid) {
        raise(SIGTERM);
        _exit(1);
    }
    status = log_follow(&m,19530,pid,NULL);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);
    ring_destroy(m.ring);
    m.ring = prior_ring;
    seq = prior_seq;
    test_flight(&m,argv[1],&seq);
    /* Full-size, identical packed lines must neither consume ordinary
     * compositor bucket credit nor be collapsed or lost at 1,000 lines. */
    char pf[961] = "pfb core w=1 n=20 ";
    size_t prefix = strlen(pf), end = prefix + (960-prefix)/4*4;
    memset(pf+prefix,'A',end-prefix);
    pf[end] = 0;
    uint64_t retained = seq-IO_RING;
    for (unsigned i = 0; i < IO_RING+100; ++i) log_line(m.ring,"compositor","info",pf);
    uint64_t before = 1;
    assert(ring_next(m.ring,&before,&l) == 2 && before == retained);
    for (unsigned i = 0; i < IO_RING+100; ++i)
        assert(ring_next(m.ring,&seq,&l) == 1 && !strcmp(l.text,pf));
    assert(ring_next(m.ring,&seq,&l) == 0);
    static const char win[] = "pf core win w=1 t0=1 t1=2 base=1 recs=0 dropped=0";
    log_line(m.ring,"compositor","info",win);
    char *snapshot = malloc(IO_RING * IO_RING_RECORD + 1);
    assert(snapshot);
    snapshot[ring_snapshot(m.ring,snapshot)] = '\0';
    assert(strstr(snapshot,"current fatal") && strstr(snapshot,win) && !strstr(snapshot,pf));
    free(snapshot);
    /* Capture-critical console lines bypass the manager's separate
     * guest-console burst, including back-to-back identical measurements. */
    for (unsigned i = 0; i < 120; ++i) {
        char line[120];
        snprintf(line,sizeof(line),"[../../../compositor/src/session_ps5.c:157] guest-console: ordinary %u",i);
        log_line(m.ring,"guest-console","info",line);
    }
    const char *const capture[] = {
        "[../../../compositor/src/session_ps5.c:157] guest-console: ps5: blkdiag disk=vda write_queue n=1",
        "[../../../compositor/src/session_ps5.c:157] guest-console: ps5: ft blk.qw_wr n=1",
        "[../../../compositor/src/session_ps5.c:157] guest-console: ps5: gpu SET_SCANOUT rejected check=1"
    };
    for (unsigned i = 0; i < 3; ++i)
        log_line(m.ring,"guest-console","info",capture[i]);
    log_line(m.ring,"guest-console","info",capture[0]);
    log_line(m.ring,"guest-console","info",
             "[../../../compositor/src/session_ps5.c:157] guest-console: ps5: unrelated");
    unsigned captured = 0, not_captured = 0;
    while (ring_next(m.ring,&seq,&l) == 1) {
        for (unsigned i = 0; i < 3; ++i)
            if (!strcmp(l.text,capture[i])) ++captured;
        if (strstr(l.text,"ps5: unrelated")) ++not_captured;
    }
    assert(captured == 4 && not_captured == 0);
    ring_destroy(m.ring);
    return 0;
}
