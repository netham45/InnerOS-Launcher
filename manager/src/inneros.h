/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef INNEROS_H
#define INNEROS_H
#include <json-c/json.h>
#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>

#define IO_ROOT "/data/inneros"
#ifndef INNEROS_LAUNCHER_VERSION
#define INNEROS_LAUNCHER_VERSION "unknown"  /* the launcher release tag, set at build time (make LAUNCHER_VERSION=...) */
#endif
#define IO_PORT 9640
#define IO_RING 1000
#define IO_VIEWERS 8
#define IO_TOKEN 8
#define IO_SESSION 32
#define IO_GIB (UINT64_C(1) << 30)
#define IO_RESERVE_GIB_DEFAULT 32
#define IO_RESERVE_PERCENT_DEFAULT 5
#define IO_MAX_SWAP_GIB (INT64_MAX / IO_GIB)
#define IO_SWAP_IMAGE "swap.img"
#define IO_SWAP_DIR "swap"
#define IO_SWAP_PENDING IO_SWAP_DIR ".pending"
#define IO_STRIPE_MIN_PARTS 8
#define IO_DEFAULT_STRIPE_BYTES UINT64_C(65536) /* swap: 64 KiB measured best for 32 KiB clusters with concurrent reads */
#define IO_ROOT_STRIPE_BYTES UINT64_C(1048576)  /* new root sets: one 1 MiB stripe lets the core send 64 KiB BFS blocks in multi-block host calls */
#define IO_SWAP_LAYOUT "layout.json"
#define IO_STRIPE_PART_MAX (8 * IO_GIB)         /* the part size of every layout without a "part" field (existing installs); the core's hard limit */
/* Part files one session may have open (root sets, swap).  Sony's BFS keeps its block-map cache for at most 128 files, volume-wide (static reading of the 10.60 kernel); a session with 160 part files wedged every
 * host write (7 calls asleep in BFS, none completing).  The core refuses more than IO_PART_FILES_LIMIT at boot; the launcher keeps a new root to IO_PART_FILES_ROOT_NEW, leaves room to grow it up to
 * IO_PART_FILES_ROOT_MAX, and swap to IO_PART_FILES_SWAP, so root + swap stay under the limit with a margin for the files other programs hold. */
#define IO_PART_FILES_LIMIT 120
#define IO_PART_FILES_ROOT_MAX 104
#define IO_PART_FILES_ROOT_NEW 96
#define IO_PART_FILES_SWAP 16
#define IO_STRIPE_PART_SMALL (2 * IO_GIB)       /* new layouts (feature disk_stripe_v2): two 1 GiB BFS block-map windows per file, so a random read stays inside the cached windows */
#define IO_FEATURES "component-features.json"
#define IO_ERROR 512
#define IO_MESA_CACHE_MAX 64
#define IO_MESA_CACHE_DEFAULT "cache"
#define IO_PF_COUNT 10
#define IO_PF_ALL ((1U << IO_PF_COUNT) - 1)
#define IO_PF_ENV_SIZE 128
extern const char *const io_pf_names[IO_PF_COUNT];
void profiling_env(char out[IO_PF_ENV_SIZE], unsigned enabled);
/* profiling.targets: comma-separated process names for detailed traces. A name is 1-63 characters; the
 * kernel matches every name by its first 15 characters (Linux comm), so longer names are valid. */
#define IO_PF_TARGET_NAME_MAX 63
#define IO_PF_TARGETS_MAX 255
#define IO_PF_TARGETS_DEFAULT "kwin_wayland,Xwayland,Borderlands4.exe"
#define IO_PF_TARGETS_ENV_SIZE (sizeof("INNEROS_PF_TARGETS=") + IO_PF_TARGETS_MAX)
bool pf_targets_valid(const char *targets);
/* Writes INNEROS_PF_TARGETS=<targets>; returns false (out untouched) when targets is empty. */
bool profiling_targets_env(char out[IO_PF_TARGETS_ENV_SIZE], const char *targets);
typedef struct {
    char bind[16], sockets[PATH_MAX], dns[8][46];
    char mesa_cache[IO_MESA_CACHE_MAX+1];
    unsigned port, max_mib;
    unsigned dns_count;
    uint64_t swap_gib, reserve_gib, reserve_percent;
    bool wait_for_pc_collector, autoload_offered, all_cpus, zswap, usb_enabled;
    unsigned profiling;
    char pf_targets[IO_PF_TARGETS_MAX+1];
} Settings;


