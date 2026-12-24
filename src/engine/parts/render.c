/* GPU back end for the Build engine (PS1 port).
 *
 * Build's visibility traversal produces per-column vertical spans with exact
 * occlusion (umost/dmost).  Instead of rasterising those spans in software we
 * convert runs of columns into GPU quads: walls as adaptive-width strips with
 * per-column texture u and depth-derived shading, floors/ceilings as strips
 * subdivided into depth bands so the affine interpolation stays close to the
 * true perspective mapping.  Every pixel is covered (nearly) once, so no depth
 * sorting is needed; primitives are drawn in emission order.  Chord edges that
 * miss the per-column boundary are hidden by EDGE_EXT (see below) and the game
 * clears the 3D window first, so rare uncovered pixels end up black.
 */

#define MAXSTRIP 32
#define MAXSPLIT_EXACT 8   /* exact period-boundary splits of non-pow2 tiles may recurse deeper than midpoint splits */
#ifndef PRIM_RESERVE
#define PRIM_RESERVE 6144  /* see prim_3d_full(); overridable with -DPRIM_RESERVE=... to test the 2D reserve */
#endif
#define MAXSPLIT 4

/* PS1: the frame buffer is FB_W (256) pixels wide while the engine works in 320 logical columns.  Every x that
   is written into a GPU primitive (or draw area / offset) goes through one of these two macros, so that
   neighbouring quads keep sharing exact endpoints.  SCR_X: logical 320-space pixel; SCR_X3D: 3D column index
   (the column engine runs at xdimen = width * REND_COLS / 320 columns, 256 / REND_COLS physical pixels each). */
#define SCR_X3D(x) (((x) * FB_W) / REND_COLS)
_Static_assert(FB_W * 5 == SCREEN_W * 4, "SCR_X ratio");
/* PS1: x * FB_W / SCREEN_W = x * 4 / 5 (truncating) by reciprocal multiply: GCC emits a 36-cycle div for it */
static inline int SCR_X(int x) { int n = x * 4; return (int)(((long long)n * 0x66666667) >> 33) - (n >> 31); }

typedef struct { short x, y; int u, v; unsigned char c; } QV;  /* u,v unwrapped texels; c brightness 0..128 */

static u32 last_twin;
static int rend_sync_loads;      /* 2D path (rotatesprite): load missing tiles synchronously */
static int rend_in_2d;           /* inside rotatesprite: marks the 2D phase (no primitive reserve) */
static int rend_2d_async_mode;   /* PS1: in-game overlays: a missing tile is queued (sprite priority) and skipped this frame instead of loaded synchronously */
void rend_2d_async(int on) { rend_2d_async_mode = on; }
int rend_2d_skips;               /* PS1: 2D draws skipped because their tile was not resident (async mode): the status bar redraws itself after one */
int rend_dropped_3d;             /* 3D strips/quads dropped because only the 2D/tint reserve was left (stat) */
int rend_mirrors_supported = 0;  /* completemirror() cannot reverse the screen on the GPU path: the game skips its mirror pass */
static int keepalive_frame = -1;
static int keepalive_vsync;

/* Call from busy-wait loops: if no frame was presented since the last call, re-present the
   last one (with the current tint) once per vblank so static screens stay visible/fade. */
void rend_keepalive(void)
{
	int f = video_frame(), v = video_vsync_count();
	if (f != keepalive_frame) { keepalive_frame = f; keepalive_vsync = v; return; }
	if (v - keepalive_vsync >= 1) { rend_represent(); keepalive_vsync = video_vsync_count(); }
}

/* perspective bands for floors/ceilings: |y - horizon| cut positions */
static const short bandcuts[] = {2,3,4,6,8,11,15,20,27,36,48,64,85,113,150,200,266};
#define NBANDS ((int)(sizeof(bandcuts)/sizeof(bandcuts[0])))

static int cur_offx, cur_offy;   /* current GPU drawing offset relative to the frame buffer */

/* GPU drawing offset: 3D view primitives use window-relative coordinates */
static void set_draw_offset(int x, int y)
{
	DR_OFFSET *p;
	if (x == cur_offx && y == cur_offy) return;
	p = prim_alloc(sizeof(DR_OFFSET));
	if (!p) return;
	setDrawOffset(p, video_drawenv->clip.x + video_drawenv->ofs[0] + SCR_X(x), video_drawenv->clip.y + video_drawenv->ofs[1] + y);
	prim_link(p);
	cur_offx = x; cur_offy = y;
}

static void rend_setview(void) {}
static void rend_begin_frame(void) { set_draw_offset(windowx1, windowy1); }
static inline void rend_2d(void) { if (cur_offx | cur_offy) set_draw_offset(0, 0); }   /* PS1: no call when already there (every HUD glyph) */

#ifdef PS1_PRIMHASH
/* PS1 debug: FNV hash of every primitive written by the emit_quad family (pad bytes masked); printed for each 30th frame */
static u32 ph_h, ph_n;
static int ph_frame = -1;
static void ph_prim(const void *prim)
{
	const u32 *w = prim;
	int len = w[0] >> 24, i, f = video_frame();
	if (f != ph_frame) {
		if (ph_frame >= 0 && ph_frame % 30 == 0) dbg("PRIMHASH h=%08x n=%u\n", ph_h, ph_n);
		ph_frame = f; ph_h = 2166136261u; ph_n = 0;
	}
	ph_n++;
	for (i = 0; i <= len; i++) {
		u32 v = w[i];
		if (i == 0) v >>= 24;
		else if (len == 12) { if (i == 4 || i == 7 || i == 10) v &= 0xffffff; else if (i == 9 || i == 12) v &= 0xffff; }
		else if (len == 9) { if (i == 7 || i == 9) v &= 0xffff; }
		else if (len == 8) { if (i == 3 || i == 5 || i == 7) v &= 0xffffff; }
		ph_h = (ph_h ^ v) * 16777619u;
	}
}
#define PH_PRIM(p) ph_prim(p)
#else
#define PH_PRIM(p) ((void)0)
#endif

static void set_twin_emit(u32 twin)
{
	u32 *p = prim_alloc(sizeof(DR_TWIN));
	if (!p) return;
	p[0] = 0x01ffffffu;     /* len 1, end of list */
	p[1] = twin;
	prim_chain(p);
	PH_PRIM(p);
	last_twin = twin;
}

static inline void set_twin(u32 twin)
{
	if (twin != last_twin) set_twin_emit(twin);
}

/* Present the last frame again with the current tint (palette fades on static screens). */
int rend_represent_enabled = 1;
void rend_represent(void)
{
	int r, g, b, k = pal_get_tint(&r, &g, &b);
	int abr;
	if (!rend_represent_enabled) return;
	if (k > 63) k = 63;
	if ((r | g | b) == 0) { abr = 2; r = g = b = 63; } else abr = 1;   /* black: subtractive, else additive (as rend_draw_tint) */
	video_represent(k > 0, abr, r * 4 * k / 63, g * 4 * k / 63, b * 4 * k / 63);
}

static void rend_draw_tint(void)
{
	int r, g, b, k = pal_get_tint(&r, &g, &b);
	POLY_F4 *p;
	DR_TPAGE *tp;
	int abr;
	video_mark_overlay();
	if (k <= 0) return;
	rend_2d();
	if (k > 63) k = 63;
	if ((r | g | b) == 0) { abr = 2; r = g = b = 63; }      /* fade to black: subtractive */
	else abr = 1;                                             /* colour flash: additive */
	tp = prim_alloc(sizeof(DR_TPAGE));
	if (!tp) return;
	setDrawTPage(tp, 0, 1, getTPage(0, abr, 0, 0));
	prim_link(tp);
	p = prim_alloc(sizeof(POLY_F4));
	if (!p) return;
	setPolyF4(p);
	setRGB0(p, r * 4 * k / 63, g * 4 * k / 63, b * 4 * k / 63);
	setXY4(p, 0, 0, FB_W, 0, 0, SCREEN_H, FB_W, SCREEN_H);
	setSemiTrans(p, 1);
	prim_link(p);
}

#ifdef PS1_PROF
/* PS1 debug: every 120 frames print texture-cache and primitive-buffer statistics */
static int prof_flat;   /* flat-colour quads emitted by emit_flat (tile not resident, no placeholder) */
static int prof_ph;     /* quads drawn with a quarter-res placeholder (tile not resident yet) */
static void rend_prof_frame(void)
{
	static int n, maxbytes;
	int b = video_list_bytes();
	if (b > maxbytes) maxbytes = b;
	if (++n < 120) return;
	dbg("PROF tex: resident %d half-res walls %d sprites %d upgrades %d vram %d%% active %d%% loads %d (half %d, old rule would be half %d) misses %d flat/frame %d.%02d ph/frame %d.%02d | prims: max list %d bytes, dropped 3D %d (reserve %d)\n",
		tex_stat_resident, tex_stat_half, tex_stat_halfspr, tex_stat_upgrades, tex_vram_pct(), tex_active_pct(), tex_stat_loads, tex_stat_halfloads, tex_stat_oldhalf, tex_stat_misses,
		prof_flat / 120, prof_flat * 100 / 120 % 100, prof_ph / 120, prof_ph * 100 / 120 % 100, maxbytes, rend_dropped_3d, PRIM_RESERVE);
	n = 0; maxbytes = 0; rend_dropped_3d = 0; prof_flat = 0; prof_ph = 0;
}
#endif

static void rend_end_frame(void)
{
	rend_draw_tint();
#ifdef PS1_PROF
	rend_prof_frame();
#endif
	video_wait_gpu();      /* GPU idle: texture uploads below execute immediately */
	tex_frame();
	clut_frame();
	video_flip();
	last_twin = 0;
	cur_offx = cur_offy = 0;
}

/* ---- quad emission with texture-range splitting ---------------------- */

static inline int floordiv(int a, int b) { return (a >= 0) ? a / b : -((-a + b - 1) / b); }

/* floordiv(a, b) * b for b > 0 with a single division */
static inline int floor_base(int a, int b)
{
	int r = a % b, base = a - r;
	return r < 0 ? base - b : base;
}

/* PS1: the 3D emitters stop PRIM_RESERVE bytes before the end of the primitive buffer so that the 2D
   overlay emitted after the 3D pass (weapon, HUD, menus via rotatesprite, and the tint) always fits. */
static inline int prim_3d_full(void) { return (prim_end - prim_cur) < PRIM_RESERVE && !rend_in_2d; }   /* PS1: rend_in_2d is only loaded when nearly full */

/* PS1: primitives are written with whole-word stores (colour + code, xy, uv + clut/tpage); the unused pad
   bytes are zero.  QV starts with the GPU's own xy word (short x, y). */
typedef u32 __attribute__((may_alias)) u32a;
typedef u16 __attribute__((may_alias)) u16a;
_Static_assert(__builtin_offsetof(QV, x) == 0 && __builtin_offsetof(QV, y) == 2 && __builtin_offsetof(QV, u) == 4 && sizeof(QV) == 16, "QV layout");
_Static_assert(__builtin_offsetof(TexRef, w) == 4 && __builtin_offsetof(TexRef, bw) == 8 && __builtin_offsetof(TexRef, twin) == 12 &&
               __builtin_offsetof(TexRef, shift) == __builtin_offsetof(TexRef, npieces) + 1 && __builtin_offsetof(TexRef, npieces) % 2 == 0, "TexRef layout");
