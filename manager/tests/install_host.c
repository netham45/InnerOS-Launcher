/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "installs.h"
#include <assert.h>
#include <string.h>

int main(int argc, char **argv)
{
    assert(memory_valid(5,4096) && memory_valid(6,4608) && memory_valid(10,512));
    assert(!memory_valid(6,4610) && !memory_valid(11,0) && !memory_valid(0,4096) && !memory_valid(5,4095));
    /* the default split (7 GiB, the 3584 MiB the budget leaves) and the budget's edge */
    assert(memory_valid(MEMORY_DEFAULT_RAM_GIB, MEMORY_BUDGET_MIB - MEMORY_DEFAULT_RAM_GIB * 1024));
    assert(!memory_valid(MEMORY_DEFAULT_RAM_GIB, MEMORY_BUDGET_MIB - MEMORY_DEFAULT_RAM_GIB * 1024 + 2));
    assert(memory_valid(7,3584) && !memory_valid(7,3586) && memory_valid(10,512) && !memory_valid(10,514));
    assert(argc == 4);
    if (!strcmp(argv[1],"hash")) {
        char out[128]; assert(!sha512crypt(argv[2],argv[3],out)); puts(out); return 0;
    }
    assert(!strcmp(argv[1],"result"));
    char error[IO_ERROR];
    json_object *c = json_file(argv[2]), *s = json_object_new_object();
    assert(c);
    int rc = provision_result(c,s,error);
    const char *state = string_field(s,"state");
    assert(state && !strcmp(state,argv[3]));
    if (!rc && ostree_boot(field(s,"boot"))) {
        char recipe[2048], args[256];
        assert(ostree_recipe(field(s,"boot"),recipe,sizeof(recipe),args) > 0);
        assert(strstr(recipe,"xmount.6=0x400|0|tmpfs|tmpfs|/newroot/run|mode=0755\n"));
        puts(args); fputs(recipe,stdout);
    }
    json_object_put(c); json_object_put(s);
    return 0;
}
