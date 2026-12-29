/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "inneros.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

int path_make(char *out, const char *root, const char *fmt, ...)
{
    size_t n = strlen(root);
    if (n >= PATH_MAX - 1) { errno = ENAMETOOLONG; return -1; }
    memcpy(out, root, n);
    out[n++] = '/';
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(out + n, PATH_MAX - n, fmt, ap);
    va_end(ap);
    if (r < 0 || (size_t)r >= PATH_MAX - n) { errno = ENAMETOOLONG; return -1; }
    return 0;
}

int mkdirs_report(const char *path, mode_t mode, void (*report)(const char *, const char *, int, int))
{
    char b[PATH_MAX];
    if (strlen(path) >= sizeof(b)) { errno = ENAMETOOLONG; return -1; }
    strcpy(b, path);
    for (char *p = b + 1;; ++p) {
        if (*p && *p != '/') continue;
        char c = *p;
        *p = 0;
        int rc = mkdir(b, mode);
        int error = rc ? errno : 0;
        if (report) report("mkdir", b, rc, error);
        if (rc) {
            if (error != EEXIST) { errno = error; return -1; }
            struct stat st;
            rc = lstat(b, &st);
            error = rc ? errno : 0;
            if (report) report("lstat", b, rc, error);
            if (rc) { errno = error; return -1; }
            if (!S_ISDIR(st.st_mode)) { errno = ENOTDIR; return -1; }
        }
        if (!c) return 0;
        *p = c;
    }
}

int mkdirs(const char *path, mode_t mode)
{
    return mkdirs_report(path, mode, NULL);
}

static size_t bfs_chunk(uint64_t pos, size_t n)
{
    uint64_t room = IO_BFS_BLOCK - pos % IO_BFS_BLOCK;
    return n > room ? (size_t)room : n;
}

/* Positional write; each pwrite stays inside one aligned 64 KiB block. */
int io_write_bfs_safe(int fd, const void *p, size_t n, off_t off)
{
    const char *b = p;
    if (off < 0) { errno = EINVAL; return -1; }
    while (n) {
        ssize_t k = pwrite(fd, b, bfs_chunk((uint64_t)off, n), off);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) { if (!k) errno = EIO; return -1; }
        b += k; n -= (size_t)k; off += k;
    }
    return 0;
}

/* Sequential write. Seekable files are split at 64 KiB boundaries from the current position (the end for O_APPEND); sockets and
 * pipes have no position and are written whole. */
int fd_write(int fd, const void *p, size_t n)
{
    const char *b = p;
    off_t pos = -1;
    if (n) {
        int flags = fcntl(fd, F_GETFL);
        pos = lseek(fd, 0, flags >= 0 && (flags & O_APPEND) ? SEEK_END : SEEK_CUR);
    }
    while (n) {
        ssize_t k = write(fd, b, pos >= 0 ? bfs_chunk((uint64_t)pos, n) : n);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) { if (!k) errno = EIO; return -1; }
        b += k; n -= (size_t)k;
        if (pos >= 0) pos += k;
    }
    return 0;
}

int fd_read(int fd, void *p, size_t n)
{
    char *b = p;
    while (n) {
        ssize_t k = read(fd, b, n);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) { if (!k) errno = EIO; return -1; }
        b += k; n -= (size_t)k;
    }
    return 0;
}

int sync_parent(const char *path)
{
    char b[PATH_MAX];
    if (strlen(path) >= sizeof(b)) { errno = ENAMETOOLONG; return -1; }
    strcpy(b, path);
    char *end = strrchr(b, '/');
    if (end) end[end == b] = 0;
    int fd = open(end ? b : ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return -1;
    int rc = fsync(fd), saved = errno;
    close(fd); errno = saved;
    return rc;
}

int atomic_write(const char *path, const void *data, size_t n, mode_t mode)
{
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof(tmp), "%s.new.XXXXXX", path) >= (int)sizeof(tmp)) {
        errno = ENAMETOOLONG; return -1;
    }
    int fd = mkstemp(tmp);
    if (fd < 0) return -1;
    int rc = fchmod(fd, mode) || fd_write(fd, data, n) || fsync(fd) ? -1 : 0;
    int saved = errno;
    if (close(fd) && !rc) { rc = -1; saved = errno; }
    if (!rc && rename(tmp, path)) { rc = -1; saved = errno; }
    if (!rc && sync_parent(path)) { rc = -1; saved = errno; }
    if (rc) unlink(tmp);
    errno = saved;
    return rc;
}

