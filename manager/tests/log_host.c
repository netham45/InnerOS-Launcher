/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "hosterr.h"
#include <fcntl.h>
#include "inneros.h"
#include "ps5log.h"
#include <assert.h>
#include <errno.h>
#include <stdatomic.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include <sys/wait.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>

int http_listen(const char *ip, unsigned port)
{
    int fd = socket(AF_INET,SOCK_STREAM,0);
    struct sockaddr_in a = {.sin_family=AF_INET,.sin_port=htons((uint16_t)port)};
    int one = 1;
    assert(fd >= 0 && inet_pton(AF_INET,ip,&a.sin_addr)==1 && !setsockopt(fd,SOL_SOCKET,SO_REUSEADDR,&one,sizeof(one)));
    assert(!bind(fd,(struct sockaddr *)&a,sizeof(a)) && !listen(fd,4));
    return fd;
}

bool http_listener_dead(void) { return errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR; }

/* One 9641 client that takes nothing: its writes are refused, as a full socket would. */
static _Atomic unsigned stuck_port;
ssize_t __real_write(int fd, const void *data, size_t size);
ssize_t __wrap_write(int fd, const void *data, size_t size);
ssize_t __wrap_write(int fd, const void *data, size_t size)
{
    struct sockaddr_in peer;
    socklen_t length = sizeof(peer);
    if (atomic_load(&stuck_port) && !getpeername(fd,(struct sockaddr *)&peer,&length) &&
        peer.sin_family == AF_INET && ntohs(peer.sin_port) == atomic_load(&stuck_port)) {
        errno = EAGAIN;
        return -1;
    }
    return __real_write(fd,data,size);
}

static int relay_client(unsigned *port)
{
    int fd = socket(AF_INET,SOCK_STREAM,0);
    struct sockaddr_in a = {.sin_family=AF_INET,.sin_port=htons(9641),.sin_addr.s_addr=htonl(INADDR_LOOPBACK)};
    struct timeval timeout = {.tv_sec = 5};
    assert(fd >= 0 && !setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout)));
    for (uint64_t until = mono_ms()+2000; connect(fd,(struct sockaddr *)&a,sizeof(a));)
        assert(mono_ms() < until), usleep(10000);
    socklen_t length = sizeof(a);
    assert(!getsockname(fd,(struct sockaddr *)&a,&length));
    if (port) *port = ntohs(a.sin_port);
    return fd;
}

/* A reader that stops delays no other reader, and is dropped. */
static void relay_isolation(void)
{
    static Manager m = {.lock = PTHREAD_MUTEX_INITIALIZER,.changed = PTHREAD_COND_INITIALIZER,.pc_collector = -1};
    m.ring = ring_create();
    assert(m.ring);
    log_serve(&m);
    unsigned port;
    int stuck = relay_client(&port), reading = relay_client(NULL);
    atomic_store(&stuck_port,port);
    usleep(300000);                     /* both accepted */
    uint64_t began = mono_ms();
    log_line(m.ring,"relay","info","first");
    log_line(m.ring,"relay","info","second");
    FILE *lines = fdopen(reading,"r");
    char line[1200];
    while (assert(fgets(line,sizeof(line),lines)), !strstr(line,"relay: second")) {}
    assert(mono_ms()-began < 1000);
    assert(read(stuck,line,sizeof(line)) == 0);  /* closed after its two seconds without progress */
    pthread_mutex_lock(&m.lock);
    m.exiting = true;
    pthread_mutex_unlock(&m.lock);
    usleep(300000);
    atomic_store(&stuck_port,0);
    fclose(lines);
    close(stuck);
}

