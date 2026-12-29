/*
    Copyright © 2021 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/


#include <exec/types.h>
#include <exec/execbase.h>
#include <exec/io.h>
#include <exec/errors.h>

#include <proto/exec.h>
#include <proto/expansion.h>
#include <proto/devicetree.h>
#include <proto/mailbox.h>

#include <libraries/configregs.h>
#include <libraries/configvars.h>

#include <stdint.h>

/* status register flags */

#define MBOX_TX_FULL (1UL << 31)
#define MBOX_RX_EMPTY (1UL << 30)
#define MBOX_CHANMASK 0xF

extern APTR MailBox;
extern APTR MailboxBase;
extern APTR MailBoxTimer;
extern APTR PMBase;

/* A mailbox that does not answer must not hang the program: after this long
   (in microseconds of the system timer) it is given up for the whole run */
#define MBOX_TIMEOUT_US 3000000

UBYTE __req[256];

static inline uint32_t LE32(uint32_t x) { return __builtin_bswap32(x); }

/* Full hardware reset via the Power Management watchdog block, NOT the VC4
   property mailbox. The block is the node /aliases/watchdog points to in the
   devicetree (/soc/watchdog@7e100000 on the BCM283x/2711, reg "pm"). Emu68
   maps it at 0xF2000000 + the VC4 offset on a Pi 3 / Pi 4, but elsewhere on
   the Pi 5 family: its m68k address is PMBase, found by InitMailBox() */
#define PM_WDOG_MAGIC   (0x5A000000)
#define PM_RSTC_FULLRST (0x00000020)
#define PM_RSTC ((volatile ULONG*)((ULONG)PMBase + 0x1C))
#define PM_RSTS ((volatile ULONG*)((ULONG)PMBase + 0x20))
#define PM_WDOG ((volatile ULONG*)((ULONG)PMBase + 0x24))

/* FALSE when the watchdog was not found: reboot_rpi_firmware() then does nothing */
BOOL can_reboot_rpi_firmware(void)
{
    return PMBase != NULL;
}

/* Never returns, unless the watchdog was not found (see can_reboot_rpi_firmware()):
   arms the watchdog for a near-immediate full chip reset, then spins until it fires. kill_exec mirrors Emu68Reboot's KILLEXEC
   option (clear the AmigaOS ExecBase pointer at 0x4 first) - unused by
   EmuControl's menu action, but kept for parity with the reference tool */
void reboot_rpi_firmware(BOOL kill_exec)
{
    ULONG rsts;

    if (PMBase == NULL)
        return;

    Disable();

    if (kill_exec)
        *((volatile ULONG *)(0x00000004)) = 0;

    rsts = LE32(*PM_RSTS) & ~0xfffffaaa;
    *PM_RSTS = LE32(PM_WDOG_MAGIC | rsts);
    *PM_WDOG = LE32(PM_WDOG_MAGIC | 10);
    *PM_RSTC = LE32(PM_WDOG_MAGIC | PM_RSTC_FULLRST);

    for (;;);
}

/* The system timer, 1 MHz, low word: for differences only */
static inline uint32_t mbox_now(void)
{
    return LE32(*(volatile uint32_t *)MailBoxTimer);
}

static uint32_t mbox_recv(uint32_t channel, uint32_t request)
{
    volatile uint32_t *mbox_read = (uint32_t*)(MailBox);
    volatile uint32_t *mbox_status = (uint32_t*)((uintptr_t)MailBox + 0x18);
    uint32_t response, status;
    uint32_t start;

    /* not found, or given up after a timeout */
    if (MailBox == NULL)
        return 0;

    start = mbox_now();

    do
    {
        do
        {
            status = LE32(*mbox_status);
            asm volatile("nop");

            if (mbox_now() - start > MBOX_TIMEOUT_US)
            {
                MailBox = NULL;
                return 0;
            }
        }
        while (status & MBOX_RX_EMPTY);

        asm volatile("nop");
        response = LE32(*mbox_read);
        asm volatile("nop");
    }
    /* the answer to this request: a stale one (of a request given up after a
       timeout) is dropped. Bits 31-30 of the address are the bus alias bits */
    while (((response ^ (request | channel)) & 0x3FFFFFFF) != 0);

    return (response & ~MBOX_CHANMASK);
}

