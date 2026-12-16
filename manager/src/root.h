/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef INNEROS_ROOT_H
#define INNEROS_ROOT_H
#include "installs.h"

#define IO_ROOT_IMAGE "root.img"
#define IO_ROOT_STRIPES "root"
#define IO_ROOT_SETS "root_sets"

bool root_sets_valid(json_object *sets, uint64_t gib);
json_object *root_single_set(uint64_t gib);
int root_recipe(char *text, size_t capacity, const char *dir, json_object *sets, size_t *parts);
int root_check_fit(const char *dir, json_object *sets);
int root_create(const char *dir, uint64_t gib, bool striped);
int root_grow(const char *dir, json_object *cfg, uint64_t add_gib, const char *yaml, const char **step);
int root_convert(const char *dir, json_object *cfg, const char *yaml, const char **step);
int root_remove(const char *dir);
int root_written_path(char out[PATH_MAX], const char *dir);           /* <dir>/root.written: the root disk's 'written' sidecar */
int root_part_list(const char *dir, json_object *sets, uint64_t gib, PaList *list);   /* sets NULL: the single legacy image of gib GiB */
int root_preallocate(Manager *m, const char *name, const char *dir, json_object *sets, uint64_t gib, bool existing);

typedef struct RootDisk RootDisk;
RootDisk *root_open(const char *dir, json_object *sets, uint64_t size, bool writable);
void root_close(RootDisk *disk);
int root_sync(const RootDisk *disk);
int root_read(const RootDisk *disk, uint64_t at, void *buf, size_t len);
int root_write(const RootDisk *disk, uint64_t at, const void *buf, size_t len);
typedef int (*RootExtent)(void *ctx, uint64_t at, uint64_t len);
int root_scan(const RootDisk *disk, unsigned char *buf, size_t cap, RootExtent visit, void *ctx);
#endif
