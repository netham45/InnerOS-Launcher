/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "prealloc.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#define SIDE_HDR 64u
#define SIDE_REC 48u
#define SIDE_VERSION 1u
#define SIDE_COMPLETE 1u
#define SIDE_MAX_PARTS ((PA_BLOCK - SIDE_HDR) / SIDE_REC)
#define SIDE_LIMIT (UINT64_C(256) << 20)
#define HOLE UINT64_C(0xffffffffffff0000)

static int real_ioctl(int fd, unsigned long request, void *arg) { return ioctl(fd,request,arg); }
int (*prealloc_ioctl)(int fd, unsigned long request, void *arg) = real_ioctl;

struct alloc_arg { uint64_t off, len, rsv[2]; };
struct query_arg { uint64_t cap, skip, rsv, n_after_skip, total, rsv2, ptr; };
struct extent { uint64_t length, phys, logical, zero; };

static void say(Ring *ring, const char *fmt, ...) __attribute__((format(printf,2,3)));
static void say(Ring *ring, const char *fmt, ...)
{
    char text[400];
    va_list ap;
    va_start(ap,fmt);
    vsnprintf(text,sizeof(text),fmt,ap);
    va_end(ap);
    if (ring) log_line(ring,"manager","info",text);
}

int prealloc_probe(const char *dir)
{
    char path[PATH_MAX];
    if (path_make(path,dir,".prealloc-probe")) return errno;
    int fd = open(path,O_RDWR | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC,0600);
    if (fd < 0) return errno;
    unsigned char arg[16] = {0};
    int rc = prealloc_ioctl(fd,PA_IOC_PRIV,arg), err = rc ? errno : 0;
    close(fd);
    unlink(path);
    return err;
}

int prealloc_range(int fd, uint64_t size, PaStats *st)
{
    if (size % PA_BLOCK || size > INT64_MAX) { errno = EINVAL; return -1; }
    for (uint64_t off = 0; off < size;) {
        uint64_t len = size-off > PA_CHUNK ? PA_CHUNK : size-off;
        struct alloc_arg a = {off,len,{0,0}};
        int rc;
        do rc = prealloc_ioctl(fd,PA_IOC_ALLOC,&a); while (rc && errno == EINTR);
        if (rc) return -1;
        if (st) { st->calls++; st->bytes += len; }
        off += len;
    }
    return 0;
}

size_t pa_words(uint64_t size)
{
    uint64_t blocks = (size+PA_BLOCK-1)/PA_BLOCK;
    return (size_t)((blocks+31)/32);
}

int prealloc_extents(int fd, uint64_t size, uint64_t *words, uint64_t *mapped)
{
    uint64_t blocks = (size+PA_BLOCK-1)/PA_BLOCK, cap = 4096, count = 0;
    for (unsigned tries = 0; tries < 4; ++tries) {
        struct extent *r = calloc(cap,sizeof(*r));
        if (!r) return -1;
        struct query_arg q = {cap,0,0,0,0,0,(uint64_t)(uintptr_t)r};
        if (prealloc_ioctl(fd,PA_IOC_QUERY,&q)) { int err = errno; free(r); errno = err; return -1; }
        if (q.total > cap) { cap = q.total+16; free(r); continue; }
        for (uint64_t i = 0; i < q.total; ++i) {
            if (r[i].phys == HOLE) continue;
            uint64_t first = r[i].logical/PA_BLOCK, end = (r[i].logical+r[i].length+PA_BLOCK-1)/PA_BLOCK;
            if (end > blocks) end = blocks;
            for (uint64_t b = first; b < end; ++b) {
                words[b/32] |= UINT64_C(1) << ((b%32)*2);
                ++count;
            }
        }
        free(r);
        if (mapped) *mapped = count;
        return 0;
    }
    errno = E2BIG;
    return -1;
}

static uint32_t crc32(const uint8_t *p, size_t n, size_t skip_lo, size_t skip_hi)
{
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < n; ++i) {
        crc ^= i >= skip_lo && i < skip_hi ? 0u : p[i];
        for (int k = 0; k < 8; ++k) crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

static void put32(uint8_t *p, uint32_t v) { memcpy(p,&v,4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p,&v,8); }
static uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v,p,4); return v; }
static uint64_t get64(const uint8_t *p) { uint64_t v; memcpy(&v,p,8); return v; }

/* woff of each part and the file size */
static uint64_t layout(const PaPart *parts, size_t n, uint64_t *woff)
{
    uint64_t off = PA_BLOCK;
    for (size_t i = 0; i < n; ++i) {
        if (woff) woff[i] = off;
        off += (uint64_t)pa_words(parts[i].size)*8;
    }
    return (off+PA_BLOCK-1)/PA_BLOCK*PA_BLOCK;
}

uint64_t pa_side_bytes(const PaPart *parts, size_t n) { return layout(parts,n,NULL); }

