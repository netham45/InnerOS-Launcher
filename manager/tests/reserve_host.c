/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Free-space reserve refusals, and image reservation that never reaches posix_fallocate (syscall 530, which is nosys on PS5 10.60 and
 * raises SIGSYS).  Built with -DIO_NO_FALLOCATE: reserve_image then takes the PS5 path, and the posix_fallocate below aborts the test if
 * anything calls it. */
#include "installs.h"
#include "root.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int posix_fallocate(int fd, off_t offset, off_t len)
{
    (void)fd; (void)offset; (void)len;
    fputs("posix_fallocate was called on the PS5 path\n",stderr);
    abort();
}

static void write_file(const char *path, const char *text)
{
    int fd = open(path,O_WRONLY | O_CREAT | O_TRUNC,0600);
    assert(fd >= 0 && write(fd,text,strlen(text)) == (ssize_t)strlen(text) && !close(fd));
}

static void test_reserve_size(void)
{
    volume_reserve_set(32,5);
    assert(volume_reserve_bytes(100 * IO_GIB) == 32 * IO_GIB);        /* the fixed part wins on a small volume */
    assert(volume_reserve_bytes(1000 * IO_GIB) == 50 * IO_GIB);       /* 5% wins on a large one */
    volume_reserve_set(0,0);
    assert(volume_reserve_bytes(1000 * IO_GIB) == 0);
    volume_reserve_set(1,200);
    assert(volume_reserve_bytes(1000 * IO_GIB) == 1000 * IO_GIB);     /* percent is capped at 100 */
}

static void test_check(const char *dir)
{
    uint64_t avail, total;
    assert(volume_stats(dir,&avail,&total) && total >= avail && avail > 2 * IO_GIB);
    volume_reserve_set(0,0);
    assert(!volume_reserve_check(dir,1024 * 1024));
    assert(volume_reserve_check(dir,avail + 1) == -1 && errno == ENOSPC);
    /* A reserve one GiB above what is free refuses even a 1 MiB write. */
    volume_reserve_set(avail / IO_GIB + 1,0);
    assert(volume_reserve_check(dir,1024 * 1024) == -1 && errno == ENOSPC);
    assert(available_above_reserve(dir) == 0);
    /* Leaving exactly the reserve free is allowed; one byte more is not. */
    volume_reserve_set(0,0);
    uint64_t room = available_above_reserve(dir);
    assert(room == avail);
    assert(!volume_reserve_check(dir,room));
    assert(volume_reserve_check(dir,room + 1) == -1);
}

static void test_image_allocate(const char *dir)
{
    Manager m = {0};
    pthread_mutex_init(&m.lock,NULL);
    char path[PATH_MAX];
    assert(!path_make(path,dir,"image.img"));
    const uint64_t len = 3 * 1024 * 1024 + 123;

    /* Allowed: zero-filled by writes, never through posix_fallocate. */
    volume_reserve_set(0,0);
    assert(!image_allocate(path,len,&m));
    struct stat st;
    assert(!stat(path,&st) && (uint64_t)st.st_size == len); /* st_blocks is not checked: compressed file systems store zeros in no blocks */
    char *buf = malloc(len);
    int fd = open(path,O_RDONLY);
    assert(buf && fd >= 0 && read(fd,buf,len) == (ssize_t)len);
    for (uint64_t i = 0; i < len; ++i) assert(!buf[i]);
    close(fd); free(buf);
    assert(!unlink(path));

    /* Refused by the reserve: nothing is left behind. */
    volume_reserve_set(1ull << 20,0);
    errno = 0;
    assert(image_allocate(path,1024 * 1024,&m) == -1 && errno == ENOSPC);
    assert(lstat(path,&st) && errno == ENOENT);

    /* A new root disk (sparse) is refused the same way, and allowed without the reserve. */
    char stage[PATH_MAX];
    assert(!path_make(stage,dir,"stage"));
    assert(!mkdir(stage,0700));
    errno = 0;
    assert(root_create(stage,1,false) == -1 && errno == ENOSPC);
    char root[PATH_MAX];
    assert(!path_make(root,stage,IO_ROOT_IMAGE));
    assert(lstat(root,&st) && errno == ENOENT);
    volume_reserve_set(0,0);
    assert(!root_create(stage,1,false) && !stat(root,&st) && (uint64_t)st.st_size == IO_GIB);
    assert(!unlink(root) && !rmdir(stage));
    pthread_mutex_destroy(&m.lock);
}

static void test_swap_resize(const char *dir)
{
    Manager m = {0};
    pthread_mutex_init(&m.lock,NULL);
    pthread_cond_init(&m.changed,NULL);
    m.ring = ring_create();
    assert(m.ring && strlen(dir) < sizeof(m.root));
    strcpy(m.root,dir);
    char settings[PATH_MAX], error[IO_ERROR], swap[PATH_MAX], stage[PATH_MAX];
    assert(!path_make(settings,dir,"manager.yaml"));
    write_file(settings,"{}\n");
    assert(!path_make(swap,dir,IO_SWAP_IMAGE) && !path_make(stage,dir,IO_SWAP_IMAGE ".new"));

    volume_reserve_set(1ull << 20,0);
    errno = 0;
    assert(swap_resize(&m,settings,1,error) == -1);
    assert(strstr(error,"No space left") || strstr(error,strerror(ENOSPC)));
    struct stat st;
    assert(lstat(swap,&st) && errno == ENOENT);
    assert(lstat(stage,&st) && errno == ENOENT);
    assert(!m.busy && m.cfg.swap_gib == 0);
    ring_destroy(m.ring);
    pthread_mutex_destroy(&m.lock);
    pthread_cond_destroy(&m.changed);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    /* The manager ignores SIGSYS at start: a nosys stub then returns ENOSYS instead of killing the process. */
    signal(SIGSYS,SIG_IGN);
    assert(raise(SIGSYS) == 0);
    test_reserve_size();
    test_check(argv[1]);
    test_image_allocate(argv[1]);
    test_swap_resize(argv[1]);
    puts("reserve tests passed");
    return 0;
}