int main(int argc, char **argv)
{
    assert(argc == 2 || argc == 3);
    char dir[PATH_MAX];
    assert(!path_make(dir,argv[1],"logs") && !mkdirs(dir,0700));
    Manager m = {.ring = ring_create(), .pc_collector = -1};
    char old[PATH_MAX];
    assert(!path_make(old,argv[1],"logs/manager.log"));
    assert(access(old,F_OK) < 0);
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
    m.ring = ring_create();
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
    int status = log_follow(&m,19530,pid,NULL,NULL);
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
    status = log_follow(&m,19530,pid,NULL,NULL);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);
    ring_destroy(m.ring);
    m.ring = prior_ring;
    seq = prior_seq;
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
    assert(strstr(snapshot,win) && !strstr(snapshot,pf));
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
    /* manager self lines: one self and one relay line with every field, plus the session timeline format */
    {
        Manager self = {.ring = ring_create(), .pc_collector = -1, .clients = 3, .client_rejects = 7};
        assert(self.ring);
        pthread_mutex_init(&self.lock,NULL);
        manager_self_report(&self);
        LogLine s1, s2;
        uint64_t at = 0;
        assert(ring_next(self.ring,&at,&s1) == 1 && ring_next(self.ring,&at,&s2) == 1 && ring_next(self.ring,&at,&l) == 0);
        unsigned long long up = 0; long rss = 0; int thr = 0, rss_errno = 9; unsigned clients = 0, rejects = 0; unsigned long long next = 0, oldest = 0;
        assert(sscanf(s1.text,"manager: self up_ms=%llu rss_kb=%ld thr=%d clients=%u rejects=%u rss_errno=%d ring=%llu/%llu",
            &up,&rss,&thr,&clients,&rejects,&rss_errno,&next,&oldest) == 8);
        assert(rss > 0 && thr >= 1 && clients == 3 && rejects == 7 && rss_errno == 0 && next >= 1 && oldest == 1);
        size_t queued = 99; unsigned long long dropped = 99, filt = 99; unsigned relay_clients = 99;
        assert(sscanf(s2.text,"manager: relay pc_q=%zu pc_drop=%llu filt_drop=%llu relay_clients=%u",&queued,&dropped,&filt,&relay_clients) == 4);
        assert(relay_clients == 0 && queued == 0);
        char timeline[160];
        assert(log_follow_timeline(timeline,sizeof(timeline)) == strlen(timeline) && strstr(timeline,"first_line_ms=") && strstr(timeline,"last_line_age_ms="));
        ring_destroy(self.ring);
    }
    char raw[5000] = "PHASE3_ACK ring off=0000000000000000 len=0800 ";
    size_t start = strlen(raw);
    memset(raw+start,'a',4096);
    raw[start+4096] = 0;
    log_relay_raw(m.ring,"loader",raw);
    char replay[sizeof(raw)];
    size_t replay_len = 0;
    unsigned part = 0, parts = 0;
    uint64_t record = 0;
    while (ring_next(m.ring,&seq,&l) == 1) {
        uint64_t id = 0;
        unsigned index = 0, count = 0;
        int offset = 0;
        assert(!strcmp(l.source,"loader"));
        assert(sscanf(l.text,"PHASE3_RAW record=%" SCNu64 " part=%u/%u %n",
            &id,&index,&count,&offset) == 3);
        if (!part) { record = id; parts = count; }
        assert(id == record && index == ++part && count == parts && offset > 0);
        size_t size = strlen(l.text+offset);
        assert(replay_len+size < sizeof(replay));
        memcpy(replay+replay_len,l.text+offset,size);
        replay_len += size;
    }
    replay[replay_len] = 0;
    assert(part == parts && parts > 1 && !strcmp(replay,raw));
    /* A core `blk hosterr ... op=read` line is answered with the state of that block in the part file: mapped or hole, its neighbours, and the same offset of the other
     * parts of its set.  The data runs are 128 KiB at 128 KiB multiples so that a host file system that allocates in 128 KiB records (ZFS) shows the same holes as one that
     * allocates in 4 KiB. */
    {
        char set[PATH_MAX], file[PATH_MAX], text[400];
        static unsigned char data[131072];
        StripeGeometry g = {.count = 8,.extra = 0,.base = 8*65536,.unit = 65536};      /* 8 parts of 8 stripes (stripe_geometry lives in installs.c, not linked here) */
        memset(data,0xa5,sizeof(data));
        assert(!path_make(set,argv[1],"hosterr") && !mkdirs(set,0700));
        for (unsigned p = 0; p < 8; ++p) {
            assert(!path_make(file,set,"part-%u.img",p));
            int fd = open(file,O_RDWR|O_CREAT|O_TRUNC,0600);
            assert(fd >= 0 && !ftruncate(fd,8*65536));
            if (p == 2) assert(pwrite(fd,data,sizeof(data),0) == (ssize_t)sizeof(data));
            close(fd);
        }
        assert(!path_make(file,argv[1],"hosterr/single.img"));
        int fd = open(file,O_RDWR|O_CREAT|O_TRUNC,0600);
        assert(fd >= 0 && !ftruncate(fd,8*65536) && pwrite(fd,data,sizeof(data),131072) == (ssize_t)sizeof(data));
        close(fd);
        hosterr_reset();
        assert(!hosterr_add_set(0,set,"part",&g) && !hosterr_add_file(1,file));
        #define HOSTERR(disk,part,op,off) do { snprintf(text,sizeof(text), \
            "[../../../compositor/src/session_ps5.c:157] guest-console: ps5: blk hosterr disk=vd" disk " n=1 part=%u op=" op " off=0x" off \
            " len=0x1000 errno=5 blk=0 sector=0 bsector=0",part); assert(hosterr_line(m.ring,text)); } while (0)
        while (ring_next(m.ring,&seq,&l) == 1) {}
        HOSTERR("a",2,"read","1000");
        assert(ring_next(m.ring,&seq,&l) == 1 && !strcmp(l.source,"manager") && strstr(l.text,"hosterr-map disk=vda part=2 ") &&
               strstr(l.text," off=0x1000 blk=0 state=mapped nb=-2:-,-1:-,+1:D,+2:H row=HHDHHHHH st_blocks="));
        HOSTERR("a",3,"read","1000");
        assert(ring_next(m.ring,&seq,&l) == 1 && strstr(l.text,"part=3 ") && strstr(l.text," state=hole nb=-2:-,-1:-,+1:H,+2:H row=HHDHHHHH "));
        HOSTERR("a",3,"read","1800");                                   /* the same block: reported once */
        HOSTERR("a",3,"write","1000");                                  /* only reads are mapped */
        assert(!hosterr_line(m.ring,"ps5: blk hosterr disk=vda summary n=9 lines=2 suppressed=4"));
        assert(!hosterr_line(m.ring,"ps5: blk hostprobe disk=vda n=1 part=3 blk=0"));
        assert(ring_next(m.ring,&seq,&l) == 0);
        HOSTERR("b",0,"read","22000");                                  /* a single image: blocks 2 and 3 are mapped, the rest holes */
        assert(ring_next(m.ring,&seq,&l) == 1 && strstr(l.text,"hosterr-map disk=vdb part=0 ") &&
               strstr(l.text," off=0x22000 blk=2 state=mapped nb=-2:H,-1:H,+1:D,+2:H") && strstr(l.text," row=- "));
        HOSTERR("c",0,"read","1000");                                   /* no disk registered there */
        assert(ring_next(m.ring,&seq,&l) == 1 && strstr(l.text,"state=unmapped-part"));
        #undef HOSTERR
        hosterr_reset();
    }
    ring_destroy(m.ring);
    assert(access(old,F_OK) < 0);
    relay_isolation();
    return 0;
}
