/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* The chip's patched firmware and its settings, from 'pi5-lte-scan pico --data'. They are the chip makers': build this for yourself, do not pass it on. */
.section .rodata
.balign 4
.global scan_data
scan_data:
.incbin DATA
.balign 4
