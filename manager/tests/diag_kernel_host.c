/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "kernel_diag.h"
#include <archive.h>
#include <archive_entry.h>
#include <assert.h>
#include <json-c/json.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define BASE UINT64_C(0xffffffff9bc50000)
#define PAGE 0x1000u
#define IMAGE 0x10000u
#define RECORD (BASE+0x12000u)
#define BOUND (128u*1024u*1024u)

typedef struct { uint64_t size, max_address, failed_address; int record; } Fake;

static size_t append_record(unsigned char *page, size_t offset, uint32_t kind,
                            const void *payload, uint32_t length)
{
    assert(offset <= PAGE-8 && length <= PAGE-offset-8);
    memcpy(page+offset,&kind,sizeof(kind));
    memcpy(page+offset+4,&length,sizeof(length));
    if (payload) memcpy(page+offset+8,payload,length);
    return offset+8+((length+7u)&~7u);
}

static int fake_read(uint64_t address, void *buffer, size_t size, void *context)
{
    Fake *f = context;
    if (address < BASE || address >= f->max_address ||
        size > f->max_address-address || address == f->failed_address) return -1;
    memset(buffer,0x5a,size);
    if (f->record && address == RECORD && size == PAGE) {
        memset(buffer,0,size);
        unsigned char *page = buffer;
        size_t offset = append_record(page,0,1,"kernel",sizeof("kernel"));
        if (f->record == 2) {
            uint32_t kind=2, length=UINT32_MAX;
            memcpy(page+offset,&kind,sizeof(kind));
            memcpy(page+offset+4,&length,sizeof(length));
        } else {
            offset = append_record(page,offset,2,"elf kernel",sizeof("elf kernel"));
            uint64_t addr = BASE;
            offset = append_record(page,offset,3,&addr,sizeof(addr));
            if (f->record != 3)
                offset = append_record(page,offset,4,&f->size,sizeof(f->size));
            (void)append_record(page,offset,0,NULL,0);
        }
    }
    return 0;
}

static json_object *read_json(struct archive *a)
{
    char data[4096];
    la_ssize_t n = archive_read_data(a,data,sizeof(data)-1);
    assert(n > 0 && n < (la_ssize_t)sizeof(data));
    data[n] = 0;
    json_object *o = json_tokener_parse(data);
    assert(o);
    return o;
}

static int number(json_object *o, const char *key)
{
    json_object *field;
    assert(json_object_object_get_ex(o,key,&field));
    return json_object_get_int(field);
}

static void run(const char *path, Fake f, int expected_size, int expected_written, int error)
{
    KernelDump dump = { .firmware=0x10600006, .soc_id=0x1234,
        .text_base=BASE, .data_base=BASE+0x9000, .allproc=BASE+0x10000 };
    kernel_diag_find(&dump,fake_read,&f);
    assert((dump.error!=NULL)==(expected_size==0));
    assert(dump.ksize==(uint64_t)expected_size);
    assert(dump.module_info==(f.record ? RECORD : 0));
    struct archive *writer = archive_write_new();
    struct archive_entry *entry = archive_entry_new();
    assert(writer && entry);
    assert(archive_write_set_format_pax_restricted(writer)==ARCHIVE_OK);
    assert(archive_write_open_filename(writer,path)==ARCHIVE_OK);
    assert(!kernel_diag_export(writer,entry,&dump,fake_read,&f));
    assert(archive_write_close(writer)==ARCHIVE_OK);
    archive_entry_free(entry);
    archive_write_free(writer);

    struct archive *reader = archive_read_new();
    archive_read_support_format_tar(reader);
    assert(archive_read_open_filename(reader,path,10240)==ARCHIVE_OK);
    int saw_image=0, saw_layout=0, saw_error=0;
    while (archive_read_next_header(reader,&entry)==ARCHIVE_OK) {
        const char *name = archive_entry_pathname(entry);
        assert(archive_entry_perm(entry)==0600);
        if (!strcmp(name,"kernel/kernel.bin")) {
            saw_image++;
            assert(archive_entry_size(entry)==expected_size);
            unsigned char block[IMAGE];
            assert(archive_read_data(reader,block,sizeof(block)) >= expected_written);
            for (int i=0; i<expected_written; ++i) assert(block[i]==0x5a);
        } else if (!strcmp(name,"kernel/layout.json")) {
            saw_layout++;
            json_object *o=read_json(reader), *v;
            assert(number(o,"schema")==1 && number(o,"ksize")==expected_size);
            assert(number(o,"bytes_written")==expected_written);
            assert(json_object_object_get_ex(o,"complete",&v) && json_object_get_boolean(v)==!error);
            assert(json_object_object_get_ex(o,"method",&v) && !strcmp(json_object_get_string(v),"preload-modinfo"));
            assert(json_object_object_get_ex(o,"text_base",&v) && !strcmp(json_object_get_string(v),"0xffffffff9bc50000"));
            assert(json_object_object_get_ex(o,"firmware",&v) && !strcmp(json_object_get_string(v),"0x10600006"));
            json_object_put(o);
        } else if (!strcmp(name,"kernel/error.json")) {
            saw_error++;
            json_object *o=read_json(reader), *v;
            assert(json_object_object_get_ex(o,"error",&v));
            json_object_put(o);
        } else assert(0);
    }
    assert(saw_image==(expected_size!=0) && saw_layout==1 && saw_error==error);
    archive_read_free(reader);
}

int main(int argc, char **argv)
{
    if (argc!=2) return 2;
    char path[1024];
    Fake cases[] = {
        { IMAGE,BASE+0x20000,0,1 },
        { IMAGE,BASE+BOUND,0,0 },
        { IMAGE,BASE+0x20000,BASE+0x8000,1 },
        { 0,BASE+0x20000,0,1 },
        { BOUND+1,BASE+0x20000,0,1 },
        { 0x2000000,BASE+0x20000,0,1 },
        { IMAGE,BASE+0x20000,0,2 },
        { IMAGE,BASE+0x20000,0,3 },
    };
    const int sizes[] = {IMAGE,0,IMAGE,0,0,0,0,0};
    const int written[] = {IMAGE,0,0x8000,0,0,0,0,0};
    for (unsigned i=0; i<sizeof(cases)/sizeof(cases[0]); ++i) {
        assert(snprintf(path,sizeof(path),"%s/kernel-%u.tar",argv[1],i)<(int)sizeof(path));
        run(path,cases[i],sizes[i],written[i],i!=0);
    }
    return 0;
}