static void mbox_send(uint32_t channel, uint32_t data)
{
    volatile uint32_t *mbox_write = (uint32_t*)((uintptr_t)MailBox + 0x20);
    volatile uint32_t *mbox_status = (uint32_t*)((uintptr_t)MailBox + 0x38); /* the write side has a status register of its own */
    uint32_t status;
    uint32_t start;

    /* not found, or given up after a timeout */
    if (MailBox == NULL)
        return;

    start = mbox_now();

    data &= ~MBOX_CHANMASK;
    data |= channel & MBOX_CHANMASK;

    do
    {
        status = LE32(*mbox_status);
        asm volatile("nop");

        if (mbox_now() - start > MBOX_TIMEOUT_US)
        {
            MailBox = NULL;
            return;
        }
    }
    while (status & MBOX_TX_FULL);

    asm volatile("nop");
    *mbox_write = LE32(data);
}

/* Sends the request on channel 8 and waits for its answer. Forbid() keeps the
   other programs that drive the mailbox the same way (Emu68Meter) from taking
   the answer of this request, or this one from taking theirs: the registers
   are one FIFO shared by all of them */
static void mbox_exchange(ULONG *request, ULONG len)
{
    struct ExecBase *SysBase = *(struct ExecBase **)4;

    if (MailBox == NULL)
        return;

    Forbid();
    CachePreDMA(request, &len, 0);
    mbox_send(8, (ULONG)request);
    mbox_recv(8, (ULONG)request);
    CachePostDMA(request, &len, 0);
    Permit();
}

/* The same for a request that is laid out as the firmware reads it (little
   endian words, texts byte by byte), through mailbox.resource when it is
   there: MB_RawCommand() takes and gives big endian words, and swaps every
   word of the request both ways, so they are swapped here around the call */
static void mbox_request(ULONG *request, ULONG len)
{
    if (MailboxBase)
    {
        ULONG i;

        for (i = 0; i < len / 4; i++)
            request[i] = LE32(request[i]);

        MB_RawCommand(request);

        for (i = 0; i < len / 4; i++)
            request[i] = LE32(request[i]);
    }
    else
        mbox_exchange(request, len);
}

ULONG get_core_temperature()
{
    if (MailboxBase)
    {
        ULONG *FBReq = (ULONG*)__req;

        FBReq[0] = 4*8;
        FBReq[1] = 0;
        FBReq[2] = 0x00030006;
        FBReq[3] = 8;
        FBReq[4] = 0;
        FBReq[5] = 0;
        FBReq[6] = 0;
        FBReq[7] = 0;
        
        MB_RawCommand(FBReq);

        return FBReq[6];
    }
    else
    {
        ULONG *FBReq = (ULONG*)(((ULONG)__req + 31) & ~31);
        ULONG len = 8*4;

        FBReq[0] = LE32(4*8);
        FBReq[1] = 0;
        FBReq[2] = LE32(0x00030006);
        FBReq[3] = LE32(8);
        FBReq[4] = 0;
        FBReq[5] = 0;
        FBReq[6] = 0;
        FBReq[7] = 0;

        mbox_exchange(FBReq, len);

        return LE32(FBReq[6]);
    }
}

ULONG get_vc_memory_size()
{
    if (MailboxBase)
    {
        ULONG *FBReq = (ULONG*)__req;

        FBReq[0] = 4*8;
        FBReq[1] = 0;
        FBReq[2] = 0x00010006; /* TAG_GET_VC_MEMORY */
        FBReq[3] = 8;
        FBReq[4] = 0;
        FBReq[5] = 0;
        FBReq[6] = 0;
        FBReq[7] = 0;

        MB_RawCommand(FBReq);

        return FBReq[6];
    }
    else
    {
        ULONG *FBReq = (ULONG*)(((ULONG)__req + 31) & ~31);
        ULONG len = 8*4;

        FBReq[0] = LE32(4*8);
        FBReq[1] = 0;
        FBReq[2] = LE32(0x00010006);
        FBReq[3] = LE32(8);
        FBReq[4] = 0;
        FBReq[5] = 0;
        FBReq[6] = 0;
        FBReq[7] = 0;

        mbox_exchange(FBReq, len);

        return LE32(FBReq[6]);
    }
}

