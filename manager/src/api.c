/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "installs.h"
#include "usb.h"
#include "apps.h"
#include "debug_marks.h"
#include <dirent.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

static json_object *list(Manager *m)
{
    char path[PATH_MAX];
    path_make(path,m->root,"configs");
    DIR *dir = opendir(path);
    json_object *a = json_object_new_array();
    if (!dir) return a;
    for (struct dirent *e; (e = readdir(dir));) {
        size_t n = strlen(e->d_name);
        if (n <= 5 || n >= 69 || strcmp(e->d_name+n-5,".yaml")) continue;
        char id[64], error[IO_ERROR];
        memcpy(id,e->d_name,n-5); id[n-5] = 0;
        if (!valid_id(id)) continue;
        path_make(path,m->root,"configs/%s.yaml",id);
        json_object *o = install_yaml(path,m->root,id,error);
        if (!o) {
            o = json_object_new_object();
            json_object_object_add(o,"id",json_object_new_string(id));
            json_object_object_add(o,"error",json_object_new_string(error));
        }
        path_make(path,m->root,"state/%s.json",id);
        json_object_object_add(o,"status",json_file(path));
        json_object_array_add(a,o);
    }
    closedir(dir);
    return a;
}

static void settings(Manager *m, Http *r, const char *action)
{
    char path[PATH_MAX];
    path_make(path,m->root,"manager.yaml");
    if (!strcmp(action,"GET")) {
        pthread_mutex_lock(&m->lock);
        char error[IO_ERROR];
        json_object *o = yaml_parse(path,error);
        if (o) {
            json_object_object_add(o,"swap_gib",json_object_new_int64(m->cfg.swap_gib));
            json_object_object_add(o,"cpus",json_object_new_string(m->cfg.all_cpus ? "all" : "game"));
            json_object_object_add(o,"zswap",json_object_new_boolean(m->cfg.zswap));
            json_object_object_add(o,"mesa_cache",json_object_new_string(m->cfg.mesa_cache));
            json_object *usb = json_object_new_object();
            json_object_object_add(usb,"enabled",json_object_new_boolean(m->cfg.usb_enabled));
            json_object_object_add(o,"usb",usb);
            json_object *pf = json_object_new_object();
            for (unsigned i = 0; i < IO_PF_COUNT; ++i)
                json_object_object_add(pf,io_pf_names[i],json_object_new_boolean(!!(m->cfg.profiling & (1U << i))));
            json_object_object_add(pf,"targets",json_object_new_string(m->cfg.pf_targets));
            json_object_object_add(o,"profiling",pf);
            json_object_object_add(o,"can_rotate_token",json_object_new_boolean(r->local));
            json_object_object_add(o,"token",json_object_new_string(m->token));
            int autoload = platform_autoload(-1);
            json_object_object_add(o,"autoload_available",json_object_new_boolean(autoload>=0));
            json_object_object_add(o,"autoload",json_object_new_boolean(autoload>0));
        }
        pthread_mutex_unlock(&m->lock);
        if (!o) api_error(r,500,error);
        else api_json(r,200,o);
        return;
    }
    if (!strcmp(action,"autoload")) {
        json_object *o = http_json(r);
        json_object *enable = field(o,"enable");
        if (!json_object_is_type(enable,json_type_boolean)) {
            json_object_put(o); api_error(r,400,"Expected autoload choice"); return;
        }
        pthread_mutex_lock(&m->lock);
        Settings cfg = m->cfg;
        cfg.autoload_offered = true;
        int rc = platform_autoload(json_object_get_boolean(enable)) < 0 || settings_save(path,&cfg);
        if (!rc) m->cfg.autoload_offered = true;
        pthread_mutex_unlock(&m->lock);
        json_object_put(o);
        if (rc) api_error(r,409,"Could not update Payload Manager autoload");
        else http_send(r,204,"application/json",NULL,0,NULL);
        return;
    }
    if (!strcmp(action,"rotate")) {
        pthread_mutex_lock(&m->lock);
        int rc = token_rotate(m);
        char token[IO_TOKEN+1]; strcpy(token,m->token);
        pthread_mutex_unlock(&m->lock);
        if (rc) { api_error(r,500,"Could not replace access code"); return; }
        char body[100];
        snprintf(body,sizeof(body),"{\"token\":\"%s\"}",token);
        http_send(r,200,"application/json",body,strlen(body),NULL); return;
    }
    if (!strcmp(action,"swap")) {
        json_object *o = http_json(r), *v = field(o,"swap_gib");
        int64_t gib = json_object_get_int64(v);
        bool valid = json_object_is_type(v,json_type_int) && gib >= 0 && (uint64_t)gib <= IO_MAX_SWAP_GIB;
        json_object_put(o);
        if (!valid) { api_error(r,400,"Enter a non-negative whole number of GiB for swap"); return; }
        char error[IO_ERROR];
        if (swap_resize(m,path,(uint64_t)gib,error)) api_error(r,409,error);
        else http_send(r,204,"application/json",NULL,0,NULL);
        return;
    }
    json_object *o = http_json(r);
    if (!o) { api_error(r,400,"Expected settings object"); return; }
    const char *bind = string_field(o,"bind");
    json_object *collector = field(o,"wait_for_pc_collector");
    if (!bind || (strcmp(bind,"127.0.0.1") && strcmp(bind,"0.0.0.0")) || !json_object_is_type(collector,json_type_boolean)) {
        api_error(r,400,"Invalid settings"); json_object_put(o); return;
    }
    json_object *mode;
    bool set_cpus = json_object_object_get_ex(o,"cpus",&mode);
    const char *cpus = string_field(o,"cpus");
    json_object *zswap_value;
    bool set_zswap = json_object_object_get_ex(o,"zswap",&zswap_value);
    if (set_zswap && !json_object_is_type(zswap_value,json_type_boolean)) {
        api_error(r,400,"zswap must be true or false"); json_object_put(o); return;
    }
    json_object *usb, *usb_enabled = NULL;
    if (json_object_object_get_ex(o,"usb",&usb)) {
        usb_enabled = field(usb,"enabled");
        if (!json_object_is_type(usb_enabled,json_type_boolean) || json_object_object_length(usb) != 1) {
            api_error(r,400,"usb.enabled must be true or false"); json_object_put(o); return;
        }
    }
    bool all_cpus = cpus && !strcmp(cpus,"all");
    if (set_cpus && !all_cpus && (!cpus || strcmp(cpus,"game"))) {
        api_error(r,400,"CPU mode must be game or all"); json_object_put(o); return;
    }
    json_object *cache_value;
    bool set_mesa_cache = json_object_object_get_ex(o,"mesa_cache",&cache_value);
    const char *cache = set_mesa_cache ? mesa_cache_name(cache_value) : NULL;
    if (set_mesa_cache && !cache) {
        api_error(r,400,"Shader cache folder must be 1–64 letters, digits, dots, underscores or hyphens, excluding . and ..");
        json_object_put(o); return;
    }
    json_object *rg, *rp;
    bool set_rg = json_object_object_get_ex(o,"reserve_gib",&rg), set_rp = json_object_object_get_ex(o,"reserve_percent",&rp);
    if ((set_rg && (!json_object_is_type(rg,json_type_int) || json_object_get_int64(rg) < 0 ||
            (uint64_t)json_object_get_int64(rg) > IO_MAX_SWAP_GIB)) ||
        (set_rp && (!json_object_is_type(rp,json_type_int) || json_object_get_int64(rp) < 0 || json_object_get_int64(rp) > 100))) {
        api_error(r,400,"Free-space reserve must be 0-100 percent and a non-negative whole number of GiB");
        json_object_put(o); return;
    }
    json_object *pf;
    bool set_pf = json_object_object_get_ex(o,"profiling",&pf);
    if (set_pf && !json_object_is_type(pf,json_type_object)) {
        api_error(r,400,"Profiling settings must be an object"); json_object_put(o); return;
    }
    for (unsigned i = 0; set_pf && i < IO_PF_COUNT; ++i) {
        json_object *v;
        if (json_object_object_get_ex(pf,io_pf_names[i],&v) && !json_object_is_type(v,json_type_boolean)) {
            api_error(r,400,"Profiling settings must be booleans"); json_object_put(o); return;
        }
    }
    if (set_pf) {
        json_object_object_foreach(pf, key, value) {
            (void)value;
            bool known = !strcmp(key,"targets");
            for (unsigned i = 0; i < IO_PF_COUNT; ++i)
                if (!strcmp(key,io_pf_names[i])) known = true;
            if (!known) {
                api_error(r,400,"Unknown profiling setting"); json_object_put(o); return;
            }
        }
    }
    json_object *targets_value;
    const char *targets = NULL;
    if (set_pf && json_object_object_get_ex(pf,"targets",&targets_value)) {
        targets = json_object_is_type(targets_value,json_type_string) ? json_object_get_string(targets_value) : NULL;
        if (!targets || strlen(targets) != (size_t)json_object_get_string_len(targets_value) || !pf_targets_valid(targets)) {
            api_error(r,400,"Profiling targets must be comma-separated process names of 1–63 letters, digits, dots, underscores or hyphens, 255 characters in total");
            json_object_put(o); return;
        }
    }
    pthread_mutex_lock(&m->lock);
    Settings cfg = m->cfg;
    strcpy(cfg.bind,bind);
    cfg.wait_for_pc_collector = json_object_get_boolean(collector);
    if (set_cpus) cfg.all_cpus = all_cpus;
    if (set_zswap) cfg.zswap = json_object_get_boolean(zswap_value);
    if (usb_enabled) cfg.usb_enabled = json_object_get_boolean(usb_enabled);
    if (cache) strcpy(cfg.mesa_cache,cache);
    if (set_rg) cfg.reserve_gib = (uint64_t)json_object_get_int64(rg);
    if (set_rp) cfg.reserve_percent = (uint64_t)json_object_get_int64(rp);
    if (set_pf) for (unsigned i = 0; i < IO_PF_COUNT; ++i) {
        json_object *v;
        if (json_object_object_get_ex(pf,io_pf_names[i],&v)) {
            if (json_object_get_boolean(v)) cfg.profiling |= 1U << i;
            else cfg.profiling &= ~(1U << i);
        }
    }
    if (targets) strcpy(cfg.pf_targets,targets);
    int rc = settings_save(path,&cfg);
    if (!rc) {
        strcpy(m->cfg.bind,cfg.bind);
        if (m->cfg.wait_for_pc_collector != cfg.wait_for_pc_collector) {
            m->cfg.wait_for_pc_collector = cfg.wait_for_pc_collector;
            pthread_cond_broadcast(&m->changed);
        }
        m->cfg.all_cpus = cfg.all_cpus;
        m->cfg.zswap = cfg.zswap;
        m->cfg.usb_enabled = cfg.usb_enabled;
        if (cache) strcpy(m->cfg.mesa_cache,cfg.mesa_cache);
        m->cfg.reserve_gib = cfg.reserve_gib; m->cfg.reserve_percent = cfg.reserve_percent;
        volume_reserve_set(cfg.reserve_gib,cfg.reserve_percent);
        m->cfg.profiling = cfg.profiling;
        strcpy(m->cfg.pf_targets,cfg.pf_targets);
    }
    pthread_mutex_unlock(&m->lock);
    json_object_put(o);
    usb_wake();
    if (rc) api_error(r,500,"Could not save settings");
    else http_send(r,204,"application/json",NULL,0,NULL);
}

