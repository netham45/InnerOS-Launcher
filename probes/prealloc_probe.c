/* prealloc_probe.c v2 - console probe for BFS preallocation on PS5 10.60 /user (BFS ioctls found in kernel_1060.bin).  Plain POSIX, builds on FreeBSD/PS5 SDK and Linux.
 *
 *   probe DIR priv                     priv probe: ioctl 0x801066a3 (returns priv_check(0x2ab), no side effects) -> 0 or errno
 *   probe DIR matrix                   hole-write cost vs blocks/call; ioctl alloc of 1 GiB; read-back of an allocated block (EIO/135 expected); overwrite cost vs blocks/call
 *   probe DIR scale [-w 1,2,4,7] [-g GIB per file] [-c MIB,MIB,..] [-r REPS]
 *                                      ioctl-only (no data) time: per call and per GiB, for chunk sizes and parallel writers on separate files; frees the space after each cell
 *   probe DIR extent [-g GIB] [-f MIB] extent query 0xc03866a7 on (a) a sparse file, (b) the same file after ioctl alloc, (c) a file with -f MIB of alternating 64 KiB mapped/hole blocks
 *   probe DIR fill  [-w W] [-g GIB] [-k MIB] [-m hole|ioctl] [-s none|call|thread] [-c CHUNK_MIB]   allocation (+ zero fill) of W files
 *   probe DIR verify [-w W]            read every block: EIO count, nonzero count, st_blocks
 *   probe DIR clean [-w W]             unlink pp-*.img
 *   -E : emulate on a non-BFS host (alloc = posix_fallocate, extent = SEEK_DATA/SEEK_HOLE) to smoke-test the harness
 *   -X MAXGIB : refuse to allocate more than this (default: free space - 100 GiB, /1.5)
 *
 * ioctl 0x802066be  IOW 0x20 'f' 0xbe   struct { u64 off, len, rsv[2]; }  64 KiB aligned, fd open for write, priv 0x2ab.
 *      Allocates (un-reserves) the HOLES of [off,off+len); L1 maps, inode and the free bitmap are persisted before it returns; writes NO data (read -> 0x87 until written).
 * ioctl 0xc03866a7  IOWR 0x38 'f' 0xa7   struct { u64 cap, skip, rsv, n_after_skip(out), total(out), rsv2, user_ptr; }  whole file [0, size rounded to 64 KiB);
 *      record {u64 length, u64 phys, u64 logical, u64 0}; mapped runs have phys >= 0 (fbn|0x10000000 marker << 16), holes phys = 0xffffffffffff0000.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#define BLK 65536ull
#define MIB (1ull << 20)
#define GIB (1ull << 30)
static unsigned long ioc_alloc = 0x802066beul, ioc_query = 0xc03866a7ul, ioc_priv = 0x801066a3ul;
static int nthreads = 1, mode_ioctl = 0, sync_mode = 0, emulate = 0, reps = 3;
static int wlist[16] = { 1, 2, 4, 7 }, nw = 4;
static uint64_t clist[8] = { 1024, 8192 }, nc = 2, gib = 8, call_bytes = 8 * MIB, chunk_bytes = GIB, frag_mib = 256, maxgib;
static const char *dir;
static unsigned char *zeros;
static volatile int stop_sync, go;

struct bfs_alloc { uint64_t off, len, rsv[2]; };
struct bfs_extq { uint64_t cap, skip, rsv, n_after_skip, total, rsv2, ptr; };
struct bfs_ext { uint64_t length, phys, logical, zero; };

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static void path_of(char *p, size_t n, int i) { snprintf(p, n, "%s/pp-%d.img", dir, i); }

static int alloc_range(int fd, uint64_t off, uint64_t len)
{
    if (emulate) return posix_fallocate(fd, (off_t)off, (off_t)len) ? -1 : 0;
    struct bfs_alloc a = { off, len, { 0, 0 } };
    return ioctl(fd, ioc_alloc, &a);
}

/* Query the whole file. Returns number of records (>=0) or -1; *out points to malloc'd records; *total_out = total extents reported by the kernel. */
static long query_extents(int fd, struct bfs_ext **out, uint64_t *total_out)
{
    uint64_t cap = 4096;
    for (int tries = 0; tries < 4; tries++) {
        struct bfs_ext *r = calloc(cap, sizeof *r);
        if (!r) return -1;
        if (emulate) {
            struct stat st; if (fstat(fd, &st)) { free(r); return -1; }
            uint64_t n = 0, pos = 0, size = ((uint64_t)st.st_size + BLK - 1) & ~(BLK - 1);
            while (pos < size) {
                off_t d = lseek(fd, (off_t)pos, SEEK_DATA); if (d < 0) d = (off_t)size;
                if ((uint64_t)d > pos) { if (n < cap) { r[n] = (struct bfs_ext){ (uint64_t)d - pos, 0xffffffffffff0000ull, pos, 0 }; } n++; pos = (uint64_t)d; }
                if (pos >= size) break;
                off_t h = lseek(fd, (off_t)pos, SEEK_HOLE); if (h < 0 || (uint64_t)h > size) h = (off_t)size;
                { if (n < cap) r[n] = (struct bfs_ext){ (uint64_t)h - pos, 0x10000000ull << 16, pos, 0 }; n++; pos = (uint64_t)h; }
            }
            *total_out = n; if (n <= cap) { *out = r; return (long)n; }
            free(r); cap = n + 16; continue;
        }
        struct bfs_extq q = { cap, 0, 0, 0, 0, 0, (uint64_t)(uintptr_t)r };
        if (ioctl(fd, ioc_query, &q)) { free(r); return -1; }
        *total_out = q.total;
        if (q.total <= cap) { *out = r; return (long)q.total; }
        free(r); cap = q.total + 16;
    }
    errno = E2BIG; return -1;
}

