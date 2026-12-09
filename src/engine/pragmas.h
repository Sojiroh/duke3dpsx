// C replacements for Ken Silverman's PRAGMAS.H (Watcom inline assembly).
// 64-bit intermediates map to MIPS mult/mflo/mfhi; divscale/scale use a
// 32-bit division fast path when the shifted numerator fits.
#pragma once
#include <string.h>

#ifndef min
#define min(a,b) (((a)<(b))?(a):(b))
#endif
#ifndef max
#define max(a,b) (((a)>(b))?(a):(b))
#endif

extern long dmval;

static inline long klabs(long a) { return a < 0 ? -a : a; }
static inline long sqr(long a) { return a*a; }

/* PS1: count leading zeros of a NONZERO word.  libgcc's __clzsi2/__clzdi2 are calls (~30 cycles); the GTE has a
   leading-bit counter (LZCS = cop2 data reg 30 in, LZCR = reg 31 out) that counts leading bits equal to the sign
   bit, so x>>1 (sign bit 0) gives clz(x)-1 for every x != 0.  Needs SR.CU2 (set in main()); only used from
   non-interrupt code (LZCS is shared state).  Result for x == 0 is 31, never used. */
#ifdef PS1_NOGTECLZ
#define ps1_clz(x) ((unsigned)__builtin_clz(x))
#else
static inline unsigned ps1_clz(unsigned x)
{
	unsigned r, t = x >> 1;
	__asm__("mtc2 %1,$30\n\tnop\n\tnop\n\tmfc2 %0,$31\n\tnop" : "=r"(r) : "r"(t));
	return r - 1;
}
#endif

/* 64/32 -> 32 unsigned division (u1:u0)/v with u1 < v (Hacker's Delight divlu):
   two hardware divisions instead of libgcc's generic __udivmoddi4. */
static inline unsigned long divlu(unsigned long u1, unsigned long u0, unsigned long v)
{
	const unsigned long b = 65536;
	unsigned long un1, un0, vn1, vn0, q1, q0, un32, un21, un10, rhat;
	int s = ps1_clz(v);
	v <<= s;
	vn1 = v >> 16; vn0 = v & 0xffff;
	un32 = (u1 << s) | ((u0 >> (32 - s)) & (-s >> 31));
	un10 = u0 << s;
	un1 = un10 >> 16; un0 = un10 & 0xffff;
	q1 = un32 / vn1; rhat = un32 - q1*vn1;
	while (q1 >= b || q1*vn0 > b*rhat + un1) { q1--; rhat += vn1; if (rhat >= b) break; }
	un21 = un32*b + un1 - q1*v;
	q0 = un21 / vn1; rhat = un21 - q0*vn1;
	while (q0 >= b || q0*vn0 > b*rhat + un0) { q0--; rhat += vn1; if (rhat >= b) break; }
	return q1*b + q0;
}

/* signed (hi:lo)/d truncating toward zero, quotient assumed to fit in 32 bits.
   PS1: out of line (the callers' fast paths stay small); works on the two words instead of long long. */
static __attribute__((noinline, unused)) long div64_32(long long n, long d)
{
	unsigned long nh = (unsigned long)((unsigned long long)n >> 32), nl = (unsigned long)n, dd = (unsigned long)d, q;
	int neg = 0;
	if ((long)nh < 0) { nl = -nl; nh = ~nh + (nl == 0); neg ^= 1; }
	if (d < 0) { dd = -dd; neg ^= 1; }
	if (nh == 0) q = nl / dd;
	else if (nh >= dd) q = 0x7fffffff;      /* overflow: saturate */
	else q = divlu(nh, nl, dd);
	if (q > 0x7fffffff) q = 0x7fffffff;     /* PS1: the quotient does not fit a signed long: saturate instead of flipping sign */
	return neg ? -(long)q : (long)q;
}

/* PS1: the product of two longs fits the signed 32-bit range (excluding INT_MIN) iff its high word is the sign
   extension of the low word; the high word comes straight from mfhi, no 64-bit compare. */
#define PS1_FITS32(lo, hi) ((hi) == ((lo)>>31) && (lo) != (long)0x80000000)

static inline long scale(long a, long b, long c)
{
	long long p = (long long)a*b;
	long lo = (long)p, hi = (long)(p >> 32);
	if (PS1_FITS32(lo, hi)) return lo / c;
	return div64_32(p, c);
}

static inline long mulscale(long a, long b, long c) { return (long)(((long long)a*b)>>c); }
static inline long dmulscale(long a, long b, long c, long d, long e) { return (long)(((long long)a*b+(long long)c*d)>>e); }

static inline long divscale(long a, long b, long c)
{
	long lim = 0x7fffffff >> c;
	if ((unsigned long)a + (unsigned long)lim <= 2*(unsigned long)lim) return (a<<c) / b;   /* a<<c fits 32 bits */
	return div64_32((long long)a<<c, b);
}

/* scale() for screen-space projection: keeps 30 significant bits; relative error < 2^-12 (|c>>s| >= 4096) */
static __attribute__((noinline, unused)) long scale_approx_slow(long long p, long c)
{
	unsigned long lo = (unsigned long)p, hi = (unsigned long)((unsigned long long)p >> 32), nl = lo, nh = hi;
	unsigned s;
	long cs;
	if ((long)hi < 0) { nl = -lo; nh = ~hi + (lo == 0); }
	s = 34 - (nh ? ps1_clz(nh) : 32 + ps1_clz(nl));     /* 64 - clz64(|p|) - 30 */
	cs = c >> (s & 31);
	if (klabs(cs) < 4096) return div64_32(p, c);
	/* low word of p>>s, s in 2..33 */
	return (s < 32 ? (long)((lo >> s) | (hi << (32 - s))) : s == 32 ? (long)hi : (long)hi >> 1) / cs;
}
static inline long scale_approx(long a, long b, long c)
{
	long long p = (long long)a*b;
	long lo = (long)p, hi = (long)(p >> 32);
	if (PS1_FITS32(lo, hi)) return lo / c;
	return scale_approx_slow(p, c);
}

/* Approximate divscale for ratios known to be small (|a/b| <= 2^10): pre-shifts both operands so a single
   32-bit division suffices; keeps (30-c) numerator bits and >= 12 divisor bits, so the error is below
   2^-12 relative to the divisor/numerator precision (about 2^-12 of 1.0 absolute when c >= 30). */
static __attribute__((noinline, unused)) long divscale_approx_slow(long a, long b, long c)
{
	int s = 32 - ps1_clz((unsigned long)klabs(a)) - (30 - c);
	if (s < 0) s = 0;
	if (klabs(b >> (s & 31)) < 4096) return div64_32((long long)a<<c, b);
	return ((a >> (s & 31)) << c) / (b >> (s & 31));
}
static inline long divscale_approx(long a, long b, long c)
{
	long lim = 0x7fffffff >> c;
	if ((unsigned long)a + (unsigned long)lim <= 2*(unsigned long)lim) return (a<<c) / b;   /* a<<c fits 32 bits */
	return divscale_approx_slow(a, b, c);
}

#define MULSCALE(n) static inline long mulscale##n(long a, long b) { return (long)(((long long)a*b)>>n); }
#define DMULSCALE(n) static inline long dmulscale##n(long a, long b, long c, long d) { return (long)(((long long)a*b+(long long)c*d)>>n); }
#define TMULSCALE(n) static inline long tmulscale##n(long a, long b, long c, long d, long e, long f) { return (long)(((long long)a*b+(long long)c*d+(long long)e*f)>>n); }
#define DIVSCALE(n) static inline long divscale##n(long a, long b) { return divscale(a,b,n); }

MULSCALE(1) MULSCALE(2) MULSCALE(3) MULSCALE(4) MULSCALE(5) MULSCALE(6) MULSCALE(7) MULSCALE(8)
MULSCALE(9) MULSCALE(10) MULSCALE(11) MULSCALE(12) MULSCALE(13) MULSCALE(14) MULSCALE(15) MULSCALE(16)
MULSCALE(17) MULSCALE(18) MULSCALE(19) MULSCALE(20) MULSCALE(21) MULSCALE(22) MULSCALE(23) MULSCALE(24)
MULSCALE(25) MULSCALE(26) MULSCALE(27) MULSCALE(28) MULSCALE(29) MULSCALE(30) MULSCALE(31) MULSCALE(32)
DMULSCALE(1) DMULSCALE(2) DMULSCALE(3) DMULSCALE(4) DMULSCALE(5) DMULSCALE(6) DMULSCALE(7) DMULSCALE(8)
DMULSCALE(9) DMULSCALE(10) DMULSCALE(11) DMULSCALE(12) DMULSCALE(13) DMULSCALE(14) DMULSCALE(15) DMULSCALE(16)
DMULSCALE(17) DMULSCALE(18) DMULSCALE(19) DMULSCALE(20) DMULSCALE(21) DMULSCALE(22) DMULSCALE(23) DMULSCALE(24)
DMULSCALE(25) DMULSCALE(26) DMULSCALE(27) DMULSCALE(28) DMULSCALE(29) DMULSCALE(30) DMULSCALE(31) DMULSCALE(32)
TMULSCALE(1) TMULSCALE(2) TMULSCALE(3) TMULSCALE(4) TMULSCALE(5) TMULSCALE(6) TMULSCALE(7) TMULSCALE(8)
TMULSCALE(9) TMULSCALE(10) TMULSCALE(11) TMULSCALE(12) TMULSCALE(13) TMULSCALE(14) TMULSCALE(15) TMULSCALE(16)
TMULSCALE(17) TMULSCALE(18) TMULSCALE(19) TMULSCALE(20) TMULSCALE(21) TMULSCALE(22) TMULSCALE(23) TMULSCALE(24)
TMULSCALE(25) TMULSCALE(26) TMULSCALE(27) TMULSCALE(28) TMULSCALE(29) TMULSCALE(30) TMULSCALE(31) TMULSCALE(32)
DIVSCALE(1) DIVSCALE(2) DIVSCALE(3) DIVSCALE(4) DIVSCALE(5) DIVSCALE(6) DIVSCALE(7) DIVSCALE(8)
DIVSCALE(9) DIVSCALE(10) DIVSCALE(11) DIVSCALE(12) DIVSCALE(13) DIVSCALE(14) DIVSCALE(15) DIVSCALE(16)
DIVSCALE(17) DIVSCALE(18) DIVSCALE(19) DIVSCALE(20) DIVSCALE(21) DIVSCALE(22) DIVSCALE(23) DIVSCALE(24)
DIVSCALE(25) DIVSCALE(26) DIVSCALE(27) DIVSCALE(28) DIVSCALE(29) DIVSCALE(30) DIVSCALE(31)
static inline long divscale32(long a, long b) { return div64_32((long long)a<<32, b); }
#undef MULSCALE
#undef DMULSCALE
#undef TMULSCALE
#undef DIVSCALE

static inline long boundmulscale(long a, long b, long c)
{
	long long p = ((long long)a*b)>>c;
	if (p > 0x7fffffffLL) return 0x7fffffff;
	if (p < -0x7fffffffLL-1) return (long)0x80000000;
	return (long)p;
}

static inline long ksgn(long a) { return (a > 0) - (a < 0); }
static inline long umin(unsigned long a, unsigned long b) { return a < b ? a : b; }
static inline long umax(unsigned long a, unsigned long b) { return a > b ? a : b; }
static inline long kmin(long a, long b) { return a < b ? a : b; }
static inline long kmax(long a, long b) { return a > b ? a : b; }
static inline long mul3(long a) { return a*3; }
static inline long mul5(long a) { return a*5; }
static inline long mul9(long a) { return a*9; }
static inline long divmod(long a, long b) { dmval = a % b; return a / b; }
static inline long moddiv(long a, long b) { dmval = a / b; return a % b; }

static inline void swapchar(char *a, char *b) { char t = *a; *a = *b; *b = t; }
static inline void swapshort(short *a, short *b) { short t = *a; *a = *b; *b = t; }
static inline void swaplong(void *a, void *b) { long t = *(long *)a; *(long *)a = *(long *)b; *(long *)b = t; }
static inline void swapbuf4(void *a, void *b, long c) { long *x = a, *y = b; while (c-- > 0) { long t = *x; *x++ = *y; *y++ = t; } }
static inline void swap64bit(void *a, void *b) { swaplong(a, b); swaplong((long *)a+1, (long *)b+1); }
static inline void swapchar2(char *a, char *b, long s) { swapchar(a, b); swapchar(a+1, b+s); }

