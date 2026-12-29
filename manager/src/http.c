/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "inneros.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define CLIENTS 24
#define HEADERS 8192
#define CODE_ATTEMPTS 5
#define CODE_WINDOW_MS 30000
extern const unsigned char ui_html[], ui_html_end[], ui_js[], ui_js_end[], ui_css[], ui_css_end[];

static bool same(const char *a, const char *b) { return a && !strcmp(a,b); }
static bool samei(const char *a, const char *b) { return a && !strcasecmp(a,b); }

static bool header_word(const char *s, const char *word)
{
    size_t len = strlen(word);
    while (s && *s) {
        s += strspn(s," \t,");
        size_t n = strcspn(s,",");
        size_t k = n;
        while (k && (s[k-1] == ' ' || s[k-1] == '\t')) --k;
        if (k == len && !strncasecmp(s,word,k)) return true;
        s += n;
    }
    return false;
}

static bool number(const char *s, uint64_t *out)
{
    if (!s || !*s || strspn(s,"0123456789") != strlen(s)) return false;
    errno = 0;
    *out = strtoull(s,NULL,10);
    return !errno;
}

static int headers(Http *r, char *b)
{
    size_t n = 0;
    uint64_t end = mono_ms()+3000;
    while (n < HEADERS) {
        uint64_t now = mono_ms();
        if (now >= end) return -1;
        struct pollfd p = {r->fd,POLLIN,0};
        if (poll(&p,1,(int)(end-now)) <= 0) return -1;
        ssize_t k = recv(r->fd,b+n,HEADERS-n,MSG_PEEK);
        if (k <= 0) return -1;
        b[n+k] = 0;
        char *at = strstr(b+(n > 3 ? n-3 : 0),"\r\n\r\n");
        if (at) return fd_read(r->fd,b+n,(size_t)(at+4-b)-n);
        if (memchr(b+n,0,(size_t)k)) return -1;
        if (fd_read(r->fd,b+n,(size_t)k)) return -1;
        n += (size_t)k;
    }
    return -1;
}

static bool parse(Http *r, char *b)
{
    char *line = strstr(b,"\r\n"), remainder;
    if (!line) return false;
    *line = 0;
    if (sscanf(b,"%7[A-Z] %2047[^ ] HTTP/1.1%c",r->method,r->target,&remainder) != 2) return false;
    char expected[2080];
    snprintf(expected,sizeof(expected),"%s %s HTTP/1.1",r->method,r->target);
    if (strcmp(b,expected) || r->target[0] != '/') return false;
    for (const unsigned char *p = (unsigned char *)r->target; *p; ++p)
        if (*p <= 32 || *p >= 127 || *p == '#' || *p == '\\') return false;
    const char *length = NULL;
    for (char *s = line+2; *s != '\r'; s = line+2) {
        line = strstr(s,"\r\n");
        if (!line) return false;
        *line = 0;
        char *v = strchr(s,':');
        if (!v || v == s) return false;
        *v++ = 0;
        if (strspn(s,"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789!#$%&'*+-.^_`|~") != strlen(s)) return false;
        v += strspn(v," \t");
        size_t n = strlen(v);
        while (n && (v[n-1] == ' ' || v[n-1] == '\t')) v[--n] = 0;
        for (const unsigned char *p = (unsigned char *)v; *p; ++p)
            if ((*p < 32 && *p != '\t') || *p == 127) return false;
        const char **slot = NULL;
        if (!strcasecmp(s,"Host")) slot = &r->host;
        else if (!strcasecmp(s,"Origin")) slot = &r->origin;
        else if (!strcasecmp(s,"Cookie")) slot = &r->cookie;
        else if (!strcasecmp(s,"X-InnerOS")) slot = &r->csrf;
        else if (!strcasecmp(s,"Sec-WebSocket-Key")) slot = &r->ws_key;
        else if (!strcasecmp(s,"Sec-WebSocket-Version")) slot = &r->ws_version;
        else if (!strcasecmp(s,"Upgrade")) slot = &r->ws_upgrade;
        else if (!strcasecmp(s,"Connection")) slot = &r->connection;
        else if (!strcasecmp(s,"Content-Length")) slot = &length;
        else if (!strcasecmp(s,"Transfer-Encoding") || !strcasecmp(s,"Expect")) return false;
        if (slot) { if (*slot) return false; *slot = v; }
    }
    return r->host && *r->host && strspn(r->host,"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789.-:[]") == strlen(r->host) &&
        (!length || number(length,&r->remaining));
}