ULONG get_firmware_revision()
{
    if (MailboxBase)
    {
        ULONG *FBReq = (ULONG*)__req;

        FBReq[0] = 4*7;
        FBReq[1] = 0;
        FBReq[2] = 0x00000001; /* TAG_GET_FIRMWARE_REV */
        FBReq[3] = 4;
        FBReq[4] = 0;
        FBReq[5] = 0;
        FBReq[6] = 0;

        MB_RawCommand(FBReq);

        return FBReq[5];
    }
    else
    {
        ULONG *FBReq = (ULONG*)(((ULONG)__req + 31) & ~31);
        ULONG len = 7*4;

        FBReq[0] = LE32(4*7);
        FBReq[1] = 0;
        FBReq[2] = LE32(0x00000001);
        FBReq[3] = LE32(4);
        FBReq[4] = 0;
        FBReq[5] = 0;
        FBReq[6] = 0;

        mbox_exchange(FBReq, len);

        return LE32(FBReq[5]);
    }
}

ULONG get_clock_rate(ULONG id)
{
    if (MailboxBase)
    {
        ULONG *FBReq = (ULONG*)__req;

        FBReq[0] = 4*8;
        FBReq[1] = 0;
        FBReq[2] = 0x00030002; /* TAG_GET_CLOCK_RATE */
        FBReq[3] = 8;
        FBReq[4] = 0;
        FBReq[5] = id;
        FBReq[6] = 0;
        FBReq[7] = 0;

        MB_RawCommand(FBReq);

        return FBReq[6];
    }
    else
    {
        ULONG *FBReq = (ULONG*)(((ULONG)__req + 31) & ~31);
        ULONG len = 8*4;

        FBReq[0] = LE32(4*8);
        FBReq[1] = 0;
        FBReq[2] = LE32(0x00030002);
        FBReq[3] = LE32(8);
        FBReq[4] = 0;
        FBReq[5] = LE32(id);
        FBReq[6] = 0;
        FBReq[7] = 0;

        mbox_exchange(FBReq, len);

        return LE32(FBReq[6]);
    }
}

/* Measured clock rate (as opposed to the configured rate from get_clock_rate),
   used e.g. for the framebuffer pixel clock */
ULONG get_clock_rate_measured(ULONG id)
{
    if (MailboxBase)
    {
        ULONG *FBReq = (ULONG*)__req;

        FBReq[0] = 4*8;
        FBReq[1] = 0;
        FBReq[2] = 0x00030047; /* TAG_GET_CLOCK_RATE_M */
        FBReq[3] = 8;
        FBReq[4] = 0;
        FBReq[5] = id;
        FBReq[6] = 0;
        FBReq[7] = 0;

        MB_RawCommand(FBReq);

        return FBReq[6];
    }
    else
    {
        ULONG *FBReq = (ULONG*)(((ULONG)__req + 31) & ~31);
        ULONG len = 8*4;

        FBReq[0] = LE32(4*8);
        FBReq[1] = 0;
        FBReq[2] = LE32(0x00030047);
        FBReq[3] = LE32(8);
        FBReq[4] = 0;
        FBReq[5] = LE32(id);
        FBReq[6] = 0;
        FBReq[7] = 0;

        mbox_exchange(FBReq, len);

        return LE32(FBReq[6]);
    }
}

/* Maximum allowed clock rate: reflects config.txt arm_freq/over_voltage, so it
   already accounts for a user's overclock rather than a fixed stock value */
