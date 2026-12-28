/*
 * FixSPFloor - repairs IEEESPFloor() of mathieeesingbas.library 47.1 in memory.
 *
 * On a 68020/68030 with 68881/68882 the library uses this code for negative numbers:
 *
 *      fmove.s d0,fp0
 *      fmove.l fpcr,d1
 *      move.b  #$60,d0         <- only the low byte, the rest is still the number
 *      fmove.l d0,fpcr
 *      fint.x  fp0
 *
 * Bits 8-15 of the number end up in the exception enable byte of the FPCR. Depending
 * on the number the FINT then causes an exception, usually 80000031 (inexact result).
 *
 * The program only acts if it finds exactly this code. It replaces the function with
 * SetFunction() until the next reset; no file is changed.
 *
 * May be started from the Shell or Workbench. A second start changes nothing.
 *
 * Return code: 0 = repaired or nothing to repair, 20 = error.
 */
#include <exec/types.h>
#include <exec/memory.h>
#include <exec/execbase.h>
#include <dos/dosextens.h>
#include <proto/exec.h>
#include <proto/dos.h>

struct ExecBase *SysBase;
struct DosLibrary *DOSBase;

int run(void);
static int repair(void);

/* first object code in the file: program entry */
int entry(void)
{
	return run();
}

const char version[] = "$VER: FixSPFloor 1.1 (27.12.2026)";

static const UWORD new_floor[] =
{
	0xf200, 0x4400,		/* fmove.s d0,fp0 */
	0xf201, 0xb000,		/* fmove.l fpcr,d1 */
	0x7060,			/* moveq   #$60,d0      bits 7-6 = 01 single, bits 5-4 = 10 round down */
	0xf200, 0x9000,		/* fmove.l d0,fpcr */
	0xf200, 0x0001,		/* fint.x  fp0 */
	0xf201, 0x9000,		/* fmove.l d1,fpcr */
	0xf200, 0x6400,		/* fmove.s fp0,d0 */
	0x4e75			/* rts */
};

static const UWORD bad_code[] = { 0x103c, 0x0060, 0xf200, 0x9000, 0xf200, 0x0001 };

#define LVO_FLOOR	(-90)

static void say(const char *s)
{
	LONG n = 0;
	BPTR out = Output();

	while (s[n])
		n++;
	if (out)
		Write(out, (APTR)s, n);
}

static BOOL is_new_floor(const UWORD *target)
{
	int i;

	for (i = 0; i < (int)(sizeof(new_floor) / sizeof(new_floor[0])); i++)
		if (target[i] != new_floor[i])
			return FALSE;
	return TRUE;
}

static BOOL has_bad_code(const UWORD *target)
{
	int i, k;

	/* In 47.1 the faulty code is 24 bytes before the entry point (0xbd4, 0xbec).
	 * -48..+58 bytes are searched; in 47.1 that is all inside the library. */
	for (i = -24; i <= 24; i++)
	{
		for (k = 0; k < 6 && target[i + k] == bad_code[k]; k++)
			;
		if (k == 6)
			return TRUE;
	}
	return FALSE;
}

int run(void)
{
	struct Process *me;
	struct Message *wbmsg = NULL;
	int rc;

	SysBase = *(struct ExecBase **)4;
	me = (struct Process *)FindTask(NULL);
	if (!me->pr_CLI)
	{
		/* Workbench: its message must be taken before any DOS call, and returned */
		WaitPort(&me->pr_MsgPort);
		wbmsg = GetMsg(&me->pr_MsgPort);
	}
	rc = repair();
	if (wbmsg)
	{
		Forbid();	/* the Workbench must not unload us before we have ended */
		ReplyMsg(wbmsg);
	}
	return rc;
}

static int repair(void)
{
	struct Library *base;
	UWORD *jump, *code;
	int i, rc = 0;

	if (!(DOSBase = (struct DosLibrary *)OpenLibrary((STRPTR)"dos.library", 36)))
		return 20;

	if (!(SysBase->AttnFlags & (AFF_68881 | AFF_68882)))
	{
		say("FixSPFloor: no FPU, nothing to do.\n");
		goto out;
	}
	if (!(base = OpenLibrary((STRPTR)"mathieeesingbas.library", 0)))
	{
		say("FixSPFloor: cannot open mathieeesingbas.library.\n");
		rc = 20;
		goto out;
	}
	jump = (UWORD *)((UBYTE *)base + LVO_FLOOR);
	if (jump[0] == 0x4ef9 && is_new_floor(*(UWORD **)(jump + 1)))
	{
		say("FixSPFloor: already repaired, nothing changed.\n");
		CloseLibrary(base);
		goto out;
	}
	if (jump[0] != 0x4ef9 || !has_bad_code(*(UWORD **)(jump + 1)))
	{
		say("FixSPFloor: faulty code not found, nothing changed.\n");
		CloseLibrary(base);
		goto out;
	}
	if (!(code = AllocMem(sizeof(new_floor), MEMF_PUBLIC)))
	{
		say("FixSPFloor: no memory.\n");
		CloseLibrary(base);
		rc = 20;
		goto out;
	}
	for (i = 0; i < (int)(sizeof(new_floor) / sizeof(new_floor[0])); i++)
		code[i] = new_floor[i];
	CacheClearU();
	Forbid();
	SetFunction(base, LVO_FLOOR, (ULONG (*)())code);
	Permit();
	/* the library stays open on purpose, so that it is not removed from memory */
	say("FixSPFloor: IEEESPFloor() repaired.\n");
out:
	CloseLibrary((struct Library *)DOSBase);
	return rc;
}
