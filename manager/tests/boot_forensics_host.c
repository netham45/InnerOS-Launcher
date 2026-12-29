/* SPDX-License-Identifier: GPL-3.0-or-later */
/* boot_forensics.c: the SCEEVENT parser on the real log captured from a 10.60 console (fixtures/sceevent-1060.bin = the first
 * 0x9200 bytes of the copy at kernel-data 0x33a0200; the rest of the 512 KiB is zero), the "newer than last reported" selection,
 * wrap handling, and the once-per-boot driver with a fake device, kernel reader and coredump directory.
 * argv[1] = scratch directory, argv[2] = fixture path, optional argv[3] = kernel-10.60-data.bin to compare against in full. */
#include "boot_forensics.h"
#include "inneros.h"
#include "ps5_panicdump_fmt.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr,"FAIL %s (line %d)\n",#cond,__LINE__); ++failures; } } while (0)

typedef struct { SceEvent e[2048]; size_t n; } Events;
static void collect(void *context, const SceEvent *e) { Events *v = context; if (v->n < 2048) v->e[v->n++] = *e; }

static unsigned char *padded(const unsigned char *src, size_t n)
{
    unsigned char *image = calloc(1,SCEEVENT_READ_BYTES);
    memcpy(image,src,n);
    return image;
}

/* Synthetic log image: header, then `data` laid out as the kernel ring (wrapped: bytes [pos,size) are the oldest). */
static unsigned char *synth(const char *ring_bytes, size_t ring_len, uint64_t pos, bool wrapped)
{
    unsigned char *image = calloc(1,SCEEVENT_READ_BYTES);
    uint64_t magic = UINT64_C(0x544e455645454353), size = 0x7fc00;
    uint32_t flags = wrapped ? 0x11 : 1;
    memcpy(image,&magic,8); memcpy(image+8,&size,8); memcpy(image+0x10,&pos,8); memcpy(image+0x18,&flags,4);
    memcpy(image+SCEEVENT_HEADER,ring_bytes,ring_len);
    return image;
}

static void test_real_log(const char *fixture, const char *dump)
{
    FILE *f = fopen(fixture,"rb");
    if (!f) { perror(fixture); ++failures; return; }
    static unsigned char raw[0x9200];
    CHECK(fread(raw,1,sizeof(raw),f) == sizeof(raw));
    fclose(f);
    unsigned char *image = padded(raw,sizeof(raw));
    static Events events;
    SceReport r;
    CHECK(!sceevent_report(image,SCEEVENT_READ_BYTES,NULL,collect,&events,&r));
    /* The route report said 372 entries / 74 crashes; the log actually holds 980 entries and 73 KERNEL CRASH
     * (74 is the number of raw string matches in the dump, one of which is the kernel's own string literal at 0x42db58). */
    CHECK(r.total == 980);
    CHECK(r.crashes == 73);
    CHECK(r.garbage == 0 && !r.wrapped && !r.reset);
    CHECK(r.newest_crash.t == 1794347259u && r.newest_crash.fraction == 0);
    CHECK(!strcmp(r.newest_crash.text,"KERNEL CRASH"));
    CHECK(r.reported == SCEEVENT_FIRST_RUN_ENTRIES && events.n == SCEEVENT_FIRST_RUN_ENTRIES);
    CHECK(events.e[events.n-1].t == 1794347503u && !strcmp(events.e[events.n-1].text,"END NORMAL SHUTDOWN"));
    CHECK(r.mark.t == 1794347503u && r.mark.at_t == 1);
    /* Truncating the image to the header only is not a log; a bad magic is rejected. */
    unsigned char bad[SCEEVENT_HEADER] = {0};
    CHECK(sceevent_report(bad,sizeof(bad),NULL,collect,&events,&r) == -1 && errno == EINVAL);
    free(image);
    if (dump) {
        FILE *d = fopen(dump,"rb");
        if (!d) { perror(dump); ++failures; return; }
        unsigned char *whole = malloc(SCEEVENT_READ_BYTES);
        CHECK(!fseeko(d,0x26e0200,SEEK_SET) && fread(whole,1,SCEEVENT_READ_BYTES,d) == SCEEVENT_READ_BYTES);
        fclose(d);
        events.n = 0;
        CHECK(!sceevent_report(whole,SCEEVENT_READ_BYTES,NULL,collect,&events,&r));
        CHECK(r.total == 980 && r.crashes == 73);
        free(whole);
    }
}