static int check_space(uint64_t need_gib)
{
    struct statvfs sv; if (statvfs(dir, &sv)) return 0;
    uint64_t freeg = (uint64_t)sv.f_bavail * sv.f_frsize / GIB;
    uint64_t lim = maxgib ? maxgib : (freeg > 100 ? (freeg - 100) * 2 / 3 : 0);
    if (need_gib > lim) { fprintf(stderr, "refusing: need %llu GiB, limit %llu GiB (free %llu)\n", (unsigned long long)need_gib, (unsigned long long)lim, (unsigned long long)freeg); return -1; }
    return 0;
}
static uint64_t free_bytes(void) { struct statvfs sv; return statvfs(dir, &sv) ? 0 : (uint64_t)sv.f_bavail * sv.f_frsize; }

static int write_full(int fd, uint64_t off, uint64_t len)
{
    while (len) {
        size_t n = len > call_bytes ? call_bytes : len;
        ssize_t k = pwrite(fd, zeros, n, (off_t)off);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return -1;
        if (sync_mode == 1) sync();
        off += (uint64_t)k; len -= (uint64_t)k;
    }
    return 0;
}
static void *syncer(void *a) { (void)a; while (!stop_sync) { sync(); usleep(2000); } return NULL; }

/* ---- scale: ioctl only ---- */
struct sjob { int idx; double wall, *calls; uint64_t ncalls; int err; };
static void *scale_one(void *arg)
{
    struct sjob *j = arg; char p[1024]; path_of(p, sizeof p, j->idx);
    int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || ftruncate(fd, (off_t)(gib * GIB))) { j->err = errno; return NULL; }
    while (!go) usleep(100);
    double t0 = now();
    for (uint64_t off = 0; off < gib * GIB; off += chunk_bytes) {
        uint64_t len = chunk_bytes; if (off + len > gib * GIB) len = gib * GIB - off;
        double a = now();
        if (alloc_range(fd, off, len)) { j->err = errno; break; }
        j->calls[j->ncalls++] = now() - a;
    }
    j->wall = now() - t0; close(fd);
    return NULL;
}
static int cmpd(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }

