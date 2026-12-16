/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Free-space reserve on the volume that holds manager storage, and the periodic free-space log line. */
#include "inneros.h"
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <sys/statvfs.h>

static uint64_t reserve_gib = IO_RESERVE_GIB_DEFAULT, reserve_percent = IO_RESERVE_PERCENT_DEFAULT;

void volume_reserve_set(uint64_t gib, uint64_t percent)
{
    reserve_gib = gib; reserve_percent = percent > 100 ? 100 : percent;
}

uint64_t volume_reserve_bytes(uint64_t total)
{
    uint64_t fixed = reserve_gib > UINT64_MAX / IO_GIB ? UINT64_MAX : reserve_gib * IO_GIB;
    uint64_t share = total / 100 * reserve_percent;
    return fixed > share ? fixed : share;
}

bool volume_stats(const char *path, uint64_t *avail, uint64_t *total)
{
    struct statvfs s;
    if (statvfs(path,&s)) return false;
    *avail = (uint64_t)s.f_bavail * s.f_frsize;
    *total = (uint64_t)s.f_blocks * s.f_frsize;
    return true;
}

uint64_t available_above_reserve(const char *path)
{
    uint64_t avail, total;
    if (!volume_stats(path,&avail,&total)) return 0;
    uint64_t reserve = volume_reserve_bytes(total);
    return avail > reserve ? avail - reserve : 0;
}

int volume_reserve_check(const char *path, uint64_t need)
{
    if (need > available_above_reserve(path)) { errno = ENOSPC; return -1; }
    return 0;
}

#define VOLUME_WATCH_MS 60000

/* Sparse images keep growing through guest writes the manager never sees: sample the volume while a session runs. */
void volume_watch_tick(Manager *m)
{
    static uint64_t next;
    const uint64_t now = mono_ms();
    if (now < next) return;
    pthread_mutex_lock(&m->lock);
    bool running = m->phase != RUN_IDLE;
    pthread_mutex_unlock(&m->lock);
    if (!running) return;
    next = now+VOLUME_WATCH_MS;
    uint64_t avail, total;
    char line[192];
    if (!volume_stats(m->root,&avail,&total)) {
        snprintf(line,sizeof(line),"manager: volume free=unavailable errno=%d",errno);
        log_line(m->ring,"manager","info",line);
        return;
    }
    uint64_t reserve = volume_reserve_bytes(total);
    snprintf(line,sizeof(line),"manager: volume free=%" PRIu64 " total=%" PRIu64 " reserve=%" PRIu64 "%s",
        avail,total,reserve,avail < reserve ? " BELOW_RESERVE" : "");
    log_line(m->ring,"manager",avail < reserve ? "error" : "info",line);
}

