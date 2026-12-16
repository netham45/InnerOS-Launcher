/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "root.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define ROOT_STAGE IO_ROOT_STRIPES ".new"
#define SET_CAPACITY (IO_RECIPE_CAPACITY - 4096)
#define SET_PREFIX "part"
#define ROOT_WRITTEN "root.written"

typedef struct { uint64_t start, bytes; StripeGeometry shape; size_t first; } RootSet;
struct RootDisk {
    uint64_t size;
    int legacy;
    size_t count, opened;
    RootSet *sets;
    int *fds;
    uint64_t **words;           /* the 'written' sidecar's bits per part (NULL: no sidecar): blocks it does not list read as zeros */
    PaList list;
};

bool root_sets_valid(json_object *sets, uint64_t gib)
{
    if (!json_object_is_type(sets,json_type_array) || !json_object_array_length(sets)) return false;
    uint64_t remaining = gib * IO_GIB;
    for (size_t i = 0; i < json_object_array_length(sets); ++i) {
        uint64_t bytes, unit;
        if (stripe_read_layout(json_object_array_get_idx(sets,i),&bytes,&unit) || bytes > remaining) return false;
        remaining -= bytes;
    }
    return remaining == 0;
}

json_object *root_single_set(uint64_t gib)
{
    json_object *sets = json_object_new_array();
    json_object_array_add(sets,stripe_layout(gib*IO_GIB,IO_ROOT_STRIPE_BYTES));
    return sets;
}

static int directory(const char *path)
{
    struct stat st;
    if (lstat(path,&st)) return -1;
    if (!S_ISDIR(st.st_mode)) { errno = ENOTDIR; return -1; }
    return 0;
}

int root_recipe(char *text, size_t capacity, const char *dir, json_object *sets, size_t *parts)
{
    char root[PATH_MAX], set[PATH_MAX];
    if (path_make(root,dir,IO_ROOT_STRIPES) || (text && directory(root))) return -1;
    size_t used = 0, count = 0;
    for (size_t i = 0; i < json_object_array_length(sets); ++i) {
        uint64_t bytes, unit;
        if (stripe_read_layout(json_object_array_get_idx(sets,i),&bytes,&unit)) return -1;
        StripeGeometry g;
        if (path_make(set,root,"set-%zu",i) || stripe_geometry(bytes,unit,&g)) return -1;
        if (i) {
            if (used+1 >= capacity) { errno = E2BIG; return -1; }
            if (text) text[used] = '+';
            ++used;
        }
        int n = stripe_recipe_set(text ? text+used : NULL,capacity-used,set,SET_PREFIX,bytes,unit);
        if (n < 0 || (text && stripe_validate(set,SET_PREFIX,&g,false))) return -1;
        used += (size_t)n;
        count += g.count;
    }
    if (!count) { errno = EINVAL; return -1; }
    if (parts) *parts = count;
    return (int)used;
}

int root_check_fit(const char *dir, json_object *sets)
{
    size_t count;
    return root_recipe(NULL,SET_CAPACITY,dir,sets,&count) < 0 || stripe_fds(count) ? -1 : 0;
}

int root_written_path(char out[PATH_MAX], const char *dir)
{
    return path_make(out,dir,ROOT_WRITTEN);
}

/* The part files of the root disk in the order the core sees them (and the sidecar lists them): set 0's parts, set 1's, ..., or the single legacy image. */
int root_part_list(const char *dir, json_object *sets, uint64_t gib, PaList *list)
{
    char path[PATH_MAX], root[PATH_MAX], set[PATH_MAX];
    if (!sets) return path_make(path,dir,IO_ROOT_IMAGE) || pa_list_add(list,path,gib*IO_GIB) ? -1 : 0;
    if (path_make(root,dir,IO_ROOT_STRIPES)) return -1;
    for (size_t i = 0; i < json_object_array_length(sets); ++i) {
        uint64_t bytes, unit;
        StripeGeometry g;
        if (stripe_read_layout(json_object_array_get_idx(sets,i),&bytes,&unit) || stripe_geometry(bytes,unit,&g) ||
            path_make(set,root,"set-%zu",i)) return -1;
        for (size_t j = 0; j < g.count; ++j)
            if (path_make(path,set,SET_PREFIX "-%zu.img",j) || pa_list_add(list,path,stripe_part_size(&g,j))) return -1;
    }
    return list->n ? 0 : (errno = EINVAL, -1);
}

