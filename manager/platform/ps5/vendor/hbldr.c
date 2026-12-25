/* Copyright (C) 2024 John Törnblom

This program is free software; you can redistribute it and/or modify it
under the terms of the GNU General Public License as published by the
Free Software Foundation; either version 3, or (at your option) any
later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; see the file COPYING. If not, see
<http://www.gnu.org/licenses/>.  */

/* Ported from websrv 7748df9 src/ps5/hbldr.c:45-453.
 * Its signed-launch / ptrace sequence is retained; project-specific changes
 * are limited to the InnerOS title and diagnostic strings. No unsigned-title ABI is invented here. */
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <libgen.h>
#include <stdatomic.h>
#include <time.h>

#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <sys/wait.h>

#include <ps5/kernel.h>

#include "console.h"
#include "fs.h"
#include "elfldr.h"
#include "hbldr.h"
#include "pt.h"
#include "ps5log.h"
#include <errno.h>
#define puts(s) ps5log("%s", (s))
#define perror(s) ps5log("%s: errno=%d (%s)", (s), errno, strerror(errno))


#define PSNOW_EBOOT "/system_ex/app/NPXS40106/eboot.bin"
#define FAKE_PATH "/system_ex/app/INOS00002"

#define IOVEC_ENTRY(x) {(x) ? (x) : 0, \
			(x) ? strlen(x)+1 : 0}
#define IOVEC_SIZE(x) (sizeof(x) / sizeof(struct iovec))


/* kernel.flexibleMemorySize: the title's flexible-memory partition (default 448 MB, console maximum 1 GiB). The compositor runs
 * in this title, and its heap, default thread stacks and SHM mappings are charged to that partition: 640 MiB (the frontend's compositor/src/runtime.h
 * PS5WL_HOST_FLEXIBLE_MIB, keep in step).  What is over the default comes out of the title's direct memory (kernel_1060 appmgr: 12,288 - 192 = a 12,096 MiB pool).
 *
 * TEST BUILD ONLY: -DPS5WL_EXT_DMEM_MIB=<even MiB> adds kernel.extendedDirectMemorySizeInMiB.  The kernel (appmgr 0x9fb0f0) refuses the launch with EINVAL when the value is above the
 * console's kern.app.max_ext_dmem_size, which is 0 or 220 MiB by memconf (docs/PS5_MEMORY_MAP.md in lkl-freebsd); [INFERENCE] 0x9fb276 skips the extended area setup for a value that is
 * not below the maximum, so use 218 and read the "beacon-budget max_ext=" line first (max_ext=0: do not set it at all). */
#define PS5WL_STR2(x) #x
#define PS5WL_STR(x) PS5WL_STR2(x)
#ifdef PS5WL_EXT_DMEM_MIB
#define PARAM_EXT_DMEM ",\n    \"extendedDirectMemorySizeInMiB\": " PS5WL_STR(PS5WL_EXT_DMEM_MIB)
#else
#define PARAM_EXT_DMEM ""
#endif
/* attribute3 0x40 declares 120 Hz output: sceVideoOutConfigureOutput refuses 119.88 Hz (0x80290016) to a title without it.  Not 0x40000 or 0x80000, which declare
 * variable refresh. */
static const char param_json[] = "{\n"
  "  \"applicationCategoryType\": 0,\n"
  "  \"attribute\": 1,\n"
  "  \"attribute2\": 0,\n"
  "  \"attribute3\": 68,\n"
  "  \"kernel\": {\n"
  "    \"flexibleMemorySize\": 671088640" PARAM_EXT_DMEM "\n"
  "  },\n"
  "  \"titleId\": \"INOS00002\",\n"
  "  \"contentId\": \"IV9999-INOS00002_00-INNEROS000000000\",\n"
  "  \"localizedParameters\": {\n"
  "    \"defaultLanguage\": \"en-US\",\n"
  "    \"en-US\": {\n"
  "      \"titleName\": \"InnerOS Linux\"\n"
  "    }\n"
  "  }\n"
  "}\n";





