# Cross build with amiga-gcc only (m68k-amigaos-gcc with its own as and ld).
#   make                 both variants: dist/68000 and dist/68020
#   make A314INC=path    path/a314device/a314.h must exist
# mhi.h comes from the MHI SDK (copy it into this directory).
A314INC ?= $(if $(wildcard ../a314device/a314.h),..,../../PiMHI/amiga)
CC      = m68k-amigaos-gcc
CPUS    ?= 68000 68020
CFLAGS  = -O2 -Wall -Wno-pointer-sign -Wno-parentheses -fomit-frame-pointer \
          -fno-strict-aliasing -ffreestanding -fno-tree-loop-distribute-patterns \
          -I$(A314INC) -I.
LDFLAGS = -nostdlib -nostartfiles -s

all: $(CPUS:%=dist/%/mhia314.library)

# libstart.o must stay the first object file.
dist/%/mhia314.library: build/%/libstart.o build/%/mhia314.o
	@mkdir -p $(@D)
	$(CC) -m$* $(LDFLAGS) -o $@ $^ -lgcc

build/%/libstart.o: libstart.s
	@mkdir -p $(@D)
	$(CC) -m$* -c -o $@ $<

build/%/mhia314.o: mhia314.c a314_inline.h mhi.h
	@mkdir -p $(@D)
	$(CC) -m$* $(CFLAGS) -c -o $@ $<

clean:
	rm -rf build dist

.PHONY: all clean
.SECONDARY:
