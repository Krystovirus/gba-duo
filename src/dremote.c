/* GBA Duo: GBA inside Dolphin (docs/DOLPHIN-LINK.md, "GBA inside Dolphin").
 *
 * Over Dolphin's GBA (TCP) cable every one of the GameCube's commands waits on this device's answer
 * across the network: over Wi-Fi that's tens of thousands of waits to load a program (Wind Waker's
 * Tingle Tuner took minutes, then ran frame by frame). Instead, a GameCube port set to GBA
 * (Integrated) in Dolphin Duo runs its GBA in Dolphin, beside the GameCube, and this device only
 * shows its picture and sends its buttons: a network's delay makes the picture a little late,
 * never the game slow.
 *
 * Started from the game list's GBA inside Dolphin (the no-cartridge file, its core never run:
 * emu.frameHook stands in for its frames). Dolphin's end: Dolphin Duo's GbaRemoteServer, TCP
 * (the beacon's screen=, 54973):
 *   here -> Dolphin: "GBA-DUO-SCREEN 1\nname=<device>\nport=0\n\n", then 'K' + u16 keys
 *                    (GBA key bits) when they change and every 100 ms
 *   Dolphin -> here: 'H' + port (1-4), or 'N' (no GBA (Integrated) free); then
 *                    'F' + u16 width + u16 height + u32 size + zlib of width*height BGR555 u16, and
 *                    'A' + u32 sample rate + u16 frames + frames x 2 s16: the GBA's sound
 * (little-endian). Keys go out the moment they change (the game's thread wakes this one), the
 * newest picture is shown at the next frame, and the sound goes into this core's audio buffer,
 * resampled to its rate, a quarter of a second at most kept. */
#include "dremote.h"

#ifdef DREMOTE

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>
#include <mgba-util/audio-buffer.h>
#include <mgba/core/core.h>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#include "android.h"
#endif

#include "dlink.h"
#include "i18n.h"

#define REMOTE_DEFAULT_PORT 54973

static struct {
	pthread_mutex_t lock;
	pthread_t thread;
	bool want, running, quit;
	atomic_uint keys;
	uint32_t frame[GBA_W * GBA_H]; /* the newest picture (XBGR8888), for the game's thread */
	bool fresh;                    /* not shown yet */
	int port;                      /* the GameCube port held (1-4), 0: none yet */
	int16_t* audio;                /* sound not played yet (stereo), and its rate */
	size_t audioN, audioCap;
	unsigned audioRate;
	int wake[2];                   /* (the game's thread wakes the link's when the keys change) */
	char status[200];
} R = { .lock = PTHREAD_MUTEX_INITIALIZER, .wake = { -1, -1 } };

static double now_s(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void set_status(const char* s) {
	pthread_mutex_lock(&R.lock);
	if (strcmp(R.status, s)) fprintf(stderr, "gba inside dolphin: %s\n", s);
	snprintf(R.status, sizeof(R.status), "%s", s);
	pthread_mutex_unlock(&R.lock);
}

static bool send_all(int fd, const void* p, size_t n) {
	const char* c = p;
	while (n) {
		ssize_t k = send(fd, c, n, MSG_NOSIGNAL);
		if (k < 0 && (errno == EINTR || errno == EAGAIN)) continue;
		if (k <= 0) return false;
		c += k, n -= (size_t) k;
	}
	return true;
}

static int connect_to(const char* ip, int port) {
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) return -1;
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
	if (inet_pton(AF_INET, ip, &a.sin_addr) != 1) return close(fd), -1;
	fcntl(fd, F_SETFL, O_NONBLOCK);
	int r = connect(fd, (struct sockaddr*) &a, sizeof(a));
	if (r < 0 && errno != EINPROGRESS) return close(fd), -1;
	struct pollfd pf = { fd, POLLOUT, 0 };
	if (r < 0 && (poll(&pf, 1, 3000) != 1 || !(pf.revents & POLLOUT))) return close(fd), -1;
	int err = 0;
	socklen_t len = sizeof(err);
	getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len);
	if (err) return close(fd), -1;
	fcntl(fd, F_SETFL, 0);
	int one = 1;
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
	return fd;
}

