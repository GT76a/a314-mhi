/*
 * mhia314.library - MHI decoder driver that offloads MP3 decoding to the
 * Raspberry Pi of an A314 (service "pimhi", see pimhi.py).
 *
 * Build with amiga-gcc (m68k-amigaos-gcc), see Makefile. The register arguments
 * of the library functions are handled by the stubs in libstart.s.
 *
 * 1.6 (23.12.2026): equalizer (3, 5, 10 band and preamp) is reported as supported
 * and forwarded to the Pi (pimhi.py needs numpy to apply it).
 *
 * 1.5 (22.12.2026): MHIFreeDecoder could signal the helper process after it had
 * already ended (rare freeze when the player quits). Built with amiga-gcc.
 *
 * 1.4 (18.12.2026): MHIStop forgets all buffers instead of returning them via
 * MHIGetEmpty (HippoPlayer seek played choppy, garbled MP3 afterwards).
 *
 * 1.3 (11.12.2026): output selectable with ENV:mhia314/Output = PAULA (default) or
 * USB / ALSA / PI (sound card on the Pi). The helper process reads it on every
 * MHIAllocDecoder, tells pimhi.py ('O' 'P' / 'O' 'A') and the Paula process is only
 * started for PAULA, so Paula stays free otherwise. Needs pimhi.py with 'O' support;
 * an older pimhi.py ignores 'O' and keeps its PIMHI_SINK_MODE.
 *
 * 1.2 (07.12.2026): no DOS calls (log, Delay) from a plain task, race on
 * d->dead in MHIQueueBuffer, volatile handshake flags.
 *
 * Design:
 *  - MHI calls come from the player task (e.g. HippoPlayer). They only touch
 *    shared state under a semaphore and wake the helper process; they never
 *    wait for the A314.
 *  - A second process ("mhia314 audio", formerly the stand-alone program
 *    piaudio) plays the audio the Pi sends through piaudio.py on Paula. It is
 *    started by MHIAllocDecoder and stopped by MHIFreeDecoder, so nothing has
 *    to be started by hand any more. The service "piaudio" must be known to
 *    a314d on the Pi, as before.
 *  - The helper process owns the a314.device connection. It copies the
 *    queued MP3 data in 4 KB chunks to A314 memory (2 staging buffers) and
 *    tells the Pi where to fetch them ('D' messages). The Pi answers with 'K'
 *    after a chunk went into the decoder. When all chunks of a buffer are
 *    acknowledged it moves to the "empty" list and the player is signalled.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/libraries.h>
#include <exec/semaphores.h>
#include <exec/execbase.h>
#include <exec/io.h>
#include <devices/audio.h>
#include <dos/dos.h>
#include <dos/dostags.h>
#include <dos/var.h>
#include <proto/exec.h>
#include <proto/dos.h>

#include "mhi.h"
#include "a314device/a314.h"
#include "a314_inline.h"

/* Formats announced to the host program (MIME list, see the MHIQuery docs).
 * Default (1.3): the wide list, pimhi.py sends non-MP3 streams to ffmpeg.
 * Build with -DMHI_MP3_ONLY for an old pimhi.py that only has mpg123. */
#ifndef MHI_MP3_ONLY
#define MHI_CAPABILITIES \
	"audio/mpeg{audio/mp2,audio/mp3}," \
	"audio/ogg{audio/vorbis,audio/opus,audio/flac}," \
	"audio/flac,audio/aac,audio/mp4{audio/aac},audio/wav,audio/aiff"
#else
#define MHI_CAPABILITIES "audio/mpeg{audio/mp2,audio/mp3}"
#endif

#define SERVICE_NAME "pimhi"
#define CHUNK        4096
#define MAXFLIGHT    2

struct ExecBase *SysBase;
struct DosLibrary *DOSBase;
struct Library *A314Base;
static BPTR g_seglist;

struct Buf
{
	struct MinNode node;
	APTR data;
	ULONG size;
	ULONG sent;		/* bytes copied to A314 memory */
	ULONG acked;		/* bytes acknowledged by the Pi */
};

struct Chunk
{
	struct Buf *buf;	/* NULL if the buffer was flushed meanwhile */
	ULONG len;
};

struct Decoder
{
	struct SignalSemaphore sem;
	struct MinList queue;	/* not (completely) sent yet */
	struct MinList sentl;	/* completely sent, waiting for acks */
	struct MinList empty;	/* consumed, waiting for MHIGetEmpty */

	struct Task *app;
	ULONG app_mask;

	struct Task *helper;
	ULONG wake_mask;

	struct Task *caller;	/* task waiting for start/stop handshake */
	ULONG hs_mask;

	struct Task *audio_task;	/* Paula output process, stopped with SIGBREAKF_CTRL_C */
	volatile BOOL use_paula;	/* from ENV:mhia314/Output, set by the helper */
	volatile BOOL audio_ok;
	volatile BOOL helper_done;
	volatile BOOL audio_done;

	volatile BOOL init_ok;
	volatile BOOL quit;
	BOOL dead;		/* connection to the Pi lost */
	BOOL idle;		/* Pi reported: everything has been played out */
	UBYTE state;
	UBYTE wire_state;	/* last transport state successfully sent to the Pi */
	ULONG stop_gen, sent_stop_gen;	/* every Stop must be delivered, even if state is already STOPPED */
	UBYTE volume;
	UWORD eq_dirty;		/* bit n: eq_value[n] (MHIP_* 3..13) has to be sent */
	UBYTE eq_value[MHIP_BAND9 + 1];	/* 0 = max. cut .. 50 = unity .. 100 = max. boost */
	BOOL volume_dirty;	/* retain only the newest value instead of queueing updates */

	struct Chunk fl[MAXFLIGHT];
	int fl_head, fl_count;
	int next_slot;
	ULONG stage[2];
};

static struct Decoder *g_dec;
static ULONG g_conn_count;
static struct SignalSemaphore g_dec_sem;

/* ------------------------------------------------------------------ helper */

struct HelperCtx
{
	struct MsgPort *sync_mp, *read_mp;
	struct A314_IORequest *sync_req, *read_req;
	BOOL dev_open, connected, read_pending;
	ULONG socket;
	char rbuf[64];
};

static void a314_cmd(ULONG socket, struct MsgPort *mp, struct A314_IORequest *ior,
		     UWORD cmd, char *buf, int len)
{
	ior->a314_Request.io_Message.mn_ReplyPort = mp;
	ior->a314_Request.io_Command = cmd;
	ior->a314_Request.io_Error = 0;
	ior->a314_Socket = socket;
	ior->a314_Buffer = buf;
	ior->a314_Length = len;
	SendIO((struct IORequest *)ior);
}

static BYTE a314_sync(struct HelperCtx *h, UWORD cmd, char *buf, int len)
{
	a314_cmd(h->socket, h->sync_mp, h->sync_req, cmd, buf, len);
	WaitPort(h->sync_mp);
	GetMsg(h->sync_mp);
	return h->sync_req->a314_Request.io_Error;
}

static void start_read(struct Decoder *d, struct HelperCtx *h)
{
	a314_cmd(h->socket, h->read_mp, h->read_req, A314_READ, h->rbuf, sizeof(h->rbuf));
	h->read_pending = TRUE;
}

/* Hand every buffer back to the player (caller holds the semaphore). */
static BOOL flush_all(struct Decoder *d)
{
	struct Node *n;
	BOOL any = FALSE;
	int i;

	for (i = 0; i < d->fl_count; i++)
		d->fl[(d->fl_head + i) & (MAXFLIGHT - 1)].buf = NULL;

	while ((n = (struct Node *)RemHead((struct List *)&d->queue)))
	{
		AddTail((struct List *)&d->empty, n);
		any = TRUE;
	}
	while ((n = (struct Node *)RemHead((struct List *)&d->sentl)))
	{
		AddTail((struct List *)&d->empty, n);
		any = TRUE;
	}
	return any;
}

/* Connection to the Pi (or the Paula output) lost: report OUT_OF_DATA instead of
 * hanging the player. */
static void mark_dead(struct Decoder *d)
{
	BOOL any;

	ObtainSemaphore(&d->sem);
	d->dead = TRUE;
	d->idle = TRUE;
	d->fl_count = 0;
	any = flush_all(d);
	ReleaseSemaphore(&d->sem);
	if (any)
		Signal(d->app, d->app_mask);
}

static void ack_one(struct Decoder *d)
{
	BOOL notify = FALSE;

	ObtainSemaphore(&d->sem);
	if (d->fl_count > 0)
	{
		struct Chunk *c = &d->fl[d->fl_head];
		d->fl_head = (d->fl_head + 1) & (MAXFLIGHT - 1);
		d->fl_count--;
		if (c->buf)
		{
			struct Buf *b = c->buf;
			b->acked += c->len;
			if (b->acked >= b->size)
			{
				Remove((struct Node *)b);
				AddTail((struct List *)&d->empty, (struct Node *)b);
				notify = TRUE;
			}
		}
	}
	ReleaseSemaphore(&d->sem);

	if (notify)
		Signal(d->app, d->app_mask);
}

static void on_idle(struct Decoder *d)
{
	BOOL notify = FALSE;

	ObtainSemaphore(&d->sem);
	if (d->state == MHIF_PLAYING &&
	    d->queue.mlh_Head->mln_Succ == NULL &&
	    d->sentl.mlh_Head->mln_Succ == NULL &&
	    d->fl_count == 0)
	{
		d->idle = TRUE;
		notify = TRUE;
	}
	ReleaseSemaphore(&d->sem);

	/* wake the player so it re-checks MHIGetStatus() */
	if (notify)
		Signal(d->app, d->app_mask);
}

static void handle_reads(struct Decoder *d, struct HelperCtx *h)
{
	while (GetMsg(h->read_mp))
	{
		h->read_pending = FALSE;
		if (h->read_req->a314_Request.io_Error != A314_READ_OK)
		{
			/* EOS / reset / error: the Pi service is gone */
			mark_dead(d);
			return;
		}
		else
		{
			int i, n = h->read_req->a314_Length;
			if (n > (int)sizeof(h->rbuf))
				n = sizeof(h->rbuf);
			for (i = 0; i < n; i++)
			{
				if (h->rbuf[i] == 'K')
					ack_one(d);
				else if (h->rbuf[i] == 'I')
					on_idle(d);
			}
			start_read(d, h);
		}
	}
}

static void send_cmds(struct Decoder *d, struct HelperCtx *h)
{
	for (;;)
	{
		char m[3];
		int len = 1;
		UBYTE cmd = 0, target_state = MHIF_STOPPED, value = 0, param = 0;
		ULONG gen = 0;
		BOOL have_cmd = FALSE;
		BYTE r;

		ObtainSemaphore(&d->sem);
		if (d->dead)
		{
			ReleaseSemaphore(&d->sem);
			return;
		}

		/* A Stop is a flush barrier, so it must precede later Play/data. */
		if (d->sent_stop_gen != d->stop_gen)
		{
			cmd = 'S';
			gen = d->stop_gen;
			have_cmd = TRUE;
		}
		else if (d->state == MHIF_PLAYING && d->wire_state != MHIF_PLAYING)
		{
			cmd = 'P';
			target_state = MHIF_PLAYING;
			have_cmd = TRUE;
		}
		else if (d->state == MHIF_PAUSED && d->wire_state != MHIF_PAUSED)
		{
			if (d->wire_state == MHIF_STOPPED)
			{
				cmd = 'P';
				target_state = MHIF_PLAYING;
			}
			else
			{
				cmd = 'A';
				target_state = MHIF_PAUSED;
			}
			have_cmd = TRUE;
		}
		else if (d->volume_dirty)
		{
			cmd = 'V';
			value = d->volume;
			len = 2;
			have_cmd = TRUE;
		}
		else if (d->eq_dirty)
		{
			for (param = MHIP_BASS; !(d->eq_dirty & (1U << param)); param++)
				;
			d->eq_dirty &= ~(1U << param);	/* a newer value sets it again */
			cmd = 'E';
			value = d->eq_value[param];
			len = 3;
			have_cmd = TRUE;
		}

		if (have_cmd)
		{
			m[0] = cmd;
			m[1] = (cmd == 'E') ? param : value;
			m[2] = value;
		}
		ReleaseSemaphore(&d->sem);
		if (!have_cmd)
			return;

		r = a314_sync(h, A314_WRITE, m, len);
		if (r != A314_WRITE_OK)
		{
			mark_dead(d);
			return;
		}

		ObtainSemaphore(&d->sem);
		if (cmd == 'S')
		{
			d->sent_stop_gen = gen;
			d->wire_state = MHIF_STOPPED;
		}
		else if (cmd == 'P' || cmd == 'A')
			d->wire_state = target_state;
		else if (cmd == 'V')
		{
			if (d->volume == value)
				d->volume_dirty = FALSE;
		}
		ReleaseSemaphore(&d->sem);
	}
}

