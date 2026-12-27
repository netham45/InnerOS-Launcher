/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "root.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#ifdef INNEROS_PS5
#include <sys/syscall.h>

/* The SDK's *at stubs return the raw FreeBSD result: carry indicates an
 * errno in rax, not a successful (possibly small) file descriptor. */
static int fs_at_syscall(long number, int dir, const char *path, long arg, int flags)
{
    register long r10 __asm__("r10") = flags;
    unsigned char failed;
    __asm__ volatile("syscall\n\tsetc %1"
                     : "+a"(number), "=qm"(failed), "+d"(arg)
                     : "D"((long)dir), "S"(path), "r"(r10)
                     : "rcx", "r11", "cc", "memory");
    if (!failed) return (int)number;
    errno = (int)number;
    return -1;
}
#endif

int fs_openat(int parent, const char *name, int flags)
{
#ifdef INNEROS_PS5
    return fs_at_syscall(SYS_openat,parent,name,flags,0);
#else
    return openat(parent,name,flags);
#endif
}

static int open_install_dir(int parent, const char *name)
{
    return fs_openat(parent,name,O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
}

static int stat_install_swap(int dir, struct stat *st)
{
#ifdef INNEROS_PS5
    return fs_at_syscall(SYS_fstatat,dir,IO_SWAP_IMAGE,(long)st,AT_SYMLINK_NOFOLLOW);
#else
    return fstatat(dir,IO_SWAP_IMAGE,st,AT_SYMLINK_NOFOLLOW);
#endif
}

static int unlink_install_file(int dir, const char *name)
{
#ifdef INNEROS_PS5
    return fs_at_syscall(SYS_unlinkat,dir,name,0,0);
#else
    return unlinkat(dir,name,0);
#endif
}

static void storage_progress(Manager *m, const char *step, uint64_t done, uint64_t total)
{
    pthread_mutex_lock(&m->lock);
    m->storage_step = step; m->storage_done = done; m->storage_total = total;
    pthread_mutex_unlock(&m->lock);
}

static int reserve_image(int fd, uint64_t len, Manager *m, uint64_t prior, uint64_t total)
{
    static unsigned char zeros[256 * 1024];
    const uint64_t interval = UINT64_C(64) * 1024 * 1024;
    uint64_t done = 0;
#if defined(INNEROS_PS5) || defined(IO_NO_FALLOCATE)
    /* posix_fallocate is syscall 530, nosys on PS5 10.60: it raises SIGSYS. Never call it there. */
    bool zero_fill = true;
#else
    bool zero_fill = false;
#endif
    while (done < len) {
        uint64_t end = len-done > interval ? done+interval : len;
        if (!zero_fill) {
            int error = posix_fallocate(fd,(off_t)done,(off_t)(end-done));
            if (error < 0) error = errno; /* The PS5 SDK exposes the raw syscall. */
            if (!error) done = end;
            else if (error != ENOSYS && error != EOPNOTSUPP) return error;
            else {
                zero_fill = true;
            }
        }
        /* A sparse swap image can run out of host space during guest writeback. */
        while (done < end) {
            size_t n = end-done > sizeof(zeros) ? sizeof(zeros) : (size_t)(end-done);
            /* Each call must stay in one aligned 64 KiB BFS block; the helper splits the 256 KiB buffer. */
            if (io_write_bfs_safe(fd,zeros,n,(off_t)done)) return errno;
            done += n;
        }
        storage_progress(m,"allocating swap",prior+done,total);
    }
    return 0;
}

static int allocate_image(const char *path, uint64_t len, Manager *reserve, uint64_t prior, uint64_t total)
{
    if (len > INT64_MAX) { errno = EFBIG; return -1; }
    if (reserve) {
        char parent[PATH_MAX]; strcpy(parent,path);
        char *slash = strrchr(parent,'/');
        if (!slash) { errno = EINVAL; return -1; }
        *slash = 0;
        if (volume_reserve_check(parent,len)) return -1;
    }
    int fd = open(path,O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,0600);
    if (fd < 0) return -1;
    int err = reserve ? reserve_image(fd,len,reserve,prior,total) : (ftruncate(fd,(off_t)len) ? errno : 0);
    if (!err && fsync(fd)) err = errno;
    if (close(fd) && !err) err = errno;
    if (err) { unlink(path); errno = err; return -1; }
    return 0;
}

int image_allocate(const char *path, uint64_t len, Manager *reserve)
{
    return allocate_image(path,len,reserve,0,len);
}

static int present(const char *path)
{
    struct stat st;
    return !lstat(path,&st) ? 1 : errno == ENOENT ? 0 : -1;
}

/* A layout's part size is the largest a part file may be, in bytes: IO_STRIPE_PART_MAX (8 GiB, what every layout before disk_stripe_v2 used, so a layout without a "part" field means it) or
 * any size from IO_STRIPE_PART_SMALL (2 GiB: two of the 1 GiB map windows Sony's BFS keeps per file, docs/PS5_SWAP_LATENCY.md in the core) up to it.  The part count is ceil(bytes / part), at
 * least eight.  The count is what the core checks: it accepts every count from that of 8 GiB parts to that of 2 GiB parts. */
int stripe_geometry(uint64_t bytes, uint64_t unit, uint64_t part, StripeGeometry *g)
{
    if (unit != 65536 && unit != 262144 && unit != 1048576) { errno = EINVAL; return -1; }
    if (part < IO_STRIPE_PART_SMALL || part > IO_STRIPE_PART_MAX || part % unit) { errno = EINVAL; return -1; }
    uint64_t stripes = bytes / unit;
    if (!stripes || bytes % unit || bytes > INT64_MAX) { errno = EINVAL; return -1; }
    uint64_t count = 1 + (bytes - 1) / part;
    if (count < IO_STRIPE_MIN_PARTS) count = IO_STRIPE_MIN_PARTS;
    if (count > stripes) { errno = EINVAL; return -1; }
    *g = (StripeGeometry){.count=count,.base=stripes/count*unit,.extra=stripes%count,.unit=unit,.part=part};
    return 0;
}

/* The part size to write for a new layout: `part` when it changes the part count, else the legacy size (the same files, so the layout stays readable by a bundle without disk_stripe_v2). */
static uint64_t layout_part(uint64_t bytes, uint64_t unit, uint64_t part)
{
    StripeGeometry small, legacy;
    if (stripe_geometry(bytes,unit,part,&small) || stripe_geometry(bytes,unit,IO_STRIPE_PART_MAX,&legacy)) return part;
    return small.count == legacy.count ? IO_STRIPE_PART_MAX : part;
}

/* The part size for a new set of `bytes` that may use at most `budget` part files.  Without disk_stripe_v2 the old 8 GiB layout, as before (no budget: the old behaviour).  With it, parts of 2 GiB while that
 * stays within the budget, else the smallest part (a multiple of the stripe unit) that does: the BFS map cache is global to the volume and holds 128 files (a session that opened 160 part files wedged every
 * host write in BFS), so the part files of one session must stay under IO_PART_FILES_LIMIT.  Fails with EFBIG when even 8 GiB parts need more files than the budget. */
int stripe_new_part(const Manager *m, uint64_t bytes, size_t budget, uint64_t unit, uint64_t *part)
{
    if (!m->stripe2_ok) { *part = IO_STRIPE_PART_MAX; return 0; }
    uint64_t want = 1 + (bytes - 1) / IO_STRIPE_PART_SMALL, lowest = 1 + (bytes - 1) / IO_STRIPE_PART_MAX;
    if (!bytes || unit == 0) { errno = EINVAL; return -1; }
    if (want < IO_STRIPE_MIN_PARTS) want = IO_STRIPE_MIN_PARTS;
    if (lowest < IO_STRIPE_MIN_PARTS) lowest = IO_STRIPE_MIN_PARTS;
    if (lowest > budget) { errno = EFBIG; return -1; }
    if (want <= budget) { *part = IO_STRIPE_PART_SMALL; return 0; }
    uint64_t each = (bytes + budget - 1) / budget;
    each = (each + unit - 1) / unit * unit;
    *part = each > IO_STRIPE_PART_MAX ? IO_STRIPE_PART_MAX : each;
    return 0;
}

json_object *stripe_layout(uint64_t bytes, uint64_t stripe, uint64_t part)
{
    json_object *o = json_object_new_object();
    json_object_object_add(o,"bytes",json_object_new_int64(bytes));
    json_object_object_add(o,"stripe",json_object_new_int64(stripe));
    part = layout_part(bytes,stripe,part);
    if (part != IO_STRIPE_PART_MAX) json_object_object_add(o,"part",json_object_new_int64(part));
    return o;
}

int stripe_read_layout(json_object *layout, uint64_t *bytes, uint64_t *stripe, uint64_t *part)
{
    json_object *size = field(layout,"bytes"), *unit = field(layout,"stripe"), *max = field(layout,"part");
    if (!json_object_is_type(size,json_type_int) || !json_object_is_type(unit,json_type_int) ||
        (max && !json_object_is_type(max,json_type_int))) {
        errno = EINVAL; return -1;
    }
    *bytes = (uint64_t)json_object_get_int64(size);
    *stripe = (uint64_t)json_object_get_int64(unit);
    *part = max ? (uint64_t)json_object_get_int64(max) : IO_STRIPE_PART_MAX;
    StripeGeometry g;
    return stripe_geometry(*bytes,*stripe,*part,&g);
}

int stripe_fds(size_t count)
{
    struct rlimit limit;
    if (getrlimit(RLIMIT_NOFILE,&limit)) return -1;
    /* Leave room for stdio, platform services and other session disks. */
    if (limit.rlim_cur != RLIM_INFINITY && (limit.rlim_cur < 16 || count > limit.rlim_cur-16)) {
        errno = EMFILE; return -1;
    }
    return 0;
}

int stripe_recipe_set(char *text, size_t capacity, const char *dir, const char *name, uint64_t bytes, uint64_t unit, uint64_t part)
{
    StripeGeometry g;
    if (stripe_geometry(bytes,unit,part,&g)) return -1;
    if (strpbrk(dir,":|+@\r\n")) { errno = EINVAL; return -1; }
    int used = snprintf(text,text ? capacity : 0,"%" PRIu64 "/%" PRIu64 "@",bytes,unit);
    for (size_t i = 0; i < g.count; ++i) {
        if (used < 0 || (size_t)used >= capacity) break;
        int n = snprintf(text ? text+used : NULL,text ? capacity-(size_t)used : 0,
            "%s%s/%s-%zu.img",i ? "|" : "",dir,name,i);
        if (n < 0) return -1;
        used += n;
    }
    if (used < 0 || (size_t)used >= capacity) { errno = E2BIG; return -1; }
    return used;
}

int stripe_validate(const char *path, const char *prefix, const StripeGeometry *g, bool manifest)
{
    int fd = open(path,O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return -1;
    DIR *dir = fdopendir(fd);
    if (!dir) { int err = errno; close(fd); errno = err; return -1; }
    int rc = -1;
    for (size_t i = 0; i < g->count; ++i) {
        char name[48];
        snprintf(name,sizeof(name),"%s-%zu.img",prefix,i);
        int part = fs_openat(fd,name,O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (part < 0) goto done;
        struct stat st;
        int stat_rc = fstat(part,&st), err = errno;
        if (stat_rc) { errno = err; goto done; }
        if (!S_ISREG(st.st_mode) || st.st_nlink != 1 || (uint64_t)st.st_size != stripe_part_size(g,i)) {
            errno = EINVAL; goto done;
        }
    }
    size_t count = 0;
    for (;;) {
        errno = 0;
        struct dirent *e = readdir(dir);
        if (!e) break;
        if (strcmp(e->d_name,".") && strcmp(e->d_name,"..")) ++count;
    }
    if (!errno) {
        if (count == g->count + manifest) rc = 0;
        else errno = EINVAL;
    }
done:;
    int err = errno;
    closedir(dir);
    errno = err;
    return rc;
}

int swap_stripes(const char *path, uint64_t gib, uint64_t *stripe, uint64_t *part)
{
    struct stat st;
    if (lstat(path,&st)) return -1;
    if (!S_ISDIR(st.st_mode) || gib > IO_MAX_SWAP_GIB) { errno = EINVAL; return -1; }
    char meta[PATH_MAX];
    if (path_make(meta,path,IO_SWAP_LAYOUT)) return -1;
    json_object *layout = json_file(meta);
    uint64_t bytes, unit, max;
    int rc = stripe_read_layout(layout,&bytes,&unit,&max);
    json_object_put(layout);
    if (rc) return -1;
    if (bytes != gib*IO_GIB) { errno = EINVAL; return -1; }
    StripeGeometry g;
    if (stripe_geometry(bytes,unit,max,&g) || stripe_validate(path,"stripe",&g,true)) return -1;
    if (stripe) *stripe = unit;
    if (part) *part = max;
    return 0;
}

int stripe_remove(const char *path)
{
    int fd = open(path,O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT ? 0 : -1;
    DIR *dir = fdopendir(fd);
    if (!dir) { int err = errno; close(fd); errno = err; return -1; }
    for (;;) {
        errno = 0;
        struct dirent *e = readdir(dir);
        if (!e) break;
        if (!strcmp(e->d_name,".") || !strcmp(e->d_name,"..")) continue;
        if (unlink_install_file(fd,e->d_name) && errno != ENOENT) break;
    }
    int err = errno;
    closedir(dir);
    if (err) { errno = err; return -1; }
    return rmdir(path);
}

static int remove_swap(const char *path, bool striped)
{
    return striped ? stripe_remove(path) : unlink(path) && errno != ENOENT ? -1 : 0;
}

typedef struct { char target[PATH_MAX], stage[PATH_MAX], backup[PATH_MAX]; } SwapPaths;

static int swap_paths(SwapPaths *p, const char *root, const char *name)
{
    return path_make(p->target,root,"%s",name) || path_make(p->stage,root,"%s.new",name) ||
        path_make(p->backup,root,"%s.old",name) ? -1 : 0;
}

static int back_up_swap(const SwapPaths *p)
{
    int active = present(p->target);
    if (active <= 0) return active;
    int backed = present(p->backup);
    if (backed) { if (backed > 0) errno = EEXIST; return -1; }
    return rename(p->target,p->backup);
}

/* The intent is made durable only after preallocation. With it present,
 * recovery can finish a publication after any of the individual renames. */
static int publish_swap(Manager *m, const char *settings, const char *pending,
    uint64_t gib, bool striped, const char **step)
{
    SwapPaths stripes, legacy;
    if (swap_paths(&stripes,m->root,IO_SWAP_DIR) || swap_paths(&legacy,m->root,IO_SWAP_IMAGE)) return -1;
    const SwapPaths *desired = striped ? &stripes : &legacy;
    int staged = gib ? present(desired->stage) : 0;
    if (staged < 0) return -1;
    if (!gib || staged) {
        *step = "back up swap image";
        if (back_up_swap(&stripes) || (!striped && back_up_swap(&legacy))) return -1;
        *step = "install swap image";
        if (staged && rename(desired->stage,desired->target)) return -1;
    }
    if (gib) {
        *step = "validate swap image";
        if (striped) {
            if (swap_stripes(desired->target,gib,NULL,NULL)) return -1;
        } else {
            struct stat st;
            if (lstat(desired->target,&st)) return -1;
            if (!S_ISREG(st.st_mode) || (uint64_t)st.st_size != gib * IO_GIB) { errno = EINVAL; return -1; }
        }
    }
    *step = "sync swap directory";
    if (sync_parent(pending)) return -1;
    *step = "save swap setting";
    pthread_mutex_lock(&m->lock);
    Settings cfg = m->cfg;
    cfg.swap_gib = gib;
    int saved = settings_save(settings,&cfg);
    if (!saved) m->cfg.swap_gib = gib;
    pthread_mutex_unlock(&m->lock);
    if (saved) return -1;
    *step = "remove old swap image";
    if (remove_swap(stripes.backup,true) || remove_swap(legacy.backup,false) ||
        (striped && remove_swap(legacy.target,false)) || sync_parent(pending) ||
        unlink(pending) || sync_parent(pending)) return -1;
    return 0;
}

static int resume_swap(Manager *m, const char *settings, const char *pending, const char **step)
{
    int exists = present(pending);
    if (exists <= 0) return exists;
    *step = "read swap resize intent";
    json_object *o = json_file(pending), *value = field(o,"gib"), *mode = field(o,"striped");
    int64_t gib = json_object_get_int64(value);
    bool striped = json_object_get_boolean(mode);
    bool valid = json_object_is_type(value,json_type_int) && json_object_is_type(mode,json_type_boolean) &&
        gib >= 0 && (uint64_t)gib <= IO_MAX_SWAP_GIB && (!striped || gib > 0);
    json_object_put(o);
    if (!valid) { errno = EINVAL; return -1; }
    return publish_swap(m,settings,pending,(uint64_t)gib,striped,step);
}

static int recover_swap(Manager *m, const char *settings)
{
    char pending[PATH_MAX];
    const char *step;
    if (path_make(pending,m->root,IO_SWAP_PENDING) || resume_swap(m,settings,pending,&step)) return -1;
    for (unsigned i = 0; i < 2; ++i) {
        bool striped = i == 0;
        SwapPaths p;
        if (swap_paths(&p,m->root,striped ? IO_SWAP_DIR : IO_SWAP_IMAGE) || remove_swap(p.stage,striped)) return -1;
        int active = present(p.target), backed = present(p.backup);
        if (active < 0 || backed < 0) return -1;
        if (!backed) continue;
        if (!active && m->cfg.swap_gib) {
            if (rename(p.backup,p.target)) return -1;
        } else if (remove_swap(p.backup,striped)) return -1;
        if (sync_parent(p.target)) return -1;
    }
    return 0;
}

/* Select a real, standalone legacy image on the first pass; on the second
 * pass, unlink the legacy names without following any links. */
static int scan_swaps(DIR *disks, char *largest, off_t *size)
{
    rewinddir(disks);
    for (;;) {
        errno = 0;
        struct dirent *e = readdir(disks);
        if (!e) return errno ? -1 : 0;
        if (!valid_id(e->d_name)) continue;
        int fd = open_install_dir(dirfd(disks),e->d_name);
        if (fd < 0) {
            if (errno == ENOENT || errno == ENOTDIR || errno == ELOOP) continue;
            return -1;
        }
        struct stat st;
        int rc = largest ? stat_install_swap(fd,&st) : unlink_install_file(fd,IO_SWAP_IMAGE);
        int err = errno;
        close(fd);
        if (rc && err != ENOENT) { errno = err; return -1; }
        if (!rc && largest && S_ISREG(st.st_mode) && st.st_nlink == 1 &&
            st.st_size > *size && (uint64_t)st.st_size % IO_GIB == 0) {
            *size = st.st_size;
            strcpy(largest,e->d_name);
        }
    }
}

static int migrate_swap_images(Manager *m, const char *settings)
{
    char path[PATH_MAX], target[PATH_MAX];
    if (path_make(target,m->root,IO_SWAP_DIR)) return -1;
    int striped = present(target);
    if (striped < 0 || path_make(target,m->root,IO_SWAP_IMAGE)) return -1;
    int shared = present(target);
    if (shared < 0) return -1;
    path_make(path,m->root,"disks");
    DIR *disks = opendir(path);
    if (!disks) return -1;
    int rc = -1;
    if (!striped && !shared) {
        char largest[64];
        off_t size = 0;
        if (scan_swaps(disks,largest,&size)) goto end;
        if (size) {
            path_make(path,m->root,"disks/%s/" IO_SWAP_IMAGE,largest);
            /* Record the size before the rename. If interrupted before the
             * move, the next startup still finds and adopts the same file. */
            m->cfg.swap_gib = (uint64_t)size / IO_GIB;
            if (settings_save(settings,&m->cfg) || rename(path,target) ||
                sync_parent(target) || sync_parent(path)) goto end;
        }
    }
    rc = scan_swaps(disks,NULL,NULL);
end:;
    int err = errno;
    closedir(disks);
    errno = err;
    return rc;
}

int swap_migrate(Manager *m, const char *settings)
{
    if (recover_swap(m,settings) || migrate_swap_images(m,settings)) return -1;
    char path[PATH_MAX], error[IO_ERROR];
    path_make(path,m->root,"configs");
    DIR *configs = opendir(path);
    if (!configs) return -1;
    for (;;) {
        errno = 0;
        struct dirent *e = readdir(configs);
        if (!e) break;
        size_t n = strlen(e->d_name);
        if (n <= 5 || n >= 69 || strcmp(e->d_name+n-5,".yaml")) continue;
        char id[64];
        memcpy(id,e->d_name,n-5); id[n-5] = 0;
        if (!valid_id(id)) continue;
        path_make(path,m->root,"configs/%s.yaml",id);
        json_object *cfg = yaml_parse(path,error), *storage = field(cfg,"storage"), *legacy;
        int rc = 0;
        if (json_object_object_get_ex(storage,"swap_gib",&legacy)) {
            json_object_object_del(storage,"swap_gib");
            rc = save_json(path,cfg);
        }
        int err = errno;
        json_object_put(cfg);
        if (rc) { errno = err; break; }
    }
    int err = errno;
    closedir(configs);
    errno = err;
    return err ? -1 : 0;
}

int swap_resize(Manager *m, const char *settings, uint64_t gib, char error[IO_ERROR])
{
    if (operation_reserve(m,"","Resizing shared swap",error)) return -1;
    int rc = 0;
    char pending[PATH_MAX];
    SwapPaths p;
    bool striped = gib && m->stripe_ok, staged = false;
    const char *step = "check swap size";
    StripeGeometry g;
    if (gib > IO_MAX_SWAP_GIB) { errno = EINVAL; goto fail; }
    uint64_t bytes = gib * IO_GIB;
    step = "check swap directory";
    if (path_make(pending,m->root,IO_SWAP_PENDING) || resume_swap(m,settings,pending,&step)) goto fail;
    if (swap_paths(&p,m->root,striped ? IO_SWAP_DIR : IO_SWAP_IMAGE)) goto fail;
    char other[PATH_MAX];
    if (path_make(other,m->root,striped ? IO_SWAP_IMAGE : IO_SWAP_DIR)) goto fail;
    int active = present(p.target), alternate = present(other);
    if (striped) {
        step = "fit striped swap in the session recipe";
        uint64_t sp;
        if (stripe_new_part(m,bytes,IO_PART_FILES_SWAP,IO_DEFAULT_STRIPE_BYTES,&sp) ||
            stripe_recipe_set(NULL,IO_RECIPE_CAPACITY-4096,p.target,"stripe",bytes,IO_DEFAULT_STRIPE_BYTES,sp) < 0 ||
            stripe_geometry(bytes,IO_DEFAULT_STRIPE_BYTES,sp,&g) || stripe_fds(g.count)) goto fail;
    }
    if (active < 0 || alternate < 0) goto fail;
    if (gib == m->cfg.swap_gib && !alternate &&
        (gib ? active && (!striped || !swap_stripes(p.target,gib,NULL,NULL)) : !active)) goto end;
    if (gib) {
        step = "allocate swap image";
        storage_progress(m,"allocating swap",0,bytes);
        if (striped) {
            if (mkdir(p.stage,0700)) goto fail;
            staged = true;
            if (volume_reserve_check(p.stage,bytes)) goto fail;
            char image[PATH_MAX];
            uint64_t prior = 0;
            for (size_t i = 0; i < g.count; ++i) {
                uint64_t part = stripe_part_size(&g,i);
                if (path_make(image,p.stage,"stripe-%zu.img",i) ||
                    allocate_image(image,part,m,prior,bytes)) goto fail;
                prior += part;
            }
            if (path_make(image,p.stage,IO_SWAP_LAYOUT)) goto fail;
            json_object *layout = stripe_layout(bytes,g.unit,g.part);
            int saved = save_json(image,layout);
            json_object_put(layout);
            if (saved) goto fail;
        } else {
            if (image_allocate(p.stage,bytes,m)) goto fail;
            staged = true;
        }
    } else storage_progress(m,"removing swap",0,0);
    step = "record swap resize";
    char intent[64];
    int len = snprintf(intent,sizeof(intent),"{\"gib\":%" PRIu64 ",\"striped\":%s}",gib,striped ? "true" : "false");
    int recorded = atomic_write(pending,intent,(size_t)len,0600);
    /* A failed directory fsync may still have published the intent. */
    if (recorded) {
        int saved = errno;
        if (present(pending) != 0) staged = false;
        errno = saved;
        goto fail;
    }
    staged = false;
    if (publish_swap(m,settings,pending,gib,striped,&step)) goto fail;
    goto end;
fail:;
    int err = errno;
    if (staged) remove_swap(p.stage,striped);
    snprintf(error,IO_ERROR,"Could not %s (errno %d): %s",step,err,strerror(err));
    log_line(m->ring,"manager","error",error);
    rc = -1;
end:
    session_release(m);
    return rc;
}

int remove_images(const char *dir)
{
    static const char *names[] = {IO_ROOT_IMAGE,"config.raw","result.raw"};
    int fd = open(dir,O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT ? 0 : -1;
    int rc = 0;
    for (size_t i=0;i<sizeof(names)/sizeof(*names);++i)
        if (unlink_install_file(fd,names[i]) && errno != ENOENT) rc = -1;
    close(fd);
    return rc || root_remove(dir) || rmdir(dir) ? -1 : 0;
}

static bool occupied(Manager *m, const char *id)
{
    char path[PATH_MAX]; struct stat st;
    const char *names[] = {"configs/%s.yaml","state/%s.json","disks/%s"};
    for (size_t i=0;i<sizeof(names)/sizeof(*names);++i) {
        path_make(path,m->root,names[i],id);
        if (!lstat(path,&st) || errno != ENOENT) return true;
    }
    return false;
}

int commit_install(Manager *m, const char *id, const char *stage, json_object *cfg, json_object *state)
{
    char dest[PATH_MAX], yaml[PATH_MAX], status[PATH_MAX];
    if (occupied(m,id)) { errno = EEXIST; return -1; }
    path_make(dest,m->root,"disks/%s",id); path_make(yaml,m->root,"configs/%s.yaml",id);
    path_make(status,m->root,"state/%s.json",id);
    if (rename(stage,dest)) return -1;
    if (!sync_parent(dest) && !save_json(status,state) && !save_json(yaml,cfg)) return 0;
    int error = errno;
    unlink(yaml); unlink(status); remove_images(dest); errno = error;
    return -1;
}

json_object *install_profiles(Manager *m)
{
    char path[PATH_MAX]; path_make(path,m->root,"installer/profiles.json");
    json_object *all = json_file(path), *p = json_object_get(field(all,"profiles"));
    json_object_put(all);
    if (!json_object_is_type(p,json_type_object)) { json_object_put(p); return NULL; }
    return p;
}

const char *autologin_config(json_object *profiles, json_object *install)
{
    return string_field(field(profiles,string_field(field(install,"distro"),"profile")),"autologin_config");
}

/* An omitted choice leaves the saved one; turning it on needs an installer that knows how. cfg is already validated. */
static int set_autologin(json_object *cfg, json_object *form, json_object *profiles, char error[IO_ERROR])
{
    json_object *choice;
    if (!json_object_object_get_ex(form,"autologin",&choice)) return 0;
    if (!json_object_is_type(choice,json_type_boolean)) {
        snprintf(error,IO_ERROR,"autologin must be true or false"); return -1;
    }
    json_object *user = field(cfg,"user");
    if (!json_object_get_boolean(choice)) { json_object_object_del(user,"autologin"); return 0; }
    if (!field(user,"autologin") && !autologin_config(profiles,cfg)) {
        snprintf(error,IO_ERROR,"The bundled installer does not support automatic login for this profile"); return -1;
    }
    json_object_object_add(user,"autologin",json_object_get(choice));
    return 0;
}

static void add(json_object *out, const char *k, json_object *src, const char *name)
{
    json_object_object_add(out,k,json_object_get(field(src,name)));
}

static json_object *new_config(Manager *m, const char *id, json_object *form)
{
    json_object *o = json_object_new_object(), *d = json_object_new_object(), *s = json_object_new_object(),
        *u = json_object_new_object(), *b = json_object_new_object(),
        *tile = json_object_new_object();
#define ADD(o,k,t,v) json_object_object_add(o,k,json_object_new_##t(v))
    ADD(o,"schema",int,1); ADD(o,"id",string,id); add(o,"name",form,"name"); add(o,"hostname",form,"hostname");
    ADD(o,"timezone",string,"Etc/UTC");
    add(d,"profile",form,"profile"); json_object_object_add(d,"release",NULL); add(d,"packages",form,"packages");
    add(u,"name",form,"username"); ADD(u,"admin",boolean,true); json_object_object_add(u,"ssh_authorized_keys",json_object_new_array());
    char dir[PATH_MAX]; path_make(dir,m->root,"disks/%s",id);
    ADD(s,"location",string,"internal"); ADD(s,"dir",string,dir);
    add(s,"disk_gib",form,"disk_gib");
    ADD(b,"extra_cmdline",string,""); ADD(b,"root_part",int,0); ADD(b,"root_opts",string,"");
    json_object_object_add(tile,"title_id",NULL);
    json_object_object_add(o,"distro",d); json_object_object_add(o,"user",u); json_object_object_add(o,"storage",s);
    json_object_object_add(o,"boot",b);
    json_object_object_add(o,"dashboard",tile);
#undef ADD
    return o;
}

static int create(Manager *m, json_object *form, char id[64], char error[IO_ERROR])
{
    const char *name = string_field(form,"id"), *password = string_field(form,"password"), *location = string_field(form,"location");
    if (!valid_id(name) || !password || !*password || strlen(password)>256 || !location || strcmp(location,"internal")) {
        snprintf(error,IO_ERROR,"Specify an installation ID, password (1–256 bytes) and internal storage"); return -1;
    }
    strcpy(id,name);
    if (session_reserve(m,id,error)) return -1;
    int rc = -1;
    json_object *cfg = new_config(m,id,form), *state = json_object_new_object(), *profiles = install_profiles(m);
    if (install_validate(cfg,m->root,id,error) || set_autologin(cfg,form,profiles,error)) goto end;
    const char *profile = string_field(field(cfg,"distro"),"profile");
    json_object *min = field(field(profiles,profile),"minimum_disk_gib");
    int64_t size = json_object_get_int64(field(form,"disk_gib"));
    if (!json_object_is_type(min,json_type_int) || json_object_get_int64(min) < 1) {
        snprintf(error,IO_ERROR,"Profile metadata is unavailable"); goto end;
    }
    if (size < json_object_get_int64(min)) {
        snprintf(error,IO_ERROR,"%s requires at least %" PRId64 " GiB",profile,json_object_get_int64(min)); goto end;
    }
    if (occupied(m,id)) { snprintf(error,IO_ERROR,"Installation ID is already in use"); goto end; }
    json_object *sets = NULL;
    if (m->stripe_ok) {
        json_object *st = field(cfg,"storage");
        uint64_t part;
        if (stripe_new_part(m,(uint64_t)size*IO_GIB,IO_PART_FILES_ROOT_NEW,IO_ROOT_STRIPE_BYTES,&part)) {
            snprintf(error,IO_ERROR,"A %" PRId64 " GiB disk needs more than %d part files even with 8 GiB parts: %s",size,IO_PART_FILES_ROOT_NEW,strerror(errno)); goto end;
        }
        sets = root_single_set(size,part);
        json_object_object_add(st,IO_ROOT_SETS,sets);
        if (root_check_fit(string_field(st,"dir"),sets)) {
            snprintf(error,IO_ERROR,"Striped root disk will not fit in a session: %s",strerror(errno)); goto end;
        }
    }
    char stage[PATH_MAX], path[PATH_MAX]; path_make(stage,m->root,"disks/%s.new",id);
    if (mkdir(stage,0700)) { snprintf(error,IO_ERROR,"Could not stage the installation: %s",strerror(errno)); goto end; }
    json_object_object_add(state,"state",json_object_new_string("pending"));
    if (root_create(stage,(uint64_t)size,sets) ||
        provision_config(cfg,password,autologin_config(profiles,cfg) != NULL,stage) || commit_install(m,id,stage,cfg,state)) {
        snprintf(error,IO_ERROR,"Could not create images: %s",strerror(errno)); remove_images(stage); goto end;
    }
    if (!session_run_reserved(m,id,true,false,error)) { rc = 0; goto end; }
    json_object_object_add(state,"state",json_object_new_string("failed"));
    json_object_object_add(state,"error",json_object_new_string(error));
    path_make(path,m->root,"state/%s.json",id); save_json(path,state);
end:
    json_object_put(cfg); json_object_put(state); json_object_put(profiles);
    if (rc) session_release(m);
    return rc;
}

static int grow_image(Manager *m, const char *dir, uint64_t old_disk, uint64_t disk, json_object *cfg,
        const char *yaml, char error[IO_ERROR])
{
    char root[PATH_MAX]; path_make(root,dir,IO_ROOT_IMAGE);
    uint64_t extent = (disk-old_disk)*IO_GIB;
    storage_progress(m,"extending disk",0,extent);
    int fd = -1;
    bool resized = false;
    const char *step = "check root disk capacity";
    if (volume_reserve_check(dir,extent)) goto fail;
    step = "open root image";
    fd = open(root,O_RDWR | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) goto fail;
    step = "grow root image";
    if (ftruncate(fd,(off_t)(disk*IO_GIB))) goto fail;
    resized = true;
    step = "sync root image";
    if (fsync(fd)) goto fail;
    storage_progress(m,"extending disk",extent,extent);
    step = "save installation configuration";
    if (install_save(yaml,cfg)) goto fail;
    close(fd);
    return 0;
fail:;
    int err = errno;
    if (resized && !ftruncate(fd,(off_t)(old_disk*IO_GIB))) fsync(fd);
    if (fd >= 0) close(fd);
    snprintf(error,IO_ERROR,"Could not %s (errno %d): %s",step,err,strerror(err));
    return -1;
}

static int edit(Manager *m, const char *id, json_object *cfg, json_object *form, const char *yaml, char error[IO_ERROR])
{
    json_object *disk;
    if (json_object_object_get_ex(form,"disk_gib",&disk)) {
        snprintf(error,IO_ERROR,"Use Grow to change the disk size"); return -1;
    }
    add(cfg,"name",form,"name");
    add(field(cfg,"boot"),"extra_cmdline",form,"extra_cmdline");
    json_object *share;
    if (json_object_object_get_ex(form,"share_localhost",&share))
        json_object_object_add(field(cfg,"boot"),"share_localhost",json_object_get(share));
    json_object *venus;
    if (json_object_object_get_ex(form,"venus_profile",&venus))
        json_object_object_add(cfg,"venus_profile",json_object_get(venus));
    json_object *profiles = install_profiles(m);
    int rc = set_autologin(cfg,form,profiles,error);
    json_object_put(profiles);
    if (rc || install_validate(cfg,m->root,id,error)) return -1;
    if (!install_save(yaml,cfg)) return 0;
    snprintf(error,IO_ERROR,"Could not save installation configuration: %s",strerror(errno));
    return -1;
}

static uint64_t grow_limit(json_object *storage)
{
    uint64_t remaining = INT64_MAX / IO_GIB - json_object_get_int64(field(storage,"disk_gib"));
    uint64_t free_gib = available_above_reserve(string_field(storage,"dir")) / IO_GIB;
    return free_gib < remaining ? free_gib : remaining;
}

static int grow(Manager *m, json_object *cfg, json_object *form, const char *yaml, char error[IO_ERROR])
{
    json_object *amount = field(form,"add_gib"), *storage = field(cfg,"storage");
    int64_t add_gib = json_object_get_int64(amount);
    if (!json_object_is_type(amount,json_type_int) || add_gib < 1) {
        snprintf(error,IO_ERROR,"Enter a positive whole number of GiB"); return -1;
    }
    uint64_t limit = grow_limit(storage);
    if ((uint64_t)add_gib > limit) {
        snprintf(error,IO_ERROR,"Not enough free space to grow the disk while keeping the free-space reserve (maximum %" PRIu64 " GiB)",limit); return -1;
    }
    uint64_t old_disk = json_object_get_int64(field(storage,"disk_gib")), disk = old_disk+add_gib;
    json_object_object_add(storage,"disk_gib",json_object_new_int64(disk));
    const char *dir = string_field(storage,"dir");
    if (!field(storage,IO_ROOT_SETS)) return grow_image(m,dir,old_disk,disk,cfg,yaml,error);
    if (!m->stripe_ok) {
        snprintf(error,IO_ERROR,"Installed components do not support striped root disks"); return -1;
    }
    const char *step;
    uint64_t part, files = root_part_files(field(storage,IO_ROOT_SETS)), room = files < IO_PART_FILES_ROOT_MAX ? IO_PART_FILES_ROOT_MAX - files : 0;
    if (stripe_new_part(m,(uint64_t)add_gib*IO_GIB,room,IO_ROOT_STRIPE_BYTES,&part)) {
        snprintf(error,IO_ERROR,"The disk has %zu part files and %zu more are allowed (BFS caches map blocks for 128 files, the session uses at most %d); grow by less or install a new disk",
            files,(size_t)room,IO_PART_FILES_LIMIT); return -1;
    }
    storage_progress(m,"extending disk",0,(uint64_t)add_gib*IO_GIB);
    if (!root_grow(dir,cfg,(uint64_t)add_gib,part,yaml,&step)) return 0;
    int err = errno;
    snprintf(error,IO_ERROR,"Could not %s (errno %d): %s",step,err,strerror(err));
    return -1;
}

static int convert(Manager *m, json_object *cfg, const char *yaml, char error[IO_ERROR])
{
    if (!m->stripe_ok) {
        snprintf(error,IO_ERROR,"Installed components do not support striped root disks"); return -1;
    }
    const char *step;
    uint64_t part;
    if (stripe_new_part(m,json_object_get_int64(field(field(cfg,"storage"),"disk_gib"))*IO_GIB,IO_PART_FILES_ROOT_NEW,IO_ROOT_STRIPE_BYTES,&part)) {
        snprintf(error,IO_ERROR,"The disk needs more than %d part files even with 8 GiB parts",IO_PART_FILES_ROOT_NEW); return -1;
    }
    if (!root_convert(string_field(field(cfg,"storage"),"dir"),cfg,part,yaml,&step)) return 0;
    int err = errno;
    snprintf(error,IO_ERROR,"%s %s (errno %d): %s",
        err == ENOSPC ? "Conversion deferred: could not" : "Could not",step,err,strerror(err));
    return -1;
}

static int dashboard(Manager *m, const char *id, json_object *c, const char *yaml, char error[IO_ERROR])
{
    json_object *dash = field(c,"dashboard");
    const char *existing = string_field(dash,"title_id");
    char title[10], dir[PATH_MAX];
    if (existing) strcpy(title,existing);
    else {
        bool inuse[10000] = {0};
        path_make(dir,m->root,"configs");
        DIR *d = opendir(dir);
        if (!d) goto fail;
        for (struct dirent *ent; (ent=readdir(d));) {
            size_t n = strlen(ent->d_name);
            if (n < 6 || strcmp(ent->d_name+n-5,".yaml")) continue;
            char path[PATH_MAX], problem[IO_ERROR];
            if (path_make(path,dir,"%s",ent->d_name)) continue;
            json_object *item = yaml_parse(path,problem);
            const char *t = string_field(field(item,"dashboard"),"title_id");
            if (t && strlen(t) == 9 && !strncmp(t,"INOS1",5) && strspn(t+5,"0123456789") == 4) inuse[atoi(t+5)] = true;
            json_object_put(item);
        }
        closedir(d);
        unsigned i = 0;
        while (i < 10000 && inuse[i]) ++i;
        if (i == 10000) { errno = ENOSPC; goto fail; }
        snprintf(title,sizeof(title),"INOS1%04u",i);
    }
    const char *profile = string_field(field(c,"distro"),"profile");
    if (platform_title(m,title,id,string_field(c,"name"),profile)) goto fail;
    json_object_object_add(dash,"title_id",json_object_new_string(title));
    if (!install_save(yaml,c)) return 0;
    if (!existing) platform_untitle(title);
fail:
    snprintf(error,IO_ERROR,"Could not register the dashboard title: %s",strerror(errno));
    return -1;
}

bool install_api(Manager *m, Http *r)
{
    const char *p = r->target;
    bool post = !strcmp(r->method,"POST"), get = !strcmp(r->method,"GET");
    char error[IO_ERROR], id[64] = "";
    if (get && !strcmp(p,"/api/profiles")) {
        json_object *o = install_profiles(m);
        if (o) api_json(r,200,o); else api_error(r,503,"Installation profiles are unavailable");
        return true;
    }
    if (post && !strcmp(p,"/api/installs")) {
        json_object *form = http_json(r);
        int rc = create(m,form,id,error);
        json_object_put(form);
        if (rc) api_error(r,409,error);
        else {
            json_object *o = json_object_new_object(); json_object_object_add(o,"id",json_object_new_string(id)); api_json(r,202,o);
        }
        return true;
    }
    bool importing = post && !strcmp(p,"/api/import");
    r->drain_all = importing;
    if (!importing) {
        if (strncmp(p,"/api/installs/",14)) return false;
        p += 14;
        size_t n = strcspn(p,"/");
        if (!n || n >= sizeof(id) || p[n] != '/') return false;
        memcpy(id,p,n); id[n] = 0;
        if (!valid_id(id)) { api_error(r,400,"Invalid installation ID"); return true; }
        p += n+1;
        if (get && !strcmp(p,"grow")) {
            char yaml[PATH_MAX]; path_make(yaml,m->root,"configs/%s.yaml",id);
            json_object *c = install_yaml(yaml,m->root,id,error);
            if (!c) api_error(r,409,error);
            else {
                json_object *storage = field(c,"storage"), *o = json_object_new_object();
                json_object_object_add(o,"disk_gib",json_object_get(field(storage,"disk_gib")));
                json_object_object_add(o,"max_add_gib",json_object_new_int64(grow_limit(storage)));
                api_json(r,200,o);
                json_object_put(c);
            }
            return true;
        }
        if (!((get || post) && !strcmp(p,"export")) && !(post && (!strcmp(p,"edit") || !strcmp(p,"grow") ||
            !strcmp(p,"delete") || !strcmp(p,"dashboard") || !strcmp(p,"convert")))) return false;
    }
    bool exporting = !importing && !strcmp(p,"export");
    const char *operation = importing ? "Importing" : exporting ? "Exporting" :
        !strcmp(p,"edit") ? "Saving" : !strcmp(p,"grow") ? "Growing" :
        !strcmp(p,"convert") ? "Converting" :
        !strcmp(p,"dashboard") ? "Updating dashboard tile for" : "Deleting";
    if (operation_reserve(m,id,operation,error)) { api_error(r,409,error); return true; }
    if (importing) {
        bool body = r->remaining;
        int rc = body ? import_install(m,r,id,error) : -1;
        /* Released before the answer, here and below: the request that follows it must not find the manager busy. */
        session_release(m);
        if (!body) api_error(r,411,"Missing archive body");
        else if (rc) api_error(r,400,error);
        else { json_object *o = json_object_new_object(); json_object_object_add(o,"id",json_object_new_string(id)); api_json(r,201,o); }
    } else if (exporting) {
        /* The page asks with POST first: a download cannot show why it was refused. */
        int rc = export_install(m,r,id,post,error);
        session_release(m);
        if (post) {
            if (rc) api_error(r,409,error);
            else http_send(r,204,"application/json",NULL,0,NULL);
            return true;
        }
        if (rc > 0) api_error(r,409,error);
    } else {
        char yaml[PATH_MAX], path[PATH_MAX]; path_make(yaml,m->root,"configs/%s.yaml",id);
        json_object *c = install_yaml(yaml,m->root,id,error);
        int rc = -1;
        bool change = !strcmp(p,"edit") || !strcmp(p,"grow");
        if (c && change) {
            json_object *form = http_json(r);
            rc = !strcmp(p,"grow") ? grow(m,c,form,yaml,error) : edit(m,id,c,form,yaml,error);
            json_object_put(form);
        } else if (c && !strcmp(p,"dashboard")) rc = dashboard(m,id,c,yaml,error);
        else if (c && !strcmp(p,"convert")) rc = convert(m,c,yaml,error);
        else if (c) {
            const char *title = string_field(field(c,"dashboard"),"title_id");
            const char *dir = string_field(field(c,"storage"),"dir");
            path_make(path,m->root,"state/%s.json",id);
            if ((title && platform_untitle(title)) || remove_images(dir) || (unlink(path) && errno != ENOENT) || install_unlink(yaml))
                snprintf(error,IO_ERROR,"Could not delete installation: %s",strerror(errno));
            else rc = 0;
        }
        json_object_put(c);
        session_release(m);
        if (rc) {
            if (change) {
                char message[IO_ERROR];
                snprintf(message,sizeof(message),"Install %s %s: %.400s",id,p,error);
                log_line(m->ring,"manager","error",message);
            }
            api_error(r,409,error);
        } else http_send(r,204,"application/json",NULL,0,NULL);
    }
    return true;
}
