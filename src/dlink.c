/* GBA Duo: the link to Dolphin over the network (dlink.h, docs/DOLPHIN-LINK.md). */
#if !defined(__wasi__) && !defined(__3DS__) && !defined(GBADS_ARMGBA) /* (armGBA, the 3DS's core: no mGBA, no link) */
/* (mGBA's first: emu.h has its own GBA_H, the screen's height, which would hide gba.h) */
#include <mgba/core/core.h>
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/sio.h>
#include <mgba/internal/gba/sio/dolphin.h>
#undef GBA_H
#endif
#include "dlink.h"
#include "i18n.h"

#ifdef DLINK

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

#include "netsweep.h"
#include "dremote.h"
#ifdef __ANDROID__
#include "android.h"
#endif


#define DATA_PORT 54970  /* Dolphin's "dolphin gba", 0xd6ba */
#define CLOCK_PORT 49420 /* and its "clock", 0xc10c */
#define HOST_TTL 6.0     /* a Dolphin not heard from for this long is gone from the list */
#define QUERY_EVERY 1.5  /* seconds between queries */

typedef struct {
	DlinkHost h;
	double seen;
} Found;

static struct {
	pthread_mutex_t lock;
	pthread_cond_t cond;
	pthread_t thread;
	bool running, quit;
	Found found[DLINK_MAX_HOSTS];
	int nFound;
	/* connecting: asked by the menu, done on the thread */
	bool wantConnect, wantDisconnect;
	char wantIp[48], wantName[48];
	/* the sockets the thread opened, for dlink_service to plug in */
	int readyData, readyClock;
	DlinkState state;
	char peer[96], error[96];
	bool chosen;   /* a Dolphin picked (in a game or in the game list): the cable goes in whenever a game runs */
	bool inGame;   /* a GBA game is running (dlink_start..dlink_stop) */
	double retryAt; /* the next try after one that failed */
	bool wantSearch;    /* the menu asked for a search of the whole network (dlink_search) */
	double searchUntil; /* (the thread's copy, for the menus) */
} L = { .lock = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER, .readyData = -1, .readyClock = -1 };

/* the game thread's own: the cable plugged into the core */
static struct GBASIODolphin dol;
static bool plugged;
static struct GBASIODriver* before; /* the driver the game had (the Game Boy Player's, or none) */
static Emu* pluggedEmu;

static double now_s(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void broadcast(int s, const char* msg) {
	struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(DLINK_QUERY_PORT) };
	to.sin_addr.s_addr = htonl(INADDR_BROADCAST);
	sendto(s, msg, strlen(msg), 0, (struct sockaddr*) &to, sizeof(to));
	/* and each network's own broadcast address: some phones' Wi-Fi (and hotspots) drop 255.255.255.255 */
	struct ifaddrs* ifs;
	if (getifaddrs(&ifs) != 0) return;
	for (struct ifaddrs* i = ifs; i; i = i->ifa_next) {
		if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !(i->ifa_flags & IFF_BROADCAST) || (i->ifa_flags & IFF_LOOPBACK) || !i->ifa_broadaddr) continue;
		struct sockaddr_in b = *(struct sockaddr_in*) i->ifa_broadaddr;
		b.sin_port = htons(DLINK_QUERY_PORT);
		sendto(s, msg, strlen(msg), 0, (struct sockaddr*) &b, sizeof(b));
	}
	freeifaddrs(ifs);
}

