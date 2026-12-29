/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Which programs an installation has, read from its disk: nothing in Linux has to run for it, and nothing is written there. */
#include "apps.h"
#include "ext4.h"
#include "root.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#define DESKTOP_LIMIT (1u << 20)
#define ICON_LIMIT (4u << 20)
#define APPS_MAX 4096
#define USERS_MAX 16
#define PATH_SIZE 1024

/* A striped disk has up to a hundred part files: one reader at a time. */
static pthread_mutex_t reading = PTHREAD_MUTEX_INITIALIZER;

typedef struct {
    RootDisk *disk;
    Ext4 *fs;
    char homes[USERS_MAX][96];
    size_t users;
} System;

static int disk_read(void *ctx, uint64_t at, void *buf, size_t len) { return root_read(ctx,at,buf,len); }

static int add_home(void *ctx, const char *name)
{
    System *s = ctx;
    if (*name != '.' && strcmp(name,"lost+found") && strlen(name) < 64) snprintf(s->homes[s->users++],sizeof(s->homes[0]),"/home/%s",name);
    return s->users == USERS_MAX;
}

static void system_close(System *s)
{
    ext4_close(s->fs); root_close(s->disk);
    pthread_mutex_unlock(&reading);
}

/* ---- OSTree ----
 * An update or a rollback puts the system in another folder, and the second update deletes the one it was installed in. The kernel starts what
 * the bootloader's entries say (bls_select in its core/entry/rootfs.c); this finds the same one. */
typedef struct { Ext4 *fs; char preferred[128], name[256], version[128], link[256]; bool is_preferred; } Entries;

/* The rest of the line that starts with key. */
static bool boot_field(const char *text, const char *key, char *out, size_t size)
{
    size_t k = strlen(key);
    for (const char *s = text; *s; s += strcspn(s,"\n"), s += *s == '\n') {
        s += strspn(s," \t");
        if (strncmp(s,key,k) || (s[k] != ' ' && s[k] != '\t')) continue;
        s += k; s += strspn(s," \t");
        size_t n = strcspn(s,"\n");
        while (n && strchr(" \t\r",s[n-1])) --n;
        if (!n || n >= size) return false;
        memcpy(out,s,n); out[n] = 0;
        return true;
    }
    return false;
}

/* Numbers count as numbers: 10 is newer than 9. */
static int version_cmp(const char *a, const char *b)
{
    static const char digits[] = "0123456789";
    while (*a && *b) {
        size_t n = strspn(a,digits), k = strspn(b,digits);
        if (!n || !k) {
            if (*a != *b) break;
            ++a; ++b;
            continue;
        }
        size_t za = strspn(a,"0"), zb = strspn(b,"0");
        a += za; n -= za; b += zb; k -= zb;
        int order = n != k ? (n > k) - (n < k) : strncmp(a,b,n);
        if (order) return order;
        a += n; b += k;
    }
    return (unsigned char)*a - (unsigned char)*b;
}

static bool entry_matches(const char *name, const char *pattern)
{
    size_t n = strlen(name), head = strcspn(pattern,"*");
    if (strncmp(name,pattern,head)) return false;
    if (!pattern[head]) return n == head;
    const char *tail = pattern+head+1;
    size_t t = strlen(tail);
    return n >= head+t && !strcmp(name+n-t,tail);
}

static int visit_entry(void *ctx, const char *name)
{
    Entries *e = ctx;
    char path[PATH_SIZE], options[1024], version[128], arg[256];
    size_t n = strlen(name);
    if (strncmp(name,"ostree-",7) || n < 12 || strcmp(name+n-5,".conf")) return 0;
    snprintf(path,sizeof(path),"/boot/loader/entries/%s",name);
    char *text = ext4_file(e->fs,path,DESKTOP_LIMIT,NULL);
    bool ok = text && boot_field(text,"options",options,sizeof(options)) && boot_field(text,"version",version,sizeof(version)) && ostree_arg(options,arg);
    free(text);
    if (!ok) return 0;
    bool preferred = *e->preferred && entry_matches(name,e->preferred);
    int newer = preferred-e->is_preferred;
    if (!newer) newer = version_cmp(version,e->version);
    if (!newer) newer = version_cmp(e->name,name);
    if (*e->link && newer <= 0) return 0;
    e->is_preferred = preferred;
    strcpy(e->name,name); strcpy(e->version,version); strcpy(e->link,arg+7);
    return 0;
}

