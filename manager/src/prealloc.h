/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef INNEROS_PREALLOC_H
#define INNEROS_PREALLOC_H
#include "inneros.h"

#define IO_SWAP_WRITTEN "swap.written"          /* the shared swap's sidecar, next to swap.img / swap/ */
/* Metadata-only preallocation of BFS part files and the 'written' sidecar that makes it safe.
 *
 * BFS (Sony's filesystem under /user) allocates a file's holes without writing data with ioctl 0x802066be; a block allocated that way and never written reads back as an error (NVMe
 * 0x87).  The core (core/dev/dev_blk_file.c "The 'written' sidecar") therefore never reads a block the sidecar does not list as written: it answers zeros, and a partial write starts from
 * zeros.  The format below is the core's: one file per disk, a 64 KiB header block (magic, version, crc32, one 48-byte record per part: ino, size, nblk, woff, flags), then per part an
 * array of u64 words with two bits per 64 KiB block (bit 2k WRITTEN, bit 2k+1 PROVEN).  The whole file is replaced atomically (tmp + fsync + rename), never updated in place.
 * A part file may only be preallocated after a sidecar describing it is durable. */
#define PA_BLOCK UINT64_C(65536)
#define PA_CHUNK (UINT64_C(1) << 30)          /* one allocation ioctl covers at most this much (1 GiB = one L1 span) */
#define PA_IOC_PRIV  0x801066a3ul             /* privilege probe: 0 or an errno, no side effects */
#define PA_IOC_ALLOC 0x802066beul             /* struct { u64 off, len, rsv[2]; } allocate the holes of [off, off+len) */
#define PA_IOC_QUERY 0xc03866a7ul             /* struct { u64 cap, skip, rsv, n_after_skip, total, rsv2, ptr; } extents of the whole file */

/* The ioctl entry point; tests replace it with a model of BFS (the real one is ioctl(2)). */
extern int (*prealloc_ioctl)(int fd, unsigned long request, void *arg);

typedef struct { const char *path; uint64_t size; } PaPart;
typedef struct { uint64_t calls, ms, bytes; } PaStats;
typedef enum { PA_SIDE_ABSENT, PA_SIDE_OK, PA_SIDE_STALE, PA_SIDE_BAD } PaSide;

/* 0 if this process may use the allocation ioctls (probe ioctl on a scratch file in dir), else an errno (ENOTTY: not BFS). */
int prealloc_probe(const char *dir);
/* Allocate every hole of [0, size) of fd in PA_CHUNK steps; adds to st. 0 or -1 with errno. */
int prealloc_range(int fd, uint64_t size, PaStats *st);
/* Extents of fd: sets the WRITTEN bit of every mapped block in words[] (nblk blocks) and counts the mapped blocks. 0 or -1 with errno. */
int prealloc_extents(int fd, uint64_t size, uint64_t *words, uint64_t *mapped);

size_t pa_words(uint64_t size);                                   /* u64 words of a part of this size */
uint64_t pa_side_bytes(const PaPart *parts, size_t n);            /* size of the sidecar file */
/* Build the sidecar image for parts (their current inodes). words[i] (NULL = zeros) is part i's bit array, complete[i] (NULL = none) its prealloc_complete flag. Caller frees. */
uint8_t *pa_side_image(const PaPart *parts, size_t n, uint64_t *const *words, const unsigned char *complete, uint64_t *bytes);
int pa_side_write(const char *path, const PaPart *parts, size_t n, uint64_t *const *words, const unsigned char *complete);
/* Check the sidecar at path against the part files: ABSENT, OK, STALE (well formed, but a part is another file or size) or BAD. complete[] (n entries, optional) gets each part's flag;
 * words (optional, n arrays from malloc) the bits. */
PaSide pa_side_check(const char *path, const PaPart *parts, size_t n, unsigned char *complete, uint64_t **words);

/* New part files (sparse, nothing written): allocate all of them and create the sidecar with every part complete and no block written. Logs one line to ring. 0 or -1 with errno. */
int prealloc_new(Ring *ring, const char *name, const char *side_path, const PaPart *parts, size_t n);
/* Existing images, core stopped: keep a valid sidecar's bits, else seed WRITTEN from the extent query; make that sidecar durable; allocate every hole; re-query; mark complete parts. */
int prealloc_existing(Ring *ring, const char *name, const char *side_path, const PaPart *parts, size_t n);
/* Drop path and path.new (sidecar and its staged replacement). */
int prealloc_side_remove(const char *side_path);
/* disk.prealloc is on, the startup probe passed and core and frontend declare the sidecar: new root and swap parts are allocated with the ioctl. */
bool prealloc_enabled(const Manager *m);

/* The part files of one disk, paths owned. */
typedef struct { PaPart *part; size_t n; } PaList;
int pa_list_add(PaList *l, const char *path, uint64_t size);
void pa_list_free(PaList *l);
#endif
