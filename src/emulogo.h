#ifndef EMULOGO_H
#define EMULOGO_H

#include <exec/types.h>

#define EMULOGO_WIDTH    150
#define EMULOGO_HEIGHT   150
#define EMULOGO_ROWBYTES ((EMULOGO_WIDTH + 7) / 8)

/* 1bpp mask, MSB-first, row-major: EMULOGO_ROWBYTES bytes per row */
extern const UBYTE EmuLogoMask[EMULOGO_ROWBYTES * EMULOGO_HEIGHT];

#endif /* EMULOGO_H */