int http_head(Http *r, unsigned status, const char *type, uint64_t length, const char *extra)
{
    const char *reason;
    switch (status) {
    case 200: reason="OK"; break;
    case 201: reason="Created"; break;
    case 202: reason="Accepted"; break;
    case 204: reason="No Content"; break;
    case 400: reason="Bad Request"; break;
    case 401: reason="Unauthorized"; break;
    case 403: reason="Forbidden"; break;
    case 404: reason="Not Found"; break;
    case 409: reason="Conflict"; break;
    case 411: reason="Length Required"; break;
    case 413: reason="Content Too Large"; break;
    case 429: reason="Too Many Requests"; break;
    case 500: reason="Internal Server Error"; break;
    case 503: reason="Service Unavailable"; break;
    default: reason="Error"; break;
    }
    char h[1400], l[64] = "";
    if (length != UINT64_MAX) snprintf(l,sizeof(l),"Content-Length: %" PRIu64 "\r\n",length);
    int n = snprintf(h,sizeof(h),"HTTP/1.1 %u %s\r\nContent-Type: %s\r\n%s%s%sConnection: close\r\nCache-Control: no-store\r\nX-InnerOS-Manager: 1\r\nX-Content-Type-Options: nosniff\r\nReferrer-Policy: no-referrer\r\nContent-Security-Policy: default-src 'self'; img-src 'self' blob:; frame-ancestors 'none'; base-uri 'none'\r\n\r\n",status,reason,type,l,extra ? extra : "",r->set_cookie);
    return n > 0 && (size_t)n < sizeof(h) ? fd_write(r->fd,h,(size_t)n) : -1;
}

int http_send(Http *r, unsigned status, const char *type, const void *body, size_t len, const char *extra)
{
    if (http_head(r,status,type,len,extra)) return -1;
    return len ? fd_write(r->fd,body,len) : 0;
}

ssize_t http_read(Http *r, void *buf, size_t n)
{
    if (n > r->remaining) n = (size_t)r->remaining;
    if (!n) return 0;
    ssize_t k;
    do k = read(r->fd,buf,n); while (k < 0 && errno == EINTR);
    if (k <= 0) { if (!k) errno = EIO; return -1; }
    r->remaining -= (uint64_t)k;
    return k;
}

json_object *http_json(Http *r)
{
    if (!r->remaining || r->remaining > 1048576) return NULL;
    size_t n = (size_t)r->remaining;
    char *b = malloc(n);
    if (!b) return NULL;
    size_t pos = 0;
    while (pos < n) {
        ssize_t k = http_read(r,b+pos,n-pos);
        if (k < 0) { free(b); return NULL; }
        pos += (size_t)k;
    }
    json_object *o = strict_json(b,n);
    clear_bytes(b,n);
    free(b);
    return o;
}

void api_json(Http *r, unsigned status, json_object *o)
{
    size_t len;
    const char *s = json_object_to_json_string_length(o,JSON_C_TO_STRING_PLAIN,&len);
    http_send(r,status,"application/json; charset=utf-8",s,len,NULL);
    json_object_put(o);
}
void api_error(Http *r, unsigned status, const char *error)
{
    json_object *o = json_object_new_object();
    json_object_object_add(o,"error",json_object_new_string(error));
    api_json(r,status,o);
}

static bool loop_host(const char *host, unsigned port)
{
    char local[32];
    const char *names[] = {"127.0.0.1","localhost"};
    for (size_t i = 0; i < sizeof(names)/sizeof(*names); ++i) {
        snprintf(local,sizeof(local),"%s:%u",names[i],port);
        if (samei(host,local) || (port == 80 && samei(host,names[i]))) return true;
    }
    return false;
}

