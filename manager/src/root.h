/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef INNEROS_ROOT_H
#define INNEROS_ROOT_H
#include "installs.h"

#define IO_ROOT_IMAGE "root.img"
#define IO_ROOT_STRIPES "root"
#define IO_ROOT_SETS "root_sets"

bool root_sets_valid(json_object *sets, uint64_t gib);
json_object *root_single_set(uint64_t gib, uint64_t part);   /* one set of the whole disk; part: the part size (stripe_new_part) */
int root_recipe(char *text, size_t capacity, const char *dir, json_object *sets, size_t *parts);
int root_check_fit(const char *dir, json_object *sets);
int root_create(const char *dir, uint64_t gib, json_object *sets);   /* sets: the one-set layout of a striped disk, NULL for a single root.img */
size_t root_part_files(json_object *sets);   /* part files of every set */
int root_grow(const char *dir, json_object *cfg, uint64_t add_gib, uint64_t part, const char *yaml, const char **step);
int root_convert(const char *dir, json_object *cfg, uint64_t part, const char *yaml, const char **step);
int root_remove(const char *dir);

typedef struct RootDisk RootDisk;
RootDisk *root_open(const char *dir, json_object *sets, uint64_t size, bool writable);
void root_close(RootDisk *disk);
int root_sync(const RootDisk *disk);
int root_read(const RootDisk *disk, uint64_t at, void *buf, size_t len);
int root_write(const RootDisk *disk, uint64_t at, const void *buf, size_t len);
typedef int (*RootExtent)(void *ctx, uint64_t at, uint64_t len);
int root_scan(const RootDisk *disk, unsigned char *buf, size_t cap, RootExtent visit, void *ctx);
#endif
