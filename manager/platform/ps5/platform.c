/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "session.h"
#include "console.h"
#include "hbldr.h"
#include "ps5log.h"
#include <dlfcn.h>
#include <errno.h>
#include <ps5/kernel.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <unistd.h>

struct Ps5Shell ps5_shell;

static Ring *logs;
void ps5log(const char *fmt,...)
{
    char line[1025];
    va_list ap; va_start(ap,fmt);
    vsnprintf(line,sizeof(line),fmt,ap);
    va_end(ap);
    log_line(logs,"hbldr","info",line);
}

static void *open_shell_module(const char *name)
{
    char line[112];
    snprintf(line,sizeof(line),"Opening PS5 shell module %s",name);
    log_line(logs,"manager","info",line);
    void *module = dlopen(name,RTLD_LAZY);
    if (!module) {
        const char *error = dlerror();
        log_line(logs,"manager","error",error ? error : "Cannot open PS5 shell module");
    }
    return module;
}

static int load_shell_modules(void)
{
#define RESOLVE(module, name) do {                                             \
    ps5_shell.name = dlsym(module,#name);                                      \
    if (!ps5_shell.name) {                                                     \
        log_line(logs,"manager","error","Unresolved PS5 shell symbol " #name); \
        return -1;                                                            \
    }                                                                         \
} while (0)
    void *system = open_shell_module("libSceSystemService.sprx");
    if (!system) return -1;
    RESOLVE(system,sceSystemServiceLaunchApp);
    RESOLVE(system,sceSystemServiceLaunchWebBrowser);
    RESOLVE(system,sceSystemServiceGetAppIdOfRunningBigApp);

    void *user = open_shell_module("libSceUserService.sprx");
    if (!user) return -1;
    RESOLVE(user,sceUserServiceInitialize);
    RESOLVE(user,sceUserServiceGetForegroundUser);

    void *installer = open_shell_module("libSceAppInstUtil.sprx");
    if (!installer) return -1;
    RESOLVE(installer,sceAppInstUtilInitialize);
    RESOLVE(installer,sceAppInstUtilTerminate);
    RESOLVE(installer,sceAppInstUtilAppInstallAll);
    RESOLVE(installer,sceAppInstUtilAppUnInstall);
#undef RESOLVE
    log_line(logs,"manager","info","PS5 shell modules ready");
    return 0;
}

static const char *title_icon(const char *id, const char *profile)
{
    static const struct { const char *profile, *file; } logos[] = {
        {"debian","debian.png"}, {"ubuntu","ubuntu.png"}, {"kubuntu","kubuntu.png"},
        {"fedora","fedora.png"}, {"bazzite","bazzite.png"}
    };
    if (!id) return "inneros.png";
    if (profile) {
        for (size_t i = 0; i < sizeof(logos)/sizeof(*logos); ++i)
            if (!strcmp(profile,logos[i].profile)) return logos[i].file;
    }
    return "icon0.png";
}

int platform_title(Manager *m, const char *title, const char *id, const char *name, const char *profile)
{
    char dir[PATH_MAX], path[PATH_MAX], icon_path[PATH_MAX], url[128];
    snprintf(dir,sizeof(dir),"/user/app/%s/sce_sys",title);
    if (mkdirs(dir,0755) || path_make(path,dir,"icon0.png") ||
        path_make(icon_path,m->root,"assets/%s",title_icon(id,profile))) return -1;
    size_t size;
    char *icon = read_small(icon_path,1048576,&size);
    int rc = icon ? atomic_write(path,icon,size,0644) : -1;
    free(icon);
    if (rc) return -1;
    snprintf(url,sizeof(url),"http://127.0.0.1:%u/%s%s",m->cfg.port,id ? "run/" : "",id ? id : "");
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
    if (rc) return -1;
    rc = ps5_shell.sceAppInstUtilInitialize();
    if (!rc) {
        uint32_t handle;
        int (*install)(const char *,const char *,void *) = NULL;
        if (!kernel_dynlib_handle(-1,"libSceAppInstUtil.sprx",&handle))
            install = (void *)kernel_dynlib_resolve(-1,handle,"Wudg3Xe3heE");
        rc = install ? install(title,"/user/app/",NULL) : ps5_shell.sceAppInstUtilAppInstallAll(NULL);
        ps5_shell.sceAppInstUtilTerminate();
    }
    ps5log("Register title %s rc=0x%x",title,rc);
    if (rc) errno=EIO;
    return rc ? -1 : 0;
}

int platform_untitle(const char *title)
{
    int rc = ps5_shell.sceAppInstUtilInitialize();
    if (!rc) { rc = ps5_shell.sceAppInstUtilAppUnInstall(title); ps5_shell.sceAppInstUtilTerminate(); }
    ps5log("Unregister title %s rc=0x%x",title,rc);
    if (rc) { errno=EIO; return -1; }
    char path[64];
    snprintf(path,sizeof(path),"/user/app/%s/sce_sys/param.json",title); unlink(path);
    snprintf(path,sizeof(path),"/user/app/%s/sce_sys/icon0.png",title); unlink(path);
    snprintf(path,sizeof(path),"/user/app/%s/sce_sys",title); rmdir(path);
    snprintf(path,sizeof(path),"/user/app/%s",title); rmdir(path);
    return 0;
}

int platform_init(Manager *m, bool first)
{
    logs = m->ring;
    int rc = kernel_set_ucred_authid(-1,UINT64_C(0x4801000000000013));
    if (rc || load_shell_modules()) return -1;
    int user_rc = ps5_shell.sceUserServiceInitialize(NULL);
    ps5log("sceUserServiceInitialize rc=0x%x",user_rc);
    bool registered = !platform_title(m,MAIN_TITLE,NULL,"InnerOS Linux",NULL);
    if (!first) return 0;
    bool launched = false;
    if (m->cfg.open_browser) {
        Ps5LaunchContext context = {0};
        char *argv[] = {NULL};
        if (registered && !user_rc && !ps5_shell.sceUserServiceGetForegroundUser(&context.user_id)) {
            int tile_rc = ps5_shell.sceSystemServiceLaunchApp(MAIN_TITLE,argv,&context);
            ps5log("First run: launch manager tile rc=0x%x",tile_rc);
            launched = tile_rc >= 0;
        }
        if (!launched) {
            char url[48]; snprintf(url,sizeof(url),"http://127.0.0.1:%u/",m->cfg.port);
            int browser_rc = ps5_shell.sceSystemServiceLaunchWebBrowser(url);
            ps5log("First run: launch browser rc=0x%x",browser_rc);
            launched = browser_rc == 0;
        }
        if (!launched) ps5_notify("Open InnerOS Linux under Media");
    }
    return 0;
}

int platform_boot_id(char id[32])
{
    struct timeval boot;
    size_t n = sizeof(boot);
    if (sysctlbyname("kern.boottime",&boot,&n,NULL,0) || n != sizeof(boot) || boot.tv_sec <= 0) return -1;
    snprintf(id,32,"%llu-%06u",(unsigned long long)boot.tv_sec,(unsigned)boot.tv_usec);
    return 0;
}

static bool named(const struct kinfo_proc *p, const char *s)
{
    return !strncmp(p->ki_comm,s,sizeof(p->ki_comm)) || !strncmp(p->ki_tdname,s,sizeof(p->ki_tdname));
}

static int classify(const struct kinfo_proc *p, void *data)
{
    Processes *r = data;
    if (p->ki_pid <= 0 || p->ki_stat == 5 /* SZOMB */) return 0;
    if (named(p,"loader.elf") || named(p,"module_loader.elf")) { r->loader=p->ki_pid; ++r->loaders; }
    struct AppInfo info = {0};
    if (!sceKernelGetAppInfo(p->ki_pid,&info) && !strncmp(info.title_id,CONTAINER_TITLE,sizeof(info.title_id))) {
        r->compositor=p->ki_pid; ++r->compositors;
    }
    return 0;
}

int platform_processes(Manager *m, Processes *p)
{
    (void)m;
    *p = (Processes){0};
    if (ps5_process_walk(classify,p)) return -1;
    /* Do not connect just to discover a process: a connection initiates a
     * step. A bind collision with no identifiable loader is ambiguous. */
    if (!p->loaders && !p->compositors) {
        int probe = http_listen("0.0.0.0",LOADER_PORT);
        if (probe < 0) return -1;
        close(probe);
    }
    return 0;
}

int platform_load(const char *path) { return ps5_elfldr(path); }
pid_t platform_compositor(const Launch *l)
{
    char config[PATH_MAX+32], runtime[PATH_MAX+32];
    snprintf(config,sizeof(config),"PS5WL_SESSION_CONFIG=%s",l->config);
    snprintf(runtime,sizeof(runtime),"PS5WL_RUNTIME_DIR=%s",l->runtime);
    char *argv[] = {(char *)l->target,NULL};
    /* The SDK resolves Mesa DT_NEEDED entries before compositor main, without RUNPATH. */
    char *env[] = {config,runtime,"LD_LIBRARY_PATH=" IO_ROOT "/native/lib","PS5WL_GPU_VIRGL=1",
        l->ssh ? "PS5WL_SSH_FORWARD=1" : "PS5WL_SSH_FORWARD=0",
        "PS5WL_LOG_WAIT_MS=1000","PS5WL_VULKAN_LIBRARY=" IO_ROOT "/native/lib/libvulkan.so.1",NULL};
    return hbldr_launch(IO_ROOT "/native",l->target,STDERR_FILENO,argv,env);
}
int platform_alive(pid_t pid) { return pid>0 && (!kill(pid,0) || errno==EPERM); }
int platform_close(Manager *m, pid_t pid)
{
    struct AppInfo info = {0};
    if (sceKernelGetAppInfo(pid,&info) || strncmp(info.title_id,CONTAINER_TITLE,sizeof(info.title_id))) { errno=ESRCH; return -1; }
    char helper[PATH_MAX];
    return path_make(helper,m->root,"bin/close.elf") || ps5_elfldr(helper) ? -1 : 0;
}
