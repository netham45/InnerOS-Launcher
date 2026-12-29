/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "installs.h"
#include "digest.h"
#include "fd_census.h"
#include "console.h"
#include "debug_marks.h"
#include "hbldr.h"
#include "ps5log.h"
#include "boot_forensics.h"
#include "user.h"
#include <dlfcn.h>
#include <fcntl.h>
#include <errno.h>
#include <ps5/kernel.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <unistd.h>

struct Ps5Shell ps5_shell;

extern int sceKernelGetHwModelName(char *);
extern int sceKernelGetMainSocId(void);

void platform_diagnostics_info(json_object *system)
{
    json_object_object_add(system,"platform",json_object_new_string("PS5"));
    uint32_t sdk = kernel_get_fw_version();
    if (sdk) {
        char version[16], packed[16];
        snprintf(version,sizeof(version),"%x.%02x",sdk >> 24,(sdk >> 16) & 0xff);
        snprintf(packed,sizeof(packed),"0x%08x",sdk);
        json_object_object_add(system,"firmware",json_object_new_string(version));
        json_object_object_add(system,"system_sdk_version",json_object_new_string(packed));
    }
    int soc = sceKernelGetMainSocId();
    if (soc > 0) json_object_object_add(system,"soc_id",json_object_new_int(soc));
    char model[1000] = {0};
    if (!sceKernelGetHwModelName(model)) {
        size_t n = strnlen(model,sizeof(model));
        if (n && n < sizeof(model))
            json_object_object_add(system,"console_model",json_object_new_string_len(model,(int)n));
    }
}

static Ring *logs;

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
    ps5_shell.sceLncUtilSetAppFocus = dlsym(system,"sceLncUtilSetAppFocus");

    void *user = open_shell_module("libSceUserService.sprx");
    if (!user) return -1;
    RESOLVE(user,sceUserServiceInitialize);
    RESOLVE(user,sceUserServiceGetForegroundUser);
    RESOLVE(user,sceUserServiceGetLoginUserIdList);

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

static const char select_profile[] = "Select a PS5 profile before launching InnerOS Linux";

static int32_t resolve_launch_user(void)
{
    int32_t foreground;
    int32_t user = ps5_select_user(ps5_shell.sceUserServiceGetForegroundUser,
                                   ps5_shell.sceUserServiceGetLoginUserIdList,&foreground);
    if (user >= 0 && user != foreground)
        ps5log("Launch user resolved foreground=%#x -> %#x (sole logged-in user)",
               (unsigned)foreground,(unsigned)user);
    return user;
}

