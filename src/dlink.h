/* GBA Duo: the link to Dolphin over the network (docs/DOLPHIN-LINK.md).
 *
 * Dolphin's "GBA (TCP)" port device listens on TCP 54970 (data) and 49420
 * (clock); mGBA's GBASIODolphin driver is the GBA's end of that cable. Dolphin
 * Duo also says where it is on the local network: it answers a query sent to
 * UDP 54971 and sends a beacon now and then to UDP 54972 (both broadcast), so
 * nobody has to type an address. This file finds them, connects to the one
 * the player picks (on its own thread, so a slow network never holds a frame)
 * and hands the sockets to the game's core between frames. */
#ifndef DLINK_H
#define DLINK_H

#include <stdbool.h>

#include "emu.h"

#if !defined(__wasi__) && !defined(__3DS__) && !defined(GBADS_ARMGBA) /* (armGBA, the 3DS's core: no mGBA, no link) */
#define DLINK 1
#endif

#define DLINK_QUERY_PORT 54971  /* Dolphin Duo listens here for "GBA-DUO-QUERY 1" */
#define DLINK_BEACON_PORT 54972 /* GBA Duo listens here for "DOLPHIN-DUO-GBA 1" */
#define DLINK_MAX_HOSTS 8

typedef struct {
	char name[48];  /* the device's name, as its beacon gives it */
	char ip[48];    /* its address on the network */
	char ports[16]; /* the GameCube ports set to "GBA (network)", e.g. "1,2" */
	int freePorts;  /* how many of them have no GBA yet */
} DlinkHost;

typedef enum {
	DL_OFF,        /* not linked */
	DL_CONNECTING, /* a connection is being opened */
	DL_LINKED,     /* the cable is in */
	DL_FAILED,     /* the last try didn't connect (dlink_status says why) */
} DlinkState;

#ifdef DLINK
void dlink_start(void);           /* the search starts (a game started) */
void dlink_stop(Emu* e);          /* the cable comes out and the search stops (the game ends) */
int dlink_hosts(DlinkHost* out, int max); /* the Dolphins found in the last few seconds */
void dlink_connect(const char* ip, const char* name); /* plug in (on the link's thread) */
void dlink_disconnect(void);
void dlink_service(Emu* e);       /* between frames, on the game's thread: attach, detach, notice a closed link */
DlinkState dlink_state(void);
const char* dlink_peer(void);     /* who it's linked to (or trying to) */
const char* dlink_peer_ip(void);  /* and its address */
const char* dlink_error(void);
bool dlink_active(void);          /* linked: things that would break the cable's timing (rewind, run-ahead) wait */
#else
static inline void dlink_start(void) {}
static inline void dlink_stop(Emu* e) { (void) e; }
static inline int dlink_hosts(DlinkHost* out, int max) { (void) out; (void) max; return 0; }
static inline void dlink_connect(const char* ip, const char* name) { (void) ip; (void) name; }
static inline void dlink_disconnect(void) {}
static inline void dlink_service(Emu* e) { (void) e; }
static inline DlinkState dlink_state(void) { return DL_OFF; }
static inline const char* dlink_peer(void) { return ""; }
static inline const char* dlink_peer_ip(void) { return ""; }
static inline const char* dlink_error(void) { return ""; }
static inline bool dlink_active(void) { return false; }
#endif

#endif
