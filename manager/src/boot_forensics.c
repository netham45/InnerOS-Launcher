/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "boot_forensics.h"
#include "inneros.h"
#include "ps5_panicdump_fmt.h"
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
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

/* ---- panic dump in FCRAM ---------------------------------------------------------------------------------------------
 * The core writes a dump at FCRAM [0x1fa00000,+4 MiB) before a panic reset. Read with kernel_copyout only:
 * KVA(off) = *(u64*)(*(u64*)(TEXT+0x3c63420)+0x30) + off (fcram softc and its BAR mapping, Sony attach 0xc84600). Every read is
 * range-checked against the region; softc and BAR must be kernel pointers. The dump is never written: "consumed" lives in a file. */
#define FCRAM_CHUNK 0x4000u
#define FCRAM_FRAME 0x10000u
#define FCRAM_CONSUMED_KEEP 8u

static bool kernel_pointer(uint64_t v) { return (v >> 48) == 0xffff && !(v & 7); }

static int kernel_u64(const BootForensics *f, uint64_t address, uint64_t *value)
{
    return f->read_kernel(address,value,sizeof(*value),f->read_context);
}

/* Read region bytes [off, off+len) into out, only inside the dump region. */
static int fcram_read(const BootForensics *f, uint64_t bar, uint64_t off, void *out, size_t len)
{
    if (off > PDF_REGION_LEN || len > PDF_REGION_LEN-off) return -1;
    unsigned char *dst = out;
    for (size_t done = 0; done < len; ) {
        size_t n = len-done < FCRAM_CHUNK ? len-done : FCRAM_CHUNK;
        if (f->read_kernel(bar+PDF_REGION_OFF+off+done,dst+done,n,f->read_context)) return -1;
        done += n;
    }
    return 0;
}

typedef struct { uint64_t seq, tsc; uint32_t crc; } DumpId;

static bool consumed_has(const char *path, const DumpId *id)
{
    size_t n;
    char *text = path ? read_small(path,4096,&n) : NULL;
    if (!text) return false;
    bool found = false;
    for (char *line = strtok(text,"\n"); line && !found; line = strtok(NULL,"\n")) {
        unsigned long long seq, tsc;
        unsigned crc;
        found = sscanf(line,"%llu %llu %x",&seq,&tsc,&crc) == 3 && seq == id->seq && tsc == id->tsc && crc == id->crc;
    }
    free(text);
    return found;
}

static int consumed_add(const char *path, const DumpId *id)
{
    size_t n;
    char *old = read_small(path,4096,&n);
    char body[FCRAM_CONSUMED_KEEP*64+64];
    char lines[FCRAM_CONSUMED_KEEP][64];
    unsigned count = 0;
    for (char *line = old ? strtok(old,"\n") : NULL; line; line = strtok(NULL,"\n")) {
        unsigned long long seq, tsc;
        unsigned crc;
        if (sscanf(line,"%llu %llu %x",&seq,&tsc,&crc) != 3) continue;
        if (count == FCRAM_CONSUMED_KEEP-1) { memmove(lines,lines+1,sizeof(lines[0])*(count-1)); --count; }
        snprintf(lines[count++],sizeof(lines[0]),"%llu %llu %08x\n",seq,tsc,crc);
    }
    free(old);
    snprintf(lines[count++],sizeof(lines[0]),"%" PRIu64 " %" PRIu64 " %08x\n",id->seq,id->tsc,id->crc);
    size_t used = 0;
    for (unsigned i = 0; i < count; ++i) used += (size_t)snprintf(body+used,sizeof(body)-used,"%s",lines[i]);
    return atomic_write(path,body,used,0600);
}

static pthread_t fcram_thread;
static bool fcram_thread_started;

typedef struct {
    BootForensics f;
    unsigned char *dump;
    size_t length;
    DumpId id;
} Sender;

static bool send_all(int fd, const void *data, size_t n)
{
    const unsigned char *p = data;
    while (n) {
        ssize_t w = send(fd,p,n,MSG_NOSIGNAL);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        p += w; n -= (size_t)w;
    }
    return true;
}

