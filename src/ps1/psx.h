/* PS1 platform layer for the Duke Nukem 3D port (PSn00bSDK). */
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <psxgpu.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef int8_t s8;
typedef int16_t s16;
typedef int32_t s32;

#define SCREEN_W 320   /* logical width: what the game and the engine think the screen is (xdim) */
#define SCREEN_H 240
#define FB_W 256       /* PS1: physical frame buffer / display width (256-pixel GPU mode; render.c scales x by FB_W/SCREEN_W) */

/* ---- video.c: display, double buffering, primitive list ---- */
void video_init(void);
extern u8 *prim_cur;                /* next free byte in this frame's primitive buffer */
extern u8 *prim_end;
extern u32 *prim_tail;              /* last linked primitive (list is drawn in call order) */
extern int video_dropped_prims;
static inline void *prim_alloc(int bytes)   /* NULL if the frame's primitive buffer is full */
{
	u8 *p = prim_cur;
	bytes = (bytes + 3) & ~3;
	if (p + bytes > prim_end) { video_dropped_prims++; return NULL; }
	prim_cur = p + bytes;
	return p;
}
static inline void prim_chain(void *prim)   /* link a primitive whose tag word is already complete (addr = 0xffffff) */
{
	u32 a = (u32)prim;
	u8 *t = (u8 *)prim_tail;                                   /* PS1: loaded once (the stores below could alias prim_tail, so it was reloaded for each) */
	*(u16 __attribute__((may_alias)) *)t = a;                  /* tail->addr: low 24 bits of the tag word, no read-modify-write */
	t[2] = a >> 16;
	prim_tail = (u32 *)prim;
}
static inline void prim_link(void *prim)    /* append to this frame's draw list */
{
	((P_TAG *)prim)->addr = 0xffffff;
	prim_chain(prim);
}
void video_flip(void);              /* submit list, swap buffers (waits for GPU + vsync) */
void video_wait_gpu(void);          /* wait until the GPU queue is empty */
void video_represent(int on, int abr, int r, int g, int b);  /* draw the last presented list again with a tint overlay (see video.c) */
void *video_scratch_begin(int bytes);  /* borrow the top `bytes` of a primitive buffer as scratch RAM (NULL: not possible now); prim_end drops below it */
void video_scratch_end(void);           /* give it back (primitive buffers are full size again) */
void video_mark_overlay(void);      /* call right before appending the frame's tint overlay (see video_represent) */
int video_frame(void);              /* frames flipped so far */
int video_list_bytes(void);         /* bytes used in the current list (stats) */
extern DRAWENV *video_drawenv;      /* current draw environment (for clip rect) */
int video_vsync_count(void);        /* vblanks since boot */

/* ---- pak.c: DUKE.DAT access on CD ---- */
typedef struct {
	char name[16];
	u32 sector;   /* relative to DUKE.DAT start, 2048-byte units */
	u32 size;     /* bytes */
	u32 aux;
} PakEntry;

int pak_init(void);
const PakEntry *pak_find(const char *name);
int pak_read(u32 sector, int nsectors, void *dst);           /* synchronous, dst must hold nsectors*2048 */
/* Asynchronous read; done(ok) runs in IRQ context: ok = 1 data valid, 0 = CD error or timeout (the read has been
   cancelled and the drive is free again).  Returns 0 if the drive is busy or the read could not be started
   (done is not called then). */
int pak_read_async(u32 sector, int nsectors, void *dst, void (*done)(int ok));
/* PS1: optional main-thread progress hook (loading screen): called by the synchronous pak_read() after each
   successful read with the number of bytes read.  NULL when unused. */
extern void (*pak_progress)(unsigned long bytes);
int pak_busy(void);
void pak_tick(void);                /* vblank IRQ: async read timeout watchdog */
int pak_read_bytes(const PakEntry *e, u32 offset, void *dst, u32 len); /* synchronous, arbitrary byte ranges via bounce */
/* PS1: stream mode (pak.c): while on, a synchronous pak_read() leaves the drive reading instead of pausing it, and the
   sectors that go on arriving are kept in a small ring for the next request (see the long comment in pak.c).  The
   loading screen turns it on (loadscreen_begin / each loadscreen_stage) and off (loadscreen_end); memcard access
   turns it off first.  pak_stream_end() pauses the drive; whoever commands it next waits for the pause.  Main thread only. */
void pak_stream_begin(void);
void pak_stream_end(void);
void pak_stream_lock(int on);       /* 1 = end the stream mode and refuse pak_stream_begin() until 0 (memory card file open: CD interrupts disturb card transfers) */
#ifdef PS1_PROF
void pak_log_report(void);          /* print and clear the sync read log since the last report (loadscreen stages) */
#endif

/* ---- spu_music.c: silence the sequencer without losing its position (memory card access) ---- */
void music_hold(void);
void music_resume(void);

/* ---- pad.c ---- */
typedef struct {
	u16 btn;        /* PAD_* bits, 1 = pressed (a press stays set until one complete frame has seen it: pad.c) */
	u16 pressed;    /* newly pressed this poll */
	u16 released;
	u16 raw;        /* the buttons as the controller reports them right now */
	u8 analog;      /* 1 = analog sticks valid */
	s8 lx, ly, rx, ry; /* -128..127, 0 = centred, deadzone applied */
} PadState;
void pad_init(void);
void pad_poll(void);
void pad_latch(void);   /* vblank handler: records press edges between polls */
extern PadState pad;

/* ---- timer ---- */
extern volatile long totalclock;    /* 120 Hz tick counter (Build TICRATE) */

/* ---- misc ---- */
void fatal(const char *fmt, ...) __attribute__((noreturn));
#ifdef PS1_PROF
/* PS1: console output is slow in the emulator (~2 vsyncs per PROF line): the time spent in dbg() is kept apart so that the
   frame profiler (game.c) can leave it out of the frame times */
extern unsigned prof_dbg_ticks;
#define dbg(...) do { unsigned _t0 = TIMER_VALUE(1) & 0xffff; printf(__VA_ARGS__); prof_dbg_ticks += ((TIMER_VALUE(1) & 0xffff) - _t0) & 0xffff; } while (0)
#else
#define dbg printf
#endif

/* ---- profiling (hblank counter, ~63.5us per tick NTSC) ---- */
#include <hwregs_c.h>
static inline void prof_init(void) { TIMER_CTRL(1) = 0x0100; }
static inline unsigned prof_now(void) { return TIMER_VALUE(1) & 0xffff; }
#define PROF_MS(dt) (((dt) & 0xffff) * 635 / 10000)