static void test_newer_logic(void)
{
    const char *ring = "100.0000:0:a\n100.0000:0:b\n101.0000:0:c\n101.0000:0:d\n102.0000:3:e\n";
    unsigned char *image = synth(ring,strlen(ring),strlen(ring),false);
    static Events ev;
    SceReport r;
    /* first run: everything (fewer than 64) */
    ev.n = 0;
    CHECK(!sceevent_report(image,SCEEVENT_READ_BYTES,NULL,collect,&ev,&r));
    CHECK(ev.n == 5 && r.mark.t == 102 && r.mark.at_t == 1 && ev.e[4].level == 3);
    /* last = 101 with one of two same-second entries reported: only d and e are new */
    SceMark last = {101,1};
    ev.n = 0;
    CHECK(!sceevent_report(image,SCEEVENT_READ_BYTES,&last,collect,&ev,&r));
    CHECK(ev.n == 2 && !strcmp(ev.e[0].text,"d") && !strcmp(ev.e[1].text,"e"));
    /* everything reported: nothing new */
    last = (SceMark){102,1};
    ev.n = 0;
    CHECK(!sceevent_report(image,SCEEVENT_READ_BYTES,&last,collect,&ev,&r) && ev.n == 0 && r.reported == 0 && r.total == 5);
    /* last older than all: everything */
    last = (SceMark){50,0};
    ev.n = 0;
    CHECK(!sceevent_report(image,SCEEVENT_READ_BYTES,&last,collect,&ev,&r) && ev.n == 5);
    /* last newer than anything in the log (log reset): treated as first run */
    last = (SceMark){5000,0};
    ev.n = 0;
    CHECK(!sceevent_report(image,SCEEVENT_READ_BYTES,&last,collect,&ev,&r) && r.reset && ev.n == 5);
    free(image);
    /* a new entry in the same second as the last mark is still reported */
    const char *more = "100.0000:0:a\n100.0000:0:b\n101.0000:0:c\n101.0000:0:d\n102.0000:3:e\n102.0000:0:f\n";
    image = synth(more,strlen(more),strlen(more),false);
    last = (SceMark){102,1};
    ev.n = 0;
    CHECK(!sceevent_report(image,SCEEVENT_READ_BYTES,&last,collect,&ev,&r) && ev.n == 1 && !strcmp(ev.e[0].text,"f"));
    CHECK(r.mark.t == 102 && r.mark.at_t == 2);
    free(image);
    /* mark text round trip */
    char body[64];
    SceMark back = {0};
    CHECK(!sceevent_mark_format(&r.mark,body,sizeof(body)) && !strcmp(body,"102 2\n"));
    CHECK(!sceevent_mark_parse(body,&back) && back.t == 102 && back.at_t == 2);
    CHECK(sceevent_mark_parse("garbage",&back) == -1);
}

static void test_wrap_and_truncation(void)
{
    /* Wrapped ring of 40 bytes: writer position 12; the bytes [12,40) are the oldest, starting mid-entry ("0.0000:0:x\n" is a cut entry). */
    char ring[41];
    memset(ring,0,sizeof(ring));
    /* [0,12): newest "13.0000:0:n\n"; [12,40): "0.0000:0:x\n" + "11.0000:0:o\n" + "12.0000:0:p\n" = 11+12+... pad with NUL */
    memcpy(ring,"13.0000:0:n\n",12);
    const char *tail = "0:x\n11.0000:0:o\n12.0000:0:p\n";
    memcpy(ring+12,tail,strlen(tail));
    unsigned char *image = synth(ring,40,12,true);
    uint64_t size = 40;
    memcpy(image+8,&size,8);
    static Events ev;
    SceReport r;
    CHECK(!sceevent_report(image,SCEEVENT_READ_BYTES,NULL,collect,&ev,&r));
    /* the first fragment is dropped; the rest is in chronological order across the seam */
    CHECK(r.wrapped && ev.n == 3 && ev.e[0].t == 11 && ev.e[1].t == 12 && ev.e[2].t == 13);
    free(image);
    /* A 128-character entry is cut to 127 characters plus NUL, no newline, and the next entry follows directly. */
    char big[512], text[200];
    memset(text,'z',199); text[199] = 0;
    snprintf(big,sizeof(big),"%s","7.0000:0:");
    memcpy(big+9,text,118);
    big[9+118] = 0;
    strcpy(big+9+119,"8.0000:0:after\n");
    image = synth(big,9+119+15,9+119+15,false);
    ev.n = 0;
    CHECK(!sceevent_report(image,SCEEVENT_READ_BYTES,NULL,collect,&ev,&r));
    CHECK(ev.n == 2 && ev.e[0].t == 7 && strlen(ev.e[0].text) == 118 && ev.e[1].t == 8 && !strcmp(ev.e[1].text,"after"));
    free(image);
    /* garbage between entries is counted and skipped */
    const char *junk = "1.0000:0:a\nxyz\n2.0000:0:b\n";
    image = synth(junk,strlen(junk),strlen(junk),false);
    ev.n = 0;
    CHECK(!sceevent_report(image,SCEEVENT_READ_BYTES,NULL,collect,&ev,&r) && ev.n == 2 && r.garbage == 1);
    free(image);
}