_Static_assert(sizeof(POLY_GT4) == 52 && sizeof(POLY_FT4) == 40 && sizeof(POLY_G4) == 36 && sizeof(DR_TWIN) == 8, "primitive sizes");
#define QV_XY(v)   (*(const u32a *)(v))
#define GRAY(c)    ((u32)(c) * 0x010101u)
#define UVW(u, v)  ((u32)((u) & 255) | (u32)((v) & 255) << 8)

/* uv0..uv3: u | v << 8 of each corner */
static inline void quad_write(const TexRef *ref, u16 clut, const QV *q, int trans, int gouraud, u32 uv0, u32 uv1, u32 uv2, u32 uv3)
{
	u32 *p = (u32 *)prim_cur;
	u32 code = trans ? 2 : 0;
	if (gouraud) {
		if ((u8 *)p + sizeof(POLY_GT4) > prim_end) { video_dropped_prims++; return; }
		prim_cur = (u8 *)p + sizeof(POLY_GT4);
		p[0] = 0x0cffffffu;
		p[1] = GRAY(q[0].c) | (0x3c | code) << 24;
		p[2] = QV_XY(q + 0);
		p[3] = uv0 | (u32)clut << 16;
		p[4] = GRAY(q[1].c);
		p[5] = QV_XY(q + 1);
		p[6] = uv1 | (u32)ref->tpage << 16;
		p[7] = GRAY(q[2].c);
		p[8] = QV_XY(q + 2);
		p[9] = uv2;
		p[10] = GRAY(q[3].c);
		p[11] = QV_XY(q + 3);
		p[12] = uv3;
	} else {
		if ((u8 *)p + sizeof(POLY_FT4) > prim_end) { video_dropped_prims++; return; }
		prim_cur = (u8 *)p + sizeof(POLY_FT4);
		p[0] = 0x09ffffffu;
		p[1] = GRAY(q[0].c) | (0x2c | code) << 24;
		p[2] = QV_XY(q + 0);
		p[3] = uv0 | (u32)clut << 16;
		p[4] = QV_XY(q + 1);
		p[5] = uv1 | (u32)ref->tpage << 16;
		p[6] = QV_XY(q + 2);
		p[7] = uv2;
		p[8] = QV_XY(q + 3);
		p[9] = uv3;
	}
	prim_chain(p);
	PH_PRIM(p);
}

static void emit_quad_final(const TexRef *ref, u16 clut, const QV *q, int trans, int gouraud, int ubase, int vbase, int uadd, int vadd)
{
	int ub = uadd - ubase, vb = vadd - vbase;
	if (prim_3d_full()) { rend_dropped_3d++; return; }
	PROF_COUNT(prof_nquad, 1);
	set_twin(ref->twin);
	quad_write(ref, clut, q, trans, gouraud, UVW(q[0].u + ub, q[0].v + vb), UVW(q[1].u + ub, q[1].v + vb),
	           UVW(q[2].u + ub, q[2].v + vb), UVW(q[3].u + ub, q[3].v + vb));
}

static inline void qv_mid(QV *m, const QV *a, const QV *b)
{
	m->x = (a->x + b->x) >> 1; m->y = (a->y + b->y) >> 1;
	m->u = (a->u + b->u) >> 1; m->v = (a->v + b->v) >> 1;
	m->c = (a->c + b->c) >> 1;
}

static inline void qv_lerp(QV *m, const QV *a, const QV *b, int t /* 0..65536 */)
{
	m->x = a->x + (((b->x - a->x) * t) >> 16); m->y = a->y + (((b->y - a->y) * t) >> 16);
	m->u = a->u + (int)(((long long)(b->u - a->u) * t) >> 16); m->v = a->v + (int)(((long long)(b->v - a->v) * t) >> 16);
	m->c = a->c + (((b->c - a->c) * t) >> 16);
}

/* parameter t (16.16) where value k lies between a and b, or -1 if outside */
static inline int lerp_param(int a, int b, int k)
{
	int d = b - a;
	if (d == 0) return -1;
	if ((k - a) * (long long)d < 0) return -1;
	if (klabs(k - a) > klabs(d)) return -1;
	return divscale(k - a, d, 16);
}

/* Split quad q along the level set (u == k, or v == k when usev) into a and b. 0 if impossible. */
static int quad_split_level(const QV *q, int k, int usev, QV *a, QV *b)
{
	int v0 = usev ? q[0].v : q[0].u, v1 = usev ? q[1].v : q[1].u, v2 = usev ? q[2].v : q[2].u, v3 = usev ? q[3].v : q[3].u;
	int tt = lerp_param(v0, v1, k), tb = lerp_param(v2, v3, k);
	if (tt >= 0 && tb >= 0) {
		QV pt, pb;
		qv_lerp(&pt, &q[0], &q[1], tt); qv_lerp(&pb, &q[2], &q[3], tb);
		if (usev) { pt.v = k; pb.v = k; } else { pt.u = k; pb.u = k; }
		a[0] = q[0]; a[1] = pt; a[2] = q[2]; a[3] = pb;
		b[0] = pt; b[1] = q[1]; b[2] = pb; b[3] = q[3];
		return 1;
	}
	{
		int tl = lerp_param(v0, v2, k), tr = lerp_param(v1, v3, k);
		if (tl >= 0 && tr >= 0) {
			QV pl, pr;
			qv_lerp(&pl, &q[0], &q[2], tl); qv_lerp(&pr, &q[1], &q[3], tr);
			if (usev) { pl.v = k; pr.v = k; } else { pl.u = k; pr.u = k; }
			a[0] = q[0]; a[1] = q[1]; a[2] = pl; a[3] = pr;
			b[0] = pl; b[1] = pr; b[2] = q[2]; b[3] = q[3];
			return 1;
		}
	}
	return 0;
}

static void emit_quad(const TexRef *ref, u16 clut, const QV *q, int trans, int gouraud, int depth);

/* Multi-piece tiles: coordinates are relative to the whole tile (already wrapped into
   [0,tw) x [0,th) by the caller); split at 256-texel piece boundaries and draw each part
   with the piece's own VRAM block. */
static void emit_quad_pieces(const TexRef *ref, u16 clut, const QV *q, int trans, int gouraud, int depth)
{
	int umin, umax, vmin, vmax, i, k;
	QV a[4], b[4];
	umin = umax = q[0].u; vmin = vmax = q[0].v;
	for (i = 1; i < 4; i++) {
		if (q[i].u < umin) umin = q[i].u;
		if (q[i].u > umax) umax = q[i].u;
		if (q[i].v < vmin) vmin = q[i].v;
		if (q[i].v > vmax) vmax = q[i].v;
	}
	if (depth < 8) {
		k = (umin / 256 + 1) * 256;
		if (k <= umax - 1 && quad_split_level(q, k, 0, a, b)) {
			emit_quad_pieces(ref, clut, a, trans, gouraud, depth + 1);
			emit_quad_pieces(ref, clut, b, trans, gouraud, depth + 1);
			return;
		}
		k = (vmin / 256 + 1) * 256;
		if (k <= vmax - 1 && quad_split_level(q, k, 1, a, b)) {
			emit_quad_pieces(ref, clut, a, trans, gouraud, depth + 1);
			emit_quad_pieces(ref, clut, b, trans, gouraud, depth + 1);
			return;
		}
	}
	/* single piece: look it up */
	{
		int pu = umin / 256, pv = vmin / 256, pw = (ref->tw + 255) / 256;
		int piece = pv * pw + pu;
		TexRef pref;
		QV c[4];
		if (piece < 0 || piece >= ref->npieces) return;
		if (!(rend_sync_loads ? tex_lookup_sync(ref->picnum, piece, &pref) : tex_lookup(ref->picnum, piece, &pref))) { rend_2d_skips++; return; }
		int ulim = (pref.u + pref.w <= 255) ? pref.w : pref.w - 1;   /* exclusive edge u==w is never sampled: allowed while the u8 coordinate fits */
		int vlim = (pref.v + pref.h <= 255) ? pref.h : pref.h - 1;
		for (i = 0; i < 4; i++) {
			c[i] = q[i];
			c[i].u -= pu * 256; c[i].v -= pv * 256;
			if (c[i].u < 0) c[i].u = 0;
			if (c[i].u > ulim) c[i].u = ulim;
			if (c[i].v < 0) c[i].v = 0;
			if (c[i].v > vlim) c[i].v = vlim;
		}
		emit_quad_final(&pref, clut, c, trans, gouraud, 0, 0, pref.u, pref.v);
	}
}

