/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "usb.h"
#include "session.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define USB_ELF "bin/usbipd.elf"
#ifndef USB_PAGE_MS
#define USB_PAGE_MS 10000    /* the helper stays up this long after the USB page last asked */
#endif
#ifndef USB_REPLY_MS
#define USB_REPLY_MS 5000    /* a later reply shows the helper as busy */
#endif
#ifndef USB_HUNG_MS
#define USB_HUNG_MS 60000    /* a helper silent this long during a session is ended */
#endif
#ifndef USB_START_MS
#define USB_START_MS 5000
#endif
#define USB_RETRY_MIN_MS 1000
#define USB_RETRY_MAX_MS 30000
#define USB_LINE_LIMIT 1048576

/* What the request and session threads share with the supervisor. */
static struct {
    pthread_mutex_t lock;
    int wake[2];
    bool included;           /* the running bundle has the helper; set before the supervisor starts */
    char session[64];        /* the running session's installation, "" between sessions */
    unsigned generation;     /* bumped when the session or its rules change */
    uint64_t viewed;         /* when the USB page last asked, 0: never */
    bool rescan;
    char *status;            /* the helper's last status reply, NULL while not connected */
    char error[IO_ERROR];
} usb = {.lock = PTHREAD_MUTEX_INITIALIZER, .wake = {-1,-1}};

/* The supervisor thread's own state. */
typedef struct {
    Manager *m;
    int fd;
    int64_t id;
    uint64_t connected_at, retry_at, delay, status_at;
    unsigned generation;     /* of rules */
    bool dirty;              /* the helper does not have rules yet */
    bool wanted;             /* the session has an enabled rule */
    char session[64];
    json_object *rules;
    char *line;
    size_t size;
} Helper;

void usb_wake(void)
{
    char c = 0;
    if (usb.wake[1] >= 0 && write(usb.wake[1],&c,1) < 0) {}  /* a full pipe already wakes */
}

void usb_session(const char *id)
{
    pthread_mutex_lock(&usb.lock);
    snprintf(usb.session,sizeof(usb.session),"%s",id);
    ++usb.generation;
    pthread_mutex_unlock(&usb.lock);
    usb_wake();
}

void usb_rules_changed(const char *id)
{
    pthread_mutex_lock(&usb.lock);
    if (!strcmp(usb.session,id)) ++usb.generation;
    pthread_mutex_unlock(&usb.lock);
    usb_wake();
}

/* Whether the running bundle installed the helper. The launcher replaces its
 * manifest before it starts this manager, so a usbipd.elf that an earlier bundle
 * left behind is not listed. */
static bool bundled(const Manager *m)
{
    char path[PATH_MAX];
    if (path_make(path,m->root,"bundle-contents.json")) return false;
    json_object *manifest = json_file(path), *list = field(manifest,"resources");
    bool found = false;
    for (size_t i = 0; !found && json_object_is_type(list,json_type_array) && i < json_object_array_length(list); ++i) {
        const char *file = string_field(json_object_array_get_idx(list,i),"path");
        found = file && !strcmp(file,USB_ELF);
    }
    json_object_put(manifest);
    return found;
}

static void publish(char *status, const char *error)
{
    pthread_mutex_lock(&usb.lock);
    free(usb.status);
    usb.status = status;
    snprintf(usb.error,sizeof(usb.error),"%s",error);
    pthread_mutex_unlock(&usb.lock);
}

static void disconnect(Helper *h)
{
    if (h->fd >= 0) close(h->fd);
    h->fd = -1;
}

/* The helper died, hung or could not start: try again later, more slowly each time. */
static void fail(Helper *h, const char *what)
{
    uint64_t now = mono_ms();
    if (h->fd >= 0 && now-h->connected_at >= USB_RETRY_MAX_MS) h->delay = USB_RETRY_MIN_MS;
    disconnect(h);
    h->retry_at = now+h->delay;
    char message[IO_ERROR];
    snprintf(message,sizeof(message),"%.400s; retrying in %u s",what,(unsigned)(h->delay/1000));
    h->delay = h->delay*2 > USB_RETRY_MAX_MS ? USB_RETRY_MAX_MS : h->delay*2;
    publish(NULL,message);
    char line[IO_ERROR+8];
    snprintf(line,sizeof(line),"usb: %s",message);
    log_line(h->m->ring,"manager","error",line);
}

