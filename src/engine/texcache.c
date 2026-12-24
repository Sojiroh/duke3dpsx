#include "texcache.h"
#include "build.h"
#include "data_index.h"

/* PS1: the streaming code is cold next to tex_lookup(): size-optimised (tex_lookup/tex_resident keep -O2) */
#pragma GCC optimize("Os")

extern unsigned short tilesect[MAXTILES];
extern unsigned char tilenpieces[MAXTILES];
extern unsigned char tileflags[MAXTILES];
extern unsigned short tileaux[MAXTILES];

/* ---- VRAM layout ------------------------------------------------------ */
#define NPAGES 12
typedef struct { u16 cellx, celly; u16 w, h; } Page; /* w,h in texels */
static const Page pages[NPAGES] = {
	{256,0,256,256},{384,0,256,256},{512,0,256,256},{640,0,256,256},{768,0,256,256},{896,0,256,256},
	{256,256,256,256},{384,256,256,256},{512,256,256,256},{640,256,256,256},{768,256,256,256},{896,256,256,256},
};

/* ---- kd-tree block allocator ------------------------------------------ */
#define MAXNODES 1536
typedef struct {
	u8 x, y;        /* texel position within page (0..255); 256 cannot occur for a block origin */
	u8 lw, lh;      /* log2 size */
	u8 page, state; /* state: 0 free leaf, 1 split, 2 used */
	s16 child0, child1, parent;
	s16 slot;
} Node;
static Node nodes[MAXNODES];
static s16 nodefree;        /* free list head (via child0) */
static s16 roots[NPAGES];

static s16 node_alloc(void)
{
	s16 n = nodefree;
	if (n < 0) return -1;
	nodefree = nodes[n].child0;
	nodes[n].child0 = nodes[n].child1 = -1;
	nodes[n].state = 0; nodes[n].slot = -1;
	return n;
}
static void node_release(s16 n) { nodes[n].child0 = nodefree; nodefree = n; }

static int log2ceil(int v) { int l = 3; while ((1 << l) < v) l++; return l; }
/* upload geometry matching mkdata.py: stride multiple of 16 texels (min 16), rows multiple of 4,
   so every LoadImage is a multiple of 64 bytes (the SDK's 16-word DMA chunk) */
static inline int piece_stride(int w) { int s = (w + 15) & ~15; return s < 16 ? 16 : s; }
static inline int piece_rows(int h) { return (h + 3) & ~3; }

/* find a free leaf >= (lw,lh) under node n; split down to exact size; returns node or -1 */
static s16 node_find(s16 n, int lw, int lh)
{
	Node *nd = &nodes[n];
	if (nd->state == 2) return -1;
	if (nd->lw < lw || nd->lh < lh) return -1;
	if (nd->state == 1) {
		s16 r = node_find(nd->child0, lw, lh);
		if (r < 0) r = node_find(nd->child1, lw, lh);
		return r;
	}
	/* free leaf: split until exact */
	while (nd->lw > lw || nd->lh > lh) {
		s16 a = node_alloc(), b;
		if (a < 0) return -1;
		b = node_alloc();
		if (b < 0) { node_release(a); return -1; }
		Node *ca = &nodes[a], *cb = &nodes[b];
		*ca = *nd; *cb = *nd;
		ca->parent = cb->parent = n; ca->state = cb->state = 0;
		ca->child0 = ca->child1 = cb->child0 = cb->child1 = -1;
		if ((nd->lw - lw) >= (nd->lh - lh)) { /* split width */
			ca->lw = cb->lw = nd->lw - 1;
			cb->x = nd->x + (1 << cb->lw);
		} else {
			ca->lh = cb->lh = nd->lh - 1;
			cb->y = nd->y + (1 << cb->lh);
		}
		nd->state = 1; nd->child0 = a; nd->child1 = b;
		n = a; nd = ca;
	}
	return n;
}

static void node_free(s16 n)
{
	nodes[n].state = 0; nodes[n].slot = -1;
	for (;;) {
		s16 p = nodes[n].parent;
		if (p < 0) return;
		Node *pp = &nodes[p];
		if (nodes[pp->child0].state != 0 || nodes[pp->child1].state != 0) return;
		node_release(pp->child0); node_release(pp->child1);
		pp->child0 = pp->child1 = -1; pp->state = 0;
		n = p;
	}
}

/* ---- shelf allocator state (sprite-class tiles; see alloc_shelf) ---- */
#define MAXSHELF 48
typedef struct { u8 y, h4; u16 mask; } Shelf;   /* rows y..y+4*h4; mask bit = used 16-texel column */
static Shelf shelves[NPAGES][MAXSHELF];
static u8 nshelf[NPAGES];
static u8 pclass[NPAGES];      /* page class: 0 unused (empty), 1 buddy tree, 2 shelves; an emptied page is unused again */
static void shelf_open(int p) { pclass[p] = 2; nshelf[p] = 1; shelves[p][0].y = 0; shelves[p][0].h4 = 64; shelves[p][0].mask = 0; }

/* ---- resident slots ---------------------------------------------------- */
#define MAXSLOTS 672   /* PS1: was 768 (peak resident tiles seen: ~400); the 96 slots paid for the prefetch code. A full table just evicts the LRU tile */
typedef struct {
	u16 picnum;
	u8 piece, state;   /* state: 0 empty, 1 loading, 2 resident */
	s16 node;
	u8 lock;           /* LK_* bits */
	u8 half;
	u32 lastuse;
	u16 w, h, xoff, yoff;
	u8 page, sx, sy, sh;   /* shelf-class slot (node < 0): page, texel x, row y, shelf height / 4. Buddy slot: sh = 1 for an upgrade copy (SLOT_UPG) */
} Slot;
static Slot slots[MAXSLOTS];
static int nslot;                /* PS1: all slots from nslot on are empty (bounds the scans: ~400 of MAXSLOTS are used) */
static int slot_hint;            /* all slots below it are in use (alloc_slot) */
/* full-res copy of a tile whose half-res copy is still the one tile2slot[] points to (see upgrade_start); kept in the otherwise unused
   `sh` of buddy slots so that the slot stays 24 bytes */
#define SLOT_UPG(sl) ((sl)->node >= 0 && (sl)->sh)
static void shelf_free(const Slot *sl);
/* PS1: Slot.lock. HARD: never evicted (fonts, loading art), survives tex_flush(). KEEP (tex_keep): the slot counts as
   used this frame but not as working set; NEW is set by the call and shifted into OLD every 32 frames (tex_frame). */
#define LK_HARD 1
#define LK_KEEP_NEW 2
#define LK_KEEP (2 | 4)
static u16 tile2slot[MAXTILES];   /* piece 0 slot or 0xffff */
static u32 vram_used;             /* resident block texels */
#define VRAM_TEXELS (768 * 512 * 2)
#ifdef PS1_FREEZE
#define VRAM_PRESSURE (VRAM_TEXELS * 2)   /* debug: frozen-scene builds never pick half-res walls (deterministic frames) */
#else
#define VRAM_PRESSURE (VRAM_TEXELS * 6 / 10)
#endif
#define PRESSURE_WINDOW 120       /* frames: only slots used this recently (or locked) count as VRAM pressure */
static u32 texframe = PRESSURE_WINDOW + 2;   /* PS1: starts beyond the window so that "just outside the window" stamps (age_slot) are valid from the first frame */
int tex_stat_resident, tex_stat_misses, tex_stat_loads, tex_stat_half, tex_stat_halfspr, tex_stat_upgrades;   /* half = wall/floor tiles resident at half res, halfspr = sprite-class ones */

/* PS1: always-resident quarter-resolution placeholders of the level's wall/floor tiles (mkdata.py add_placeholders):
   locked buddy blocks outside the slot table, returned by tex_lookup() while the real tile streams in. */
#define MAXPH 254
typedef struct { s16 node; u8 w, h; } PhRec;
static PhRec ph[MAXPH];
static u8 ph_idx[MAXTILES];       /* 1 + index into ph[], 0 = no placeholder */
static int ph_n;
static u32 ph_texels;             /* block texels held by the placeholders (counted in vram_used) */
#if defined(PS1_PHTEST) && PS1_PHTEST
#define PH_ONLY(p) (ph_idx[p])    /* debug: the real texture of a tile that has a placeholder is never loaded */
#else
#define PH_ONLY(p) 0
#endif
#ifdef PS1_PROF
int tex_stat_halfloads, tex_stat_oldhalf;   /* cumulative loads: chosen half-res / would have been half-res under the old "vram_used > 60%" rule */
#endif

/* PS1: half-resolution copies are chosen when the *working set* is large, not when VRAM merely holds stale
   tiles (LRU eviction frees those on demand). active_texels = block texels of locked slots and of slots
   touched in the last PRESSURE_WINDOW frames; recomputed once per frame, then kept current by
   begin_load/evict_slot. */
static u32 active_texels, active_frame;
static inline u32 node_texels(int n) { return (1u << nodes[n].lw) * (1u << nodes[n].lh); }
/* PS1: the _i forms are forced inline into the slot scans; the other callers share one out-of-line copy */
static inline __attribute__((always_inline)) u32 slot_texels_i(const Slot *sl)
{
	if (sl->node >= 0) { const Node *n = &nodes[sl->node]; return (1u << n->lw) * (1u << n->lh); }
	return (u32)piece_stride(sl->w) * (sl->sh * 4);
}
static inline __attribute__((always_inline)) int slot_active_i(const Slot *sl)
{
	return (sl->lock & LK_HARD) || (!(sl->lock & LK_KEEP) && sl->lastuse + PRESSURE_WINDOW >= texframe);
}
static inline u32 slot_texels(const Slot *sl) { return slot_texels_i(sl); }
static inline int slot_active(const Slot *sl) { return slot_active_i(sl); }
__attribute__((noinline, optimize("O2")))
static u32 active_texels_now(void)
{
	if (active_frame != texframe) {
		u32 t = 0;
		const Slot *sl, *end = slots + nslot;
		for (sl = slots; sl < end; sl++)
			if (sl->state && slot_active_i(sl)) t += slot_texels_i(sl);
		active_texels = t; active_frame = texframe;
	}
	return active_texels;
}

/* ---- piece table (only multi-piece tiles) ------------------------------ */
typedef struct { u16 tile, xoff, yoff, w, h, pad; u32 sector; } PieceRec;
static PieceRec piecetab[DAT_NUMPIECES > 0 ? DAT_NUMPIECES : 1] __attribute__((aligned(4)));