/* q: 0=TL 1=TR 2=BL 3=BR; u,v in full-resolution texels of the tile */
static int emit_single_v;   /* set by wall_spans for masked quads: V never repeats (see emit_quad) */
/* general case: multi-piece tiles, texture-period splits, midpoint splits, clamping (depth > 0: sub-quads) */
static void emit_quad_slow(const TexRef *ref, u16 clut, const QV *q, int trans, int gouraud, int depth)
{
	int umin, umax, vmin, vmax, i, ubase, vbase, ulim, vlim, uadd, vadd, uneed, vneed;
	int wrapw = (ref->w == ref->bw), wraph = (ref->h == ref->bh);
	QV hq[4], vq[4];

	if (ref->shift && depth == 0) {
		for (i = 0; i < 4; i++) { hq[i] = q[i]; hq[i].u >>= ref->shift; hq[i].v >>= ref->shift; }
		q = hq;
	}
	umin = umax = q[0].u; vmin = vmax = q[0].v;
	for (i = 1; i < 4; i++) {
		if (q[i].u < umin) umin = q[i].u;
		if (q[i].u > umax) umax = q[i].u;
		if (q[i].v < vmin) vmin = q[i].v;
		if (q[i].v > vmax) vmax = q[i].v;
	}
	if (ref->npieces > 1) {
		/* whole-tile coordinates wrapped into one period, then split per piece */
		QV c[4];
		int tw = ref->tw, th = ref->th;
		ubase = floordiv(umin, tw) * tw; vbase = floordiv(vmin, th) * th;
		if ((umax - ubase > tw || vmax - vbase > th) && depth < MAXSPLIT) {
			QV a[4], b[4];
			int k;
			k = umax - ubase > tw ? ubase + tw : vbase + th;
			if (quad_split_level(q, k, umax - ubase <= tw, a, b)) {
				emit_quad(ref, clut, a, trans, gouraud, depth + 1);
				emit_quad(ref, clut, b, trans, gouraud, depth + 1);
				return;
			}
		}
		for (i = 0; i < 4; i++) {
			c[i] = q[i]; c[i].u -= ubase; c[i].v -= vbase;
			if (c[i].u < 0) c[i].u = 0;
			if (c[i].u > tw) c[i].u = tw;      /* u == tw: exclusive edge */
			if (c[i].v < 0) c[i].v = 0;
			if (c[i].v > th) c[i].v = th;
		}
		emit_quad_pieces(ref, clut, c, trans, gouraud, 0);
		return;
	}
	if (wrapw) { ubase = umin & ~(ref->w - 1); ulim = 255; uadd = 0; }
	else {
		ubase = floordiv(umin, ref->w) * ref->w; uadd = ref->u;
		/* PS1: the exclusive right edge (u == w) is never sampled, so it may sit on the period boundary
		   without a split, as long as the 8-bit coordinate window holds it */
		ulim = (ref->u + ref->w <= 255) ? ref->w : ref->w - 1;
	}
	if (wraph) { vbase = vmin & ~(ref->h - 1); vlim = 255; vadd = 0; }
	else {
		vbase = floordiv(vmin, ref->h) * ref->h; vadd = ref->v;
		vlim = (ref->v + ref->h <= 255) ? ref->h : ref->h - 1;
		/* PS1: the software renderer's V wraps at the next power of two above the tile height
		   (vplc >> globalshiftval, shift = 32 - ceil(log2 h)), and sprites / masked walls (one image, never
		   tiled vertically) start at an arbitrary multiple of it.  Wrapping at h instead rotated a non-pow2
		   sprite (tile 52, h 27: v 65..92 was drawn as rows 11..26 then 0..11).  For single-image quads use
		   the power-of-two period's base and clamp the few rounding texels that stick out into the padding. */
		if (emit_single_v) {
			int period = 1;
			while (period < ref->th) period <<= 1;
			period >>= ref->shift;
			if (period > ref->h) {
				int pb = ((vmin + vmax) >> 1) & ~(period - 1);
				QV *vc = vq;
				for (i = 0; i < 4; i++) {
					vc[i] = q[i];
					if (vc[i].v < pb) vc[i].v = pb;
					if (vc[i].v > pb + vlim) vc[i].v = pb + vlim;
				}
				q = vc; vbase = pb;
				vmin = vmax = q[0].v;
				for (i = 1; i < 4; i++) { if (q[i].v < vmin) vmin = q[i].v; if (q[i].v > vmax) vmax = q[i].v; }
			}
		}
	}
	uneed = (umax - ubase > ulim);
	vneed = (vmax - vbase > vlim);
	if ((uneed || vneed) && depth < MAXSPLIT_EXACT) {
		QV a[4], b[4];
		/* PS1: a non-power-of-2 axis repeats with period w (h): cut exactly at the period boundary so the
		   repeat is seamless (midpoint splitting + clamping smeared the last texel of every repeat) */
		if ((uneed && !wrapw && umax - ubase > ref->w && quad_split_level(q, ubase + ref->w, 0, a, b)) ||
		    (vneed && !wraph && vmax - vbase > ref->h && quad_split_level(q, vbase + ref->h, 1, a, b))) {
			emit_quad(ref, clut, a, trans, gouraud, depth + 1);
			emit_quad(ref, clut, b, trans, gouraud, depth + 1);
			return;
		}
		if (depth < MAXSPLIT) {
			int du_h = klabs(q[1].u - q[0].u) + klabs(q[3].u - q[2].u) + klabs(q[1].v - q[0].v) + klabs(q[3].v - q[2].v);
			int du_v = klabs(q[2].u - q[0].u) + klabs(q[3].u - q[1].u) + klabs(q[2].v - q[0].v) + klabs(q[3].v - q[1].v);
			if (du_h >= du_v && (q[1].x - q[0].x) > 1) {
				/* split into left / right */
				a[0] = q[0]; qv_mid(&a[1], &q[0], &q[1]); a[2] = q[2]; qv_mid(&a[3], &q[2], &q[3]);
				b[0] = a[1]; b[1] = q[1]; b[2] = a[3]; b[3] = q[3];
			} else if ((q[2].y - q[0].y) > 1 || (q[3].y - q[1].y) > 1) {
				/* split into top / bottom */
				a[0] = q[0]; a[1] = q[1]; qv_mid(&a[2], &q[0], &q[2]); qv_mid(&a[3], &q[1], &q[3]);
				b[0] = a[2]; b[1] = a[3]; b[2] = q[2]; b[3] = q[3];
			} else goto clamp;
			emit_quad(ref, clut, a, trans, gouraud, depth + 1);
			emit_quad(ref, clut, b, trans, gouraud, depth + 1);
			return;
		}
	}
clamp:
	if (uneed || vneed) {
		/* too dense to represent: clamp coordinates (far-away repeats) */
		QV c[4];
		for (i = 0; i < 4; i++) {
			c[i] = q[i];
			if (c[i].u - ubase > ulim) c[i].u = ubase + ulim;
			if (c[i].v - vbase > vlim) c[i].v = vbase + vlim;
		}
		emit_quad_final(ref, clut, c, trans, gouraud, ubase, vbase, uadd, vadd);
		return;
	}
	emit_quad_final(ref, clut, q, trans, gouraud, ubase, vbase, uadd, vadd);
}

/* PS1: do [lo, hi] of one axis lie inside a single texture period?  Returns 0 if they need a split (or clamping);
   else *bias = texture offset in the page - period base, so that texel = coordinate + bias (see emit_quad_slow). */
static inline int axis_fit(int lo, int hi, int n /* tile size on this axis */, int wrap, int off /* ref->u or ref->v */, int *bias)
{
	int base, lim, add;
	if (wrap) { base = lo & ~(n - 1); lim = 255; add = 0; }
	else {
		base = ((u32)lo < (u32)n) ? 0 : floor_base(lo, n);
		add = off; lim = (off + n <= 255) ? n : n - 1;
	}
	if (hi - base > lim) return 0;
	*bias = add - base;
	return 1;
}

static inline void minmax4(int a, int b, int c, int d, int *lo, int *hi)
{
	int t;
	if (a > b) { t = a; a = b; b = t; }
	if (c > d) { t = c; c = d; d = t; }
	*lo = a < c ? a : c; *hi = b > d ? b : d;
}

/* PS1: a single-piece tile whose quad lies inside one texture period (the common case) is written directly;
   everything else (multi-piece tiles, period splits, clamping) goes through emit_quad_slow, which recurses. */
#ifdef PS1_QSTAT
static int qs[16], qsn;
#define QS(i) (qs[i]++)
#else
#define QS(i) ((void)0)
#endif
static void emit_quad(const TexRef *ref, u16 clut, const QV *q, int trans, int gouraud, int depth)
{
#ifdef PS1_QSTAT
	if (++qsn == 4000) { dbg("QSTAT calls %d: d0 fast %d, d0 npieces %d single_v %d ufail %d vfail %d | d>0 fast %d slow %d | shift %d wrapw %d nonwrapw %d wraph %d nonwraph %d\n", 4000, qs[0], qs[1], qs[2], qs[3], qs[4], qs[5], qs[6], qs[7], qs[8], qs[9], qs[10], qs[11], qs[12]); qsn = 0; for (int i = 0; i < 16; i++) qs[i] = 0; }
#endif
	const u32a *rw = (const u32a *)ref;
	u32 whw = rw[1], bwh = rw[2];                       /* w | h << 16, bw | bh << 16 */
	u32 ns = *(const u16a *)&ref->npieces;              /* npieces | shift << 8 */
	if (depth == 0) {
		if (prim_3d_full()) { rend_dropped_3d++; return; }
#ifdef PS1_PROF
		if ((ns >> 8) == 2) prof_ph++;
#endif
	}
	if ((ns & 255) != 1) QS(depth ? 7 : 1);
	else if (emit_single_v && ((whw ^ bwh) >> 16)) QS(depth ? 7 : 2);
	if ((ns & 255) == 1 && !(emit_single_v && ((whw ^ bwh) >> 16))) {
		int sh = depth ? 0 : (int)(ns >> 8);
		int u0 = q[0].u >> sh, u1 = q[1].u >> sh, u2 = q[2].u >> sh, u3 = q[3].u >> sh;
		int v0 = q[0].v >> sh, v1 = q[1].v >> sh, v2 = q[2].v >> sh, v3 = q[3].v >> sh;
		int lo, hi, ub, vb;
		minmax4(u0, u1, u2, u3, &lo, &hi);
		if (!axis_fit(lo, hi, whw & 0xffff, !((whw ^ bwh) & 0xffff), ref->u, &ub)) { QS(depth ? 7 : 3); goto slow; }
		minmax4(v0, v1, v2, v3, &lo, &hi);
		if (!axis_fit(lo, hi, whw >> 16, !((whw ^ bwh) >> 16), ref->v, &vb)) { QS(depth ? 7 : 4); goto slow; }
		QS(depth ? 6 : 0); if (sh) QS(8); if (!((whw ^ bwh) & 0xffff)) QS(9); else QS(10); if (!((whw ^ bwh) >> 16)) QS(11); else QS(12);
		if (depth && prim_3d_full()) { rend_dropped_3d++; return; }
		PROF_COUNT(prof_nquad, 1);
		set_twin(rw[3]);
		quad_write(ref, clut, q, trans, gouraud, (u0 + ub) | (v0 + vb) << 8, (u1 + ub) | (v1 + vb) << 8,
		           (u2 + ub) | (v2 + vb) << 8, (u3 + ub) | (v3 + vb) << 8);
		return;
	}
slow:
	emit_quad_slow(ref, clut, q, trans, gouraud, depth);
}

/* untextured fallback while a tile is streaming in */
static void emit_flat(const QV *q, u16 col15, int trans)
{
#ifdef PS1_PROF
	prof_flat++;
#endif
	u32 *p = prim_3d_full() ? NULL : prim_alloc(sizeof(POLY_G4));
	int r = (col15 & 31) << 3, g = ((col15 >> 5) & 31) << 3, b = ((col15 >> 10) & 31) << 3;
	if (!p) { rend_dropped_3d++; return; }
	/* c is brightness 0..128 (128 = neutral) */
#define FLAT_RGB(c) ((u32)((r * (c) >> 7) & 255) | (u32)((g * (c) >> 7) & 255) << 8 | (u32)((b * (c) >> 7) & 255) << 16)
	p[0] = 0x08ffffffu;
	p[1] = FLAT_RGB(q[0].c) | (u32)(0x38 | (trans ? 2 : 0)) << 24;
	p[2] = QV_XY(q + 0);
	p[3] = FLAT_RGB(q[1].c);
	p[4] = QV_XY(q + 1);
	p[5] = FLAT_RGB(q[2].c);
	p[6] = QV_XY(q + 2);
	p[7] = FLAT_RGB(q[3].c);
	p[8] = QV_XY(q + 3);
#undef FLAT_RGB
	prim_chain(p);
	PH_PRIM(p);
}

/* ---- wall-type spans ---------------------------------------------------- */

static inline int wall_bright(long swal)
{
	return shadebright[getpalookup(mulscale16(swal, globvis), globalshade)];
}

/* v texel (unwrapped) at column with scale sw, screen row y */
/* PS1: the 64-bit sum zd + vince*m is kept as a (hi,lo) register pair and shifted by hand (no __ashrdi3) */
static inline int wall_v(long vince, long y)
{
	long long v = (long long)(unsigned long)globalzd + (long long)vince * (y - globalhoriz + 1);
	long hi = (long)(v >> 32), s = globalshiftval, r;
	if (s >= 32) r = hi;
	else if ((unsigned long)((hi >> (s - 1)) + 1) > 1) return hi < 0 ? -(1 << 28) : (1 << 28);   /* beyond 32 bits after the shift: clamps */
	else r = (long)(((unsigned long)hi << (32 - s)) | ((unsigned long)v >> s));
	/* PS1: one compare for the in-range case of the clamp to [-2^28, 2^28] */
	if ((unsigned long)r + (1u << 28) > (2u << 28)) r = r < 0 ? -(1 << 28) : (1 << 28);
	return (int)r;
}


/* Right edge of a strip of columns xa..xb: the next column's range if it has one, else a linear
   extrapolation of the last two columns (clamped to the view). */
static inline void strip_right_edge(const short *top, const short *bot, long x2, long xa, long xb, int *topR, int *botR)
{
	if (xb + 1 <= x2 && top[xb + 1] < bot[xb + 1]) { *topR = top[xb + 1]; *botR = bot[xb + 1]; }
	else if (xb > xa) { *topR = 2 * top[xb] - top[xb - 1]; *botR = 2 * bot[xb] - bot[xb - 1]; }
	else { *topR = top[xa]; *botR = bot[xa]; }
	if (*topR < 0) *topR = 0;
	if (*botR > ydimen) *botR = ydimen;
	if (*botR < *topR) *botR = *topR;
}

