/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "ext4.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#define ROOT_INO 2
#define DIR_LIMIT (16u << 20)
#define DIRS 24
#define DEPTH 64
#define PATH_LIMIT 4096
#define EXTENTS_FL 0x80000u
#define INLINE_FL 0x10000000u
/* filetype, needs recovery, extents, 64bit, mmp, flex_bg, ea_inode, csum_seed, largedir, inline_data, casefold */
#define KNOWN_INCOMPAT (0x2u | 0x4u | 0x40u | 0x80u | 0x100u | 0x200u | 0x400u | 0x2000u | 0x4000u | 0x8000u | 0x20000u)

typedef struct { uint32_t ino; char *data; size_t size; } Dir;

struct Ext4 {
    Ext4Read read;
    void *ctx;
    uint64_t size;
    uint32_t block, inodes, group_inodes, first_block, inode_size, desc_size;
    uint32_t root, var;
    Dir dirs[DIRS];
    unsigned next_dir, trees;                               /* trees: how many more extent blocks one file may have */
};

static uint16_t u16(const void *p) { const unsigned char *b = p; return (uint16_t)(b[0] | b[1] << 8); }
static uint32_t u32(const void *p) { return u16(p) | (uint32_t)u16((const char *)p+2) << 16; }

static int bad(void) { errno = EIO; return -1; }

static int fetch(Ext4 *fs, uint64_t at, void *buf, size_t len)
{
    if (at > fs->size || len > fs->size-at) return bad();
    return fs->read(fs->ctx,at,buf,len);
}

Ext4 *ext4_open(Ext4Read read, void *ctx, uint64_t size)
{
    unsigned char sb[1024];
    Ext4 *fs = calloc(1,sizeof(*fs));
    if (!fs) return NULL;
    fs->read = read; fs->ctx = ctx; fs->size = size;
    if (fetch(fs,1024,sb,sizeof(sb))) goto fail;
    uint32_t shift = u32(sb+24), incompat = u32(sb+96);
    if (u16(sb+56) != 0xef53 || shift > 6 || incompat & ~KNOWN_INCOMPAT) { errno = EINVAL; goto fail; }
    fs->block = 1024u << shift;
    fs->inodes = u32(sb); fs->first_block = u32(sb+20); fs->group_inodes = u32(sb+40);
    fs->inode_size = u32(sb+76) ? u16(sb+88) : 128;
    fs->desc_size = incompat & 0x80 ? u16(sb+254) : 32;
    if (!fs->group_inodes || fs->inode_size < 128 || fs->inode_size > fs->block || fs->desc_size < 32 || fs->desc_size > 1024) { errno = EINVAL; goto fail; }
    fs->root = ROOT_INO;
    return fs;
fail:;
    int err = errno;
    ext4_close(fs); errno = err;
    return NULL;
}

void ext4_close(Ext4 *fs)
{
    if (!fs) return;
    for (size_t i = 0; i < DIRS; ++i) free(fs->dirs[i].data);
    free(fs);
}

static int node_read(Ext4 *fs, uint32_t ino, Ext4Node *node)
{
    unsigned char desc[64] = {0}, raw[128];
    if (!ino || ino > fs->inodes) return bad();
    uint64_t group = (ino-1)/fs->group_inodes, slot = (ino-1)%fs->group_inodes;
    size_t len = fs->desc_size < sizeof(desc) ? fs->desc_size : sizeof(desc);
    if (fetch(fs,((uint64_t)fs->first_block+1)*fs->block + group*fs->desc_size,desc,len)) return -1;
    uint64_t table = u32(desc+8) | (uint64_t)(len >= 64 ? u32(desc+0x28) : 0) << 32;
    if (table > fs->size/fs->block || fetch(fs,table*fs->block + slot*fs->inode_size,raw,sizeof(raw))) return bad();
    *node = (Ext4Node){.ino = ino, .mode = u16(raw), .size = u32(raw+4) | (uint64_t)u32(raw+108) << 32, .flags = u32(raw+32)};
    memcpy(node->block,raw+40,sizeof(node->block));
    if (!u16(raw+26)) { errno = ENOENT; return -1; }        /* no links: deleted */
    return 0;
}

