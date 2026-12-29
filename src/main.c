#include <exec/types.h>
#include <exec/execbase.h>
#include <exec/memory.h>
#include <intuition/intuition.h>
#include <intuition/screens.h>
#include <intuition/classes.h>
#include <workbench/startup.h>
#include <workbench/workbench.h>
#include <graphics/gfxbase.h>
#include <graphics/gfx.h>
#include <dos/dos.h>
#include <dos/dosextens.h>
#include <dos/rdargs.h>
#include <dos/datetime.h>
#include <libraries/mui.h>
#include <libraries/asl.h>
#include <libraries/gadtools.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/graphics.h>
#include <proto/intuition.h>
#include <proto/gadtools.h>
#include <proto/devicetree.h>
#include <proto/asl.h>
#include <proto/mailbox.h>
#include <proto/icon.h>
#include <clib/muimaster_protos.h>
#include <clib/alib_protos.h>
#include <utility/tagitem.h>
#include <stdarg.h>
#include <stdint.h>

#include <common/compiler.h>

#include "mbox.h"
#include "presets.h"
#include "emulogo.h"
#include "ppc.h"

struct ExecBase *       SysBase;
struct IntuitionBase *  IntuitionBase;
struct GfxBase *        GfxBase;
struct Library *        GadToolsBase;
struct DosLibrary *     DOSBase;
struct Library *        MUIMasterBase;
struct Library *        IconBase;
APTR                    MailboxBase;
APTR                    MailBox;

/* Icon tooltype defaults for the Status page "Edit" menu checkboxes -
   overridden from HIDE68KSTATUS/HIDEPPCSTATUS/HIDEARMSTATUS/HIDEEFFICIENCY
   tooltypes when launched from Workbench, see ReadShowToolTypes() */
BOOL Show68kDefault = TRUE;
BOOL ShowPPCDefault = TRUE;
BOOL ShowARMDefault = TRUE;
BOOL ShowEffDefault = TRUE;

/* COMPACTMODE tooltype default - see ReadShowToolTypes() */
BOOL CompactModeDefault = FALSE;

#define APPNAME "EmuControl"

/* VERSION_STRING already starts with "$VER: " (cmake/verstring.cmake) */
static const char version[] __attribute__((used)) = VERSION_STRING;
static const char stack[] __attribute__((used)) = "$STACK: 16384";

Object *app;
Object *MainWindow, *INSNDepth, *InlineRange, *LoopCount, *SoftFlush, *CacheFlush, *FastCache, *SlowCHIP, *SlowDBF, *BlitWait, *Interpreter;
Object *TabGroup, *MIPS_M68k, *MIPS_PPC, *MIPS_ARM, *JITUsage, *Effectiveness, *CacheMiss, *SoftThresh, *ClockRate;
Object *Label68k, *LabelPPC, *LabelARM, *LabelEff, *CPUGroup;
/* How busy each processor is, from the idle time Emu68 counts. The 68K row is
   there when Emu68 counts it, the two PPC rows when powerpc.library is */
Object *Load_M68k, *Load_PPC, *Label68kLoad, *LabelPPCLoad;
BOOL HasIdle, HasPPC;
Object *MainContentGroup, *StatusPageGroup, *CPUFrame, *RPiFrame, *CacheFrame, *StatusSpacer;
Object *JITCount, *EnableDebug, *EnableDisasm, *DebugMin, *DebugMax, *CoreTemp, *CoreVolt, *CCRDepth;
/* The 5 V supply (PMIC of the Pi 5 family): the row exists when the firmware
   answers at start, its text shows the value and the lowest one seen */
Object *SupplyVolt;
BOOL HasSupply;

/* The lowest and the highest value seen since the program started, shown
   beside the live one of the Temperature, Voltage and Supply gauges */
struct Range {
    ULONG min, max;
};

static struct Range TempRange, VoltRange, SupplyRange;
static char TempText[48] = " ", VoltText[48] = " ", SupplyText[48] = " ";

/* The throttle flags of the firmware, last row of the System page */
Object *ThrottleValue;
static char ThrottleText[96] = "unavailable";

static void AppendFlag(char *buf, const char *name)
{
    char *p = buf;
    const char *n = name;

    while (*p) p++;
    if (p != buf) { *p++ = ','; *p++ = ' '; }
    while (*n) *p++ = *n++;
    *p = 0;
}

static void FlagNames(char *buf, ULONG bits)
{
    buf[0] = 0;
    if (bits & 1) AppendFlag(buf, "undervoltage");
    if (bits & 2) AppendFlag(buf, "capped");
    if (bits & 4) AppendFlag(buf, "throttled");
    if (bits & 8) AppendFlag(buf, "temp limit");
    if (buf[0] == 0) AppendFlag(buf, "none");
}

void _sprintf(char *buf, const char * restrict format, ...);

/* Supply text from the range: "4.81 V   (min: 4.80 V, max: 4.83 V)" */
static void FormatSupply(ULONG mv)
{
    _sprintf(SupplyText, "%ld.%02ld V   (min: %ld.%02ld, max: %ld.%02ld)",
        mv / 1000, (mv % 1000) / 10,
        SupplyRange.min / 1000, (SupplyRange.min % 1000) / 10,
        SupplyRange.max / 1000, (SupplyRange.max % 1000) / 10);
}

static void UpdateRange(struct Range *r, ULONG value)
{
    if (r->min == 0 || value < r->min)
        r->min = value;

    if (value > r->max)
        r->max = value;
}
Object *MenuOpen, *MenuSaveAs, *MenuQuit, *MenuDefaults;
Object *MenuIconify, *MenuSaveWinPos, *MenuMUISettings, *MenuAbout, *MenuAboutMUI, *MenuReboot;
Object *MenuShow68k, *MenuShowPPC, *MenuShowARM, *MenuShowEff, *MenuCompactMode;

/* m68k address of the low word of the system timer (1 MHz), which the timeouts
   of the mailbox are counted with, and of the power management block, which
   holds the watchdog used to reboot the Raspberry Pi. NULL when not found */
APTR MailBoxTimer;
APTR PMBase;

/* TRUE when "name" is one of the strings of the "compatible" property of the key */
static BOOL IsCompatible(APTR key, CONST_STRPTR name, APTR DeviceTreeBase)
{
    APTR prop = DT_FindProperty(key, "compatible");
    CONST_STRPTR s = prop ? DT_GetPropValue(prop) : NULL;
    LONG left = prop ? (LONG)DT_GetPropLen(prop) : 0;

    while (s != NULL && left > 0)
    {
        CONST_STRPTR a = s, b = name;

        while (*a != 0 && *a == *b) { a++; b++; }

        if (*a == *b)
            return TRUE;

        while (*a != 0) a++;

        left -= (a + 1) - s;
        s = a + 1;
    }

    return FALSE;
}

/* The key an alias, or a label of /__symbols__, points to; NULL when there is
   none. To be closed by the caller */
static APTR OpenAlias(CONST_STRPTR list, CONST_STRPTR name, APTR DeviceTreeBase)
{
    APTR node = NULL;
    APTR key = DT_OpenKey(list);

    if (key != NULL)
    {
        APTR prop = DT_FindProperty(key, name);
        CONST_STRPTR path = prop ? DT_GetPropValue(prop) : NULL;

        if (path != NULL)
            node = DT_OpenKey(path);

        DT_CloseKey(key);
    }

    return node;
}

/* The value of a property of one cell, "preset" when the key has no such one */
static ULONG CellProperty(APTR key, CONST_STRPTR name, ULONG preset, APTR DeviceTreeBase)
{
    APTR prop = key ? DT_FindProperty(key, name) : NULL;

    if (prop != NULL && DT_GetPropLen(prop) >= 4)
        return *(const ULONG *)DT_GetPropValue(prop);

    return preset;
}

/*
    Where the m68k sees a peripheral, 0 when that is not known: the first
    address of the "reg" of its node, taken through the "ranges" of the bus
    the node is on (/soc on a Pi 3 or a Pi 4, /soc@107c000000 on the Pi 5
    family). Emu68 writes into those ranges where it maps the peripherals
    (0xf2000000 on a Pi 3 or a Pi 4, several windows on the Pi 5 family), so
    no address is assumed here.

    An Emu68 that leaves the CPU address of the Pi 5 family in the ranges, above
    4 GB, lists its windows in /emu68/bcm2712-mmio: CPU address (two cells),
    m68k address and size.
*/
static ULONG NodeAddress(APTR node, APTR DeviceTreeBase)
{
    APTR bus = DT_GetParent(node);
    APTR top = bus ? DT_GetParent(bus) : NULL;
    APTR prop, key;
    const ULONG *v;
    ULONG bus_cells, cpu_cells, size_cells, entry, count, i;
    ULONG address, high = 0, low = 0;
    BOOL found = FALSE;

    if (top == NULL)
        return 0;

    bus_cells = CellProperty(bus, "#address-cells", 1, DeviceTreeBase);
    size_cells = CellProperty(bus, "#size-cells", 1, DeviceTreeBase);
    cpu_cells = CellProperty(top, "#address-cells", 1, DeviceTreeBase);

    if (bus_cells == 0 || cpu_cells == 0 || size_cells == 0)
        return 0;

    prop = DT_FindProperty(node, "reg");

    if (prop == NULL || DT_GetPropLen(prop) < 4 * bus_cells)
        return 0;

    v = DT_GetPropValue(prop);

    /* any non zero cell above the lowest one is an address beyond 4 GB */
    for (i = 0; i + 1 < bus_cells; i++)
        if (v[i] != 0)
            return 0;

    address = v[bus_cells - 1];

    prop = DT_FindProperty(bus, "ranges");

    if (prop == NULL)
        return 0;

    entry = bus_cells + cpu_cells + size_cells;
    count = DT_GetPropLen(prop) / (4 * entry);
    v = DT_GetPropValue(prop);

    for (i = 0; i < count && !found; i++, v += entry)
    {
        ULONG range_bus = v[bus_cells - 1];
        ULONG range_size = v[entry - 1];

        if (address >= range_bus && address - range_bus < range_size)
        {
            ULONG c;

            found = TRUE;
            low = v[bus_cells + cpu_cells - 1] + (address - range_bus);

            if (cpu_cells > 1)
                high = v[bus_cells + cpu_cells - 2];

            for (c = 0; c + 2 < cpu_cells; c++)
                if (v[bus_cells + c] != 0)
                    return 0;
        }
    }

    if (!found)
        return 0;

    if (high == 0)
        return low;

    address = 0;

    if ((key = DT_OpenKey("/emu68/bcm2712-mmio")) != NULL)
    {
        prop = NULL;

        while (address == 0 && (prop = DT_GetProperty(key, prop)) != NULL)
        {
            const ULONG *w = DT_GetPropValue(prop); /* CPU high, CPU low, m68k, size */

            if (DT_GetPropLen(prop) == 16 && w[0] == high && low >= w[1] && low - w[1] < w[3])
                address = w[2] + (low - w[1]);
        }

        DT_CloseKey(key);
    }

    return address;
}

/* An m68k address Emu68 gives in a property of one of the nodes below /emu68
   (the first cell of the property), 0 when no node has it */
static ULONG Emu68Address(CONST_STRPTR name, APTR DeviceTreeBase)
{
    ULONG address = 0;
    APTR key = DT_OpenKey("/emu68");

    if (key != NULL)
    {
        APTR child = NULL;

        while (address == 0 && (child = DT_GetChild(key, child)) != NULL)
            address = CellProperty(child, name, 0, DeviceTreeBase);

        DT_CloseKey(key);
    }

    return address;
}

/* m68k address of the VideoCore mailbox, as mailbox.resource finds it: the
   "mbox-reg" property Emu68 gives on the Pi 5 family ("mailbox" in its first
   kernels for that family), then the node /aliases/mailbox points to. 0 when
   not found */
static ULONG FindMailBox(APTR DeviceTreeBase)
{
    ULONG address = Emu68Address("mbox-reg", DeviceTreeBase);
    APTR node;

    if (address == 0)
        address = Emu68Address("mailbox", DeviceTreeBase);

    if (address == 0 && (node = OpenAlias("/aliases", "mailbox", DeviceTreeBase)) != NULL)
    {
        address = NodeAddress(node, DeviceTreeBase);
        DT_CloseKey(node);
    }

    return address;
}

/* m68k address of the system timer: the node the label system_timer points
   to, then the "systimer" property Emu68 gives beside "mailbox"; without
   them, offset 0x3000 of the megabyte of the mailbox, where all those SoCs
   have it. 0 when not found */
static ULONG FindSystemTimer(ULONG mailbox, APTR DeviceTreeBase)
{
    ULONG address = 0;
    APTR node = OpenAlias("/__symbols__", "system_timer", DeviceTreeBase);

    if (node != NULL)
    {
        if (IsCompatible(node, "brcm,bcm2835-system-timer", DeviceTreeBase))
            address = NodeAddress(node, DeviceTreeBase);

        DT_CloseKey(node);
    }

    if (address == 0)
        address = Emu68Address("systimer", DeviceTreeBase);

    if (address == 0 && mailbox != 0)
        address = (mailbox & 0xfff00000) + 0x3000;

    return address;
}

/* m68k address of the power management block: the node /aliases/watchdog
   points to, when it is one of those the watchdog registers of
   reboot_rpi_firmware() belong to. 0 when not found */
static ULONG FindWatchdog(APTR DeviceTreeBase)
{
    ULONG address = 0;
    APTR node = OpenAlias("/aliases", "watchdog", DeviceTreeBase);

    if (node != NULL)
    {
        if (IsCompatible(node, "brcm,bcm2835-pm-wdt", DeviceTreeBase) ||
            IsCompatible(node, "brcm,bcm2835-pm", DeviceTreeBase) ||
            IsCompatible(node, "brcm,bcm2711-pm", DeviceTreeBase) ||
            IsCompatible(node, "brcm,bcm2712-pm", DeviceTreeBase))
            address = NodeAddress(node, DeviceTreeBase);

        DT_CloseKey(node);
    }

    return address;
}

/* TRUE on the Pi 5 family: the root node is compatible with brcm,bcm2712 */
static BOOL IsBcm2712(APTR DeviceTreeBase)
{
    APTR root = DT_OpenKey("/");
    BOOL result = FALSE;

    if (root != NULL)
    {
        result = IsCompatible(root, "brcm,bcm2712", DeviceTreeBase);
        DT_CloseKey(root);
    }

    return result;
}

/*
    Finds the way to the firmware of the Raspberry Pi, and the power management
    block.

    mailbox.resource owns the mailbox where Emu68 has it in its ROM: every
    request then goes through it, on all the boards. On the Pi 5 family a
    resource built before its support for that family computed a wrong address
    and never reaches the firmware: one request tells, and such a resource is
    then left alone.

    Without the resource the mailbox is driven from here (mbox.c), at the
    address the device tree gives, and only when the system timer was found
    too: the waits need a timeout.
*/
void InitMailBox()
{
    APTR DeviceTreeBase = OpenResource("devicetree.resource");
    ULONG mailbox, timer;

    MailboxBase = NULL;
    MailBox = NULL;
    MailBoxTimer = NULL;
    PMBase = NULL;

    if (DeviceTreeBase == NULL)
        return;

    PMBase = (APTR)FindWatchdog(DeviceTreeBase);

    MailboxBase = OpenResource("mailbox.resource");

    if (MailboxBase != NULL && IsBcm2712(DeviceTreeBase) && get_firmware_revision() == 0)
        MailboxBase = NULL;

    if (MailboxBase != NULL)
        return;

    mailbox = FindMailBox(DeviceTreeBase);
    timer = FindSystemTimer(mailbox, DeviceTreeBase);

    if (mailbox != 0 && timer != 0)
    {
        MailBoxTimer = (APTR)(timer + 4);
        MailBox = (APTR)mailbox;
    }
}

unsigned long long getARMCount()
{
    union {
        unsigned long long u64;
        ULONG u32[2];
    } u;
    ULONG tmp;

    do {
        asm volatile("movec #0xe6, %0":"=r"(u.u32[0]));
        asm volatile("movec #0xe5, %0":"=r"(u.u32[1]));
        asm volatile("movec #0xe6, %0":"=r"(tmp));
    } while(tmp != u.u32[0]);
    
    return u.u64;
}

unsigned long long getCounter()
{
    union {
        unsigned long long u64;
        ULONG u32[2];
    } u;
    ULONG tmp;

    do {
        asm volatile("movec #0xe2, %0":"=r"(u.u32[0]));
        asm volatile("movec #0xe1, %0":"=r"(u.u32[1]));
        asm volatile("movec #0xe2, %0":"=r"(tmp));
    } while(tmp != u.u32[0]);
    
    return u.u64;
}


static inline unsigned long long getM68kCount()
{
    union {
        unsigned long long u64;
        ULONG u32[2];
    } u;
    ULONG tmp;

    do {
        asm volatile("movec #0xe4, %0":"=r"(u.u32[0]));
        asm volatile("movec #0xe3, %0":"=r"(u.u32[1]));
        asm volatile("movec #0xe4, %0":"=r"(tmp));
    } while(tmp != u.u32[0]);
    
    return u.u64;
}

/* IDLELO/IDLEHI: the time the 68k spent in STOP, in ticks of the counter of
   getCounter(). Only where HasIdle says so */
static inline unsigned long long getM68kIdle()
{
    union {
        unsigned long long u64;
        ULONG u32[2];
    } u;
    ULONG tmp;

    do {
        asm volatile("movec #0x1e2, %0":"=r"(u.u32[0]));
        asm volatile("movec #0x1e1, %0":"=r"(u.u32[1]));
        asm volatile("movec #0x1e2, %0":"=r"(tmp));
    } while(tmp != u.u32[0]);

    return u.u64;
}

