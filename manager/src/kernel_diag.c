/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "kernel_diag.h"
#include "digest.h"
#include <ctype.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define KPAGE 4096u
#define KMAX (128u * 1024u * 1024u)

/* All envelope offsets are text-base-relative. A record may describe the
 * larger kernel mapping, but only image_end bounds an image with data. */
static int hex_field(json_object *o, const char *key, uint64_t *value)
{
    json_object *field;
    if (!json_object_object_get_ex(o,key,&field) ||
        !json_object_is_type(field,json_type_string)) return -1;
    const char *s = json_object_get_string(field);
    if (s[0]!='0' || s[1]!='x' || !s[2]) return -1;
    errno = 0;
    char *end;
    unsigned long long n = strtoull(s+2,&end,16);
    if (errno || *end) return -1;
    *value = (uint64_t)n;
    return 0;
}

static json_object *read_record(const char *path)
{
    if (!path) return NULL;
    int fd = open(path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
    if (fd < 0) return NULL;
    char buf[16385];
    ssize_t n = read(fd,buf,sizeof(buf));
    close(fd);
    if (n <= 0 || n >= (ssize_t)sizeof(buf)) return NULL;
    struct json_tokener *tok = json_tokener_new();
    if (!tok) return NULL;
    json_object *o = json_tokener_parse_ex(tok,buf,(int)n);
    int end = json_tokener_get_parse_end(tok);
    int good = json_tokener_get_error(tok)==json_tokener_success;
    for (int i=end; i<n; ++i) if (!isspace((unsigned char)buf[i])) good=0;
    json_tokener_free(tok);
    if (!good || !json_object_is_type(o,json_type_object)) {
        json_object_put(o);
        return NULL;
    }
    return o;
}

/* The discover build comes from image bytes, not the system version string.
 * Verify it before trusting the record's image_end. */
static int has_live_build(uint64_t base, uint64_t image_end, const char *build,
                          KernelRead read_page, void *context)
{
    size_t len = strlen(build);
    if (len < 22 || len >= 159) return 0;
    unsigned char page[KPAGE], tail[159] = {0};
    size_t kept = 0;
    for (uint64_t at=0; at<image_end; at+=KPAGE) {
        if (read_page(base+at,page,KPAGE,context)) return 0;
        unsigned char joined[159+KPAGE];
        memcpy(joined,tail,kept);
        memcpy(joined+kept,page,KPAGE);
        for (size_t i=0; i+len<=kept+KPAGE; ++i)
            if (!memcmp(joined+i,build,len) &&
                (i+len==kept+KPAGE || joined[i+len]<32 || joined[i+len]>=127))
                return 1;
        kept = len-1;
        memcpy(tail,joined+KPAGE,kept);
    }
    return 0;
}

int kernel_diag_layout(uint32_t firmware, uint32_t soc_id, uint64_t base,
                       const char *record_path, KernelRead read_page, void *context,
                       KernelLayout *layout)
{
    if (!layout || !read_page) return -1;
    *layout = (KernelLayout){ .firmware=firmware, .base=base,
        .source="readable-text-probe", .warning="No usable discovery layout; data segment skipped; run discover first" };
    if ((base & (KPAGE-1)) || (base >> 48) != 0xffff || base > UINT64_MAX-KMAX) return -1;
    uint64_t mapped_limit=KMAX;
    char expected_build[160] = {0};
    json_object *o = read_record(record_path);
    if (o) {
        json_object *schema, *image, *build_field;
        uint64_t fw, soc, text_base, text_end, mapped_end, image_end=0;
        const char *build = NULL;
        int valid = json_object_object_get_ex(o,"schema",&schema) &&
            json_object_is_type(schema,json_type_int) && json_object_get_int(schema)==1 &&
            !hex_field(o,"firmware",&fw) && fw==firmware &&
            !hex_field(o,"soc_id",&soc) && soc_id && soc==soc_id &&
            !hex_field(o,"text_base",&text_base) && text_base==base &&
            !hex_field(o,"text_end",&text_end) &&
            !hex_field(o,"mapped_end",&mapped_end) &&
            text_end && !(text_end&(KPAGE-1)) && text_end<=KMAX &&
            mapped_end>=text_end && !(mapped_end&(KPAGE-1)) &&
            json_object_object_get_ex(o,"image_end",&image);
        if (valid && !json_object_is_type(image,json_type_null)) {
            valid = !hex_field(o,"image_end",&image_end) &&
                image_end>text_end && image_end<=mapped_end &&
                !(image_end&(KPAGE-1));
        }
        if (valid && json_object_object_get_ex(o,"build",&build_field) &&
            json_object_is_type(build_field,json_type_string))
            build = json_object_get_string(build_field);
        if (valid && image_end && build && *build)
            valid = has_live_build(base,image_end,build,read_page,context);
        if (valid) {
            if (!image_end && build && *build && strlen(build)<sizeof(expected_build))
                memcpy(expected_build,build,strlen(build)+1);
            if (!image_end && mapped_end<mapped_limit) mapped_limit=mapped_end;
            layout->text_bytes=text_end;
            layout->image_bytes=image_end;
            layout->source=image_end ? "core/fw/last-layout.json" :
                "core/fw/last-layout.json (mapped fallback)";
            layout->warning=NULL;
        }
        json_object_put(o);
    }
    if (!layout->image_bytes) {
        /* Probe the first unmapped page after text, capped at 128 MiB. The
         * mapped fallback can include allocations beyond the real image. */
        unsigned char page[KPAGE];
        uint64_t at = layout->text_bytes;
        for (; at<mapped_limit && !read_page(base+at,page,KPAGE,context); at+=KPAGE) {}
        if (!strcmp(layout->source,"readable-text-probe") || at==layout->text_bytes)
            layout->text_bytes=at;
        layout->image_bytes=at;
        if (expected_build[0] &&
            !has_live_build(base,at,expected_build,read_page,context)) {
            layout->source="readable-text-probe";
            layout->text_bytes=at;
        }
        if (layout->text_bytes==at)
            layout->warning="Data segment skipped; run discover first";
    }
    return 0;
}

static int archive_member(struct archive *a, struct archive_entry *e, const char *name,
                          const void *data, size_t size)
{
    archive_entry_clear(e);
    archive_entry_set_pathname(e,name);
    archive_entry_set_filetype(e,AE_IFREG);
    archive_entry_set_perm(e,0600);
    archive_entry_set_size(e,(la_int64_t)size);
    return archive_write_header(a,e) != ARCHIVE_OK ||
           archive_write_data(a,data,size) != (la_ssize_t)size ? -1 : 0;
}

static int json_member(struct archive *a, struct archive_entry *e, const char *name, json_object *o)
{
    if (!o) return -1;
    size_t size;
    const char *text = json_object_to_json_string_length(o,JSON_C_TO_STRING_PRETTY,&size);
    return text ? archive_member(a,e,name,text,size) : -1;
}

static json_object *layout_json(const KernelLayout *l, const char sha[2][65])
{
    json_object *o = json_object_new_object(), *segments = json_object_new_object();
    if (!o || !segments) { json_object_put(o); json_object_put(segments); return NULL; }
    char number[32];
    snprintf(number,sizeof(number),"0x%08x",l->firmware);
    json_object_object_add(o,"firmware",json_object_new_string(number));
    snprintf(number,sizeof(number),"0x%016" PRIx64,l->base);
    json_object_object_add(o,"source",json_object_new_string(l->source));
    json_object_object_add(o,"base",json_object_new_string(number));
    for (int i=0; i<(l->warning ? 1 : 2); i++) {
        json_object *s = json_object_new_object();
        if (!s) { json_object_put(o); json_object_put(segments); return NULL; }
        uint64_t vaddr = l->base + (i ? l->text_bytes : 0);
        uint64_t size = i ? l->image_bytes-l->text_bytes : l->text_bytes;
        snprintf(number,sizeof(number),"0x%016" PRIx64,vaddr);
        json_object_object_add(s,"vaddr",json_object_new_string(number));
        json_object_object_add(s,"size",json_object_new_int64((int64_t)size));
        json_object_object_add(s,"sha256",json_object_new_string(sha[i]));
        json_object_object_add(segments,i ? "data" : "text",s);
    }
    json_object_object_add(o,"segments",segments);
    return o;
}

static int error_member(struct archive *a, struct archive_entry *e,
                        const KernelLayout *l, const char *reason, uint64_t address)
{
    json_object *o = json_object_new_object();
    if (!o) return -1;
    char number[32];
    snprintf(number,sizeof(number),"0x%08x",l->firmware);
    json_object_object_add(o,"firmware",json_object_new_string(number));
    json_object_object_add(o,"error",json_object_new_string(reason));
    if (address) {
        snprintf(number,sizeof(number),"0x%016" PRIx64,address);
        json_object_object_add(o,"address",json_object_new_string(number));
    }
    int rc = json_member(a,e,"kernel/error.json",o);
    json_object_put(o);
    return rc;
}

int kernel_diag_export(struct archive *a, struct archive_entry *e,
                       const KernelLayout *l, KernelRead read_page, void *context)
{
    if (!a || !e || !l || !read_page) return -1;
    if ((l->base&(KPAGE-1)) || (l->base>>48)!=0xffff ||
        l->base>UINT64_MAX-KMAX || !l->text_bytes ||
        (l->text_bytes&(KPAGE-1)) || l->text_bytes>KMAX ||
        l->image_bytes<l->text_bytes || l->image_bytes>KMAX ||
        (l->image_bytes&(KPAGE-1)) || !l->source)
        return error_member(a,e,l,"Invalid bounded kernel layout",0);

    unsigned char header[KPAGE] = {0};
    Elf64_Ehdr *eh = (Elf64_Ehdr *)header;
    Elf64_Phdr *ph = (Elf64_Phdr *)(header+sizeof(*eh));
    memcpy(eh->e_ident,ELFMAG,SELFMAG);
    eh->e_ident[EI_CLASS] = ELFCLASS64;
    eh->e_ident[EI_DATA] = ELFDATA2LSB;
    eh->e_ident[EI_VERSION] = EV_CURRENT;
    eh->e_type = ET_CORE;
    eh->e_machine = EM_X86_64;
    eh->e_version = EV_CURRENT;
    eh->e_ehsize = sizeof(*eh);
    eh->e_phoff = sizeof(*eh);
    eh->e_phentsize = sizeof(*ph);
    eh->e_phnum = l->warning ? 1 : 2;
    ph[0] = (Elf64_Phdr){ .p_type=PT_LOAD, .p_flags=PF_R|PF_X, .p_offset=KPAGE,
        .p_vaddr=l->base, .p_filesz=l->text_bytes, .p_memsz=l->text_bytes, .p_align=KPAGE };
    if (!l->warning)
        ph[1] = (Elf64_Phdr){ .p_type=PT_LOAD, .p_flags=PF_R|PF_W,
            .p_offset=KPAGE+l->text_bytes, .p_vaddr=l->base+l->text_bytes,
            .p_filesz=l->image_bytes-l->text_bytes, .p_memsz=l->image_bytes-l->text_bytes,
            .p_align=KPAGE };
    archive_entry_clear(e);
    archive_entry_set_pathname(e,"kernel/kernel.elf");
    archive_entry_set_filetype(e,AE_IFREG);
    archive_entry_set_perm(e,0600);
    archive_entry_set_size(e,(la_int64_t)(KPAGE+l->image_bytes));
    if (archive_write_header(a,e) != ARCHIVE_OK ||
        archive_write_data(a,header,sizeof(header)) != sizeof(header)) return -1;

    unsigned char page[KPAGE];
    char digests[2][65] = {{0}};
    for (unsigned segment=0; segment<(l->warning ? 1u : 2u); segment++) {
        uint64_t begin = segment ? l->text_bytes : 0;
        uint64_t end = segment ? l->image_bytes : l->text_bytes;
        Hash256 hash;
        hash256_init(&hash);
        for (uint64_t offset=begin; offset<end; offset+=KPAGE) {
            uint64_t addr = l->base+offset;
            if (read_page(addr,page,sizeof(page),context)) {
                unsigned char discarded[32];
                hash256_end(&hash,discarded);
                /* archive_write_header for error.json pads the incomplete ELF;
                 * error.json explicitly declares that image unusable. */
                return error_member(a,e,l,"Kernel page read failed; kernel.elf is invalid",addr);
            }
            hash256_add(&hash,page,sizeof(page));
            if (archive_write_data(a,page,sizeof(page)) != sizeof(page)) {
                unsigned char discarded[32];
                hash256_end(&hash,discarded);
                return -1;
            }
        }
        unsigned char digest[32];
        hash256_end(&hash,digest);
        for (unsigned j=0; j<32; j++) snprintf(digests[segment]+2*j,3,"%02x",digest[j]);
    }
    json_object *o = layout_json(l,digests);
    int rc = json_member(a,e,"kernel/layout.json",o);
    json_object_put(o);
    if (rc || !l->warning) return rc;
    return error_member(a,e,l,l->warning,0);
}