/* system_ex is normally read-only. Open it for writing synchronously (never async: a crash would lose the
 * eboot copy that is rewritten rarely) and put it back read-only when the files are published. */
static int
remount_system_ex(int writable) {
  struct iovec iov[] = {
    IOVEC_ENTRY("from"),      IOVEC_ENTRY("/dev/ssd0.system_ex"),
    IOVEC_ENTRY("fspath"),    IOVEC_ENTRY("/system_ex"),
    IOVEC_ENTRY("fstype"),    IOVEC_ENTRY("exfatfs"),
    IOVEC_ENTRY("large"),     IOVEC_ENTRY("yes"),
    IOVEC_ENTRY("timezone"),  IOVEC_ENTRY("static"),
    IOVEC_ENTRY(writable ? "sync" : "ro"), IOVEC_ENTRY(NULL),
    IOVEC_ENTRY("ignoreacl"), IOVEC_ENTRY(NULL),
  };

  int result=nmount(iov, IOVEC_SIZE(iov), writable ? MNT_UPDATE : (MNT_UPDATE | MNT_RDONLY));
  int saved=errno;
  ps5log("nmount system_ex %s result=%d errno=%d", writable ? "writable (sync)" : "read-only", result, result ? saved : 0);
  errno=saved;
  if(result) return -1;

  return 0;
}

static int
write_all(int fd, const void* data, size_t size) {
  const uint8_t* p = data;
  uint64_t pos = 0; /* callers pass a freshly created file: a call that may hold a hole stays inside one 64 KiB BFS block */
  while(size) {
    size_t room = 65536 - (size_t)(pos % 65536);
    ssize_t n = write(fd, p, size > room ? room : size);
    if(n < 0 && errno == EINTR) continue;
    if(n <= 0) {
      if(n == 0) errno = EIO;
      return -1;
    }
    p += n;
    pos += (uint64_t)n;
    size -= (size_t)n;
  }
  return 0;
}

static int
sync_dir(const char* dir) {
  int fd = open(dir, O_RDONLY);
  if(fd < 0) return -1;
  int rc = fsync(fd);
  int saved = errno;
  close(fd);
  errno = saved;
  return rc;
}

/* Publish path atomically: temp file, fsync, rename, fsync the directory, then read the file back and
 * compare it with data (size and every byte, which is stronger than a hash of it). */
static int
write_durable(const char* path, const void* data, size_t size, mode_t mode) {
  char tmp[PATH_MAX];
  char dir[PATH_MAX];
  struct stat info;
  int fd;

  if(snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp)) {
    errno = ENAMETOOLONG;
    return -1;
  }
  strncpy(dir, path, sizeof(dir)-1);
  dir[sizeof(dir)-1] = 0;
  unlink(tmp);
  if((fd=open(tmp, O_CREAT|O_EXCL|O_WRONLY, mode)) < 0) {
    return -1;
  }
  if(write_all(fd, data, size) || fsync(fd)) {
    int saved = errno;
    close(fd);
    unlink(tmp);
    errno = saved;
    return -1;
  }
  if(close(fd)) {
    int saved = errno;
    unlink(tmp);
    errno = saved;
    return -1;
  }
  if(rename(tmp, path)) {
    int saved = errno;
    unlink(tmp);
    errno = saved;
    return -1;
  }
  if(sync_dir(dirname(dir))) {
    return -1;
  }
  if(stat(path, &info) || !S_ISREG(info.st_mode) || (uint64_t)info.st_size != size ||
     !fs_file_matches(path, data, size)) {
    ps5log("system_ex write verify failed path=%s", path);
    errno = EIO;
    return -1;
  }
  return 0;
}

/* True when the fake app is complete: param.json has the expected bytes and eboot.bin is a regular file the size
 * of the PS Now eboot it is copied from.  The size is re-checked at every launch; a short copy is rewritten. */
static int
fakeapp_current(void) {
  struct stat source, copy;
  if(stat(PSNOW_EBOOT, &source) || stat(FAKE_PATH "/eboot.bin", &copy)) {
    return 0;
  }
  if(!S_ISREG(copy.st_mode) || copy.st_size != source.st_size) {
    return 0;
  }
  return fs_file_matches(FAKE_PATH "/sce_sys/param.json", param_json, sizeof(param_json)-1);
}