static void *fcram_sender(void *argument)
{
    Sender *s = argument;
    const BootForensics *f = &s->f;
    int listener = socket(AF_INET,SOCK_STREAM,0), conn = -1;
    if (listener < 0) { say_error(f,"fcram-dump socket","tcp",errno); goto done; }
    int one = 1;
    setsockopt(listener,SOL_SOCKET,SO_REUSEADDR,&one,sizeof(one));
    struct sockaddr_in addr = {.sin_family = AF_INET,.sin_port = htons(f->fcram_port),.sin_addr.s_addr = htonl(INADDR_ANY)};
    socklen_t alen = sizeof(addr);
    if (bind(listener,(struct sockaddr *)&addr,sizeof(addr)) || listen(listener,1) ||
        getsockname(listener,(struct sockaddr *)&addr,&alen)) {
        say_error(f,"fcram-dump listen","tcp",errno);
        goto done;
    }
    say(f,false,"fcram-dump serving seq=%" PRIu64 " len=%zu on tcp port %u (receive-fcram.py --port %u)",s->id.seq,s->length,
        (unsigned)ntohs(addr.sin_port),(unsigned)ntohs(addr.sin_port));
    struct pollfd pfd = {.fd = listener,.events = POLLIN};
    int ready;
    do ready = poll(&pfd,1,(int)f->fcram_wait_ms); while (ready < 0 && errno == EINTR);
    if (ready <= 0) { say(f,false,"fcram-dump not received: no connection within %u ms; it stays unconsumed",f->fcram_wait_ms); goto done; }
    conn = accept(listener,NULL,NULL);
    if (conn < 0) { say_error(f,"fcram-dump accept","tcp",errno); goto done; }
    for (size_t at = 0; at < s->length; ) {
        size_t n = s->length-at < FCRAM_FRAME ? s->length-at : FCRAM_FRAME;
        uint32_t head = (uint32_t)n;
        unsigned char le[4] = {(unsigned char)head,(unsigned char)(head >> 8),(unsigned char)(head >> 16),(unsigned char)(head >> 24)};
        if (!send_all(conn,le,4) || !send_all(conn,s->dump+at,n)) { say_error(f,"fcram-dump send","tcp",errno); goto done; }
        at += n;
    }
    static const unsigned char end[4] = {0};
    if (!send_all(conn,end,4)) { say_error(f,"fcram-dump send","tcp",errno); goto done; }
    shutdown(conn,SHUT_WR);
    /* The receiver closes after the zero frame; only an observed close counts as received. */
    struct pollfd cfd = {.fd = conn,.events = POLLIN};
    bool closed = false;
    for (int waited = 0; waited < 10000 && !closed; ) {
        int r = poll(&cfd,1,500);
        if (r < 0 && errno == EINTR) continue;
        waited += 500;
        if (r > 0) { char c; ssize_t got = recv(conn,&c,1,0); closed = got == 0 || (got < 0 && errno != EINTR && errno != EAGAIN); }
    }
    if (!closed) { say(f,false,"fcram-dump sent seq=%" PRIu64 " but the receiver did not close; not marked consumed",s->id.seq); goto done; }
    if (!f->consumed_file || consumed_add(f->consumed_file,&s->id))
        say_error(f,"fcram-dump consumed marker",f->consumed_file ? f->consumed_file : "(none)",errno);
    else say(f,false,"fcram-dump received seq=%" PRIu64 " len=%zu: marked consumed in %s (FCRAM not modified)",s->id.seq,s->length,f->consumed_file);
done:
    if (conn >= 0) close(conn);
    if (listener >= 0) close(listener);
    free(s->dump);
    free(s);
    return NULL;
}

static const char *mode_name(uint32_t mode)
{
    return mode == PDF_MODE_PARK ? "park" : mode == PDF_MODE_IMMEDIATE ? "immediate" : mode == PDF_MODE_GRACEFUL ? "graceful" : "unknown";
}

