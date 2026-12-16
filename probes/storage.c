/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "ps5log.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#ifdef __linux__
#include <mntent.h>
#include <sys/statvfs.h>
#else
#include <sys/param.h>
#include <sys/mount.h>
#endif

#define GIB (INT64_C(1)<<30)
#define ROOT "/data/inneros/probe"
#define PORT 9643
static char base[1024], sockdir[1024], run[1024], sparse[1024], reserved[1024], socket_path[1024];
static volatile sig_atomic_t base_created, sockdir_created, run_created, sparse_created, reserved_created, socket_created;

static bool under(const char *path, const char *mount)
{
    size_t n = strlen(mount);
    return n==1 && *mount=='/' ? *path=='/' : !strncmp(path,mount,n) && (!path[n] || path[n]=='/');
}

#ifdef __linux__
static void mounts(void)
{
    struct statvfs fs;
    if (statvfs(base,&fs)) { ps5log("mount path=%s errno=%d",base,errno); return; }
    char type[80]="unknown", where[1024]="";
    FILE *mounts = setmntent("/proc/self/mounts","r");
    if (mounts) {
        struct mntent *m;
        while ((m=getmntent(mounts))) if (under(base,m->mnt_dir) && strlen(m->mnt_dir)>strlen(where)) {
            snprintf(where,sizeof(where),"%s",m->mnt_dir); snprintf(type,sizeof(type),"%s",m->mnt_type);
        }
        endmntent(mounts);
    }
    ps5log("mount path=%s mountpoint=%s fstype=%s flags=0x%lx free=%" PRIu64,base,where,type,fs.f_flag,
           (uint64_t)fs.f_bavail*fs.f_frsize);
}
#else
static void mounts(void)
{
    int n=getfsstat(NULL,0,MNT_NOWAIT);
    if (n<=0 || n>1024) { ps5log("getfsstat count=%d errno=%d",n,errno); return; }
    struct statfs *f=calloc((size_t)n,sizeof(*f));
    if (!f) { ps5log("getfsstat allocation failed"); return; }
    n=getfsstat(f,(long)((size_t)n*sizeof(*f)),MNT_NOWAIT);
    if (n<0) ps5log("getfsstat errno=%d",errno);
    for (int i=0;i<n;++i) if (under("/data",f[i].f_mntonname) || under("/user/data",f[i].f_mntonname)) {
        ps5log("mount path=%s source=%s fstype=%s flags=0x%" PRIx64 " free=%" PRIu64,
            f[i].f_mntonname,f[i].f_mntfromname,f[i].f_fstypename,(uint64_t)f[i].f_flags,(uint64_t)f[i].f_bavail*f[i].f_bsize);
    }
    free(f);
}
#endif

static void cleanup(void)
{
    if (socket_created) unlink(socket_path);
    if (sparse_created) unlink(sparse);
    if (reserved_created) unlink(reserved);
    if (run_created) rmdir(run);
    if (sockdir_created) rmdir(sockdir);
    if (base_created) rmdir(base);
}

static void timed_out(int sig)
{
    (void)sig;
    cleanup();
    const char exit_line[]="EXIT 124\n";
    ps5log_emergency_write(exit_line,sizeof(exit_line)-1);
    _exit(124);
}

static int mkdir_one(const char *dir, volatile sig_atomic_t *made)
{
    if (!mkdir(dir,0700)) { *made=1; return 0; }
    if (errno!=EEXIST) return -1;
    struct stat st;
    if (lstat(dir,&st)) return -1;
    if (!S_ISDIR(st.st_mode)) { errno=ENOTDIR; return -1; }
    return 0;
}

static int filepath(char *b, size_t max, const char *prefix, const char *name)
{
    if (snprintf(b,max,"%s/%s",prefix,name) >= (int)max) { errno=ENAMETOOLONG; return -1; }
    return 0;
}

static int sparse_test(void)
{
    int fd=open(sparse,O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW,0600);
    if (fd<0) return -1;
    sparse_created=1;
    struct stat st;
    int rc=-1;
    if (ftruncate(fd,GIB) || pwrite(fd,"!",1,GIB-1)!=1 || fstat(fd,&st)) goto done;
    ps5log("sparse size=%" PRIdMAX " st_blocks=%" PRIdMAX,(intmax_t)st.st_size,(intmax_t)st.st_blocks);
#if defined(SEEK_DATA) && defined(SEEK_HOLE)
    off_t data=lseek(fd,0,SEEK_DATA);
    int de=data<0 ? errno : 0;
    off_t hole=lseek(fd,0,SEEK_HOLE);
    int he=hole<0 ? errno : 0;
    off_t after=data>=0 ? lseek(fd,data,SEEK_HOLE) : -1;
    int ae=after<0 && data>=0 ? errno : 0;
    ps5log("SEEK_DATA offset=%" PRIdMAX " errno=%d; SEEK_HOLE offset=%" PRIdMAX " errno=%d; next_hole=%" PRIdMAX " errno=%d",
        (intmax_t)data,de,(intmax_t)hole,he,(intmax_t)after,ae);
#else
    ps5log("SEEK_DATA/SEEK_HOLE unavailable in build headers");
#endif
    rc=0;
done:;
    int e=errno;
    close(fd);
    if (!unlink(sparse)) sparse_created=0;
    errno=e;
    return rc;
}

