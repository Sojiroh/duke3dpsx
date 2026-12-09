#include <psxcd.h>
#include "psx.h"

#define MAXENTRIES 400

static PakEntry dir[MAXENTRIES];
static int ndir;
static u32 base_lba;
static volatile int busy;                 /* an async read is in flight */
static volatile int armed;                /* ... and CdRead() has returned (the SDK read state is valid) */
static void (*volatile done_cb)(int ok);
static volatile int busy_ticks, busy_limit;   /* vblanks the in-flight read has taken / may take */
static int sync_wait, sync_t0;            /* drive_idle(): waiting for the pause INT2 since this vsync */
extern CdlCB _cd_override_callback;       /* cdrom.c: CdRead()'s sector callback hook */

/* PS1: an async read that has not completed after ASYNC_TIMEOUT vblanks (+ nsectors/2, double speed
   is ~2.5 sectors/vblank) is cancelled and reported as failed (lost CD interrupt / bad disc). */
#define ASYNC_TIMEOUT 120
#define PAUSE_TIMEOUT 90      /* vblanks to wait for the CdlPause that ends a read before sending another */
static u32 bounce[2048 / 4];
void (*pak_progress)(unsigned long bytes);   /* see psx.h */

/* ---- stream mode (pak_stream_begin / pak_stream_end) ----------------------------------------------------------
   A loading screen reads DUKE.DAT with many synchronous pak_read()s, mostly back to back and mostly ascending.  Each
   classic read is a Setloc + ReadN + Pause: ~25 commands for a tile preload of 270 sectors, and the per-command
   overhead (seek, pause) is several times the data time.  In stream mode a read does not pause the drive when it is
   done: the drive keeps reading and the CD IRQ callback below stores the sectors that go on arriving in a small ring.
   The next request continues from there when it starts where the stream is (ring first, then the live sectors
   straight into the caller's buffer), on the last sector delivered (hist: samples that share a sector), or a little
   ahead (the gap is read through and dropped); anything else (backwards, far ahead, a stopped stream, an error)
   pauses the drive and starts a new stream at the request, which is the classic sequence.  If the ring fills up before
   the next request comes, the callback pauses the drive.  A stream that stalls (no sector for STREAM_STALL vblanks
   while a request waits, see pak_tick) or reports INT5 is abandoned and that request is read the classic way.
   Sector numbers below are DUKE.DAT relative, as in pak_read().  The drive is only ever commanded from the main
   thread, except for the Pause the callback sends itself (as the SDK's own sector callback does).  While a memory
   card file is open the stream mode is locked off (pak_stream_lock): the card transfer must not meet CD interrupts. */
#define RING_SECTORS 16        /* sectors stored ahead of the reader: 32 KB */
#define STREAM_GAP 24          /* a forward gap up to this many sectors is read through instead of re-seeking */
#define STREAM_STALL 120       /* vblanks without a sector while a request waits: the stream is given up */
_Static_assert((RING_SECTORS & (RING_SECTORS - 1)) == 0, "ring size must be a power of two");

#define STREAM_BYTES ((RING_SECTORS + 1) * 2048)   /* the ring and the overlap sector */
/* PS1: no static storage: the ring and `hist` live in the top of a primitive buffer (video_scratch_begin) while the stream
   mode is on, which is only while a loading screen is up (a few KB of primitives per frame) */
static u32 (*ring)[2048 / 4];
static int st_on;                          /* pak_stream_begin() .. pak_stream_end() */
static volatile int st_valid;              /* st_next and the ring describe a drive position (cleared by stream_halt) */
static volatile int st_run;                /* the drive is reading and stream_sector() owns the sector interrupts */
static volatile int st_drv;                /* a ReadN is active: no Pause has been sent yet */
static volatile int st_err;                /* error or stall: stream_halt() must run before anything else */
static volatile u32 st_next;               /* sector the next INT1 delivers */
static volatile int ring_head, ring_cnt;   /* slot of the oldest stored sector / number stored: sectors st_next-ring_cnt .. st_next-1 */
static u32 *volatile rx_dst;               /* the reader waits for rx_left sectors, to be stored at rx_dst, after skip_left to drop */
static u32 *hist;                          /* the last sector delivered to a reader (the sector after the ring) ... */
static u32 hist_pos;                       /* ... and its number; valid (hist_ok) as long as the stream is */
static int hist_ok;
static volatile int rx_left, skip_left, st_ticks;

static inline u16 irq_off(void) { u16 m = IRQ_MASK; IRQ_MASK = 0; return m; }   /* a critical section that defers IRQs (psxapi.h) */
static inline void irq_on(u16 m) { IRQ_MASK = m; }

#ifdef PS1_PROF
/* PS1: log of the synchronous reads, reported per loading stage by pak_log_report().  Kinds: C continued the stream
   (from the ring and/or the live sectors), S skipped a forward gap, R new stream (seek), M ring part then a new
   stream for the rest, F fell back to the classic path after an error, P stream mode off. */
#define PLOG_MAX 160
static struct { u32 sector; u16 n, t0, dt; u8 kind, reqs; } plog[PLOG_MAX];
static int plog_n, plog_lost, pk_ring, pk_full, pk_cnt[6], pk_reqs, pk_secs;
static char rd_kind;
#define PROF_KIND(k) (rd_kind = (k))
#else
#define PROF_KIND(k) ((void)0)
#endif

#if defined(PS1_PROF) && defined(PS1_CDTEST) && PS1_CDTEST
static void cdtest(void);
#endif

int pak_init(void)
{
	CdlFILE f;
	CdInit();
	if (!CdSearchFile(&f, "\\DUKE.DAT;1"))
		fatal("DUKE.DAT not found on disc");
	base_lba = CdPosToInt(&f.pos);
	if (pak_read(0, 1, bounce) < 0)
		fatal("cannot read DUKE.DAT header");
	if (memcmp(bounce, "DK3DPAK1", 8))
		fatal("bad DUKE.DAT header");
	ndir = bounce[2];
	if (ndir > MAXENTRIES) fatal("too many pak entries (%d)", ndir);
	int bytes = 12 + ndir * sizeof(PakEntry);
	int sectors = (bytes + 2047) / 2048;
	/* directory starts at byte 12 of sector 0; read all sectors into dir via bounce */
	u32 copied = 0;
	for (int s = 0; s < sectors; s++) {
		if (s) pak_read(s, 1, bounce);
		const u8 *src = (const u8 *)bounce + (s == 0 ? 12 : 0);
		int n = 2048 - (s == 0 ? 12 : 0);
		if (copied + n > (u32)ndir * sizeof(PakEntry)) n = ndir * sizeof(PakEntry) - copied;
		memcpy((u8 *)dir + copied, src, n);
		copied += n;
	}
	dbg("pak: %d entries, lba %u\n", ndir, (unsigned)base_lba);
#if defined(PS1_PROF) && defined(PS1_CDTEST) && PS1_CDTEST
	cdtest();
#endif
	return 0;
}

const PakEntry *pak_find(const char *name)
{
	/* PS1: exact match of the 16-byte name field.  The SDK's strncmp() returns 0 as soon as either string ends, so the
	   old strncmp(dir[i].name, name, 16) was a prefix match in both directions: "E2L1" found "E2L11.MAP" (and
	   "TILEMAP_E2L1" found "TILEMAP_E2L11") whenever the longer name came first in the directory. */
	int n = 0;
	while (n < 16 && name[n]) n++;
	for (int i = 0; i < ndir; i++)
		if (!memcmp(dir[i].name, name, n) && (n == 16 || dir[i].name[n] == 0)) return &dir[i];
	return NULL;
}

/* ---- stream mode internals ---- */

/* CD IRQ context: a sector is ready.  _cd_irq_handler() has already requested the data; this fetches it.  Only
   installed (as _cd_override_callback) while a stream is running, and then only called for INT1. */
static void stream_sector(CdlIntrResult irq, u8 *result)
{
	(void)result;
	if (irq != CdlDataReady) return;
	st_ticks = 0;
	if (skip_left > 0) {               /* the reader is skipping a gap: the data still has to be taken out of the controller */
		CdGetSector(ring[(ring_head + ring_cnt) & (RING_SECTORS - 1)], 2048 / 4);
		skip_left--;
	} else if (rx_left > 0) {          /* the reader waits for this one: straight into its buffer */
		CdGetSector(rx_dst, 2048 / 4);
		rx_dst += 2048 / 4;
		rx_left--;
	} else {                           /* nobody waits: keep it for the next request */
		CdGetSector(ring[(ring_head + ring_cnt) & (RING_SECTORS - 1)], 2048 / 4);
		if (++ring_cnt == RING_SECTORS) {   /* full: stop the drive, the rest is read after a new seek */
			_cd_override_callback = 0;
			st_run = 0;
			st_drv = 0;
			CdCommandF(CdlPause, 0, 0);
#ifdef PS1_PROF
			pk_full++;
#endif
		}
	}
	st_next++;
}

/* CD IRQ context (CdReadyCallback, installed by pak_stream_begin): INT5 is reported here, not to the sector callback.
   The stream is abandoned; the main thread pauses the drive in stream_halt(). */
static void stream_ready(CdlIntrResult irq, u8 *result)
{
	(void)result;
	if (irq != CdlDiskError || !st_run) return;
	_cd_override_callback = 0;
	st_run = 0;
	st_err = 1;
}

/* Main thread: abandon the stream and forget the ring.  The drive is paused (if the callback has not done it already);
   with wait the controller is also done with that pause, i.e. ready for a new command. */
static void stream_halt(int wait)
{
	u16 m = irq_off();
	int reading = st_drv;
	_cd_override_callback = 0;
	st_run = st_drv = st_err = st_valid = hist_ok = 0;
	rx_left = skip_left = 0;
	ring_cnt = 0;
	irq_on(m);
	if (reading) CdControl(CdlPause, 0, 0);   /* BLOCKING command: its INT2 is awaited by CdSync below or by the next reader */
	if (wait) {
		sync_wait = 0;
		CdSync(0, 0);   /* waits (bounded) for the pause to complete */
	}
}

/* Main thread, drive idle: start reading at `sector`; the first n sectors go to dst (while the main thread waits). */
static int stream_start(u32 sector, int n, void *dst)
{
	CdlLOC loc;
	u8 mode = CdlModeSpeed;
	u16 m;
	CdIntToPos(base_lba + sector, &loc);
	/* PS1: without an acknowledged Setloc the read would start at the previous position and return wrong data */
	if (!CdControl(CdlSetloc, &loc, 0)) return 0;
	if (CdMode() != CdlModeSpeed && !CdCommand(CdlSetmode, &mode, 1, 0)) return 0;   /* the mode stays set from the last read */
	m = irq_off();
	st_next = sector;
	ring_head = ring_cnt = 0;
	skip_left = 0;
	rx_dst = (u32 *)dst;
	rx_left = n;
	st_ticks = 0;
	st_err = 0;
	st_valid = st_drv = st_run = 1;
	_cd_override_callback = stream_sector;
	irq_on(m);
	if (!CdCommand(CdlReadN, 0, 0, 0)) { stream_halt(1); return 0; }
	return 1;
}

/* The request starts where the stream is, or a little ahead (or in the ring).  1 = served, 0 = halted, use the classic path. */
static int stream_serve(u32 sector, int nsectors, void *dst)
{
	u8 *out = (u8 *)dst;
	u32 pos = sector;
	int left = nsectors;

#ifdef PS1_PROF
	{
		u16 m = irq_off();
		u32 cur = st_next, rpos = cur - ring_cnt;
		if (!st_valid || st_err) rd_kind = 'R';
		else if (sector >= rpos && sector < cur) rd_kind = sector == rpos ? 'C' : 'S';
		else if (st_run && sector >= cur && sector - cur <= STREAM_GAP) rd_kind = sector == cur ? 'C' : 'S';
		else rd_kind = 'R';
		irq_on(m);
	}
#endif
	while (left > 0 && st_valid && !st_err) {
		int act = 0, slot = 0;
		u16 m = irq_off();
		u32 cur = st_next, rpos = cur - ring_cnt;
		if (pos >= rpos && pos < cur) {                 /* stored in the ring: drop what precedes it, copy it below */
			u32 drop = pos - rpos;
			ring_head = (ring_head + drop) & (RING_SECTORS - 1);
			ring_cnt -= drop;
			slot = ring_head;
			act = 1;
		} else if (st_run && pos >= cur && pos - cur <= STREAM_GAP) {   /* ahead of the ring: the drive gets there */
			ring_cnt = 0;
			skip_left = pos - cur;
			rx_dst = (u32 *)out;
			rx_left = left;
			st_ticks = 0;
			act = 2;
		}
		irq_on(m);
		if (act == 1) {
			memcpy(out, ring[slot], 2048);   /* the callback only appends behind the oldest sector */
			m = irq_off();
			ring_head = (ring_head + 1) & (RING_SECTORS - 1);
			ring_cnt--;
			irq_on(m);
			out += 2048; pos++; left--;
#ifdef PS1_PROF
			pk_ring++;
#endif
		} else if (act == 2) {
			while (rx_left > 0 && !st_err) ;   /* bounded: pak_tick() flags a stream that stalls */
			if (!st_err) left = 0;
		} else break;
	}
	if (left <= 0) return 1;
	if (st_err) {   /* error or stall: nothing of this request is trusted */
		PROF_KIND('F');
		stream_halt(1);
		return 0;
	}
	/* not where the stream is (backwards, far ahead, stopped by a full ring, no stream yet): the classic start */
#ifdef PS1_PROF
	if (pos != sector) rd_kind = 'M';
#endif
	stream_halt(1);
	if (!stream_start(pos, left, out)) { PROF_KIND('F'); return 0; }
	while (rx_left > 0 && !st_err) ;
	if (st_err) { PROF_KIND('F'); stream_halt(1); return 0; }
	return 1;
}

