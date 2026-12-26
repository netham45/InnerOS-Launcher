/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "inneros.h"
#include "fd_census.h"
#include "hosterr.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#ifdef INNEROS_PS5
#include "ps5log.h"
#endif
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#if defined(INNEROS_PS5) || defined(__FreeBSD__)
#include <sys/event.h>
#include <sys/time.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#endif
#include <unistd.h>

#define SOURCES 16
#define BURST 100000
#define PER_MS 20
/* Preserve one whole simultaneous core/gpud/comp window (12,000 lines)
 * plus ordinary log traffic and reconnect latency. Allocated only on PF. */
#define PF_REPLAY_LINES 16384u

typedef struct {
    char name[24], previous[1025], level[12];
    uint64_t at;
    unsigned credit, repeats, dropped;
} Filter;

struct Ring {
    pthread_mutex_t lock;
    LogLine lines[IO_RING];
    LogLine *history;
    unsigned capacity;
    bool pf_seen;
    Filter filters[SOURCES];
    uint64_t next, oldest;
    uint64_t filtered;   /* lines the per-source rate filter discarded, cumulative */
};

Ring *ring_create(void)
{
    Ring *r = calloc(1, sizeof(*r));
    if (!r) return NULL;
    r->next = r->oldest = 1;
    r->history = r->lines; r->capacity = IO_RING;
    pthread_mutex_init(&r->lock, NULL);
    return r;
}
void ring_destroy(Ring *r)
{
    if (!r) return;
    pthread_mutex_destroy(&r->lock);
    if (r->history != r->lines) free(r->history);
    free(r);
}

/* TCP 9634 uses the loader's raw-record format. Only the collector thread
 * does socket I/O; producers never hold pc_lock across a socket call. */
#define PC_TEXT_SIZE 1200
#ifndef PC_RELAY_STALL_MS
#define PC_RELAY_STALL_MS 10000
#endif
typedef struct { size_t len; char data[64+2*PC_TEXT_SIZE]; } PcRecord;
static PcRecord pc_queue[(1024*1024)/sizeof(PcRecord)];
#define PC_RECORDS (sizeof(pc_queue)/sizeof(pc_queue[0]))
static pthread_mutex_t pc_lock = PTHREAD_MUTEX_INITIALIZER;
static bool pc_open;
static size_t pc_head, pc_queued, pc_sent;
static uint64_t pc_seq, pc_dropped, pc_acks, pc_deadline;

void log_pc_pause(void)
{
    pthread_mutex_lock(&pc_lock);
    pc_open = false;
    pthread_mutex_unlock(&pc_lock);
}

static void pc_enqueue(const char *text, size_t n)
{
    static const char hex[] = "0123456789abcdef";
    if (n > PC_TEXT_SIZE) n = PC_TEXT_SIZE;
    pthread_mutex_lock(&pc_lock);
    if (pc_open && pc_queued == PC_RECORDS) ++pc_dropped;
    else if (pc_open) {
        PcRecord *record = &pc_queue[(pc_head+pc_queued) % PC_RECORDS];
        char *b = record->data;
        size_t k = (size_t)snprintf(b,sizeof(record->data),
            "PHASE3_ACK sys-buf off=%016" PRIx64 " len=%04zx ",pc_seq++,n);
        for (size_t i = 0; i < n; ++i) { b[k++] = hex[(unsigned char)text[i] >> 4]; b[k++] = hex[(unsigned char)text[i] & 15]; }
        b[k++] = '\n';
        record->len = k;
        ++pc_queued;
    }
    pthread_mutex_unlock(&pc_lock);
}