/* A helper that stopped answering still holds its claims: the PS5 takes them
 * back only when its process ends. */
static void reap(Helper *h)
{
    Processes p;
    if (platform_processes(h->m,&p) || !p.helpers || kill(p.helper,SIGKILL)) return;
    log_line(h->m->ring,"manager","error","usb: killed the unresponsive helper");
}

static json_object *request(const char *op)
{
    json_object *o = json_object_new_object();
    json_object_object_add(o,"op",json_object_new_string(op));
    return o;
}

/* Waits for the helper's reply. A device that stops answering can hold the helper for seconds in the
 * console's kernel, and ending it then takes every other lent device away from Linux mid-write: during a
 * session a late helper is only shown as busy, and it is given up on when the session ends or after a much
 * longer silence. With no session it holds no device that is in use. */
static bool await_reply(Helper *h, uint64_t start)
{
    bool late = false;
    for (;;) {
        pthread_mutex_lock(&usb.lock);
        bool session = *usb.session != 0;
        pthread_mutex_unlock(&usb.lock);
        uint64_t now = mono_ms(), until = start+(session && late ? USB_HUNG_MS : USB_REPLY_MS);
        if (now >= until) {
            if (!session || late) return false;
            late = true;
            pthread_mutex_lock(&usb.lock);
            snprintf(usb.error,sizeof(usb.error),"The USB helper is busy");
            pthread_mutex_unlock(&usb.lock);
            continue;
        }
        struct pollfd p[2] = {{h->fd,POLLIN,0},{usb.wake[0],POLLIN,0}};
        int n = poll(p,2,(int)(until-now));
        if (n < 0 && errno != EINTR) return false;
        if (n <= 0) continue;
        if (p[1].revents) {
            /* The supervisor re-reads the shared state after this call. */
            char drain[64];
            while (read(usb.wake[0],drain,sizeof(drain)) > 0) {}
        }
        if (p[0].revents) return true;
    }
}

/* One line out, one line back. Consumes req; NULL means the connection is unusable. */
static json_object *call(Helper *h, json_object *req)
{
    int64_t id = ++h->id;
    json_object_object_add(req,"id",json_object_new_int64(id));
    size_t n;
    const char *s = json_object_to_json_string_length(req,JSON_C_TO_STRING_PLAIN,&n);
    bool sent = !fd_write(h->fd,s,n) && !fd_write(h->fd,"\n",1);
    json_object_put(req);
    if (!sent) return NULL;
    uint64_t start = mono_ms();
    for (size_t len = 0;;) {
        if (len == h->size) {
            size_t size = h->size ? h->size*2 : 4096;
            char *line = size <= USB_LINE_LIMIT ? realloc(h->line,size) : NULL;
            if (!line) return NULL;
            h->line = line; h->size = size;
        }
        if (!await_reply(h,start)) return NULL;
        ssize_t got = read(h->fd,h->line+len,h->size-len);
        if (got <= 0) return NULL;
        char *end = memchr(h->line+len,'\n',(size_t)got);
        len += (size_t)got;
        if (!end) continue;
        json_object *o = strict_json(h->line,(size_t)(end-h->line));
        if (json_object_get_int64(field(o,"id")) == id && json_object_is_type(field(o,"ok"),json_type_boolean))
            return o;
        json_object_put(o);
        return NULL;
    }
}

/* Runs one request. False: the connection is gone (and a retry scheduled). A
 * refused request is logged and keeps the connection. */
static bool run(Helper *h, json_object *req, json_object **reply)
{
    json_object *o = call(h,req);
    if (!o) { reap(h); fail(h,"The USB helper stopped responding"); return false; }
    if (!json_object_get_boolean(field(o,"ok"))) {
        const char *message = string_field(field(o,"error"),"message");
        char line[IO_ERROR];
        snprintf(line,sizeof(line),"usb: the helper refused a request: %.300s",message ? message : "no reason given");
        log_line(h->m->ring,"manager","error",line);
        json_object_put(o);
        o = NULL;
    }
    if (reply) *reply = o;
    else json_object_put(o);
    return true;
}

static bool push_rules(Helper *h)
{
    json_object *req = request("rules");
    json_object_object_add(req,"session_active",json_object_new_boolean(*h->session != 0));
    json_object_object_add(req,"rules",json_object_get(h->rules));
    if (!run(h,req,NULL)) return false;
    h->dirty = false;
    h->status_at = 0;
    return true;
}

static void poll_status(Helper *h, bool viewed)
{
    json_object *reply = NULL;
    if (!run(h,request("status"),&reply)) return;
    h->status_at = mono_ms()+(viewed ? 1000 : 5000);
    if (reply) publish(strdup(json_object_to_json_string_ext(reply,JSON_C_TO_STRING_PLAIN)),"");
    json_object_put(reply);
}

static int dial(void)
{
    int fd = loop_connect(IO_USB_CONTROL_PORT,200);
    if (fd < 0) return -1;
    fcntl(fd,F_SETFD,FD_CLOEXEC);  /* an inherited copy would keep the helper's claims alive */
    struct timeval timeout = {.tv_sec = 2};
    setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof(timeout));
    return fd;
}

static int spawn(Helper *h)
{
    char config[PATH_MAX], elf[PATH_MAX];
    if (path_make(config,h->m->root,"run/usbipd.json") || path_make(elf,h->m->root,USB_ELF)) return -1;
    json_object *o = json_object_new_object();
    json_object_object_add(o,"schema",json_object_new_int(1));
    json_object_object_add(o,"control_port",json_object_new_int(IO_USB_CONTROL_PORT));
    json_object_object_add(o,"usbip_port",json_object_new_int(IO_USB_PORT));
    int rc = save_json(config,o);
    json_object_put(o);
    return rc || platform_load(elf,false) ? -1 : 0;
}

static void start(Helper *h)
{
    h->fd = dial();  /* one already listening, else a new one */
    if (h->fd < 0) {
        if (spawn(h)) {
            char what[IO_ERROR];
            snprintf(what,sizeof(what),"Could not start the USB helper: %s",strerror(errno));
            fail(h,what);
            return;
        }
        for (uint64_t until = mono_ms()+USB_START_MS; (h->fd = dial()) < 0 && mono_ms() < until;)
            poll(NULL,0,50);
        if (h->fd < 0) { reap(h); fail(h,"The USB helper did not start listening"); return; }
    }
    h->connected_at = mono_ms();
    json_object *req = request("hello");
    json_object_object_add(req,"proto",json_object_new_int(1));
    json_object *reply = call(h,req);
    if (!json_object_get_boolean(field(reply,"ok")) || json_object_get_int(field(reply,"proto")) != 1) {
        json_object_put(reply);
        reap(h);
        fail(h,"The USB helper does not speak control protocol 1");
        return;
    }
    const char *version = string_field(reply,"version");
    char line[160];
    snprintf(line,sizeof(line),"usb: helper connected, version %.64s",version ? version : "unknown");
    log_line(h->m->ring,"manager","info",line);
    json_object_put(reply);
    h->dirty = true;
}

/* Reads the running session's rules; an unreadable configuration attaches nothing. */
static void load_rules(Helper *h)
{
    json_object_put(h->rules);
    h->rules = NULL;
    h->wanted = false;
    if (*h->session) {
        char path[PATH_MAX], error[IO_ERROR];
        path_make(path,h->m->root,"configs/%s.yaml",h->session);
        json_object *cfg = install_yaml(path,h->m->root,h->session,error);
        h->rules = json_object_get(field(field(cfg,"usb"),"rules"));
        json_object_put(cfg);
    }
    if (!h->rules) h->rules = json_object_new_array();
    for (size_t i = 0; i < json_object_array_length(h->rules); ++i)
        if (json_object_get_boolean(field(json_object_array_get_idx(h->rules,i),"enabled"))) h->wanted = true;
    h->dirty = true;
}

