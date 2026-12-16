/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Host test of manager/src/prealloc.c against a model of the BFS ioctls (0x802066be allocate, 0xc03866a7 extent query, 0x801066a3 privilege probe).
 * There is no BFS here: the model keeps one bit per 64 KiB block per inode, "mapped" meaning allocated (data or not).  What is checked is the manager's side: the ioctl chunking, the order
 * (a sidecar describing a part is durable before the first block of it is allocated), the seeding from the extent query, the sidecar format and its checks. */
#include "root.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAXFILES 40
#define MAXBLK 65536
static struct { ino_t ino; uint8_t map[MAXBLK / 8]; } bfs[MAXFILES];
static unsigned nbfs;
static unsigned long alloc_calls, query_calls;
static uint64_t last_off, last_len;
static const char *g_side_path;                   /* when set: the first allocation must find a valid sidecar for g_parts */
static const PaPart *g_parts;
static size_t g_nparts;
static int g_order_violation, g_priv_errno, g_first_alloc_seen, g_enospc_at;

static int fidx(int fd)
{
    struct stat st;
    assert(!fstat(fd,&st));
    for (unsigned i = 0; i < nbfs; ++i) if (bfs[i].ino == st.st_ino) return (int)i;
    assert(nbfs < MAXFILES);
    bfs[nbfs].ino = st.st_ino;
    return (int)nbfs++;
}
static int get(int i, uint64_t b) { return bfs[i].map[b/8] >> (b%8) & 1; }
static void set(int i, uint64_t b) { bfs[i].map[b/8] |= 1u << (b%8); }

static int model(int fd, unsigned long request, void *arg)
{
    if (request == PA_IOC_PRIV) {
        if (g_priv_errno) { errno = g_priv_errno; return -1; }
        return 0;
    }
    int i = fidx(fd);
    struct stat st;
    assert(!fstat(fd,&st));
    if (request == PA_IOC_ALLOC) {
        uint64_t *a = arg;
        ++alloc_calls;
        if (g_enospc_at && (int)alloc_calls == g_enospc_at) { errno = ENOSPC; return -1; }
        last_off = a[0]; last_len = a[1];
        if (a[0] % PA_BLOCK || a[1] % PA_BLOCK || a[0]+a[1] > (uint64_t)st.st_size) { errno = EINVAL; return -1; }
        if (g_side_path && !g_first_alloc_seen) {                          /* the order rule */
            g_first_alloc_seen = 1;
            if (pa_side_check(g_side_path,g_parts,g_nparts,NULL,NULL) != PA_SIDE_OK) g_order_violation = 1;
        }
        for (uint64_t b = a[0]/PA_BLOCK; b < (a[0]+a[1])/PA_BLOCK; ++b) set(i,b);
        return 0;
    }
    if (request == PA_IOC_QUERY) {
        uint64_t *q = arg;                                                  /* cap, skip, rsv, n_after_skip, total, rsv2, ptr */
        uint64_t *rec = (uint64_t *)(uintptr_t)q[6], n = 0, blocks = ((uint64_t)st.st_size+PA_BLOCK-1)/PA_BLOCK, b = 0;
        ++query_calls;
        while (b < blocks) {
            int m = get(i,b);
            uint64_t e = b;
            while (e < blocks && get(i,e) == m) ++e;
            if (n < q[0]) { rec[4*n] = (e-b)*PA_BLOCK; rec[4*n+1] = m ? (UINT64_C(0x10000000)+b) << 16 : UINT64_C(0xffffffffffff0000); rec[4*n+2] = b*PA_BLOCK; rec[4*n+3] = 0; }
            ++n; b = e;
        }
        q[3] = n < q[0] ? n : q[0]; q[4] = n;
        return 0;
    }
    errno = ENOTTY;
    return -1;
}

static char dir[1024];

static void make(const char *name, uint64_t size, PaPart *p)
{
    static char paths[16][PATH_MAX];
    static unsigned next;
    char *path = paths[next++ % 16];
    snprintf(path,PATH_MAX,"%s/%s",dir,name);
    int fd = open(path,O_RDWR | O_CREAT | O_TRUNC,0600);
    assert(fd >= 0 && !ftruncate(fd,(off_t)size));
    close(fd);
    p->path = path; p->size = size;
}

static void reset_model(void)
{
    memset(bfs,0,sizeof(bfs)); nbfs = 0; alloc_calls = query_calls = 0; g_order_violation = g_first_alloc_seen = 0; g_side_path = NULL;
}

static unsigned wbit(const uint64_t *w, uint64_t b) { return w[b/32] >> ((b%32)*2) & 1; }
static unsigned pbit(const uint64_t *w, uint64_t b) { return w[b/32] >> ((b%32)*2+1) & 1; }