int log_pc_pump(int fd, bool *idle, bool *drained)
{
    *drained = false;
    char acks[256];
    ssize_t n = recv(fd,acks,sizeof(acks),MSG_DONTWAIT);
    if (!n) return EPIPE;
    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) return errno;
    for (ssize_t i = 0; i < n && pc_acks; ++i) if (acks[i] == 'K') --pc_acks;
    *idle = n <= 0;

    pthread_mutex_lock(&pc_lock);
    PcRecord *record = pc_queued ? &pc_queue[pc_head] : NULL;
    pthread_mutex_unlock(&pc_lock);
    if (!record) {
        *drained = !pc_acks;
        return 0;
    }

    /* The head remains reserved until its final byte is sent, even if the
     * queue wraps or another log line arrives during send(). */
    n = send(fd,record->data+pc_sent,record->len-pc_sent,MSG_DONTWAIT | MSG_NOSIGNAL);
    if (n <= 0) {
        if (!n) return EPIPE;
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) return errno;
        uint64_t now = mono_ms();
        if (!pc_deadline) pc_deadline = now+PC_RELAY_STALL_MS;
        return now >= pc_deadline ? ETIMEDOUT : 0;
    }
    *idle = false;
    pc_deadline = 0;
    pc_sent += (size_t)n;
    if (pc_sent == record->len) {
        pc_sent = 0;
        ++pc_acks;
        pthread_mutex_lock(&pc_lock);
        pc_head = (pc_head+1) % PC_RECORDS;
        --pc_queued;
        pthread_mutex_unlock(&pc_lock);
    }
    return 0;
}

static void persist(const char *source, const char *level, const char *text)
{
    char b[PC_TEXT_SIZE];
    int n = snprintf(b,sizeof(b),"[%" PRIu64 " ms] %s %s: %s\n",epoch_ms(),source,level,text);
    if (n >= 0 && (size_t)n < sizeof(b)) pc_enqueue(b,(size_t)n);
}

static void store(Ring *r, const char *src, const char *level, const char *text)
{
    uint64_t seq = r->next++;
    if (seq - r->oldest >= r->capacity) r->oldest = seq-r->capacity+1;
    LogLine *l = &r->history[(seq-1) % r->capacity];
    l->seq = seq; l->ms = epoch_ms();
    snprintf(l->source,sizeof(l->source),"%s",src);
    snprintf(l->level,sizeof(l->level),"%s",level);
    strcpy(l->text,text);
}

void log_pc_start(Ring *r, bool fresh)
{
    pthread_mutex_lock(&r->lock);
    pthread_mutex_lock(&pc_lock);
    uint64_t dropped = fresh ? pc_dropped : 0;
    if (fresh) pc_dropped = 0;
    pc_open = true;
    pthread_mutex_unlock(&pc_lock);
    if (dropped) {
        char text[128];
        snprintf(text,sizeof(text),"PC collector relay reconnected; dropped=%" PRIu64,dropped);
        persist("manager","info",text);
        store(r,"manager","info",text);
    }
    pthread_mutex_unlock(&r->lock);
}

void log_pc_stop(Ring *r, int error)
{
    pthread_mutex_lock(&pc_lock);
    uint64_t dropped = pc_dropped;
    size_t queued = pc_queued;
    pc_open = false;
    pc_dropped += queued;
    pc_head = pc_queued = pc_sent = 0;
    pc_acks = pc_deadline = 0;
    pthread_mutex_unlock(&pc_lock);
    if (error) {
        char text[256];
        snprintf(text,sizeof(text),"PC collector relay failed: %s; dropped=%" PRIu64 " queued=%zu",
            strerror(error),dropped,queued);
        /* Always retain the failure locally, even if manager logs are rate-limited. */
        pthread_mutex_lock(&r->lock);
        persist("manager","error",text);
        store(r,"manager","error",text);
        pthread_mutex_unlock(&r->lock);
    }
}

/* Preserve valid UTF-8, replace clipped/invalid sequences and line breaks. */
static void clean(char dst[1025], const char *src)
{
    size_t n = 0;
    while (*src && n < 1024) {
        unsigned char c = (unsigned char)*src;
        if (c < 128) { dst[n++] = c >= 32 || c == '\t' ? (char)c : ' '; ++src; continue; }
        size_t k = c >= 0xc2 && c <= 0xdf ? 2 : c >= 0xe0 && c <= 0xef ? 3 : c >= 0xf0 && c <= 0xf4 ? 4 : 0;
        size_t i = 1;
        while (i < k && ((unsigned char)src[i] & 0xc0) == 0x80) ++i;
        unsigned char second = (unsigned char)src[1];
        if (!k || i != k || (c == 0xe0 && second < 0xa0) || (c == 0xed && second >= 0xa0) ||
            (c == 0xf0 && second < 0x90) || (c == 0xf4 && second >= 0x90)) { dst[n++] = '?'; ++src; continue; }
        if (n+k > 1024) break;
        memcpy(dst+n,src,k); n += k; src += k;
    }
    dst[n] = 0;
}