/* "DOLPHIN-DUO-GBA 1\nname=...\nports=1,2\nfree=1\n" */
static void beacon(const char* msg, const char* ip) {
	if (strncmp(msg, "DOLPHIN-DUO-GBA 1", 17)) return;
	DlinkHost h = { 0 };
	snprintf(h.ip, sizeof(h.ip), "%s", ip);
	snprintf(h.name, sizeof(h.name), "%s", ip);
	h.freePorts = -1;
	for (const char* p = strchr(msg, '\n'); p && *p; p = strchr(p, '\n')) {
		++p;
		const char* e = strchr(p, '\n');
		int n = e ? (int) (e - p) : (int) strlen(p);
		if (n > 5 && !strncmp(p, "name=", 5)) snprintf(h.name, sizeof(h.name), "%.*s", n - 5, p + 5);
		else if (n > 6 && !strncmp(p, "ports=", 6)) snprintf(h.ports, sizeof(h.ports), "%.*s", n - 6, p + 6);
		else if (n > 5 && !strncmp(p, "free=", 5)) h.freePorts = atoi(p + 5);
		else if (n > 7 && !strncmp(p, "eports=", 7)) snprintf(h.eports, sizeof(h.eports), "%.*s", n - 7, p + 7);
		else if (n > 7 && !strncmp(p, "screen=", 7)) h.screenPort = atoi(p + 7);
	}
	pthread_mutex_lock(&L.lock);
	int i = 0;
	while (i < L.nFound && strcmp(L.found[i].h.ip, ip)) ++i;
	if (i == L.nFound) {
		if (L.nFound == DLINK_MAX_HOSTS) i = 0; /* (full: the oldest place) */
		else ++L.nFound;
		fprintf(stderr, "dolphin link: found %s at %s (ports %s)\n", h.name, ip, h.ports);
	}
	L.found[i].h = h;
	L.found[i].seen = now_s();
	pthread_mutex_unlock(&L.lock);
}

static int connect_to(const char* ip, int port, char* err, size_t errLen) {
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
		snprintf(err, errLen, errno == ECONNREFUSED ? tr("Dolphin isn't waiting for a GBA (no port set to GBA (network), or the game isn't running)")
		                    : errno == ETIMEDOUT ? tr("No answer from %s") : tr("Couldn't connect to %s"), ip);
		close(s);
		return -1;
	}
	int one = 1;
	setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
	return s;
}

static void* link_thread(void* arg) {
	(void) arg;
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	int one = 1;
	if (s >= 0) {
		setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
		setsockopt(s, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
		struct sockaddr_in me = { .sin_family = AF_INET, .sin_port = htons(DLINK_BEACON_PORT), .sin_addr.s_addr = htonl(INADDR_ANY) };
		if (bind(s, (struct sockaddr*) &me, sizeof(me)) != 0) fprintf(stderr, "dolphin link: can't listen on UDP %d (%s): only answers to queries\n", DLINK_BEACON_PORT, strerror(errno));
	}
	/* queries go out from this socket too, so answers come back to it (Dolphin Duo answers to the sender) */
	double lastQuery = 0;
	char query[160], dev[64] = "";
#ifdef __ANDROID__
	__system_property_get("ro.product.model", dev);
#endif
	if (!dev[0] && gethostname(dev, sizeof(dev) - 1) != 0) snprintf(dev, sizeof(dev), "GBA Duo");
	snprintf(query, sizeof(query), "GBA-DUO-QUERY 1\nname=%s\n", dev);
	static Sweep sweep;
	sweep_start(&sweep, now_s()); /* (a search of the whole network as the app starts, too) */
	pthread_mutex_lock(&L.lock);
	L.searchUntil = sweep.until;
	while (!L.quit) {
		if (L.wantDisconnect) L.wantDisconnect = false;
		if (L.chosen && L.inGame && L.state == DL_FAILED && now_s() >= L.retryAt && L.readyData < 0) {
			/* (Dolphin wasn't ready, or it closed the cable: try again now and then while a game runs) */
			L.wantConnect = true;
			L.state = DL_CONNECTING;
		}
		if (L.wantConnect) {
			L.wantConnect = false;
			char ip[48], name[48], err[96] = "";
			snprintf(ip, sizeof(ip), "%s", L.wantIp);
			snprintf(name, sizeof(name), "%s", L.wantName);
			pthread_mutex_unlock(&L.lock);
			fprintf(stderr, "dolphin link: connecting to %s (%s)\n", name, ip);
			int d = connect_to(ip, DATA_PORT, err, sizeof(err));
			int c = d >= 0 ? connect_to(ip, CLOCK_PORT, err, sizeof(err)) : -1;
			if (d >= 0 && c < 0) close(d), d = -1;
			pthread_mutex_lock(&L.lock);
			if (L.state == DL_CONNECTING && !L.wantConnect) {
				if (d >= 0) {
					L.readyData = d, L.readyClock = c;
				} else {
					L.state = DL_FAILED;
					L.retryAt = now_s() + 3.0;
					snprintf(L.error, sizeof(L.error), "%s", err);
					fprintf(stderr, "dolphin link: %s\n", err);
				}
			} else if (d >= 0) {
				close(d), close(c); /* (called off meanwhile) */
			}
			continue;
		}
		bool search = L.wantSearch;
		L.wantSearch = false;
		/* (and straight to each Dolphin found, and the one picked: where broadcasts don't get through, the
		 * answers to these keep it on the list after a search found it) */
		char direct[DLINK_MAX_HOSTS + 1][48];
		int nDirect = 0;
		for (int i = 0; i < L.nFound; ++i) snprintf(direct[nDirect++], sizeof(direct[0]), "%s", L.found[i].h.ip);
		if (L.chosen && L.wantIp[0]) snprintf(direct[nDirect++], sizeof(direct[0]), "%s", L.wantIp);
		pthread_mutex_unlock(&L.lock);
		if (s >= 0) {
			double t = now_s();
			if (search) {
				sweep_start(&sweep, t);
				fprintf(stderr, "dolphin link: searching the whole network\n");
			}
			if (t - lastQuery >= QUERY_EVERY) {
				broadcast(s, query);
				for (int i = 0; i < nDirect; ++i) send_to_ip(s, query, direct[i], DLINK_QUERY_PORT);
				lastQuery = t;
			}
			sweep_step(&sweep, s, query, DLINK_QUERY_PORT, t);
			struct pollfd p = { .fd = s, .events = POLLIN };
			if (poll(&p, 1, 250) == 1) {
				char buf[512];
				struct sockaddr_in from;
				socklen_t fl = sizeof(from);
				ssize_t n = recvfrom(s, buf, sizeof(buf) - 1, 0, (struct sockaddr*) &from, &fl);
				if (n > 0) {
					buf[n] = 0;
					char ip[48];
					inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip));
					beacon(buf, ip);
				}
			}
		} else {
			usleep(250000);
		}
		pthread_mutex_lock(&L.lock);
		L.searchUntil = sweep.until;
		double t = now_s();
		for (int i = 0; i < L.nFound;) {
			if (t - L.found[i].seen > HOST_TTL) L.found[i] = L.found[--L.nFound];
			else ++i;
		}
	}
	pthread_mutex_unlock(&L.lock);
	if (s >= 0) close(s);
	return NULL;
}

