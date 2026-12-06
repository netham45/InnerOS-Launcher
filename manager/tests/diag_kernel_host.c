/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "kernel_diag.h"
#include <archive.h>
#include <archive_entry.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PAGE 4096u
#define BASE UINT64_C(0xffffffff9bc50000)

typedef struct { uint64_t base, end; unsigned calls, fail_at; int bad_build; } Fake;

static int fake_read(uint64_t address, void *page, size_t size, void *data)
{
    Fake *f = data;
    if (size != PAGE || address < f->base || address >= f->end ||
        (address-f->base)%PAGE || address > f->end-size) return -1;
    if (f->calls++ == f->fail_at) return -1;
    memset(page,(unsigned)((address-f->base)/PAGE),size);
    if (address==BASE+2*PAGE) {
        memcpy((unsigned char *)page+32,"r222754/releases/10.60 Jan 16 2025 02:17:16",44);
        if (f->bad_build) ((unsigned char *)page)[40]='x';
    }
    return 0;
}

static int run(const char *path, const char *fixture, const char *null_fixture, int mode)
{
    Fake f = {BASE,BASE+4*PAGE,0,UINT32_MAX,mode==6};
    KernelLayout layout;
    const char *record = mode==3 ? "/nonexistent/last-layout.json" :
                         mode==4 ? null_fixture : fixture;
    uint32_t fw = mode==2 ? 0xdead0000 : 0x10600006;
    uint32_t soc = mode==5 ? 0x5678 : 0x1234;
    if (kernel_diag_layout(fw,soc,BASE,record,fake_read,&f,&layout) ||
        !kernel_diag_layout(fw,soc,BASE+1,record,fake_read,&f,&layout) ||
        !kernel_diag_layout(fw,soc,0,record,fake_read,&f,&layout) ||
        kernel_diag_layout(fw,soc,BASE,record,fake_read,&f,&layout)) return 1;
    if (layout.image_bytes!=4*PAGE || layout.text_bytes!=(mode==2 || mode==3 || mode==5 || mode==6 ? 4*PAGE : 2*PAGE) ||
        (!!layout.warning)!=(mode==2 || mode==3 || mode==5 || mode==6) ||
        (mode==4 && strcmp(layout.source,"core/fw/last-layout.json (mapped fallback)")))
        return 2;
    f.calls=0;
    if (mode==1) f.fail_at=3;
    struct archive *a = archive_write_new();
    struct archive_entry *e = archive_entry_new();
    if (!a || !e || archive_write_set_format_pax_restricted(a) != ARCHIVE_OK ||
        archive_write_open_filename(a,path) != ARCHIVE_OK ||
        kernel_diag_export(a,e,&layout,fake_read,&f) || archive_write_close(a) != ARCHIVE_OK) {
        archive_entry_free(e); archive_write_free(a); return 3;
    }
    archive_entry_free(e);
    archive_write_free(a);
    return f.calls == 4 ? 0 : 4;
}

int main(int argc, char **argv)
{
    if (argc != 5) return 4;
    for (int mode=0; mode<7; mode++) {
        char path[1024];
        if (snprintf(path,sizeof(path),"%s/%s-%d.tar",argv[1],argv[2],mode) >= (int)sizeof(path) ||
            run(path,argv[3],argv[4],mode)) return 5+mode;
    }
    return 0;
}
