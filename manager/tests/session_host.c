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
    if (loader_collect(NULL,(unsigned)atoi(argv[2]),&pc,false,argv[3],300,250,&a,error)) {
        puts(error); return 1;
    }
    printf("%d %d\n",a.status,(int)a.pid);
    return 0;
}