/* Run by Supervisor(): d0 becomes 1 when IDLELO can be read. An Emu68 that
   does not count the idle time (before 4134e35 of its branch 1_1_wip) takes
   the MOVEC as an illegal instruction: that vector leads here meanwhile, with
   the interrupts off, and the stack pointer is put back where it was, which
   drops the frame of the exception. Only d0, d1, a0 and a1 are used */
asm(
"       .text                       \n"
"       .even                       \n"
"_ProbeM68kIdle:                    \n"
"       or.w    #0x0700,%sr         \n"
"       movec   %vbr,%a0            \n"
"       move.l  16(%a0),-(%sp)      \n"
"       lea     1f(%pc),%a1         \n"
"       move.l  %a1,16(%a0)         \n"
"       move.l  %sp,%d1             \n"
"       movec   #0x1e1,%d0          \n"
"       moveq   #1,%d0              \n"
"       bra.s   2f                  \n"
"1:     moveq   #0,%d0              \n"
"2:     move.l  %d1,%sp             \n"
"       move.l  (%sp)+,16(%a0)      \n"
"       rte                         \n"
);

extern ULONG ProbeM68kIdle();

static inline ULONG getJITSize()
{
    ULONG res;

    asm volatile("movec #0xe7, %0":"=r"(res));
    
    return res;
}

static inline ULONG getJITFree()
{
    ULONG res;

    asm volatile("movec #0xe8, %0":"=r"(res));
    
    return res;
}

static inline ULONG getCMiss()
{
    ULONG res;

    asm volatile("movec #0xec, %0":"=r"(res));
    
    return res;
}

static inline ULONG getCounterSpeed()
{
    ULONG res;

    asm volatile("movec #0xe0, %0":"=r"(res));
    
    return res;
}

static inline ULONG getINSN_DEPTH()
{
    ULONG res;

    asm volatile("movec #0xeb, %0":"=r"(res));

    res = (res >> 24) & 0xff;

    if (res == 0)
        res = 256;

    return res;
}

static inline ULONG getSOFT_THRESH()
{
    ULONG res;

    asm volatile("movec #0xea, %0":"=r"(res));

    return res;
}

static inline ULONG getSLOWDOWN_CHIP()
{
    ULONG res;
    
    asm volatile("movec #0x1e0, %0":"=r"(res));
    if (res & 1) return 1;
    else return 0;
}

static inline ULONG getSLOWDOWN_DBF()
{
    ULONG res;
    
    asm volatile("movec #0x1e0, %0":"=r"(res));
    if (res & 2) return 1;
    else return 0;
}

static inline ULONG getCCR_DEPTH()
{
    ULONG res;
    
    asm volatile("movec #0x1e0, %0":"=r"(res));
    return (res >> 3) & 0x1f;
}

static inline void setCCR_DEPTH(ULONG depth)
{
    ULONG reg;
    if (depth > 31)
        depth = 31;
    
    asm volatile("movec #0x1e0, %0":"=r"(reg));
    reg = (reg & 0xffffff07);
    reg |= (depth & 0x1f) << 3;
    asm volatile("movec %0, #0x1e0"::"r"(reg));
}

static inline ULONG getSLOW_CHIP_SPACING()
{
    ULONG res;
    
    asm volatile("movec #0x1e0, %0":"=r"(res));
    return 1 + ((res >> 8) & 0x07);
}

static inline void setSLOW_CHIP_SPACING(ULONG spacing)
{
    ULONG reg;

    // If spacing is set to 0xff do not set it at all
    if (spacing == 0xff)
        return;
    
    // Spacing is in range 1 to 8
    if (spacing == 0)
        spacing = 1;
    if (spacing > 8)
        spacing = 8;
    
    asm volatile("movec #0x1e0, %0":"=r"(reg));
    reg = (reg & 0xfffff8ff);
    reg |= ((spacing - 1) & 0x07) << 8;
    asm volatile("movec %0, #0x1e0"::"r"(reg));
}


static inline void setSOFT_THRESH(ULONG thresh)
{
    asm volatile("movec %0, #0xea"::"r"(thresh));
}

static inline void setINSN_DEPTH(ULONG depth)
{
    ULONG reg;
    if (depth > 256)
        depth = 256;
    
    asm volatile("movec #0xeb, %0":"=r"(reg));
    reg = (reg & 0x00ffffff);
    reg |= (depth & 0xff) << 24;
    asm volatile("movec %0, #0xeb"::"r"(reg));
}

static inline void setSLOWDOWN_CHIP(ULONG slow)
{
    ULONG reg;
    
    asm volatile("movec #0x1e0, %0":"=r"(reg));
    if (slow) reg |= 1;
    else reg &= 0xfffffffe;
    asm volatile("movec %0, #0x1e0"::"r"(reg));
    asm volatile("cinva ic":::"memory");
}

static inline void setSLOWDOWN_DBF(ULONG slow)
{
    ULONG reg;
    
    asm volatile("movec #0x1e0, %0":"=r"(reg));
    if (slow) reg |= 2;
    else reg &= 0xfffffffd;
    asm volatile("movec %0, #0x1e0"::"r"(reg));
    asm volatile("cinva ic":::"memory");
}

static inline void setBLIT_WAIT(ULONG enable)
{
    ULONG reg;
    
    asm volatile("movec #0x1e0, %0":"=r"(reg));
    if (enable) reg |= 1UL << 11;
    else reg &= ~(1UL << 11);
    asm volatile("movec %0, #0x1e0"::"r"(reg));
    asm volatile("cinva ic":::"memory");
}

static inline void setLOOP_COUNT(ULONG depth)
{
    ULONG reg;
    if (depth > 16)
        depth = 16;
    
    asm volatile("movec #0xeb, %0":"=r"(reg));
    reg = (reg & 0xffffff0f);
    reg |= (depth & 0xf) << 4;
    asm volatile("movec %0, #0xeb"::"r"(reg));
}

static inline void setINLINE_RANGE(ULONG depth)
{
    ULONG reg;
    if (depth > 65535)
        depth = 65535;
    
    asm volatile("movec #0xeb, %0":"=r"(reg));
    reg = (reg & 0xff0000ff);
    reg |= (depth & 0xffff) << 8;
    asm volatile("movec %0, #0xeb"::"r"(reg));
}

static inline void setSOFT_FLUSH(ULONG value)
{
    ULONG reg;
    
    asm volatile("movec #0xeb, %0":"=r"(reg));
    if (value)
        reg |= 1;
    else
        reg &= ~1;
    asm volatile("movec %0, #0xeb"::"r"(reg));
}

/*
    Bit 1 of the JIT control register (MOVEC 0xEB): with the instruction cache off (CACR IE = 0) Emu68 runs
    the code in its interpreter instead of the JIT with checksummed translations. With IE = 1 the bit
    changes nothing. A CACR write executed by the interpreter sets CACR but does not run the JIT's CACR
    change handling (check_cacr: freeing translations, its saved copy of CACR), so CACR is written from
    the JIT: the CLI handles INTERP/NOINTERP before CACHE/NOCACHE, and setCACHE_IE() itself leaves the
    interpreter for the write (a 0xEB write ends the running loop and Emu68 selects the loop again).
    Switching the interpreter off also invalidates all translations, as code may have changed while it
    was interpreted.
*/
static inline void setINTERPRETER(ULONG value)
{
    ULONG reg;

    asm volatile("movec #0xeb, %0":"=r"(reg));
    if (value)
        reg |= 2;
    else
        reg &= ~2;
    asm volatile("movec %0, #0xeb"::"r"(reg));
    if (!value)
        asm volatile("cinva ic":::"memory");
}

static inline void setCACHE_IE(ULONG value)
{
    ULONG reg, jit;
    
    asm volatile("movec CACR, %0":"=r"(reg));
    asm volatile("movec #0xeb, %0":"=r"(jit));

    /*
        Enabling the cache while the interpreter runs (bit 1 set, IE = 0): clear bit 1 first, so this
        code continues in the JIT (with checksums) and the CACR write below runs there, then set bit 1
        again (with IE = 1 it changes nothing until the cache is switched off again).
    */
    int leave_interpreter = value && (jit & 2) && !(reg & 0x8000);
    if (leave_interpreter)
    {
        ULONG tmp = jit & ~2;
        asm volatile("movec %0, #0xeb"::"r"(tmp));
    }

    if (value)
        reg |= 0x8000;
    else
        reg &= ~0x8000;
    asm volatile("movec %0, CACR"::"r"(reg));

    if (leave_interpreter)
        asm volatile("movec %0, #0xeb"::"r"(jit));
}

static inline ULONG getJITCount()
{
    ULONG res;

    asm volatile("movec #0xe9, %0":"=r"(res));

    return res;
}

static inline void setDEBUG_EN(ULONG value)
{
    ULONG reg;
    
    asm volatile("movec #0xed, %0":"=r"(reg));
    reg &= ~3;
    if (value)
        reg |= 1;
    asm volatile("movec %0, #0xed"::"r"(reg));
}

static inline void setDEBUG_DISASM(ULONG value)
{
    ULONG reg;
    
    asm volatile("movec #0xed, %0":"=r"(reg));
    reg &= ~4;
    if (value)
        reg |= 4;
    asm volatile("movec %0, #0xed"::"r"(reg));
}

static inline void setDEBUG_LOW(ULONG value)
{
    asm volatile("movec %0, #0xee"::"r"(value));
}

static inline void setDEBUG_HIGH(ULONG value)
{
    asm volatile("movec %0, #0xef"::"r"(value));
}

typedef void (*putc_func)(void *data, char c);

int strlen(char *buf)
{
    int len = 0;

    if (buf)
        while(*buf++)
            len++;

    return len;
}

static void int_itoa(char *buf, char base, uintptr_t value, char zero_pad, int precision, int size_mod, char big, int alternate_form, int neg, char sign)
{
    int length = 0;

    do {
        char c = value % base;

        if (c >= 10) {
            if (big)
                c += 'A'-10;
            else
                c += 'a'-10;
        }
        else
            c += '0';

        value = value / base;
        buf[length++] = c;
    } while(value != 0);

    if (precision != 0)
    {
        while (length < precision)
            buf[length++] = '0';
    }
    else if (size_mod != 0 && zero_pad)
    {
        int sz_mod = size_mod;
        if (alternate_form)
        {
            if (base == 16) sz_mod -= 2;
            else if (base == 8) sz_mod -= 1;
        }
        if (neg)
            sz_mod -= 1;

        while (length < sz_mod)
            buf[length++] = '0';
    }
    if (alternate_form)
    {
        if (base == 8)
            buf[length++] = '0';
        if (base == 16) {
            buf[length++] = big ? 'X' : 'x';
            buf[length++] = '0';
        }
    }

    if (neg)
        buf[length++] = '-';
    else {
        if (sign == '+')
            buf[length++] = '+';
        else if (sign == ' ')
            buf[length++] = ' ';
    }

    for (int i=0; i < length/2; i++)
    {
        char tmp = buf[i];
        buf[i] = buf[length - i - 1];
        buf[length - i - 1] = tmp;
    }

    buf[length] = 0;
}

void vkprintf_pc(putc_func putc_f, void *putc_data, const char * restrict format, va_list args)
{
    char tmpbuf[32];

    while(*format)
    {
        char c;
        char alternate_form = 0;
        int size_mod = 0;
        int length_mod = 0;
        int precision = 0;
        char zero_pad = 0;
        char *str;
        char sign = 0;
        char leftalign = 0;
        uintptr_t value = 0;
        intptr_t ivalue = 0;

        char big = 0;

        c = *format++;

        if (c != '%')
        {
            putc_f(putc_data, c);
        }
        else
        {
            c = *format++;

            if (c == '#') {
                alternate_form = 1;
                c = *format++;
            }

            if (c == '-') {
                leftalign = 1;
                c = *format++;
            }

            if (c == ' ' || c == '+') {
                sign = c;
                c = *format++;
            }

            if (c == '0') {
                zero_pad = 1;
                c = *format++;
            }

            while(c >= '0' && c <= '9') {
                size_mod = size_mod * 10;
                size_mod = size_mod + c - '0';
                c = *format++;
            }

            if (c == '.') {
                c = *format++;
                while(c >= '0' && c <= '9') {
                    precision = precision * 10;
                    precision = precision + c - '0';
                    c = *format++;
                }
            }

            big = 0;

            if (c == 'h')
            {
                c = *format++;
                if (c == 'h')
                {
                    c = *format++;
                    length_mod = 1;
                }
                else length_mod = 2;
            }
            else if (c == 'l')
            {
                c = *format++;
                if (c == 'l')
                {
                    c = *format++;
                    length_mod = 8;
                }
                else length_mod = 4;
            }
            else if (c == 'j')
            {
                c = *format++;
                length_mod = 9;
            }
            else if (c == 't')
            {
                c = *format++;
                length_mod = 10;
            }
            else if (c == 'z')
            {
                c = *format++;
                length_mod = 11;
            }

            switch (c) {
                case 0:
                    return;

                case '%':
                    putc_f(putc_data, '%');
                    break;

                case 'p':
                    value = va_arg(args, uintptr_t);
                    int_itoa(tmpbuf, 16, value, 1, 2*sizeof(uintptr_t), 2*sizeof(uintptr_t), big, 1, 0, sign);
                    str = tmpbuf;
                    size_mod -= strlen(str);
                    while (*str) {
                        putc_f(putc_data, *str++);
                    }
                    break;

                case 'X':
                    big = 1;
                    /* fallthrough */
                case 'x':
                    switch (length_mod) {
                        case 8:
                            value = va_arg(args, uint64_t);
                            break;
                        case 9:
                            value = va_arg(args, uintmax_t);
                            break;
                        case 10:
                            value = va_arg(args, uintptr_t);
                            break;
                        case 11:
                            value = va_arg(args, ULONG);
                            break;
                        default:
                            value = va_arg(args, unsigned int);
                            break;
                    }
                    int_itoa(tmpbuf, 16, value, zero_pad, precision, size_mod, big, alternate_form, 0, sign);
                    str = tmpbuf;
                    size_mod -= strlen(str);
                    if (!leftalign)
                        while(size_mod-- > 0)
                            putc_f(putc_data, ' ');
                    while(*str) {
                        putc_f(putc_data, *str++);
                    }
                    if (leftalign)
                        while(size_mod-- > 0)
                            putc_f(putc_data, ' ');
                    break;

                case 'u':
                    switch (length_mod) {
                        case 8:
                            value = va_arg(args, uint64_t);
                            break;
                        case 9:
                            value = va_arg(args, uintmax_t);
                            break;
                        case 10:
                            value = va_arg(args, uintptr_t);
                            break;
                        case 11:
                            value = va_arg(args, ULONG);
                            break;
                        default:
                            value = va_arg(args, unsigned int);
                            break;
                    }
                    int_itoa(tmpbuf, 10, value, zero_pad, precision, size_mod, 0, alternate_form, 0, sign);
                    str = tmpbuf;
                    size_mod -= strlen(str);
                    if (!leftalign)
                        while(size_mod-- > 0)
                            putc_f(putc_data, ' ');
                    while(*str) {
                        putc_f(putc_data, *str++);
                    }
                    if (leftalign)
                        while(size_mod-- > 0)
                            putc_f(putc_data, ' ');
                    break;

                case 'd':
                case 'i':
                    switch (length_mod) {
                        case 8:
                            ivalue = va_arg(args, int64_t);
                            break;
                        case 9:
                            ivalue = va_arg(args, intmax_t);
                            break;
                        case 10:
                            ivalue = va_arg(args, intptr_t);
                            break;
                        case 11:
                            ivalue = va_arg(args, ULONG);
                            break;
                        default:
                            ivalue = va_arg(args, int);
                            break;
                    }
                    if (ivalue < 0)
                        int_itoa(tmpbuf, 10, -ivalue, zero_pad, precision, size_mod, 0, alternate_form, 1, sign);
                    else
                        int_itoa(tmpbuf, 10, ivalue, zero_pad, precision, size_mod, 0, alternate_form, 0, sign);
                    str = tmpbuf;
                    size_mod -= strlen(str);
                    if (!leftalign)
                        while(size_mod-- > 0)
                            putc_f(putc_data, ' ');
                    while(*str) {
                        putc_f(putc_data, *str++);
                    }
                    if (leftalign)
                        while(size_mod-- > 0)
                            putc_f(putc_data, ' ');
                    break;

                case 'o':
                    switch (length_mod) {
                        case 8:
                            value = va_arg(args, uint64_t);
                            break;
                        case 9:
                            value = va_arg(args, uintmax_t);
                            break;
                        case 10:
                            value = va_arg(args, uintptr_t);
                            break;
                        case 11:
                            value = va_arg(args, ULONG);
                            break;
                        default:
                            value = va_arg(args, uint32_t);
                            break;
                    }
                    int_itoa(tmpbuf, 8, value, zero_pad, precision, size_mod, 0, alternate_form, 0, sign);
                    str = tmpbuf;
                    size_mod -= strlen(str);
                    if (!leftalign)
                        while(size_mod-- > 0)
                            putc_f(putc_data, ' ');
                    while(*str) {
                        putc_f(putc_data, *str++);
                    }
                    if (leftalign)
                        while(size_mod-- > 0)
                            putc_f(putc_data, ' ');
                    break;

                case 'c':
                    putc_f(putc_data, va_arg(args, int));
                    break;

                case 's':
                    {
                        str = va_arg(args, char *);
                        do {
                            if (*str == 0)
                                break;
                            else
                                putc_f(putc_data, *str);
                            size_mod--;
                        } while(*str++ && --precision);
                        while (size_mod-- > 0)
                            putc_f(putc_data, ' ');
                    }
                    break;

                default:
                    putc_f(putc_data, c);
                    break;
            }
        }
    }
}

