/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Payload entry point for prealloc_probe.c, included below with its main renamed (one translation unit).
 *
 * The PS5 payload loader starts an ELF without arguments, so the command line comes from a file the user writes
 * first: ARGS_FILE holds one line, "DIR command [options]", exactly the arguments the probe documents
 * (for example "/user/pp-test priv" or "/user/pp-test fill -w 2 -g 8"). Without that file the payload prints its
 * usage and exits 2 without touching any disk. Nothing in the launcher starts this payload. */
#define main prealloc_probe_main
#include "prealloc_probe.c"
#undef main

#define ARGS_FILE "/data/inneros/probe/prealloc.args"
#define MAX_ARGS 32

int main(int argc, char **argv)
{
    if (argc > 1) return prealloc_probe_main(argc, argv);   /* host or manual run */
    static char line[1024];
    FILE *f = fopen(ARGS_FILE, "r");
    if (!f || !fgets(line, sizeof(line), f)) {
        if (f) fclose(f);
        fprintf(stderr, "prealloc-probe: write one line \"DIR priv|matrix|scale|extent|fill|verify|clean [options]\" to "
                ARGS_FILE ", then send this payload again. Nothing was run.\n");
        return 2;
    }
    fclose(f);
    char *args[MAX_ARGS + 1] = { argv[0] };
    int n = 1;
    for (char *save, *t = strtok_r(line, " \t\r\n", &save); t; t = strtok_r(NULL, " \t\r\n", &save)) {
        if (n == MAX_ARGS) { fprintf(stderr, "prealloc-probe: too many arguments in " ARGS_FILE "\n"); return 2; }
        args[n++] = t;
    }
    args[n] = NULL;
    return prealloc_probe_main(n, args);
}
