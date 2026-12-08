#pragma once
/* PS1: statistical PC profiler (PS1_PROF builds only).  Hardware Timer 0 interrupts at ~2 kHz; the handler
   adds one to a 32-byte-bucket histogram of the interrupted PC.  Control and read-out are done by the emulator
   harness through memory (tools/emu.py "profreset" / "profdump NAME", report: tools/sprof.py); the game never
   prints anything. */
#if defined(PS1_PROF) && !defined(PS1_NOSPROF)   /* -DPS1_NOSPROF=1: PROF build without the sampler */
void sprof_init(void);
#else
#define sprof_init() ((void)0)
#endif
