/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "inneros.h"
#include "digest.h"
#include <fcntl.h>
#include <errno.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static int frame(int fd, unsigned op, const char *s, size_t n)
{
    unsigned char h[4] = {0x80 | op, 0, 0, 0};
    size_t hlen = 2;
    if (n < 126) h[1] = (unsigned char)n;
    else { h[1] = 126; h[2] = n >> 8; h[3] = n & 255; hlen = 4; }
    struct iovec parts[] = {{h,hlen},{(void *)s,n}};
    /* Each viewer has its own thread. Finish partial frames and give a
     * momentarily full socket time to drain; evict a stalled viewer instead
     * of letting it hold a slot forever. The cursor remains replayable. */
    uint64_t deadline = 0;
    unsigned at = 0;
    while (at < sizeof(parts)/sizeof(*parts)) {
        ssize_t sent = writev(fd,parts+at,(int)(sizeof(parts)/sizeof(*parts)-at));
        if (sent > 0) {
            size_t bytes = (size_t)sent;
            while (at < sizeof(parts)/sizeof(*parts) && bytes >= parts[at].iov_len)
                bytes -= parts[at++].iov_len;
            if (at < sizeof(parts)/sizeof(*parts)) {
                parts[at].iov_base = (char *)parts[at].iov_base+bytes;
                parts[at].iov_len -= bytes;
            }
            continue;
        }
        if (sent < 0 && errno == EINTR) continue;
        if (sent == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) return -1;
        uint64_t now = mono_ms();
        if (!deadline) deadline = now+2000;
        if (now >= deadline) return -1;
        struct pollfd p = {fd,POLLOUT,0};
        int rc = poll(&p,1,(int)(deadline-now));
        if (rc < 0 && errno == EINTR) continue;
        if (rc <= 0 || !(p.revents & POLLOUT)) return -1;
    }
    return 0;
}

static char *json_string(char *out, const char *s)
{
    const char hex[] = "0123456789abcdef";
    *out++ = '"';
    for (; *s; ++s) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') { *out++ = '\\'; *out++ = (char)c; }
        else if (c < 32) {
            memcpy(out,"\\u00",4); out += 4; *out++ = hex[c>>4]; *out++ = hex[c&15];
        } else *out++ = (char)c;
    }
    *out++ = '"';
    return out;
}

static int line_frame(int fd, const LogLine *l)
{
    char text[128+6*(sizeof(l->source)+sizeof(l->level)+sizeof(l->text))];
    int n = snprintf(text,sizeof(text),"{\"seq\":%llu,\"ms\":%llu,\"source\":",
        (unsigned long long)l->seq,(unsigned long long)l->ms);
    char *out = json_string(text+n,l->source);
    memcpy(out,",\"level\":",9); out = json_string(out+9,l->level);
    memcpy(out,",\"text\":",8); out = json_string(out+8,l->text);
    *out++ = '}';
    return frame(fd,1,text,(size_t)(out-text));
}

static int read_control(int fd, unsigned char b[131], size_t *n, uint64_t *last)
{
    ssize_t k = recv(fd,b+*n,131-*n,0);
    if (k <= 0) return -1;
    *n += (size_t)k;
    while (*n >= 2) {
        unsigned op = b[0] & 15, len = b[1] & 127;
        if ((b[0] & 0xf0) != 0x80 || !(b[1] & 0x80) || len > 125 ||
            (op != 8 && op != 9 && op != 10) || (op == 8 && len == 1)) return -1;
        if (*n < len+6) return 0;
        for (unsigned i = 0; i < len; ++i) b[6+i] ^= b[2+i%4];
        if (op == 8) { frame(fd,8,(char *)b+6,len); return -1; }
        if (op == 9 && frame(fd,10,(char *)b+6,len)) return -1;
        *last = mono_ms();
        *n -= len+6;
        memmove(b,b+len+6,*n);
    }
    return 0;
}

void ws_serve(Manager *m, int fd, const char *session, const char *key, uint64_t seq)
{
    Http r = {.fd = fd};
    if (!key || strlen(key) != 24 || strspn(key,b64) != 22 || strcmp(key+22,"==") ||
        ((strchr(b64,key[21])-b64) & 15)) { api_error(&r,400,"Invalid WebSocket key"); return; }
    pthread_mutex_lock(&m->lock);
    if (m->viewers >= IO_VIEWERS || m->exiting) {
        pthread_mutex_unlock(&m->lock); api_error(&r,503,"Log viewer limit reached"); return;
    }
    ++m->viewers;
    pthread_mutex_unlock(&m->lock);
    char material[61], accept[29];
    memcpy(material,key,24);
    memcpy(material+24,"258EAFA5-E914-47DA-95CA-C5AB0DC85B11",37);
    unsigned char digest[20];
    hash1(material,60,digest);
    for (size_t i = 0,j = 0; i < sizeof(digest); i += 3) {
        unsigned a = digest[i], b = digest[i+1], c = i+2 < sizeof(digest) ? digest[i+2] : 0;
        accept[j++] = b64[a>>2]; accept[j++] = b64[(a&3)*16+(b>>4)];
        accept[j++] = b64[(b&15)*4+(c>>6)]; accept[j++] = i+2 < sizeof(digest) ? b64[c&63] : '=';
    }
    accept[28] = 0;
    char reply[200];
    int len = snprintf(reply,sizeof(reply),"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n\r\n",accept);
    if (fd_write(fd,reply,(size_t)len)) goto end;
    int sendbuf = 32768;
    setsockopt(fd,SOL_SOCKET,SO_SNDBUF,&sendbuf,sizeof(sendbuf));
    if (fcntl(fd,F_SETFL,O_NONBLOCK) < 0) goto end;
    uint64_t ping = mono_ms(), last = ping;
    size_t used = 0;
    unsigned char input[131];
    while (true) {
        pthread_mutex_lock(&m->lock);
        bool stop = m->exiting || (session && !secret_equal(session,m->session,IO_SESSION));
        pthread_mutex_unlock(&m->lock);
        if (stop) { frame(fd,8,"\x03\xe9",2); break; }
        LogLine l;
        bool pending = false;
        for (unsigned i = 0; i < 16; ++i) {
            int n = ring_next(m->ring,&seq,&l);
            pending = n != 0;
            if (!n) break;
            if (n == 2) {
                char gap[80];
                size_t size = (size_t)snprintf(gap,sizeof(gap),"{\"gap\":true,\"from\":%llu}",(unsigned long long)seq);
                if (frame(fd,1,gap,size)) goto end;
            } else if (line_frame(fd,&l)) goto end;
        }
        uint64_t now = mono_ms();
        if (now-last > 45000) break;
        if (now-ping > 15000) { if (frame(fd,9,"",0)) break; ping = now; }
        struct pollfd p = {fd,POLLIN,0};
        int rc = poll(&p,1,pending ? 0 : 100);
        if (rc < 0 || (rc > 0 && read_control(fd,input,&used,&last))) break;
    }
end:
    pthread_mutex_lock(&m->lock);
    --m->viewers;
    pthread_mutex_unlock(&m->lock);
}