void putc_s(void *data, char c)
{
    char **ppchr = data;
    char *pchr = *ppchr;
    *pchr++ = c;
    *pchr = 0;
    *ppchr = pchr;
}

void _sprintf(char *buf, const char * restrict format, ...)
{
    va_list v;
    va_start(v, format);
    vkprintf_pc(putc_s, &buf, format, v);
    va_end(v);
}

ULONG update()
{
    APTR ssp = SuperState();

    static unsigned long long old_cnt = 0;
    static unsigned long long old_arm_cnt = 0;
    static unsigned long long old_m68k_cnt = 0;
    static unsigned long long old_idle = 0;
    static ULONG old_cmiss;
    static LONG old_ppc_state = PPCLOAD_PENDING;

    unsigned long long arm_cnt = getARMCount();
    unsigned long long m68k_cnt = getM68kCount();
    unsigned long long idle = HasIdle ? getM68kIdle() : 0;
    unsigned long long cnt = getCounter();

    ULONG cmiss = getCMiss() * 1000;
    ULONG cnt_speed = getCounterSpeed() / 1000000;
    ULONG jit_free = getJITFree();
    ULONG jit_total = getJITSize();
    ULONG jit_count = getJITCount();

    if (ssp)
        UserState(ssp);

    if (old_arm_cnt != 0 && old_m68k_cnt != 0 && cnt_speed != 0) {
        ULONG delta_arm = arm_cnt - old_arm_cnt;
        ULONG delta_m68k = m68k_cnt - old_m68k_cnt;
        ULONG delta_cnt = (cnt - old_cnt);
        ULONG delta_ticks = delta_cnt;
        ULONG delta_idle = idle - old_idle;
        ULONG gauge_max;
        ULONG delta_cmiss = cmiss - old_cmiss;

        ULONG mips_arm, mips_m68k, cmiss_ps;

        // Use divu directly. Doing that in C will make gcc pull 32-bit division for some reason
        asm volatile("divu.l %1, %0":"=d"(delta_cnt):"d"(cnt_speed),"0"(delta_cnt));
        if (delta_cnt == 0)
            delta_cnt = 1; /* avoid divu-by-zero below on a very fast poll tick */
        asm volatile("divu.l %1, %0":"=d"(mips_arm):"d"(delta_cnt),"0"(delta_arm));
        asm volatile("divu.l %1, %0":"=d"(mips_m68k):"d"(delta_cnt),"0"(delta_m68k));
        delta_cnt /= 1000;
        if (delta_cnt == 0)
            delta_cnt = 1;
        asm volatile("divu.l %1, %0":"=d"(cmiss_ps):"d"(delta_cnt),"0"(delta_cmiss));

        get(MIPS_ARM, MUIA_Gauge_Max, &gauge_max);
        if (mips_arm > gauge_max)
            set(MIPS_ARM, MUIA_Gauge_Max, mips_arm);
        set(MIPS_ARM, MUIA_Gauge_Current, mips_arm);

        get(MIPS_M68k, MUIA_Gauge_Max, &gauge_max);
        if (mips_m68k > gauge_max)
            set(MIPS_M68k, MUIA_Gauge_Max, mips_m68k);
        set(MIPS_M68k, MUIA_Gauge_Current, mips_m68k);

        /* The load of the 68k: the part of the time that was not spent in STOP */
        if (HasIdle && delta_ticks != 0)
        {
            ULONG idle_pc = (ULONG)(100.0 * (double)delta_idle / (double)delta_ticks + 0.5);

            set(Load_M68k, MUIA_Gauge_Current, idle_pc < 100 ? 100 - idle_pc : 0);
        }

        if (delta_arm != 0)
        {
            ULONG eff = (ULONG)(100.0 * (double)delta_m68k / (double)delta_arm);
            set(Effectiveness, MUIA_Gauge_Current, eff);
        }

        get(CacheMiss, MUIA_Gauge_Max, &gauge_max);
        if (cmiss_ps > gauge_max)
            set(CacheMiss, MUIA_Gauge_Max, cmiss_ps);
        set(CacheMiss, MUIA_Gauge_Current, cmiss_ps);

        get(JITCount, MUIA_Gauge_Max, &gauge_max);
        if (jit_count > gauge_max)
            set(JITCount, MUIA_Gauge_Max, jit_count);
        set(JITCount, MUIA_Gauge_Current, jit_count);
    }

    if (jit_total != 0)
    {
        ULONG jit_used = 100 * (jit_total - jit_free) / jit_total;
        set(JITUsage, MUIA_Gauge_Current, jit_used);
    }

    /* The PowerPC: its own process samples it (ppc.c), with its own clock */
    if (HasPPC)
    {
        struct PPCLoad load;
        LONG state = PPC_GetLoad(&load);
        ULONG gauge_max;

        if (state == PPCLOAD_VALID)
        {
            get(MIPS_PPC, MUIA_Gauge_Max, &gauge_max);
            if (load.pl_MIPS > gauge_max)
                set(MIPS_PPC, MUIA_Gauge_Max, load.pl_MIPS);
            set(MIPS_PPC, MUIA_Gauge_Current, load.pl_MIPS);
            set(Load_PPC, MUIA_Gauge_Current, load.pl_BusyKnown ? load.pl_Busy : 0);
        }
        else if (state == PPCLOAD_SILENT)
        {
            set(MIPS_PPC, MUIA_Gauge_Current, 0);
            set(Load_PPC, MUIA_Gauge_Current, 0);
        }

        /* The texts only when they change: a PowerPC core that is kept busy or
           lost does not answer, and its idle time is not counted by the first
           versions of Emu68 that have a PowerPC */
        if (state != PPCLOAD_PENDING && state != old_ppc_state)
        {
            BOOL valid = state == PPCLOAD_VALID;

            set(MIPS_PPC, MUIA_Gauge_InfoText, (ULONG)(valid ? "%ld MIPS" : "no answer"));
            set(Load_PPC, MUIA_Gauge_InfoText,
                (ULONG)(!valid ? "no answer" : load.pl_BusyKnown ? "%ld%%" : "unknown"));
            old_ppc_state = state;
        }
    }

    if (MailBox || MailboxBase)
    {
        ULONG temp = get_core_temperature();
        LONG volt = get_core_voltage();
        ULONG gauge_max;

        if (temp != 0)
        {
            ULONG temp_c = (temp + 500) / 1000;

            get(CoreTemp, MUIA_Gauge_Max, &gauge_max);
            if (temp_c > gauge_max)
                set(CoreTemp, MUIA_Gauge_Max, temp_c);
            set(CoreTemp, MUIA_Gauge_Current, temp_c);

            UpdateRange(&TempRange, temp_c);
            _sprintf(TempText, "%ld\xB0" "C   (min: %ld, max: %ld)",
                temp_c, TempRange.min, TempRange.max);
            set(CoreTemp, MUIA_Gauge_InfoText, (ULONG)TempText);
        }

        if (volt != 0)
        {
            ULONG volt_mv = (volt + 500) / 1000;

            get(CoreVolt, MUIA_Gauge_Max, &gauge_max);
            if (volt_mv > gauge_max)
                set(CoreVolt, MUIA_Gauge_Max, volt_mv);
            set(CoreVolt, MUIA_Gauge_Current, volt_mv);

            UpdateRange(&VoltRange, volt_mv);
            _sprintf(VoltText, "%ld mV   (min: %ld, max: %ld)", volt_mv, VoltRange.min, VoltRange.max);
            set(CoreVolt, MUIA_Gauge_InfoText, (ULONG)VoltText);
        }

        {
            ULONG flags;

            if (get_throttled(&flags))
            {
                char now[40], boot[40];

                FlagNames(now, flags & 0xf);
                FlagNames(boot, (flags >> 16) & 0xf);
                _sprintf(ThrottleText, "now: %s; since boot: %s", now, boot);
                set(ThrottleValue, MUIA_Text_Contents, (ULONG)ThrottleText);
            }
        }

        if (HasSupply)
        {
            ULONG mv = get_supply_voltage();

            if (mv != 0)
            {
                UpdateRange(&SupplyRange, mv);
                FormatSupply(mv);
                set(SupplyVolt, MUIA_Gauge_Current, mv);
                set(SupplyVolt, MUIA_Gauge_InfoText, (ULONG)SupplyText);
            }
        }

        /* Measured ARM clock, in MHz. The gauge's max starts at the firmware's
           reported ceiling (already reflects a config.txt overclock, not just
           the stock speed) and grows further if the live value ever exceeds
           it - same auto-grow rule as every other gauge above, so no fixed
           multiplier needs to be guessed for people running above spec */
        ULONG clock_mhz = get_clock_rate_measured(3) / 1000000;

        if (clock_mhz != 0)
        {
            get(ClockRate, MUIA_Gauge_Max, &gauge_max);
            if (clock_mhz > gauge_max)
                set(ClockRate, MUIA_Gauge_Max, clock_mhz);
            set(ClockRate, MUIA_Gauge_Current, clock_mhz);
        }
    }

    old_arm_cnt = arm_cnt;
    old_m68k_cnt = m68k_cnt;
    old_idle = idle;
    old_cnt = cnt;
    old_cmiss = cmiss;
}

struct Library *AslBase = NULL;

ULONG DoSavePreset()
{
    extern const char default_dir[];

    struct FileRequester *fr = AllocAslRequest(ASL_FileRequest, NULL);
    if (fr != NULL)
    {
        BOOL result = AslRequestTags(fr,
            ASLFR_TitleText, (ULONG)"Give preset a name...",
            ASLFR_DoSaveMode, TRUE,
            ASLFR_RejectIcons, TRUE,
            ASLFR_InitialDrawer, (ULONG)default_dir,
            TAG_DONE, 0UL
        );

        if (result)
        {
            struct Preset p;
            char *charptr;
            char *c;
            ULONG tmp;
            
            get(DebugMin, MUIA_String_Contents, (ULONG*)&charptr);
            p.pr_DebugStart = 0;
            c = charptr;
            while (*c) {
                p.pr_DebugStart <<= 4;
                if (*c >= '0' && *c <= '9')
                    p.pr_DebugStart |= (*c - '0') & 0xf;
                else if (*c >= 'A' && *c <= 'F')
                    p.pr_DebugStart |= (*c - 'A' + 10) & 0xf;
                else if (*c >= 'a' && *c <= 'f')
                    p.pr_DebugStart |= (*c - 'a' + 10) & 0xf;
                c++;
            }

            get(DebugMax, MUIA_String_Contents, (ULONG*)&charptr);
            p.pr_DebugEnd = 0;
            c = charptr;
            while (*c) {
                p.pr_DebugEnd <<= 4;
                if (*c >= '0' && *c <= '9')
                    p.pr_DebugEnd |= (*c - '0') & 0xf;
                else if (*c >= 'A' && *c <= 'F')
                    p.pr_DebugEnd |= (*c - 'A' + 10) & 0xf;
                else if (*c >= 'a' && *c <= 'f')
                    p.pr_DebugEnd |= (*c - 'a' + 10) & 0xf;
                c++;
            }

            p.pr_DebugFlag = 0;
            get(EnableDisasm, MUIA_Selected, &tmp);
            if (tmp) p.pr_DebugFlag |= DBGF_DISASM_ON;
            get(EnableDebug, MUIA_Selected, &tmp);
            if (tmp) p.pr_DebugFlag |= DBGF_DEBUG_ON;

            p.pr_JITFlags = 0;
            get(SlowCHIP, MUIA_Selected, &tmp);
            if (tmp) p.pr_JITFlags |= JITF_SLOW_CHIP;
            get(SlowDBF, MUIA_Selected, &tmp);
            if (tmp) p.pr_JITFlags |= JITF_SLOW_DBF;
            get(BlitWait, MUIA_Selected, &tmp);
            if (tmp) p.pr_JITFlags |= JITF_BLIT_WAIT;
            get(FastCache, MUIA_Selected, &tmp);
            if (tmp) p.pr_JITFlags |= JITF_FAST_CACHE;
            p.pr_JITFlags |= JITF_INTERP_VALID;
            get(Interpreter, MUIA_Selected, &tmp);
            if (tmp) p.pr_JITFlags |= JITF_INTERPRETER;
            get(SoftFlush, MUIA_Selected, &tmp);
            if (tmp) p.pr_JITFlags |= JITF_SOFT_FLUSH;
            get(CCRDepth, MUIA_Numeric_Value, &tmp);
            p.pr_CCRDepth = tmp;
            get(INSNDepth, MUIA_Numeric_Value, &tmp);
            p.pr_INSNDepth = tmp - 1;
            get(LoopCount, MUIA_Numeric_Value, &tmp);
            p.pr_InlineLoopCnt = tmp;
            get(SoftThresh, MUIA_Numeric_Value, &tmp);
            p.pr_SoftFlushThreshold = tmp;
            get(InlineRange, MUIA_Numeric_Value, &tmp);
            p.pr_InlineRange = (1 << tmp) - 1;
            
            SavePreset(&p, fr->fr_File, fr->fr_Drawer);
        }

        FreeAslRequest(fr);
    }

    return 0;
}

ULONG DoLoadPreset()
{
    extern const char default_dir[];

    struct FileRequester *fr = AllocAslRequest(ASL_FileRequest, NULL);
    if (fr != NULL)
    {
        BOOL result = AslRequestTags(fr,
            ASLFR_TitleText, (ULONG)"Open existing preset...",
            ASLFR_DoSaveMode, FALSE,
            ASLFR_RejectIcons, TRUE,
            ASLFR_InitialDrawer, (ULONG)default_dir,
            TAG_DONE, 0UL
        );

        if (result)
        {
            struct Preset p;
            char *charptr;
            char *c;
            ULONG tmp;

            if (LoadPreset(&p, fr->fr_File, fr->fr_Drawer))
            {
                char tmp_str[32];
                _sprintf(tmp_str, "%08lx", p.pr_DebugStart);
                set(DebugMin, MUIA_String_Contents, (ULONG)tmp_str);

                _sprintf(tmp_str, "%08lx", p.pr_DebugEnd);
                set(DebugMax, MUIA_String_Contents, (ULONG)tmp_str);

                if (p.pr_DebugFlag & DBGF_DEBUG_ON)
                    set(EnableDebug, MUIA_Selected, TRUE);
                else
                    set(EnableDebug, MUIA_Selected, FALSE);

                if (p.pr_DebugFlag & DBGF_DISASM_ON)
                    set(EnableDisasm, MUIA_Selected, TRUE);
                else
                    set(EnableDisasm, MUIA_Selected, FALSE);

                if (p.pr_JITFlags & JITF_INTERP_VALID)
                {
                    if (p.pr_JITFlags & JITF_INTERPRETER)
                        set(Interpreter, MUIA_Selected, TRUE);
                    else
                        set(Interpreter, MUIA_Selected, FALSE);
                }

                if (p.pr_JITFlags & JITF_FAST_CACHE)
                    set(FastCache, MUIA_Selected, TRUE);
                else
                    set(FastCache, MUIA_Selected, FALSE);

                if (p.pr_JITFlags & JITF_FAST_CACHE)
                    set(FastCache, MUIA_Selected, TRUE);
                else
                    set(FastCache, MUIA_Selected, FALSE);

                if (p.pr_JITFlags & JITF_SOFT_FLUSH)
                    set(SoftFlush, MUIA_Selected, TRUE);
                else
                    set(SoftFlush, MUIA_Selected, FALSE);

                if (p.pr_JITFlags & JITF_SLOW_CHIP)
                    set(SlowCHIP, MUIA_Selected, TRUE);
                else
                    set(SlowCHIP, MUIA_Selected, FALSE);

                if (p.pr_JITFlags & JITF_SLOW_DBF)
                    set(SlowDBF, MUIA_Selected, TRUE);
                else
                    set(SlowDBF, MUIA_Selected, FALSE);

                if (p.pr_JITFlags & JITF_BLIT_WAIT)
                    set(BlitWait, MUIA_Selected, TRUE);
                else
                    set(BlitWait, MUIA_Selected, FALSE);

                set(CCRDepth, MUIA_Numeric_Value, p.pr_CCRDepth);
                set(INSNDepth, MUIA_Numeric_Value, p.pr_INSNDepth + 1);
                set(LoopCount, MUIA_Numeric_Value, p.pr_InlineLoopCnt);
                set(SoftThresh, MUIA_Numeric_Value, p.pr_SoftFlushThreshold);

                for (int i=0; i <= 16; i++) {
                    if ((1 << i) > p.pr_InlineRange) {
                        set(InlineRange, MUIA_Numeric_Value, i);
                        break;
                    }
                }
            }
        }

        FreeAslRequest(fr);
    }

    return 0;
}

ULONG SliderDispatcher(REGARG(struct IClass *ic, "a0"), REGARG(Object *o, "a2"), REGARG(Msg message, "a1"))
{
    static char str[16];

    switch(message->MethodID)
    {
        case MUIM_Numeric_Stringify: {
            struct MUIP_Numeric_Stringify *m = (struct MUIP_Numeric_Stringify *)message;
            ULONG val = (1 << m->value) - 1;
            _sprintf(str, "%ld", val);
            return (ULONG)str;
        }
        default: return DoSuperMethodA(ic, o, message);
    }
}