/* Send at most one data chunk so newly posted transport commands are handled
 * before another chunk can cross a Stop/Play boundary. */
static BOOL feed_one(struct Decoder *d, struct HelperCtx *h)
{
	struct Buf *b;
	char m[7];
	ULONG n, addr;
	int slot, idx;
	BYTE r;

	ObtainSemaphore(&d->sem);
	if (d->dead || d->fl_count >= MAXFLIGHT)
	{
		ReleaseSemaphore(&d->sem);
		return FALSE;
	}
	b = (struct Buf *)d->queue.mlh_Head;
	if (!b->node.mln_Succ)
	{
		ReleaseSemaphore(&d->sem);
		return FALSE;
	}

	n = b->size - b->sent;
	if (n > CHUNK)
		n = CHUNK;

	slot = d->next_slot;
	d->next_slot ^= 1;
	addr = d->stage[slot];
	WriteMemA314(addr, (char *)b->data + b->sent, n);

	idx = (d->fl_head + d->fl_count) & (MAXFLIGHT - 1);
	d->fl[idx].buf = b;
	d->fl[idx].len = n;
	d->fl_count++;

	b->sent += n;
	if (b->sent >= b->size)
	{
		Remove((struct Node *)b);
		AddTail((struct List *)&d->sentl, (struct Node *)b);
	}
	ReleaseSemaphore(&d->sem);

	m[0] = 'D';
	m[1] = (addr >> 24) & 0xff;
	m[2] = (addr >> 16) & 0xff;
	m[3] = (addr >> 8) & 0xff;
	m[4] = addr & 0xff;
	m[5] = (n >> 8) & 0xff;
	m[6] = n & 0xff;
	r = a314_sync(h, A314_WRITE, m, 7);
	if (r != A314_WRITE_OK)
	{
		mark_dead(d);
		return FALSE;
	}
	return TRUE;
}

/* dos.library may only be called from a process. MHI calls can come from a
 * plain task (e.g. a player subtask). */
static BOOL is_process(void)
{
	return (BOOL)(((struct Task *)FindTask(NULL))->tc_Node.ln_Type == NT_PROCESS);
}

/* Diagnostics: write the failed init step to T:mhia314.log (one line). */
static void write_log(const char *step, LONG code)
{
	char line[96];
	char *p = line;
	const char *q = step;
	ULONG v = (ULONG)code;
	BPTR f;
	int i;

	if (!is_process())
		return;

	while (*q && p < line + 60)
		*p++ = *q++;
	*p++ = ' '; *p++ = 'e'; *p++ = 'r'; *p++ = 'r'; *p++ = '=';
	for (i = 28; i >= 0; i -= 4)
		*p++ = "0123456789abcdef"[(v >> i) & 15];
	*p++ = '\n';

	f = Open("T:mhia314.log", MODE_READWRITE);
	if (f)
	{
		Seek(f, 0, OFFSET_END);
		Write(f, line, p - line);
		Close(f);
	}
}

/* ENV:mhia314/Output: PAULA (default) or USB / ALSA / PI. Only from a process. */
#define OUTPUT_VAR "mhia314/Output"

static BOOL want_paula(void)
{
	char v[16];
	LONG n = GetVar(OUTPUT_VAR, v, sizeof(v), GVF_GLOBAL_ONLY);
	char c;

	if (n <= 0)
		return TRUE;
	c = v[0] | 0x20;
	return (BOOL)!(c == 'u' || c == 'a' || c == 'p' && (v[1] | 0x20) == 'i');
}