/* wlroots adds the source location before the receipt text. Admit only this
 * compositor-owned, once-per-session donor choice even when its source's
 * WebSocket burst credit is exhausted; ordinary guest text stays limited. */
static bool donor_receipt(const char *source, const char *text)
{
    if (strcmp(source,"compositor") || text[0] != '[') return false;
    const char *end = strchr(text,']');
    if (!end || strncmp(end,"] session: donor range selected=",
                        sizeof("] session: donor range selected=")-1)) return false;
    const char *file = strstr(text,"/compositor/src/session_ps5.c:");
    return file && file < end;
}

static bool profiling_line(const char *source, const char *text)
{
    return !strcmp(source,"compositor") &&
        (!strncmp(text,"pf core ",8) || !strncmp(text,"pf comp ",8) ||
         !strncmp(text,"pf gpud ",8) || !strncmp(text,"pfb core ",9) ||
         !strncmp(text,"pfb comp ",9) || !strncmp(text,"pfb gpud ",9) ||
         !strncmp(text,"pf transport: ",14));
}

/* Caller has already recognized profiling_line(). */
static bool profiling_receipt(const char *text)
{
    const char *kind = text+8; /* after 'pf <four-letter layer> ' */
    return !strncmp(text,"pf transport: ",14) ||
        (!strncmp(text,"pf ",3) && (!strncmp(kind,"win ",4) ||
          !strncmp(kind,"clock ",6) || !strncmp(kind,"drop ",5)));
}

/* These console measurements are needed even when the guest-console source
 * has exhausted its manager burst. Do not exempt guest-process lookalikes. */
static bool capture_receipt(const char *source, const char *text)
{
    if (strcmp(source, "guest-console")) return false;
    const char *prefix = strstr(text, "] guest-console: ps5: ");
    if (!prefix) return false;
    const char *line = prefix + sizeof("] guest-console: ") - 1;
    return !strncmp(line, "ps5: blkdiag ", 13) ||
        !strncmp(line, "ps5: blk host-error ", 20) ||
        !strncmp(line, "ps5: blk hosterr ", 17) ||
        !strncmp(line, "ps5: blk hostprobe ", 19) ||
        !strncmp(line, "ps5: ft blk.", 12) ||
        !strncmp(line, "ps5: gpu SET_SCANOUT rejected", 29);
}

static bool diagnostic_line(const LogLine *line)
{
    return !profiling_line(line->source,line->text) || profiling_receipt(line->text);
}

static void store_profiling(Ring *r, const char *src, const char *level, const char *text)
{
    if (!r->pf_seen) {
        r->pf_seen = true;
        LogLine *history = malloc(PF_REPLAY_LINES * sizeof(*history));
        if (history) {
            for (uint64_t i = r->oldest; i < r->next; ++i)
                history[(i-1) % PF_REPLAY_LINES] = r->lines[(i-1) % IO_RING];
            r->history = history;
            r->capacity = PF_REPLAY_LINES;
        } else {
            store(r,"compositor","error","pf transport: manager could not allocate replay history");
        }
    }
    store(r,src,level,text);
}