static int
fakeapp_write(void) {
  struct stat info;
  struct stat copy;
  uint8_t* buf;
  size_t size;

  if(stat(FAKE_PATH, &info)) {
    if(mkdir(FAKE_PATH, 0755)) {
      return -1;
    }
  }

  if(stat(FAKE_PATH "/sce_sys", &info)) {
    if(mkdir(FAKE_PATH "/sce_sys", 0755)) {
      return -1;
    }
  }

  if(!fs_file_matches(FAKE_PATH "/sce_sys/param.json", param_json, sizeof(param_json)-1)) {
    if(write_durable(FAKE_PATH "/sce_sys/param.json", param_json, sizeof(param_json)-1, 0644)) {
      return -1;
    }
  }

  if(!(buf=fs_readfile(PSNOW_EBOOT, &size))) {
    return -1;
  }
  if(stat(FAKE_PATH "/eboot.bin", &copy) || !S_ISREG(copy.st_mode) || (uint64_t)copy.st_size != size ||
     !fs_file_matches(FAKE_PATH "/eboot.bin", buf, size)) {
    if(write_durable(FAKE_PATH "/eboot.bin", buf, size, 0755)) {
      int saved = errno;
      free(buf);
      errno = saved;
      return -1;
    }
  }
  free(buf);
  return 0;
}

/* Make sure the fake app is current, opening system_ex only when it is not. */
static int
fakeapp_ensure(void) {
  if(fakeapp_current()) {
    return 0;
  }
  if(remount_system_ex(1)) {
    perror("remount_system_ex");
    return -1;
  }
  int rc = fakeapp_write();
  int saved = errno;
  if(remount_system_ex(0)) {
    perror("remount_system_ex read-only");
  }
  errno = saved;
  if(rc) {
    perror("fakeapp_write");
    return -1;
  }
  if(!fakeapp_current()) {
    ps5log("BigApp files differ from the expected param.json/eboot.bin after publishing");
    errno = EIO;
    return -1;
  }
  return 0;
}


/**
 * Get a unique process by name; a not-yet-exec'd child shares its parent's name.
 **/
static pid_t
find_pid(const char* name) {
  int mib[4] = {1, 14, 8, 0};
  pid_t mypid = getpid();
  pid_t pid = -1;
  size_t buf_size;
  uint8_t *buf;

  if(sysctl(mib, 4, 0, &buf_size, 0, 0)) {
    perror("sysctl");
    return -1;
  }

  if(!(buf=malloc(buf_size))) {
    perror("malloc");
    return -1;
  }

  if(sysctl(mib, 4, buf, &buf_size, 0, 0)) {
    perror("sysctl");
    free(buf);
    return -1;
  }

  for(uint8_t *ptr=buf; ptr<(buf+buf_size);) {
    if((size_t)(buf + buf_size - ptr) < sizeof(int)) {
      free(buf);
      errno = EINVAL;
      return -1;
    }
    int ki_structsize = *(int*)ptr;
    if(ki_structsize < 480 || (size_t)ki_structsize > (size_t)(buf + buf_size - ptr)) {
      free(buf);
      errno = EINVAL;
      return -1;
    }
    pid_t ki_pid = *(pid_t*)&ptr[72];
    char *ki_tdname = (char*)&ptr[447];

    ptr += ki_structsize;
    if(!strncmp(name, ki_tdname, 33) && mypid != ki_pid) {
      if(pid != -1 && pid != ki_pid) {
        ps5log("Refusing ambiguous parent name=%s pids=%d,%d", name, pid, ki_pid);
        free(buf);
        errno = EBUSY;
        return -1;
      }
      pid = ki_pid;
    }
  }

  free(buf);
  if(pid == -1) errno = ESRCH;

  return pid;
}


#define BIGAPP_TITLE "INOS00002"
#define BIGAPP_LAUNCH_MS 15000
#define BIGAPP_BREAKPOINT_MS 15000

