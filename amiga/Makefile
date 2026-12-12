# Cross build with vbcc + vasm + vlink (+aos68k config, NDK headers installed).
# Adjust A314INC so that $(A314INC)/a314device/a314.h and proto_a314.h are found.
A314INC = ..
CC      = vc +aos68k -cpu=68000 -O2 -I$(A314INC) -I.

all: mhia314.library mhitest

mhia314.library: libstart.o mhia314.o
	vlink -bamigahunk -s -nostdlib -o $@ libstart.o mhia314.o

libstart.o: libstart.s
	vasmm68k_mot -Fhunk -o $@ $<

mhia314.o: mhia314.c mhi.h
	$(CC) -c -o $@ mhia314.c

# Test player: mhitest mhia314.library song.mp3
mhitest: mhitest.c mhi_vbcc.h mhi.h
	$(CC) -o $@ mhitest.c

clean:
	rm -f *.o mhia314.library mhitest
