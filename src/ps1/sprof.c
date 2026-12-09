#if defined(PS1_PROF) && !defined(PS1_NOSPROF)
#include "psx.h"
#include "sprof.h"
#include <psxapi.h>
#include <psxetc.h>

/* PS1: sampling profiler on Timer 0.  Every IRQ costs ~2400 emulated cycles in the BIOS exception path + the
   SDK dispatcher (measured: 2 kHz = +15% frame time), so the default rate is low (~260 Hz, ~2%) and the harness can
   raise it for a run: tools/emu.py `profreset [PERIOD]`.  Timer 0 counts the dot clock (bit 8; ~5.37 MHz at 256
   pixels wide) because its 16-bit target cannot reach a low rate on the 33.87 MHz system clock.  Each interrupt
   re-arms the target with a random +-25% jitter around `period` so the sampling cannot lock onto the frame.
   PSn00bSDK dispatches IRQ callbacks from _global_isr (psxetc/interrupts.c), which runs on the SDK's own 4 KB
   ISR stack after the BIOS exception handler has saved the interrupted context in the current thread's TCB:
   the PCB pointer is at 0x108, PCB[0] is the current TCB, TCB+0x88 the saved EPC (r[32] start at +8).  The
   COP0 EPC is not used: another callback that ran earlier in the same _global_isr pass may have made a
   syscall (EnterCriticalSection) and overwritten it.
   Samples go into hist[(pc - text_base) >> 5]; text_base = __text_start, the range ends at __CTOR_LIST__
   (the linker script puts .rodata, which holds no code, between the two).  The 40 KB histogram is paid for by
   smaller primitive buffers in these builds (video.c): 64 B buckets halved it, but then the tiny vblank idle loop
   shared its bucket with a neighbour and a quarter of the idle samples were reported as busy. */
#define SPROF_SHIFT   5
#define SPROF_BUCKETS 20480   /* 640 KB of text/rodata at 32 B per bucket */
#ifndef PS1_SPROF_PERIOD
#define PS1_SPROF_PERIOD 21000   /* dot-clock ticks between samples: ~256 Hz */
#endif

extern char __text_start[], __CTOR_LIST__[];

/* header + histogram: contiguous so the harness can read/zero it with one pointer (layout is read by tools/emu.py
   and tools/sprof.py: u32 magic, text_base, total, other, nbuckets, shift, period, clk, then u16 hist[]) */
struct sprof_data_s {
	u32 magic;       /* 'SPRF' */
	u32 text_base;
	u32 total;
	u32 other;
	u32 nbuckets;
	u32 shift;
	u32 period;
	u32 clk;        /* 1 = Timer 0 counts the dot clock */
	u16 hist[SPROF_BUCKETS];
};
struct sprof_data_s sprof_data;

static u32 sprof_span, sprof_rng = 12345;   /* text range in bytes (<= SPROF_BUCKETS << SPROF_SHIFT) */

static void sprof_isr(void)
{
	u32 p = sprof_data.period, pc;
	sprof_rng = sprof_rng * 1664525u + 1013904223u;
	TIMER_RELOAD(0) = p - (p >> 2) + (((sprof_rng >> 16) * (p >> 1)) >> 16);
	pc = ((volatile u32 *)(*(volatile u32 **)0x80000108)[0])[0x88 / 4];
	u32 off = pc - sprof_data.text_base;
	sprof_data.total++;
	if (off < sprof_span) {
		u16 *h = &sprof_data.hist[off >> SPROF_SHIFT];
		if (*h != 0xffff) (*h)++;
	} else
		sprof_data.other++;
}

void sprof_init(void)
{
	u32 span = (u32)__CTOR_LIST__ - (u32)__text_start;
	if (span > SPROF_BUCKETS << SPROF_SHIFT) span = SPROF_BUCKETS << SPROF_SHIFT;
	sprof_span = span;
	sprof_data.magic = 0x46525053;
	sprof_data.text_base = (u32)__text_start;
	sprof_data.nbuckets = (span + (1 << SPROF_SHIFT) - 1) >> SPROF_SHIFT;
	sprof_data.shift = SPROF_SHIFT;
	sprof_data.period = PS1_SPROF_PERIOD;
	sprof_data.clk = 1;
	InterruptCallback(IRQ_TIMER0, sprof_isr);
	TIMER_CTRL(0) = 0;
	TIMER_VALUE(0) = 0;
	TIMER_RELOAD(0) = PS1_SPROF_PERIOD;
	TIMER_CTRL(0) = 0x0158;   /* dot clock, IRQ on target, repeat, reset counter at target */
}
#endif
