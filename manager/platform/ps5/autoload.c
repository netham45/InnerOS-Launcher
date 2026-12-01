/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "session.h"
#include "console.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Payload Manager 0.6 resolves managed slot keys and checks the canonical
 * ELF path stays in its library. A link to /data/inneros cannot be launched. */
#define PM "/data/pldmgr"
#define CONFIG PM "/pldmgr_config.txt"
#define LIST PM "/autoload.txt"
#define LEGACY_LINK PM "/payloads/" AUTOLOAD_EXE
#define SLOT_NAME "inneros-manager-autoload"
#define SLOT_KEY "local/" SLOT_NAME
#define LOCAL PM "/payloads/local"
#define SLOT LOCAL "/" SLOT_NAME
#define SLOT_EXE SLOT_NAME ".elf"
#define COPY SLOT "/" SLOT_EXE
#define META SLOT "/meta.json"
#define TARGET IO_ROOT "/bin/" AUTOLOAD_EXE
#define CONFIG_KEY "AUTOLOAD_ENABLED="
#define LIMIT 65536
#define LIST_LIMIT 4095

static const char metadata[] =
    "{\"schema\":2,\"kind\":\"local\",\"filename\":\"" SLOT_EXE "\",\"origin\":\"inneros_autoload\"}\n";

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static bool listed(const char *line, size_t len, const char *key, size_t key_len)
{
    while (len && isspace((unsigned char)*line)) { line++; len--; }
    while (len && isspace((unsigned char)line[len-1])) len--;
    return len == key_len && !memcmp(line,key,len);
}

static size_t raw_length(const char *s)
{
    size_t n = strcspn(s,"\n");
    return n + (s[n]=='\n');
}

static bool owned_legacy_link(void)
{
    char b[sizeof(TARGET)+1];
    ssize_t n = readlink(LEGACY_LINK,b,sizeof(b));
    return n == sizeof(TARGET)-1 && !memcmp(b,TARGET,sizeof(TARGET)-1);
}

