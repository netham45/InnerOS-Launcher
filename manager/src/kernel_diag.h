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
    const char *source;
    const char *warning;
} KernelLayout;

/* Return zero only after copying exactly one 4 KiB kernel page. */
typedef int (*KernelRead)(uint64_t address, void *page, size_t size, void *context);

/* Select a bounded image from core/fw/last-layout.json. If image_end is
 * absent, probe the mapped extent; without a usable record, emit a text-only
 * fallback. Returns -1 only for an invalid live base or missing reader. */
int kernel_diag_layout(uint32_t firmware, uint32_t soc_id, uint64_t base,
                       const char *record_path, KernelRead read_page, void *context,
                       KernelLayout *layout);
/* Returns -1 for archive/transport errors. kernel/error.json means the
 * corresponding kernel.elf is incomplete or lacks a verified data segment. */
int kernel_diag_export(struct archive *a, struct archive_entry *entry,
                       const KernelLayout *layout, KernelRead read_page, void *context);
#endif