/* posix_fallocate is syscall 530, nosys on PS5 10.60: it raises SIGSYS and kills the process.  Only the Linux host build may call it;
 * everywhere else the probe zero-fills, exactly as the manager's reserve_image does on the console. */
static int reserve_fill(int fd, int64_t len)
{
#ifdef __linux__
    return posix_fallocate(fd,0,len);
#else
    static unsigned char zeros[256*1024];
    for (int64_t done=0; done<len;) {
        size_t n=len-done>(int64_t)sizeof(zeros) ? sizeof(zeros) : (size_t)(len-done);
        size_t room=65536-(size_t)(done%65536); /* one call, one aligned 64 KiB BFS block */
        if (n>room) n=room;
        ssize_t w=write(fd,zeros,n);
        if (w<0 && errno==EINTR) continue;
        if (w<=0) return w<0 ? errno : EIO;
        done+=w;
    }
    return fsync(fd) ? errno : 0;
#endif
}

static int reserve_test(void)
{
    int fd=open(reserved,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW,0600);
    if (fd<0) return -1;
    reserved_created=1;
    int rc=reserve_fill(fd,GIB);
    struct stat st;
    int stat_rc=fstat(fd,&st);
#ifdef __linux__
    ps5log("posix_fallocate size=%" PRId64 " result=%d st_blocks=%" PRIdMAX,GIB,rc,stat_rc ? -1 : (intmax_t)st.st_blocks);
#else
    ps5log("zero_fill size=%" PRId64 " result=%d st_blocks=%" PRIdMAX,GIB,rc,stat_rc ? -1 : (intmax_t)st.st_blocks);
#endif
    close(fd);
    if (!unlink(reserved)) reserved_created=0;
    if (rc) errno=rc;
    return rc || stat_rc ? -1 : 0;
}

static int unix_test(void)
{
    struct sockaddr_un addr={.sun_family=AF_UNIX};
    if (strlen(socket_path)>=sizeof(addr.sun_path)) { errno=ENAMETOOLONG; return -1; }
    strcpy(addr.sun_path,socket_path);
#ifndef __linux__
    addr.sun_len=sizeof(addr);
#endif
    int server=socket(AF_UNIX,SOCK_STREAM,0), client=-1, peer=-1, rc=-1;
    if (server<0 || bind(server,(struct sockaddr *)&addr,sizeof(addr))) goto done;
    socket_created=1;
    if (listen(server,1) || (client=socket(AF_UNIX,SOCK_STREAM,0))<0 ||
        connect(client,(struct sockaddr *)&addr,sizeof(addr)) || (peer=accept(server,NULL,NULL))<0) goto done;
    char byte;
    if (send(client,"K",1,0)!=1 || recv(peer,&byte,1,0)!=1 || byte!='K') goto done;
    ps5log("AF_UNIX bind/listen/connect/accept OK");
    rc=0;
done:;
    int e=errno;
    if (peer>=0) close(peer);
    if (client>=0) close(client);
    if (server>=0) close(server);
    if (socket_created && !unlink(socket_path)) socket_created=0;
    errno=e;
    return rc;
}

int main(int argc, char **argv)
{
    const char *dir=ROOT;
#ifdef __linux__
    if (argc==2) dir=argv[1]; else if (argc!=1) return 2;
#else
    (void)argc; (void)argv;
#endif
    if (*dir!='/' || strlen(dir)>=sizeof(base)) return 2;
    strcpy(base,dir);
    signal(SIGPIPE,SIG_IGN);
    ps5log_init("inneros-storage-probe",PORT);
    struct sigaction action={.sa_handler=timed_out};
    sigemptyset(&action.sa_mask);
    sigaction(SIGALRM,&action,NULL); alarm(15);
#ifndef __linux__
    mounts();
#endif
    int rc=0;
    if (mkdir_one(base,&base_created) || filepath(sockdir,sizeof(sockdir),base,"sock") || mkdir_one(sockdir,&sockdir_created) ||
        filepath(run,sizeof(run),base,"run.XXXXXX") || !mkdtemp(run)) {
        ps5log("probe directory %s must have an existing parent: %s",base,strerror(errno)); rc=1; goto end;
    }
    run_created=1;
#ifdef __linux__
    mounts();
#endif
    const char *suffix=strrchr(run,'/')+1;
    if (filepath(sparse,sizeof(sparse),run,"sparse") || filepath(reserved,sizeof(reserved),run,"reserve") ||
        filepath(socket_path,sizeof(socket_path),sockdir,suffix)) goto failed;
    if (sparse_test()) { ps5log("sparse test failed errno=%d",errno); rc=1; }
    if (reserve_test()) { ps5log("preallocation test failed errno=%d",errno); rc=1; }
    if (unix_test()) { ps5log("AF_UNIX test failed errno=%d",errno); rc=1; }
    goto end;
failed:
    ps5log("probe paths too long"); rc=1;
end:
    cleanup(); alarm(0);
    ps5log("EXIT %d",rc);
#ifndef __linux__
    ps5log_flush_wait(1000);
#endif
    return rc;
}