typedef struct { char lines[200][512]; size_t n; unsigned bulk; } Lines;
static void line_emit(void *context, const char *line, bool bulk)
{
    Lines *l = context;
    if (l->n < 200) snprintf(l->lines[l->n++],512,"%s",line);
    if (bulk) ++l->bulk;
}
static bool has(const Lines *l, const char *needle)
{
    for (size_t i = 0; i < l->n; ++i) if (strstr(l->lines[i],needle)) return true;
    return false;
}

static int fake_kernel(uint64_t address, void *buffer, size_t size, void *context)
{
    (void)context;
    if (address == 0x1000u+KDATA_SHUTDOWN_CAUSE && size == 1) { *(uint8_t *)buffer = 0x5a; return 0; }
    if (address == 0x1000u+KDATA_FCRAM_DUMP_FLAG && size == 4) { uint32_t one = 1; memcpy(buffer,&one,4); return 0; }
    return -1;
}

static void write_file(const char *path, const void *data, size_t n)
{
    int fd = open(path,O_WRONLY|O_CREAT|O_TRUNC,0600);
    CHECK(fd >= 0 && write(fd,data,n) == (ssize_t)n);
    close(fd);
}

static void test_run(const char *dir, const char *fixture)
{
    char device[512], coredumps[512], state[512], marker[512], path[600];
    snprintf(device,sizeof(device),"%s/swapx1",dir);
    snprintf(coredumps,sizeof(coredumps),"%s/coredumps",dir);
    snprintf(state,sizeof(state),"%s/sceevent-last",dir);
    snprintf(marker,sizeof(marker),"%s/forensics-boot",dir);
    mkdir(coredumps,0700);
    snprintf(path,sizeof(path),"%s/systemcrash.prosperostate",coredumps);
    write_file(path,"12345",5);
    FILE *f = fopen(fixture,"rb");
    static unsigned char raw[0x9200];
    CHECK(f && fread(raw,1,sizeof(raw),f) == sizeof(raw));
    if (f) fclose(f);
    unsigned char *image = padded(raw,sizeof(raw));
    write_file(device,image,SCEEVENT_READ_BYTES);
    free(image);

    static Lines out;
    BootForensics bf = {.log_device = device,.coredump_dir = coredumps,.state_file = state,.marker_file = marker,
        .boot_id = "boot-1",.kernel_base = 0x1000,.read_kernel = fake_kernel,.emit = line_emit,.emit_context = &out};
    CHECK(boot_forensics_run(&bf));
    CHECK(out.bulk == 64);
    CHECK(has(&out,"sceevent t=1794347503.0000 text=END NORMAL SHUTDOWN"));
    CHECK(has(&out,"sceevent entries=980 reported=64"));
    CHECK(has(&out,"sceevent kernel-crash count=73 newest t=1794347259.0000 text=KERNEL CRASH"));
    CHECK(has(&out,"shutdown-cause=0x5a"));
    CHECK(has(&out,"fcram-dump-flag=0x00000001 set=1"));
    CHECK(has(&out,"coredump name=systemcrash.prosperostate size=5 mtime="));
    CHECK(has(&out,"coredumps dir=") && has(&out,"entries=1"));
    char *saved = NULL;
    FILE *s = fopen(state,"r");
    char body[64] = "";
    if (s) { saved = fgets(body,sizeof(body),s); fclose(s); }
    CHECK(saved && !strcmp(body,"1794347503 1\n"));
    /* same boot: nothing happens */
    size_t before = out.n;
    CHECK(!boot_forensics_run(&bf) && out.n == before);

    /* next boot with one more entry and an unreadable kernel reader and a missing coredump directory: still runs, logs errors */
    char more[] = "1794347600.0000:0:BEGIN SYSTEM RESUME\n";
    f = fopen(device,"r+b");
    CHECK(f && !fseek(f,SCEEVENT_HEADER+0x8e42,SEEK_SET) && fwrite(more,1,strlen(more),f) == strlen(more));
    uint64_t pos = 0x8e42+strlen(more);
    CHECK(f && !fseek(f,0x10,SEEK_SET) && fwrite(&pos,8,1,f) == 1);
    if (f) fclose(f);
    memset(&out,0,sizeof(out));
    bf.boot_id = "boot-2";
    bf.coredump_dir = "/nonexistent/sce_coredumps.0";
    bf.read_kernel = NULL;
    CHECK(boot_forensics_run(&bf));
    CHECK(out.bulk == 1 && has(&out,"sceevent t=1794347600.0000 text=BEGIN SYSTEM RESUME"));
    CHECK(has(&out,"sceevent entries=981 reported=1"));
    CHECK(has(&out,"coredumps opendir") && has(&out,"errno=2"));
    CHECK(has(&out,"shutdown-cause unavailable"));

    /* missing device: logs the errno, continues, and still sets the marker */
    memset(&out,0,sizeof(out));
    bf.boot_id = "boot-3";
    bf.log_device = "/nonexistent/swapx1";
    CHECK(boot_forensics_run(&bf));
    CHECK(has(&out,"sceevent open /nonexistent/swapx1 failed errno=2"));
    char *m = NULL;
    s = fopen(marker,"r");
    memset(body,0,sizeof(body));
    if (s) { m = fgets(body,sizeof(body),s); fclose(s); }
    CHECK(m && !strcmp(body,"boot-3\n"));
}