/* one connection, till it ends */
static void session(const char* ip, int port) {
	int fd = connect_to(ip, port);
	if (fd < 0) {
		set_status(tr("Dolphin Duo doesn't answer (a port set to GBA (Integrated), and the GameCube game started?)"));
		return;
	}
	char dev[64] = "";
#ifdef __ANDROID__
	__system_property_get("ro.product.model", dev);
#endif
	if (!dev[0] && gethostname(dev, sizeof(dev) - 1) != 0) snprintf(dev, sizeof(dev), "GBA Duo");
	char hello[160];
	snprintf(hello, sizeof(hello), "GBA-DUO-SCREEN 1\nname=%s\nport=0\n\n", dev);
	if (!send_all(fd, hello, strlen(hello))) return (void) close(fd);
	size_t cap = 1 << 17, have = 0;
	uint8_t* in = malloc(cap);
	uint16_t* px = malloc(256 * 256 * sizeof(uint16_t));
	uint32_t* full = malloc(GBA_W * GBA_H * sizeof(uint32_t));
	bool held = false;
	unsigned lastKeys = ~0u;
	double lastSend = 0, lastFrame = now_s();
	set_status(tr("Connecting to Dolphin's GBA..."));
	while (in && px && full) {
		pthread_mutex_lock(&R.lock);
		bool quit = R.quit || !R.want;
		pthread_mutex_unlock(&R.lock);
		if (quit) break;
		double t = now_s();
		unsigned k = atomic_load(&R.keys);
		if (held && (k != lastKeys || t - lastSend > 0.1)) {
			uint8_t m[3] = { 'K', (uint8_t) (k & 255), (uint8_t) (k >> 8) };
			if (!send_all(fd, m, 3)) break;
			lastKeys = k, lastSend = t;
		}
		struct pollfd pf[2] = { { fd, POLLIN, 0 }, { R.wake[0], POLLIN, 0 } };
		poll(pf, R.wake[0] >= 0 ? 2 : 1, 8);
		if (R.wake[0] >= 0 && (pf[1].revents & POLLIN)) {
			char b[64];
			while (read(R.wake[0], b, sizeof(b)) > 0) {}
		}
		if (pf[0].revents & (POLLIN | POLLHUP | POLLERR)) {
			if (have == cap) {
				cap *= 2;
				uint8_t* n = realloc(in, cap);
				if (!n) break;
				in = n;
			}
			ssize_t n = recv(fd, in + have, cap - have, 0);
			if (n <= 0) {
				fprintf(stderr, "gba inside dolphin: connection closed (%s)\n", n ? strerror(errno) : "by Dolphin");
				break;
			}
			have += (size_t) n;
		}
		size_t at = 0;
		while (have - at >= 1) {
			if (!held) {
				if (in[at] == 'N') {
					set_status(tr("Dolphin has no GBA (Integrated) port free"));
					at = have;
					goto out;
				}
				if (in[at] != 'H' || have - at < 2) break;
				pthread_mutex_lock(&R.lock);
				R.port = in[at + 1];
				pthread_mutex_unlock(&R.lock);
				char s[120];
				snprintf(s, sizeof(s), tr("Dolphin's GBA on GameCube port %d"), in[at + 1]);
				set_status(s);
				held = true, at += 2;
				continue;
			}
			if (in[at] == 'A') { /* the GBA's sound */
				if (have - at < 7) break;
				unsigned rate = in[at + 1] | in[at + 2] << 8 | in[at + 3] << 16 | (unsigned) in[at + 4] << 24;
				size_t frames = in[at + 5] | in[at + 6] << 8;
				if (have - at < 7 + frames * 4) break;
				pthread_mutex_lock(&R.lock);
				size_t most = (rate ? rate : 32768) / 4 * 2; /* (a quarter of a second, stereo) */
				if (R.audioCap < most + frames * 2) {
					int16_t* n = realloc(R.audio, (most + frames * 2) * sizeof(int16_t));
					if (n) R.audio = n, R.audioCap = most + frames * 2;
				}
				if (R.audio && R.audioN + frames * 2 <= R.audioCap) {
					memcpy(R.audio + R.audioN, in + at + 7, frames * 4);
					R.audioN += frames * 2;
					if (R.audioN > most) memmove(R.audio, R.audio + (R.audioN - most), most * sizeof(int16_t)), R.audioN = most;
				}
				R.audioRate = rate;
				pthread_mutex_unlock(&R.lock);
				at += 7 + frames * 4;
				continue;
			}
			if (in[at] != 'F') { /* (out of step: start again) */
				fprintf(stderr, "gba inside dolphin: out of step (0x%02x)\n", in[at]);
				goto out;
			}
			if (have - at < 9) break;
			unsigned w = in[at + 1] | in[at + 2] << 8, h = in[at + 3] | in[at + 4] << 8;
			uint32_t z = in[at + 5] | in[at + 6] << 8 | in[at + 7] << 16 | (uint32_t) in[at + 8] << 24;
			if (w > 256 || h > 256 || z > (1u << 20)) goto out;
			if (have - at < 9 + z) break;
			uLongf raw = (uLongf) w * h * 2;
			if (uncompress((Bytef*) px, &raw, in + at + 9, z) == Z_OK && raw == (uLongf) w * h * 2) {
				/* the picture into the GBA's 240x160, centred (BGR555 out to XBGR8888, as mGBA spreads it) */
				memset(full, 0, GBA_W * GBA_H * sizeof(uint32_t));
				int ox = ((int) GBA_W - (int) w) / 2, oy = ((int) GBA_H - (int) h) / 2;
				for (unsigned y = 0; y < h; ++y) {
					int dy = oy + (int) y;
					if (dy < 0 || dy >= GBA_H) continue;
					for (unsigned x = 0; x < w; ++x) {
						int dx = ox + (int) x;
						if (dx < 0 || dx >= GBA_W) continue;
						uint16_t c = px[y * w + x];
						uint32_t r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
						r = r << 3 | r >> 2, g = g << 3 | g >> 2, b = b << 3 | b >> 2;
						full[dy * GBA_W + dx] = 0xff000000u | b << 16 | g << 8 | r;
					}
				}
				pthread_mutex_lock(&R.lock);
				memcpy(R.frame, full, sizeof(R.frame));
				R.fresh = true;
				pthread_mutex_unlock(&R.lock);
				lastFrame = t;
			}
			at += 9 + z;
		}
		if (at) memmove(in, in + at, have - at), have -= at;
		if (held && t - lastFrame > 5) {
			set_status(tr("No picture from Dolphin for 5 s"));
			break;
		}
	}
out:
	free(in), free(px), free(full);
	close(fd);
	pthread_mutex_lock(&R.lock);
	R.port = 0;
	pthread_mutex_unlock(&R.lock);
}

