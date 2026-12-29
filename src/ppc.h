#ifndef _PPC_H
#define _PPC_H

#include <exec/types.h>

/* Filled by the PowerPC routine: keep in step with ppc_counters.S */
struct PPCSample {
    ULONG ps_TimeHi;        /* time base (the counter of movec #0xe1/#0xe2) */
    ULONG ps_TimeLo;
    ULONG ps_InsnHi;        /* PowerPC instructions executed */
    ULONG ps_InsnLo;
    ULONG ps_CycleHi;       /* ARM cycles of the PowerPC core */
    ULONG ps_CycleLo;
    ULONG ps_IdleHi;        /* time the PowerPC core spent idle, time base ticks */
    ULONG ps_IdleLo;
    ULONG ps_Frequency;     /* time base ticks in a second */
};

/* What the PowerPC did between the last two samples */
struct PPCLoad {
    ULONG pl_MIPS;          /* millions of PowerPC instructions in a second */
    ULONG pl_Busy;          /* percent of the time the core was not idle */
    BOOL pl_BusyKnown;      /* FALSE: this Emu68 does not count the idle time */
};

/* What PPC_GetLoad() returns */
#define PPCLOAD_PENDING 0   /* no two samples yet: nothing to show */
#define PPCLOAD_VALID   1   /* the load is filled in */
#define PPCLOAD_SILENT  2   /* the PowerPC has not answered for seconds, or not at all */

BOOL PPC_Start(void);
void PPC_Stop(void);
LONG PPC_GetLoad(struct PPCLoad *load);

#endif /* _PPC_H */
