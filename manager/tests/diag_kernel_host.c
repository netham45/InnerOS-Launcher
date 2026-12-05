/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "kernel_diag.h"
#include <archive.h>
#include <archive_entry.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define PAGE 4096u
#define BASE UINT64_C(0xffffffff9bc50000)

typedef struct { uint64_t base, end; unsigned calls, fail_at; } Fake;

static int fake_read(uint64_t address, void *page, size_t size, void *data)
{
    Fake *f = data;
    if (size != PAGE || address < f->base || address >= f->end ||
        (address-f->base)%PAGE || address > f->end-size) return -1;
    if (f->calls++ == f->fail_at) return -1;
    memset(page,(unsigned)((address-f->base)/PAGE),size);
    return 0;
}

static int run(const char *path, int mode)
{
    KernelLayout layout;
    if (kernel_diag_layout(0x13600000,BASE,&layout) ||
        layout.text_bytes != 0xcc0000 || layout.image_bytes != 103546880 ||
        kernel_diag_layout(0x10600006,BASE,&layout) ||
        !kernel_diag_layout(0x10600006,BASE+1,&layout) ||
        !kernel_diag_layout(0xdead0000,BASE,&layout) ||
        !kernel_diag_layout(0x10600006,0,&layout) ||
        kernel_diag_layout(0x10600006,BASE,&layout)) return 1;
    Fake f = {BASE,BASE+layout.image_bytes,0,mode == 1 ? 3u : UINT32_MAX};
    if (mode == 2) layout.image_bytes += PAGE;
    if (mode == 3) layout.firmware = 0xdead0000;
    struct archive *a = archive_write_new();
    struct archive_entry *e = archive_entry_new();
    if (!a || !e || archive_write_set_format_pax_restricted(a) != ARCHIVE_OK ||
        archive_write_open_filename(a,path) != ARCHIVE_OK ||
        kernel_diag_export(a,e,&layout,fake_read,&f) || archive_write_close(a) != ARCHIVE_OK) {
        archive_entry_free(e); archive_write_free(a); return 2;
    }
    archive_entry_free(e);
    archive_write_free(a);
    unsigned want = mode == 0 ? (unsigned)(layout.image_bytes/PAGE) : mode == 1 ? 4u : 0u;
    return f.calls == want ? 0 : 3;
}

int main(int argc, char **argv)
{
    if (argc != 3) return 4;
    for (int mode=0; mode<4; mode++) {
        char path[1024];
        if (snprintf(path,sizeof(path),"%s/%s-%d.tar",argv[1],argv[2],mode) >= (int)sizeof(path) ||
            run(path,mode)) return 5+mode;
    }
    return 0;
}