/* Sleeps until something changes. The helper never speaks first, so a readable
 * control connection means that it closed. */
static void idle(Helper *h, uint64_t ms)
{
    struct pollfd p[2] = {{usb.wake[0],POLLIN,0},{h->fd,POLLIN,0}};
    if (poll(p,2,(int)ms) <= 0) return;
    if (p[0].revents) {
        char drain[64];
        while (read(usb.wake[0],drain,sizeof(drain)) > 0) {}
    }
    if (p[1].revents) fail(h,"The USB helper stopped unexpectedly");
}

static void *supervise(void *arg)
{
    Helper h = {.m = arg, .fd = -1, .delay = USB_RETRY_MIN_MS};
    load_rules(&h);
    for (;;) {
        pthread_mutex_lock(&h.m->lock);
        bool exiting = h.m->exiting, enabled = h.m->cfg.usb_enabled;
        pthread_mutex_unlock(&h.m->lock);
        if (exiting) break;
        pthread_mutex_lock(&usb.lock);
        bool changed = h.generation != usb.generation;
        h.generation = usb.generation;
        if (changed) strcpy(h.session,usb.session);
        bool viewed = usb.viewed && mono_ms()-usb.viewed < USB_PAGE_MS;
        bool rescan = usb.rescan;
        usb.rescan = false;
        pthread_mutex_unlock(&usb.lock);
        if (changed) load_rules(&h);
        /* Also tells a running helper that the session ended, before it may be stopped. */
        if (h.fd >= 0 && h.dirty && !push_rules(&h)) continue;
        /* Needed for the page, and by a session with rules (kept until it ends). */
        if (!enabled || !usb.included || !(viewed || (*h.session && (h.wanted || h.fd >= 0)))) {
            if (h.fd >= 0) {
                json_object *reply = call(&h,request("quit"));
                if (!reply) reap(&h);
                json_object_put(reply);
                disconnect(&h);
                log_line(h.m->ring,"manager","info","usb: helper stopped");
            }
            h.retry_at = 0;
            h.delay = USB_RETRY_MIN_MS;
            publish(NULL,"");
            idle(&h,1000);
            continue;
        }
        uint64_t now = mono_ms();
        if (h.fd < 0) {
            if (now < h.retry_at) idle(&h,h.retry_at-now < 1000 ? h.retry_at-now : 1000);
            else start(&h);
            continue;
        }
        if (rescan) {
            if (!run(&h,request("rescan"),NULL)) continue;
            h.status_at = 0;
        }
        /* A page opened while the slow poll is pending does not wait for it. */
        if (viewed && h.status_at > now+1000) h.status_at = now+1000;
        if (now >= h.status_at) poll_status(&h,viewed);
        else idle(&h,h.status_at-now < 1000 ? h.status_at-now : 1000);
    }
    disconnect(&h);
    json_object_put(h.rules);
    free(h.line);
    return NULL;
}

void usb_serve(Manager *m)
{
    pthread_t thread;
    usb.included = bundled(m);
    if (pipe(usb.wake)) goto fail;
    for (int i = 0; i < 2; ++i) {
        fcntl(usb.wake[i],F_SETFD,FD_CLOEXEC);
        fcntl(usb.wake[i],F_SETFL,O_NONBLOCK);
    }
    if (pthread_create(&thread,NULL,supervise,m)) goto fail;
    pthread_detach(thread);
    return;
fail:
    log_line(m->ring,"manager","error","usb: could not start the supervisor; USB devices are unavailable");
}

static void add_copy(json_object *o, const char *key, json_object *from, json_object *fallback)
{
    json_object *v = json_object_get(field(from,key));
    if (v) json_object_put(fallback);
    json_object_object_add(o,key,v ? v : fallback);
}

