/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef INNEROS_PS5_USER_H
#define INNEROS_PS5_USER_H
#include <stdint.h>

/* libSceUserService returns four signed 32-bit IDs in its login list. */
static inline int32_t ps5_select_user(int (*foreground)(int32_t *),
                                     int (*login_list)(int32_t [4]), int32_t *foreground_id)
{
    *foreground_id = -1;
    if (foreground(foreground_id)) *foreground_id = -1;
    if (*foreground_id >= 0 && *foreground_id != 0xff) return *foreground_id;

    int32_t users[4] = {-1,-1,-1,-1}, selected = -1;
    if (login_list(users)) return -1;
    for (unsigned i = 0; i < 4; ++i) {
        if (users[i] < 0 || users[i] == 0xff) continue;
        if (selected >= 0) return -1;
        selected = users[i];
    }
    return selected;
}
#endif
