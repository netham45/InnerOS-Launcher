/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "session.h"
#include "../platform/ps5/user.h"
#include <assert.h>
#include <arpa/inet.h>
#include <stdatomic.h>
#include <errno.h>
#include <inttypes.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

static const struct {
    int foreground_rc, list_rc;
    int32_t foreground, users[4], expected;
    unsigned list_calls;
} user_cases[] = {
    {0, 0, 0, {42,43,-1,-1}, 0, 0},
    {0, 0, -1, {-1,0xff,-1,0x1ef31358}, 0x1ef31358, 1},
    {0, 0, 0xff, {-1,0,-1,-1}, 0, 1},
    {-1, 0, 42, {-1,43,-1,-1}, 43, 1},
    {0, 0, -2, {-1,0xff,-2,INT32_MIN}, -1, 1},
    {0, 0, -1, {42,43,-1,-1}, -1, 1},
    {0, -1, -1, {42,-1,-1,-1}, -1, 1},
};
static unsigned user_case, list_calls;

static int get_foreground(int32_t *user)
{
    *user = user_cases[user_case].foreground;
    return user_cases[user_case].foreground_rc;
}

static int get_login_list(int32_t users[4])
{
    ++list_calls;
    memcpy(users,user_cases[user_case].users,sizeof(user_cases[user_case].users));
    return user_cases[user_case].list_rc;
}

static void test_ps5_user_selection(void)
{
    for (user_case = 0; user_case < sizeof(user_cases)/sizeof(*user_cases); ++user_case) {
        int32_t foreground;
        list_calls = 0;
        assert(ps5_select_user(get_foreground,get_login_list,&foreground)==user_cases[user_case].expected);
        assert(list_calls==user_cases[user_case].list_calls);
        assert(foreground==(user_cases[user_case].foreground_rc ? -1 : user_cases[user_case].foreground));
    }
}

static void pc_wait(Manager *m, bool connected)
{
    uint64_t deadline = mono_ms()+3000;
    for (;;) {
        pthread_mutex_lock(&m->lock);
        bool ready = connected ? m->pc_relaying : m->pc_listening && m->pc_collector < 0;
        pthread_mutex_unlock(&m->lock);
        if (ready) return;
        assert(mono_ms() < deadline);
        poll(NULL,0,10);
    }
}

static FILE *pc_connect(Manager *m)
{
    pc_wait(m,false);
    int pc = socket(AF_INET,SOCK_STREAM,0), small = 4096;
    struct timeval timeout = {.tv_sec = 2};
    struct sockaddr_in addr = {.sin_family=AF_INET,.sin_port=htons(LOADER_PORT),
        .sin_addr.s_addr=htonl(INADDR_LOOPBACK)};
    assert(pc >= 0);
    assert(!setsockopt(pc,SOL_SOCKET,SO_RCVBUF,&small,sizeof(small)));
    assert(!setsockopt(pc,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout)));
    assert(!connect(pc,(struct sockaddr *)&addr,sizeof(addr)));
    pc_wait(m,true);
    pthread_mutex_lock(&m->lock);
    assert(!setsockopt(m->pc_collector,SOL_SOCKET,SO_SNDBUF,&small,sizeof(small)));
    pthread_mutex_unlock(&m->lock);
    FILE *stream = fdopen(pc,"r");
    assert(stream);
    return stream;
}

static uint64_t pc_record(FILE *stream, char text[1200])
{
    char line[2464];
    uint64_t off;
    size_t len;
    int start = 0;
    assert(fgets(line,sizeof(line),stream));
    assert(sscanf(line,"PHASE3_ACK sys-buf off=%16" SCNx64 " len=%4zx %n",&off,&len,&start) == 2);
    assert(start == 49 && len < 1200 && strlen(line+start) == 2*len+1 && line[start+2*len] == '\n');
    for (size_t i = 0; i < len; ++i) {
        unsigned byte;
        assert(sscanf(line+start+2*i,"%2x",&byte) == 1);
        text[i] = (char)byte;
    }
    text[len] = 0;
    assert(send(fileno(stream),"K",1,MSG_NOSIGNAL) == 1);
    return off;
}

/* A 9634 send can sleep in the kernel (no free page for a socket buffer): the manager's lock stays free while it does. */
static _Atomic int pc_send_stall_ms;
static _Atomic int pc_send_stalled;
ssize_t __real_send(int fd, const void *data, size_t size, int flags);
ssize_t __wrap_send(int fd, const void *data, size_t size, int flags);
ssize_t __wrap_send(int fd, const void *data, size_t size, int flags)
{
    if (size > 64 && !strncmp(data,"PHASE3_ACK ",11)) {
        int ms = atomic_exchange(&pc_send_stall_ms,0);
        if (ms) {
            atomic_store(&pc_send_stalled,1);
            poll(NULL,0,ms);
            atomic_store(&pc_send_stalled,0);
        }
    }
    return __real_send(fd,data,size,flags);
}

