/* GBA Duo: a link cable between GBA Duos over the network (glink.h, docs/GBA-LINK.md). */
/* (mGBA is built for release, NDEBUG: its cable's structures leave out their debugging fields
 * then, so this file must see them the same way) */
#ifndef NDEBUG
#define NDEBUG
#endif
#if !defined(__wasi__) && !defined(__3DS__) && !defined(GBADS_ARMGBA) /* (armGBA, the 3DS's core: no mGBA, no link) */
/* (mGBA's first: emu.h has its own GBA_H, the screen's height, which would hide gba.h) */
#include <mgba/core/core.h>
#include <mgba/core/lockstep.h>
#include <mgba/internal/arm/arm.h>
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/io.h>
#include <mgba/internal/gba/sio.h>
#include <mgba/internal/gba/sio/lockstep.h>
#include <mgba/internal/gb/gb.h>
#include <mgba/internal/gb/io.h>
#include <mgba/internal/gb/sio.h>
#include <mgba/internal/gb/sio/lockstep.h>
#undef GBA_H
#endif
#include "glink.h"
#include "i18n.h"

#ifdef GLINK

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include "netsweep.h"
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

#ifndef GBADS_VERSION
#define GBADS_VERSION "?"
#endif

uint32_t doCrc32(const void* buf, size_t size); /* (libmgba's) */

#define PROTO 4
#define MAGIC 0x314C4447u     /* "GDL1" */
#define MAXP 4                /* players: the GBA's cable takes four; the Game Boy's two */
#define PEER_TTL 6.0          /* a device not heard from for this long is gone from the list */
#define ANNOUNCE_EVERY 1.5
#define RING 512              /* frames of buttons kept, each player's */
#define DELAY 4               /* frames between a press and its frame: time for it to cross the network (twice, through player 1) */
#define HASH_EVERY 120        /* frames between the memory checks */
#define HASHES 16
#define BLOB_MAX (40u * 1024 * 1024)
#define WAIT_MS 14            /* the most a frame waits for another player's buttons before the loop goes on */

enum { M_HELLO = 1, M_ROSTER, M_BLOB, M_INPUT, M_HASH, M_DESYNC, M_BYE, M_DENY, M_READY };
enum { B_ROM = 0, B_STATE = 1 };

typedef struct {
	GlinkPeer p;
	uint32_t id;
	double seen;
} Found;

typedef struct {
	uint32_t magic, proto, id, platform;
	char version[24], name[48], game[64], code[4];
} Hello;

typedef struct {
	int sock;        /* (player 1's) a player's cable, -1: none */
	uint32_t id;
	char name[48], ip[48];
	bool inGame;     /* its game has started (M_READY) */
	int platform;    /* and is a GBA (mPLATFORM_GBA) or a Game Boy (mPLATFORM_GB) game */
} Member;

/* ---- the network's side (the link's thread; N.lock). Player 1 (the device that accepted) has a
 * cable to each other player and passes on what each sends; the others have one, to player 1. */
static struct {
	pthread_mutex_t lock, wlock;
	pthread_cond_t cond;
	pthread_t thread;
	bool running, quit;
	uint32_t myId;
	char myName[48], myGame[64], myCode[5];
	int myPlatform;
	bool inGame;   /* this device's game has started (glink_start..glink_stop) */
	char dir[1024]; /* <state_dir>/link */
	Found found[GLINK_MAX_PEERS];
	int nFound;
	bool wantSearch;    /* the menu asked for a search of the whole network (glink_search) */
	double searchUntil; /* (the thread's copy, for the menus) */
	int pend;      /* a device that connected and hasn't been accepted (-1: none) */
	Hello pendHello;
	bool pendHelloed;
	char pendIp[48];
	bool wantPick, wantOff;
	char pickIp[48], pickName[48];
	GlinkState state;
	char error[192];
	char peer[160], peerIp[48]; /* who: player 1's name (or the others', on player 1), its address */
	/* the session */
	bool host;              /* this device is player 1 */
	int hostSock;           /* the others: the cable to player 1 (-1: none); asking: the one being asked */
	Member mem[MAXP];       /* player 1: the others, by player (mem[0] unused) */
	int me, n;              /* this device's player (0-3) and how many there are */
	char names[MAXP][48];
	uint32_t epoch;         /* the roster's number: a new one, the games go over again */
	bool roster;            /* there is a roster (the session is on) */
	bool ready;             /* every player's game has started, all of one kind: the cable goes in */
	char why[160];          /* (player 1) why not ready, for the menu */
	bool inGameOf[MAXP];    /* (the roster's) which players' games have started */
	uint64_t rtcBase;
	bool gone;              /* the session ended: N.error says why */
	/* what the others sent, for this epoch */
	uint8_t* blob[MAXP][2];
	size_t blobN[MAXP][2];
	uint16_t keys[MAXP][RING];
	uint32_t keysAt[MAXP][RING];
	uint32_t hashAt[MAXP][MAXP][HASHES], hash[MAXP][MAXP][HASHES]; /* [from][player][slot] */
	bool desync;
} N = { .lock = PTHREAD_MUTEX_INITIALIZER, .wlock = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER, .pend = -1, .hostSock = -1 };

/* ---- the game thread's side: the GBAs */
typedef struct {
	struct mLockstepUser d;
	int id;
	bool asleep;
} User;

static struct {
	Emu* a;            /* this device's game */
	Emu other[MAXP];   /* the other players' copies */
	bool otherOpen[MAXP];
	char rom[1024], dir[1024];
	int local, n;      /* this device's player, how many */
	Emu* core[MAXP];   /* by player */
	struct GBASIOLockstepCoordinator coord;
	struct GBASIOLockstepDriver drv[MAXP];
	User user[MAXP];
	struct GBASIODriver* before; /* the driver this device's game had (the Game Boy Player's, or none) */
	bool linked, snap, sent;
	bool gb;           /* Game Boy games: mGBA's Game Boy cable (GBSIOLockstep) instead of the GBA's */
	uint32_t epoch;
	uint32_t frame[MAXP];  /* frames run by each player since the cable went in */
	bool started[MAXP];    /* this frame's buttons given */
	bool begun;            /* this device's frame under way (its buttons sent) */
	uint16_t myKeys[RING];
	uint16_t held;       /* buttons pressed since the last frame began */
	uint64_t rtcBase;
	int rtcOverride;
	int64_t rtcValue;
	uint32_t myHashAt[MAXP][HASHES], myHash[MAXP][HASHES];
	bool waiting;
	pthread_t sender;
	bool senderOn;
	uint8_t* out[2];
	size_t outN[2];
} G;

static double now_s(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void put32(uint8_t* p, uint32_t v) {
	p[0] = v, p[1] = v >> 8, p[2] = v >> 16, p[3] = v >> 24;
}
static uint32_t get32(const uint8_t* p) {
	return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t) p[3] << 24;
}

static bool send_all(int s, const void* b, size_t n) {
	const uint8_t* p = b;
	while (n) {
		ssize_t k = send(s, p, n, MSG_NOSIGNAL);
		if (k <= 0) {
			if (k < 0 && errno == EINTR) continue;
			return false;
		}
		p += k, n -= (size_t) k;
	}
	return true;
}

static bool recv_all(int s, void* b, size_t n) {
	uint8_t* p = b;
	while (n) {
		ssize_t k = recv(s, p, n, 0);
		if (k <= 0) {
			if (k < 0 && errno == EINTR) continue;
			return false;
		}
		p += k, n -= (size_t) k;
	}
	return true;
}

/* a message: its type, its length (4 bytes), then that many bytes; written whole (N.wlock) */
static bool send_msg(int s, int type, const void* a, size_t an, const void* b, size_t bn) {
	if (s < 0) return false;
	uint8_t h[5] = { (uint8_t) type };
	put32(h + 1, (uint32_t) (an + bn));
	pthread_mutex_lock(&N.wlock);
	bool ok = send_all(s, h, 5) && (!an || send_all(s, a, an)) && (!bn || send_all(s, b, bn));
	pthread_mutex_unlock(&N.wlock);
	return ok;
}

/* (N.lock held) the sockets a message from this device goes to: player 1 to every other, the others to player 1 */
static int targets(int* out) {
	int k = 0;
	if (N.host) {
		for (int p = 1; p < MAXP; ++p)
			if (N.mem[p].sock >= 0) out[k++] = N.mem[p].sock;
	} else if (N.hostSock >= 0) {
		out[k++] = N.hostSock;
	}
	return k;
}

static void send_out(int type, const void* a, size_t an, const void* b, size_t bn) {
	int t[MAXP];
	pthread_mutex_lock(&N.lock);
	int k = targets(t);
	pthread_mutex_unlock(&N.lock);
	for (int i = 0; i < k; ++i) send_msg(t[i], type, a, an, b, bn);
}

static void device_name(char* out, size_t n) {
	out[0] = 0;
#ifdef __ANDROID__
	char v[PROP_VALUE_MAX] = "";
	if (__system_property_get("ro.product.model", v) > 0) snprintf(out, n, "%s", v);
#endif
	if (!out[0] && gethostname(out, n) != 0) snprintf(out, n, "GBA Duo");
	out[n - 1] = 0;
}

static Sweep sweep; /* (the link's thread's) */

static void announce_msg(char* msg, size_t len) {
	pthread_mutex_lock(&N.lock);
	snprintf(msg, len, "GBA-DUO-LINK 1\nid=%u\nname=%s\ngame=%s\ncode=%s\n", N.myId, N.myName, N.myGame, N.myCode);
	pthread_mutex_unlock(&N.lock);
}