/* ---- FCRAM panic dump ---- */
#define FAKE_TEXT UINT64_C(0xffffffff91000000)
#define FAKE_SOFTC UINT64_C(0xffffffff9a000000)
#define FAKE_BAR UINT64_C(0xfffffe0010000000)

typedef struct {
    unsigned char *region; /* PDF_REGION_LEN bytes */
    uint64_t softc_value, bar_value;
    uint64_t lo, hi;       /* lowest/highest address read */
    unsigned bad_reads;    /* reads outside the allowed windows */
    unsigned region_reads; /* reads inside the FCRAM window */
} FakeKernel;

static void put32(unsigned char *b, size_t o, uint32_t v) { for (int i = 0; i < 4; ++i) b[o+i] = (unsigned char)(v >> (8*i)); }
static void put64(unsigned char *b, size_t o, uint64_t v) { put32(b,o,(uint32_t)v); put32(b,o+4,(uint32_t)(v >> 32)); }

/* Encoder from the format header: two sections, correct CRCs, state COMPLETE. */
static size_t build_dump(unsigned char *region, uint64_t seq, uint32_t state)
{
    memset(region,0,0x2000);
    size_t at = PDF_HDR_BYTES;
    struct { uint32_t type, len; } sec[2] = {{PDF_S_PANICTEXT,sizeof(struct pdf_panictext)},{PDF_S_REGS,sizeof(struct pdf_regs)}};
    for (unsigned i = 0; i < 2; ++i) {
        put32(region,PDF_OFF_SECTAB+16*i,sec[i].type);
        put32(region,PDF_OFF_SECTAB+16*i+8,(uint32_t)at);
        put32(region,PDF_OFF_SECTAB+16*i+12,sec[i].len);
        memset(region+at,(int)(0x40+i),sec[i].len);
        if (i == 0) strcpy((char *)region+at+16,"fake panic: ud2");
        at += sec[i].len;
    }
    put64(region,PDF_OFF_MAGIC,PDF_MAGIC);
    put32(region,PDF_OFF_VERSION,PDF_VERSION); put32(region,PDF_OFF_HDRSIZE,PDF_HDR_BYTES);
    put64(region,PDF_OFF_SEQ,seq); put64(region,PDF_OFF_TSC,123456789); put64(region,PDF_OFF_TEXT_BASE,FAKE_TEXT);
    put32(region,PDF_OFF_FW,0x10600006); put32(region,PDF_OFF_MODE,PDF_MODE_GRACEFUL);
    put32(region,PDF_OFF_TOTAL_LEN,(uint32_t)at); put32(region,PDF_OFF_NSEC,2); put32(region,PDF_OFF_ENTRY,PDF_ENTRY_VPANIC);
    put64(region,PDF_OFF_TSC_END,123999999);
    put32(region,PDF_OFF_DATA_CRC,pdf_crc32_final(pdf_crc32_update(PDF_CRC_INIT,region+PDF_HDR_BYTES,at-PDF_HDR_BYTES)));
    put32(region,PDF_OFF_STATE,state);
    put32(region,PDF_OFF_S2+0,0x3f); put32(region,PDF_OFF_S2+4,0x1f); put32(region,PDF_OFF_S2+12,9);
    uint32_t crc = pdf_crc32_update(PDF_CRC_INIT,region,PDF_OFF_HDR_CRC);
    crc = pdf_crc32_update(crc,region+PDF_OFF_SECTAB,PDF_HDR_BYTES-PDF_OFF_SECTAB);
    put32(region,PDF_OFF_HDR_CRC,pdf_crc32_final(crc));
    return at;
}

