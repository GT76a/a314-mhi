; libstart.s - ROMTag and function table for mhia314.library (vasm, Motorola syntax)
; This file must be the FIRST object file given to the linker.
; LVO order follows the MHI SDK: AllocDecoder, FreeDecoder, QueueBuffer,
; GetEmpty, GetStatus, Play, Stop, Pause, Query, SetParam (-30 .. -84).
; Order confirmed in practice: works with AmigaAmp and HippoPlayer.

	section	code,code

	xref	_LibInit
	xref	_LibOpen
	xref	_LibClose
	xref	_LibExpunge
	xref	_LibReserved
	xref	_MHIAllocDecoder
	xref	_MHIFreeDecoder
	xref	_MHIQueueBuffer
	xref	_MHIGetEmpty
	xref	_MHIGetStatus
	xref	_MHIPlay
	xref	_MHIStop
	xref	_MHIPause
	xref	_MHIQuery
	xref	_MHISetParam

start:	moveq	#-1,d0			; not executable from Shell
	rts

romtag:	dc.w	$4afc			; RTC_MATCHWORD
	dc.l	romtag			; RT_MATCHTAG
	dc.l	endcode			; RT_ENDSKIP
	dc.b	$80			; RTF_AUTOINIT
	dc.b	1			; version (lib_Version stays 1)
	dc.b	9			; NT_LIBRARY
	dc.b	0			; priority
	dc.l	libname
	dc.l	idstring
	dc.l	inittab

libname:	dc.b	"mhia314.library",0
idstring:	dc.b	"mhia314.library 1.3 (11.12.2026)",13,10,0
	even

inittab:	dc.l	34			; sizeof(struct Library)
	dc.l	functable
	dc.l	0
	dc.l	_LibInit

functable:
	dc.l	_LibOpen
	dc.l	_LibClose
	dc.l	_LibExpunge
	dc.l	_LibReserved
	dc.l	_MHIAllocDecoder
	dc.l	_MHIFreeDecoder
	dc.l	_MHIQueueBuffer
	dc.l	_MHIGetEmpty
	dc.l	_MHIGetStatus
	dc.l	_MHIPlay
	dc.l	_MHIStop
	dc.l	_MHIPause
	dc.l	_MHIQuery
	dc.l	_MHISetParam
	dc.l	-1

endcode:
