#include <psxapi.h>
#include <psxpad.h>
#include "psx.h"

static u8 padbuf[2][34];
PadState pad;

/* PS1: a button pressed and released between two pad_poll() calls was lost (a blocking CD read in a menu takes 10+
   vsyncs: a 150 ms tap fits inside it), and so was one that a poll saw but that was released again before the menu
   looked at the key state.  The vblank handler records the press edges (a toggle bit per button, so one 16-bit load
   reads them without masking interrupts) and pad_poll() reports every press as held until one complete frame has
   been drawn with it down.  pad.raw is the unstretched state (auto-repeat uses it). */
extern int video_framecount;
static volatile u16 irq_toggle;
static u16 irq_last, seen_toggle, hold_mask;
static int press_frame[16];

static u16 pad_raw(void)
{
	const PADTYPE *p = (const PADTYPE *)padbuf[0];
	return (p->stat == 0 && p->len != 0 && p->type != PAD_ID_NONE) ? (u16)~p->btn : 0;
}

void pad_latch(void)   /* vblank handler (video.c) */
{
	u16 btn = pad_raw();
	irq_toggle ^= btn & ~irq_last;
	irq_last = btn;
}

void pad_init(void)
{
	memset(padbuf, 0xff, sizeof(padbuf));
	InitPAD(padbuf[0], 34, padbuf[1], 34);
	StartPAD();
	ChangeClearPAD(0);
	memset(&pad, 0, sizeof(pad));
}

static s8 axis(u8 v)
{
	int a = (int)v - 128;
	if (a > -16 && a < 16) return 0; /* deadzone */
	if (a > 127) a = 127;
	return (s8)a;
}

void pad_poll(void)
{
	PADTYPE *p = (PADTYPE *)padbuf[0];
	u16 old = pad.btn;
	u16 raw = pad_raw(), t = irq_toggle, edges;
	int i, fc = video_framecount;
	pad.analog = 0;
	pad.lx = pad.ly = pad.rx = pad.ry = 0;
	if (p->stat == 0 && p->len != 0 && p->type != PAD_ID_NONE) {
		if (p->type == PAD_ID_ANALOG || p->type == PAD_ID_ANALOG_STICK) {
			pad.analog = 1;
			pad.lx = axis(p->ls_x); pad.ly = axis(p->ls_y);
			pad.rx = axis(p->rs_x); pad.ry = axis(p->rs_y);
		}
	}
	edges = (raw | (t ^ seen_toggle)) & ~old;   /* new presses, including the ones that came and went since the last poll */
	seen_toggle = t;
	if (edges | hold_mask) {
		hold_mask |= edges;
		for (i = 0; i < 16; i++) {
			if (edges & (1 << i)) press_frame[i] = fc;
			else if ((hold_mask & (1 << i)) && fc - press_frame[i] >= 2) hold_mask &= ~(1 << i);
		}
	}
	pad.raw = raw;
	pad.btn = raw | hold_mask;
	pad.pressed = pad.btn & ~old;
	pad.released = old & ~pad.btn;
}
