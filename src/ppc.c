/*
    The PowerPC JIT's counters.

    Emu68 gives the PowerPC core's counters to PowerPC code only (mfspr), so a
    small PowerPC routine reads them: ppc_counters.S, run with powerpc.library
    RunPPC(). RunPPC() waits for its turn when another program keeps the
    PowerPC core busy, for seconds at times, and for ever when the core is
    lost: a process of its own makes the calls, and the interface only ever
    reads the last two samples.
*/

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/libraries.h>
#include <dos/dos.h>
#include <dos/dosextens.h>
#include <dos/dostags.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <inline/macros.h>

#include "ppc.h"
#include "ppc_counters.h"

/* The part of powerpc.library used here (powerpc/powerpc.h, inline/powerpc.h
   of https://github.com/michalsc/powerpc.library) */

struct PPCArgs {
    APTR  PP_Code;
    LONG  PP_Offset;
    ULONG PP_Flags;
    APTR  PP_Stack;
    ULONG PP_StackSize;
    ULONG PP_Regs[15];
    ULONG PP_FRegs[16];     /* DOUBLE PP_FRegs[8] */
};

#define PPF_LINEAR      (1L << 1)   /* PP_Regs[0..6] are passed in r3-r9 */
#define PPERR_SUCCESS   0

#define RunPPC(args) \
    LP1(0x1e, LONG, RunPPC, struct PPCArgs *, args, a0, , PowerPCBase)
#define AllocVec32(size, attributes) \
    LP2(0x36, APTR, AllocVec32, ULONG, size, d0, ULONG, attributes, d1, , PowerPCBase)
#define FreeVec32(memory) \
    LP1NR(0x3c, FreeVec32, APTR, memory, a1, , PowerPCBase)

#define READER_NAME     "EmuControl PPC reader"
#define READER_STACK    8192
#define READER_TICKS    25          /* 0.5 s between two samples */
#define RETRY_TICKS     250         /* 5 s before a failed call is tried again */
#define RETRY_COUNT     3           /* failed calls in a row before giving up */
#define PAUSE_TICKS     5           /* the reader looks at ReaderQuit this often */

/* PPC_GetLoad() is called at each refresh of the interface, twice a second:
   after this many calls without a new sample the PowerPC is said silent */
#define SILENT_CALLS    6

static struct Library *PowerPCBase;
static APTR ReaderCode;
static struct PPCSample *ReaderSample;

static struct PPCSample Samples[2]; /* the last one and the one before, under Forbid() */
static ULONG SampleCount;           /* how many of them are there */
static ULONG SampleSeq;             /* moves with each new sample */

static volatile BOOL ReaderRunning;
static volatile BOOL ReaderQuit;

/* Delay() that ends early when the reader is told to quit */
static void Pause(ULONG ticks)
{
    while (ticks != 0 && !ReaderQuit)
    {
        ULONG step = ticks < PAUSE_TICKS ? ticks : PAUSE_TICKS;

        Delay(step);
        ticks -= step;
    }
}

/* The reading process. It takes no signal: RunPPC() passes the caller's
   signals on to the PowerPC task, so one sent here could be lost */
static void Reader(void)
{
    struct PPCArgs args;
    ULONG *p = (ULONG *)&args;
    ULONG i, failures = 0;
    BOOL answered = FALSE;

    for (i = 0; i < sizeof(args) / sizeof(ULONG); i++)
        p[i] = 0;

    args.PP_Code = ReaderCode;
    args.PP_Flags = PPF_LINEAR;
    args.PP_Regs[0] = (ULONG)ReaderSample;

    while (!ReaderQuit)
    {
        if (RunPPC(&args) == PPERR_SUCCESS)
        {
            Forbid();
            Samples[0] = Samples[1];
            CopyMem(ReaderSample, &Samples[1], sizeof(Samples[1]));
            if (SampleCount < 2)
                SampleCount++;
            SampleSeq++;
            Permit();

            answered = TRUE;
            failures = 0;

            Pause(READER_TICKS);
        }
        else
        {
            /* No PowerPC task, or it crashed; powerpc.library starts a new one
               at the next call. A first call that fails is not tried again:
               the routine itself is what this Emu68 refuses. The counters of
               a new PowerPC start from zero: the samples taken so far go */
            Forbid();
            SampleCount = 0;
            Permit();

            if (!answered || ++failures == RETRY_COUNT)
                break;

            Pause(RETRY_TICKS);
        }
    }

    /* Forbid() lasts until this process is gone: PPC_Stop() may then free
       what it used */
    Forbid();
    ReaderRunning = FALSE;
}