static void helper_main(void)
{
	struct Decoder *d = g_dec;
	struct HelperCtx h;
	BYTE wake_bit = -1;
	struct Task *app = d->caller;
	ULONG hs = d->hs_mask;
	ULONG read_mask = 0;
	const char *step = NULL;
	LONG code = 0;

	h.sync_mp = h.read_mp = NULL;
	h.sync_req = h.read_req = NULL;
	h.dev_open = h.connected = h.read_pending = FALSE;
	h.socket = (ULONG)FindTask(NULL) + (++g_conn_count);
	d->stage[0] = d->stage[1] = INVALID_A314_ADDRESS;
	d->helper = FindTask(NULL);

	wake_bit = AllocSignal(-1);
	h.sync_mp = CreateMsgPort();
	h.read_mp = CreateMsgPort();
	if (wake_bit < 0 || !h.sync_mp || !h.read_mp)
	{
		step = "signal/msgport";
		goto fail;
	}
	d->wake_mask = 1L << wake_bit;
	read_mask = 1L << h.read_mp->mp_SigBit;

	h.sync_req = (struct A314_IORequest *)CreateIORequest(h.sync_mp, sizeof(struct A314_IORequest));
	h.read_req = (struct A314_IORequest *)CreateIORequest(h.read_mp, sizeof(struct A314_IORequest));
	if (!h.sync_req || !h.read_req)
	{
		step = "CreateIORequest";
		goto fail;
	}

	if (OpenDevice(A314_NAME, 0, (struct IORequest *)h.sync_req, 0))
	{
		step = "OpenDevice a314.device";
		goto fail;
	}
	h.dev_open = TRUE;
	A314Base = &(h.sync_req->a314_Request.io_Device->dd_Library);
	CopyMem(h.sync_req, h.read_req, sizeof(struct A314_IORequest));

	d->stage[0] = AllocMemA314(CHUNK);
	d->stage[1] = AllocMemA314(CHUNK);
	if (d->stage[0] == INVALID_A314_ADDRESS || d->stage[1] == INVALID_A314_ADDRESS)
	{
		step = "AllocMemA314";
		goto fail;
	}

	{
		BYTE r = a314_sync(&h, A314_CONNECT, SERVICE_NAME, sizeof(SERVICE_NAME) - 1);
		if (r != A314_CONNECT_OK)
		{
			step = "A314_CONNECT";
			code = r;
			goto fail;
		}
	}
	h.connected = TRUE;

	{
		char m[2];
		BYTE r;

		d->use_paula = want_paula();
		m[0] = 'O';
		m[1] = d->use_paula ? 'P' : 'A';
		r = a314_sync(&h, A314_WRITE, m, 2);
		if (r != A314_WRITE_OK)
		{
			step = "A314_WRITE output";
			code = r;
			goto fail;
		}
	}

	start_read(d, &h);
	write_log(d->use_paula ? "helper running, output PAULA" : "helper running, output PI", 0);
	d->init_ok = TRUE;
	Signal(app, hs);

	for (;;)
	{
		ULONG sigs = Wait(d->wake_mask | read_mask);

		if (sigs & read_mask)
			handle_reads(d, &h);
		if (d->quit)
			break;
		send_cmds(d, &h);
		while (!d->quit && feed_one(d, &h))
			send_cmds(d, &h);
	}
	goto cleanup;

fail:
	d->init_ok = FALSE;
	if (step)
		write_log(step, code);

cleanup:
	if (h.connected)
		a314_sync(&h, A314_RESET, NULL, 0);
	if (h.read_pending)
	{
		AbortIO((struct IORequest *)h.read_req);
		WaitIO((struct IORequest *)h.read_req);
	}
	if (d->stage[1] != INVALID_A314_ADDRESS)
		FreeMemA314(d->stage[1], CHUNK);
	if (d->stage[0] != INVALID_A314_ADDRESS)
		FreeMemA314(d->stage[0], CHUNK);
	if (h.dev_open)
		CloseDevice((struct IORequest *)h.sync_req);
	if (h.read_req)
		DeleteIORequest((struct IORequest *)h.read_req);
	if (h.sync_req)
		DeleteIORequest((struct IORequest *)h.sync_req);
	if (h.read_mp)
		DeleteMsgPort(h.read_mp);
	if (h.sync_mp)
		DeleteMsgPort(h.sync_mp);
	if (wake_bit >= 0)
		FreeSignal(wake_bit);

	/* Whoever is waiting for us now (MHIAllocDecoder on failure, MHIFreeDecoder
	 * on shutdown) stored its task and signal mask in d just before waking us.
	 * Re-read them here: the copies taken at start-up are stale after
	 * MHIFreeDecoder allocated a new signal bit. */
	app = d->caller;
	hs = d->hs_mask;

	/* d may be freed by the other task as soon as we signal: do not touch it
	 * afterwards. Forbid() keeps the library code from being unloaded
	 * before this process has fully left it. */
	Forbid();
	d->helper_done = TRUE;
	if (hs)
		Signal(app, hs);
}

/* ------------------------------------------------------------ helper utils */

/* NewList() lives in amiga.lib, which we do not link; do it by hand. */
static void init_list(struct MinList *l)
{
	l->mlh_Head = (struct MinNode *)&l->mlh_Tail;
	l->mlh_Tail = NULL;
	l->mlh_TailPred = (struct MinNode *)&l->mlh_Head;
}

static void wake_helper(struct Decoder *d)
{
	if (d->helper)
		Signal(d->helper, d->wake_mask);
}

static void free_list(struct MinList *l)
{
	struct Node *n;
	while ((n = (struct Node *)RemHead((struct List *)l)))
		FreeVec(n);
}

/* Fallback for shutdown when the caller has no free Exec signal bit. */
static void wait_for_done(volatile BOOL *done)
{
	BOOL proc = is_process();

	/* Delay() only in a process; a plain task polls (the helper and audio
	 * processes run at higher priority and get the CPU anyway). */
	while (!*done)
		if (proc)
			Delay(1);
}

/* ------------------------------------------------------------ audio process */

/*
 * Paula playback of the audio that pimhi.py writes into piaudio.py's pipe.
 * This is the former stand-alone program piaudio.c: two double buffers of
 * 50 ms (8 bit signed, left + right) in chip memory, the Pi fills them and is
 * told over the "piaudio" service which one is free. The process runs until
 * MHIFreeDecoder signals it with SIGBREAKF_CTRL_C. If it breaks down at run
 * time it releases Paula, marks the decoder dead and waits for that signal, so
 * that d->audio_task stays valid for the whole life of the decoder.
 */

#define AU_SERVICE	"piaudio"
#define AU_FREQ		18000		/* = PIAUDIO_RATE in pimhi.py = FREQ in piaudio.py */
#define AU_BUFFER_MS	50
#define AU_SAMPLES	(AU_FREQ * AU_BUFFER_MS / 1000)
#define AU_PERIOD	197		/* 3546895 / 197 = 18004 Hz */

#define CH_R0		1
#define CH_L0		2
#define CH_L1		4
#define CH_R1		8
#define LEFT_CHAN_MASK	(CH_L0 | CH_L1)
#define RIGHT_CHAN_MASK	(CH_R0 | CH_R1)

