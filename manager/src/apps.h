/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef INNEROS_APPS_H
#define INNEROS_APPS_H
#include "installs.h"

#define IO_PINS 32
#define IO_APP_ID 255
#define IO_APP_NAME 96

/* What a pin starts: "desktop" (app: its .desktop file, relative to the applications folder it is in), "steam" or "steam-flatpak" (app: the game's number). */
bool app_valid(const char *kind, const char *app);
/* The programs in the installation's menu and its Steam games, read from its disk: [{kind, app, name, source, icon}]. */
json_object *apps_list(Manager *m, const char *id, char error[IO_ERROR]);
/* The program's own icon, a PNG, JPEG or SVG; *type is its content type. NULL with an empty error: it has none. */
char *app_icon(Manager *m, const char *id, const char *kind, const char *app, size_t *size, const char **type, char error[IO_ERROR]);

/* Pins: programs with a tile of their own on the PS5's dashboard, kept in the installation's configuration. */
bool pins_valid(json_object *pins, char error[IO_ERROR]);
bool pins_api(Manager *m, Http *r);
/* The first free title from prefix ("INOS1", "INOS2") and four digits. */
int title_allocate(Manager *m, const char *prefix, char title[10]);
int pins_remove_tiles(Manager *m, json_object *install);
/* What /api/status says about the last pin that was started, or NULL. */
json_object *pin_status(void);
#endif