/* Starts the reading. FALSE when the PowerPC JIT is not there: the library is
   in Emu68's ROM only with dtoverlay=emu68,ppc_enable */
BOOL PPC_Start(void)
{
    if (PowerPCBase != NULL)
        return TRUE;

    PowerPCBase = OpenLibrary("powerpc.library", 0);
    if (PowerPCBase == NULL)
        return FALSE;

    ReaderCode = AllocVec32(sizeof(ppc_counters), MEMF_PUBLIC | MEMF_CLEAR);
    ReaderSample = AllocVec32(sizeof(*ReaderSample), MEMF_PUBLIC | MEMF_CLEAR);

    /* PowerPC code that is not on a multiple of 4 takes the core away */
    if (ReaderCode != NULL && ReaderSample != NULL && ((ULONG)ReaderCode & 3) == 0)
    {
        CopyMem((APTR)ppc_counters, ReaderCode, sizeof(ppc_counters));
        CacheClearU();

        SampleCount = 0;
        SampleSeq = 0;
        ReaderQuit = FALSE;
        ReaderRunning = TRUE;

        if (CreateNewProcTags(
                NP_Entry, (ULONG)Reader,
                NP_Name, (ULONG)READER_NAME,
                NP_StackSize, READER_STACK,
                NP_Priority, 0,
                TAG_DONE) != NULL)
            return TRUE;

        ReaderRunning = FALSE;
    }

    PPC_Stop();
    return FALSE;
}

/* Ends the reading. Waits for the reading process, so for the RunPPC() it may
   be in: call it once the windows are closed */
void PPC_Stop(void)
{
    if (PowerPCBase == NULL)
        return;

    ReaderQuit = TRUE;
    while (ReaderRunning)
        Delay(2);

    if (ReaderSample != NULL)
        FreeVec32(ReaderSample);
    if (ReaderCode != NULL)
        FreeVec32(ReaderCode);
    ReaderSample = NULL;
    ReaderCode = NULL;

    CloseLibrary(PowerPCBase);
    PowerPCBase = NULL;
}

/* A 64-bit counter as a double: exact up to 2^53 */
static double Counter(ULONG hi, ULONG lo)
{
    return (double)hi * 4294967296.0 + (double)lo;
}

/* What the PowerPC did between the last two samples. The time between them is
   the time base read with them: a sample is late when the core is busy */
LONG PPC_GetLoad(struct PPCLoad *load)
{
    static ULONG seenSeq, sameCalls;

    struct PPCSample old, now;
    ULONG count, seq;
    double ticks, insn, idle, busy;

    Forbid();
    old = Samples[0];
    now = Samples[1];
    count = SampleCount;
    seq = SampleSeq;
    Permit();

    if (seq != seenSeq)
    {
        seenSeq = seq;
        sameCalls = 0;
    }
    else if (sameCalls < SILENT_CALLS)
        sameCalls++;

    if (sameCalls == SILENT_CALLS)
        return PPCLOAD_SILENT;

    if (count < 2 || now.ps_Frequency == 0)
        return PPCLOAD_PENDING;

    ticks = Counter(now.ps_TimeHi, now.ps_TimeLo) - Counter(old.ps_TimeHi, old.ps_TimeLo);
    insn = Counter(now.ps_InsnHi, now.ps_InsnLo) - Counter(old.ps_InsnHi, old.ps_InsnLo);
    idle = Counter(now.ps_IdleHi, now.ps_IdleLo) - Counter(old.ps_IdleHi, old.ps_IdleLo);

    if (ticks <= 0.0 || insn < 0.0)
        return PPCLOAD_PENDING;

    load->pl_MIPS = (LONG)(insn * (double)now.ps_Frequency / ticks / 1000000.0 + 0.5);

    /* The kernel of powerpc.library sleeps whenever no task runs: an idle time
       still at zero is one that is not counted (Emu68 before ddb4a9a) */
    load->pl_BusyKnown = (now.ps_IdleHi | now.ps_IdleLo) != 0;

    busy = 100.0 - idle * 100.0 / ticks;
    if (busy < 0.0)
        busy = 0.0;
    if (busy > 100.0)
        busy = 100.0;

    load->pl_Busy = (LONG)(busy + 0.5);

    return PPCLOAD_VALID;
}
