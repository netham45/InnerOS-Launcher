/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "root.h"
#include <archive.h>
#include <archive_entry.h>
#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <zlib.h>

#define BLOCK 65536
#define EXTENTS 262144
#define MAX_META 1048576

typedef struct { uint64_t at, size; } Extent;
typedef struct {
    RootDisk *disk;
    uint64_t size, data;
    Extent *ext;
    size_t count, capacity;
} Sparse;

static int extent(void *ctx, uint64_t at, uint64_t size)
{
    Sparse *s = ctx;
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
        uint64_t at = s->ext[i].at;
        for (uint64_t left=s->ext[i].size;left;) {
            size_t bytes = left>BLOCK ? BLOCK : (size_t)left;
            if (root_read(s->disk,at,buf,bytes) || gz(f,buf,bytes)) return -1;
            at += bytes; left -= bytes;
        }
    }
    return padding(f,wire);
}

int export_install(Manager *m, Http *r, const char *id, bool check, char error[IO_ERROR])
{
    char path[PATH_MAX], extra[144];
    path_make(path,m->root,"configs/%s.yaml",id);
    json_object *cfg = install_yaml(path,m->root,id,error), *state = NULL, *clean = NULL;
    Sparse disk = {0};
    unsigned char *buf = NULL;
    int rc = 1;
    if (!cfg) goto done;
    path_make(path,m->root,"state/%s.json",id); state = json_file(path);
    const char *status = string_field(state,"state");
    if (!status || strcmp(status,"complete")) { snprintf(error,IO_ERROR,"Only completed installations can be exported"); goto done; }
    json_object *st = field(cfg,"storage");
    const char *dir = string_field(st,"dir");
    disk.size = json_object_get_int64(field(st,"disk_gib"))*IO_GIB;
    buf = malloc(BLOCK);
    if (!buf || !(disk.disk = root_open(dir,field(st,IO_ROOT_SETS),disk.size,false)) ||
        (!check && root_scan(disk.disk,buf,BLOCK,extent,&disk))) {
        snprintf(error,IO_ERROR,"Could not read the disk image: %s",strerror(errno)); goto done;
    }
    if (check) { rc = 0; goto done; }
    json_object_object_del(st,IO_ROOT_SETS);
    clean = json_object_new_object();
    json_object_object_add(clean,"state",json_object_new_string("complete"));
    if (field(state,"boot")) json_object_object_add(clean,"boot",json_object_get(field(state,"boot")));
    if (field(state,"os_release")) json_object_object_add(clean,"os_release",json_object_get(field(state,"os_release")));
    if (field(state,"autologin")) json_object_object_add(clean,"autologin",json_object_get(field(state,"autologin")));
    json_object_object_add(field(cfg,"dashboard"),"title_id",NULL);
    json_object_object_del(cfg,"pins");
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
            !tar_sparse(g,IO_ROOT_IMAGE,&disk,buf) && !gz(g,eof,sizeof(eof))) rc = 0;
    }
    if (gzclose(g) != Z_OK) rc = -1;
    if (rc) {
        log_line(m->ring,"manager","warn","Export stream interrupted");
        /* The response has no length: only a reset tells the browser that the file is not whole. */
        struct linger reset = {.l_onoff = 1};
        setsockopt(r->fd,SOL_SOCKET,SO_LINGER,&reset,sizeof(reset));
    }
done:
    root_close(disk.disk);
    free(disk.ext); free(buf);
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