ULONG UpdaterDispatcher(REGARG(struct IClass *ic, "a0"), REGARG(Msg message, "a1"), REGARG(Object *o, "a2"))
{
    ULONG *mId = (ULONG *)message;

    if (*mId == 0xdeadbeef) {
        update();
        return 0;
    }
    else
        return DoSuperMethodA(ic, o, message);
}

/* Custom Area subclass drawing the About-page emu logo straight from a compiled-in
   1bpp mask (see emulogo.c) - avoids relying on datatypes.library/Dtpic, whose
   picture remapping showed the transparent silhouette as black-on-black. At its
   current (150x150) size the plain silhouette already looks clean, so no
   antialiasing or emboss is applied */
ULONG EmuLogoDispatcher(REGARG(struct IClass *ic, "a0"), REGARG(Object *o, "a2"), REGARG(Msg message, "a1"))
{
    switch (message->MethodID)
    {
        case MUIM_AskMinMax: {
            struct MUIP_AskMinMax *m = (struct MUIP_AskMinMax *)message;
            ULONG rc = DoSuperMethodA(ic, o, message);

            m->MinMaxInfo->MinWidth  += EMULOGO_WIDTH;
            m->MinMaxInfo->MinHeight += EMULOGO_HEIGHT;
            m->MinMaxInfo->DefWidth  += EMULOGO_WIDTH;
            m->MinMaxInfo->DefHeight += EMULOGO_HEIGHT;
            m->MinMaxInfo->MaxWidth  += EMULOGO_WIDTH;
            m->MinMaxInfo->MaxHeight += EMULOGO_HEIGHT;

            return rc;
        }

        case MUIM_Draw: {
            struct MUI_RenderInfo *mri;
            struct RastPort *rp;
            LONG ox, oy;
            int x, y;

            DoSuperMethodA(ic, o, message);

            mri = muiRenderInfo(o);
            rp = mri->mri_RastPort;
            ox = _mleft(o);
            oy = _mtop(o);

            SetAPen(rp, mri->mri_Pens[MPEN_TEXT]);

            for (y = 0; y < EMULOGO_HEIGHT; y++)
            {
                const UBYTE *row = &EmuLogoMask[y * EMULOGO_ROWBYTES];

                for (x = 0; x < EMULOGO_WIDTH; x++)
                {
                    if (row[x >> 3] & (0x80 >> (x & 7)))
                        WritePixel(rp, ox + x, oy + y);
                }
            }

            return 0;
        }

        default:
            return DoSuperMethodA(ic, o, message);
    }
}

ULONG ChangeINSNDepth()
{
    ULONG insnDepth;

    get(INSNDepth, MUIA_Numeric_Value, &insnDepth);

    APTR ssp = SuperState();

    setINSN_DEPTH(insnDepth);

    if (ssp)
        UserState(ssp);
    
    return 0;
}

ULONG ChangeLOOPCount()
{
    ULONG value;

    get(LoopCount, MUIA_Numeric_Value, &value);

    APTR ssp = SuperState();

    setLOOP_COUNT(value);

    if (ssp)
        UserState(ssp);
    
    return 0;
}

ULONG ChangeInlineRange()
{
    ULONG value;

    get(InlineRange, MUIA_Numeric_Value, &value);

    value = (1 << value) - 1;

    APTR ssp = SuperState();

    setINLINE_RANGE(value);

    if (ssp)
        UserState(ssp);
    
    return 0;
}

ULONG ChangeSoftFlush()
{
    ULONG value;

    get(SoftFlush, MUIA_Selected, &value);

    APTR ssp = SuperState();

    setSOFT_FLUSH(value);

    if (ssp)
        UserState(ssp);
    
    return 0;
}

ULONG ChangeSoftThresh()
{
    ULONG value;

    get(SoftThresh, MUIA_Numeric_Value, &value);

    APTR ssp = SuperState();

    setSOFT_THRESH(value);

    if (ssp)
        UserState(ssp);
    
    return 0;
}

ULONG ChangeInterpreter()
{
    ULONG value;

    get(Interpreter, MUIA_Selected, &value);

    APTR ssp = SuperState();

    setINTERPRETER(value);

    if (ssp)
        UserState(ssp);
    
    return 0;
}

ULONG ChangeFastCache()
{
    ULONG value;

    get(FastCache, MUIA_Selected, &value);

    APTR ssp = SuperState();

    setCACHE_IE(value);

    if (ssp)
        UserState(ssp);
    
    return 0;
}

ULONG ChangeSlowCHIP()
{
    ULONG value;

    get(SlowCHIP, MUIA_Selected, &value);

    APTR ssp = SuperState();

    setSLOWDOWN_CHIP(value);
    
    if (ssp)
        UserState(ssp);
    
    return 0;
}

ULONG ChangeSlowDBF()
{
    ULONG value;

    get(SlowDBF, MUIA_Selected, &value);

    APTR ssp = SuperState();

    setSLOWDOWN_DBF(value);
    
    if (ssp)
        UserState(ssp);
    
    return 0;
}

ULONG ChangeBlitWait()
{
    ULONG value;

    get(BlitWait, MUIA_Selected, &value);

    APTR ssp = SuperState();

    setBLIT_WAIT(value);
    
    if (ssp)
        UserState(ssp);
    
    return 0;
}

ULONG ChangeCCRDepth()
{
    ULONG ccrDepth;

    get(CCRDepth, MUIA_Numeric_Value, &ccrDepth);

    APTR ssp = SuperState();

    setCCR_DEPTH(ccrDepth);

    if (ssp)
        UserState(ssp);
    
    return 0;
}

ULONG DoFlushCache()
{
    ULONG value;

    get(FastCache, MUIA_Selected, &value);

    APTR ssp = SuperState();

    asm volatile("cinva ic":::"memory");

    if (ssp)
        UserState(ssp);
    
    return 0;
}

ULONG UpdateDebugLo()
{
    ULONG tmp;
    char *c;
    char *debug_low;

    get(DebugMin, MUIA_String_Contents, (ULONG*)&debug_low);

    tmp = 0;
    c = debug_low;
    while (*c) {

        tmp = tmp << 4;

        if (*c >= '0' && *c <= '9')
            tmp |= (*c - '0') & 0xf;
        else if (*c >= 'A' && *c <= 'F')
            tmp |= (*c - 'A' + 10) & 0xf;
        else if (*c >= 'a' && *c <= 'f')
            tmp |= (*c - 'a' + 10) & 0xf;
        
        c++;
    }

    APTR ssp = SuperState();
    setDEBUG_LOW(tmp);
    if (ssp)
        UserState(ssp);
}

ULONG UpdateDebugHi()
{
    ULONG tmp;
    char *c;
    char *debug_high;

    get(DebugMax, MUIA_String_Contents, (ULONG*)&debug_high);

    tmp = 0;
    c = debug_high;
    while (*c) {

        tmp = tmp << 4;

        if (*c >= '0' && *c <= '9')
            tmp |= (*c - '0') & 0xf;
        else if (*c >= 'A' && *c <= 'F')
            tmp |= (*c - 'A' + 10) & 0xf;
        else if (*c >= 'a' && *c <= 'f')
            tmp |= (*c - 'a' + 10) & 0xf;
        
        c++;
    }

    APTR ssp = SuperState();
    setDEBUG_HIGH(tmp);
    if (ssp)
        UserState(ssp);
}

ULONG ChangeDebugEnable()
{
    ULONG value;

    get(EnableDebug, MUIA_Selected, &value);

    APTR ssp = SuperState();

    setDEBUG_EN(value);

    if (ssp)
        UserState(ssp);
    
    return 0;
}

ULONG ChangeDebugDisasm()
{
    ULONG value;

    get(EnableDisasm, MUIA_Selected, &value);

    APTR ssp = SuperState();

    setDEBUG_DISASM(value);

    if (ssp)
        UserState(ssp);
    
    return 0;
}

ULONG ResetToDefaults()
{
    set(DebugMin, MUIA_String_Contents, (ULONG)"00000000");
    set(DebugMax, MUIA_String_Contents, (ULONG)"ffffffff");
    set(EnableDebug, MUIA_Selected, FALSE);
    set(EnableDisasm, MUIA_Selected, FALSE);
    set(SlowCHIP, MUIA_Selected, FALSE);
    set(SlowDBF, MUIA_Selected, FALSE);
    set(BlitWait, MUIA_Selected, FALSE);
    set(FastCache, MUIA_Selected, TRUE);
    set(SoftFlush, MUIA_Selected, TRUE);
    set(CCRDepth, MUIA_Numeric_Value, 20);
    set(INSNDepth, MUIA_Numeric_Value, 256);
    set(LoopCount, MUIA_Numeric_Value, 8);
    set(SoftThresh, MUIA_Numeric_Value, 500);
    set(InlineRange, MUIA_Numeric_Value, 13);

    return 0;
}

/* Best-effort: asks every mounted volume to write back cached modifications
   (e.g. delayed writes on PFS/SFS). Failures are silently ignored, since
   ACTION_FLUSH is not guaranteed to be honored by every file system.
   From Emu68Reboot's FlushPendingDiskWrites() */
static void FlushPendingDiskWrites(void)
{
    struct DosList *dol;

    dol = LockDosList(LDF_VOLUMES | LDF_READ);

    while ((dol = NextDosEntry(dol, LDF_VOLUMES | LDF_READ)))
    {
        if (dol->dol_Task)
            DoPkt(dol->dol_Task, ACTION_FLUSH, 0, 0, 0, 0, 0);
    }

    UnLockDosList(LDF_VOLUMES | LDF_READ);
}

/* Polls every mounted volume until none report ID_VALIDATING, i.e. any
   ongoing write/validation has finished. From Emu68Reboot's
   WaitForDiskActivity() (its CTRL_C early-out is dropped here: there is no
   Shell process to send a break signal to a GUI button click) */
static void WaitForDiskActivity(void)
{
    for (;;)
    {
        struct DosList *dol;
        BOOL busy = FALSE;

        dol = LockDosList(LDF_VOLUMES | LDF_READ);

        while ((dol = NextDosEntry(dol, LDF_VOLUMES | LDF_READ)))
        {
            if (dol->dol_Task)
            {
                struct InfoData info;

                if (DoPkt(dol->dol_Task, ACTION_DISK_INFO, MKBADDR(&info), 0, 0, 0, 0))
                {
                    if (info.id_DiskState == ID_VALIDATING)
                    {
                        busy = TRUE;
                        break;
                    }
                }
            }
        }

        UnLockDosList(LDF_VOLUMES | LDF_READ);

        if (!busy)
            return;

        Delay(50);
    }
}

/* Confirms with the user, flushes and waits for disk activity to settle,
   then triggers a full Raspberry Pi firmware reboot (reboot_rpi_firmware()
   in mbox.c) - never returns if confirmed */
ULONG DoRebootRPi()
{
    if (MUI_Request(app, MainWindow, 0,
        "Reboot",
        "Reboot|Cancel",
        "This will reboot your Raspberry Pi firmware, Emu68 will restart completely.\nAll pending disk operations will be flushed before rebooting."))
    {
        if (!can_reboot_rpi_firmware())
        {
            MUI_Request(app, MainWindow, 0, "Reboot", "Cancel",
                "The watchdog of this board was not found in the device tree:\nthe Raspberry Pi cannot be rebooted from here.");
            return 0;
        }

        Delay(50);
		FlushPendingDiskWrites();
        WaitForDiskActivity();
        Delay(50);
        reboot_rpi_firmware(FALSE);
    }

    return 0;
}

/* Rebuilds CPUGroup's member list from scratch in canonical order, keeping
   only the rows whose "Edit" menu checkbox is on. Removing every row first
   and re-adding the visible ones (rather than leaving untouched rows alone)
   guarantees the on-screen order never drifts, since OM_ADDMEMBER always
   appends at the end of the list. "all" puts every row back, whatever the
   menu says: a row that is not in the group is not disposed with it */
static void SetCPURows(BOOL all)
{
    ULONG show68k, showPPC, showARM, showEff;
    BOOL show68kLoad, showPPCLoad;

    get(MenuShow68k, MUIA_Menuitem_Checked, &show68k);
    get(MenuShowPPC, MUIA_Menuitem_Checked, &showPPC);
    get(MenuShowARM, MUIA_Menuitem_Checked, &showARM);
    get(MenuShowEff, MUIA_Menuitem_Checked, &showEff);

    /* no PowerPC: no PPC row; no idle time counted: no load row for the 68k */
    showPPC = showPPC && HasPPC;
    show68kLoad = show68k && HasIdle;
    showPPCLoad = showPPC;

    if (all)
        show68k = showPPC = showARM = showEff = show68kLoad = showPPCLoad = TRUE;

    DoMethod(CPUGroup, MUIM_Group_InitChange);

    DoMethod(CPUGroup, OM_REMMEMBER, (ULONG)Label68k);
    DoMethod(CPUGroup, OM_REMMEMBER, (ULONG)MIPS_M68k);
    DoMethod(CPUGroup, OM_REMMEMBER, (ULONG)Label68kLoad);
    DoMethod(CPUGroup, OM_REMMEMBER, (ULONG)Load_M68k);
    DoMethod(CPUGroup, OM_REMMEMBER, (ULONG)LabelPPC);
    DoMethod(CPUGroup, OM_REMMEMBER, (ULONG)MIPS_PPC);
    DoMethod(CPUGroup, OM_REMMEMBER, (ULONG)LabelPPCLoad);
    DoMethod(CPUGroup, OM_REMMEMBER, (ULONG)Load_PPC);
    DoMethod(CPUGroup, OM_REMMEMBER, (ULONG)LabelARM);
    DoMethod(CPUGroup, OM_REMMEMBER, (ULONG)MIPS_ARM);
    DoMethod(CPUGroup, OM_REMMEMBER, (ULONG)LabelEff);
    DoMethod(CPUGroup, OM_REMMEMBER, (ULONG)Effectiveness);

    if (show68k)
    {
        DoMethod(CPUGroup, OM_ADDMEMBER, (ULONG)Label68k);
        DoMethod(CPUGroup, OM_ADDMEMBER, (ULONG)MIPS_M68k);
    }

    if (show68kLoad)
    {
        DoMethod(CPUGroup, OM_ADDMEMBER, (ULONG)Label68kLoad);
        DoMethod(CPUGroup, OM_ADDMEMBER, (ULONG)Load_M68k);
    }

    if (showPPC)
    {
        DoMethod(CPUGroup, OM_ADDMEMBER, (ULONG)LabelPPC);
        DoMethod(CPUGroup, OM_ADDMEMBER, (ULONG)MIPS_PPC);
    }

    if (showPPCLoad)
    {
        DoMethod(CPUGroup, OM_ADDMEMBER, (ULONG)LabelPPCLoad);
        DoMethod(CPUGroup, OM_ADDMEMBER, (ULONG)Load_PPC);
    }

    if (showARM)
    {
        DoMethod(CPUGroup, OM_ADDMEMBER, (ULONG)LabelARM);
        DoMethod(CPUGroup, OM_ADDMEMBER, (ULONG)MIPS_ARM);
    }

    if (showEff)
    {
        DoMethod(CPUGroup, OM_ADDMEMBER, (ULONG)LabelEff);
        DoMethod(CPUGroup, OM_ADDMEMBER, (ULONG)Effectiveness);
    }

    DoMethod(CPUGroup, MUIM_Group_ExitChange);
}

ULONG RebuildCPURows()
{
    SetCPURows(FALSE);

    return 0;
}

/* Compact mode: pull CPUFrame out of the Status page and float it directly in
   the window, hiding TabGroup entirely (every other frame and every other
   tab). Leaving compact mode puts TabGroup back and rebuilds StatusPageGroup
   in its original order, since OM_ADDMEMBER always appends at the end -
   same InitChange/ExitChange + REMMEMBER/ADDMEMBER technique as
   RebuildCPURows(), just one level higher in the object tree */
ULONG ToggleCompactMode()
{
    ULONG compact;

    get(MenuCompactMode, MUIA_Menuitem_Checked, &compact);

    if (compact)
    {
        DoMethod(StatusPageGroup, MUIM_Group_InitChange);
        DoMethod(StatusPageGroup, OM_REMMEMBER, (ULONG)CPUFrame);
        DoMethod(StatusPageGroup, MUIM_Group_ExitChange);

        DoMethod(MainContentGroup, MUIM_Group_InitChange);
        DoMethod(MainContentGroup, OM_REMMEMBER, (ULONG)TabGroup);
        DoMethod(MainContentGroup, OM_ADDMEMBER, (ULONG)CPUFrame);
        DoMethod(MainContentGroup, MUIM_Group_ExitChange);

        /* Keep the frame border, just drop its title while floating alone */
        set(CPUFrame, MUIA_FrameTitle, (ULONG)NULL);
    }
    else
    {
        DoMethod(MainContentGroup, MUIM_Group_InitChange);
        DoMethod(MainContentGroup, OM_REMMEMBER, (ULONG)CPUFrame);
        DoMethod(MainContentGroup, OM_ADDMEMBER, (ULONG)TabGroup);
        DoMethod(MainContentGroup, MUIM_Group_ExitChange);

        set(CPUFrame, MUIA_FrameTitle, (ULONG)"CPU");

        DoMethod(StatusPageGroup, MUIM_Group_InitChange);
        DoMethod(StatusPageGroup, OM_REMMEMBER, (ULONG)RPiFrame);
        DoMethod(StatusPageGroup, OM_REMMEMBER, (ULONG)StatusSpacer);
        DoMethod(StatusPageGroup, OM_REMMEMBER, (ULONG)CacheFrame);
        DoMethod(StatusPageGroup, OM_ADDMEMBER, (ULONG)CPUFrame);
        DoMethod(StatusPageGroup, OM_ADDMEMBER, (ULONG)RPiFrame);
        DoMethod(StatusPageGroup, OM_ADDMEMBER, (ULONG)StatusSpacer);
        DoMethod(StatusPageGroup, OM_ADDMEMBER, (ULONG)CacheFrame);
        DoMethod(StatusPageGroup, MUIM_Group_ExitChange);
    }

    return 0;
}

