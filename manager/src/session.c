/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "root.h"
#include "hosterr.h"
#include "usb.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static bool image_stat(const char *path, bool writeable, struct stat *st)
{
    int fd = open(path,(writeable ? O_RDWR : O_RDONLY) | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return false;
    bool ok = !fstat(fd,st) && S_ISREG(st->st_mode) && st->st_size > 0;
    close(fd);
    return ok;
}

static bool image(const char *path, bool writeable)
{
    struct stat st;
    return image_stat(path,writeable,&st);
}

/* A layout made with 2 GiB parts (a "part" field) boots only on a core and frontend that advertise disk_stripe_v2: older ones accept exactly the old part count. */
static bool sets_need_small_parts(json_object *sets)
{
    for (size_t i = 0, count = json_object_array_length(sets); i < count; ++i) {
        uint64_t bytes, unit, part;
        if (!stripe_read_layout(json_object_array_get_idx(sets,i),&bytes,&unit,&part) && part != IO_STRIPE_PART_MAX) return true;
    }
    return false;
}

int session_recipe(Manager *m, json_object *c, json_object *state, bool install, Launch *launch, char error[IO_ERROR])
{
    json_object *storage = field(c,"storage"), *sets = field(storage,IO_ROOT_SETS);
    const char *dir = string_field(storage,"dir");
    const char *status = string_field(state,"state");
    if (!status || strcmp(status,install ? "pending" : "complete")) {
        snprintf(error,IO_ERROR,"Installation is not ready for this operation"); return -1;
    }
    json_object *b = field(c,"boot");
    char disk[PATH_MAX], swap[PATH_MAX], result[PATH_MAX], config[PATH_MAX], raw[PATH_MAX], squash[PATH_MAX];
    bool has_swap = !install && m->cfg.swap_gib, striped = false;
    uint64_t swap_unit = 0, swap_part = IO_STRIPE_PART_MAX;
    size_t root_parts = 0;
    if (sets && !m->stripe_ok) {
        snprintf(error,IO_ERROR,"Installed components do not support striped root disks. Install a compatible bundle.");
        return -1;
    }
    if (sets && !m->stripe2_ok && sets_need_small_parts(sets)) {
        snprintf(error,IO_ERROR,"This disk uses 2 GiB part files, which the installed components do not support. Install a compatible bundle.");
        return -1;
    }
    if ((!sets && (path_make(disk,dir,IO_ROOT_IMAGE) || !image(disk,true))) ||
        (install && (path_make(squash,m->root,"installer/provisioner.squashfs") || !image(squash,false) ||
            path_make(config,dir,"config.raw") || !image(config,false) || path_make(raw,dir,"result.raw") || !image(raw,true)))) {
        snprintf(error,IO_ERROR,"Installation disks are not accessible"); return -1;
    }
    if (!install) {
        struct stat st;
        if (path_make(swap,m->root,IO_SWAP_PENDING) || !lstat(swap,&st) || errno != ENOENT) {
            snprintf(error,IO_ERROR,"Shared swap resize is incomplete. Reapply Swap size in Settings or restart the manager.");
            return -1;
        }
        if (path_make(swap,m->root,IO_SWAP_DIR)) goto swap_error;
        striped = !lstat(swap,&st);
        if (!striped && errno != ENOENT) goto swap_error;
        if (striped) {
            if (!m->stripe_ok) {
                snprintf(error,IO_ERROR,"Installed components do not support striped swap. Resize swap or set Swap size to 0 in Settings.");
                return -1;
            }
            if (swap_stripes(swap,m->cfg.swap_gib,&swap_unit,&swap_part)) goto swap_error;
            if (swap_part != IO_STRIPE_PART_MAX && !m->stripe2_ok) {
                snprintf(error,IO_ERROR,"Shared swap uses 2 GiB part files, which the installed components do not support. Resize swap or set Swap size to 0 in Settings.");
                return -1;
            }
        } else if (has_swap && (path_make(swap,m->root,IO_SWAP_IMAGE) || !image(swap,true))) {
            goto swap_error;
        }
    }
    path_make(launch->config,m->root,"run/session.conf");
    path_make(launch->target,m->root,"native/bin/ps5wl-compositor.elf");
    path_make(result,m->root,"run/last_session.json");
    strcpy(launch->runtime,m->cfg.sockets);
    if (!image(launch->target,false)) { snprintf(error,IO_ERROR,"Compositor is missing"); return -1; }
    char *text = launch->recipe;
    size_t capacity = sizeof(launch->recipe);
    int n = snprintf(text,capacity,
        "root.disk=0\nsock.dir=%s\nresult.path=%s\n",
        launch->runtime,result);
#define ROOM (n >= 0 && (size_t)n < capacity)
    if (ROOM && install)
        n += snprintf(text+n,capacity-(size_t)n,"disk.0=%s:ro\ndisk.1=%s:ro\n",squash,config);
    if (ROOM) n += snprintf(text+n,capacity-(size_t)n,"disk.%d=",install ? 2 : 0);
    if (ROOM && sets) {
        int root_len = root_recipe(text+n,capacity-(size_t)n,dir,sets,&root_parts);
        if (root_len < 0) {
            if (errno == E2BIG) goto too_large;
            snprintf(error,IO_ERROR,"Striped root disk is not accessible: %s",strerror(errno)); return -1;
        }
        n += root_len;
    } else if (ROOM) n += snprintf(text+n,capacity-(size_t)n,"%s",disk);
    if (ROOM) n += snprintf(text+n,capacity-(size_t)n,"%s%s\n",install ? "" : ":grow",sets ? ":stripe1" : "");
    if (ROOM && install) n += snprintf(text+n,capacity-(size_t)n,
        "disk.3=%s\nroot.part=0\nroot.fstype=squashfs\n"
        "cmdline.extra=inneros.config_raw=/dev/vdb inneros.result_raw=/dev/vdd\n",raw);
    else if (ROOM) {
        bool bz = ostree_boot(field(state,"boot"));
        const char *extra = string_field(b,"extra_cmdline");
        char ostree[256] = "";
        n += snprintf(text+n,capacity-(size_t)n,"root.part=%d\nroot.fstype=ext4\nroot.opts=%s\n",
            bz ? 0 : json_object_get_int(field(b,"root_part")),bz ? "" : string_field(b,"root_opts"));
        if (ROOM && striped) {
            StripeGeometry g;
            uint64_t bytes = m->cfg.swap_gib * IO_GIB;
            if (stripe_geometry(bytes,swap_unit,swap_part,&g)) goto swap_error;
            root_parts += g.count;
            n += snprintf(text+n,capacity-(size_t)n,"disk.1=");
            if (ROOM) {
                int set = stripe_recipe_set(text+n,capacity-(size_t)n,swap,"stripe",bytes,swap_unit,swap_part);
                n = set < 0 ? -1 : n+set;
            }
            if (ROOM) n += snprintf(text+n,capacity-(size_t)n,":swap:stripe1\n");
        } else if (ROOM && has_swap) n += snprintf(text+n,capacity-(size_t)n,"disk.1=%s:swap\n",swap);
        /* zswap is off unless asked for (the core adds zswap.enabled=0 itself); only a guest with swap can use it. */
        if (ROOM && (striped || has_swap) && m->cfg.zswap) n += snprintf(text+n,capacity-(size_t)n,"swap.zswap=1\n");
        if (ROOM && bz) {
            int k = ostree_recipe(field(state,"boot"),text+n,capacity-(size_t)n,ostree);
            if (k < 0 || strstr(extra,"ostree=") || strlen(ostree)+strlen(extra)+1 > 674) {
                snprintf(error,IO_ERROR,"Bazzite deployment metadata or command line is invalid"); return -1;
            }
            n += k;
        }
        if (ROOM) n += snprintf(text+n,capacity-(size_t)n,"cmdline.extra=%s%s%s\n",ostree,*ostree && *extra ? " " : "",extra);
        /* Off unless the installation asks: Linux programs then reach the PS5's localhost services (elfldr runs code as PS5 root). */
        if (ROOM && json_object_get_boolean(field(b,"share_localhost")))
            n += snprintf(text+n,capacity-(size_t)n,"net.merge_loopback=1\n");
    }
    if (!ROOM) goto too_large;
#undef ROOM
    if (root_parts > IO_PART_FILES_LIMIT) {
        snprintf(error,IO_ERROR,"This session would open %zu part files; the limit is %d (Sony's BFS keeps map caches for only 128 files and stalls every disk write beyond that). Install a new disk, which uses larger part files.",
            root_parts,IO_PART_FILES_LIMIT); return -1;
    }
    if (root_parts && stripe_fds(root_parts)) {
        snprintf(error,IO_ERROR,"Not enough file descriptors for the striped session"); return -1;
    }
    /* Diagnostics only (a failure here never stops a launch): where the part files are, for the answer to a core host read error. */
    hosterr_reset();
    if (sets) {
        for (size_t i = 0, count = json_object_array_length(sets); i < count; ++i) {
            uint64_t bytes, unit, part;
            StripeGeometry g;
            char set_dir[PATH_MAX];
            if (!stripe_read_layout(json_object_array_get_idx(sets,i),&bytes,&unit,&part) && !stripe_geometry(bytes,unit,part,&g) &&
                !path_make(set_dir,dir,IO_ROOT_STRIPES "/set-%zu",i))
                (void)hosterr_add_set(install ? 2 : 0,set_dir,"part",&g);
        }
    } else (void)hosterr_add_file(install ? 2 : 0,disk);
    if (!install && striped) {
        StripeGeometry g;
        if (!stripe_geometry(m->cfg.swap_gib * IO_GIB,swap_unit,swap_part,&g)) (void)hosterr_add_set(1,swap,"stripe",&g);
    } else if (!install && has_swap) (void)hosterr_add_file(1,swap);
    launch->size = (size_t)n;
    return 0;
too_large:
    snprintf(error,IO_ERROR,"Session recipe is too large"); return -1;
swap_error:
    snprintf(error,IO_ERROR,"Shared swap image is not accessible. Set Swap size to 0 in Settings to boot without swap.");
    return -1;
}

/* Reuse a resident loader (it decides HOLD, SOFT or a full re-arm itself),
 * otherwise start a fresh one. */
int step_decision(bool incomplete, pid_t recorded, Processes p)
{
    (void)incomplete; (void)recorded;
    return p.loaders ? 0 : 1;
}

typedef struct { char id[32]; pid_t pid; unsigned step; bool incomplete; } Boot;
static int boot_read(const char *path, Boot *b)
{
    memset(b,0,sizeof(*b));
    if (platform_boot_id(b->id)) return -1;
    if (access(path,F_OK)) return errno == ENOENT ? 0 : -1;
    json_object *o = json_file(path);
    const char *id = string_field(o,"boot_id");
    int rc = -1;
    if (id && strcmp(id,b->id)) rc = 0;
    else if (id && json_object_is_type(field(o,"loader_pid"),json_type_int) &&
        json_object_is_type(field(o,"step"),json_type_int) && json_object_is_type(field(o,"incomplete"),json_type_boolean)) {
        int64_t pid = json_object_get_int64(field(o,"loader_pid")), step = json_object_get_int64(field(o,"step"));
        if (pid >= 0 && pid <= INT_MAX && step >= 1 && step < UINT_MAX) {
            b->pid = (pid_t)pid; b->step = (unsigned)step;
            b->incomplete = json_object_get_boolean(field(o,"incomplete")); rc = 0;
        }
    }
    json_object_put(o);
    return rc;
}
static int boot_write(const char *path, const Boot *b)
{
    json_object *o = json_object_new_object();
    json_object_object_add(o,"boot_id",json_object_new_string(b->id));
    json_object_object_add(o,"loader_pid",json_object_new_int(b->pid));
    json_object_object_add(o,"step",json_object_new_int64(b->step));
    json_object_object_add(o,"incomplete",json_object_new_boolean(b->incomplete));
    int rc = save_json(path,o);
    json_object_put(o);
    return rc;
}

/* Keeps TCP 9634 open for the PC's loader collector while the option is on,
 * no PC is connected and no loader step owns the port. The listener accepts
 * one PC and closes, as the loader's own channel does. */
static void *pc_collector_thread(void *context)
{
    Manager *m = context;
    int listener = -1;
    bool ready = false;
    uint64_t handoff_until = 0;
    for (;;) {
        pthread_mutex_lock(&m->lock);
        bool exiting = m->exiting;
        bool want = !exiting && m->cfg.wait_for_pc_collector && m->pc_collector < 0 && !m->loader_running;
        if (!want && listener >= 0) {
            close(listener); listener = -1; ready = false;
            m->pc_listening = false;
            pthread_cond_broadcast(&m->changed);
        }
        if (m->pc_relaying) {
            /* The socket stays this thread's while pc_relaying is set, so it is used without
             * m->lock: a send can sleep for seconds in the console's kernel. A handoff is
             * judged only by a pump that started after the loader step paused the queue. */
            int held = m->pc_collector;
            bool handoff = m->loader_running;
            pthread_mutex_unlock(&m->lock);
            bool idle = true, drained = false, drop = false;
            int error = exiting ? 0 : log_pc_pump(held,&idle,&drained);
            if (handoff && !drained && !error) {
                uint64_t now = mono_ms();
                if (!handoff_until) handoff_until = now+500;
                if (now >= handoff_until) error = ETIMEDOUT;
            }
            if (error || exiting || (handoff && drained)) {
                pthread_mutex_lock(&m->lock);
                log_pc_stop(m->ring,error);
                drop = error || exiting;
                if (drop) m->pc_collector = -1;
                handoff_until = 0;
                m->pc_relaying = false;
                pthread_cond_broadcast(&m->changed);
                pthread_mutex_unlock(&m->lock);
            }
            if (drop) {
                shutdown(held,SHUT_RDWR);
                close(held);
            }
            if (exiting) break;
            if (idle && !error) poll(NULL,0,20);
            continue;
        }
        if (want && listener < 0 && (listener = http_listen("0.0.0.0",LOADER_PORT)) >= 0) {
            if (fcntl(listener,F_SETFL,O_NONBLOCK) < 0) {
                close(listener); listener = -1;
                pthread_mutex_unlock(&m->lock);
                poll(NULL,0,500);
                continue;
            }
            m->pc_listening = true;
            pthread_cond_broadcast(&m->changed);
        }
        if (listener >= 0 && ready) {
            int pc = accept(listener,NULL,NULL);
            if (pc >= 0) {
                close(listener); listener = -1; ready = false;
                fcntl(pc,F_SETFD,FD_CLOEXEC);
                m->pc_listening = false;
                m->pc_collector = pc;
                m->pc_relaying = true;
                log_pc_start(m->ring,true);
                log_line(m->ring,"manager","info","PC loader collector connected on TCP 9634");
                pthread_cond_broadcast(&m->changed);
                pthread_mutex_unlock(&m->lock);
                continue;
            }
        }
        pthread_mutex_unlock(&m->lock);
        if (exiting) break;
        struct pollfd p = {listener,POLLIN,0};
        ready = poll(&p,1,500) > 0 && (p.revents & POLLIN);
    }
    return NULL;
}

void pc_collector_serve(Manager *m)
{
    pthread_t thread;
    if (!pthread_create(&thread,NULL,pc_collector_thread,m)) pthread_detach(thread);
}

/* Loader ack statuses for the firmware table (see the kernel loader README):
 * 71 = no verified cache entry for the live kernel (run discover.elf once),
 * 72-74 = the table exists but the loader could not use it (no discovery). */
enum { LOADER_FW_TABLE_MISSING = 71, LOADER_FW_BOOT_ID = 72, LOADER_FW_RETAIN = 73, LOADER_FW_RETAINED_LOST = 74 };

enum { LOADER_ID_SIZE = 160 };

static size_t loader_id(char id[LOADER_ID_SIZE], const Boot *b, pid_t pid, const struct stat *st)
{
    if (!*b->id) return 0;
    int n = snprintf(id,LOADER_ID_SIZE,"%s %d %jd %jd %jd\n",b->id,(int)pid,
                     (intmax_t)st->st_size,(intmax_t)st->st_mtim.tv_sec,(intmax_t)st->st_mtim.tv_nsec);
    return n > 0 && n < LOADER_ID_SIZE ? (size_t)n : 0;
}

static bool loader_id_matches(const char *path, const char *expected, size_t n)
{
    if (!n) return false;
    int fd = open(path,O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return false;
    char actual[LOADER_ID_SIZE];
    struct stat st;
    bool ok = !fstat(fd,&st) && S_ISREG(st.st_mode) && st.st_size == (off_t)n &&
              !fd_read(fd,actual,n) && !memcmp(expected,actual,n);
    close(fd);
    return ok;
}

#ifndef FW_DISCOVERY_TIMEOUT_MS
#define FW_DISCOVERY_TIMEOUT_MS 120000
#endif

/* discover.elf rewrites core/fw/last-run.json atomically at the end of every
 * run: {"schema":1,"finished_unix":N,"pid":N,"exit":N,"key":..,"entry":..,
 * "state":..,"error":..}. A run is proven by a record finished at or after the
 * launch that differs (pid or finish time) from the record seen before it. */
typedef struct { bool present; int64_t finished; int64_t pid; } LastRun;

static json_object *last_run_json(Manager *m)
{
    char path[PATH_MAX];
    size_t size;
    char *data = path_make(path,m->root,"core/fw/last-run.json") ? NULL : read_small(path,65536,&size);
    json_object *o = data ? strict_json(data,size) : NULL;
    free(data);
    return o;
}

static bool int_field(json_object *o, const char *key, int64_t *out)
{
    json_object *v;
    if (!o || !json_object_object_get_ex(o,key,&v) || !json_object_is_type(v,json_type_int)) return false;
    *out = json_object_get_int64(v);
    return true;
}

static LastRun last_run_stamp(json_object *o)
{
    LastRun r = {0};
    r.present = int_field(o,"finished_unix",&r.finished) && int_field(o,"pid",&r.pid);
    return r;
}

static void log_last_run(Manager *m, json_object *o)
{
    if (!o) { log_line(m->ring,"manager","error","No readable core/fw/last-run.json from discover.elf"); return; }
    int64_t code = -1;
    int_field(o,"exit",&code);
    const char *state = string_field(o,"state"), *err = string_field(o,"error"), *entry_path = string_field(o,"entry");
    const char *report = NULL;
    json_object *entry = NULL;
    if (entry_path && *entry_path == '/') {
        size_t size;
        char *data = read_small(entry_path,32u*1024u*1024u,&size);
        entry = data ? strict_json(data,size) : NULL;
        free(data);
        report = string_field(entry,"report");
    }
    char msg[1025];
    snprintf(msg,sizeof(msg),"discover.elf exit=%jd state=%.80s error=%.200s entry=%.200s report=%.400s",(intmax_t)code,
             state ? state : "none",err ? err : "none",entry_path ? entry_path : "none",report ? report : "none");
    log_line(m->ring,"manager","error",msg);
    json_object_put(entry);
}

static int discover_firmware(Manager *m, char error[IO_ERROR])
{
    const char *probe_error = "Could not check whether discover.elf is running";
    uint64_t until = mono_ms()+FW_DISCOVERY_TIMEOUT_MS;
    json_object *prior = last_run_json(m);
    LastRun before = last_run_stamp(prior);
    json_object_put(prior);
    time_t launched = time(NULL);
    Processes p;
    if (platform_processes(m,&p)) { snprintf(error,IO_ERROR,"%s",probe_error); return -1; }
    if (p.discoverers) {
        log_line(m->ring,"manager","info","Waiting for the already running discover.elf");
    } else {
        char elf[PATH_MAX];
        if (path_make(elf,m->root,"bin/discover.elf") || !image(elf,false)) {
            snprintf(error,IO_ERROR,"Firmware discovery payload is missing or invalid. Reinstall the InnerOS bundle.");
            return -1;
        }
        log_line(m->ring,"manager","info","Starting discover.elf to find the firmware table");
        if (platform_load(elf,true)) { snprintf(error,IO_ERROR,"Could not start discover.elf: %s",strerror(errno)); return -1; }
    }
    for (;;) {
        if (platform_processes(m,&p)) { snprintf(error,IO_ERROR,"%s",probe_error); return -1; }
        if (!p.discoverers) break;
        uint64_t now = mono_ms();
        if (now >= until) {
            snprintf(error,IO_ERROR,"Firmware discovery timed out waiting for discover.elf to exit");
            return -1;
        }
        poll(NULL,0,until-now < 100 ? (int)(until-now) : 100);
    }
    json_object *run = last_run_json(m);
    LastRun after = last_run_stamp(run);
    bool ran = after.present && after.finished >= (int64_t)launched &&
               (!before.present || after.pid != before.pid || after.finished != before.finished);
    int64_t code = -1;
    int_field(run,"exit",&code);
    const char *state = string_field(run,"state");
    bool usable = ran && code == 0 && state && (!strcmp(state,"verified") || !strcmp(state,"discovered"));
    if (!usable) log_last_run(m,run);
    json_object_put(run);
    if (!ran) { snprintf(error,IO_ERROR,"discover.elf did not run or did not finish"); return -1; }
    if (!usable) { snprintf(error,IO_ERROR,"Firmware discovery failed. See the manager log for details."); return -1; }
    return 0;
}

/* What failed and what to do, for every status the PS5 loader reports (ps5/loader-patches in the kernel tree). 60-68 come from loading the core again
 * over the one the previous session left in the kernel; the loader already retries the previous core's stop (61) for up to about half a minute. */
static const char *loader_status_error(int status)
{
    switch (status) {
    case 16: return "The loader could not set up its access to the PS5 kernel (status 16). Restart the PS5 and try again.";
    case 20: return "The loader stopped because nothing connected to it in time (status 20). Restart the PS5 and try again.";
    case 41: return "The loader could not install the InnerOS core: the kernel's entry points did not match this firmware (status 41). Restart the PS5 and try again.";
    case 42: return "The loader could not install the InnerOS core: the core does not fit the reserved kernel memory (status 42). Reinstall or update InnerOS.";
    case 43: return "The loader could not install the InnerOS core: the copy in kernel memory did not read back correctly (status 43). Restart the PS5 and try again.";
    case 46: return "The InnerOS core was installed but did not start (status 46). Restart the PS5 and try again.";
    case 52: return "The InnerOS core was loaded again but did not start (status 52). Restart the PS5 and try again.";
    case 53: return "The InnerOS core was loaded again but was left in an unexpected state (status 53). Restart the PS5 and try again.";
    case 60: return "The core left by the previous session is in a state the loader will not touch (status 60). Restart the PS5 and try again.";
    case 61: return "The previous Linux session did not finish stopping, even after waiting for it (status 61). Restart the PS5, then launch again.";
    case 62: return "The previous Linux session could not be stopped safely, so its core was locked in place (status 62). Restart the PS5 before launching again.";
    case 63: return "The previous Linux session's core did not go idle after it was stopped, so it was locked in place (status 63). Restart the PS5 before launching again.";
    case 64: return "Loading the InnerOS core again failed while unlocking its kernel memory (status 64). Launch again; if it fails again, restart the PS5.";
    case 65: return "Loading the InnerOS core again failed while copying it into kernel memory (status 65). Launch again; if it fails again, restart the PS5.";
    case 66: return "Loading the InnerOS core again failed while protecting its kernel memory (status 66). Launch again; if it fails again, restart the PS5.";
    case 67: return "Loading the InnerOS core again failed while connecting it to the kernel (status 67). Launch again; if it fails again, restart the PS5.";
    case 68: return "Loading the InnerOS core again failed while recording its new state (status 68). Launch again; if it fails again, restart the PS5.";
    case 69: return "The loader rejected the launch request the manager wrote for it (status 69). Reinstall or update InnerOS, then restart the PS5.";
    case LOADER_FW_BOOT_ID: return "The loader could not read the PS5 boot identity (status 72). Reboot the PS5 and try again.";
    case LOADER_FW_RETAIN: return "The loader could not keep its firmware table after setup (status 73). Reboot the PS5 and try again.";
    case LOADER_FW_RETAINED_LOST: return "The running loader lost its firmware table (status 74). Reboot the PS5 and try again.";
    case 75: return "The PS5 kernel is still protected on this boot (status 75): the jailbreak's kernel unlock and rest-mode step did not run. Run the full jailbreak again, then launch.";
    case 76: return "The loader could not check whether the PS5 kernel is unlocked (status 76). Restart the PS5, run the jailbreak again, then launch.";
    default: return NULL;
    }
}

static int loader_step_owned(Manager *m, const char *runtime, bool want_pc, int *pc, char error[IO_ERROR])
{
    char path[PATH_MAX], blob[PATH_MAX], request[PATH_MAX], elf[PATH_MAX], identity[PATH_MAX];
    path_make(path,m->root,"run/boot.json");
    path_make(blob,m->root,"core/lkl-core-ps5.blob");
    path_make(request,m->root,"core/session.cfg");
    path_make(elf,m->root,"bin/loader.elf");
    Boot b;
    Processes p;
    if (boot_read(path,&b)) log_line(m->ring,"manager","error","Could not read run/boot.json; continuing");
    if (platform_processes(m,&p)) { snprintf(error,IO_ERROR,"Could not list PS5 processes to check for a running loader"); return -1; }
    if (p.compositors) { snprintf(error,IO_ERROR,"session already running"); return -1; }
    int decision = step_decision(b.incomplete,b.pid,p);
    struct stat loader;
    bool loader_ok = image_stat(elf,false,&loader);
    bool identity_path_ok = !path_make(identity,runtime,"loader.identity");
    char id[LOADER_ID_SIZE];
    if (!decision) {
        size_t len = loader_ok ? loader_id(id,&b,p.loader,&loader) : 0;
        if (!identity_path_ok || p.loaders != 1 || !loader_id_matches(identity,id,len)) {
            snprintf(error,IO_ERROR,"Reboot the PS5 to finish the InnerOS update"); return -1;
        }
    }
    if (!loader_ok) {
        snprintf(error,IO_ERROR,"Loader asset missing or invalid"); return -1;
    }
    if (loader_request(blob,request)) {
        snprintf(error,IO_ERROR,"Core asset missing or invalid: %s",strerror(errno)); return -1;
    }
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        /* Each attempt retains its progress in the TCP collector and manager ring. */
        b.incomplete = true; ++b.step;
        if (boot_write(path,&b)) log_line(m->ring,"manager","error","Could not write run/boot.json; continuing");
        if (decision && platform_load(elf,false)) {
            snprintf(error,IO_ERROR,"Could not start the loader"); return -1;
        }
        AckResult ack;
        if (loader_collect(m,m->ring,LOADER_PORT,pc,want_pc && *pc < 0,120000,120000,&ack,error)) return -1;
        if (ack.status != LOADER_FW_TABLE_MISSING) {
            if (ack.status) {
                const char *known = loader_status_error(ack.status);
                char line[96];
                snprintf(line,sizeof(line),"Loader step %u returned status %d",b.step,ack.status);
                log_line(m->ring,"manager","error",line);
                if (known) snprintf(error,IO_ERROR,"%s",known);
                else snprintf(error,IO_ERROR,"The loader failed with status %d. Restart the PS5 and try again; if it keeps failing, save the manager log.",ack.status);
                return -1;
            }
            if (decision) {
                /* Certify only the loader this step started: it must be the one resident loader now. */
                Processes now;
                size_t len = 0;
                if (!platform_processes(m,&now) && now.loaders == 1 && now.loader == ack.pid)
                    len = loader_id(id,&b,ack.pid,&loader);
                if (!identity_path_ok || !len || atomic_write(identity,id,len,0600))
                    log_line(m->ring,"manager","error","Could not record the resident loader identity");
            }
            b.pid = ack.pid; b.incomplete = false;
            if (boot_write(path,&b)) log_line(m->ring,"manager","error","Could not write run/boot.json; continuing");
            return 0;
        }
        if (attempt) {
            json_object *run = last_run_json(m);
            log_last_run(m,run);
            json_object_put(run);
            break;
        }
        log_line(m->ring,"manager","info","Loader reported status 71: no verified firmware table");
        if (discover_firmware(m,error)) return -1;
        log_line(m->ring,"manager","info","discover.elf finished; retrying the loader");
        decision = 1; /* The loader exits after reporting status 71. */
    }
    snprintf(error,IO_ERROR,"No verified firmware table after discovery (loader status 71). See the manager log for details.");
    return -1;
}

/* "Wait for the PC log collector": while no loader step runs, the manager
 * keeps TCP 9634 open for the PC's existing loader collector. A step first
 * waits for the PC if that listener is open (a fresh boot: no loader holds
 * 9634), then takes 9634 back from the listener before the process probe and
 * the loader need the port. With a resident loader holding 9634, the PC is
 * taken after the loader has accepted the manager (loader_collect). */
static int loader_step(Manager *m, const char *runtime, bool want_pc, char error[IO_ERROR])
{
    pthread_mutex_lock(&m->lock);
    if (want_pc && m->pc_collector < 0 && m->pc_listening) {
        m->phase = RUN_WAIT_PC;
        uint64_t until = mono_ms()+600000;
        while (m->pc_collector < 0 && m->pc_listening && !m->exiting && mono_ms() < until) {
            struct timespec t; clock_gettime(CLOCK_REALTIME,&t); t.tv_sec += 1;
            pthread_cond_timedwait(&m->changed,&m->lock,&t);
        }
        m->phase = RUN_LINUX;
    }
    m->loader_running = true;
    /* Stop enqueueing and let the sender finish the stream and consume its
     * K replies before the loader starts using the same socket. */
    if (m->pc_relaying) log_pc_pause();
    pthread_cond_broadcast(&m->changed);
    while (m->pc_listening || m->pc_relaying) pthread_cond_wait(&m->changed,&m->lock);
    int pc = m->pc_collector; m->pc_collector = -1;
    pthread_mutex_unlock(&m->lock);
    int previous_pc = pc;
    if (pc >= 0) {
        /* The loader step uses synchronous writes with its own deadline. */
        fcntl(pc,F_SETFL,0);
        struct timeval timeout = {.tv_sec = 2};
        setsockopt(pc,SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof(timeout));
    }
    int rc = loader_step_owned(m,runtime,want_pc,&pc,error);
    pthread_mutex_lock(&m->lock);
    /* Keep the PC connected after the step: the session's log goes to it while
     * the resident loader holds TCP 9634. */
    if (pc >= 0) {
        m->pc_collector = pc;
        m->pc_relaying = true;
        log_pc_start(m->ring,pc != previous_pc);
    }
    m->loader_running = false;
    pthread_cond_broadcast(&m->changed);
    pthread_mutex_unlock(&m->lock);
    return rc;
}

static int reserve(Manager *m, const char *id, const char *operation, char error[IO_ERROR])
{
    bool run = !operation;
    pthread_mutex_lock(&m->lock);
    const char *problem = m->upgrade_pending ? "Manager upgrade is pending" :
        m->busy && run ? "session already running" :
        m->busy || m->exiting ? "Manager is busy" : NULL;
    if (!problem) {
        m->busy = true; snprintf(m->active,sizeof(m->active),"%s",id);
        m->operation = operation;
        if (run) { m->message[0] = 0; m->phase = RUN_LINUX; }
    }
    pthread_mutex_unlock(&m->lock);
    if (problem) snprintf(error,IO_ERROR,"%s",problem);
    return problem ? -1 : 0;
}
int session_reserve(Manager *m, const char *id, char error[IO_ERROR])
{
    if (reserve(m,id,NULL,error)) return -1;
    Processes p;
    if (platform_processes(m,&p)) {
        snprintf(error,IO_ERROR,"Could not check for a running session");
    } else if (p.compositors) {
        snprintf(error,IO_ERROR,"session already running");
    } else {
        return 0;
    }
    session_release(m);
    return -1;
}
int operation_reserve(Manager *m, const char *id, const char *operation, char error[IO_ERROR])
{
    if (reserve(m,id,operation,error)) return -1;
    Processes p;
    if (!platform_processes(m,&p) && !p.compositors) return 0;
    snprintf(error,IO_ERROR,"Wait for the compositor to stop before starting this operation");
    session_release(m);
    return -1;
}
void session_release(Manager *m)
{
    pthread_mutex_lock(&m->lock);
    m->busy = false; m->compositor = 0; m->active[0] = 0; m->phase = RUN_IDLE;
    m->operation = NULL; m->storage_step = NULL; m->storage_done = m->storage_total = 0;
    if (m->upgrade_pending) m->exiting = true;
    pthread_cond_broadcast(&m->changed);
    pthread_mutex_unlock(&m->lock);
}

static void report(Manager *m, const char *error)
{
    pthread_mutex_lock(&m->lock);
    snprintf(m->message,sizeof(m->message),"%.450s",error);
    pthread_mutex_unlock(&m->lock);
    log_line(m->ring,"manager","error",error);
}

/* manager: session end pid=%d up_ms=%lld first_line_ms=%lld ready_ms=%lld lines=%llu last_line_age_ms=%lld status=%d reason=%s
 * The compositor stream's timeline from log_follow (-1: never happened); status is the encoded wait status, or a negative errno when the exit status was
 * unavailable; reason is last_session.reason ("none" when the compositor wrote no session result). */
static void session_end_line(Manager *m, pid_t pid, int wait_status, const char *reason)
{
    char timeline[160], safe[32], line[320];
    size_t n = 0;
    for (; reason && reason[n] && n < sizeof(safe)-1; ++n) {
        const char c = reason[n];
        safe[n] = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' ? c : '_';
    }
    safe[n] = 0;
    log_follow_timeline(timeline,sizeof(timeline));
    snprintf(line,sizeof(line),"manager: session end pid=%d %s status=%d reason=%s",(int)pid,timeline,wait_status,n ? safe : "none");
    log_line(m->ring,"manager","info",line);
}

typedef struct { Manager *m; bool install, dashboard; char id[64]; json_object *config, *state; Launch launch; } Run;

static void apply_venus_profile(const Run *r)
{
    Manager *m = r->m;
    const char *profile = string_field(r->config,"venus_profile");
    char path[PATH_MAX], line[IO_VENUS_PROFILE_SIZE + 1], msg[IO_ERROR];
    if (path_make(path,m->root,"venus-profile")) {
        snprintf(msg,sizeof(msg),"venus-profile: could not resolve path: %s",strerror(errno));
    } else if (!profile) {
        if (!unlink(path) || errno == ENOENT) {
            log_line(m->ring,"manager","info","venus-profile: removed");
            return;
        }
        snprintf(msg,sizeof(msg),"venus-profile: could not remove: %s",strerror(errno));
    } else {
        int len = snprintf(line,sizeof(line),"%s\n",profile);
        if (!atomic_write(path,line,(size_t)len,0644)) {
            snprintf(msg,sizeof(msg),"venus-profile: wrote %s",profile);
            log_line(m->ring,"manager","info",msg);
            return;
        }
        int err = errno;
        bool stale = unlink(path) && errno != ENOENT;
        snprintf(msg,sizeof(msg),"venus-profile: could not write (errno %d); %s",err,
                 stale ? "could not remove stale profile" : "continuing without profile");
    }
    log_line(m->ring,"manager","error",msg);
}

static void *run(void *arg)
{
    Run *r = arg;
    Manager *m = r->m;
    char error[IO_ERROR], path[PATH_MAX], result[PATH_MAX];
    path_make(path,m->root,"state/%s.json",r->id);
    path_make(result,m->root,"run/last_session.json");
    pthread_mutex_lock(&m->lock);
    bool want_pc = m->cfg.wait_for_pc_collector;
    pthread_mutex_unlock(&m->lock);
    usb_session(r->id);
    if (unlink(result) && errno != ENOENT) log_line(m->ring,"manager","error","Could not clear the prior session result; continuing");
    if (loader_step(m,r->launch.runtime,want_pc,error)) { report(m,error); goto end; }
    if (atomic_write(r->launch.config,r->launch.recipe,r->launch.size,0600)) {
        report(m,"Could not write session.conf"); goto end;
    }
    pthread_mutex_lock(&m->lock);
    r->launch.all_cpus = m->cfg.all_cpus;
    strcpy(r->launch.mesa_cache,m->cfg.mesa_cache);
    r->launch.profiling = m->cfg.profiling;
    strcpy(r->launch.pf_targets,m->cfg.pf_targets);
    m->phase = RUN_FRONTEND;
    pthread_mutex_unlock(&m->lock);
    apply_venus_profile(r);
    *error = '\0';
    pid_t pid = platform_compositor(&r->launch,r->dashboard,error);
    if (pid <= 0 && *error) { report(m,error); goto end; }
    if (pid <= 0) {
        /* The launch can report failure while the compositor app did start
         * (for example behind the dashboard web view): follow that one. */
        Processes running;
        if (!platform_processes(m,&running) && running.compositors == 1) {
            pid = running.compositor;
            log_line(m->ring,"manager","error","Compositor launch reported failure but the compositor is running; following it");
        }
    }
    if (pid <= 0) { report(m,"Compositor launch failed (close other foreground apps)"); goto end; }
    pthread_mutex_lock(&m->lock);
    m->compositor = pid;
    pthread_mutex_unlock(&m->lock);
    SwapFailure swap = {0};
    int wait_status = log_follow(m,SESSION_LOG_PORT,pid,result,&swap);
    json_object *reply = json_file(result), *last = field(reply,"last_session");
    if (!json_object_is_type(last,json_type_object)) {
        char detail[128];
        if (wait_status < 0)
            snprintf(detail,sizeof(detail),"Compositor pid=%d exit status unavailable (errno=%d)",pid,-wait_status);
        else if (WIFSIGNALED(wait_status))
            snprintf(detail,sizeof(detail),"Compositor pid=%d terminated by signal %d (wait status=0x%x)",pid,WTERMSIG(wait_status),wait_status);
        else if (WIFEXITED(wait_status))
            snprintf(detail,sizeof(detail),"Compositor pid=%d exited %d (wait status=0x%x)",pid,WEXITSTATUS(wait_status),wait_status);
        else
            snprintf(detail,sizeof(detail),"Compositor pid=%d wait status=0x%x",pid,wait_status);
        log_line(m->ring,"manager","error",detail);
        session_end_line(m,pid,wait_status,NULL);
        report(m,"Compositor did not write a session result"); json_object_put(reply); goto end;
    }
    const char *reason = string_field(last,"reason");
    const char *boot_error = string_field(last,"boot_error");
    session_end_line(m,pid,wait_status,reason);
    int boot_errno = json_object_get_int(field(last,"boot_errno"));
    if (!r->install && (boot_errno == 92 || (!boot_errno && reason && !strcmp(reason,"startup_error")))) {
        swap_failure(boot_error,&swap);
        if (*swap.step) {
            json_object_object_add(last,"swap_step",json_object_new_string(swap.step));
            json_object_object_add(last,"swap_errno",json_object_new_int(swap.error));
        }
    }
    json_object_object_add(r->state,"last_session",json_object_get(last));
    if (!r->install && save_json(path,r->state)) log_line(m->ring,"manager","error","Could not save the session result");
    if (r->install) provision_result(r->config,r->state,error);
    if (r->install) {
        const char *failure = string_field(r->state,"error");
        report(m,failure ? failure : "Installation complete");
    } else if (*swap.step && field(last,"swap_step")) {
        snprintf(error,sizeof(error),"Swap setup failed at %s (errno %d)",swap.step,swap.error);
        report(m,error);
    } else {
        const char *message = reason;
        if (!reason) message = "Last session ended";
        else if (!strcmp(reason,"forced")) message = "Last session was force-stopped";
        else if (!strcmp(reason,"shutdown")) message = "Last session shut down";
        else if (!strcmp(reason,"guest_poweroff")) message = "Linux powered off";
        else if (!strcmp(reason,"startup_error")) message = "Linux failed to start";
        report(m,boot_error && *boot_error ? boot_error : message);
    }
    json_object_put(reply);
end:
    if (r->install) {
        const char *status = string_field(r->state,"state");
        if (status && !strcmp(status,"pending")) {
            pthread_mutex_lock(&m->lock);
            json_object_object_add(r->state,"error",json_object_new_string(m->message));
            pthread_mutex_unlock(&m->lock);
            json_object_object_add(r->state,"state",json_object_new_string("failed"));
        }
        if (save_json(path,r->state)) log_line(m->ring,"manager","error","Could not save installation state");
    }
    json_object_put(r->config); json_object_put(r->state); free(r);
    usb_session("");
    session_release(m);
    return NULL;
}

int session_run_reserved(Manager *m, const char *id, bool install, bool dashboard, char error[IO_ERROR])
{
    char path[PATH_MAX];
    Run *r = calloc(1,sizeof(*r));
    if (!r) { snprintf(error,IO_ERROR,"Could not allocate session state"); return -1; }
    strcpy(r->id,id); r->m = m; r->install = install;
    path_make(path,m->root,"configs/%s.yaml",id);
    r->config = install_yaml(path,m->root,id,error);
    if (!r->config) goto fail;
    r->dashboard = dashboard && string_field(field(r->config,"dashboard"),"title_id");
    path_make(path,m->root,"state/%s.json",id);
    r->state = json_file(path);
    if (!r->state) {
        if (!access(path,F_OK)) { snprintf(error,IO_ERROR,"Invalid installation state"); goto fail; }
        r->state = json_object_new_object();
    }
    pthread_mutex_lock(&m->lock);
    int rc = session_recipe(m,r->config,r->state,install,&r->launch,error);
    pthread_mutex_unlock(&m->lock);
    if (rc) goto fail;
    pthread_t thread;
    if (!pthread_create(&thread,NULL,run,r)) { pthread_detach(thread); return 0; }
    snprintf(error,IO_ERROR,"Could not start the session worker");
fail:
    json_object_put(r->state); json_object_put(r->config); free(r);
    return -1;
}

int session_start(Manager *m, const char *id, bool dashboard, char error[IO_ERROR])
{
    if (!valid_id(id)) { snprintf(error,IO_ERROR,"Invalid installation ID"); return -1; }
    if (session_reserve(m,id,error)) return -1;
    if (!session_run_reserved(m,id,false,dashboard,error)) return 0;
    session_release(m);
    return -1;
}

int session_signal(Manager *m, const char *action, char error[IO_ERROR])
{
    int sig = !strcmp(action,"shutdown") ? SIGTERM : !strcmp(action,"force") ? SIGUSR1 : 0;
    pthread_mutex_lock(&m->lock);
    pid_t pid = m->compositor;
    int rc = pid > 0 && platform_alive(pid) ? (sig ? kill(pid,sig) : platform_close(m,pid)) : -1;
    pthread_mutex_unlock(&m->lock);
    if (rc) snprintf(error,IO_ERROR,"The running compositor did not accept the request");
    return rc;
}