static void announce(int s) {
	char msg[256];
	announce_msg(msg, sizeof(msg));
	/* straight to each device heard, too: where broadcasts don't get through, a search finds one and this keeps it */
	char direct[GLINK_MAX_PEERS][48];
	int nDirect = 0;
	pthread_mutex_lock(&N.lock);
	for (int i = 0; i < N.nFound && nDirect < GLINK_MAX_PEERS; ++i) snprintf(direct[nDirect++], sizeof(direct[0]), "%s", N.found[i].p.ip);
	pthread_mutex_unlock(&N.lock);
	for (int i = 0; i < nDirect; ++i) send_to_ip(s, msg, direct[i], GLINK_UDP_PORT);
	struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(GLINK_UDP_PORT) };
	to.sin_addr.s_addr = htonl(INADDR_BROADCAST);
	sendto(s, msg, strlen(msg), 0, (struct sockaddr*) &to, sizeof(to));
	/* and each network's own broadcast address: some phones' Wi-Fi (and hotspots) drop 255.255.255.255 */
	struct ifaddrs* ifs;
	if (getifaddrs(&ifs) != 0) return;
	for (struct ifaddrs* i = ifs; i; i = i->ifa_next) {
		if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !(i->ifa_flags & IFF_BROADCAST) || !i->ifa_broadaddr) continue;
		struct sockaddr_in b = *(struct sockaddr_in*) i->ifa_broadaddr;
		b.sin_port = htons(GLINK_UDP_PORT);
		sendto(s, msg, strlen(msg), 0, (struct sockaddr*) &b, sizeof(b));
	}
	freeifaddrs(ifs);
}

static void heard(const char* msg, const char* ip) {
	if (strncmp(msg, "GBA-DUO-LINK 1\n", 15)) return;
	Found f = { 0 };
	snprintf(f.p.ip, sizeof(f.p.ip), "%s", ip);
	snprintf(f.p.name, sizeof(f.p.name), "%s", ip);
	for (const char* p = strchr(msg, '\n'); p && *p; p = strchr(p, '\n')) {
		++p;
		const char* e = strchr(p, '\n');
		int n = e ? (int) (e - p) : (int) strlen(p);
		if (n > 3 && !strncmp(p, "id=", 3)) f.id = (uint32_t) strtoul(p + 3, NULL, 10);
		else if (n > 5 && !strncmp(p, "name=", 5)) snprintf(f.p.name, sizeof(f.p.name), "%.*s", n - 5, p + 5);
		else if (n > 5 && !strncmp(p, "game=", 5)) snprintf(f.p.game, sizeof(f.p.game), "%.*s", n - 5, p + 5);
		else if (n > 5 && !strncmp(p, "code=", 5)) snprintf(f.p.code, sizeof(f.p.code), "%.*s", n - 5 > 4 ? 4 : n - 5, p + 5);
	}
	pthread_mutex_lock(&N.lock);
	if (f.id != N.myId) {
		int i = 0;
		while (i < N.nFound && N.found[i].id != f.id) ++i;
		if (i == N.nFound) {
			if (N.nFound == GLINK_MAX_PEERS) i = 0;
			else ++N.nFound;
			fprintf(stderr, "gba link: found %s at %s (%s)\n", f.p.name, ip, f.p.game);
		}
		f.seen = now_s();
		N.found[i] = f;
	}
	pthread_mutex_unlock(&N.lock);
}

/* (tests: GBADS_GBALINK_PORT=<port> listens there instead, and an address may say "ip:port") */
static int tcp_port(void) {
	const char* p = getenv("GBADS_GBALINK_PORT");
	return p && atoi(p) > 0 ? atoi(p) : GLINK_TCP_PORT;
}

static int connect_to(const char* where, char* err, size_t errLen) {
	char ip[48];
	snprintf(ip, sizeof(ip), "%s", where);
	int port = GLINK_TCP_PORT;
	char* colon = strchr(ip, ':');
	if (colon) *colon = 0, port = atoi(colon + 1);
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
	if (inet_pton(AF_INET, ip, &a.sin_addr) != 1) {
		snprintf(err, errLen, "Not an address: %s", ip);
		return -1;
	}
	int s = socket(AF_INET, SOCK_STREAM, 0);
	if (s < 0) return -1;
	fcntl(s, F_SETFL, fcntl(s, F_GETFL) | O_NONBLOCK);
	int r = connect(s, (struct sockaddr*) &a, sizeof(a));
	if (r < 0 && errno == EINPROGRESS) {
		struct pollfd p = { .fd = s, .events = POLLOUT };
		r = poll(&p, 1, 3000) == 1 ? 0 : -1;
		int so = 0;
		socklen_t sl = sizeof(so);
		if (!r && (getsockopt(s, SOL_SOCKET, SO_ERROR, &so, &sl) || so)) r = -1, errno = so;
		else if (r) errno = ETIMEDOUT;
	}
	if (r < 0) {
		snprintf(err, errLen, errno == ECONNREFUSED ? tr("%s isn't in a GBA game") : tr("No answer from %s"), ip);
		close(s);
		return -1;
	}
	fcntl(s, F_SETFL, fcntl(s, F_GETFL) & ~O_NONBLOCK);
	return s;
}

static void tune(int s) {
	int one = 1;
	setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
	struct timeval tv = { .tv_sec = 20 };
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
}

static Hello my_hello(void) {
	Hello h;
	memset(&h, 0, sizeof(h));
	h.magic = MAGIC, h.proto = PROTO, h.id = N.myId, h.platform = (uint32_t) (N.myPlatform & 0xFF) | (N.inGame ? 0x100 : 0);
	snprintf(h.version, sizeof(h.version), "%s", GBADS_VERSION);
	snprintf(h.name, sizeof(h.name), "%s", N.myName);
	snprintf(h.game, sizeof(h.game), "%s", N.myGame);
	memcpy(h.code, N.myCode, 4);
	return h;
}

static void drop(int* s) {
	if (*s >= 0) {
		shutdown(*s, SHUT_RDWR);
		close(*s);
	}
	*s = -1;
}

/* (N.lock held) everything of the session goes: the cables out, saying why (NULL: nothing to say) */
static void end_session(const char* why, bool failed) {
	int t[MAXP];
	int k = targets(t);
	pthread_mutex_unlock(&N.lock);
	for (int i = 0; i < k; ++i) send_msg(t[i], M_BYE, NULL, 0, NULL, 0);
	pthread_mutex_lock(&N.lock);
	for (int p = 1; p < MAXP; ++p) drop(&N.mem[p].sock);
	drop(&N.hostSock);
	N.host = false;
	N.roster = false;
	N.n = 0;
	N.gone = true;
	N.state = failed ? GL_FAILED : GL_OFF;
	if (why) snprintf(N.error, sizeof(N.error), "%s", why);
	pthread_cond_broadcast(&N.cond);
}

/* (N.lock held) the roster's names, for the menu: the others' */
static void peer_names(void) {
	N.peer[0] = 0;
	for (int p = 0; p < N.n; ++p) {
		if (p == N.me) continue;
		size_t l = strlen(N.peer);
		snprintf(N.peer + l, sizeof(N.peer) - l, "%s%s", l ? ", " : "", N.names[p]);
	}
}

/* (N.lock held) a new roster from player 1: the games go over again, numbered epoch */
static void roster_reset(void) {
	for (int p = 0; p < MAXP; ++p)
		for (int k = 0; k < 2; ++k) free(N.blob[p][k]), N.blob[p][k] = NULL, N.blobN[p][k] = 0;
	memset(N.keysAt, 0xFF, sizeof(N.keysAt));
	memset(N.hashAt, 0xFF, sizeof(N.hashAt));
	N.desync = false;
	N.gone = false;
	N.roster = true;
	N.state = N.ready ? GL_STARTING : GL_LOBBY;
	N.error[0] = 0;
	peer_names();
	pthread_cond_broadcast(&N.cond);
}

/* (N.lock held; player 1) the players as they are now go out to everyone, and the games go over again.
 * Players are numbered in the order they joined, left ones' places closed up. */