/* ---- streaming --------------------------------------------------------- */
#define QLEN 64
static u16 queue[QLEN];
static int qhead, qtail;
static int nprio;               /* queue entries at the head that are sprite requests (see queue_tile_prio) */
static u8 pendingbit[(MAXTILES + 7) >> 3];
static u32 staging[65536 / 4];
void *tex_staging(void) { return staging; }
static volatile int cd_done;
/* async coalesced run in flight (see start_run): slots and their sector offset inside the read */
#define MAXRUN 64
#define TEX_WIN 32               /* sectors per run (64 KB staging buffer) */
#ifndef TEX_READAHEAD
#define TEX_READAHEAD 1          /* 1 = also load unrequested tiles that lie inside the run's window */
#endif
#ifndef TEX_RA_SECS
#define TEX_RA_SECS 8            /* read-ahead may extend a run up to this many sectors (a window tile in the run's span is free) */
#endif
static s16 run_slot[MAXRUN];
static u8 run_off[MAXRUN];
static int nrun, nreq;           /* nrun slots in flight; the first nreq were requested, the rest read-ahead */
static u32 evict_count;   /* number of LRU evictions: a read-ahead run stops at its first eviction */
/* PS1: prefetch wish list. tex_prefetch() (engine.c walker) fills it with tiles of the sectors around the player;
   pump() moves it into the (empty) stream queue, so real misses and sprite requests always go first. Entries
   leave the list when resident; a real miss for the same tile removes it (it is then an ordinary request). */
#define PFQ_LEN 48
#define PF_AGE 90                /* prefetch/read-ahead loads only evict tiles unused for PF_AGE frames (never one used in the last 30) and never unused read-ahead tiles */
#ifndef TEX_RA_EVICT_PCT
#define TEX_RA_EVICT_PCT 8       /* read-ahead/prefetch run while this % of the cache is free or evictable */
#endif
static u16 pfq[PFQ_LEN];
static int pfn;
/* PS1: animation look-ahead. ANIMFAM (mkdata.py) lists sorted, disjoint (first,last) tile ranges of short-lived effect
   animations. A real miss of frame t also wishes for t+1..last, in a pinned section at the head of the wish list
   (pfq[0..pfa-1]) that tex_prefetch_begin() keeps: the frames ride in the request's CD window or in the next idle run,
   with prefetch semantics; those still unloaded after AF_TTL frames are forgotten. */
#define MAXFAM 64
#define AF_MAX 24                /* pinned entries (< PFQ_LEN) */
#define AF_TTL 30
static u16 fam[MAXFAM][2];
static int nfam, pfa;
static u32 af_until;
#define PF_BUDGET 64             /* tiles that may be wish-listed per sector change (the walk can exceed the cache; standing still must go quiet) */
static int pf_budget;
static u32 pf_wait;              /* no prefetch before this frame (the last one found no room) */
static u32 cd_pos;               /* CD head position after the last streaming read, sectors relative to TILEDATA (see pick_nearest) */
static u32 evict_age = 1;        /* evict_lru() spares slots used within the last evict_age frames */
/* PS1: superset of the wish-listed tile numbers modulo 512, so that most pf_find() misses need no scan */
static u32 pfbits[16];
static inline void pf_mark(int picnum) { pfbits[(picnum >> 5) & 15] |= 1u << (picnum & 31); }
static void pf_rehash(void)
{
	int i;
	memset(pfbits, 0, sizeof(pfbits));
	for (i = 0; i < pfn; i++) pf_mark(pfq[i]);
}
static int pf_find(int picnum)
{
	int i;
	if (!(pfbits[(picnum >> 5) & 15] & (1u << (picnum & 31)))) return -1;
	for (i = 0; i < pfn; i++) if (pfq[i] == picnum) return i;
	return -1;
}
#define pf_has(p) (pf_find(p) >= 0)
static void pf_remove(int picnum)
{
	int i = pf_find(picnum);
	if (i < 0) return;
	memmove(&pfq[i], &pfq[i + 1], (--pfn - i) * sizeof(pfq[0]));
	if (i < pfa) pfa--;
}
/* forget the animation frames still pinned */
static void af_drop(void)
{
	pfn -= pfa;
	memmove(pfq, pfq + pfa, pfn * sizeof(pfq[0]));
	pfa = 0;
}

#ifdef PS1_PROF
/* PS1 debug: streaming statistics, reported every 120 frames */
#define QF(i) qf[(i) & (QLEN - 1)]
static u16 qf[QLEN];             /* vsync count when each queued tile was requested */
static u16 run_qf[MAXRUN];
static u32 prof_cmds, prof_ra, prof_lat, prof_latn, prof_rahit;
#define prof_cmds_inc() (prof_cmds++)
static u32 prof_fail[2];         /* demand begin_load allocation failures (a placeholder is drawn): buddy, shelf */
static u32 prof_pfref[2];        /* prefetch/read-ahead loads refused for lack of room (nothing was waiting for them) */
static u32 prof_shelfev, prof_shelflru;   /* shelf-run evictions; allocations that fell back to per-tile LRU */
#define PROF_FAIL(c) do { if (evict_age > 1) prof_pfref[c]++; else if (prof_fail[c]++ < 6) dbg("PROF alloc fail class %d tile %d %dx%d age %d vram %d%%\n", c, picnum, w, hh, (int)evict_age, tex_vram_pct()); } while (0)
static int pcount(int c) { int p, n = 0; for (p = 0; p < NPAGES; p++) if (pclass[p] == c) n++; return n; }
static void prof_shelf_report(const char *tag)
{
	u32 nb = 0, rb = 0, ab = 0, ns = 0, rs = 0, as = 0, ps = 0, pd = 0;
	int s;
	for (s = 0; s < MAXSLOTS; s++) {
		const Slot *sl = &slots[s];
		if (sl->state != 2) continue;
		if (sl->node >= 0) { nb++; rb += (u32)sl->w * sl->h; ab += slot_texels(sl); }
		else {
			ns++; rs += (u32)sl->w * sl->h; as += slot_texels(sl);
			pd += (u32)piece_stride(sl->w) * piece_rows(sl->h);
			ps += (1u << log2ceil(piece_stride(sl->w))) * (1u << log2ceil(piece_rows(sl->h)));
		}
	}
	dbg("PROF shelf (%s): buddy tiles %d real %d alloc %d waste %d%% | shelf tiles %d real %d padded %d alloc %d waste %d%% (upload padding alone %d%%; pow2 blocks would waste %d%%) | shelf pages %d%% full, buddy pages %d%% full | alloc fails buddy %d shelf %d (prefetches refused %d) | shelf evictions %d lru-fallbacks %d\n",
		tag, (int)nb, (int)rb, (int)ab, ab ? (int)((ab - rb) * 100 / ab) : 0,
		(int)ns, (int)rs, (int)pd, (int)as, as ? (int)((as - rs) * 100 / as) : 0, pd ? (int)((pd - rs) * 100 / pd) : 0,
		ps ? (int)((ps - rs) * 100 / ps) : 0,
		(int)(as * 100 / (pcount(2) * 65536 + 1)), (int)(ab * 100 / (pcount(1) * 65536 + 1)), (int)prof_fail[0], (int)prof_fail[1], (int)(prof_pfref[0] + prof_pfref[1]), (int)prof_shelfev, (int)prof_shelflru);
	dbg("PROF pages: buddy %d shelf %d unused %d\n", pcount(1), pcount(2), pcount(0));
}
static void prof_report(void)
{
	static int n, lvs, lloads; static u32 lcmds, lra, llat, llatn, lrahit;
	int vs, dv, ld;
	if (++n < 120) return;
	n = 0; vs = video_vsync_count(); dv = vs - lvs; lvs = vs;
	if (dv <= 0) dv = 1;
	ld = tex_stat_loads - lloads; lloads = tex_stat_loads;
	dbg("PROF stream: window %d vs: pieces %d cmds %d readahead %d latsum %d latn %d meanlat %d vs frametime %d.%02d vs queue %d rahit %d\n",
		dv, ld, (int)(prof_cmds - lcmds), (int)(prof_ra - lra), (int)(prof_lat - llat), (int)(prof_latn - llatn),
		(prof_latn - llatn) ? (int)((prof_lat - llat) / (prof_latn - llatn)) : 0,
		dv / 120, dv * 100 / 120 % 100, (qtail - qhead) & (QLEN - 1), (int)(prof_rahit - lrahit));
	prof_shelf_report("window");
	lcmds = prof_cmds; lra = prof_ra; llat = prof_lat; llatn = prof_latn; lrahit = prof_rahit;
}
#else
#define prof_cmds_inc() ((void)0)
#define PROF_FAIL(c) ((void)0)
#endif
static const PakEntry *tiledata;

/* PS1: sprite-class tiles with a half-resolution copy (mkdata: flags 1|2, big world sprites) are always loaded
   at half resolution: the full-res copy is never read from the CD nor kept in VRAM. */
#ifndef TEX_SPRITE_HALF
#define TEX_SPRITE_HALF 1
#endif
#define TEX_FORCE_HALF(p) (TEX_SPRITE_HALF && (tileflags[p] & 2))
static u8 force_full;    /* upgrade_start(): piece_info() picks the full-res copy of a tile that has a half-res one */
static u8 preloading;    /* tex_preload_list(): slots are stamped as used just outside the active window (begin_load) */

/* PS1: real pressure = a request (not a prefetch or the level preload) found no room, or only by evicting a tile of the
   working set. For PRESSURE_WINDOW frames the held weapon frames then give way to the scene (tex_keep, af_add). Kept
   slots are stamped every frame and are not counted, so the keep cannot raise the flag by itself. */
static u32 pressure_until;
int tex_pressure(void) { return texframe < pressure_until; }
static void press(void) { if (evict_age == 1 && !preloading) pressure_until = texframe + PRESSURE_WINDOW; }
static void press_victim(const Slot *sl) { if (!(sl->lock & LK_KEEP) && sl->lastuse + PRESSURE_WINDOW >= texframe) press(); }

/* returns 1 if the half-resolution copy was selected */
static int piece_info(int picnum, int piece, int *xoff, int *yoff, int *w, int *h, u32 *sector)
{
	if (tilenpieces[picnum] <= 1) {
		*xoff = *yoff = 0; *w = tilesizx[picnum]; *h = tilesizy[picnum]; *sector = tilesect[picnum];
		if (!force_full && (tileflags[picnum] & 1) && (TEX_FORCE_HALF(picnum) || active_texels_now() > VRAM_PRESSURE)) {
			*w >>= 1; *h >>= 1; *sector = tileaux[picnum];
			return 1;
		}
	} else {
		PieceRec *p = &piecetab[tileaux[picnum] + piece];
		*xoff = p->xoff; *yoff = p->yoff; *w = p->w; *h = p->h; *sector = p->sector;
	}
	return 0;
}