/* PS1: the GPU draws a strip's top/bottom edge as a straight chord, which differs by a pixel or two from the
   per-column boundary the neighbouring primitive (wall vs floor/ceiling, or wall vs the sector seen through
   a portal) follows, so 1-pixel gaps are left that keep stale framebuffer content.  Build draws front to back:
   whatever is drawn first towards a boundary may therefore safely run EDGE_EXT pixels past it into the
   still free rows (clamped to umost/dmost); the primitive drawn later repaints them. */
#ifndef EDGE_EXT
#define EDGE_EXT 4
#endif

/* The strip is drawn as one quad whose edges are the chords between its end columns.  The merge test
   only looks at second differences, which lets a polyline corner of a few degrees slip through and the
   chord then cuts off a wedge of the real top/bottom boundary.  Verify the chord against every column. */
#ifndef STRIP_EPS
#define STRIP_EPS 2
#endif
/* 65536/n for strip lengths up to MAXSTRIP+1 */
static const unsigned short strip_recip[MAXSTRIP + 2] = {
	0, 65535, 32768, 21845, 16384, 13107, 10923, 9362, 8192, 7282, 6554, 5958, 5461, 5041, 4681, 4369, 4096,
	3855, 3641, 3449, 3277, 3121, 2979, 2849, 2731, 2621, 2521, 2427, 2341, 2260, 2185, 2114, 2048, 1986 };
static inline int chord_ok2(const short *top, const short *bot, long xa, long xb, int tR, int bR)
{
	long n = xb + 1 - xa, k;
	int tstep, bstep, tacc, bacc;
	if (n <= 2) return 1;
	tstep = (tR - top[xa]) * (int)strip_recip[n];
	bstep = (bR - bot[xa]) * (int)strip_recip[n];
	tacc = (top[xa] << 16) + (1 << 15);
	bacc = (bot[xa] << 16) + (1 << 15);
	for (k = xa + 1; k <= xb; k++) {
		tacc += tstep; bacc += bstep;
		if (klabs((tacc >> 16) - top[k]) > STRIP_EPS || klabs((bacc >> 16) - bot[k]) > STRIP_EPS) return 0;
	}
	return 1;
}

/* shrink xb until the chord edges follow the boundary within STRIP_EPS */
static inline long strip_fit(const short *top, const short *bot, long x2, long xa, long xb)
{
	int tR, bR;
	for (;;) {
		strip_right_edge(top, bot, x2, xa, xb, &tR, &bR);
		if (xb <= xa || chord_ok2(top, bot, xa, xb, tR, bR)) return xb;
		xb = xa + ((xb - xa) >> 1);
	}
}

/* PS1: wall_spans keeps the clipped top/bot of a column in one word, bot * 65536 + top (top is never negative),
   so that every later pass reads a column with a single load (RAM reads are the expensive part on the PS1). */
#define WTOP(w) ((int)((w) & 0xFFFF))
#define WBOT(w) ((int)(w) >> 16)

/* PS1: et / eb = rows the top / bottom edge may run past the boundary (EDGE_EXT or 0).  The limits are folded once
   (ct >= 0, cb <= yd), so the extended edge is a single max / min and needs no flag test; t is never negative. */
static inline __attribute__((always_inline)) unsigned wclip_col(int t0, int b0, int ct, int cb, int yd, const int et, const int eb)
{
	int t, b;
	if (ct < 0) ct = 0;
	if (cb > yd) cb = yd;
	t = t0 > ct ? t0 : ct;
	b = b0 < cb ? b0 : cb;
	if (t < b) {   /* PS1: run past the boundary into the free rows (see EDGE_EXT) */
		t = t0 - et > ct ? t0 - et : ct;
		b = b0 + eb < cb ? b0 + eb : cb;
	}
	return ((unsigned)b << 16) + (unsigned)t;
}

/* clip columns [x1, x2] of uwal/dwal against clipT/clipB (rows shifted down by off) into tb[] */
static inline __attribute__((always_inline)) void wclip_run(unsigned *tb, const short *pu, const short *pd, const short *cT, const short *cB,
	long cnt, int off, int yd, const int et, const int eb)
{
	unsigned *pw = tb;
	/* paired 32-bit loads need the four sources to share their 4-byte alignment */
	if (((((unsigned long)pu ^ (unsigned long)pd) | ((unsigned long)pu ^ (unsigned long)cT) | ((unsigned long)pu ^ (unsigned long)cB)) & 2) == 0) {
		if ((unsigned long)pu & 2) {
			*pw++ = wclip_col(*pu++, *pd++, *cT++ - off, *cB++ - off, yd, et, eb);
			cnt--;
		}
		while (cnt >= 2) {
			unsigned a = *(const u32a *)pu, b = *(const u32a *)pd, c = *(const u32a *)cT, d = *(const u32a *)cB;
			pu += 2; pd += 2; cT += 2; cB += 2;
			pw[0] = wclip_col((short)a, (short)b, (short)c - off, (short)d - off, yd, et, eb);
			pw[1] = wclip_col((int)a >> 16, (int)b >> 16, ((int)c >> 16) - off, ((int)d >> 16) - off, yd, et, eb);
			pw += 2; cnt -= 2;
		}
	}
	while (cnt > 0) {
		*pw++ = wclip_col(*pu++, *pd++, *cT++ - off, *cB++ - off, yd, et, eb);
		cnt--;
	}
}

/* strip_right_edge on the packed columns */
static inline void wstrip_right_edge(const unsigned *tb, long x2, long xa, long xb, int *topR, int *botR)
{
	unsigned w = tb[xb + 1];
	if (xb + 1 <= x2 && WTOP(w) < WBOT(w)) { *topR = WTOP(w); *botR = WBOT(w); }
	else if (xb > xa) {
		unsigned w1 = tb[xb], w0 = tb[xb - 1];
		*topR = 2 * WTOP(w1) - WTOP(w0); *botR = 2 * WBOT(w1) - WBOT(w0);
	} else { w = tb[xa]; *topR = WTOP(w); *botR = WBOT(w); }
	if (*topR < 0) *topR = 0;
	if (*botR > ydimen) *botR = ydimen;
	if (*botR < *topR) *botR = *topR;
}

/* chord_ok2 on the packed columns: |(acc >> 16) - v| <= STRIP_EPS  <=>  (unsigned)(acc + (EPS << 16) - (v << 16)) < (2 * EPS + 1) << 16 */
static inline int wchord_ok(const unsigned *tb, long xa, long xb, int tR, int bR)
{
	long n = xb + 1 - xa;
	const unsigned *p, *pe;
	unsigned w = tb[xa], tacc, bacc;
	int tstep, bstep;
	if (n <= 2) return 1;
	tstep = (tR - WTOP(w)) * (int)strip_recip[n];
	bstep = (bR - WBOT(w)) * (int)strip_recip[n];
	tacc = ((unsigned)WTOP(w) << 16) + (1 << 15) + (STRIP_EPS << 16);
	bacc = ((unsigned)WBOT(w) << 16) + (1 << 15) + (STRIP_EPS << 16);
	p = tb + xa + 1; pe = tb + xb + 1;
	do {
		w = *p++;
		tacc += tstep; bacc += bstep;
		if (!(((tacc - (w << 16)) < ((2 * STRIP_EPS + 1) << 16)) & ((bacc - (w & 0xFFFF0000u)) < ((2 * STRIP_EPS + 1) << 16)))) return 0;
	} while (p < pe);
	return 1;
}

/* strip_fit on the packed columns; also returns the right edge of the final strip */
static inline long wstrip_fit(const unsigned *tb, long x2, long xa, long xb, int *tR, int *bR)
{
	for (;;) {
		wstrip_right_edge(tb, x2, xa, xb, tR, bR);
		if (xb <= xa || wchord_ok(tb, xa, xb, *tR, *bR)) return xb;
		xb = xa + ((xb - xa) >> 1);
	}
}

/* PS1: a sprite / masked wall is one image with no guard texels around it, its far vertices sit on the exclusive
   edge (u == w, v == h) and the GPU samples at coordinate + 0.5: a pixel less than half a texel inside that edge reads
   the VRAM next to the tile.  Pull such a vertex in by one stored texel.  Sides sampled exactly (top, x-flipped left)
   always; the bottom / right side only when it is magnified about 2x or more (or the bottom edge is slanted: its
   pixels come arbitrarily close).  Quads spanning several periods (repeating masked walls) are left alone.
   A sprite (unlike a masked wall) never repeats, but its far vertices can lie outside the image (the extrapolated
   right edge; rows past the bottom, many texels when a thin tile like a laser beam is minified), which emit_quad
   would split and wrap, each piece ending on the tile edge: its vertices are first clamped into the image. */
static __attribute__((noinline)) void sprite_edge_clamp(const TexRef *ref, QV *q, int sprite)
{
	int sh = ref->shift, tw = ref->tw, th = ref->th, multi = ref->npieces > 1;
	int wf = multi ? tw : ref->w << sh, hf = multi ? th : ref->h << sh;   /* stored size in full-resolution texels */
	int u0, u1, vmin, vmax, period, lim, i;

	vmin = vmax = q[0].v;
	for (i = 1; i < 4; i++) { if (q[i].v < vmin) vmin = q[i].v; if (q[i].v > vmax) vmax = q[i].v; }
	for (period = 1; period < th; period <<= 1) ;
	if (sprite) {
		/* period base of the image: the middle of the quad; if it overshoots the image by more than a period, its
		   top vertex is the one inside (highest v when y-flipped) */
		int pb = vmax - vmin <= period ? (vmin + vmax) >> 1 : q[0].v > q[2].v ? vmax - (period >> 2) - 1 : vmin + (period >> 2);
		pb &= ~(period - 1);
		lim = pb + hf;
		for (i = 0; i < 4; i++) {
			if (q[i].u < 0) q[i].u = 0;
			if (q[i].u > wf) q[i].u = wf;
			if (q[i].v < pb) q[i].v = pb;
			if (q[i].v > lim) q[i].v = lim;
		}
		if (vmax > lim) vmax = lim;
	} else
		lim = (((vmin + vmax) >> 1) & ~(period - 1)) + hf;   /* same period base as emit_quad_slow */

	u0 = q[0].u; u1 = q[1].u;
	if (u0 >= wf && u0 <= tw) q[0].u = q[2].u = wf - 1;
	else if (u1 >= wf && u1 <= tw + (tw >> 2) && (unsigned)u0 < (unsigned)wf && q[1].x - q[0].x + 1 >= 2 * ((wf - u0) >> sh))
		q[1].u = q[3].u = wf - 1;

	if (!sprite && vmax - vmin > period + (period >> 2)) return;
	if (vmax < lim) return;
	if (q[0].v >= lim) q[0].v = lim - 1;
	if (q[1].v >= lim) q[1].v = lim - 1;
	if (q[2].v < lim && q[3].v < lim) return;
	if (q[2].y == q[3].y) {
		int rows = q[2].y - min(q[0].y, q[1].y), texels = (lim - max(q[0].v, q[1].v)) >> sh;
		if (rows + 1 < 2 * texels) return;
	}
	if (q[2].v >= lim) q[2].v = lim - 1;
	if (q[3].v >= lim) q[3].v = lim - 1;
}

