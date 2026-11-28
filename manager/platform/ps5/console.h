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
int sceUserServiceInitialize(void *param);
uint32_t sceLncUtilGetAppIdOfRunningBigApp(void);
int sceLncUtilGetAppTitleId(uint32_t id, char *title);
int sceLncUtilSuspendApp(uint32_t id);
uint32_t sceLncUtilKillApp(uint32_t id);
int ps5_elfldr(const char *path);
void ps5_notify(const char *text);
int ps5_process_walk(int (*visit)(const struct kinfo_proc *, void *), void *context);
#endif