/* name includes the '='; only a value of exactly len characters is one of ours. */
static bool cookie(const char *s, const char *name, char *value, size_t len)
{
    size_t k = strlen(name);
    while (s && *s) {
        s += strspn(s," ;\t");
        size_t n = strcspn(s,";");
        if (n == k+len && !strncmp(s,name,k)) {
            memcpy(value,s+k,len); value[len] = 0; return true;
        }
        s += n;
    }
    return false;
}

/* The session cookie authorizes requests; it dies with this process. The code
 * cookie outlives it and signs the browser in again until the code changes. */
static void remember(Http *r, const char *session, const char *code)
{
    snprintf(r->set_cookie,sizeof(r->set_cookie),
        "Set-Cookie: inneros=%s; Path=/; HttpOnly; SameSite=Strict\r\n"
        "Set-Cookie: inneros_code=%s; Path=/; Max-Age=315360000; HttpOnly; SameSite=Lax\r\n",session,code);
}

/* Called under m->lock. Count guesses across both access-code entry points. */
static unsigned code_status(Manager *m, bool local, const char *code)
{
    uint64_t now = local ? 0 : mono_ms();
    if (!local && now >= m->code_retry_at) m->code_failures = 0;
    if (!local && m->code_failures >= CODE_ATTEMPTS) return 429;
    if (code && strlen(code) == IO_TOKEN && secret_equal(code,m->token,IO_TOKEN)) return 200;
    if (!local && (!m->code_failures++ || m->code_failures == CODE_ATTEMPTS))
        m->code_retry_at = now + CODE_WINDOW_MS;
    return 401;
}

/* Called under m->lock. A remembered code is a guess like any other, but a
 * browser sends a stale one on several requests at once: count it once. */
static unsigned remembered_status(Manager *m, Http *r, const char *code)
{
    unsigned status = strcmp(code,m->stale_code) ? code_status(m,false,code) : 401;
    if (status == 200) remember(r,m->session,m->token);
    if (status == 401) {
        strcpy(m->stale_code,code);
        strcpy(r->set_cookie,"Set-Cookie: inneros_code=; Path=/; Max-Age=0; HttpOnly; SameSite=Lax\r\n");
    }
    return status;
}

static void code_error(Http *r, unsigned status)
{
    api_error(r,status,status == 429 ? "Too many incorrect codes. Wait 30 seconds and try again." : "Incorrect access code");
}

static bool query(const char *s, const char *key, char *buf, size_t cap)
{
    if (!s) return false;
    size_t k = strlen(key);
    while (*s) {
        size_t n = strcspn(s,"&");
        if (n > k && s[k] == '=' && !strncmp(s,key,k)) {
            if (n-k > cap) return false;
            memcpy(buf,s+k+1,n-k-1); buf[n-k-1] = 0; return true;
        }
        s += n + (s[n] == '&');
    }
    return false;
}