/* PS1: the buffer helpers work on words where the alignment allows (the R3000 has no data cache, every access is a
   bus cycle) and are unrolled; counts <= 0 do nothing, as before. */
static inline void clearbuf(void *d, long c, long a)
{
	long *p = d;
	while (c >= 4) { p[0] = a; p[1] = a; p[2] = a; p[3] = a; p += 4; c -= 4; }
	while (c-- > 0) *p++ = a;
}
/* bytes are stored in the order a, a>>8, a>>16, a>>24, a, ...: an aligned word store of the (rotated) pattern is the same */
static __attribute__((noinline, unused)) void clearbufbyte(void *d, long c, long a)
{
	unsigned char *p = d; unsigned long v = a;
	while (c > 0 && ((unsigned long)p & 3)) { *p++ = (unsigned char)v; v = (v>>8)|(v<<24); c--; }
	{
		unsigned long *w = (unsigned long *)p;
		while (c >= 16) { w[0] = v; w[1] = v; w[2] = v; w[3] = v; w += 4; c -= 16; }
		while (c >= 4) { *w++ = v; c -= 4; }
		p = (unsigned char *)w;
	}
	while (c-- > 0) { *p++ = (unsigned char)v; v = (v>>8)|(v<<24); }
}
static inline void copybuf(const void *s, void *d, long c)
{
	const long *x = s; long *y = d;
	while (c >= 4) { long t0 = x[0], t1 = x[1], t2 = x[2], t3 = x[3]; y[0] = t0; y[1] = t1; y[2] = t2; y[3] = t3; x += 4; y += 4; c -= 4; }
	while (c-- > 0) *y++ = *x++;
}
/* memcpy for non-overlapping buffers (the SDK's memcpy is a byte loop) */
static __attribute__((noinline, unused)) void copybufbyte(const void *s, void *d, long c)
{
	const unsigned char *x = s; unsigned char *y = d;
	if (c <= 0) return;
	if (!(((unsigned long)x ^ (unsigned long)y) & 3))
	{
		while (c > 0 && ((unsigned long)y & 3)) { *y++ = *x++; c--; }
		{
			const unsigned long *xw = (const unsigned long *)x; unsigned long *yw = (unsigned long *)y;
			while (c >= 16) { unsigned long t0 = xw[0], t1 = xw[1], t2 = xw[2], t3 = xw[3]; yw[0] = t0; yw[1] = t1; yw[2] = t2; yw[3] = t3; xw += 4; yw += 4; c -= 16; }
			while (c >= 4) { *yw++ = *xw++; c -= 4; }
			x = (const unsigned char *)xw; y = (unsigned char *)yw;
		}
	}
	else if (!(((unsigned long)x ^ (unsigned long)y) & 1))
	{
		if ((unsigned long)y & 1) { *y++ = *x++; c--; }
		{
			const unsigned short *xh = (const unsigned short *)x; unsigned short *yh = (unsigned short *)y;
			while (c >= 8) { unsigned short t0 = xh[0], t1 = xh[1], t2 = xh[2], t3 = xh[3]; yh[0] = t0; yh[1] = t1; yh[2] = t2; yh[3] = t3; xh += 4; yh += 4; c -= 8; }
			while (c >= 2) { *yh++ = *xh++; c -= 2; }
			x = (const unsigned char *)xh; y = (unsigned char *)yh;
		}
	}
	while (c-- > 0) *y++ = *x++;
}
static inline void copybufreverse(const void *s, void *d, long c)
{
	const unsigned char *x = s; unsigned char *y = d;
	while (c-- > 0) *y++ = *x--;
}

