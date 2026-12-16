/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef INNEROS_HOSTERR_H
#define INNEROS_HOSTERR_H
#include "inneros.h"
#include "installs.h"

/* Where the part files of the running session's disks are, so that a core `blk hosterr ... op=read` line can be answered with the state of that block in the host file
 * (hole or mapped).  session_recipe registers the disks of each launch; `disk` is the recipe's disk index (0 = vda). */
void hosterr_reset(void);
int hosterr_add_file(unsigned disk, const char *path);
/* A set of striped part files `<dir>/<prefix>-<n>.img`, the next set of the disk. */
int hosterr_add_set(unsigned disk, const char *dir, const char *prefix, const StripeGeometry *g);
/* `text` is a console line.  A core `ps5: blk hosterr disk=vdX ... op=read ...` line is answered with one `hosterr-map` line in the ring (source "manager");
 * returns true when it was one. */
bool hosterr_line(Ring *ring, const char *text);
#endif
