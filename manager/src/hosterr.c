/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "hosterr.h"
#include "installs.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* The core's host-side read of a part file failed (`ps5: blk hosterr ... op=read`).  Whether that block is a hole or mapped in the host file, and whether its neighbours and
 * the same row of the other parts are, tells the host file system's allocation from the guest's.  This runs on the log thread, once per distinct error line the core
 * reports (the core already rate-limits them), and only reads the part files' extent state. */

#define DISKS 8
#define BLOCK UINT64_C(65536)
#define MAPS_PER_SESSION 64
#define ROW_MAX 64
#define SEEN 64

typedef struct { char dir[PATH_MAX]; char prefix[16]; size_t first; StripeGeometry g; } Set;
typedef struct { char file[PATH_MAX]; Set *sets; size_t nsets, parts; } Disk;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static Disk disks[DISKS];
static unsigned budget = MAPS_PER_SESSION;
static uint64_t seen[SEEN];
static unsigned seen_head;

void hosterr_reset(void)
{
    pthread_mutex_lock(&lock);
    for (size_t i = 0; i < DISKS; ++i) { free(disks[i].sets); memset(&disks[i],0,sizeof(disks[i])); }
    budget = MAPS_PER_SESSION;
    memset(seen,0,sizeof(seen));
    seen_head = 0;
    pthread_mutex_unlock(&lock);
}

int hosterr_add_file(unsigned disk, const char *path)
{
    if (disk >= DISKS || strlen(path) >= sizeof(disks[0].file)) { errno = EINVAL; return -1; }
    pthread_mutex_lock(&lock);
    snprintf(disks[disk].file,sizeof(disks[disk].file),"%s",path);
    pthread_mutex_unlock(&lock);
    return 0;
}

int hosterr_add_set(unsigned disk, const char *dir, const char *prefix, const StripeGeometry *g)
{
    if (disk >= DISKS || strlen(dir) >= sizeof(((Set *)0)->dir) || strlen(prefix) >= sizeof(((Set *)0)->prefix) || !g->count) { errno = EINVAL; return -1; }
    pthread_mutex_lock(&lock);
    Disk *d = &disks[disk];
    Set *sets = realloc(d->sets,(d->nsets+1)*sizeof(*sets));
    if (!sets) { pthread_mutex_unlock(&lock); return -1; }
    d->sets = sets;
    Set *s = &sets[d->nsets++];
    *s = (Set){.first = d->parts,.g = *g};
    strcpy(s->dir,dir); strcpy(s->prefix,prefix);
    d->parts += g->count;
    pthread_mutex_unlock(&lock);
    return 0;
}

/* One block of an open part file: H hole, D mapped, P partly mapped, - beyond the file, E a seek failed (errno in *error). */
static char block_state(int fd, uint64_t size, uint64_t off, int *error)
{
#if defined(SEEK_DATA) && defined(SEEK_HOLE)
    if (off >= size) return '-';
    uint64_t end = off+BLOCK < size ? off+BLOCK : size;
    off_t data = lseek(fd,(off_t)off,SEEK_DATA);
    if (data < 0) {
        if (errno == ENXIO) return 'H';
        *error = errno; return 'E';
    }
    if ((uint64_t)data >= end) return 'H';
    if ((uint64_t)data > off) return 'P';
    off_t hole = lseek(fd,data,SEEK_HOLE);
    if (hole < 0) { *error = errno; return 'E'; }
    return (uint64_t)hole >= end ? 'D' : 'P';
#else
    (void)fd; (void)size; (void)off; *error = ENOTSUP; return 'E';
#endif
}

/* The part file for global part number `part` of the disk, its size and the set it belongs to (NULL for a single-file disk). */
static int part_path(const Disk *d, size_t part, char path[PATH_MAX], uint64_t *size, const Set **set)
{
    *set = NULL;
    if (!d->nsets) {
        if (!d->file[0] || part) return -1;
        snprintf(path,PATH_MAX,"%s",d->file);
        *size = UINT64_MAX;
        return 0;
    }
    for (size_t i = 0; i < d->nsets; ++i) {
        const Set *s = &d->sets[i];
        if (part < s->first || part - s->first >= s->g.count) continue;
        *set = s;
        *size = stripe_part_size(&s->g,part - s->first);
        return path_make(path,s->dir,"%s-%zu.img",s->prefix,part - s->first);
    }
    return -1;
}