static int cmd_scale(void)
{
    for (uint64_t ci = 0; ci < nc; ci++) for (int wi = 0; wi < nw; wi++) for (int rep = 0; rep < reps; rep++) {
        int W = wlist[wi]; chunk_bytes = clist[ci] * MIB;
        if (check_space((uint64_t)W * gib * 12 / 10 + 1)) return 1;
        pthread_t th[64]; struct sjob jobs[64]; memset(jobs, 0, sizeof jobs);
        uint64_t per = (gib * GIB + chunk_bytes - 1) / chunk_bytes;
        uint64_t f0 = free_bytes();
        for (int i = 0; i < W; i++) { jobs[i].idx = i; jobs[i].calls = calloc(per, sizeof(double)); }
        go = 0;
        for (int i = 0; i < W; i++) pthread_create(&th[i], NULL, scale_one, &jobs[i]);
        usleep(200000); double t0 = now(); go = 1;
        for (int i = 0; i < W; i++) pthread_join(th[i], NULL);
        double wall = now() - t0; sync();
        double *all = malloc(per * W * sizeof(double)); uint64_t n = 0; int err = 0;
        for (int i = 0; i < W; i++) { for (uint64_t k = 0; k < jobs[i].ncalls; k++) all[n++] = jobs[i].calls[k]; if (jobs[i].err) err = jobs[i].err; free(jobs[i].calls); }
        qsort(all, n, sizeof(double), cmpd);
        double used = (double)(f0 - free_bytes()) / GIB;
        printf("scale,chunk=%lluMiB,W=%d,rep=%d,calls=%llu,wall_ms=%.1f,ms_per_GiB_aggregate=%.2f,call_p50=%.2f,call_p90=%.2f,call_max=%.2f,gib_alloc=%.2f,errno=%d\n",
               (unsigned long long)clist[ci], W, rep, (unsigned long long)n, wall, wall / ((double)W * gib), n ? all[n / 2] : 0, n ? all[n * 9 / 10] : 0, n ? all[n - 1] : 0, used, err);
        printf("   -> 320 GiB at this rate: %.1f s\n", wall / ((double)W * gib) * 320 / 1e3);
        free(all);
        for (int i = 0; i < W; i++) { char p[1024]; path_of(p, sizeof p, i); unlink(p); }
        sync(); sleep(1);
    }
    return 0;
}

/* ---- extent query ---- */
static void report_extents(const char *tag, int fd)
{
    struct bfs_ext *r = NULL; uint64_t total = 0;
    double t0 = now(); long n = query_extents(fd, &r, &total); double ms = now() - t0;
    if (n < 0) { printf("%s: query failed errno=%d (%.2f ms)\n", tag, errno, ms); return; }
    uint64_t mapped = 0, holes = 0, nm = 0, nh = 0;
    for (long i = 0; i < n; i++) { if ((int64_t)r[i].phys < 0) { holes += r[i].length; nh++; } else { mapped += r[i].length; nm++; } }
    printf("%s: records=%ld (mapped runs=%llu hole runs=%llu) mapped=%.3f GiB holes=%.3f GiB query_ms=%.2f\n", tag, n, (unsigned long long)nm, (unsigned long long)nh, mapped / (double)GIB, holes / (double)GIB, ms);
    for (long i = 0; i < n && i < 3; i++) printf("   rec[%ld] len=%llu phys=%#llx logical=%llu zero=%llu\n", i, (unsigned long long)r[i].length, (unsigned long long)r[i].phys, (unsigned long long)r[i].logical, (unsigned long long)r[i].zero);
    free(r);
}
static int cmd_extent(void)
{
    char p[1024]; path_of(p, sizeof p, 0);
    if (check_space(gib * 12 / 10 + 2)) return 1;
    int fd = open(p, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || ftruncate(fd, (off_t)(gib * GIB))) { perror("open/ftruncate"); return 1; }
    report_extents("a_sparse", fd);
    double t0 = now(); int rc = alloc_range(fd, 0, gib * GIB);
    printf("ioctl whole file %llu GiB: ms=%.1f rc=%d errno=%d  (%.2f ms/GiB)\n", (unsigned long long)gib, now() - t0, rc, rc ? errno : 0, (now() - t0) / gib);
    report_extents("b_allocated", fd); close(fd); unlink(p);
    /* c: alternating blocks in the first frag_mib MiB: allocate every other 64 KiB block with one ioctl each */
    fd = open(p, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || ftruncate(fd, (off_t)(gib * GIB))) { perror("open/ftruncate"); return 1; }
    uint64_t blocks = frag_mib * MIB / BLK; t0 = now();
    for (uint64_t b = 0; b < blocks; b += 2) if (alloc_range(fd, b * BLK, BLK)) { printf("frag alloc failed errno=%d at %llu\n", errno, (unsigned long long)b); break; }
    printf("fragmenting %llu MiB (%llu single-block ioctls): %.1f ms (%.2f ms/call)\n", (unsigned long long)frag_mib, (unsigned long long)(blocks / 2), now() - t0, (now() - t0) / (blocks / 2.0));
    report_extents("c_fragmented", fd);
    close(fd); unlink(p); sync();
    return 0;
}

