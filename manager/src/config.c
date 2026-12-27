/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "root.h"
#include "usb.h"
#include "apps.h"
#include <arpa/inet.h>
#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <yaml.h>
const char *const io_pf_names[IO_PF_COUNT] = {
    "core_rec", "core_prof", "core_coord", "comp", "gpud", "radv", "venus", "hcpu", "core_hostwait", "gasp"
};

void profiling_env(char out[IO_PF_ENV_SIZE], unsigned enabled)
{
    char *p = out;
    memcpy(p, "INNEROS_PF=", sizeof("INNEROS_PF=") - 1);
    p += sizeof("INNEROS_PF=") - 1;
    for (unsigned i = 0; i < IO_PF_COUNT; ++i) {
        if (!(enabled & (1U << i))) continue;
        if (p != out + sizeof("INNEROS_PF=") - 1) *p++ = ',';
        size_t len = strlen(io_pf_names[i]);
        memcpy(p, io_pf_names[i], len);
        p += len;
    }
    *p = '\0';
}

bool pf_targets_valid(const char *s)
{
    size_t len = strlen(s);
    if (len > IO_PF_TARGETS_MAX) return false;
    while (*s) {
        size_t n = strspn(s, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-");
        if (!n || (s[n] && s[n] != ',')) return false;
        if (n > IO_PF_TARGET_NAME_MAX) return false;
        s += n + (s[n] == ',');
        if (s[-1] == ',' && !*s) return false;
    }
    return true;
}

bool profiling_targets_env(char out[IO_PF_TARGETS_ENV_SIZE], const char *targets)
{
    if (!*targets) return false;
    snprintf(out, IO_PF_TARGETS_ENV_SIZE, "INNEROS_PF_TARGETS=%s", targets);
    return true;
}


static bool digits(const char *s)
{
    return *s && strspn(s, "0123456789") == strlen(s);
}

typedef struct {
    yaml_parser_t p;
    const char *path;
    char *error;
} Yaml;

static void yaml_error(Yaml *y, size_t line, const char *msg)
{
    if (!*y->error) snprintf(y->error, IO_ERROR, "%s:%zu: %s", y->path, line + 1, msg);
}

static int next(Yaml *y, yaml_event_t *e)
{
    if (yaml_parser_parse(&y->p, e)) return 0;
    yaml_error(y, y->p.problem_mark.line, y->p.problem ? y->p.problem : "invalid YAML");
    return -1;
}

static int parse_node(Yaml *y, yaml_event_t *e, unsigned depth, json_object **out)
{
    size_t line = e->start_mark.line;
    json_object *o = NULL;
    int rc = -1;
    if (depth > 16) goto end;
    if (e->type == YAML_SCALAR_EVENT && !e->data.scalar.anchor && !e->data.scalar.tag) {
        const char *s = (const char *)e->data.scalar.value;
        if (strlen(s) != e->data.scalar.length) goto end;
        if (e->data.scalar.style != YAML_PLAIN_SCALAR_STYLE) o = json_object_new_string(s);
        else if (!strcmp(s, "null")) {}
        else if (!strcmp(s, "true") || !strcmp(s, "false")) o = json_object_new_boolean(*s == 't');
        else if (digits(s)) {
            errno = 0;
            intmax_t n = strtoimax(s, NULL, 10);
            if (errno || (*s == '0' && s[1])) goto end;
            o = json_object_new_int64(n);
        } else o = json_object_new_string(s);
        rc = 0;
    } else if ((e->type == YAML_MAPPING_START_EVENT && !e->data.mapping_start.anchor && !e->data.mapping_start.tag) ||
               (e->type == YAML_SEQUENCE_START_EVENT && !e->data.sequence_start.anchor && !e->data.sequence_start.tag)) {
        bool map = e->type == YAML_MAPPING_START_EVENT;
        o = map ? json_object_new_object() : json_object_new_array();
        for (;;) {
            yaml_event_t item;
            if (next(y, &item)) break;
            if (item.type == (map ? YAML_MAPPING_END_EVENT : YAML_SEQUENCE_END_EVENT)) {
                yaml_event_delete(&item); rc = 0; break;
            }
            json_object *v = NULL;
            if (map) {
                char key[80];
                const char *name = (const char *)item.data.scalar.value;
                json_object *old;
                if (item.type != YAML_SCALAR_EVENT || item.data.scalar.anchor || item.data.scalar.tag ||
                    !item.data.scalar.length || item.data.scalar.length >= sizeof(key) ||
                    strlen(name) != item.data.scalar.length || !strcmp(name, "<<") ||
                    json_object_object_get_ex(o, name, &old)) {
                    yaml_error(y, item.start_mark.line, "invalid or duplicate key");
                    yaml_event_delete(&item); break;
                }
                strcpy(key, name);
                yaml_event_delete(&item);
                if (next(y, &item) || parse_node(y, &item, depth + 1, &v)) break;
                json_object_object_add(o, key, v);
            } else {
                if (parse_node(y, &item, depth + 1, &v)) break;
                json_object_array_add(o, v);
            }
        }
    }
end:
    yaml_event_delete(e);
    if (rc) { json_object_put(o); yaml_error(y, line, "invalid YAML node (tags, anchors and aliases are not supported)"); }
    else *out = o;
    return rc;
}

static int expect(Yaml *y, yaml_event_type_t type)
{
    yaml_event_t e;
    if (next(y, &e)) return -1;
    int rc = e.type == type ? 0 : -1;
    if (rc) yaml_error(y, e.start_mark.line, "expected one YAML document");
    yaml_event_delete(&e);
    return rc;
}

json_object *yaml_parse(const char *path, char error[IO_ERROR])
{
    size_t n;
    *error = 0;
    char *s = read_small(path, 1048576, &n);
    if (!s) { snprintf(error, IO_ERROR, "%s:1: %s", path, strerror(errno)); return NULL; }
    Yaml y = {.path = path, .error = error};
    json_object *o = NULL;
    if (!yaml_parser_initialize(&y.p)) {
        yaml_error(&y,0,"could not initialize the YAML parser");
        free(s);
        return NULL;
    }
    yaml_parser_set_input_string(&y.p, (unsigned char *)s, n);
    yaml_event_t e;
    if (expect(&y, YAML_STREAM_START_EVENT) || expect(&y, YAML_DOCUMENT_START_EVENT) || next(&y, &e) ||
        parse_node(&y, &e, 0, &o) || expect(&y, YAML_DOCUMENT_END_EVENT) || expect(&y, YAML_STREAM_END_EVENT) ||
        !json_object_is_type(o, json_type_object)) {
        yaml_error(&y, 0, "expected a mapping"); json_object_put(o); o = NULL;
    }
    yaml_parser_delete(&y.p);
    free(s);
    return o;
}

/* JSON is a YAML flow document. Keeping one writer also prevents scalar or
 * key injection when a UI value is written back to configuration. */
static bool allowed(json_object *o, const char *keys, char *err, const char *section)
{
    if (!json_object_is_type(o, json_type_object)) { snprintf(err, IO_ERROR, "%s: expected mapping", section); return false; }
    json_object_object_foreach(o, key, value) {
        (void)value;
        size_t n = strlen(key);
        const char *p = keys;
        while (*p) {
            size_t k = strcspn(p, " ");
            if (k == n && !memcmp(p, key, n)) break;
            p += k + (p[k] == ' ');
        }
        if (!*p) { snprintf(err, IO_ERROR, "%s.%s: unknown key", section, key); return false; }
    }
    return true;
}

static bool range(json_object *o, const char *k, int64_t lo, int64_t hi)
{
    json_object *v = field(o, k);
    int64_t n = json_object_get_int64(v);
    return json_object_is_type(v, json_type_int) && n >= lo && n <= hi;
}

static bool safe_text(const char *s, size_t max, bool empty)
{
    if (!s || (!empty && !*s) || strlen(s) > max) return false;
    for (; *s; ++s) if ((unsigned char)*s < 32 || *s == 127) return false;
    return true;
}

static bool pattern(const char *s, const char *chars, size_t max)
{
    return s && *s && strspn(s, chars) == strlen(s) && strlen(s) <= max;
}

static bool seq(json_object *o, const char *k, size_t max, bool packages)
{
    json_object *a = field(o, k);
    if (!json_object_is_type(a, json_type_array) || json_object_array_length(a) > max) return false;
    for (size_t i = 0; i < json_object_array_length(a); ++i) {
        json_object *v = json_object_array_get_idx(a, i);
        if (!json_object_is_type(v, json_type_string)) return false;
        const char *s = json_object_get_string(v);
        if (strlen(s) != (size_t)json_object_get_string_len(v) || !safe_text(s, packages ? 256 : 16384, false)) return false;
        if (packages && (!strchr("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789@", *s) ||
            !pattern(s, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789.+:_@=~-", 256))) return false;
        for (size_t j = 0; j < i; ++j) if (json_object_equal(v, json_object_array_get_idx(a, j))) return false;
    }
    return true;
}

static bool is_null_or_string(json_object *o, const char *k, const char **s)
{
    json_object *v;
    if (!json_object_object_get_ex(o, k, &v)) return false;
    *s = string_field(o, k);
    return !v || *s;
}


bool venus_profile_parse(const char *s, char profile[IO_VENUS_PROFILE_SIZE])
{
    const char *space = " \t\n\r\v\f";
    uint32_t values[4] = {0};
    profile[0] = '\0';
    if (!*s) return true;
    s += strspn(s,space);
    for (size_t i = 0; i < 4; ++i) {
        if (*s < '0' || *s > '9') return false;
        char *end;
        errno = 0;
        uintmax_t v = strtoumax(s,&end,10);
        if (errno == ERANGE || v > UINT32_MAX) return false;
        values[i] = (uint32_t)v;
        s = end + strspn(end,space);
        if (i == 2 && !*s) break;
        if (i < 3 && s == end) return false;
    }
    uint32_t every = values[0], pc = values[1], context = values[2], pool = values[3];
    if (*s || every == 1 || every > 65536 || pc > 1 || pool > 2) return false;
    if (!every && !pc && !pool) return !context;
    if (pool)
        snprintf(profile,IO_VENUS_PROFILE_SIZE,"%" PRIu32 " %" PRIu32 " %" PRIu32 " %" PRIu32,every,pc,context,pool);
    else
        snprintf(profile,IO_VENUS_PROFILE_SIZE,"%" PRIu32 " %" PRIu32 " %" PRIu32,every,pc,context);
    return true;
}

/* "<bus>-<port>[.<port>...]" as USB/IP names a device; it fits a 31-character busid. */
static bool usb_slot(const char *s)
{
    if (strlen(s) > 31) return false;
    size_t n = strspn(s,"0123456789");
    if (!n || s[n] != '-') return false;
    for (s += n+1;; ++s) {
        n = strspn(s,"0123456789");
        if (!n) return false;
        s += n;
        if (!*s) return true;
        if (*s != '.') return false;
    }
}

/* The installation's usb section. Rule meaning (and the exclusions no rule can
 * override) belongs to usbipd; only the shape is checked here. */
static bool usb_rules_valid(json_object *usb, char error[IO_ERROR])
{
    if (!allowed(usb,"rules",error,"usb")) return false;
    json_object *rules = field(usb,"rules");
    if (!json_object_is_type(rules,json_type_array) || json_object_array_length(rules) > IO_USB_RULES) {
        snprintf(error,IO_ERROR,"usb.rules: expected at most %d rules",IO_USB_RULES); return false;
    }
    for (size_t i = 0; i < json_object_array_length(rules); ++i) {
        json_object *rule = json_object_array_get_idx(rules,i), *match = field(rule,"match"), *v;
        char section[48];
        const char *k;
#define CHECK(key, cond) do { k = key; if (!(cond)) goto bad; } while (0)
        snprintf(section,sizeof(section),"usb.rules[%zu]",i);
        if (!allowed(rule,"name enabled match allow_mounted",error,section)) return false;
        /* 63 bytes: usbipd refuses the whole rule set for a longer name. */
        CHECK("name",json_object_is_type(field(rule,"name"),json_type_string) &&
            strlen(string_field(rule,"name")) == (size_t)json_object_get_string_len(field(rule,"name")) &&
            safe_text(string_field(rule,"name"),63,false));
        CHECK("enabled",json_object_is_type(field(rule,"enabled"),json_type_boolean));
        CHECK("allow_mounted",!json_object_object_get_ex(rule,"allow_mounted",&v) || json_object_is_type(v,json_type_boolean));
        snprintf(section,sizeof(section),"usb.rules[%zu].match",i);
        if (!allowed(match,"vid pid serial slot",error,section)) return false;
        json_object_object_foreach(match, key, value) {
            CHECK(key,json_object_is_type(value,json_type_string) &&
                strlen(json_object_get_string(value)) == (size_t)json_object_get_string_len(value));
        }
        const char *vid = string_field(match,"vid"), *pid = string_field(match,"pid"),
            *serial = string_field(match,"serial"), *slot = string_field(match,"slot");
        if (slot ? vid || pid || serial : !vid || !pid) {
            snprintf(error,IO_ERROR,"%s: expected vid and pid (optionally serial), or slot",section); return false;
        }
        if (slot) CHECK("slot",usb_slot(slot));
        else {
            CHECK("vid",strlen(vid) == 4 && strspn(vid,"0123456789abcdefABCDEF") == 4);
            CHECK("pid",strlen(pid) == 4 && strspn(pid,"0123456789abcdefABCDEF") == 4);
            if (serial) {
                size_t n = 0;
                while (serial[n] >= 0x20 && serial[n] < 0x7f) ++n;
                CHECK("serial",n >= 1 && n <= 63 && !serial[n]);
            }
            const char *ids[] = {"vid","pid"};
            for (size_t j = 0; j < 2; ++j) {
                char lower[5];
                const char *s = string_field(match,ids[j]);
                for (size_t c = 0; c < sizeof(lower); ++c) lower[c] = s[c] >= 'A' && s[c] <= 'F' ? s[c]+32 : s[c];
                if (strcmp(s,lower)) json_object_object_add(match,ids[j],json_object_new_string(lower));
            }
        }
#undef CHECK
        continue;
    bad:
        snprintf(error,IO_ERROR,"%s.%s: invalid or missing value",section,k);
        return false;
    }
    return true;
}

int install_validate(json_object *o, const char *root, const char *id, char error[IO_ERROR])
{
    const char *k = "schema", *s;
    const char *letters = "abcdefghijklmnopqrstuvwxyz0123456789-";
#define CHECK(key, cond) do { k = key; if (!(cond)) goto bad; } while (0)
    if (!allowed(o, "schema id name distro hostname timezone user storage memory boot network dashboard venus_profile usb pins", error, "installation")) return -1;
    CHECK("schema", range(o, "schema", 1, 1));
    CHECK("id", valid_id(string_field(o, "id")) && !strcmp(string_field(o, "id"), id));
    CHECK("name", safe_text(string_field(o, "name"), 96, false));
    s = string_field(o, "hostname");
    CHECK("hostname", pattern(s, letters, 63) && *s != '-' && s[strlen(s)-1] != '-');
    s = string_field(o, "timezone");
    CHECK("timezone", pattern(s, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_+/-", 128) && *s != '/');
    json_object *d = field(o, "distro"), *u = field(o, "user"), *st = field(o, "storage"),
                *b = field(o, "boot"), *net = field(o, "network"), *dash = field(o, "dashboard");
    if (!allowed(d, "profile release packages", error, "distro") || !allowed(u, "name admin autologin ssh_authorized_keys", error, "user") ||
        !allowed(st, "location dir disk_gib " IO_ROOT_SETS, error, "storage") ||
        !allowed(b, "extra_cmdline root_part root_opts share_localhost", error, "boot") ||
        !allowed(dash, "title_id", error, "dashboard")) return -1;
    const char *profile = string_field(d, "profile");
    CHECK("distro.profile", profile && (!strcmp(profile,"debian") || !strcmp(profile,"ubuntu") ||
          !strcmp(profile,"kubuntu") || !strcmp(profile,"kodi") || !strcmp(profile,"retroarch") ||
          !strcmp(profile,"fedora") || !strcmp(profile,"arch") || !strcmp(profile,"bazzite")));
    bool bz = !strcmp(profile, "bazzite");
    CHECK("distro.release", is_null_or_string(d,"release",&s) && (!s || (!bz && pattern(s,"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-",64) && strspn(s,"._-") == 0)));
    CHECK("distro.release", !s || strcmp(profile,"arch") || !strcmp(s,"rolling"));
    CHECK("distro.packages", seq(d,"packages",256,true) && (!bz || !json_object_array_length(field(d,"packages"))));
    s = string_field(u, "name");
    CHECK("user.name", pattern(s,"abcdefghijklmnopqrstuvwxyz0123456789_-",31) && ((*s >= 'a' && *s <= 'z') || *s == '_'));
    static const char *reserved[] = {"root","daemon","bin","sys","sync","nobody","systemd-network","sshd"};
    for (size_t i = 0; i < sizeof(reserved)/sizeof(*reserved); ++i) CHECK("user.name", strcmp(s,reserved[i]));
    CHECK("user.admin", json_object_is_type(field(u,"admin"),json_type_boolean));
    json_object *autologin;
    if (json_object_object_get_ex(u,"autologin",&autologin)) {
        CHECK("user.autologin", json_object_is_type(autologin,json_type_boolean));
        /* Absent is off, as for boot.share_localhost. */
        if (!json_object_get_boolean(autologin)) json_object_object_del(u,"autologin");
    }
    CHECK("user.ssh_authorized_keys", seq(u,"ssh_authorized_keys",64,false));
    s = string_field(st,"location");
    CHECK("storage.location", s && !strcmp(s,"internal"));
    char dir[PATH_MAX];
    s = string_field(st,"dir");
    CHECK("storage.dir", s && !path_make(dir,root,"disks/%s",id) && !strcmp(s,dir));
    CHECK("storage.disk_gib", range(st,"disk_gib",1,INT64_MAX / IO_GIB));
    json_object *sets;
    CHECK("storage." IO_ROOT_SETS, !json_object_object_get_ex(st,IO_ROOT_SETS,&sets) ||
        root_sets_valid(sets,json_object_get_int64(field(st,"disk_gib"))));
    CHECK("boot.extra_cmdline", safe_text(string_field(b,"extra_cmdline"),674,true));
    CHECK("boot.root_part", range(b,"root_part",0,255));
    CHECK("boot.root_opts", safe_text(string_field(b,"root_opts"),255,true));
    json_object *share;
    if (json_object_object_get_ex(b,"share_localhost",&share)) {
        CHECK("boot.share_localhost", json_object_is_type(share,json_type_boolean));
        /* Absent is off: an installation that does not share stays readable by earlier managers. */
        if (!json_object_get_boolean(share)) json_object_object_del(b,"share_localhost");
    }
    /* Drop the obsolete setting on load/import without invalidating saved installations. */
    if (json_object_object_get_ex(o, "network", &net)) {
        if (!allowed(net, "ssh_forward", error, "network")) return -1;
        CHECK("network.ssh_forward", json_object_is_type(field(net,"ssh_forward"),json_type_boolean));
    }
    CHECK("dashboard.title_id", is_null_or_string(dash,"title_id",&s) && (!s || (strlen(s)==9 && !strncmp(s,"INOS1",5) && digits(s+5))));
    json_object *venus;
    if (json_object_object_get_ex(o,"venus_profile",&venus)) {
        char normalized[IO_VENUS_PROFILE_SIZE];
        s = string_field(o,"venus_profile");
        CHECK("venus_profile", s && strlen(s) == (size_t)json_object_get_string_len(venus) &&
              venus_profile_parse(s,normalized));
        if (!*normalized) json_object_object_del(o,"venus_profile");
        else if (strcmp(s,normalized))
            json_object_object_add(o,"venus_profile",json_object_new_string(normalized));
    }
    json_object *usb;
    if (json_object_object_get_ex(o,"usb",&usb)) {
        if (!usb_rules_valid(usb,error)) return -1;
        /* An installation without rules stays readable by a manager without USB support. */
        if (!json_object_array_length(field(usb,"rules"))) json_object_object_del(o,"usb");
    }
    json_object *pins;
    if (json_object_object_get_ex(o,"pins",&pins)) {
        if (!pins_valid(pins,error)) return -1;
        /* As for usb: without pins, a manager that doesn't know them can read the installation. */
        if (!json_object_array_length(pins)) json_object_object_del(o,"pins");
    }
    json_object_object_del(o, "network");
    /* Earlier launchers split memory into video memory and system RAM (memory.vram_mib, memory.system_ram_gib).  System RAM and GPU memory are
     * one pool now and nothing is configured: saved installations keep loading and the section is dropped. */
    json_object_object_del(o, "memory");
#undef CHECK
    return 0;
bad:
    snprintf(error, IO_ERROR, "%s: invalid or missing value", k);
    return -1;
}

static pthread_mutex_t install_lock = PTHREAD_MUTEX_INITIALIZER;

int install_save(const char *path, json_object *cfg)
{
    char error[IO_ERROR];
    int rc = -1;
    pthread_mutex_lock(&install_lock);
    json_object *disk = yaml_parse(path,error), *usb;
    if (disk) {
        if (json_object_object_get_ex(disk,"usb",&usb)) json_object_object_add(cfg,"usb",json_object_get(usb));
        else json_object_object_del(cfg,"usb");
        rc = save_json(path,cfg);
    } else errno = EIO;
    int saved = errno;
    json_object_put(disk);
    pthread_mutex_unlock(&install_lock);
    errno = saved;
    return rc;
}

unsigned install_save_rules(const char *path, const char *root, const char *id, json_object *rules, char error[IO_ERROR])
{
    unsigned status = 204;
    json_object *cfg = NULL;
    pthread_mutex_lock(&install_lock);
    if (access(path,F_OK) && errno == ENOENT) {
        status = 404;
        snprintf(error,IO_ERROR,"No such installation");
    } else if (!(cfg = install_yaml(path,root,id,error))) status = 409;
    else {
        json_object *section = json_object_new_object();
        json_object_object_add(section,"rules",json_object_get(rules));
        json_object_object_add(cfg,"usb",section);
        if (install_validate(cfg,root,id,error)) status = 400;
        else if (save_json(path,cfg)) {
            status = 500;
            snprintf(error,IO_ERROR,"Could not save installation configuration: %s",strerror(errno));
        }
    }
    json_object_put(cfg);
    pthread_mutex_unlock(&install_lock);
    return status;
}

int install_unlink(const char *path)
{
    pthread_mutex_lock(&install_lock);
    int rc = unlink(path), saved = errno;
    pthread_mutex_unlock(&install_lock);
    errno = saved;
    return rc;
}

static void with_location(const char *path, const char *problem, char error[IO_ERROR])
{
    /* Validation uses dotted schema paths. Resolve the path in the source
     * document so duplicate leaf names in unrelated sections are distinct. */
    size_t n, line = 1;
    const char *key = problem;
    if (!strncmp(key,"installation.",13)) key += 13;
    else if (!strncmp(key,"manager.",8)) key += 8;
    char *s = read_small(path, 1048576, &n);
    yaml_parser_t parser;
    if (s && yaml_parser_initialize(&parser)) {
        yaml_parser_set_input_string(&parser,(unsigned char *)s,n);
        yaml_document_t doc;
        if (yaml_parser_load(&parser,&doc)) {
            yaml_node_t *node = yaml_document_get_root_node(&doc);
            while (node && node->type == YAML_MAPPING_NODE) {
                size_t len = strcspn(key,".:"), found = 0;
                for (yaml_node_pair_t *p = node->data.mapping.pairs.start; p < node->data.mapping.pairs.top; ++p) {
                    yaml_node_t *k = yaml_document_get_node(&doc,p->key);
                    if (k && k->type == YAML_SCALAR_NODE && k->data.scalar.length == len &&
                        !memcmp(k->data.scalar.value,key,len)) {
                        line = k->start_mark.line+1;
                        found = (size_t)p->value;
                        break;
                    }
                }
                if (!found || key[len] != '.') break;
                node = yaml_document_get_node(&doc,(int)found);
                key += len+1;
            }
            yaml_document_delete(&doc);
        }
        yaml_parser_delete(&parser);
    }
    free(s);
    snprintf(error, IO_ERROR, "%.240s:%zu: %.230s", path,line,problem);
}

json_object *install_yaml(const char *path, const char *root, const char *id, char error[IO_ERROR])
{
    json_object *o = yaml_parse(path, error);
    char problem[IO_ERROR];
    if (o && install_validate(o, root, id, problem)) {
        with_location(path, problem, error); json_object_put(o); return NULL;
    }
    return o;
}

const char *mesa_cache_name(json_object *value)
{
    if (!json_object_is_type(value,json_type_string)) return NULL;
    size_t len = json_object_get_string_len(value);
    if (!len || len > IO_MESA_CACHE_MAX) return NULL;
    const char *name = json_object_get_string(value);
    if (strspn(name,"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-") != len ||
        !strcmp(name,".") || !strcmp(name,"..")) return NULL;
    return name;
}

/* Serialize only typed manager settings, not the source file or authentication state. */
json_object *settings_json(const Settings *c)
{
    json_object *o = json_object_new_object(), *h = json_object_new_object(), *s = json_object_new_object(),
        *l = json_object_new_object(), *p = json_object_new_object(), *d = json_object_new_object(),
        *pf = json_object_new_object(), *a = json_object_new_array();
#define ADD(obj, key, type, val) json_object_object_add(obj,key,json_object_new_##type(val))
    ADD(h,"bind",string,c->bind); ADD(h,"port",int,c->port);
    ADD(s,"wait_for_pc_collector",boolean,c->wait_for_pc_collector);
    ADD(l,"ring_lines",int,IO_RING); ADD(l,"max_mib",int,c->max_mib);
    ADD(p,"dir",string,c->sockets);
    for (unsigned i = 0; i < c->dns_count; ++i) json_object_array_add(a,json_object_new_string(c->dns[i]));
    json_object_object_add(d,"servers",a);
    for (unsigned i = 0; i < IO_PF_COUNT; ++i)
        ADD(pf,io_pf_names[i],boolean,!!(c->profiling & (1U << i)));
    ADD(pf,"targets",string,c->pf_targets);
    json_object_object_add(o,"profiling",pf);
    json_object *u = json_object_new_object();
    ADD(u,"enabled",boolean,c->usb_enabled);
    json_object_object_add(o,"usb",u);
    json_object_object_add(o,"http",h); json_object_object_add(o,"streamer",s);
    json_object_object_add(o,"logs",l); json_object_object_add(o,"sockets",p); json_object_object_add(o,"dns",d);
    ADD(o,"autoload_offered",boolean,c->autoload_offered);
    ADD(o,"swap_gib",int64,c->swap_gib);
    ADD(o,"reserve_gib",int64,(int64_t)c->reserve_gib); ADD(o,"reserve_percent",int64,(int64_t)c->reserve_percent);
    ADD(o,"cpus",string,c->all_cpus ? "all" : "game");
    ADD(o,"zswap",boolean,c->zswap);
    ADD(o,"mesa_cache",string,c->mesa_cache);
#undef ADD
    return o;
}

int settings_save(const char *path, const Settings *c)
{
    json_object *o = settings_json(c);
    int rc = save_json(path,o);
    json_object_put(o);
    return rc;
}

int settings_load(const char *path, Settings *c, char error[IO_ERROR])
{
    json_object *o = yaml_parse(path,error);
    if (!o) return -1;
    json_object *pf;
    bool has_pf = json_object_object_get_ex(o,"profiling",&pf);
    json_object *h = field(o,"http"), *s = field(o,"streamer"), *l = field(o,"logs"), *p = field(o,"sockets"),
                *d = field(o,"dns"), *a = field(d,"servers");
    const char *bind = string_field(h,"bind"), *sock = string_field(p,"dir");
    char problem[IO_ERROR];
    json_object *u;
    bool has_usb = json_object_object_get_ex(o,"usb",&u);
    if (!allowed(o,"http streamer logs sockets dns autoload_offered open_browser swap_gib reserve_gib reserve_percent cpus zswap mesa_cache failed_unit_diag venus_linear profiling disk panic usb",problem,"manager") ||
        (has_usb && !allowed(u,"enabled port",problem,"usb")) ||
        !allowed(h,"bind port",problem,"http") || !allowed(s,"wait_for_pc_collector wait wait_s",problem,"streamer") ||
        !allowed(l,"ring_lines max_mib",problem,"logs") || !allowed(p,"dir",problem,"sockets") ||
        !allowed(d,"servers",problem,"dns")) goto bad;
    bool missing_pf = !has_pf;
    if (has_pf && !allowed(pf,"core_rec core_prof core_coord comp gpud radv venus hcpu core_hostwait gasp targets",problem,"profiling")) goto bad;
    c->profiling = IO_PF_ALL;
    for (unsigned i = 0; i < IO_PF_COUNT; ++i) {
        json_object *v;
        if (!has_pf || !json_object_object_get_ex(pf,io_pf_names[i],&v)) {
            missing_pf = true;
            continue;
        }
        if (!json_object_is_type(v,json_type_boolean)) {
            snprintf(problem,IO_ERROR,"profiling.%s: invalid value",io_pf_names[i]);
            goto bad;
        }
        if (!json_object_get_boolean(v)) c->profiling &= ~(1U << i);
    }
    json_object *targets;
    if (has_pf && json_object_object_get_ex(pf,"targets",&targets)) {
        const char *t = json_object_is_type(targets,json_type_string) ? json_object_get_string(targets) : NULL;
        if (!t || strlen(t) != (size_t)json_object_get_string_len(targets) || !pf_targets_valid(t)) {
            snprintf(problem,IO_ERROR,"profiling.targets: invalid value");
            goto bad;
        }
        strcpy(c->pf_targets,t);
    } else {
        strcpy(c->pf_targets,IO_PF_TARGETS_DEFAULT);
        missing_pf = true;
    }
#define CHECK(key, cond) do { if (!(cond)) { snprintf(problem,IO_ERROR,"%s: invalid or missing value",key); goto bad; } } while (0)
    CHECK("http.bind",bind && (!strcmp(bind,"127.0.0.1") || !strcmp(bind,"0.0.0.0")));
    CHECK("http.port",range(h,"port",1,65535));
    json_object *collector, *old_wait, *old_timeout;
    bool has_collector = json_object_object_get_ex(s,"wait_for_pc_collector",&collector);
    bool has_old_wait = json_object_object_get_ex(s,"wait",&old_wait);
    bool has_old_timeout = json_object_object_get_ex(s,"wait_s",&old_timeout);
    if (has_collector) CHECK("streamer.wait_for_pc_collector",json_object_is_type(collector,json_type_boolean));
    if (!has_collector || has_old_wait) CHECK("streamer.wait",json_object_is_type(old_wait,json_type_boolean));
    if (!has_collector || has_old_timeout) CHECK("streamer.wait_s",range(s,"wait_s",0,120));
    CHECK("logs.ring_lines",range(l,"ring_lines",IO_RING,IO_RING));
    CHECK("logs.max_mib",range(l,"max_mib",1,1024));
    CHECK("sockets.dir",safe_text(sock,sizeof(((struct sockaddr_un *)0)->sun_path)-20,false) && *sock == '/' && !strstr(sock,"/../"));
    CHECK("autoload_offered",json_object_is_type(field(o,"autoload_offered"),json_type_boolean));
    json_object *legacy;
    CHECK("swap_gib",!json_object_object_get_ex(o,"swap_gib",&legacy) || range(o,"swap_gib",0,IO_MAX_SWAP_GIB));
    c->swap_gib = json_object_get_int64(field(o,"swap_gib"));
    CHECK("reserve_gib",!json_object_object_get_ex(o,"reserve_gib",&legacy) || range(o,"reserve_gib",0,IO_MAX_SWAP_GIB));
    c->reserve_gib = json_object_object_get_ex(o,"reserve_gib",&legacy) ? (uint64_t)json_object_get_int64(legacy) : IO_RESERVE_GIB_DEFAULT;
    CHECK("reserve_percent",!json_object_object_get_ex(o,"reserve_percent",&legacy) || range(o,"reserve_percent",0,100));
    c->reserve_percent = json_object_object_get_ex(o,"reserve_percent",&legacy) ? (uint64_t)json_object_get_int64(legacy) : IO_RESERVE_PERCENT_DEFAULT;
    bool has_cpus = json_object_object_get_ex(o,"cpus",&legacy);
    const char *cpus = string_field(o,"cpus");
    bool all_cpus = cpus && !strcmp(cpus,"all");
    CHECK("cpus",!has_cpus || all_cpus || (cpus && !strcmp(cpus,"game")));
    json_object *zswap_value;
    bool zswap_set = json_object_object_get_ex(o,"zswap",&zswap_value);
    CHECK("zswap",!zswap_set || json_object_is_type(zswap_value,json_type_boolean));
    json_object *usb_value;
    bool usb_set = has_usb && json_object_object_get_ex(u,"enabled",&usb_value);
    CHECK("usb.enabled",!usb_set || json_object_is_type(usb_value,json_type_boolean));
    json_object *cache_value;
    bool has_mesa_cache = json_object_object_get_ex(o,"mesa_cache",&cache_value);
    const char *cache = has_mesa_cache ? mesa_cache_name(cache_value) : IO_MESA_CACHE_DEFAULT;
    CHECK("mesa_cache",cache);
    bool old_browser = json_object_object_get_ex(o,"open_browser",&legacy);
    CHECK("open_browser",!old_browser || json_object_is_type(legacy,json_type_boolean));
    bool old_linear = json_object_object_get_ex(o,"venus_linear",&legacy);
    /* failed_unit_diag, disk (bfs_batch, prealloc), panic (mode, test, synth, panic) and usb.port are gone: older files carrying them are accepted and rewritten without them. */
    bool removed = json_object_object_get_ex(o,"failed_unit_diag",&legacy) | json_object_object_get_ex(o,"disk",&legacy) | json_object_object_get_ex(o,"panic",&legacy) |
        (has_usb && json_object_object_get_ex(u,"port",&legacy));
    bool migrate = old_browser || old_linear || removed;
    CHECK("dns.servers",json_object_is_type(a,json_type_array) && json_object_array_length(a) >= 1 && json_object_array_length(a) <= 8);
    c->dns_count = json_object_array_length(a);
    for (unsigned i = 0; i < c->dns_count; ++i) {
        json_object *v = json_object_array_get_idx(a,i);
        const char *addr = json_object_is_type(v,json_type_string) ? json_object_get_string(v) : NULL;
        unsigned char ip[16];
        CHECK("dns.servers",addr && (inet_pton(AF_INET,addr,ip) == 1 || inet_pton(AF_INET6,addr,ip) == 1));
        strcpy(c->dns[i],addr);
    }
#undef CHECK
    strcpy(c->bind,bind); strcpy(c->sockets,sock);
    c->port = json_object_get_int(field(h,"port")); c->max_mib = json_object_get_int(field(l,"max_mib"));
    /* A WebSocket wait did not opt in to exposing a separate TCP port. */
    c->wait_for_pc_collector = has_collector && json_object_get_boolean(collector);
    c->autoload_offered = json_object_get_boolean(field(o,"autoload_offered"));
    c->all_cpus = all_cpus;
    c->zswap = zswap_set && json_object_get_boolean(zswap_value);
    c->usb_enabled = usb_set && json_object_get_boolean(usb_value);
    strcpy(c->mesa_cache,cache);
    json_object_put(o);
    if ((migrate || missing_pf || !has_cpus || !has_mesa_cache || !has_collector || has_old_wait || has_old_timeout) &&
        settings_save(path,c)) {
        snprintf(problem,sizeof(problem),"Could not migrate manager settings: %s",strerror(errno));
        with_location(path,problem,error);
        return -1;
    }
    return 0;
bad:
    with_location(path,problem,error);
    json_object_put(o);
    return -1;
}