/* "About EmuControl" menu item: leave Compact mode first if active, since
   TabGroup (and every tab, About included) is detached from the window
   while compact - otherwise switching ActivePage would have no visible
   effect. Unchecking MenuCompactMode fires its own existing Notify/hook,
   which does the actual CPUFrame/TabGroup swap */
ULONG ShowAboutTab()
{
    ULONG compact;

    get(MenuCompactMode, MUIA_Menuitem_Checked, &compact);

    if (compact)
        set(MenuCompactMode, MUIA_Menuitem_Checked, FALSE);

    set(TabGroup, MUIA_Group_ActivePage, 4);

    return 0;
}

struct Hook hook_INSNDepth = {
    .h_Entry = ChangeINSNDepth
};

struct Hook hook_LoopCount = {
    .h_Entry = ChangeLOOPCount
};

struct Hook hook_InlineRange = {
    .h_Entry = ChangeInlineRange
};

struct Hook hook_SoftFlush = {
    .h_Entry = ChangeSoftFlush
};

struct Hook hook_EnableDebug = {
    .h_Entry = ChangeDebugEnable
};

struct Hook hook_UpdateDebugLo = {
    .h_Entry = UpdateDebugLo
};

struct Hook hook_UpdateDebugHi = {
    .h_Entry = UpdateDebugHi
};

struct Hook hook_EnableDisasm = {
    .h_Entry = ChangeDebugDisasm
};

struct Hook hook_SoftThresh = {
    .h_Entry = ChangeSoftThresh
};

struct Hook hook_Interpreter = {
    .h_Entry = ChangeInterpreter
};

struct Hook hook_FastCache = {
    .h_Entry = ChangeFastCache
};

struct Hook hook_FlushCache = {
    .h_Entry = DoFlushCache
};

struct Hook hook_SlowCHIP = {
    .h_Entry = ChangeSlowCHIP
};

struct Hook hook_CCRDepth = {
    .h_Entry = ChangeCCRDepth
};

struct Hook hook_SlowDBF = {
    .h_Entry = ChangeSlowDBF
};

struct Hook hook_BlitWait = {
    .h_Entry = ChangeBlitWait
};

struct Hook hook_ResetToDefaults = {
    .h_Entry = ResetToDefaults
};

struct Hook hook_RebootRPi = {
    .h_Entry = DoRebootRPi
};

struct Hook hook_ShowAboutTab = {
    .h_Entry = ShowAboutTab
};

struct Hook hook_RebuildCPURows = {
    .h_Entry = RebuildCPURows
};

struct Hook hook_ToggleCompactMode = {
    .h_Entry = ToggleCompactMode
};

struct Hook hook_SavePreset = {
    .h_Entry = DoSavePreset
};

struct Hook hook_LoadPreset = {
    .h_Entry = DoLoadPreset
};

BOOL previewOnly;

static CONST_STRPTR RegisterTitles[] = { "Status", "JIT", "Debug", "System", "About", NULL };

/* Fixed-width label for the Status page: forces every row's label column to the
   same width (the widest label, "Effectiveness:"), since each stat block is now
   its own GroupFrame/ColGroup and can no longer share column sizing with the others.
   The width is the one of the CPU frame (cpuLabelWidth, see CPULabel below): a
   padded FixWidthTxt sample gave another width, and the columns did not line up */
#define StatusLabel(text) TextObject, \
    MUIA_Font, MUIV_Font_Button, \
    MUIA_Text_Contents, (ULONG)(text), \
    MUIA_Text_PreParse, (ULONG)MUIX_R, \
    MUIA_FixWidth, cpuLabelWidth, \
    End

/* CPU frame label: fixed width computed once in MUIMain() via TextLength()
   against the real font (cpuLabelWidth), instead of a padded FixWidthTxt
   sample - shared by both the normal Status page layout and compact mode,
   since CPUGroup is the same live object in both */
#define CPULabel(text) TextObject, \
    MUIA_Font, MUIV_Font_Button, \
    MUIA_Text_Contents, (ULONG)(text), \
    MUIA_Text_PreParse, (ULONG)MUIX_R, \
    MUIA_FixWidth, cpuLabelWidth, \
    End

/* Fixed-width label for the System page, same rationale as StatusLabel */
#define InfoLabel(text) TextObject, \
    MUIA_Font, MUIV_Font_Button, \
    MUIA_Text_Contents, (ULONG)(text), \
    MUIA_Text_PreParse, (ULONG)MUIX_R, \
    MUIA_FixWidthTxt, (ULONG)"Serial-number:", \
    End

/* Read-only value field for the System page - framed like a disabled string gadget */
#define InfoValue(text) TextObject, \
    TextFrame, \
    MUIA_Background, MUII_TextBack, \
    MUIA_Text_Contents, (ULONG)(text), \
    End

/* Layout of the devicetree "/emu68"/"version" property, see Emu68Version */
struct Emu68VersionStruct {
    ULONG ver_major;
    ULONG ver_minor;
    ULONG ver_patch;
};

/* Reads the running Emu68 core's version from the devicetree, as Emu68Version does */
static void GetEmu68VersionLine(char *buf)
{
    APTR DeviceTreeBase = OpenResource("devicetree.resource");
    APTR key;

    _sprintf(buf, "Emu68 (version unavailable)");

    if (DeviceTreeBase && (key = DT_OpenKey("/emu68")))
    {
        APTR prop = DT_FindProperty(key, "idstring");
        APTR vprop = DT_FindProperty(key, "version");

        /* "$VER: Emu68 1.1.0-beta.2 (20.12.2026) git:08bb00d,dirty": the version
           and the date, then the git hash on a line of its own */
        if (prop && DT_GetPropValue(prop))
        {
            CONST_STRPTR id = DT_GetPropValue(prop);
            char version[48], git[40];
            ULONG n = 0, g = 0;

            git[0] = 0;

            if (id[0] == '$' && id[1] == 'V' && id[2] == 'E' && id[3] == 'R' && id[4] == ':')
                id += 5;
            while (*id == ' ') id++;
            if (id[0] == 'E' && id[1] == 'm' && id[2] == 'u' && id[3] == '6' && id[4] == '8')
                id += 5;
            while (*id == ' ') id++;

            while (*id && n < sizeof(version) - 1)
            {
                if (id[0] == ' ' && id[1] == 'g' && id[2] == 'i' && id[3] == 't' && id[4] == ':')
                {
                    id++;
                    while (*id && g < sizeof(git) - 1)
                        git[g++] = *id++;
                    break;
                }
                version[n++] = *id++;
            }

            version[n] = 0;
            git[g] = 0;

            if (n != 0)
            {
                if (git[0])
                    _sprintf(buf, "Emu68 version %s\n\33c%s", version, git);
                else
                    _sprintf(buf, "Emu68 version %s", version);
                vprop = NULL;
            }
        }

        if (vprop && DT_GetPropValue(vprop) && DT_GetPropLen(vprop) >= sizeof(struct Emu68VersionStruct))
        {
            struct Emu68VersionStruct *ver = (struct Emu68VersionStruct *)DT_GetPropValue(vprop);

            _sprintf(buf, "Emu68 version %ld.%ld.%ld", ver->ver_major, ver->ver_minor, ver->ver_patch);
        }

        DT_CloseKey(key);
    }
}

/* Generic devicetree string property reader, as used throughout Emu68About */
static CONST_STRPTR GetDTString(CONST_STRPTR path, CONST_STRPTR name, CONST_STRPTR fallback)
{
    APTR DeviceTreeBase = OpenResource("devicetree.resource");
    APTR key;
    CONST_STRPTR value = fallback;

    if (DeviceTreeBase && (key = DT_OpenKey(path)))
    {
        APTR prop = DT_FindProperty(key, name);

        if (prop)
        {
            CONST_STRPTR found = DT_GetPropValue(prop);
            if (found)
                value = found;
        }

        DT_CloseKey(key);
    }

    return value;
}

/* Formats a byte size as "N.NN unit", same integer-only scaling as Emu68About's PrintSize() */
static void FormatSize(char *buf, ULONG bytes)
{
    static const char *units[] = { "B", "KB", "MB", "GB" };
    ULONG frac = 0;
    int unit = 0;

    while (bytes >= 1024 && unit < 3)
    {
        frac = bytes & 1023;
        bytes >>= 10;
        unit++;
    }

    frac = (frac * 100) / 1024;

    _sprintf(buf, "%ld.%02ld %s", bytes, frac, units[unit]);
}

/* Formats a Hz value as "N.N unit", same integer-only scaling as Emu68About's GetFrequency() */
static void FormatFrequency(char *buf, ULONG hz)
{
    static const char *units[] = { "Hz", "KHz", "MHz", "GHz" };
    ULONG frac = 0;
    int unit = 0;

    while (hz >= 1000 && unit < 3)
    {
        frac = hz % 1000;
        hz /= 1000;
        unit++;
    }

    frac /= 100;

    _sprintf(buf, "%ld.%ld %s", hz, frac, units[unit]);
}

/* Same integer-only whole-unit size formatter as FormatSize, but without
   decimals - used for the compact "Memory size" line on the System page */
static void FormatSizeWhole(char *buf, ULONG bytes)
{
    static const char *units[] = { "B", "KB", "MB", "GB" };
    int unit = 0;

    while (bytes >= 1024 && unit < 3)
    {
        bytes >>= 10;
        unit++;
    }

    _sprintf(buf, "%ld %s", bytes, units[unit]);
}

/* Formats a byte size as "N.NN GB" specifically (used for the RPi total on
   the System page). Avoids the *100 overflow a naive "remainder*100/1GB"
   would hit in 32-bit math by dividing the 1GB divisor down instead */
static void FormatMemoryGB(char *buf, ULONG bytes)
{
    ULONG whole = bytes / (1024UL * 1024 * 1024);
    ULONG remainder = bytes % (1024UL * 1024 * 1024);
    ULONG frac = remainder / 10737419; /* (1<<30)/100, rounded */

    _sprintf(buf, "%ld.%02ld GB", whole, frac);
}

/* 64-bit-by-32-bit unsigned division using the 68020+/68040 extended divu.l,
   the same single instruction as Emu68Info's asm_div64() */
static ULONG Div64(ULONG lo, ULONG hi, ULONG divisor)
{
    asm volatile("divu.l %2,%1:%0" : "+d"(lo), "+d"(hi) : "d"(divisor));
    return lo;
}

/* Elapsed time since the JIT's free-running counter started, reusing the same
   movec counter/frequency EmuControl already reads for the MIPS gauges -
   equivalent to Emu68Info's GetBootTime()/GetBootTime2(), no extra asm needed */
static void GetUptimeLine(char *buf)
{
    APTR ssp;
    unsigned long long cnt;
    ULONG freq;
    ULONG seconds, h, m, s;

    ssp = SuperState();
    cnt = getCounter();
    freq = getCounterSpeed();
    if (ssp)
        UserState(ssp);

    seconds = freq ? Div64((ULONG)cnt, (ULONG)(cnt >> 32), freq) : 0;

    h = seconds / 3600;
    s = seconds % 3600;
    m = s / 60;
    s = s % 60;

    _sprintf(buf, "%ldh %ldm %lds (%ld secs)", h, m, s, seconds);
}

/* VC4 firmware build date, converted from Unix to Amiga epoch as Emu68About's GetFirmware() does */
static void GetFirmwareDateLine(char *buf)
{
    ULONG seconds = get_firmware_revision();
    struct DateTime dt;
    UBYTE strDate[LEN_DATSTRING];
    UBYTE strTime[LEN_DATSTRING];

    _sprintf(buf, "unavailable");

    if (seconds != 0)
    {
        seconds -= 252460800; /* Unix epoch (1970) -> Amiga epoch (1978) */

        dt.dat_Format  = FORMAT_DEF;
        dt.dat_Flags   = 0;
        dt.dat_StrDay  = NULL;
        dt.dat_StrDate = strDate;
        dt.dat_StrTime = strTime;
        dt.dat_Stamp.ds_Days   = seconds / (24 * 60 * 60);
        dt.dat_Stamp.ds_Minute = (seconds % (24 * 60 * 60)) / 60;
        dt.dat_Stamp.ds_Tick   = (seconds % 60) * 50;

        if (DateToStr(&dt))
            _sprintf(buf, "%s %s", strDate, strTime);
    }
}

/* Text fields for the System page's single "Information" block */
struct SystemPageInfo {
    char variant[64];
    char model[64];
    char revision[32];
    char chipset[32];
    char manufacturer[32];
    char processor[64];
    char memory[64];
    char frame[48];
    char firmware[40];
    char uptime[48];
    char serial[24];
    char mac[24];
};

/* Decodes the mailbox board revision word and gathers every System page field,
   following Emu68Info's GetBoard() bit layout and lookup tables */
static void GetSystemPageInfo(struct SystemPageInfo *info)
{
    static const char *boardType[] = {
        "1 Model A", "1 Model B", "1 Model A Plus", "1 Model B Plus",
        "2 Model B", "Alpha", "Compute Module 1", "2 Model A",
        "3 Model B", "Zero", "Compute Module 3", "Unknown",
        "Zero W", "3 Model B Plus", "3 Model A Plus", "Unknown",
        "Compute Module 3 Plus", "4 Model B", "Zero 2 W", "400",
        "Compute Module 4", "Compute Module 4S", "Unknown", "5 Model B",
        "Compute Module 5", "500", "Compute Module 5 Lite", "Compute Module 0",
    };
    static const char *chipsetName[] = {
        "BCM2835 (VC4)", "BCM2836 (VC4)", "BCM2837 (VC4)",
        "BCM2711 (VC6)", "BCM2712 (VC7)", "Unknown",
    };
    static const char *manufacturerName[] = {
        "Sony UK", "Egoman", "Embest", "Sony Japan", "Embest", "Stadium", "Unknown",
    };

    CONST_STRPTR variant = GetDTString("/emu68", "variant", "unknown");
    CONST_STRPTR cpu = GetDTString("/cpus/cpu@0", "compatible", "unknown");

    ULONG rev = get_board_revision();
    ULONG manufacturer = (rev >> 16) & 0xf;
    ULONG processor = (rev >> 12) & 0xf;
    ULONG type = (rev >> 4) & 0xff;
    ULONG revision = rev & 0xf;

    ULONG hi, lo;
    char sizeRPI[16], sizeGPU[16];
    char freqStr[24];

    _sprintf(info->variant, "%s", variant);

    _sprintf(info->revision, "%lx (id: %ld)", rev & 0x00ffffff, type);

    _sprintf(info->model, "Raspberry Pi %s Rev 1.%ld",
        type < sizeof(boardType) / sizeof(boardType[0]) ? boardType[type] : "Unknown", revision);

    _sprintf(info->chipset, "%s", processor < 6 ? chipsetName[processor] : chipsetName[5]);

    _sprintf(info->manufacturer, "%s", manufacturer < 7 ? manufacturerName[manufacturer] : manufacturerName[6]);

    FormatFrequency(freqStr, get_clock_rate(3));
    _sprintf(info->processor, "%s @ %s", cpu, freqStr);

    {
        /* AvailMem(MEMF_FAST|MEMF_TOTAL) reflects what Emu68 actually handed
           to AmigaOS (i.e. board RAM minus the GPU carve-out minus whatever
           Emu68's own kernel reserves for itself) - close to the truth and,
           unlike the mailbox ARM_MEMORY tag, doesn't undercount versus the
           board's real total (e.g. it showed 1GB total on a board whose
           revision code decodes to an actual 2GB board) */
        ULONG rpiTotal = AvailMem(MEMF_FAST | MEMF_TOTAL);
        ULONG vcMem = get_vc_memory_size();

        FormatMemoryGB(sizeRPI, rpiTotal);
        FormatSizeWhole(sizeGPU, vcMem);
    }
    {
        /* bits 20-22 of the revision code: the RAM of the board, as sold */
        static const char *boardRam[] = { "256 MB", "512 MB", "1 GB", "2 GB", "4 GB", "8 GB", "16 GB", "?" };

        _sprintf(info->memory, "RAM %s, System %s, GPU %s", boardRam[(rev >> 20) & 7], sizeRPI, sizeGPU);
    }

    {
        ULONG fbWidth, fbHeight;

        get_framebuffer_size(&fbWidth, &fbHeight);
        FormatFrequency(freqStr, get_clock_rate_measured(9));
        _sprintf(info->frame, "%ld x %ld @ %s", fbWidth, fbHeight, freqStr);
    }

    GetFirmwareDateLine(info->firmware);
    GetUptimeLine(info->uptime);

    get_board_serial(&hi, &lo);
    _sprintf(info->serial, "%08lx%08lx", lo, hi);

    get_board_macaddr(&hi, &lo);
    _sprintf(info->mac, "%02lx:%02lx:%02lx:%02lx:%02lx:%02lx",
        (hi >> 24) & 0xff, (hi >> 16) & 0xff, (hi >> 8) & 0xff, hi & 0xff,
        (lo >> 24) & 0xff, (lo >> 16) & 0xff);
}

