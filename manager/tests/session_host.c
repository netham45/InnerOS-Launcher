/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "session.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>

int main(int argc, char **argv)
{
    signal(SIGPIPE,SIG_IGN);
    if (argc == 1) {
        const struct {bool incomplete; pid_t recorded; Processes p; int expected;} table[] = {
            {false,0,{0},1}, {false,4,{.loader=4,.loaders=1},0},
            {true,0,{0},1}, {false,4,{0},1}, {false,0,{.loader=4,.loaders=1},0},
            {false,4,{.loader=5,.loaders=1},0}, {true,4,{.loader=4,.loaders=1},0}, {false,4,{.loader=4,.loaders=2},0},
            {false,4,{.loader=4,.loaders=1,.compositor=7,.compositors=1},0}
        };
        for (size_t i=0;i<sizeof(table)/sizeof(*table);++i)
            assert(step_decision(table[i].incomplete,table[i].recorded,table[i].p)==table[i].expected);
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1],"request")) return loader_request(argv[2],argv[3]) ? 1 : 0;
    assert(argc == 4 && !strcmp(argv[1],"ack"));
    AckResult a;
    char error[IO_ERROR];
    int pc = -1;
    if (loader_collect(NULL,(unsigned)atoi(argv[2]),&pc,false,argv[3],300,250,&a,error)) {
        puts(error); return 1;
    }
    printf("%d %d\n",a.status,(int)a.pid);
    return 0;
}
