/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef INNEROS_BUNDLE_H
#define INNEROS_BUNDLE_H
#include <sys/types.h>

typedef struct {
    const char *name;
    const unsigned char *start, *end;
    mode_t mode;
    const char *sha256;
} Resource;
extern const char bundle_build_tags[];
extern const Resource resources[];
int extract_resource(const char *root, const Resource *r); /* -1 error; 0 same; 1 replaced */
#endif
