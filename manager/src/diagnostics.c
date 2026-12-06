/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "inneros.h"
#include "kernel_diag.h"
#include <archive.h>
#include <archive_entry.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>
#include <zlib.h>
#ifdef INNEROS_PS5
#include <ps5/kernel.h>
extern int sceKernelGetMainSocId(void);
#endif

/* Reserve fixed members so even the error path stays within 256 files. */
#define DIAG_FILES 256
#ifdef INNEROS_PS5
#define DIAG_FIXED_FILES 8 /* notice, system, manager, ring, README, image, layout, error */
#else
#define DIAG_FIXED_FILES 4 /* notice, system, manager, ring */
#endif
#define DIAG_MIB 256
#define DIAG_SIZE (DIAG_MIB * 1024u * 1024u)
#define DIAG_BLOCK 16384
#ifndef DIAG_TIMEOUT_MS
#define DIAG_TIMEOUT_MS 30000
#endif

static const char notice[] =
    "InnerOS Developer diagnostics\n\n"
    "WARNING: This archive may contain sensitive data. NEVER share it publicly.\n"
    "Review it before sending it privately to a trusted developer. Logs,\n"
    "firmware discovery caches and reports can include personal information,\n"
    "credentials, addresses or system details. On PS5 it includes a read-only\n"
    "live kernel image; kernel/error.json identifies failed or partial dumps.\n\n"
    "manager.json is a snapshot of effective settings with the access code\n"
    "redacted. Authentication files, guest disks, password hashes, installation\n"
    "configuration and raw boot command lines are not included. Discovery\n"
    "results under core/fw/ and bundle-versions.json are included when present.\n";

#ifdef INNEROS_PS5
static const char kernel_readme[] =
    "To import the PS5 kernel image for firmware discovery, run\n"
    "  tools/ps5-fw-import-diag.py inneros-diagnostics.tar.gz\n"
    "from the lkl-kernel repository. kernel/error.json indicates an incomplete\n"
    "or unavailable image; inspect NOTICE.txt before sharing privately.\n";
#endif

typedef struct {
    char name[sizeof("native/log/") + 100];
    int fd;
    uint64_t size;
} DiagFile;

typedef struct {
    DiagFile files[DIAG_FILES];
    size_t count;
    uint64_t bytes;
    int socket;
    uint64_t deadline;
    z_stream z;
    unsigned char input[DIAG_BLOCK], output[DIAG_BLOCK];
} Diagnostics;

static int time_left(const Diagnostics *d)
{
    uint64_t now = mono_ms();
    if (now < d->deadline) return (int)(d->deadline-now);
    errno = ETIMEDOUT;
    return 0;
}