ULONG get_clock_rate_max(ULONG id)
{
    if (MailboxBase)
    {
        ULONG *FBReq = (ULONG*)__req;

        FBReq[0] = 4*8;
        FBReq[1] = 0;
        FBReq[2] = 0x00030004; /* TAG_GET_CLOCKRATE_MAX */
        FBReq[3] = 8;
        FBReq[4] = 0;
        FBReq[5] = id;
        FBReq[6] = 0;
        FBReq[7] = 0;

        MB_RawCommand(FBReq);

        return FBReq[6];
    }
    else
    {
        ULONG *FBReq = (ULONG*)(((ULONG)__req + 31) & ~31);
        ULONG len = 8*4;

        FBReq[0] = LE32(4*8);
        FBReq[1] = 0;
        FBReq[2] = LE32(0x00030004);
        FBReq[3] = LE32(8);
        FBReq[4] = 0;
        FBReq[5] = LE32(id);
        FBReq[6] = 0;
        FBReq[7] = 0;

        mbox_exchange(FBReq, len);

        return LE32(FBReq[6]);
    }
}

/* Raw 32-bit board revision code: encodes board type, processor, manufacturer,
   memory size and over-voltage flag - see Emu68Info's GetBoard() bit layout */
ULONG get_board_revision()
{
    if (MailboxBase)
    {
        ULONG *FBReq = (ULONG*)__req;

        FBReq[0] = 4*7;
        FBReq[1] = 0;
        FBReq[2] = 0x00010002; /* TAG_GET_BOARD_REVISION */
        FBReq[3] = 4;
        FBReq[4] = 0;
        FBReq[5] = 0;
        FBReq[6] = 0;

        MB_RawCommand(FBReq);

        return FBReq[5];
    }
    else
    {
        ULONG *FBReq = (ULONG*)(((ULONG)__req + 31) & ~31);
        ULONG len = 7*4;

        FBReq[0] = LE32(4*7);
        FBReq[1] = 0;
        FBReq[2] = LE32(0x00010002);
        FBReq[3] = LE32(4);
        FBReq[4] = 0;
        FBReq[5] = 0;
        FBReq[6] = 0;

        mbox_exchange(FBReq, len);

        return LE32(FBReq[5]);
    }
}

/* Board serial number (64 bit, as 2 words). The firmware sends the low word
   first, so "hi" here is the first word of the answer and the serial prints
   as "<lo><hi>". With mailbox.resource the buffer comes back already
   swapped; the mailbox driven from here needs the LE32() */
void get_board_serial(ULONG *hi, ULONG *lo)
{
    if (MailboxBase)
    {
        ULONG *FBReq = (ULONG*)__req;

        FBReq[0] = 4*8;
        FBReq[1] = 0;
        FBReq[2] = 0x00010004; /* TAG_GET_BOARD_SERIAL */
        FBReq[3] = 8;
        FBReq[4] = 0;
        FBReq[5] = 0;
        FBReq[6] = 0;
        FBReq[7] = 0;

        MB_RawCommand(FBReq);

        if (hi) *hi = FBReq[5];
        if (lo) *lo = FBReq[6];
    }
    else
    {
        /* Home-made mailbox: nothing swaps the VC4-endian buffer for us, so
           the request fields still need LE32(), just not the response here */
        ULONG *FBReq = (ULONG*)(((ULONG)__req + 31) & ~31);
        ULONG len = 8*4;

        FBReq[0] = LE32(4*8);
        FBReq[1] = 0;
        FBReq[2] = LE32(0x00010004);
        FBReq[3] = LE32(8);
        FBReq[4] = 0;
        FBReq[5] = 0;
        FBReq[6] = 0;
        FBReq[7] = 0;

        mbox_exchange(FBReq, len);

        if (hi) *hi = LE32(FBReq[5]);
        if (lo) *lo = LE32(FBReq[6]);
    }
}

/* Board MAC address (48 bit, as 2 words: bytes 0-3, then bytes 4-5 in the top
   half of the second one). mailbox.resource swaps the whole buffer, so its
   words need the LE32() back; the mailbox driven from here gives them as the
   firmware wrote them, which is already this order */