void tex_init(void)
{
	int i;
	for (i = 0; i < MAXNODES; i++) nodes[i].child0 = i + 1;
	nodes[MAXNODES - 1].child0 = -1;
	nodefree = 0;
	for (i = 0; i < NPAGES; i++) {
		s16 n = node_alloc();
		Node *nd = &nodes[n];
		nd->x = nd->y = 0; nd->lw = log2ceil(pages[i].w); nd->lh = log2ceil(pages[i].h);
		nd->page = i; nd->parent = -1;
		roots[i] = n;
	}
	for (i = 0; i < NPAGES; i++) pclass[i] = 0;
	for (i = 0; i < MAXSLOTS; i++) slots[i].state = 0;
	nslot = slot_hint = 0;
	for (i = 0; i < MAXTILES; i++) tile2slot[i] = 0xffff;
	memset(pendingbit, 0, sizeof(pendingbit));
	qhead = qtail = nprio = 0;
	tiledata = pak_find("TILEDATA");
	if (!tiledata) fatal("TILEDATA missing");
	const PakEntry *e = pak_find("PIECES");
	if (e && DAT_NUMPIECES > 0) pak_read_bytes(e, 0, piecetab, sizeof(PieceRec) * DAT_NUMPIECES);
	e = pak_find("ANIMFAM");
	if (e) {
		int n = pak_read_bytes(e, 0, fam, sizeof(fam));
		if (n > 0) nfam = n / sizeof(fam[0]);
	}
	tex_stat_resident = tex_stat_half = tex_stat_halfspr = tex_stat_upgrades = 0;
	ph_n = 0; ph_texels = 0; memset(ph_idx, 0, sizeof(ph_idx));
	active_texels = 0; active_frame = 0;
}

static int find_slot(int picnum, int piece)
{
	int s = tile2slot[picnum];
	if (piece == 0) return (s == 0xffff) ? -1 : s;
	for (s = 0; s < nslot; s++)
		if (slots[s].picnum == picnum && slots[s].piece == piece && slots[s].state) return s;
	return -1;
}

static void evict_slot(int s)
{
	Slot *sl = &slots[s];
#ifdef PS1_TEXTRACE
	if (sl->picnum == PS1_TEXTRACE) dbg("TT evict piece %d vs %d lastuse %u texframe %u state %d\n", sl->piece, video_vsync_count(), (unsigned)sl->lastuse, (unsigned)texframe, sl->state);
#endif
	{
		u32 n = slot_texels(sl);
		vram_used -= n;
		if (active_frame == texframe && slot_active(sl)) active_texels = active_texels > n ? active_texels - n : 0;
	}
	if (sl->node >= 0) {
		int pg = nodes[sl->node].page;
		node_free(sl->node);
		if (nodes[roots[pg]].state == 0) pclass[pg] = 0;
	} else shelf_free(sl);
	if (sl->piece == 0 && tile2slot[sl->picnum] == s) tile2slot[sl->picnum] = 0xffff;   /* (an upgrade copy is not the tile's slot yet) */
	if (sl->half) { if (tileflags[sl->picnum] & 2) tex_stat_halfspr--; else tex_stat_half--; }
	sl->state = 0; sl->node = -1;
	if (s < slot_hint) slot_hint = s;
	while (nslot && !slots[nslot - 1].state) nslot--;
	tex_stat_resident--;
}

/* cls: 0 = any slot, 1 = buddy-class slots, 2 = shelf-class slots (the class that has to make room) */
__attribute__((optimize("O2")))
static int evict_lru(int cls)
{
	int s, best = -1;
	u32 oldest = 0xffffffff;
	for (s = 0; s < nslot; s++) {
		Slot *sl = &slots[s];
		if (sl->state != 2 || (sl->lock & LK_HARD)) continue;
		if (cls && (cls == 2) != (sl->node < 0)) continue;
		if (sl->lastuse + evict_age > texframe) continue;   /* used within the last evict_age frames (1 = this frame) */
		if (evict_age > 1 && !sl->lastuse) continue;       /* a prefetch never displaces another unused prefetch/read-ahead tile */
		if (sl->lastuse < oldest) { oldest = sl->lastuse; best = s; }
	}
	if (best < 0) return 0;
	press_victim(&slots[best]);
	evict_slot(best);
	evict_count++;
	return 1;
}

static int slot_page(const Slot *sl) { return sl->node >= 0 ? nodes[sl->node].page : sl->page; }

/* A page of class `cls` (1 buddy, 2 shelf) whose tiles are all unlocked, resident and unused for PRESSURE_WINDOW
   frames (read-ahead tiles included, unless a prefetch is asking) is emptied so that it can change class.
   Returns 1 if a page was freed. */
static int reclaim_stale(int cls)
{
	u32 used[NPAGES];
	u8 bad[NPAGES];
	int s, p, best = -1;
	memset(used, 0, sizeof(used)); memset(bad, 0, sizeof(bad));
	for (s = 0; s < nslot; s++) {
		const Slot *sl = &slots[s];
		if (!sl->state) continue;
		p = slot_page(sl);
		if (sl->state != 2 || (sl->lock & LK_HARD) || sl->lastuse + PRESSURE_WINDOW >= texframe || (evict_age > 1 && !sl->lastuse)) bad[p] = 1;
		used[p] += slot_texels(sl);
	}
	for (p = 0; p < ph_n; p++) bad[nodes[ph[p].node].page] = 1;   /* PS1: a page holding placeholders cannot be emptied */
	for (p = 0; p < NPAGES; p++)
		if (pclass[p] == cls && !bad[p] && (best < 0 || used[p] < used[best])) best = p;
	if (best < 0) return 0;
	for (s = 0; s < nslot; s++)
		if (slots[s].state && slot_page(&slots[s]) == best) { evict_slot(s); evict_count++; }
	return 1;
}

static s16 alloc_block(int w, int h)
{
	int lw = log2ceil(piece_stride(w)), lh = log2ceil(piece_rows(h)), i, stale = 0;
	for (;;) {
		for (i = 0; i < NPAGES; i++) {
			s16 n;
			if (pclass[i] != 1) continue;
			n = node_find(roots[i], lw, lh);
			if (n >= 0) return n;
		}
		for (i = 0; i < NPAGES && pclass[i]; i++) ;   /* lowest unused page */
		if (i < NPAGES) {
			s16 n = node_find(roots[i], lw, lh);
			if (n >= 0) { pclass[i] = 1; return n; }
		}
		/* PS1: the loop only evicts buddy-class tiles after the first pass, which cannot make a shelf page stale: one
		   reclaim_stale() scan per call (each pass of the loop cost ~20 hblank ticks, a load evicting ~30 tiles ~4 vsyncs) */
		if (!stale) { stale = 1; if (reclaim_stale(2)) continue; }
		if (!evict_lru(1)) return -1;
	}
}

/* ---- shelf allocator (sprite-class tiles) ------------------------------
   Pages are assigned to a class on demand and return to "unused" when they empty (pclass[]); a page of the other class
   whose tiles have all gone stale is reclaimed when a class runs out of room. Pages are cut into horizontal shelves; every page is a contiguous list of shelves
   (y order, covering all 256 rows). A free shelf (mask 0) takes the height class (shelf_hclass) of the first sprite placed
   in it (split off from the free shelf, next to a shelf of the same class when possible), a used shelf holds 16-texel
   columns (one mask bit per column) for sprites of its height class. Freeing the last sprite of a shelf merges it with
   free neighbours. When nothing fits, shelf_evict() empties the run of adjacent shelves with the oldest latest use. */
static int shelf_run(u32 mask, int u)
{
	/* PS1: bit b of x = columns b..b+u-1 are all free (the whole-shelf scans call this for every shelf; a per-column
	   loop made a load that evicted many tiles cost ~10 vsyncs) */
	u32 x = ~mask & 0xffff;
	int k;
	for (k = 1; k < u && x; k++) x &= x >> 1;
	if (!x) return -1;
	for (k = 0; !(x & 1); k++) x >>= 1;
	return k;
}

static void shelf_take(int p, int i, int b, int u, int stride, Slot *sl)
{
	Shelf *s = &shelves[p][i];
	s->mask |= ((1u << u) - 1) << b;
	sl->page = p; sl->sx = b << 4; sl->sy = s->y; sl->sh = s->h4;
	(void)stride;
}

/* shelf heights: rows rounded up to a multiple of 4 (<= 32 rows), 8 (<= 64), 16 (<= 128) or 32 (<= 256), i.e. 20 height
   classes; finer than a coarse set because the wasted rows inside a shelf cost more than the extra classes do (measured) */
static int shelf_hclass(int rows)
{
	int step = rows <= 32 ? 4 : rows <= 64 ? 8 : rows <= 128 ? 16 : 32;
	return (rows + step - 1) / step * step;
}

static int shelf_try(int stride, int rows, Slot *sl)
{
	int u = stride >> 4, p, i, b, bp = -1, bi = -1, bkey = 1 << 30, bside = 0, bb = 0, bh = 1000;
	int H = shelf_hclass(rows), H4 = H >> 2, slack = rows / 8 + 4;
	for (p = 0; p < NPAGES; p++) if (pclass[p] == 2)
		for (i = 0; i < nshelf[p]; i++) {
			Shelf *s = &shelves[p][i];
			int h = s->h4 * 4;
			if (!s->mask || h < rows || (h != H && h - rows > slack) || h >= bh) continue;
			b = shelf_run(s->mask, u);
			if (b >= 0) { bh = h; bp = p; bi = i; bb = b; }
		}
	if (bp >= 0) { shelf_take(bp, bi, bb, u, stride, sl); return 1; }
	/* no shelf of this class with room: a free shelf that is tall enough; exact fit first, then next to a shelf of the
	   class (the new shelf is cut from that side), then the smallest */
	for (p = 0; p < NPAGES; p++) if (pclass[p] == 2)
		for (i = 0; i < nshelf[p]; i++) {
			Shelf *s = &shelves[p][i];
			int key, side = 0;
			if (s->mask || s->h4 < H4) continue;
			if (s->h4 == H4) key = 0;
			else {
				if (i > 0 && s[-1].mask && s[-1].h4 == H4) key = 256;
				else if (i + 1 < nshelf[p] && s[1].mask && s[1].h4 == H4) { key = 256; side = 1; }
				else key = 512;
				key += s->h4;
			}
			if (key < bkey) { bkey = key; bp = p; bi = i; bside = side; }
		}
	if (bp < 0) {   /* no room in the shelf pages: open the highest unused page */
		for (p = NPAGES - 1; p >= 0 && pclass[p]; p--) ;
		if (p < 0) return 0;
		shelf_open(p);
		bp = p; bi = 0;
	}
	{
		Shelf *s = &shelves[bp][bi];
		int h4 = s->h4;
		if (h4 > H4 && nshelf[bp] < MAXSHELF) {
			memmove(s + 2, s + 1, (nshelf[bp] - bi - 1) * sizeof(Shelf));
			if (bside) {   /* keep the free rest in front, the new shelf at the end (next to the same-class shelf) */
				s[1].y = s->y + (h4 - H4) * 4; s[1].h4 = H4; s[1].mask = 0;
				s->h4 = h4 - H4;
				nshelf[bp]++;
				shelf_take(bp, bi + 1, 0, u, stride, sl);
				return 1;
			}
			s[1].y = s->y + H; s[1].h4 = h4 - H4; s[1].mask = 0;
			s->h4 = H4;
			nshelf[bp]++;
		}
		shelf_take(bp, bi, 0, u, stride, sl);
	}
	return 1;
}