static const char *check_name(int c)
{
    static const char *names[] = {"ok","empty","torn-state","header-crc","bad-length","data-crc","version","consumed"};
    return c >= 0 && c <= PDF_CHECK_CONSUMED ? names[c] : "?";
}

/* Offers the dump to one receiver from a thread of its own; frees it. */
static void fcram_offer(const BootForensics *f, unsigned char *dump, size_t length, DumpId id)
{
    Sender *s = calloc(1,sizeof(*s));
    if (!s) { free(dump); return; }
    s->f = *f; s->dump = dump; s->length = length; s->id = id;
    int rc = pthread_create(&fcram_thread,NULL,fcram_sender,s);
    if (rc) { say_error(f,"fcram-dump thread","pthread_create",rc); free(dump); free(s); return; }
    fcram_thread_started = true;
}

/* The console went off while the core wrote its dump, before the first header: the region's start is what there is, and it names the fault. */
static void fcram_cut_off(const BootForensics *f, uint64_t bar)
{
    unsigned char *dump = f->fcram_serve ? malloc(FCRAM_FRAME) : NULL;
    if (!dump) return;
    if (fcram_read(f,bar,0,dump,FCRAM_FRAME)) { free(dump); return; }
    DumpId id = {0,0,pdf_crc32_final(pdf_crc32_update(PDF_CRC_INIT,dump,FCRAM_FRAME))};
    if (consumed_has(f->consumed_file,&id)) free(dump);
    else fcram_offer(f,dump,FCRAM_FRAME,id);
}

/* The core leaves a mark at each start. That it is still there says that this memory outlives the way the console went off before this boot. */
static void mark_phase(const BootForensics *f, uint64_t bar)
{
    struct pdf_mark mark;
    if (fcram_read(f,bar,PDF_MARK_OFF,&mark,sizeof(mark))) { say(f,false,"fcram-mark read failed"); return; }
    if (mark.magic != PDF_MARK_MAGIC || mark.crc != pdf_crc32_final(pdf_crc32_update(PDF_CRC_INIT,&mark,offsetof(struct pdf_mark,crc))))
        say(f,false,"fcram-mark none");
    else say(f,false,"fcram-mark of the Linux start at t=%" PRIu64 " (tsc %" PRIu64 ") is still there",mark.wall,mark.tsc);
}