void MUIMain()
{
    struct MUI_CustomClass *logSlider = MUI_CreateCustomClass(NULL, MUIC_Slider, NULL, 4, SliderDispatcher);
    struct MUI_CustomClass *updater = MUI_CreateCustomClass(NULL, MUIC_Area, NULL, 4, UpdaterDispatcher);
    struct MUI_CustomClass *emuLogo = MUI_CreateCustomClass(NULL, MUIC_Area, NULL, 4, EmuLogoDispatcher);

    Object *updaterObj;
    struct MUI_InputHandlerNode ihn;
    static char emu68VersionLine[128];
    static char aboutBody[256];
    static struct SystemPageInfo sysInfo;
    LONG cpuLabelWidth = 108; /* fallback if LockPubScreen fails */

    /* The labels of the Status page (CPULabel and StatusLabel) need one fixed
       width so they line up from one frame to the next, but MUIA_FixWidth can
       only be set at creation time, before any window (and its RastPort)
       exists - measure against the current public screen's font instead of
       guessing/padding a width by hand. "Effectiveness:" is the longest of the
       labels; the margin leaves room for a Button font wider than that one */
    {
        struct Screen *pubscreen = LockPubScreen(NULL);

        if (pubscreen)
        {
            cpuLabelWidth = TextLength(&pubscreen->RastPort, "Effectiveness:",
                sizeof("Effectiveness:") - 1) + 16;

            UnlockPubScreen(NULL, pubscreen);
        }
    }

    GetEmu68VersionLine(emu68VersionLine);
    _sprintf(aboutBody,
        "\33cEmu68 JIT control panel\n"
        "\33cRunning on %s\n\n"
        "\33c\0333Copyright 2022-2026\n"
		"Michal Schulz and Claude Schwarz"
		"\33n",
        emu68VersionLine);

    GetSystemPageInfo(&sysInfo);

    /* the 5 V row is only there when the board has a PMIC that answers */
    HasSupply = get_supply_voltage() != 0;

    /* The rows of the PowerPC need powerpc.library (Emu68 has it in its ROM
       with dtoverlay=emu68,ppc_enable), the load of the 68k an Emu68 that
       counts its idle time. The preview shows every row */
    HasPPC = previewOnly || PPC_Start();
    HasIdle = previewOnly || Supervisor(ProbeM68kIdle) != 0;

    if (logSlider) {
        app = ApplicationObject, 
                MUIA_Application_Title, (ULONG)APPNAME,
                MUIA_Application_Version, (ULONG)version,
                MUIA_Application_Copyright, (ULONG)"(C) 2022-2026 Michal Schulz",
                MUIA_Application_Author, (ULONG)"Michal Schulz",
                MUIA_Application_Description, (ULONG)APPNAME,
                MUIA_Application_Base, (ULONG)"EMUCONTROL",
                MUIA_Application_SingleTask, TRUE,

                MUIA_Application_Menustrip, MenustripObject,
                    MUIA_Family_Child, MenuObject,
                        MUIA_Menu_Title, (ULONG)"Project",
                        MUIA_Family_Child, MenuOpen = MenuitemObject,
                            MUIA_Menuitem_Title, (ULONG)"Open...",
                            MUIA_Menuitem_Shortcut, (ULONG)"O",
                        End,
                        MUIA_Family_Child, MenuSaveAs = MenuitemObject,
                            MUIA_Menuitem_Title, (ULONG)"Save As...",
                            MUIA_Menuitem_Shortcut, (ULONG)"A",
                        End,
                        MUIA_Family_Child, MenuitemObject,
                            MUIA_Menuitem_Title, (ULONG)NM_BARLABEL,
                        End,
                        MUIA_Family_Child, MenuMUISettings = MenuitemObject,
                            MUIA_Menuitem_Title, (ULONG)"Open MUI Settings...",
                        End,
                        MUIA_Family_Child, MenuSaveWinPos = MenuitemObject,
                            MUIA_Menuitem_Title, (ULONG)"Save MUI settings",
                        End,
                        MUIA_Family_Child, MenuitemObject,
                            MUIA_Menuitem_Title, (ULONG)NM_BARLABEL,
                        End,
                        MUIA_Family_Child, MenuAboutMUI = MenuitemObject,
                            MUIA_Menuitem_Title, (ULONG)"About MUI",
                        End,
                        MUIA_Family_Child, MenuAbout = MenuitemObject,
                            MUIA_Menuitem_Title, (ULONG)"About EmuControl",
                            MUIA_Menuitem_Shortcut, (ULONG)"?",
                        End,
                        MUIA_Family_Child, MenuitemObject,
                            MUIA_Menuitem_Title, (ULONG)NM_BARLABEL,
                        End,
                        MUIA_Family_Child, MenuReboot = MenuitemObject,
                            MUIA_Menuitem_Title, (ULONG)"Reboot the RPi...",
                        End,
                        MUIA_Family_Child, MenuitemObject,
                            MUIA_Menuitem_Title, (ULONG)NM_BARLABEL,
                        End,
                        MUIA_Family_Child, MenuIconify = MenuitemObject,
                            MUIA_Menuitem_Title, (ULONG)"Iconify",
                            MUIA_Menuitem_Shortcut, (ULONG)"I",
                        End,
                        MUIA_Family_Child, MenuitemObject,
                            MUIA_Menuitem_Title, (ULONG)NM_BARLABEL,
                        End,
                        MUIA_Family_Child, MenuQuit = MenuitemObject,
                            MUIA_Menuitem_Title, (ULONG)"Quit",
                            MUIA_Menuitem_Shortcut, (ULONG)"Q",
                        End,
                    End,
                    MUIA_Family_Child, MenuObject,
                        MUIA_Menu_Title, (ULONG)"Edit",
                        MUIA_Family_Child, MenuDefaults = MenuitemObject,
                            MUIA_Menuitem_Title, (ULONG)"Reset to defaults",
                            MUIA_Menuitem_Shortcut, (ULONG)"R",
                        End,
                        MUIA_Family_Child, MenuitemObject,
                            MUIA_Menuitem_Title, (ULONG)NM_BARLABEL,
                        End,
                        MUIA_Family_Child, MenuShow68k = MenuitemObject,
                            MUIA_Menuitem_Title, (ULONG)"Display 68K status",
                            MUIA_Menuitem_Checkit, TRUE,
                            MUIA_Menuitem_Toggle, TRUE,
                            MUIA_Menuitem_Checked, Show68kDefault,
                        End,
                        MUIA_Family_Child, MenuShowPPC = MenuitemObject,
                            MUIA_Menuitem_Title, (ULONG)"Display PPC status",
                            MUIA_Menuitem_Checkit, TRUE,
                            MUIA_Menuitem_Toggle, TRUE,
                            MUIA_Menuitem_Checked, ShowPPCDefault,
                            MUIA_Menuitem_Enabled, HasPPC,
                        End,
                        MUIA_Family_Child, MenuShowARM = MenuitemObject,
                            MUIA_Menuitem_Title, (ULONG)"Display ARM status",
                            MUIA_Menuitem_Checkit, TRUE,
                            MUIA_Menuitem_Toggle, TRUE,
                            MUIA_Menuitem_Checked, ShowARMDefault,
                        End,
                        MUIA_Family_Child, MenuShowEff = MenuitemObject,
                            MUIA_Menuitem_Title, (ULONG)"Display efficiency",
                            MUIA_Menuitem_Checkit, TRUE,
                            MUIA_Menuitem_Toggle, TRUE,
                            MUIA_Menuitem_Checked, ShowEffDefault,
                        End,
                        MUIA_Family_Child, MenuitemObject,
                            MUIA_Menuitem_Title, (ULONG)NM_BARLABEL,
                        End,
                        MUIA_Family_Child, MenuCompactMode = MenuitemObject,
                            MUIA_Menuitem_Title, (ULONG)"Compact mode",
                            MUIA_Menuitem_Shortcut, (ULONG)"M",
                            MUIA_Menuitem_Checkit, TRUE,
                            MUIA_Menuitem_Toggle, TRUE,
                            MUIA_Menuitem_Checked, CompactModeDefault,
                        End,
                    End,
                End,

                SubWindow, MainWindow = WindowObject,
                    MUIA_Window_ID, 0x4D41494E, /* 'MAIN' - lets MUI persist position/size */
                    MUIA_Window_Title, (ULONG)APPNAME,
                    WindowContents, MainContentGroup = VGroup,
                        Child, updaterObj = NewObject(updater->mcc_Class, NULL,
                            MUIA_ShowMe, FALSE,
                        TAG_DONE),
                        Child, TabGroup = RegisterObject,
                            MUIA_Register_Titles, (ULONG)RegisterTitles,

                            /* Page 1: Status - live gauges for JIT and RasPi core */
                            Child, StatusPageGroup = VGroup,
                                InnerSpacing(4, 4),
                                Child, CPUFrame = VGroup,
                                    GroupFrameT("CPU"),
                                    Child, CPUGroup = ColGroup(2),
                                        Child, Label68k = CPULabel("68K speed:"),
                                        Child, MIPS_M68k = GaugeObject,
                                            GaugeFrame,
                                            MUIA_Gauge_Max, 10,
                                            MUIA_Gauge_Current, 0,
                                            MUIA_Gauge_Horiz, TRUE,
                                            MUIA_Gauge_InfoText, (LONG)"%ld MIPS",
                                        End,
                                        Child, Label68kLoad = CPULabel("68K load:"),
                                        Child, Load_M68k = GaugeObject,
                                            GaugeFrame,
                                            MUIA_Gauge_Max, 100,
                                            MUIA_Gauge_Current, 0,
                                            MUIA_Gauge_Horiz, TRUE,
                                            MUIA_Gauge_InfoText, (LONG)"%ld%%",
                                        End,
                                        Child, LabelPPC = CPULabel("PPC speed:"),
                                        Child, MIPS_PPC = GaugeObject,
                                            GaugeFrame,
                                            MUIA_Gauge_Max, 10,
                                            MUIA_Gauge_Current, 0,
                                            MUIA_Gauge_Horiz, TRUE,
                                            MUIA_Gauge_InfoText, (LONG)"%ld MIPS",
                                        End,
                                        Child, LabelPPCLoad = CPULabel("PPC load:"),
                                        Child, Load_PPC = GaugeObject,
                                            GaugeFrame,
                                            MUIA_Gauge_Max, 100,
                                            MUIA_Gauge_Current, 0,
                                            MUIA_Gauge_Horiz, TRUE,
                                            MUIA_Gauge_InfoText, (LONG)"%ld%%",
                                        End,
                                        Child, LabelARM = CPULabel("ARM speed:"),
                                        Child, MIPS_ARM = GaugeObject,
                                            GaugeFrame,
                                            MUIA_Gauge_Max, 10,
                                            MUIA_Gauge_Current, 0,
                                            MUIA_Gauge_Horiz, TRUE,
                                            MUIA_Gauge_InfoText, (LONG)"%ld MIPS",
                                        End,
                                        Child, LabelEff = CPULabel("Effectiveness:"),
                                        Child, Effectiveness = GaugeObject,
                                            GaugeFrame,
                                            MUIA_Gauge_Max, 100,
                                            MUIA_Gauge_Current, 0,
                                            MUIA_Gauge_Horiz, TRUE,
                                            MUIA_Gauge_InfoText, (LONG)"%ld%%",
                                        End,
                                    End,
                                End,
                                Child, RPiFrame = VGroup,
                                    GroupFrameT("RPi"),
                                    Child, ColGroup(2),
                                        Child, StatusLabel("Clockrate:"),
                                        Child, ClockRate = GaugeObject,
                                            GaugeFrame,
                                            MUIA_Gauge_Max, 1800,
                                            MUIA_Gauge_Current, 0,
                                            MUIA_Gauge_Horiz, TRUE,
                                            MUIA_Gauge_InfoText, (LONG)"%ld MHz",
                                        End,
                                        Child, StatusLabel("Temperature:"),
                                        Child, CoreTemp = GaugeObject,
                                            GaugeFrame,
                                            MUIA_Gauge_Max, 100,
                                            MUIA_Gauge_Current, 0,
                                            MUIA_Gauge_Horiz, TRUE,
                                            MUIA_Gauge_InfoText, (LONG)TempText,
                                        End,
                                        Child, StatusLabel("Voltage:"),
                                        Child, CoreVolt = GaugeObject,
                                            GaugeFrame,
                                            MUIA_Gauge_Max, 1500,
                                            MUIA_Gauge_Current, 0,
                                            MUIA_Gauge_Horiz, TRUE,
                                            MUIA_Gauge_InfoText, (LONG)VoltText,
                                        End,
                                        Child, HasSupply ? StatusLabel("Supply:") : HSpace(0),
                                        Child, HasSupply ? (SupplyVolt = GaugeObject,
                                            GaugeFrame,
                                            MUIA_Gauge_Max, 5500,
                                            MUIA_Gauge_Current, 0,
                                            MUIA_Gauge_Horiz, TRUE,
                                            MUIA_Gauge_InfoText, (LONG)SupplyText,
                                        End) : HSpace(0),
                                    End,
                                End,
								Child, StatusSpacer = VSpace(0),
                                Child, CacheFrame = VGroup,
                                    GroupFrameT("Cache"),
                                    Child, ColGroup(2),
                                        Child, StatusLabel("JIT units:"),
                                        Child, JITCount = GaugeObject,
                                            GaugeFrame,
                                            MUIA_Gauge_Max, 10,
                                            MUIA_Gauge_Current, 0,
                                            MUIA_Gauge_Horiz, TRUE,
                                            MUIA_Gauge_InfoText, (LONG)"%ld units in cache",
                                        End,
                                        Child, StatusLabel("Cache usage:"),
                                        Child, JITUsage = GaugeObject,
                                            GaugeFrame,
                                            MUIA_Gauge_Max, 100,
                                            MUIA_Gauge_Current, 0,
                                            MUIA_Gauge_Horiz, TRUE,
                                            MUIA_Gauge_InfoText, (LONG)"%ld%% in use",
                                        End,
                                        Child, StatusLabel("Cache misses:"),
                                        Child, CacheMiss = GaugeObject,
                                            GaugeFrame,
                                            MUIA_Gauge_Max, 10,
                                            MUIA_Gauge_Current, 0,
                                            MUIA_Gauge_Horiz, TRUE,
                                            MUIA_Gauge_InfoText, (LONG)"%ld per second",
                                        End,
                                    End,
                                End,
                            End,

                            /* Page 2: Control - JIT tuning */
                            Child, VGroup,
                                InnerSpacing(4, 4),
                                Child, VGroup,
                                    GroupFrameT("Settings"),
                                    Child, ColGroup(2),
										Child, VSpace(0),
										Child, VSpace(0),
                                        Child, Label("JIT instruction depth:"),
                                        Child, INSNDepth = SliderObject,
                                            MUIA_Numeric_Min, 1,
                                            MUIA_Numeric_Max, 256,
                                            MUIA_Numeric_Value, 1,
                                            MUIA_ShortHelp, (ULONG)"Maximal number of m68k instructions\ntranslated into single block of ARM code",
                                        End,
                                        Child, Label("JIT inlining range:"),
                                        Child, InlineRange = NewObject(logSlider->mcc_Class, NULL,
                                            MUIA_Numeric_Min, 0,
                                            MUIA_Numeric_Max, 16,
                                            MUIA_Numeric_Value, 0,
                                        TAG_DONE),
                                        Child, Label("Inline loop count:"),
                                        Child, LoopCount = SliderObject,
                                            MUIA_Numeric_Min, 1,
                                            MUIA_Numeric_Max, 16,
                                            MUIA_Numeric_Value, 1,
                                        End,
                                        Child, Label("CCR scan depth:"),
                                        Child, CCRDepth = SliderObject,
                                            MUIA_Numeric_Min, 0,
                                            MUIA_Numeric_Max, 31,
                                            MUIA_Numeric_Value, 20,
                                        End,
                                        Child, Label("Soft flush threshold:"),
                                        Child, SoftThresh = SliderObject,
                                            MUIA_Numeric_Min, 1,
                                            MUIA_Numeric_Max, 4000,
                                            MUIA_Numeric_Value, 1,
                                        End,
										Child, VSpace(0),
										Child, VSpace(0),
                                    End,
                                End,
                                Child, VGroup,
                                    GroupFrameT("Options"),
                                    Child, ColGroup(4),
                                        Child, SoftFlush = MUI_MakeObject(MUIO_Button, "Soft flush"),
                                        Child, FastCache = MUI_MakeObject(MUIO_Button, "Fast cache"),
                                        Child, SlowCHIP = MUI_MakeObject(MUIO_Button, "Slow CHIP"),
                                        Child, SlowDBF = MUI_MakeObject(MUIO_Button, "Slow DBF"),
                                        Child, BlitWait = MUI_MakeObject(MUIO_Button, "Blit wait"),
                                        Child, Interpreter = MUI_MakeObject(MUIO_Button, "Interpreter"),
                                        Child, HSpace(0),
                                        Child, CacheFlush = MUI_MakeObject(MUIO_Button, "Flush JIT cache"),
                                    End,
                                End,
                            End,

                            /* Page 3: Debug - address range and trace toggles */
                            Child, VGroup,
                                InnerSpacing(4, 4),
                                Child, VGroup,
                                    GroupFrameT("Note"),
                                    Child, TextObject,
                                        MUIA_Text_Contents, (ULONG)
										"\33c\n"
										"A working serial link between\n"
										"the Raspberry Pi and your PC/Mac\n"
										"is required to use this feature"
										"\n\33n",
                                    End,
                                End,
                                Child, VGroup,
                                    GroupFrameT("Range"),
                                    Child, ColGroup(2),
										Child, VSpace(0),
										Child, VSpace(0),
                                        Child, Label("Low debug addr (hex):"),
                                        Child, DebugMin = StringObject,
                                            StringFrame,
                                            MUIA_String_Contents, "00000000",
                                            MUIA_String_MaxLen, 9,
                                            MUIA_String_Accept, "0123456789abcdefABCDEF",
                                        End,
                                        Child, Label("High debug addr (hex):"),
                                        Child, DebugMax = StringObject,
                                            StringFrame,
                                            MUIA_String_Contents, "ffffffff",
                                            MUIA_String_MaxLen, 9,
                                            MUIA_String_Accept, "0123456789abcdefABCDEF",
                                        End,
										Child, VSpace(0),
										Child, VSpace(0),
                                    End,
                                End,
                                Child, VGroup,
                                    GroupFrameT("Actions"),
                                    Child, HGroup,
                                        Child, EnableDebug = MUI_MakeObject(MUIO_Button, "Debug"),
                                        Child, EnableDisasm = MUI_MakeObject(MUIO_Button, "Disassemble"),
                                    End,
                                End,
                            End,

                            /* Page 4: System - board/CPU/memory/firmware and Emu68 core details.
                               The Scrollgroup/virtual group lives inside the "Information"
                               frame itself, so only its rows scroll, not the whole page */
                            Child, VGroup,
                                InnerSpacing(4, 4),
                                Child, VGroup,
                                    GroupFrameT("Information"),
                                    Child, ScrollgroupObject,
                                        MUIA_Scrollgroup_FreeHoriz, FALSE,
                                        MUIA_Scrollgroup_Contents, ColGroupV(2),
                                        MUIA_InnerRight, 4, /* keeps the value fields off the scroller */
                                        Child, InfoLabel("Variant:"),
                                        Child, InfoValue(sysInfo.variant),
                                        Child, InfoLabel("Model:"),
                                        Child, InfoValue(sysInfo.model),
                                        Child, InfoLabel("Revision:"),
                                        Child, InfoValue(sysInfo.revision),
                                        Child, InfoLabel("Chipset:"),
                                        Child, InfoValue(sysInfo.chipset),
                                        Child, InfoLabel("Manufacturer:"),
                                        Child, InfoValue(sysInfo.manufacturer),
                                        Child, InfoLabel("Processor:"),
                                        Child, InfoValue(sysInfo.processor),
                                        Child, InfoLabel("Memory size:"),
                                        Child, InfoValue(sysInfo.memory),
                                        Child, InfoLabel("Frame size:"),
                                        Child, InfoValue(sysInfo.frame),
                                        Child, InfoLabel("Firmware:"),
                                        Child, InfoValue(sysInfo.firmware),
                                        Child, InfoLabel("Serial-number:"),
                                        Child, InfoValue(sysInfo.serial),
                                        Child, InfoLabel("MAC address:"),
                                        Child, InfoValue(sysInfo.mac),
                                        Child, InfoLabel("Throttle:"),
                                        Child, ThrottleValue = InfoValue(ThrottleText),
                                        Child, InfoLabel("Uptime:"),
                                        Child, InfoValue(sysInfo.uptime),
										Child, VSpace(0),
                                        End,
                                    End,
                                End,
                            End,

                            /* Page 5: About - borderless frame filling the whole page.
                               Plain (non-textured) background so the logo's emboss
                               edge reads clearly instead of blending into noise */
                            Child, VGroup,
                                GroupFrame,
                                MUIA_Background, MUII_WindowBack,
                                Child, VSpace(0),
                                Child, HGroup,
                                    Child, HSpace(0),
                                    Child, NewObject(emuLogo->mcc_Class, NULL, TAG_DONE),
                                    Child, HSpace(0),
                                End,
                                Child, VSpace(0),
                                Child, TextObject,
                                    MUIA_Font, MUIV_Font_Big,
                                    MUIA_Text_Contents, (ULONG)"\33c" MUIX_B APPNAME " " APP_VERSION MUIX_N,
                                End,
                                Child, TextObject,
                                    MUIA_Text_Contents, (ULONG)aboutBody,
                                End,
                                Child, VSpace(0),
                            End,
                        End,
                    End,
                End,
            End;
        
        if (app)
        {
            ULONG isOpen;
            APTR ssp;
            ULONG tmp, cacr, thresh, debug_low, debug_high, debug_ctrl, ctrl2;

            DoMethod(MainWindow, MUIM_Notify, MUIA_Window_CloseRequest, TRUE,
                (ULONG)app, 2, MUIM_Application_ReturnID, MUIV_Application_ReturnID_Quit);

            DoMethod(app, MUIM_Notify, MUIA_Application_DoubleStart, MUIV_EveryTime,
                (ULONG)app, 3, MUIM_Set, MUIA_Application_Iconified, FALSE);

            DoMethod(app, MUIM_Notify, MUIA_Application_DoubleStart, MUIV_EveryTime,
                (ULONG)MainWindow, 1, MUIM_Window_ToFront);

            DoMethod(MenuQuit, MUIM_Notify, MUIA_Menuitem_Trigger, MUIV_EveryTime,
                (ULONG)app, 2, MUIM_Application_ReturnID, MUIV_Application_ReturnID_Quit);

            DoMethod(MenuDefaults, MUIM_Notify, MUIA_Menuitem_Trigger, MUIV_EveryTime,
                (ULONG)app, 2, MUIM_CallHook, (ULONG)&hook_ResetToDefaults);

            /* Show/hide each Status page row (label + gauge together) as its
               "Edit" menu checkbox is toggled. A plain MUIA_ShowMe toggle is a
               known MUI rough edge (rows didn't actually hide) - instead the
               row is physically removed from/re-added to CPUGroup under
               InitChange/ExitChange, same fix as DoToggleSearch() in
               Emu68DeviceTree's GUI.c. All four checkboxes share one hook
               that rebuilds the whole row list, so relative order never gets
               scrambled by OM_ADDMEMBER always appending at the end */
            DoMethod(MenuShow68k, MUIM_Notify, MUIA_Menuitem_Checked, MUIV_EveryTime,
                (ULONG)app, 2, MUIM_CallHook, (ULONG)&hook_RebuildCPURows);
            DoMethod(MenuShowPPC, MUIM_Notify, MUIA_Menuitem_Checked, MUIV_EveryTime,
                (ULONG)app, 2, MUIM_CallHook, (ULONG)&hook_RebuildCPURows);
            DoMethod(MenuShowARM, MUIM_Notify, MUIA_Menuitem_Checked, MUIV_EveryTime,
                (ULONG)app, 2, MUIM_CallHook, (ULONG)&hook_RebuildCPURows);
            DoMethod(MenuShowEff, MUIM_Notify, MUIA_Menuitem_Checked, MUIV_EveryTime,
                (ULONG)app, 2, MUIM_CallHook, (ULONG)&hook_RebuildCPURows);

            /* Apply the tooltype-derived defaults now that the menu items and
               CPUGroup both exist, in case any of them started unchecked */
            RebuildCPURows();

            DoMethod(MenuCompactMode, MUIM_Notify, MUIA_Menuitem_Checked, MUIV_EveryTime,
                (ULONG)app, 2, MUIM_CallHook, (ULONG)&hook_ToggleCompactMode);

            /* Apply COMPACTMODE tooltype default now that MainContentGroup,
               StatusPageGroup and CPUFrame all exist. Only call this when
               actually entering compact mode: the object graph is already
               correct for normal mode as constructed above, and running the
               "leave compact mode" branch against that already-normal state
               would REMMEMBER/ADDMEMBER objects that aren't (or already are)
               members of the wrong group, corrupting MUI's internal member
               list badly enough to hang the whole machine, not just Guru */
            if (CompactModeDefault)
                ToggleCompactMode();

            DoMethod(MenuOpen, MUIM_Notify, MUIA_Menuitem_Trigger, MUIV_EveryTime,
                (ULONG)app, 2, MUIM_CallHook, (ULONG)&hook_LoadPreset);

            DoMethod(MenuSaveAs, MUIM_Notify, MUIA_Menuitem_Trigger, MUIV_EveryTime,
                (ULONG)app, 2, MUIM_CallHook, (ULONG)&hook_SavePreset);

            DoMethod(MenuReboot, MUIM_Notify, MUIA_Menuitem_Trigger, MUIV_EveryTime,
                (ULONG)app, 2, MUIM_CallHook, (ULONG)&hook_RebootRPi);

            DoMethod(MenuIconify, MUIM_Notify, MUIA_Menuitem_Trigger, MUIV_EveryTime,
                (ULONG)app, 3, MUIM_Set, MUIA_Application_Iconified, TRUE);

            /* Persists MainWindow's position/size (MUIA_Window_ID above) to
               ENVARC: via the same mechanism as MUI's own Settings "Save" */
            DoMethod(MenuSaveWinPos, MUIM_Notify, MUIA_Menuitem_Trigger, MUIV_EveryTime,
                (ULONG)app, 2, MUIM_Application_Save, (ULONG)MUIV_Application_Save_ENVARC);

            DoMethod(MenuMUISettings, MUIM_Notify, MUIA_Menuitem_Trigger, MUIV_EveryTime,
                (ULONG)app, 3, MUIM_Application_OpenConfigWindow, 0UL, 0UL);

            DoMethod(MenuAbout, MUIM_Notify, MUIA_Menuitem_Trigger, MUIV_EveryTime,
                (ULONG)app, 2, MUIM_CallHook, (ULONG)&hook_ShowAboutTab);

            DoMethod(MenuAboutMUI, MUIM_Notify, MUIA_Menuitem_Trigger, MUIV_EveryTime,
                (ULONG)app, 2, MUIM_Application_AboutMUI, (ULONG)MainWindow);

            set(SoftFlush, MUIA_InputMode, MUIV_InputMode_Toggle);
            set(FastCache, MUIA_InputMode, MUIV_InputMode_Toggle);
            set(SlowCHIP, MUIA_InputMode, MUIV_InputMode_Toggle);
            set(SlowDBF, MUIA_InputMode, MUIV_InputMode_Toggle);
            set(BlitWait, MUIA_InputMode, MUIV_InputMode_Toggle);
            set(Interpreter, MUIA_InputMode, MUIV_InputMode_Toggle);
            set(EnableDebug, MUIA_InputMode, MUIV_InputMode_Toggle);
            set(EnableDisasm, MUIA_InputMode, MUIV_InputMode_Toggle);

            if (!previewOnly)
            {
                ihn.ihn_Flags = MUIIHNF_TIMER;
                ihn.ihn_Millis = 500;
                ihn.ihn_Object = updaterObj;
                ihn.ihn_Method = 0xdeadbeef;

                char tmp_str[32];

                DoMethod(app, MUIM_Application_AddInputHandler, &ihn);

                ssp = SuperState();

                asm volatile("movec #0xeb, %0; movec CACR, %1":"=r"(tmp), "=r"(cacr));
                asm volatile("movec #0xea, %0; movec #0xed, %1":"=r"(thresh), "=r"(debug_ctrl));
                asm volatile("movec #0xee, %0; movec #0xef, %1":"=r"(debug_low), "=r"(debug_high));
                asm volatile("movec #0x1e0, %0":"=r"(ctrl2));

                if (ssp)
                    UserState(ssp);

                set(SoftThresh, MUIA_Numeric_Value, thresh);

                if (MailBox || MailboxBase)
                {
                    ULONG clock_max_mhz = get_clock_rate_max(3) / 1000000;

                    if (clock_max_mhz != 0)
                        set(ClockRate, MUIA_Gauge_Max, clock_max_mhz);
                }

                if (debug_ctrl & 3)
                    set(EnableDebug, MUIA_Selected, TRUE);
                if (debug_ctrl & 4)
                    set(EnableDisasm, MUIA_Selected, TRUE);
                if (ctrl2 & 1)
                    set(SlowCHIP, MUIA_Selected, TRUE);
                if (ctrl2 & 2)
                    set(SlowDBF, MUIA_Selected, TRUE);
                if (ctrl2 & (1<<11))
                    set(BlitWait, MUIA_Selected, TRUE);
                
                set(CCRDepth, MUIA_Numeric_Value, (ctrl2 >> 3) & 0x1f);

                if (tmp & 0xff000000)
                    set(INSNDepth, MUIA_Numeric_Value, ((tmp >> 24) & 0xff));
                else
                    set(INSNDepth, MUIA_Numeric_Value, 256);

                _sprintf(tmp_str, "%08lx", debug_low);
                set(DebugMin, MUIA_String_Contents, (ULONG)tmp_str);

                _sprintf(tmp_str, "%08lx", debug_high);
                set(DebugMax, MUIA_String_Contents, (ULONG)tmp_str);

                if (tmp & 0x000000f0)
                    set(LoopCount, MUIA_Numeric_Value, ((tmp >> 4) & 0xf));
                else
                    set(LoopCount, MUIA_Numeric_Value, 16);

                if (tmp & 1)
                    set(SoftFlush, MUIA_Selected, TRUE);

                if (tmp & 2)
                    set(Interpreter, MUIA_Selected, TRUE);
                
                if (cacr & 0x8000)
                    set(FastCache, MUIA_Selected, TRUE);

                DoMethod(INSNDepth, MUIM_Notify, MUIA_Numeric_Value, MUIV_EveryTime,
                    (ULONG)app, 2, MUIM_CallHook, &hook_INSNDepth);
                DoMethod(LoopCount, MUIM_Notify, MUIA_Numeric_Value, MUIV_EveryTime,
                    (ULONG)app, 2, MUIM_CallHook, &hook_LoopCount);
                DoMethod(InlineRange, MUIM_Notify, MUIA_Numeric_Value, MUIV_EveryTime,
                    (ULONG)app, 2, MUIM_CallHook, &hook_InlineRange);
                DoMethod(SoftThresh, MUIM_Notify, MUIA_Numeric_Value, MUIV_EveryTime,
                    (ULONG)app, 2, MUIM_CallHook, &hook_SoftThresh);
                DoMethod(SoftFlush, MUIM_Notify, MUIA_Selected, MUIV_EveryTime,
                    (ULONG)app, 2, MUIM_CallHook, &hook_SoftFlush);
                DoMethod(FastCache, MUIM_Notify, MUIA_Selected, MUIV_EveryTime,
                    (ULONG)app, 2, MUIM_CallHook, &hook_FastCache);
                DoMethod(Interpreter, MUIM_Notify, MUIA_Selected, MUIV_EveryTime,
                    (ULONG)app, 2, MUIM_CallHook, &hook_Interpreter);
                DoMethod(EnableDebug, MUIM_Notify, MUIA_Selected, MUIV_EveryTime,
                    (ULONG)app, 2, MUIM_CallHook, &hook_EnableDebug);
                DoMethod(EnableDisasm, MUIM_Notify, MUIA_Selected, MUIV_EveryTime,
                    (ULONG)app, 2, MUIM_CallHook, &hook_EnableDisasm);
                DoMethod(CacheFlush, MUIM_Notify, MUIA_Pressed, FALSE,
                    (ULONG)app, 2, MUIM_CallHook, &hook_FlushCache);
                DoMethod(SlowCHIP, MUIM_Notify, MUIA_Selected, MUIV_EveryTime,
                    (ULONG)app, 2, MUIM_CallHook, &hook_SlowCHIP);
                DoMethod(SlowDBF, MUIM_Notify, MUIA_Selected, MUIV_EveryTime,
                    (ULONG)app, 2, MUIM_CallHook, &hook_SlowDBF);
                DoMethod(BlitWait, MUIM_Notify, MUIA_Selected, MUIV_EveryTime,
                    (ULONG)app, 2, MUIM_CallHook, &hook_BlitWait);
                DoMethod(CCRDepth, MUIM_Notify, MUIA_Numeric_Value, MUIV_EveryTime,
                    (ULONG)app, 2, MUIM_CallHook, &hook_CCRDepth);

                DoMethod(DebugMin, MUIM_Notify, MUIA_String_Acknowledge, MUIV_EveryTime,
                    (ULONG)app, 2, MUIM_CallHook, &hook_UpdateDebugLo);
                DoMethod(DebugMin, MUIM_Notify, MUIA_String_Acknowledge, MUIV_EveryTime,
                    (ULONG)MainWindow, 3, MUIM_Set, MUIA_Window_ActiveObject, DebugMax);
                DoMethod(DebugMax, MUIM_Notify, MUIA_String_Acknowledge, MUIV_EveryTime,
                    (ULONG)app, 2, MUIM_CallHook, &hook_UpdateDebugHi);

                tmp = ((tmp >> 8) & 0xffff);
                
                for (int i=0; i <= 16; i++) {
                    if ((1 << i) > tmp) {
                        set(InlineRange, MUIA_Numeric_Value, i);
                        break;
                    }
                }
            }

            set(MainWindow, MUIA_Window_Open, TRUE);
            get(MainWindow, MUIA_Window_Open, &isOpen);
            if (isOpen) {
                ULONG signals = 0L;

                while(DoMethod(app, MUIM_Application_NewInput, &signals) != MUIV_Application_ReturnID_Quit)
                {
                    if(signals != 0)
                    {
                        signals = Wait(signals | SIGBREAKF_CTRL_C);
                        if(signals & SIGBREAKF_CTRL_C)
                            break;
                    }
                }
                set(MainWindow, MUIA_Window_Open, FALSE);
            }
            if (!previewOnly)
                DoMethod(app, MUIM_Application_RemInputHandler, &ihn);

            /* the rows that are hidden are not in the group: put them back,
               they are disposed with it */
            SetCPURows(TRUE);
            MUI_DisposeObject(app);
        }

        MUI_DeleteCustomClass(logSlider);
        MUI_DeleteCustomClass(updater);
        MUI_DeleteCustomClass(emuLogo);
    }

    /* once the window is closed: it waits for the call the reader is in */
    PPC_Stop();
}

