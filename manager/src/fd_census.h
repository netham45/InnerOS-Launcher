/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef INNEROS_FD_CENSUS_H
#define INNEROS_FD_CENSUS_H
#include "inneros.h"
#include <stddef.h>

/* The manager's open descriptors by type, logged every 15 s from the log relay thread (serve_log in log.c) with source "manager".  PS5/FreeBSD reads
 * kern.proc.filedesc (an array of struct kinfo_file); a Linux host build reads /proc/self/fd, so the host tests and the host manager exercise the same lines.
 *
 * Log lines (the compositor prints the same shapes with the prefix "host-memory:"; pfview families.py declares both):
 *   manager: own-fds status=0 total=%u vnode=%u socket=%u pipe=%u kqueue=%u shm=%u other=%u special=%u vnode_paths=%u nofile_soft=%lld
 *   manager: own-fds vnode-top rank=%u count=%u path=%s          (one per rank, up to FD_CENSUS_TOP, most descriptors first)
 *   manager: own-fds status=%d required=%zu                      (the sysctl or the parse failed)
 *   manager: own-fds via=sweep scanned=%u limit=%u sysctl_errno=%d   (before the summary, when the fstat sweep replaced a refused sysctl; the top paths are then
 *                                                                 socket buckets "sock:..." and "-" for unnamed vnodes)
 * total counts descriptors (kf_fd >= 0) and equals the sum of the six kinds; special counts the process's cwd/root/jail/text/ctty vnode references (kf_fd < 0),
 * which hold no descriptor number.  nofile_soft is the RLIMIT_NOFILE soft limit (-1: unlimited). */

typedef enum {
    FD_CENSUS_VNODE,   /* regular files, directories, devices (KF_TYPE_VNODE) */
    FD_CENSUS_SOCKET,
    FD_CENSUS_PIPE,    /* pipes and fifos */
    FD_CENSUS_KQUEUE,
    FD_CENSUS_SHM,
    FD_CENSUS_OTHER,
    FD_CENSUS_KINDS
} FdCensusKind;

#define FD_CENSUS_TOP 5
#define FD_CENSUS_PATH 120   /* bytes of a vnode path kept for the top lines, NUL included */
#define FD_CENSUS_PERIOD_MS 15000

/* sys/user.h KF_TYPE_* (a stable FreeBSD ABI; fd_census.c static-asserts them against the SDK header on PS5). */
enum { FD_KF_VNODE = 1, FD_KF_SOCKET = 2, FD_KF_PIPE = 3, FD_KF_FIFO = 4, FD_KF_KQUEUE = 5, FD_KF_SHM = 8 };

/* Byte offsets inside one struct kinfo_file record.  kf_structsize is the first int of every record (the kernel's length of THAT record: records are packed, a
 * short path makes a short record), so the walk steps by it. */
typedef struct {
    size_t type_off;   /* offsetof(struct kinfo_file, kf_type), int */
    size_t fd_off;     /* offsetof(struct kinfo_file, kf_fd), int */
    size_t path_off;   /* offsetof(struct kinfo_file, kf_path) */
    size_t path_max;   /* sizeof kf_path */
} FdCensusLayout;

typedef struct {
    unsigned count;
    char path[FD_CENSUS_PATH];   /* spaces, control bytes and '=' read '_'; "-" when the kernel gave no path */
} FdCensusTop;

typedef struct {
    unsigned total, special;
    unsigned kind[FD_CENSUS_KINDS];
    unsigned vnode_paths;                     /* distinct vnode paths (an unnamed vnode counts as one path) */
    unsigned top_n;
    unsigned swept;                           /* descriptors the fstat sweep scanned (0: the kernel table gave the census) */
    FdCensusTop top[FD_CENSUS_TOP];           /* by count, then by path */
} FdCensus;

/* Walks `size` bytes of kinfo_file records.  0, or EPROTO (a record shorter than its own header, longer than the buffer, or a partial tail) / ENOMEM; *out is
 * zeroed first and is meaningless on an error. */
int fd_census_parse(const void *buf, size_t size, const FdCensusLayout *layout, FdCensus *out);

/* snprintf-style formatters (always NUL terminated; return the length written, truncated to cap-1).  prefix is "manager:" (or "host-memory:"). */
size_t fd_census_format_summary(char *out, size_t cap, const char *prefix, const FdCensus *census, long long nofile_soft);
size_t fd_census_format_top(char *out, size_t cap, const char *prefix, const FdCensus *census, unsigned rank /* 0-based, < top_n */);
size_t fd_census_format_failure(char *out, size_t cap, const char *prefix, int status, size_t required);

/* Fallback census with fstat on descriptor numbers 0..min(RLIMIT_NOFILE, 2*highest seen+256), bucketing sockets by listener path ("sock:<unix path>" from
 * getsockname, "sock:peer:<path>" when only getpeername has one, "sock:inet:<port>") and leaving vnodes unnamed ("-").  Used where kern.proc.filedesc is refused
 * (Sony's kernel returns ENOENT).  Sets out->swept; *required is the number of descriptors found.  0 or an errno. */
int fd_census_sweep(FdCensus *out, size_t *required);

/* This process's census: 0 or an errno (ENOSYS where neither kern.proc.filedesc nor /proc/self/fd exists).  *required is the buffer size the failing step needed. */
int fd_census_sample(FdCensus *out, size_t *required);
/* RLIMIT_NOFILE soft limit: -1 unlimited, -2 unavailable. */
long long fd_nofile_soft(void);
/* Samples and logs the lines above to the ring (source "manager", level "info"); silent on ENOSYS.  Returns 0, or the errno
 * of a failed sample (its failure line is logged). */
int fd_census_report(Ring *ring);
/* Stop fd_census_tick for good (the platform could not grant what the sampler needs). */
void fd_census_disable(void);
/* fd_census_report at most once per FD_CENSUS_PERIOD_MS (the first call reports at once).  One caller thread: it keeps its schedule in a static. */
void fd_census_tick(Ring *ring);
#endif