static void fcram_phase(const BootForensics *f)
{
    if (!f->read_kernel || !f->kernel_base) { say(f,false,"fcram-dump skipped: no kernel read"); return; }
    uint64_t softc = 0, bar = 0;
    if (kernel_u64(f,f->kernel_base+PDF_TEXT_SOFTC_OFF,&softc)) { say(f,false,"fcram-dump skipped: softc pointer read failed"); return; }
    if (!softc || !kernel_pointer(softc)) { say(f,false,"fcram-dump skipped: fcram softc is 0x%" PRIx64,softc); return; }
    if (kernel_u64(f,softc+PDF_SOFTC_BAR_OFF,&bar)) { say(f,false,"fcram-dump skipped: BAR pointer read failed"); return; }
    if (!bar || !kernel_pointer(bar)) { say(f,false,"fcram-dump skipped: BAR mapping is 0x%" PRIx64,bar); return; }
    mark_phase(f,bar);
    unsigned char header[PDF_HDR_BYTES];
    if (fcram_read(f,bar,0,header,sizeof(header))) { say(f,false,"fcram-dump header read failed"); return; }
    uint32_t state = pdf_ld32(header,PDF_OFF_STATE), total = pdf_ld32(header,PDF_OFF_TOTAL_LEN);
    bool magic = pdf_ld64(header,PDF_OFF_MAGIC) == PDF_MAGIC;
    if (!magic && state != PDF_STATE_WRITING) { say(f,false,"fcram-dump none (no LKDPDUMP magic)"); return; }
    if ((state != PDF_STATE_COMPLETE && state != PDF_STATE_CONSUMED) || total < PDF_HDR_BYTES || total > PDF_REGION_LEN ||
        pdf_ld32(header,PDF_OFF_VERSION) != PDF_VERSION) {
        say(f,false,"fcram-dump present but not usable: state=0x%08x total_len=%u version=%u seq=%" PRIu64 " (torn or foreign)",state,total,
            pdf_ld32(header,PDF_OFF_VERSION),pdf_ld64(header,PDF_OFF_SEQ));
        if (state == PDF_STATE_WRITING) fcram_cut_off(f,bar);
        return;
    }
    unsigned char *dump = malloc(total);
    if (!dump) { say_error(f,"fcram-dump buffer","malloc",errno); return; }
    memcpy(dump,header,sizeof(header));
    if (total > sizeof(header) && fcram_read(f,bar,sizeof(header),dump+sizeof(header),total-sizeof(header))) {
        say(f,false,"fcram-dump body read failed (len=%u)",total);
        free(dump);
        return;
    }
    int check = pdf_check(dump,total);
    DumpId id = {pdf_ld64(dump,PDF_OFF_SEQ),pdf_ld64(dump,PDF_OFF_TSC),pdf_ld32(dump,PDF_OFF_DATA_CRC)};
    if (check != PDF_CHECK_OK && check != PDF_CHECK_CONSUMED) {
        say(f,false,"fcram-dump rejected: check=%s seq=%" PRIu64 " total_len=%u",check_name(check),id.seq,total);
        free(dump);
        return;
    }
    /* stage 2 is not checksummed: it is the writer's progress after the dump was committed */
    const unsigned char *s2 = dump+PDF_OFF_S2;
    char sections[256] = "";
    size_t used = 0;
    uint32_t nsec = pdf_ld32(dump,PDF_OFF_NSEC);
    for (uint32_t i = 0; i < nsec && used < sizeof(sections)-24; ++i)
        used += (size_t)snprintf(sections+used,sizeof(sections)-used,"%s%u:%u",i ? "," : "",
                                 pdf_ld32(dump,PDF_OFF_SECTAB+16u*i),pdf_ld32(dump,PDF_OFF_SECTAB+16u*i+12u));
    bool consumed = check == PDF_CHECK_CONSUMED || consumed_has(f->consumed_file,&id);
    say(f,false,"fcram-dump seq=%" PRIu64 " tsc=%" PRIu64 " tsc_end=%" PRIu64 " mode=%s entry=%u flags=0x%x cpu=%u fw=0x%08x text_base=0x%" PRIx64
        " total_len=%u nsec=%u sections(type:len)=%s data_crc=0x%08x s2: updates=%u started=0x%x done=0x%x failed=0x%x fallback=%u icc_result=0x%x%s",
        id.seq,id.tsc,pdf_ld64(dump,PDF_OFF_TSC_END),mode_name(pdf_ld32(dump,PDF_OFF_MODE)),pdf_ld32(dump,PDF_OFF_ENTRY),
        pdf_ld32(dump,PDF_OFF_FLAGS),pdf_ld32(dump,0x40),pdf_ld32(dump,PDF_OFF_FW),pdf_ld64(dump,PDF_OFF_TEXT_BASE),total,nsec,sections,
        id.crc,pdf_ld32(s2,12),pdf_ld32(s2,0),pdf_ld32(s2,4),pdf_ld32(s2,8),pdf_ld32(s2,0x18),pdf_ld32(s2,0x20+4*PDF_S2_ICC),
        consumed ? " already-consumed" : "");
    if (consumed || !f->fcram_serve) { free(dump); return; }
    fcram_offer(f,dump,total,id);
}

void boot_forensics_join(void)
{
    if (fcram_thread_started) { pthread_join(fcram_thread,NULL); fcram_thread_started = false; }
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
    fcram_phase(f);
    coredump_phase(f);
    char body[64];
    if (snprintf(body,sizeof(body),"%s\n",f->boot_id) >= (int)sizeof(body) ||
        atomic_write(f->marker_file,body,strlen(body),0600))
        say_error(f,"boot-forensics marker write",f->marker_file,errno);
    return true;
}