struct TextAttr Topaz8 = { "topaz.font", 8, 0, 0, };

void GUIMain()
{
    struct TextFont *   font;
    struct Screen *     pubscreen;
    APTR                vi;

    font = OpenFont(&Topaz8);
    
    if (font != NULL)
    {
        pubscreen = LockPubScreen(NULL);

        if (pubscreen)
        {
            vi = GetVisualInfo(pubscreen, TAG_DONE);

            if (vi != NULL)
            {

                FreeVisualInfo(vi);
            }

            UnlockPubScreen(NULL, pubscreen);
        }

        CloseFont(font);
    }
}

#define RDA_TEMPLATE "LOAD/K,ICNT=InstructionCount/K/N,IRNG=InliningRange/K/N,LCNT=LoopCount/K/N,CACHE/S,NOCACHE/S,SC=SlowdownCHIP/S,NSC=NoSlowdownCHIP/S,SCS=SlowCHIPSpacing/K/N,DBF=SlowdownDBF/S,NDBF=NoSlowdownDBF/S,SF=SoftFlush/S,SFL=SoftFlushLimit/K/N,CCRD=CCRScanDepth/K/N,BW=BlitWait/S,NBW=NoBlitWait/S,GUI/S,S=Silent/S,DEF=LoadDefaults/S,PREVIEW/S,HardReset/S,VBR=MoveVBR/S,INTERP=Interpreter/S,NOINTERP=NoInterpreter/S"