/* Allocate the root disk's holes with the BFS ioctl: new (sparse, nothing written) or existing (core stopped; keeps or seeds the sidecar). */
int root_preallocate(Manager *m, const char *name, const char *dir, json_object *sets, uint64_t gib, bool existing)
{
    PaList list = {0};
    char side[PATH_MAX];
    int rc = -1;
    if (!root_part_list(dir,sets,gib,&list) && !root_written_path(side,dir))
        rc = existing ? prealloc_existing(m->ring,name,side,list.part,list.n) : prealloc_new(m->ring,name,side,list.part,list.n);
    int err = errno;
    pa_list_free(&list);
    errno = err;
    return rc;
}

static int make_set(const char *set, uint64_t bytes)
{
    StripeGeometry g;
    if (stripe_geometry(bytes,IO_ROOT_STRIPE_BYTES,&g) || mkdir(set,0700)) return -1;
    char file[PATH_MAX];
    for (size_t i = 0; i < g.count; ++i)
        if (path_make(file,set,SET_PREFIX "-%zu.img",i) || image_allocate(file,stripe_part_size(&g,i),NULL)) return -1;
    return sync_parent(file);
}

static int make_root(const char *root, uint64_t bytes)
{
    char set[PATH_MAX];
    if (path_make(set,root,"set-0") || mkdir(root,0700) || make_set(set,bytes)) return -1;
    return sync_parent(set) || sync_parent(root) ? -1 : 0;
}

int root_create(const char *dir, uint64_t gib, bool striped)
{
    char path[PATH_MAX];
    if (path_make(path,dir,striped ? IO_ROOT_STRIPES : IO_ROOT_IMAGE)) return -1;
    /* The image is sparse, but guest writes fill it without the manager seeing them. */
    if (gib > INT64_MAX / IO_GIB || volume_reserve_check(dir,gib*IO_GIB)) { if (gib > INT64_MAX / IO_GIB) errno = EFBIG; return -1; }
    return striped ? make_root(path,gib*IO_GIB) : image_allocate(path,gib*IO_GIB,NULL);
}