static inline void qinterpolatedown16(void *bufptr, long num, long val, long add)
{
	long *buf = bufptr;
	unsigned long v = (unsigned long)val, a = (unsigned long)add;
	while (num >= 4)
	{
		long t0 = (long)v >> 16; v += a;
		long t1 = (long)v >> 16; v += a;
		long t2 = (long)v >> 16; v += a;
		long t3 = (long)v >> 16; v += a;
		buf[0] = t0; buf[1] = t1; buf[2] = t2; buf[3] = t3;
		buf += 4; num -= 4;
	}
	while (num-- > 0) { *buf++ = (long)v >> 16; v += a; }
}
static inline void qinterpolatedown16short(void *bufptr, long num, long val, long add)
{
	short *buf = bufptr;
	unsigned long v = (unsigned long)val, a = (unsigned long)add;
	while (num >= 4)
	{
		long t0 = (long)v >> 16; v += a;
		long t1 = (long)v >> 16; v += a;
		long t2 = (long)v >> 16; v += a;
		long t3 = (long)v >> 16; v += a;
		buf[0] = (short)t0; buf[1] = (short)t1; buf[2] = (short)t2; buf[3] = (short)t3;
		buf += 4; num -= 4;
	}
	while (num-- > 0) { *buf++ = (short)((long)v >> 16); v += a; }
}

#ifdef PS1_MATHTEST
/* PS1: the original helpers, kept only as the reference of the on-target self-test below */
/* 64/32 -> 32 unsigned division (u1:u0)/v with u1 < v (Hacker's Delight old_divlu):
   two hardware divisions instead of libgcc's generic __udivmoddi4. */
static inline unsigned long old_divlu(unsigned long u1, unsigned long u0, unsigned long v)
{
	const unsigned long b = 65536;
	unsigned long un1, un0, vn1, vn0, q1, q0, un32, un21, un10, rhat;
	int s = __builtin_clz(v);
	v <<= s;
	vn1 = v >> 16; vn0 = v & 0xffff;
	un32 = (u1 << s) | ((u0 >> (32 - s)) & (-s >> 31));
	un10 = u0 << s;
	un1 = un10 >> 16; un0 = un10 & 0xffff;
	q1 = un32 / vn1; rhat = un32 - q1*vn1;
	while (q1 >= b || q1*vn0 > b*rhat + un1) { q1--; rhat += vn1; if (rhat >= b) break; }
	un21 = un32*b + un1 - q1*v;
	q0 = un21 / vn1; rhat = un21 - q0*vn1;
	while (q0 >= b || q0*vn0 > b*rhat + un0) { q0--; rhat += vn1; if (rhat >= b) break; }
	return q1*b + q0;
}

/* signed (hi:lo)/d truncating toward zero, quotient assumed to fit in 32 bits */
static inline long old_div64_32(long long n, long d)
{
	unsigned long nh, nl, dd, q;
	int neg = 0;
	if (n < 0) { n = -n; neg ^= 1; }
	if (d < 0) { d = -d; neg ^= 1; }
	nh = (unsigned long)((unsigned long long)n >> 32); nl = (unsigned long)n; dd = (unsigned long)d;
	if (nh == 0) q = nl / dd;
	else if (nh >= dd) q = 0x7fffffff;      /* overflow: saturate */
	else q = old_divlu(nh, nl, dd);
	if (q > 0x7fffffff) q = 0x7fffffff;     /* PS1: the quotient does not fit a signed long: saturate instead of flipping sign */
	return neg ? -(long)q : (long)q;
}

static inline long old_scale(long a, long b, long c)
{
	long long p = (long long)a*b;
	if (p >= -2147483647LL && p <= 2147483647LL) return (long)p / c;
	return old_div64_32(p, c);
}


static inline long old_divscale(long a, long b, long c)
{
	long long n = (long long)a<<c;
	if (n >= -2147483647LL && n <= 2147483647LL) return (long)n / b;
	return old_div64_32(n, b);
}

/* old_scale() for screen-space projection: keeps 30 significant bits; relative error < 2^-12 (|c>>s| >= 4096) */
static inline long old_scale_approx(long a, long b, long c)
{
	long long p = (long long)a*b;
	int s;
	if (p >= -2147483647LL && p <= 2147483647LL) return (long)p / c;
	{
		unsigned long long ap = (unsigned long long)(p < 0 ? -p : p);
		s = 64 - __builtin_clzll(ap) - 30;
	}
	if (klabs(c >> s) < 4096) return old_div64_32(p, c);
	return (long)(p >> s) / (c >> s);
}

