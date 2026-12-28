/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef INNEROS_INSTALLS_H
#define INNEROS_INSTALLS_H
#include "session.h"

#define RAW_LIMIT 1048576
#define RAW_RESULT_BYTES 1049088
int sha512crypt(const char *password, const char *salt, char out[128]);
int password_hash(const char *password, char out[128]);
int provision_config(json_object *install, const char *password, bool autologin_field, const char *dir);
int provision_result(json_object *install, json_object *state, char error[IO_ERROR]);
bool ostree_boot(json_object *boot);
/* The one valid ostree=/ostree/boot.… argument of a kernel command line. */
bool ostree_arg(const char *options, char argv[256]);
int ostree_recipe(json_object *boot, char *text, size_t size, char cmdline[256]);
int image_allocate(const char *path, uint64_t len, Manager *reserve);
int swap_migrate(Manager *m, const char *settings);
int swap_resize(Manager *m, const char *settings, uint64_t gib, char error[IO_ERROR]);
int swap_stripes(const char *dir, uint64_t gib, uint64_t *stripe, uint64_t *part);
typedef struct { size_t count, extra; uint64_t base, unit, part; } StripeGeometry;   /* part: the largest part file the layout allows (IO_STRIPE_PART_MAX or IO_STRIPE_PART_SMALL) */
int stripe_geometry(uint64_t bytes, uint64_t unit, uint64_t part, StripeGeometry *g);
int stripe_new_part(const Manager *m, uint64_t bytes, size_t budget, uint64_t unit, uint64_t *part);   /* part size of a new set within `budget` part files (installs.c) */
static inline uint64_t stripe_part_size(const StripeGeometry *g, size_t part)
{
    return g->base + (part < g->extra ? g->unit : 0);
}
int stripe_fds(size_t count);
int stripe_recipe_set(char *text, size_t capacity, const char *dir, const char *name, uint64_t bytes, uint64_t unit, uint64_t part);
int stripe_validate(const char *dir, const char *prefix, const StripeGeometry *g, bool manifest);
json_object *stripe_layout(uint64_t bytes, uint64_t stripe, uint64_t part);
int stripe_read_layout(json_object *layout, uint64_t *bytes, uint64_t *stripe, uint64_t *part);
int stripe_remove(const char *dir);
int remove_images(const char *path);
int commit_install(Manager *m, const char *id, const char *stage, json_object *cfg, json_object *state);
json_object *install_profiles(Manager *m);
/* The display manager's settings file, or NULL when the bundled installer predates automatic login. */
const char *autologin_config(json_object *profiles, json_object *install);
/* The picture of a distribution; without a profile, of InnerOS itself. */
void install_icon(Manager *m, const char *profile, char path[PATH_MAX]);
bool install_api(Manager *m, Http *r);
int export_install(Manager *m, Http *r, const char *id, bool check, char error[IO_ERROR]);
int import_install(Manager *m, Http *r, char id[64], char error[IO_ERROR]);
#endif