static void* remote_thread(void* arg) {
	(void) arg;
	for (;;) {
		pthread_mutex_lock(&R.lock);
		bool quit = R.quit || !R.want;
		pthread_mutex_unlock(&R.lock);
		if (quit) break;
		DlinkHost h;
		if (!dlink_peer_ip()[0]) set_status(tr("Pick the Dolphin in Dolphin link first"));
		else if (!dlink_peer_host(&h)) set_status(tr("Looking for Dolphin Duo on the network..."));
		else if (!h.screenPort && !h.eports[0]) set_status(tr("This Dolphin Duo can't show its GBA here: update it"));
		else if (!h.eports[0]) set_status(tr("In Dolphin Duo, set a GameCube port to GBA (Integrated) and start the game"));
		else session(h.ip, h.screenPort ? h.screenPort : REMOTE_DEFAULT_PORT);
		for (int i = 0; i < 20; ++i) { /* (2 s, then again) */
			pthread_mutex_lock(&R.lock);
			bool q = R.quit || !R.want;
			pthread_mutex_unlock(&R.lock);
			if (q) break;
			usleep(100000);
		}
	}
	return NULL;
}

/* in place of the core's frame: the keys out, the newest picture in */
static void remote_frame(Emu* e, uint32_t keys) {
	unsigned was = atomic_exchange(&R.keys, keys & 0x3ff);
	if (was != (keys & 0x3ff) && R.wake[1] >= 0) {
		char c = 1;
		(void) !write(R.wake[1], &c, 1); /* (out now, not at the link's next look) */
	}
	static int16_t out[4096 * 2];
	size_t outN = 0;
	unsigned rate = 0;
	pthread_mutex_lock(&R.lock);
	if (R.fresh) {
		emu_fb_set(e, R.frame);
		R.fresh = false;
	}
	/* the sound that came, into this core's buffer at its rate (nearest sample: a GBA's sound is
	 * 32768 Hz both ends as a rule, so this mostly copies) */
	unsigned want = e->core ? e->core->audioSampleRate(e->core) : 0;
	if (R.audioN && want) {
		rate = R.audioRate ? R.audioRate : 32768;
		size_t inFrames = R.audioN / 2;
		size_t frames = rate == want ? inFrames : (size_t) ((double) inFrames * want / rate);
		if (frames > 4096) frames = 4096;
		for (size_t i = 0; i < frames; ++i) {
			size_t src = rate == want ? i : (size_t) ((double) i * rate / want);
			if (src >= inFrames) src = inFrames - 1;
			out[2 * i] = R.audio[2 * src], out[2 * i + 1] = R.audio[2 * src + 1];
		}
		outN = frames;
		R.audioN = 0;
	}
	pthread_mutex_unlock(&R.lock);
	if (outN && e->core) {
		struct mAudioBuffer* ab = e->core->getAudioBuffer(e->core);
		if (ab) mAudioBufferWrite(ab, out, outN);
	}
	static size_t total, calls;
	total += outN;
	if (++calls % 120 == 0 && getenv("GBADS_DEBUG")) fprintf(stderr, "gba inside dolphin: %zu sound frames in 2 s (rate %u, here %u)\n", total, rate, want), total = 0;
}