void dlink_search(void) {
	dlink_init();
	pthread_mutex_lock(&L.lock);
	L.wantSearch = true;
	L.searchUntil = now_s() + SWEEP_SECS;
	pthread_mutex_unlock(&L.lock);
}

static int search_left(void) {
	pthread_mutex_lock(&L.lock);
	double left = L.searchUntil - now_s();
	pthread_mutex_unlock(&L.lock);
	return left > 0 ? (int) (left + 0.999) : 0;
}

void dlink_init(void) {
	pthread_mutex_lock(&L.lock);
	if (!L.running) {
		L.quit = false;
		L.nFound = 0;
		L.running = pthread_create(&L.thread, NULL, link_thread, NULL) == 0;
	}
	pthread_mutex_unlock(&L.lock);
}

void dlink_start(void) {
	dlink_init();
	if (dremote_wanted()) { /* (GBA inside Dolphin: no cable, dremote.c shows Dolphin's GBA) */
		const char* at = getenv("GBADS_DOLPHIN"); /* (tests: that Dolphin picked) */
		if (at && *at) {
			pthread_mutex_lock(&L.lock);
			snprintf(L.wantIp, sizeof(L.wantIp), "%s", at);
			snprintf(L.peer, sizeof(L.peer), "%s", at);
			L.chosen = true;
			L.state = DL_CHOSEN;
			pthread_mutex_unlock(&L.lock);
		}
		return;
	}
	pthread_mutex_lock(&L.lock);
	L.inGame = true;
	if (L.chosen && L.state != DL_LINKED) { /* (picked before the game: the cable goes in now) */
		L.wantConnect = true;
		L.state = DL_CONNECTING;
		L.error[0] = 0;
	}
	pthread_mutex_unlock(&L.lock);
	const char* at = getenv("GBADS_DOLPHIN"); /* (tests: link at once to this address) */
	if (at && *at) dlink_connect(at, at);
}

static void unplug(const char* why) {
	if (!plugged) return;
	struct GBA* gba = (struct GBA*) pluggedEmu->core->board;
	GBASIOSetDriver(&gba->sio, before);
	if (before && before->setMode) before->setMode(before, gba->sio.mode);
	GBASIODolphinDestroy(&dol);
	plugged = false;
	pluggedEmu = NULL;
#ifdef __ANDROID__
	android_link_wifi(false);
#endif
	fprintf(stderr, "dolphin link: unplugged (%s)\n", why);
}