static uint64_t ms(clockid_t clock)
{
    struct timespec t;
    clock_gettime(clock, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}
uint64_t mono_ms(void) { return ms(CLOCK_MONOTONIC); }
uint64_t epoch_ms(void) { return ms(CLOCK_REALTIME); }

char *read_small(const char *path, size_t limit, size_t *n)
{
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st)) { close(fd); return NULL; }
    if (!S_ISREG(st.st_mode) || st.st_size < 0 || (uint64_t)st.st_size > limit) {
        close(fd); errno = EINVAL; return NULL;
    }
    size_t size = (size_t)st.st_size;
    char *b = malloc(size + 1);
    if (b && fd_read(fd, b, size)) { free(b); b = NULL; }
    close(fd);
    if (b) { b[size] = 0; if (n) *n = size; }
    return b;
}

json_object *strict_json(const char *s, size_t n)
{
    if (n > INT_MAX || memchr(s, 0, n)) return NULL;
    json_tokener *t = json_tokener_new_ex(32);
    if (!t) return NULL;
    json_tokener_set_flags(t, JSON_TOKENER_STRICT | JSON_TOKENER_VALIDATE_UTF8);
    json_object *o = json_tokener_parse_ex(t, s, (int)n);
    if (json_tokener_get_error(t) != json_tokener_success ||
        !json_object_is_type(o, json_type_object)) { json_object_put(o); o = NULL; }
    json_tokener_free(t);
    return o;
}

int file_present(const char *path)
{
    struct stat st;
    return !lstat(path,&st) ? 1 : errno == ENOENT ? 0 : -1;
}

json_object *json_file(const char *path)
{
    size_t n;
    char *s = read_small(path, 1048576, &n);
    if (!s) return NULL;
    json_object *o = strict_json(s, n);
    free(s);
    return o;
}
json_object *field(json_object *o, const char *key)
{
    json_object *v = NULL;
    json_object_object_get_ex(o, key, &v);
    return v;
}
const char *string_field(json_object *o, const char *key)
{
    json_object *v = field(o, key);
    if (!json_object_is_type(v, json_type_string)) return NULL;
    const char *s = json_object_get_string(v);
    return strlen(s) == (size_t)json_object_get_string_len(v) ? s : NULL;
}
int save_json(const char *path, json_object *o)
{
    const char *s = json_object_to_json_string_ext(o, JSON_C_TO_STRING_PRETTY | JSON_C_TO_STRING_NOSLASHESCAPE);
    return atomic_write(path, s, strlen(s), 0600);
}

bool valid_id(const char *s)
{
    return s && *s && strlen(s) < 64 && *s != '-' &&
        strspn(s, "abcdefghijklmnopqrstuvwxyz0123456789-") == strlen(s);
}

int loop_connect(unsigned port, int timeout_ms)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    if (fcntl(fd, F_SETFL, O_NONBLOCK) < 0) goto fail;
    if (connect(fd, (struct sockaddr *)&a, sizeof(a))) {
        if (errno != EINPROGRESS) goto fail;
        struct pollfd p = {fd, POLLOUT, 0};
        int n = poll(&p, 1, timeout_ms), err = 0;
        socklen_t size = sizeof(err);
        if (n <= 0) { if (!n) errno = ETIMEDOUT; goto fail; }
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &size)) goto fail;
        if (err) { errno = err; goto fail; }
    }
    if (fcntl(fd, F_SETFL, 0) < 0) goto fail;
    return fd;
fail:;
    int saved = errno;
    close(fd); errno = saved;
    return -1;
}