void dremote_want(bool on) {
	pthread_mutex_lock(&R.lock);
	R.want = on;
	pthread_mutex_unlock(&R.lock);
}

bool dremote_wanted(void) {
	pthread_mutex_lock(&R.lock);
	bool w = R.want;
	pthread_mutex_unlock(&R.lock);
	return w;
}

void dremote_begin(Emu* e) {
	if (!dremote_wanted() || strcmp(e->gameCode, EMU_NOCART_CODE)) {
		dremote_want(false);
		return;
	}
	memset(R.frame, 0, sizeof(R.frame));
	emu_fb_set(e, R.frame);
	e->frameHook = remote_frame;
	pthread_mutex_lock(&R.lock);
	if (R.wake[0] < 0 && pipe(R.wake) == 0) {
		fcntl(R.wake[0], F_SETFL, O_NONBLOCK);
		fcntl(R.wake[1], F_SETFL, O_NONBLOCK);
	}
	R.audioN = 0;
	R.quit = false;
	R.fresh = false;
	R.status[0] = 0;
	if (!R.running) R.running = pthread_create(&R.thread, NULL, remote_thread, NULL) == 0;
	pthread_mutex_unlock(&R.lock);
#ifdef __ANDROID__
	android_link_wifi(true); /* (the picture comes over Wi-Fi: no power saving) */
#endif
	fprintf(stderr, "gba inside dolphin: started\n");
}

void dremote_end(Emu* e) {
	pthread_mutex_lock(&R.lock);
	bool was = R.running;
	R.quit = true;
	R.want = false;
	R.running = false;
	pthread_mutex_unlock(&R.lock);
	if (was) pthread_join(R.thread, NULL);
	if (e && e->frameHook == remote_frame) e->frameHook = NULL;
#ifdef __ANDROID__
	if (was) android_link_wifi(false);
#endif
}

bool dremote_active(void) {
	pthread_mutex_lock(&R.lock);
	bool a = R.running;
	pthread_mutex_unlock(&R.lock);
	return a;
}

const char* dremote_status(void) {
	static char s[200];
	pthread_mutex_lock(&R.lock);
	snprintf(s, sizeof(s), "%s", R.status);
	pthread_mutex_unlock(&R.lock);
	return s;
}

#endif