struct AudioCtx
{
	struct MsgPort *sync_mp, *async_mp;
	struct A314_IORequest *sync_req, *write_req;
	struct IOAudio *sync_audio, *au[4];
	BOOL au_active[4];
	char *buf[4];			/* [0],[1] = L/R of set 0, [2],[3] = L/R of set 1 */
	ULONG a314_buf[2];
	ULONG awbuf[2];			/* ULONG: keeps the buffer word aligned */
	ULONG channels;
	ULONG socket;
	BOOL dev_open, audio_open, connected, write_pending, a314_chip;
};

static void zero_mem(void *p, ULONG n)
{
	UBYTE *b = p;

	while (n--)
		*b++ = 0;
}

static BYTE au_sync(struct AudioCtx *a, UWORD cmd, char *buf, int len)
{
	a314_cmd(a->socket, a->sync_mp, a->sync_req, cmd, buf, len);
	WaitPort(a->sync_mp);
	GetMsg(a->sync_mp);
	return a->sync_req->a314_Request.io_Error;
}

static void au_submit(struct AudioCtx *a, int index)
{
	ULONG mask = ((index & 1) == 0) ? LEFT_CHAN_MASK : RIGHT_CHAN_MASK;
	struct IOAudio *r = a->au[index];

	r->ioa_Request.io_Message.mn_ReplyPort = a->async_mp;
	r->ioa_Request.io_Command = CMD_WRITE;
	r->ioa_Request.io_Flags = ADIOF_PERVOL;
	r->ioa_Request.io_Unit = (struct Unit *)(a->channels & mask);
	r->ioa_Data = (UBYTE *)a->buf[index];
	r->ioa_Length = AU_SAMPLES;
	r->ioa_Period = AU_PERIOD;
	r->ioa_Volume = 64;
	r->ioa_Cycles = 1;
	begin_io((struct IORequest *)r);
	a->au_active[index] = TRUE;
}

