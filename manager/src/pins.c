/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Pins: a program of an installation with its own tile on the PS5's dashboard. The tile opens the manager with the pin's title, the manager starts the
 * installation if it's stopped, and pin-helper.sh, which the compositor runs in Linux, starts the program in the desktop that is on the screen. */
#include "apps.h"
#include "root.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <zlib.h>

#define ICON_SIDE 512
#define ICON_RGB (ICON_SIDE*ICON_SIDE*3)
#define TILE_LIMIT (1u << 20)

extern const char pin_helper[], pin_helper_end[];

/* ---- tiles ---- */

/* A PNG as the dashboard takes it: 8-bit RGB, not interlaced. */
static size_t png_chunk(unsigned char *out, const char type[4], const unsigned char *data, size_t n)
{
    const uint32_t len = (uint32_t)n;
    for (int i = 0; i < 4; ++i) out[i] = (unsigned char)(len >> (24-8*i));
    memcpy(out+4,type,4);
    if (data != out+8) memcpy(out+8,data,n);
    uint32_t crc = (uint32_t)crc32(0,out+4,(uInt)n+4);
    for (int i = 0; i < 4; ++i) out[8+n+(size_t)i] = (unsigned char)(crc >> (24-8*i));
    return n+12;
}

static unsigned char *png(const unsigned char *rgb, size_t *size)
{
    static const unsigned char head[] = {0,0,ICON_SIDE>>8,ICON_SIDE&255,0,0,ICON_SIDE>>8,ICON_SIDE&255,8,2,0,0,0};
    const size_t row = ICON_SIDE*3, raw_size = (row+1)*ICON_SIDE;
    uLongf packed = compressBound(raw_size);
    unsigned char *raw = malloc(raw_size), *out = malloc(packed+64);
    if (raw && out) {
        /* Each byte less the one a pixel before it: small numbers, which deflate packs better. */
        for (size_t y = 0; y < ICON_SIDE; ++y) {
            unsigned char *to = raw+y*(row+1);
            const unsigned char *from = rgb+y*row;
            *to++ = 1;
            for (size_t x = 0; x < row; ++x) to[x] = (unsigned char)(from[x]-(x < 3 ? 0 : from[x-3]));
        }
        memcpy(out,"\x89PNG\r\n\x1a\n",8);
        size_t n = 8+png_chunk(out+8,"IHDR",head,sizeof(head));
        if (compress2(out+n+8,&packed,raw,raw_size,9) == Z_OK) {
            n += png_chunk(out+n,"IDAT",out+n+8,packed);
            *size = n+png_chunk(out+n,"IEND",out+n+8,0);
            free(raw);
            return out;
        }
    }
    free(raw); free(out);
    errno = ENOMEM;
    return NULL;
}

int title_files(Manager *m, const char *apps, const char *title, const char *link, const char *name, const char *icon)
{
    char dir[PATH_MAX], path[PATH_MAX], url[128];
    if (path_make(dir,apps,"%s/sce_sys",title) || mkdirs(dir,0755) || path_make(path,dir,"icon0.png")) return -1;
    size_t size;
    char *data = read_small(icon,TILE_LIMIT,&size);
    int rc = data ? atomic_write(path,data,size,0644) : -1;
    free(data);
    if (rc) return -1;
    snprintf(url,sizeof(url),"http://127.0.0.1:%u/%s",m->cfg.port,link);
    json_object *param = json_object_new_object(), *loc = json_object_new_object(), *en = json_object_new_object();
    json_object_object_add(param,"titleId",json_object_new_string(title));
    json_object_object_add(param,"applicationCategoryType",json_object_new_int(65536));
    json_object_object_add(param,"deeplinkUri",json_object_new_string(url));
    json_object_object_add(en,"titleName",json_object_new_string(name));
    json_object_object_add(loc,"defaultLanguage",json_object_new_string("en-US"));
    json_object_object_add(loc,"en-US",en);
    json_object_object_add(param,"localizedParameters",loc);
    path_make(path,dir,"param.json");
    const char *s = json_object_to_json_string_ext(param,JSON_C_TO_STRING_PLAIN|JSON_C_TO_STRING_NOSLASHESCAPE);
    rc = atomic_write(path,s,strlen(s),0644);
    json_object_put(param);
    return rc;
}

