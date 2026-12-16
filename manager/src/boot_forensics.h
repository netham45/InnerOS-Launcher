/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef INNEROS_BOOT_FORENSICS_H
#define INNEROS_BOOT_FORENSICS_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Read-only boot forensics: Sony's SCEEVENT event log (raw partition), two kernel data words, and the coredump directory.
 * Layout derived from kernel_1060.bin (raw offsets; the kernel writer is 0xb8d2d0 -> 0xb8d3a0):
 *   0x000  "SCEEVENT" (u64 0x544e455645454353)
 *   0x008  u64 data size: 0x7fc00 (0x7fe00 for the second log type)
 *   0x010  u64 write position inside the data area (next byte to write)
 *   0x018  u32 flags: 0x10 set once the ring has wrapped (oldest data then starts at the write position)
 *   0x200  data area, `size` bytes, a byte ring of text entries "%lu.%04d:%d:%s\n" = seconds.fraction:level:text.
 * An entry is snprintf'd into 0x80 bytes and written as min(len,0x80) bytes: short entries end in '\n' without a NUL;
 * entries of 128 or more characters are cut to 127 characters plus a NUL with no newline. Unwritten space is zero. */
#define SCEEVENT_READ_BYTES 0x80000u
#define SCEEVENT_HEADER 0x200u
#define SCEEVENT_TEXT 128u
#define SCEEVENT_FIRST_RUN_ENTRIES 64u
#define SCEEVENT_WRAPPED 0x10u
#define SCEEVENT_CRASH_TEXT "KERNEL CRASH"

/* Offsets from the kernel image base (TEXT_BASE), verified against kernel_1060.bin by rip-relative references:
 * shutdown cause: stored by 0x826600 (icc (4,0) reply+0x15, byte, mov at 0x82666c), read at 0x826562 and by the
 *   ioctl 0x40019907 handler at 0x827826. No code compares it with constants, so the kernel names no values.
 * FCRAM dump flag: dword, set to 1 at 0x80156c by 0x801520 when the FCRAM report magic is present, read by 0x801500. */
#define KDATA_SHUTDOWN_CAUSE UINT64_C(0x38dc5f1)
#define KDATA_FCRAM_DUMP_FLAG UINT64_C(0x38b51cc)

typedef struct {
    uint64_t t;
    unsigned fraction;
    unsigned level;
    char text[SCEEVENT_TEXT];
} SceEvent;

/* Last reported event: timestamp plus how many entries with that exact timestamp were already reported. */
typedef struct { uint64_t t; unsigned at_t; } SceMark;

typedef struct {
    size_t total, crashes, reported, garbage;
    bool wrapped, reset;
    SceEvent newest_crash;
    SceMark mark; /* newest timestamp in the log and the number of entries carrying it */
} SceReport;

typedef void (*SceEmit)(void *context, const SceEvent *event);

/* Parse a raw log image and call emit, oldest first, for every entry newer than `last`
 * (NULL: first run, only the newest SCEEVENT_FIRST_RUN_ENTRIES). A `last` newer than anything in the log means the log
 * was reset, so it is treated as a first run (report->reset). Returns 0, or -1 with errno EINVAL for a bad header. */
int sceevent_report(const unsigned char *image, size_t size, const SceMark *last, SceEmit emit, void *context,
                    SceReport *report);
/* Format the state file body ("t n\n") and parse it back. */
int sceevent_mark_format(const SceMark *mark, char *out, size_t size);
int sceevent_mark_parse(const char *text, SceMark *mark);

typedef int (*ForensicsRead)(uint64_t address, void *buffer, size_t size, void *context);
/* bulk lines (sceevent entries) go to the log stream only; others may also go to the manager ring. */
typedef void (*ForensicsEmit)(void *context, const char *line, bool bulk);

typedef struct {
    const char *log_device;   /* /dev/ssd0.swapx1 */
    const char *coredump_dir; /* /user/devlog/system/sce_coredumps.0 */
    const char *state_file;   /* last reported mark */
    const char *marker_file;  /* boot id of the last run */
    const char *boot_id;
    uint64_t kernel_base;     /* KERNEL_ADDRESS_TEXT_BASE */
    ForensicsRead read_kernel; void *read_context;
    ForensicsEmit emit; void *emit_context;
    /* Panic dump left in FCRAM by the core (ps5_panicdump_fmt.h): validated at boot, summarized, then served once as a file
     * on a TCP port in the receive-fcram.py framing (u32 length frames of up to 64 KiB, a zero frame ends the stream). */
    const char *consumed_file; /* seq/tsc/crc of dumps already received; replaces stamping CONSUMED into FCRAM (no FCRAM write) */
    bool fcram_serve;          /* start the sender thread when an unconsumed intact dump is present */
    uint16_t fcram_port;       /* 9632; 0 = ephemeral (tests; the port is logged) */
    unsigned fcram_wait_ms;    /* how long the sender waits for the PC receiver to connect */
} BootForensics;

/* Once per boot (marker). Never writes anything except the state and marker files; failures are logged and skipped.
 * Returns true if it ran, false if this boot was already done. */
bool boot_forensics_run(const BootForensics *f);
/* Tests: wait for the FCRAM sender thread started by boot_forensics_run (no-op if none). Production never calls it. */
void boot_forensics_join(void);
#endif