void log_line(Ring *r, const char *source, const char *level, const char *text)
{
    char b[1025], src[24];
    clean(b,text);
#ifdef INNEROS_PS5
    /* the manager's own metric lines (self, session end, relay, own-fds, volume) also go to the TCP ring that survives a dead WebSocket collector */
    if (!strcmp(source,"manager") && !strncmp(b,"manager: ",9)) ps5log_ring("%s",b);
#endif
    snprintf(src,sizeof(src),"%s",source);
    pthread_mutex_lock(&r->lock);
    if (profiling_line(src,b)) {
        /* Packed batches remain in the authenticated WebSocket collector;
         * receipts also reach the loader/TCP collector. */
        if (profiling_receipt(b)) persist(src,level,b);
        store_profiling(r,src,level,b);
        pthread_mutex_unlock(&r->lock);
        return;
    }
    persist(src,level,b);
    uint64_t now = mono_ms();
    Filter *f = &r->filters[SOURCES-1];
    for (size_t i = 0; i < SOURCES-1; ++i) {
        Filter *candidate = &r->filters[i];
        if (!candidate->name[0] || !strcmp(candidate->name,src)) { f = candidate; break; }
    }
    if (!f->name[0]) { strcpy(f->name, f == &r->filters[SOURCES-1] ? "other" : src); f->credit = BURST; f->at = now; }
    uint64_t credit = f->credit + (now - f->at) * PER_MS;
    f->at = now; f->credit = credit > BURST ? BURST : (unsigned)credit;
    bool receipt = donor_receipt(src,b) || capture_receipt(src,b);
    if (!receipt && !strcmp(b,f->previous) && !strcmp(level,f->level)) ++f->repeats;
    else if (!receipt && f->credit < 1000) { ++f->dropped; ++r->filtered; }
    else {
        if (f->repeats || f->dropped) {
            char summary[100];
            snprintf(summary,sizeof(summary),"previous line repeated %u times; rate-limited %u lines",f->repeats,f->dropped);
            store(r,f->name,"info",summary);
            f->repeats = f->dropped = 0;
        }
        if (!receipt) f->credit -= 1000;
        store(r,src,level,b);
        strcpy(f->previous,b); snprintf(f->level,sizeof(f->level),"%s",level);
    }
    pthread_mutex_unlock(&r->lock);
}

int ring_next(Ring *r, uint64_t *seq, LogLine *line)
{
    pthread_mutex_lock(&r->lock);
    uint64_t first = r->oldest;
    int result = 0;
    if (!*seq) *seq = first;
    if (*seq < first) { *seq = first; result = 2; }
    else if (*seq < r->next) { *line = r->history[(*seq-1) % r->capacity]; ++*seq; result = 1; }
    pthread_mutex_unlock(&r->lock);
    return result;
}

size_t ring_snapshot(Ring *r, char out[IO_RING * IO_RING_RECORD])
{
    size_t size = 0;
    pthread_mutex_lock(&r->lock);
    uint64_t first = r->next;
    unsigned count = 0;
    while (first > r->oldest && count < IO_RING) {
        --first;
        if (diagnostic_line(&r->history[(first-1) % r->capacity])) ++count;
    }
    for (uint64_t i=first; i<r->next; ++i) {
        const LogLine *l = &r->history[(i-1) % r->capacity];
        if (!diagnostic_line(l)) continue;
        /* The fixed maximum field widths fit well inside IO_RING_RECORD. */
        size += (size_t)snprintf(out+size,IO_RING_RECORD,"[%" PRIu64 " ms] #%" PRIu64 " %s %s: %s\n",
                                 l->ms,l->seq,l->source,l->level,l->text);
    }
    pthread_mutex_unlock(&r->lock);
    return size;
}

bool swap_failure(const char *line, SwapFailure *swap)
{
    if (!line || !swap) return false;
    const char *s = strstr(line,"core: swap ");
    SwapFailure found;
    if (!s || sscanf(s,"core: swap %*63s failed step=%8[a-z] errno=%d",found.step,&found.error) != 2 ||
        (strcmp(found.step,"node") && strcmp(found.step,"open") && strcmp(found.step,"write") &&
        strcmp(found.step,"fsync") && strcmp(found.step,"swapon"))) return false;
    *swap = found; return true;
}

static void ingest(Ring *r, char *b, SwapFailure *swap)
{
    const char *source = "compositor", *text = b;
    char *prefix = strstr(b,"] ");
    if (b[0] == '[' && prefix) {
        char *end = strstr(prefix+2,": ");
        if (end) text = end+2;
    }
    if (profiling_line(source,text)) {
        log_line(r,source,"info",text);
        return;
    }
    if (strstr(text,"guest-console:")) source = "guest-console";
    else if (strstr(text,"guest-process:")) source = "guest-process";
    if (!strcmp(source,"compositor")) swap_failure(text,swap);
    log_line(r,source,"info",text);
    hosterr_line(r,text);
}