void title_files_remove(const char *apps, const char *title)
{
    static const char *const files[] = {"sce_sys/param.json","sce_sys/icon0.png"};
    char path[PATH_MAX];
    for (size_t i = 0; i < 2; ++i) if (!path_make(path,apps,"%s/%s",title,files[i])) unlink(path);
    if (!path_make(path,apps,"%s/sce_sys",title)) rmdir(path);
    if (!path_make(path,apps,"%s",title)) rmdir(path);
}

/* Calls visit with every installation's configuration until it returns true. */
static bool each_install(Manager *m, bool (*visit)(json_object *cfg, const char *id, void *ctx), void *ctx)
{
    char dir[PATH_MAX], path[PATH_MAX], error[IO_ERROR], id[64];
    path_make(dir,m->root,"configs");
    DIR *d = opendir(dir);
    if (!d) return false;
    bool done = false;
    for (struct dirent *e; !done && (e = readdir(d));) {
        size_t n = strlen(e->d_name);
        if (n <= 5 || n >= 69 || strcmp(e->d_name+n-5,".yaml")) continue;
        memcpy(id,e->d_name,n-5); id[n-5] = 0;
        if (!valid_id(id) || path_make(path,dir,"%s",e->d_name)) continue;
        json_object *cfg = yaml_parse(path,error);
        if (cfg) done = visit(cfg,id,ctx);
        json_object_put(cfg);
    }
    closedir(d);
    return done;
}

static bool title_number(const char *title, const char *prefix, unsigned *number)
{
    if (!title || strlen(title) != 9 || strncmp(title,prefix,5) || strspn(title+5,"0123456789") != 4) return false;
    *number = (unsigned)atoi(title+5);
    return true;
}

static json_object *pin_at(json_object *cfg, size_t i)
{
    json_object *pins = field(cfg,"pins");
    return json_object_is_type(pins,json_type_array) && i < json_object_array_length(pins) ? json_object_array_get_idx(pins,i) : NULL;
}

typedef struct { const char *prefix; bool used[10000]; } Titles;
static bool collect_titles(json_object *cfg, const char *id, void *ctx)
{
    (void)id;
    Titles *t = ctx;
    unsigned n;
    if (title_number(string_field(field(cfg,"dashboard"),"title_id"),t->prefix,&n)) t->used[n] = true;
    json_object *pin;
    for (size_t i = 0; (pin = pin_at(cfg,i)); ++i) if (title_number(string_field(pin,"title_id"),t->prefix,&n)) t->used[n] = true;
    return false;
}

int title_allocate(Manager *m, const char *prefix, char title[10])
{
    Titles *t = calloc(1,sizeof(*t));
    if (!t) return -1;
    t->prefix = prefix;
    each_install(m,collect_titles,t);
    unsigned i = 0;
    while (i < 10000 && t->used[i]) ++i;
    free(t);
    if (i == 10000) { errno = ENOSPC; return -1; }
    snprintf(title,10,"%.5s%04u",prefix,i);
    return 0;
}

/* ---- the configuration ---- */
bool pins_valid(json_object *pins, char error[IO_ERROR])
{
    static const char *const keys[] = {"title_id","kind","app","name","on_quit"};
    if (!json_object_is_type(pins,json_type_array) || json_object_array_length(pins) > IO_PINS) {
        snprintf(error,IO_ERROR,"pins: expected at most %d",IO_PINS); return false;
    }
    for (size_t i = 0; i < json_object_array_length(pins); ++i) {
        json_object *pin = json_object_array_get_idx(pins,i);
        const char *key = "pin", *name = string_field(pin,"name"), *quit = string_field(pin,"on_quit"), *title = string_field(pin,"title_id");
        unsigned n;
        bool ok = json_object_is_type(pin,json_type_object) && json_object_object_length(pin) == sizeof(keys)/sizeof(*keys);
        if (ok) { key = "title_id"; ok = title_number(title,"INOS2",&n); }
        for (size_t j = 0; ok && j < i; ++j) ok = strcmp(title,string_field(json_object_array_get_idx(pins,j),"title_id"));
        if (ok) { key = "app"; ok = app_valid(string_field(pin,"kind"),string_field(pin,"app")); }
        if (ok) { key = "name"; ok = name && *name && strlen(name) <= IO_APP_NAME; }
        for (const char *s = name; ok && *s; ++s) ok = (unsigned char)*s >= 32 && *s != 127;
        if (ok) { key = "on_quit"; ok = quit && (!strcmp(quit,"stay") || !strcmp(quit,"dashboard")); }
        if (!ok) { snprintf(error,IO_ERROR,"pins: invalid or missing %s in entry %zu",key,i+1); return false; }
    }
    return true;
}

typedef struct { char title[10], install[64], kind[16], app[IO_APP_ID+1], name[IO_APP_NAME+1], where[IO_APP_NAME+1]; bool home; } Pin;
typedef struct { const char *title; Pin *pin; } Find;

static bool match_pin(json_object *cfg, const char *id, void *ctx)
{
    Find *f = ctx;
    char error[IO_ERROR];
    if (!field(cfg,"pins") || !pins_valid(field(cfg,"pins"),error)) return false;
    json_object *pin;
    for (size_t i = 0; (pin = pin_at(cfg,i)); ++i) {
        if (strcmp(string_field(pin,"title_id"),f->title)) continue;
        Pin *p = f->pin;
        const char *where = string_field(cfg,"name");
        strcpy(p->title,f->title); strcpy(p->install,id);
        strcpy(p->kind,string_field(pin,"kind")); strcpy(p->app,string_field(pin,"app")); strcpy(p->name,string_field(pin,"name"));
        snprintf(p->where,sizeof(p->where),"%s",where ? where : id);
        p->home = !strcmp(string_field(pin,"on_quit"),"dashboard");
        return true;
    }
    return false;
}

static bool pin_find(Manager *m, const char *title, Pin *pin)
{
    Find f = {title,pin};
    return each_install(m,match_pin,&f);
}

static void pin_icon(Manager *m, const char *title, char path[PATH_MAX]) { path_make(path,m->root,"tiles/%s.png",title); }

static int pin_tile(Manager *m, json_object *cfg, const char *title, const char *name)
{
    char icon[PATH_MAX], link[32];
    pin_icon(m,title,icon);
    int drawn = file_present(icon);
    if (drawn < 0) return -1;
    if (!drawn) install_icon(m,string_field(field(cfg,"distro"),"profile"),icon);
    snprintf(link,sizeof(link),"app/%s",title);
    return platform_title(m,title,link,name,icon);
}

int pins_remove_tiles(Manager *m, json_object *install)
{
    json_object *pin;
    for (size_t i = 0; (pin = pin_at(install,i)); ++i) {
        const char *title = string_field(pin,"title_id");
        char icon[PATH_MAX];
        if (platform_untitle(m,title)) return -1;
        pin_icon(m,title,icon); unlink(icon);
    }
    return 0;
}

/* The request is one line of JSON and, if the page has drawn an icon, its 512 x 512 pixels behind it. *image is the PNG made of them, or NULL. */
static json_object *pin_form(Http *r, unsigned char **image, size_t *size)
{
    char line[4096];
    size_t n = 0;
    *image = NULL;
    while (n < sizeof(line) && http_read(r,line+n,1) == 1 && line[n] != '\n') ++n;
    json_object *form = n < sizeof(line) ? strict_json(line,n) : NULL;
    if (!form || !r->remaining) return form;
    unsigned char *rgb = r->remaining == ICON_RGB ? malloc(ICON_RGB) : NULL;
    size_t got = 0;
    for (ssize_t k; rgb && got < ICON_RGB && (k = http_read(r,rgb+got,ICON_RGB-got)) > 0;) got += (size_t)k;
    if (got == ICON_RGB) *image = png(rgb,size);
    free(rgb);
    if (*image) return form;
    json_object_put(form);
    return NULL;
}

typedef struct { char yaml[PATH_MAX], icon[PATH_MAX]; json_object *cfg, *pins; } Change;

static void pin_save(Manager *m, Change *c, const char *id, char error[IO_ERROR], int *rc)
{
    if (install_validate(c->cfg,m->root,id,error)) *rc = -1;
    else if ((*rc = install_save(c->yaml,c->cfg))) snprintf(error,IO_ERROR,"Could not save the installation's configuration: %s",strerror(errno));
}

static int pin_add(Manager *m, Change *c, const char *id, json_object *form, const unsigned char *image, size_t size, char title[10], char error[IO_ERROR])
{
    static const char *const keys[] = {"kind","app","name","on_quit"};
    if (!c->pins) json_object_object_add(c->cfg,"pins",c->pins = json_object_new_array());
    if (json_object_array_length(c->pins) >= IO_PINS) { snprintf(error,IO_ERROR,"An installation can have %d pins",IO_PINS); return -1; }
    for (size_t i = 0; i < json_object_array_length(c->pins); ++i) {
        json_object *pin = json_object_array_get_idx(c->pins,i);
        if (json_object_equal(field(pin,"kind"),field(form,"kind")) && json_object_equal(field(pin,"app"),field(form,"app"))) {
            snprintf(error,IO_ERROR,"%s is already pinned",string_field(pin,"name")); return -1;
        }
    }
    if (title_allocate(m,"INOS2",title)) { snprintf(error,IO_ERROR,"There is no free tile number"); return -1; }
    json_object *pin = json_object_new_object();
    json_object_object_add(pin,"title_id",json_object_new_string(title));
    for (size_t i = 0; i < sizeof(keys)/sizeof(*keys); ++i) json_object_object_add(pin,keys[i],json_object_get(field(form,keys[i])));
    json_object_array_add(c->pins,pin);
    if (install_validate(c->cfg,m->root,id,error)) return -1;
    pin_icon(m,title,c->icon);
    unlink(c->icon);
    int rc = image ? atomic_write(c->icon,image,size,0600) : 0;
    if (!rc) rc = pin_tile(m,c->cfg,title,string_field(pin,"name"));
    if (rc) snprintf(error,IO_ERROR,"Could not add the tile to the dashboard: %s",strerror(errno));
    else {
        pin_save(m,c,id,error,&rc);
        if (rc) platform_untitle(m,title);
    }
    if (rc) unlink(c->icon);
    return rc;
}

static int pin_edit(Manager *m, Change *c, const char *id, json_object *pin, json_object *form, const unsigned char *image, size_t size, char error[IO_ERROR])
{
    const char *title = string_field(pin,"title_id");
    bool renamed = !json_object_equal(field(pin,"name"),field(form,"name"));
    json_object_object_add(pin,"name",json_object_get(field(form,"name")));
    json_object_object_add(pin,"on_quit",json_object_get(field(form,"on_quit")));
    if (install_validate(c->cfg,m->root,id,error)) return -1;
    pin_icon(m,title,c->icon);
    if ((image && atomic_write(c->icon,image,size,0600)) || ((image || renamed) && pin_tile(m,c->cfg,title,string_field(pin,"name")))) {
        snprintf(error,IO_ERROR,"Could not update the tile: %s",strerror(errno)); return -1;
    }
    int rc;
    pin_save(m,c,id,error,&rc);
    return rc;
}

static int pin_remove(Manager *m, Change *c, const char *id, size_t at, char error[IO_ERROR])
{
    char title[10];
    strcpy(title,string_field(json_object_array_get_idx(c->pins,at),"title_id"));
    if (platform_untitle(m,title)) { snprintf(error,IO_ERROR,"Could not remove the tile: %s",strerror(errno)); return -1; }
    json_object_array_del_idx(c->pins,at,1);
    int rc;
    pin_save(m,c,id,error,&rc);
    if (rc) return rc;
    pin_icon(m,title,c->icon); unlink(c->icon);
    return 0;
}

/* ---- starting a pin ---- */
typedef enum { PIN_WAITING, PIN_STARTING, PIN_RUNNING, PIN_QUIT, PIN_FAILED } PinState;
/* The last pin that was started, whichever installation it is in: the newest one replaces the one before, which is then no longer waited for or watched. */
static struct { pthread_mutex_t lock; unsigned number; Pin pin; PinState state; char message[IO_ERROR]; } last = {.lock = PTHREAD_MUTEX_INITIALIZER};
typedef struct { Manager *m; Pin pin; unsigned number, run; bool show; } Start;

