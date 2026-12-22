/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef INNEROS_USB_H
#define INNEROS_USB_H
#include "inneros.h"

/* usbipd (bin/usbipd.elf, from the inneros-usbipd repository) exports the PS5's
 * USB devices to Linux over USB/IP. The manager only stores the rules, starts
 * the helper and talks to it over a loopback control connection; one thread
 * owns that connection, so a missing, hung or dead helper never delays a
 * request or a session. The helper exits, releasing every device, when the
 * connection closes. */
#ifndef IO_USB_CONTROL_PORT
#define IO_USB_CONTROL_PORT 9643   /* 9641 is the manager's log relay */
#endif
#define IO_USB_PORT 3240           /* USB/IP, the port the core connects to */
#define IO_USB_RULES 32

void usb_serve(Manager *m);
/* A session of install id starts, or with "" the running one ended. */
void usb_session(const char *id);
/* The rules of install id were saved. */
void usb_rules_changed(const char *id);
void usb_wake(void);               /* usb.enabled changed */
bool usb_api(Manager *m, Http *r);
#endif