/* Shared by bigapp_launch and the thread that calls sceSystemServiceLaunchApp.  That call can return after
 * bigapp_launch has given up (it only waits 15 s); an app it then starts is an untouched copy of the PS Now eboot
 * and must never be mistaken for the compositor, so whoever finishes second kills it. */
struct BigAppLaunch {
  char** argv;
  uint32_t user_id;
  pthread_mutex_t lock;
  int refs;
  int finished;  /* the LaunchApp call has returned */
  int abandoned; /* bigapp_launch no longer wants the app */
};

/* A launch thread that has not returned yet; a new launch would race its late app. */
static atomic_int bigapp_pending;

static void
bigapp_release(struct BigAppLaunch* launch) {
  pthread_mutex_lock(&launch->lock);
  int last = --launch->refs == 0;
  pthread_mutex_unlock(&launch->lock);
  if(last) {
    pthread_mutex_destroy(&launch->lock);
    free(launch);
  }
}

/* SIGKILL every process whose title id is the BigApp's.  Returns how many were signalled. */
static int
kill_bigapp_title(void) {
  int mib[4] = {1, 14, 8, 0};
  pid_t mypid = getpid();
  size_t buf_size;
  uint8_t *buf;
  int killed = 0;

  if(sysctl(mib, 4, 0, &buf_size, 0, 0)) {
    return 0;
  }
  buf_size += buf_size / 8;
  if(!(buf=malloc(buf_size))) {
    return 0;
  }
  if(sysctl(mib, 4, buf, &buf_size, 0, 0)) {
    free(buf);
    return 0;
  }
  for(uint8_t *ptr=buf; ptr<(buf+buf_size);) {
    if((size_t)(buf + buf_size - ptr) < sizeof(int)) break;
    int ki_structsize = *(int*)ptr;
    if(ki_structsize < 480 || (size_t)ki_structsize > (size_t)(buf + buf_size - ptr)) break;
    pid_t ki_pid = *(pid_t*)&ptr[72];
    ptr += ki_structsize;
    struct AppInfo info = {0};
    if(ki_pid > 1 && ki_pid != mypid && !sceKernelGetAppInfo(ki_pid, &info) &&
       !strncmp(info.title_id, BIGAPP_TITLE, sizeof(info.title_id))) {
      ps5log("Killing unadopted BigApp process pid=%d", ki_pid);
      kill(ki_pid, SIGKILL);
      killed++;
    }
  }
  free(buf);
  return killed;
}

static void
bigapp_kill_late(void) {
  /* The app can appear a moment after LaunchApp returns: sweep twice. */
  int killed = kill_bigapp_title();
  usleep(300000);
  killed += kill_bigapp_title();
  ps5log("Unadopted BigApp launch cleanup killed=%d", killed);
}

/* bigapp_launch no longer wants the app: kill it now if it exists, else the launch thread will. */
static void
bigapp_abandon(struct BigAppLaunch* launch) {
  pthread_mutex_lock(&launch->lock);
  launch->abandoned = 1;
  int finished = launch->finished;
  pthread_mutex_unlock(&launch->lock);
  if(finished) {
    bigapp_kill_late();
  }
  bigapp_release(launch);
}

/**
 *
 **/
static void*
bigapp_launch_thread(void* arg) {
  struct BigAppLaunch* launch = arg;
  char** argv = launch->argv;
  Ps5LaunchContext ctx = {.user_id=launch->user_id};

  int rc = ps5_shell.sceSystemServiceLaunchApp(BIGAPP_TITLE, argv, &ctx);
  ps5log("sceSystemServiceLaunchApp title=" BIGAPP_TITLE " user=%u rc=0x%x",
         ctx.user_id, rc);

  pthread_mutex_lock(&launch->lock);
  launch->finished = 1;
  int abandoned = launch->abandoned;
  pthread_mutex_unlock(&launch->lock);
  if(abandoned) {
    ps5log("BigApp launch returned after bigapp_launch gave up; killing it");
    bigapp_kill_late();
  }
  bigapp_release(launch);
  atomic_fetch_sub(&bigapp_pending, 1);
  return 0;
}