/* The compositor writes {"ready":true} to the session's result file once the guest has booted.  The log stream
 * cannot say it: a reader that falls behind loses lines. */
static bool guest_booted(const char *result)
{
    json_object *state = result ? json_file(result) : NULL;
    bool booted = json_object_get_boolean(field(state,"ready"));
    json_object_put(state);
    return booted;
}

#if defined(INNEROS_PS5) || defined(__FreeBSD__)
static int process_exit_status(int watch)
{
    struct kevent event;
    const struct timespec zero = {0};
    int n = kevent(watch,NULL,0,&event,1,&zero);
    if (n < 0) return -errno;
    if (!n) return -EAGAIN;
    if (event.flags & EV_ERROR) return -(int)event.data;
    return event.fflags & NOTE_EXIT ? (int)event.data : -EAGAIN;
}
#endif

/* What the last log_follow saw of the compositor's stream (one session runs at a time; read by the same thread right after log_follow returns). */
typedef struct { long long up_ms, first_line_ms, ready_ms, last_line_age_ms; unsigned long long lines; } SessionTimeline;
static SessionTimeline timeline;

size_t log_follow_timeline(char *out, size_t cap)
{
    int n = snprintf(out,cap,"up_ms=%lld first_line_ms=%lld ready_ms=%lld lines=%llu last_line_age_ms=%lld",
        timeline.up_ms,timeline.first_line_ms,timeline.ready_ms,timeline.lines,timeline.last_line_age_ms);
    return n < 0 ? 0 : (size_t)n < cap ? (size_t)n : cap ? cap-1 : 0;
}

int log_follow(Manager *m, unsigned port, pid_t pid, const char *result, SwapFailure *swap)
{
    int fd = -1;
    char line[1025], buf[16384];
    size_t used = 0;
    bool clipped = false;
    bool ready = false;
    int status = -ECHILD;
#if defined(INNEROS_PS5) || defined(__FreeBSD__)
    /* GameOS starts the BigApp, so waitpid() cannot reap it in the manager.
     * The FreeBSD process exit event carries the same encoded status. */
    int watch = kqueue();
    if (watch >= 0) {
        struct kevent exit_event;
        EV_SET(&exit_event,pid,EVFILT_PROC,EV_ADD | EV_ONESHOT,NOTE_EXIT,0,NULL);
        if (fcntl(watch,F_SETFD,FD_CLOEXEC) < 0 ||
            kevent(watch,&exit_event,1,NULL,0,NULL) < 0) {
            status = -errno;
            close(watch);
            watch = -1;
        }
    } else status = -errno;
#endif
    const uint64_t began = mono_ms();
    uint64_t last_line = began;
    unsigned long long lines = 0;
    timeline = (SessionTimeline){.first_line_ms = -1,.ready_ms = -1,.last_line_age_ms = -1};
    uint64_t grace = began+500, ready_check = began;
    bool exited = false;
    for (;;) {
        if (!ready && mono_ms() >= ready_check) {
            ready_check = mono_ms()+200;
            if ((ready = guest_booted(result))) {
                pthread_mutex_lock(&m->lock);
                if (m->phase == RUN_FRONTEND) m->phase = RUN_READY;
                pthread_mutex_unlock(&m->lock);
                timeline.ready_ms = (long long)(mono_ms()-began);
            }
        }
#if defined(INNEROS_PS5) || defined(__FreeBSD__)
        if (!exited && watch >= 0) {
            status = process_exit_status(watch);
            exited = status >= 0;
        }
#else
        int wait_status;
        if (!exited && waitpid(pid,&wait_status,WNOHANG) == pid) {
            status = wait_status;
            exited = true;
        }
#endif
        if (!exited && kill(pid,0) < 0 && errno != EPERM && mono_ms() >= grace) exited = true;
        if (fd < 0) {
            if (exited) break;
            fd = loop_connect(port,100);
            if (fd < 0) { poll(NULL,0,100); continue; }
        }
        struct pollfd p = {fd,POLLIN,0};
        /* Process-exit notification can precede the last TCP data. Drain
         * the connected stream before handing it off to session teardown. */
        int polled = poll(&p,1,200);
        if (polled < 0 && errno == EINTR) continue;
        if (polled <= 0) { if (exited) break; continue; }
        ssize_t n = read(fd,buf,sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            close(fd); fd = -1; used = 0; clipped = false;
            if (exited) break;
            poll(NULL,0,100);
            continue;
        }
        for (ssize_t i = 0; i < n; ++i) {
            if (buf[i] == '\n') {
                if (used && line[used-1] == '\r') --used;
                line[used] = 0;
                ingest(m->ring,line,swap);
                ++lines;
                last_line = mono_ms();
                if (lines == 1) timeline.first_line_ms = (long long)(last_line-began);
                used = 0; clipped = false;
            } else if (!clipped) {
                if (used == 1024) clipped = true;
                else line[used++] = buf[i] ? buf[i] : '?';
            }
        }
    }
    if (fd >= 0) close(fd);
#if defined(INNEROS_PS5) || defined(__FreeBSD__)
    if (watch >= 0) {
        /* The process can exit between the previous event read and kill(). */
        if (status < 0) status = process_exit_status(watch);
        close(watch);
    }
#endif
    timeline.up_ms = (long long)(mono_ms()-began);
    timeline.last_line_age_ms = lines ? (long long)(mono_ms()-last_line) : -1;
    timeline.lines = lines;
    return status;
}