void dlink_stop(Emu* e) {
	(void) e;
	unplug("the game ended");
	pthread_mutex_lock(&L.lock);
	L.inGame = false;
	L.wantConnect = false;
	if (L.readyData >= 0) close(L.readyData), close(L.readyClock), L.readyData = L.readyClock = -1;
	L.state = L.chosen ? DL_CHOSEN : DL_OFF; /* (still picked: it goes in again with the next game) */
	pthread_mutex_unlock(&L.lock);
}

void dlink_shutdown(void) {
	unplug("GBA Duo closed");
	pthread_mutex_lock(&L.lock);
	bool was = L.running;
	L.quit = true;
	L.running = false;
	if (L.readyData >= 0) close(L.readyData), close(L.readyClock), L.readyData = L.readyClock = -1;
	L.state = DL_OFF;
	pthread_mutex_unlock(&L.lock);
	if (was) pthread_join(L.thread, NULL);
}

int dlink_hosts(DlinkHost* out, int max) {
	pthread_mutex_lock(&L.lock);
	int n = 0;
	for (int i = 0; i < L.nFound && n < max; ++i) out[n++] = L.found[i].h;
	pthread_mutex_unlock(&L.lock);
	return n;
}

void dlink_connect(const char* ip, const char* name) {
	pthread_mutex_lock(&L.lock);
	snprintf(L.wantIp, sizeof(L.wantIp), "%s", ip);
	snprintf(L.wantName, sizeof(L.wantName), "%s", name && *name ? name : ip);
	snprintf(L.peer, sizeof(L.peer), "%s", L.wantName);
	L.chosen = true;
	L.wantDisconnect = true; /* (the one plugged in, if any, comes out first: dlink_service) */
	L.error[0] = 0;
	if (L.inGame) {
		L.wantConnect = true;
		L.state = DL_CONNECTING;
	} else {
		L.state = DL_CHOSEN; /* (from the game list: when a game starts) */
	}
	pthread_mutex_unlock(&L.lock);
}

void dlink_disconnect(void) {
	pthread_mutex_lock(&L.lock);
	L.wantConnect = false;
	L.wantDisconnect = true;
	L.chosen = false;
	L.state = DL_OFF;
	pthread_mutex_unlock(&L.lock);
}

/* the other end went away: a read that returns 0 (closed) or fails for good */
static bool closed(int fd) {
	char b;
	ssize_t n = recv(fd, &b, 1, MSG_PEEK | MSG_DONTWAIT);
	return n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR);
}

void dlink_service(Emu* e) {
	if (!e->core || emu_is_gb(e)) return;
	pthread_mutex_lock(&L.lock);
	bool off = L.state == DL_OFF || L.state == DL_FAILED || (L.state == DL_CONNECTING && L.readyData < 0 && plugged);
	int d = L.readyData, c = L.readyClock;
	L.readyData = L.readyClock = -1;
	pthread_mutex_unlock(&L.lock);
	if (off && plugged) unplug(L.state == DL_CONNECTING ? "connecting elsewhere" : "turned off");
	if (d >= 0) {
		if (plugged) unplug("connecting elsewhere");
		struct GBA* gba = (struct GBA*) e->core->board;
		GBASIODolphinCreate(&dol);
		dol.data = d;
		dol.clock = c;
		before = gba->sio.driver;
		GBASIOSetDriver(&gba->sio, &dol.d);
		dol.d.setMode(&dol.d, gba->sio.mode); /* (a game already in the cable's mode) */
		plugged = true;
		pluggedEmu = e;
		pthread_mutex_lock(&L.lock);
		L.state = DL_LINKED;
		pthread_mutex_unlock(&L.lock);
#ifdef __ANDROID__
		android_link_wifi(true); /* (every one of the GameCube's commands waits on the network) */
#endif
		fprintf(stderr, "dolphin link: linked to %s\n", L.peer);
	}
	if (plugged && (closed(dol.data) || closed(dol.clock))) {
		unplug("Dolphin closed the link");
		pthread_mutex_lock(&L.lock);
		L.state = DL_FAILED;
		L.retryAt = now_s() + 3.0;
		snprintf(L.error, sizeof(L.error), "%s", tr("Dolphin closed the link (the GameCube game stopped, or its port changed)"));
		pthread_mutex_unlock(&L.lock);
	}
}

