/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "kernel_diag.h"
#include <elf.h>
#include <inttypes.h>
#include <openssl/evp.h>
#include <stdio.h>
#include <string.h>

#define KPAGE 4096u
#define KMAX (128u * 1024u * 1024u)

/* ps5/fw/corpus.json and ps5/fw/recipes/constants_ps5.json in lkl-kernel:
 * both the image length and the executable/NX boundary are firmware-verified.
 * Never extend a dump to the end of the contiguous kernel mapping: on 10.60
 * that mapping includes allocations AFTER the kernel image. */
static const struct { uint32_t firmware; uint64_t text, image; } envelopes[] = {
    { 0x10600006u, 0xcc0000u, 63488000u },
    { 0x13600000u, 0xcc0000u, 103546880u },
};

int kernel_diag_layout(uint32_t firmware, uint64_t base, KernelLayout *layout)
{
    if (!layout) return -1;
    *layout = (KernelLayout){ .firmware = firmware, .base = base };
    if ((base & (KPAGE-1)) || (base >> 48) != 0xffff || base > UINT64_MAX-KMAX) return -1;
    for (size_t i=0; i<sizeof(envelopes)/sizeof(envelopes[0]); i++) {
        if (firmware != envelopes[i].firmware) continue;
        layout->text_bytes = envelopes[i].text;
        layout->image_bytes = envelopes[i].image;
        return 0;
    }
    return -1;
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
    json_object_object_add(o,"base",json_object_new_string(number));
    for (int i=0; i<2; i++) {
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
    KernelLayout checked;
    if (kernel_diag_layout(l->firmware,l->base,&checked) ||
        l->text_bytes != checked.text_bytes || l->image_bytes != checked.image_bytes)
        return error_member(a,e,l,"No verified firmware kernel image envelope",0);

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
    eh->e_phnum = 2;
    ph[0] = (Elf64_Phdr){ .p_type=PT_LOAD, .p_flags=PF_R|PF_X, .p_offset=KPAGE,
        .p_vaddr=l->base, .p_filesz=l->text_bytes, .p_memsz=l->text_bytes, .p_align=KPAGE };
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

    EVP_MD_CTX *hash = EVP_MD_CTX_new();
    if (!hash) return error_member(a,e,l,"SHA-256 initialization failed",0);
    unsigned char page[KPAGE];
    char digests[2][65] = {{0}};
    for (unsigned segment=0; segment<2; segment++) {
        uint64_t begin = segment ? l->text_bytes : 0;
        uint64_t end = segment ? l->image_bytes : l->text_bytes;
        if (EVP_DigestInit_ex(hash,EVP_sha256(),NULL) != 1) {
            EVP_MD_CTX_free(hash);
            return error_member(a,e,l,"SHA-256 initialization failed",0);
        }
        for (uint64_t offset=begin; offset<end; offset+=KPAGE) {
            uint64_t addr = l->base+offset;
            if (read_page(addr,page,sizeof(page),context)) {
                EVP_MD_CTX_free(hash);
                /* archive_write_header for error.json pads the incomplete ELF;
                 * error.json explicitly declares that image unusable. */
                return error_member(a,e,l,"Kernel page read failed; kernel.elf is invalid",addr);
            }
            if (EVP_DigestUpdate(hash,page,sizeof(page)) != 1) {
                EVP_MD_CTX_free(hash);
                return error_member(a,e,l,"SHA-256 update failed",addr);
            }
            if (archive_write_data(a,page,sizeof(page)) != sizeof(page)) {
                EVP_MD_CTX_free(hash);
                return -1;
            }
        }
        unsigned char digest[EVP_MAX_MD_SIZE];
        unsigned len=0;
        if (EVP_DigestFinal_ex(hash,digest,&len) != 1 || len != 32) {
            EVP_MD_CTX_free(hash);
            return error_member(a,e,l,"SHA-256 finalization failed",0);
        }
        for (unsigned j=0; j<32; j++) snprintf(digests[segment]+2*j,3,"%02x",digest[j]);
    }
    EVP_MD_CTX_free(hash);
    json_object *o = layout_json(l,digests);
    int rc = json_member(a,e,"kernel/layout.json",o);
    json_object_put(o);
    return rc;
}