/* mode: 0 solid (clip umost/dmost), 1 masked (clip view window), 2 translucent masked */
static void wall_spans(long x1, long x2, short *uwal, short *dwal, long *swal, long *lwal, int mode)
{
	long x, xa, xb, xr, tsizx, tsizy, xnext = -1, yscale;
	int have, trans = (mode == 2), ext_t, ext_b, clut_ok = 0;
	int pv1 = 0, pv3 = 0, pc1 = 0;   /* right-edge v / brightness of the previous strip (= left edge of the next one) */
	long pur = 0;
	TexRef ref;
	u16 clut = 0;
	short *clipT, *clipB;
	static unsigned tb[MAXXDIM + 2];

	tsizx = tilesizx[globalpicnum]; tsizy = tilesizy[globalpicnum];
	if ((tsizx <= 0) || (tsizy <= 0)) return;
	if ((uwal[x1] > ydimen) && (uwal[x2] > ydimen)) return;
	if ((dwal[x1] < 0) && (dwal[x2] < 0)) return;
	if (x1 < 0) x1 = 0;
	if (x2 >= xdimen) x2 = xdimen - 1;
	if (x1 > x2) return;

	setgotpic(globalpicnum);
	have = tex_lookup(globalpicnum, 0, &ref);
	if (!have && mode != 0) return;   /* PS1: nothing is drawn for a masked wall whose tile is not resident */

	if (mode == 0) { clipT = umost; clipB = dmost; }
	else { clipT = &startumost[windowx1]; clipB = &startdmost[windowx1]; }
	/* PS1: edges that border rows not drawn yet: bottom of an upper wall / ceiling sky, top of a lower wall / floor sky */
	ext_b = (mode == 0) && (dwal == dwall || dwal == uplc) ? EDGE_EXT : 0;
	ext_t = (mode == 0) && (uwal == uwall || uwal == dplc) ? EDGE_EXT : 0;

	{
		const short *pu = uwal + x1, *pd = dwal + x1, *cT = clipT + x1, *cB = clipB + x1;
		int off = (mode != 0) ? (int)windowy1 : 0, yd = (int)ydimen;
		if (!(ext_t | ext_b)) wclip_run(tb + x1, pu, pd, cT, cB, x2 - x1 + 1, off, yd, 0, 0);
		else wclip_run(tb + x1, pu, pd, cT, cB, x2 - x1 + 1, off, yd, ext_t, ext_b);
	}

	PROF_COUNT(pc_wcols, x2 - x1 + 1);
	yscale = globalyscale;
	x = x1;
	while (x <= x2) {
		long swa, swr, ua, ur, xlim;
		QV q[4];
		unsigned w;
		int topL, botL, topR, botR;
		w = tb[x];
		if (WTOP(w) >= WBOT(w)) { x++; continue; }
		if (prim_3d_full()) { rend_dropped_3d++; return; }
		xa = x; xb = x;
		swa = swal[xa];
		topL = WTOP(w); botL = WBOT(w);
		xlim = xa + MAXSTRIP - 1; if (xlim > x2) xlim = x2;
		if (xb < xlim) {
			/* columns are merged while 4 * swn <= 5 * swa and 5 * swn >= 4 * swa, i.e. lo <= swn <= hi */
			long hi = (swa * 5) >> 2, lo;
			unsigned span;
			/* PS1: swa > 0 is the usual case: divide by 5 with a reciprocal multiply instead of the 36-cycle div */
			if (swa > 0) lo = (long)(((unsigned long long)((unsigned long)swa * 4 + 4) * 0xCCCCCCCDu) >> 34); else lo = -((-swa * 4) / 5);
			span = (unsigned)(hi - lo);
			if (hi < lo || swa > 0x0FFFFFFF || swa < -0x0FFFFFFF) xlim = xa;
			else {
				const unsigned *pw = tb + xa + 1, *pe = tb + xlim;
				const long *ps = swal + xa + 1;
				unsigned w1 = *pw++, d1, wn, D, E;
				long swn = *ps++;
				/* first column after xa: no second difference yet */
				if (WTOP(w1) < WBOT(w1) && (unsigned)(swn - lo) <= span) {
					xb = xa + 1;
					d1 = w1 - w;
					/* second differences of top and bot as one packed word: both must be within [-1, 1] */
					while (pw <= pe) {
						wn = *pw++; swn = *ps++;
						if (WTOP(wn) >= WBOT(wn)) break;
						if ((unsigned)(swn - lo) > span) break;
						D = (wn - w1) - d1;
						E = D + 0x00010001u;
						if ((E & 0xFFFCFFFCu) | (E & (E >> 1) & 0x00010001u)) break;
						d1 = wn - w1; w1 = wn; xb++;
					}
				}
			}
		}
		xb = wstrip_fit(tb, x2, xa, xb, &topR, &botR);
		xr = xb + 1; PROF_COUNT(pc_wstrips, 1);
		if (xr <= x2) { ur = lwal[xr] + globalxpanning; swr = swal[xr]; }
		else if (xb > xa) { ur = 2 * lwal[xb] - lwal[xb - 1] + globalxpanning; swr = 2 * swal[xb] - swal[xb - 1]; }
		else { ur = lwal[xa] + globalxpanning + 1; swr = swa; }
		q[0].x = SCR_X3D(xa); q[0].y = topL;
		q[1].x = SCR_X3D(xr); q[1].y = topR;
		q[2].x = SCR_X3D(xa); q[2].y = botL;
		q[3].x = SCR_X3D(xr); q[3].y = botR;
		if (have) {
			long vinceL, vinceR;
			if (!clut_ok) { clut = clut_get(globalpal, mode == 0); clut_ok = 1; }
			if (xa == xnext) {   /* the left edge is the previous strip's right edge (same column, same values) */
				q[0].u = q[2].u = (int)pur; q[0].v = pv1; q[2].v = pv3; q[0].c = q[2].c = pc1;
			} else {
				ua = lwal[xa] + globalxpanning;
				vinceL = swa * yscale;
				q[0].u = q[2].u = ua; q[0].v = wall_v(vinceL, topL); q[2].v = wall_v(vinceL, botL);
				q[0].c = q[2].c = wall_bright(swa);
			}
			xnext = (xr <= x2 && swr > 0) ? xr : -1;
			if (swr <= 0) swr = swa;
			vinceR = swr * yscale;
			q[1].u = q[3].u = ur; q[1].v = wall_v(vinceR, topR); q[3].v = wall_v(vinceR, botR);
			q[1].c = q[3].c = wall_bright(swr);
			pur = ur; pv1 = q[1].v; pv3 = q[3].v; pc1 = q[1].c;
			/* after pur / pv1 / pv3: the next strip starts from the unclamped edge (sprites have no orientation bits, masked walls do) */
			if (mode != 0) sprite_edge_clamp(&ref, q, !globalorientation);
			emit_single_v = (mode != 0); emit_quad(&ref, clut, q, trans, 1, 0); emit_single_v = 0;
		} else {   /* mode 0 */
			if (swr <= 0) swr = swa;
			q[0].c = q[2].c = wall_bright(swa);
			q[1].c = q[3].c = wall_bright(swr);
			emit_flat(q, tileavg[globalpicnum], 0);
		}
		x = xb + 1;
	}
}

static void wallscan(long x1, long x2, short *uwal, short *dwal, long *swal, long *lwal)
{
	PROF_BEGIN(t);
	wall_spans(x1, x2, uwal, dwal, swal, lwal, 0);
	PROF_END(prof_wall, t); PROF_COUNT(prof_nwall, 1);
}

static void maskwallscan(long x1, long x2, short *uwal, short *dwal, long *swal, long *lwal)
{
	wall_spans(x1, x2, uwal, dwal, swal, lwal, 1);
}

static void transmaskwallscan(long x1, long x2)
{
	wall_spans(x1, x2, uwall, dwall, swall, lwall, 2);
}

/* ---- plane-type spans (floors, ceilings, floor sprites, slopes) ------- */

enum { PM_FLAT = 0, PM_FLOORSPRITE = 1, PM_SLOPE = 2 };
static int pm_mode;
static long pm_dax1;     /* first column for slope accumulators */
static int pm_xbits, pm_ybits;

/* PS1: clamp28(p >> (32 - bits)) from the two halves of the 64-bit product: no variable 64-bit shift or compare.
   With hi inside [-lim, lim), lim = 1 << (28 - bits), the shifted value is (hi << bits) + (lo >> (32 - bits)) and
   lies in [-2^28, 2^28); outside it the clamp decides. */
static inline int uv_fin(long long p, int bits, int lim)
{
	int hi = (int)(p >> 32);
	if ((unsigned)hi + (unsigned)lim < (unsigned)lim * 2u)
		return (int)((unsigned)hi << bits) + (int)(((unsigned)p >> 1) >> (31 - bits));
	return hi < 0 ? -(1 << 28) : (1 << 28);
}

static int pm_xlim, pm_ylim;   /* 1 << (28 - pm_xbits), 1 << (28 - pm_ybits) for uv_fin() */

/* sloped planes: texel coordinates + brightness at screen point (x,y) */
static inline void plane_vertex_slope(QV *q, long x, long sx, int y)
{
	long dx = x - pm_dax1;
	long gx2 = globalx2 + globalx * dx, gy2 = globaly2 + globaly * dx;
	long D = mulscale16(y, globalzd) + ((globalzx + globalz * dx) >> 6);
	long rec;
	PROF_COUNT(pc_pverts, 1);
	if (D == 0) D = 1;
	rec = krecipasm(D >> 3);
	q->x = sx; q->y = y;
	q->u = uv_fin((long long)globalx1 + (((long long)(gx2 >> 10) * rec) << 3), pm_xbits, pm_xlim);
	q->v = uv_fin((long long)globaly1 + (((long long)(gy2 >> 10) * rec) << 3), pm_ybits, pm_ylim);
	q->c = shadebright[getpalookup(mulscale24(krecipasm(D), globvis), globalshade)];
}

/* Flat planes and floor sprites: a row's reciprocal (FLAT) / depth (FLOORSPRITE) and its brightness depend on y
   only, and the per-column terms on x only, so a vertex is two multiplications. */
static inline void plane_rowval(int y, long *rr, int *c)
{
	long i = y - globalhoriz + horizycent, r;
	if (i < 0) i = 0;
	if (i >= ydim * 4) i = ydim * 4 - 1;
	if (pm_mode == PM_FLAT) {
		r = horizlookup2[i];
		*c = shadebright[getpalookup(mulscale16(r, globvis), globalshade)];
	} else {
		r = mulscale20(globalzd, horizlookup[i]);
		*c = shadebright[getpalookup(mulscale28(klabs(r), globvis), globalshade)];
	}
	*rr = r;
}

static inline void plane_colterms(long x, long *ca, long *cb)
{
	if (pm_mode == PM_FLAT) { *ca = globaly1 + globalx1 * x; *cb = globalx2 + globaly2 * x; }
	else { *ca = globalx2 * x + globalx1; *cb = globaly2 * x + globaly1; }
}

static inline void plane_vertex(QV *q, long sx, int y, long rr, int c, long ca, long cb)
{
	long long pu = (long long)rr * ca, pv = (long long)rr * cb;
	PROF_COUNT(pc_pverts, 1);
	if (pm_mode != PM_FLAT) { pu >>= 14; pv >>= 14; }
	q->x = sx; q->y = y; q->c = c;
	q->u = uv_fin(pu + (long long)globalxpanning, pm_xbits, pm_xlim);
	q->v = uv_fin(pv + (long long)globalypanning, pm_ybits, pm_ylim);
}

