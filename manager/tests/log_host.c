/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "inneros.h"
#include "ps5log.h"
#include <assert.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>

int http_listen(const char *ip, unsigned port)
{
    int fd = socket(AF_INET,SOCK_STREAM,0);
    struct sockaddr_in a = {.sin_family=AF_INET,.sin_port=htons((uint16_t)port)};
    assert(fd >= 0 && inet_pton(AF_INET,ip,&a.sin_addr)==1);
    assert(!bind(fd,(struct sockaddr *)&a,sizeof(a)) && !listen(fd,4));
    return fd;
}

int main(int argc, char **argv)
{
    assert(argc == 2 || argc == 3);
    char dir[PATH_MAX];
    assert(!path_make(dir,argv[1],"logs") && !mkdirs(dir,0700));
    Manager m = {.ring = ring_create(argv[1],1), .pc_collector = -1};
    assert(m.ring);
    for (unsigned i = 0; i < 1200; ++i) {
        char src[24], text[30];
        snprintf(src,sizeof(src),"load%u",i/100);
        snprintf(text,sizeof(text),"line %u",i);
        log_line(m.ring,src,"info",text);
    }
    LogLine l;
    uint64_t seq = 1;
    assert(ring_next(m.ring,&seq,&l) == 2 && seq == 201);
    for (unsigned i = 201; i <= 1200; ++i) assert(ring_next(m.ring,&seq,&l) == 1 && l.seq == i);
    assert(ring_next(m.ring,&seq,&l) == 0);
    log_line(m.ring,"repeat","info","x");
    for (int i = 0; i < 200; ++i) log_line(m.ring,"repeat","info","x");
    log_line(m.ring,"repeat","info","y");
    assert(ring_next(m.ring,&seq,&l) == 1 && !strcmp(l.text,"x"));
    assert(ring_next(m.ring,&seq,&l) == 1 && strstr(l.text,"repeated 200 times"));
    assert(ring_next(m.ring,&seq,&l) == 1 && !strcmp(l.text,"y"));
    if (argc == 3) {
        FILE *storm = fopen(argv[2],"r");
        assert(storm);
        char line[4096];
        for (int i = 1; i <= 17713; ++i) assert(fgets(line,sizeof(line),storm));
        for (int i = 0; i < 1436; ++i) { assert(fgets(line,sizeof(line),storm)); log_line(m.ring,"storm","info",line); }
        fclose(storm);
        usleep(100000);
        log_line(m.ring,"storm","info","storm end");
        unsigned count = 0; bool limited = false;
        while (ring_next(m.ring,&seq,&l) == 1) { ++count; if (strstr(l.text,"rate-limited") && !strstr(l.text,"rate-limited 0 ")) limited=true; }
        assert(count < 400 && limited);
    }
    signal(SIGCHLD,SIG_IGN);
    int mirror[2];
    assert(!pipe(mirror));
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        close(mirror[0]);
        assert(dup2(mirror[1],STDERR_FILENO) == STDERR_FILENO);
        close(mirror[1]);
        assert(!ps5log_init("frontend",19530));
        ps5log("logger test line");
        ps5log_ring("logger TCP-only line");
        ps5log_flush_wait(400);
        _exit(0);
    }
    close(mirror[1]);
    log_follow(&m,19530,pid,NULL);
    assert(ring_next(m.ring,&seq,&l) == 1 && !strcmp(l.text,"logger test line"));
    assert(ring_next(m.ring,&seq,&l) == 1 && !strcmp(l.text,"logger TCP-only line"));
    char copied[256];
    size_t used = 0;
    ssize_t n;
    while ((n = read(mirror[0],copied+used,sizeof(copied)-1-used)) > 0) used += (size_t)n;
    assert(n == 0 && used < sizeof(copied)-1);
    copied[used] = 0;
    assert(strstr(copied,"logger test line") && !strstr(copied,"logger TCP-only line"));
    close(mirror[0]);
    ring_destroy(m.ring);
    return 0;
}
