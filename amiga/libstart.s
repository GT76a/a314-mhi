/*
 * libstart.s - ROMTag, function table and register stubs for mhia314.library
 * (GNU as from amiga-gcc). Must be the FIRST object file given to the linker.
 *
 * The library functions get their arguments in registers. The stubs below put
 * them on the stack and call the ordinary C functions in mhia314.c, so the C
 * code needs no compiler specific register keywords.
 *
 * LVO order follows the MHI SDK: AllocDecoder, FreeDecoder, QueueBuffer,
 * GetEmpty, GetStatus, Play, Stop, Pause, Query, SetParam (-30 .. -84).
 */

	.text

start:	moveq	#-1,%d0			/* not executable from Shell */
	rts

romtag:	.word	0x4afc			/* RTC_MATCHWORD */
	.long	romtag			/* RT_MATCHTAG */
	.long	endcode			/* RT_ENDSKIP */
	.byte	0x80			/* RTF_AUTOINIT */
	.byte	1			/* version (lib_Version stays 1) */
	.byte	9			/* NT_LIBRARY */
	.byte	0			/* priority */
	.long	libname
	.long	idstring
	.long	inittab

libname:
	.asciz	"mhia314.library"
idstring:
	.ascii	"mhia314.library 1.5 (22.12.2026) gcc"
	.byte	13,10,0
	.even

inittab:
	.long	34			/* sizeof(struct Library) */
	.long	functable
	.long	0
	.long	s_init

functable:
	.long	s_open
	.long	s_close
	.long	s_expunge
	.long	s_reserved
	.long	s_alloc
	.long	s_free
	.long	s_queue
	.long	s_getempty
	.long	s_getstatus
	.long	s_play
	.long	s_stop
	.long	s_pause
	.long	s_query
	.long	s_setparam
	.long	-1

/* LibInit(a0 seglist, d0 library, a6 SysBase) */
s_init:	move.l	%a6,-(%sp)
	move.l	%d0,-(%sp)
	move.l	%a0,-(%sp)
	jsr	_LibInit
	lea	12(%sp),%sp
	rts

/* (a6 library) */
s_open:	move.l	%a6,-(%sp)
	jsr	_LibOpen
	addq.l	#4,%sp
	rts

s_close:
	move.l	%a6,-(%sp)
	jsr	_LibClose
	addq.l	#4,%sp
	rts

s_expunge:
	move.l	%a6,-(%sp)
	jsr	_LibExpunge
	addq.l	#4,%sp
	rts

s_reserved:
	moveq	#0,%d0
	rts

/* MHIAllocDecoder(a0 task, d0 signal mask) */
s_alloc:
	move.l	%d0,-(%sp)
	move.l	%a0,-(%sp)
	jsr	_MHIAllocDecoder
	addq.l	#8,%sp
	rts

/* MHIFreeDecoder(a3 handle) */
s_free:	move.l	%a3,-(%sp)
	jsr	_MHIFreeDecoder
	addq.l	#4,%sp
	rts

/* MHIQueueBuffer(a3 handle, a0 buffer, d0 size) */
s_queue:
	move.l	%d0,-(%sp)
	move.l	%a0,-(%sp)
	move.l	%a3,-(%sp)
	jsr	_MHIQueueBuffer
	lea	12(%sp),%sp
	rts

/* (a3 handle) */
s_getempty:
	move.l	%a3,-(%sp)
	jsr	_MHIGetEmpty
	addq.l	#4,%sp
	rts

s_getstatus:
	move.l	%a3,-(%sp)
	jsr	_MHIGetStatus
	addq.l	#4,%sp
	rts

s_play:	move.l	%a3,-(%sp)
	jsr	_MHIPlay
	addq.l	#4,%sp
	rts

s_stop:	move.l	%a3,-(%sp)
	jsr	_MHIStop
	addq.l	#4,%sp
	rts

s_pause:
	move.l	%a3,-(%sp)
	jsr	_MHIPause
	addq.l	#4,%sp
	rts

/* MHIQuery(d1 query) */
s_query:
	move.l	%d1,-(%sp)
	jsr	_MHIQuery
	addq.l	#4,%sp
	rts

/* MHISetParam(a3 handle, d0 parameter, d1 value) */
s_setparam:
	move.l	%d1,-(%sp)
	move.l	%d0,-(%sp)
	move.l	%a3,-(%sp)
	jsr	_MHISetParam
	lea	12(%sp),%sp
	rts

	.even
endcode:
