/*
    ppc_counters.S - reads the counters of Emu68's PowerPC JIT.

    Position independent, no data, no stack, no call. Run on the PowerPC core
    with powerpc.library RunPPC() and PPF_LINEAR:

      r3 = struct PPCSample * (memory from AllocVec32, see ppc.h)

    The SPR numbers are Emu68's (docs/internals/PowerPCControlRegisters.md,
    src/PPC_SystemInstructions.cpp); all of them are readable in user mode.
    Each 64-bit value is read high, low, high again until the high half is
    stable.

    Not built by CMake: ppc_counters.h is the assembled code. To regenerate it,
    run tools/mkppc.sh (needs powerpc-linux-gnu-gcc and python3).
*/

        .text
        .globl  _start
_start:
        /* time base, the ARM's CNTPCT */
1:      mftbu   5
        mftb    6
        mftbu   7
        cmplw   5, 7
        bne     1b
        stw     5, 0(3)
        stw     6, 4(3)

        /* INSNCNT: PowerPC instructions executed */
2:      mfspr   5, 901
        mfspr   6, 900
        mfspr   7, 901
        cmplw   5, 7
        bne     2b
        stw     5, 8(3)
        stw     6, 12(3)

        /* ARMCNT: cycle counter of the PowerPC core, stopped while it sleeps */
3:      mfspr   5, 903
        mfspr   6, 902
        mfspr   7, 903
        cmplw   5, 7
        bne     3b
        stw     5, 16(3)
        stw     6, 20(3)

        /* IDLE: time spent in wait/waitrsv, in time base ticks */
4:      mfspr   5, 906
        mfspr   6, 905
        mfspr   7, 906
        cmplw   5, 7
        bne     4b
        stw     5, 24(3)
        stw     6, 28(3)

        /* CNTFRQ: ticks per second of the time base and of IDLE */
        mfspr   5, 904
        stw     5, 32(3)

        blr