/* Approximate old_divscale for ratios known to be small (|a/b| <= 2^10): pre-shifts both operands so a single
   32-bit division suffices; keeps (30-c) numerator bits and >= 12 divisor bits, so the error is below
   2^-12 relative to the divisor/numerator precision (about 2^-12 of 1.0 absolute when c >= 30). */
static inline long old_divscale_approx(long a, long b, long c)
{
	long long n = (long long)a<<c;
	int s;
	if (n >= -2147483647LL && n <= 2147483647LL) return (long)n / b;
	s = 32 - __builtin_clz((unsigned long)klabs(a)) - (30 - c);
	if (s < 0) s = 0;
	if (klabs(b >> s) < 4096) return old_div64_32(n, b);
	return ((a >> s) << c) / (b >> s);
}

static inline void old_clearbuf(void *d, long c, long a) { long *p = d; while (c-- > 0) *p++ = a; }
static inline void old_clearbufbyte(void *d, long c, long a)
{
	unsigned char *p = d; unsigned long v = a;
	while (c-- > 0) { *p++ = (unsigned char)v; v = (v>>8)|(v<<24); }
}
static inline void old_copybuf(const void *s, void *d, long c) { const long *x = s; long *y = d; while (c-- > 0) *y++ = *x++; }
static inline void old_copybufbyte(const void *s, void *d, long c) { memcpy(d, s, c); }
static inline void old_copybufreverse(const void *s, void *d, long c)
{
	const unsigned char *x = s; unsigned char *y = d;
	while (c-- > 0) *y++ = *x--;
}

static inline void old_qinterpolatedown16(void *bufptr, long num, long val, long add)
{
	long *buf = bufptr;
	for (long i = 0; i < num; i++) { buf[i] = (val>>16); val += add; }
}
static inline void old_qinterpolatedown16short(void *bufptr, long num, long val, long add)
{
	short *buf = bufptr;
	for (long i = 0; i < num; i++) { buf[i] = (short)(val>>16); val += add; }
}

#endif

#ifdef PS1_MATHTEST
/* ---- PS1: on-target exactness self-test (PROF builds, -DPS1_MATHTEST=1, run once at boot from main()).
   Every rewritten helper is compared with the original implementation (kept above as old_*) over pseudo-random and
   edge-case inputs; "PASS n FAIL m" lines are printed with dbg(). ---- */
#include "psx.h"
static unsigned long mt_rs = 0x2545F491;
static inline unsigned long mt_rn(void) { mt_rs ^= mt_rs << 13; mt_rs ^= mt_rs >> 17; mt_rs ^= mt_rs << 5; return mt_rs; }
static const long mt_edge[] = { 0, 1, -1, 2, -2, 3, 255, 256, 4095, 4096, 4097, 65535, 65536, 65537, 32767, -32768, 0x7fff0000,
	0x7ffffffe, 0x7fffffff, (long)0x80000000, (long)0x80000001, (long)0x80000002, 0x40000000, 0x3fffffff, -0x40000000, 0x10000000,
	46340, 46341, -46341, 1048575, 1048576, 2147483647>>5, 2147483647>>12, (2147483647>>12)+1, -(2147483647>>12), -(2147483647>>12)-1,
	2147483647>>30, 2147483647>>29, 2147483647>>1, (2147483647>>1)+1, -(2147483647>>1), -(2147483647>>1)-1 };
