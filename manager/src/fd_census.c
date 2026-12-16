/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "fd_census.h"
#include <errno.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/types.h>
#include <unistd.h>
#if defined(INNEROS_PS5) || defined(__FreeBSD__)
#include <sys/time.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#elif defined(__linux__)
#include <dirent.h>
#include <limits.h>
#endif

typedef struct { const char *p; size_t n; } VnodePath;

static int compare_vnode_path(const void *left, const void *right)
{
    const VnodePath *a = left, *b = right;
    const size_t shorter = a->n < b->n ? a->n : b->n;
    const int order = shorter ? memcmp(a->p,b->p,shorter) : 0;
    return order ? order : (a->n > b->n) - (a->n < b->n);
}

static unsigned census_kind(int type)
{
    switch (type) {
    case FD_KF_VNODE: return FD_CENSUS_VNODE;
    case FD_KF_SOCKET: return FD_CENSUS_SOCKET;
    case FD_KF_PIPE:
    case FD_KF_FIFO: return FD_CENSUS_PIPE;
    case FD_KF_KQUEUE: return FD_CENSUS_KQUEUE;
    case FD_KF_SHM: return FD_CENSUS_SHM;
    default: return FD_CENSUS_OTHER;
    }
}

static void keep_path(char *to, const char *from, size_t n)
{
    if (!n) { to[0] = '-'; to[1] = 0; return; }
    if (n > FD_CENSUS_PATH-1) n = FD_CENSUS_PATH-1;
    for (size_t i = 0; i < n; ++i) {
        const unsigned char c = (unsigned char)from[i];
        to[i] = c <= 0x20 || c == 0x7f || c == '=' ? '_' : (char)c;
    }
    to[n] = 0;
}

int fd_census_parse(const void *buf, size_t size, const FdCensusLayout *layout, FdCensus *out)
{
    memset(out,0,sizeof(*out));
    size_t header = (layout->type_off > layout->fd_off ? layout->type_off : layout->fd_off)+sizeof(int);
    const unsigned char *bytes = buf;
    VnodePath *paths = NULL;
    size_t count = 0, capacity = 0, offset = 0;
    int error = 0;
    while (offset < size) {
        int structsize, type, fd;
        if (size-offset < header) { error = EPROTO; break; }
        memcpy(&structsize,bytes+offset,sizeof(structsize));
        if (structsize < 0 || (size_t)structsize < header || (size_t)structsize > size-offset) { error = EPROTO; break; }
        const unsigned char *record = bytes+offset;
        offset += (size_t)structsize;
        memcpy(&type,record+layout->type_off,sizeof(type));
        memcpy(&fd,record+layout->fd_off,sizeof(fd));
        if (fd < 0) { ++out->special; continue; }
        const unsigned kind = census_kind(type);
        ++out->total;
        ++out->kind[kind];
        if (kind != FD_CENSUS_VNODE) continue;
        const size_t room = (size_t)structsize > layout->path_off ? (size_t)structsize-layout->path_off : 0;
        const char *path = (const char *)record+layout->path_off;
        const size_t limit = room < layout->path_max ? room : layout->path_max;
        size_t length = 0;
        while (length < limit && path[length]) ++length;
        if (count == capacity) {
            const size_t grown = capacity ? capacity*2 : 64;
            VnodePath *bigger = realloc(paths,grown*sizeof(*paths));
            if (!bigger) { error = ENOMEM; break; }
            paths = bigger;
            capacity = grown;
        }
        paths[count].p = path;
        paths[count].n = length;
        ++count;
    }
    if (!error) {
        if (count) qsort(paths,count,sizeof(*paths),compare_vnode_path);
        for (size_t i = 0; i < count;) {
            size_t end = i+1;
            while (end < count && !compare_vnode_path(&paths[i],&paths[end])) ++end;
            const unsigned run = (unsigned)(end-i);
            ++out->vnode_paths;
            /* Ascending path order: a later path displaces an earlier one only with a strictly larger count. */
            unsigned rank = out->top_n;
            while (rank > 0 && out->top[rank-1].count < run) --rank;
            if (rank < FD_CENSUS_TOP) {
                const unsigned last = out->top_n < FD_CENSUS_TOP ? out->top_n : FD_CENSUS_TOP-1;
                for (unsigned j = last; j > rank; --j) out->top[j] = out->top[j-1];
                out->top[rank].count = run;
                keep_path(out->top[rank].path,paths[i].p,paths[i].n);
                if (out->top_n < FD_CENSUS_TOP) ++out->top_n;
            }
            i = end;
        }
    }
    free(paths);
    if (error) memset(out,0,sizeof(*out));
    return error;
}