static int read_image(struct archive *a, const char *stage, json_object *sets, uint64_t size)
{
    if (root_create(stage,size/IO_GIB,sets)) return -1;
    RootDisk *disk = root_open(stage,sets,size,true);
    if (!disk) return -1;
    const void *buf;
    size_t n;
    la_int64_t off;
    int rc;
    uint64_t prev = 0, remaining = available_above_reserve(stage);
    while ((rc=archive_read_data_block(a,&buf,&n,&off))==ARCHIVE_OK) {
        if (off<0 || (uint64_t)off<prev || (uint64_t)off>size || n>size-(uint64_t)off) { errno=EINVAL; break; }
        if (n > remaining) { errno = ENOSPC; break; }
        if (root_write(disk,(uint64_t)off,buf,n)) break;
        prev = (uint64_t)off+n;
        remaining -= n;
    }
    int ok = rc==ARCHIVE_EOF && !root_sync(disk) ? 0 : -1;
    root_close(disk);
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
    json_object *cfg = NULL, *state = NULL, *sets = NULL;
    bool initialized=false, disk=false, complete=false;
    uint64_t disk_size=0, legacy_swap_size=0;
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
            json_object *st = field(cfg,"storage"), *dash = field(cfg,"dashboard"), *boot = field(cfg,"boot");
            if (!json_object_is_type(st,json_type_object) || !json_object_is_type(dash,json_type_object) ||
                !json_object_is_type(boot,json_type_object)) goto end;
            json_object *legacy;
            if (json_object_object_get_ex(st,"swap_gib",&legacy)) {
                int64_t gib = json_object_get_int64(legacy);
                if (!json_object_is_type(legacy,json_type_int) || gib < 0 || (uint64_t)gib > IO_MAX_SWAP_GIB) goto end;
                legacy_swap_size = gib*IO_GIB;
                json_object_object_del(st,"swap_gib");
            }
            json_object_object_add(cfg,"id",json_object_new_string(id));
            json_object_object_add(st,"dir",json_object_new_string(path));
            json_object_object_add(dash,"title_id",NULL);
            json_object_object_del(cfg,"pins");
            json_object_object_del(st,IO_ROOT_SETS);
            /* The PS5 owner turns this on; an archive cannot. */
            json_object_object_del(boot,"share_localhost");
            if (install_validate(cfg,m->root,id,error)) { why = NULL; goto end; }
            disk_size = json_object_get_int64(field(st,"disk_gib"))*IO_GIB;
            if (m->stripe_ok) {
                uint64_t part;
                if (stripe_new_part(m,disk_size,IO_PART_FILES_ROOT_NEW,IO_ROOT_STRIPE_BYTES,&part)) { why = "Imported disk needs too many part files"; goto end; }
                sets = root_single_set(disk_size/IO_GIB,part);
                json_object_object_add(st,IO_ROOT_SETS,sets);
                if (root_check_fit(path,sets)) { why = "Imported striped disk will not fit in a session"; goto end; }
            }
        } else if (cfg && !state && !strcmp(name,"state.json")) {
            state = read_metadata(a,(uint64_t)size);
            const char *s = string_field(state,"state"), *profile = string_field(field(cfg,"distro"),"profile");
            const char *method = string_field(field(state,"boot"),"method");
            if (!s || strcmp(s,"complete") || (method && !strcmp(method,"ostree") && !ostree_boot(field(state,"boot"))) ||
                (!strcmp(profile,"bazzite") && !ostree_boot(field(state,"boot")))) goto end;
            json_object *filtered = json_object_new_object();
            json_object_object_add(filtered,"state",json_object_new_string("complete"));
            if (field(state,"boot")) json_object_object_add(filtered,"boot",json_object_get(field(state,"boot")));
            if (field(state,"os_release")) json_object_object_add(filtered,"os_release",json_object_get(field(state,"os_release")));
            json_object_object_add(filtered,"autologin",json_object_new_boolean(json_object_get_boolean(field(state,"autologin"))));
            json_object_put(state); state=filtered;
        } else if (state && !disk && !strcmp(name,IO_ROOT_IMAGE) && (uint64_t)size==disk_size) {
            if (read_image(a,stage,sets,disk_size)) { why = "Could not write the imported root image (disk may be full)"; goto end; }
            disk = true;
        } else if (disk && legacy_swap_size && !strcmp(name,IO_SWAP_IMAGE) && (uint64_t)size==legacy_swap_size) {
            if (archive_read_data_skip(a) != ARCHIVE_OK) goto end;
            legacy_swap_size = 0;
        } else goto end;
    }
    if (status!=ARCHIVE_EOF || !disk) goto end;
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