static int fake_fcram_read(uint64_t address, void *buffer, size_t size, void *context)
{
    FakeKernel *k = context;
    if (address < k->lo) k->lo = address;
    if (address+size > k->hi) k->hi = address+size;
    if (address == FAKE_TEXT+PDF_TEXT_SOFTC_OFF && size == 8) { memcpy(buffer,&k->softc_value,8); return 0; }
    if (address == FAKE_SOFTC+PDF_SOFTC_BAR_OFF && size == 8) { memcpy(buffer,&k->bar_value,8); return 0; }
    uint64_t start = FAKE_BAR+PDF_REGION_OFF;
    if (address == FAKE_TEXT+KDATA_SHUTDOWN_CAUSE || address == FAKE_TEXT+KDATA_FCRAM_DUMP_FLAG) { memset(buffer,0,size); return 0; }
    if (address >= start && address+size <= start+PDF_REGION_LEN) { ++k->region_reads; memcpy(buffer,k->region+(address-start),size); return 0; }
    ++k->bad_reads;
    return -1;
}

static pthread_mutex_t lines_lock = PTHREAD_MUTEX_INITIALIZER;
static void locked_emit(void *context, const char *line, bool bulk)
{
    pthread_mutex_lock(&lines_lock);
    line_emit(context,line,bulk);
    pthread_mutex_unlock(&lines_lock);
}

static const char *find_line(Lines *l, const char *needle)
{
    const char *r = NULL;
    pthread_mutex_lock(&lines_lock);
    for (size_t i = 0; i < l->n && !r; ++i) if (strstr(l->lines[i],needle)) r = l->lines[i];
    pthread_mutex_unlock(&lines_lock);
    return r;
}

typedef struct { int port; unsigned char *got; size_t length; bool ok; } Receiver;

