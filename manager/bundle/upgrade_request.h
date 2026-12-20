/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef INNEROS_UPGRADE_REQUEST_H
#define INNEROS_UPGRADE_REQUEST_H
int manager_request_upgrade(int fd);                 /* POST /api/upgrade {"defer":true} on a connected loopback socket: 0 when the manager accepted (202) */
int manager_request_session_end(int fd, int force);  /* POST /api/shutdown (force: /api/force): 0 when accepted */
#endif
