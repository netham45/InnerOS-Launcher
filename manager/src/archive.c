/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "installs.h"
#include <archive.h>
#include <archive_entry.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#define BLOCK 65536
#define EXTENTS 262144
#define MAX_META 1048576

typedef struct { uint64_t at, size; } Extent;
typedef struct {
    int fd;
    uint64_t size, data;
    Extent *ext;
    size_t count, capacity;
} Sparse;

static int extent(Sparse *s, uint64_t at, uint64_t size)
{
    if (s->count && s->ext[s->count-1].at+s->ext[s->count-1].size == at) {
        s->ext[s->count-1].size += size;
    } else {
        if (s->count >= EXTENTS) { errno = EFBIG; return -1; }
        if (s->count == s->capacity) {
            size_t n = s->capacity ? 2*s->capacity : 64;
            Extent *p = realloc(s->ext,n*sizeof(*p));
            if (!p) return -1;
            s->ext = p; s->capacity = n;
        }
        s->ext[s->count++] = (Extent){at,size};
    }
    s->data += size;
    return 0;
}

static int scan_sparse(Sparse *s, unsigned char *b)
{
#if defined(SEEK_DATA) && defined(SEEK_HOLE)
    for (uint64_t at=0;at<s->size;) {
        off_t data = lseek(s->fd,(off_t)at,SEEK_DATA);
        if (data < 0) {
            if (errno == ENXIO) return 0;
            if (errno == EINVAL || errno == ENOTSUP || errno == ENOSYS) break;
            return -1;
        }
        off_t hole = lseek(s->fd,data,SEEK_HOLE);
        if (hole < 0 && (errno == EINVAL || errno == ENOTSUP || errno == ENOSYS)) break;
        if (hole <= data || (uint64_t)data < at || (uint64_t)hole > s->size) { errno = EIO; return -1; }
        if (extent(s,(uint64_t)data,(uint64_t)(hole-data))) return -1;
        at = (uint64_t)hole;
        if (at == s->size) return 0;
    }
    s->data = 0; s->count = 0;
#endif
    if (lseek(s->fd,0,SEEK_SET) < 0) return -1;
    const unsigned char zero[4096] = {0};
    for (uint64_t at=0;at<s->size;) {
        size_t n = s->size-at>BLOCK ? BLOCK : (size_t)(s->size-at);
        if (fd_read(s->fd,b,n)) return -1;
        for (size_t j=0;j<n;) {
            size_t size = n-j > sizeof(zero) ? sizeof(zero) : n-j;
            if (memcmp(b+j,zero,size) && extent(s,at+j,size)) return -1;
            j += size;
        }
        at += n;
    }
    return 0;
}