static int mapped_all(const PaPart *p)
{
    int fd = open(p->path,O_RDWR), i = fidx(fd);
    close(fd);
    for (uint64_t b = 0; b < p->size/PA_BLOCK; ++b) if (!get(i,b)) return 0;
    return 1;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    snprintf(dir,sizeof(dir),"%s",argv[1]);
    prealloc_ioctl = model;

    /* probe: success, EPERM, ENOTTY; the scratch file is gone */
    assert(prealloc_probe(dir) == 0);
    g_priv_errno = EPERM;  assert(prealloc_probe(dir) == EPERM);
    g_priv_errno = ENOTTY; assert(prealloc_probe(dir) == ENOTTY);
    g_priv_errno = 0;
    { char p[PATH_MAX]; snprintf(p,sizeof(p),"%s/.prealloc-probe",dir); assert(access(p,F_OK) && errno == ENOENT); }

    /* chunking: 2.5 GiB = 1 GiB + 1 GiB + 0.5 GiB, in order, nothing else */
    {
        PaPart p; PaStats st = {0};
        reset_model();
        make("chunk.img",UINT64_C(5) << 29,&p);
        int fd = open(p.path,O_RDWR);
        assert(!prealloc_range(fd,p.size,&st));
        assert(alloc_calls == 3 && st.calls == 3 && st.bytes == p.size && last_off == (UINT64_C(2) << 30) && last_len == (UINT64_C(1) << 29));
        assert(mapped_all(&p));
        assert(prealloc_range(fd,p.size+1,&st) < 0 && errno == EINVAL);          /* not a whole number of blocks */
        close(fd);
    }

    /* format: round trip, checks */
    {
        PaPart p[2]; unsigned char complete[2] = {0,0};
        uint64_t *w[2] = {NULL,NULL}, *back[2];
        reset_model();
        make("a.img",3 * PA_BLOCK,&p[0]); make("b.img",70 * PA_BLOCK,&p[1]);
        char side[PATH_MAX]; snprintf(side,sizeof(side),"%s/f.written",dir);
        assert(pa_side_check(side,p,2,NULL,NULL) == PA_SIDE_ABSENT);
        w[0] = calloc(pa_words(p[0].size),8); w[1] = calloc(pa_words(p[1].size),8);
        w[1][2] = UINT64_C(3) << 6;                                              /* block 67: written and proven */
        complete[1] = 1;
        assert(!pa_side_write(side,p,2,w,complete));
        assert(pa_side_bytes(p,2) == 2 * PA_BLOCK && pa_words(p[1].size) == 3);
        struct stat st; assert(!stat(side,&st) && (uint64_t)st.st_size == pa_side_bytes(p,2));
        unsigned char got[2] = {9,9};
        assert(pa_side_check(side,p,2,got,back) == PA_SIDE_OK && got[0] == 0 && got[1] == 1);
        assert(wbit(back[1],67) && pbit(back[1],67) && !wbit(back[1],66) && !wbit(back[0],0));
        free(back[0]); free(back[1]);
        /* a corrupted byte of the header (a torn write) -> BAD */
        int fd = open(side,O_RDWR); unsigned char c;
        assert(pread(fd,&c,1,70) == 1); c ^= 1; assert(pwrite(fd,&c,1,70) == 1);
        assert(pa_side_check(side,p,2,NULL,NULL) == PA_SIDE_BAD);
        c ^= 1; assert(pwrite(fd,&c,1,70) == 1); close(fd);
        assert(pa_side_check(side,p,2,NULL,NULL) == PA_SIDE_OK);
        /* truncated -> BAD; zeros -> BAD */
        assert(!truncate(side,1000) && pa_side_check(side,p,2,NULL,NULL) == PA_SIDE_BAD);
        assert(!pa_side_write(side,p,2,w,complete));
        /* the part replaced by another file of the same size (new inode) -> STALE; a different geometry -> STALE */
        { char keep[PATH_MAX]; snprintf(keep,sizeof(keep),"%s.keep",p[1].path); assert(!rename(p[1].path,keep));
          int nf = open(p[1].path,O_RDWR | O_CREAT,0600); assert(nf >= 0 && !ftruncate(nf,(off_t)p[1].size)); close(nf);
          assert(pa_side_check(side,p,2,NULL,NULL) == PA_SIDE_STALE);
          assert(!unlink(p[1].path) && !rename(keep,p[1].path));
          assert(pa_side_check(side,p,2,NULL,NULL) == PA_SIDE_OK);
          assert(pa_side_check(side,p,1,NULL,NULL) == PA_SIDE_STALE); }
        assert(!prealloc_side_remove(side) && pa_side_check(side,p,2,NULL,NULL) == PA_SIDE_ABSENT);
        free(w[0]); free(w[1]);
    }

    /* new parts: all allocated, sidecar complete, no block written; the log line */
    {
        PaPart p[2]; Ring *ring = ring_create(); char side[PATH_MAX];
        reset_model();
        make("n0.img",10 * PA_BLOCK,&p[0]); make("n1.img",33 * PA_BLOCK,&p[1]);
        snprintf(side,sizeof(side),"%s/n.written",dir);
        g_side_path = NULL;
        assert(!prealloc_new(ring,"unit",side,p,2));
        assert(mapped_all(&p[0]) && mapped_all(&p[1]) && alloc_calls == 2);
        unsigned char complete[2]; uint64_t *w[2];
        assert(pa_side_check(side,p,2,complete,w) == PA_SIDE_OK && complete[0] && complete[1]);
        for (uint64_t b = 0; b < 33; ++b) assert(!wbit(w[1],b) && !pbit(w[1],b));
        free(w[0]); free(w[1]);
        char *snapshot = malloc((size_t)IO_RING*IO_RING_RECORD);
        size_t n = ring_snapshot(ring,snapshot);
        assert(n && strstr(snapshot,"prealloc disk=unit gib=0 ms=") && strstr(snapshot," calls=2"));
        free(snapshot); ring_destroy(ring);
    }

    /* existing image, no sidecar: WRITTEN seeded from the extent query (mapped = written, hole = not), holes allocated, the sidecar durable before the first allocation, parts complete */
    {
        PaPart p[2]; char side[PATH_MAX];
        reset_model();
        make("e0.img",20 * PA_BLOCK,&p[0]); make("e1.img",8 * PA_BLOCK,&p[1]);
        snprintf(side,sizeof(side),"%s/e.written",dir);
        int fd = open(p[0].path,O_RDWR), i = fidx(fd); close(fd);
        for (uint64_t b = 2; b < 6; ++b) set(i,b);
        for (uint64_t b = 9; b < 10; ++b) set(i,b);
        g_side_path = side; g_parts = p; g_nparts = 2;
        assert(!prealloc_existing(NULL,"unit",side,p,2));
        assert(!g_order_violation && g_first_alloc_seen && mapped_all(&p[0]) && mapped_all(&p[1]));
        unsigned char complete[2]; uint64_t *w[2];
        assert(pa_side_check(side,p,2,complete,w) == PA_SIDE_OK && complete[0] == 1 && complete[1] == 1);
        for (uint64_t b = 0; b < 20; ++b) assert(wbit(w[0],b) == ((b >= 2 && b < 6) || b == 9) && !pbit(w[0],b));   /* legacy: written, not proven */
        for (uint64_t b = 0; b < 8; ++b) assert(!wbit(w[1],b));
        free(w[0]); free(w[1]);

        /* a valid sidecar's bits are kept: blocks a previous run mapped but nobody wrote stay unwritten, and a run on a finished disk changes nothing */
        reset_model();
        make("k0.img",12 * PA_BLOCK,&p[0]);
        snprintf(side,sizeof(side),"%s/k.written",dir);
        uint64_t *kw[1] = { calloc(pa_words(p[0].size),8) };
        kw[0][0] = UINT64_C(3) << 6;                                              /* block 3: written and proven */
        unsigned char kc[1] = {0};
        assert(!pa_side_write(side,p,1,kw,kc));
        fd = open(p[0].path,O_RDWR); i = fidx(fd); close(fd);
        for (uint64_t b = 0; b < 6; ++b) set(i,b);                                  /* mapped by an interrupted earlier run */
        g_side_path = NULL;
        assert(!prealloc_existing(NULL,"unit",side,p,1));
        uint64_t *got[1];
        assert(pa_side_check(side,p,1,kc,got) == PA_SIDE_OK && kc[0] == 1);
        for (uint64_t b = 0; b < 12; ++b) assert(wbit(got[0],b) == (b == 3) && pbit(got[0],b) == (b == 3));
        free(got[0]); free(kw[0]);
        assert(!prealloc_existing(NULL,"unit",side,p,1));
        assert(pa_side_check(side,p,1,kc,got) == PA_SIDE_OK && kc[0] == 1 && wbit(got[0],3) && !wbit(got[0],4));
        free(got[0]);

        /* a damaged sidecar is replaced by a seeded one (and logged) */
        assert(!truncate(side,10));
        assert(!prealloc_existing(NULL,"unit",side,p,1));
        assert(pa_side_check(side,p,1,kc,got) == PA_SIDE_OK && kc[0] == 1);
        for (uint64_t b = 0; b < 12; ++b) assert(wbit(got[0],b) == 1);               /* everything the previous run mapped is WRITTEN again (legacy seed) */
        free(got[0]);
    }

    /* an allocation failure (ENOSPC) leaves a valid sidecar with no part marked complete; a rerun finishes */
    {
        PaPart p[2]; char side[PATH_MAX];
        reset_model();
        make("x0.img",4 * PA_BLOCK,&p[0]); make("x1.img",4 * PA_BLOCK,&p[1]);
        snprintf(side,sizeof(side),"%s/x.written",dir);
        g_enospc_at = 2;
        assert(prealloc_existing(NULL,"unit",side,p,2) < 0 && errno == ENOSPC);
        unsigned char complete[2] = {7,7};
        assert(pa_side_check(side,p,2,complete,NULL) == PA_SIDE_OK && !complete[0] && !complete[1]);
        g_enospc_at = 0;
        assert(!prealloc_existing(NULL,"unit",side,p,2));
        assert(pa_side_check(side,p,2,complete,NULL) == PA_SIDE_OK && complete[0] && complete[1]);
    }

    /* a striped root disk through the manager's own path: parts created sparse, preallocated (sidecar complete, nothing written), read through the map, grown with the map extended */
    {
        char rdir[1100], yaml[1200], side[PATH_MAX], fresh[PATH_MAX+8];
        snprintf(rdir,sizeof(rdir),"%s/root1",dir);
        assert(!mkdir(rdir,0700));
        volume_reserve_set(0,0);
        reset_model();
        assert(!root_create(rdir,1,true));
        Manager m = {0};
        json_object *sets = root_single_set(1);
        assert(!root_preallocate(&m,"root1",rdir,sets,1,false));
        PaList list = {0};
        assert(!root_part_list(rdir,sets,1,&list) && list.n == 8 && !root_written_path(side,rdir));
        unsigned char complete[16];
        uint64_t *w[16];
        assert(pa_side_check(side,list.part,list.n,complete,w) == PA_SIDE_OK);
        for (size_t i = 0; i < 8; ++i) assert(complete[i] && mapped_all(&list.part[i]));
        /* part 0 holds data the map does not list: a read of it is zeros; once listed it is the data */
        int fd = open(list.part[0].path,O_RDWR);
        unsigned char block[PA_BLOCK], got[PA_BLOCK];
        memset(block,0x5a,sizeof(block));
        assert(fd >= 0 && pwrite(fd,block,sizeof(block),3*PA_BLOCK) == (ssize_t)sizeof(block));
        close(fd);
        RootDisk *disk = root_open(rdir,sets,IO_GIB,false);
        assert(disk && !root_read(disk,3*PA_BLOCK,got,sizeof(got)));
        for (size_t i = 0; i < sizeof(got); ++i) assert(got[i] == 0);
        root_close(disk);
        w[0][0] |= UINT64_C(3) << 6;                                                  /* block 3 written and proven */
        assert(!pa_side_write(side,list.part,list.n,w,complete));
        disk = root_open(rdir,sets,IO_GIB,false);
        assert(disk && !root_read(disk,3*PA_BLOCK,got,sizeof(got)) && !memcmp(got,block,sizeof(got)));
        assert(!root_read(disk,2*PA_BLOCK,got,sizeof(got)) && got[0] == 0 && got[sizeof(got)-1] == 0);
        root_close(disk);
        for (size_t i = 0; i < 8; ++i) free(w[i]);
        /* grow by 1 GiB: the map covers the 8 old parts (bits and flags kept) and the 8 new ones (not complete) */
        json_object *cfg = json_object_new_object(), *storage = json_object_new_object();
        json_object_object_add(storage,"dir",json_object_new_string(rdir));
        json_object_object_add(storage,"disk_gib",json_object_new_int64(2));
        json_object_object_add(storage,IO_ROOT_SETS,sets);
        json_object_object_add(cfg,"storage",storage);
        snprintf(yaml,sizeof(yaml),"%s/cfg.json",rdir);
        const char *step = "";
        assert(!root_grow(rdir,cfg,1,yaml,&step));
        pa_list_free(&list);
        assert(!root_part_list(rdir,sets,2,&list) && list.n == 16);
        assert(pa_side_check(side,list.part,list.n,complete,w) == PA_SIDE_OK);
        for (size_t i = 0; i < 16; ++i) assert(complete[i] == (i < 8));
        assert(wbit(w[0],3) && pbit(w[0],3) && !wbit(w[0],2) && !wbit(w[9],0));
        for (size_t i = 0; i < 16; ++i) free(w[i]);
        snprintf(fresh,sizeof(fresh),"%s.new",side);
        assert(access(fresh,F_OK) && errno == ENOENT);
        pa_list_free(&list);
        json_object_put(cfg);
    }
    puts("prealloc host test ok");
    return 0;
}