DlinkState dlink_state(void) {
	pthread_mutex_lock(&L.lock);
	DlinkState s = L.state;
	pthread_mutex_unlock(&L.lock);
	return s;
}

const char* dlink_peer(void) {
	return L.peer;
}

const char* dlink_peer_ip(void) {
	return L.wantIp;
}

bool dlink_peer_host(DlinkHost* out) {
	pthread_mutex_lock(&L.lock);
	bool ok = false;
	for (int i = 0; i < L.nFound && !ok; ++i)
		if (!strcmp(L.found[i].h.ip, L.wantIp)) *out = L.found[i].h, ok = true;
	pthread_mutex_unlock(&L.lock);
	return ok;
}

const char* dlink_error(void) {
	return L.error;
}

bool dlink_active(void) {
	return plugged;
}

/* ---- the menu row (the pause menu's Controls and the game list's share it): Off, then each
 * Dolphin Duo found; stepping to one picks it */
static int row_choices(DlinkHost* h, int max, int* cur) {
	int n = dlink_hosts(h, max);
	*cur = 0;
	DlinkState st = dlink_state();
	if (st != DL_OFF && L.chosen) {
		int i = 0;
		while (i < n && strcmp(h[i].ip, dlink_peer_ip())) ++i;
		if (i == n && n < max) { /* (picked one that has gone quiet: keep it on the list) */
			memset(&h[n], 0, sizeof(h[n]));
			snprintf(h[n].ip, sizeof(h[n].ip), "%s", dlink_peer_ip());
			snprintf(h[n].name, sizeof(h[n].name), "%s", dlink_peer());
			++n;
		}
		*cur = i + 1;
	}
	return n;
}

void dlink_row_step(int dir, char* note, size_t len) {
	DlinkHost h[DLINK_MAX_HOSTS + 1];
	int cur, n = row_choices(h, DLINK_MAX_HOSTS + 1, &cur);
	if (!n) {
		dlink_search();
		snprintf(note, len, "%s", tr("Searching the whole network for Dolphin Duo..."));
		return;
	}
	int next = ((cur + dir) % (n + 1) + n + 1) % (n + 1);
	if (!next) dlink_disconnect();
	else dlink_connect(h[next - 1].ip, h[next - 1].name);
}

const char* dlink_row(char* val, size_t len) {
	static char note[200];
	DlinkHost h[DLINK_MAX_HOSTS + 1];
	int cur, n = row_choices(h, DLINK_MAX_HOSTS + 1, &cur);
	DlinkState st = dlink_state();
	int left = search_left();
	char mine[96];
	my_addresses(mine, sizeof(mine));
	if (cur) snprintf(val, len, "%s", h[cur - 1].name);
	else snprintf(val, len, "%s", n ? tr("Off") : left ? tr("Searching...") : tr("Search"));
	if (st == DL_LINKED) snprintf(note, sizeof(note), tr("Linked to %s (%s): the GameCube game sees this GBA on its port"), dlink_peer(), dlink_peer_ip());
	else if (st == DL_CHOSEN) snprintf(note, sizeof(note), tr("%s picked: the cable goes in when a game starts (or GBA without a cartridge)"), dlink_peer());
	else if (st == DL_CONNECTING) snprintf(note, sizeof(note), tr("Connecting to %s..."), dlink_peer());
	else if (st == DL_FAILED && dlink_error()[0]) snprintf(note, sizeof(note), tr("%s (trying again)"), dlink_error());
	else if (n == 1) snprintf(note, sizeof(note), tr("Found %s (%s): ‹ › to link"), h[0].name, h[0].ip);
	else if (n) snprintf(note, sizeof(note), tr("Found %d Dolphin Duo on this network: ‹ › to pick one"), n);
	else if (!mine[0]) snprintf(note, sizeof(note), "%s", tr("No network: connect this device to Wi-Fi (or to the other device's hotspot)"));
	else if (left) snprintf(note, sizeof(note), tr("Searching the whole network (%d s)... This GBA Duo: %s. In Dolphin Duo: a port set to GBA (network), Find GBA Duo"), left, mine);
	else snprintf(note, sizeof(note), tr("Not found. A: search again. This GBA Duo: %s; Dolphin Duo's port page shows its address: the first three numbers must match"), mine);
	return note;
}

#endif