/* One map line for the failed read at `off` of `part`: the block itself, two blocks each side, and the same offset of every part of its set. */
static void map_line(const Disk *d, unsigned unit, size_t part, uint64_t off, char *out, size_t cap)
{
    char path[PATH_MAX];
    uint64_t size;
    const Set *set;
    if (part_path(d,part,path,&size,&set)) {
        snprintf(out,cap,"hosterr-map disk=vd%c part=%zu off=0x%" PRIx64 " state=unmapped-part (no part file registered for it)",'a'+(int)unit,part,off);
        return;
    }
    int fd = open(path,O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        snprintf(out,cap,"hosterr-map disk=vd%c part=%zu off=0x%" PRIx64 " file=%s state=open-failed errno=%d",'a'+(int)unit,part,off,path,errno);
        return;
    }
    struct stat st;
    if (fstat(fd,&st)) { st.st_size = -1; st.st_blocks = -1; }
    if (size == UINT64_MAX) size = st.st_size > 0 ? (uint64_t)st.st_size : 0;
    uint64_t blk = off/BLOCK*BLOCK;
    int error = 0;
    char self = block_state(fd,size,blk,&error), nb[4];
    static const int step[4] = {-2,-1,1,2};
    for (int i = 0; i < 4; ++i) {
        uint64_t back = (uint64_t)(step[i] < 0 ? -step[i] : step[i])*BLOCK;
        nb[i] = step[i] < 0 && blk < back ? '-' : block_state(fd,size,step[i] < 0 ? blk-back : blk+back,&error);
    }
    close(fd);
    char row[ROW_MAX+1] = "";
    if (set) {
        size_t n = set->g.count < ROW_MAX ? set->g.count : ROW_MAX;
        for (size_t i = 0; i < n; ++i) {
            char other[PATH_MAX];
            uint64_t other_size;
            const Set *ignored;
            int rfd = !part_path(d,set->first+i,other,&other_size,&ignored) ? open(other,O_RDONLY | O_CLOEXEC | O_NONBLOCK) : -1;
            if (rfd < 0) { row[i] = 'E'; continue; }
            row[i] = block_state(rfd,other_size,blk,&error);
            close(rfd);
        }
        row[n] = 0;
    }
    const char *state = self == 'H' ? "hole" : self == 'D' ? "mapped" : self == 'P' ? "partial" : self == '-' ? "beyond-file" : "seek-failed";
    snprintf(out,cap,"hosterr-map disk=vd%c part=%zu file=%s off=0x%" PRIx64 " blk=%" PRIu64 " state=%s nb=-2:%c,-1:%c,+1:%c,+2:%c row=%s "
             "st_blocks=%lld st_size=%lld seek_errno=%d",
             'a'+(int)unit,part,path,off,blk/BLOCK,state,nb[0],nb[1],nb[2],nb[3],*row ? row : "-",
             (long long)st.st_blocks,(long long)st.st_size,error);
}

bool hosterr_line(Ring *ring, const char *text)
{
    static const char tag[] = "ps5: blk hosterr disk=vd";
    const char *p = strstr(text,tag);
    char letter, op[8];
    unsigned part;
    uint64_t off;
    if (!p) return false;
    if (sscanf(p+sizeof(tag)-1-2,"vd%c n=%*u part=%u op=%7s off=0x%" SCNx64,&letter,&part,op,&off) != 4) return false;
    if (strcmp(op,"read") || letter < 'a' || letter >= 'a'+DISKS) return true;   /* a write line: nothing to map (summary and fsync lines have no offset and do not parse) */
    uint64_t key = (uint64_t)(unsigned char)letter | (uint64_t)part << 8 | off/BLOCK << 24 | UINT64_C(1) << 63;
    char line[PATH_MAX+1024];                    /* log_line clips it to the ring's line size */
    pthread_mutex_lock(&lock);
    bool again = false;
    for (size_t i = 0; i < SEEN; ++i) again |= seen[i] == key;
    if (again || !budget) { pthread_mutex_unlock(&lock); return true; }
    --budget;
    seen[seen_head++ % SEEN] = key;
    map_line(&disks[letter-'a'],(unsigned)(letter-'a'),part,off,line,sizeof(line));
    pthread_mutex_unlock(&lock);
    log_line(ring,"manager","info",line);
    return true;
}
