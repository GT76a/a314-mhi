/*
 * a314_inline.h - calls into a314.device (and BeginIO) for GCC.
 * Replaces proto_a314.h, which uses the inline syntax of another compiler.
 */
#ifndef A314_INLINE_H
#define A314_INLINE_H

#include <exec/types.h>
#include <exec/io.h>
#include <exec/libraries.h>

extern struct Library *A314Base;

static inline ULONG TranslateAddressA314(void *address)
{
	register struct Library *base __asm("a6") = A314Base;
	register void *p __asm("a0") = address;
	register ULONG res __asm("d0");

	__asm volatile ("jsr -42(%2)" : "=r" (res), "+a" (p) : "a" (base)
			: "d1", "a1", "cc", "memory");
	return res;
}

static inline ULONG AllocMemA314(ULONG length)
{
	register struct Library *base __asm("a6") = A314Base;
	register ULONG res __asm("d0") = length;

	__asm volatile ("jsr -48(%1)" : "+d" (res) : "a" (base)
			: "d1", "a0", "a1", "cc", "memory");
	return res;
}

static inline void FreeMemA314(ULONG address, ULONG length)
{
	register struct Library *base __asm("a6") = A314Base;
	register ULONG adr __asm("d0") = address;
	register ULONG len __asm("d1") = length;

	__asm volatile ("jsr -54(%2)" : "+d" (adr), "+d" (len) : "a" (base)
			: "a0", "a1", "cc", "memory");
}

static inline void WriteMemA314(ULONG address, void *src, ULONG length)
{
	register struct Library *base __asm("a6") = A314Base;
	register ULONG adr __asm("d0") = address;
	register void *p __asm("a0") = src;
	register ULONG len __asm("d1") = length;

	__asm volatile ("jsr -60(%3)" : "+d" (adr), "+a" (p), "+d" (len) : "a" (base)
			: "a1", "cc", "memory");
}

static inline void ReadMemA314(void *dst, ULONG address, ULONG length)
{
	register struct Library *base __asm("a6") = A314Base;
	register void *p __asm("a0") = dst;
	register ULONG adr __asm("d0") = address;
	register ULONG len __asm("d1") = length;

	__asm volatile ("jsr -66(%3)" : "+a" (p), "+d" (adr), "+d" (len) : "a" (base)
			: "a1", "cc", "memory");
}

/* amiga.lib's BeginIO() is not linked (-nostdlib): call the device vector directly. */
static inline void begin_io(struct IORequest *io)
{
	register struct Library *dev __asm("a6") = (struct Library *)io->io_Device;
	register struct IORequest *req __asm("a1") = io;

	__asm volatile ("jsr -30(%1)" : "+a" (req) : "a" (dev)
			: "d0", "d1", "a0", "cc", "memory");
}

#endif