json_object *pin_status(void)
{
    static const char *const names[] = {"waiting","starting","running","quit","failed"};
    pthread_mutex_lock(&last.lock);
    json_object *o = NULL;
    if (last.number) {
        o = json_object_new_object();
        json_object_object_add(o,"title_id",json_object_new_string(last.pin.title));
        json_object_object_add(o,"name",json_object_new_string(last.pin.name));
        json_object_object_add(o,"state",json_object_new_string(names[last.state]));
        json_object_object_add(o,"message",json_object_new_string(last.message));
    }
    pthread_mutex_unlock(&last.lock);
    return o;
}

static bool newest(const Start *s)
{
    pthread_mutex_lock(&last.lock);
    bool is = last.number == s->number;
    pthread_mutex_unlock(&last.lock);
    return is;
}

static void pin_say(const Start *s, PinState state, const char *message)
{
    pthread_mutex_lock(&last.lock);
    if (last.number == s->number) { last.state = state; snprintf(last.message,sizeof(last.message),"%s",message); }
    pthread_mutex_unlock(&last.lock);
    log_line(s->m->ring,"manager",state == PIN_FAILED ? "error" : "info",message);
}

/* 1: Linux is up, 0: not yet, -1: this start is over, because the session is or because another pin was started. */
static int session_up(const Start *s)
{
    Manager *m = s->m;
    pthread_mutex_lock(&m->lock);
    bool ours = m->busy && !m->operation && !m->exiting && m->runs == s->run && !strcmp(m->active,s->pin.install);
    int up = !ours ? -1 : m->phase == RUN_READY && m->compositor > 0;
    pthread_mutex_unlock(&m->lock);
    return up >= 0 && newest(s) ? up : -1;
}

/* Runs the helper in Linux through the compositor, which passes the arguments on as they are (compositor/src/guest_run.h in the frontend).
 * Its exit code, or -1 with errno; ECANCELED if the start is over. */
static int in_guest(const Start *s, const char *mode, const char *tag, const char *seen)
{
    const char *argv[] = {"/bin/sh","-c",NULL,"inneros-pin",mode,s->pin.kind,s->pin.app,s->pin.name,tag,seen};
    enum { ARGS = sizeof(argv)/sizeof(*argv) };
    size_t helper = (size_t)(pin_helper_end-pin_helper), len = helper+1;
    for (size_t i = 0; i < ARGS; ++i) if (argv[i]) len += strlen(argv[i])+1;
    struct sockaddr_un at = {.sun_family = AF_UNIX};
    if (snprintf(at.sun_path,sizeof(at.sun_path),"%s/guest-run",s->m->cfg.sockets) >= (int)sizeof(at.sun_path)) { errno = ENAMETOOLONG; return -1; }
    uint32_t head[2] = {(uint32_t)len,ARGS};
    char *text = malloc(sizeof(head)+len), *p = text;
    if (!text) return -1;
    memcpy(p,head,sizeof(head)); p += sizeof(head);
    for (size_t i = 0; i < ARGS; ++i) {
        size_t n = argv[i] ? strlen(argv[i]) : helper;
        memcpy(p,argv[i] ? argv[i] : pin_helper,n); p += n; *p++ = 0;
    }
    int fd = socket(AF_UNIX,SOCK_STREAM,0), rc = -1, err;
    int32_t reply[2] = {0};                                 /* an errno, or 0 and the wait status */
    if (fd < 0) goto fail;
    fcntl(fd,F_SETFD,FD_CLOEXEC);
    if (connect(fd,(struct sockaddr *)&at,sizeof(at)) || fd_write(fd,text,sizeof(head)+len)) goto fail;
    for (;;) {
        struct pollfd ready = {fd,POLLIN,0};
        int n = poll(&ready,1,500);
        if (n < 0 && errno != EINTR) goto fail;
        if (n > 0) { if (fd_read(fd,reply,sizeof(reply))) goto fail; break; }
        if (session_up(s) < 0) { errno = ECANCELED; goto fail; }
    }
    if (reply[0]) errno = reply[0];
    else if (!WIFEXITED(reply[1])) errno = EINTR;
    else rc = WEXITSTATUS(reply[1]);
fail:
    err = errno;
    if (fd >= 0) close(fd);
    free(text);
    errno = err;
    return rc;
}