static void shelf_free(const Slot *sl)
{
	int p = sl->page, i, u = piece_stride(sl->w) >> 4;
	Shelf *s;
	for (i = 0; i < nshelf[p] && shelves[p][i].y != sl->sy; i++) ;
	s = &shelves[p][i];
	s->mask &= ~(((1u << u) - 1) << (sl->sx >> 4));
	if (s->mask) return;
	if (i + 1 < nshelf[p] && !s[1].mask) {
		s->h4 += s[1].h4;
		memmove(s + 1, s + 2, (nshelf[p] - i - 2) * sizeof(Shelf));
		nshelf[p]--;
	}
	if (i > 0 && !s[-1].mask) {
		s[-1].h4 += s->h4;
		memmove(s, s + 1, (nshelf[p] - i - 1) * sizeof(Shelf));
		nshelf[p]--;
	}
	if (nshelf[p] == 1 && !shelves[p][0].mask) pclass[p] = 0;
}

/* No shelf or free space fits a sprite of H rows: empty the shelf (or run of adjacent shelves whose heights cover H, free
   ones included) whose most recent tile use is the oldest. Every tile on it must be resident, unlocked and unused
   for `age` frames (the evict_lru() protection rules also apply). Returns 1 if tiles were evicted. */
#define SHELF_AGE 30
static int shelf_evict(int H, u32 age)
{
	u32 last[NPAGES][MAXSHELF], bl = 0, bt = 0;
	u8 bad[NPAGES][MAXSHELF], yi[NPAGES][64];
	int s, p, i, j, bp = -1, bi = 0, bj = 0, n = 0;
	memset(last, 0, sizeof(last)); memset(bad, 0, sizeof(bad)); memset(yi, 0xff, sizeof(yi));
	/* PS1: shelf index by y/4: a linear search per slot made one call cost several vsyncs (a whole-shelf eviction) */
	for (p = 0; p < NPAGES; p++) if (pclass[p] == 2) for (i = 0; i < nshelf[p]; i++) yi[p][shelves[p][i].y >> 2] = i;
	for (s = 0; s < nslot; s++) {
		const Slot *sl = &slots[s];
		if (!sl->state || sl->node >= 0) continue;
		p = sl->page;
		i = yi[p][sl->sy >> 2];
		if (i == 0xff) continue;
		if (sl->state != 2 || (sl->lock & LK_HARD) || sl->lastuse + age > texframe || (evict_age > 1 && !sl->lastuse)) bad[p][i] = 1;
		if (sl->lastuse > last[p][i]) last[p][i] = sl->lastuse;
	}
	for (p = 0; p < NPAGES; p++) if (pclass[p] == 2)
		for (i = 0; i < nshelf[p]; i++) {
			u32 mx = 0;
			int h = 0;
			for (j = i; j < nshelf[p] && !bad[p][j]; j++) {
				h += shelves[p][j].h4 * 4;
				if (last[p][j] > mx) mx = last[p][j];
				if (h < H) continue;
				if (bp < 0 || mx < bl || (mx == bl && (u32)h < bt)) { bp = p; bi = i; bj = j; bl = mx; bt = h; }
				break;
			}
		}
	if (bp < 0) return 0;
	{
		int y0 = shelves[bp][bi].y, y1 = shelves[bp][bj].y + shelves[bp][bj].h4 * 4;
		for (s = 0; s < nslot; s++) {
			const Slot *sl = &slots[s];
			if (sl->state && sl->node < 0 && sl->page == bp && sl->sy >= y0 && sl->sy < y1) { press_victim(sl); evict_slot(s); evict_count++; n++; }
		}
	}
#ifdef PS1_PROF
	prof_shelfev++;
#endif
	return n > 0;
}

/* last resort before evicting tiles that were used recently: room in any shelf at least as tall as the sprite (wastes rows) */
static int shelf_try_tall(int stride, int rows, Slot *sl)
{
	int u = stride >> 4, p, i, b, bp = -1, bi = 0, bb = 0, bh = 1000;
	for (p = 0; p < NPAGES; p++) if (pclass[p] == 2)
		for (i = 0; i < nshelf[p]; i++) {
			Shelf *s = &shelves[p][i];
			int h = s->h4 * 4;
			if (!s->mask || h < rows || h >= bh) continue;
			b = shelf_run(s->mask, u);
			if (b >= 0) { bh = h; bp = p; bi = i; bb = b; }
		}
	if (bp < 0) return 0;
	shelf_take(bp, bi, bb, u, stride, sl);
	return 1;
}

static int alloc_shelf(int stride, int rows, Slot *sl)
{
	int H = shelf_hclass(rows);
	u32 age = evict_age > SHELF_AGE ? evict_age : SHELF_AGE;
	int stale = 0;
	for (;;) {
		if (shelf_try(stride, rows, sl)) return 1;
		if (!stale) { stale = 1; if (reclaim_stale(1)) continue; }   /* later passes only evict shelf-class tiles: same answer */
		if (shelf_evict(H, age)) continue;
		if (shelf_try_tall(stride, rows, sl)) return 1;
		/* PS1: every shelf holds a tile used within `age` frames: give up the whole run of shelves whose latest use is oldest
		   (tiles not used this frame) in one scan; evicting the LRU tile one at a time re-ran the slot scans above per tile
		   (~50 evictions for one tall sprite = ~10 vsyncs of CPU in one frame) */
		if (evict_age < age && shelf_evict(H, evict_age)) continue;
#ifdef PS1_PROF
		prof_shelflru++;
#endif
		if (!evict_lru(2)) return 0;
	}
}

static int alloc_slot(void)
{
	int s;
	for (s = slot_hint; s < MAXSLOTS; s++) if (!slots[s].state) return slot_hint = s;
	if (!evict_lru(0)) return -1;
	for (s = slot_hint; s < MAXSLOTS; s++) if (!slots[s].state) return slot_hint = s;
	return -1;
}

/* Prepare a slot + VRAM block for (picnum, piece). Returns slot or -1. */
static int begin_load(int picnum, int piece, int *stride, int *h, u32 *sector)
{
	int xoff, yoff, w, hh, s, half, pre;
	u32 sec;
	half = piece_info(picnum, piece, &xoff, &yoff, &w, &hh, &sec);
	if (w <= 0 || hh <= 0) return -1;
	active_texels_now();   /* current before slots change (alloc_slot may evict) */
#ifdef PS1_PROF
	if (tilenpieces[picnum] <= 1 && (tileflags[picnum] & 1)) { if (half) tex_stat_halfloads++; if (vram_used > VRAM_PRESSURE) tex_stat_oldhalf++; }
#endif
	s = alloc_slot();
	if (s < 0) { press(); return -1; }
	Slot *sl = &slots[s];
	if (tilenpieces[picnum] <= 1 && (tileflags[picnum] & 2)) {   /* sprite class: shelf allocator */
		if (!alloc_shelf(piece_stride(w), piece_rows(hh), sl)) { PROF_FAIL(1); press(); return -1; }
		sl->node = -1;
	} else {
		s16 n = alloc_block(w, hh);
		if (n < 0) { PROF_FAIL(0); press(); return -1; }
		nodes[n].state = 2; nodes[n].slot = s;
		sl->node = n;
		sl->sh = force_full;
	}
	sl->picnum = picnum; sl->piece = piece; sl->state = 1; sl->lock = 0; sl->half = half;
	if (s >= nslot) nslot = s + 1;
#ifdef PS1_TEXTRACE
	if (picnum == PS1_TEXTRACE) dbg("TT begin piece %d slot %d vs %d preloading %d half %d texframe %u\n", piece, s, video_vsync_count(), preloading, half, (unsigned)texframe);
#endif
	/* PS1: a preloaded wall/floor tile has not been drawn yet: stamped just outside the active window (newer than
	   read-ahead/prefetch tiles, which have lastuse 0), so the preload does not make the working set look big (half-res
	   decision). Preloaded sprite-class tiles stay "recent": their shelf pages must not be reclaimed for wall tiles
	   before the first frames have used them (the weapon / enemies' shelf pages starved otherwise, E2L1) */
	pre = preloading && sl->node >= 0;
	sl->w = w; sl->h = hh; sl->xoff = xoff; sl->yoff = yoff; sl->lastuse = pre ? texframe - PRESSURE_WINDOW - 1 : texframe;
	{ u32 blk = slot_texels(sl); vram_used += blk; if (!pre) active_texels += blk; }
	if (piece == 0 && !force_full) tile2slot[picnum] = s;
	*stride = piece_stride(w); *h = piece_rows(hh); *sector = sec;
	tex_stat_resident++;
	if (half) { if (tilenpieces[picnum] <= 1 && (tileflags[picnum] & 2)) tex_stat_halfspr++; else tex_stat_half++; }
	return s;
}

static void finish_load_from(int s, int stride, int h, const void *src)
{
	Slot *sl = &slots[s];
	int pgi = sl->node >= 0 ? nodes[sl->node].page : sl->page;
	int px = sl->node >= 0 ? nodes[sl->node].x : sl->sx, py = sl->node >= 0 ? nodes[sl->node].y : sl->sy;
	RECT r;
	r.x = pages[pgi].cellx + (px >> 1); r.y = pages[pgi].celly + py; r.w = stride >> 1; r.h = h;
	LoadImage(&r, (u32 *)src);
	DrawSync(0);   /* called while the GPU is idle (see tex_frame); the staging buffer is reused right after */
	sl->state = 2;
#ifdef PS1_TEXTRACE
	if (sl->picnum == PS1_TEXTRACE) dbg("TT done piece %d slot %d vs %d at vram %d,%d %dx%d\n", sl->piece, s, video_vsync_count(), r.x, r.y, r.w, r.h);
#endif
	tex_stat_loads++;
}

static void finish_load(int s, int stride, int h) { finish_load_from(s, stride, h, staging); }