uint8_t *pa_side_image(const PaPart *parts, size_t n, uint64_t *const *words, const unsigned char *complete, uint64_t *bytes)
{
    if (!n || n > SIDE_MAX_PARTS) { errno = EINVAL; return NULL; }
    uint64_t *woff = malloc(n*sizeof(*woff));
    if (!woff) return NULL;
    uint64_t total = layout(parts,n,woff);
    uint8_t *img = total <= SIDE_LIMIT ? calloc(1,(size_t)total) : NULL;
    if (!img) { free(woff); if (total > SIDE_LIMIT) errno = EFBIG; return NULL; }
    uint32_t hdr_len = SIDE_HDR+SIDE_REC*(uint32_t)n;
    memcpy(img,"INOSWRT1",8);
    put32(img+8,SIDE_VERSION);
    put32(img+16,(uint32_t)n);
    put32(img+20,(uint32_t)PA_BLOCK);
    put64(img+24,total);
    put32(img+32,hdr_len);
    for (size_t i = 0; i < n; ++i) {
        struct stat st;
        if (stat(parts[i].path,&st)) { int err = errno; free(img); free(woff); errno = err; return NULL; }
        uint8_t *rec = img+SIDE_HDR+SIDE_REC*i;
        put64(rec,(uint64_t)st.st_ino);
        put64(rec+8,parts[i].size);
        put64(rec+16,(parts[i].size+PA_BLOCK-1)/PA_BLOCK);
        put64(rec+24,woff[i]);
        put32(rec+32,complete && complete[i] ? SIDE_COMPLETE : 0);
        if (words && words[i]) memcpy(img+woff[i],words[i],pa_words(parts[i].size)*8);
    }
    put32(img+12,crc32(img,hdr_len,12,16));
    free(woff);
    *bytes = total;
    return img;
}

int prealloc_side_remove(const char *side_path)
{
    char tmp[PATH_MAX];
    int rc = 0;
    if (snprintf(tmp,sizeof(tmp),"%s.new",side_path) >= (int)sizeof(tmp)) { errno = ENAMETOOLONG; return -1; }
    if (unlink(side_path) && errno != ENOENT) rc = -1;
    if (unlink(tmp) && errno != ENOENT) rc = -1;
    return rc;
}

int pa_side_write(const char *path, const PaPart *parts, size_t n, uint64_t *const *words, const unsigned char *complete)
{
    uint64_t bytes;
    uint8_t *img = pa_side_image(parts,n,words,complete,&bytes);
    if (!img) return -1;
    int rc = atomic_write(path,img,(size_t)bytes,0600), err = errno;
    free(img);
    errno = err;
    return rc;
}

