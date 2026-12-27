/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef INNEROS_CONSOLE_H
#define INNEROS_CONSOLE_H
#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>
#include <sys/time.h>
#include <sys/user.h>

#define MAIN_TITLE "INOS00001"
#define CONTAINER_TITLE "INOS00002"
#define AUTOLOAD_EXE "inneros-manager.elf"

/* The natural layout is the Payload Manager v0.5.2 process_mgr.c ABI. */
struct AppInfo { uint32_t app_id; uint64_t unknown; char title_id[14]; char reserved[0x3c]; };
int sceKernelGetAppInfo(pid_t pid, struct AppInfo *info);

/* Shell modules are opened by the manager after it enters main and starts diagnostics. */
typedef struct {
    uint32_t structsize, user_id, app_opt;
    uint64_t crash_report;
    uint32_t check_flag;
} Ps5LaunchContext;

extern struct Ps5Shell {
    int (*sceAppInstUtilInitialize)(void);
    int (*sceAppInstUtilTerminate)(void);
    int (*sceAppInstUtilAppInstallAll)(void *);
    int (*sceAppInstUtilAppUnInstall)(const char *);
    int (*sceUserServiceInitialize)(void *);
    int (*sceUserServiceGetForegroundUser)(int32_t *);
    int (*sceUserServiceGetLoginUserIdList)(int32_t [4]);
    int (*sceSystemServiceLaunchWebBrowser)(const char *);
    int (*sceSystemServiceLaunchApp)(const char *, char **, Ps5LaunchContext *);
    int (*sceSystemServiceGetAppIdOfRunningBigApp)(void);
    int (*sceLncUtilSetAppFocus)(uint32_t app, uint64_t check_flag, uint64_t context);
} ps5_shell;

int sceUserServiceInitialize(void *param);
uint32_t sceLncUtilGetAppIdOfRunningBigApp(void);
int sceLncUtilGetAppTitleId(uint32_t id, char *title);
int sceLncUtilSuspendApp(uint32_t id);
uint32_t sceLncUtilKillApp(uint32_t id);
int ps5_elfldr(const char *path, bool confirm_spawn);
/* Payload Manager-compatible raw ELF transfer to the resident elfldr. */
int ps5_elfldr_raw(const char *path);
/* The returned descriptor owns the manager slot until closed or process exit. */
int ps5_manager_lock(void);
int ps5_autoload_refresh(void);
void ps5_notify(const char *text);
int ps5_process_walk(int (*visit)(const struct kinfo_proc *, void *), void *context);
#endif