/* Consecutive requests often share one sector (the end of a sound sample and the start of the next one are in the same
   sector): the last sector delivered is kept, and a request that starts on it continues the stream. */
static int stream_read(u32 sector, int nsectors, void *dst)
{
	u8 *out = (u8 *)dst;
	u32 pos = sector;
	int left = nsectors;
	if (hist_ok && st_valid && !st_err && sector == hist_pos) {
		memcpy(out, hist, 2048);
		out += 2048; pos++; left--;
		PROF_KIND('C');
	}
	if (left > 0 && !stream_serve(pos, left, out)) return 0;
	memcpy(hist, (u8 *)dst + (nsectors - 1) * 2048, 2048);
	hist_pos = sector + nsectors - 1;
	hist_ok = 1;
	return 1;
}

/* The drive may take a new command only when no asynchronous read is in flight (busy is cleared by
   its CD IRQ callback or by pak_tick()) and the CdlPause that ends every read has completed (its
   INT2, tracked by CdSync): the controller does not process commands reliably while that pause is
   still running.  If that INT2 never arrives the pause is repeated after PAUSE_TIMEOUT vblanks.
   CD commands are only ever issued from the main thread, and only while the drive is idle.  A running stream
   keeps the drive busy (until the ring is full, or until pak_stream_end()); a stalled one is stopped here. */
static int drive_idle(void)
{
	if (busy || st_run) return 0;
	if (st_err) stream_halt(0);
	if (CdSync(1, 0) != CdlNoIntr) { sync_wait = 0; return 1; }
	if (!sync_wait) {
		sync_wait = 1;
		sync_t0 = video_vsync_count();
	} else if (video_vsync_count() - sync_t0 > PAUSE_TIMEOUT) {
		sync_wait = 0;
		CdControl(CdlPause, 0, 0);   /* PS1: lost INT2; a second pause completes again (BLOCKING command) */
	}
	return 0;
}

static int st_lock;                        /* pak_stream_lock(): a memory card file is open */

void pak_stream_begin(void)
{
	void *mem;
	if (st_on || st_lock) return;
#if defined(PS1_NOSTREAM) && PS1_NOSTREAM   /* PS1: A/B switch for tests: the classic sequence for every read */
	return;
#endif
	mem = video_scratch_begin(STREAM_BYTES);
	if (!mem) return;   /* the frame being built is too large to share its buffer: classic reads */
	ring = (u32 (*)[2048 / 4])mem;
	hist = (u32 *)((u8 *)mem + RING_SECTORS * 2048);
	st_on = 1;
	CdReadyCallback(stream_ready);
}

/* Back to one classic command sequence per read.  The drive is paused here; whoever commands it next waits for the pause. */
void pak_stream_end(void)
{
	if (!st_on) return;
	st_on = 0;
	stream_halt(0);
	CdReadyCallback(0);
	video_scratch_end();   /* the ring is not written any more: stream_halt() took the sector callback away */
}

/* Memory card transfers are timing sensitive and a streaming drive interrupts every 6.7 ms in the background: while a card
   file is open (memcard.c hold_irqs .. release_irqs) the stream mode is off and cannot be turned on. */
void pak_stream_lock(int on)
{
	if (on) pak_stream_end();
	st_lock = on;
}

