/* GBA Duo: a link cable between two GBA Duos over the network (glink.h, docs/GBA-LINK.md). */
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

#define PROTO 2
#define MAGIC 0x314C4447u     /* "GDL1" */
#define PEER_TTL 6.0          /* a device not heard from for this long is gone from the list */
#define ANNOUNCE_EVERY 1.5
#define RING 512              /* frames of buttons kept, each side's */
#define DELAY 4               /* frames between a press and its frame: time for it to cross the network */
#define HASH_EVERY 120        /* frames between the memory checks */
#define HASHES 16
#define BLOB_MAX (40u * 1024 * 1024)
#define WAIT_MS 14            /* the most a frame waits for the other player's buttons before the loop goes on */

enum { M_HELLO = 1, M_ACCEPT, M_START, M_BLOB, M_INPUT, M_HASH, M_BYE };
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

/* ---- the network's side (the link's thread; N.lock) */
static struct {
	pthread_mutex_t lock, wlock;
	pthread_cond_t cond;
	pthread_t thread;
	bool running, quit;
	uint32_t myId;
	char myName[48], myGame[64], myCode[5];
	int myPlatform;
	Found found[GLINK_MAX_PEERS];
	int nFound;
	int sock;      /* the cable (-1: none) */
	int pend;      /* a device that connected and hasn't been accepted (-1: none) */
	Hello pendHello;
	bool pendHelloed;
	char pendIp[48];
	bool wantPick, wantOff;
	char pickIp[48], pickName[48];
	GlinkState state;
	char peer[96], peerIp[48], error[192];
	int player;    /* 0: this device is player 1 (it accepted), 1: player 2 (it asked) */
	bool session;  /* both agreed: the games go over (glink_service) */
	bool gone;     /* the other device went away */
	/* what the other device sent */
	uint8_t* blob[2];
	size_t blobN[2];
	bool gotStart;
	uint64_t rtcBase;
	uint16_t keys[RING];
	uint32_t keysAt[RING];
	uint32_t hashAt[2][HASHES], hash[2][HASHES];
	bool desync;
} N = { .lock = PTHREAD_MUTEX_INITIALIZER, .wlock = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER, .sock = -1, .pend = -1 };

/* ---- the game thread's side: the two GBAs */
typedef struct {
	struct mLockstepUser d;
	int id;
	bool asleep;
} User;

static struct {
	Emu* a;          /* this device's game */
	Emu b;           /* the other player's copy */
	bool bOpen;
	char rom[1024], dir[1024];
	int local;       /* this device's player: 0 or 1 */
	Emu* core[2];    /* by player */
	struct GBASIOLockstepCoordinator coord;
	struct GBASIOLockstepDriver drv[2];
	User user[2];
	struct GBASIODriver* before; /* the driver this device's game had (the Game Boy Player's, or none) */
	bool linked, snap, sent;
	bool gb;             /* Game Boy games: mGBA's Game Boy cable (GBSIOLockstep) instead of the GBA's */
	uint32_t frame[2];   /* frames run by each player since the cable went in */
	bool started[2];     /* this frame's buttons given */
	bool begun;          /* this device's frame under way (its buttons sent) */
	uint16_t myKeys[RING];
	uint64_t rtcBase;
	int rtcOverride;
	int64_t rtcValue;
	uint32_t myHashAt[2][HASHES], myHash[2][HASHES];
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

static int cable(void) {
	pthread_mutex_lock(&N.lock);
	int s = N.sock;
	pthread_mutex_unlock(&N.lock);
	return s;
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

static void announce(int s) {
	char msg[256];
	pthread_mutex_lock(&N.lock);
	snprintf(msg, sizeof(msg), "GBA-DUO-LINK 1\nid=%u\nname=%s\ngame=%s\ncode=%s\n", N.myId, N.myName, N.myGame, N.myCode);
	pthread_mutex_unlock(&N.lock);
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
	h.magic = MAGIC, h.proto = PROTO, h.id = N.myId, h.platform = (uint32_t) N.myPlatform;
	snprintf(h.version, sizeof(h.version), "%s", GBADS_VERSION);
	snprintf(h.name, sizeof(h.name), "%s", N.myName);
	snprintf(h.game, sizeof(h.game), "%s", N.myGame);
	memcpy(h.code, N.myCode, 4);
	return h;
}

/* (N.lock held) the cable goes in on s: this device is player `player`; both sides go on to the games */
static void begin_session(int s, int player, const char* nameIn, const char* ipIn) {
	char name[96], ip[48];
	snprintf(name, sizeof(name), "%s", nameIn); /* (copies: they may be N.peer and N.peerIp themselves) */
	snprintf(ip, sizeof(ip), "%s", ipIn);
	N.sock = s;
	N.player = player;
	N.session = true;
	N.gone = false;
	N.desync = false;
	N.state = GL_STARTING;
	N.gotStart = false;
	for (int i = 0; i < 2; ++i) free(N.blob[i]), N.blob[i] = NULL, N.blobN[i] = 0;
	memset(N.keysAt, 0xFF, sizeof(N.keysAt));
	memset(N.hashAt, 0xFF, sizeof(N.hashAt));
	snprintf(N.peer, sizeof(N.peer), "%s", name);
	snprintf(N.peerIp, sizeof(N.peerIp), "%s", ip);
	N.error[0] = 0;
	fprintf(stderr, "gba link: linking with %s (%s), this device is player %d\n", name, ip, player + 1);
	if (player == 0) {
		/* player 1 says when the games' clock starts: both devices' cartridge clocks are this, plus their frames */
		uint8_t st[12];
		uint64_t ms = (uint64_t) time(NULL) * 1000u;
		put32(st, (uint32_t) ms), put32(st + 4, (uint32_t) (ms >> 32)), put32(st + 8, DELAY);
		N.rtcBase = ms;
		N.gotStart = true;
		pthread_mutex_unlock(&N.lock);
		send_msg(s, M_START, st, sizeof(st), NULL, 0);
		pthread_mutex_lock(&N.lock);
	}
}

static void drop(int* s) {
	if (*s >= 0) close(*s);
	*s = -1;
}

/* (N.lock held) the cable comes out, saying why (NULL: nothing to say) */
static void end_link(const char* why, bool failed) {
	if (N.sock >= 0) {
		int s = N.sock;
		N.sock = -1;
		pthread_mutex_unlock(&N.lock);
		send_msg(s, M_BYE, NULL, 0, NULL, 0);
		shutdown(s, SHUT_RDWR);
		close(s);
		pthread_mutex_lock(&N.lock);
	}
	N.session = false;
	N.state = failed ? GL_FAILED : GL_OFF;
	if (why) snprintf(N.error, sizeof(N.error), "%s", why);
	pthread_cond_broadcast(&N.cond);
}

static bool hello_ok(const Hello* h, char* err, size_t errLen) {
	if (h->magic != MAGIC || h->proto != PROTO) {
		snprintf(err, errLen, "%s", tr("The other device has another version of GBA Duo"));
		return false;
	}
	if ((int) h->platform != N.myPlatform) {
		snprintf(err, errLen, "%s", tr("One device is playing a GBA game, the other a Game Boy one: they can't link"));
		return false;
	}
	if (strncmp(h->version, GBADS_VERSION, sizeof(h->version))) {
		snprintf(err, errLen, tr("Both devices need the same GBA Duo: this one has %s, the other %.24s"), GBADS_VERSION, h->version);
		return false;
	}
	return true;
}

/* a message from the cable (N.lock not held) */
static void got(int s, int type, uint8_t* b, size_t n) {
	pthread_mutex_lock(&N.lock);
	if (s != N.sock) {
		pthread_mutex_unlock(&N.lock);
		free(b);
		return;
	}
	switch (type) {
	case M_ACCEPT:
		if (N.state == GL_ASKING) begin_session(s, 1, N.peer, N.peerIp);
		break;
	case M_START:
		if (n >= 12) {
			N.rtcBase = get32(b) | (uint64_t) get32(b + 4) << 32;
			N.gotStart = true;
		}
		break;
	case M_BLOB:
		if (n >= 1 && b[0] <= B_STATE) {
			int k = b[0];
			free(N.blob[k]);
			N.blob[k] = b, N.blobN[k] = n;
			b = NULL;
			fprintf(stderr, "gba link: got the other player's %s (%zu bytes)\n", k ? "state" : "game", n - 1);
		}
		break;
	case M_INPUT:
		for (size_t i = 0; i + 6 <= n; i += 6) {
			uint32_t f = get32(b + i);
			N.keys[f % RING] = (uint16_t) (b[i + 4] | b[i + 5] << 8);
			N.keysAt[f % RING] = f;
		}
		break;
	case M_HASH:
		if (n >= 9 && b[0] < 2) {
			int p = b[0];
			uint32_t f = get32(b + 1), h = get32(b + 5);
			int slot = (int) (f / HASH_EVERY) % HASHES;
			N.hashAt[p][slot] = f, N.hash[p][slot] = h;
		}
		break;
	case M_BYE:
		N.gone = true;
		break;
	}
	pthread_cond_broadcast(&N.cond);
	pthread_mutex_unlock(&N.lock);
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
		if (bind(l, (struct sockaddr*) &me, sizeof(me)) != 0 || listen(l, 2) != 0) {
			fprintf(stderr, "gba link: can't listen on TCP %d (%s): this device can only ask\n", GLINK_TCP_PORT, strerror(errno));
			close(l);
			l = -1;
		}
	}
	double lastAnnounce = 0;
	pthread_mutex_lock(&N.lock);
	while (!N.quit) {
		if (N.wantOff) {
			N.wantOff = false;
			drop(&N.pend);
			N.pendHelloed = false;
			end_link(NULL, false);
		}
		if (N.wantPick) {
			N.wantPick = false;
			char ip[48], name[48];
			snprintf(ip, sizeof(ip), "%s", N.pickIp);
			snprintf(name, sizeof(name), "%s", N.pickName);
			if (N.pend >= 0 && N.pendHelloed && !strcmp(N.pendIp, ip)) {
				/* it asked: accepting it makes this device player 1 */
				int s = N.pend;
				N.pend = -1;
				N.pendHelloed = false;
				pthread_mutex_unlock(&N.lock);
				send_msg(s, M_ACCEPT, NULL, 0, NULL, 0);
				pthread_mutex_lock(&N.lock);
				begin_session(s, 0, name, ip);
			} else {
				end_link(NULL, false);
				N.state = GL_ASKING;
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
					N.sock = s;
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
		int sock = N.sock, pend = N.pend;
		pthread_mutex_unlock(&N.lock);

		double t = now_s();
		if (u >= 0 && t - lastAnnounce >= ANNOUNCE_EVERY) {
			announce(u);
			lastAnnounce = t;
		}
		struct pollfd p[4];
		int np = 0, iu = -1, il = -1, ip = -1, is = -1;
		if (u >= 0) iu = np, p[np++] = (struct pollfd) { .fd = u, .events = POLLIN };
		if (l >= 0) il = np, p[np++] = (struct pollfd) { .fd = l, .events = POLLIN };
		if (pend >= 0) ip = np, p[np++] = (struct pollfd) { .fd = pend, .events = POLLIN };
		if (sock >= 0) is = np, p[np++] = (struct pollfd) { .fd = sock, .events = POLLIN };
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
				if (N.pend >= 0 || N.session) {
					close(s); /* (busy) */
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
					snprintf(N.error, sizeof(N.error), "%s", err);
					drop(&N.pend);
				} else if (N.state == GL_ASKING && !strcmp(N.peerIp, N.pendIp) && N.sock >= 0) {
					/* both asked each other: the one with the larger number takes the other's asking */
					if (N.myId > h.id) {
						int old = N.sock;
						N.sock = -1;
						close(old);
						int s = N.pend;
						N.pend = -1;
						pthread_mutex_unlock(&N.lock);
						send_msg(s, M_ACCEPT, NULL, 0, NULL, 0);
						pthread_mutex_lock(&N.lock);
						begin_session(s, 0, h.name, N.pendIp);
					} else {
						drop(&N.pend);
					}
				} else {
					N.pendHello = h;
					N.pendHelloed = true;
					fprintf(stderr, "gba link: %s (%s) asks to link (%s)\n", h.name, N.pendIp, h.game);
					if (getenv("GBADS_GBALINK_ACCEPT")) { /* (tests: accepted at once) */
						N.wantPick = true;
						snprintf(N.pickIp, sizeof(N.pickIp), "%s", N.pendIp);
						snprintf(N.pickName, sizeof(N.pickName), "%s", h.name);
					}
				}
			}
			pthread_mutex_unlock(&N.lock);
			free(b);
		}
		if (r > 0 && is >= 0 && (p[is].revents & (POLLIN | POLLHUP | POLLERR))) {
			int type;
			uint8_t* b = NULL;
			size_t n = 0;
			if (read_msg(sock, &type, &b, &n)) {
				got(sock, type, b, n);
			} else {
				pthread_mutex_lock(&N.lock);
				if (N.sock == sock) {
					N.gone = true;
					if (N.state == GL_ASKING) {
						close(N.sock);
						N.sock = -1;
						N.state = GL_FAILED;
						snprintf(N.error, sizeof(N.error), tr("%s said no, or left"), N.peer);
					} else {
						close(N.sock);
						N.sock = -1;
					}
					pthread_cond_broadcast(&N.cond);
				}
				pthread_mutex_unlock(&N.lock);
			}
		}
		pthread_mutex_lock(&N.lock);
		t = now_s();
		for (int i = 0; i < N.nFound;) {
			if (t - N.found[i].seen > PEER_TTL) N.found[i] = N.found[--N.nFound];
			else ++i;
		}
	}
	drop(&N.pend);
	end_link(NULL, false);
	pthread_mutex_unlock(&N.lock);
	if (u >= 0) close(u);
	if (l >= 0) close(l);
	return NULL;
}

void glink_start(Emu* e, const char* rom, const char* stateDir, const char* title) {
	if (!e->core) return;
	G.a = e;
	snprintf(G.rom, sizeof(G.rom), "%s", rom);
	snprintf(G.dir, sizeof(G.dir), "%s/link", stateDir);
	pthread_mutex_lock(&N.lock);
	if (!N.running) {
		struct timespec ts;
		clock_gettime(CLOCK_REALTIME, &ts);
		N.myId = (uint32_t) (ts.tv_nsec ^ (ts.tv_sec << 12) ^ (uint32_t) getpid() << 20) | 1u;
		device_name(N.myName, sizeof(N.myName));
		snprintf(N.myGame, sizeof(N.myGame), "%s", title);
		memcpy(N.myCode, e->gameCode, 4);
		N.myPlatform = e->platform;
		N.myCode[4] = 0;
		N.quit = false;
		N.nFound = 0;
		N.state = GL_OFF;
		N.running = pthread_create(&N.thread, NULL, net_thread, NULL) == 0;
	}
	pthread_mutex_unlock(&N.lock);
	const char* at = getenv("GBADS_GBALINK"); /* (tests: ask this address at once) */
	if (at && *at) glink_pick(at, at);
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
	snprintf(N.peer, sizeof(N.peer), "%s", N.pickName);
	N.wantPick = true;
	pthread_mutex_unlock(&N.lock);
}

void glink_off(void) {
	pthread_mutex_lock(&N.lock);
	N.wantPick = false;
	N.wantOff = true;
	pthread_mutex_unlock(&N.lock);
}

/* ---- the two GBAs, on the game's thread */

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

/* the cartridge clock: the same on both devices, from player 1's start and each GBA's own frames */
static void clock_set(int p) {
	struct mCore* c = G.core[p]->core;
	c->rtc.override = RTC_FIXED;
	c->rtc.value = (int64_t) G.rtcBase + (int64_t) G.frame[p] * 1000 / 60;
}

/* the buttons for player p's next frame; false: the other player's haven't come yet */
static bool frame_begin(int p) {
	uint32_t f = G.frame[p];
	uint16_t k = 0;
	if (f >= DELAY) {
		if (p == G.local) {
			k = G.myKeys[f % RING];
		} else {
			pthread_mutex_lock(&N.lock);
			bool have = N.keysAt[f % RING] == f;
			k = N.keys[f % RING];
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
	if (getenv("GBADS_GBALINK_DEBUG") && G.frame[p] % 30 == 0 && G.gb) {
		struct GB* b = gbc(p);
		fprintf(stderr, "gba link: GB%d frame %u: SB %02x SC %02x; node id %d awake %d posted %d wait %x\n", p + 1, G.frame[p],
		        b->memory.io[GB_REG_SB], b->memory.io[GB_REG_SC], gbp[p].node.id, gbp[p].awake, gbp[p].posted, gbp[p].waitMask);
	} else if (getenv("GBADS_GBALINK_DEBUG") && G.frame[p] % 30 == 0) {
		struct GBA* g = gba(p);
		fprintf(stderr, "gba link: P%d frame %u: mode %d siocnt %04x rcnt %04x multi %04x %04x send %04x; attached %d, transfer %d, waiting %x, asleep %d/%d\n", p + 1, G.frame[p],
		        (int) g->sio.mode, g->sio.siocnt, g->sio.rcnt, g->memory.io[GBA_REG(SIOMULTI0)], g->memory.io[GBA_REG(SIOMULTI1)], g->memory.io[GBA_REG(SIOMLT_SEND)],
		        G.coord.nAttached, G.coord.transferActive, G.coord.waiting, G.user[0].asleep, G.user[1].asleep);
	}
	G.started[p] = false;
	if (p != G.local) {
		struct mAudioBuffer* ab = G.core[p]->core->getAudioBuffer(G.core[p]->core);
		if (ab) mAudioBufferClear(ab);
	}
	uint32_t f = G.frame[p];
	if (f % HASH_EVERY == 0) {
		uint32_t h = mem_hash(p);
		if (getenv("GBADS_GBALINK_DEBUG")) {
			char path[1200];
			snprintf(path, sizeof(path), "%s/P%d-%u.ram", G.dir, p + 1, f);
			FILE* df = fopen(path, "wb");
			if (df && G.gb) fwrite(gbc(p)->memory.wram, 1, GB_SIZE_WORKING_RAM, df), fclose(df);
			else if (df) fwrite(gba(p)->memory.wram, 1, GBA_SIZE_EWRAM, df), fwrite(gba(p)->memory.iwram, 1, GBA_SIZE_IWRAM, df), fclose(df);
		}
		int slot = (int) (f / HASH_EVERY) % HASHES;
		G.myHashAt[p][slot] = f, G.myHash[p][slot] = h;
		uint8_t m[9] = { (uint8_t) p };
		put32(m + 1, f), put32(m + 5, h);
		send_msg(cable(), M_HASH, m, sizeof(m), NULL, 0);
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

/* this device's frame (emu_frame's hook): its buttons go out for DELAY frames on; both GBAs run
 * until this device's has finished a frame. A frame that waits too long for the other
 * player's buttons is finished at the next call (the picture stays meanwhile). */
static void hook(Emu* e, uint32_t keys) {
	(void) e;
	if (!G.linked) return; /* (starting: the games stand still until both have the other's) */
	int L = G.local, R = 1 - L;
	if (!G.begun) {
		uint32_t f = G.frame[L] + DELAY;
		G.myKeys[f % RING] = (uint16_t) (keys & 0x3FF);
		uint8_t m[6];
		put32(m, f), m[4] = (uint8_t) keys, m[5] = (uint8_t) ((keys >> 8) & 3);
		send_msg(cable(), M_INPUT, m, sizeof(m), NULL, 0);
		G.begun = true;
		G.started[L] = frame_begin(L);
	}
	double until = now_s() + WAIT_MS / 1000.0;
	G.waiting = false;
	while (true) {
		/* Which GBA runs next depends only on the cable's state, never on which one is this
		 * device's: player 2's whenever it is awake (it catches up with player 1 and goes to
		 * sleep), else player 1's. So both devices run the two GBAs in the very same order, and
		 * mGBA's cable comes out the same on both. (Player 2 first, as if the two ran side by
		 * side: each of player 1's waits is answered by the event it waits for, not by one that
		 * player 2 hadn't got to yet.) */
		int p;
		if (G.gb) {
			/* The Game Boy cable lets the second Game Boy run on freely while no byte is going
			 * across, so here the one behind in frames goes first (the second one when they're
			 * level); an asleep one waits for the other. */
			GbPlayer *m = gb_node(0), *s = gb_node(1);
			int ps = s ? (int) (s - gbp) : -1, pm = m ? (int) (m - gbp) : -1;
			bool sOk = s && s->awake > 0, mOk = m && m->awake > 0;
			if (sOk && mOk) p = G.frame[pm] < G.frame[ps] ? pm : ps;
			else p = sOk ? ps : mOk ? pm : -1;
		} else {
			p = !G.user[1].asleep ? 1 : !G.user[0].asleep ? 0 : -1;
		}
		if (p < 0) {
			fprintf(stderr, "gba link: both GBAs are waiting on each other\n");
			pthread_mutex_lock(&N.lock);
			N.desync = true;
			pthread_mutex_unlock(&N.lock);
			G.waiting = true;
			return;
		}
		if (!G.started[p] && !(G.started[p] = frame_begin(p))) {
			/* the other player's buttons for that frame aren't here yet */
			pthread_mutex_lock(&N.lock);
			bool gone = N.gone || N.sock < 0;
			if (!gone && N.keysAt[G.frame[p] % RING] != G.frame[p]) {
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
	(void) R;
}

static void sender_done(void);
static void* sender(void* arg) {
	(void) arg;
	int s = cable();
	for (int k = 0; k < 2; ++k) {
		uint8_t kind = (uint8_t) k;
		if (!send_msg(s, M_BLOB, &kind, 1, G.out[k], G.outN[k])) break;
	}
	sender_done();
	return NULL;
}
static volatile bool senderFinished;
static void sender_done(void) {
	__atomic_store_n(&senderFinished, true, __ATOMIC_RELEASE);
}

static void sender_join(void) {
	if (G.senderOn) pthread_join(G.sender, NULL);
	G.senderOn = false;
	for (int k = 0; k < 2; ++k) free(G.out[k]), G.out[k] = NULL;
}

/* the games stand still from here until both have the other's: this device's goes over */
static void snapshot(Emu* e) {
	size_t romN = 0, stN = 0;
	uint8_t* rom = emu_rom_read_played(G.rom, &romN, NULL, NULL, NULL);
	uint8_t* st = emu_state_save_mem_no_metadata(e, NULL, 0, &stN);
	if (!rom || !st) {
		free(rom), free(st);
		pthread_mutex_lock(&N.lock);
		end_link(tr("Couldn't read this game to send it"), true);
		pthread_mutex_unlock(&N.lock);
		return;
	}
	/* the same moment on this device's GBA as the other device will have: loaded from the very bytes sent */
	emu_state_load_mem(e, st, stN);
	G.out[B_ROM] = rom, G.outN[B_ROM] = romN;
	uint32_t scale = 0;
#ifdef ARM_CYCLE_SCALE
	if (!emu_is_gb(e)) {
		scale = ((struct GBA*) e->core->board)->cpu->cycleScale;
		((struct GBA*) e->core->board)->cpu->cycleFrac = 0;
	}
#endif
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

static void teardown(const char* why) {
	if (G.linked && G.gb) {
		GBSIOSetDriver(&((struct GB*) G.a->core->board)->sio, gbBefore);
		G.a->core->rtc.override = G.rtcOverride;
		G.a->core->rtc.value = G.rtcValue;
	} else if (G.linked) {
		struct GBA* ga = (struct GBA*) G.a->core->board;
		GBASIOSetDriver(&ga->sio, G.before);
		if (G.before && G.before->setMode) G.before->setMode(G.before, ga->sio.mode);
		G.a->core->rtc.override = G.rtcOverride;
		G.a->core->rtc.value = G.rtcValue;
	}
	if (G.bOpen) {
		emu_close(&G.b);
		G.bOpen = false;
		char path[1100];
		snprintf(path, sizeof(path), "%s/other-player.gba", G.dir);
		unlink(path); /* (up to 32 MB: not kept) */
		snprintf(path, sizeof(path), "%s/other-player.sav", G.dir);
		unlink(path);
	}
	if (G.linked && !G.gb) GBASIOLockstepCoordinatorDeinit(&G.coord);
	if (G.linked && G.gb) mLockstepDeinit(&gbl.d);
	if (G.snap || G.linked) fprintf(stderr, "gba link: the cable is out (%s)\n", why);
	if (G.a) G.a->frameHook = NULL;
	G.linked = G.snap = false;
	G.waiting = false;
	sender_join();
}

/* both games are here: the other player's GBA starts, and the cable goes in */
static bool plug(Emu* e, int local, uint8_t* rom, size_t romN, uint8_t* st, size_t stN, uint64_t rtcBase) {
	mkdir(G.dir, 0755);
	char romPath[1100], savePath[1100];
	snprintf(romPath, sizeof(romPath), "%s/other-player.%s", G.dir, emu_is_gb(e) ? "gb" : "gba");
	snprintf(savePath, sizeof(savePath), "%s/other-player.sav", G.dir);
	unlink(savePath);
	if (!write_file(romPath, rom, romN)) return false;
	if (!emu_open(&G.b, romPath, savePath, false)) return false;
	G.bOpen = true;
	if (G.b.platform != e->platform || !G.b.core->board) return false;
	G.local = local; /* (gbc() and gba() look through G.core) */
	G.core[local] = e;
	G.core[1 - local] = &G.b;
	if (stN < 4 || !emu_state_load_mem_through(&G.b, st + 4, stN - 4)) return false;
	G.gb = emu_is_gb(e);
#ifdef ARM_CYCLE_SCALE
	if (!G.gb) {
		((struct GBA*) G.b.core->board)->cpu->cycleScale = get32(st);
		((struct GBA*) G.b.core->board)->cpu->cycleFrac = 0;
	}
#endif
	G.local = local;
	G.core[local] = e;
	G.core[1 - local] = &G.b;
	G.rtcBase = rtcBase;
	G.rtcOverride = e->core->rtc.override;
	G.rtcValue = e->core->rtc.value;
	memset(G.frame, 0, sizeof(G.frame));
	memset(G.myKeys, 0, sizeof(G.myKeys));
	memset(G.myHashAt, 0xFF, sizeof(G.myHashAt));
	G.begun = false;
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
		for (int p = 0; p < 2; ++p) { /* (player 1's first, on both devices) */
			memset(&gbp[p], 0, sizeof(gbp[p]));
			gbp[p].awake = 1;
			GBSIOLockstepNodeCreate(&gbp[p].node);
			GBSIOLockstepAttachNode(&gbl, &gbp[p].node);
			GBSIOSetDriver(&gbc(p)->sio, &gbp[p].node.d);
		}
		G.started[0] = G.started[1] = false;
		G.started[1 - local] = frame_begin(1 - local);
		G.linked = true;
		e->frameHook = hook;
		return true;
	}
	GBASIOLockstepCoordinatorInit(&G.coord);
	struct GBA* ga = (struct GBA*) e->core->board;
	G.before = ga->sio.driver;
	for (int p = 0; p < 2; ++p) { /* (player 1's first, on both devices: the cable's books come out the same) */
		memset(&G.user[p], 0, sizeof(G.user[p]));
		G.user[p].d.sleep = user_sleep;
		G.user[p].d.wake = user_wake;
		G.user[p].d.requestedId = user_id;
		G.user[p].id = p;
		GBASIOLockstepDriverCreate(&G.drv[p], &G.user[p].d);
		G.drv[p].coordinator = &G.coord;
		GBASIOSetDriver(&gba(p)->sio, &G.drv[p].d);
	}
	/* player 2 says its mode again: mGBA's cable only tells the others a mode when it changes, and
	 * both games may already be in theirs (player 1 hears it after the attach, so it's ready too) */
	{
		enum GBASIOMode m2 = gba(1)->sio.mode;
		G.drv[1].d.setMode(&G.drv[1].d, m2 == GBA_SIO_MULTI ? GBA_SIO_NORMAL_8 : GBA_SIO_MULTI);
		G.drv[1].d.setMode(&G.drv[1].d, m2);
	}
	for (int p = 0; p < 2; ++p) G.started[p] = false;
	G.started[1 - local] = frame_begin(1 - local);
	G.linked = true;
	e->frameHook = hook;
	return true;
}

/* the frames' memory, compared now and then: a difference is a cable that has gone wrong */
static bool hashes_differ(void) {
	bool differ = false;
	pthread_mutex_lock(&N.lock);
	for (int p = 0; p < 2; ++p)
		for (int s = 0; s < HASHES; ++s)
			if (G.myHashAt[p][s] != 0xFFFFFFFFu && G.myHashAt[p][s] == N.hashAt[p][s] && G.myHash[p][s] != N.hash[p][s]) {
				fprintf(stderr, "gba link: player %d's memory differs at frame %u\n", p + 1, G.myHashAt[p][s]);
				differ = true;
			} else if (G.myHashAt[p][s] != 0xFFFFFFFFu && G.myHashAt[p][s] == N.hashAt[p][s]) {
				fprintf(stderr, "gba link: player %d's memory the same on both devices at frame %u\n", p + 1, G.myHashAt[p][s]);
				N.hashAt[p][s] = 0xFFFFFFFFu; /* (checked) */
			}
	bool d = N.desync;
	pthread_mutex_unlock(&N.lock);
	return differ || d;
}

void glink_service(Emu* e) {
	if (!e->core) return;
	pthread_mutex_lock(&N.lock);
	bool session = N.session, gone = N.gone;
	GlinkState st = N.state;
	pthread_mutex_unlock(&N.lock);
	if ((G.snap || G.linked) && (!session || gone)) {
		teardown(gone ? "the other device left" : "turned off");
		if (gone) {
			pthread_mutex_lock(&N.lock);
			char why[192];
			snprintf(why, sizeof(why), tr("%s left the link"), N.peer);
			end_link(why, true);
			pthread_mutex_unlock(&N.lock);
		}
		return;
	}
	if (G.linked && hashes_differ()) {
		teardown("the two games stopped matching");
		pthread_mutex_lock(&N.lock);
		end_link(tr("The two devices' games stopped matching: the cable came out"), true);
		pthread_mutex_unlock(&N.lock);
		return;
	}
	if (st == GL_STARTING && gone && !G.snap) {
		pthread_mutex_lock(&N.lock);
		char why[192];
		snprintf(why, sizeof(why), tr("%s left the link"), N.peer);
		end_link(why, true);
		pthread_mutex_unlock(&N.lock);
		return;
	}
	if (st == GL_STARTING && !G.snap && !G.linked) {
		emu_cheats_clear(e); /* (the other device's copy of this game has none) */
		snapshot(e);
	}
	if (G.snap && !G.sent && __atomic_load_n(&senderFinished, __ATOMIC_ACQUIRE)) {
		G.sent = true;
		sender_join();
	}
	if (G.snap && G.sent && !G.linked) {
		pthread_mutex_lock(&N.lock);
		bool ready = N.blob[B_ROM] && N.blob[B_STATE] && N.gotStart;
		uint8_t *rom = N.blob[B_ROM], *stb = N.blob[B_STATE];
		size_t romN = N.blobN[B_ROM], stN = N.blobN[B_STATE];
		uint64_t base = N.rtcBase;
		int player = N.player;
		if (ready) N.blob[B_ROM] = N.blob[B_STATE] = NULL;
		pthread_mutex_unlock(&N.lock);
		if (ready) {
			bool ok = plug(e, player, rom + 1, romN - 1, stb + 1, stN - 1, base);
			free(rom), free(stb);
			pthread_mutex_lock(&N.lock);
			if (ok) {
				N.state = GL_LINKED;
				fprintf(stderr, "gba link: linked to %s, player %d\n", N.peer, player + 1);
			}
			pthread_mutex_unlock(&N.lock);
			if (!ok) {
				teardown("the other player's game didn't start");
				pthread_mutex_lock(&N.lock);
				end_link(tr("The other player's game didn't start on this device"), true);
				pthread_mutex_unlock(&N.lock);
			}
		}
	}
}

void glink_stop(Emu* e) {
	(void) e;
	teardown("the game ended");
	pthread_mutex_lock(&N.lock);
	bool was = N.running;
	N.quit = true;
	N.running = false;
	pthread_mutex_unlock(&N.lock);
	if (was) pthread_join(N.thread, NULL);
	pthread_mutex_lock(&N.lock);
	N.state = GL_OFF;
	N.session = false;
	for (int i = 0; i < 2; ++i) free(N.blob[i]), N.blob[i] = NULL;
	pthread_mutex_unlock(&N.lock);
	G.a = NULL;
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

#endif