typedef struct {
    uint64_t seq, ms;
    char source[24], level[12], text[1025];
} LogLine;

typedef struct Ring Ring;
typedef enum { RUN_IDLE, RUN_WAIT_PC, RUN_LINUX, RUN_FRONTEND, RUN_READY } RunPhase;
typedef struct Manager {
    char root[PATH_MAX], token[IO_TOKEN + 1];
    char session[IO_SESSION + 1];
    uint64_t code_retry_at;
    unsigned code_failures;
    char stale_code[IO_TOKEN + 1];   /* last wrong remembered-code cookie counted against the limit */
    Settings cfg;
    bool stripe_ok;
    bool stripe2_ok;                        /* core and frontend both advertise disk_stripe_v2: new layouts use 2 GiB parts, and 2 GiB layouts can boot */
    Ring *ring;
    pthread_mutex_t lock;
    pthread_cond_t changed;
    unsigned clients, viewers;
    unsigned client_rejects;   /* HTTP connections refused at the client cap, cumulative */
    bool log_pc_connected, log_relay_failed;
    int pc_collector;      /* the PC's loader collector, connected on TCP 9634, or -1 */
    bool pc_relaying;      /* the collector thread still owns the connected socket */
    bool loader_running;   /* a loader step owns TCP 9634 */
    bool pc_listening;     /* the manager's own 9634 listener for the PC is open */
    bool exiting, upgrade_pending, busy;
    RunPhase phase;
    unsigned runs;             /* sessions started so far: tells one from the next */
    char active[64], message[IO_ERROR];
    const char *operation, *storage_step;
    uint64_t storage_done, storage_total;
    pid_t compositor;
} Manager;

/* Free-space reserve on the volume that holds manager storage: max(gib GiB, percent of the volume). */
void volume_reserve_set(uint64_t gib, uint64_t percent);
uint64_t volume_reserve_bytes(uint64_t total);
bool volume_stats(const char *path, uint64_t *avail, uint64_t *total);
uint64_t available_above_reserve(const char *path);
/* 0 if need bytes can be written under path and still leave the reserve free; else -1 with errno ENOSPC. */
/* Logs "manager: volume free=... total=..." at most every 60 s while a session runs; call from a periodic thread. */
void volume_watch_tick(Manager *m);
int volume_reserve_check(const char *path, uint64_t need);

int path_make(char *out, const char *root, const char *fmt, ...) __attribute__((format(printf,3,4)));
int mkdirs(const char *path, mode_t mode);
/* Report each mkdir/lstat result, with errno normalized to zero on success. */
int mkdirs_report(const char *path, mode_t mode, void (*report)(const char *op, const char *path, int rc, int error));
/* Sony BFS: one write call that may hold a hole block must be one aligned 64 KiB block or less (a multi-block call over a hole maps the
 * blocks without persisting the free bitmap). fd_write and io_write_bfs_safe never cross an IO_BFS_BLOCK boundary in one call. */
#define IO_BFS_BLOCK UINT64_C(65536)
int fd_write(int fd, const void *p, size_t n);
int io_write_bfs_safe(int fd, const void *p, size_t n, off_t off);
int fd_read(int fd, void *p, size_t n);
int fs_openat(int dir, const char *path, int flags);
int atomic_write(const char *path, const void *data, size_t n, mode_t mode);
int sync_parent(const char *path);
uint64_t mono_ms(void);
uint64_t epoch_ms(void);
char *read_small(const char *path, size_t limit, size_t *n);
json_object *strict_json(const char *s, size_t n);
json_object *json_file(const char *path);
int file_present(const char *path);   /* 1 = there, 0 = not, -1 = the question failed. access() is no such question: on the PS5 it fails with EACCES for every path */
json_object *field(json_object *o, const char *key);
const char *string_field(json_object *o, const char *key);
int save_json(const char *path, json_object *o);
bool valid_id(const char *s);
int loop_connect(unsigned port, int timeout_ms);
/* Return 0 only when this process can bind the loopback port without reuse. */
int loop_bind_probe(unsigned port);
extern const char base64_digits[];
void base64(const void *data, size_t n, char *out);   /* padded and NUL-terminated: 4 characters for every 3 bytes, rounded up, and one */
int random_bytes(void *data, size_t size);
void clear_bytes(void *data, size_t size);
int token_load(Manager *m);
int token_rotate(Manager *m);
bool secret_equal(const char *a, const char *b, size_t n);