/* PS1: a floor sprite is one image too, but its cells reach (and at polygon corners pass) the image edges and its
   mapping is rotated, so no screen side can be tested: keep every vertex one stored texel inside the far edges.
   Copies the cell (the vertices are shared with the neighbouring cells). */
static __attribute__((noinline)) void floorsprite_emit(const TexRef *ref, u16 clut, const QV *q, int trans)
{
	int sh = ref->shift, tw = ref->tw, th = ref->th, multi = ref->npieces > 1;
	int wf = multi ? tw : ref->w << sh, hf = multi ? th : ref->h << sh;
	int pu, pv, i;
	QV c[4];

	pu = floordiv((q[0].u + q[1].u + q[2].u + q[3].u) >> 2, tw) * tw;   /* image the cell lies in (repeats every tile, as in emit_quad_slow) */
	pv = floordiv((q[0].v + q[1].v + q[2].v + q[3].v) >> 2, th) * th;
	for (i = 0; i < 4; i++) {
		c[i] = q[i];
		if (c[i].u < pu) c[i].u = pu;
		if (c[i].u >= pu + wf) c[i].u = pu + wf - 1;
		if (c[i].v < pv) c[i].v = pv;
		if (c[i].v >= pv + hf) c[i].v = pv + hf - 1;
	}
	emit_quad(ref, clut, c, trans, 1, 0);
}

/* emit one cell given its four corners (TL,TR,BL,BR already evaluated) */
static inline void plane_emit(const TexRef *ref, int have, u16 clut, const QV *q, int trans)
{
	if ((q[0].y >= q[2].y) && (q[1].y >= q[3].y)) return;
	if (!have) emit_flat(q, tileavg[globalpicnum], trans);
	else if (pm_mode == PM_FLOORSPRITE) floorsprite_emit(ref, clut, q, trans);
	else emit_quad(ref, clut, q, trans, 1, 0);
}

/* Adjacent strips share their edge column: the right-edge vertices of one strip are the left-edge
   vertices of the next when the strip ends because of the strip length limit or a smooth boundary.
   The rows of a strip (left, right vertex per row, ascending y) stay in plane_rows; the next strip finds its
   left vertices there (same column, same y) so every shared vertex is evaluated once. */
#define PLANE_ROWS (2 * NBANDS + 2)
static QV plane_rows[2][PLANE_ROWS][2];
static int plane_cuts[2 * NBANDS];        /* ascending band cut rows around the horizon */
static long plane_cuts_hor = 0x7fffffff;  /* globalhoriz plane_cuts was built for */

typedef struct {
	long xa, xr, sxa, sxr;
	long cal, cbl, car, cbr;      /* per-column terms (FLAT / FLOORSPRITE) */
	QV (*prv)[2];                 /* rows of the previous strip when it ended at xa, else NULL */
	int pn, ci;
} PStrip;

/* one row: left vertex at (xa, yl), right vertex at (xr, yr) */
static inline void plane_row(PStrip *s, QV *l, QV *r, int yl, int yr)
{
	const QV *hit = NULL;
	long rr;
	int c;
	if (s->prv) {   /* previous right-edge rows and our left-edge rows both ascend */
		while (s->ci < s->pn && s->prv[s->ci][1].y < yl) s->ci++;
		if (s->ci < s->pn && s->prv[s->ci][1].y == yl) hit = &s->prv[s->ci][1];
	}
	if (pm_mode == PM_SLOPE) {
		if (hit) *l = *hit; else plane_vertex_slope(l, s->xa, s->sxa, yl);
		plane_vertex_slope(r, s->xr, s->sxr, yr);
		return;
	}
	plane_rowval(yr, &rr, &c);
	plane_vertex(r, s->sxr, yr, rr, c, s->car, s->cbr);
	if (hit) { *l = *hit; return; }
	if (yl != yr) plane_rowval(yl, &rr, &c);
	plane_vertex(l, s->sxa, yl, rr, c, s->cal, s->cbl);
}

/* top[] inclusive, bot[] exclusive, both already clipped */
static void plane_spans(long x1, long x2, const short *top, const short *bot, int trans)
{
	long x, xa, xb, xr;
	TexRef ref;
	u16 clut;
	int have, hint = 0;
	QV (*cur)[2] = plane_rows[0], (*prv)[2] = plane_rows[1];
	int pn = 0;
	long px = -1;
	PStrip s;

	if (x1 < 0) x1 = 0;
	if (x2 >= xdimen) x2 = xdimen - 1;
	if (x1 > x2) return;
	setgotpic(globalpicnum);
	have = tex_lookup(globalpicnum, 0, &ref);
	clut = clut_get(globalpal, !trans && pm_mode != PM_FLOORSPRITE);

	PROF_COUNT(pc_pcols, x2 - x1 + 1);
	pm_xlim = 1 << (28 - pm_xbits); pm_ylim = 1 << (28 - pm_ybits);
	if (plane_cuts_hor != globalhoriz) {
		int i;
		plane_cuts_hor = globalhoriz;
		for (i = 0; i < NBANDS; i++) {
			plane_cuts[NBANDS - 1 - i] = globalhoriz - bandcuts[i];
			plane_cuts[NBANDS + i] = globalhoriz + bandcuts[i];
		}
	}
	x = x1;
	while (x <= x2) {
		int topL, botL, topR, botR, yT, yB, nr;
		if (top[x] >= bot[x]) { x++; continue; }
		if (prim_3d_full()) { rend_dropped_3d++; return; }
		xa = x; xb = x;
		{	/* grow the strip while the top and bottom edges stay straight (second difference <= 1) */
			long lim = xa + MAXSTRIP - 1;
			if (lim > x2) lim = x2;
			if (xb < lim && top[xb + 1] < bot[xb + 1]) {
				int t0 = top[xa], b0 = bot[xa], t1 = top[xa + 1], b1 = bot[xa + 1];
				xb++;
				while (xb < lim) {
					int t2 = top[xb + 1], b2 = bot[xb + 1], d;
					if (t2 >= b2) break;
					d = t2 - 2 * t1 + t0; if ((unsigned)(d + 1) > 2u) break;
					d = b2 - 2 * b1 + b0; if ((unsigned)(d + 1) > 2u) break;
					xb++; t0 = t1; t1 = t2; b0 = b1; b1 = b2;
				}
			}
		}
		if (xb - xa >= 2) xb = strip_fit(top, bot, x2, xa, xb);
		xr = xb + 1; PROF_COUNT(pc_pstrips, 1);
		topL = top[xa]; botL = bot[xa];
		if (xb + 1 <= x2 && top[xb + 1] < bot[xb + 1]) { topR = top[xb + 1]; botR = bot[xb + 1]; }
		else if (xb > xa) { topR = 2 * top[xb] - top[xb - 1]; botR = 2 * bot[xb] - bot[xb - 1]; }
		else { topR = topL; botR = botL; }
		if (topR < 0) topR = 0;
		if (botR > ydimen) botR = ydimen;
		if (botR < topR) botR = topR;

		yT = max(topL, topR); yB = min(botL, botR);
		s.xa = xa; s.xr = xr; s.sxa = SCR_X3D(xa); s.sxr = SCR_X3D(xr);
		s.prv = (px == xa) ? prv : NULL; s.pn = pn; s.ci = 0;
		if (pm_mode != PM_SLOPE) { plane_colterms(xa, &s.cal, &s.cbl); plane_colterms(xr, &s.car, &s.cbr); }
		plane_row(&s, &cur[0][0], &cur[0][1], topL, topR);
		nr = 1;
		if (yT < yB) {
			/* band cuts strictly inside (yT, yB), ascending; the slanted top/bottom edges
			   are kept intact by only cutting the interior band */
			int k = hint;
			while (k > 0 && plane_cuts[k - 1] > yT) k--;
			while (k < 2 * NBANDS && plane_cuts[k] <= yT) k++;
			hint = k;
			for (; k < 2 * NBANDS && plane_cuts[k] < yB; k++) {
				plane_row(&s, &cur[nr][0], &cur[nr][1], plane_cuts[k], plane_cuts[k]);
				plane_emit(&ref, have, clut, &cur[nr - 1][0], trans);
				nr++;
			}
		}
		plane_row(&s, &cur[nr][0], &cur[nr][1], botL, botR);
		plane_emit(&ref, have, clut, &cur[nr - 1][0], trans);
		{ QV (*t)[2] = prv; prv = cur; cur = t; }
		pn = nr + 1; px = xr;
		x = xb + 1;
	}
}

/* ---- ceilscan / florscan (setup copied from the original) -------------- */

static void planesetup_flat(sectortype *sec, int isfloor)
{
	long i, j, ox, oy;
	if ((globalorientation&64) == 0)
	{
		globalx1 = singlobalang; globalx2 = singlobalang;
		globaly1 = cosglobalang; globaly2 = cosglobalang;
		globalxpanning = (globalposx<<20);
		globalypanning = -(globalposy<<20);
	}
	else
	{
		j = sec->wallptr;
		ox = wall[wall[j].point2].x - wall[j].x;
		oy = wall[wall[j].point2].y - wall[j].y;
		i = nsqrtasm(ox*ox+oy*oy); if (i == 0) i = 1024; else i = 1048576/i;
		globalx1 = mulscale10(dmulscale10(ox,singlobalang,-oy,cosglobalang),i);
		globaly1 = mulscale10(dmulscale10(ox,cosglobalang,oy,singlobalang),i);
		globalx2 = -globalx1;
		globaly2 = -globaly1;

		ox = ((wall[j].x-globalposx)<<6); oy = ((wall[j].y-globalposy)<<6);
		i = dmulscale14(oy,cosglobalang,-ox,singlobalang);
		j = dmulscale14(ox,cosglobalang,oy,singlobalang);
		ox = i; oy = j;
		globalxpanning = globalx1*ox - globaly1*oy;
		globalypanning = globaly2*ox + globalx2*oy;
	}
	globalx2 = mulscale16(globalx2,viewingrangerecip);
	globaly1 = mulscale16(globaly1,viewingrangerecip);
	globalxshift = (8-(picsiz[globalpicnum]&15));
	globalyshift = (8-(picsiz[globalpicnum]>>4));
	if (globalorientation&8) { globalxshift++; globalyshift++; }

	if ((globalorientation&0x4) > 0)
	{
		i = globalxpanning; globalxpanning = globalypanning; globalypanning = i;
		i = globalx2; globalx2 = -globaly1; globaly1 = -i;
		i = globalx1; globalx1 = globaly2; globaly2 = i;
	}
	if ((globalorientation&0x10) > 0) globalx1 = -globalx1, globaly1 = -globaly1, globalxpanning = -globalxpanning;
	if ((globalorientation&0x20) > 0) globalx2 = -globalx2, globaly2 = -globaly2, globalypanning = -globalypanning;
	globalx1 <<= globalxshift; globaly1 <<= globalxshift;
	globalx2 <<= globalyshift;  globaly2 <<= globalyshift;
	globalxpanning <<= globalxshift; globalypanning <<= globalyshift;
	if (isfloor) {
		globalxpanning += (((long)sec->floorxpanning)<<24);
		globalypanning += (((long)sec->floorypanning)<<24);
	} else {
		globalxpanning += (((long)sec->ceilingxpanning)<<24);
		globalypanning += (((long)sec->ceilingypanning)<<24);
	}
	globaly1 = (-globalx1-globaly1)*halfxdimen;
	globalx2 = (globalx2-globaly2)*halfxdimen;

	globalx1 = mulscale16(globalx1,globalzd);
	globalx2 = mulscale16(globalx2,globalzd);
	globaly1 = mulscale16(globaly1,globalzd);
	globaly2 = mulscale16(globaly2,globalzd);
	globvis = klabs(mulscale10(globvis,globalzd));
	pm_mode = PM_FLAT;
	pm_xbits = picsiz[globalpicnum]&15;
	pm_ybits = picsiz[globalpicnum]>>4;
}