static void route(Manager *m, Http *r)
{
    bool get = same(r->method,"GET"), post = same(r->method,"POST");
    if (r->local && !loop_host(r->host,m->cfg.port)) { api_error(r,403,"Use the loopback URL"); return; }
    if (r->origin && (strncmp(r->origin,"http://",7) || strcmp(r->origin+7,r->host))) {
        api_error(r,403,"Cross-origin request refused"); return;
    }
    if (!get && !same(r->csrf,"1")) { api_error(r,403,"X-InnerOS: 1 is required"); return; }
    char *qs = strchr(r->target,'?');
    if (qs) *qs++ = 0;
    const char *path = r->target;
    if (get && (!strcmp(path,"/") || (!strncmp(path,"/run/",5) && valid_id(path+5)) ||
        (!strncmp(path,"/app/INOS2",10) && strspn(path+10,"0123456789") == 4 && !path[14]))) {
        http_send(r,200,"text/html; charset=utf-8",ui_html,(size_t)(ui_html_end-ui_html),NULL); return;
    }
    if (get && !strcmp(path,"/app.js")) {
        http_send(r,200,"text/javascript; charset=utf-8",ui_js,(size_t)(ui_js_end-ui_js),NULL); return;
    }
    if (get && !strcmp(path,"/app.css")) {
        http_send(r,200,"text/css; charset=utf-8",ui_css,(size_t)(ui_css_end-ui_css),NULL); return;
    }
    if (get && !strncmp(path,"/assets/",8)) {
        const char *file = path+8;
        size_t n = strlen(file);
        if (n > 4 && n <= 67 && !strcmp(file+n-4,".png")) {
            char name[64], asset[PATH_MAX];
            memcpy(name,file,n-4); name[n-4] = 0;
            if (valid_id(name) && !path_make(asset,m->root,"assets/%s",file)) {
                size_t size;
                char *data = read_small(asset,1048576,&size);
                if (data) {
                    http_send(r,200,"image/png",data,size,NULL);
                    free(data); return;
                }
            }
        }
        api_error(r,404,"No such image"); return;
    }
    bool ws = get && !strcmp(path,"/ws/logs");
    char session[IO_SESSION+1];
    if (post && !strcmp(path,"/api/login")) {
        json_object *o = http_json(r);
        pthread_mutex_lock(&m->lock);
        unsigned status = code_status(m,r->local,string_field(o,"token"));
        if (status == 200) remember(r,m->session,m->token);
        pthread_mutex_unlock(&m->lock);
        json_object_put(o);
        if (status != 200) { code_error(r,status); return; }
        http_send(r,204,"application/json",NULL,0,NULL); return;
    }
    pthread_mutex_lock(&m->lock);
    bool stop = m->exiting;
    unsigned status = 200;
    if (!r->local && !(cookie(r->cookie,"inneros=",session,IO_SESSION) && secret_equal(session,m->session,IO_SESSION))) {
        char supplied[IO_TOKEN+1];
        if (ws && query(qs,"token",supplied,sizeof(supplied))) status = code_status(m,false,supplied);
        else status = cookie(r->cookie,"inneros_code=",supplied,IO_TOKEN) ? remembered_status(m,r,supplied) : 401;
    }
    if (ws && !r->local && status == 200) memcpy(session,m->session,sizeof(session));
    pthread_mutex_unlock(&m->lock);
    if (status == 429) { code_error(r,status); return; }
    if (status != 200) { api_error(r,401,"Access code required"); return; }
    if (stop) { api_error(r,503,"Manager is upgrading"); return; }
    if (ws) {
        uint64_t seq = 0;
        char value[32];
        if (!samei(r->ws_upgrade,"websocket") || !header_word(r->connection,"upgrade") || !same(r->ws_version,"13") ||
            (query(qs,"from",value,sizeof(value)) && !number(value,&seq))) {
            api_error(r,400,"Invalid WebSocket upgrade"); return;
        }
        ws_serve(m,r->fd,r->local ? NULL : session,r->ws_key,seq); return;
    }
    if (post && !strcmp(path,"/api/upgrade")) {
        if (!r->local) { api_error(r,403,"Loopback only"); return; }
        json_object *options = r->remaining ? http_json(r) : NULL;
        bool defer = json_object_get_boolean(field(options,"defer"));
        json_object_put(options);
        pthread_mutex_lock(&m->lock);
        if (m->busy && !defer) {
            pthread_mutex_unlock(&m->lock); api_error(r,409,"Manager is busy"); return;
        }
        if (m->busy) m->upgrade_pending = true;
        else m->exiting = true;
        pthread_mutex_unlock(&m->lock);
        http_send(r,202,"application/json","{}",2,NULL); return;
    }
    api_dispatch(m,r);
}

