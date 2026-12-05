/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef INNEROS_KERNEL_DIAG_H
#define INNEROS_KERNEL_DIAG_H
#include <archive.h>
#include <archive_entry.h>
#include <json-c/json.h>
#include <stdint.h>
#include <stddef.h>

typedef struct {
    uint32_t firmware;
    uint64_t base;
    uint64_t text_bytes;
    uint64_t image_bytes;
} KernelLayout;

/* Return zero only after copying exactly one 4 KiB kernel page. */
typedef int (*KernelRead)(uint64_t address, void *page, size_t size, void *context);

/* Only known firmware envelopes may be exported; base is the live SDK base. */
int kernel_diag_layout(uint32_t firmware, uint64_t base, KernelLayout *layout);
/* Returns -1 for an archive/transport error, 0 when a complete image or an
 * explicit kernel/error.json was written. The latter is never a valid image. */
int kernel_diag_export(struct archive *a, struct archive_entry *entry,
                       const KernelLayout *layout, KernelRead read_page, void *context);
#endif
