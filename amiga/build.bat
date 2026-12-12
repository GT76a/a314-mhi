@echo off
rem Build without make (Windows). Run from a shell where VBCC is set and %VBCC%\bin is in PATH.
rem Adjust -I.. so that a314.h / proto_a314.h are found (same relative path as in piaudio.c).
vasmm68k_mot -Fhunk -o libstart.o libstart.s || goto :err
vc +aos68k -cpu=68000 -O2 -I.. -I. -c -o mhia314.o mhia314.c || goto :err
vlink -bamigahunk -s -nostdlib -o mhia314.library libstart.o mhia314.o || goto :err
vc +aos68k -cpu=68000 -O2 -I. -o mhitest mhitest.c || goto :err
echo OK: mhia314.library and mhitest built
goto :eof
:err
echo BUILD FAILED