static int add_file(Diagnostics *d, int dir, const char *prefix, const char *name)
{
    if (!time_left(d)) return -1;
    int fd = fs_openat(dir,name,O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT || errno == ELOOP || errno == EMLINK ? 0 : -1;
    struct stat s;
    int rc = fstat(fd,&s);
    if (!rc && S_ISREG(s.st_mode) && s.st_nlink <= 1) {
        if (s.st_size < 0 || (uint64_t)s.st_size > DIAG_SIZE-d->bytes || d->count == DIAG_FILES-DIAG_FIXED_FILES) {
            errno = EFBIG; rc = -1;
        } else {
            DiagFile *f = &d->files[d->count];
            if (strlen(name) > 100 || snprintf(f->name,sizeof(f->name),"%s%s",prefix,name) >= (int)sizeof(f->name)) {
                errno = ENAMETOOLONG; rc = -1;
            } else {
                f->fd = fd; f->size = (uint64_t)s.st_size;
                ++d->count; d->bytes += f->size;
                return 0;
            }
        }
    }
    int error = errno;
    close(fd);
    errno = error;
    return rc;
}

/* Anchor every component under the open root. Only collect real files, never
 * follow symlinks, and pin the files selected before writing any HTTP headers. */
static int open_dir(int parent, const char *name)
{
    return fs_openat(parent,name,O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
}

static int scan_dir(Diagnostics *d, int parent, const char *name, const char *prefix, bool state)
{
    int fd = open_dir(parent,name);
    if (fd < 0) return errno == ENOENT ? 0 : -1;
    DIR *dir = fdopendir(fd);
    if (!dir) { int saved = errno; close(fd); errno = saved; return -1; }
    int rc = 0;
    for (;;) {
        if (!time_left(d)) { rc = -1; break; }
        errno = 0;
        struct dirent *e = readdir(dir);
        if (!e) { rc = errno ? -1 : 0; break; }
        const char *file = e->d_name;
        if (!strcmp(file,".") || !strcmp(file,"..") ||
            (strcmp(prefix,"core/fw/") && *file=='.')) continue;
        if (state) {
            char id[64];
            size_t n = strlen(file);
            if (n <= 5 || n >= sizeof(id)+5 || strcmp(file+n-5,".json")) continue;
            memcpy(id,file,n-5); id[n-5] = '\0';
            if (!valid_id(id)) continue;
        }
        /* Ignore sockets, devices, and other non-regular directory entries
         * without opening them. add_file checks the opened object again. */
        if (e->d_type != DT_REG && e->d_type != DT_UNKNOWN) continue;
        if (add_file(d,fd,prefix,file)) { rc = -1; break; }
    }
    int saved = errno;
    closedir(dir);
    errno = saved;
    return rc;
}

static int collect(Diagnostics *d, const char *path)
{
    int root = open(path,O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (root < 0) return -1;
    int rc = -1;
    if (add_file(d,root,"","bundle-versions.json") || scan_dir(d,root,"logs","logs/",false) ||
        scan_dir(d,root,"state","state/",true)) goto out;
    /* Preserve firmware-discovery outputs as ordinary files in the archive. */
    int core = open_dir(root,"core");
    if (core >= 0) {
        rc = scan_dir(d,core,"fw","core/fw/",false);
        int saved = errno;
        close(core);
        errno = saved;
        if (rc) goto out;
    } else if (errno != ENOENT) goto out;
    int run = open_dir(root,"run");
    if (run >= 0) {
        rc = add_file(d,run,"run/","manager-startup.log") || add_file(d,run,"run/","last_session.json") ||
             add_file(d,run,"run/","boot.json") ? -1 : 0;
        int saved = errno;
        close(run);
        errno = saved;
        if (rc) goto out;
    } else if (errno != ENOENT) goto out;
    int native = open_dir(root,"native");
    rc = native < 0 ? (errno == ENOENT ? 0 : -1) : scan_dir(d,native,"log","native/log/",false);
    if (native >= 0) { int saved = errno; close(native); errno = saved; }
out:;
    int saved = errno;
    close(root);
    errno = saved;
    return rc;
}

static json_object *system_info(void)
{
    json_object *o = json_object_new_object();
    if (!o) return NULL;
    struct utsname u;
    if (!uname(&u)) {
        json_object_object_add(o,"os",json_object_new_string(u.sysname));
        json_object_object_add(o,"os_release",json_object_new_string(u.release));
        json_object_object_add(o,"architecture",json_object_new_string(u.machine));
    }
    platform_diagnostics_info(o);
    return o;
}

/* The client socket is nonblocking during the stream. A reader making a
 * little progress cannot repeatedly reset the wall-clock budget. */
static int send_bytes(Diagnostics *d, const void *data, size_t n)
{
    const unsigned char *p = data;
    while (n) {
        int ms = time_left(d);
        if (!ms) return -1;
        ssize_t k = write(d->socket,p,n);
        if (k > 0) { p += k; n -= (size_t)k; continue; }
        if (k < 0 && errno == EINTR) continue;
        if (!k || (errno != EAGAIN && errno != EWOULDBLOCK)) return -1;
        struct pollfd out = {d->socket,POLLOUT,0};
        int ready = poll(&out,1,ms);
        if (!ready) { errno = ETIMEDOUT; return -1; }
        if (ready < 0 && errno != EINTR) return -1;
        if (ready > 0 && !(out.revents & POLLOUT)) { errno = EPIPE; return -1; }
    }
    return 0;
}

static int send_chunk(Diagnostics *d, const unsigned char *data, size_t n)
{
    char length[32];
    int k = snprintf(length,sizeof(length),"%zx\r\n",n);
    return send_bytes(d,length,(size_t)k) || send_bytes(d,data,n) ||
           send_bytes(d,"\r\n",2) ? -1 : 0;
}

/* The PS5 build of libarchive has no zlib filter. Feed its tar output through
 * the linked zlib directly and delimit HTTP chunks only as they are written. */
static int deflate_chunks(Diagnostics *d, int flush)
{
    int result;
    do {
        d->z.next_out = d->output; d->z.avail_out = sizeof(d->output);
        result = deflate(&d->z,flush);
        if (result != Z_OK && result != Z_STREAM_END) return -1;
        size_t n = sizeof(d->output)-d->z.avail_out;
        if (n && send_chunk(d,d->output,n)) return -1;
    } while (result != Z_STREAM_END && (flush == Z_FINISH || d->z.avail_in));
    return 0;
}

static la_ssize_t write_tar(struct archive *a, void *data, const void *buf, size_t n)
{
    (void)a;
    Diagnostics *d = data;
    d->z.next_in = (Bytef *)buf; d->z.avail_in = (uInt)n;
    return deflate_chunks(d,Z_NO_FLUSH) ? -1 : (la_ssize_t)n;
}

static int member(struct archive *a, struct archive_entry *e, const char *name, uint64_t size)
{
    archive_entry_clear(e);
    archive_entry_set_pathname(e,name);
    archive_entry_set_filetype(e,AE_IFREG);
    archive_entry_set_perm(e,0600);
    archive_entry_set_size(e,(la_int64_t)size);
    return archive_write_header(a,e) == ARCHIVE_OK ? 0 : -1;
}

static int member_data(struct archive *a, struct archive_entry *e, const char *name, const void *p, size_t n)
{
    return member(a,e,name,n) || archive_write_data(a,p,n) != (la_ssize_t)n ? -1 : 0;
}

static int member_json(struct archive *a, struct archive_entry *e, const char *name, json_object *o)
{
    size_t n;
    const char *p = json_object_to_json_string_length(o,JSON_C_TO_STRING_PRETTY,&n);
    return !p || member_data(a,e,name,p,n) ? -1 : 0;
}

static int member_file(Diagnostics *d, struct archive *a, struct archive_entry *e, const DiagFile *f)
{
    if (member(a,e,f->name,f->size)) return -1;
    for (uint64_t left=f->size; left;) {
        if (!time_left(d)) return -1;
        size_t n = left > sizeof(d->input) ? sizeof(d->input) : (size_t)left;
        ssize_t got = read(f->fd,d->input,n);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0 || archive_write_data(a,d->input,(size_t)got) != got) return -1;
        left -= (size_t)got;
    }
    return 0;
}

#ifdef INNEROS_PS5
static int read_kernel(uint64_t address, void *buffer, size_t size, void *context)
{
    Diagnostics *d = context;
    return !time_left(d) || kernel_copyout(address,buffer,size);
}
#endif

void export_diagnostics(Manager *m, Http *r)
{
    static pthread_mutex_t export_lock = PTHREAD_MUTEX_INITIALIZER;
    if (pthread_mutex_trylock(&export_lock)) { api_error(r,409,"A diagnostics export is already running"); return; }
    Diagnostics *d = calloc(1,sizeof(*d));
    char *ring = NULL;
    json_object *settings = NULL, *system = NULL;
    struct archive *a = NULL;
    struct archive_entry *entry = NULL;
    bool z_ready = false, stream_failed = false;
    if (!d) goto setup_failed;
    d->deadline = mono_ms()+DIAG_TIMEOUT_MS;
    if (collect(d,m->root)) {
        if (errno == EFBIG) {
            char error[IO_ERROR];
            snprintf(error,sizeof(error),"Diagnostics exceeds %u MiB or %u files; remove old diagnostic logs and try again",
                     (unsigned)DIAG_MIB,(unsigned)DIAG_FILES);
            api_error(r,413,error);
        }
        else if (errno == ETIMEDOUT) api_error(r,503,"Diagnostics export timed out");
        else api_error(r,500,"Could not collect diagnostics files");
        goto done;
    }
#ifdef INNEROS_PS5
    KernelDump dump = { .firmware=kernel_get_fw_version(),
        .soc_id=(uint32_t)sceKernelGetMainSocId(),
        .text_base=(uint64_t)KERNEL_ADDRESS_TEXT_BASE,
        .data_base=(uint64_t)KERNEL_ADDRESS_DATA_BASE,
        .allproc=(uint64_t)KERNEL_ADDRESS_ALLPROC };
    kernel_diag_find(&dump,read_kernel,d);
    if (dump.ksize > DIAG_SIZE-d->bytes) {
        api_error(r,413,"Diagnostics exceeds 256 MiB including the kernel image; remove old diagnostic logs and try again");
        goto done;
    }
#endif
    Settings cfg;
    pthread_mutex_lock(&m->lock);
    cfg = m->cfg;
    pthread_mutex_unlock(&m->lock);
    settings = settings_json(&cfg);
    system = system_info();
    ring = malloc(IO_RING * IO_RING_RECORD);
    a = archive_write_new();
    entry = archive_entry_new();
    if (!settings || !system || !ring || !a || !entry) goto setup_failed;
    json_object_object_add(settings,"token",json_object_new_string("[REDACTED]"));
    size_t ring_size = ring_snapshot(m->ring,ring);
    if (deflateInit2(&d->z,Z_BEST_SPEED,Z_DEFLATED,MAX_WBITS+16,8,Z_DEFAULT_STRATEGY) != Z_OK) goto setup_failed;
    z_ready = true;
    d->socket = r->fd;
    if (archive_write_set_format_pax_restricted(a) != ARCHIVE_OK || archive_write_set_bytes_per_block(a,0) != ARCHIVE_OK ||
        archive_write_open(a,d,NULL,write_tar,NULL) != ARCHIVE_OK) goto setup_failed;
    if (!time_left(d)) {
        archive_write_fail(a);
        api_error(r,503,"Diagnostics export timed out");
        goto done;
    }
    if (fcntl(r->fd,F_SETFL,O_NONBLOCK) < 0) goto setup_failed;

    static const char headers[] = "Content-Disposition: attachment; filename=\"inneros-diagnostics.tar.gz\"\r\n"
        "Transfer-Encoding: chunked\r\n";
    if (http_head(r,200,"application/gzip",UINT64_MAX,headers) ||
        member_data(a,entry,"NOTICE.txt",notice,sizeof(notice)-1) ||
#ifdef INNEROS_PS5
        member_data(a,entry,"kernel/README.txt",kernel_readme,sizeof(kernel_readme)-1) ||
#endif
        member_json(a,entry,"system.json",system) ||
        member_json(a,entry,"manager.json",settings) || member_data(a,entry,"ring.log",ring,ring_size)) goto interrupted;
    for (size_t i=0; i<d->count; ++i)
        if (member_file(d,a,entry,&d->files[i])) goto interrupted;
#ifdef INNEROS_PS5
    if (kernel_diag_export(a,entry,&dump,read_kernel,d)) goto interrupted;
#endif
    if (archive_write_close(a) != ARCHIVE_OK || deflate_chunks(d,Z_FINISH) ||
        send_bytes(d,"0\r\n\r\n",5)) goto interrupted;
    goto done;

setup_failed:
    if (a) archive_write_fail(a);
    api_error(r,500,"Could not prepare diagnostics archive");
    goto done;
interrupted:
    /* No terminating HTTP chunk: clients must treat the response as failed. */
    archive_write_fail(a);
    stream_failed = true;
done:
    archive_entry_free(entry);
    if (a) archive_write_free(a);
    if (z_ready) deflateEnd(&d->z);
    free(ring);
    json_object_put(settings);
    json_object_put(system);
    if (d) {
        for (size_t i=0; i<d->count; ++i) close(d->files[i].fd);
        free(d);
    }
    pthread_mutex_unlock(&export_lock);
    if (stream_failed) log_line(m->ring,"manager","warn","Diagnostics export stream interrupted");
}
