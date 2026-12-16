/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "installs.h"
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
            json_object_object_add(o,"mesa_cache",json_object_new_string(m->cfg.mesa_cache));
            json_object_object_add(o,"failed_unit_diag",json_object_new_boolean(m->cfg.failed_unit_diag));
            json_object *pf = json_object_new_object();
            for (unsigned i = 0; i < IO_PF_COUNT; ++i)
                json_object_object_add(pf,io_pf_names[i],json_object_new_boolean(!!(m->cfg.profiling & (1U << i))));
            json_object_object_add(pf,"targets",json_object_new_string(m->cfg.pf_targets));
            json_object_object_add(o,"profiling",pf);
            json_object *disk = json_object_new_object();
            json_object_object_add(disk,"bfs_batch",json_object_new_boolean(m->cfg.bfs_batch));
            json_object_object_add(disk,"bfs_batch_supported",json_object_new_boolean(m->batch_ok));
            json_object_object_add(disk,"prealloc",json_object_new_boolean(m->cfg.prealloc));
            json_object_object_add(disk,"prealloc_supported",json_object_new_boolean(m->prealloc_priv && m->written_ok));   /* privilege probe passed and core + frontend declare disk_written_v1 */
            json_object *panic_o = json_object_new_object();
            json_object_object_add(panic_o,"mode",json_object_new_string(io_panic_modes[m->cfg.panic_mode]));
            json_object_object_add(panic_o,"test",json_object_new_boolean(m->cfg.panic_test));
            json_object_object_add(panic_o,"synth",json_object_new_boolean(m->cfg.panic_test && m->cfg.panic_synth));
            json_object_object_add(panic_o,"panic",json_object_new_boolean(m->cfg.panic_test && m->cfg.panic_panic));
            json_object_object_add(o,"panic",panic_o);
            json_object_object_add(o,"disk",disk);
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
    json_object *disk, *batch = NULL, *pre = NULL;
    bool set_disk = json_object_object_get_ex(o,"disk",&disk), set_batch = false, set_pre = false;
    if (set_disk) {
        bool valid = json_object_is_type(disk,json_type_object) && json_object_object_length(disk) > 0;
        set_batch = valid && json_object_object_get_ex(disk,"bfs_batch",&batch);
        set_pre = valid && json_object_object_get_ex(disk,"prealloc",&pre);
        valid = valid && (int)set_batch + (int)set_pre == json_object_object_length(disk) &&
            (!set_batch || json_object_is_type(batch,json_type_boolean)) && (!set_pre || json_object_is_type(pre,json_type_boolean));
        if (!valid) { api_error(r,400,"Disk settings must be an object with boolean bfs_batch and/or prealloc"); json_object_put(o); return; }
    }
    if (set_pre && json_object_get_boolean(pre) && !m->cfg.prealloc && !(m->prealloc_priv && m->written_ok)) {   /* gated: the startup probe and disk_written_v1 */
        api_error(r,409,"Preallocation is not available: the console did not grant the BFS allocation privilege at startup, or the installed core and frontend do not both support disk_written_v1");
        json_object_put(o); return;
    }
    /* panic: {mode: park|immediate|graceful, test, synth, panic}. synth and panic are console test actions: they are accepted only together with an explicit test:true, and the manager clears all three after one session. */
    json_object *panic;
    bool set_panic = json_object_object_get_ex(o,"panic",&panic);
    int panic_mode = -1, panic_flag[3] = {-1,-1,-1};
    if (set_panic) {
        static const char *const names[3] = {"test","synth","panic"};
        bool valid = json_object_is_type(panic,json_type_object);
        if (!valid) { api_error(r,400,"Panic settings must be an object"); json_object_put(o); return; }
        json_object_object_foreach(panic, key, value) {
            if (!valid) break;
            if (!strcmp(key,"mode")) {
                panic_mode = json_object_is_type(value,json_type_string) ? panic_mode_parse(json_object_get_string(value),(size_t)json_object_get_string_len(value)) : -1;
                valid = panic_mode >= 0;
                continue;
            }
            unsigned i = 0;
            while (i < 3 && strcmp(key,names[i])) ++i;
            valid = i < 3 && json_object_is_type(value,json_type_boolean);
            if (valid) panic_flag[i] = json_object_get_boolean(value);
        }
        if (valid && (panic_flag[1] > 0 || panic_flag[2] > 0) && panic_flag[0] <= 0) valid = false;
        if (!valid) {
            api_error(r,400,"Panic settings must be an object with mode park, immediate or graceful and boolean test, synth and panic; synth and panic need test on");
            json_object_put(o); return;
        }
    }
    json_object *diag;
    bool set_diag = json_object_object_get_ex(o,"failed_unit_diag",&diag);
    if (set_diag && !json_object_is_type(diag,json_type_boolean)) {
        api_error(r,400,"Failed-unit diagnostic setting must be a boolean");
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
    if (cache) strcpy(cfg.mesa_cache,cache);
    if (set_diag) cfg.failed_unit_diag = json_object_get_boolean(diag);
    if (set_batch) cfg.bfs_batch = json_object_get_boolean(batch);
    if (set_pre) cfg.prealloc = json_object_get_boolean(pre);
    if (set_panic) {
        if (panic_mode >= 0) cfg.panic_mode = (unsigned)panic_mode;
        if (panic_flag[0] >= 0) cfg.panic_test = panic_flag[0];
        if (panic_flag[1] >= 0) cfg.panic_synth = panic_flag[1];
        if (panic_flag[2] >= 0) cfg.panic_panic = panic_flag[2];
        if (!cfg.panic_test) cfg.panic_synth = cfg.panic_panic = false;
    }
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
        if (cache) strcpy(m->cfg.mesa_cache,cfg.mesa_cache);
        m->cfg.failed_unit_diag = cfg.failed_unit_diag;
        m->cfg.bfs_batch = cfg.bfs_batch;
        m->cfg.prealloc = cfg.prealloc;
        m->cfg.panic_mode = cfg.panic_mode; m->cfg.panic_test = cfg.panic_test;
        m->cfg.panic_synth = cfg.panic_synth; m->cfg.panic_panic = cfg.panic_panic;
        m->cfg.reserve_gib = cfg.reserve_gib; m->cfg.reserve_percent = cfg.reserve_percent;
        volume_reserve_set(cfg.reserve_gib,cfg.reserve_percent);
        m->cfg.profiling = cfg.profiling;
        strcpy(m->cfg.pf_targets,cfg.pf_targets);
    }
    pthread_mutex_unlock(&m->lock);
    json_object_put(o);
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
    if (get && !strcmp(p,"/api/status")) {
        pthread_mutex_lock(&m->lock);
        json_object *o = json_object_new_object();
        json_object_object_add(o,"busy",json_object_new_boolean(m->busy));
        json_object_object_add(o,"swap_gib",json_object_new_int64(m->cfg.swap_gib));
        json_object_object_add(o,"stripe_ok",json_object_new_boolean(m->stripe_ok));
        json_object_object_add(o,"prealloc_ok",json_object_new_boolean(prealloc_enabled(m)));   /* disk.prealloc on, the startup probe passed, core and frontend declare disk_written_v1 */
        json_object_object_add(o,"active",json_object_new_string(m->active));
        json_object_object_add(o,"pid",json_object_new_int(m->compositor));
        static const char *const phases[] = {"idle","collector","linux","frontend","ready"};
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
        api_json(r,200,o); return;
    }
    if (install_api(m,r)) return;
    api_error(r,404,"No such API endpoint");
}