void ceilscan(long x1, long x2, long sectnum)
{
	long x;
	sectortype *sec;
	static short top[MAXXDIM], bot[MAXXDIM];

	sec = &sector[sectnum];
	globalzd = sec->ceilingz-globalposz;
	if (globalzd > 0) return;
	globalpicnum = sec->ceilingpicnum;
	if ((unsigned)globalpicnum >= (unsigned)MAXTILES) globalpicnum = 0;
	setgotpic(globalpicnum);
	if ((tilesizx[globalpicnum] <= 0) || (tilesizy[globalpicnum] <= 0)) return;
	if (picanm[globalpicnum]&192) globalpicnum += animateoffs((short)globalpicnum,(short)sectnum);

	globalshade = (long)sec->ceilingshade;
	globvis = globalcisibility;
	if (sec->visibility != 0) globvis = mulscale4(globvis,(long)((unsigned char)(sec->visibility+16)));
	globalorientation = (long)sec->ceilingstat;
	globalpal = sec->ceilingpal;
	planesetup_flat(sec, 0);

	for (x = x1; x <= x2; x++) {
		int up = uplc[x], dm = dmost[x];
		int t = umost[x], b = min(up, dm);
		if (t < 0) t = 0;
		if (b > ydimen) b = ydimen;
		if (t < b) {   /* PS1: ceiling's bottom edge runs down into the wall rows drawn after it (see EDGE_EXT); stay above the horizon */
			/* every term below is >= b, so the original min-chain followed by "if (e > b)" is just this min */
			int e = up + EDGE_EXT, h = max(b, globalhoriz);
			if (e > dm) e = dm;
			if (e > h) e = h;
			if (e > ydimen) e = ydimen;
			b = e;
		}
		top[x] = t; bot[x] = b;
	}
	{ PROF_BEGIN(t); plane_spans(x1, x2, top, bot, (globalorientation & 0x180) >= 256); PROF_END(prof_plane, t); PROF_COUNT(prof_nplane, 1); }
}

void florscan(long x1, long x2, long sectnum)
{
	long x;
	sectortype *sec;
	static short top[MAXXDIM], bot[MAXXDIM];

	sec = &sector[sectnum];
	globalzd = globalposz-sec->floorz;
	if (globalzd > 0) return;
	globalpicnum = sec->floorpicnum;
	if ((unsigned)globalpicnum >= (unsigned)MAXTILES) globalpicnum = 0;
	setgotpic(globalpicnum);
	if ((tilesizx[globalpicnum] <= 0) || (tilesizy[globalpicnum] <= 0)) return;
	if (picanm[globalpicnum]&192) globalpicnum += animateoffs((short)globalpicnum,(short)sectnum);

	globalshade = (long)sec->floorshade;
	globvis = globalcisibility;
	if (sec->visibility != 0) globvis = mulscale4(globvis,(long)((unsigned char)(sec->visibility+16)));
	globalorientation = (long)sec->floorstat;
	globalpal = sec->floorpal;
	planesetup_flat(sec, 1);

	for (x = x1; x <= x2; x++) {
		int dp = dplc[x], um = umost[x];
		int t = max(dp, um), b = dmost[x];
		if (t < 0) t = 0;
		if (b > ydimen) b = ydimen;
		if (t < b) {   /* PS1: floor's top edge runs up into the wall rows drawn after it (see EDGE_EXT); stay below the horizon */
			/* every term below is <= t, so the original max-chain followed by "if (e < t)" is just this max */
			int e = dp - EDGE_EXT, h = min(t, globalhoriz + 1);
			if (e < um) e = um;
			if (e < h) e = h;
			if (e < 0) e = 0;
			t = e;
		}
		top[x] = t; bot[x] = b;
	}
	{ PROF_BEGIN(t); plane_spans(x1, x2, top, bot, (globalorientation & 0x180) >= 256); PROF_END(prof_plane, t); PROF_COUNT(prof_nplane, 1); }
}

/* floor sprites: drawsprite already computed uwall/dwall and the mapping globals */
static void ceilspritescan(long x1, long x2)
{
	long x;
	static short top[MAXXDIM], bot[MAXXDIM];
	for (x = x1; x <= x2; x++) {
		int t = uwall[x], b = dwall[x];
		if (t < 0) t = 0;
		if (b > ydimen) b = ydimen;
		top[x] = t; bot[x] = b;
	}
	pm_mode = PM_FLOORSPRITE;
	pm_xbits = picsiz[globalpicnum]&15;
	pm_ybits = picsiz[globalpicnum]>>4;
	plane_spans(x1, x2, top, bot, (globalorientation & 2) != 0);
}

/* sloped floors/ceilings */
void grouscan(long dax1, long dax2, long sectnum, char dastat)
{
	long i, j, l, x, y, dx, dy, wx, wy, daz;
	long daslope, dasqr;
	walltype *wal;
	sectortype *sec;
	static short top[MAXXDIM], bot[MAXXDIM];

	sec = &sector[sectnum];

	if (dastat == 0)
	{
		if (globalposz <= getceilzofslope(sectnum,globalposx,globalposy))
			return;  //Back-face culling
		globalorientation = sec->ceilingstat;
		globalpicnum = sec->ceilingpicnum;
		globalshade = sec->ceilingshade;
		globalpal = sec->ceilingpal;
		daslope = sec->ceilingheinum;
		daz = sec->ceilingz;
	}
	else
	{
		if (globalposz >= getflorzofslope(sectnum,globalposx,globalposy))
			return;  //Back-face culling
		globalorientation = sec->floorstat;
		globalpicnum = sec->floorpicnum;
		globalshade = sec->floorshade;
		globalpal = sec->floorpal;
		daslope = sec->floorheinum;
		daz = sec->floorz;
	}

	if ((picanm[globalpicnum]&192) != 0) globalpicnum += animateoffs(globalpicnum,sectnum);
	setgotpic(globalpicnum);
	if ((tilesizx[globalpicnum] <= 0) || (tilesizy[globalpicnum] <= 0)) return;

	wal = &wall[sec->wallptr];
	wx = wall[wal->point2].x - wal->x;
	wy = wall[wal->point2].y - wal->y;
	dasqr = krecipasm(nsqrtasm(wx*wx+wy*wy));
	i = mulscale21(daslope,dasqr);
	wx *= i; wy *= i;

	globalx = -mulscale19(singlobalang,xdimenrecip);
	globaly = mulscale19(cosglobalang,xdimenrecip);
	globalx1 = (globalposx<<8);
	globaly1 = -(globalposy<<8);
	i = (dax1-halfxdimen)*xdimenrecip;
	globalx2 = mulscale16(cosglobalang<<4,viewingrangerecip) - mulscale27(singlobalang,i);
	globaly2 = mulscale16(singlobalang<<4,viewingrangerecip) + mulscale27(cosglobalang,i);
	globalzd = (xdimscale<<9);
	globalzx = -dmulscale17(wx,globaly2,-wy,globalx2) + mulscale10(1-globalhoriz,globalzd);
	globalz = -dmulscale25(wx,globaly,-wy,globalx);

	if (globalorientation&64)  //Relative alignment
	{
		dx = mulscale14(wall[wal->point2].x-wal->x,dasqr);
		dy = mulscale14(wall[wal->point2].y-wal->y,dasqr);

		i = nsqrtasm(daslope*daslope+16777216);

		x = globalx; y = globaly;
		globalx = dmulscale16(x,dx,y,dy);
		globaly = mulscale12(dmulscale16(-y,dx,x,dy),i);

		x = ((wal->x-globalposx)<<8); y = ((wal->y-globalposy)<<8);
		globalx1 = dmulscale16(-x,dx,-y,dy);
		globaly1 = mulscale12(dmulscale16(-y,dx,x,dy),i);

		x = globalx2; y = globaly2;
		globalx2 = dmulscale16(x,dx,y,dy);
		globaly2 = mulscale12(dmulscale16(-y,dx,x,dy),i);
	}
	if (globalorientation&0x4)
	{
		i = globalx; globalx = -globaly; globaly = -i;
		i = globalx1; globalx1 = globaly1; globaly1 = i;
		i = globalx2; globalx2 = -globaly2; globaly2 = -i;
	}
	if (globalorientation&0x10) { globalx1 = -globalx1, globalx2 = -globalx2, globalx = -globalx; }
	if (globalorientation&0x20) { globaly1 = -globaly1, globaly2 = -globaly2, globaly = -globaly; }

	daz = dmulscale9(wx,globalposy-wal->y,-wy,globalposx-wal->x) + ((daz-globalposz)<<8);
	globalx2 = mulscale20(globalx2,daz); globalx = mulscale28(globalx,daz);
	globaly2 = mulscale20(globaly2,-daz); globaly = mulscale28(globaly,-daz);

	i = 8-(picsiz[globalpicnum]&15); j = 8-(picsiz[globalpicnum]>>4);
	if (globalorientation&8) { i++; j++; }
	globalx1 <<= (i+12); globalx2 <<= i; globalx <<= i;
	globaly1 <<= (j+12); globaly2 <<= j; globaly <<= j;

	if (dastat == 0)
	{
		globalx1 += (((long)sec->ceilingxpanning)<<24);
		globaly1 += (((long)sec->ceilingypanning)<<24);
	}
	else
	{
		globalx1 += (((long)sec->floorxpanning)<<24);
		globaly1 += (((long)sec->floorypanning)<<24);
	}

	globvis = globalvisibility;
	if (sec->visibility != 0) globvis = mulscale4(globvis,(long)((unsigned char)(sec->visibility+16)));
	globvis = mulscale13(globvis,daz);
	globvis = mulscale16(globvis,xdimscale);

	pm_mode = PM_SLOPE;
	pm_dax1 = dax1;
	pm_xbits = picsiz[globalpicnum]&15;
	pm_ybits = picsiz[globalpicnum]>>4;
	(void)l;

	if (dastat == 0) {
		for (x = dax1; x <= dax2; x++) {
			int up = uplc[x], dm = dmost[x];
			int t = umost[x], b = min(dm, up);
			if (t < 0) t = 0;
			if (b > ydimen) b = ydimen;
			if (t < b) {   /* PS1: run past the wall boundary into the free rows (see EDGE_EXT); every term is >= b */
				int e = up + EDGE_EXT;
				if (e > dm) e = dm;
				if (e > ydimen) e = ydimen;
				b = e;
			}
			top[x] = t; bot[x] = b;
		}
	} else {
		for (x = dax1; x <= dax2; x++) {
			int dp = dplc[x], um = umost[x];
			int t = max(um, dp), b = dmost[x];
			if (t < 0) t = 0;
			if (b > ydimen) b = ydimen;
			if (t < b) {   /* PS1: run past the wall boundary into the free rows (see EDGE_EXT); every term is <= t */
				int e = dp - EDGE_EXT;
				if (e < um) e = um;
				if (e < 0) e = 0;
				t = e;
			}
			top[x] = t; bot[x] = b;
		}
	}
	plane_spans(dax1, dax2, top, bot, 0);
}

/* ---- 2D: rotatesprite --------------------------------------------------- */

