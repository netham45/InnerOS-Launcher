/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "inneros.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define SOURCES 16
#define BURST 100000
#define PER_MS 20

typedef struct {
    char name[24], previous[1025], level[12];
    uint64_t at;
    unsigned credit, repeats, dropped;
} Filter;

struct Ring {
    pthread_mutex_t lock;
    LogLine lines[IO_RING];
    Filter filters[SOURCES];
    uint64_t next, limit, bytes;
    int out;
    char path[PATH_MAX], old[PATH_MAX];
};

Ring *ring_create(const char *root, unsigned max_mib)
{
    Ring *r = calloc(1, sizeof(*r));
    if (!r) return NULL;
    r->out = -1; r->next = 1; r->limit = (uint64_t)max_mib * 1024 * 512;
    pthread_mutex_init(&r->lock, NULL);
    if (path_make(r->path,root,"logs/manager.log") || path_make(r->old,root,"logs/manager.log.1")) {
        ring_destroy(r); return NULL;
    }
    const char *paths[] = {r->path, r->old};
    for (size_t i = 0; i < sizeof(paths)/sizeof(*paths); ++i) {
        struct stat st;
        if (!lstat(paths[i], &st) && (!S_ISREG(st.st_mode) || (uint64_t)st.st_size > r->limit)) unlink(paths[i]);
        else if (!i && !stat(paths[i], &st)) r->bytes = (uint64_t)st.st_size;
    }
    return r;
}
void ring_destroy(Ring *r)
{
    if (!r) return;
    if (r->out >= 0) close(r->out);
    pthread_mutex_destroy(&r->lock);
    free(r);
}

static void persist(Ring *r, const char *source, const char *level, const char *text)
{
    char b[1200];
    int n = snprintf(b,sizeof(b),"[%" PRIu64 " ms] %s %s: %s\n",epoch_ms(),source,level,text);
    if (n < 0 || (size_t)n >= sizeof(b)) return;
    if (r->bytes + (unsigned)n > r->limit) {
        if (r->out >= 0) close(r->out);
        r->out = -1;
        if (rename(r->path,r->old) && errno != ENOENT) return;
        r->bytes = 0;
    }
    if (r->out < 0) r->out = open(r->path,O_WRONLY | O_APPEND | O_CREAT | O_NOFOLLOW | O_CLOEXEC,0600);
    if (r->out >= 0 && !fd_write(r->out,b,(size_t)n)) r->bytes += (unsigned)n;
}