void get_board_macaddr(ULONG *hi, ULONG *lo)
{
    if (MailboxBase)
    {
        ULONG *FBReq = (ULONG*)__req;

        FBReq[0] = 4*8;
        FBReq[1] = 0;
        FBReq[2] = 0x00010003; /* TAG_GET_BOARD_MACADDR */
        FBReq[3] = 8;
        FBReq[4] = 0;
        FBReq[5] = 0;
        FBReq[6] = 0;
        FBReq[7] = 0;

        MB_RawCommand(FBReq);

        if (hi) *hi = LE32(FBReq[5]);
        if (lo) *lo = LE32(FBReq[6]);
    }
    else
    {
        ULONG *FBReq = (ULONG*)(((ULONG)__req + 31) & ~31);
        ULONG len = 8*4;

        FBReq[0] = LE32(4*8);
        FBReq[1] = 0;
        FBReq[2] = LE32(0x00010003);
        FBReq[3] = LE32(8);
        FBReq[4] = 0;
        FBReq[5] = 0;
        FBReq[6] = 0;
        FBReq[7] = 0;

        mbox_exchange(FBReq, len);

        if (hi) *hi = FBReq[5];
        if (lo) *lo = FBReq[6];
    }
}

/* Physical (display) framebuffer size in pixels - cleaner and more reliable
   than parsing ".fbwidth="/".fbheight=" out of the devicetree bootargs
   string, which (like ".mem_size=") isn't guaranteed to be present */
void get_framebuffer_size(ULONG *width, ULONG *height)
{
    if (MailboxBase)
    {
        ULONG *FBReq = (ULONG*)__req;

        FBReq[0] = 4*8;
        FBReq[1] = 0;
        FBReq[2] = 0x00040003; /* TAG_GET_PHYSICAL_SIZE */
        FBReq[3] = 8;
        FBReq[4] = 0;
        FBReq[5] = 0;
        FBReq[6] = 0;
        FBReq[7] = 0;

        MB_RawCommand(FBReq);

        if (width) *width = FBReq[5];
        if (height) *height = FBReq[6];
    }
    else
    {
        ULONG *FBReq = (ULONG*)(((ULONG)__req + 31) & ~31);
        ULONG len = 8*4;

        FBReq[0] = LE32(4*8);
        FBReq[1] = 0;
        FBReq[2] = LE32(0x00040003);
        FBReq[3] = LE32(8);
        FBReq[4] = 0;
        FBReq[5] = 0;
        FBReq[6] = 0;
        FBReq[7] = 0;

        mbox_exchange(FBReq, len);

        if (width) *width = LE32(FBReq[5]);
        if (height) *height = LE32(FBReq[6]);
    }
}

ULONG get_core_voltage()
{
    if (MailboxBase)
    {
        ULONG *FBReq = (ULONG*)__req;

        FBReq[0] = 4*8;
        FBReq[1] = 0;
        FBReq[2] = 0x00030003;
        FBReq[3] = 8;
        FBReq[4] = 0;
        FBReq[5] = 1;
        FBReq[6] = 0;
        FBReq[7] = 0;
        
        MB_RawCommand(FBReq);

        return FBReq[6];
    }
    else
    {
        ULONG *FBReq = (ULONG*)(((ULONG)__req + 31) & ~31);
        ULONG len = 8*4;

        FBReq[0] = LE32(4*8);
        FBReq[1] = 0;
        FBReq[2] = LE32(0x00030003);
        FBReq[3] = LE32(8);
        FBReq[4] = 0;
        FBReq[5] = LE32(1);
        FBReq[6] = 0;
        FBReq[7] = 0;

        mbox_exchange(FBReq, len);

        return LE32(FBReq[6]);
    }
}

/* The 5 V supply of the board in millivolts, 0 when the firmware has no PMIC
   to ask (everything but the Pi 5 family) or does not answer. It is the
   "pmic_read_adc" command of the firmware (property tag 0x00030080), as
   Pi5Diag sends it: the value buffer holds a result code (0 = success), then
   the command, and the answer replaces the command with one line per channel,
   such as "  EXT5V_V volt(24)=4.81328000V" */