enum {
    OPT_PRESET_LOAD,
    OPT_INSN_COUNT,
    OPT_INLINE_RANGE,
    OPT_LOOP_CNT,
    OPT_FAST_CACHE,
    OPT_SLOW_CACHE,
    OPT_CHIP_SLOWDOWN,
    OPT_NO_CHIP_SLOWDOWN,
    OPT_CHIP_SLOWDOWN_SPACING,
    OPT_DBF_SLOWDOWN,
    OPT_NO_DBF_SLOWDOWN,
    OPT_SOFT_FLUSH,
    OPT_SOFT_FLUSH_LIMIT,
    OPT_CCR_SCAN_DEPTH,
    OPT_BLIT_WAIT,
    OPT_NO_BLIT_WAIT,
    OPT_GUI,
    OPT_SILENT,
    OPT_DEFAULTS,
    OPT_PREVIEW,
    OPT_HARDRESET,
    OPT_MOVE_VBR,
    OPT_INTERP,
    OPT_NO_INTERP,
    OPT_COUNT
};

LONG result[OPT_COUNT];

/* Reads the program's own Workbench icon (if launched from Workbench) and
   applies the HIDE68KSTATUS/HIDEPPCSTATUS/HIDEARMSTATUS/HIDEEFFICIENCY
   tooltypes, if present, as the initial state of the matching "Edit" menu
   checkbox - presence of the tooltype means "start hidden". COMPACTMODE
   starts the window in compact mode (CPU frame only) */
void ReadShowToolTypes(struct WBStartup *wbmsg)
{
    if (wbmsg == NULL || wbmsg->sm_NumArgs < 1)
        return;

    IconBase = OpenLibrary("icon.library", 37);

    if (IconBase != NULL)
    {
        struct WBArg *wa = &wbmsg->sm_ArgList[0];
        BPTR oldDir = CurrentDir(wa->wa_Lock);
        struct DiskObject *dobj = GetDiskObject(wa->wa_Name);

        CurrentDir(oldDir);

        if (dobj != NULL)
        {
            CONST_STRPTR *toolTypes = (CONST_STRPTR *)dobj->do_ToolTypes;

            if (FindToolType(toolTypes, "HIDE68KSTATUS"))
                Show68kDefault = FALSE;
            if (FindToolType(toolTypes, "HIDEPPCSTATUS"))
                ShowPPCDefault = FALSE;
            if (FindToolType(toolTypes, "HIDEARMSTATUS"))
                ShowARMDefault = FALSE;
            if (FindToolType(toolTypes, "HIDEEFFICIENCY"))
                ShowEffDefault = FALSE;
            if (FindToolType(toolTypes, "COMPACTMODE"))
                CompactModeDefault = TRUE;

            FreeDiskObject(dobj);
        }

        CloseLibrary(IconBase);
        IconBase = NULL;
    }
}

/* Size of the exception vector table of the 68k: 256 vectors */
#define VBR_TABLE_SIZE (256 * sizeof(ULONG))

/* Moves the exception vector table of the 68k from address 0, in CHIP memory,
   to FAST memory: the table is copied to a new block, then the VBR is pointed
   at it, with the interrupts disabled in between. Every exception and
   interrupt then fetches its vector from FAST memory instead of going to the
   slow CHIP memory of the Amiga.

   Returns the VBR after the call and sets *moved when this call moved it.
   A VBR that is not 0 was moved already (by Emu68 or by an earlier call): it
   is left alone. 0 is returned when the table could not be moved (no FAST
   memory). The block is never freed: the table lives there until the reset,
   which puts the VBR back to 0 */
static ULONG MoveVBR(BOOL *moved)
{
    ULONG vbr = 0;
    ULONG *table;
    APTR ssp;

    *moved = FALSE;

    ssp = SuperState();
    asm volatile("movec %%vbr, %0":"=r"(vbr));
    if (ssp)
        UserState(ssp);

    if (vbr != 0)
        return vbr;

    table = AllocMem(VBR_TABLE_SIZE, MEMF_FAST | MEMF_PUBLIC);
    if (table == NULL)
        return 0;

    Disable();

    {
        /* the source is where the VBR points, read above: address 0 */
        volatile ULONG *vectors = (volatile ULONG *)vbr;
        ULONG i;

        for (i = 0; i < VBR_TABLE_SIZE / sizeof(ULONG); i++)
            table[i] = vectors[i];
    }

    ssp = SuperState();
    asm volatile("movec %0, %%vbr"::"r"(table));
    if (ssp)
        UserState(ssp);

    Enable();

    *moved = TRUE;

    return (ULONG)table;
}

int main(int wantGUI, struct WBStartup *wbmsg)
{
    struct RDArgs *args;
    SysBase = *(struct ExecBase **)4;

    InitMailBox();

    DOSBase = (struct DosLibrary *)OpenLibrary("dos.library", 37);
    if (DOSBase == NULL)
        return -1;

    ReadShowToolTypes(wbmsg);

    if (!wantGUI)
    {
        ULONG silent = 0;

        args = ReadArgs(RDA_TEMPLATE, result, NULL);

        if (args)
        {
            wantGUI = result[OPT_GUI];
            previewOnly = result[OPT_PREVIEW];
            silent = result[OPT_SILENT];

            if (!silent)
                Printf("%s\n", (ULONG)&VERSION_STRING[6]);

            if (result[OPT_PRESET_LOAD])
            {
                STRPTR name = (STRPTR)(result[OPT_PRESET_LOAD]);
                struct Preset *p = AllocMem(sizeof(struct Preset), MEMF_CLEAR);

                if (p)
                {
                    if (LoadPreset(p, name, NULL)) {
                        if (!silent)
                            Printf("Loading preset '%s'\n", (ULONG)name);

                        wantGUI = 0;

                        if (p->pr_InlineLoopCnt == 0)
                            p->pr_InlineLoopCnt = 1;
                        else if (p->pr_InlineLoopCnt > 16)
                            p->pr_InlineLoopCnt = 16;

                        if (p->pr_CCRDepth > 31)
                            p->pr_CCRDepth = 31;

                        if (p->pr_SoftFlushThreshold == 0)
                            p->pr_SoftFlushThreshold = 1;
                        else if (p->pr_SoftFlushThreshold > 4000)
                            p->pr_SoftFlushThreshold = 4000;

                        APTR ssp = SuperState();

                        setINLINE_RANGE(p->pr_InlineRange);
                        setSOFT_THRESH(p->pr_SoftFlushThreshold);
                        setDEBUG_LOW(p->pr_DebugStart);
                        setDEBUG_HIGH(p->pr_DebugEnd);
                        setDEBUG_EN(p->pr_DebugFlag & DBGF_DEBUG_ON);
                        setDEBUG_DISASM(p->pr_DebugFlag & DBGF_DISASM_ON);
                        setINSN_DEPTH((ULONG)p->pr_INSNDepth + 1);
                        setLOOP_COUNT(p->pr_InlineLoopCnt);
                        setCCR_DEPTH(p->pr_CCRDepth);
                        setSLOWDOWN_CHIP(p->pr_JITFlags & JITF_SLOW_CHIP);
                        setSLOWDOWN_DBF(p->pr_JITFlags & JITF_SLOW_DBF);
                        setSOFT_FLUSH(p->pr_JITFlags & JITF_SOFT_FLUSH);
                        if (p->pr_JITFlags & JITF_INTERP_VALID)
                            setINTERPRETER(p->pr_JITFlags & JITF_INTERPRETER);
                        setCACHE_IE(p->pr_JITFlags & JITF_FAST_CACHE);
                        setSLOW_CHIP_SPACING(p->pr_SlowChipSpacing);
                        setBLIT_WAIT(p->pr_JITFlags & JITF_BLIT_WAIT);
                            
                        if (ssp)
                            UserState(ssp);
                    }
                    FreeMem(p, sizeof(struct Preset));
                }
            }
            else if (result[OPT_DEFAULTS])
            {
                if (!silent)
                    Printf("Resetting to defaults\n");
                
                wantGUI = 0;
                
                APTR ssp = SuperState();

                setINLINE_RANGE(8191);
                setSOFT_THRESH(500);
                setDEBUG_LOW(0);
                setDEBUG_HIGH(0xffffffff);
                setDEBUG_EN(0);
                setDEBUG_DISASM(0);
                setINSN_DEPTH(256);
                setLOOP_COUNT(8);
                setCCR_DEPTH(20);
                setSLOWDOWN_CHIP(0);
                setSLOWDOWN_DBF(0);
                setSOFT_FLUSH(1);
                setCACHE_IE(1);
                setBLIT_WAIT(0);

                if (ssp) UserState(ssp);
            }
            else if (result[OPT_HARDRESET])
            {
                wantGUI = 0;

                if (!can_reboot_rpi_firmware())
                {
                    Printf("The watchdog of this board was not found in the device tree: not rebooted\n");
                }
                else
                {
                    if (!silent)
                        Printf("Rebooting the Raspberry Pi firmware...\n");

                    FlushPendingDiskWrites();
                    WaitForDiskActivity();
                    reboot_rpi_firmware(FALSE);
                }
            }
            else
            {
                if (result[OPT_INSN_COUNT]) {
                    ULONG icnt = *(ULONG*)(result[OPT_INSN_COUNT]);
                    
                    if (icnt < 1)
                        icnt = 1;
                    if (icnt > 256)
                        icnt = 256;

                    if (!silent)
                        Printf("- Changing JIT instruction depth to %ld\n", icnt);

                    APTR ssp = SuperState();
                    setINSN_DEPTH(icnt);
                    if (ssp)
                        UserState(ssp);
                }

                if (result[OPT_CHIP_SLOWDOWN_SPACING]) {
                    ULONG sp = *(ULONG*)(result[OPT_CHIP_SLOWDOWN_SPACING]);
                    
                    if (sp < 1)
                        sp = 1;
                    if (sp > 8)
                        sp = 8;

                    if (!silent)
                        Printf("- Changing Chip slowdown spacing to %ld\n", sp);

                    APTR ssp = SuperState();
                    setSLOW_CHIP_SPACING(sp);
                    if (ssp)
                        UserState(ssp);
                }

                if (result[OPT_INLINE_RANGE])
                {
                    ULONG irng = *(ULONG*)(result[OPT_INLINE_RANGE]);
                    
                    if (irng < 1)
                        irng = 1;
                    if (irng > 65535)
                        irng = 65535;

                    if (!silent)
                        Printf("- Changing JIT inlining range to %ld\n", irng);

                    APTR ssp = SuperState();
                    setINLINE_RANGE(irng);
                    if (ssp)
                        UserState(ssp);
                }

                /* Interpreter before the cache options, see setINTERPRETER() */
                if (result[OPT_INTERP] && !result[OPT_NO_INTERP]) {
                    if (!silent)
                        Printf("- Enabling interpreter (used while the cache is off)\n");

                    APTR ssp = SuperState();
                    setINTERPRETER(1);
                    if (ssp)
                        UserState(ssp);
                }

                if (result[OPT_NO_INTERP]) {
                    if (!silent)
                        Printf("- Disabling interpreter\n");

                    APTR ssp = SuperState();
                    setINTERPRETER(0);
                    if (ssp)
                        UserState(ssp);
                }

                if (result[OPT_SLOW_CACHE]) {
                    if (!silent)
                        Printf("- Enabling checksummed slow JIT cache\n");

                    APTR ssp = SuperState();
                    setCACHE_IE(0);
                    if (ssp)
                        UserState(ssp);
                }

                if (result[OPT_FAST_CACHE] && !result[OPT_SLOW_CACHE]) {

                    if (!silent)
                        Printf("- Enabling fast JIT cache\n");

                    APTR ssp = SuperState();
                    setCACHE_IE(1);
                    if (ssp)
                        UserState(ssp);
                }

                if (result[OPT_CHIP_SLOWDOWN]) {
                    if (!silent)
                        Printf("- Enabling slowdown of JIT running from CHIP memory\n");

                    APTR ssp = SuperState();
                    setSLOWDOWN_CHIP(1);
                    if (ssp)
                        UserState(ssp);
                }

                if (result[OPT_NO_CHIP_SLOWDOWN] && !result[OPT_CHIP_SLOWDOWN]) {
                    if (!silent)
                        Printf("- Disabling slowdown of JIT running from CHIP memory\n");

                    APTR ssp = SuperState();
                    setSLOWDOWN_CHIP(0);
                    if (ssp)
                        UserState(ssp);
                }

                if (result[OPT_DBF_SLOWDOWN]) {
                    if (!silent)
                        Printf("- Enabling slowdown of DBF busy loops running from CHIP memory\n");

                    APTR ssp = SuperState();
                    setSLOWDOWN_DBF(1);
                    if (ssp)
                        UserState(ssp);
                }

                if (result[OPT_NO_DBF_SLOWDOWN] && !result[OPT_DBF_SLOWDOWN]) {
                    if (!silent)
                        Printf("- Disabling slowdown of DBF busy loops running from CHIP memory\n");

                    APTR ssp = SuperState();
                    setSLOWDOWN_DBF(0);
                    if (ssp)
                        UserState(ssp);
                }

                if (result[OPT_CCR_SCAN_DEPTH]) {
                    ULONG ccrd = *(ULONG*)(result[OPT_CCR_SCAN_DEPTH]);
                    
                    if (ccrd > 31)
                        ccrd = 31;

                    if (!silent)
                        Printf("- Changing CCR scan depth to %ld\n", ccrd);

                    APTR ssp = SuperState();
                    setCCR_DEPTH(ccrd);
                    if (ssp)
                        UserState(ssp);
                }

                if (result[OPT_BLIT_WAIT]) {
                    if (!silent)
                        Printf("- Enabling automatic blitter wait\n");

                    APTR ssp = SuperState();
                    setBLIT_WAIT(1);
                    if (ssp)
                        UserState(ssp);
                }

                if (result[OPT_NO_BLIT_WAIT] && !result[OPT_BLIT_WAIT]) {
                    if (!silent)
                        Printf("- Disabling automatic blitter wait\n");

                    APTR ssp = SuperState();
                    setBLIT_WAIT(0);
                    if (ssp)
                        UserState(ssp);
                }

                if (result[OPT_MOVE_VBR]) {
                    BOOL moved;
                    ULONG vbr = MoveVBR(&moved);

                    if (!silent) {
                        if (moved)
                            Printf("- Moving the VBR to FAST memory at 0x%08lx\n", vbr);
                        else if (vbr != 0)
                            Printf("- The VBR is already at 0x%08lx: not moved\n", vbr);
                        else
                            Printf("- No FAST memory for the VBR: not moved\n");
                    }
                }
            }

            FreeArgs(args);
        }
    }

    /* asl.library is only for the file requesters of the interface: the command
       line options work without it (and so very early in the Startup-Sequence) */
    if (wantGUI && (AslBase = OpenLibrary("asl.library", 0)) == NULL)
    {
        CloseLibrary((struct Library *)DOSBase);
        return -1;
    }

    if (wantGUI)
    {
        SetTaskPri(FindTask(NULL), 120);

        IntuitionBase = (struct IntuitionBase *)OpenLibrary("intuition.library", 37);
        if (IntuitionBase != NULL)
        {
            GfxBase = (struct GfxBase *)OpenLibrary("graphics.library", 37);
            if (GfxBase != NULL)
            {
                MUIMasterBase = OpenLibrary("muimaster.library", 0);
                if (MUIMasterBase != NULL)
                {
                    MUIMain();
                    CloseLibrary(MUIMasterBase);
                }
                else
                {
                    GadToolsBase = OpenLibrary("gadtools.library", 37);
                    if (GadToolsBase != NULL)
                    {
                        GUIMain();
                        CloseLibrary(GadToolsBase);
                    }
                }

                CloseLibrary((struct Library *)GfxBase);
            }
            CloseLibrary((struct Library *)IntuitionBase);
        }
    }

    if (AslBase != NULL)
        CloseLibrary(AslBase);
    CloseLibrary((struct Library *)DOSBase);
    return 0;
}