static int sparse_open(Sparse *s, const char *dir, const char *name, uint64_t size, unsigned char *buf)
{
    char path[PATH_MAX]; path_make(path,dir,"%s",name);
    s->fd = open(path,O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (s->fd < 0) return -1;
    struct stat st;
    if (fstat(s->fd,&st) || !S_ISREG(st.st_mode) || st.st_size < 0 || (uint64_t)st.st_size != size) { errno = EINVAL; return -1; }
    s->size = size;
    return scan_sparse(s,buf);
}

static int gz(gzFile f, const void *p, size_t size)
{
    return gzwrite(f,p,(unsigned)size) == (int)size ? 0 : -1;
}
static int padding(gzFile f, uint64_t size)
{
    static const unsigned char zero[512];
    size_t n = (512-(size&511))&511;
    return n ? gz(f,zero,n) : 0;
}

static int tar_header(gzFile f, const char *name, uint64_t size, char type)
{
    unsigned char h[512] = {0};
    memcpy(h,name,strlen(name));
    memcpy(h+100,"0000600",7); memcpy(h+108,"0000000",7); memcpy(h+116,"0000000",7);
    if (size < (UINT64_C(1)<<33)) snprintf((char *)h+124,12,"%011" PRIo64,size);
    else {
        h[124] = 0x80;
        for (unsigned i=0;i<8;++i) h[135-i] = (unsigned char)(size>>(8*i));
    }
    memcpy(h+136,"00000000000",11); memset(h+148,' ',8); h[156] = (unsigned char)type;
    memcpy(h+257,"ustar\0" "00",8);
    unsigned sum=0;
    for (size_t i=0;i<sizeof(h);++i) sum += h[i];
    snprintf((char *)h+148,7,"%06o",sum);
    return gz(f,h,sizeof(h));
}

static int tar_data(gzFile f, const char *name, const char *b, size_t size, char type)
{
    return tar_header(f,name,size,type) || gz(f,b,size) || padding(f,size) ? -1 : 0;
}

static int pax(char *b, size_t cap, const char *key, const char *value)
{
    size_t body = strlen(key)+strlen(value)+3, len = body+1;
    for (size_t n=10;len>=n;n*=10) ++len;
    int k = snprintf(b,cap,"%zu %s=%s\n",len,key,value);
    return k > 0 && (size_t)k < cap ? k : -1;
}

static unsigned digits(uint64_t v)
{
    unsigned n = 1;
    while (v>=10) { v/=10; ++n; }
    return n;
}

static int tar_sparse(gzFile f, const char *name, Sparse *s, unsigned char *buf)
{
    char number[24], x[256], actual[64], line[64];
    snprintf(number,sizeof(number),"%" PRIu64,s->size);
    snprintf(actual,sizeof(actual),"GNUSparseFile.0/%s",name);
    const char *keys[] = {"GNU.sparse.major","GNU.sparse.minor","GNU.sparse.name","GNU.sparse.realsize"};
    const char *values[] = {"1","0",name,number};
    size_t size = 0;
    for (size_t i=0;i<4;++i) {
        int k = pax(x+size,sizeof(x)-size,keys[i],values[i]);
        if (k < 0) return -1;
        size += (size_t)k;
    }
    /* An explicit EOF extent preserves trailing holes, including a fully
     * sparse image, with readers that expect GNU tar's terminal entry. */
    uint64_t map = digits(s->count+1)+1 + digits(s->size)+1+2;
    for (size_t i=0;i<s->count;++i) map += digits(s->ext[i].at)+digits(s->ext[i].size)+2;
    uint64_t wire = ((map+511)&~UINT64_C(511))+s->data;
    if (tar_data(f,"PaxHeaders.0/sparse",x,size,'x') || tar_header(f,actual,wire,'0')) return -1;
    size_t n = (size_t)snprintf(line,sizeof(line),"%zu\n",s->count+1);
    if (gz(f,line,n)) return -1;
    for (size_t i=0;i<s->count;++i) {
        n = (size_t)snprintf(line,sizeof(line),"%" PRIu64 "\n%" PRIu64 "\n",s->ext[i].at,s->ext[i].size);
        if (gz(f,line,n)) return -1;
    }
    n = (size_t)snprintf(line,sizeof(line),"%" PRIu64 "\n0\n",s->size);
    if (gz(f,line,n) || padding(f,map)) return -1;
    for (size_t i=0;i<s->count;++i) {
        if (lseek(s->fd,(off_t)s->ext[i].at,SEEK_SET)<0) return -1;
        for (uint64_t left=s->ext[i].size;left;) {
            size_t bytes = left>BLOCK ? BLOCK : (size_t)left;
            if (fd_read(s->fd,buf,bytes) || gz(f,buf,bytes)) return -1;
            left -= bytes;
        }
    }
    return padding(f,wire);
}

int export_install(Manager *m, Http *r, const char *id, char error[IO_ERROR])
{
    char path[PATH_MAX], extra[144];
    path_make(path,m->root,"configs/%s.yaml",id);
    json_object *cfg = install_yaml(path,m->root,id,error), *state = NULL, *clean = NULL;
    Sparse disk = {.fd=-1}, swap = {.fd=-1};
    unsigned char *buf = NULL;
    int rc = 1;
    if (!cfg) goto done;
    path_make(path,m->root,"state/%s.json",id); state = json_file(path);
    const char *status = string_field(state,"state");
    if (!status || strcmp(status,"complete")) { snprintf(error,IO_ERROR,"Only completed installations can be exported"); goto done; }
    json_object *st = field(cfg,"storage");
    const char *dir = string_field(st,"dir");
    uint64_t disk_size = json_object_get_int64(field(st,"disk_gib"))*IO_GIB, swap_size = json_object_get_int64(field(st,"swap_gib"))*IO_GIB;
    buf = malloc(BLOCK);
    if (!buf || sparse_open(&disk,dir,"root.img",disk_size,buf) || (swap_size && sparse_open(&swap,dir,"swap.img",swap_size,buf))) {
        snprintf(error,IO_ERROR,"Could not map installation images: %s",strerror(errno)); goto done;
    }
    clean = json_object_new_object();
    json_object_object_add(clean,"state",json_object_new_string("complete"));
    if (field(state,"boot")) json_object_object_add(clean,"boot",json_object_get(field(state,"boot")));
    if (field(state,"os_release")) json_object_object_add(clean,"os_release",json_object_get(field(state,"os_release")));
    json_object_object_add(field(cfg,"dashboard"),"title_id",NULL);
    snprintf(extra,sizeof(extra),"Content-Disposition: attachment; filename=\"inneros-%s.tar.gz\"\r\n",id);
    int out = dup(r->fd);
    gzFile g = out >= 0 ? gzdopen(out,"wb1") : NULL;
    if (!g) { if (out>=0) close(out); snprintf(error,IO_ERROR,"Could not create gzip stream"); goto done; }
    rc = -1;
    if (!http_head(r,200,"application/gzip",UINT64_MAX,extra)) {
        const char *c = json_object_to_json_string_ext(cfg,JSON_C_TO_STRING_PLAIN|JSON_C_TO_STRING_NOSLASHESCAPE);
        const char *s = json_object_to_json_string_ext(clean,JSON_C_TO_STRING_PLAIN|JSON_C_TO_STRING_NOSLASHESCAPE);
        static const unsigned char eof[1024];
        if (!tar_data(g,"config.yaml",c,strlen(c),'0') && !tar_data(g,"state.json",s,strlen(s),'0') &&
            !tar_sparse(g,"root.img",&disk,buf) && (!swap_size || !tar_sparse(g,"swap.img",&swap,buf)) && !gz(g,eof,sizeof(eof))) rc = 0;
    }
    if (gzclose(g) != Z_OK) rc = -1;
    if (rc) log_line(m->ring,"manager","warn","Export stream interrupted");
done:
    if (disk.fd >= 0) close(disk.fd);
    if (swap.fd >= 0) close(swap.fd);
    free(disk.ext); free(swap.ext); free(buf);
    json_object_put(cfg); json_object_put(state); json_object_put(clean);
    return rc;
}

typedef struct {
    Http *r;
    z_stream z;
    bool end, bad;
    unsigned char in[BLOCK], out[BLOCK];
} Upload;

static la_ssize_t inflate_read(struct archive *a, void *data, const void **out)
{
    Upload *u = data;
    *out = u->out;
    if (u->end) return 0;
    if (u->bad) return -1;
    u->z.next_out = u->out; u->z.avail_out = sizeof(u->out);
    while (u->z.avail_out == sizeof(u->out)) {
        if (!u->z.avail_in && u->r->remaining) {
            ssize_t n = http_read(u->r,u->in,sizeof(u->in));
            if (n < 0) break;
            u->z.next_in = u->in; u->z.avail_in = (unsigned)n;
        }
        int result = inflate(&u->z,Z_NO_FLUSH);
        if (result == Z_STREAM_END && !u->z.avail_in && !u->r->remaining) u->end = true;
        if (result != Z_OK && !u->end) break;
        size_t n = sizeof(u->out)-u->z.avail_out;
        if (n || u->end) return (la_ssize_t)n;
        if (!u->z.avail_in && !u->r->remaining) break;
    }
    u->bad = true;
    archive_set_error(a,EINVAL,"Invalid or truncated gzip stream");
    return -1;
}

static json_object *read_metadata(struct archive *a, uint64_t size)
{
    if (!size || size > MAX_META) return NULL;
    char *b = malloc((size_t)size);
    if (!b) return NULL;
    json_object *o = NULL;
    if (archive_read_data(a,b,(size_t)size) == (la_ssize_t)size) o = strict_json(b,(size_t)size);
    free(b);
    return o;
}

static int read_image(struct archive *a, const char *stage, const char *name, uint64_t size, bool reserve)
{
    char path[PATH_MAX]; path_make(path,stage,"%s",name);
    if (image_allocate(path,size,reserve,NULL)) return -1;
    int fd = open(path,O_WRONLY|O_NOFOLLOW|O_CLOEXEC);
    if (fd < 0) return -1;
    const void *buf;
    size_t n;
    la_int64_t off;
    int rc;
    uint64_t prev = 0, remaining = available(stage);
    while ((rc=archive_read_data_block(a,&buf,&n,&off))==ARCHIVE_OK) {
        if (off<0 || (uint64_t)off<prev || (uint64_t)off>size || n>size-(uint64_t)off) { errno=EINVAL; break; }
        if (!reserve && n > remaining) { errno = ENOSPC; break; }
        if (lseek(fd,off,SEEK_SET)<0 || fd_write(fd,buf,n)) break;
        prev = (uint64_t)off+n;
        if (!reserve) remaining -= n;
    }
    int ok = rc==ARCHIVE_EOF && !fsync(fd) ? 0 : -1;
    if (close(fd) && !ok) ok = -1;
    return ok;
}

static int get_id(Manager *m, const char *wanted, char id[64])
{
    char path[PATH_MAX]; struct stat s;
    strcpy(id,wanted);
    for (unsigned attempt=0;attempt<100;++attempt) {
        const char *patterns[] = {"disks/%s","configs/%s.yaml","state/%s.json"};
        bool free = true;
        for (size_t i=0;i<sizeof(patterns)/sizeof(*patterns);++i) {
            path_make(path,m->root,patterns[i],id);
            if (!lstat(path,&s)) { free = false; break; }
            if (errno != ENOENT) return -1;
        }
        if (free) return 0;
        unsigned toss;
        if (random_bytes(&toss,sizeof(toss))) return -1;
        snprintf(id,64,"%.50s-%08x",wanted,toss);
    }
    errno=EEXIST; return -1;
}

int import_install(Manager *m, Http *r, char id[64], char error[IO_ERROR])
{
    char stage[PATH_MAX], path[PATH_MAX]; path_make(stage,m->root,"disks/.import.new.XXXXXX");
    if (!mkdtemp(stage)) { snprintf(error,IO_ERROR,"Cannot create import staging directory"); return -1; }
    Upload *u = calloc(1,sizeof(*u));
    struct archive *a = archive_read_new();
    json_object *cfg = NULL, *state = NULL;
    bool initialized=false, disk=false, swap=false, complete=false;
    uint64_t disk_size=0, swap_size=0;
    const char *why = "Invalid InnerOS archive";
    int rc = -1;
    if (!a || !u) goto end;
    u->r = r;
    if (inflateInit2(&u->z,15+16) != Z_OK) goto end;
    initialized = true;
    if (archive_read_support_filter_none(a) != ARCHIVE_OK || archive_read_support_format_tar(a) != ARCHIVE_OK ||
        archive_read_open(a,u,NULL,inflate_read,NULL) != ARCHIVE_OK) goto end;
    struct archive_entry *e;
    int status;
    while ((status=archive_read_next_header(a,&e))==ARCHIVE_OK) {
        const char *name = archive_entry_pathname(e);
        la_int64_t size = archive_entry_size(e);
        if (!name || size < 0 || archive_entry_filetype(e)!=AE_IFREG || archive_entry_symlink(e) || archive_entry_hardlink(e)) goto end;
        if (!cfg && !strcmp(name,"config.yaml")) {
            cfg = read_metadata(a,(uint64_t)size);
            const char *old = string_field(cfg,"id");
            if (!valid_id(old) || get_id(m,old,id)) goto end;
            path_make(path,m->root,"disks/%s",id);
            json_object *st = field(cfg,"storage"), *dash = field(cfg,"dashboard");
            if (!json_object_is_type(st,json_type_object) || !json_object_is_type(dash,json_type_object)) goto end;
            json_object_object_add(cfg,"id",json_object_new_string(id));
            json_object_object_add(st,"dir",json_object_new_string(path));
            json_object_object_add(dash,"title_id",NULL);
            if (install_validate(cfg,m->root,id,error)) { why = NULL; goto end; }
            disk_size = json_object_get_int64(field(st,"disk_gib"))*IO_GIB;
            swap_size = json_object_get_int64(field(st,"swap_gib"))*IO_GIB;
            if (swap_size>available(stage)) { why = "Not enough free space for the imported swap image"; goto end; }
        } else if (cfg && !state && !strcmp(name,"state.json")) {
            state = read_metadata(a,(uint64_t)size);
            const char *s = string_field(state,"state"), *profile = string_field(field(cfg,"distro"),"profile");
            if (!s || strcmp(s,"complete") || (!strcmp(profile,"bazzite") && !ostree_boot(field(state,"boot")))) goto end;
            json_object *filtered = json_object_new_object();
            json_object_object_add(filtered,"state",json_object_new_string("complete"));
            if (field(state,"boot")) json_object_object_add(filtered,"boot",json_object_get(field(state,"boot")));
            if (field(state,"os_release")) json_object_object_add(filtered,"os_release",json_object_get(field(state,"os_release")));
            json_object_put(state); state=filtered;
        } else if (state && !disk && !strcmp(name,"root.img") && (uint64_t)size==disk_size) {
            if (read_image(a,stage,name,disk_size,false)) { why = "Could not write the imported root image (disk may be full)"; goto end; }
            disk = true;
        } else if (disk && swap_size && !swap && !strcmp(name,"swap.img") && (uint64_t)size==swap_size) {
            if (read_image(a,stage,name,swap_size,true)) { why = "Could not allocate the imported swap image"; goto end; }
            swap = true;
        } else goto end;
    }
    if (status!=ARCHIVE_EOF || !disk || (swap_size && !swap)) goto end;
    /* libarchive stops at the tar terminator. Drain only zero padding while
     * verifying the gzip trailer and full declared request length. */
    const void *rest;
    la_ssize_t n;
    while ((n=inflate_read(a,u,&rest))>0) {
        const unsigned char *p = rest;
        for (la_ssize_t i=0;i<n;++i) if (p[i]) goto end;
    }
    if (n<0 || !u->end || u->bad) goto end;
    if (commit_install(m,id,stage,cfg,state)) { why="Could not publish the imported installation"; goto end; }
    complete=true; rc=0;
end:
    if (a) archive_read_free(a);
    if (initialized) inflateEnd(&u->z);
    free(u);
    json_object_put(cfg); json_object_put(state);
    if (!complete) remove_images(stage);
    if (rc && why) snprintf(error,IO_ERROR,"%s",why);
    return rc;
}