int settings_load(const char *path, Settings *cfg, char error[IO_ERROR]);
int settings_save(const char *path, const Settings *cfg);
json_object *settings_json(const Settings *cfg);
const char *mesa_cache_name(json_object *value);
json_object *install_yaml(const char *path, const char *root, const char *id, char error[IO_ERROR]);
json_object *yaml_parse(const char *path, char error[IO_ERROR]);
int install_validate(json_object *o, const char *root, const char *id, char error[IO_ERROR]);
/* An installation's USB rules are saved at any time, also while an operation
 * holds an older copy of its configuration or it runs. So these three, under
 * one lock, are how a saved configuration changes: install_save keeps the rules
 * on disk, install_save_rules replaces only them (returning the HTTP status),
 * and no save can bring back a configuration install_unlink removed. */
int install_save(const char *path, json_object *cfg);
unsigned install_save_rules(const char *path, const char *root, const char *id, json_object *rules, char error[IO_ERROR]);
int install_unlink(const char *path);
#define IO_VENUS_PROFILE_SIZE sizeof("65536 1 4294967295 2")
/* Parse a setting into canonical decimal form; off produces an empty string. */
bool venus_profile_parse(const char *s, char profile[IO_VENUS_PROFILE_SIZE]);

#define IO_RING_RECORD 1152
size_t ring_snapshot(Ring *r, char out[IO_RING * IO_RING_RECORD]);
Ring *ring_create(void);
void ring_destroy(Ring *r);
void log_line(Ring *r, const char *source, const char *level, const char *text);
void log_relay_raw(Ring *r, const char *source, const char *text);
/* The collector and loader serialize these calls with Manager.lock. */
void log_pc_start(Ring *r, bool fresh);
void log_pc_pause(void);
int log_pc_pump(int fd, bool *idle, bool *drained);
void log_pc_stop(Ring *r, int error);
int ring_next(Ring *r, uint64_t *seq, LogLine *line); /* 2=gap, 1=line, 0=wait */
typedef struct { char step[9]; int error; } SwapFailure;
bool swap_failure(const char *line, SwapFailure *swap);
/* Nonnegative wait status, or a negative errno if it was unavailable. */
int log_follow(Manager *m, unsigned port, pid_t pid, const char *result, SwapFailure *swap);
/* "up_ms=… first_line_ms=… ready_ms=… lines=… last_line_age_ms=…" of the last log_follow (-1: never), for the session end line; returns the length. */
size_t log_follow_timeline(char *out, size_t cap);
/* One "manager: self" and one "manager: relay" line now (serve_log also calls it every 15 s). */
void manager_self_report(Manager *m);
void log_serve(Manager *m);
void pc_collector_serve(Manager *m);

int http_listen(const char *bind_ip, unsigned port);
bool http_listener_dead(void);   /* accept() has just failed: whether its socket has to be replaced */
int http_serve(Manager *m, int fd);   /* takes fd over */
/* session is the authenticated LAN session secret, or NULL for loopback. */
void ws_serve(Manager *m, int fd, const char *session, const char *key, uint64_t seq);

typedef struct Http {
    int fd;
    bool local;
    char method[8], target[2048];
    const char *host, *origin, *cookie, *csrf, *ws_key, *ws_version, *ws_upgrade, *connection;
    uint64_t remaining;
    bool drain_all;                  /* an upload: take the whole body before closing, so a refusal reaches the browser */
    char set_cookie[224];            /* Set-Cookie lines for whatever response this request gets */
} Http;
ssize_t http_read(Http *r, void *buf, size_t n);
json_object *http_json(Http *r);
int http_send(Http *r, unsigned status, const char *type, const void *body, size_t len, const char *extra);
int http_head(Http *r, unsigned status, const char *type, uint64_t length, const char *extra);
void api_json(Http *r, unsigned status, json_object *o);
void api_error(Http *r, unsigned status, const char *error);
void api_dispatch(Manager *m, Http *r);
void export_diagnostics(Manager *m, Http *r);
void platform_diagnostics_info(json_object *system);
#endif