static size_t formatted_length(int written, size_t cap)
{
    if (written < 0) return 0;
    return (size_t)written < cap ? (size_t)written : cap-1;
}

size_t fd_census_format_summary(char *out, size_t cap, const char *prefix, const FdCensus *census, long long nofile_soft)
{
    if (!cap) return 0;
    return formatted_length(snprintf(out,cap,
        "%s own-fds status=0 total=%u vnode=%u socket=%u pipe=%u kqueue=%u shm=%u other=%u special=%u vnode_paths=%u nofile_soft=%lld",
        prefix,census->total,census->kind[FD_CENSUS_VNODE],census->kind[FD_CENSUS_SOCKET],census->kind[FD_CENSUS_PIPE],
        census->kind[FD_CENSUS_KQUEUE],census->kind[FD_CENSUS_SHM],census->kind[FD_CENSUS_OTHER],census->special,
        census->vnode_paths,nofile_soft),cap);
}

size_t fd_census_format_top(char *out, size_t cap, const char *prefix, const FdCensus *census, unsigned rank)
{
    if (!cap) return 0;
    if (rank >= census->top_n) { out[0] = 0; return 0; }
    return formatted_length(snprintf(out,cap,"%s own-fds vnode-top rank=%u count=%u path=%s",
        prefix,rank+1,census->top[rank].count,census->top[rank].path),cap);
}

size_t fd_census_format_failure(char *out, size_t cap, const char *prefix, int status, size_t required)
{
    if (!cap) return 0;
    return formatted_length(snprintf(out,cap,"%s own-fds status=%d required=%zu",prefix,status,required),cap);
}

long long fd_nofile_soft(void)
{
    struct rlimit limit;
    if (getrlimit(RLIMIT_NOFILE,&limit)) return -2;
    return limit.rlim_cur == RLIM_INFINITY ? -1 : (long long)limit.rlim_cur;
}

#define SWEEP_BUCKETS 64
#define SWEEP_FLOOR 256u
#define SWEEP_UNLIMITED 65536u
typedef struct { char label[FD_CENSUS_PATH]; unsigned count; } SweepBucket;

static void sweep_count(SweepBucket *buckets, unsigned *used, const char *label)
{
    for (unsigned i = 0; i < *used; ++i) if (!strcmp(buckets[i].label,label)) { ++buckets[i].count; return; }
    if (*used == SWEEP_BUCKETS) { buckets[SWEEP_BUCKETS-1].count++; return; }   /* the last bucket takes the overflow */
    keep_path(buckets[*used].label,label,strlen(label));
    buckets[(*used)++].count = 1;
}

static void sweep_socket_label(int fd, char *label, size_t cap)
{
    struct sockaddr_storage address;
    socklen_t length = sizeof(address);
    memset(&address,0,sizeof(address));
    if (!getsockname(fd,(struct sockaddr *)&address,&length)) {
        if (address.ss_family == AF_UNIX) {
            const struct sockaddr_un *un = (const struct sockaddr_un *)&address;
            if (un->sun_path[0]) { snprintf(label,cap,"sock:%.*s",(int)sizeof(un->sun_path),un->sun_path); return; }
            struct sockaddr_storage peer;
            socklen_t peer_length = sizeof(peer);
            memset(&peer,0,sizeof(peer));
            if (!getpeername(fd,(struct sockaddr *)&peer,&peer_length) && peer.ss_family == AF_UNIX &&
                ((const struct sockaddr_un *)&peer)->sun_path[0]) {
                snprintf(label,cap,"sock:peer:%.*s",(int)sizeof(un->sun_path),((const struct sockaddr_un *)&peer)->sun_path);
                return;
            }
            snprintf(label,cap,"sock:unix-unnamed");
            return;
        }
        if (address.ss_family == AF_INET) { snprintf(label,cap,"sock:inet:%u",ntohs(((const struct sockaddr_in *)&address)->sin_port)); return; }
        if (address.ss_family == AF_INET6) { snprintf(label,cap,"sock:inet6:%u",ntohs(((const struct sockaddr_in6 *)&address)->sin6_port)); return; }
    }
    snprintf(label,cap,"sock:other");
}