/* Every client of the 9641 forwarder gets the same stream of ring lines.  Only the relay thread touches them.
 * A client keeps the line it has not taken yet, so one that stops reading delays nobody else, and it is dropped
 * after RELAY_STALL_MS without progress. */
#define RELAY_SLOTS 5
#define RELAY_STALL_MS 2000
typedef struct { size_t len, off; uint64_t progress; char line[1200]; } RelayOut;
static RelayOut relay_out[RELAY_SLOTS];
static unsigned relay_count;

/* Sends what the client will take now.  False: drop it. */
static bool relay_pump(RelayOut *o, int fd, Ring *r, uint64_t *cursor)
{
    for (unsigned burst = 0; burst < IO_RING; ++burst) {
        if (o->off == o->len) {
            LogLine l;
            int n = ring_next(r,cursor,&l);
            if (!n) return true;
            if (n == 2) return false;
            o->len = (size_t)snprintf(o->line,sizeof(o->line),"[%" PRIu64 " ms] %s: %s\n",l.ms,l.source,l.text);
            o->off = 0;
            o->progress = mono_ms();
        }
        ssize_t w = write(fd,o->line+o->off,o->len-o->off);
        if (w > 0) { o->off += (size_t)w; o->progress = mono_ms(); continue; }
        if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) return false;
        return mono_ms()-o->progress < RELAY_STALL_MS;
    }
    return true;
}

static void relay_close(struct pollfd *sockets, size_t i)
{
    close(sockets[i].fd);
    sockets[i].fd = -1;
}

/* An ACK's hex payload can exceed LogLine.text. Number and split it so
 * both WebSocket and TCP 9641 replay every byte after a late PC connection.
 * The direct TCP 9634 collector still gets the original ACK in pc_forward. */
void log_relay_raw(Ring *r, const char *source, const char *text)
{
    if (!r) return;
    enum { CHUNK = 960 };
    size_t length = strlen(text);
    unsigned parts = (unsigned)((length+CHUNK-1)/CHUNK);
    pthread_mutex_lock(&r->lock);
    uint64_t record = r->next;
    for (unsigned part = 0; part < parts; ++part) {
        char line[1025];
        int prefix = snprintf(line,sizeof(line),"PHASE3_RAW record=%" PRIu64 " part=%u/%u ",
            record,part+1,parts);
        size_t offset = (size_t)part*CHUNK;
        size_t size = length-offset < CHUNK ? length-offset : CHUNK;
        memcpy(line+prefix,text+offset,size);
        line[prefix+size] = 0;
        store(r,source,"info",line);
    }
    pthread_mutex_unlock(&r->lock);
}