static int ostree_root(Ext4 *fs)
{
    Entries e = {.fs = fs};
    char var[300];
    char *conf = ext4_file(fs,"/boot/loader/loader.conf",DESKTOP_LIMIT,NULL);
    if (conf) boot_field(conf,"default",e.preferred,sizeof(e.preferred));
    free(conf);
    if (ext4_list(fs,"/boot/loader/entries",visit_entry,&e) < 0) return -1;
    if (!*e.link) { errno = ENOENT; return -1; }
    /* The link leads to .../deploy/OS/deploy/COMMIT.N; all of an OS's deployments share .../deploy/OS/var. */
    snprintf(var,sizeof(var),"%s/../../var",e.link);
    return ext4_root(fs,e.link,var);
}

static int system_open(System *s, Manager *m, const char *id, char error[IO_ERROR])
{
    char path[PATH_MAX];
    *s = (System){0};
    pthread_mutex_lock(&reading);
    path_make(path,m->root,"configs/%s.yaml",id);
    json_object *cfg = install_yaml(path,m->root,id,error);
    path_make(path,m->root,"state/%s.json",id);
    json_object *state = json_file(path), *storage = field(cfg,"storage");
    const char *status = string_field(state,"state");
    int rc = -1;
    if (!cfg) goto end;
    if (!status || strcmp(status,"complete")) { snprintf(error,IO_ERROR,"The installation is not complete"); goto end; }
    uint64_t size = (uint64_t)json_object_get_int64(field(storage,"disk_gib"))*IO_GIB;
    if (json_object_get_int(field(field(cfg,"boot"),"root_part"))) errno = ENOTSUP;
    else if ((s->disk = root_open(string_field(storage,"dir"),field(storage,IO_ROOT_SETS),size,false)) &&
             (s->fs = ext4_open(disk_read,s->disk,size)) &&
             (!ostree_boot(field(state,"boot")) || !ostree_root(s->fs))) rc = 0;
    if (rc) snprintf(error,IO_ERROR,"Could not read the installation's disk: %s",strerror(errno));
    else {
        strcpy(s->homes[s->users++],"/root");
        ext4_list(s->fs,"/home",add_home,s);
    }
end:
    json_object_put(cfg); json_object_put(state);
    if (rc) system_close(s);
    return rc;
}

static const char *const system_apps[] = {"/var/lib/flatpak/exports/share/applications","/usr/local/share/applications",
    "/usr/share/applications","/var/lib/snapd/desktop/applications"};
static const char *const user_apps[] = {".local/share/applications",".local/share/flatpak/exports/share/applications"};
#define COUNT(a) (sizeof(a)/sizeof(*(a)))

bool app_valid(const char *kind, const char *app)
{
    if (!kind || !app || !*app) return false;
    size_t n = strlen(app);
    if (!strcmp(kind,"steam") || !strcmp(kind,"steam-flatpak")) return n <= 20 && strspn(app,"0123456789") == n;
    if (strcmp(kind,"desktop") || n > IO_APP_ID || n < 9 || strcmp(app+n-8,".desktop") || *app == '/') return false;
    for (const char *s = app; *s; ++s) {
        if ((unsigned char)*s < 32 || *s == 127) return false;
        if ((s == app || s[-1] == '/') && (*s == '.' || *s == '/')) return false;
    }
    return true;
}