#if defined(PS1_PROF) && ((defined(PS1_CDTEST) && PS1_CDTEST) || (defined(PS1_CDCRC) && PS1_CDCRC))
static u32 cdt_tab[256];

static void cdt_init(void)
{
	u32 i, k, c;
	for (i = 0; i < 256; i++) {
		for (c = i, k = 0; k < 8; k++) c = (c & 1) ? (c >> 1) ^ 0xedb88320u : c >> 1;
		cdt_tab[i] = c;
	}
}

static u32 cdt_crc(u32 crc, const u8 *p, u32 n)
{
	crc = ~crc;
	while (n--) crc = cdt_tab[(crc ^ *p++) & 255] ^ (crc >> 8);
	return ~crc;
}
#endif

#if defined(PS1_PROF) && defined(PS1_CDCRC) && PS1_CDCRC
/* PS1: EXTRA_CFLAGS="-DPS1_PROF=1 -DPS1_CDCRC=1": print the CRC32 of the data of every sync read ("CDCRC sector sectors crc").  The
   same list from a build with -DPS1_NOSTREAM=1 (stream mode never starts) must be identical line for line. */
static void cdcrc(u32 sector, int n, const void *dst)
{
	if (!cdt_tab[1]) cdt_init();
	dbg("CDCRC %u %d %08x\n", (unsigned)sector, n, (unsigned)cdt_crc(0, (const u8 *)dst, (u32)n * 2048));
}
#define CDCRC(s, n, d) cdcrc(s, n, d)
#else
#define CDCRC(s, n, d) ((void)0)
#endif

#ifdef PS1_PROF
static int plog_base;   /* vsync of the last report: record times are relative to it */

static void plog_add(u32 sector, int n, char kind, int t0)
{
	static const char kinds[] = "CSRMFP";
	const char *k = strchr(kinds, kind);
	int dt = video_vsync_count() - t0;
	pk_cnt[k ? k - kinds : 5]++;
	pk_reqs++;
	pk_secs += n;
	if (plog_n && (kind == 'C' || kind == 'P') && plog[plog_n - 1].kind == kind &&
	    plog[plog_n - 1].sector + plog[plog_n - 1].n == sector && plog[plog_n - 1].n + n < 65535 && plog[plog_n - 1].reqs < 255) {
		plog[plog_n - 1].n += n;
		plog[plog_n - 1].reqs++;
		plog[plog_n - 1].dt += dt;
		return;
	}
	if (plog_n >= PLOG_MAX) { plog_lost++; return; }
	plog[plog_n].sector = sector;
	plog[plog_n].n = n;
	plog[plog_n].kind = kind;
	plog[plog_n].reqs = 1;
	plog[plog_n].t0 = t0 - plog_base;
	plog[plog_n].dt = dt;
	plog_n++;
}

/* The sync reads since the last report, then reset.  One entry per read, runs of continued reads merged:
   start+sectors, kind, xN = requests, @t0/dt = vsyncs since the previous report when the (first) request began / spent in pak_read(). */
void pak_log_report(void)
{
	int i, line = 0, busy_vs = 0;
	if (!pk_reqs) return;
	for (i = 0; i < plog_n; i++) busy_vs += plog[i].dt;
	dbg("LS: reads %d (%d sectors, %d vsyncs inside pak_read): C %d S %d R %d M %d F %d P %d, %d sectors from the ring, %d ring-full stops\n",
	    pk_reqs, pk_secs, busy_vs, pk_cnt[0], pk_cnt[1], pk_cnt[2], pk_cnt[3], pk_cnt[4], pk_cnt[5], pk_ring, pk_full);
	for (i = 0; i < plog_n; i++) {
		if (line == 0) dbg("LS: ");
		dbg(" %u+%u%c", (unsigned)plog[i].sector, plog[i].n, plog[i].kind);
		if (plog[i].reqs > 1) dbg("x%d", plog[i].reqs);
		dbg("@%d/%d", plog[i].t0, plog[i].dt);
		if (++line == 6 || i == plog_n - 1) { dbg("\n"); line = 0; }
	}
	if (plog_lost) dbg("LS:  (%d more not logged)\n", plog_lost);
	plog_n = plog_lost = pk_ring = pk_full = pk_reqs = pk_secs = 0;
	for (i = 0; i < 6; i++) pk_cnt[i] = 0;
	plog_base = video_vsync_count();
}
#define PLOG(s, n, k, t0) plog_add(s, n, k, t0)
#else
#define PLOG(s, n, k, t0) ((void)0)
#endif