/* Manager self lines, every MANAGER_SELF_PERIOD_MS from the relay thread (manager_self_tick), mirrored to the ps5log ring by log_line:
 *   manager: self up_ms=%llu rss_kb=%ld thr=%d clients=%u rejects=%u rss_errno=%d ring=%llu/%llu
 *   manager: relay pc_q=%zu pc_drop=%llu filt_drop=%llu relay_clients=%u
 * up_ms counts from the first report (the relay thread starts with the manager); rss_kb/thr are -1 when kern.proc.pid refuses (rss_errno says why); rejects is
 * the cumulative count of HTTP connections refused at the client cap; ring is the next and oldest sequence of the log ring; pc_q/pc_drop are the TCP 9634 queue
 * depth and its cumulative overflow drops; filt_drop is the cumulative count of lines the per-source rate filter discarded. */
#define MANAGER_SELF_PERIOD_MS 15000

#if defined(INNEROS_PS5) || defined(__FreeBSD__)
static int self_sample(long *rss_kb, int *threads)
{
    int mib[] = {CTL_KERN,KERN_PROC,KERN_PROC_PID,getpid()};
    struct kinfo_proc proc;
    size_t size = sizeof(proc);
    memset(&proc,0,sizeof(proc));
    if (sysctl(mib,4,&proc,&size,NULL,0)) return errno ? errno : EIO;
    *rss_kb = (long)proc.ki_rssize*(sysconf(_SC_PAGESIZE)/1024);
    *threads = proc.ki_numthreads;
    return 0;
}
#else
static int self_sample(long *rss_kb, int *threads)
{
    FILE *f = fopen("/proc/self/status","r");
    if (!f) return errno ? errno : EIO;
    char text[256];
    long rss = -1, count = -1;
    while (fgets(text,sizeof(text),f)) {
        if (!strncmp(text,"VmRSS:",6)) rss = atol(text+6);
        else if (!strncmp(text,"Threads:",8)) count = atol(text+8);
    }
    fclose(f);
    *rss_kb = rss;
    *threads = (int)count;
    return 0;
}
#endif

void manager_self_report(Manager *m)
{
    static uint64_t started;
    char line[256];
    long rss_kb = -1;
    int threads = -1;
    const uint64_t now = mono_ms();
    if (!started) started = now;
    const int rss_errno = self_sample(&rss_kb,&threads);
    if (rss_errno) { rss_kb = -1; threads = -1; }
    pthread_mutex_lock(&m->lock);
    const unsigned clients = m->clients, rejects = m->client_rejects;
    pthread_mutex_unlock(&m->lock);
    uint64_t next, oldest, filtered;
    pthread_mutex_lock(&m->ring->lock);
    next = m->ring->next; oldest = m->ring->oldest; filtered = m->ring->filtered;
    pthread_mutex_unlock(&m->ring->lock);
    snprintf(line,sizeof(line),"manager: self up_ms=%" PRIu64 " rss_kb=%ld thr=%d clients=%u rejects=%u rss_errno=%d ring=%" PRIu64 "/%" PRIu64,
        now-started,rss_kb,threads,clients,rejects,rss_errno,next,oldest);
    log_line(m->ring,"manager","info",line);
    pthread_mutex_lock(&pc_lock);
    const size_t queued = pc_queued;
    const uint64_t dropped = pc_dropped;
    pthread_mutex_unlock(&pc_lock);
    snprintf(line,sizeof(line),"manager: relay pc_q=%zu pc_drop=%" PRIu64 " filt_drop=%" PRIu64 " relay_clients=%u",queued,dropped,filtered,relay_count);
    log_line(m->ring,"manager","info",line);
}

static void manager_self_tick(Manager *m)
{
    static uint64_t next;
    const uint64_t now = mono_ms();
    if (now < next) return;
    next = now+MANAGER_SELF_PERIOD_MS;
    manager_self_report(m);
}

