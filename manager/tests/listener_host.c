/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The PS5 ends every listening socket when its network goes away (shutdown() does the same to one here).
 * The manager's servers must take connections again, and must not spend a CPU on the dead sockets. */
#include "inneros.h"
#include "ps5log.h"
#include "session.h"
#include <arpa/inet.h>
#include <assert.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

enum { HTTP_PORT = 19640, STARTUP_PORT = 19645, RELAY_PORT = 9641 };

static bool answers(unsigned port)
{
    int fd = socket(AF_INET,SOCK_STREAM,0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    assert(fd >= 0);
    bool ok = !connect(fd,(struct sockaddr *)&a,sizeof(a));
    close(fd);
    return ok;
}

static unsigned end_listeners(void)
{
    unsigned ended = 0;
    for (int fd = 3; fd < 256; ++fd) {
        int listening = 0;
        socklen_t size = sizeof(listening);
        if (!getsockopt(fd,SOL_SOCKET,SO_ACCEPTCONN,&listening,&size) && listening && !shutdown(fd,SHUT_RDWR)) ++ended;
    }
    return ended;
}

static uint64_t cpu_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID,&t);
    return (uint64_t)t.tv_sec*1000+(uint64_t)t.tv_nsec/1000000;
}

static void *web(void *context)
{
    Manager *m = context;
    http_serve(m,http_listen(m->cfg.bind,m->cfg.port));
    return NULL;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    signal(SIGPIPE,SIG_IGN);
    char dir[PATH_MAX];
    assert(!path_make(dir,argv[1],"logs") && !mkdirs(dir,0700));
    static Manager m = {.lock = PTHREAD_MUTEX_INITIALIZER, .changed = PTHREAD_COND_INITIALIZER, .pc_collector = -1,
        .cfg = {.bind = "127.0.0.1", .port = HTTP_PORT, .wait_for_pc_collector = true}};
    assert((m.ring = ring_create()));
    pthread_t thread;
    assert(!ps5log_init("t",STARTUP_PORT) && !pthread_create(&thread,NULL,web,&m));
    log_serve(&m);
    pc_collector_serve(&m);
    poll(NULL,0,700);
    assert(end_listeners() == 4);
    const uint64_t before = cpu_ms();
    poll(NULL,0,3000);
    const uint64_t used = cpu_ms()-before;
    const unsigned ports[] = {HTTP_PORT,STARTUP_PORT,RELAY_PORT,LOADER_PORT};
    bool open[4];
    for (unsigned i = 0; i < 4; ++i) open[i] = answers(ports[i]);
    printf("after the network loss: web=%d startup log=%d log relay=%d loader log=%d, %llu ms of CPU time in 3 s\n",
           open[0],open[1],open[2],open[3],(unsigned long long)used);
    return !(open[0] && open[1] && open[2] && open[3] && used < 300);
}