int platform_title(Manager *m, const char *title, const char *link, const char *name, const char *icon)
{
    if (title_files(m,"/user/app",title,link,name,icon)) return -1;
    int rc = ps5_shell.sceAppInstUtilInitialize();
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

int platform_untitle(Manager *m, const char *title)
{
    (void)m;
    int rc = ps5_shell.sceAppInstUtilInitialize();
    if (!rc) { rc = ps5_shell.sceAppInstUtilAppUnInstall(title); ps5_shell.sceAppInstUtilTerminate(); }
    ps5log("Unregister title %s rc=0x%x",title,rc);
    if (rc) { errno=EIO; return -1; }
    title_files_remove("/user/app",title);
    return 0;
}

static int forensics_read(uint64_t address, void *buffer, size_t size, void *context)
{
    (void)context;
    return kernel_copyout(address,buffer,size);
}

static void forensics_emit(void *context, const char *line, bool bulk)
{
    (void)context;
    ps5log_ring("manager: %s",line);
    if (!bulk) log_line(logs,"manager","info",line);
}

/* Read-only, once per boot: Sony's SCEEVENT log, shutdown cause, FCRAM dump flag, coredump directory. Never fatal. */
static void run_boot_forensics(void)
{
    char boot_id[32];
    if (platform_boot_id(boot_id)) {
        ps5log_ring("manager: boot-forensics skipped: no boot id (errno=%d)",errno);
        return;
    }
    BootForensics f = {
        .log_device = "/dev/ssd0.swapx1",
        .coredump_dir = "/user/devlog/system/sce_coredumps.0",
        .state_file = IO_ROOT "/state/sceevent-last",
        .marker_file = IO_ROOT "/run/forensics-boot",
        .boot_id = boot_id,
        .kernel_base = (uint64_t)KERNEL_ADDRESS_TEXT_BASE,
        .read_kernel = forensics_read,
        .emit = forensics_emit,
        .consumed_file = IO_ROOT "/state/fcram-dump-consumed",
        .fcram_serve = true,
        .fcram_port = 9632,
        .fcram_wait_ms = 30u*60u*1000u };
    boot_forensics_run(&f);
}

static int open_browser(Manager *m)
{
    char url[48]; snprintf(url,sizeof(url),"http://127.0.0.1:%u/",m->cfg.port);
    int rc = ps5_shell.sceSystemServiceLaunchWebBrowser(url);
    if (rc) ps5_notify("Open InnerOS Linux under Media");
    return rc;
}

/* The tile's address in the PS5's web view. The tile itself can't be started from here: sceSystemServiceLaunchApp refuses a title without a program (0x80940033). */
int platform_open(Manager *m) { return open_browser(m) ? -1 : 0; }

int platform_init(Manager *m, bool first)
{
    logs = m->ring;
    int rc = kernel_set_ucred_authid(-1,UINT64_C(0x4801000000000013));
    if (rc) return -1;
    /* The kern.proc.filedesc handler (raw 0x74b940 in kernel_1060.bin) first calls 0x627cb0, which returns bit 62 of
     * ucred+0x60 (sceCaps[0]) and fails with ENOENT when it is clear; set just that bit so the fd census can run.
     * sceKernelGetAppInfo and sceKernelDebugGetAppStatus (platform_debug_marks) ask for the same bit. */
    uint8_t caps[16];
    if (kernel_get_ucred_caps(getpid(),caps) || (caps[7] |= 0x40, kernel_set_ucred_caps(getpid(),caps))) {
        ps5log("Could not grant the fd census capability; the census is off");
        fd_census_disable();
    }
    run_boot_forensics();
    if (load_shell_modules()) return -1;
    int user_rc = ps5_shell.sceUserServiceInitialize(NULL);
    ps5log("sceUserServiceInitialize rc=0x%x",user_rc);
    if (ps5_autoload_refresh()<0) ps5log("Could not refresh Payload Manager autoload: %s",strerror(errno));
    char icon[PATH_MAX];
    install_icon(m,NULL,icon);
    bool registered = !platform_title(m,MAIN_TITLE,"","InnerOS Linux",icon);
    if (!first) return 0;
    bool launched = false;
    if (registered && !user_rc) {
        int32_t user = resolve_launch_user();
        if (user >= 0) {
            Ps5LaunchContext context = {.user_id=(uint32_t)user};
            char *argv[] = {NULL};
            int tile_rc = ps5_shell.sceSystemServiceLaunchApp(MAIN_TITLE,argv,&context);
            ps5log("First run: launch manager tile rc=0x%x",tile_rc);
            launched = tile_rc >= 0;
        } else {
            log_line(logs,"manager","error",select_profile);
        }
    }
    if (!launched) ps5log("First run: launch browser rc=0x%x",open_browser(m));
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
    if (named(p,"discover.elf")) ++r->discoverers;
    if (named(p,"usbipd.elf")) { r->helper=p->ki_pid; ++r->helpers; }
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
    return ps5_process_walk(classify,p) ? -1 : 0;
}

/* ShellUI can cancel rest mode with "debug suspending". What the kernel says about that is sceKernelDebugGetAppStatus: mdbg_service (601)
 * operation 0x18, raw 0xc9d4d0 in kernel_1060.bin. It walks the processes under the kernel's own locks, ORs bits 1, 22 and 28 of the debug word (proc+0x558) of
 * those with this app id, and copies the result out. Nothing here uses kernel_copyout: the SDK's kernel access writes to the kernel for every read, and shares one
 * pipe between all threads, so it could disturb a launch that is running. Weak: a firmware without the function still starts the manager. */
extern int sceKernelDebugGetAppStatus(int app, uint64_t *status) __attribute__((weak));
/* fill_kinfo_proc (raw 0x563810): p_flag, the real parent, and, while P_TRACED is set, the tracer's pid. */
_Static_assert(offsetof(struct kinfo_proc,ki_ppid) == 0x4c && offsetof(struct kinfo_proc,ki_flag) == 0x170 &&
    offsetof(struct kinfo_proc,ki_tracer) == 0x240,"the SDK's kinfo_proc differs from the layout verified in Sony's kernel");
#define PROC_TRACED 0x800

static int debug_process(const struct kinfo_proc *p, void *data)
{
    if (p->ki_pid < 0 || p->ki_stat == 5 /* SZOMB */) return 0;
    DebugProcess one = {.pid=p->ki_pid,.parent=p->ki_ppid,.tracer=p->ki_flag & PROC_TRACED ? p->ki_tracer : 0,.stopped=p->ki_stat == 4 /* SSTOP */};
    snprintf(one.name,sizeof(one.name),"%.*s",(int)sizeof(p->ki_comm),p->ki_comm);
    struct AppInfo info = {0};
    if (!sceKernelGetAppInfo(p->ki_pid,&info)) {
        one.app_known = true;
        one.app = info.app_id;
        snprintf(one.title,sizeof(one.title),"%.*s",(int)sizeof(info.title_id),info.title_id);
    }
    return debug_process_add(data,&one);
}

int platform_debug_processes(Manager *m, DebugProcesses *p)
{
    (void)m;
    return ps5_process_walk(debug_process,p) ? -1 : 0;
}

uint32_t platform_debug_marks(Manager *m, uint32_t app, uint64_t *marks)
{
    (void)m;
    return sceKernelDebugGetAppStatus ? (uint32_t)sceKernelDebugGetAppStatus((int)app,marks) : 0x8002004e; /* ENOSYS */
}

typedef struct { pid_t pid; unsigned count; } Webviews;

static int webview_process(const struct kinfo_proc *p, void *data)
{
    Webviews *views = data;
    if (p->ki_pid > 1 && p->ki_stat != 5 /* SZOMB */ && named(p,"SceNKWebProcess")) {
        views->pid = p->ki_pid;
        ++views->count;
    }
    return 0;
}

typedef struct { uint32_t size, user_id; } ShellUri;
extern int sceKernelLoadStartModule(const char *, size_t, const void *, uint32_t, void *, int *);

static int navigate_home(uint32_t user)
{
    static int (*launch)(const char *, ShellUri *);
    if (!launch) {
        int module = sceKernelLoadStartModule("/system_ex/common_ex/lib/libSceShellUIUtil.sprx",0,NULL,0,NULL,NULL);
        if (module < 0) return module;
        intptr_t init = kernel_dynlib_dlsym(-1,(uint32_t)module,"sceShellUIUtilInitialize");
        intptr_t uri = kernel_dynlib_dlsym(-1,(uint32_t)module,"sceShellUIUtilLaunchByUri");
        if (init <= 0 || uri <= 0) return -1;
        int rc = ((int (*)(void))init)();
        if (rc < 0) return rc;
        launch = (int (*)(const char *, ShellUri *))uri;
    }
    ShellUri param = {.size=sizeof(param),.user_id=user};
    return launch("pshomeui:navigateToHome?bootCondition=psButton",&param);
}

/* linux_id: the app that may be running, the session's own. */
static int leave_dashboard_page(uint32_t user, uint32_t linux_id, char error[IO_ERROR])
{
    int running = ps5_shell.sceSystemServiceGetAppIdOfRunningBigApp();
    if (running > 0 && (uint32_t)running != linux_id) {
        snprintf(error,IO_ERROR,"Close the running foreground app before launching Linux");
        return -1;
    }
    Webviews views = {0};
    if (ps5_process_walk(webview_process,&views) || views.count > 1) {
        snprintf(error,IO_ERROR,"Could not identify a single dashboard web view");
        return -1;
    }
    if (!views.count) return 0; /* The page is already gone. */

    pid_t browser = views.pid;
    int rc = navigate_home(user);
    ps5log("Dashboard ShellUI Home request web pid=%d rc=0x%x",browser,(unsigned)rc);
    if (rc < 0) {
        snprintf(error,IO_ERROR,"Could not close the dashboard web view (ShellUI 0x%x)",(unsigned)rc);
        return -1;
    }
    /* ShellUI handles the URI asynchronously. Do not start the BigApp while
     * Home is still pending: it could put the new compositor in the background. */
    const uint64_t deadline = mono_ms()+3000;
    do {
        views = (Webviews){0};
        if (ps5_process_walk(webview_process,&views)) break;
        if (!views.count) {
            ps5log("Dashboard web view closed (pid=%d)",browser);
            return 0;
        }
        usleep(100000);
    } while (mono_ms()<deadline);
    snprintf(error,IO_ERROR,"ShellUI did not close the dashboard web view; Linux was not opened");
    return -1;
}

int platform_load(const char *path, bool confirm_spawn) { return ps5_elfldr(path,confirm_spawn); }
static int log_launch_asset(const char *path)
{
    int fd=open(path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    if (fd<0) { ps5log("BigApp asset path=%s sha256=unavailable errno=%d",path,errno); return -1; }
    Hash256 hash;
    unsigned char block[32768], digest[32];
    static const char digits[]="0123456789abcdef";
    char hex[65];
    hash256_init(&hash);
    for (;;) {
        ssize_t n=read(fd,block,sizeof(block));
        if (n<0 && errno==EINTR) continue;
        if (n<0) {
            int error=errno;
            hash256_end(&hash,digest);
            close(fd);
            errno=error;
            ps5log("BigApp asset path=%s sha256=unavailable errno=%d",path,error);
            return -1;
        }
        if (!n) break;
        hash256_add(&hash,block,(size_t)n);
    }
    hash256_end(&hash,digest);
    close(fd);
    for (size_t i=0;i<32;++i) {
        hex[2*i]=digits[digest[i]>>4];
        hex[2*i+1]=digits[digest[i]&15];
    }
    hex[64]=0;
    ps5log("BigApp asset path=%s sha256=%s",path,hex);
    return 0;
}

/* Rest mode is refused while the PS5 takes the app for one that a debugger stopped. The start of the app leaves that mark, or something after it: the log says when it is there.
 * Asked every second for a minute, then every ten, until the mark is seen or the app is gone. */
static void *debug_marks_watch(void *argument)
{
    pid_t pid = (pid_t)(intptr_t)argument;
    for (unsigned seconds = 0;; ) {
        struct AppInfo info = {0};
        uint64_t marks = 0;
        if (sceKernelGetAppInfo(pid,&info) || strncmp(info.title_id,CONTAINER_TITLE,sizeof(info.title_id))) return NULL;
        uint32_t error = platform_debug_marks(NULL,info.app_id,&marks);
        if (!seconds || error || marks)
            ps5log("Debug marks of Linux's app %u s after its start: 0x%llx rc=0x%x",seconds,(unsigned long long)marks,error);
        if (error || marks) return NULL;
        unsigned pause = seconds < 60 ? 1 : 10;
        sleep(pause);
        seconds += pause;
    }
}

static void watch_debug_marks(pid_t pid)
{
    pthread_t thread;
    if (pthread_create(&thread,NULL,debug_marks_watch,(void *)(intptr_t)pid)) return;
    pthread_detach(thread);
}
pid_t platform_compositor(const Launch *l, bool dashboard, char error[IO_ERROR])
{
    int32_t user = resolve_launch_user();
    if (user < 0) {
        snprintf(error,IO_ERROR,"%s",select_profile);
        return -1;
    }
    if (dashboard) {
        char detail[IO_ERROR];
        if (leave_dashboard_page((uint32_t)user,0,detail)) {
            log_line(logs,"manager","error",detail);
            snprintf(error,IO_ERROR,"%s",detail);
            return -1;
        }
    }
    char config[PATH_MAX+32], runtime[PATH_MAX+32];
    char cache[sizeof("PS5WL_MESA_CACHE_NAME=")+IO_MESA_CACHE_MAX];
    char pf[IO_PF_ENV_SIZE];
    profiling_env(pf,l->profiling);
    char pf_targets[IO_PF_TARGETS_ENV_SIZE];
    snprintf(config,sizeof(config),"PS5WL_SESSION_CONFIG=%s",l->config);
    snprintf(runtime,sizeof(runtime),"PS5WL_RUNTIME_DIR=%s",l->runtime);
    char *argv[] = {(char *)l->target,NULL};
    /* The SDK resolves Mesa DT_NEEDED entries before compositor main, without RUNPATH. */
    char *env[] = {config,runtime,"LD_LIBRARY_PATH=" IO_ROOT "/native/lib","PS5WL_GPU_VIRGL=1",
        launch_cpus_env(l),pf,
        "PS5WL_LOG_WAIT_MS=1000","PS5WL_VULKAN_LIBRARY=" IO_ROOT "/native/lib/libvulkan.so.1",
        "PS5WL_LAUNCHER_VERSION=" INNEROS_LAUNCHER_VERSION,NULL,NULL,NULL,NULL};
    size_t n = sizeof(env)/sizeof(*env)-4;
    if (strcmp(l->mesa_cache,IO_MESA_CACHE_DEFAULT)) {
        snprintf(cache,sizeof(cache),"PS5WL_MESA_CACHE_NAME=%s",l->mesa_cache);
        env[n++] = cache;
    }
    if (profiling_targets_env(pf_targets,l->pf_targets)) env[n++] = pf_targets;
    env[n] = NULL;
    int asset_errors=0;
    asset_errors |= log_launch_asset(IO_ROOT "/native/lib/libvulkan.so.1");
    asset_errors |= log_launch_asset(IO_ROOT "/native/lib/libgallium-26.2.0.so");
    asset_errors |= log_launch_asset(l->target);
    if (asset_errors) {
        snprintf(error,IO_ERROR,"Could not verify compositor assets before launch");
        return -1;
    }
    pid_t pid = hbldr_launch(IO_ROOT "/native",l->target,STDERR_FILENO,argv,env,(uint32_t)user);
    if (pid > 0) watch_debug_marks(pid);
    return pid;
}
int platform_alive(pid_t pid) { return pid>0 && (!kill(pid,0) || errno==EPERM); }
int platform_show(Manager *m, pid_t pid, char error[IO_ERROR])
{
    (void)m;
    struct AppInfo info = {0};
    int32_t user = resolve_launch_user();
    if (user < 0) { snprintf(error,IO_ERROR,"%s",select_profile); return -1; }
    if (sceKernelGetAppInfo(pid,&info) || strncmp(info.title_id,CONTAINER_TITLE,sizeof(info.title_id))) {
        snprintf(error,IO_ERROR,"Linux is not running"); return -1;
    }
    if (leave_dashboard_page((uint32_t)user,info.app_id,error)) return -1;
    /* As the shell does it (SceShellCore 10.60, LncManager::setAppFocus): it resumes the app if it's suspended, then gives it the screen. */
    int rc = ps5_shell.sceLncUtilSetAppFocus ? ps5_shell.sceLncUtilSetAppFocus(info.app_id,0,0) : -1;
    ps5log("Show Linux app=0x%x rc=0x%x",info.app_id,(unsigned)rc);
    if (rc >= 0) return 0;
    snprintf(error,IO_ERROR,"Could not bring Linux to the front (0x%x)",(unsigned)rc);
    return -1;
}
int platform_home(Manager *m)
{
    (void)m;
    int32_t user = resolve_launch_user();
    int rc = user < 0 ? user : navigate_home((uint32_t)user);
    ps5log("Back to the dashboard rc=0x%x",(unsigned)rc);
    return rc < 0 ? -1 : 0;
}
int platform_close(Manager *m, pid_t pid)
{
    struct AppInfo info = {0};
    if (sceKernelGetAppInfo(pid,&info) || strncmp(info.title_id,CONTAINER_TITLE,sizeof(info.title_id))) { errno=ESRCH; return -1; }
    char helper[PATH_MAX];
    return path_make(helper,m->root,"bin/close.elf") || ps5_elfldr(helper,false) ? -1 : 0;
}
