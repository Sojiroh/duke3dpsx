/* VRAM texture cache with CD streaming for Build tiles. */
#pragma once
#include "psx.h"

typedef struct {
	u16 tpage;      /* 8-bit CLUT page, abr 0 */
	u8 u, v;        /* texel offset of the piece inside the page */
	u16 w, h;       /* piece size in texels */
	u16 bw, bh;     /* allocated block size (pow2 >= 8); wrap window covers bw x bh */
	u32 twin;       /* texture window command word (0xE2......) for wrapping within the block */
	u16 xoff, yoff; /* piece origin within the tile (multi-piece tiles) */
	u16 picnum;     /* tile number */
	u16 tw, th;     /* whole tile size */
	u8 npieces;
	u8 shift;       /* resolution shift: 0 = full, 1 = half-res copy, 2 = quarter-res placeholder (tex_lookup of a streaming tile): scale u,v by 1/(1<<shift) */
} TexRef;

void tex_init(void);
void *tex_staging(void);                              /* 64 KB CD staging buffer (free to borrow before tex_init) */
int tex_lookup(int picnum, int piece, TexRef *out);   /* 1 = resident (marks LRU) or a placeholder is returned (shift 2; the real load is queued); 0 = not (queues a load) */
int tex_npieces(int picnum);
int tex_resident(int picnum, int request);           /* 1 = all pieces resident (no LRU touch); request=1 queues a load when missing */
void tex_keep(int picnum, int always);               /* missing: queued with sprite priority. While the call is repeated the tile counts as used every frame, but not as working set. Ignored under pressure unless always */
int tex_pressure(void);                              /* 1 = a request recently found room only at the working set's expense */
int tex_lookup_sync(int picnum, int piece, TexRef *out);  /* like tex_lookup but loads synchronously on a miss */
void tex_preload(int picnum);
void tex_preload_range(int first, int last, int lock);  /* single-piece tiles, batched CD reads, optionally locked resident */                         /* synchronous load of all pieces */
void tex_preload_list(const short *tiles, int n);       /* ordered list: slots are allocated now (resident ones skipped), the CD reads are deferred and issued in disc order */
void tex_preload_flush(void);                           /* read what tex_preload_list() deferred (call after the last list) */
extern void (*tex_preload_progress)(unsigned done, unsigned queued);   /* optional: sectors read / queued so far, after every read of a flush */
u32 tex_sector(int picnum);                             /* CD sector of the tile (preload ordering) */
int tex_vram_pct(void);                                /* % of cache VRAM in use */
void tex_frame(void);                                 /* call once per frame (LRU tick + streaming pump) */
void tex_quiesce(void);                               /* finish the in-flight streaming read, drop the queue (no new CD reads until a 3D frame) */
void tex_flush(void);                                 /* evict everything except locked tiles */
void tex_lock(int picnum, int lock);                  /* keep resident (HUD etc.) */
extern int tex_stat_resident, tex_stat_misses, tex_stat_loads, tex_stat_half, tex_stat_halfspr, tex_stat_upgrades;   /* half = resident half-res wall/floor tiles, halfspr = half-res sprite-class tiles, upgrades = half-res tiles reloaded at full res */
void tex_placeholders_load(const char *map);          /* level start, after tex_flush(): upload the level's quarter-res placeholders (map = "E1L1"); uses the staging buffer */
int tex_active_pct(void);                            /* % of cache VRAM used by the recent working set (half-res decision) */
int tex_evictable_pct(void);                         /* % of the cache VRAM that is free or in unlocked slots unused for ~90 frames (gates read-ahead/prefetch) */
void tex_prefetch_begin(void);                       /* forget the prefetch wish list (the player moved to another sector) */
int tex_prefetch(int picnum);                        /* low-priority load request: 1 = added, 0 = skipped (resident/pending/invalid), -1 = list full */
void tex_prefetch_boot(void);                        /* first walk after a level start: load the nearest wish-list tiles synchronously */
void tex_prefetch_sector(short sectnum);             /* engine.c: collect the tiles of the sectors around sectnum (BFS over portals) and tex_prefetch() them */
#ifdef PS1_PROF
extern int tex_stat_halfloads, tex_stat_oldhalf;     /* debug: half-res loads actually chosen / chosen by the old vram_used rule */
#endif
int tex_buddy_pages(void);                          /* pages in use as wall/floor (buddy) pages */
int tex_vram_used(void);                             /* resident block texels */