/* Don't reuse a slot that Payload Manager or the user created independently. */
static int slot_owned(void)
{
    struct stat st;
    if (lstat(SLOT,&st)) return errno == ENOENT ? 0 : -1;
    if (!S_ISDIR(st.st_mode)) { errno=EEXIST; return -1; }
    int fd=open(META,O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
    if (fd<0) {
        if (errno==ENOENT) errno=EEXIST;
        return -1;
    }
    char text[sizeof(metadata)-1];
    int rc=fstat(fd,&st);
    if (!rc) {
        if (!S_ISREG(st.st_mode) || st.st_size!=(off_t)sizeof(text)) { errno=EEXIST; rc=-1; }
        else if (fd_read(fd,text,sizeof(text))) rc=-1;
        else if (memcmp(text,metadata,sizeof(text))) { errno=EEXIST; rc=-1; }
    }
    int saved=errno;
    close(fd);
    if (rc) { errno=saved; return -1; }
    return 1;
}

static bool copy_exists(void)
{
    struct stat st;
    return !lstat(COPY,&st) && S_ISREG(st.st_mode) && st.st_size>0;
}

static int remove_slot(void)
{
    if (unlink(COPY) && errno!=ENOENT) return -1;
    if (unlink(META) && errno!=ENOENT) return -1;
    return rmdir(SLOT) && errno!=ENOTEMPTY && errno!=ENOENT ? -1 : 0;
}

/* Only write to the slot when the installed manager actually changed. */
static int same_payload(int source, off_t size)
{
    int fd = open(COPY,O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
    if (fd<0) return errno==ENOENT ? 0 : -1;
    struct stat st;
    int same = fstat(fd,&st);
    if (!same && !S_ISREG(st.st_mode)) { errno=EINVAL; same=-1; }
    if (!same && st.st_size==size) {
        unsigned char a[8192], b[sizeof(a)];
        same=1;
        while (size>0) {
            size_t n = size>(off_t)sizeof(a) ? sizeof(a) : (size_t)size;
            if (fd_read(source,a,n) || fd_read(fd,b,n)) { same=-1; break; }
            if (memcmp(a,b,n)) { same=0; break; }
            size-=(off_t)n;
        }
    }
    int saved=errno;
    close(fd);
    errno=saved;
    return same;
}

static int copy_payload(void)
{
    int source = open(TARGET,O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
    if (source<0) return -1;
    struct stat st;
    int rc = -1;
    if (fstat(source,&st)) goto end;
    if (!S_ISREG(st.st_mode) || st.st_size<=0) { errno=EINVAL; goto end; }
    int same=same_payload(source,st.st_size);
    if (same) { rc=same>0 ? 0 : -1; goto end; }
    if (lseek(source,0,SEEK_SET)<0) goto end;

    char tmp[] = SLOT "/.manager-XXXXXX";
    int fd=mkstemp(tmp);
    if (fd<0) goto end;
    off_t left=st.st_size;
    unsigned char buf[8192];
    rc=fchmod(fd,0755);
    while (!rc && left>0) {
        size_t n = left>(off_t)sizeof(buf) ? sizeof(buf) : (size_t)left;
        if (fd_read(source,buf,n) || fd_write(fd,buf,n)) rc=-1;
        left-=(off_t)n;
    }
    if (!rc) rc=fsync(fd);
    int saved=errno;
    if (close(fd) && !rc) { rc=-1; saved=errno; }
    if (!rc && (rename(tmp,COPY) || sync_parent(COPY))) { rc=-1; saved=errno; }
    if (rc) unlink(tmp);
    errno=saved;
end: {
        int error=errno;
        close(source);
        errno=error;
        return rc;
    }
}

/* Match Payload Manager's line separators and last valid boolean value. */
static size_t config_line(const char *line)
{
    size_t n=strcspn(line,"\r\n");
    if (line[n]=='\r' && line[n+1]=='\n') return n+2;
    return n+(line[n]!=0);
}

static bool global_enabled(const char *text)
{
    bool enabled=false;
    for (const char *line=text;*line;line+=config_line(line)) {
        if (strncmp(line,CONFIG_KEY,sizeof(CONFIG_KEY)-1)) continue;
        const char *start=line+sizeof(CONFIG_KEY)-1;
        const char *eol=start+strcspn(start,"\r\n");
        while (start<eol && isspace((unsigned char)*start)) start++;
        if (start==eol) continue;
        char *end;
        errno=0;
        long value=strtol(start,&end,10);
        if (!errno && end==eol && (value==0 || value==1)) enabled=value==1;
    }
    return enabled;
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
    for (const char *line=old;*line;) {
        size_t k=config_line(line);
        if (strncmp(line,CONFIG_KEY,sizeof(CONFIG_KEY)-1)) { memcpy(b+n,line,k); n+=k; }
        line+=k;
    }
    if (n && b[n-1]!='\n' && b[n-1]!='\r') b[n++]='\n';
    memcpy(b+n,CONFIG_KEY "1\n",sizeof(CONFIG_KEY "1\n")-1);
    n += sizeof(CONFIG_KEY "1\n")-1;
    int rc;
    if (n>LIMIT) { errno=EFBIG; rc=-1; }
    else rc=atomic_write(CONFIG,b,n,0600);
    free(b); return rc;
}

static int update_autoload(int request, bool refresh)
{
    struct stat st;
    if (stat(PM,&st)) {
        if (refresh && errno==ENOENT) return 0;
        if (errno==ENOENT) errno=ENOTSUP;
        return -1;
    }
    if (!S_ISDIR(st.st_mode)) { errno=ENOTSUP; return -1; }
    pthread_mutex_lock(&lock);
    char *config=NULL, *list=load(LIST), *b=NULL;
    int rc = -1;
    if (!list) goto end;
    if (!refresh && request!=0 && !(config=load(CONFIG))) goto end;
    bool global=config && global_enabled(config), found=false, legacy_found=false;
    bool legacy=request>=0 && owned_legacy_link();
    for (const char *line=list;*line;) {
        size_t n=raw_length(line);
        if (listed(line,n,SLOT_KEY,sizeof(SLOT_KEY)-1)) found=true;
        if (legacy && listed(line,n,AUTOLOAD_EXE,sizeof(AUTOLOAD_EXE)-1)) legacy_found=true;
        line+=n;
    }
    if (refresh && !found && !legacy_found) { rc=0; goto end; }
    int owned=slot_owned();
    if (owned<0) goto end;
    if (request<0) { rc=global && found && owned && copy_exists(); goto end; }

    bool enable=request!=0, created=false, changed=enable!=found || legacy_found;
    if (changed && !(b=malloc(strlen(list)+sizeof(SLOT_KEY)+1))) goto end;
    size_t n=0;
    if (changed) {
        bool written=enable && found;
        for (const char *line=list;*line;line+=raw_length(line)) {
            size_t k=raw_length(line);
            if (legacy_found && listed(line,k,AUTOLOAD_EXE,sizeof(AUTOLOAD_EXE)-1)) {
                /* Preserve the former entry's position relative to delays. */
                if (enable && !written) {
                    memcpy(b+n,SLOT_KEY "\n",sizeof(SLOT_KEY)); n+=sizeof(SLOT_KEY);
                    written=true;
                }
                continue;
            }
            if (!enable && listed(line,k,SLOT_KEY,sizeof(SLOT_KEY)-1)) continue;
            memcpy(b+n,line,k); n+=k;
        }
        if (enable && !written) {
            if (n && b[n-1]!='\n') b[n++]='\n';
            memcpy(b+n,SLOT_KEY "\n",sizeof(SLOT_KEY)); n+=sizeof(SLOT_KEY);
        }
    }
    if (enable) {
        if ((changed ? n : strlen(list))>LIST_LIMIT) { errno=EFBIG; goto end; }
        if (!owned) {
            if (mkdirs(LOCAL,0755) || mkdir(SLOT,0755)) goto end;
            created=true;
            if (atomic_write(META,metadata,sizeof(metadata)-1,0600)) goto rollback;
        }
        if (copy_payload()) goto rollback;
    }
    if (changed && atomic_write(LIST,b,n,0600)) goto rollback;
    if (enable && !refresh && !global && set_global(config)) {
        int error=errno;
        if (changed) atomic_write(LIST,list,strlen(list),0600);
        errno=error;
        goto rollback;
    }
    if (!enable && owned && remove_slot()) goto end;
    if (legacy && unlink(LEGACY_LINK) && errno!=ENOENT) goto end;
    rc=enable;
    goto end;
rollback:
    if (created) {
        int error=errno;
        remove_slot();
        errno=error;
    }
end:
    free(b); free(config); free(list);
    pthread_mutex_unlock(&lock);
    return rc;
}

int platform_autoload(int request)
{
    return update_autoload(request,false);
}

int ps5_autoload_refresh(void)
{
    return update_autoload(1,true);
}