int fd_census_sweep(FdCensus *out, size_t *required)
{
    static unsigned highest;   /* highest descriptor number seen: the sweep covers twice that plus a floor, so a leak is seen while it grows */
    SweepBucket buckets[SWEEP_BUCKETS];
    unsigned used = 0;
    memset(out,0,sizeof(*out));
    *required = 0;
    long long soft = fd_nofile_soft();
    unsigned limit = soft < 0 ? SWEEP_UNLIMITED : soft > (long long)SWEEP_UNLIMITED*16 ? SWEEP_UNLIMITED*16 : (unsigned)soft;
    unsigned span = 2*highest+SWEEP_FLOOR;
    if (span < 1024) span = 1024;
    if (span > limit) span = limit;
    for (unsigned fd = 0; fd < span; ++fd) {
        struct stat st;
        if (fstat((int)fd,&st)) continue;
        char label[FD_CENSUS_PATH];
        unsigned kind;
        if (S_ISSOCK(st.st_mode)) { kind = FD_CENSUS_SOCKET; sweep_socket_label((int)fd,label,sizeof(label)); }
        else if (S_ISFIFO(st.st_mode)) kind = FD_CENSUS_PIPE;
        else if (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode) || S_ISCHR(st.st_mode) || S_ISBLK(st.st_mode)) { kind = FD_CENSUS_VNODE; strcpy(label,"-"); }
        else kind = FD_CENSUS_OTHER;   /* kqueue, epoll, eventfd, shm: fstat gives no mode that names them */
        ++out->total;
        ++out->kind[kind];
        if (fd > highest) highest = fd;
        if (kind == FD_CENSUS_SOCKET || kind == FD_CENSUS_VNODE) sweep_count(buckets,&used,label);
    }
    out->swept = span;
    out->vnode_paths = used;
    *required = out->total;
    for (unsigned i = 0; i < used; ++i) {
        unsigned rank = out->top_n;
        while (rank > 0 && out->top[rank-1].count < buckets[i].count) --rank;
        if (rank >= FD_CENSUS_TOP) continue;
        const unsigned last = out->top_n < FD_CENSUS_TOP ? out->top_n : FD_CENSUS_TOP-1;
        for (unsigned j = last; j > rank; --j) out->top[j] = out->top[j-1];
        out->top[rank].count = buckets[i].count;
        memcpy(out->top[rank].path,buckets[i].label,sizeof(out->top[rank].path));
        if (out->top_n < FD_CENSUS_TOP) ++out->top_n;
    }
    return 0;
}

#if defined(INNEROS_PS5) || defined(__FreeBSD__)
#define FD_CENSUS_MAP_MAX (64u*1024u*1024u)
_Static_assert(KF_TYPE_VNODE == FD_KF_VNODE && KF_TYPE_SOCKET == FD_KF_SOCKET && KF_TYPE_PIPE == FD_KF_PIPE &&
    KF_TYPE_FIFO == FD_KF_FIFO && KF_TYPE_KQUEUE == FD_KF_KQUEUE && KF_TYPE_SHM == FD_KF_SHM,
    "fd_census.h KF_TYPE values differ from the SDK's sys/user.h");
_Static_assert(offsetof(struct kinfo_file,kf_structsize) == 0,"kf_structsize must lead the kinfo_file record");
/* Verified against Sony's 10.60 kernel (kernel_1060.bin): the kern.proc.filedesc handler (raw 0x74b940 -> 0x74aa50 with flags 1) fills a 0x570-byte record: kf_type at +4,
 * kf_fd at +8, kf_path at +0x170, and kf_structsize = ((strlen(path) & ~7) + 0x178) per record (0x570 when no path).  The parser steps by kf_structsize. */
_Static_assert(offsetof(struct kinfo_file,kf_type) == 4 && offsetof(struct kinfo_file,kf_fd) == 8 && offsetof(struct kinfo_file,kf_path) == 0x170 &&
    sizeof(struct kinfo_file) == 0x570,"the SDK's kinfo_file differs from the layout verified in Sony's kernel");

/* Sony's kernel refuses kern.proc.filedesc to this process (ENOENT): the sweep gives the same counts, and the errno is kept for the report line. */
static int sysctl_errno;
static int sweep_fallback(FdCensus *out, size_t *required, int error)
{
    sysctl_errno = error;
    return fd_census_sweep(out,required);
}

int fd_census_sample(FdCensus *out, size_t *required)
{
    static const FdCensusLayout layout = {
        .type_off = offsetof(struct kinfo_file,kf_type),
        .fd_off = offsetof(struct kinfo_file,kf_fd),
        .path_off = offsetof(struct kinfo_file,kf_path),
        .path_max = sizeof(((struct kinfo_file *)0)->kf_path),
    };
    int mib[] = {CTL_KERN,KERN_PROC,KERN_PROC_FILEDESC,getpid()};
    size_t size = 0;
    *required = 0;
    if (sysctl(mib,4,NULL,&size,NULL,0)) return sweep_fallback(out,required,errno ? errno : EIO);
    *required = size;
    if (!size || size > FD_CENSUS_MAP_MAX/2) return size ? E2BIG : EIO;
    size += size/2;   /* descriptors opened between the two calls */
    *required = size;
    char *records = malloc(size);
    if (!records) return ENOMEM;
    int error = sysctl(mib,4,records,&size,NULL,0) ? (errno ? errno : EIO) : fd_census_parse(records,size,&layout,out);
    free(records);
    return error == ENOENT ? sweep_fallback(out,required,error) : error;
}
#elif defined(__linux__)
/* /proc/self/fd holds one link per descriptor: build the records fd_census_parse reads. */
typedef struct { int structsize, type, fd; char path[PATH_MAX+1]; } LinuxRecord;