static void queue_add(int picnum)
{
	int next = (qtail + 1) & (QLEN - 1);
	if (PH_ONLY(picnum) || (pendingbit[picnum >> 3] & (1 << (picnum & 7))) || next == qhead) return;
	queue[qtail] = picnum;
#ifdef PS1_PROF
	QF(qtail) = (u16)video_vsync_count();
#endif
	qtail = next;
	pendingbit[picnum >> 3] |= 1 << (picnum & 7);
}
/* PS1: a real miss of sprite-class frame picnum: pin the following frames of its animation to the wish list */
static void af_add(int picnum)
{
	int lo = 0, hi = nfam, t, i;
	if (tex_pressure() || tilenpieces[picnum] > 1 || !(tileflags[picnum] & 2)) return;
	while (lo < hi) {   /* first range that ends at or after picnum */
		int m = (lo + hi) >> 1;
		if (fam[m][1] < picnum) lo = m + 1; else hi = m;
	}
	if (lo == nfam || fam[lo][0] > picnum) return;
	for (t = picnum + 1; t <= fam[lo][1] && pfa < AF_MAX; t++) {
		if (tilesizx[t] <= 0 || tilesizy[t] <= 0 || tilenpieces[t] > 1 || tile2slot[t] != 0xffff || PH_ONLY(t) ||
			(pendingbit[t >> 3] & (1 << (t & 7)))) continue;
		i = pf_find(t);
		if (i >= 0) {
			if (i < pfa) continue;
			pf_remove(t);
		} else if (pfn == PFQ_LEN) pfn--;   /* the farthest ordinary wish makes room */
		memmove(&pfq[pfa + 1], &pfq[pfa], (pfn - pfa) * sizeof(pfq[0]));
		pfq[pfa++] = t; pfn++; pf_mark(t);
		af_until = texframe + AF_TTL;
	}
}
static void queue_tile(int picnum)
{
	if (!(pendingbit[picnum >> 3] & (1 << (picnum & 7)))) {
		if (pfn) pf_remove(picnum);   /* a real request supersedes the wish */
		af_add(picnum);
	}
	queue_add(picnum);
}

/* PS1: sprite tiles jump ahead of the wall/floor tiles waiting in the queue (a sprite whose tile is not
   resident is not drawn at all, while a wall shows a flat placeholder). The first nprio queue entries are
   the sprite requests, in request order; a tile already queued as a wall/floor tile is moved up. */
static void queue_tile_prio(int picnum)
{
	int n = (qtail - qhead) & (QLEN - 1), i, j;
#ifdef PS1_PROF
	u16 qf0 = (u16)video_vsync_count();
#endif
	if (pendingbit[picnum >> 3] & (1 << (picnum & 7))) {
		for (i = 0; i < n; i++) if (queue[(qhead + i) & (QLEN - 1)] == picnum) break;
		if (i < nprio || i >= n) return;   /* already in the priority zone */
		j = i;
#ifdef PS1_PROF
		qf0 = QF(qhead + i);
#endif
	} else {
		if (pfn) pf_remove(picnum);
		af_add(picnum);
		if (n == QLEN - 1) {   /* full: the newest wall/floor request is re-issued by the next frame that needs it */
			qtail = (qtail - 1) & (QLEN - 1);
			pendingbit[queue[qtail] >> 3] &= ~(1 << (queue[qtail] & 7));
			n--;
			if (nprio > n) nprio = n;
		}
		qtail = (qtail + 1) & (QLEN - 1);
		pendingbit[picnum >> 3] |= 1 << (picnum & 7);
		j = n;
	}
	for (; j > nprio; j--) {
		queue[(qhead + j) & (QLEN - 1)] = queue[(qhead + j - 1) & (QLEN - 1)];
#ifdef PS1_PROF
		QF(qhead + j) = QF(qhead + j - 1);
#endif
	}
	queue[(qhead + nprio) & (QLEN - 1)] = picnum;
#ifdef PS1_PROF
	QF(qhead + nprio) = qf0;
#endif
	nprio++;
}

/* a prefetched / read-ahead slot is the first LRU victim and not part of the working set */
static void mark_old(int s)
{
	Slot *sl = &slots[s];
	sl->lastuse = 0;
	if (!slot_active(sl) && active_frame == texframe) { u32 b = slot_texels(sl); active_texels = active_texels > b ? active_texels - b : 0; }
}

/* % of the cache VRAM that is free or held by unlocked slots used before but unused for PF_AGE frames */
__attribute__((optimize("O2")))
int tex_evictable_pct(void)
{
	u32 t = VRAM_TEXELS - vram_used;
	const Slot *sl, *end = slots + nslot;
	for (sl = slots; sl < end; sl++)
		if (sl->state == 2 && !(sl->lock & LK_HARD) && sl->lastuse && sl->lastuse + PF_AGE < texframe) t += slot_texels_i(sl);
	return (int)(t * 100 / VRAM_TEXELS);
}

void tex_prefetch_begin(void) { pfn = pfa; pf_rehash(); pf_budget = PF_BUDGET; }   /* pinned animation frames stay */

/* PS1: first 3D frame after a level start (tex_quiesce): the level preload stops at a VRAM budget, so tiles right
   next to the player can still be missing. Request the nearest PF_BOOT wish-list tiles now (the stream pump batches
   them by disc position), instead of drawing placeholders for the first seconds; only while the cache has room.
   They are streamed, not read here: a blocking read (seek + transfer) cost the first 3D frame ~15 vsyncs. */
#define PF_BOOT 16
#define PF_BOOT_VRAM_PCT 80
static u8 pf_boot_pending;
void tex_prefetch_boot(void)
{
	short list[PF_BOOT];
	int i, n = 0;
	if (!pf_boot_pending) return;
	pf_boot_pending = 0;
	for (i = 0; i < pfn && n < PF_BOOT; i++)
		if (tile2slot[pfq[i]] == 0xffff) list[n++] = pfq[i];
	if (tex_vram_pct() < PF_BOOT_VRAM_PCT) for (i = 0; i < n; i++) queue_tile(list[i]);
	pfn = pfa = 0;
}

int tex_prefetch(int picnum)
{
	if ((unsigned)picnum >= MAXTILES || tilesizx[picnum] <= 0 || tilesizy[picnum] <= 0 || tilenpieces[picnum] > 1) return 0;
	if (tile2slot[picnum] != 0xffff || (pendingbit[picnum >> 3] & (1 << (picnum & 7))) || PH_ONLY(picnum) || pf_has(picnum)) return 0;
	if (pfn >= PFQ_LEN || !pf_budget) return -1;
	pf_budget--;
	pfq[pfn++] = picnum; pf_mark(picnum);
	return 1;
}

/* Called by pump() with an empty stream queue and an idle CD: queue the wish list (nearest tiles first) when the
   cache has room or old tiles to give up. start_run() loads what fits in the head's CD window and drops the rest
   from the queue (they stay on the wish list for the next pump). */
static void pf_issue(void)
{
	int i, w = 0, na = 0;
	for (i = 0; i < pfn; i++) if (tile2slot[pfq[i]] == 0xffff) {
		if (i < pfa) na++;
		pfq[w++] = pfq[i];
	}
	if (w != pfn) { pfn = w; pfa = na; pf_rehash(); }
	if (!pfn || texframe < pf_wait || tex_evictable_pct() < TEX_RA_EVICT_PCT) return;
	for (i = 0; i < pfn; i++) queue_add(pfq[i]);
}

/* cd_done: 0 = read pending, 1 = staged data valid, -1 = CD error (the staging buffer is not valid) */
static void cd_cb(int ok) { cd_done = ok ? 1 : -1; }

/* PS1: the full-res copy of an upgraded tile (upgrade_start) has arrived: it replaces the half-res slot, which was
   drawn until now, and takes over its recent-use stamp */
static void upgrade_commit(int s)
{
	Slot *sl = &slots[s];
	int old = tile2slot[sl->picnum];
	u32 lu = texframe;
	sl->sh = 0;
	if (old != 0xffff && old != s) { lu = slots[old].lastuse; evict_slot(old); }
	tile2slot[sl->picnum] = s;
	sl->lastuse = lu;
	if (active_frame == texframe && slot_active(sl)) active_texels += slot_texels(sl);
	tex_stat_upgrades++;
}

/* Complete the in-flight async run once its read has finished; returns 1 when nothing is in flight. */
static int inflight_finish(void)
{
	int i;
	if (!nrun) return 1;
	if (!cd_done) return 0;
	for (i = 0; i < nrun; i++) {
		int s = run_slot[i];
		if (cd_done > 0) {
			finish_load_from(s, piece_stride(slots[s].w), piece_rows(slots[s].h), (const u8 *)staging + run_off[i] * 2048);
			if (SLOT_UPG(&slots[s])) upgrade_commit(s);
#ifdef PS1_PROF
			if (i < nreq && run_qf[i]) { prof_lat += (u16)((u16)video_vsync_count() - run_qf[i]); prof_latn++; }
#endif
		} else {   /* PS1: failed read: never mark the tiles valid; free the slots and request the wanted tiles again */
			int pic = slots[s].picnum, up = SLOT_UPG(&slots[s]);
			evict_slot(s);
			if (i < nreq && !up) queue_tile(pic);
		}
	}
	nrun = 0; cd_done = 0;
	return 1;
}

/* Preload (and optionally lock) the single-piece tiles first..last. Consecutive tiles that are adjacent
   on the disc are fetched with one read (fonts: ~100 tiny tiles, otherwise one CD seek each). */
void tex_preload_range(int first, int last, int lock)
{
	int t = first;
	while (!inflight_finish()) ;
	while (t <= last) {
		struct { u16 pic; u16 stride, h; u16 off; s16 slot; } run[64];
		int n = 0, i;
		u32 base = 0, total = 0;
		for (; t <= last && n < 64; t++) {
			int xoff, yoff, w, h, secs;
			u32 sec;
			if ((unsigned)t >= MAXTILES || tilesizx[t] <= 0 || tilesizy[t] <= 0 || tilenpieces[t] > 1) continue;
			if (find_slot(t, 0) >= 0) { if (lock) tex_lock(t, 1); continue; }
			piece_info(t, 0, &xoff, &yoff, &w, &h, &sec);
			secs = (piece_stride(w) * piece_rows(h) + 2047) / 2048;
			if (n > 0 && (sec != base + total || total + secs > 32)) break;   /* start a new run */
			if (n == 0) base = sec;
			{
				int stride, hh, s;
				u32 dummy;
				s = begin_load(t, 0, &stride, &hh, &dummy);
				if (s < 0) { if (n == 0) return; break; }
				run[n].pic = t; run[n].stride = stride; run[n].h = hh; run[n].off = total; run[n].slot = s;
				n++; total += secs;
			}
		}
		if (n == 0) continue;
		prof_cmds_inc();
		if (pak_read(tiledata->sector + base, total, staging) < 0) {
			for (i = 0; i < n; i++) evict_slot(run[i].slot);
			return;
		}
		for (i = 0; i < n; i++) {
			finish_load_from(run[i].slot, run[i].stride, run[i].h, (const u8 *)staging + run[i].off * 2048);
			if (lock) slots[run[i].slot].lock |= LK_HARD;
		}
	}
}

