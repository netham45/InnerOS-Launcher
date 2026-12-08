/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "inneros.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

/* PS5FLT01, written by the frontend's common/ps5log/flight.c. The manager
 * only reads the compositor's default-sized recorder, never a guest file. */
enum {
    HEADER = 4096, RING = 16 * 1024 * 1024, SLOT = 4096, SLOTS = 16,
    REC_HDR = 12, REC_MAX = 4000, CHUNK = 64 * 1024, TAIL = 16,
    NORMAL = 0xf17e, FATAL = 0xf17d,
};

static uint32_t le16(const unsigned char *p) { return p[0] | (uint32_t)p[1] << 8; }
static uint32_t le32(const unsigned char *p) { return le16(p) | le16(p+2) << 16; }
static uint64_t le64(const unsigned char *p) { return le32(p) | (uint64_t)le32(p+4) << 32; }

static bool read_at(int fd, void *out, size_t size, off_t offset)
{
    unsigned char *p = out;
    while (size) {
        ssize_t n = pread(fd,p,size,offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n;
        size -= (size_t)n;
        offset += n;
    }
    return true;
}

static int open_flight(const Manager *m, unsigned char header[80])
{
    char path[PATH_MAX];
    if (path_make(path,m->root,"log/flight.bin")) return -1;
    int fd = open(path,O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd,&st) || !S_ISREG(st.st_mode) || st.st_size != HEADER+RING+SLOTS*SLOT ||
        !read_at(fd,header,80,0) || memcmp(header,"PS5FLT01",8) ||
        le32(header+8) != HEADER || le32(header+12) != RING ||
        le32(header+16) != SLOTS || le32(header+20) != SLOT) {
        close(fd);
        return -1;
    }
    return fd;
}

uint64_t log_flight_run(Manager *m)
{
    unsigned char header[80];
    int fd = open_flight(m,header);
    if (fd < 0) return 0;
    close(fd);
    return le64(header+64);
}

static unsigned record_len(const unsigned char *p, size_t avail, unsigned magic)
{
    if (avail < REC_HDR || le16(p) != magic) return 0;
    unsigned len = le16(p+2);
    if (len > REC_MAX || len > avail - REC_HDR) return 0;
    return crc32(crc32(0,p+2,6),p+REC_HDR,len) == le32(p+8) ? len : 0;
}

static void emit(Ring *ring, const char *level, const unsigned char *p, unsigned len)
{
    char line[1025];
    while (len && (p[len-1] == '\n' || p[len-1] == '\r')) --len;
    if (len >= sizeof(line)) len = sizeof(line)-1;
    for (unsigned i = 0; i < len; ++i) line[i] = p[i] ? (char)p[i] : '?';
    line[len] = 0;
    if (len) log_line(ring,"compositor-flight",level,line);
}

/* Keep the newest records by serial number rather than physical offset or the
 * last synced header cursor: both can lag a crash after a wrap or a partial write. */
static void recover_tail(Ring *ring, int fd, uint64_t run, uint64_t start_ms)
{
    struct recent { uint32_t seq, pos; unsigned len; } last[TAIL];
    unsigned count = 0;
    uint32_t first = 0;
    bool have_first = false;
    char marker[64];
    size_t marker_len = (size_t)snprintf(marker,sizeof(marker)," flight: run %" PRIu64 " starts,",run);
    unsigned char buf[CHUNK+REC_HDR+REC_MAX];
    for (uint32_t off = 0; off < RING; off += CHUNK) {
        size_t size = RING-off < sizeof(buf) ? RING-off : sizeof(buf);
        if (!read_at(fd,buf,size,HEADER+off)) break;
        for (size_t i = 0; i < CHUNK;) {
            const unsigned char *p = memchr(buf+i,NORMAL & 0xff,CHUNK-i);
            if (!p) break;
            i = (size_t)(p-buf);
            unsigned len = record_len(p,size-i,NORMAL);
            if (!len) { ++i; continue; }
            uint32_t seq = le32(p+4), pos = off+(uint32_t)i;
            i += REC_HDR+len;
            const unsigned char *text = p+REC_HDR, *end = text+len;
            if (*text++ != '[') continue;
            uint64_t ms = 0;
            for (; text < end && *text >= '0' && *text <= '9'; ++text)
                ms = ms*10 + (unsigned)(*text-'0');
            if (ms < start_ms || end-text < 4 || memcmp(text," ms]",4)) continue;
            text += 4;
            /* The flight recorder is also a mirror of TCP 9530. A packed
             * burst is not crash context and must not consume tail slots
             * or re-enter the manager's ordinary disk writer. */
            static const char packed[] = " ps5wl-compositor: pfb ";
            if ((size_t)(end-text) >= sizeof(packed)-1 &&
                !memcmp(text,packed,sizeof(packed)-1)) continue;
            if ((size_t)(end-text) >= marker_len && !memcmp(text,marker,marker_len)) {
                first = seq;
                have_first = true;
            }
            unsigned at = count;
            while (at && (int32_t)(seq-last[at-1].seq) < 0) --at;
            if (count == TAIL) {
                if (!at) continue;
                memmove(last,last+1,(--at)*sizeof(*last));
                --count;
            }
            memmove(last+at+1,last+at,(count-at)*sizeof(*last));
            last[at] = (struct recent){seq,pos,len};
            ++count;
        }
    }
    for (unsigned i = 0; i < count; ++i) {
        if (have_first && (int32_t)(last[i].seq-first) < 0) continue;
        if (read_at(fd,buf,last[i].len,HEADER+last[i].pos+REC_HDR))
            emit(ring,"info",buf,last[i].len);
    }
}

void log_flight_recover(Manager *m, uint64_t previous_run)
{
    unsigned char header[80];
    int fd = open_flight(m,header);
    if (fd < 0) return;
    uint64_t run = le64(header+64);
    if (run && run != previous_run) {
        recover_tail(m->ring,fd,run,le64(header+48));
        unsigned char slot[SLOT];
        for (unsigned i = 0; i < SLOTS; ++i) {
            if (!read_at(fd,slot,sizeof(slot),HEADER+RING+i*SLOT)) break;
            unsigned len = record_len(slot,sizeof(slot),FATAL);
            /* Fatal payload begins with monotonic ms and the run ID. */
            if (len > 16 && le64(slot+REC_HDR+8) == run)
                emit(m->ring,"error",slot+REC_HDR+16,len-16);
        }
    }
    close(fd);
}