static void state_get(Manager *m, Http *r)
{
    pthread_mutex_lock(&m->lock);
    bool enabled = m->cfg.usb_enabled;
    pthread_mutex_unlock(&m->lock);
    pthread_mutex_lock(&usb.lock);
    usb.viewed = mono_ms();
    json_object *reply = usb.status ? strict_json(usb.status,strlen(usb.status)) : NULL;
    char session[64], error[IO_ERROR];
    strcpy(session,usb.session);
    strcpy(error,usb.error);
    pthread_mutex_unlock(&usb.lock);
    usb_wake();
    json_object *o = json_object_new_object();
    json_object_object_add(o,"enabled",json_object_new_boolean(enabled));
    json_object_object_add(o,"included",json_object_new_boolean(usb.included));
    add_copy(o,"mode",reply,json_object_new_string("off"));
    json_object_object_add(o,"session_active",json_object_new_boolean(*session != 0));
    json_object_object_add(o,"install",json_object_new_string(session));
    json_object_object_add(o,"error",*error ? json_object_new_string(error) : NULL);
    json_object *slots = json_object_new_object();
    json_object_object_add(slots,"used",json_object_new_int(0));
    json_object_object_add(slots,"total",json_object_new_int(0));
    add_copy(o,"slots",reply,slots);
    add_copy(o,"devices",reply,json_object_new_array());
    add_copy(o,"exclusions",reply,json_object_new_array());
    json_object_put(reply);
    api_json(r,200,o);
}

static void rules_get(Manager *m, Http *r, const char *id)
{
    char path[PATH_MAX], error[IO_ERROR];
    path_make(path,m->root,"configs/%s.yaml",id);
    if (access(path,F_OK) && errno == ENOENT) { api_error(r,404,"No such installation"); return; }
    json_object *cfg = install_yaml(path,m->root,id,error);
    if (!cfg) { api_error(r,409,error); return; }
    json_object *rules = json_object_get(field(field(cfg,"usb"),"rules")), *o = json_object_new_object();
    json_object_object_add(o,"rules",rules ? rules : json_object_new_array());
    json_object_put(cfg);
    api_json(r,200,o);
}

static void rules_save(Manager *m, Http *r, const char *id)
{
    json_object *form = http_json(r);
    json_object *rules = field(form,"rules");
    if (!rules || json_object_object_length(form) != 1) {
        api_error(r,400,"Expected a rules list");
        json_object_put(form);
        return;
    }
    char path[PATH_MAX], error[IO_ERROR];
    path_make(path,m->root,"configs/%s.yaml",id);
    unsigned status = install_save_rules(path,m->root,id,rules,error);
    json_object_put(form);
    if (status != 204) { api_error(r,status,error); return; }
    usb_rules_changed(id);
    http_send(r,204,"application/json",NULL,0,NULL);
}

bool usb_api(Manager *m, Http *r)
{
    const char *p = r->target;
    bool get = !strcmp(r->method,"GET"), post = !strcmp(r->method,"POST");
    if (get && !strcmp(p,"/api/usb")) { state_get(m,r); return true; }
    if (post && !strcmp(p,"/api/usb/rescan")) {
        pthread_mutex_lock(&usb.lock);
        bool connected = usb.status != NULL;
        if (connected) usb.rescan = true;
        pthread_mutex_unlock(&usb.lock);
        if (!connected) api_error(r,503,"The USB helper is not running");
        else { usb_wake(); http_send(r,204,"application/json",NULL,0,NULL); }
        return true;
    }
    if ((!get && !post) || strncmp(p,"/api/installs/",14)) return false;
    p += 14;
    size_t n = strcspn(p,"/");
    char id[64];
    if (!n || n >= sizeof(id) || strcmp(p+n,"/usb")) return false;
    memcpy(id,p,n); id[n] = 0;
    if (!valid_id(id)) api_error(r,400,"Invalid installation ID");
    else if (get) rules_get(m,r,id);
    else rules_save(m,r,id);
    return true;
}