/* PS1: preload of a tile list (docacheit), with as few and as short CD seeks as possible.  The half/full-res choice of a tile is
   only made when its slot is allocated (begin_load: it depends on the pressure at that moment), so the sector that is really
   read is only known then, and the full-res and half-res copies of the level group lie in different disc regions.  The slots
   are therefore allocated in list order as before (same tiles, same choices, same budget accounting) but the reads are
   deferred: up to PRE_MAX tiles are collected over several tex_preload_list() calls and then read in disc order, tiles that lie
   completely inside the same 32-sector window (gaps allowed) share one read.  tex_preload_flush() must follow the last call. */
#define PRE_MAX 64
static struct { u32 sec; s16 slot; u8 secs; } pre_q[PRE_MAX];
static int pre_n;
static u32 pre_queued, pre_done;   /* sectors queued / read since the last tex_preload_flush() (the loading bar) */
void (*tex_preload_progress)(unsigned done, unsigned queued);   /* called after every read of a flush */

static void preload_run(void)
{
	int t = 0, i, j;
	for (i = 1; i < pre_n; i++) {   /* insertion sort by sector (stable) */
		typeof(pre_q[0]) e = pre_q[i];
		for (j = i - 1; j >= 0 && pre_q[j].sec > e.sec; j--) pre_q[j + 1] = pre_q[j];
		pre_q[j + 1] = e;
	}
	while (t < pre_n) {
		u32 base = pre_q[t].sec;
		int end = 0;
		for (j = t; j < pre_n; j++) {
			int e = (int)(pre_q[j].sec - base) + pre_q[j].secs;
			if (j > t && e > TEX_WIN) break;
			if (e > end) end = e;
		}
		prof_cmds_inc();
		if (pak_read(tiledata->sector + base, end, staging) < 0) {
			for (i = t; i < pre_n; i++) evict_slot(pre_q[i].slot);
			pre_n = 0;
			return;
		}
		for (i = t; i < j; i++) {
			int s = pre_q[i].slot;
			finish_load_from(s, piece_stride(slots[s].w), piece_rows(slots[s].h), (const u8 *)staging + (pre_q[i].sec - base) * 2048);
			pre_done += pre_q[i].secs;
		}
		if (tex_preload_progress) tex_preload_progress(pre_done, pre_queued);
		t = j;
	}
	pre_n = 0;
}

void tex_preload_flush(void)
{
	preload_run();
	pre_queued = pre_done = 0;
}

/* allocate (picnum, piece) and queue its read; 0 = no room (nothing queued) */
static int preload_queue(int pic, int piece)
{
	int stride, h, s;
	u32 sec;
	if (pre_n == PRE_MAX) preload_run();
	s = begin_load(pic, piece, &stride, &h, &sec);
	if (s < 0 && pre_n > 0) {   /* the loading slots cannot be evicted: read them, then try again */
		preload_run();
		s = begin_load(pic, piece, &stride, &h, &sec);
	}
	if (s < 0) return 0;
	pre_q[pre_n].sec = sec; pre_q[pre_n].slot = s; pre_q[pre_n].secs = (stride * h + 2047) / 2048;
	pre_queued += pre_q[pre_n].secs;
	pre_n++;
	return 1;
}

void tex_preload_list(const short *tiles, int n)
{
	int i, p;
	preloading = 1;
	while (!inflight_finish()) ;
	for (i = 0; i < n; i++) {   /* multi-piece tiles (global TILEDATA, sorted in with the rest when flushed) */
		int pic = tiles[i], np;
		if ((unsigned)pic >= MAXTILES || tilesizx[pic] <= 0 || tilesizy[pic] <= 0 || tilenpieces[pic] <= 1) continue;
		np = tilenpieces[pic];
		for (p = 0; p < np; p++)
			if (find_slot(pic, p) < 0 && !preload_queue(pic, p)) break;
	}
	for (i = 0; i < n; i++) {
		int pic = tiles[i];
		if ((unsigned)pic >= MAXTILES || tilesizx[pic] <= 0 || tilesizy[pic] <= 0 || tilenpieces[pic] > 1 || PH_ONLY(pic)) continue;
		if (find_slot(pic, 0) >= 0) continue;
		if (!preload_queue(pic, 0)) break;
	}
	preloading = 0;
}

void tex_preload(int picnum)
{
	int np = tilenpieces[picnum] ? tilenpieces[picnum] : 1, p;
	for (p = 0; p < np; p++) {
		int stride, h, s;
		u32 sector;
		if (find_slot(picnum, p) >= 0) continue;
		s = begin_load(picnum, p, &stride, &h, &sector);
		if (s < 0) return;
		prof_cmds_inc();
		if (pak_read(tiledata->sector + sector, (stride * h + 2047) / 2048, staging) < 0) { evict_slot(s); return; }
		finish_load(s, stride, h);
	}
}


/* PS1: coalesced streaming. The head request fixes a window of up to TEX_WIN sectors (the 64 KB staging
   buffer) on the disc; every other queued single-piece tile that lies completely inside the window is
   loaded by the same CD command (one seek + one read instead of one per tile). The window start is the
   piece start that covers the most queued tiles. With TEX_READAHEAD, tiles nobody asked for that also lie
   in the window are loaded too (as old LRU entries) while the recent working set is small. */
static void start_run(int picnum, u16 qfh)
{
	struct { u32 sec; u16 pic; u8 secs, qi, pf; } c[QLEN];
	u8 taken[QLEN];
	int stride, hh, s, n = (qtail - qhead) & (QLEN - 1), k = 0, i, j, cnt, bestcnt, pfhead;
	u32 hs, lo;
	int hsecs, end, minpic = picnum, maxpic = picnum;
	(void)qfh;
	pfhead = pf_has(picnum);
	evict_age = pfhead ? PF_AGE : 1;
	s = begin_load(picnum, 0, &stride, &hh, &hs);
	evict_age = 1;
	if (s < 0) { if (pfhead) pf_wait = texframe + PF_AGE; return; }   /* no room for a prefetch: try again later */
	if (pfhead) mark_old(s);
	hsecs = (stride * hh + 2047) / 2048;
	for (i = 0; i < n; i++) {
		int p = queue[(qhead + i) & (QLEN - 1)], xo, yo, w, h;
		u32 sec;
		taken[i] = 0;
		if (tilenpieces[p] > 1 || tilesizx[p] <= 0 || tilesizy[p] <= 0 || tile2slot[p] != 0xffff) continue;
		piece_info(p, 0, &xo, &yo, &w, &h, &sec);
		if (w <= 0 || h <= 0) continue;
		c[k].sec = sec; c[k].pic = p; c[k].qi = i; c[k].pf = pf_has(p);
		c[k].secs = (piece_stride(w) * piece_rows(h) + 2047) / 2048;
		k++;
	}
	/* window start: head or a lower candidate, whichever includes the most candidates */
	lo = hs; bestcnt = -1;
	for (j = -1; j < k; j++) {
		u32 L = j < 0 ? hs : c[j].sec;
		if (L > hs || L + TEX_WIN < hs + hsecs) continue;
		for (cnt = 0, i = 0; i < k; i++) if (c[i].sec >= L && c[i].sec + c[i].secs <= L + TEX_WIN) cnt++;
		if (cnt > bestcnt) { bestcnt = cnt; lo = L; }
	}
	nrun = 1; run_slot[0] = s; run_off[0] = hs - lo; end = hs - lo + hsecs;
#ifdef PS1_PROF
	run_qf[0] = pfhead ? 0 : qfh;
#endif
	for (i = 0; i < k && nrun < MAXRUN; i++) {
		int st2, h2, s2, secs2;
		u32 sec2;
		if (c[i].sec < lo || c[i].sec + c[i].secs > lo + TEX_WIN) continue;
		evict_age = c[i].pf ? PF_AGE : 1;
		s2 = begin_load(c[i].pic, 0, &st2, &h2, &sec2);
		evict_age = 1;
		if (s2 < 0) break;
		secs2 = (st2 * h2 + 2047) / 2048;
		if (sec2 < lo || sec2 + secs2 > lo + TEX_WIN) { evict_slot(s2); continue; }   /* half-res choice changed meanwhile */
		run_slot[nrun] = s2; run_off[nrun] = sec2 - lo;
		if ((int)(sec2 - lo) + secs2 > end) end = sec2 - lo + secs2;
#ifdef PS1_PROF
		run_qf[nrun] = c[i].pf ? 0 : QF(qhead + c[i].qi);   /* 0 = prefetch: not a request, excluded from the latency */
#endif
		taken[c[i].qi] = 1;
		if (c[i].pf) mark_old(s2);
		if (c[i].pic < minpic) minpic = c[i].pic;
		if (c[i].pic > maxpic) maxpic = c[i].pic;
		nrun++;
	}
	nreq = nrun;
#if TEX_READAHEAD
	if (tex_evictable_pct() >= TEX_RA_EVICT_PCT) {
		int ra = end > TEX_RA_SECS ? end : TEX_RA_SECS, t, x, lim, t0 = minpic - 48, t1 = maxpic + 48, nn;
		u32 ev = evict_count;
		if (ra > TEX_WIN) ra = TEX_WIN;
		if (t0 < 0) t0 = 0;
		if (t1 >= MAXTILES) t1 = MAXTILES - 1;
		nn = pfn + t1 - t0 + 1;
		/* wish-list tiles first (they will be needed soon: a window of up to 16 sectors beyond the request is worth
		   one extra CD command later), then the unrequested neighbours of the requested tiles */
		for (x = 0; x < nn && nrun < MAXRUN; x++) {
			int xo, yo, w, h, st2, h2, s2, secs, off;
			u32 sec, sec2;
			if (x == pfn) ev = evict_count;   /* neighbour read-ahead (below) never evicts */
			if (x < pfn) { t = pfq[x]; lim = x < pfa || end + 16 > TEX_WIN ? TEX_WIN : end + 16; }   /* animation frames: the whole window */
			else { t = t0 + x - pfn; lim = ra; }
			if (tilesizx[t] <= 0 || tilesizy[t] <= 0 || tilenpieces[t] > 1 || tile2slot[t] != 0xffff || PH_ONLY(t)) continue;
			/* PS1: neither copy starts inside the window (most neighbours): no need for the half-res choice (the
			   working-set total it reads was made current by the head's begin_load) */
			if (tilesect[t] - lo >= (u32)lim && (!(tileflags[t] & 1) || tileaux[t] - lo >= (u32)lim)) continue;
			if ((piece_info(t, 0, &xo, &yo, &w, &h, &sec) && !TEX_FORCE_HALF(t)) || w <= 0 || h <= 0) continue;
			secs = (piece_stride(w) * piece_rows(h) + 2047) / 2048;
			if (sec < lo || (int)(sec - lo) + secs > lim) continue;
			evict_age = PF_AGE;
			s2 = begin_load(t, 0, &st2, &h2, &sec2);
			evict_age = 1;
			if (s2 < 0) break;
			off = sec2 - lo;
			if (sec2 < lo || off + (st2 * h2 + 2047) / 2048 > TEX_WIN) { evict_slot(s2); continue; }
			mark_old(s2);   /* old LRU entry: evicted first, not part of the working set */
			run_slot[nrun] = s2; run_off[nrun] = off;
			if (off + (st2 * h2 + 2047) / 2048 > end) end = off + (st2 * h2 + 2047) / 2048;
#ifdef PS1_PROF
			prof_ra++;
#endif
			nrun++;
			if (x >= pfn && evict_count != ev) break;   /* the cache is not as empty as assumed */
		}
	}
#endif
	/* drop the taken (and now resident) requests from the queue */
	{
		int w = 0, np = 0;
		for (i = 0; i < n; i++) {
			int q = queue[(qhead + i) & (QLEN - 1)];
			if (taken[i]) { pendingbit[q >> 3] &= ~(1 << (q & 7)); continue; }
			if (pf_has(q)) { pendingbit[q >> 3] &= ~(1 << (q & 7)); continue; }   /* prefetch outside the window: stays on the wish list */
			queue[(qhead + w) & (QLEN - 1)] = q;
#ifdef PS1_PROF
			QF(qhead + w) = QF(qhead + i);
#endif
			if (i < nprio) np++;
			w++;
		}
		qtail = (qhead + w) & (QLEN - 1); nprio = np;
	}
	cd_pos = lo + end;
	cd_done = 0;
#ifdef PS1_PROF
	prof_cmds++;
#endif
	if (!pak_read_async(tiledata->sector + lo, end, staging, cd_cb)) {
		for (i = 0; i < nrun; i++) evict_slot(run_slot[i]);   /* the tiles are requested again by the next frame that needs them */
		nrun = 0;
	}
}

