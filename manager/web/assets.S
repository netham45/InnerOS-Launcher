/* SPDX-License-Identifier: GPL-3.0-or-later */
.section .rodata
.macro asset name, path
.global \name, \name\()_end
\name:
.incbin "\path"
\name\()_end:
.endm
asset ui_html, manager/web/index.html
asset ui_js, manager/web/app.js
asset ui_css, manager/web/app.css
asset pin_helper, manager/src/pin-helper.sh
.section .note.GNU-stack,"",@progbits