/* ---- fill / verify ---- */
struct job { int idx; double ms; int err; uint64_t bytes, alloc_calls; double alloc_ms; };
static void *fill_one(void *arg)
{
    struct job *j = arg; char p[1024]; path_of(p, sizeof p, j->idx);
    int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || ftruncate(fd, (off_t)(gib * GIB))) { j->err = errno; return NULL; }
    double t0 = now();
    for (uint64_t off = 0; off < gib * GIB; off += chunk_bytes) {
        uint64_t len = chunk_bytes; if (off + len > gib * GIB) len = gib * GIB - off;
        if (mode_ioctl) { double a0 = now(); if (alloc_range(fd, off, len)) { j->err = errno; break; } j->alloc_ms += now() - a0; j->alloc_calls++; }
        if (write_full(fd, off, len)) { j->err = errno; break; }
    }
    if (!j->err && fsync(fd)) j->err = errno;
    j->ms = now() - t0; j->bytes = gib * GIB; close(fd);
    return NULL;
}
static int cmd_fill(void)
{
    if (check_space((uint64_t)nthreads * gib * 12 / 10 + 1)) return 1;
    pthread_t th[64], sy; struct job jobs[64]; memset(jobs, 0, sizeof jobs); int use_sy = sync_mode == 2;
    if (use_sy) { stop_sync = 0; pthread_create(&sy, NULL, syncer, NULL); }
    double t0 = now();
    for (int i = 0; i < nthreads; i++) { jobs[i].idx = i; pthread_create(&th[i], NULL, fill_one, &jobs[i]); }
    for (int i = 0; i < nthreads; i++) pthread_join(th[i], NULL);
    if (use_sy) { stop_sync = 1; pthread_join(sy, NULL); }
    sync(); double ms = now() - t0; uint64_t tot = 0; int bad = 0;
    for (int i = 0; i < nthreads; i++) { printf("file %d: err=%d %.1f ms alloc_calls=%llu alloc_ms=%.1f\n", i, jobs[i].err, jobs[i].ms, (unsigned long long)jobs[i].alloc_calls, jobs[i].alloc_ms); tot += jobs[i].bytes; bad |= jobs[i].err; }
    printf("fill: mode=%s sync=%d W=%d call=%lluMiB chunk=%lluMiB total=%.2f GiB %.1f s %.1f MiB/s (320 GiB -> %.1f min)\n", mode_ioctl ? "ioctl+overwrite" : "hole", sync_mode, nthreads,
           (unsigned long long)(call_bytes / MIB), (unsigned long long)(chunk_bytes / MIB), tot / (double)GIB, ms / 1e3, tot / 1048576.0 / (ms / 1e3), 327680.0 / (tot / 1048576.0 / (ms / 1e3)) / 60.0);
    return bad;
}
static int cmd_verify(void)
{
    static unsigned char buf[1 << 20]; int rc = 0;
    for (int i = 0; i < nthreads; i++) {
        char p[1024]; path_of(p, sizeof p, i); int fd = open(p, O_RDONLY); struct stat st;
        if (fd < 0 || fstat(fd, &st)) { printf("file %d: open/fstat errno=%d\n", i, errno); rc = 1; continue; }
        uint64_t eio = 0, nz = 0, first = ~0ull; int ferr = 0;
        for (uint64_t off = 0; off < (uint64_t)st.st_size; off += sizeof buf) {
            ssize_t k = pread(fd, buf, sizeof buf, (off_t)off);
            if (k < 0) { for (uint64_t b = off; b < off + sizeof buf && b < (uint64_t)st.st_size; b += BLK) if (pread(fd, buf, BLK, (off_t)b) < 0) { if (!eio++) { first = b; ferr = errno; } } continue; }
            for (ssize_t q = 0; q < k; q++) if (buf[q]) { nz++; break; }
        }
        printf("file %d: size=%llu st_blocks*512=%llu eio_blocks=%llu first_eio_off=%lld errno=%d nonzero_1MiB_chunks=%llu\n", i, (unsigned long long)st.st_size,
               (unsigned long long)st.st_blocks * 512, (unsigned long long)eio, first == ~0ull ? -1ll : (long long)first, ferr, (unsigned long long)nz);
        if (eio || nz || (uint64_t)st.st_blocks * 512 < (uint64_t)st.st_size) rc = 1;
        close(fd);
    }
    return rc;
}