static void *receive_dump(void *argument)
{
    Receiver *r = argument;
    int fd = socket(AF_INET,SOCK_STREAM,0);
    struct sockaddr_in a = {.sin_family = AF_INET,.sin_port = htons((uint16_t)r->port),.sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    if (connect(fd,(struct sockaddr *)&a,sizeof(a))) return NULL;
    for (;;) {
        unsigned char h[4];
        size_t have = 0;
        while (have < 4) { ssize_t n = recv(fd,h+have,4-have,0); if (n <= 0) goto out; have += (size_t)n; }
        uint32_t len = (uint32_t)h[0] | (uint32_t)h[1] << 8 | (uint32_t)h[2] << 16 | (uint32_t)h[3] << 24;
        if (!len) { r->ok = true; break; }
        if (len > 0x10000 || r->length+len > PDF_REGION_LEN) goto out;
        for (size_t got = 0; got < len; ) { ssize_t n = recv(fd,r->got+r->length+got,len-got,0); if (n <= 0) goto out; got += (size_t)n; }
        r->length += len;
    }
out:
    close(fd);
    return NULL;
}

static void test_fcram(const char *dir)
{
    char consumed[512], device[512], state[512], marker[512];
    snprintf(consumed,sizeof(consumed),"%s/fcram-consumed",dir);
    snprintf(device,sizeof(device),"%s/none",dir);
    snprintf(state,sizeof(state),"%s/fstate",dir);
    snprintf(marker,sizeof(marker),"%s/fmarker",dir);
    FakeKernel k = {.region = calloc(1,PDF_REGION_LEN),.softc_value = FAKE_SOFTC,.bar_value = FAKE_BAR,.lo = UINT64_MAX};
    size_t total = build_dump(k.region,7,PDF_STATE_COMPLETE);
    CHECK(pdf_check(k.region,PDF_REGION_LEN) == PDF_CHECK_OK);
    static Lines out;
    BootForensics bf = {.log_device = device,.coredump_dir = dir,.state_file = state,.marker_file = marker,.boot_id = "f-1",
        .kernel_base = FAKE_TEXT,.read_kernel = fake_fcram_read,.read_context = &k,.emit = locked_emit,.emit_context = &out,
        .consumed_file = consumed,.fcram_serve = true,.fcram_port = 0,.fcram_wait_ms = 10000};
    CHECK(boot_forensics_run(&bf));
    const char *summary = find_line(&out,"fcram-dump seq=7 tsc=123456789");
    CHECK(summary && strstr(summary,"mode=graceful") && strstr(summary,"entry=1") && strstr(summary,"total_len=") &&
          strstr(summary,"updates=9 started=0x3f done=0x1f failed=0x0"));
    const char *serving = find_line(&out,"fcram-dump serving seq=7");
    const char *p = serving ? strstr(serving,"tcp port ") : NULL;
    CHECK(p != NULL);
    if (p) {
        Receiver r = {.port = atoi(p+9),.got = calloc(1,PDF_REGION_LEN)};
        pthread_t t;
        pthread_create(&t,NULL,receive_dump,&r);
        pthread_join(t,NULL);
        boot_forensics_join();
        CHECK(r.ok && r.length == total && !memcmp(r.got,k.region,total));
        free(r.got);
    }
    CHECK(find_line(&out,"fcram-dump received seq=7"));
    char *saved = read_small(consumed,256,&(size_t){0});
    CHECK(saved && strstr(saved,"7 123456789 "));
    free(saved);
    /* every kernel read of the dump stayed inside softc/BAR words or the 4 MiB window */
    CHECK(k.bad_reads == 0);

    /* next boot: same dump, already consumed -> summary only, no sender */
    memset(&out,0,sizeof(out));
    bf.boot_id = "f-2";
    CHECK(boot_forensics_run(&bf));
    CHECK(find_line(&out,"already-consumed") && !find_line(&out,"serving"));

    /* a new dump with another seq is served again; a flipped data byte is rejected */
    memset(&out,0,sizeof(out));
    build_dump(k.region,8,PDF_STATE_COMPLETE);
    k.region[PDF_HDR_BYTES+3] ^= 1;
    bf.boot_id = "f-3";
    CHECK(boot_forensics_run(&bf));
    CHECK(find_line(&out,"fcram-dump rejected: check=data-crc seq=8") && !find_line(&out,"serving"));

    /* torn (WRITING) state, foreign (no magic), CONSUMED stamp */
    memset(&out,0,sizeof(out));
    build_dump(k.region,9,PDF_STATE_WRITING);
    bf.boot_id = "f-4";
    bf.fcram_wait_ms = 200;
    CHECK(boot_forensics_run(&bf));
    CHECK(find_line(&out,"present but not usable: state=0x54495257"));
    boot_forensics_join();

    /* the console went off before the first header: state WRITING, no magic yet.  The start of the region is handed over once. */
    memset(&out,0,sizeof(out));
    memset(k.region,0,PDF_OFF_STATE);
    bf.boot_id = "f-4b";
    bf.fcram_wait_ms = 10000;
    CHECK(boot_forensics_run(&bf));
    CHECK(find_line(&out,"present but not usable: state=0x54495257") && !find_line(&out,"fcram-dump none"));
    serving = find_line(&out,"fcram-dump serving seq=0 len=65536");
    p = serving ? strstr(serving,"tcp port ") : NULL;
    CHECK(p != NULL);
    if (p) {
        Receiver r = {.port = atoi(p+9),.got = calloc(1,PDF_REGION_LEN)};
        pthread_t t;
        pthread_create(&t,NULL,receive_dump,&r);
        pthread_join(t,NULL);
        boot_forensics_join();
        CHECK(r.ok && r.length == 0x10000 && !memcmp(r.got,k.region,0x10000));
        free(r.got);
    }
    memset(&out,0,sizeof(out));
    bf.boot_id = "f-4c";
    CHECK(boot_forensics_run(&bf));
    CHECK(find_line(&out,"present but not usable") && !find_line(&out,"serving"));
    memset(&out,0,sizeof(out));
    memset(k.region,0,0x400);
    bf.boot_id = "f-5";
    CHECK(boot_forensics_run(&bf));
    CHECK(find_line(&out,"fcram-dump none"));

    /* the mark of an earlier start: named when it is whole, not when a byte of it is lost */
    CHECK(find_line(&out,"fcram-mark none"));
    struct pdf_mark mark = {.magic = PDF_MARK_MAGIC,.wall = 1798528245,.tsc = 42};
    mark.crc = pdf_crc32_final(pdf_crc32_update(PDF_CRC_INIT,&mark,offsetof(struct pdf_mark,crc)));
    memcpy(k.region+PDF_REGION_LEN-0x20,&mark,sizeof(mark));
    memset(&out,0,sizeof(out));
    bf.boot_id = "f-5b";
    CHECK(boot_forensics_run(&bf));
    CHECK(find_line(&out,"fcram-mark of the Linux start at t=1798528245") && find_line(&out,"fcram-dump none"));
    k.region[PDF_REGION_LEN-0x20+8] ^= 1;
    memset(&out,0,sizeof(out));
    bf.boot_id = "f-5c";
    CHECK(boot_forensics_run(&bf));
    CHECK(find_line(&out,"fcram-mark none"));
    memset(&out,0,sizeof(out));
    build_dump(k.region,10,PDF_STATE_CONSUMED);
    bf.boot_id = "f-6";
    CHECK(boot_forensics_run(&bf));
    CHECK(find_line(&out,"fcram-dump seq=10") && find_line(&out,"already-consumed") && !find_line(&out,"serving"));

    /* softc / BAR sanity: zero or non-kernel pointers are refused before any region read */
    memset(&out,0,sizeof(out));
    k.softc_value = 0;
    bf.boot_id = "f-7";
    k.region_reads = 0;
    CHECK(boot_forensics_run(&bf));
    CHECK(find_line(&out,"fcram softc is 0x0") && k.region_reads == 0);
    memset(&out,0,sizeof(out));
    k.softc_value = FAKE_SOFTC; k.bar_value = 0;
    bf.boot_id = "f-8";
    CHECK(boot_forensics_run(&bf));
    CHECK(find_line(&out,"BAR mapping is 0x0"));

    /* nobody connects: not consumed, thread ends after the wait */
    memset(&out,0,sizeof(out));
    k.bar_value = FAKE_BAR;
    build_dump(k.region,11,PDF_STATE_COMPLETE);
    bf.boot_id = "f-9";
    bf.fcram_wait_ms = 200;
    CHECK(boot_forensics_run(&bf));
    boot_forensics_join();
    CHECK(find_line(&out,"no connection within 200 ms"));
    saved = read_small(consumed,256,&(size_t){0});
    CHECK(saved && !strstr(saved,"11 123456789"));
    free(saved);
    free(k.region);
}

int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr,"usage: %s scratch-dir fixture [kernel-data.bin]\n",argv[0]); return 2; }
    test_real_log(argv[2],argc > 3 ? argv[3] : NULL);
    test_newer_logic();
    test_wrap_and_truncation();
    test_run(argv[1],argv[2]);
    test_fcram(argv[1]);
    if (!failures) puts("boot forensics ok");
    return failures ? 1 : 0;
}