/* The value of a key in the file's [Desktop Entry] group, with the escapes undone. */
static char *entry_value(const char *text, const char *key)
{
    size_t k = strlen(key);
    bool in = false;
    for (const char *s = text; *s; s += strcspn(s,"\n"), s += *s == '\n') {
        size_t n = strcspn(s,"\r\n");
        if (*s == '[') { in = n == 15 && !strncmp(s,"[Desktop Entry]",n); continue; }
        if (!in || n <= k || strncmp(s,key,k)) continue;
        const char *v = s+k, *end = s+n;
        v += strspn(v," \t");
        if (*v != '=') continue;
        ++v; v += strspn(v," \t");
        char *out = malloc((size_t)(end-v)+1), *o = out;
        if (!out) return NULL;
        for (; v < end; ++v) {
            if (*v != '\\' || v+1 == end) { *o++ = *v; continue; }
            ++v;
            *o++ = *v == 's' || *v == 'n' || *v == 't' || *v == 'r' ? ' ' : *v;
        }
        *o = 0;
        return out;
    }
    return NULL;
}

static bool entry_true(const char *text, const char *key)
{
    char *v = entry_value(text,key);
    bool yes = v && !strcmp(v,"true");
    free(v);
    return yes;
}

/* A name as the page and the tile show it: UTF-8 without control characters, cut at a whole character. NULL if nothing is left. */
static json_object *shown_name(const char *s)
{
    char out[IO_APP_NAME+1];
    size_t n = 0;
    while (*s) {
        unsigned char c = (unsigned char)*s;
        size_t len = c < 0x80 ? 1 : c >= 0xc2 && c < 0xe0 ? 2 : c >= 0xe0 && c < 0xf0 ? 3 : c >= 0xf0 && c < 0xf5 ? 4 : 0;
        for (size_t i = 1; i < len; ++i) if (((unsigned char)s[i] & 0xc0) != 0x80) len = 0;
        if (!len) { ++s; continue; }
        if (n+len > IO_APP_NAME) break;
        if (c >= 32 && c != 127 && (n || c != ' ')) { memcpy(out+n,s,len); n += len; }
        s += len;
    }
    while (n && out[n-1] == ' ') --n;
    return n ? json_object_new_string_len(out,(int)n) : NULL;
}

typedef struct {
    System *s;
    json_object *out, *seen;
    const char *base;               /* the applications folder that is being read */
    char below[IO_APP_ID+2];        /* the folder in it, with a slash at the end */
    unsigned depth;
} List;

static bool new_app(List *l, const char *kind, const char *app)
{
    char key[IO_APP_ID+32];
    snprintf(key,sizeof(key),"%s %s",kind,app);
    if (json_object_object_get_ex(l->seen,key,NULL)) return false;
    json_object_object_add(l->seen,key,NULL);
    return true;
}

static void add_app(List *l, const char *kind, const char *app, json_object *name, const char *source, bool icon)
{
    json_object *o = json_object_new_object();
    json_object_object_add(o,"kind",json_object_new_string(kind));
    json_object_object_add(o,"app",json_object_new_string(app));
    json_object_object_add(o,"name",name);
    json_object_object_add(o,"source",json_object_new_string(source));
    json_object_object_add(o,"icon",json_object_new_boolean(icon));
    json_object_array_add(l->out,o);
}

static int visit_app(void *ctx, const char *name)
{
    List *l = ctx;
    char app[IO_APP_ID+1], path[PATH_SIZE];
    size_t n = strlen(name), below = strlen(l->below);
    if (json_object_array_length(l->out) >= APPS_MAX) return 1;
    if (*name == '.' || below+n > IO_APP_ID) return 0;
    snprintf(app,sizeof(app),"%s%s",l->below,name);
    if (snprintf(path,sizeof(path),"%s/%s",l->base,app) >= (int)sizeof(path)) return 0;
    if (!app_valid("desktop",app)) {
        Ext4Node node;
        /* Wine keeps its menu in folders. */
        if (l->depth == 6 || below+n+1 > IO_APP_ID || ext4_find(l->s->fs,path,&node) || !ext4_is_dir(&node)) return 0;
        snprintf(l->below,sizeof(l->below),"%s/",app);
        ++l->depth;
        ext4_list(l->s->fs,path,visit_app,l);
        --l->depth;
        l->below[below] = 0;
        return 0;
    }
    char *text = ext4_file(l->s->fs,path,DESKTOP_LIMIT,NULL);
    /* An entry in a folder that comes first hides the later one with its name, also when it only says "hidden". */
    if (text && new_app(l,"desktop",app)) {
        char *type = entry_value(text,"Type"), *title = entry_value(text,"Name"), *icon = entry_value(text,"Icon"), *exec = entry_value(text,"Exec");
        json_object *shown = title ? shown_name(title) : NULL;
        if (type && !strcmp(type,"Application") && shown && (exec || entry_true(text,"DBusActivatable")) &&
            !entry_true(text,"NoDisplay") && !entry_true(text,"Hidden"))
            add_app(l,"desktop",app,shown,strstr(l->base,"/flatpak/") ? "Flatpak" : strstr(l->base,"/snapd/") ? "Snap" : "Linux",icon && *icon);
        else json_object_put(shown);
        free(type); free(title); free(icon); free(exec);
    }
    free(text);
    return 0;
}