static unsigned kind(const Ext4Node *node) { return node->mode & 0xf000; }
bool ext4_is_dir(const Ext4Node *node) { return kind(node) == 0x4000; }
bool ext4_is_file(const Ext4Node *node) { return kind(node) == 0x8000; }

/* Copies what the extents below this tree node hold into the file's zeroed buffer. */
static int extents(Ext4 *fs, const unsigned char *tree, size_t room, unsigned depth, char *out, size_t size)
{
    unsigned count = u16(tree+2);
    if (u16(tree) != 0xf30a || u16(tree+6) != depth || 12+(size_t)count*12 > room) return bad();
    int rc = 0;
    char *below = depth ? malloc(fs->block) : NULL;
    if (depth && !below) return -1;
    for (unsigned i = 0; i < count && !rc; ++i) {
        const unsigned char *e = tree+12+i*12;
        uint64_t at = (uint64_t)u32(e)*fs->block;
        if (at >= size) break;
        if (depth) {
            uint64_t next = u32(e+4) | (uint64_t)u16(e+8) << 32;
            rc = !fs->trees || !fs->trees-- || next > fs->size/fs->block ? bad() : fetch(fs,next*fs->block,below,fs->block);
            if (!rc) rc = extents(fs,(unsigned char *)below,fs->block,depth-1,out,size);
            continue;
        }
        unsigned blocks = u16(e+4);
        if (blocks > 32768) continue;                       /* allocated, never written: zeros */
        uint64_t from = u32(e+8) | (uint64_t)u16(e+6) << 32, len = (uint64_t)blocks*fs->block;
        if (len > size-at) len = size-at;
        rc = from > fs->size/fs->block ? bad() : fetch(fs,from*fs->block,out+at,(size_t)len);
    }
    free(below);
    return rc;
}

char *ext4_load(Ext4 *fs, const Ext4Node *node, size_t limit, size_t *size)
{
    if (node->size > limit) { errno = EFBIG; return NULL; }
    if (node->flags & INLINE_FL) { errno = ENOTSUP; return NULL; }
    size_t n = (size_t)node->size;
    char *out = calloc(1,n+1);
    if (!out) return NULL;
    if (kind(node) == 0xa000 && n < sizeof(node->block) && !(node->flags & EXTENTS_FL)) memcpy(out,node->block,n);
    else if (n) {
        unsigned depth = u16(node->block+6);
        if (!(node->flags & EXTENTS_FL) || depth > 5) { bad(); goto fail; }
        fs->trees = 4096;
        if (extents(fs,node->block,sizeof(node->block),depth,out,n)) goto fail;
    }
    if (size) *size = n;
    return out;
fail:;
    int err = errno;
    free(out); errno = err;
    return NULL;
}

static const Dir *directory(Ext4 *fs, uint32_t ino)
{
    for (size_t i = 0; i < DIRS; ++i) if (fs->dirs[i].data && fs->dirs[i].ino == ino) return &fs->dirs[i];
    Ext4Node node;
    if (node_read(fs,ino,&node)) return NULL;
    if (!ext4_is_dir(&node)) { errno = ENOTDIR; return NULL; }
    size_t size;
    char *data = ext4_load(fs,&node,DIR_LIMIT,&size);
    if (!data) return NULL;
    Dir *d = &fs->dirs[fs->next_dir++ % DIRS];
    free(d->data);
    *d = (Dir){.ino = ino, .data = data, .size = size};
    return d;
}

/* The entry at *at, or the next one with a name; its number is 0 at the end. */
static uint32_t entry(const Ext4 *fs, const Dir *d, size_t *at, char name[256])
{
    while (*at+8 <= d->size) {
        const char *e = d->data + *at;
        size_t room = fs->block - *at % fs->block, step = u16(e+4), n = (unsigned char)e[6];
        if (step == 65535 || !step) step = room;            /* a 64 KiB block's single entry */
        if (step < 8 || step > room || step % 4) { *at += room; continue; }
        *at += step;
        if (!u32(e) || !n || n+8 > step || memchr(e+8,0,n) || memchr(e+8,'/',n)) continue;
        memcpy(name,e+8,n); name[n] = 0;
        return u32(e);
    }
    return 0;
}