static int remove_root_dir(const char *root)
{
    int fd = open(root,O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT ? 0 : -1;
    DIR *d = fdopendir(fd);
    if (!d) { int err = errno; close(fd); errno = err; return -1; }
    for (;;) {
        errno = 0;
        struct dirent *e = readdir(d);
        if (!e) break;
        const char *name = e->d_name;
        if (!strcmp(name,".") || !strcmp(name,"..")) continue;
        size_t digits = !strncmp(name,"set-",4) ? strspn(name+4,"0123456789") : 0;
        if (!digits || (name[4+digits] && strcmp(name+4+digits,".new"))) { errno = EINVAL; break; }
        char set[PATH_MAX];
        if (path_make(set,root,"%s",name) || stripe_remove(set)) break;
    }
    int err = errno;
    closedir(d);
    if (err) { errno = err; return -1; }
    return rmdir(root);
}

int root_remove(const char *dir)
{
    char path[PATH_MAX];
    if (path_make(path,dir,ROOT_STAGE) || remove_root_dir(path) ||
        path_make(path,dir,IO_ROOT_STRIPES) || remove_root_dir(path)) return -1;
    return 0;
}

/* save_json can fail on the directory fsync after the rename. In that case
 * keep the published parts if the on-disk configuration now names them. */
static bool config_names_sets(const char *yaml, size_t count)
{
    char error[IO_ERROR];
    json_object *cfg = yaml_parse(yaml,error), *sets = field(field(cfg,"storage"),IO_ROOT_SETS);
    bool names = !cfg || (json_object_is_type(sets,json_type_array) && json_object_array_length(sets) == count);
    json_object_put(cfg);
    return names;
}

/* The sidecar of a disk that grows: the old parts' bits and complete flags kept, the new set's parts not written (they are new sparse files), written as root.written.new beside the old one
 * and renamed over it once the new configuration is saved.  A crash between the two is repaired when the session starts (session.c promotes a valid .new). */
typedef struct { PaList old; uint64_t **words; unsigned char *complete; bool have; } GrowSide;

static void grow_side_free(GrowSide *g)
{
    if (g->words) for (size_t i = 0; i < g->old.n; ++i) free(g->words[i]);
    free(g->words); free(g->complete);
    pa_list_free(&g->old);
    *g = (GrowSide){0};
}

static int grow_side_read(GrowSide *g, const char *dir, json_object *old_sets)
{
    char side[PATH_MAX];
    if (root_written_path(side,dir) || root_part_list(dir,old_sets,0,&g->old)) return -1;
    struct stat st;
    if (lstat(side,&st)) return errno == ENOENT ? 0 : -1;
    g->words = calloc(g->old.n,sizeof(*g->words));
    g->complete = calloc(g->old.n,1);
    if (!g->words || !g->complete) return -1;
    if (pa_side_check(side,g->old.part,g->old.n,g->complete,g->words) != PA_SIDE_OK) { errno = EINVAL; return -1; }
    g->have = true;
    return 0;
}

static int grow_side_write(GrowSide *g, const char *dir, const char *stage, uint64_t bytes)
{
    char side[PATH_MAX], file[PATH_MAX];
    StripeGeometry geometry;
    if (!g->have) return 0;
    if (stripe_geometry(bytes,IO_ROOT_STRIPE_BYTES,&geometry) || path_make(side,dir,ROOT_WRITTEN ".new")) return -1;
    size_t old = g->old.n, total = old+geometry.count;
    PaList list = {0};
    uint64_t **words = calloc(total,sizeof(*words));
    unsigned char *complete = calloc(total,1);
    int rc = -1;
    if (!words || !complete) goto done;
    for (size_t i = 0; i < old; ++i) {
        if (pa_list_add(&list,g->old.part[i].path,g->old.part[i].size)) goto done;
        words[i] = g->words[i]; complete[i] = g->complete[i];
    }
    for (size_t j = 0; j < geometry.count; ++j)
        if (path_make(file,stage,SET_PREFIX "-%zu.img",j) || pa_list_add(&list,file,stripe_part_size(&geometry,j))) goto done;
    rc = pa_side_write(side,list.part,total,words,complete);
done:;
    int err = errno;
    free(words); free(complete);
    pa_list_free(&list);
    errno = err;
    return rc;
}

int root_grow(const char *dir, json_object *cfg, uint64_t add_gib, const char *yaml, const char **step)
{
    json_object *storage = field(cfg,"storage"), *sets = field(storage,IO_ROOT_SETS);
    size_t next = json_object_array_length(sets);
    *step = "validate striped root disk";
    char root[PATH_MAX], stage[PATH_MAX], target[PATH_MAX], side[PATH_MAX], side_new[PATH_MAX];
    if (path_make(root,dir,IO_ROOT_STRIPES) || directory(root) ||
        path_make(stage,root,"set-%zu.new",next) || path_make(target,root,"set-%zu",next) ||
        root_written_path(side,dir) || path_make(side_new,dir,ROOT_WRITTEN ".new")) return -1;
    *step = "check free space for the new stripe set";
    if (add_gib > INT64_MAX / IO_GIB || volume_reserve_check(dir,add_gib*IO_GIB)) return -1;
    GrowSide grown = {0};
    *step = "read the root disk's written-map";
    if (grow_side_read(&grown,dir,sets)) { int err = errno; grow_side_free(&grown); errno = err; return -1; }
    json_object_array_add(sets,stripe_layout(add_gib*IO_GIB,IO_ROOT_STRIPE_BYTES));
    *step = "fit striped root disk in the session recipe";
    if (root_check_fit(dir,sets)) goto fail;
    *step = "stage root stripe set";
    /* Neither path can be referenced by the persisted configuration yet. */
    if (stripe_remove(stage) || stripe_remove(target)) goto fail;
    if (make_set(stage,add_gib*IO_GIB)) goto fail;
    *step = "stage the written-map of the grown disk";
    if (grow_side_write(&grown,dir,stage,add_gib*IO_GIB)) goto fail;
    *step = "publish root stripe set";
    if (rename(stage,target) || sync_parent(target)) goto fail;
    *step = "save installation configuration";
    {
        int saved = save_json(yaml,cfg);
        if (!saved || config_names_sets(yaml,next+1)) {
            /* The configuration names the new set: the new written-map goes live (a failed rename is repaired at the next session start). */
            if (grown.have && !rename(side_new,side)) sync_parent(side);
            grow_side_free(&grown);
            return saved ? -1 : 0;
        }
    }
fail:;
    int err = errno;
    unlink(side_new);
    grow_side_free(&grown);
    stripe_remove(stage); stripe_remove(target); sync_parent(target);
    errno = err;
    return -1;
}

static int open_image(const char *path, bool writable, uint64_t size, bool stripe)
{
    int fd = open(path,(writable ? O_RDWR : O_RDONLY) | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return -1;
    struct stat st;
    int err = fstat(fd,&st) ? errno :
        !S_ISREG(st.st_mode) || (uint64_t)st.st_size != size || (stripe && st.st_nlink != 1) ? EINVAL : 0;
    if (!err) return fd;
    close(fd); errno = err; return -1;
}

static RootDisk *open_root(const char *path, json_object *sets, uint64_t size, bool writable)
{
    RootDisk *disk = calloc(1,sizeof(*disk));
    if (!disk) return NULL;
    disk->legacy = -1;
    disk->size = size;
    if (!sets) {
        disk->legacy = open_image(path,writable,size,false);
        if (disk->legacy >= 0) return disk;
        goto fail;
    }
    if (directory(path)) goto fail;
    disk->count = json_object_array_length(sets);
    disk->sets = calloc(disk->count,sizeof(*disk->sets));
    if (!disk->sets) goto fail;
    size_t parts = 0;
    uint64_t start = 0;
    for (size_t i = 0; i < disk->count; ++i) {
        RootSet *s = &disk->sets[i];
        uint64_t unit;
        if (stripe_read_layout(json_object_array_get_idx(sets,i),&s->bytes,&unit) || s->bytes > size-start) goto fail;
        s->start = start;
        s->first = parts;
        if (stripe_geometry(s->bytes,unit,&s->shape)) goto fail;
        parts += s->shape.count;
        start += s->bytes;
    }
    if (start != size) { errno = EINVAL; goto fail; }
    if (stripe_fds(parts) || parts > SIZE_MAX/sizeof(*disk->fds)) goto fail;
    disk->fds = malloc(parts*sizeof(*disk->fds));
    if (!disk->fds) goto fail;
    for (size_t i = 0; i < disk->count; ++i) {
        char set[PATH_MAX], part[PATH_MAX];
        if (path_make(set,path,"set-%zu",i) || directory(set)) goto fail;
        for (size_t p = 0; p < disk->sets[i].shape.count; ++p) {
            if (path_make(part,set,SET_PREFIX "-%zu.img",p)) goto fail;
            int fd = open_image(part,writable,stripe_part_size(&disk->sets[i].shape,p),true);
            if (fd < 0) goto fail;
            disk->fds[disk->opened++] = fd;
        }
    }
    return disk;
fail:;
    int err = errno;
    root_close(disk); errno = err;
    return NULL;
}

/* Attach the disk's 'written' sidecar if there is one: reads then return zeros for blocks it does not list (BFS would fail them). A sidecar that does not describe these files refuses the open. */
static int attach_written(RootDisk *disk, const char *dir, json_object *sets, uint64_t size)
{
    char side[PATH_MAX];
    struct stat st;
    if (root_written_path(side,dir)) return -1;
    if (lstat(side,&st)) return errno == ENOENT ? 0 : -1;
    PaList list = {0};
    uint64_t **words = NULL;
    unsigned char *complete = NULL;
    int rc = -1, err = EINVAL;
    if (root_part_list(dir,sets,size/IO_GIB,&list)) { err = errno; goto done; }
    words = calloc(list.n,sizeof(*words));
    complete = calloc(list.n,1);
    if (!words || !complete) { err = ENOMEM; goto done; }
    if (pa_side_check(side,list.part,list.n,complete,words) != PA_SIDE_OK) goto done;
    disk->words = words; disk->list = list;
    words = NULL; list = (PaList){0};
    rc = 0;
done:
    if (words) for (size_t i = 0; i < list.n; ++i) free(words[i]);
    free(words); free(complete);
    pa_list_free(&list);
    if (rc) errno = err;
    return rc;
}

RootDisk *root_open(const char *dir, json_object *sets, uint64_t size, bool writable)
{
    char path[PATH_MAX];
    if ((sets && root_check_fit(dir,sets)) || path_make(path,dir,sets ? IO_ROOT_STRIPES : IO_ROOT_IMAGE)) return NULL;
    RootDisk *disk = open_root(path,sets,size,writable);
    if (disk && attach_written(disk,dir,sets,size)) {
        int err = errno;
        root_close(disk); errno = err;
        return NULL;
    }
    return disk;
}

void root_close(RootDisk *disk)
{
    if (!disk) return;
    if (disk->legacy >= 0) close(disk->legacy);
    for (size_t i = 0; i < disk->opened; ++i) close(disk->fds[i]);
    if (disk->words) for (size_t i = 0; i < disk->list.n; ++i) free(disk->words[i]);
    free(disk->words); pa_list_free(&disk->list);
    free(disk->fds); free(disk->sets); free(disk);
}

int root_sync(const RootDisk *disk)
{
    if (disk->legacy >= 0) return fsync(disk->legacy);
    for (size_t i = 0; i < disk->opened; ++i)
        if (fsync(disk->fds[i])) return -1;
    return 0;
}

/* Read from one part file; with a sidecar the blocks it does not list as written are zeros and never read (BFS fails an allocated block nobody wrote). */
static int read_part(const RootDisk *disk, size_t part, int fd, uint64_t off, unsigned char *p, size_t len)
{
    if (!disk->words) return lseek(fd,(off_t)off,SEEK_SET) < 0 || fd_read(fd,p,len) ? -1 : 0;
    while (len) {
        uint64_t block = off/PA_BLOCK;
        size_t n = (size_t)(PA_BLOCK - off%PA_BLOCK);
        if (n > len) n = len;
        if (disk->words[part][block/32] >> ((block%32)*2) & 1) {
            if (lseek(fd,(off_t)off,SEEK_SET) < 0 || fd_read(fd,p,n)) return -1;
        } else memset(p,0,n);
        p += n; off += n; len -= n;
    }
    return 0;
}

static int transfer(const RootDisk *disk, uint64_t at, void *buf, size_t n, bool write)
{
    if (at > disk->size || n > disk->size-at) { errno = EINVAL; return -1; }
    unsigned char *p = buf;
    while (n) {
        int fd = disk->legacy;
        uint64_t off = at;
        size_t len = n, part = 0;
        if (fd < 0) {
            size_t lo = 0, hi = disk->count;
            while (lo+1 < hi) {
                size_t mid = lo + (hi-lo)/2;
                if (disk->sets[mid].start <= at) lo = mid;
                else hi = mid;
            }
            const RootSet *s = &disk->sets[lo];
            uint64_t unit = s->shape.unit, relative = at - s->start, stripe = relative/unit;
            uint64_t delta = relative % unit;
            off = (stripe/s->shape.count)*unit + delta;
            part = s->first + stripe%s->shape.count;
            fd = disk->fds[part];
            if (len > unit-delta) len = unit-delta;
        }
        if (write) { if (io_write_bfs_safe(fd,p,len,(off_t)off)) return -1; }
        else if (read_part(disk,part,fd,off,p,len)) return -1;
        p += len; at += len; n -= len;
    }
    return 0;
}

int root_read(const RootDisk *disk, uint64_t at, void *buf, size_t len)
{
    return transfer(disk,at,buf,len,false);
}

int root_write(const RootDisk *disk, uint64_t at, const void *buf, size_t len)
{
    return transfer(disk,at,(void *)buf,len,true);
}

#if defined(SEEK_DATA) && defined(SEEK_HOLE)
typedef struct { uint64_t at, end, logical; size_t part; } Cursor;

static int next_data(int fd, uint64_t size, Cursor *c)
{
    if (c->at >= size) return 0;
    off_t data = lseek(fd,(off_t)c->at,SEEK_DATA);
    if (data < 0) return errno == ENXIO ? 0 : -1;
    off_t hole = lseek(fd,data,SEEK_HOLE);
    if (hole < 0) return -1;
    if ((uint64_t)data < c->at || hole <= data || (uint64_t)hole > size) { errno = EIO; return -1; }
    c->at = (uint64_t)data; c->end = (uint64_t)hole;
    return 1;
}

static bool seek_unsupported(void)
{
    return errno == EINVAL || errno == ENOTSUP || errno == ENOSYS;
}

static uint64_t logical(const RootSet *s, const Cursor *c)
{
    uint64_t unit = s->shape.unit;
    return s->start + ((c->at/unit)*s->shape.count + c->part)*unit + c->at%unit;
}

static void sink(Cursor *heap, size_t n, size_t i)
{
    Cursor entry = heap[i];
    for (size_t child; (child=2*i+1)<n; i=child) {
        if (child+1 < n && heap[child+1].logical < heap[child].logical) ++child;
        if (entry.logical <= heap[child].logical) break;
        heap[i] = heap[child];
    }
    heap[i] = entry;
}

static int scan_set(const RootDisk *disk, const RootSet *s, Cursor *heap, RootExtent visit, void *ctx)
{
    size_t n = 0;
    for (size_t i = 0; i < s->shape.count; ++i) {
        Cursor c = {.part=i};
        int found = next_data(disk->fds[s->first+i],stripe_part_size(&s->shape,i),&c);
        if (found < 0) return -1;
        if (found) { c.logical = logical(s,&c); heap[n++] = c; }
    }
    for (size_t i = n/2; i; --i) sink(heap,n,i-1);
    /* A k-way merge emits logical extents in order, skipping holes without
     * iterating over empty stripes. */
    while (n) {
        Cursor c = heap[0];
        uint64_t len = s->shape.unit - c.at%s->shape.unit;
        if (len > c.end-c.at) len = c.end-c.at;
        if (visit(ctx,c.logical,len)) return -1;
        c.at += len;
        int found = c.at < c.end ? 1 : next_data(disk->fds[s->first+c.part],stripe_part_size(&s->shape,c.part),&c);
        if (found < 0) return -1;
        if (found) { c.logical = logical(s,&c); heap[0] = c; }
        else heap[0] = heap[--n];
        if (n) sink(heap,n,0);
    }
    return 0;
}
#endif

int root_scan(const RootDisk *disk, unsigned char *buf, size_t cap, RootExtent visit, void *ctx)
{
#if defined(SEEK_DATA) && defined(SEEK_HOLE)
    if (disk->legacy >= 0) {
        Cursor c = {0};
        int found = next_data(disk->legacy,disk->size,&c);
        if (found >= 0 || !seek_unsupported()) {
            while (found > 0) {
                if (visit(ctx,c.at,c.end-c.at)) return -1;
                c.at = c.end;
                found = next_data(disk->legacy,disk->size,&c);
            }
            return found;
        }
    } else {
        size_t max = 0;
        bool supported = true;
        for (size_t i = 0; supported && i < disk->count; ++i) {
            const RootSet *s = &disk->sets[i];
            if (max < s->shape.count) max = s->shape.count;
            for (size_t p = 0; p < s->shape.count; ++p) {
                Cursor test = {0};
                if (next_data(disk->fds[s->first+p],stripe_part_size(&s->shape,p),&test) >= 0) continue;
                if (!seek_unsupported()) return -1;
                supported = false; break;
            }
        }
        if (supported) {
            Cursor *heap = malloc(max*sizeof(*heap));
            if (!heap) return -1;
            int rc = 0;
            for (size_t i = 0; !rc && i < disk->count; ++i) rc = scan_set(disk,&disk->sets[i],heap,visit,ctx);
            free(heap);
            return rc;
        }
    }
#endif
    static const unsigned char zero[4096];
    for (uint64_t at = 0; at < disk->size;) {
        size_t n = disk->size-at > cap ? cap : (size_t)(disk->size-at);
        if (root_read(disk,at,buf,n)) return -1;
        for (size_t i = 0; i < n;) {
            size_t take = n-i > sizeof(zero) ? sizeof(zero) : n-i;
            if (memcmp(buf+i,zero,take) && visit(ctx,at+i,take)) return -1;
            i += take;
        }
        at += n;
    }
    return 0;
}

typedef struct { RootDisk *from, *to; unsigned char *buf; size_t cap; } Copy;

static int copy_extent(void *ctx, uint64_t at, uint64_t len)
{
    Copy *c = ctx;
    while (len) {
        size_t n = len > c->cap ? c->cap : (size_t)len;
        if (root_read(c->from,at,c->buf,n) || root_write(c->to,at,c->buf,n)) return -1;
        at += n; len -= n;
    }
    return 0;
}

int root_convert(const char *dir, json_object *cfg, const char *yaml, const char **step)
{
    char legacy[PATH_MAX], target[PATH_MAX], stage[PATH_MAX];
    *step = "check root disk layout";
    if (path_make(legacy,dir,IO_ROOT_IMAGE) || path_make(target,dir,IO_ROOT_STRIPES) || path_make(stage,dir,ROOT_STAGE)) return -1;
    json_object *storage = field(cfg,"storage"), *sets = field(storage,IO_ROOT_SETS);
    uint64_t gib = json_object_get_int64(field(storage,"disk_gib")), bytes = gib*IO_GIB;
    if (sets) {
        RootDisk *committed = root_open(dir,sets,bytes,false);
        if (!committed) return -1;
        root_close(committed);
        if (remove_root_dir(stage) || (unlink(legacy) && errno != ENOENT)) return -1;
        return sync_parent(legacy);
    }
    sets = root_single_set(gib);
    json_object_object_add(storage,IO_ROOT_SETS,sets);
    *step = "fit striped root disk in the session recipe";
    if (root_check_fit(dir,sets)) return -1;
    *step = "clear an interrupted conversion";
    if (remove_root_dir(stage) || remove_root_dir(target)) return -1;
    *step = "open legacy root image";
    RootDisk *source = open_root(legacy,NULL,bytes,false), *dest = NULL;
    unsigned char *buf = NULL;
    bool published = false, kept = false;
    int rc = -1;
    if (!source || attach_written(source,dir,NULL,bytes)) goto done;      /* a preallocated legacy image reads through its written-map */
    *step = "check free space for conversion";
    struct stat st;
    if (fstat(source->legacy,&st)) goto done;
    if (volume_reserve_check(dir,(uint64_t)st.st_blocks*512)) goto done;
    *step = "stage striped root disk";
    if (make_root(stage,bytes)) goto done;
    dest = open_root(stage,sets,bytes,true);
    buf = malloc(65536);
    if (!dest || !buf) goto done;
    *step = "copy sparse root image";
    Copy copy = {source,dest,buf,65536};
    if (root_scan(source,buf,copy.cap,copy_extent,&copy) || root_sync(dest)) goto done;
    *step = "publish striped root disk";
    if (rename(stage,target)) goto done;
    published = true;
    if (sync_parent(target)) goto done;
    *step = "save installation configuration";
    if (save_json(yaml,cfg)) { kept = config_names_sets(yaml,1); goto done; }
    kept = true;
    *step = "remove the legacy root image";
    if (unlink(legacy) || sync_parent(legacy)) goto done;
    {   /* the new parts are sparse files: the legacy image's written-map is of no use */
        char side[PATH_MAX];
        if (!root_written_path(side,dir)) prealloc_side_remove(side);
    }
    rc = 0;
done:;
    int err = errno;
    free(buf); root_close(dest); root_close(source);
    if (!kept) { remove_root_dir(published ? target : stage); sync_parent(target); }
    errno = err;
    return rc;
}