static void audio_main(void)
{
	static UBYTE which_channels[4] = { CH_L0 | CH_R0, CH_L0 | CH_R1, CH_L1 | CH_R0, CH_L1 | CH_R1 };
	struct Decoder *d = g_dec;
	struct AudioCtx a;
	struct Task *app = d->caller;
	ULONG hs = d->hs_mask;
	ULONG portsig;
	const char *step = NULL;
	LONG code = 0;
	BOOL init_done = FALSE, quit_req = FALSE, failed = FALSE;
	int back = 0, pending = 0, i;
	BYTE r;

	zero_mem(&a, sizeof(a));
	a.a314_buf[0] = a.a314_buf[1] = INVALID_A314_ADDRESS;
	a.socket = (ULONG)FindTask(NULL) + (++g_conn_count);
	d->audio_task = FindTask(NULL);

	a.sync_mp = CreateMsgPort();
	a.async_mp = CreateMsgPort();
	if (!a.sync_mp || !a.async_mp)
	{
		step = "audio msgport";
		goto fail;
	}

	a.sync_req = (struct A314_IORequest *)CreateIORequest(a.sync_mp, sizeof(struct A314_IORequest));
	a.write_req = (struct A314_IORequest *)CreateIORequest(a.sync_mp, sizeof(struct A314_IORequest));
	if (!a.sync_req || !a.write_req)
	{
		step = "audio CreateIORequest";
		goto fail;
	}

	if (OpenDevice(A314_NAME, 0, (struct IORequest *)a.sync_req, 0))
	{
		step = "audio OpenDevice a314.device";
		goto fail;
	}
	a.dev_open = TRUE;
	A314Base = &(a.sync_req->a314_Request.io_Device->dd_Library);
	CopyMem(a.sync_req, a.write_req, sizeof(struct A314_IORequest));

	/* Chip memory the Pi can reach directly if possible, otherwise copy via A314 memory. */
	a.buf[0] = AllocMem(AU_SAMPLES * 2, MEMF_A314 | MEMF_CHIP | MEMF_CLEAR);
	if (a.buf[0])
	{
		a.buf[2] = AllocMem(AU_SAMPLES * 2, MEMF_A314 | MEMF_CHIP | MEMF_CLEAR);
		if (!a.buf[2])
		{
			step = "audio AllocMem A314 chip";
			goto fail;
		}
		a.a314_chip = TRUE;
	}
	else
	{
		a.buf[0] = AllocMem(AU_SAMPLES * 2, MEMF_CHIP | MEMF_CLEAR);
		a.buf[2] = AllocMem(AU_SAMPLES * 2, MEMF_CHIP | MEMF_CLEAR);
		if (!a.buf[0] || !a.buf[2])
		{
			step = "audio AllocMem chip";
			goto fail;
		}
		a.a314_buf[0] = AllocMemA314(AU_SAMPLES * 2);
		a.a314_buf[1] = AllocMemA314(AU_SAMPLES * 2);
		if (a.a314_buf[0] == INVALID_A314_ADDRESS || a.a314_buf[1] == INVALID_A314_ADDRESS)
		{
			step = "audio AllocMemA314";
			goto fail;
		}
		WriteMemA314(a.a314_buf[0], a.buf[0], AU_SAMPLES * 2);
		WriteMemA314(a.a314_buf[1], a.buf[2], AU_SAMPLES * 2);
	}
	a.buf[1] = a.buf[0] + AU_SAMPLES;
	a.buf[3] = a.buf[2] + AU_SAMPLES;

	a.sync_audio = (struct IOAudio *)CreateIORequest(a.sync_mp, sizeof(struct IOAudio));
	if (!a.sync_audio)
	{
		step = "audio CreateIORequest IOAudio";
		goto fail;
	}
	for (i = 0; i < 4; i++)
	{
		a.au[i] = AllocMem(sizeof(struct IOAudio), MEMF_PUBLIC);
		if (!a.au[i])
		{
			step = "audio AllocMem IOAudio";
			goto fail;
		}
	}

	a.sync_audio->ioa_Request.io_Message.mn_ReplyPort = a.sync_mp;
	a.sync_audio->ioa_Request.io_Message.mn_Node.ln_Pri = 127;
	a.sync_audio->ioa_Request.io_Command = ADCMD_ALLOCATE;
	a.sync_audio->ioa_Request.io_Flags = ADIOF_NOWAIT;
	a.sync_audio->ioa_AllocKey = 0;
	a.sync_audio->ioa_Data = which_channels;
	a.sync_audio->ioa_Length = sizeof(which_channels);

	if (OpenDevice(AUDIONAME, 0, (struct IORequest *)a.sync_audio, 0))
	{
		/* e.g. another program already owns the Paula channels */
		step = "audio OpenDevice audio.device";
		code = a.sync_audio->ioa_Request.io_Error;
		goto fail;
	}
	a.audio_open = TRUE;
	a.channels = (ULONG)a.sync_audio->ioa_Request.io_Unit;
	for (i = 0; i < 4; i++)
		CopyMem(a.sync_audio, a.au[i], sizeof(struct IOAudio));

	r = au_sync(&a, A314_CONNECT, AU_SERVICE, sizeof(AU_SERVICE) - 1);
	if (r != A314_CONNECT_OK)
	{
		step = "audio A314_CONNECT piaudio";
		code = r;
		goto fail;
	}
	a.connected = TRUE;

	if (a.a314_chip)
	{
		a.awbuf[0] = TranslateAddressA314(a.buf[0]);
		a.awbuf[1] = TranslateAddressA314(a.buf[2]);
	}
	else
	{
		a.awbuf[0] = a.a314_buf[0];
		a.awbuf[1] = a.a314_buf[1];
	}
	r = au_sync(&a, A314_WRITE, (char *)a.awbuf, 8);
	if (r != A314_WRITE_OK)
	{
		step = "audio A314_WRITE buffer pointers";
		code = r;
		goto fail;
	}

	a.sync_audio->ioa_Request.io_Command = CMD_STOP;
	DoIO((struct IORequest *)a.sync_audio);
	au_submit(&a, back + 0);
	au_submit(&a, back + 1);
	a.sync_audio->ioa_Request.io_Command = CMD_START;
	DoIO((struct IORequest *)a.sync_audio);
	pending = 2;
	portsig = 1L << a.async_mp->mp_SigBit;

	d->audio_ok = TRUE;
	init_done = TRUE;
	write_log("audio running, channels", a.channels);
	Signal(app, hs);

	for (;;)
	{
		ULONG sigs;
		struct Message *msg;

		if (pending <= 2)
		{
			back ^= 2;
			if (!a.a314_chip)
				ReadMemA314(a.buf[back], a.a314_buf[back >> 1], AU_SAMPLES * 2);
			au_submit(&a, back + 0);
			au_submit(&a, back + 1);
			pending += 2;

			if (!a.write_pending)
			{
				((char *)a.awbuf)[0] = (back == 0) ? 0 : 1;
				a314_cmd(a.socket, a.async_mp, a.write_req, A314_WRITE, (char *)a.awbuf, 1);
				a.write_pending = TRUE;
			}
		}

		sigs = Wait(SIGBREAKF_CTRL_C | portsig);
		if (sigs & SIGBREAKF_CTRL_C)
		{
			quit_req = TRUE;
			break;
		}

		while ((msg = GetMsg(a.async_mp)))
		{
			if (msg == (struct Message *)a.write_req)
			{
				a.write_pending = FALSE;
				if (a.write_req->a314_Request.io_Error != A314_WRITE_OK)
				{
					failed = TRUE;
					code = a.write_req->a314_Request.io_Error;
				}
			}
			else
			{
				for (i = 0; i < 4; i++)
					if (msg == (struct Message *)a.au[i])
						a.au_active[i] = FALSE;
				pending--;
			}
		}
		if (failed)
		{
			step = "audio run (a314 write)";
			break;
		}
	}
	goto cleanup;

fail:
	if (step)
		write_log(step, code);

cleanup:
	write_log("audio cleanup, quit_req", quit_req);
	if (a.connected)
		au_sync(&a, A314_RESET, NULL, 0);
	if (a.write_pending)
	{
		AbortIO((struct IORequest *)a.write_req);
		WaitIO((struct IORequest *)a.write_req);
	}
	for (i = 0; i < 4; i++)
	{
		if (a.au_active[i])
		{
			AbortIO((struct IORequest *)a.au[i]);
			WaitIO((struct IORequest *)a.au[i]);
		}
	}
	if (a.audio_open)
	{
		a.sync_audio->ioa_Request.io_Command = ADCMD_FREE;
		a.sync_audio->ioa_Request.io_Flags = 0;
		DoIO((struct IORequest *)a.sync_audio);
		CloseDevice((struct IORequest *)a.sync_audio);
	}
	for (i = 3; i >= 0; i--)
		if (a.au[i])
			FreeMem(a.au[i], sizeof(struct IOAudio));
	if (a.sync_audio)
		DeleteIORequest((struct IORequest *)a.sync_audio);
	if (a.a314_buf[1] != INVALID_A314_ADDRESS)
		FreeMemA314(a.a314_buf[1], AU_SAMPLES * 2);
	if (a.a314_buf[0] != INVALID_A314_ADDRESS)
		FreeMemA314(a.a314_buf[0], AU_SAMPLES * 2);
	if (a.buf[2])
		FreeMem(a.buf[2], AU_SAMPLES * 2);
	if (a.buf[0])
		FreeMem(a.buf[0], AU_SAMPLES * 2);
	if (a.dev_open)
		CloseDevice((struct IORequest *)a.sync_req);
	if (a.write_req)
		DeleteIORequest((struct IORequest *)a.write_req);
	if (a.sync_req)
		DeleteIORequest((struct IORequest *)a.sync_req);
	if (a.async_mp)
		DeleteMsgPort(a.async_mp);
	if (a.sync_mp)
		DeleteMsgPort(a.sync_mp);

	if (init_done && !quit_req)
	{
		/* broke down while running: tell the player, then wait to be stopped */
		mark_dead(d);
		Wait(SIGBREAKF_CTRL_C);
	}

	/* Same rules as at the end of helper_main: re-read the waiting task, do not
	 * touch d afterwards, Forbid() until we have left the library code. */
	app = d->caller;
	hs = d->hs_mask;
	Forbid();
	d->audio_done = TRUE;
	if (hs)
		Signal(app, hs);
}

/* Ask the audio process to finish and wait for it (d->caller / d->hs_mask must be set). */
static void stop_audio(struct Decoder *d, BYTE bit, ULONG hs)
{
	Signal(d->audio_task, SIGBREAKF_CTRL_C);
	if (bit >= 0)
		Wait(hs);
	else
		wait_for_done(&d->audio_done);
}

/* Ask the helper process to finish and wait for it (d->caller / d->hs_mask must be set). */
static void stop_helper(struct Decoder *d, BYTE bit, ULONG hs)
{
	/* The helper runs at higher priority and may already be awake (an answer from
	 * the Pi). Once it sees d->quit it can finish completely before we go on, and
	 * Signal() would then hit a task that no longer exists. Forbid() makes setting
	 * the flag and signalling one step (1.5). */
	Forbid();
	d->quit = TRUE;
	wake_helper(d);
	Permit();
	if (bit >= 0)
		Wait(hs);
	else
		wait_for_done(&d->helper_done);
}

/* ------------------------------------------------------------ MHI functions */

APTR MHIAllocDecoder(struct Task *task, ULONG mhisignal)
{
	struct Decoder *d;
	BYTE bit;
	ULONG hs;

	ObtainSemaphore(&g_dec_sem);
	if (g_dec)
	{
		ReleaseSemaphore(&g_dec_sem);
		return NULL;		/* single decoder only */
	}

	d = AllocVec(sizeof(struct Decoder), MEMF_PUBLIC | MEMF_CLEAR);
	if (!d)
	{
		ReleaseSemaphore(&g_dec_sem);
		return NULL;
	}

	if (is_process())
		DeleteFile("T:mhia314.log");
	write_log("MHIAllocDecoder", 0);

	InitSemaphore(&d->sem);
	init_list(&d->queue);
	init_list(&d->sentl);
	init_list(&d->empty);
	d->app = task;
	d->app_mask = mhisignal;
	d->state = MHIF_STOPPED;
	d->wire_state = MHIF_STOPPED;

	bit = AllocSignal(-1);
	if (bit < 0)
	{
		FreeVec(d);
		ReleaseSemaphore(&g_dec_sem);
		return NULL;
	}
	hs = 1L << bit;
	d->caller = FindTask(NULL);
	d->hs_mask = hs;
	g_dec = d;

	/* 1st the helper: it reads ENV:mhia314/Output (it is a process, the caller
	 * may be a plain task) and tells pimhi.py which output to use. Then, for
	 * Paula only, the Paula output process. pimhi.py opens the audio pipe only
	 * when the first data arrives, i.e. after MHIAllocDecoder has returned.
	 * Each process signals once after init (or once at its end if init failed). */
	if (!CreateNewProcTags(NP_Entry, (ULONG)helper_main,
			       NP_Name, (ULONG)"mhia314 helper",
			       NP_StackSize, 8192,
			       NP_Priority, 10,
			       TAG_DONE))
		goto fail;
	Wait(hs);
	if (!d->init_ok)
		goto fail;

	if (d->use_paula)
	{
		if (!CreateNewProcTags(NP_Entry, (ULONG)audio_main,
				       NP_Name, (ULONG)"mhia314 audio",
				       NP_StackSize, 8192,
				       NP_Priority, 50,
				       TAG_DONE))
		{
			stop_helper(d, bit, hs);
			goto fail;
		}
		Wait(hs);
		if (!d->audio_ok)
		{
			stop_helper(d, bit, hs);
			goto fail;
		}
	}

	write_log("MHIAllocDecoder ok", 0);
	FreeSignal(bit);
	ReleaseSemaphore(&g_dec_sem);
	return d;

fail:
	write_log("MHIAllocDecoder FAILED", 0);
	g_dec = NULL;
	FreeSignal(bit);
	FreeVec(d);
	ReleaseSemaphore(&g_dec_sem);
	return NULL;
}

void MHIFreeDecoder(APTR handle)
{
	struct Decoder *d = handle;
	BYTE bit;
	ULONG hs;

	ObtainSemaphore(&g_dec_sem);
	if (!d || d != g_dec)
	{
		ReleaseSemaphore(&g_dec_sem);
		return;
	}

	write_log("MHIFreeDecoder", 0);
	bit = AllocSignal(-1);
	hs = (bit >= 0) ? (1L << bit) : 0;
	d->caller = FindTask(NULL);
	d->hs_mask = hs;
	stop_helper(d, bit, hs);
	if (d->audio_task)
		stop_audio(d, bit, hs);
	if (bit >= 0)
		FreeSignal(bit);
	/* helper and audio process are gone */
	free_list(&d->queue);
	free_list(&d->sentl);
	free_list(&d->empty);
	g_dec = NULL;
	FreeVec(d);
	ReleaseSemaphore(&g_dec_sem);
}

LONG MHIQueueBuffer(APTR handle, APTR buffer, ULONG size)
{
	struct Decoder *d = handle;
	struct Buf *b;
	BOOL to_empty;

	if (!d)
		return FALSE;
	b = AllocVec(sizeof(struct Buf), MEMF_PUBLIC | MEMF_CLEAR);
	if (!b)
		return FALSE;
	b->data = buffer;
	b->size = size;

	ObtainSemaphore(&d->sem);
	d->idle = d->dead;
	/* decide once under the semaphore: d->dead may change right after release */
	to_empty = (size == 0 || d->dead);
	if (to_empty)
		AddTail((struct List *)&d->empty, (struct Node *)b);
	else
		AddTail((struct List *)&d->queue, (struct Node *)b);
	ReleaseSemaphore(&d->sem);

	if (to_empty)
		Signal(d->app, d->app_mask);
	else
		wake_helper(d);
	return TRUE;
}

