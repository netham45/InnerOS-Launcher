/* SPDX-License-Identifier: GPL-3.0-or-later */
SECTIONS {
    .inneros_assets : ALIGN(16) {
        KEEP(*(.inneros_assets))
    }
}
INSERT AFTER .rodata;