/* 1: pid belongs to the BigApp title; 0: it belongs to another title; -1: title id not available (yet). */
static int
bigapp_title_matches(pid_t pid) {
  struct AppInfo info = {0};
  if(sceKernelGetAppInfo(pid, &info) || !info.title_id[0]) {
    return -1;
  }
  return !strncmp(info.title_id, BIGAPP_TITLE, sizeof(info.title_id));
}

static uint64_t
now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/**
 *
 **/
static pid_t
bigapp_launch(char** argv, uint32_t user_id) {
  struct kevent evt = {0};
  pid_t parent = -1;
  pid_t child = -1;
  pthread_t trd;
  int kq = -1;

  if(atomic_load(&bigapp_pending)) {
    ps5log("Refusing launch: an earlier BigApp launch call has not returned");
    errno = EBUSY;
    return -1;
  }
  if((parent=find_pid("SceSysCore.elf")) < 0) {
    perror("findpid");
    return -1;
  }

  ps5log("BigApp tracking parent=%d", parent);
  if((kq=kqueue()) < 0) {
    perror("kqueue");
    return -1;
  }

  EV_SET(&evt, parent, EVFILT_PROC, EV_ADD | EV_ENABLE | EV_CLEAR,
	 NOTE_FORK | NOTE_EXEC | NOTE_TRACK, 0, 0);
  if(kevent(kq, &evt, 1, 0, 0, 0) < 0) {
    perror("kevent");
    close(kq);
    return -1;
  }

  struct BigAppLaunch* launch = malloc(sizeof(*launch));
  if(!launch) {
    close(kq);
    return -1;
  }
  *launch = (struct BigAppLaunch){.argv=argv, .user_id=user_id, .refs=2};
  pthread_mutex_init(&launch->lock, 0);
  atomic_fetch_add(&bigapp_pending, 1);
  int rc = pthread_create(&trd, 0, &bigapp_launch_thread, launch);
  if(rc) {
    atomic_fetch_sub(&bigapp_pending, 1);
    pthread_mutex_destroy(&launch->lock);
    free(launch);
    ps5log("pthread_create rc=%d", rc);
    close(kq);
    return -1;
  }
  pthread_detach(trd);

  /* SceSysCore forks for other reasons too (and NOTE_TRACK reports its descendants): keep waiting until the
   * child of the expected title appears or the 15 s are over. */
  const uint64_t deadline = now_ms() + BIGAPP_LAUNCH_MS;
  for(;;) {
    uint64_t now = now_ms();
    if(now >= deadline) {
      ps5log("BigApp child did not appear within %d ms; abandoning the launch", BIGAPP_LAUNCH_MS);
      errno = ETIMEDOUT;
      goto abandon;
    }
    uint64_t left = deadline - now;
    struct timespec timeout = {.tv_sec = (time_t)(left / 1000), .tv_nsec = (long)(left % 1000) * 1000000};
    int n = kevent(kq, 0, 0, &evt, 1, &timeout);
    if(n < 0 && errno == EINTR) continue;
    if(n < 0) {
      perror("kevent waiting for BigApp child");
      goto abandon;
    }
    if(n == 0) continue; /* the deadline check above reports the timeout */
    if(!(evt.fflags & NOTE_CHILD)) continue;
    if(evt.ident <= 0 || (pid_t)evt.ident == parent || evt.data != parent) {
      ps5log("Ignoring BigApp event ident=%llu parent=%lld flags=0x%x",
             (unsigned long long)evt.ident, (long long)evt.data, evt.fflags);
      continue;
    }
    child = (pid_t)evt.ident;
    int match = bigapp_title_matches(child);
    if(match == 0) {
      ps5log("Ignoring SceSysCore child=%d: it is not title " BIGAPP_TITLE, child);
      continue;
    }
    if(match < 0) {
      /* Attaching cannot wait: the child must be stopped before it execs. The title is checked again at exec. */
      ps5log("BigApp child=%d title id not available before exec", child);
    }
    break;
  }

  close(kq);
  kq = -1;
  ps5log("BigApp child=%d parent=%d; attaching before exec", child, parent);

  if(pt_attach(child)) {
    perror("pt_attach");
    goto abandon;
  }

  ps5log("BigApp child=%d attached; following exec", child);
  if(pt_follow_exec(child) < 0) {
    perror("pt_follow_exec");
    pt_detach(child, SIGKILL);
    goto abandon;
  }

  if(pt_continue(child, SIGCONT) < 0) {
    perror("pt_continue");
    pt_detach(child, SIGKILL);
    goto abandon;
  }

  if(pt_await_exec(child)) {
    perror("pt_await_exec");
    pt_detach(child, SIGKILL);
    goto abandon;
  }
  ps5log("BigApp child=%d stopped at exec", child);

  if(bigapp_title_matches(child) == 0) {
    /* Not ours: let it run. */
    ps5log("BigApp child=%d is not title " BIGAPP_TITLE "; releasing it", child);
    pt_detach(child, 0);
    errno = ECHILD;
    goto abandon;
  }

  bigapp_release(launch); /* adopted: the thread owns the last reference */
  return child;

abandon:;
  int saved = errno;
  if(kq >= 0) close(kq);
  bigapp_abandon(launch);
  errno = saved;
  return -1;
}