static int linux_type(const char *target)
{
    if (!strncmp(target,"socket:[",8)) return FD_KF_SOCKET;
    if (!strncmp(target,"pipe:[",6)) return FD_KF_PIPE;
    if (!strcmp(target,"anon_inode:[eventpoll]")) return FD_KF_KQUEUE;
    if (!strncmp(target,"/memfd:",7) || !strncmp(target,"/dev/shm/",9)) return FD_KF_SHM;
    return target[0] == '/' ? FD_KF_VNODE : 0;
}

int fd_census_sample(FdCensus *out, size_t *required)
{
    static const FdCensusLayout layout = {
        .type_off = offsetof(LinuxRecord,type),.fd_off = offsetof(LinuxRecord,fd),
        .path_off = offsetof(LinuxRecord,path),.path_max = PATH_MAX+1};
    *required = 0;
    DIR *dir = opendir("/proc/self/fd");
    if (!dir) return errno ? errno : EIO;
    const int own = dirfd(dir);
    unsigned char *records = NULL;
    size_t size = 0, capacity = 0;
    int error = 0;
    struct dirent *entry;
    while (!error && (entry = readdir(dir))) {
        char *end;
        const long fd = strtol(entry->d_name,&end,10);
        if (end == entry->d_name || *end || fd < 0 || fd == own) continue;
        LinuxRecord record = {.type = 0,.fd = (int)fd};
        const ssize_t n = readlinkat(own,entry->d_name,record.path,PATH_MAX);
        if (n < 0) continue;   /* closed since the directory was read */
        record.path[n] = 0;
        record.type = linux_type(record.path);
        const size_t length = offsetof(LinuxRecord,path)+(size_t)n+1;
        record.structsize = (int)((length+7) & ~(size_t)7);
        if (size+(size_t)record.structsize > capacity) {
            const size_t grown = (size+(size_t)record.structsize)*2;
            unsigned char *bigger = realloc(records,grown);
            if (!bigger) { error = ENOMEM; break; }
            records = bigger;
            capacity = grown;
        }
        memset(records+size,0,(size_t)record.structsize);
        memcpy(records+size,&record,length);
        size += (size_t)record.structsize;
    }
    closedir(dir);
    *required = size;
    if (!error) error = fd_census_parse(records,size,&layout,out);
    free(records);
    return error;
}
#else
int fd_census_sample(FdCensus *out, size_t *required)
{
    memset(out,0,sizeof(*out));
    *required = 0;
    return ENOSYS;
}
#endif

#if !(defined(INNEROS_PS5) || defined(__FreeBSD__))
static const int sysctl_errno = 0;
#endif

int fd_census_report(Ring *ring)
{
    char line[512];
    FdCensus census;
    size_t required;
    int error = fd_census_sample(&census,&required);
    if (error == ENOSYS) return 0;
    if (error) {
        fd_census_format_failure(line,sizeof(line),"manager:",error,required);
        log_line(ring,"manager","info",line);
        return error;
    }
    if (census.swept) {
        snprintf(line,sizeof(line),"manager: own-fds via=sweep scanned=%u limit=%lld sysctl_errno=%d",census.swept,fd_nofile_soft(),sysctl_errno);
        log_line(ring,"manager","info",line);
    }
    fd_census_format_summary(line,sizeof(line),"manager:",&census,fd_nofile_soft());
    log_line(ring,"manager","info",line);
    for (unsigned rank = 0; rank < census.top_n; ++rank) {
        fd_census_format_top(line,sizeof(line),"manager:",&census,rank);
        log_line(ring,"manager","info",line);
    }
    return 0;
}

static bool census_off;

void fd_census_disable(void) { census_off = true; }

void fd_census_tick(Ring *ring)
{
    static uint64_t next;
    const uint64_t now = mono_ms();
    if (census_off || now < next) return;
    next = now+FD_CENSUS_PERIOD_MS;
    /* A failed sample (on PS5: the kernel's capability gate, ENOENT) would fail every 15 s: log it once and stop. */
    if (fd_census_report(ring)) {
        census_off = true;
        log_line(ring,"manager","info","manager: own-fds census stopped after the failure above");
    }
}
