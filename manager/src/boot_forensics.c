/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "boot_forensics.h"
#include "inneros.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define SCEEVENT_MAGIC UINT64_C(0x544e455645454353) /* "SCEEVENT" little endian */
#define MAX_COREDUMPS 256u

static uint64_t le64(const unsigned char *p) { uint64_t v; memcpy(&v,p,8); return v; }
static uint32_t le32(const unsigned char *p) { uint32_t v; memcpy(&v,p,4); return v; }

/* "<seconds>.<4 digits>:<level>:<text>"; false for anything else (partial or overwritten entries). */
static bool parse_entry(const unsigned char *s, size_t n, SceEvent *e)
{
    size_t i = 0;
    uint64_t t = 0, level = 0;
    size_t start = i;
    while (i < n && s[i] >= '0' && s[i] <= '9' && i-start < 19) t = t*10+(s[i++]-'0');
    if (i == start || i >= n || s[i] != '.') return false;
    ++i;
    if (n-i < 5) return false;
    unsigned fraction = 0;
    for (int k = 0; k < 4; ++k) {
        if (s[i] < '0' || s[i] > '9') return false;
        fraction = fraction*10+(s[i++]-'0');
    }
    if (s[i++] != ':') return false;
    start = i;
    while (i < n && s[i] >= '0' && s[i] <= '9' && i-start < 9) level = level*10+(s[i++]-'0');
    if (i == start || i >= n || s[i] != ':') return false;
    ++i;
    size_t text = n-i;
    if (text >= sizeof(e->text)) text = sizeof(e->text)-1;
    e->t = t; e->fraction = fraction; e->level = (unsigned)level;
    memcpy(e->text,s+i,text);
    e->text[text] = 0;
    return true;
}

typedef bool (*Visit)(void *context, const SceEvent *event);

/* Oldest first. `skip_first` drops the leading fragment of a wrapped ring, which the writer may have cut in half. */
static void walk(const unsigned char *lin, size_t n, bool skip_first, Visit visit, void *context, size_t *garbage)
{
    size_t at = 0;
    bool first = true;
    while (at < n) {
        size_t end = at;
        while (end < n && lin[end] != '\n' && lin[end] != 0) ++end;
        if (end > at) {
            SceEvent e;
            if (first && skip_first) { /* fragment */ }
            else if (parse_entry(lin+at,end-at,&e)) visit(context,&e);
            else if (garbage) ++*garbage;
            first = false;
        }
        at = end+1;
    }
}

typedef struct {
    size_t total, crashes;
    SceEvent newest_crash;
    uint64_t max_t;
    unsigned at_max;
} Count;

static bool count_visit(void *context, const SceEvent *e)
{
    Count *c = context;
    ++c->total;
    if (strstr(e->text,SCEEVENT_CRASH_TEXT)) { ++c->crashes; c->newest_crash = *e; }
    if (c->total == 1 || e->t > c->max_t) { c->max_t = e->t; c->at_max = 1; }
    else if (e->t == c->max_t) ++c->at_max;
    return true;
}

typedef struct {
    const SceMark *last;
    size_t index, first_emit, reported, at_last;
    SceEmit emit;
    void *context;
} Emit;

static bool emit_visit(void *context, const SceEvent *e)
{
    Emit *m = context;
    bool fresh;
    if (!m->last) fresh = m->index >= m->first_emit;
    else if (e->t > m->last->t) fresh = true;
    else if (e->t == m->last->t) fresh = ++m->at_last > m->last->at_t;
    else fresh = false;
    ++m->index;
    if (fresh) { ++m->reported; m->emit(m->context,e); }
    return true;
}