static inline long mt_pick(void)
{
	unsigned long r = mt_rn(); long v;
	switch (r & 7)
	{
		case 0: case 7: v = (long)mt_rn(); break;
		case 1: v = (long)(mt_rn() >> 20) - 2048; break;
		case 2: v = mt_edge[(r >> 8) % (sizeof(mt_edge)/sizeof(mt_edge[0]))]; break;
		case 3: v = (long)(1UL << ((r >> 8) & 31)) + (long)((r >> 13) % 5) - 2; break;
		case 4: v = (long)(mt_rn() >> ((r >> 8) & 31)); if (r & 0x10000) v = -v; break;
		case 5: v = (long)(0x7fffffff - ((mt_rn() >> 8) & 0xffff)); if (r & 0x10000) v = -v; break;
		default: v = (long)(mt_rn() >> 16); if (r & 0x10000) v = -v; break;
	}
	return v;
}
static inline long mt_nz(void) { long v = mt_pick(); return v ? v : 1; }
#define MT_N 250000
static int mt_fail, mt_pass, mt_shown;
static inline void mt_cmp(const char *name, long got, long want, long a, long b, long c)
{
	if (got == want) mt_pass++;
	else { mt_fail++; if (mt_shown++ < 12) dbg("MATHTEST mismatch %s(%ld,%ld,%ld): got %ld want %ld\n", name, a, b, c, got, want); }
}
static inline void mt_done(const char *name)
{
	dbg("MATHTEST %-22s PASS %d FAIL %d\n", name, mt_pass, mt_fail);
	mt_pass = mt_fail = mt_shown = 0;
}
static inline void ps1_mathtest(void)
{
	static unsigned char b1[160], b2[160], b3[160];
	long i, k;
	dbg("MATHTEST start (%d cases per helper)\n", MT_N);

	for (i = 0; i < MT_N; i++) { unsigned long x = (unsigned long)mt_pick(); if (!x) x = 1 + (mt_rn() & 1); mt_cmp("clz", ps1_clz(x), __builtin_clz(x), x, 0, 0); }
	for (k = 0; k < 32; k++) { mt_cmp("clz", ps1_clz(1UL<<k), __builtin_clz(1UL<<k), k, 0, 0); mt_cmp("clz", ps1_clz((2UL<<k)-1), __builtin_clz((2UL<<k)-1), k, 1, 0); }
	mt_done("clz");

	for (i = 0; i < MT_N; i++)
	{
		unsigned long v = (unsigned long)mt_nz(), u1 = mt_rn(), u0 = (unsigned long)mt_pick();
		u1 %= v;
		mt_cmp("divlu", divlu(u1, u0, v), old_divlu(u1, u0, v), u1, u0, v);
	}
	mt_done("divlu");

	for (i = 0; i < MT_N; i++)
	{
		long long n; long d = mt_nz();
		switch (mt_rn() & 3)
		{
			case 0: n = ((long long)mt_pick() << 32) | (unsigned long)mt_pick(); break;
			case 1: n = (long long)mt_pick() * mt_pick(); break;
			case 2: n = (long long)mt_pick(); break;
			default: n = (long long)mt_pick() << (mt_rn() & 31); break;
		}
		mt_cmp("div64_32", div64_32(n, d), old_div64_32(n, d), (long)(n >> 32), (long)n, d);
	}
	mt_cmp("div64_32", div64_32((long long)0x8000000000000000ULL, (long)0x80000000), old_div64_32((long long)0x8000000000000000ULL, (long)0x80000000), 0, 0, 0);
	mt_cmp("div64_32", div64_32((long long)0x8000000000000000ULL, -1), old_div64_32((long long)0x8000000000000000ULL, -1), 0, 0, 0);
	mt_done("div64_32");

	for (i = 0; i < MT_N; i++)
	{
		long a = mt_pick(), b = mt_pick(), c = mt_nz();
		mt_cmp("scale", scale(a, b, c), old_scale(a, b, c), a, b, c);
	}
	mt_done("scale");

	for (i = 0; i < MT_N; i++)
	{
		long a = mt_pick(), b = mt_nz(), c = mt_rn() % 32;
		mt_cmp("divscale", divscale(a, b, c), old_divscale(a, b, c), a, b, c);
	}
	mt_done("divscale");

	for (i = 0; i < MT_N; i++)
	{
		long a = mt_pick(), b = mt_pick(), c = mt_nz();
		long long p = (long long)a * b;
		if (((p < 0) ? -p : p) >= (1LL << 61)) { mt_pass++; continue; }   /* old code shifts c by >= 32 (undefined) */
		mt_cmp("scale_approx", scale_approx(a, b, c), old_scale_approx(a, b, c), a, b, c);
	}
	mt_done("scale_approx");

	for (i = 0; i < MT_N; i++)
	{
		long a = mt_pick(), b = mt_nz(), c = (i & 1) ? 30 : (i & 2) ? 12 : (long)(mt_rn() % 31);
		if (a == (long)0x80000000) { mt_pass++; continue; }   /* old code shifts by 32 (undefined) */
		if (c == 30 && klabs(a) >= 0x40000000) { mt_pass++; continue; }   /* s == 32 */
		mt_cmp("divscale_approx", divscale_approx(a, b, c), old_divscale_approx(a, b, c), a, b, c);
	}
	mt_done("divscale_approx");

	for (i = 0; i < MT_N; i++)
	{
		long off = mt_rn() & 7, cnt = mt_rn() % 90, pat = mt_pick(), j, bad = 0;
		if (i & 1) pat = (i & 2) ? 0 : (long)(0x00c800c8 + (mt_rn() & 0xff) * 0x10001);
		memset(b1, 0x5a, sizeof(b1)); memset(b2, 0x5a, sizeof(b2));
		clearbufbyte(b1 + off, cnt, pat); old_clearbufbyte(b2 + off, cnt, pat);
		for (j = 0; j < (long)sizeof(b1); j++) bad |= (b1[j] != b2[j]);
		clearbufbyte(b1 + off, -cnt, pat);
		mt_cmp("clearbufbyte", bad, 0, off, cnt, pat);
	}
	mt_done("clearbufbyte");

	for (i = 0; i < MT_N; i++)
	{
		long off = mt_rn() & 3, cnt = mt_rn() % 30, pat = mt_pick(), j, bad = 0;
		memset(b1, 0x5a, sizeof(b1)); memset(b2, 0x5a, sizeof(b2));
		clearbuf(b1 + off*4, cnt, pat); old_clearbuf(b2 + off*4, cnt, pat);
		for (j = 0; j < (long)sizeof(b1); j++) bad |= (b1[j] != b2[j]);
		mt_cmp("clearbuf", bad, 0, off, cnt, pat);
	}
	mt_done("clearbuf");

	for (i = 0; i < MT_N; i++)
	{
		long so = mt_rn() & 7, dof = mt_rn() & 7, cnt = mt_rn() % 70, j, bad = 0;
		for (j = 0; j < (long)sizeof(b3); j++) b3[j] = (unsigned char)mt_rn();
		memset(b1, 0x5a, sizeof(b1)); memset(b2, 0x5a, sizeof(b2));
		copybufbyte(b3 + so, b1 + dof, cnt); old_copybufbyte(b3 + so, b2 + dof, cnt);
		for (j = 0; j < (long)sizeof(b1); j++) bad |= (b1[j] != b2[j]);
		mt_cmp("copybufbyte", bad, 0, so, dof, cnt);
	}
	mt_done("copybufbyte");

	for (i = 0; i < MT_N; i++)
	{
		long so = mt_rn() & 3, dof = mt_rn() & 3, cnt = mt_rn() % 20, j, bad = 0;
		for (j = 0; j < (long)sizeof(b3); j++) b3[j] = (unsigned char)mt_rn();
		memset(b1, 0x5a, sizeof(b1)); memset(b2, 0x5a, sizeof(b2));
		copybuf(b3 + so*4, b1 + dof*4, cnt); old_copybuf(b3 + so*4, b2 + dof*4, cnt);
		for (j = 0; j < (long)sizeof(b1); j++) bad |= (b1[j] != b2[j]);
		mt_cmp("copybuf", bad, 0, so, dof, cnt);
	}
	mt_done("copybuf");

	for (i = 0; i < MT_N; i++)
	{
		long off = mt_rn() & 3, cnt = mt_rn() % 40, val = mt_pick(), add = (i & 1) ? (long)(mt_rn() >> 12) - 0x80000 : mt_pick(), j, bad = 0;
		memset(b1, 0x5a, sizeof(b1)); memset(b2, 0x5a, sizeof(b2));
		qinterpolatedown16short((short *)b1 + off, cnt, val, add); old_qinterpolatedown16short((short *)b2 + off, cnt, val, add);
		for (j = 0; j < (long)sizeof(b1); j++) bad |= (b1[j] != b2[j]);
		qinterpolatedown16((long *)b1 + off, cnt % 20, val, add); old_qinterpolatedown16((long *)b2 + off, cnt % 20, val, add);
		for (j = 0; j < (long)sizeof(b1); j++) bad |= (b1[j] != b2[j]);
		mt_cmp("qinterpolate", bad, 0, off, cnt, val);
	}
	mt_done("qinterpolate");
	dbg("MATHTEST done\n");
}
#endif