static void *serve_log(void *context)
{
    Manager *m = context;
    struct pollfd sockets[] = {{-1,POLLIN,0},{-1,POLLIN,0},{-1,POLLIN,0},{-1,POLLIN,0},{-1,POLLIN,0}};
    _Static_assert(sizeof(sockets)/sizeof(*sockets) == RELAY_SLOTS,"one pending line per client");
    bool remote[sizeof(sockets)/sizeof(*sockets)] = {0};
    uint64_t cursors[sizeof(sockets)/sizeof(*sockets)] = {0};
    const size_t count = sizeof(sockets)/sizeof(*sockets);
    bool configured = false, lan = false;
    uint64_t relisten = 0;
    while (true) {
        pthread_mutex_lock(&m->lock);
        if (m->exiting) { pthread_mutex_unlock(&m->lock); break; }
        if (!configured || lan != false || (sockets[0].fd < 0 && mono_ms() >= relisten)) {
            if (sockets[0].fd >= 0) close(sockets[0].fd);
            for (size_t i = 1; i < count; ++i) if (sockets[i].fd >= 0 && remote[i]) relay_close(sockets,i);
            configured = true;
            relisten = mono_ms()+1000;
            lan = false;
            int fd = http_listen(lan ? "0.0.0.0" : "127.0.0.1",9641);
            if (fd >= 0 && fcntl(fd,F_SETFL,O_NONBLOCK)) { close(fd); fd = -1; }
            sockets[0].fd = fd;
            m->log_pc_connected = false;
            m->log_relay_failed = lan && fd < 0;
            pthread_cond_broadcast(&m->changed);
        }
        pthread_mutex_unlock(&m->lock);

        if (poll(sockets,count,100) < 0) continue;
        volume_watch_tick(m);
        fd_census_tick(m->ring);   /* the relay thread runs for the manager's whole life: its 100 ms poll is the 15 s clock of the fd census lines */
        manager_self_tick(m);
        pthread_mutex_lock(&m->lock);
        if (m->exiting || lan != false) {
            pthread_mutex_unlock(&m->lock);
            continue;
        }
        pthread_mutex_unlock(&m->lock);
        for (size_t i = 1; i < count; ++i) if (sockets[i].fd >= 0 && (sockets[i].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) {
            /* The collector never writes; POLLIN also detects an idle peer closing. */
            relay_close(sockets,i);
        }
        if (sockets[0].revents) {
            struct sockaddr_in peer;
            socklen_t len = sizeof(peer);
            int fd = accept(sockets[0].fd,(struct sockaddr *)&peer,&len);
            if (fd >= 0) {
                bool pc = (ntohl(peer.sin_addr.s_addr)>>24) != 127;
                size_t i = 1;
                while (i < count && sockets[i].fd >= 0) ++i;
                if (i == count || (pc && !lan) || fcntl(fd,F_SETFD,FD_CLOEXEC) || fcntl(fd,F_SETFL,O_NONBLOCK)) close(fd);
                else { sockets[i].fd = fd; remote[i] = pc; cursors[i] = 0; relay_out[i].len = relay_out[i].off = 0; }
            } else if (http_listener_dead()) { close(sockets[0].fd); sockets[0].fd = -1; relisten = mono_ms()+1000; }
        }
        bool connected = false;
        unsigned clients = 0;
        for (size_t i = 1; i < count; ++i) if (sockets[i].fd >= 0) {
            if (!relay_pump(&relay_out[i],sockets[i].fd,m->ring,&cursors[i])) { relay_close(sockets,i); continue; }
            sockets[i].events = relay_out[i].off < relay_out[i].len ? POLLIN | POLLOUT : POLLIN;
            connected |= remote[i];
            ++clients;
        }
        relay_count = clients;
        pthread_mutex_lock(&m->lock);
        if (connected != m->log_pc_connected) {
            m->log_pc_connected = connected;
            pthread_cond_broadcast(&m->changed);
        }
        pthread_mutex_unlock(&m->lock);
    }
    for (size_t i = 0; i < count; ++i) if (sockets[i].fd >= 0) close(sockets[i].fd);
    return NULL;
}

void log_serve(Manager *m)
{
    pthread_t thread;
    if (!pthread_create(&thread,NULL,serve_log,m)) pthread_detach(thread);
    else m->log_relay_failed = true;
}