int sceevent_report(const unsigned char *image, size_t size, const SceMark *last, SceEmit emit, void *context,
                    SceReport *report)
{
    *report = (SceReport){0};
    if (size < SCEEVENT_HEADER || le64(image) != SCEEVENT_MAGIC) { errno = EINVAL; return -1; }
    uint64_t data = le64(image+8), pos = le64(image+0x10);
    if (!data || data > size-SCEEVENT_HEADER || pos > data) { errno = EINVAL; return -1; }
    bool wrapped = (le32(image+0x18) & SCEEVENT_WRAPPED) != 0;
    const unsigned char *ring = image+SCEEVENT_HEADER;
    size_t length = wrapped ? (size_t)data : (size_t)pos;
    unsigned char *lin = malloc(length ? length : 1);
    if (!lin) return -1;
    if (wrapped) {
        memcpy(lin,ring+pos,(size_t)(data-pos));
        memcpy(lin+(data-pos),ring,(size_t)pos);
    } else memcpy(lin,ring,length);
    bool skip_first = wrapped && pos != 0;
    Count c = {0};
    walk(lin,length,skip_first,count_visit,&c,&report->garbage);
    report->wrapped = wrapped;
    report->total = c.total;
    report->crashes = c.crashes;
    report->newest_crash = c.newest_crash;
    report->mark = (SceMark){c.total ? c.max_t : 0, c.total ? c.at_max : 0};
    if (last && c.total && last->t > c.max_t) { last = NULL; report->reset = true; }
    Emit m = {.last = last,.first_emit = c.total > SCEEVENT_FIRST_RUN_ENTRIES ? c.total-SCEEVENT_FIRST_RUN_ENTRIES : 0,
              .emit = emit,.context = context};
    walk(lin,length,skip_first,emit_visit,&m,NULL);
    report->reported = m.reported;
    free(lin);
    return 0;
}

int sceevent_mark_format(const SceMark *mark, char *out, size_t size)
{
    int n = snprintf(out,size,"%" PRIu64 " %u\n",mark->t,mark->at_t);
    return n > 0 && (size_t)n < size ? 0 : -1;
}

int sceevent_mark_parse(const char *text, SceMark *mark)
{
    unsigned long long t;
    unsigned at;
    char end = 0;
    int n = sscanf(text,"%llu %u%c",&t,&at,&end);
    if (n < 2 || (n == 3 && end != '\n')) return -1;
    mark->t = t; mark->at_t = at;
    return 0;
}

static void say(const BootForensics *f, bool bulk, const char *fmt, ...) __attribute__((format(printf,3,4)));
static void say(const BootForensics *f, bool bulk, const char *fmt, ...)
{
    char line[512];
    va_list ap;
    va_start(ap,fmt);
    vsnprintf(line,sizeof(line),fmt,ap);
    va_end(ap);
    f->emit(f->emit_context,line,bulk);
}

static void say_error(const BootForensics *f, const char *what, const char *path, int error)
{
    say(f,false,"%s %s failed errno=%d (%s)",what,path,error,strerror(error));
}

typedef struct { const BootForensics *f; } Print;

static void print_event(void *context, const SceEvent *e)
{
    const BootForensics *f = ((Print *)context)->f;
    if (e->level) say(f,true,"sceevent t=%" PRIu64 ".%04u level=%u text=%s",e->t,e->fraction,e->level,e->text);
    else say(f,true,"sceevent t=%" PRIu64 ".%04u text=%s",e->t,e->fraction,e->text);
}

/* One bounded read, O_RDONLY only. */
static unsigned char *read_log(const BootForensics *f, size_t *got)
{
    int fd = open(f->log_device,O_RDONLY|O_CLOEXEC);
    if (fd < 0) { say_error(f,"sceevent open",f->log_device,errno); return NULL; }
    unsigned char *image = malloc(SCEEVENT_READ_BYTES);
    if (!image) { say_error(f,"sceevent buffer",f->log_device,errno); close(fd); return NULL; }
    size_t have = 0;
    while (have < SCEEVENT_READ_BYTES) {
        ssize_t n = pread(fd,image+have,SCEEVENT_READ_BYTES-have,(off_t)have);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { say_error(f,"sceevent read",f->log_device,errno); free(image); close(fd); return NULL; }
        if (!n) break;
        have += (size_t)n;
    }
    close(fd);
    *got = have;
    return image;
}

