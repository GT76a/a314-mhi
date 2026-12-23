#!/bin/sh
# Builds mhia314.library with amiga-gcc only (68000 and 68020):
#   sh build.sh
# Other paths:  GCC_ROOT=/opt/amiga-6.5.0b A314INC=/path sh build.sh
cd "$(dirname "$0")" || exit 1
: "${GCC_ROOT:=/opt/amiga-6.5.0b-20261103}"
# a314device/a314.h: look next to this project first, then in a PiMHI project
if [ -z "$A314INC" ]; then
	A314INC=..
	[ -f ../a314device/a314.h ] || A314INC=../../PiMHI/amiga
fi
PATH="$GCC_ROOT/bin:$PATH"; export PATH

failed=0
command -v m68k-amigaos-gcc >/dev/null || { echo "MISSING: m68k-amigaos-gcc (check GCC_ROOT=$GCC_ROOT)"; failed=1; }
[ -f mhi.h ] || { echo "MISSING: mhi.h (copy it from the MHI SDK into this directory)"; failed=1; }
[ -f "$A314INC/a314device/a314.h" ] || { echo "MISSING: $A314INC/a314device/a314.h (set A314INC=/path)"; failed=1; }
[ $failed = 0 ] || exit 1

make clean >/dev/null
make A314INC="$A314INC" || { echo "*** build failed ***"; exit 1; }

for f in dist/*/mhia314.library; do
	head=$(od -An -tx1 -N4 "$f" | tr -d ' \n')
	if [ "$head" = 000003f3 ]; then
		echo "OK: $f ($(wc -c < "$f") Bytes)"
	else
		echo "ERROR: $f is not an Amiga file"; failed=1
	fi
done
exit $failed