int pak_read(u32 sector, int nsectors, void *dst)
{
	CdlLOC loc;
#ifdef PS1_PROF
	int pk_t0 = video_vsync_count();
#endif
	while (busy) ;   /* bounded: pak_tick() cancels a read that does not complete */
	if (st_on && nsectors > 0) {
		if (stream_read(sector, nsectors, dst)) {
			CDCRC(sector, nsectors, dst);
			PLOG(sector, nsectors, rd_kind, pk_t0);
			if (pak_progress) pak_progress((unsigned long)nsectors * 2048);
			return 0;
		}
	} else PROF_KIND('P');
	sync_wait = 0;
	CdSync(0, 0);   /* waits (bounded) for the pause of the previous read to complete */
	/* the library's read callback is shared with the async path: a sync read must not fire it */
	CdReadCallback(0);
	CdIntToPos(base_lba + sector, &loc);
	for (int attempt = 0; attempt < 4; attempt++) {
		if (!CdControl(CdlSetloc, &loc, 0)) continue;
		if (!CdRead(nsectors, (u32 *)dst, CdlModeSpeed)) continue;
		if (CdReadSync(0, 0) == 0) {
			CDCRC(sector, nsectors, dst);
			PLOG(sector, nsectors, rd_kind, pk_t0);
			if (pak_progress) pak_progress((unsigned long)nsectors * 2048);
			return 0;
		}
	}
	return -1;
}

/* IRQ context: the async read is over (completed, failed or cancelled by the watchdog) */
static void finish(int ok)
{
	void (*cb)(int) = done_cb;
	done_cb = 0;
	armed = 0;
	busy = 0;
	if (cb) cb(ok);
}

/* CD IRQ context: end of an async read (the SDK calls this after the last sector or on an error) */
static void read_done(CdlIntrResult res, u8 *result)
{
	(void)result;
	/* PS1: after an error the SDK keeps refusing CdRead() until its 60 vblank cooldown has passed;
	   aborting the read state lets the caller retry at once */
	if (res != CdlDataReady) CdReadBreak();
	finish(res == CdlDataReady);
}

/* Vblank IRQ: watchdog for the in-flight async read.  CdReadSync(1) reports < 0 when the SDK gave up
   on it (no sector progress for 180 vblanks); we also give up after ASYNC_TIMEOUT.  The drive is
   told to pause (fire and forget: no interrupts can be waited for here) and CdRead()'s sector hook is
   removed so that a late sector cannot be copied into a buffer the caller already reused.
   A stream that has a request waiting and gets no sector for STREAM_STALL vblanks is abandoned: no command is sent
   from here, the waiting main thread (or drive_idle) pauses the drive in stream_halt(). */
void pak_tick(void)
{
	if (st_run && (rx_left > 0 || skip_left > 0) && ++st_ticks > STREAM_STALL) {
		_cd_override_callback = 0;
		st_run = 0;
		st_err = 1;
		return;
	}
	if (!busy || !armed) return;
	if (CdReadSync(1, 0) >= 0 && ++busy_ticks <= busy_limit) return;
	CdReadBreak();
	_cd_override_callback = 0;
	CdCommandF(CdlPause, 0, 0);
	finish(0);
}

int pak_read_async(u32 sector, int nsectors, void *dst, void (*done)(int ok))
{
	CdlLOC loc;
	if (!drive_idle()) return 0;
	if (st_valid) stream_halt(1);   /* the drive is about to go elsewhere: whatever the ring holds (the stream was stopped by a full ring) is stale */
	sync_wait = 0;
	CdIntToPos(base_lba + sector, &loc);
	/* PS1: without an acknowledged Setloc the read would start at the previous position and return wrong data */
	if (!CdControl(CdlSetloc, &loc, 0)) return 0;
	done_cb = done;
	busy_ticks = 0;
	busy_limit = ASYNC_TIMEOUT + nsectors / 2;
	armed = 0;
	busy = 1;
	CdReadCallback(read_done);
	if (!CdRead(nsectors, (u32 *)dst, CdlModeSpeed)) {
		done_cb = 0;
		busy = 0;
		return 0;
	}
	if (busy) armed = 1;
	return 1;
}