static void host_roster(void) {
	Member m[MAXP];
	int n = 1;
	for (int p = 1; p < MAXP; ++p)
		if (N.mem[p].sock >= 0) m[n++] = N.mem[p];
	for (int p = 1; p < MAXP; ++p) N.mem[p].sock = -1;
	for (int p = 1; p < n; ++p) N.mem[p] = m[p];
	if (n < 2) {
		N.host = false;
		N.roster = false;
		N.n = 0;
		N.gone = true;
		N.state = GL_FAILED;
		pthread_cond_broadcast(&N.cond);
		return;
	}
	N.host = true;
	N.me = 0;
	N.n = n;
	++N.epoch;
	N.rtcBase = (uint64_t) time(NULL) * 1000u;
	snprintf(N.names[0], sizeof(N.names[0]), "%s", N.myName);
	for (int p = 1; p < n; ++p) snprintf(N.names[p], sizeof(N.names[p]), "%s", N.mem[p].name);
	snprintf(N.peerIp, sizeof(N.peerIp), "%s", N.mem[1].ip);
	/* ready when every player's game has started, all GBA games or all Game Boy ones */
	N.inGameOf[0] = N.inGame;
	bool ready = N.inGame;
	N.why[0] = 0;
	for (int p = 1; p < n; ++p) {
		N.inGameOf[p] = N.mem[p].inGame;
		ready = ready && N.mem[p].inGame;
		if (N.inGame && N.mem[p].inGame && N.mem[p].platform != N.myPlatform) {
			ready = false;
			snprintf(N.why, sizeof(N.why), tr("%s is playing a %s game, this device a %s one: they can't link"), N.mem[p].name,
			         N.mem[p].platform == mPLATFORM_GB ? "Game Boy" : "GBA", N.myPlatform == mPLATFORM_GB ? "Game Boy" : "GBA");
		}
	}
	if (ready && N.myPlatform == mPLATFORM_GB && n > 2) {
		ready = false;
		snprintf(N.why, sizeof(N.why), "%s", tr("Game Boy games link two players, not more"));
	}
	N.ready = ready;
	roster_reset();
	fprintf(stderr, "gba link: %d players (epoch %u, %s), this device is player 1\n", n, N.epoch, ready ? "every game on" : "waiting for games");
	uint8_t r[20 + MAXP * 48 + MAXP + 1 + 160];
	memset(r, 0, sizeof(r));
	put32(r, N.epoch), put32(r + 4, (uint32_t) n);
	put32(r + 12, (uint32_t) N.rtcBase), put32(r + 16, (uint32_t) (N.rtcBase >> 32));
	for (int p = 0; p < n; ++p) memcpy(r + 20 + p * 48, N.names[p], 48);
	for (int p = 0; p < n; ++p) r[20 + n * 48 + p] = N.inGameOf[p];
	r[20 + n * 48 + n] = ready;
	memcpy(r + 20 + n * 48 + n + 1, N.why, 160);
	size_t rn = 20 + (size_t) n * 48 + (size_t) n + 1 + 160;
	int socks[MAXP];
	for (int p = 1; p < n; ++p) socks[p] = N.mem[p].sock;
	pthread_mutex_unlock(&N.lock);
	for (int p = 1; p < n; ++p) {
		put32(r + 8, (uint32_t) p);
		send_msg(socks[p], M_ROSTER, r, rn, NULL, 0);
	}
	pthread_mutex_lock(&N.lock);
}

static bool hello_ok(const Hello* h, char* err, size_t errLen) {
	if (h->magic != MAGIC || h->proto != PROTO) {
		snprintf(err, errLen, "%s", tr("The other device has another version of GBA Duo"));
		return false;
	}
	if (strncmp(h->version, GBADS_VERSION, sizeof(h->version))) {
		snprintf(err, errLen, tr("Both devices need the same GBA Duo: this one has %s, the other %.24s"), GBADS_VERSION, h->version);
		return false;
	}
	return true;
}

static int max_players(void) {
	return MAXP; /* (Game Boy games: two; the roster says so once the games are known) */
}

/* (N.lock held) the device that asked is accepted: this one is (or stays) player 1 */
static void accept_pend(void) {
	int slot = 0;
	for (int p = 1; p < MAXP && !slot; ++p)
		if (N.mem[p].sock < 0 && p < max_players()) slot = p;
	if (!slot || (!N.host && N.hostSock >= 0)) {
		int s = N.pend;
		N.pend = -1;
		N.pendHelloed = false;
		const char* why = tr("No room for another player");
		pthread_mutex_unlock(&N.lock);
		send_msg(s, M_DENY, why, strlen(why), NULL, 0);
		close(s);
		pthread_mutex_lock(&N.lock);
		return;
	}
	Member* m = &N.mem[slot];
	m->sock = N.pend;
	m->id = N.pendHello.id;
	snprintf(m->name, sizeof(m->name), "%s", N.pendHello.name);
	snprintf(m->ip, sizeof(m->ip), "%s", N.pendIp);
	m->inGame = false;
	m->platform = (int) N.pendHello.platform;
	if (N.pendHello.platform & 0x100) m->inGame = true, m->platform = (int) (N.pendHello.platform & 0xFF); /* (it asked from inside a game) */
	N.pend = -1;
	N.pendHelloed = false;
	const char* min = getenv("GBADS_GBALINK_MIN"); /* (tests: the roster waits for that many players) */
	int have = 1;
	for (int p = 1; p < MAXP; ++p) have += N.mem[p].sock >= 0;
	if (min && have < atoi(min)) {
		N.host = true;
		return;
	}
	host_roster();
}

/* a message from player p's cable (player 1), or from player 1's (the others) (N.lock not held) */
static void got(int s, int type, uint8_t* b, size_t n) {
	pthread_mutex_lock(&N.lock);
	int from = -1; /* (player 1) the player whose cable it came on */
	if (N.host) {
		for (int p = 1; p < MAXP; ++p)
			if (N.mem[p].sock == s) from = p;
	} else if (s == N.hostSock) {
		from = 0;
	}
	if (from < 0) {
		pthread_mutex_unlock(&N.lock);
		free(b);
		return;
	}
	/* what player 1 passes on: to every other player but the one it came from */
	int fwd[MAXP], nf = 0;
	bool pass = false;
	switch (type) {
	case M_ROSTER:
		if (!N.host && n >= 20) {
			uint32_t pl = get32(b + 4);
			if (pl >= 2 && pl <= MAXP && n >= 20 + pl * 48) {
				N.epoch = get32(b);
				N.n = (int) pl;
				N.me = (int) get32(b + 8);
				N.rtcBase = get32(b + 12) | (uint64_t) get32(b + 16) << 32;
				for (int p = 0; p < N.n; ++p) memcpy(N.names[p], b + 20 + p * 48, 48), N.names[p][47] = 0;
				size_t at = 20 + pl * 48;
				N.ready = false;
				N.why[0] = 0;
				if (n >= at + pl + 1) {
					for (int p = 0; p < N.n; ++p) N.inGameOf[p] = b[at + p];
					N.ready = b[at + pl];
					if (n >= at + pl + 1 + 160) memcpy(N.why, b + at + pl + 1, 160), N.why[159] = 0;
				}
				roster_reset();
				fprintf(stderr, "gba link: %d players (epoch %u), this device is player %d\n", N.n, N.epoch, N.me + 1);
			}
		}
		break;
	case M_BLOB:
		if (n >= 6 && get32(b) == N.epoch && b[4] < MAXP && b[5] <= B_STATE && (N.host ? b[4] == from : true)) {
			int p = b[4], k = b[5];
			uint32_t ep = N.epoch;
			if (N.host) { /* (passed on first: once it's kept, the game's thread may take it) */
				for (int q = 1; q < MAXP; ++q)
					if (q != from && N.mem[q].sock >= 0) fwd[nf++] = N.mem[q].sock;
				pthread_mutex_unlock(&N.lock);
				for (int i = 0; i < nf; ++i) send_msg(fwd[i], type, b, n, NULL, 0);
				pthread_mutex_lock(&N.lock);
				nf = 0;
			}
			if (N.epoch == ep) {
				free(N.blob[p][k]);
				N.blob[p][k] = b, N.blobN[p][k] = n;
				b = NULL; /* (kept) */
				fprintf(stderr, "gba link: got player %d's %s (%zu bytes)\n", p + 1, k ? "state" : "game", n - 6);
			}
		}
		break;
	case M_INPUT:
		if (n >= 5 && get32(b) == N.epoch && b[4] < MAXP && (N.host ? b[4] == from : true)) {
			int p = b[4];
			for (size_t i = 5; i + 6 <= n; i += 6) {
				uint32_t f = get32(b + i);
				N.keys[p][f % RING] = (uint16_t) (b[i + 4] | b[i + 5] << 8);
				N.keysAt[p][f % RING] = f;
			}
			pass = N.host;
		}
		break;
	case M_HASH:
		if (n >= 14 && get32(b) == N.epoch && b[4] < MAXP && b[5] < MAXP) {
			int src = N.host ? from : 0, p = b[5];
			uint32_t f = get32(b + 6), h = get32(b + 10);
			int slot = (int) (f / HASH_EVERY) % HASHES;
			N.hashAt[src][p][slot] = f, N.hash[src][p][slot] = h;
		}
		break;
	case M_READY:
		if (N.host && n >= 5) {
			N.mem[from].inGame = b[0];
			N.mem[from].platform = (int) get32(b + 1);
			fprintf(stderr, "gba link: player %d's game %s\n", from + 1, b[0] ? "started" : "ended");
			host_roster();
		}
		break;
	case M_DESYNC:
		if (n >= 4 && get32(b) == N.epoch) N.desync = true;
		break;
	case M_BYE:
	case M_DENY:
		if (N.host) {
			/* a player left: the others go on without it (or the session ends, with one left) */
			fprintf(stderr, "gba link: player %d (%s) left\n", from + 1, N.mem[from].name);
			char why[192];
			snprintf(why, sizeof(why), tr("%s left the link"), N.mem[from].name);
			drop(&N.mem[from].sock);
			host_roster();
			if (!N.roster) snprintf(N.error, sizeof(N.error), "%s", why);
		} else {
			char why[192];
			if (type == M_DENY && n) snprintf(why, sizeof(why), "%.*s", (int) (n < 180 ? n : 180), (const char*) b);
			else snprintf(why, sizeof(why), tr("%s left the link"), N.roster ? N.names[0] : N.peer);
			end_session(why, true);
		}
		break;
	}
	if (pass)
		for (int p = 1; p < MAXP; ++p)
			if (p != from && N.mem[p].sock >= 0) fwd[nf++] = N.mem[p].sock;
	pthread_cond_broadcast(&N.cond);
	pthread_mutex_unlock(&N.lock);
	for (int i = 0; i < nf; ++i) send_msg(fwd[i], type, b, n, NULL, 0);
	free(b);
}

/* read one message; false: the other end has gone */
static bool read_msg(int s, int* type, uint8_t** b, size_t* n) {
	uint8_t h[5];
	if (!recv_all(s, h, 5)) return false;
	*type = h[0];
	*n = get32(h + 1);
	if (*n > BLOB_MAX) return false;
	*b = malloc(*n ? *n : 1);
	if (!*b) return false;
	if (*n && !recv_all(s, *b, *n)) {
		free(*b);
		return false;
	}
	return true;
}

