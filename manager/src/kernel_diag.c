/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "kernel_diag.h"
#include <inttypes.h>
#include <json-c/json.h>
#include <stdio.h>
#include <string.h>

#define PAGE UINT64_C(0x1000)
/* PS5 kernel pages are 16 KiB; read one page per image copyout. */
#define CHUNK 0x4000u
#define MAX_IMAGE (UINT64_C(128) * 1024 * 1024)
#define RECORD_DISTANCE (UINT64_C(16) * 1024 * 1024)

/* FreeBSD sys/linker.h preload metadata: u32 type, u32 length, payload
 * rounded up to an eight-byte boundary, terminated by MODINFO_END. */
enum {
    MODINFO_END = 0,
    MODINFO_NAME = 1,
    MODINFO_TYPE = 2,
    MODINFO_SIZE = 4,
};

/* Return 0 for an unrelated page, 1 for a complete kernel module,
 * -1 for malformed kernel metadata. All offsets stay inside this page. */
static int preload_size(const unsigned char page[PAGE], uint64_t *size)
{
    size_t offset = 0;
    int name = 0, type = 0, found_size = 0;
    while (offset <= PAGE-8) {
        uint32_t kind, length;
        memcpy(&kind,page+offset,sizeof(kind));
        memcpy(&length,page+offset+4,sizeof(length));
        if (kind == MODINFO_END) {
            if (length) return name ? -1 : 0;
            return name && type && found_size ? 1 : name ? -1 : 0;
        }
        offset += 8;
        if (length > PAGE-offset) return name ? -1 : 0;
        if (kind == MODINFO_NAME) {
            if (length != sizeof("kernel") ||
                memcmp(page+offset,"kernel",sizeof("kernel"))) return 0;
            name = 1;
        } else if (name && kind == MODINFO_TYPE) {
            if (length != sizeof("elf kernel") ||
                memcmp(page+offset,"elf kernel",sizeof("elf kernel"))) return -1;
            type = 1;
        } else if (name && kind == MODINFO_SIZE) {
            if (length != sizeof(uint64_t)) return -1;
            memcpy(size,page+offset,sizeof(*size));
            found_size = 1;
        }
        offset += (length+7u) & ~7u;
    }
    return name ? -1 : 0;
}

void kernel_diag_find(KernelDump *d, KernelRead reader, void *context)
{
    d->ksize = d->module_info = d->error_address = 0;
    d->error = NULL;
    if (!reader || (d->text_base & (PAGE-1)) ||
        d->text_base > UINT64_MAX-MAX_IMAGE ||
        d->allproc < d->text_base || d->allproc >= d->text_base+MAX_IMAGE ||
        d->allproc > UINT64_MAX-(PAGE-1)) {
        d->error = "Invalid kernel addresses";
        return;
    }
    uint64_t start = (d->allproc+PAGE-1) & ~(PAGE-1);
    unsigned char page[PAGE];
    for (uint64_t at=start; at<d->text_base+MAX_IMAGE; at+=PAGE) {
        if (reader(at,page,sizeof(page),context)) {
            d->error = "Kernel module-info scan read failed";
            d->error_address = at;
            return;
        }
        uint64_t size = 0;
        int match = preload_size(page,&size);
        if (!match) continue;
        d->module_info = at;
        if (match < 0) {
            d->error = "Malformed kernel preload metadata";
            d->error_address = at;
            return;
        }
        /* The preload record should be within 16 MiB of the image end;
         * this allows metadata placement and alignment across firmwares
         * without accepting an unrelated record far from the image. */
        if (!size || size>MAX_IMAGE || d->text_base>UINT64_MAX-size ||
            (at > d->text_base+size ? at-(d->text_base+size) :
             d->text_base+size-at) > RECORD_DISTANCE) {
            d->error = "Invalid kernel size or module-info position";
            d->error_address = at;
            return;
        }
        d->ksize = size;
        return;
    }
    d->error = "Kernel module-info record not found within 128 MiB";
}

static int member(struct archive *a, struct archive_entry *e, const char *name, uint64_t size)
{
    archive_entry_clear(e);
    archive_entry_set_pathname(e,name);
    archive_entry_set_filetype(e,AE_IFREG);
    archive_entry_set_perm(e,0600);
    archive_entry_set_size(e,(la_int64_t)size);
    return archive_write_header(a,e)==ARCHIVE_OK ? 0 : -1;
}

static int json_member(struct archive *a, struct archive_entry *e, const char *name, json_object *o)
{
    if (!o) return -1;
    size_t n;
    const char *s = json_object_to_json_string_length(o,JSON_C_TO_STRING_PRETTY,&n);
    return !s || member(a,e,name,n) || archive_write_data(a,s,n)!=(la_ssize_t)n ? -1 : 0;
}

static void hex(json_object *o, const char *name, uint64_t value, unsigned width)
{
    char buf[32];
    snprintf(buf,sizeof(buf),"0x%0*" PRIx64,(int)width,value);
    json_object_object_add(o,name,json_object_new_string(buf));
}

int kernel_diag_export(struct archive *a, struct archive_entry *e,
                       const KernelDump *d, KernelRead reader, void *context)
{
    if (!a || !e || !d || !reader) return -1;
    uint64_t written = 0, failed_at = d->error_address;
    const char *error = d->error;
    if (!error) {
        if (member(a,e,"kernel/kernel.bin",d->ksize)) return -1;
        unsigned char chunk[CHUNK];
        while (written < d->ksize) {
            size_t count = d->ksize-written < CHUNK ? (size_t)(d->ksize-written) : CHUNK;
            if (reader(d->text_base+written,chunk,count,context)) {
                failed_at = d->text_base+written;
                error = "Kernel image read failed; kernel.bin is incomplete";
                break;
            }
            if (archive_write_data(a,chunk,count)!=(la_ssize_t)count) return -1;
            written += count;
        }
        /* libarchive pads the declared member size. bytes_written and complete
         * distinguish that padding from bytes actually read from the kernel. */
    }
    json_object *layout = json_object_new_object();
    if (!layout) return -1;
    json_object_object_add(layout,"schema",json_object_new_int(1));
    hex(layout,"firmware",d->firmware,8);
    hex(layout,"soc_id",d->soc_id,8);
    hex(layout,"text_base",d->text_base,16);
    hex(layout,"data_base",d->data_base,16);
    hex(layout,"allproc",d->allproc,16);
    json_object_object_add(layout,"ksize",json_object_new_int64((int64_t)d->ksize));
    hex(layout,"module_info",d->module_info,16);
    json_object_object_add(layout,"bytes_written",json_object_new_int64((int64_t)written));
    json_object_object_add(layout,"complete",json_object_new_boolean(!error && written==d->ksize));
    json_object_object_add(layout,"method",json_object_new_string("preload-modinfo"));
    int rc = json_member(a,e,"kernel/layout.json",layout);
    json_object_put(layout);
    if (rc || !error) return rc;
    json_object *failure = json_object_new_object();
    if (!failure) return -1;
    json_object_object_add(failure,"error",json_object_new_string(error));
    if (failed_at) hex(failure,"address",failed_at,16);
    rc = json_member(a,e,"kernel/error.json",failure);
    json_object_put(failure);
    return rc;
}