/* ---- matrix ---- */
static void timed_write(int fd, const char *tag, uint64_t off, uint64_t blocks, int rep)
{
    double t0 = now(); ssize_t k = pwrite(fd, zeros, blocks * BLK, (off_t)off); double ms = now() - t0;
    printf("%s,K=%llu,rep=%d,off=%llu,ms=%.3f,MiBs=%.1f,ms_per_blk=%.3f,errno=%d\n", tag, (unsigned long long)blocks, rep, (unsigned long long)off, ms,
           k < 0 ? 0.0 : blocks * 64.0 / 1024.0 / (ms / 1e3), ms / blocks, k < 0 ? errno : 0);
}
static int cmd_matrix(void)
{
    static const uint64_t ks[] = { 1, 2, 4, 8, 16, 32, 64, 128, 256, 512 };
    char p[1024]; path_of(p, sizeof p, 0);
    if (check_space(8)) return 1;
    int fd = open(p, O_RDWR | O_CREAT | O_TRUNC, 0600); uint64_t span = 4 * GIB, off = 0;
    if (fd < 0 || ftruncate(fd, (off_t)span)) { perror("open/ftruncate"); return 1; }
    puts("# A: write into holes (batch path for K>=2), 3 reps per K, fresh holes");
    for (size_t i = 0; i < sizeof ks / sizeof *ks; i++) for (int r = 0; r < 3; r++) { timed_write(fd, "hole", off, ks[i], r); off += ks[i] * BLK; }
    puts("# B: ioctl-allocate 1 GiB, probe a read (EIO/135 expected), then overwrite with K-block calls");
    off = (off + GIB - 1) & ~(GIB - 1);
    double t0 = now(); int rc = alloc_range(fd, off, GIB); int e = errno;
    printf("ioctl,len=1GiB,off=%llu,ms=%.3f,rc=%d,errno=%d\n", (unsigned long long)off, now() - t0, rc, rc ? e : 0);
    if (!rc) {
        unsigned char *rb = malloc(BLK); ssize_t k = pread(fd, rb, BLK, (off_t)off);
        printf("readback_after_ioctl: rc=%zd errno=%d (EIO/135 expected: mapped, never written)\n", k, k < 0 ? errno : 0); free(rb);
        for (size_t i = 0; i < sizeof ks / sizeof *ks; i++) for (int r = 0; r < 3; r++) { timed_write(fd, "alloc_overwrite", off, ks[i], r); off += ks[i] * BLK; }
        t0 = now(); rc = alloc_range(fd, off, GIB / 4); printf("ioctl_again(partly mapped),ms=%.3f,rc=%d\n", now() - t0, rc);
    }
    struct stat st; fstat(fd, &st); printf("st_blocks*512=%llu size=%llu\n", (unsigned long long)st.st_blocks * 512, (unsigned long long)st.st_size);
    report_extents("matrix_file", fd); close(fd);
    return 0;
}

