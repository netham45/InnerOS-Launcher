/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The requests a new bundle sends to the manager that is running: the exact bytes, and that only a 202 from a manager (X-InnerOS-Manager) counts as accepted. */
#include "upgrade_request.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

struct fake { int fd; const char *reply; char got[600]; };

static void *serve(void *arg)
{
    struct fake *f = arg;
    size_t n = 0;
    ssize_t k;

    while (!strstr(f->got, "\r\n\r\n") || (strstr(f->got, "Content-Length: 14") && !strstr(f->got, "}")))
        if ((k = read(f->fd, f->got + n, sizeof(f->got) - n - 1)) <= 0) break; else f->got[n += (size_t)k] = 0;
    (void)!write(f->fd, f->reply, strlen(f->reply));
    return NULL;
}

static int ask(int which, const char *reply, char *seen)
{
    int sv[2];
    pthread_t t;
    struct fake f = {.reply = reply};
    int rc;

    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    f.fd = sv[1];
    assert(!pthread_create(&t, NULL, serve, &f));
    rc = which == 0 ? manager_request_upgrade(sv[0]) : manager_request_session_end(sv[0], which == 2);
    close(sv[0]);
    pthread_join(t, NULL);
    close(sv[1]);
    strcpy(seen, f.got);
    return rc;
}

int main(void)
{
    static const char ok[] = "HTTP/1.1 202 Accepted\r\nX-InnerOS-Manager: 1\r\nContent-Length: 2\r\n\r\n{}";
    char seen[600];

    assert(ask(0, ok, seen) == 0);
    assert(!strncmp(seen, "POST /api/upgrade HTTP/1.1\r\n", 28) && strstr(seen, "X-InnerOS: 1\r\n") && strstr(seen, "{\"defer\":true}"));
    assert(ask(1, ok, seen) == 0);
    assert(!strncmp(seen, "POST /api/shutdown HTTP/1.1\r\n", 29) && strstr(seen, "Content-Length: 0\r\n"));
    assert(ask(2, ok, seen) == 0);
    assert(!strncmp(seen, "POST /api/force HTTP/1.1\r\n", 26));
    assert(ask(1, "HTTP/1.1 409 Conflict\r\nX-InnerOS-Manager: 1\r\n\r\n", seen) == -1);           /* no session: refused, not an error for the caller to act on */
    assert(ask(0, "HTTP/1.1 202 Accepted\r\n\r\n", seen) == -1);                                   /* a 202 from something that is not the manager */
    puts("upgrade_request_host: ok");
    return 0;
}
