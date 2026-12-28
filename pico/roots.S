/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* The authorities whose certificates the Pico accepts: those that Cloudflare uses. As text, and a zero at the end. */
	.section .rodata.roots, "a"
	.global wifi_roots, wifi_roots_end
wifi_roots:
	.incbin ROOTS
	.byte 0
wifi_roots_end:
