/* GBA Duo: GBA inside Dolphin (docs/DOLPHIN-LINK.md, "GBA inside Dolphin"): a GameCube port set
 * to GBA (Integrated) in Dolphin Duo runs its GBA there, beside the GameCube, so their cable needs
 * no network; this device shows that GBA's picture and sends its buttons. */
#ifndef DREMOTE_H
#define DREMOTE_H

#include <stdbool.h>
#include <stddef.h>

#include "emu.h"

#if !defined(__wasi__) && !defined(__3DS__) && !defined(GBADS_ARMGBA)
#define DREMOTE 1
#endif

#ifdef DREMOTE
void dremote_want(bool on);     /* the game list's GBA inside Dolphin: the next game started is it */
bool dremote_wanted(void);
void dremote_begin(Emu* e);     /* that game started: connect, and show what comes */
void dremote_end(Emu* e);       /* and it ended */
bool dremote_active(void);      /* a GBA inside Dolphin on screen now */
const char* dremote_status(void); /* for the OSD and the menus: connecting, which port, what's wrong */
#else
static inline void dremote_want(bool on) { (void) on; }
static inline bool dremote_wanted(void) { return false; }
static inline void dremote_begin(Emu* e) { (void) e; }
static inline void dremote_end(Emu* e) { (void) e; }
static inline bool dremote_active(void) { return false; }
static inline const char* dremote_status(void) { return ""; }
#endif

#endif