/* ---- Steam ---- */
static const struct { const char *dir, *kind; } steam_dirs[] = {
    {".local/share/Steam","steam"}, {".steam/debian-installation","steam"}, {"snap/steam/common/.local/share/Steam","steam"},
    {".var/app/com.valvesoftware.Steam/.local/share/Steam","steam-flatpak"}, {".var/app/com.valvesoftware.Steam/data/Steam","steam-flatpak"}};

/* The string after a key in Valve's text format, from *at on; *at moves behind it. */
static char *vdf_value(const char **at, const char *key)
{
    char quoted[32];
    snprintf(quoted,sizeof(quoted),"\"%s\"",key);
    const char *s = strstr(*at,quoted);
    if (!s) return NULL;
    s += strlen(quoted); s += strspn(s," \t");
    *at = s;
    if (*s++ != '"') return NULL;
    char *out = malloc(strcspn(s,"\n")+1), *o = out;
    if (!out) return NULL;
    for (; *s && *s != '"' && *s != '\n'; ++s) *o++ = *s == '\\' && s[1] && s[1] != '\n' ? *++s : *s;
    *o = 0; *at = s;
    return out;
}

typedef struct { List *l; const char *steamapps, *kind; } Library;

static int visit_game(void *ctx, const char *name)
{
    static const char *const tools[] = {"Proton ","Steam Linux Runtime","Steamworks Common","Steamworks Shared"};
    Library *lib = ctx;
    char app[24], path[PATH_SIZE];
    size_t n = strspn(name+(strncmp(name,"appmanifest_",12) ? 0 : 12),"0123456789");
    if (strncmp(name,"appmanifest_",12) || !n || n > 20 || strcmp(name+12+n,".acf") ||
        snprintf(path,sizeof(path),"%s/%s",lib->steamapps,name) >= (int)sizeof(path)) return 0;
    memcpy(app,name+12,n); app[n] = 0;
    char *text = ext4_file(lib->l->s->fs,path,DESKTOP_LIMIT,NULL);
    const char *at = text;
    char *title = text ? vdf_value(&at,"name") : NULL;
    for (size_t i = 0; title && i < COUNT(tools); ++i)
        if (!strncmp(title,tools[i],strlen(tools[i]))) { free(title); title = NULL; }
    json_object *shown = title ? shown_name(title) : NULL;
    if (shown && new_app(lib->l,lib->kind,app)) add_app(lib->l,lib->kind,app,shown,"Steam",true);
    else json_object_put(shown);
    free(title); free(text);
    return 0;
}

static void steam_games(List *l, const char *home)
{
    char root[PATH_SIZE], path[PATH_SIZE+64];
    for (size_t i = 0; i < COUNT(steam_dirs); ++i) {
        snprintf(root,sizeof(root),"%s/%s",home,steam_dirs[i].dir);
        snprintf(path,sizeof(path),"%s/steamapps",root);
        Library lib = {l,path,steam_dirs[i].kind};
        if (ext4_list(l->s->fs,path,visit_game,&lib) < 0) continue;
        snprintf(path,sizeof(path),"%s/steamapps/libraryfolders.vdf",root);
        char *text = ext4_file(l->s->fs,path,DESKTOP_LIMIT,NULL), *folder;
        for (const char *at = text; at && (folder = vdf_value(&at,"path"));) {
            /* A library on another drive isn't on this disk. */
            if (*folder == '/' && strcmp(folder,root) && strlen(folder) < PATH_SIZE) {
                snprintf(path,sizeof(path),"%s/steamapps",folder);
                ext4_list(l->s->fs,path,visit_game,&lib);
            }
            free(folder);
        }
        free(text);
    }
}