static uint32_t child(Ext4 *fs, uint32_t dir, const char *name)
{
    const Dir *d = directory(fs,dir);
    char found[256];
    if (!d) return 0;
    size_t at = 0;
    for (uint32_t ino; (ino = entry(fs,d,&at,found));) if (!strcmp(found,name)) return ino;
    errno = ENOENT;
    return 0;
}

int ext4_find(Ext4 *fs, const char *path, Ext4Node *node)
{
    char rest[PATH_LIMIT], name[256];
    uint32_t above[DEPTH];
    size_t depth = 0;
    unsigned links = 0;
    if (strlen(path) >= sizeof(rest)) { errno = ENAMETOOLONG; return -1; }
    strcpy(rest,path);
    above[0] = fs->root;
    if (node_read(fs,fs->root,node)) return -1;
    for (char *s = rest;;) {
        s += strspn(s,"/");
        size_t n = strcspn(s,"/");
        if (!n) return 0;
        if (n >= sizeof(name)) { errno = ENAMETOOLONG; return -1; }
        memcpy(name,s,n); name[n] = 0;
        s += n;
        if (!strcmp(name,".")) continue;
        if (!strcmp(name,"..")) {
            if (depth) --depth;
            if (node_read(fs,above[depth],node)) return -1;
            continue;
        }
        uint32_t ino = !depth && fs->var && !strcmp(name,"var") ? fs->var : child(fs,above[depth],name);
        if (!ino || node_read(fs,ino,node)) return -1;
        if (kind(node) != 0xa000) {
            if (ext4_is_dir(node)) {
                if (++depth == DEPTH) { errno = ELOOP; return -1; }
                above[depth] = ino;
            } else if (s[strspn(s,"/")]) { errno = ENOTDIR; return -1; }
            continue;
        }
        size_t len, tail = strlen(s);
        if (++links > 40) { errno = ELOOP; return -1; }
        char *target = ext4_load(fs,node,PATH_LIMIT-1,&len), *whole = NULL;
        if (target && len+tail+1 <= sizeof(rest)) whole = malloc(len+tail+1);
        if (!whole) { free(target); if (target) errno = ENAMETOOLONG; return -1; }
        memcpy(whole,target,len); memcpy(whole+len,s,tail+1);
        if (*target == '/') depth = 0;
        free(target);
        memcpy(rest,whole,len+tail+1);
        free(whole);
        s = rest;
        if (node_read(fs,above[depth],node)) return -1;
    }
}

int ext4_root(Ext4 *fs, const char *root, const char *var)
{
    Ext4Node r, v;
    if (ext4_find(fs,root,&r) || ext4_find(fs,var,&v)) return -1;
    if (!ext4_is_dir(&r) || !ext4_is_dir(&v)) { errno = ENOTDIR; return -1; }
    fs->root = r.ino; fs->var = v.ino;
    return 0;
}

char *ext4_file(Ext4 *fs, const char *path, size_t limit, size_t *size)
{
    Ext4Node node;
    if (ext4_find(fs,path,&node)) return NULL;
    if (!ext4_is_file(&node)) { errno = EINVAL; return NULL; }
    return ext4_load(fs,&node,limit,size);
}

int ext4_list(Ext4 *fs, const char *path, int (*visit)(void *ctx, const char *name), void *ctx)
{
    Ext4Node node;
    if (ext4_find(fs,path,&node)) return -1;
    if (!ext4_is_dir(&node)) { errno = ENOTDIR; return -1; }
    Dir d = {.ino = node.ino};
    d.data = ext4_load(fs,&node,DIR_LIMIT,&d.size);         /* its own copy: visit looks up other paths */
    if (!d.data) return -1;
    char name[256];
    size_t at = 0;
    int rc = 0;
    while (!rc && entry(fs,&d,&at,name)) if (strcmp(name,".") && strcmp(name,"..")) rc = visit(ctx,name);
    free(d.data);
    return rc;
}
