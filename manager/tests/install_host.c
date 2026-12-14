/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "installs.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define G IO_GIB

/* Replaces libc's posix_fallocate so the tests can model a filesystem that
 * allocates, one that lies about it, and one that cannot allocate at all. */
static enum { REAL, LIES, UNSUPPORTED, FULL } fs_mode = REAL;

int posix_fallocate(int fd, off_t offset, off_t len)
{
    switch (fs_mode) {
    case LIES: return 0;
    case UNSUPPORTED: return EOPNOTSUPP;
    case FULL: return ENOSPC;
    default: return fallocate(fd,0,offset,len) ? errno : 0;
    }
}

static bool exists(const char *path)
{
    struct stat st;
    return !lstat(path,&st);
}

static void space(void)
{
    /* 300 GiB volume: the 32 GiB floor wins over 5% (15 GiB). */
    assert(!space_refused(100*G,300*G,68*G) && space_refused(100*G,300*G,68*G+1));
    /* 1000 GiB volume: 5% (50 GiB) wins over the floor. */
    assert(!space_refused(100*G,1000*G,50*G) && space_refused(100*G,1000*G,50*G+1));
    /* Free space at or below the reserve leaves nothing to hand out. */
    assert(!space_refused(32*G,300*G,0) && space_refused(32*G,300*G,1) && space_refused(0,300*G,1));
    char message[IO_ERROR];
    assert(space_check(".",UINT64_MAX / 2,message,sizeof(message)) && errno == ENOSPC);
    assert(strstr(message,"Not enough free space"));
}

static void alloc(const char *dir)
{
    char path[1024];
    snprintf(path,sizeof(path),"%s/image.img",dir);
    struct stat st;
    /* Real preallocation is backed by blocks. */
    fs_mode = REAL;
    assert(!image_allocate(path,4 << 20,true,NULL));
    assert(!stat(path,&st) && st.st_size == 4 << 20 && (uint64_t)st.st_blocks * 512 >= (4u << 20));
    unlink(path);
    /* A filesystem without fallocate falls back to zero fill and is still verified. */
    fs_mode = UNSUPPORTED;
    assert(!image_allocate(path,4 << 20,true,NULL));
    assert(!stat(path,&st) && (uint64_t)st.st_blocks * 512 >= (4u << 20));
    unlink(path);
    /* A success that left the image sparse is an error, and leaves no file behind. */
    fs_mode = LIES;
    assert(image_allocate(path,4 << 20,true,NULL) && errno == ENOTSUP && !exists(path));
    assert(strstr(io_strerror(ENOTSUP),"could not be verified"));
    /* A hard allocation error is reported as is. */
    fs_mode = FULL;
    assert(image_allocate(path,4 << 20,true,NULL) && errno == ENOSPC && !exists(path));
    assert(strstr(io_strerror(ENOSPC),"not enough free space"));
    /* Sparse creation stays available for images that are not disks. */
    assert(!image_allocate(path,4 << 20,false,NULL));
    int fd = open(path,O_RDONLY);
    assert(fd >= 0 && image_verify(fd,4 << 20) == ENOTSUP && !image_verify(fd,0));
    close(fd);
    unlink(path);
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1],"space")) { space(); return 0; }
    if (argc == 3 && !strcmp(argv[1],"alloc")) { alloc(argv[2]); return 0; }
    assert(memory_valid(5,4096) && memory_valid(6,4608) && memory_valid(10,512));
    assert(!memory_valid(6,4610) && !memory_valid(11,0) && !memory_valid(0,4096) && !memory_valid(5,4095));
    assert(argc == 4);
    if (!strcmp(argv[1],"hash")) {
        char out[128]; assert(!sha512crypt(argv[2],argv[3],out)); puts(out); return 0;
    }
    assert(!strcmp(argv[1],"result"));
    char error[IO_ERROR];
    json_object *c = json_file(argv[2]), *s = json_object_new_object();
    assert(c);
    int rc = provision_result(c,s,error);
    const char *state = string_field(s,"state");
    assert(state && !strcmp(state,argv[3]));
    if (!rc && ostree_boot(field(s,"boot"))) {
        char recipe[2048], args[256];
        assert(ostree_recipe(field(s,"boot"),recipe,sizeof(recipe),args) > 0);
        assert(strstr(recipe,"xmount.6=0x400|0|tmpfs|tmpfs|/newroot/run|mode=0755\n"));
        puts(args); fputs(recipe,stdout);
    }
    json_object_put(c); json_object_put(s);
    return 0;
}