static int by_name(const void *a, const void *b)
{
    return strcasecmp(string_field(*(json_object *const *)a,"name"),string_field(*(json_object *const *)b,"name"));
}

json_object *apps_list(Manager *m, const char *id, char error[IO_ERROR])
{
    System s;
    char path[PATH_SIZE];
    if (system_open(&s,m,id,error)) return NULL;
    List l = {.s = &s, .out = json_object_new_array(), .seen = json_object_new_object()};
    for (size_t u = 0; u < s.users; ++u) for (size_t i = 0; i < COUNT(user_apps); ++i) {
        snprintf(path,sizeof(path),"%s/%s",s.homes[u],user_apps[i]);
        l.base = path;
        ext4_list(s.fs,path,visit_app,&l);
    }
    for (size_t i = 0; i < COUNT(system_apps); ++i) { l.base = system_apps[i]; ext4_list(s.fs,l.base,visit_app,&l); }
    for (size_t u = 0; u < s.users; ++u) steam_games(&l,s.homes[u]);
    system_close(&s);
    json_object_put(l.seen);
    json_object_array_sort(l.out,by_name);
    return l.out;
}

/* ---- icons ---- */
static const char *picture_type(const char *data, size_t n)
{
    if (n > 24 && !memcmp(data,"\x89PNG\r\n\x1a\n",8)) return "image/png";
    if (n > 3 && !memcmp(data,"\xff\xd8\xff",3)) return "image/jpeg";
    return strstr(data,"<svg") ? "image/svg+xml" : NULL;
}

static char *picture(System *s, const char *path, size_t *size, const char **type)
{
    char *data = ext4_file(s->fs,path,ICON_LIMIT,size);
    if (data && !(*type = picture_type(data,*size))) { free(data); data = NULL; }
    return data;
}

/* The biggest version first; the pictures of these sizes are where the themes that desktops install keep them. */
static char *themed_icon(System *s, const char *share, const char *name, size_t *size, const char **type)
{
    static const char *const places[] = {"hicolor/scalable/apps","hicolor/512x512/apps","hicolor/1024x1024/apps","hicolor/256x256/apps",
        "Yaru/256x256@2x/apps","Yaru/256x256/apps","Papirus/64x64/apps","hicolor/192x192/apps","hicolor/128x128/apps","hicolor/96x96/apps",
        "Adwaita/scalable/apps","breeze/apps/64","breeze/apps/48","Adwaita/512x512/apps","Adwaita/256x256/apps","hicolor/72x72/apps",
        "hicolor/64x64/apps","hicolor/48x48/apps","breeze/preferences/32","breeze/categories/32","breeze/devices/64","breeze/places/64",
        "Yaru/48x48/apps","Adwaita/symbolic/apps","hicolor/36x36/apps","hicolor/32x32/apps"};
    static const char *const endings[] = {"svg","png"};
    char path[PATH_SIZE];
    for (size_t i = 0; i < COUNT(places); ++i) {
        Ext4Node dir;
        if (snprintf(path,sizeof(path),"%s/icons/%s",share,places[i]) >= (int)sizeof(path) || ext4_find(s->fs,path,&dir)) continue;
        for (size_t e = 0; e < COUNT(endings); ++e) {
            if (snprintf(path,sizeof(path),"%s/icons/%s/%s.%s",share,places[i],name,endings[e]) >= (int)sizeof(path)) continue;
            char *data = picture(s,path,size,type);
            if (data) return data;
        }
    }
    return NULL;
}