/**
 *
 **/
static int
bigapp_set_argv0(pid_t pid, const char* argv0) {
  intptr_t pos = pt_getargv(pid);
  intptr_t buf = 0;

  // allocate memory
  if((buf=pt_mmap(pid, 0, PAGE_SIZE, PROT_WRITE | PROT_READ,
		  MAP_ANONYMOUS | MAP_PRIVATE,
		  -1, 0)) == -1) {
    pt_perror(pid, "pt_mmap");
    return -1;
  }

  // copy string
  if(pt_copyin(pid, argv0, buf, strlen(argv0)+1)) {
    perror("pt_copyin");
    pt_munmap(pid, buf, PAGE_SIZE);
    return -1;
  }

  // copy pointer to string
  if(pt_setlong(pid, pos, buf)) {
    perror("pt_setlong");
    pt_munmap(pid, buf, PAGE_SIZE);
    return -1;
  }

  return 0;
}


/**
 *
 **/
static pid_t
bigapp_replace(pid_t pid, uint8_t* elf, const char* progname, int stdio,
	       const char* cwd, char** envp) {
  uint8_t int3instr = 0xcc;
  intptr_t brkpoint;
  uint8_t orginstr;

  // Let the kernel assign process parameters accessed via sceKernelGetProcParam()
  ps5log("BigApp child=%d initializing signed entry", pid);
  if(pt_syscall(pid, 599)) {
    puts("sys_dynlib_process_needed_and_relocate failed");
    //return -1;
  }

  // Allow libc to allocate arbitrary amount of memory.
  elfldr_set_heap_size(pid, -1);

  if(!(brkpoint=kernel_dynlib_entry_addr(pid, 0))) {
    puts("kernel_dynlib_entry_addr failed");
    return -1;
  }
  brkpoint += 58;// offset to invocation of main()

  if(kernel_mprotect(pid, brkpoint, PAGE_SIZE, PROT_READ | PROT_WRITE | PROT_EXEC)) {
    puts("kernel_mprotect failed");
    pt_detach(pid, SIGKILL);
    return -1;
  }

  if(pt_copyout(pid, brkpoint, &orginstr, sizeof(orginstr))) {
    perror("pt_copyout");
    return -1;
  }
  if(pt_copyin(pid, &int3instr, brkpoint, sizeof(int3instr))) {
    perror("pt_copyin");
    return -1;
  }

  // Continue execution until we hit the breakpoint, then remove it.
  if(pt_continue(pid, SIGCONT)) {
    perror("pt_continue");
    return -1;
  }
  /* The child may never reach the breakpoint (it crashes, or SIGSTOPs elsewhere): do not wait forever. */
  {
    uint64_t until = now_ms() + BIGAPP_BREAKPOINT_MS;
    int status = 0;
    pid_t got;
    while((got=waitpid(pid, &status, WNOHANG)) == 0) {
      if(now_ms() >= until) {
        ps5log("BigApp child=%d did not reach its entry breakpoint in %d ms", pid, BIGAPP_BREAKPOINT_MS);
        errno = ETIMEDOUT;
        return -1;
      }
      usleep(10000);
    }
    if(got == -1) {
      perror("waitpid");
      return -1;
    }
    if(!WIFSTOPPED(status)) {
      ps5log("BigApp child=%d ended before its entry breakpoint (status=0x%x)", pid, status);
      errno = ECHILD;
      return -1;
    }
  }
  if(pt_copyin(pid, &orginstr, brkpoint, sizeof(orginstr))) {
    perror("pt_copyin");
    return -1;
  }

  if(bigapp_set_argv0(pid, progname) ||
     elfldr_raise_privileges(pid) ||
     elfldr_set_procname(pid, basename(progname)) ||
     elfldr_set_environ(pid, envp) ||
     elfldr_set_cwd(pid, cwd) ||
     elfldr_set_stdio(pid, stdio)) {
    ps5log("BigApp process setup failed pid=%d errno=%d", pid, errno);
    return -1;
  }

  // invoke sys_set_butget(0). This allows bigapp homebrew to operate on
  // relative paths using open, mkdir, etc. TODO: On older firmwares, this
  // causes a kernel panic when the bigapp is restarted. Figure out what
  // firmwares this issue affect, and how to address it.
  if(kernel_get_fw_version() > 0x10000000) {
    ps5log("BigApp child=%d invoking inherited budget syscall 0x23b", pid);
    pt_syscall(pid, 0x23b, 0);
  }

  // Execute the ELF
  ps5log("BigApp child=%d injecting ELF", pid);
  if(elfldr_exec(pid, elf)) {
    return -1;
  }

  return pid;
}