/* PS1: the CD head position after the last streaming read (sector relative to TILEDATA). The level group keeps
   walls/floors and sprites in different disc regions, so serving the queue in request order costs a long seek per
   command; the next run starts at the queued tile nearest to the head (sprite requests count as SEEK_NONPRIO sectors
   nearer: a missing sprite is not drawn at all). */
#define SEEK_NONPRIO 1000
static void pick_nearest(int n)
{
	int i, j, best = 0;
	u32 bc = 0xffffffff;
	for (i = 0; i < n; i++) {
		int p = queue[(qhead + i) & (QLEN - 1)];
		u32 d, c, sec = tex_sector(p);
		d = sec > cd_pos ? sec - cd_pos : cd_pos - sec;
		c = d + (i < nprio ? 0 : SEEK_NONPRIO);
		if (c < bc) { bc = c; best = i; }
	}
	if (best) {
		int p = queue[(qhead + best) & (QLEN - 1)];
#ifdef PS1_PROF
		u16 qfv = QF(qhead + best);
#endif
		for (j = best; j > 0; j--) {
			queue[(qhead + j) & (QLEN - 1)] = queue[(qhead + j - 1) & (QLEN - 1)];
#ifdef PS1_PROF
			QF(qhead + j) = QF(qhead + j - 1);
#endif
		}
		queue[qhead] = p;
#ifdef PS1_PROF
		QF(qhead) = qfv;
#endif
	}
}

/* PS1: upgrade path. A wall/floor tile resident at half resolution (loaded under VRAM pressure) is reloaded at full
   resolution once the working set has stayed below UPG_PCT% of the cache for UPG_FRAMES frames: one tile at a time,
   the most recently drawn first, when the stream queue is empty and the CD idle, as a read of its own that only
   evicts tiles unused for PF_AGE frames. tile2slot[] keeps pointing at the half copy (drawn without a gap) until
   upgrade_commit() swaps the full one in. */
#define UPG_PCT 45
#define UPG_FRAMES 60
#define UPG_USED 60               /* only tiles drawn within this many frames are upgraded */
static u32 low_frames, upg_wait;  /* frames the working set has been small; no upgrade before frame upg_wait */

static void upgrade_start(void)
{
	int s, best = -1, stride, hh, s2, secs, pic;
	u32 sec;
	if (low_frames < UPG_FRAMES || texframe < upg_wait) return;
	for (s = 0; s < nslot; s++) {
		const Slot *sl = &slots[s];
		if (sl->state != 2 || !sl->half || sl->piece || SLOT_UPG(sl) || (tileflags[sl->picnum] & 2) || sl->lastuse + UPG_USED < texframe) continue;
		if (best < 0 || sl->lastuse > slots[best].lastuse) best = s;
	}
	if (best < 0 || tex_evictable_pct() < TEX_RA_EVICT_PCT) { upg_wait = texframe + UPG_FRAMES; return; }
	pic = slots[best].picnum;
	force_full = 1; evict_age = PF_AGE;
	s2 = begin_load(pic, 0, &stride, &hh, &sec);
	force_full = 0; evict_age = 1;
	if (s2 < 0) { upg_wait = texframe + 2 * UPG_FRAMES; return; }
	mark_old(s2);
	secs = (stride * hh + 2047) / 2048;
	nrun = 1; run_slot[0] = s2; run_off[0] = 0; nreq = 0;
	cd_pos = sec + secs; cd_done = 0;
	prof_cmds_inc();
	if (!pak_read_async(tiledata->sector + sec, secs, staging, cd_cb)) { evict_slot(s2); nrun = 0; upg_wait = texframe + 30; }
}

static void pump(void)
{
	if (!inflight_finish()) return;
	if (pak_busy()) return;   /* a music block read is in flight or the previous read's pause has not completed: retry next frame */
	if (qhead == qtail) {
		if (pfa && texframe >= af_until) af_drop();   /* (the queue is empty: no dropped frame is left in it as a real request) */
		if (pfn) pf_issue();
	}
	while (qhead != qtail) {
		int picnum, n = (qtail - qhead) & (QLEN - 1);
		if (n > 1) pick_nearest(n);
		picnum = queue[qhead];
		int p, np;
#ifdef PS1_PROF
		u16 qfh = QF(qhead);
#else
		u16 qfh = 0;
#endif
		qhead = (qhead + 1) & (QLEN - 1);
		if (nprio) nprio--;
		pendingbit[picnum >> 3] &= ~(1 << (picnum & 7));
		np = tilenpieces[picnum] ? tilenpieces[picnum] : 1;
		if (np == 1) {
			if (find_slot(picnum, 0) >= 0) continue;
			start_run(picnum, qfh);
			return;
		}
		/* PS1: multi-piece tile (bigger than a page): streamed like the others, one read for the missing pieces that follow
		   each other on the disc (<= TEX_WIN sectors). Blocking reads cost ~10 vsyncs per piece in the middle of a frame. */
		for (p = 0; p < np; p++) {
			int stride, h, s, q, secs, total, xo, yo, w, hh;
			u32 sector, sec2;
			if (find_slot(picnum, p) >= 0) continue;
			s = begin_load(picnum, p, &stride, &h, &sector);
			if (s < 0) return;
			total = (stride * h + 2047) / 2048;
			run_slot[0] = s; run_off[0] = 0; nrun = 1;
			for (q = p + 1; q < np && nrun < MAXRUN; q++) {
				if (find_slot(picnum, q) >= 0) continue;
				piece_info(picnum, q, &xo, &yo, &w, &hh, &sec2);
				secs = (piece_stride(w) * piece_rows(hh) + 2047) / 2048;
				if (w <= 0 || hh <= 0 || sec2 != sector + total || total + secs > TEX_WIN) break;
				s = begin_load(picnum, q, &stride, &h, &sec2);
				if (s < 0) break;
				run_slot[nrun] = s; run_off[nrun] = total; nrun++;
				total += secs;
			}
			nreq = nrun;
#ifdef PS1_PROF
			for (q = 0; q < nrun; q++) run_qf[q] = 0;
			prof_cmds++;
#endif
			cd_pos = sector + total;
			cd_done = 0;
			if (!pak_read_async(tiledata->sector + sector, total, staging, cd_cb)) {
				for (q = 0; q < nrun; q++) evict_slot(run_slot[q]);
				nrun = 0;
				return;
			}
			for (q = 0; q < np; q++) if (find_slot(picnum, q) < 0) { queue_add(picnum); break; }
			return;
		}
	}
	if (!nrun) upgrade_start();
}

/* PS1: the geometry of a VRAM block (the texture window wraps through it) */
static inline void ref_node(TexRef *out, const Node *n)
{
	int mw, mh;
	out->bw = 1 << n->lw; out->bh = 1 << n->lh;
	mw = (~((out->bw >> 3) - 1)) & 31; mh = (~((out->bh >> 3) - 1)) & 31;
	out->twin = 0xe2000000 | mw | (mh << 5) | (((n->x >> 3) & 31) << 10) | (((n->y >> 3) & 31) << 15);
	out->tpage = getTPage(1, 0, pages[n->page].cellx, pages[n->page].celly);
	out->u = n->x; out->v = n->y;
}

static void ph_free(void)
{
	int i, pg;
	for (i = 0; i < ph_n; i++) {
		vram_used -= node_texels(ph[i].node);
		pg = nodes[ph[i].node].page;
		node_free(ph[i].node);
		if (nodes[roots[pg]].state == 0) pclass[pg] = 0;
	}
	ph_n = 0; ph_texels = 0;
	memset(ph_idx, 0, sizeof(ph_idx));
}

/* PS1: level start (loadpics_group, after the tex_flush): read the level's placeholder blob (mkdata.py add_placeholders)
   with one CD command and upload every quarter-res tile into a locked buddy block. `map` = "E1L1". The 64 KB staging
   buffer must be free. Placeholders are not slots: tex_flush() frees them. */