/* `asked`: Steam has the request, but the game doesn't run yet. */
static void pin_watch(const Start *s, const char *tag, bool asked)
{
    bool seen = false;
    char message[IO_ERROR];
    unsigned failures = 0;
    while (session_up(s) > 0 && failures < 5) {
        int rc = in_guest(s,"watch",tag,seen ? "1" : "0");
        if (rc == 10) {
            seen = true;
            if (asked) {
                snprintf(message,sizeof(message),"%s started",s->pin.name);
                pin_say(s,PIN_RUNNING,message);
                asked = false;
            }
            if (!s->pin.home) return;
        }
        if (rc == 13) return;
        if (rc == 11) {
            snprintf(message,sizeof(message),"%s has quit",s->pin.name);
            if (session_up(s) <= 0) return;
            pin_say(s,PIN_QUIT,message);
            if (platform_home(s->m)) log_line(s->m->ring,"manager","error","Could not go back to the dashboard");
            return;
        }
        failures = rc < 0 ? failures+1 : 0;
        if (rc < 0) poll(NULL,0,1000);
    }
}

static void *pin_start_thread(void *arg)
{
    Start *s = arg;
    const char *name = s->pin.name;
    char message[IO_ERROR], tag[17];
    unsigned char random[8];
    unsigned failures = 0;
    bool begun = false;                                     /* Steam is on its way up */
    if (s->show) {
        char error[IO_ERROR] = "";
        pthread_mutex_lock(&s->m->lock);
        pid_t pid = s->m->compositor;
        pthread_mutex_unlock(&s->m->lock);
        if (pid > 0 && platform_show(s->m,pid,error)) log_line(s->m->ring,"manager","error",error);
    }
    if (random_bytes(random,sizeof(random))) { snprintf(message,sizeof(message),"Could not start %s: %s",name,strerror(errno)); goto failed; }
    for (size_t i = 0; i < sizeof(random); ++i) snprintf(tag+2*i,3,"%02x",random[i]);
    for (int up; (up = session_up(s)) >= 0;) {
        if (!up) { poll(NULL,0,500); continue; }
        int rc = in_guest(s,"wait",tag,"0");
        if (rc == 10) { failures = 0; continue; }
        if (!rc) {
            if (!begun) {
                snprintf(message,sizeof(message),"Starting %s",name);
                pin_say(s,PIN_STARTING,message);
            }
            rc = in_guest(s,"start",tag,begun ? "1" : "0");
            if (rc == 10) {
                if (!begun) {
                    snprintf(message,sizeof(message),"%s starts as soon as Steam is ready",name);
                    pin_say(s,PIN_STARTING,message);
                }
                begun = true;
                failures = 0;
                continue;
            }
            if (!rc) {
                snprintf(message,sizeof(message),"%s started",name);
                pin_say(s,PIN_RUNNING,message);
                if (s->pin.home) pin_watch(s,tag,false);
                goto end;
            }
            if (rc == 6) {
                snprintf(message,sizeof(message),"Steam has been asked to start %s. If Steam wants you to log in, do that first.",name);
                pin_say(s,PIN_STARTING,message);
                pin_watch(s,tag,true);
                goto end;
            }
            if (rc == 3) {
                snprintf(message,sizeof(message),"%s is not installed for the user who is logged in. Remove its tile if you have uninstalled it.",name);
                goto failed;
            }
            if (rc == 4) { snprintf(message,sizeof(message),"%s starts once a desktop is open",name); pin_say(s,PIN_WAITING,message); continue; }
        }
        /* The compositor takes requests a moment after Linux is up. */
        if (rc < 0 && errno == ECANCELED) break;
        if (++failures == 30 || rc > 0) {
            if (rc > 0) snprintf(message,sizeof(message),"%s could not be started (%d)",name,rc);
            else snprintf(message,sizeof(message),"%s could not be started: %s",name,
                errno == ENOENT ? "the installed frontend cannot start programs. Install the latest InnerOS." : strerror(errno));
            goto failed;
        }
        poll(NULL,0,1000);
    }
    /* A newer start has the message to itself; pin_say leaves it alone. */
    snprintf(message,sizeof(message),"%s was not started: Linux has stopped",name);
    if (!newest(s)) goto end;
failed:
    pin_say(s,PIN_FAILED,message);
end:
    free(s);
    return NULL;
}