static void sceevent_phase(const BootForensics *f)
{
    size_t got = 0;
    unsigned char *image = read_log(f,&got);
    if (!image) return;
    SceMark last = {0};
    bool have_last = false;
    size_t n;
    char *state = read_small(f->state_file,64,&n);
    if (state) {
        have_last = !sceevent_mark_parse(state,&last);
        if (!have_last) say(f,false,"sceevent state file %s is unreadable; treating as first run",f->state_file);
        free(state);
    } else if (errno != ENOENT) say_error(f,"sceevent state read",f->state_file,errno);
    Print print = {f};
    SceReport r;
    if (sceevent_report(image,got,have_last ? &last : NULL,print_event,&print,&r)) {
        say(f,false,"sceevent log invalid (read %zu bytes): bad header",got);
        free(image);
        return;
    }
    free(image);
    say(f,false,"sceevent entries=%zu reported=%zu garbage=%zu wrapped=%d%s",r.total,r.reported,r.garbage,r.wrapped,
        r.reset ? " reset=1 (state was newer than the log)" : "");
    if (r.crashes) say(f,false,"sceevent kernel-crash count=%zu newest t=%" PRIu64 ".%04u text=%s",r.crashes,
                       r.newest_crash.t,r.newest_crash.fraction,r.newest_crash.text);
    else say(f,false,"sceevent kernel-crash count=0");
    if (r.total && (!have_last || r.reset || r.mark.t != last.t || r.mark.at_t != last.at_t)) {
        char body[64];
        if (sceevent_mark_format(&r.mark,body,sizeof(body)) || atomic_write(f->state_file,body,strlen(body),0600))
            say_error(f,"sceevent state write",f->state_file,errno);
    }
}

static void kernel_phase(const BootForensics *f)
{
    if (!f->read_kernel || !f->kernel_base) { say(f,false,"shutdown-cause unavailable: no kernel read"); return; }
    uint8_t cause;
    uint32_t flag;
    if (f->read_kernel(f->kernel_base+KDATA_SHUTDOWN_CAUSE,&cause,sizeof(cause),f->read_context))
        say(f,false,"shutdown-cause read failed");
    /* 0x826600 only copies ICC (4,0) reply+0x15 here and nothing in the kernel compares it with a constant. */
    else say(f,false,"shutdown-cause=0x%02x name=unmapped (kernel passes the byte through; no value table)",cause);
    if (f->read_kernel(f->kernel_base+KDATA_FCRAM_DUMP_FLAG,&flag,sizeof(flag),f->read_context))
        say(f,false,"fcram-dump-flag read failed");
    else say(f,false,"fcram-dump-flag=0x%08x set=%d",flag,flag != 0);
}

static void coredump_phase(const BootForensics *f)
{
    DIR *dir = opendir(f->coredump_dir);
    if (!dir) { say_error(f,"coredumps opendir",f->coredump_dir,errno); return; }
    unsigned count = 0;
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        if (!strcmp(entry->d_name,".") || !strcmp(entry->d_name,"..")) continue;
        if (++count > MAX_COREDUMPS) continue;
        char path[PATH_MAX];
        struct stat st;
        if (snprintf(path,sizeof(path),"%s/%s",f->coredump_dir,entry->d_name) >= (int)sizeof(path) || lstat(path,&st))
            say(f,false,"coredump name=%s stat failed errno=%d",entry->d_name,errno);
        else say(f,false,"coredump name=%s size=%lld mtime=%lld",entry->d_name,(long long)st.st_size,(long long)st.st_mtime);
    }
    closedir(dir);
    say(f,false,"coredumps dir=%s entries=%u%s",f->coredump_dir,count,count > MAX_COREDUMPS ? " (list truncated)" : "");
}

bool boot_forensics_run(const BootForensics *f)
{
    size_t n;
    char *marker = read_small(f->marker_file,64,&n);
    if (marker) {
        size_t id = strlen(f->boot_id);
        bool done = n >= id && !memcmp(marker,f->boot_id,id) && (n == id || marker[id] == '\n');
        free(marker);
        if (done) return false;
    }
    say(f,false,"boot-forensics boot=%s",f->boot_id);
    sceevent_phase(f);
    kernel_phase(f);
    coredump_phase(f);
    char body[64];
    if (snprintf(body,sizeof(body),"%s\n",f->boot_id) >= (int)sizeof(body) ||
        atomic_write(f->marker_file,body,strlen(body),0600))
        say_error(f,"boot-forensics marker write",f->marker_file,errno);
    return true;
}