#define GENCMD_BYTES 1540 /* the value buffer: the result code and 1536 bytes of text */
#define GENCMD_WORDS (2 + 3 + GENCMD_BYTES / 4 + 1)

static UBYTE gencmd_request[GENCMD_WORDS * 4 + 32];

ULONG get_supply_voltage()
{
    ULONG *FBReq = (ULONG*)(((ULONG)gencmd_request + 31) & ~31);
    UBYTE *text = (UBYTE *)&FBReq[6];
    const char *name = "pmic_read_adc";
    const char *key = "EXT5V_V";
    ULONG i, whole = 0, frac = 0, scale = 100;

    if (MailboxBase == NULL && MailBox == NULL)
        return 0;

    for (i = 0; i < GENCMD_WORDS; i++)
        FBReq[i] = 0;

    FBReq[0] = LE32(GENCMD_WORDS * 4);
    FBReq[1] = 0;
    FBReq[2] = LE32(0x00030080); /* TAG_GET_GENCMD_RESULT */
    FBReq[3] = LE32(GENCMD_BYTES);
    FBReq[4] = 0;
    FBReq[5] = 0;

    for (i = 0; name[i] != 0; i++)
        text[i] = name[i];

    mbox_request(FBReq, GENCMD_WORDS * 4);

    /* no answer (the resource marks the length then), or a firmware without
       that tag or that command */
    if (FBReq[0] == 0xffffffff || !(LE32(FBReq[4]) & 0x80000000UL) || LE32(FBReq[5]) != 0)
        return 0;

    text[GENCMD_BYTES - 5] = 0;

    /* the line that starts with the key, then the number after its "=" */
    for (i = 0; text[i] != 0; i++)
    {
        ULONG k = 0;

        if (i != 0 && text[i - 1] != ' ' && text[i - 1] != '\n')
            continue;

        while (key[k] != 0 && text[i + k] == (UBYTE)key[k])
            k++;

        if (key[k] != 0 || text[i + k] != ' ')
            continue;

        i += k;

        while (text[i] != 0 && text[i] != '=' && text[i] != '\n')
            i++;

        if (text[i] != '=')
            return 0;

        for (i++; text[i] >= '0' && text[i] <= '9'; i++)
            whole = whole * 10 + (text[i] - '0');

        if (text[i] == '.')
            for (i++; text[i] >= '0' && text[i] <= '9' && scale != 0; i++, scale /= 10)
                frac += (text[i] - '0') * scale * 10;

        return whole * 1000 + frac / 10;
    }

    return 0;
}

/* The throttle flags of the firmware (property tag 0x00030046): bit 0 under-voltage,
   bit 1 ARM frequency capped, bit 2 throttled, bit 3 soft temperature limit;
   bits 16-19 are the same, since the boot. FALSE when there is no mailbox */
BOOL get_throttled(ULONG *flags)
{
    ULONG *FBReq;
    ULONG len = 7*4;

    if (MailboxBase)
    {
        FBReq = (ULONG*)__req;

        FBReq[0] = 4*7;
        FBReq[1] = 0;
        FBReq[2] = 0x00030046; /* TAG_GET_THROTTLED */
        FBReq[3] = 4;
        FBReq[4] = 0;
        FBReq[5] = 0;
        FBReq[6] = 0;

        MB_RawCommand(FBReq);

        *flags = FBReq[5];
        return TRUE;
    }

    if (MailBox == NULL)
        return FALSE;

    FBReq = (ULONG*)(((ULONG)__req + 31) & ~31);

    FBReq[0] = LE32(4*7);
    FBReq[1] = 0;
    FBReq[2] = LE32(0x00030046);
    FBReq[3] = LE32(4);
    FBReq[4] = 0;
    FBReq[5] = 0;
    FBReq[6] = 0;

    mbox_exchange(FBReq, len);

    /* a tag the firmware does not know comes back without the answer bit */
    if (!(LE32(FBReq[4]) & 0x80000000UL))
        return FALSE;

    *flags = LE32(FBReq[5]);
    return TRUE;
}