int pak_busy(void) { return !drive_idle(); }

int pak_read_bytes(const PakEntry *e, u32 offset, void *dst, u32 len)
{
	u8 *out = dst;
	if (offset + len > e->size) {
		if (offset >= e->size) return 0;
		len = e->size - offset;
	}
	u32 total = len;
	while (len) {
		u32 sec = offset / 2048, in = offset % 2048;
		u32 n = 2048 - in;
		if (n > len) n = len;
		if (in == 0 && n == 2048 && ((uintptr_t)out & 3) == 0) {
			/* whole aligned sectors: read as many as possible directly */
			int ns = len / 2048;
			if (ns > 32) ns = 32;
			if (pak_read(e->sector + sec, ns, out) < 0) return -1;
			n = ns * 2048;
		} else {
			if (pak_read(e->sector + sec, 1, bounce) < 0) return -1;
			memcpy(out, (u8 *)bounce + in, n);
		}
		out += n; offset += n; len -= n;
	}
	return total;
}

#if defined(PS1_PROF) && defined(PS1_CDTEST) && PS1_CDTEST
/* PS1: boot-time self-test of the stream mode (EXTRA_CFLAGS="-DPS1_PROF=1 -DPS1_CDTEST=1").  The same request lists are read
   the classic way and in stream mode from a region of DUKE.DAT; the CRC32 of everything read must match.  Only the time
   spent inside pak_read() is counted (vsyncs); `delay` is vsyncs of "work" before the request (the stream keeps filling
   its ring meanwhile), fault = 1 injects a stream error before the request.  The 56 KB primitive list buffer of the first
   frame (nothing is drawn yet at boot) is the scratch buffer. */

static u32 cdt_sum(const u32 *p, u32 n)   /* cheap per-request fingerprint to name the request that differs */
{
	u32 s = 0;
	for (n /= 4; n; n--) s = ((s << 1) | (s >> 31)) ^ *p++;
	return s;
}

typedef struct { u16 off, n, delay; u8 fault; } CdtReq;

static u32 cdt_per[2][64];   /* fingerprint of each request, classic / stream */
static int cdt_quick;        /* timing only: nothing is computed between the requests */

static void cdt_run(u32 base, const CdtReq *r, int nr, int stream, u32 *crc_out, int *vs_out)
{
	u8 *buf = prim_cur;
	u32 crc = 0;
	int i, vs = 0;
	if (stream) pak_stream_begin();
	for (i = 0; i < nr; i++) {
		int t, ok;
		if (r[i].delay) { t = video_vsync_count(); while (video_vsync_count() - t < r[i].delay) ; }
		if (r[i].fault && st_valid) st_err = 1;
		t = video_vsync_count();
		ok = pak_read(base + r[i].off, r[i].n, buf);
		vs += video_vsync_count() - t;
		if (cdt_quick) continue;
		cdt_per[stream][i & 63] = ok < 0 ? 0xdead0000u + i : cdt_sum((const u32 *)buf, (u32)r[i].n * 2048);
		if (ok >= 0) crc = cdt_crc(crc, buf, (u32)r[i].n * 2048);   /* CRC32 of everything read, in order */
	}
	if (stream) pak_stream_end();
	*crc_out = crc;
	*vs_out = vs;
}

static void cdt_pair(const char *name, u32 base, const CdtReq *r, int nr)
{
	u32 c0, c1;
	int v0, v1, i;
	cdt_run(base, r, nr, 0, &c0, &v0);
	pak_log_report();
	cdt_run(base, r, nr, 1, &c1, &v1);
	if (cdt_quick) dbg("cdtest: %s (%d requests): classic %d vsyncs | stream %d vsyncs (timing only)\n", name, nr, v0, v1);
	else dbg("cdtest: %s (%d requests): classic crc %08x %d vsyncs | stream crc %08x %d vsyncs -> %s\n", name, nr,
	         (unsigned)c0, v0, (unsigned)c1, v1, c0 == c1 ? "MATCH" : "MISMATCH");
	for (i = 0; i < nr && i < 64; i++)
		if (cdt_per[0][i] != cdt_per[1][i]) dbg("cdtest:   request %d (%u+%u) differs: %08x / %08x\n", i, r[i].off, r[i].n, (unsigned)cdt_per[0][i], (unsigned)cdt_per[1][i]);
	pak_log_report();
}

/* A stream that delivers nothing (the state a stuck drive leaves): the vblank watchdog must abandon it after STREAM_STALL
   vblanks and the classic path must serve the request. */
static void cdt_stall(u32 base)
{
	u8 *buf = prim_cur;
	u32 want, got;
	int t, vs;
	pak_read(base + 710, 3, buf);
	want = cdt_crc(0, buf, 3 * 2048);
	memset(buf, 0, 3 * 2048);
	pak_stream_begin();
	stream_halt(1);
	st_next = base + 710;            /* forged: "the drive is reading at 710" but no sector ever comes */
	ring_head = ring_cnt = 0;
	st_valid = st_run = 1;
	t = video_vsync_count();
	pak_read(base + 710, 3, buf);
	vs = video_vsync_count() - t;
	got = cdt_crc(0, buf, 3 * 2048);
	dbg("cdtest: stalled stream: %d vsyncs until the data was there (watchdog %d), crc %08x / %08x -> %s\n", vs, STREAM_STALL,
	    (unsigned)want, (unsigned)got, want == got ? "MATCH" : "MISMATCH");
	pak_read(base + 713, 2, buf);   /* a new stream starts */
	pak_stream_end();
	pak_log_report();
}

static void cdtest(void)
{
	static const CdtReq seq[] = { { 0, 25 }, { 25, 25 }, { 50, 25 }, { 75, 25 }, { 100, 25 }, { 125, 25 },
	                              { 150, 25 }, { 175, 25 }, { 200, 25 }, { 225, 25 }, { 250, 25 }, { 275, 25 } };
	static const CdtReq gaps[] = {
		{ 0, 25 }, { 25, 25 },            /* start, continue */
		{ 60, 25 },                       /* forward gap of 10 */
		{ 85, 10 },                       /* continue */
		{ 119, 20 },                      /* gap of 24 (the limit) */
		{ 139, 1 }, { 141, 5 },           /* continue, gap of 1 */
		{ 250, 20 },                      /* far ahead: new stream */
		{ 260, 10 },                      /* inside what was just read, behind the stream: new stream */
		{ 130, 28 },                      /* backwards: new stream */
		{ 158, 25 },                      /* continue */
		{ 182, 21, 4 },                   /* starts on the last sector of the previous request; 4 vsyncs of work first: part comes from the ring */
		{ 203, 28, 30 },                  /* 30 vsyncs: the ring filled up and the drive stopped; ring, then a new stream for the rest */
		{ 231, 10 },                      /* continue */
		{ 241, 10, 0, 1 },                /* stream error injected: classic fallback */
		{ 251, 10 },                      /* a new stream starts again */
		{ 261, 20 },
	};
	CdtReq single[64];
	const PakEntry *e = pak_find("TILEDATA");
	u32 base = (e ? e->sector : 1000) + 4096;
	int i;
	if ((video_frame() & 1) || (prim_end - prim_cur) / 2048 < 28) { dbg("cdtest: no scratch buffer\n"); return; }   /* buffer 0 is the scratch, the ring borrows buffer 1 */
	for (i = 0; i < 64; i++) { single[i].off = 500 + i; single[i].n = 1; single[i].delay = 1; single[i].fault = 0; }
	dbg("cdtest: region sector %u, 28 sectors scratch\n", (unsigned)base);
	cdt_init();
	cdt_quick = 1;
	cdt_pair("sequential 300 sectors, no work in between", base, seq, 12);
	cdt_quick = 0;
	cdt_pair("sequential 300 sectors", base, seq, 12);
	cdt_pair("gaps, backwards, ring, fault", base, gaps, sizeof(gaps) / sizeof(gaps[0]));
	cdt_pair("64 single sectors, 1 vsync of work each", base, single, 64);
	{   /* what the savegame baseline reader does: short reads at pseudo-random places, forwards and backwards, with and without work between */
		u32 r = 12345;
		for (i = 0; i < 64; i++) {
			r = r * 1103515245u + 12345u;
			single[i].off = 800 + ((r >> 16) % 90);
			single[i].n = 1 + ((r >> 8) & 1);
			single[i].delay = (r >> 4) & 3;
			single[i].fault = 0;
		}
	}
	cdt_pair("64 random short reads", base, single, 64);
	cdt_stall(base);
}
#endif
