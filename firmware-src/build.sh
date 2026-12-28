#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# build.sh 43430|43439 [ELF file to write]
# Compiles bcm43430.c for its place in that chip's firmware and prints the functions' addresses, the size and the bytes. Needs
# gcc-arm-none-eabi.
set -e
cd "$(dirname "$0")"
t=$(mktemp -d)
trap 'rm -r "$t"' EXIT
: > "$t/known.s"
echo 'SECTIONS {' > "$t/ld"
known() {
	printf '.section .at.%s,"ax"\n.syntax unified\n.thumb\n.thumb_func\n.global %s\n.type %s,%%function\n%s: bx lr\n' "$1" "$1" "$1" "$1" >> "$t/known.s"
	printf '.at.%s %s : { *(.at.%s) }\n' "$1" "$2" "$1" >> "$t/ld"
}
here() { echo ".$1 $2 : { *(SORT(.$1*)) }" >> "$t/ld"; }
case $1 in
43430)
	known radio_read 0x27dbc
	known phy_read 0x27e0a
	known phy_write 0x27e20
	known phy_mod 0x28ce2
	here aux 0x28448
	known coexistence_off 0x2a544
	known rx_registers 0x2bfc8
	here capture 0x32f44
	known calibrate 0x336c4
	known mac_suspend 0x33eda
	known mac_enable 0x33ee6
	known ram_pointer 0x33f1c
	known ram_read 0x33f22;;
43439)
	known coexistence_off 0x12eb0
	known rx_registers 0x13fd0
	here capture 0x151d8
	here aux 0x15398
	known ram_pointer 0x15f1e
	known ram_read 0x15f24
	known phy_mod 0x86bf38
	known phy_read 0x86bf78
	known phy_write 0x86bf9c
	known mac_enable 0x87654c
	known mac_suspend 0x876564;;
*) sed -n 3,5p "$0"; exit 2;;
esac
echo '/DISCARD/ : { *(*) } }' >> "$t/ld"
arm-none-eabi-as -mcpu=cortex-m3 "$t/known.s" -o "$t/known.o"
[ "$1" = 43439 ] && define=-DCYW43439
arm-none-eabi-gcc -mcpu=cortex-m3 -mthumb -Os -ffreestanding -fno-builtin -nostdlib -Wall -Wextra $define -c bcm43430.c -o "$t/o"
arm-none-eabi-ld -T "$t/ld" "$t/o" "$t/known.o" -o "$t/elf"
arm-none-eabi-nm "$t/elf" | grep -E ' (capture|look|times|guard_[a-z]+)$'
for part in capture aux; do
	arm-none-eabi-objcopy -O binary -j .$part "$t/elf" "$t/bin"
	echo "$part $(wc -c < "$t/bin") $(od -An -v -tx1 "$t/bin" | tr -d ' \n')"
done
[ -z "$2" ] || cp "$t/elf" "$2"
