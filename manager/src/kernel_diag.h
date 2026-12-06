/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef INNEROS_KERNEL_DIAG_H
#define INNEROS_KERNEL_DIAG_H
#include <archive.h>
#include <archive_entry.h>
#include <stddef.h>
#include <stdint.h>

typedef int (*KernelRead)(uint64_t address, void *buffer, size_t size, void *context);
typedef struct {
    uint32_t firmware;
    uint32_t soc_id;
    uint64_t text_base, data_base, allproc;
    uint64_t ksize, module_info;
    const char *error;
    uint64_t error_address;
} KernelDump;

/* Scan for the preload module-info record, bounded to 128 MiB from text_base.
 * On failure, error describes why no image can be exported. */
void kernel_diag_find(KernelDump *dump, KernelRead reader, void *context);
/* Transport/archive failures return -1. Read failures produce kernel/error.json. */
int kernel_diag_export(struct archive *archive, struct archive_entry *entry,
                       const KernelDump *dump, KernelRead reader, void *context);
#endif
