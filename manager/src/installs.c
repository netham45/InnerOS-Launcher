/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "installs.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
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

static int open_install_dir(int parent, const char *name)
{
    const int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
#ifdef INNEROS_PS5
    return fs_at_syscall(SYS_openat,parent,name,flags,0);
#else
    return openat(parent,name,flags);
#endif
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

uint64_t available(const char *path)
{
    struct statvfs s;
    if (statvfs(path,&s)) return 0;
    return (uint64_t)s.f_bavail * s.f_frsize;
}

static void storage_progress(Manager *m, const char *step, uint64_t done, uint64_t total)
{
    pthread_mutex_lock(&m->lock);
    m->storage_step = step; m->storage_done = done; m->storage_total = total;
    pthread_mutex_unlock(&m->lock);
}

static int reserve_image(int fd, uint64_t len, Manager *m)
{
    static unsigned char zeros[256 * 1024];
    const uint64_t interval = UINT64_C(64) * 1024 * 1024;
    uint64_t done = 0;
    bool zero_fill = false;
    while (done < len) {
        uint64_t end = len-done > interval ? done+interval : len;
        if (!zero_fill) {
            int error = posix_fallocate(fd,(off_t)done,(off_t)(end-done));
            if (error < 0) error = errno; /* The PS5 SDK exposes the raw syscall. */
            if (!error) done = end;
            else if (error != ENOSYS && error != EOPNOTSUPP) return error;
            else {
                zero_fill = true;
                if (done && lseek(fd,(off_t)done,SEEK_SET) < 0) return errno;
            }
        }
        /* A sparse swap image can run out of host space during guest writeback. */
        while (done < end) {
            size_t n = end-done > sizeof(zeros) ? sizeof(zeros) : (size_t)(end-done);
            if (fd_write(fd,zeros,n)) return errno;
            done += n;
        }
        storage_progress(m,"allocating swap",done,len);
    }
    return 0;
}

int image_allocate(const char *path, uint64_t len, Manager *reserve)
{
    if (len > INT64_MAX) { errno = EFBIG; return -1; }
    if (reserve) {
        char parent[PATH_MAX]; strcpy(parent,path);
        char *slash = strrchr(parent,'/');
        if (!slash) { errno = EINVAL; return -1; }
        *slash = 0;
        if (len > available(parent)) { errno = ENOSPC; return -1; }
    }
    int fd = open(path,O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,0600);
    if (fd < 0) return -1;
    int err = reserve ? reserve_image(fd,len,reserve) : (ftruncate(fd,(off_t)len) ? errno : 0);
    if (!err && fsync(fd)) err = errno;
    if (close(fd) && !err) err = errno;
    if (err) { unlink(path); errno = err; return -1; }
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
    path_make(target,m->root,IO_SWAP_IMAGE);
    struct stat st;
    bool missing = lstat(target,&st) != 0;
    if (missing && errno != ENOENT) return -1;
    path_make(path,m->root,"disks");
    DIR *disks = opendir(path);
    if (!disks) return -1;
    int rc = -1;
    if (missing) {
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
    if (migrate_swap_images(m,settings)) return -1;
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

int swap_resize(Manager *m, const char *settings, unsigned gib, char error[IO_ERROR])
{
    if (operation_reserve(m,"","Resizing shared swap",error)) return -1;
    int rc = 0;
    /* Resize operations own the session reservation; only they write this
     * field. Other Settings writes remain available during preallocation. */
    if (gib == m->cfg.swap_gib) goto end;
    char target[PATH_MAX], stage[PATH_MAX], backup[PATH_MAX];
    path_make(target,m->root,IO_SWAP_IMAGE);
    path_make(stage,m->root,IO_SWAP_IMAGE ".new");
    path_make(backup,m->root,IO_SWAP_IMAGE ".old");
    bool staged = false, backed = false, installed = false;
    const char *step;
    if (gib) {
        step = "allocate swap image";
        storage_progress(m,"allocating swap",0,gib*IO_GIB);
        if (image_allocate(stage,gib*IO_GIB,m)) goto fail;
        staged = true;
    } else storage_progress(m,"removing swap",0,0);
    step = "back up swap image";
    if (!rename(target,backup)) backed = true;
    else if (errno != ENOENT) goto fail;
    if (staged) {
        step = "install swap image";
        if (rename(stage,target)) goto fail;
        staged = false;
        installed = true;
    }
    step = "sync swap directory";
    if (sync_parent(target)) goto fail;
    step = "save swap setting";
    pthread_mutex_lock(&m->lock);
    Settings cfg = m->cfg;
    cfg.swap_gib = gib;
    int saved = settings_save(settings,&cfg);
    if (!saved) m->cfg.swap_gib = gib;
    pthread_mutex_unlock(&m->lock);
    if (saved) goto fail;
    if (backed) unlink(backup);
    goto end;
fail:;
    int err = errno;
    if (staged) unlink(stage);
    if (backed) rename(backup,target);
    else if (installed) unlink(target);
    snprintf(error,IO_ERROR,"Could not %s (errno %d): %s",step,err,strerror(err));
    log_line(m->ring,"manager","error",error);
    rc = -1;
end:
    session_release(m);
    return rc;
}

int remove_images(const char *dir)
{
    static const char *names[] = {"root.img","config.raw","result.raw"};
    int fd = open(dir,O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT ? 0 : -1;
    int rc = 0;
    for (size_t i=0;i<sizeof(names)/sizeof(*names);++i)
        if (unlink_install_file(fd,names[i]) && errno != ENOENT) rc = -1;
    close(fd);
    return rc || rmdir(dir) ? -1 : 0;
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

static void add(json_object *out, const char *k, json_object *src, const char *name)
{
    json_object_object_add(out,k,json_object_get(field(src,name)));
}

static json_object *new_config(Manager *m, const char *id, json_object *form)
{
    json_object *o = json_object_new_object(), *d = json_object_new_object(), *s = json_object_new_object(),
        *u = json_object_new_object(), *mem = json_object_new_object(), *b = json_object_new_object(),
        *n = json_object_new_object(), *tile = json_object_new_object();
#define ADD(o,k,t,v) json_object_object_add(o,k,json_object_new_##t(v))
    ADD(o,"schema",int,1); ADD(o,"id",string,id); add(o,"name",form,"name"); add(o,"hostname",form,"hostname");
    ADD(o,"timezone",string,"Etc/UTC");
    add(d,"profile",form,"profile"); json_object_object_add(d,"release",NULL); add(d,"packages",form,"packages");
    add(u,"name",form,"username"); ADD(u,"admin",boolean,true); json_object_object_add(u,"ssh_authorized_keys",json_object_new_array());
    char dir[PATH_MAX]; path_make(dir,m->root,"disks/%s",id);
    ADD(s,"location",string,"internal"); ADD(s,"dir",string,dir);
    add(s,"disk_gib",form,"disk_gib");
    add(mem,"system_ram_gib",form,"system_ram_gib"); add(mem,"vram_mib",form,"vram_mib");
    ADD(b,"extra_cmdline",string,""); ADD(b,"root_part",int,0); ADD(b,"root_opts",string,"");
    ADD(n,"ssh_forward",boolean,false); json_object_object_add(tile,"title_id",NULL);
    json_object_object_add(o,"distro",d); json_object_object_add(o,"user",u); json_object_object_add(o,"storage",s);
    json_object_object_add(o,"memory",mem); json_object_object_add(o,"boot",b); json_object_object_add(o,"network",n);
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
    json_object *cfg = new_config(m,id,form), *state = json_object_new_object(), *profiles = NULL;
    if (install_validate(cfg,m->root,id,error)) goto end;
    const char *profile = string_field(field(cfg,"distro"),"profile");
    profiles = install_profiles(m);
    json_object *min = field(field(profiles,profile),"minimum_disk_gib");
    int64_t size = json_object_get_int64(field(form,"disk_gib"));
    if (!json_object_is_type(min,json_type_int) || json_object_get_int64(min) < 1) {
        snprintf(error,IO_ERROR,"Profile metadata is unavailable"); goto end;
    }
    if (size < json_object_get_int64(min)) {
        snprintf(error,IO_ERROR,"%s requires at least %" PRId64 " GiB",profile,json_object_get_int64(min)); goto end;
    }
    if (occupied(m,id)) { snprintf(error,IO_ERROR,"Installation ID is already in use"); goto end; }
    char stage[PATH_MAX], path[PATH_MAX]; path_make(stage,m->root,"disks/%s.new",id);
    if (mkdir(stage,0700)) { snprintf(error,IO_ERROR,"Could not stage the installation: %s",strerror(errno)); goto end; }
    json_object_object_add(state,"state",json_object_new_string("pending"));
    if (path_make(path,stage,"root.img") || image_allocate(path,(uint64_t)size*IO_GIB,NULL) ||
        provision_config(cfg,password,stage) || commit_install(m,id,stage,cfg,state)) {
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
    char root[PATH_MAX]; path_make(root,dir,"root.img");
    uint64_t extent = (disk-old_disk)*IO_GIB;
    storage_progress(m,"extending disk",0,extent);
    int fd = -1;
    bool resized = false;
    const char *step = "check root disk capacity";
    if (extent > available(dir)) { errno = ENOSPC; goto fail; }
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
    if (save_json(yaml,cfg)) goto fail;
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
    add(field(cfg,"memory"),"system_ram_gib",form,"system_ram_gib"); add(field(cfg,"memory"),"vram_mib",form,"vram_mib");
    add(field(cfg,"boot"),"extra_cmdline",form,"extra_cmdline"); add(field(cfg,"network"),"ssh_forward",form,"ssh_forward");
    if (install_validate(cfg,m->root,id,error)) return -1;
    if (!save_json(yaml,cfg)) return 0;
    snprintf(error,IO_ERROR,"Could not save installation configuration: %s",strerror(errno));
    return -1;
}

static uint64_t grow_limit(json_object *storage)
{
    uint64_t remaining = INT64_MAX / IO_GIB - json_object_get_int64(field(storage,"disk_gib"));
    uint64_t free_gib = available(string_field(storage,"dir")) / IO_GIB;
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
        snprintf(error,IO_ERROR,"Not enough free space to grow the disk (maximum %" PRIu64 " GiB)",limit); return -1;
    }
    uint64_t old_disk = json_object_get_int64(field(storage,"disk_gib")), disk = old_disk+add_gib;
    json_object_object_add(storage,"disk_gib",json_object_new_int64(disk));
    return grow_image(m,string_field(storage,"dir"),old_disk,disk,cfg,yaml,error);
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
    if (!save_json(yaml,c)) return 0;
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
        if (!(get && !strcmp(p,"export")) && !(post && (!strcmp(p,"edit") || !strcmp(p,"grow") ||
            !strcmp(p,"delete") || !strcmp(p,"dashboard")))) return false;
    }
    const char *operation = importing ? "Importing" : get ? "Exporting" :
        !strcmp(p,"edit") ? "Saving" : !strcmp(p,"grow") ? "Growing" :
        !strcmp(p,"dashboard") ? "Updating dashboard tile for" : "Deleting";
    if (operation_reserve(m,id,operation,error)) { api_error(r,409,error); return true; }
    if (importing) {
        if (!r->remaining) api_error(r,411,"Missing archive body");
        else if (import_install(m,r,id,error)) api_error(r,400,error);
        else { json_object *o = json_object_new_object(); json_object_object_add(o,"id",json_object_new_string(id)); api_json(r,201,o); }
    } else if (get) {
        if (export_install(m,r,id,error) > 0) api_error(r,409,error);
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
        else if (c) {
            const char *title = string_field(field(c,"dashboard"),"title_id");
            const char *dir = string_field(field(c,"storage"),"dir");
            path_make(path,m->root,"state/%s.json",id);
            if ((title && platform_untitle(title)) || remove_images(dir) || (unlink(path) && errno != ENOENT) || unlink(yaml))
                snprintf(error,IO_ERROR,"Could not delete installation: %s",strerror(errno));
            else rc = 0;
        }
        json_object_put(c);
        if (rc) {
            if (change) {
                char message[IO_ERROR];
                snprintf(message,sizeof(message),"Install %s %s: %.400s",id,p,error);
                log_line(m->ring,"manager","error",message);
            }
            api_error(r,409,error);
        } else http_send(r,204,"application/json",NULL,0,NULL);
    }
    session_release(m);
    return true;
}
