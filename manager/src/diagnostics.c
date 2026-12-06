/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "inneros.h"
#include "kernel_diag.h"
#include <archive.h>
#include <archive_entry.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>
#include <zlib.h>

#ifdef INNEROS_PS5
#include <ps5/kernel.h>
extern int sceKernelGetHwModelName(char *);
extern int sceKernelGetMainSocId(void);
#endif

/* Selected files plus a <=128 MiB image and diagnostics metadata must fit.
 * Reject before HTTP headers rather than silently omitting discovery reports. */
#define DIAG_FILES 256
#define DIAG_MIB 256
#define DIAG_SIZE (DIAG_MIB * 1024u * 1024u)
#define DIAG_BLOCK 16384

static const char notice[] =
    "InnerOS Developer diagnostics\n\n"
    "WARNING: This archive may contain sensitive data. NEVER share it publicly.\n"
    "Review it before sending it privately to a trusted developer. Logs,\n"
    "firmware discovery caches and reports can include personal information,\n"
    "credentials, addresses or system details. On PS5 it includes a read-only\n"
    "running kernel image; kernel/error.json marks partial or text-only dumps.\n\n"
    "manager.json is a snapshot of effective settings with the access code\n"
    "redacted. Authentication files, guest disks, password hashes, installation\n"
    "configuration and raw boot command lines are not included. Discovery\n"
    "results under core/fw/ and bundle-versions.json are included when present.\n";

static const char kernel_readme[] =
    "To start a new PS5 firmware sig-scan, run\n"
    "  tools/ps5-fw-import-diag.py inneros-diagnostics.tar.gz\n"
    "from the lkl-kernel repository. Selected diagnostics are limited to\n"
    "256 MiB and 256 files; the kernel image is limited to 128 MiB.\n"
    "Inspect NOTICE.txt before sharing privately; never publish the archive.\n";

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
    z_stream z;
    unsigned char input[DIAG_BLOCK], output[DIAG_BLOCK];
} Diagnostics;

static int add_file(Diagnostics *d, int dir, const char *prefix, const char *name)
{
    int fd = fs_openat(dir,name,O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT || errno == ELOOP || errno == EMLINK ? 0 : -1;
    struct stat s;
    int rc = fstat(fd,&s);
    if (!rc && S_ISREG(s.st_mode) && s.st_nlink <= 1) {
        if (s.st_size < 0 || (uint64_t)s.st_size > DIAG_SIZE-d->bytes || d->count == DIAG_FILES) {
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
#ifdef INNEROS_PS5
    json_object_object_add(o,"platform",json_object_new_string("PS5"));
    uint32_t sdk = kernel_get_fw_version();
    if (sdk) {
        char version[16], packed[16];
        snprintf(version,sizeof(version),"%x.%02x",sdk >> 24,(sdk >> 16) & 0xff);
        snprintf(packed,sizeof(packed),"0x%08x",sdk);
        json_object_object_add(o,"firmware",json_object_new_string(version));
        json_object_object_add(o,"system_sdk_version",json_object_new_string(packed));
    }
    int soc = sceKernelGetMainSocId();
    if (soc > 0) json_object_object_add(o,"soc_id",json_object_new_int(soc));
    char model[1000] = {0};
    if (!sceKernelGetHwModelName(model)) {
        size_t n = strnlen(model,sizeof(model));
        if (n && n < sizeof(model))
            json_object_object_add(o,"console_model",json_object_new_string_len(model,(int)n));
    }
#else
    json_object_object_add(o,"platform",json_object_new_string("host"));
#endif
    return o;
}

static int send_chunk(int fd, const unsigned char *data, size_t n)
{
    char length[32];
    int k = snprintf(length,sizeof(length),"%zx\r\n",n);
    return fd_write(fd,length,(size_t)k) || fd_write(fd,data,n) || fd_write(fd,"\r\n",2) ? -1 : 0;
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
        if (n && send_chunk(d->socket,d->output,n)) return -1;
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
        size_t n = left > sizeof(d->input) ? sizeof(d->input) : (size_t)left;
        if (fd_read(f->fd,d->input,n) || archive_write_data(a,d->input,n) != (la_ssize_t)n) return -1;
        left -= n;
    }
    return 0;
}

#ifdef INNEROS_PS5
static int read_kernel_page(uint64_t addr, void *page, size_t size, void *unused)
{
    (void)unused;
    return kernel_copyout(addr,page,size);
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
    bool z_ready = false;
    if (!d) goto setup_failed;
    if (collect(d,m->root)) {
        if (errno == EFBIG) {
            char error[IO_ERROR];
            snprintf(error,sizeof(error),"Diagnostics exceeds %u MiB or %u files; remove old diagnostic logs and try again",
                     (unsigned)DIAG_MIB,(unsigned)DIAG_FILES);
            api_error(r,413,error);
        }
        else api_error(r,500,"Could not collect diagnostics files");
        goto done;
    }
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

    static const char headers[] = "Content-Disposition: attachment; filename=\"inneros-diagnostics.tar.gz\"\r\n"
        "Transfer-Encoding: chunked\r\n";
    if (http_head(r,200,"application/gzip",UINT64_MAX,headers) ||
        member_data(a,entry,"NOTICE.txt",notice,sizeof(notice)-1) ||
        member_data(a,entry,"kernel/README.txt",kernel_readme,sizeof(kernel_readme)-1) ||
        member_json(a,entry,"system.json",system) ||
        member_json(a,entry,"manager.json",settings) || member_data(a,entry,"ring.log",ring,ring_size)) goto interrupted;
    for (size_t i=0; i<d->count; ++i)
        if (member_file(d,a,entry,&d->files[i])) goto interrupted;
#ifdef INNEROS_PS5
    KernelLayout layout;
    char record[PATH_MAX];
    if (path_make(record,m->root,"core/fw/last-layout.json") ||
        kernel_diag_layout(kernel_get_fw_version(),(uint32_t)sceKernelGetMainSocId(),
                           (uint64_t)KERNEL_ADDRESS_TEXT_BASE,record,read_kernel_page,NULL,&layout) ||
        kernel_diag_export(a,entry,&layout,read_kernel_page,NULL)) goto interrupted;
#endif
    if (archive_write_close(a) != ARCHIVE_OK || deflate_chunks(d,Z_FINISH) || fd_write(r->fd,"0\r\n\r\n",5)) goto interrupted;
    goto done;

setup_failed:
    api_error(r,500,"Could not prepare diagnostics archive");
    goto done;
interrupted:
    /* No terminating HTTP chunk: clients must treat the response as failed. */
    archive_write_fail(a);
    log_line(m->ring,"manager","warn","Diagnostics export stream interrupted");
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
}