int http_listen(const char *bind_ip, unsigned port)
{
    int fd = socket(AF_INET,SOCK_STREAM,0);
    if (fd < 0) return -1;
    /* Children the manager starts must not inherit its listeners, or a
     * listener closed for a rebind stays open and the new bind fails. */
    fcntl(fd,F_SETFD,FD_CLOEXEC);
    int yes = 1;
    setsockopt(fd,SOL_SOCKET,SO_REUSEADDR,&yes,sizeof(yes));
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    if (inet_pton(AF_INET,bind_ip,&a.sin_addr) != 1 || bind(fd,(struct sockaddr *)&a,sizeof(a)) || listen(fd,16)) {
        int saved = errno; close(fd); errno = saved; return -1;
    }
    return fd;
}

/* The PS5 ends listening sockets when its network goes away. Such a socket is always ready and never
 * accepts: polling it takes a whole CPU. */
bool http_listener_dead(void)
{
    return errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR;
}

/* A refused request is answered before its body is read. Closing with bytes
 * unread resets the connection, which can take the answer with it. */
static void drain(Http *r)
{
    char b[4096];
    struct timeval timeout = {.tv_sec = 1};
    if (!r->remaining) return;
    shutdown(r->fd,SHUT_WR);
    if (!r->drain_all) setsockopt(r->fd,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout));
    for (unsigned n = 0; (r->drain_all || n < 256) && http_read(r,b,sizeof(b)) > 0; ++n) {}
}

typedef struct { Manager *m; int fd; bool local; } Client;

static void *client(void *arg)
{
    Client c = *(Client *)arg;
    free(arg);
    struct timeval timeout = {.tv_sec = 10};
    setsockopt(c.fd,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout));
    setsockopt(c.fd,SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof(timeout));
    Http r = {.fd = c.fd, .local = c.local};
    char b[HEADERS+1];
    if (headers(&r,b) || !parse(&r,b)) api_error(&r,400,"Invalid HTTP request");
    else { route(c.m,&r); drain(&r); }
    close(c.fd);
    pthread_mutex_lock(&c.m->lock);
    --c.m->clients;
    pthread_cond_broadcast(&c.m->changed);
    pthread_mutex_unlock(&c.m->lock);
    return NULL;
}

int http_serve(Manager *m, int fd)
{
    pthread_mutex_lock(&m->lock);
    const Settings started = m->cfg;
    pthread_mutex_unlock(&m->lock);
    uint64_t relisten = 0;
    while (true) {
        pthread_mutex_lock(&m->lock);
        bool stop = m->exiting;
        pthread_mutex_unlock(&m->lock);
        if (stop) { if (fd >= 0) close(fd); return 0; }
        if (fd < 0 && mono_ms() >= relisten) {
            fd = http_listen(started.bind,started.port);
            relisten = mono_ms()+1000;
        }
        struct pollfd p = {fd,POLLIN,0};
        int result = poll(&p,1,100);
        if (result < 0) { if (errno == EINTR) continue; if (fd >= 0) close(fd); return -1; }
        if (!result) continue;
        struct sockaddr_in peer;
        socklen_t len = sizeof(peer);
        int conn = accept(fd,(struct sockaddr *)&peer,&len);
        if (conn < 0) {
            if (http_listener_dead()) { close(fd); fd = -1; relisten = mono_ms()+1000; }
            continue;
        }
        pthread_mutex_lock(&m->lock);
        if (m->clients >= CLIENTS || m->exiting) { if (!m->exiting) ++m->client_rejects; pthread_mutex_unlock(&m->lock); close(conn); continue; }
        ++m->clients;
        pthread_mutex_unlock(&m->lock);
        Client *c = malloc(sizeof(*c));
        pthread_t thread;
        if (c) {
            *c = (Client){m,conn,peer.sin_family == AF_INET && (ntohl(peer.sin_addr.s_addr)>>24) == 127};
            if (!pthread_create(&thread,NULL,client,c)) { pthread_detach(thread); continue; }
        }
        free(c); close(conn);
        pthread_mutex_lock(&m->lock);
        ++m->client_rejects;
        --m->clients;
        pthread_mutex_unlock(&m->lock);
    }
}