void api_dispatch(Manager *m, Http *r)
{
    const char *p = r->target;
    bool get = !strcmp(r->method,"GET"), post = !strcmp(r->method,"POST");
    if (get && !strcmp(p,"/api/installs")) { api_json(r,200,list(m)); return; }
    if ((get || post) && !strcmp(p,"/api/settings")) { settings(m,r,get ? "GET" : "save"); return; }
    if (post && !strcmp(p,"/api/settings/token")) { settings(m,r,"rotate"); return; }
    if (post && !strcmp(p,"/api/settings/autoload")) { settings(m,r,"autoload"); return; }
    if (post && !strcmp(p,"/api/settings/swap")) { settings(m,r,"swap"); return; }
    if (post && !strcmp(p,"/api/settings/diagnostics")) { export_diagnostics(m,r); return; }
    if (get && !strcmp(p,"/api/debug-marks")) { debug_marks_api(m,r); return; }
    char error[IO_ERROR];
    if (post && !strncmp(p,"/api/run/",9)) {
        json_object *args = r->local && r->remaining ? http_json(r) : NULL;
        json_object *tile = field(args,"dashboard");
        bool dashboard = json_object_is_type(tile,json_type_boolean) && json_object_get_boolean(tile);
        json_object_put(args);
        if (session_start(m,p+9,dashboard,error)) api_error(r,409,error);
        else http_send(r,202,"application/json","{}",2,NULL);
        return;
    }
    if (post && (!strcmp(p,"/api/shutdown") || !strcmp(p,"/api/force") || !strcmp(p,"/api/kill"))) {
        if (session_signal(m,p+5,error)) api_error(r,409,error);
        else http_send(r,202,"application/json","{}",2,NULL);
        return;
    }
    if (post && !strcmp(p,"/api/open")) {
        if (platform_open(m)) api_error(r,409,"Could not open the manager's page");
        else http_send(r,202,"application/json","{}",2,NULL);
        return;
    }
    if (get && !strcmp(p,"/api/status")) {
        pthread_mutex_lock(&m->lock);
        json_object *o = json_object_new_object();
        json_object_object_add(o,"version",json_object_new_string(INNEROS_LAUNCHER_VERSION));
        json_object_object_add(o,"busy",json_object_new_boolean(m->busy));
        json_object_object_add(o,"swap_gib",json_object_new_int64(m->cfg.swap_gib));
        json_object_object_add(o,"stripe_ok",json_object_new_boolean(m->stripe_ok));
        json_object_object_add(o,"stripe2_ok",json_object_new_boolean(m->stripe2_ok));
        json_object_object_add(o,"active",json_object_new_string(m->active));
        json_object_object_add(o,"pid",json_object_new_int(m->compositor));
        static const char *const phases[] = {"idle","linux","frontend","ready"};
        json_object_object_add(o,"phase",json_object_new_string(phases[m->phase]));
        json_object_object_add(o,"message",json_object_new_string(m->message));
        if (m->operation) {
            json_object *op = json_object_new_object();
            json_object_object_add(op,"label",json_object_new_string(m->operation));
            if (m->storage_step) {
                json_object_object_add(op,"step",json_object_new_string(m->storage_step));
                json_object_object_add(op,"done_bytes",json_object_new_int64(m->storage_done));
                json_object_object_add(op,"total_bytes",json_object_new_int64(m->storage_total));
            }
            json_object_object_add(o,"operation",op);
        }
        pthread_mutex_unlock(&m->lock);
        json_object *pin = pin_status();
        if (pin) json_object_object_add(o,"pin",pin);
        api_json(r,200,o); return;
    }
    if (usb_api(m,r) || pins_api(m,r) || install_api(m,r)) return;
    api_error(r,404,"No such API endpoint");
}