static char *desktop_icon(System *s, const char *app, size_t *size, const char **type)
{
    char path[PATH_SIZE], *text = NULL;
    for (size_t u = 0; u < s->users && !text; ++u) for (size_t i = 0; i < COUNT(user_apps) && !text; ++i) {
        snprintf(path,sizeof(path),"%s/%s/%s",s->homes[u],user_apps[i],app);
        text = ext4_file(s->fs,path,DESKTOP_LIMIT,NULL);
    }
    for (size_t i = 0; i < COUNT(system_apps) && !text; ++i) {
        snprintf(path,sizeof(path),"%s/%s",system_apps[i],app);
        text = ext4_file(s->fs,path,DESKTOP_LIMIT,NULL);
    }
    char *name = text ? entry_value(text,"Icon") : NULL, *data = NULL;
    free(text);
    if (!name) return NULL;
    size_t n = strlen(name);
    if (*name == '/') data = picture(s,name,size,type);
    else if (n && !strchr(name,'/')) {
        /* Some entries name the file, against the rules. */
        if (n > 4 && (!strcmp(name+n-4,".png") || !strcmp(name+n-4,".svg"))) name[n-4] = 0;
        char share[128];
        for (size_t u = 0; u < s->users && !data; ++u) for (size_t i = 0; i < COUNT(user_apps) && !data; ++i) {
            snprintf(share,sizeof(share),"%s/%.*s",s->homes[u],(int)(strrchr(user_apps[i],'/')-user_apps[i]),user_apps[i]);
            data = themed_icon(s,share,name,size,type);
        }
        for (size_t i = 0; i < COUNT(system_apps) && !data; ++i) {
            snprintf(share,sizeof(share),"%.*s",(int)(strrchr(system_apps[i],'/')-system_apps[i]),system_apps[i]);
            data = themed_icon(s,share,name,size,type);
        }
        static const char *const endings[] = {"svg","png"};
        for (size_t e = 0; e < COUNT(endings) && !data; ++e) {
            snprintf(path,sizeof(path),"/usr/share/pixmaps/%s.%s",name,endings[e]);
            data = picture(s,path,size,type);
        }
    }
    free(name);
    return data;
}

/* The cover art Steam has downloaded: in newer versions in folders with names of their own below the game's. */
typedef struct { System *s; const char *dir; char *data; size_t *size; const char **type; } Art;
static const char *const covers[] = {"library_600x900.jpg","library_600x900_2x.jpg","library_capsule.jpg","header.jpg","library_header.jpg"};

static bool cover(Art *a, const char *dir)
{
    char path[PATH_SIZE+320];
    for (size_t i = 0; i < COUNT(covers) && !a->data; ++i) {
        snprintf(path,sizeof(path),"%s/%s",dir,covers[i]);
        a->data = picture(a->s,path,a->size,a->type);
    }
    return a->data != NULL;
}

static int visit_art(void *ctx, const char *name)
{
    Art *a = ctx;
    char dir[PATH_SIZE+260];
    if (strchr(name,'.')) return 0;
    snprintf(dir,sizeof(dir),"%s/%s",a->dir,name);
    return cover(a,dir);
}

static char *steam_icon(System *s, const char *kind, const char *app, size_t *size, const char **type)
{
    char dir[PATH_SIZE], path[PATH_SIZE+64];
    for (size_t u = 0; u < s->users; ++u) for (size_t i = 0; i < COUNT(steam_dirs); ++i) {
        if (strcmp(steam_dirs[i].kind,kind)) continue;
        snprintf(dir,sizeof(dir),"%s/%s/appcache/librarycache/%s",s->homes[u],steam_dirs[i].dir,app);
        Art a = {s,dir,NULL,size,type};
        if (cover(&a,dir)) return a.data;
        ext4_list(s->fs,dir,visit_art,&a);
        if (a.data) return a.data;
        snprintf(path,sizeof(path),"%s_library_600x900.jpg",dir);
        if ((a.data = picture(s,path,size,type))) return a.data;
    }
    return NULL;
}

char *app_icon(Manager *m, const char *id, const char *kind, const char *app, size_t *size, const char **type, char error[IO_ERROR])
{
    System s;
    *error = 0;
    if (!app_valid(kind,app) || system_open(&s,m,id,error)) return NULL;
    char *data = !strcmp(kind,"desktop") ? desktop_icon(&s,app,size,type) : steam_icon(&s,kind,app,size,type);
    system_close(&s);
    return data;
}
