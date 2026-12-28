#!/bin/sh
# Builds FixSPFloor with amiga-gcc
: "${GCC_ROOT:=/opt/amiga-6.5.0b-20261103}"
"$GCC_ROOT/bin/m68k-amigaos-gcc" -m68000 -Os -Wall -fomit-frame-pointer -ffreestanding \
	-fno-toplevel-reorder -fno-tree-loop-distribute-patterns -nostdlib -nostartfiles -s \
	-o FixSPFloor FixSPFloor.c && ls -l FixSPFloor
