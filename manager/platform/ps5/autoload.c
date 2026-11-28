/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "session.h"
#include "console.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Payload Manager v0.5.2 include/pldmgr.h and src/{autoload,payload_mgr}.c.
 * Its list resolves by basename, recursively below /data/pldmgr. A link in
 * that search path keeps the one manager ELF in /data/inneros upgradeable. */
#define PM "/data/pldmgr"
#define CONFIG PM "/pldmgr_config.txt"
#define LIST PM "/autoload.txt"
#define LINK PM "/payloads/" AUTOLOAD_EXE
#define TARGET IO_ROOT "/bin/" AUTOLOAD_EXE
#define CONFIG_KEY "AUTOLOAD_ENABLED="
#define LIMIT 65536

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static bool listed(const char *line, size_t len)
{
    return len == sizeof(AUTOLOAD_EXE)-1 && !memcmp(line,AUTOLOAD_EXE,len);
}

static size_t text_length(const char *s)
{
    size_t n = strcspn(s,"\n");
    return n && s[n-1]=='\r' ? n-1 : n;
}

static size_t raw_length(const char *s)
{
    size_t n = strcspn(s,"\n");
    return n + (s[n]=='\n');
}

static bool owned_link(void)
{
    char b[sizeof(TARGET)+1];
    ssize_t n = readlink(LINK,b,sizeof(b));
    return n == sizeof(TARGET)-1 && !memcmp(b,TARGET,sizeof(TARGET)-1);
}

static char *last_config(char *text)
{
    char *value = NULL;
    for (char *line=text;*line;line+=raw_length(line))
        if (!strncmp(line,CONFIG_KEY,sizeof(CONFIG_KEY)-1)) value = line+sizeof(CONFIG_KEY)-1;
    return value;
}

static char *load(const char *path)
{
    size_t len;
    char *s = read_small(path,LIMIT,&len);
    if (!s && errno==ENOENT) return calloc(1,1);
    if (s && memchr(s,0,len)) { free(s); errno=EINVAL; return NULL; }
    return s;
}

static int set_global(const char *old)
{
    char *b = malloc(strlen(old)+sizeof(CONFIG_KEY)+4);
    if (!b) return -1;
    size_t n = 0;
    for (const char *line=old;*line;line+=raw_length(line)) {
        size_t k = raw_length(line);
        if (strncmp(line,CONFIG_KEY,sizeof(CONFIG_KEY)-1)) { memcpy(b+n,line,k); n+=k; }
    }
    if (n && b[n-1]!='\n') b[n++]='\n';
    memcpy(b+n,CONFIG_KEY "1\n",sizeof(CONFIG_KEY "1\n")-1);
    n += sizeof(CONFIG_KEY "1\n")-1;
    int rc = atomic_write(CONFIG,b,n,0600);
    free(b); return rc;
}

int platform_autoload(int request)
{
    struct stat st;
    if (stat(PM,&st) || !S_ISDIR(st.st_mode)) { errno=ENOTSUP; return -1; }
    pthread_mutex_lock(&lock);
    char *config = load(CONFIG), *list = load(LIST), *b = NULL;
    int rc = -1;
    if (!config || !list) goto end;
    const char *value = last_config(config);
    bool global = value && atoi(value)!=0, found = false;
    for (const char *line=list;*line;line+=raw_length(line)) if (listed(line,text_length(line))) found=true;
    if (request<0) { rc = global && found && owned_link(); goto end; }
    bool enable = request!=0, made_link = false;
    if (!enable && !owned_link()) { rc=0; goto end; }
    if (enable && !owned_link()) {
        if (mkdirs(PM "/payloads",0755) || symlink(TARGET,LINK)) goto end;
        made_link=true;
    }
    if (enable != found) {
        b = malloc(strlen(list)+sizeof(AUTOLOAD_EXE)+2);
        if (!b) goto rollback;
        size_t n=0;
        for (const char *line=list;*line;line+=raw_length(line)) {
            size_t k=raw_length(line);
            if (!listed(line,text_length(line))) { memcpy(b+n,line,k); n+=k; }
        }
        if (enable) {
            if (n && b[n-1]!='\n') b[n++]='\n';
            memcpy(b+n,AUTOLOAD_EXE "\n",sizeof(AUTOLOAD_EXE)); n+=sizeof(AUTOLOAD_EXE);
        }
        if (atomic_write(LIST,b,n,0600)) goto rollback;
    }
    if (enable && !global && set_global(config)) {
        if (!found) atomic_write(LIST,list,strlen(list),0600);
        goto rollback;
    }
    if (!enable && owned_link() && unlink(LINK)) goto end;
    rc = enable;
    goto end;
rollback:
    if (made_link) unlink(LINK);
end:
    free(b); free(config); free(list);
    pthread_mutex_unlock(&lock);
    return rc;
}
