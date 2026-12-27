/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Reads files out of an installation's disk without mounting it. Never writes. A disk whose Linux is running or was cut off can be
 * read, too: what isn't on the disk yet is missing then, and whatever makes no sense is an error, not a crash. */
#ifndef INNEROS_EXT4_H
#define INNEROS_EXT4_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef int (*Ext4Read)(void *ctx, uint64_t at, void *buf, size_t len);
typedef struct Ext4 Ext4;
typedef struct { uint32_t ino; uint16_t mode; uint64_t size; uint32_t flags; unsigned char block[60]; } Ext4Node;

Ext4 *ext4_open(Ext4Read read, void *ctx, uint64_t size);
void ext4_close(Ext4 *fs);
/* The system's root is this directory (an OSTree deployment), with that one as its /var. */
int ext4_root(Ext4 *fs, const char *root, const char *var);
/* Follows links as the system does. */
int ext4_find(Ext4 *fs, const char *path, Ext4Node *node);
bool ext4_is_dir(const Ext4Node *node);
bool ext4_is_file(const Ext4Node *node);
/* The whole file, NUL-terminated; fails with EFBIG over limit. */
char *ext4_load(Ext4 *fs, const Ext4Node *node, size_t limit, size_t *size);
char *ext4_file(Ext4 *fs, const char *path, size_t limit, size_t *size);
/* Every name in the directory but . and .. until visit returns something else than 0, which is the result; -1 on an error. */
int ext4_list(Ext4 *fs, const char *path, int (*visit)(void *ctx, const char *name), void *ctx);
#endif