static void pc_lock_free_during_send(Manager *m, FILE *stream)
{
    char text[1200];
    atomic_store(&pc_send_stall_ms,1500);
    log_line(m->ring,"manager","info","a record whose send sleeps");
    uint64_t until = mono_ms()+1000;
    while (!atomic_load(&pc_send_stalled)) { assert(mono_ms() < until); poll(NULL,0,5); }
    uint64_t before = mono_ms();
    pthread_mutex_lock(&m->lock);
    pthread_mutex_unlock(&m->lock);
    assert(mono_ms()-before < 500);
    pc_record(stream,text);
    assert(strstr(text,"a record whose send sleeps"));
}

static void pc_relay(const char *root)
{
    char dir[PATH_MAX];
    assert(!path_make(dir,root,"logs") && !mkdirs(dir,0700));
    Manager m = {.ring = ring_create(), .lock = PTHREAD_MUTEX_INITIALIZER,
        .changed = PTHREAD_COND_INITIALIZER, .pc_collector = -1, .cfg.wait_for_pc_collector = true};
    assert(m.ring);
    pc_collector_serve(&m);
    FILE *slow = pc_connect(&m);
    char text[1200];
    assert(pc_record(slow,text) == 0 && strstr(text,"connected on TCP 9634"));
    memset(text,'x',1024);
    text[1024] = 0;
    uint64_t start = mono_ms();
    for (int i = 0; i < 2000; ++i) log_line(m.ring,"flood","info",text);
    assert(mono_ms()-start < 1000); /* Never wait for the socket's old 2 s send timeout. */
    pc_wait(&m,false); /* Keep the peer open and unread until the stall timeout closes it. */
    while (fgets(text,sizeof(text),slow)) {}
    assert(feof(slow));
    fclose(slow);

    uint64_t dropped = 0, seq = 0;
    size_t queued = 0;
    unsigned failures = 0;
    LogLine line;
    while (ring_next(m.ring,&seq,&line) == 1) {
        const char *prefix = "PC collector relay failed: ";
        if (strncmp(line.text,prefix,strlen(prefix))) continue;
        ++failures;
        const char *reason = line.text+strlen(prefix);
        assert(!strncmp(reason,strerror(ETIMEDOUT),strlen(strerror(ETIMEDOUT))));
        const char *counts = strchr(reason,';');
        assert(counts && sscanf(counts,"; dropped=%" SCNu64 " queued=%zu",&dropped,&queued) == 2);
    }
    assert(failures == 1 && dropped > 0 && queued > 0);

    FILE *fresh = pc_connect(&m);
    uint64_t off = pc_record(fresh,text), total = 0;
    const char *summary = strstr(text,"PC collector relay reconnected; dropped=");
    assert(off > 0 && summary &&
        sscanf(summary,"PC collector relay reconnected; dropped=%" SCNu64,&total) == 1 &&
        total == dropped+queued);
    assert(pc_record(fresh,text) == off+1 && strstr(text,"connected on TCP 9634"));
    log_line(m.ring,"manager","info","fresh record after reconnect");
    assert(pc_record(fresh,text) == off+2 && strstr(text,"fresh record after reconnect"));
    pc_lock_free_during_send(&m,fresh);
    pthread_mutex_lock(&m.lock);
    m.exiting = true;
    while (m.pc_relaying) pthread_cond_wait(&m.changed,&m.lock);
    pthread_mutex_unlock(&m.lock);
    fclose(fresh);
    ring_destroy(m.ring);
}

static void print_recipe(const char *root, const char *config, const char *capable, const char *gib, bool install)
{
    Manager m = {0};
    strcpy(m.root,root);
    m.stripe_ok = !strcmp(capable,"true") || !strcmp(capable,"v1");      /* "v1": striped disks, but no 2 GiB part layouts (no disk_stripe_v2) */
    m.stripe2_ok = !strcmp(capable,"true");
    m.cfg.swap_gib = strtoumax(gib,NULL,10);
    m.cfg.zswap = getenv("RECIPE_ZSWAP") != NULL;
    Launch launch = {0};
    char error[IO_ERROR];
    json_object *c = json_file(config), *state = json_object_new_object();
    assert(c && state);
    json_object_object_add(state,"state",json_object_new_string(install ? "pending" : "complete"));
    json_object_object_add(state,"autologin",json_object_new_boolean(getenv("RECIPE_AUTOLOGIN") != NULL));
    int rc = session_recipe(&m,c,state,install,&launch,error);
    json_object_put(c);
    json_object_put(state);
    if (!rc) fputs(launch.recipe,stdout);
    else puts(error);
}

