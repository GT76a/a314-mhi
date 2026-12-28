# FixSPFloor 1.1

Optional, only for 68020/68030 with a 68881/68882 and `mathieeesingbas.library`
47.1 (AmigaOS 3.2). There AmigaAMP 3.35 can crash with software error 80000031
when an equalizer slider is moved.

Cause: for negative numbers `IEEESPFloor()` of that library loads only the low
byte of the FPU control register value. Bits of the number itself end up in the
exception enable byte and switch on FPU exceptions.

FixSPFloor replaces the faulty function in memory until the next reset. No file
is changed. If it does not find exactly this faulty code (other library version,
68040/68060, no FPU), it does nothing.

Installation:

    Copy FixSPFloor C:

and add this line to `S:User-Startup`:

    C:FixSPFloor

Build: `sh build.sh` (amiga-gcc).