typedef struct { const char *id; char name[IO_APP_NAME+1]; } Name;
static bool match_name(json_object *cfg, const char *id, void *ctx)
{
    Name *n = ctx;
    if (strcmp(id,n->id)) return false;
    if (string_field(cfg,"name")) snprintf(n->name,sizeof(n->name),"%s",string_field(cfg,"name"));
    return true;
}

static int pin_start(Manager *m, const Pin *pin, bool dashboard, char error[IO_ERROR])
{
    char active[64];
    pthread_mutex_lock(&m->lock);
    bool busy = m->busy;
    const char *operation = m->operation;
    strcpy(active,m->active);
    pthread_mutex_unlock(&m->lock);
    bool same = busy && !operation && !strcmp(active,pin->install);
    if (same) {
        char path[PATH_MAX];
        path_make(path,m->root,"state/%s.json",active);
        json_object *state = json_file(path);
        const char *status = string_field(state,"state");
        bool complete = status && !strcmp(status,"complete");
        json_object_put(state);
        if (!complete) { snprintf(error,IO_ERROR,"InnerOS is busy: %s is being installed",pin->where); return -1; }
    }
    if (busy && !same) {
        Name n = {.id = active};
        snprintf(n.name,sizeof(n.name),"%s",active);
        each_install(m,match_name,&n);
        if (operation) snprintf(error,IO_ERROR,"InnerOS is busy: %s%s%s. Try again when it's done.",operation,*n.name ? " " : "",n.name);
        else snprintf(error,IO_ERROR,"InnerOS is busy: %s is running. Shut it down to start %s.",n.name,pin->name);
        return -1;
    }
    Start *s = malloc(sizeof(*s));
    if (!s) { snprintf(error,IO_ERROR,"Could not start %s",pin->name); return -1; }
    *s = (Start){.m = m, .pin = *pin, .show = same && dashboard};
    if (!same && session_start(m,pin->install,dashboard,error)) { free(s); return -1; }
    pthread_mutex_lock(&m->lock);
    s->run = m->runs;
    pthread_mutex_unlock(&m->lock);
    pthread_mutex_lock(&last.lock);
    s->number = ++last.number;
    last.pin = *pin;
    last.state = PIN_WAITING;
    snprintf(last.message,sizeof(last.message),"%s starts as soon as the desktop is there. If Linux asks you to log in, do that first.",pin->name);
    pthread_mutex_unlock(&last.lock);
    pthread_t thread;
    if (!pthread_create(&thread,NULL,pin_start_thread,s)) { pthread_detach(thread); return 0; }
    snprintf(error,IO_ERROR,"Could not start %s",pin->name);
    pin_say(s,PIN_FAILED,error);
    free(s);
    return -1;
}

/* ---- requests ---- */
static bool unescape(const char *s, char *out, size_t size)
{
    size_t n = 0;
    for (; *s && n+1 < size; ++s) {
        unsigned value = (unsigned char)*s;
        if (*s == '%') {
            char hex[3] = {s[1],s[1] ? s[2] : 0,0};
            if (strspn(hex,"0123456789abcdefABCDEF") != 2 || !(value = (unsigned)strtoul(hex,NULL,16))) return false;
            s += 2;
        }
        out[n++] = (char)value;
    }
    out[n] = 0;
    return !*s;
}

static void pin_change(Manager *m, Http *r, const char *id, const char *title, bool remove)
{
    char error[IO_ERROR] = "", created[10];
    unsigned char *image = NULL;
    size_t size = 0;
    json_object *form = remove ? NULL : pin_form(r,&image,&size);
    if (!remove && !form) { api_error(r,400,"Expected a pin"); return; }
    if (operation_reserve(m,id,title ? "Updating a pinned app of" : "Pinning an app of",error)) {
        json_object_put(form); free(image);
        api_error(r,409,error); return;
    }
    Change c = {0};
    path_make(c.yaml,m->root,"configs/%s.yaml",id);
    c.cfg = install_yaml(c.yaml,m->root,id,error);
    c.pins = field(c.cfg,"pins");
    int rc = -1;
    if (c.cfg && !title) rc = pin_add(m,&c,id,form,image,size,created,error);
    else if (c.cfg) {
        json_object *pin;
        size_t i = 0;
        while ((pin = pin_at(c.cfg,i)) && strcmp(string_field(pin,"title_id"),title)) ++i;
        if (!pin) snprintf(error,IO_ERROR,"There is no such pin any more");
        else rc = remove ? pin_remove(m,&c,id,i,error) : pin_edit(m,&c,id,pin,form,image,size,error);
    }
    json_object_put(c.cfg); json_object_put(form); free(image);
    session_release(m);
    if (rc) { log_line(m->ring,"manager","error",error); api_error(r,409,error); return; }
    if (title) { http_send(r,204,"application/json",NULL,0,NULL); return; }
    json_object *o = json_object_new_object();
    json_object_object_add(o,"title_id",json_object_new_string(created));
    api_json(r,201,o);
}

bool pins_api(Manager *m, Http *r)
{
    const char *p = r->target;
    bool post = !strcmp(r->method,"POST"), get = !strcmp(r->method,"GET");
    char id[64], error[IO_ERROR] = "";
    if (!strncmp(p,"/api/installs/",14)) {
        p += 14;
        size_t n = strcspn(p,"/");
        if (!n || n >= sizeof(id) || p[n] != '/') return false;
        memcpy(id,p,n); id[n] = 0;
        if (!valid_id(id)) return false;
        p += n+1;
        if (post && !strcmp(p,"pins")) { pin_change(m,r,id,NULL,false); return true; }
        if (get && !strcmp(p,"apps")) {
            json_object *apps = apps_list(m,id,error);
            if (apps) api_json(r,200,apps); else api_error(r,409,error);
            return true;
        }
        if (!get || strncmp(p,"icon/",5)) return false;
        char kind[16], app[IO_APP_ID+1];
        p += 5; n = strcspn(p,"/");
        size_t size;
        const char *type;
        char *data = NULL;
        *error = 0;
        if (n < sizeof(kind) && p[n] == '/' && unescape(p+n+1,app,sizeof(app))) {
            memcpy(kind,p,n); kind[n] = 0;
            data = app_icon(m,id,kind,app,&size,&type,error);
        }
        if (data) http_send(r,200,type,data,size,NULL); else api_error(r,*error ? 409 : 404,*error ? error : "No icon");
        free(data);
        return true;
    }
    if (strncmp(p,"/api/pins/",10)) return false;
    p += 10;
    char title[10];
    unsigned number;
    size_t n = strcspn(p,"/");
    if (n != 9 || p[n] != '/') return false;
    memcpy(title,p,n); title[n] = 0;
    p += n+1;
    Pin pin;
    if (!title_number(title,"INOS2",&number) || !pin_find(m,title,&pin)) { api_error(r,404,"This app is no longer pinned"); return true; }
    if (get && !strcmp(p,"icon")) {
        char path[PATH_MAX];
        size_t size;
        pin_icon(m,title,path);
        char *data = read_small(path,TILE_LIMIT,&size);
        if (data) http_send(r,200,"image/png",data,size,NULL); else api_error(r,404,"No icon");
        free(data);
    } else if (post && !strcmp(p,"start")) {
        json_object *args = r->local && r->remaining ? http_json(r) : NULL;
        bool dashboard = json_object_get_boolean(field(args,"dashboard"));
        json_object_put(args);
        if (pin_start(m,&pin,dashboard,error)) api_error(r,409,error);
        else http_send(r,202,"application/json","{}",2,NULL);
    } else if (post && !strcmp(p,"edit")) pin_change(m,r,pin.install,title,false);
    else if (post && !strcmp(p,"delete")) pin_change(m,r,pin.install,title,true);
    else return false;
    return true;
}