int loop_bind_probe(unsigned port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    /* An exited manager's sockets linger on the port for a while; with
     * SO_REUSEADDR, as the manager itself binds, only a live listener blocks. */
    int yes = 1;
    setsockopt(fd,SOL_SOCKET,SO_REUSEADDR,&yes,sizeof(yes));
    int rc = bind(fd,(struct sockaddr *)&a,sizeof(a));
    int saved = errno;
    close(fd);
    errno = saved;
    return rc;
}

const char base64_digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

void base64(const void *data, size_t n, char *out)
{
    const unsigned char *s = data;
    for (size_t i = 0; i < n; i += 3) {
        unsigned a = s[i], b = i+1 < n ? s[i+1] : 0, c = i+2 < n ? s[i+2] : 0;
        *out++ = base64_digits[a>>2]; *out++ = base64_digits[(a&3)*16+(b>>4)];
        *out++ = i+1 < n ? base64_digits[(b&15)*4+(c>>6)] : '='; *out++ = i+2 < n ? base64_digits[c&63] : '=';
    }
    *out = 0;
}

int random_bytes(void *data, size_t size)
{
#ifdef INNEROS_PS5
    /* FreeBSD's urandom is a devfs alias; O_NOFOLLOW rejects it with EMLINK.
     * Use the real entropy device and fail closed if it is not seeded yet. */
    int fd = open("/dev/random", O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return -1;
    int rc = fd_read(fd, data, size);
    int saved = errno;
    close(fd);
    errno = saved;
    return rc;
#else
    return getentropy(data,size);
#endif
}

void clear_bytes(void *data, size_t size)
{
    volatile unsigned char *p = data;
    while (size--) *p++ = 0;
}

static const char code_alphabet[] = "23456789ABCDEFGHJKLMNPQRSTUVWXYZ";
static const char hex[] = "0123456789abcdef";
_Static_assert(sizeof(code_alphabet) == 33, "access code needs 32 symbols");

bool secret_equal(const char *a, const char *b, size_t n)
{
    unsigned diff = 0;
    for (size_t i = 0; i < n; ++i) diff |= (unsigned char)a[i] ^ (unsigned char)b[i];
    return diff == 0;
}

static void set_session(Manager *m, const unsigned char *rnd)
{
    for (size_t i = 0; i < IO_SESSION / 2; ++i) {
        m->session[2*i] = hex[rnd[i] >> 4];
        m->session[2*i+1] = hex[rnd[i] & 15];
    }
    m->session[IO_SESSION] = 0;
}

int token_rotate(Manager *m)
{
    unsigned char rnd[IO_TOKEN + IO_SESSION / 2];
    char token[IO_TOKEN + 1], path[PATH_MAX];
    if (path_make(path,m->root,"token")) return -1;
    do {
        if (random_bytes(rnd,sizeof(rnd))) return -1;
        for (size_t i = 0; i < IO_TOKEN; ++i) token[i] = code_alphabet[rnd[i] & 31];
        token[IO_TOKEN] = 0;
    } while (secret_equal(token,m->token,IO_TOKEN));
    if (atomic_write(path,token,IO_TOKEN,0600)) return -1;
    memcpy(m->token,token,sizeof(token));
    set_session(m,rnd+IO_TOKEN);
    m->code_failures = 0;
    m->code_retry_at = 0;
    m->stale_code[0] = 0;
    return 0;
}

int token_load(Manager *m)
{
    enum { LEGACY_TOKEN = 64 };
    char path[PATH_MAX]; size_t n;
    if (path_make(path,m->root,"token")) return -1;
    char *s = read_small(path,LEGACY_TOKEN,&n);
    if (!s) return errno == ENOENT ? token_rotate(m) : -1;
    bool ok = n == IO_TOKEN && strspn(s,code_alphabet) == n;
    bool legacy = n == LEGACY_TOKEN && strspn(s,hex) == n;
    if (ok) memcpy(m->token,s,IO_TOKEN+1);
    free(s);
    if (legacy) return token_rotate(m);
    if (!ok) { errno = EINVAL; return -1; }
    unsigned char rnd[IO_SESSION / 2];
    if (random_bytes(rnd,sizeof(rnd))) return -1;
    set_session(m,rnd);
    return 0;
}