pid_t
hbldr_launch(const char*cwd, const char* path, int stdio, char** argv,
	     char** envp, uint32_t user_id) {
  char buf[PATH_MAX];
  uint8_t* elf;
  int app_id;
  pid_t pid;

  if((app_id=ps5_shell.sceSystemServiceGetAppIdOfRunningBigApp()) > 0) {
    ps5log("Refusing launch: existing BigApp id=0x%x; close it manually first", app_id);
    errno = EBUSY;
    return -1;
  }

  if(fakeapp_ensure()) {
    return -1;
  }


  if(path[0] == '/') {
    strncpy(buf, path, sizeof(buf));
  } else {
    snprintf(buf, sizeof(buf), "%s/%s", cwd, path);
  }

  if(!(elf=fs_readfile(buf, 0))) {
    return -1;
  }

  if((pid=bigapp_launch(argv, user_id)) < 0) {
    free(elf);
    return -1;
  }

  if(bigapp_replace(pid, elf, path, stdio, cwd, envp) < 0) {
    pt_detach(pid, SIGKILL);
    pid = -1;
  }

  free(elf);

  return pid;
}

int hbldr_remove(void) {
  struct stat st;
  if(stat(FAKE_PATH, &st)) return errno == ENOENT ? 0 : -1;
  if(remount_system_ex(1)) {
    perror("remove BigApp remount writable");
    return -1;
  }
  int rc = 0;
  const char *files[] = {FAKE_PATH "/eboot.bin", FAKE_PATH "/sce_sys/param.json"};
  for(size_t i=0; i<sizeof(files)/sizeof(files[0]); i++) {
    int result = unlink(files[i]);
    ps5log("remove %s result=%d errno=%d", files[i], result, errno);
    if(result && errno != ENOENT) rc = -1;
  }
  if(rmdir(FAKE_PATH "/sce_sys") && errno != ENOENT) { perror("remove BigApp sce_sys"); rc = -1; }
  if(rmdir(FAKE_PATH) && errno != ENOENT) { perror("remove BigApp root"); rc = -1; }
  ps5log("remove BigApp directory rc=%d errno=%d", rc, errno);
  if(remount_system_ex(0)) rc = -1;
  return rc;
}