APTR MHIGetEmpty(APTR handle)
{
	struct Decoder *d = handle;
	struct Buf *b;
	APTR data = NULL;

	if (!d)
		return NULL;
	ObtainSemaphore(&d->sem);
	b = (struct Buf *)RemHead((struct List *)&d->empty);
	ReleaseSemaphore(&d->sem);
	if (b)
	{
		data = b->data;
		FreeVec(b);
	}
	return data;
}

ULONG MHIGetStatus(APTR handle)
{
	struct Decoder *d = handle;
	ULONG st;

	if (!d)
		return MHIF_STOPPED;
	ObtainSemaphore(&d->sem);
	st = d->state;
	if (st == MHIF_PLAYING && d->idle &&
	    d->queue.mlh_Head->mln_Succ == NULL &&
	    d->sentl.mlh_Head->mln_Succ == NULL &&
	    d->fl_count == 0)
		st = MHIF_OUT_OF_DATA;
	ReleaseSemaphore(&d->sem);
	return st;
}

void MHIPlay(APTR handle)
{
	struct Decoder *d = handle;
	if (!d)
		return;
	ObtainSemaphore(&d->sem);
	if (d->state != MHIF_PLAYING)
		d->state = MHIF_PLAYING;
	ReleaseSemaphore(&d->sem);
	wake_helper(d);
}

void MHIStop(APTR handle)
{
	struct Decoder *d = handle;
	if (!d)
		return;
	ObtainSemaphore(&d->sem);
	d->state = MHIF_STOPPED;
	d->idle = d->dead;
	flush_all(d);
	/* MHI: after MHIStop every buffer is forgotten and the player queues
	 * them again (HippoPlayer seek: all 8 buffers straight from its own
	 * memory). Handing them back through MHIGetEmpty made the player fill
	 * buffers that were already queued again -> overwritten data, choppy
	 * and garbled sound after every seek (1.4). */
	free_list(&d->empty);
	d->stop_gen++;
	ReleaseSemaphore(&d->sem);
	wake_helper(d);
}

/* Per MHI docs: only pauses; MHIPlay resumes. */
void MHIPause(APTR handle)
{
	struct Decoder *d = handle;
	if (!d)
		return;
	ObtainSemaphore(&d->sem);
	if (d->state == MHIF_PLAYING)
	{
		d->state = MHIF_PAUSED;
	}
	ReleaseSemaphore(&d->sem);
	wake_helper(d);
}

ULONG MHIQuery(ULONG query)
{
	switch (query)
	{
	case MHIQ_CAPABILITIES:    return (ULONG)MHI_CAPABILITIES;
	case MHIQ_DECODER_NAME:    return (ULONG)"A314 MPEG decoder (pimhi)";
	case MHIQ_DECODER_VERSION: return (ULONG)"1.6";
	case MHIQ_AUTHOR:          return (ULONG)"mhia314";
	case MHIQ_IS_HARDWARE:     return MHIF_TRUE;
	case MHIQ_IS_68K:          return MHIF_TRUE;
	case MHIQ_IS_PPC:          return MHIF_FALSE;
	case MHIQ_MPEG1:
	case MHIQ_MPEG2:
	case MHIQ_MPEG25:
	case MHIQ_LAYER1:
	case MHIQ_LAYER2:
	case MHIQ_LAYER3:
	case MHIQ_VARIABLE_BITRATE:
	case MHIQ_JOINT_STEREO:
	case MHIQ_VOLUME_CONTROL:
	case MHIQ_BASS_CONTROL:
	case MHIQ_MID_CONTROL:
	case MHIQ_TREBLE_CONTROL:
	case MHIQ_PREFACTOR_CONTROL:
	case MHIQ_5_BAND_EQ:
	case MHIQ_10_BAND_EQ:      return MHIF_SUPPORTED;
	default:                   return MHIF_UNSUPPORTED;
	}
}

void MHISetParam(APTR handle, ULONG param, ULONG value)
{
	struct Decoder *d = handle;
	if (!d)
		return;
	if ((UWORD)param == MHIP_VOLUME)
	{
		if (value > 100)
			value = 100;
		ObtainSemaphore(&d->sem);
		d->volume = (UBYTE)value;
		d->volume_dirty = TRUE;
		ReleaseSemaphore(&d->sem);
		wake_helper(d);
	}
	else if ((UWORD)param >= MHIP_BASS && (UWORD)param <= MHIP_BAND9)
	{
		if (value > 100)
			value = 100;
		ObtainSemaphore(&d->sem);
		d->eq_value[(UWORD)param] = (UBYTE)value;
		d->eq_dirty |= 1U << (UWORD)param;
		ReleaseSemaphore(&d->sem);
		wake_helper(d);
	}
	/* all other parameters (panning, crossmixing) are reported as unsupported */
}

/* ------------------------------------------------------ library boilerplate */

struct Library *LibInit(BPTR seglist, struct Library *lib, struct ExecBase *sysbase)
{
	SysBase = sysbase;
	g_seglist = seglist;
	DOSBase = (struct DosLibrary *)OpenLibrary("dos.library", 36);
	if (!DOSBase)
		return NULL;
	InitSemaphore(&g_dec_sem);
	return lib;
}

struct Library *LibOpen(struct Library *lib)
{
	lib->lib_OpenCnt++;
	lib->lib_Flags &= ~LIBF_DELEXP;
	return lib;
}

BPTR LibExpunge(struct Library *lib)
{
	if (lib->lib_OpenCnt)
	{
		lib->lib_Flags |= LIBF_DELEXP;
		return 0;
	}
	Remove((struct Node *)lib);
	CloseLibrary((struct Library *)DOSBase);
	{
		BPTR seg = g_seglist;
		FreeMem((char *)lib - lib->lib_NegSize, lib->lib_NegSize + lib->lib_PosSize);
		return seg;
	}
}

BPTR LibClose(struct Library *lib)
{
	if (--lib->lib_OpenCnt == 0 && (lib->lib_Flags & LIBF_DELEXP))
		return LibExpunge(lib);
	return 0;
}