void tex_placeholders_load(const char *map)
{
	static const struct { char name[8]; u16 first, nsect, nrec; } maps[] = {
#define X(n, f, s, r) { n, f, s, r },
		DAT_PH_MAPS
#undef X
	};
	const PakEntry *grp = pak_find("PHGRP");
	u8 *buf = (u8 *)staging;
	u32 i, first = 0, nsect = 0, nrec = 0;
#ifdef PS1_PROF
	int t0 = video_vsync_count();
#endif
	ph_free();
	if (!map || !grp) return;
	for (i = 0; i < sizeof(maps) / sizeof(maps[0]); i++) {
		{   /* exact compare (the SDK's strncmp stops at the end of either string: "E2L1" would match "E2L10") */
			const char *a = maps[i].name, *b = map;
			while (*a && *a == *b) { a++; b++; }
			if (*a == *b) { first = maps[i].first; nsect = maps[i].nsect; nrec = maps[i].nrec; break; }
		}
	}
	if (!nsect || nsect > 32 || nrec > MAXPH) return;
	if (pak_read(grp->sector + first, nsect, buf) < 0) return;
	for (i = 0; i < nrec; i++) {
		const u8 *r = buf + i * 8;
		int t = r[0] | (r[1] << 8), w = r[2], h = r[3];
		u32 off = r[4] | (r[5] << 8) | (r[6] << 16) | ((u32)r[7] << 24);
		s16 nd;
		Node *n;
		RECT rc;
		if (t >= MAXTILES || ph_idx[t]) continue;
		nd = alloc_block(w, h);
		if (nd < 0) continue;
		n = &nodes[nd];
		n->state = 2; n->slot = -1;
		rc.x = pages[n->page].cellx + (n->x >> 1); rc.y = pages[n->page].celly + n->y; rc.w = piece_stride(w) >> 1; rc.h = piece_rows(h);
		LoadImage(&rc, (u32 *)(buf + off));
		DrawSync(0);
		ph[ph_n].node = nd; ph[ph_n].w = w; ph[ph_n].h = h;
		ph_idx[t] = ++ph_n;
		ph_texels += node_texels(nd); vram_used += node_texels(nd);
	}
#ifdef PS1_PROF
	dbg("PROF ph: map %s tiles %d texels %d (%d.%d%% of cache)\n", map, ph_n, (int)ph_texels, (int)(ph_texels * 100 / VRAM_TEXELS), (int)(ph_texels * 1000 / VRAM_TEXELS % 10));
	dbg("LS: placeholders took %d vsyncs, %d CD bytes\n", video_vsync_count() - t0, (int)(nsect * 2048));
#endif
}

__attribute__((optimize("O2")))
static int lookup(int picnum, int piece, TexRef *out, int allow_ph)
{
	int s = find_slot(picnum, piece);
	if (s >= 0 && slots[s].state == 2) {
		Slot *sl = &slots[s];
#ifdef PS1_PROF
		if (sl->lastuse == 0) prof_rahit++;   /* a read-ahead tile used for the first time */
#endif
		sl->lastuse = texframe;
		if (sl->node >= 0) ref_node(out, &nodes[sl->node]);
		else {   /* PS1: shelf tile: never wraps (bw/bh can never equal w/h), no texture window */
			out->tpage = getTPage(1, 0, pages[sl->page].cellx, pages[sl->page].celly);
			out->u = sl->sx; out->v = sl->sy;
			out->bw = out->bh = 512;
			out->twin = 0xe2000000;
		}
		out->w = sl->w; out->h = sl->h;
		out->xoff = sl->xoff; out->yoff = sl->yoff;
		out->picnum = picnum; out->tw = tilesizx[picnum]; out->th = tilesizy[picnum];
		out->npieces = tilenpieces[picnum] ? tilenpieces[picnum] : 1;
		out->shift = sl->half;
		return 1;
	}
	tex_stat_misses++;
	if (allow_ph && piece == 0 && ph_idx[picnum]) {   /* PS1: the real tile streams in; meanwhile its quarter-res placeholder is drawn */
		const PhRec *p = &ph[ph_idx[picnum] - 1];
		ref_node(out, &nodes[p->node]);
		out->w = p->w; out->h = p->h;
		out->xoff = out->yoff = 0;
		out->picnum = picnum; out->tw = tilesizx[picnum]; out->th = tilesizy[picnum];
		out->npieces = 1;
		out->shift = 2;
		if (s < 0) queue_tile(picnum);
		return 1;
	}
	if (s < 0) queue_tile(picnum);
	return 0;
}

int tex_lookup(int picnum, int piece, TexRef *out) { return lookup(picnum, piece, out, 1); }

int tex_npieces(int picnum) { return tilenpieces[picnum] ? tilenpieces[picnum] : 1; }

/* PS1: 1 if every piece of the tile is resident in VRAM (does not touch LRU, no miss stat). When request is set
   and the tile is neither resident nor already loading, it is queued for streaming like a tex_lookup() miss. */
__attribute__((optimize("O2")))
int tex_resident(int picnum, int request)
{
	int p, np = tilenpieces[picnum] ? tilenpieces[picnum] : 1, ok = 1;
	for (p = 0; p < np; p++) {
		int s = find_slot(picnum, p);
		if (s >= 0 && slots[s].state == 2) continue;
#ifdef PS1_TEXTRACE
		if (picnum == PS1_TEXTRACE) { static int tt_last = -1000; int v = video_vsync_count(); if (v - tt_last > 30) dbg("TT miss vs %d slot %d state %d\n", v, s, s >= 0 ? slots[s].state : -1); tt_last = v; }
#endif
		ok = 0;
		if (s < 0 && request) queue_tile_prio(picnum);
		break;
	}
	return ok;
}

/* PS1: tex_resident(picnum,1) + tex_touch() for a tile about to be drawn (first-person frames), but outside the working
   set: a family that is only held in VRAM must not turn the walls half resolution */
__attribute__((optimize("O2")))
void tex_keep(int picnum, int always)
{
	int p = 0, np = tilenpieces[picnum] ? tilenpieces[picnum] : 1;
	if (!always && tex_pressure()) return;   /* no stamp, no request: the keep expires and the slot is reclaimable */
	do {
		int s = find_slot(picnum, p);
		Slot *sl;
		if (s < 0) { queue_tile_prio(picnum); return; }
		sl = &slots[s];
		if (!(sl->lock & LK_HARD) && slot_active(sl) && active_frame == texframe) {   /* leaves the cached total */
			u32 b = slot_texels(sl);
			active_texels = active_texels > b ? active_texels - b : 0;
		}
		sl->lock |= LK_KEEP_NEW;
		if (sl->state == 2) sl->lastuse = texframe;
	} while (++p < np);
}

int tex_lookup_sync(int picnum, int piece, TexRef *out)
{
	if (lookup(picnum, piece, out, 0)) return 1;
	/* finish any in-flight async load first so the staging buffer is free */
#ifdef PS1_PROF
	{ int t0 = video_vsync_count(); while (!inflight_finish()) ; tex_preload(picnum); dbg("PROF sync load: tile %d took %d vsyncs (frame %u)\n", picnum, video_vsync_count() - t0, (unsigned)texframe); }
#else
	while (!inflight_finish()) ;
	tex_preload(picnum);
#endif
	return lookup(picnum, piece, out, 0);
}
/* PS1: the tile is on screen without being drawn this frame (the status bar is only redrawn when it changes): it
   counts as used, so the LRU does not evict it from under the display. */
void tex_touch(int picnum)
{
	int p, np = tilenpieces[picnum] ? tilenpieces[picnum] : 1;
	for (p = 0; p < np; p++) {
		int s = find_slot(picnum, p);
		if (s >= 0 && slots[s].state == 2) slots[s].lastuse = texframe;
	}
}
int tex_vram_used(void) { return vram_used; }
/* VRAM pages in use as wall/floor (buddy) pages: the level preload stops at a page count (premap.c docacheit) */
int tex_buddy_pages(void) { int p, n = 0; for (p = 0; p < NPAGES; p++) if (pclass[p] == 1) n++; return n; }
/* CD sector of the (first piece of the) tile, used to sort preloads and avoid seeks. */
u32 tex_sector(int picnum) { return tilenpieces[picnum] > 1 ? piecetab[tileaux[picnum]].sector : ((tileflags[picnum] & 1) && TEX_FORCE_HALF(picnum)) ? tileaux[picnum] : tilesect[picnum]; }
/* Percentage of the cache VRAM that is allocated. */
int tex_vram_pct(void) { return (int)(vram_used * 100 / VRAM_TEXELS); }
/* Percentage of the cache VRAM that is in the recent working set (drives the half-res decision). */
int tex_active_pct(void) { return (int)(active_texels_now() * 100 / VRAM_TEXELS); }

/* Must be called once per frame while the GPU is idle (video_wait_gpu() first). */
void tex_frame(void)
{
	pump();        /* before texframe++: slots touched by the frame being submitted stay protected */
	texframe++;
	if (!(texframe & 31)) {   /* PS1: KEEP expires: NEW becomes OLD, OLD is dropped */
		int s;
		for (s = 0; s < nslot; s++) {   /* (empty slots: begin_load() resets the bits) */
			Slot *sl = &slots[s];
			int l = sl->lock, n = (l & LK_HARD) | ((l & LK_KEEP_NEW) << 1);
			/* ended without a draw since: just outside the working-set window, not the newest nor the stalest */
			if ((l & LK_KEEP) && !(n & LK_KEEP) && sl->lastuse + 32 <= texframe) sl->lastuse = texframe - PRESSURE_WINDOW - 1;
			sl->lock = n;
		}
	}
	if (!(texframe & 7)) {   /* upgrade_start(): how long has the working set been small */
		if (active_texels_now() * 100 < (u32)VRAM_TEXELS * UPG_PCT) low_frames += 8; else low_frames = 0;
	}
#ifdef PS1_PROF
	prof_report();
#endif
}

/* PS1: finish the in-flight streaming read and drop the queued tiles, so that nothing touches the CD or
   the staging buffer until a 3D frame asks for tiles again (loading screens, memory card access). */
void tex_quiesce(void)
{
	while (!inflight_finish()) ;
	{   /* an aborted level load: tiles allocated by tex_preload_list() but not read yet must not stay half loaded */
		int i;
		for (i = 0; i < pre_n; i++) evict_slot(pre_q[i].slot);
		pre_n = 0; pre_queued = pre_done = 0;
	}
	qhead = qtail = nprio = 0; pfn = pfa = 0; pf_boot_pending = 1;
	memset(pendingbit, 0, sizeof(pendingbit));
	pressure_until = 0;
}

void tex_flush(void)
{
	int s;
	tex_quiesce();
	/* PS1: locked slots (fonts, the loading screen art) survive: the level loader keeps drawing them */
	for (s = 0; s < MAXSLOTS; s++) if (slots[s].state && !(slots[s].lock & LK_HARD)) evict_slot(s);
	ph_free();
	low_frames = upg_wait = 0;
}

void tex_lock(int picnum, int lock)
{
	int p, np = tilenpieces[picnum] ? tilenpieces[picnum] : 1;
	for (p = 0; p < np; p++) {   /* PS1: every piece of a multi-piece tile (the loading screen art) */
		int s = find_slot(picnum, p);
		if (s >= 0) slots[s].lock = (slots[s].lock & ~LK_HARD) | (lock ? LK_HARD : 0);
	}
}
