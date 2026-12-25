/* GBA Duo: a link cable between GBA Duos over the network, up to four GBAs (two Game Boys)
 * (docs/GBA-LINK.md).
 *
 * Each device runs both GBAs: its own game, and a copy of the other player's
 * (its ROM and its state sent over when the cable goes in), joined by mGBA's
 * own link cable (the lockstep coordinator) on the game's thread. Only the
 * buttons pressed go over the network from then on, each frame's a few
 * frames ahead, so both devices run the same two games the same way, and the
 * cable's timing is the real one whatever the network's. Every two seconds
 * both say what their two games' memory holds; if it ever differs, the cable
 * comes out and says so.
 *
 * The devices find each other on the local network (UDP broadcasts, port
 * 54981); one picks the other in the pause menu, the other accepts by picking
 * it back. */
#ifndef GLINK_H
#define GLINK_H

#include <stdbool.h>
#include <stddef.h>

#include "emu.h"

#if !defined(__wasi__) && !defined(__3DS__) && !defined(GBADS_ARMGBA) /* (armGBA, the 3DS's core: no mGBA, no link) */
#define GLINK 1
#endif

#define GLINK_TCP_PORT 54980  /* the cable */
#define GLINK_UDP_PORT 54981  /* "GBA-DUO-LINK 1": who is there */
#define GLINK_MAX_PEERS 8

typedef struct {
	char name[48]; /* the device */
	char ip[48];
	char game[64]; /* what it is playing */
	char code[5];  /* its game code */
	bool asks;     /* it has asked to link with this device: picking it accepts */
} GlinkPeer;

typedef enum {
	GL_OFF,      /* no cable */
	GL_ASKING,   /* asked the other device; waiting for it to accept */
	GL_LOBBY,    /* linked, waiting for every player's game to start */
	GL_STARTING, /* accepted: the games' copies going over */
	GL_LINKED,   /* the cable is in */
	GL_FAILED,   /* the last try or the link ended (glink_error says why) */
} GlinkState;

#ifdef GLINK
/* a game started (its cable goes in once every player's has): rom is the game's file,
 * stateDir where the other players' copies are kept, title what others see */
void glink_init(const char* stateDir); /* the search starts and this device can be found (GBA Duo started) */
void glink_shutdown(void);        /* GBA Duo closes */
/* the row in the menus (the pause menu's Controls, the game list's): its value and its note;
 * stepping it asks the next device, accepts one that asks, or (Off) takes the cable out */
const char* glink_row(char* val, size_t len);
void glink_row_step(int dir, char* note, size_t len);
void glink_start(Emu* e, const char* rom, const char* stateDir, const char* title);
void glink_stop(Emu* e);          /* the game ends: its cable comes out; the link itself stays, for the next game */
int glink_peers(GlinkPeer* out, int max); /* the GBA Duos found in the last few seconds */
void glink_pick(const char* ip, const char* name); /* ask that one (or accept its asking) */
void glink_search(void); /* look for GBA Duo across the whole network for 30 s (for routers that drop broadcasts) */
void glink_off(void);             /* the cable comes out */
void glink_service(Emu* e);       /* between frames, on the game's thread (paused too) */
GlinkState glink_state(void);
const char* glink_peer(void);     /* who it's linked to (or asking) */
const char* glink_peer_ip(void);
const char* glink_error(void);
bool glink_active(void);          /* starting or linked: no rewind, no state loads, no cheats, no fast forward */
bool glink_waiting(void);         /* linked, and the last frame waited for the other player's buttons */
int glink_player(void);           /* this device's player (1-4) while linked, 0 otherwise */
int glink_players(void);          /* how many while linked */
bool glink_hosting(void);         /* this device is player 1 (the others joined it) */
#else
static inline void glink_init(const char* stateDir) { (void) stateDir; }
static inline void glink_shutdown(void) {}
static inline const char* glink_row(char* val, size_t len) { if (len) val[0] = 0; return ""; }
static inline void glink_row_step(int dir, char* note, size_t len) { (void) dir; (void) note; (void) len; }
static inline void glink_start(Emu* e, const char* rom, const char* stateDir, const char* title) { (void) e; (void) rom; (void) stateDir; (void) title; }
static inline void glink_stop(Emu* e) { (void) e; }
static inline int glink_peers(GlinkPeer* out, int max) { (void) out; (void) max; return 0; }
static inline void glink_pick(const char* ip, const char* name) { (void) ip; (void) name; }
static inline void glink_search(void) {}
static inline void glink_off(void) {}
static inline void glink_service(Emu* e) { (void) e; }
static inline GlinkState glink_state(void) { return GL_OFF; }
static inline const char* glink_peer(void) { return ""; }
static inline const char* glink_peer_ip(void) { return ""; }
static inline const char* glink_error(void) { return ""; }
static inline bool glink_active(void) { return false; }
static inline bool glink_waiting(void) { return false; }
static inline int glink_player(void) { return 0; }
static inline int glink_players(void) { return 0; }
static inline bool glink_hosting(void) { return false; }
#endif

#endif
