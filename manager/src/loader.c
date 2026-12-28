/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "session.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <regex.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

int loader_request(const char *blob, const char *config)
{
    unsigned char b[128];
    int fd = open(blob,O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return -1;
    int rc = fd_read(fd,b,sizeof(b));
    close(fd);
    if (rc) return -1;
    if (memcmp(b,"PS5BLB1",8) || memcmp(b+8,"\1\0\1\0\200\0\0\0",8)) { errno = EINVAL; return -1; }
    char line[] = "mode=core stage=2 prepare=1 digest=0000000000000000000000000000000000000000000000000000000000000000\n";
    size_t offset = (size_t)(strstr(line,"digest=")-line)+7;
    const char *hex = "0123456789abcdef";
    for (size_t i = 0; i < 32; ++i) {
        line[offset+2*i] = hex[b[96+i] >> 4]; line[offset+2*i+1] = hex[b[96+i] & 15];
    }
    return atomic_write(config,line,sizeof(line)-1,0600);
}

static bool data_line(const char *s)
{
    static const char *const names[] = {"ring","ring-header","ring0","ring0-header","klog-pre","klog-post","sys-buf"};
    size_t n = strcspn(s," ");
    bool found = false;
    for (size_t i = 0; i < sizeof(names)/sizeof(*names); ++i)
        if (strlen(names[i]) == n && !memcmp(s,names[i],n)) { found = true; break; }
    if (!found) return false;
    s += n;
    const char hex[] = "0123456789abcdef";
    if (strncmp(s," off=",5) || strspn(s+5,hex) != 16 || strncmp(s+21," len=",5) || strspn(s+26,hex) != 4 || s[30] != ' ') return false;
    unsigned long bytes = strtoul(s+26,NULL,16);
    return bytes <= 4096 && strlen(s+31) == 2*bytes && strspn(s+31,hex) == 2*bytes;
}

static bool result_line(const char *s, AckResult *out)
{
    const char *prefix = "PHASE3_RESULT status=";
    if (strncmp(s,prefix,strlen(prefix))) return false;
    s += strlen(prefix);
    const char *digit = s+(*s=='-');
    if (*digit<'0' || *digit>'9') return false;
    char *end;
    errno = 0;
    long status = strtol(s,&end,10);
    if (errno || status < INT_MIN || status > INT_MAX || strncmp(end," pid=",5)) return false;
    s = end+5;
    if (*s < '0' || *s > '9') return false;
    long pid = strtol(s,&end,10);
    if (errno || pid <= 0 || pid > INT_MAX || (*end && *end != ' ')) return false;
    *out = (AckResult){.pid = (pid_t)pid,.status = (int)status};
    return true;
}

/* "Wait for the PC log collector": the loader accepts exactly one client, from
 * this PS5 only, on TCP 9634 and then closes its listener: a connection is the
 * order to launch. Once it has accepted the manager, the
 * manager listens on 9634 itself for the PC's existing loader collector
 * (ps5/loader_ack_collector.py, which keeps retrying 9634) and relays every
 * loader line to it, acknowledging the loader only after the PC's K. If the PC
 * does not connect in time or goes away, the manager acknowledges alone. */
int loader_accept_pc(Ring *ring, unsigned port, unsigned wait_ms)
{
    int fd = http_listen("0.0.0.0",port);
    if (fd < 0) {
        if (ring) log_line(ring,"manager","error","Could not listen for the PC loader collector on TCP 9634");
        return -1;
    }
    if (ring) log_line(ring,"manager","info","Waiting for the PC loader collector on TCP 9634");
    struct pollfd p = {fd,POLLIN,0};
    int pc = poll(&p,1,(int)wait_ms) > 0 ? accept(fd,NULL,NULL) : -1;
    close(fd);
    if (pc < 0) {
        if (ring) log_line(ring,"manager","error","No PC loader collector connected; the manager acknowledges the loader on its own");
        return -1;
    }
    fcntl(pc,F_SETFD,FD_CLOEXEC);
    struct timeval timeout = {.tv_sec = 2};
    setsockopt(pc,SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof(timeout));
    if (ring) log_line(ring,"manager","info","PC loader collector connected");
    return pc;
}

static void pc_forward(Ring *ring, int *pc, const char *line, bool terminal, unsigned silence_ms)
{
    if (*pc < 0) return;
    bool ok = !fd_write(*pc,line,strlen(line)) && !fd_write(*pc,"\n",1);
    if (ok && !terminal) {
        struct pollfd p = {*pc,POLLIN,0};
        char k = 0;
        ok = poll(&p,1,(int)silence_ms) > 0 && read(*pc,&k,1) == 1 && k == 'K';
    }
    if (ok) return;
    if (ring) log_line(ring,"manager","error","The PC loader collector stopped acknowledging; the manager acknowledges the loader on its own");
    close(*pc); *pc = -1;
}

/* The loader calls the previous session's core FINI again while that core is still stopping (kernel tree ps5/loader-patches/standalone-99zsr-fini-retry.patch):
 * "reinit-fini-wait a=<call> b=<calls>" before each wait, "reinit-finalized" once it stopped.  The launch page shows the wait as the status message. */
static void fini_wait_status(Manager *m, const char *line)
{
    static const char wait[] = "PHASE3_ACK reinit-fini-wait a=", done[] = "PHASE3_ACK reinit-finalized ", aside[] = "PHASE3_ACK old-core-aside ";
    bool waiting = !strncmp(line,wait,sizeof(wait)-1);
    if (!m || (!waiting && strncmp(line,done,sizeof(done)-1) && strncmp(line,aside,sizeof(aside)-1))) return;
    pthread_mutex_lock(&m->lock);
    if (waiting) {
        unsigned long long call = strtoull(line+sizeof(wait)-1,NULL,16), calls = strtoull(line+sizeof(wait)-1+16+3,NULL,16);
        snprintf(m->message,sizeof(m->message),"Waiting for the previous Linux session to finish stopping (check %llu of %llu)…",call+1,calls);
    } else {
        m->message[0] = 0;
    }
    pthread_mutex_unlock(&m->lock);
}

int loader_collect(Manager *m,Ring *ring,unsigned port,int *pc_fd,bool want_pc,unsigned connect_ms,unsigned silence_ms,AckResult *out,char error[IO_ERROR])
{
    *out = (AckResult){0};
    const char *problem = "Could not connect to the resident loader";
    int result = -1, fd = -1, pc = *pc_fd;
    regex_t marker;
    bool compiled = false;
    if (regcomp(&marker,"^PHASE3_ACK [A-Za-z0-9_-]+ a=[0-9a-f]{16} b=[0-9a-f]{16}$",REG_EXTENDED | REG_NOSUB)) {
        problem = "Could not prepare loader acknowledgment validation";
        goto done;
    }
    compiled = true;
    uint64_t limit = mono_ms()+connect_ms;
    do {
        fd = loop_connect(port,100);
        if (fd >= 0) break;
        poll(NULL,0,50);
    } while (mono_ms() < limit);
    if (fd < 0) goto done;
    if (ring) log_line(ring,"loader","info","CONNECTED");
    if (want_pc && pc < 0) pc = loader_accept_pc(ring,port,20000);
    struct timeval timeout = {.tv_sec = 2};
    setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof(timeout));
    limit = mono_ms()+silence_ms;
    char b[8300];
    size_t used = 0;
    for (;;) {
        uint64_t now = mono_ms();
        struct pollfd p = {fd,POLLIN,0};
        problem = "Loader silence timeout";
        if (now >= limit || poll(&p,1,(int)(limit-now)) <= 0) goto done;
        ssize_t n = read(fd,b+used,sizeof(b)-used-1);
        problem = "Loader ended before reporting a result";
        if (n <= 0) goto done;
        used += (size_t)n;
        char *start = b, *end;
        while ((end = memchr(start,'\n',used-(size_t)(start-b)))) {
            *end = 0;
            bool terminal = result_line(start,out);
            bool regular = !terminal && !regexec(&marker,start,0,NULL,0);
            bool raw = !terminal && !regular && !strncmp(start,"PHASE3_ACK ",11) && data_line(start+11);
            problem = "Malformed acknowledgment from the loader";
            if (strlen(start) != (size_t)(end-start) || (!terminal && !regular && !raw)) goto done;
            if (!raw && ring) log_line(ring,"loader",terminal && out->status ? "error" : "info",start);
            else if (raw) log_relay_raw(ring,"loader",start);
            if (regular) fini_wait_status(m,start);
            pc_forward(ring,&pc,start,terminal,silence_ms);
            if (terminal) { result = 0; goto done; }
            problem = "Could not acknowledge the loader marker";
            if (fd_write(fd,"K",1)) goto done;
            limit = mono_ms()+silence_ms;
            start = end+1;
        }
        if (start != b) { used -= (size_t)(start-b); memmove(b,start,used); }
        if (used == sizeof(b)-1) { problem = "Oversize acknowledgment from the loader"; goto done; }
    }
done:
    if (fd >= 0) close(fd);
    *pc_fd = pc;   /* the PC stays connected: the manager keeps forwarding its log to it */
    if (result && ring) log_line(ring,"loader","error",problem);
    if (compiled) regfree(&marker);
    if (result) snprintf(error,IO_ERROR,"%s",problem);
    return result;
}
