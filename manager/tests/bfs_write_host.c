/* SPDX-License-Identifier: GPL-3.0-or-later */
/* BFS batch path: no write call on a fresh regular file may cross a 64 KiB boundary (a multi-block call over a hole is unsafe).
 * write and pwrite are interposed here; every regular-file call is recorded as (offset, length) and then forwarded to the kernel. */
#include "bundle.h"
#include "digest.h"
#include "inneros.h"
#include "installs.h"
#include "root.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

int posix_fallocate(int fd, off_t offset, off_t len)
{
    (void)fd; (void)offset; (void)len;
    abort();
}

typedef struct { uint64_t off, len; } Call;
static Call calls[1 << 16];
static size_t ncalls;

static void record(int fd, uint64_t off, size_t len)
{
    struct stat st;
    if (!len || fstat(fd,&st) || !S_ISREG(st.st_mode)) return;
    assert(ncalls < sizeof(calls)/sizeof(*calls));
    calls[ncalls++] = (Call){off,len};
}

ssize_t pwrite(int fd, const void *b, size_t n, off_t off)
{
    record(fd,(uint64_t)off,n);
    return syscall(SYS_pwrite64,fd,b,n,off);
}

ssize_t write(int fd, const void *b, size_t n)
{
    int flags = fcntl(fd,F_GETFL);
    off_t pos = syscall(SYS_lseek,fd,0,flags >= 0 && (flags & O_APPEND) ? SEEK_END : SEEK_CUR);
    if (pos >= 0) record(fd,(uint64_t)pos,n);
    return syscall(SYS_write,fd,b,n);
}

static void reset(void) { ncalls = 0; }

/* Every call lies inside one block; together they cover [at, at+total) with no gap or overlap (calls are in file order). */
static void check(uint64_t at, uint64_t total, size_t min_calls)
{
    uint64_t next = at;
    assert(ncalls >= min_calls);
    for (size_t i = 0; i < ncalls; ++i) {
        assert(calls[i].len && calls[i].len <= IO_BFS_BLOCK);
        assert(calls[i].off/IO_BFS_BLOCK == (calls[i].off+calls[i].len-1)/IO_BFS_BLOCK);
        assert(calls[i].off == next);
        next += calls[i].len;
    }
    assert(next == at+total);
}

static void fill(unsigned char *p, size_t n, unsigned seed)
{
    for (size_t i = 0; i < n; ++i) { seed = seed*1103515245u + 12345u; p[i] = (unsigned char)(seed >> 16); }
}

static void test_zero_fill(const char *dir)
{
    Manager m = {0};
    pthread_mutex_init(&m.lock,NULL);
    char path[PATH_MAX];
    assert(!path_make(path,dir,"swap.img"));
    volume_reserve_set(0,0);
    const uint64_t len = 3*1024*1024 + 123; /* ends mid-block */
    reset();
    assert(!image_allocate(path,len,&m));
    check(0,len,(size_t)(len/IO_BFS_BLOCK));
    assert(!unlink(path));
    pthread_mutex_destroy(&m.lock);
}

static void test_extract(const char *dir)
{
    size_t n = 1024*1024 + 777;
    unsigned char *data = malloc(n);
    assert(data);
    fill(data,n,7);
    unsigned char digest[32];
    char hex[65];
    hash256(data,n,digest);
    for (size_t i = 0; i < 32; ++i) sprintf(hex+2*i,"%02x",digest[i]);
    Resource r = {"bin/payload.elf",data,data+n,0755,hex};
    reset();
    assert(extract_resource(dir,&r) == 1);
    /* atomic_write is the only writer into the new file; matched() only reads. */
    check(0,n,n/IO_BFS_BLOCK);
    char path[PATH_MAX];
    assert(!path_make(path,dir,"bin/payload.elf"));
    assert(!unlink(path));
    free(data);
}

static void test_import(const char *dir, bool striped)
{
    char stage[PATH_MAX];
    assert(!path_make(stage,dir,striped ? "import-striped" : "import-legacy") && !mkdir(stage,0700));
    json_object *sets = striped ? root_single_set(1,IO_STRIPE_PART_MAX) : NULL;
    assert(!root_create(stage,1,sets));
    RootDisk *disk = root_open(stage,sets,IO_GIB,true);
    assert(disk);
    /* What read_image feeds root_write: data blocks at unaligned offsets, many blocks long, plus a small tail. */
    size_t n = 1024*1024 + 4096*3;
    unsigned char *buf = malloc(n);
    assert(buf);
    fill(buf,n,9);
    reset();
    assert(!root_write(disk,70001,buf,n));
    uint64_t first = 70001;
    if (striped) { /* the stripe unit is 1 MiB: first call stops at the stripe edge, still block-aligned splits */
        for (size_t i = 0; i < ncalls; ++i) {
            assert(calls[i].len <= IO_BFS_BLOCK);
            assert(calls[i].off/IO_BFS_BLOCK == (calls[i].off+calls[i].len-1)/IO_BFS_BLOCK);
        }
        uint64_t sum = 0;
        for (size_t i = 0; i < ncalls; ++i) sum += calls[i].len;
        assert(sum == n && ncalls >= n/IO_BFS_BLOCK);
    } else check(first,n,n/IO_BFS_BLOCK);
    unsigned char *back = malloc(n);
    assert(back && !root_read(disk,70001,back,n) && !memcmp(buf,back,n));
    free(back); free(buf);
    assert(!root_sync(disk));
    root_close(disk);
    json_object_put(sets);
    assert(!remove_images(stage));
}

static void test_fd_write(const char *dir)
{
    char path[PATH_MAX];
    assert(!path_make(path,dir,"seq.bin"));
    int fd = open(path,O_WRONLY|O_CREAT|O_EXCL,0600);
    assert(fd >= 0);
    unsigned char *b = malloc(300000);
    assert(b);
    fill(b,300000,3);
    reset();
    assert(!fd_write(fd,b,100) && !fd_write(fd,b,65500) && !fd_write(fd,b,300000-65600)); /* the second call ends 36 bytes into block 1 */
    check(0,300000-65600+65600,5);
    close(fd);
    fd = open(path,O_WRONLY|O_APPEND);
    assert(fd >= 0);
    reset();
    assert(!fd_write(fd,b,200000));
    check(300000-65600+65600,200000,3);
    close(fd);
    assert(!unlink(path));
    free(b);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    test_zero_fill(argv[1]);
    test_extract(argv[1]);
    test_import(argv[1],false);
    test_import(argv[1],true);
    test_fd_write(argv[1]);
    puts("bfs write tests ok");
    return 0;
}