/* (N.lock held) a cable that closed: who it was decides what follows */
static void closed(int s) {
	if (N.host) {
		for (int p = 1; p < MAXP; ++p)
			if (N.mem[p].sock == s) {
				fprintf(stderr, "gba link: player %d (%s) went away\n", p + 1, N.mem[p].name);
				char why[192];
				snprintf(why, sizeof(why), tr("%s left the link"), N.mem[p].name);
				drop(&N.mem[p].sock);
				host_roster();
				if (!N.roster) snprintf(N.error, sizeof(N.error), "%s", why);
				return;
			}
	} else if (s == N.hostSock) {
		char why[192];
		if (N.roster) snprintf(why, sizeof(why), tr("%s left the link"), N.names[0]);
		else snprintf(why, sizeof(why), tr("%s said no, or left"), N.peer);
		drop(&N.hostSock);
		end_session(why, true);
	}
}

static void* net_thread(void* arg) {
	(void) arg;
	int u = socket(AF_INET, SOCK_DGRAM, 0);
	int one = 1;
	if (u >= 0) {
		setsockopt(u, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
		setsockopt(u, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
		struct sockaddr_in me = { .sin_family = AF_INET, .sin_port = htons(GLINK_UDP_PORT), .sin_addr.s_addr = htonl(INADDR_ANY) };
		if (bind(u, (struct sockaddr*) &me, sizeof(me)) != 0) fprintf(stderr, "gba link: can't listen on UDP %d (%s)\n", GLINK_UDP_PORT, strerror(errno));
	}
	int l = socket(AF_INET, SOCK_STREAM, 0);
	if (l >= 0) {
		setsockopt(l, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
		struct sockaddr_in me = { .sin_family = AF_INET, .sin_port = htons(tcp_port()), .sin_addr.s_addr = htonl(INADDR_ANY) };
		if (bind(l, (struct sockaddr*) &me, sizeof(me)) != 0 || listen(l, 4) != 0) {
			fprintf(stderr, "gba link: can't listen on TCP %d (%s): this device can only ask\n", tcp_port(), strerror(errno));
			close(l);
			l = -1;
		}
	}
	double lastAnnounce = 0;
	sweep_start(&sweep, now_s()); /* (a search of the whole network as the app starts, too) */
	pthread_mutex_lock(&N.lock);
	N.searchUntil = sweep.until;
	while (!N.quit) {
		if (N.wantOff) {
			N.wantOff = false;
			drop(&N.pend);
			N.pendHelloed = false;
			if (N.host || N.hostSock >= 0) end_session(NULL, false);
			N.state = GL_OFF;
			N.gone = false;
		}
		if (N.wantPick) {
			N.wantPick = false;
			char ip[48], name[48];
			snprintf(ip, sizeof(ip), "%s", N.pickIp);
			snprintf(name, sizeof(name), "%s", N.pickName);
			if (N.pend >= 0 && N.pendHelloed && !strcmp(N.pendIp, ip)) {
				accept_pend(); /* (it asked: this device is player 1) */
			} else if (N.host) {
				snprintf(N.error, sizeof(N.error), "%s", tr("This device is player 1: the others ask it"));
			} else {
				if (N.hostSock >= 0) end_session(NULL, false);
				N.state = GL_ASKING;
				N.gone = false;
				snprintf(N.peer, sizeof(N.peer), "%s", name);
				snprintf(N.peerIp, sizeof(N.peerIp), "%s", ip);
				N.error[0] = 0;
				Hello h = my_hello();
				pthread_mutex_unlock(&N.lock);
				char err[160] = "";
				fprintf(stderr, "gba link: asking %s (%s)\n", name, ip);
				int s = connect_to(ip, err, sizeof(err));
				if (s >= 0) tune(s);
				bool ok = s >= 0 && send_msg(s, M_HELLO, &h, sizeof(h), NULL, 0);
				pthread_mutex_lock(&N.lock);
				if (N.state == GL_ASKING && !N.wantPick && ok) {
					N.hostSock = s;
				} else {
					if (s >= 0) close(s);
					if (N.state == GL_ASKING && !N.wantPick) {
						N.state = GL_FAILED;
						snprintf(N.error, sizeof(N.error), "%s", err[0] ? err : tr("Couldn't reach it"));
						fprintf(stderr, "gba link: %s\n", N.error);
					}
				}
			}
			continue;
		}
		int fds[MAXP + 1], nfd = 0;
		if (N.hostSock >= 0) fds[nfd++] = N.hostSock;
		for (int p = 1; p < MAXP; ++p)
			if (N.mem[p].sock >= 0) fds[nfd++] = N.mem[p].sock;
		int pend = N.pend;
		pthread_mutex_unlock(&N.lock);

		double t = now_s();
		pthread_mutex_lock(&N.lock);
		bool search = N.wantSearch;
		N.wantSearch = false;
		pthread_mutex_unlock(&N.lock);
		if (search) {
			sweep_start(&sweep, t);
			fprintf(stderr, "gba link: searching the whole network\n");
		}
		if (u >= 0 && t - lastAnnounce >= ANNOUNCE_EVERY) {
			announce(u);
			lastAnnounce = t;
		}
		if (u >= 0 && sweep_on(&sweep, t)) {
			char msg[256];
			announce_msg(msg, sizeof(msg));
			sweep_step(&sweep, u, msg, GLINK_UDP_PORT, t);
		}
		struct pollfd p[MAXP + 4];
		int np = 0, iu = -1, il = -1, ip = -1, i0 = -1;
		if (u >= 0) iu = np, p[np++] = (struct pollfd) { .fd = u, .events = POLLIN };
		if (l >= 0) il = np, p[np++] = (struct pollfd) { .fd = l, .events = POLLIN };
		if (pend >= 0) ip = np, p[np++] = (struct pollfd) { .fd = pend, .events = POLLIN };
		i0 = np;
		for (int i = 0; i < nfd; ++i) p[np++] = (struct pollfd) { .fd = fds[i], .events = POLLIN };
		int r = np ? poll(p, np, 100) : (usleep(100000), 0);
		if (r > 0 && iu >= 0 && (p[iu].revents & POLLIN)) {
			char buf[512];
			struct sockaddr_in from;
			socklen_t fl = sizeof(from);
			ssize_t k = recvfrom(u, buf, sizeof(buf) - 1, 0, (struct sockaddr*) &from, &fl);
			if (k > 0) {
				buf[k] = 0;
				char addr[48];
				inet_ntop(AF_INET, &from.sin_addr, addr, sizeof(addr));
				heard(buf, addr);
			}
		}
		if (r > 0 && il >= 0 && (p[il].revents & POLLIN)) {
			struct sockaddr_in from;
			socklen_t fl = sizeof(from);
			int s = accept(l, (struct sockaddr*) &from, &fl);
			if (s >= 0) {
				pthread_mutex_lock(&N.lock);
				if (N.pend >= 0) {
					close(s); /* (one asking at a time) */
				} else {
					tune(s);
					N.pend = s;
					N.pendHelloed = false;
					inet_ntop(AF_INET, &from.sin_addr, N.pendIp, sizeof(N.pendIp));
				}
				pthread_mutex_unlock(&N.lock);
			}
		}
		if (r > 0 && ip >= 0 && (p[ip].revents & (POLLIN | POLLHUP | POLLERR))) {
			int type;
			uint8_t* b = NULL;
			size_t n = 0;
			bool ok = read_msg(pend, &type, &b, &n);
			pthread_mutex_lock(&N.lock);
			if (!ok || type != M_HELLO || n < sizeof(Hello)) {
				if (N.pend == pend) drop(&N.pend), N.pendHelloed = false;
			} else if (N.pend == pend) {
				Hello h;
				memcpy(&h, b, sizeof(h));
				h.name[sizeof(h.name) - 1] = h.game[sizeof(h.game) - 1] = h.version[sizeof(h.version) - 1] = 0;
				char err[192];
				if (!hello_ok(&h, err, sizeof(err))) {
					fprintf(stderr, "gba link: %s asked, but: %s\n", h.name, err);
					int s = N.pend;
					N.pend = -1;
					pthread_mutex_unlock(&N.lock);
					send_msg(s, M_DENY, err, strlen(err), NULL, 0);
					close(s);
					pthread_mutex_lock(&N.lock);
				} else if (!N.host && N.hostSock >= 0 && N.roster) {
					/* this device is another player's: it can't take more */
					char why[192];
					snprintf(why, sizeof(why), tr("%s is linked to %s: ask that one"), N.myName, N.names[0]);
					int s = N.pend;
					N.pend = -1;
					pthread_mutex_unlock(&N.lock);
					send_msg(s, M_DENY, why, strlen(why), NULL, 0);
					close(s);
					pthread_mutex_lock(&N.lock);
				} else if (N.state == GL_ASKING && !strcmp(N.peerIp, N.pendIp) && N.hostSock >= 0) {
					/* both asked each other: the one with the larger number takes the other's asking */
					if (N.myId > h.id) {
						drop(&N.hostSock);
						N.pendHello = h;
						accept_pend();
					} else {
						drop(&N.pend);
					}
				} else {
					N.pendHello = h;
					N.pendHelloed = true;
					fprintf(stderr, "gba link: %s (%s) asks to link (%s)\n", h.name, N.pendIp, h.game);
					if (getenv("GBADS_GBALINK_ACCEPT")) accept_pend(); /* (tests: accepted at once) */
				}
			}
			pthread_mutex_unlock(&N.lock);
			free(b);
		}
		for (int i = i0; r > 0 && i < np; ++i) {
			if (!(p[i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
			int s = p[i].fd, type;
			uint8_t* b = NULL;
			size_t n = 0;
			if (read_msg(s, &type, &b, &n)) {
				got(s, type, b, n);
			} else {
				pthread_mutex_lock(&N.lock);
				closed(s);
				pthread_mutex_unlock(&N.lock);
			}
		}
		pthread_mutex_lock(&N.lock);
		t = now_s();
		N.searchUntil = sweep.until;
		for (int i = 0; i < N.nFound;) {
			if (t - N.found[i].seen > PEER_TTL) N.found[i] = N.found[--N.nFound];
			else ++i;
		}
	}
	drop(&N.pend);
	if (N.host || N.hostSock >= 0) end_session(NULL, false);
	pthread_mutex_unlock(&N.lock);
	if (u >= 0) close(u);
	if (l >= 0) close(l);
	return NULL;
}

static void teardown(const char* why);
/* (N.lock held) this device's game started or ended: player 1 makes a new roster, the others tell it */
static void game_changed(void) {
	if (N.host && N.roster) {
		host_roster();
	} else if (N.host) {
		/* (players joined while the roster waited: GBADS_GBALINK_MIN) */
	} else if (N.hostSock >= 0 && N.roster) {
		uint8_t m[5];
		m[0] = N.inGame;
		put32(m + 1, (uint32_t) N.myPlatform);
		int s = N.hostSock;
		pthread_mutex_unlock(&N.lock);
		send_msg(s, M_READY, m, sizeof(m), NULL, 0);
		pthread_mutex_lock(&N.lock);
	}
}

void glink_search(void) {
	glink_init(NULL);
	pthread_mutex_lock(&N.lock);
	N.wantSearch = true;
	N.searchUntil = now_s() + SWEEP_SECS;
	pthread_mutex_unlock(&N.lock);
}

void glink_init(const char* stateDir) {
	pthread_mutex_lock(&N.lock);
	if (stateDir) snprintf(N.dir, sizeof(N.dir), "%s/link", stateDir);
	if (!N.running) {
		struct timespec ts;
		clock_gettime(CLOCK_REALTIME, &ts);
		N.myId = (uint32_t) (ts.tv_nsec ^ (ts.tv_sec << 12) ^ (uint32_t) getpid() << 20) | 1u;
		device_name(N.myName, sizeof(N.myName));
		const char* nm = getenv("GBADS_GBALINK_NAME"); /* (tests: a name of its own) */
		if (nm && *nm) snprintf(N.myName, sizeof(N.myName), "%s", nm);
		N.myGame[0] = 0;
		N.myPlatform = -1;
		N.quit = false;
		N.nFound = 0;
		N.state = GL_OFF;
		for (int p = 0; p < MAXP; ++p) N.mem[p].sock = -1;
		N.running = pthread_create(&N.thread, NULL, net_thread, NULL) == 0;
		pthread_mutex_unlock(&N.lock);
		const char* at = getenv("GBADS_GBALINK"); /* (tests: ask this address at once) */
		if (at && *at) glink_pick(at, at);
		return;
	}
	pthread_mutex_unlock(&N.lock);
}

void glink_start(Emu* e, const char* rom, const char* stateDir, const char* title) {
	if (!e->core) return;
	glink_init(stateDir);
	G.a = e;
	snprintf(G.rom, sizeof(G.rom), "%s", rom);
	snprintf(G.dir, sizeof(G.dir), "%s/link", stateDir);
	pthread_mutex_lock(&N.lock);
	snprintf(N.myGame, sizeof(N.myGame), "%s", title);
	memcpy(N.myCode, e->gameCode, 4);
	N.myCode[4] = 0;
	N.myPlatform = e->platform;
	N.inGame = true;
	game_changed();
	pthread_mutex_unlock(&N.lock);
}

void glink_stop(Emu* e) {
	(void) e;
	teardown("the game ended");
	pthread_mutex_lock(&N.lock);
	N.inGame = false;
	N.myGame[0] = 0;
	game_changed();
	pthread_mutex_unlock(&N.lock);
	G.a = NULL;
}

void glink_shutdown(void) {
	teardown("GBA Duo closed");
	pthread_mutex_lock(&N.lock);
	bool was = N.running;
	N.quit = true;
	N.running = false;
	pthread_mutex_unlock(&N.lock);
	if (was) pthread_join(N.thread, NULL);
	pthread_mutex_lock(&N.lock);
	N.state = GL_OFF;
	N.roster = false;
	for (int p = 0; p < MAXP; ++p)
		for (int k = 0; k < 2; ++k) free(N.blob[p][k]), N.blob[p][k] = NULL;
	pthread_mutex_unlock(&N.lock);
}

int glink_peers(GlinkPeer* out, int max) {
	pthread_mutex_lock(&N.lock);
	int n = 0;
	for (int i = 0; i < N.nFound && n < max; ++i) {
		out[n] = N.found[i].p;
		out[n].asks = N.pend >= 0 && N.pendHelloed && !strcmp(N.pendIp, out[n].ip);
		++n;
	}
	if (N.pend >= 0 && N.pendHelloed && n < max) {
		int i = 0;
		while (i < n && strcmp(out[i].ip, N.pendIp)) ++i;
		if (i == n) { /* (it asked, but its announcements don't reach this device) */
			memset(&out[n], 0, sizeof(out[n]));
			snprintf(out[n].ip, sizeof(out[n].ip), "%s", N.pendIp);
			snprintf(out[n].name, sizeof(out[n].name), "%s", N.pendHello.name);
			snprintf(out[n].game, sizeof(out[n].game), "%s", N.pendHello.game);
			out[n].asks = true;
			++n;
		}
	}
	pthread_mutex_unlock(&N.lock);
	return n;
}

void glink_pick(const char* ip, const char* name) {
	pthread_mutex_lock(&N.lock);
	snprintf(N.pickIp, sizeof(N.pickIp), "%s", ip);
	snprintf(N.pickName, sizeof(N.pickName), "%s", name && *name ? name : ip);
	N.wantPick = true;
	pthread_mutex_unlock(&N.lock);
}

void glink_off(void) {
	pthread_mutex_lock(&N.lock);
	N.wantPick = false;
	N.wantOff = true;
	pthread_mutex_unlock(&N.lock);
}

/* ---- the GBAs, on the game's thread */

static void user_sleep(struct mLockstepUser* u) {
	((User*) u)->asleep = true;
}
static void user_wake(struct mLockstepUser* u) {
	((User*) u)->asleep = false;
}
static int user_id(struct mLockstepUser* u) {
	return ((User*) u)->id;
}

/* ---- the Game Boy cable: mGBA's older one, which leaves to the frontend who sleeps and how many
 * cycles the second Game Boy may run (as mGBA's own MultiplayerController does, per Game Boy) */
typedef struct {
	struct GBSIOLockstepNode node; /* (first: the node's pointer is the player's) */
	int awake;
	unsigned waitMask;
	int32_t posted;
} GbPlayer;
static struct GBSIOLockstep gbl;
static GbPlayer gbp[2];
static struct GBSIODriver* gbBefore;

static GbPlayer* gb_node(int id) {
	return (GbPlayer*) gbl.players[id];
}
static bool gbl_signal(struct mLockstep* l, unsigned mask) {
	(void) l;
	GbPlayer* m = gb_node(0);
	m->waitMask &= ~mask;
	if (!m->waitMask && m->awake < 1) {
		m->awake = 1;
		return true;
	}
	return false;
}
static bool gbl_wait(struct mLockstep* l, unsigned mask) {
	(void) l;
	GbPlayer* m = gb_node(0);
	m->waitMask |= mask;
	if (m->awake > 0) {
		m->awake = 0;
		return true;
	}
	return false;
}
static void gbl_add(struct mLockstep* l, int id, int32_t cycles) {
	(void) l;
	if (cycles < 0) return;
	if (!id) {
		GbPlayer* s = gb_node(1);
		if (!s) return;
		s->posted += cycles;
		if (s->awake < 1) s->node.nextEvent += s->posted;
		s->awake = 1;
	} else {
		gb_node(id)->posted += cycles;
	}
}
static int32_t gbl_use(struct mLockstep* l, int id, int32_t cycles) {
	(void) l;
	GbPlayer* p = gb_node(id);
	p->posted -= cycles;
	if (p->posted <= 0) p->awake = 0;
	return p->posted;
}
static int32_t gbl_unused(struct mLockstep* l, int id) {
	(void) l;
	return gb_node(id)->posted;
}
static void gbl_unload(struct mLockstep* l, int id) {
	(void) l;
	if (id) {
		GbPlayer* p = gb_node(id);
		if (p) p->posted = 0;
		GbPlayer* m = gb_node(0);
		if (m) {
			m->waitMask &= ~(1u << id);
			if (!m->waitMask && m->awake < 1) m->awake = 1;
		}
	} else {
		GbPlayer* s = gb_node(1);
		if (s && gb_node(0)) {
			s->posted += gb_node(0)->node.eventDiff;
			if (s->awake < 1) s->node.nextEvent += s->posted;
			s->awake = 1;
		}
	}
}

static struct GB* gbc(int p) {
	return (struct GB*) G.core[p]->core->board;
}

static struct GBA* gba(int p) {
	return (struct GBA*) G.core[p]->core->board;
}

/* the cartridge clock: the same on every device, from player 1's start and each one's own frames */
static void clock_set(int p) {
	struct mCore* c = G.core[p]->core;
	c->rtc.override = RTC_FIXED;
	c->rtc.value = (int64_t) G.rtcBase + (int64_t) G.frame[p] * 1000 / 60;
}

/* the buttons for player p's next frame; false: that player's haven't come yet */
static bool frame_begin(int p) {
	uint32_t f = G.frame[p];
	uint16_t k = 0;
	if (f >= DELAY) {
		if (p == G.local) {
			k = G.myKeys[f % RING];
		} else {
			pthread_mutex_lock(&N.lock);
			bool have = N.keysAt[p][f % RING] == f;
			k = N.keys[p][f % RING];
			pthread_mutex_unlock(&N.lock);
			if (!have) return false;
		}
	}
	G.core[p]->core->setKeys(G.core[p]->core, k);
	clock_set(p);
	return true;
}

static uint32_t mem_hash(int p) {
	if (G.gb) {
		struct GB* b = gbc(p);
		return doCrc32(b->memory.wram, GB_SIZE_WORKING_RAM) ^ (doCrc32(b->memory.hram, GB_SIZE_HRAM) * 2654435761u);
	}
	struct GBA* g = gba(p);
	uint32_t h = doCrc32(g->memory.wram, GBA_SIZE_EWRAM);
	return h ^ (doCrc32(g->memory.iwram, GBA_SIZE_IWRAM) * 2654435761u);
}

static void frame_end(int p) {
	++G.frame[p];
	G.started[p] = false;
	bool dbg = getenv("GBADS_GBALINK_DEBUG") != NULL;
	if (dbg && G.frame[p] % 30 == 0 && G.gb) {
		struct GB* b = gbc(p);
		fprintf(stderr, "gba link: GB%d frame %u: SB %02x SC %02x; node id %d awake %d posted %d wait %x\n", p + 1, G.frame[p],
		        b->memory.io[GB_REG_SB], b->memory.io[GB_REG_SC], gbp[p].node.id, gbp[p].awake, gbp[p].posted, gbp[p].waitMask);
	} else if (dbg && G.frame[p] % 30 == 0) {
		struct GBA* g = gba(p);
		fprintf(stderr, "gba link: P%d frame %u: mode %d siocnt %04x rcnt %04x multi %04x %04x %04x %04x send %04x; attached %d, transfer %d, waiting %x\n", p + 1, G.frame[p],
		        (int) g->sio.mode, g->sio.siocnt, g->sio.rcnt, g->memory.io[GBA_REG(SIOMULTI0)], g->memory.io[GBA_REG(SIOMULTI1)],
		        g->memory.io[GBA_REG(SIOMULTI2)], g->memory.io[GBA_REG(SIOMULTI3)], g->memory.io[GBA_REG(SIOMLT_SEND)],
		        G.coord.nAttached, G.coord.transferActive, G.coord.waiting);
	}
	if (p != G.local) {
		struct mAudioBuffer* ab = G.core[p]->core->getAudioBuffer(G.core[p]->core);
		if (ab) mAudioBufferClear(ab);
	}
	uint32_t f = G.frame[p];
	if (f % HASH_EVERY == 0) {
		uint32_t h = mem_hash(p);
		if (dbg) {
			char path[1200];
			snprintf(path, sizeof(path), "%s/e%u-P%d-%u.ram", G.dir, G.epoch, p + 1, f);
			FILE* df = fopen(path, "wb");
			if (df && G.gb) fwrite(gbc(p)->memory.wram, 1, GB_SIZE_WORKING_RAM, df), fclose(df);
			else if (df) fwrite(gba(p)->memory.wram, 1, GBA_SIZE_EWRAM, df), fwrite(gba(p)->memory.iwram, 1, GBA_SIZE_IWRAM, df), fclose(df);
		}
		int slot = (int) (f / HASH_EVERY) % HASHES;
		G.myHashAt[p][slot] = f, G.myHash[p][slot] = h;
		/* the others' sums go to player 1; player 1's to the others */
		uint8_t m[14];
		put32(m, G.epoch), m[4] = (uint8_t) G.local, m[5] = (uint8_t) p;
		put32(m + 6, f), put32(m + 10, h);
		send_out(M_HASH, m, sizeof(m), NULL, 0);
	}
}

/* one stretch of player p's GBA (until its next event); true when it began a new frame */
static bool run_some(int p) {
	struct mCore* c = G.core[p]->core;
	uint32_t f0 = c->frameCounter(c);
	c->runLoop(c);
	if (c->frameCounter(c) != f0) {
		frame_end(p);
		return true;
	}
	return false;
}

/* the GBA that runs next. It depends only on the cable's state, never on which one is this
 * device's, so every device runs the GBAs in the very same order, and mGBA's cable comes out the
 * same on all of them. */
static int next_core(void) {
	if (G.gb) {
		/* The Game Boy cable lets the second Game Boy run on freely while no byte is going
		 * across, so here the one behind in frames goes first (the second one when they're
		 * level); an asleep one waits for the other. */
		GbPlayer *m = gb_node(0), *s = gb_node(1);
		int ps = s ? (int) (s - gbp) : -1, pm = m ? (int) (m - gbp) : -1;
		bool sOk = s && s->awake > 0, mOk = m && m->awake > 0;
		if (sOk && mOk) return G.frame[pm] < G.frame[ps] ? pm : ps;
		return sOk ? ps : mOk ? pm : -1;
	}
	/* The GBA's: the last player who is awake (each catches up with player 1 and goes to sleep),
	 * player 1 when all the others are asleep. Each of player 1's waits is then answered by the
	 * event it waits for, as if they ran side by side. */
	for (int p = G.n - 1; p >= 1; --p)
		if (!G.user[p].asleep) return p;
	return !G.user[0].asleep ? 0 : -1;
}

/* this device's frame (emu_frame's hook): its buttons go out for DELAY frames on; all the GBAs run
 * until this device's has finished a frame. A frame that waits too long for another player's
 * buttons is finished at the next call (the picture stays meanwhile). */
static void hook(Emu* e, uint32_t keys) {
	(void) e;
	if (!G.linked) return; /* (starting: the games stand still until every device has every game) */
	int L = G.local;
	/* every button pressed while a frame waited counts for the next one: a short press can't fall
	 * between two frames */
	G.held |= (uint16_t) (keys & 0x3FF);
	{ /* (tests: GBADS_GBALINK_KEYS=<file of "frame keys" lines> plays them instead, by this player's frames) */
		static uint16_t* tk;
		static uint32_t tkN;
		static int tried;
		const char* kp = getenv("GBADS_GBALINK_KEYS");
		if (kp && !tried) {
			tried = 1;
			FILE* kf = fopen(kp, "r");
			tk = calloc(1 << 18, 2);
			unsigned fr, kv;
			while (kf && tk && fscanf(kf, "%u %x", &fr, &kv) == 2)
				if (fr < (1u << 18)) tk[fr] = (uint16_t) kv, tkN = fr + 1 > tkN ? fr + 1 : tkN;
			if (kf) fclose(kf);
		}
		if (tk) G.held = G.frame[L] + DELAY < tkN ? tk[G.frame[L] + DELAY] : 0;
	}
	if (!G.begun) {
		uint32_t f = G.frame[L] + DELAY;
		keys = G.held;
		G.held = 0;
		G.myKeys[f % RING] = (uint16_t) (keys & 0x3FF);
		if (getenv("GBADS_GBALINK_DEBUG")) { /* (the buttons each frame, for tools/linktest's GLT_KEYS) */
			char path[1200];
			snprintf(path, sizeof(path), "%s/keys-P%d-e%u.txt", G.dir, L + 1, G.epoch);
			FILE* kf = fopen(path, "a");
			if (kf) fprintf(kf, "%u %x\n", f, (unsigned) (keys & 0x3FF)), fclose(kf);
		}
		uint8_t m[11];
		put32(m, G.epoch), m[4] = (uint8_t) L;
		put32(m + 5, f), m[9] = (uint8_t) keys, m[10] = (uint8_t) ((keys >> 8) & 3);
		send_out(M_INPUT, m, sizeof(m), NULL, 0);
		G.begun = true;
		G.started[L] = frame_begin(L);
	}
	double until = now_s() + WAIT_MS / 1000.0;
	G.waiting = false;
	while (true) {
		int p = next_core();
		if (p < 0) {
			fprintf(stderr, "gba link: every GBA is waiting on another\n");
			pthread_mutex_lock(&N.lock);
			N.desync = true;
			pthread_mutex_unlock(&N.lock);
			G.waiting = true;
			return;
		}
		if (!G.started[p] && !(G.started[p] = frame_begin(p))) {
			/* that player's buttons for that frame aren't here yet */
			pthread_mutex_lock(&N.lock);
			bool gone = N.gone || !N.roster || !N.ready;
			if (!gone && N.keysAt[p][G.frame[p] % RING] != G.frame[p]) {
				struct timespec ts;
				clock_gettime(CLOCK_REALTIME, &ts);
				long ns = ts.tv_nsec + 2000000;
				ts.tv_sec += ns / 1000000000, ts.tv_nsec = ns % 1000000000;
				pthread_cond_timedwait(&N.cond, &N.lock, &ts);
			}
			pthread_mutex_unlock(&N.lock);
			if (gone || now_s() > until) {
				G.waiting = true;
				return;
			}
			continue;
		}
		if (run_some(p) && p == L) {
			G.begun = false;
			return;
		}
	}
}

static volatile bool senderFinished;
static void* sender(void* arg) {
	(void) arg;
	for (int k = 0; k < 2; ++k) {
		uint8_t h[6];
		put32(h, G.epoch), h[4] = (uint8_t) G.local, h[5] = (uint8_t) k;
		send_out(M_BLOB, h, sizeof(h), G.out[k], G.outN[k]);
	}
	__atomic_store_n(&senderFinished, true, __ATOMIC_RELEASE);
	return NULL;
}

static void sender_join(void) {
	if (G.senderOn) pthread_join(G.sender, NULL);
	G.senderOn = false;
	for (int k = 0; k < 2; ++k) free(G.out[k]), G.out[k] = NULL;
}

static bool write_file(const char* path, const uint8_t* b, size_t n);
/* the games stand still from here until every device has every game: this device's goes over */
static void snapshot(Emu* e) {
	size_t romN = 0, stN = 0;
	uint8_t* rom = emu_rom_read_played(G.rom, &romN, NULL, NULL, NULL);
	uint8_t* st = emu_state_save_mem_no_metadata(e, NULL, 0, &stN);
	if (!rom || !st) {
		free(rom), free(st);
		pthread_mutex_lock(&N.lock);
		end_session(tr("Couldn't read this game to send it"), true);
		pthread_mutex_unlock(&N.lock);
		return;
	}
	/* the same moment on this device's GBA as the others will have: loaded from the very bytes sent */
	emu_state_load_mem(e, st, stN);
	G.out[B_ROM] = rom, G.outN[B_ROM] = romN;
	uint32_t scale = 0;
#ifdef ARM_CYCLE_SCALE
	if (!emu_is_gb(e)) {
		scale = ((struct GBA*) e->core->board)->cpu->cycleScale;
		((struct GBA*) e->core->board)->cpu->cycleFrac = 0;
	}
#endif
	if (getenv("GBADS_GBALINK_DEBUG")) { /* (the state each player starts from, for tools/linktest) */
		mkdir(G.dir, 0755);
		char path[1200];
		snprintf(path, sizeof(path), "%s/start-P%d-e%u.ss", G.dir, G.local + 1, G.epoch);
		write_file(path, st, stN);
	}
	uint8_t* sst = malloc(stN + 4);
	if (sst) put32(sst, scale), memcpy(sst + 4, st, stN);
	free(st);
	G.out[B_STATE] = sst, G.outN[B_STATE] = sst ? stN + 4 : 0;
	G.snap = true;
	G.sent = false;
	senderFinished = false;
	G.senderOn = pthread_create(&G.sender, NULL, sender, NULL) == 0;
	e->frameHook = hook;
	fprintf(stderr, "gba link: sending this game (%zu bytes) and its state (%zu bytes)\n", romN, stN);
}

static bool write_file(const char* path, const uint8_t* b, size_t n) {
	FILE* f = fopen(path, "wb");
	bool ok = f && fwrite(b, 1, n, f) == n;
	if (f) ok = fclose(f) == 0 && ok;
	return ok;
}

static void other_paths(int p, char* rom, char* sav, size_t n) {
	snprintf(rom, n, "%s/player-%d.%s", G.dir, p + 1, G.gb || (G.a && emu_is_gb(G.a)) ? "gb" : "gba");
	snprintf(sav, n, "%s/player-%d.sav", G.dir, p + 1);
}

static void teardown(const char* why) {
	if (G.linked && G.gb) {
		GBSIOSetDriver(&((struct GB*) G.a->core->board)->sio, gbBefore);
	} else if (G.linked) {
		struct GBA* ga = (struct GBA*) G.a->core->board;
		GBASIOSetDriver(&ga->sio, G.before);
		if (G.before && G.before->setMode) G.before->setMode(G.before, ga->sio.mode);
	}
	if (G.linked) {
		G.a->core->rtc.override = G.rtcOverride;
		G.a->core->rtc.value = G.rtcValue;
	}
	for (int p = 0; p < MAXP; ++p) {
		if (!G.otherOpen[p]) continue;
		emu_close(&G.other[p]);
		G.otherOpen[p] = false;
		char rom[1100], sav[1100];
		other_paths(p, rom, sav, sizeof(rom));
		unlink(rom); /* (up to 32 MB: not kept) */
		unlink(sav);
	}
	if (G.linked && !G.gb) GBASIOLockstepCoordinatorDeinit(&G.coord);
	if (G.linked && G.gb) mLockstepDeinit(&gbl.d);
	if (G.snap || G.linked) fprintf(stderr, "gba link: the cable is out (%s)\n", why);
	if (G.a) G.a->frameHook = NULL;
	G.linked = G.snap = false;
	G.waiting = false;
	sender_join();
}

/* every game is here: the other players' GBAs start, and the cables go in */
static bool plug(Emu* e, int local, int n, uint8_t* blob[MAXP][2], size_t blobN[MAXP][2], uint64_t rtcBase) {
	mkdir(G.dir, 0755);
	G.gb = emu_is_gb(e);
	G.local = local;
	G.n = n;
	for (int p = 0; p < n; ++p) {
		if (p == local) {
			G.core[p] = e;
			continue;
		}
		char romPath[1100], savePath[1100];
		other_paths(p, romPath, savePath, sizeof(romPath));
		unlink(savePath);
		const uint8_t* st = blob[p][B_STATE] + 6;
		size_t stN = blobN[p][B_STATE] - 6;
		if (!write_file(romPath, blob[p][B_ROM] + 6, blobN[p][B_ROM] - 6)) return false;
		if (!emu_open(&G.other[p], romPath, savePath, false)) return false;
		G.otherOpen[p] = true;
		if (G.other[p].platform != e->platform || !G.other[p].core->board) return false;
		if (stN < 4 || !emu_state_load_mem_through(&G.other[p], st + 4, stN - 4)) return false;
#ifdef ARM_CYCLE_SCALE
		if (!G.gb) {
			((struct GBA*) G.other[p].core->board)->cpu->cycleScale = get32(st);
			((struct GBA*) G.other[p].core->board)->cpu->cycleFrac = 0;
		}
#endif
		G.core[p] = &G.other[p];
	}
	G.rtcBase = rtcBase;
	G.rtcOverride = e->core->rtc.override;
	G.rtcValue = e->core->rtc.value;
	memset(G.frame, 0, sizeof(G.frame));
	memset(G.myKeys, 0, sizeof(G.myKeys));
	memset(G.myHashAt, 0xFF, sizeof(G.myHashAt));
	memset(G.started, 0, sizeof(G.started));
	G.begun = false;
	G.held = 0;
	if (G.gb) {
		mLockstepInit(&gbl.d);
		GBSIOLockstepInit(&gbl);
		gbl.d.signal = gbl_signal;
		gbl.d.wait = gbl_wait;
		gbl.d.addCycles = gbl_add;
		gbl.d.useCycles = gbl_use;
		gbl.d.unusedCycles = gbl_unused;
		gbl.d.unload = gbl_unload;
		gbBefore = ((struct GB*) e->core->board)->sio.driver;
		for (int p = 0; p < 2; ++p) { /* (player 1's first, on every device) */
			memset(&gbp[p], 0, sizeof(gbp[p]));
			gbp[p].awake = 1;
			GBSIOLockstepNodeCreate(&gbp[p].node);
			GBSIOLockstepAttachNode(&gbl, &gbp[p].node);
			GBSIOSetDriver(&gbc(p)->sio, &gbp[p].node.d);
		}
		/* a byte already going out on the Game Boy's own clock when the cable went in goes
		 * through the cable instead (or it would never arrive, and the game would wait for it) */
		for (int p = 0; p < 2; ++p) {
			uint8_t sc = gbc(p)->memory.io[GB_REG_SC];
			if ((sc & 0x81) == 0x81) gbp[p].node.d.writeSC(&gbp[p].node.d, sc);
		}
	} else {
		GBASIOLockstepCoordinatorInit(&G.coord);
		G.before = ((struct GBA*) e->core->board)->sio.driver;
		for (int p = 0; p < n; ++p) { /* (in the players' order, on every device: the cable's books come out the same) */
			memset(&G.user[p], 0, sizeof(G.user[p]));
			G.user[p].d.sleep = user_sleep;
			G.user[p].d.wake = user_wake;
			G.user[p].d.requestedId = user_id;
			G.user[p].id = p;
			GBASIOLockstepDriverCreate(&G.drv[p], &G.user[p].d);
			G.drv[p].coordinator = &G.coord;
			/* The others come in with no mode, then say theirs: mGBA's cable only tells the
			 * other GBAs a mode when it changes, and the games may already be in theirs (player
			 * 1 hears it after the attach, so it sees them ready). One event each: the cable
			 * keeps eight a player until they're run. */
			enum GBASIOMode m = gba(p)->sio.mode;
			if (p) gba(p)->sio.mode = (enum GBASIOMode) -1;
			GBASIOSetDriver(&gba(p)->sio, &G.drv[p].d);
			if (p) {
				gba(p)->sio.mode = m;
				G.drv[p].d.setMode(&G.drv[p].d, m);
			}
		}
	}
	for (int p = 0; p < n; ++p)
		if (p != local) G.started[p] = frame_begin(p);
	G.linked = true;
	e->frameHook = hook;
	return true;
}

/* the memory sums, compared now and then: a difference is a cable that has gone wrong */
static bool hashes_differ(void) {
	bool differ = false;
	pthread_mutex_lock(&N.lock);
	for (int src = 0; src < MAXP; ++src)
		for (int p = 0; p < G.n; ++p)
			for (int s = 0; s < HASHES; ++s) {
				uint32_t at = N.hashAt[src][p][s];
				if (at == 0xFFFFFFFFu || G.myHashAt[p][s] != at) continue;
				if (G.myHash[p][s] != N.hash[src][p][s]) {
					fprintf(stderr, "gba link: player %d's memory differs at frame %u\n", p + 1, at);
					differ = true;
				} else {
					fprintf(stderr, "gba link: player %d's memory the same on two devices at frame %u\n", p + 1, at);
				}
				N.hashAt[src][p][s] = 0xFFFFFFFFu; /* (checked) */
			}
	bool d = N.desync;
	pthread_mutex_unlock(&N.lock);
	return differ || d;
}

void glink_service(Emu* e) {
	if (!e->core) return;
	pthread_mutex_lock(&N.lock);
	bool roster = N.roster && N.ready;
	uint32_t epoch = N.epoch;
	pthread_mutex_unlock(&N.lock);
	if ((G.snap || G.linked) && (!roster || epoch != G.epoch)) teardown(!N.roster ? "the session ended" : !roster ? "waiting for every player's game" : "the players changed");
	if (!roster) return;
	if (G.linked && hashes_differ()) {
		teardown("the games stopped matching");
		uint8_t m[4];
		put32(m, G.epoch);
		send_out(M_DESYNC, m, sizeof(m), NULL, 0);
		pthread_mutex_lock(&N.lock);
		end_session(tr("The games stopped matching on the devices: the cable came out"), true);
		pthread_mutex_unlock(&N.lock);
		return;
	}
	if (!G.snap && !G.linked) {
		G.epoch = epoch;
		pthread_mutex_lock(&N.lock);
		G.local = N.me; /* (sender() says whose) */
		pthread_mutex_unlock(&N.lock);
		emu_cheats_clear(e); /* (the others' copies of this game have none) */
		snapshot(e);
	}
	if (G.snap && !G.sent && __atomic_load_n(&senderFinished, __ATOMIC_ACQUIRE)) {
		G.sent = true;
		sender_join();
	}
	if (G.snap && G.sent && !G.linked) {
		uint8_t* blob[MAXP][2] = { { 0 } };
		size_t blobN[MAXP][2] = { { 0 } };
		pthread_mutex_lock(&N.lock);
		int n = N.n, me = N.me;
		uint64_t base = N.rtcBase;
		bool ready = N.epoch == G.epoch;
		for (int p = 0; p < n && ready; ++p)
			if (p != me && (!N.blob[p][B_ROM] || !N.blob[p][B_STATE])) ready = false;
		if (ready)
			for (int p = 0; p < n; ++p)
				for (int k = 0; k < 2; ++k) blob[p][k] = N.blob[p][k], blobN[p][k] = N.blobN[p][k], N.blob[p][k] = NULL;
		pthread_mutex_unlock(&N.lock);
		if (ready) {
			bool ok = plug(e, me, n, blob, blobN, base);
			for (int p = 0; p < MAXP; ++p)
				for (int k = 0; k < 2; ++k) free(blob[p][k]);
			pthread_mutex_lock(&N.lock);
			if (ok && N.epoch == G.epoch) {
				N.state = GL_LINKED;
				fprintf(stderr, "gba link: linked, %d players, this device is player %d\n", n, me + 1);
			}
			pthread_mutex_unlock(&N.lock);
			if (!ok) {
				teardown("another player's game didn't start");
				pthread_mutex_lock(&N.lock);
				end_session(tr("Another player's game didn't start on this device"), true);
				pthread_mutex_unlock(&N.lock);
			}
		}
	}
}

/* ---- the menu row (game.c's pause menu and library.c's Controls share it) */

static int row_choices(GlinkPeer* p, int max, int* cur) {
	int n = glink_peers(p, max);
	*cur = 0;
	GlinkState st = glink_state();
	if (st == GL_LINKED || st == GL_STARTING || st == GL_ASKING || st == GL_LOBBY) {
		int i = 0;
		while (i < n && strcmp(p[i].ip, glink_peer_ip())) ++i;
		if (i == n && n < max) { /* (linked to one whose announcements have stopped: keep it on the list) */
			memset(&p[n], 0, sizeof(p[n]));
			snprintf(p[n].ip, sizeof(p[n].ip), "%s", glink_peer_ip());
			snprintf(p[n].name, sizeof(p[n].name), "%s", glink_peer());
			++n;
		}
		*cur = i + 1;
	}
	return n;
}

void glink_row_step(int dir, char* note, size_t len) {
	GlinkPeer p[GLINK_MAX_PEERS + 1];
	int cur, n = row_choices(p, GLINK_MAX_PEERS + 1, &cur);
	if (!n) {
		glink_search();
		snprintf(note, len, "%s", tr("Searching the whole network for GBA Duo..."));
		return;
	}
	for (int i = 0; i < n; ++i)
		if (p[i].asks) { /* (one asks: either arrow accepts it, rather than stepping past Off on the way) */
			glink_pick(p[i].ip, p[i].name);
			return;
		}
	int next = ((cur + dir) % (n + 1) + n + 1) % (n + 1);
	if (!next) glink_off();
	else glink_pick(p[next - 1].ip, p[next - 1].name);
}

/* (N.lock held) the players whose games haven't started yet, for the note */
static void not_started(char* out, size_t len) {
	out[0] = 0;
	for (int q = 0; q < N.n; ++q) {
		if (N.inGameOf[q] || q == N.me) continue;
		size_t l = strlen(out);
		snprintf(out + l, len - l, "%s%s", l ? ", " : "", N.names[q]);
	}
}

const char* glink_row(char* val, size_t len) {
	static char note[256];
	GlinkPeer p[GLINK_MAX_PEERS + 1];
	int cur, n = row_choices(p, GLINK_MAX_PEERS + 1, &cur);
	GlinkState st = glink_state();
	int asking = -1;
	for (int i = 0; i < n; ++i)
		if (p[i].asks) asking = i;
	pthread_mutex_lock(&N.lock);
	bool inGame = N.inGame, host = N.host;
	int players = N.n;
	char waitFor[160], why[160];
	not_started(waitFor, sizeof(waitFor));
	snprintf(why, sizeof(why), "%s", N.why);
	double leftS = N.searchUntil - now_s();
	pthread_mutex_unlock(&N.lock);
	int left = leftS > 0 ? (int) (leftS + 0.999) : 0;
	char mine[96];
	my_addresses(mine, sizeof(mine));
	if (cur) snprintf(val, len, "%s", p[cur - 1].name);
	else snprintf(val, len, "%s", n ? tr("Off") : left ? tr("Searching...") : tr("Search"));
	if (asking >= 0 && host) snprintf(note, sizeof(note), tr("%s asks to join (%s): pick it with ‹ › to add it as another player"), p[asking].name, p[asking].game[0] ? p[asking].game : tr("in the game list"));
	else if (st == GL_LINKED) snprintf(note, sizeof(note), tr("Linked to %s: %d players, this GBA is player %d. Rewind, states and cheats wait until the cable is out"), glink_peer(), glink_players(), glink_player());
	else if (st == GL_STARTING) snprintf(note, sizeof(note), tr("Linking with %s: the games are going over..."), glink_peer());
	else if (st == GL_LOBBY && why[0]) snprintf(note, sizeof(note), "%s", why);
	else if (st == GL_LOBBY && !inGame) snprintf(note, sizeof(note), tr("Linked to %s (%d players): start a game, and the cable goes in once every player's game is on"), glink_peer(), players);
	else if (st == GL_LOBBY) snprintf(note, sizeof(note), tr("Linked to %s: waiting for %s to start a game"), glink_peer(), waitFor[0] ? waitFor : glink_peer());
	else if (st == GL_ASKING) snprintf(note, sizeof(note), tr("Asked %s: on it, pick this device in GBA link to accept"), glink_peer());
	else if (asking >= 0) snprintf(note, sizeof(note), tr("%s asks to link (%s): pick it with ‹ › to accept"), p[asking].name, p[asking].game[0] ? p[asking].game : tr("in the game list"));
	else if (st == GL_FAILED && glink_error()[0]) snprintf(note, sizeof(note), "%s", glink_error());
	else if (n == 1) snprintf(note, sizeof(note), tr("Found %s (%s): ‹ › to ask it"), p[0].name, p[0].game[0] ? p[0].game : tr("in the game list"));
	else if (n) snprintf(note, sizeof(note), tr("Found %d GBA Duo on this network: ‹ › to pick one"), n);
	else if (!mine[0]) snprintf(note, sizeof(note), "%s", tr("No network: connect this device to Wi-Fi (or to the other device's hotspot)"));
	else if (left) snprintf(note, sizeof(note), tr("Searching the whole network (%d s)... This GBA Duo: %s. Open GBA Duo on the other devices too"), left, mine);
	else snprintf(note, sizeof(note), tr("Not found. A: search again (on the other device too). This GBA Duo: %s: the first three numbers must match the other's"), mine);
	return note;
}

GlinkState glink_state(void) {
	pthread_mutex_lock(&N.lock);
	GlinkState s = N.state;
	pthread_mutex_unlock(&N.lock);
	return s;
}

const char* glink_peer(void) {
	return N.peer;
}

const char* glink_peer_ip(void) {
	return N.peerIp;
}

const char* glink_error(void) {
	return N.error;
}

bool glink_active(void) {
	return G.snap || G.linked;
}

bool glink_waiting(void) {
	return G.linked && G.waiting;
}

int glink_player(void) {
	return G.linked ? G.local + 1 : 0;
}

int glink_players(void) {
	return G.linked ? G.n : 0;
}

bool glink_hosting(void) {
	pthread_mutex_lock(&N.lock);
	bool h = N.host;
	pthread_mutex_unlock(&N.lock);
	return h;
}

#endif