/* PS1: mulscale16 without the 64-bit multiply when a is a whole number (HUD coordinates and zooms are): same low word */
static inline long mulscale16_whole(long a, long b)
{
	if (!(a & 0xFFFF)) return (long)((unsigned long)(a >> 16) * (unsigned long)b);
	return mulscale16(a, b);
}

/* PS1: scale(a, b, 320), which is a itself for b == 320 (full-width view): no 64-bit multiply and divide */
static inline long scale_320(long a, long b) { return b == 320 ? a : scale(a, b, 320); }

static void set_cliprect(long cx1, long cy1, long cx2, long cy2)
{
	DR_AREA *p = prim_alloc(sizeof(DR_AREA));
	if (!p) return;
	if (cx1 < 0) cx1 = 0;
	if (cy1 < 0) cy1 = 0;
	if (cx2 >= xdim) cx2 = xdim - 1;
	if (cy2 >= ydim) cy2 = ydim - 1;
	setDrawAreaXY(p, video_drawenv->clip.x + SCR_X(cx1), video_drawenv->clip.y + cy1,
				  video_drawenv->clip.x + SCR_X(cx2 + 1) - 1, video_drawenv->clip.y + cy2);
	prim_link(p);
}

static void dorotatesprite(long sx, long sy, long z, short a, short picnum, signed char dashade, char dapalnum, char dastat, long cx1, long cy1, long cx2, long cy2)
{
	long cosang, sinang, i, x;
	long xsiz, ysiz, xoff, yoff, xv, yv, xv2, yv2;
	long px[4], py[4];
	int bright, trans, clipped;
	u16 clut;

	rend_2d();
	xsiz = tilesizx[picnum]; ysiz = tilesizy[picnum];
	if (dastat&16) { xoff = 0; yoff = 0; }
	else
	{
		xoff = (long)((signed char)((picanm[picnum]>>8)&255))+(xsiz>>1);
		yoff = (long)((signed char)((picanm[picnum]>>16)&255))+(ysiz>>1);
	}

	if (dastat&4) yoff = ysiz-yoff;

	cosang = sintable[(a+512)&2047]; sinang = sintable[a&2047];

	if ((dastat&2) != 0)  //Auto window size scaling
	{
		if ((dastat&8) == 0)
		{
			x = xdimenscale;   //= scale(xdimen,yxaspect,320);
			sx = ((cx1+cx2+2)<<15)+scale_320(sx-(320<<15),scale(xdimen,320,REND_COLS));
			sy = ((cy1+cy2+2)<<15)+mulscale16_whole(sy-(200<<15),x);
		}
		else
		{
			  //If not clipping to startmosts, & auto-scaling on, as a
			  //hard-coded bonus, scale to full screen instead
			x = scale_320(scale(yxaspect,REND_COLS,320),xdim);   /* = scale(xdim,...,320) */
			sx = (xdim<<15)+32768+scale_320(sx-(320<<15),xdim);
			sy = (ydim<<15)+32768+mulscale16_whole(sy-(200<<15),x);
		}
		z = mulscale16_whole(z,x);
	}

	/* PS1: unrotated (nearly every HUD draw) needs none of the rotation multiplies */
	xv = (cosang == 16384) ? z : mulscale14(cosang,z);
	yv = sinang ? mulscale14(sinang,z) : 0;
	if (((dastat&2) != 0) || ((dastat&8) == 0)) //Don't aspect unscaled perms
	{
		long asp = scale(xyaspect,320,REND_COLS);
		xv2 = mulscale16(xv,asp);
		yv2 = yv ? mulscale16(yv,asp) : 0;
	}
	else
	{
		xv2 = xv;
		yv2 = yv;
	}

	if (!yv)   /* PS1: axis-aligned: all cross terms are zero */
	{
		py[0] = py[1] = sy - xv*yoff;
		py[2] = py[3] = py[0] + xv*ysiz;
	}
	else
	{
		py[0] = sy - (yv*xoff + xv*yoff);
		py[1] = py[0] + yv*xsiz;
		py[3] = py[0] + xv*ysiz;
		py[2] = py[1]+py[3]-py[0];
	}
	i = (cy1<<16); if ((py[0]<i) && (py[1]<i) && (py[2]<i) && (py[3]<i)) return;
	i = (cy2<<16); if ((py[0]>i) && (py[1]>i) && (py[2]>i) && (py[3]>i)) return;

	if (!yv)
	{
		px[0] = px[3] = sx - xv2*xoff;
		px[1] = px[2] = px[0] + xv2*xsiz;
	}
	else
	{
		px[0] = sx - (xv2*xoff - yv2*yoff);
		px[1] = px[0] + xv2*xsiz;
		px[3] = px[0] - yv2*ysiz;
		px[2] = px[1]+px[3]-px[0];
	}
	i = (cx1<<16); if ((px[0]<i) && (px[1]<i) && (px[2]<i) && (px[3]<i)) return;
	i = (cx2<<16); if ((px[0]>i) && (px[1]>i) && (px[2]>i) && (px[3]>i)) return;

	clipped = (cx1 > 0 || cy1 > 0 || cx2 < xdim - 1 || cy2 < ydim - 1);
	if (clipped) set_cliprect(cx1, cy1, cx2, cy2);

	bright = shadebright[getpalookup(0, dashade)];
	trans = (dastat & 1) != 0;
	clut = clut_get(dapalnum, 0);
	rend_in_2d = 1;
	rend_sync_loads = !rend_2d_async_mode;
	{
		TexRef ref;
		QV q[4];
		int k;
		if (rend_sync_loads) { if (!tex_lookup_sync(picnum, 0, &ref)) { rend_in_2d = 0; rend_sync_loads = 0; if (clipped) set_cliprect(0, 0, xdim - 1, ydim - 1); return; } }
		else if (!tex_resident(picnum, 1) || !tex_lookup(picnum, 0, &ref)) { rend_2d_skips++; rend_in_2d = 0; if (clipped) set_cliprect(0, 0, xdim - 1, ydim - 1); return; }   /* a partial miss skips the whole tile this frame */
		int ufar = xsiz, vfar = ysiz;
		/* PS1: far corners sit on the exclusive edge xsiz/ysiz so a 1:1 glyph samples every texel (the GPU
		   reads texel floor(u) at a pixel's left/top edge); -1 only if the 8-bit window cannot hold it */
		if (ref.npieces == 1) {
			int hw = xsiz >> ref.shift, hh = ysiz >> ref.shift;
			if (ref.w == ref.bw ? hw > 255 : ref.u + hw > 255) ufar--;
			if (ref.h == ref.bh ? hh > 255 : ref.v + hh > 255) vfar--;
		}
		/* corners: 0 TL, 1 TR, 3 BL, 2 BR of the whole tile */
		for (k = 0; k < 4; k++) {
			int c = (k == 0) ? 0 : (k == 1) ? 1 : (k == 2) ? 3 : 2;
			q[k].x = SCR_X(px[c] >> 16); q[k].y = py[c] >> 16;
			q[k].u = (k == 0 || k == 2) ? 0 : ufar;
			q[k].v = (k < 2) ? 0 : vfar;
			if (dastat & 4) q[k].v = (k < 2) ? ysiz - 1 : 0;   /* y-flipped: top row first (texel floor(v) samples) */
			q[k].c = bright;
		}
		emit_quad(&ref, clut, q, trans, 0, 0);
	}
	rend_in_2d = 0;
	rend_sync_loads = 0;
	if (clipped) set_cliprect(0, 0, xdim - 1, ydim - 1);
}

/* ---- misc 2D ----------------------------------------------------------- */

/* PS1: flat palette-colour rectangle (inclusive corners); also draws the loading screen progress bar */
void rend_fillrect(long x1, long y1, long x2, long y2, long dacol)
{
	TILE *t;
	long sx1 = SCR_X(x1), sx2 = SCR_X(x2 + 1);
	if (sx2 <= sx1) return;
	rend_2d();
	t = prim_alloc(sizeof(TILE));
	if (!t) return;
	setTile(t);
	setRGB0(t, palette[dacol*3] << 2, palette[dacol*3+1] << 2, palette[dacol*3+2] << 2);
	setXY0(t, sx1, y1);
	setWH(t, sx2 - sx1, y2 - y1 + 1);
	prim_link(t);
}

void clearview(long dacol)
{
	rend_fillrect(windowx1, windowy1, windowx2, windowy2, dacol);
}

void clearallviews(long dacol)
{
	rend_fillrect(0, 0, xdim - 1, ydim - 1, dacol);
}

/* Lines are clipped to the 3D window here: the GPU drops primitives whose vertices are more than 1023
   (x) / 511 (y) apart, and the overhead map has many lines that start far off-screen. */
void drawline256(long x1, long y1, long x2, long y2, char col)
{
	LINE_F2 *l;
	long long dx = x2 - x1, dy = y2 - y1, t0 = 0, t1 = 65536;
	long long lim[4], d[4];
	int i;

	lim[0] = x1 - ((long long)windowx1 << 12);         d[0] = -dx;   /* x >= left */
	lim[1] = ((long long)(windowx2 + 1) << 12) - 1 - x1; d[1] = dx;    /* x <= right */
	lim[2] = y1 - ((long long)windowy1 << 12);         d[2] = -dy;   /* y >= top */
	lim[3] = ((long long)(windowy2 + 1) << 12) - 1 - y1; d[3] = dy;    /* y <= bottom */
	for (i = 0; i < 4; i++) {
		if (d[i] == 0) { if (lim[i] < 0) return; continue; }
		{
			long long t = (lim[i] << 16) / d[i];
			if (d[i] < 0) { if (t > t0) t0 = t; }      /* entering the half-plane */
			else { if (t < t1) t1 = t; }               /* leaving it */
		}
	}
	if (t0 >= t1) return;
	{
		long nx1 = x1 + (long)((dx * t0) >> 16), ny1 = y1 + (long)((dy * t0) >> 16);
		long nx2 = x1 + (long)((dx * t1) >> 16), ny2 = y1 + (long)((dy * t1) >> 16);
		x1 = nx1; y1 = ny1; x2 = nx2; y2 = ny2;
	}
	rend_2d();
	l = prim_alloc(sizeof(LINE_F2));
	if (!l) return;
	setLineF2(l);
	setRGB0(l, palette[col*3] << 2, palette[col*3+1] << 2, palette[col*3+2] << 2);
	setXY2(l, SCR_X(x1 >> 12), y1 >> 12, SCR_X(x2 >> 12), y2 >> 12);
	prim_link(l);
}

void printext256(long xpos, long ypos, short col, short backcol, char *name, char fontsize)
{
	/* debug text: not rendered on PS1 (HUD text uses tile fonts) */
	(void)xpos; (void)ypos; (void)col; (void)backcol; (void)name; (void)fontsize;
}

void drawmapview(long dax, long day, long zoome, short daang)
{
	(void)dax; (void)day; (void)zoome; (void)daang;
}

void rotatesprite(long sx, long sy, long z, short a, short picnum, signed char dashade, char dapalnum, char dastat, long cx1, long cy1, long cx2, long cy2)
{
	if ((cx1 > cx2) || (cy1 > cy2)) return;
	if (z <= 16) return;
	if (picanm[picnum]&192) picnum += animateoffs(picnum,(short)0xc000);
	if ((tilesizx[picnum] <= 0) || (tilesizy[picnum] <= 0)) return;
	dorotatesprite(sx,sy,z,a,picnum,dashade,dapalnum,dastat,cx1,cy1,cx2,cy2);
}

void completemirror(void)
{
	/* mirrors are not supported on the GPU path (rend_mirrors_supported == 0): the mirror wall keeps its texture */
}