static void test_pf_targets_validation(void)
{
    const char *good[] = {"", "a", "Borderlands4.exe", "wineserver,Xwayland,kwin_wayland", "a-b.c_d,123456789012345",
                          "Borderlands4.exe,wineserver", "1234567890123456", "Borderlands4.exe0",
                          "012345678901234567890123456789012345678901234567890123456789012"};
    for (size_t i = 0; i < sizeof(good)/sizeof(*good); ++i) assert(pf_targets_valid(good[i]));
    const char *bad[] = {",", "a,", ",a", "a,,b", "a b", "a/b", "a\n", "é",
                         "0123456789012345678901234567890123456789012345678901234567890123",
                         "a,0123456789012345678901234567890123456789012345678901234567890123"};
    for (size_t i = 0; i < sizeof(bad)/sizeof(*bad); ++i) assert(!pf_targets_valid(bad[i]));
    char many[IO_PF_TARGETS_MAX+3];
    memset(many,'a',sizeof(many));
    for (size_t i = 15; i < sizeof(many); i += 16) many[i] = ',';
    many[IO_PF_TARGETS_MAX] = '\0';
    assert(pf_targets_valid(many));
    many[IO_PF_TARGETS_MAX] = 'a'; many[IO_PF_TARGETS_MAX+1] = '\0';
    assert(!pf_targets_valid(many));
}

static void test_pf_environment(const char *enabled, const char *targets)
{
    Launch launch = {.profiling = (unsigned)strtoul(enabled,NULL,0)};
    assert(strlen(targets) <= IO_PF_TARGETS_MAX);
    strcpy(launch.pf_targets,targets);
    strcpy(launch.target,"/usr/bin/env");
    char error[IO_ERROR] = "";
    pid_t pid = platform_compositor(&launch,false,error);
    assert(pid > 0);
    int status;
    assert(waitpid(pid,&status,0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void test_busy_session_reserve(void)
{
    Manager m = {.lock = PTHREAD_MUTEX_INITIALIZER, .busy = true};
    char error[IO_ERROR] = "";

    assert(session_reserve(&m,"demo",error) == -1);
    assert(!strcmp(error,"session already running"));
    assert(m.busy);
    pthread_mutex_destroy(&m.lock);
}

int main(int argc, char **argv)
{
    signal(SIGPIPE,SIG_IGN);
    if (argc == 4 && !strcmp(argv[1],"pf-env")) { test_pf_environment(argv[2],argv[3]); return 0; }
    if (argc == 3 && !strcmp(argv[1],"pc-relay")) { pc_relay(argv[2]); return 0; }
    if (argc == 7 && !strcmp(argv[1],"recipe")) {
        print_recipe(argv[2],argv[3],argv[4],argv[5],!strcmp(argv[6],"install"));
        return 0;
    }
    if (argc == 1) {
        test_ps5_user_selection();
        test_busy_session_reserve();
        test_pf_targets_validation();
        for (int status = 1; status < 90; ++status) {
            char text[IO_ERROR], code[8];
            loader_status_text(status,text);
            snprintf(code,sizeof(code),"(%d)",status);
            assert(strlen(text) < 300 && !strcmp(text+strlen(text)-strlen(code),code));
            /* 75, 76: the user ordered this stop and this advice (his words are in session.c) */
            if (status == 75 || status == 76) assert(strstr(text,"Run the jailbreak with its kernel unlock and rest mode step, then start Linux.") && !strstr(text,"Try again."));
            else assert(strstr(text,"Try again.") || strstr(text,"Reinstall InnerOS."));
            assert(!strstr(text,"core") && !strstr(text,"loader") && !strstr(text,"state"));
        }
        const struct { const char *input, *expected; } profiles[] = {
            {"",""}, {"0 0 0",""}, {"0 0 0 0",""}, {" 0\t01  0 ","0 1 0"},
            {"2 0 1","2 0 1"}, {"2 0 1 0","2 0 1"},
            {"65536 1 4294967295","65536 1 4294967295"},
            {"65536 1 4294967295 2","65536 1 4294967295 2"},
            {" 0 0 0\t01 ","0 0 0 1"}, {"0 0 7 2","0 0 7 2"},
            {" ",NULL}, {"0 0 1",NULL}, {"1 1 0",NULL}, {"65537 1 0",NULL},
            {"0 2 0",NULL}, {"0 1 4294967296",NULL}, {"0 1 18446744073709551616",NULL},
            {"-2 1 0",NULL}, {"0 +1 0",NULL}, {"0 1",NULL}, {"0 0 1 0",NULL},
            {"0 1 0 3",NULL}, {"0 1 0 -1",NULL}, {"0 1 0 4294967296",NULL},
            {"0 1 0 2 0",NULL}, {"0 1 0x1",NULL}, {"0,1,0",NULL}
        };
        for (size_t i=0;i<sizeof(profiles)/sizeof(*profiles);++i) {
            char normalized[IO_VENUS_PROFILE_SIZE];
            const char *expected = profiles[i].expected;
            assert(venus_profile_parse(profiles[i].input,normalized) == (expected != NULL));
            if (expected) assert(!strcmp(normalized,expected));
        }
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1],"request")) return loader_request(argv[2],argv[3]) ? 1 : 0;
    assert(argc == 4 && !strcmp(argv[1],"ack"));
    AckResult a;
    char error[IO_ERROR];
    int pc = -1;
    if (loader_collect(NULL,NULL,(unsigned)atoi(argv[2]),&pc,false,300,250,&a,error)) {
        puts(error); return 1;
    }
    printf("%d %d\n",a.status,(int)a.pid);
    return 0;
}
