/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "installs.h"
#include "digest.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char cfg_magic[] = "INNEROS-CONFIG-RAW 1 ", result_magic[] = "INNEROS-RESULT-RAW 1 ";

static void sha_hex(const char *s, size_t n, char out[65])
{
    static const char hex[] = "0123456789abcdef";
    unsigned char d[32]; hash256(s,n,d);
    for (size_t i = 0; i < 32; ++i) { out[2*i] = hex[d[i]>>4]; out[2*i+1] = hex[d[i]&15]; }
    out[64] = 0;
}

static int frame_write(const char *path, const char *magic, const char *s, size_t n)
{
    if (!n || n > RAW_LIMIT) { errno = EFBIG; return -1; }
    char header[64];
    size_t h = (size_t)snprintf(header,sizeof(header),"%s%zu\n",magic,n);
    size_t padded = (n+h+511)&~(size_t)511;
    char *b = calloc(1,padded);
    if (!b) return -1;
    memcpy(b,header,h); memcpy(b+h,s,n);
    int rc = atomic_write(path,b,padded,0600);
    clear_bytes(b,padded); free(b);
    return rc;
}

static json_object *frame_read(const char *path, const char *magic, char digest[65])
{
    int fd = open(path,O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return NULL;
    char header[64];
    json_object *o = NULL;
    ssize_t got = pread(fd,header,sizeof(header),0);
    if (got <= 0) goto end;
    char *newline = memchr(header,'\n',(size_t)got);
    size_t prefix = strlen(magic);
    if (!newline || newline-header <= (ptrdiff_t)prefix || memcmp(header,magic,prefix) || header[prefix] < '1' || header[prefix] > '9') goto end;
    *newline = 0;
    const char *s = header+prefix;
    if (strspn(s,"0123456789") != strlen(s)) goto end;
    errno = 0;
    unsigned long n = strtoul(s,NULL,10);
    if (errno || !n || n > RAW_LIMIT || lseek(fd,newline-header+1,SEEK_SET) < 0) goto end;
    char *json = malloc(n);
    if (!json) goto end;
    if (!fd_read(fd,json,n)) {
        o = strict_json(json,n);
        if (o && digest) sha_hex(json,n,digest);
    }
    clear_bytes(json,n); free(json);
end:
    close(fd);
    return o;
}

int provision_config(json_object *install, const char *password, bool autologin_field, const char *dir)
{
    char hash[128], path[PATH_MAX];
    if (password_hash(password,hash)) return -1;
    json_object *c = json_object_new_object(), *u = json_object_new_object(), *t = json_object_new_object();
    json_object *distro = field(install,"distro"), *user = field(install,"user");
    /* Sorted keys and explicit defaults reproduce config.py's normalized
     * json.dumps(sort_keys=True,separators=(',',':'),ensure_ascii=True).
     * The create API accepts only ASCII fields in this device payload. */
#define ADD(o,k,v) json_object_object_add(o,k,v)
    ADD(c,"hostname",json_object_get(field(install,"hostname")));
    ADD(c,"on_success",json_object_new_string("poweroff"));
    ADD(c,"packages",json_object_get(field(distro,"packages")));
    ADD(c,"profile",json_object_get(field(distro,"profile")));
    if (field(distro,"release")) ADD(c,"release",json_object_get(field(distro,"release")));
    ADD(c,"schema_version",json_object_new_int(1));
    ADD(t,"allow_format",json_object_new_boolean(true)); ADD(t,"device",json_object_new_string("/dev/vdc"));
    ADD(c,"target",t); ADD(c,"timezone",json_object_get(field(install,"timezone")));
    ADD(u,"admin",json_object_get(field(user,"admin")));
    /* Installers without the field reject it. */
    if (autologin_field) ADD(u,"autologin",json_object_new_boolean(json_object_get_boolean(field(user,"autologin"))));
    ADD(u,"name",json_object_get(field(user,"name")));
    ADD(u,"password_hash",json_object_new_string(hash));
    ADD(u,"ssh_authorized_keys",json_object_get(field(user,"ssh_authorized_keys")));
    ADD(c,"user",u);
#undef ADD
    clear_bytes(hash,sizeof(hash));
    size_t n;
    const char *json = json_object_to_json_string_length(c,JSON_C_TO_STRING_PLAIN|JSON_C_TO_STRING_NOSLASHESCAPE,&n);
    int rc = path_make(path,dir,"config.raw") || frame_write(path,cfg_magic,json,n) ||
        path_make(path,dir,"result.raw") || image_allocate(path,RAW_RESULT_BYTES,NULL) ? -1 : 0;
    json_object_put(c);
    return rc;
}

static bool ostree_path(const char *path, bool root)
{
    if (!path || strncmp(path,"/ostree/deploy/",15) || strlen(path)>200 || strstr(path,"..") || strstr(path,"//") ||
        strspn(path,"/abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") != strlen(path)) return false;
    size_t len = strlen(path);
    return root ? strstr(path+15,"/deploy/") != NULL : len>4 && !strcmp(path+len-4,"/var");
}

bool ostree_arg(const char *options, char argv[256])
{
    const char *s = options;
    if (!s) return false;
    bool found = false;
    while (*s) {
        s += strspn(s," \t");
        size_t n = strcspn(s," \t");
        if (n > 7 && !strncmp(s,"ostree=",7)) {
            if (found || n >= 256 || strncmp(s+7,"/ostree/boot.",13) ||
                strspn(s+7,"/abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") != n-7) return false;
            memcpy(argv,s,n); argv[n] = 0;
            if (strstr(argv,"..") || strstr(argv,"//")) return false;
            found = true;
        }
        s += n;
    }
    return found;
}

bool ostree_boot(json_object *boot)
{
    const char *method = string_field(boot,"method"); char argv[256];
    return method && !strcmp(method,"ostree") && ostree_path(string_field(boot,"root"),true) &&
        ostree_path(string_field(boot,"var"),false) && ostree_arg(string_field(boot,"options"),argv);
}

int ostree_recipe(json_object *boot, char *text, size_t size, char cmdline[256])
{
    if (!ostree_boot(boot) || !ostree_arg(string_field(boot,"options"),cmdline)) return -1;
    const char *root = string_field(boot,"root"), *var = string_field(boot,"var");
    int n = snprintf(text,size,"newroot=/newroot\n"
        "xmount.0=0x401|0|/root%s/.ostree.cfs|erofs|/cfsroot-lower|ro\n"
        "xmount.1=0x401|0|overlay|overlay|/newroot|lowerdir=/cfsroot-lower::/root/ostree/repo/objects,redirect_dir=on,metacopy=on\n"
        "xmount.2=0x100|0|/root%s/etc||/newroot/etc|\n"
        "xmount.3=0x100|0|/root%s||/newroot/var|\n"
        "xmount.4=0x100|0|/root||/newroot/sysroot|\n"
        "xmount.5=0x100|0|/root/boot||/newroot/boot|\n"
        "xmount.6=0x400|0|tmpfs|tmpfs|/newroot/run|mode=0755\n",root,root,var);
    return n < 0 || (size_t)n >= size ? -1 : n;
}

int provision_result(json_object *install, json_object *state, char error[IO_ERROR])
{
    const char *dir = string_field(field(install,"storage"),"dir");
    const char *selected = string_field(field(install,"distro"),"profile");
    char path[PATH_MAX], digest[65];
    path_make(path,dir,"config.raw");
    json_object *c = frame_read(path,cfg_magic,digest);
    path_make(path,dir,"result.raw");
    json_object *r = frame_read(path,result_magic,NULL);
    const char *profile = string_field(r,"profile"), *status = string_field(r,"state"), *hash = string_field(r,"config_sha256");
    const char *reported = string_field(r,"error"), *os = string_field(field(r,"os_release"),"ID");
    json_object *boot = field(r,"boot");
    const char *method = string_field(boot,"method");
    bool ver = json_object_is_type(field(r,"schema_version"),json_type_int) && json_object_get_int(field(r,"schema_version")) == 1;
    bool ok = c && ver && status && !strcmp(status,"complete") && profile && !strcmp(profile,selected) &&
        hash && !strcmp(hash,digest) && os && *os &&
        (method && !strcmp(method,"ostree") ? ostree_boot(boot) :
         method && !strcmp(method,"direct") && strcmp(selected,"bazzite"));
    json_object_object_add(state,"state",json_object_new_string(ok ? "complete" : "failed"));
    if (ok) {
        json_object_object_add(state,"boot",json_object_get(boot));
        json_object_object_add(state,"os_release",json_object_get(field(r,"os_release")));
        json_object_object_add(state,"autologin",json_object_new_boolean(json_object_get_boolean(field(field(install,"user"),"autologin"))));
        json_object_object_del(state,"error");
    } else {
        snprintf(error,IO_ERROR,"%s",ver && status && !strcmp(status,"failed") && reported ? reported : "Provisioner did not return a matching complete result");
        json_object_object_add(state,"error",json_object_new_string(error));
    }
    json_object_put(c); json_object_put(r);
    return ok ? 0 : -1;
}