static int cmd_priv(void)
{
    char p[1024]; path_of(p, sizeof p, 0); int fd = open(p, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) { perror("open"); return 1; }
    unsigned char buf[16] = { 0 }; int rc = emulate ? -1 : ioctl(fd, ioc_priv, buf);
    printf("priv probe 0x%lx: rc=%d errno=%d  (0 = privileged; EPERM -> use the batch fallback; ENOTTY -> not BFS or different layout)\n", ioc_priv, rc, rc ? errno : 0);
    close(fd); unlink(p); return 0;
}

static void parse_list(const char *s, uint64_t *out, uint64_t *n, uint64_t max) { *n = 0; while (*s && *n < max) { out[(*n)++] = strtoull(s, (char **)&s, 0); if (*s == ',') s++; } }

int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr, "usage: %s DIR priv|matrix|scale|extent|fill|verify|clean [opts, see header]\n", argv[0]); return 2; }
    dir = argv[1]; const char *cmd = argv[2];
    for (int i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "-E")) { emulate = 1; continue; }
        if (i + 1 >= argc) break;
        if (!strcmp(argv[i], "-w")) { uint64_t t[16], n; parse_list(argv[i + 1], t, &n, 16); nw = (int)n; for (uint64_t k = 0; k < n; k++) wlist[k] = (int)t[k]; nthreads = wlist[0]; i++; }
        else if (!strcmp(argv[i], "-g")) { gib = strtoull(argv[++i], 0, 0); }
        else if (!strcmp(argv[i], "-k")) { call_bytes = strtoull(argv[++i], 0, 0) * MIB; }
        else if (!strcmp(argv[i], "-c")) { parse_list(argv[i + 1], clist, &nc, 8); chunk_bytes = clist[0] * MIB; i++; }
        else if (!strcmp(argv[i], "-r")) { reps = atoi(argv[++i]); }
        else if (!strcmp(argv[i], "-f")) { frag_mib = strtoull(argv[++i], 0, 0); }
        else if (!strcmp(argv[i], "-m")) { mode_ioctl = !strcmp(argv[++i], "ioctl"); }
        else if (!strcmp(argv[i], "-s")) { i++; sync_mode = !strcmp(argv[i], "call") ? 1 : !strcmp(argv[i], "thread") ? 2 : 0; }
        else if (!strcmp(argv[i], "-X")) { maxgib = strtoull(argv[++i], 0, 0); }
        else if (!strcmp(argv[i], "-x")) { ioc_alloc = strtoul(argv[++i], 0, 0); }
    }
    for (int i = 0; i < nw; i++) if (wlist[i] < 1 || wlist[i] > 64) { fprintf(stderr, "bad -w\n"); return 2; }
    if (!call_bytes || call_bytes % BLK || !chunk_bytes || chunk_bytes % BLK || !gib) { fprintf(stderr, "bad sizes\n"); return 2; }
    if (call_bytes > 64 * MIB) call_bytes = 64 * MIB;
    zeros = calloc(1, 64 * MIB); if (!zeros) return 1;
    int rc = 0;
    if (!strcmp(cmd, "priv")) rc = cmd_priv();
    else if (!strcmp(cmd, "matrix")) rc = cmd_matrix();
    else if (!strcmp(cmd, "scale")) rc = cmd_scale();
    else if (!strcmp(cmd, "extent")) rc = cmd_extent();
    else if (!strcmp(cmd, "fill")) rc = cmd_fill();
    else if (!strcmp(cmd, "verify")) rc = cmd_verify();
    else if (!strcmp(cmd, "clean")) { for (int i = 0; i < 64; i++) { char p[1024]; path_of(p, sizeof p, i); unlink(p); } sync(); }
    else { fprintf(stderr, "unknown command\n"); rc = 2; }
    return rc ? 1 : 0;
}