static void store(Ring *r, const char *src, const char *level, const char *text)
{
    uint64_t seq = r->next++;
    LogLine *l = &r->lines[(seq-1) % IO_RING];
    l->seq = seq; l->ms = epoch_ms();
    snprintf(l->source,sizeof(l->source),"%s",src);
    snprintf(l->level,sizeof(l->level),"%s",level);
    strcpy(l->text,text);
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

void log_line(Ring *r, const char *source, const char *level, const char *text)
{
    char b[1025], src[24];
    clean(b,text);
    snprintf(src,sizeof(src),"%s",source);
    pthread_mutex_lock(&r->lock);
    persist(r,src,level,b);
    uint64_t now = mono_ms();
    Filter *f = &r->filters[SOURCES-1];
    for (size_t i = 0; i < SOURCES-1; ++i) {
        Filter *candidate = &r->filters[i];
        if (!candidate->name[0] || !strcmp(candidate->name,src)) { f = candidate; break; }
    }
    if (!f->name[0]) { strcpy(f->name, f == &r->filters[SOURCES-1] ? "other" : src); f->credit = BURST; f->at = now; }
    uint64_t credit = f->credit + (now - f->at) * PER_MS;
    f->at = now; f->credit = credit > BURST ? BURST : (unsigned)credit;
    if (!strcmp(b,f->previous) && !strcmp(level,f->level)) ++f->repeats;
    else if (f->credit < 1000) ++f->dropped;
    else {
        if (f->repeats || f->dropped) {
            char summary[100];
            snprintf(summary,sizeof(summary),"previous line repeated %u times; rate-limited %u lines",f->repeats,f->dropped);
            store(r,f->name,"info",summary);
            f->repeats = f->dropped = 0;
        }
        f->credit -= 1000;
        store(r,src,level,b);
        strcpy(f->previous,b); snprintf(f->level,sizeof(f->level),"%s",level);
    }
    pthread_mutex_unlock(&r->lock);
}

int ring_next(Ring *r, uint64_t *seq, LogLine *line)
{
    pthread_mutex_lock(&r->lock);
    uint64_t first = r->next > IO_RING ? r->next-IO_RING : 1;
    int result = 0;
    if (!*seq) *seq = first;
    if (*seq < first) { *seq = first; result = 2; }
    else if (*seq < r->next) { *line = r->lines[(*seq-1) % IO_RING]; ++*seq; result = 1; }
    pthread_mutex_unlock(&r->lock);
    return result;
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

static bool ingest(Ring *r, char *b, SwapFailure *swap)
{
    const char *source = "compositor", *text = b;
    char *prefix = strstr(b,"] ");
    if (b[0] == '[' && prefix) {
        char *end = strstr(prefix+2,": ");
        if (end) text = end+2;
    }
    if (strstr(text,"guest-console:")) source = "guest-console";
    else if (strstr(text,"guest-process:")) source = "guest-process";
    if (!strcmp(source,"compositor")) swap_failure(text,swap);
    log_line(r,source,"info",text);
    /* The compositor reports this only after successful guest BOOT. */
    const char *location = *text == '[' ? strstr(text,"] ") : NULL;
    if (location) text = location+2;
    return !strcmp(source,"compositor") && !strncmp(text,"session: guest booted (",sizeof("session: guest booted (")-1);
}

void log_follow(Manager *m, unsigned port, pid_t pid, SwapFailure *swap)
{
    int fd = -1;
    char line[1025], buf[4096];
    size_t used = 0;
    bool clipped = false;
    bool ready = false;
    uint64_t grace = mono_ms()+500;
    while (kill(pid,0) == 0 || mono_ms() < grace) {
        if (fd < 0) {
            fd = loop_connect(port,100);
            if (fd < 0) { poll(NULL,0,100); continue; }
        }
        struct pollfd p = {fd,POLLIN,0};
        if (poll(&p,1,200) <= 0) continue;
        ssize_t n = read(fd,buf,sizeof(buf));
        if (n <= 0) { close(fd); fd = -1; used = 0; clipped = false; poll(NULL,0,100); continue; }
        for (ssize_t i = 0; i < n; ++i) {
            if (buf[i] == '\n') {
                if (used && line[used-1] == '\r') --used;
                line[used] = 0;
                if (ingest(m->ring,line,swap) && !ready) {
                    pthread_mutex_lock(&m->lock);
                    if (m->phase == RUN_FRONTEND) m->phase = RUN_READY;
                    pthread_mutex_unlock(&m->lock);
                    ready = true;
                }
                used = 0; clipped = false;
            } else if (!clipped) {
                if (used == 1024) clipped = true;
                else line[used++] = buf[i] ? buf[i] : '?';
            }
        }
    }
    if (fd >= 0) close(fd);
}

static void *serve_log(void *context)
{
    Manager *m = context;
    int listener = http_listen("127.0.0.1",9641);
    if (listener < 0) return NULL;
    int viewers[4] = {-1,-1,-1,-1};
    uint64_t cursors[4] = {0};
    while (true) {
        pthread_mutex_lock(&m->lock);
        bool stop = m->exiting;
        pthread_mutex_unlock(&m->lock);
        if (stop) break;
        struct pollfd p = {listener,POLLIN,0};
        if (poll(&p,1,100) > 0) {
            int fd = accept(listener,NULL,NULL);
            size_t i;
            for (i = 0; i < 4 && viewers[i] >= 0; ++i) {}
            if (fd >= 0 && i < 4 && !fcntl(fd,F_SETFL,O_NONBLOCK)) { viewers[i] = fd; cursors[i] = 0; }
            else if (fd >= 0) close(fd);
        }
        for (size_t i = 0; i < 4; ++i) if (viewers[i] >= 0) {
            LogLine l;
            int n = ring_next(m->ring,&cursors[i],&l);
            if (n == 2) { close(viewers[i]); viewers[i] = -1; continue; }
            for (unsigned burst = 0; n == 1 && burst < IO_RING; ++burst) {
                char b[1200];
                int size = snprintf(b,sizeof(b),"[%" PRIu64 " ms] %s: %s\n",l.ms,l.source,l.text);
                if (write(viewers[i],b,(size_t)size) != size) { close(viewers[i]); viewers[i] = -1; break; }
                if (burst+1 < IO_RING) n = ring_next(m->ring,&cursors[i],&l);
            }
        }
    }
    for (size_t i = 0; i < 4; ++i) if (viewers[i] >= 0) close(viewers[i]);
    close(listener);
    return NULL;
}

void log_serve(Manager *m)
{
    pthread_t thread;
    if (!pthread_create(&thread,NULL,serve_log,m)) pthread_detach(thread);
}