PaSide pa_side_check(const char *path, const PaPart *parts, size_t n, unsigned char *complete, uint64_t **words)
{
    int fd = open(path,O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT ? PA_SIDE_ABSENT : PA_SIDE_BAD;
    struct stat st;
    uint64_t *woff = NULL;
    uint8_t *img = NULL;
    PaSide result = PA_SIDE_BAD;
    if (fstat(fd,&st) || !S_ISREG(st.st_mode) || (uint64_t)st.st_size < PA_BLOCK || (uint64_t)st.st_size > SIDE_LIMIT || !n || n > SIDE_MAX_PARTS) goto done;
    img = malloc((size_t)st.st_size);
    woff = malloc(n*sizeof(*woff));
    if (!img || !woff || fd_read(fd,img,(size_t)st.st_size)) goto done;
    uint32_t hdr_len = get32(img+32);
    if (memcmp(img,"INOSWRT1",8) || get32(img+8) != SIDE_VERSION || get32(img+20) != PA_BLOCK || hdr_len > PA_BLOCK ||
        hdr_len < SIDE_HDR || (hdr_len-SIDE_HDR) % SIDE_REC || crc32(img,hdr_len,12,16) != get32(img+12) ||
        get64(img+24) != (uint64_t)st.st_size) goto done;
    /* well formed from here: a mismatch with the part files means the sidecar describes something else */
    result = PA_SIDE_STALE;
    if (get32(img+16) != n || hdr_len != SIDE_HDR+SIDE_REC*n || (uint64_t)st.st_size != layout(parts,n,woff)) goto done;
    for (size_t i = 0; i < n; ++i) {
        struct stat ps;
        const uint8_t *rec = img+SIDE_HDR+SIDE_REC*i;
        if (stat(parts[i].path,&ps) || get64(rec) != (uint64_t)ps.st_ino || get64(rec+8) != parts[i].size ||
            get64(rec+16) != (parts[i].size+PA_BLOCK-1)/PA_BLOCK || get64(rec+24) != woff[i]) goto done;
    }
    if (words) {
        for (size_t i = 0; i < n; ++i) words[i] = NULL;
        for (size_t i = 0; i < n; ++i) {
            words[i] = malloc(pa_words(parts[i].size)*8);
            if (!words[i]) {
                for (size_t k = 0; k < i; ++k) { free(words[k]); words[k] = NULL; }
                result = PA_SIDE_BAD; goto done;
            }
            memcpy(words[i],img+woff[i],pa_words(parts[i].size)*8);
        }
    }
    if (complete)
        for (size_t i = 0; i < n; ++i) complete[i] = (get32(img+SIDE_HDR+SIDE_REC*i+32) & SIDE_COMPLETE) != 0;
    result = PA_SIDE_OK;
done:
    free(img); free(woff);
    close(fd);
    return result;
}

static int open_part(const PaPart *p)
{
    return open(p->path,O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
}

static void report(Ring *ring, const char *name, const PaPart *parts, size_t n, uint64_t began, const PaStats *st)
{
    uint64_t total = 0;
    for (size_t i = 0; i < n; ++i) total += parts[i].size;
    say(ring,"prealloc disk=%s gib=%" PRIu64 " ms=%" PRIu64 " calls=%" PRIu64,name,total/IO_GIB,mono_ms()-began,st->calls);
}

int prealloc_new(Ring *ring, const char *name, const char *side_path, const PaPart *parts, size_t n)
{
    uint64_t began = mono_ms();
    PaStats st = {0};
    unsigned char *complete = malloc(n);
    if (!complete) return -1;
    memset(complete,1,n);
    int rc = 0;
    for (size_t i = 0; !rc && i < n; ++i) {
        int fd = open_part(&parts[i]);
        if (fd < 0) { rc = -1; break; }
        rc = prealloc_range(fd,parts[i].size,&st);
        int err = errno;
        close(fd);
        errno = err;
    }
    int err = errno;
    if (!rc) rc = pa_side_write(side_path,parts,n,NULL,complete), err = errno;
    free(complete);
    if (!rc) report(ring,name,parts,n,began,&st);
    errno = err;
    return rc;
}

int prealloc_existing(Ring *ring, const char *name, const char *side_path, const PaPart *parts, size_t n)
{
    uint64_t began = mono_ms();
    PaStats st = {0};
    uint64_t **words = calloc(n,sizeof(*words));
    unsigned char *complete = calloc(n,1);
    int *fds = malloc(n*sizeof(*fds));
    int rc = -1, err = ENOMEM;
    size_t opened = 0;
    if (!words || !complete || !fds) goto done;
    for (; opened < n; ++opened) {
        fds[opened] = open_part(&parts[opened]);
        if (fds[opened] < 0) { err = errno; goto done; }
    }
    PaSide have = pa_side_check(side_path,parts,n,complete,words);
    if (have != PA_SIDE_OK) {
        /* No sidecar we can trust: everything BFS maps was written by an earlier core (or never written, which the core finds out by the read error). */
        for (size_t i = 0; i < n; ++i) {
            free(words[i]);
            words[i] = calloc(pa_words(parts[i].size),8);
            if (!words[i]) goto done;
            complete[i] = 0;
            if (prealloc_extents(fds[i],parts[i].size,words[i],NULL)) { err = errno; goto done; }
        }
        say(ring,"prealloc disk=%s sidecar %s: seeded WRITTEN from the extent query",name,have == PA_SIDE_ABSENT ? "absent" : "invalid");
    }
    /* The sidecar is durable before the first block is allocated. */
    if (pa_side_write(side_path,parts,n,words,complete)) { err = errno; goto done; }
    for (size_t i = 0; i < n; ++i) {
        if (prealloc_range(fds[i],parts[i].size,&st)) { err = errno; goto done; }
        uint64_t *seen = calloc(pa_words(parts[i].size),8), mapped = 0;
        if (!seen) goto done;
        int q = prealloc_extents(fds[i],parts[i].size,seen,&mapped);
        err = errno;
        free(seen);
        if (q) goto done;
        complete[i] = mapped == (parts[i].size+PA_BLOCK-1)/PA_BLOCK;
    }
    if (pa_side_write(side_path,parts,n,words,complete)) { err = errno; goto done; }
    rc = 0; err = 0;
    report(ring,name,parts,n,began,&st);
done:
    for (size_t i = 0; i < opened; ++i) close(fds[i]);
    if (words) for (size_t i = 0; i < n; ++i) free(words[i]);
    free(words); free(complete); free(fds);
    errno = err;
    return rc;
}

bool prealloc_enabled(const Manager *m)
{
    return m->cfg.prealloc && m->prealloc_priv && m->written_ok;
}

int pa_list_add(PaList *l, const char *path, uint64_t size)
{
    PaPart *grown = realloc(l->part,(l->n+1)*sizeof(*grown));
    if (!grown) return -1;
    l->part = grown;
    char *copy = strdup(path);
    if (!copy) return -1;
    l->part[l->n++] = (PaPart){copy,size};
    return 0;
}

void pa_list_free(PaList *l)
{
    for (size_t i = 0; i < l->n; ++i) free((char *)l->part[i].path);
    free(l->part);
    *l = (PaList){0};
}
