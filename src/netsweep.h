/* GBA Duo: finding a device on the local network when broadcasts don't get through
 * (some routers, guest networks and phones drop them): the same message sent to
 * every address of this device's networks, a few dozen a step, as unicast.
 * Used by dlink.c (Dolphin link) and glink.c (GBA link); only included where they're built. */
#ifndef NETSWEEP_H
#define NETSWEEP_H

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>

#define SWEEP_MAX 2048    /* addresses in one round (a /21 at most) */
#define SWEEP_PER_STEP 48 /* sent per call */
#define SWEEP_ROUND 2.0   /* seconds between rounds */
#define SWEEP_SECS 30.0   /* how long a search lasts */

typedef struct {
	uint32_t addr[SWEEP_MAX]; /* host order */
	int n, next;
	double until, nextRound;
} Sweep;

/* every address of this device's IPv4 networks but its own (a network wider than /22: the /24 round this device) */
static inline int sweep_targets(uint32_t* out, int max) {
	int n = 0;
	struct ifaddrs* ifs;
	if (getifaddrs(&ifs) != 0) return 0;
	for (struct ifaddrs* i = ifs; i; i = i->ifa_next) {
		if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !i->ifa_netmask || (i->ifa_flags & IFF_LOOPBACK) || !(i->ifa_flags & IFF_UP)) continue;
		uint32_t me = ntohl(((struct sockaddr_in*) i->ifa_addr)->sin_addr.s_addr);
		uint32_t mask = ntohl(((struct sockaddr_in*) i->ifa_netmask)->sin_addr.s_addr);
		int prefix = 0;
		for (uint32_t m = mask; m & 0x80000000u; m <<= 1) ++prefix;
		if (prefix < 22 || prefix > 30) mask = 0xffffff00u;
		uint32_t net = me & mask, last = net | ~mask;
		for (uint32_t a = net + 1; a < last && n < max; ++a) {
			if (a == me) continue;
			bool dup = false;
			for (int k = 0; k < n && !dup; ++k) dup = out[k] == a;
			if (!dup) out[n++] = a;
		}
	}
	freeifaddrs(ifs);
	return n;
}

static inline void sweep_start(Sweep* w, double now) {
	w->until = now + SWEEP_SECS;
	w->n = w->next = 0;
	w->nextRound = now;
}

static inline bool sweep_on(const Sweep* w, double now) {
	return now < w->until;
}

/* a step of the search: the next few addresses, port `port` */
static inline void sweep_step(Sweep* w, int s, const char* msg, int port, double now) {
	if (now >= w->until) return;
	if (w->next >= w->n) {
		if (now < w->nextRound) return;
		w->n = sweep_targets(w->addr, SWEEP_MAX);
		w->next = 0;
		w->nextRound = now + SWEEP_ROUND;
	}
	for (int k = 0; k < SWEEP_PER_STEP && w->next < w->n; ++k) {
		struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(port) };
		to.sin_addr.s_addr = htonl(w->addr[w->next++]);
		sendto(s, msg, strlen(msg), 0, (struct sockaddr*) &to, sizeof(to));
	}
}

/* this device's IPv4 addresses ("192.168.1.23, 10.0.0.5"), for the menus' notes */
static inline void my_addresses(char* out, size_t len) {
	out[0] = 0;
	struct ifaddrs* ifs;
	if (getifaddrs(&ifs) != 0) return;
	for (struct ifaddrs* i = ifs; i; i = i->ifa_next) {
		if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || (i->ifa_flags & IFF_LOOPBACK) || !(i->ifa_flags & IFF_UP)) continue;
		char ip[INET_ADDRSTRLEN];
		inet_ntop(AF_INET, &((struct sockaddr_in*) i->ifa_addr)->sin_addr, ip, sizeof(ip));
		size_t l = strlen(out);
		if (strstr(out, ip)) continue;
		snprintf(out + l, len - l, "%s%s", l ? ", " : "", ip);
	}
	freeifaddrs(ifs);
}

/* one message straight to one address */
static inline void send_to_ip(int s, const char* msg, const char* ip, int port) {
	struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(port) };
	if (inet_pton(AF_INET, ip, &to.sin_addr) != 1) return;
	sendto(s, msg, strlen(msg), 0, (struct sockaddr*) &to, sizeof(to));
}

#endif
