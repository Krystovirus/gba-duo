/* linktest: N GBAs on mGBA's lockstep cable in one process, run the way glink.c runs them
 * (docs/GBA-LINK.md), with no network: for finding out why a game's link fails.
 *
 *   linktest ROM STATE N OUTDIR SCRIPT
 *
 * Every player starts from STATE (an mGBA state, as the harness saves). SCRIPT lines:
 *   P FRAME KEYS     player P (1-N) holds KEYS (A, B+RIGHT, START, -) from its frame FRAME
 *   shot FRAME       each player's picture at that frame of player 1 (OUTDIR/pP-FRAME.ppm)
 *   end FRAME        stop at player 1's frame FRAME
 * GLT_SCHED=last (glink.c's: the last awake player first), rr (in turn), budget (each a
 * frame's cycles in turn, as mGBA Splitscreen does). GLT_LOG=1 prints the cable's warnings. */
#include <mgba/core/core.h>
#include <mgba/core/lockstep.h>
#include <mgba/core/serialize.h>
#include <mgba/core/log.h>
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/io.h>
#include <mgba/internal/gba/sio.h>
#include <mgba/internal/gba/sio/lockstep.h>
#include <mgba-util/vfs.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAXP 4

typedef struct {
	struct mLockstepUser d;
	int id;
	bool asleep;
} User;

static struct mCore* core[MAXP];
static uint32_t* fb[MAXP];
static struct GBASIOLockstepDriver drv[MAXP];
static User user[MAXP];
static struct GBASIOLockstepCoordinator coord;
static uint32_t frame[MAXP];
static int n;
static int warns;

static void u_sleep(struct mLockstepUser* u) { ((User*) u)->asleep = true; }
static void u_wake(struct mLockstepUser* u) { ((User*) u)->asleep = false; }
static int u_id(struct mLockstepUser* u) { return ((User*) u)->id; }

static int logOn;
static void log_cb(struct mLogger* l, int cat, enum mLogLevel level, const char* fmt, va_list args) {
	(void) l;
	if (strcmp(mLogCategoryId(cat), "gba.sio")) return;
	if (level & (mLOG_WARN | mLOG_GAME_ERROR | mLOG_ERROR | mLOG_FATAL)) ++warns;
	if (logOn && (logOn > 1 || (level & (mLOG_WARN | mLOG_GAME_ERROR | mLOG_ERROR | mLOG_FATAL)))) {
		fprintf(stderr, "[P? f%u] ", frame[0]);
		vfprintf(stderr, fmt, args);
		fputc('\n', stderr);
	}
}
static struct mLogger logger = { .log = log_cb };

typedef struct { int p; uint32_t f; uint16_t keys; } KeyAt;
static KeyAt keyAt[4096];
static int nKeys;
static uint32_t shots[256];
static int nShots;
static uint32_t endAt = 600;

static uint16_t parse_keys(const char* s) {
	static const char* names[] = { "A", "B", "SELECT", "START", "RIGHT", "LEFT", "UP", "DOWN", "R", "L" };
	uint16_t k = 0;
	if (!strcmp(s, "-")) return 0;
	char buf[128];
	snprintf(buf, sizeof(buf), "%s", s);
	for (char* t = strtok(buf, "+"); t; t = strtok(NULL, "+"))
		for (int i = 0; i < 10; ++i)
			if (!strcmp(t, names[i])) k |= 1 << i;
	return k;
}

static uint16_t* fileKeys[MAXP]; /* GLT_KEYSn: "frame hexkeys" lines, as glink.c's debug writes them */
static uint32_t fileKeysN[MAXP];
static uint16_t keys_for(int p, uint32_t f) {
	if (fileKeys[p]) return f < fileKeysN[p] ? fileKeys[p][f] : 0;
	uint16_t k = 0;
	uint32_t best = 0;
	bool have = false;
	for (int i = 0; i < nKeys; ++i)
		if (keyAt[i].p == p && keyAt[i].f <= f && (!have || keyAt[i].f >= best)) best = keyAt[i].f, k = keyAt[i].keys, have = true;
	return k;
}

static void shot(const char* dir, int p, uint32_t f) {
	char path[1024];
	snprintf(path, sizeof(path), "%s/p%d-%u.ppm", dir, p + 1, f);
	FILE* o = fopen(path, "wb");
	if (!o) return;
	fprintf(o, "P6 240 160 255\n");
	for (int i = 0; i < 240 * 160; ++i) {
		uint32_t c = fb[p][i];
		uint8_t rgb[3] = { (uint8_t) c, (uint8_t) (c >> 8), (uint8_t) (c >> 16) };
		fwrite(rgb, 1, 3, o);
	}
	fclose(o);
}

static void begin_frame(int p) {
	core[p]->setKeys(core[p], keys_for(p, frame[p]));
	core[p]->rtc.override = RTC_FIXED;
	core[p]->rtc.value = 1798000000000LL + (int64_t) frame[p] * 1000 / 60;
}

int main(int argc, char** argv) {
	if (argc < 6) {
		fprintf(stderr, "linktest ROM STATE N OUTDIR SCRIPT\n");
		return 2;
	}
	const char* rom = argv[1];
	const char* state = argv[2];
	n = atoi(argv[3]);
	const char* out = argv[4];
	if (n < 2 || n > MAXP) return 2;
	logOn = getenv("GLT_LOG") ? atoi(getenv("GLT_LOG")) : 0;
	mLogSetDefaultLogger(&logger);
	FILE* sf = fopen(argv[5], "r");
	char line[256];
	while (sf && fgets(line, sizeof(line), sf)) {
		char a[64], b[64], c[128] = "";
		int got = sscanf(line, "%63s %63s %127s", a, b, c);
		if (got >= 2 && !strcmp(a, "shot")) shots[nShots++] = (uint32_t) atoi(b);
		else if (got >= 2 && !strcmp(a, "end")) endAt = (uint32_t) atoi(b);
		else if (got == 3) keyAt[nKeys++] = (KeyAt) { atoi(a) - 1, (uint32_t) atoi(b), parse_keys(c) };
	}
	if (sf) fclose(sf);
	for (int p = 0; p < n; ++p) {
		char kk[16];
		snprintf(kk, sizeof(kk), "GLT_KEYS%d", p + 1);
		FILE* kf = getenv(kk) ? fopen(getenv(kk), "r") : NULL;
		if (kf) {
			fileKeys[p] = calloc(1 << 20, 2);
			unsigned f, k;
			while (fscanf(kf, "%u %x", &f, &k) == 2)
				if (f < (1u << 20)) fileKeys[p][f] = (uint16_t) k, fileKeysN[p] = f + 1 > fileKeysN[p] ? f + 1 : fileKeysN[p];
			fclose(kf);
		}
	}
	for (int p = 0; p < n; ++p) {
		core[p] = mCoreFind(rom);
		core[p]->init(core[p]);
		mCoreInitConfig(core[p], NULL);
		fb[p] = calloc(240 * 160, 4);
		core[p]->setVideoBuffer(core[p], (mColor*) fb[p], 240);
		mCoreLoadFile(core[p], rom);
		core[p]->reset(core[p]);
		char key[16];
		snprintf(key, sizeof(key), "GLT_STATE%d", p + 1); /* (a state of its own for that player) */
		const char* own = getenv(key);
		struct VFile* vf = VFileOpen(own ? own : state, O_RDONLY);
		if (!vf || !mCoreLoadStateNamed(core[p], vf, SAVESTATE_SAVEDATA | SAVESTATE_RTC)) {
			fprintf(stderr, "can't load %s\n", state);
			return 1;
		}
		vf->close(vf);
	}
	GBASIOLockstepCoordinatorInit(&coord);
	for (int p = 0; p < n; ++p) {
		struct GBA* g = core[p]->board;
		user[p] = (User) { .d = { .sleep = u_sleep, .wake = u_wake, .requestedId = u_id }, .id = p };
		GBASIOLockstepDriverCreate(&drv[p], &user[p].d);
		drv[p].coordinator = &coord;
		enum GBASIOMode m = g->sio.mode;
		if (p) g->sio.mode = (enum GBASIOMode) -1;
		GBASIOSetDriver(&g->sio, &drv[p].d);
		if (p) {
			g->sio.mode = m;
			drv[p].d.setMode(&drv[p].d, m);
		}
	}
	for (int p = 0; p < n; ++p) begin_frame(p);
	const char* sched = getenv("GLT_SCHED") ? getenv("GLT_SCHED") : "last";
	int rr = 0;
	int32_t budget[MAXP];
	for (int p = 0; p < n; ++p) budget[p] = 280896;
	int si = 0;
	unsigned long steps = 0;
	while (frame[0] < endAt) {
		int p = -1;
		if (!strcmp(sched, "rr")) {
			for (int k = 1; k <= n && p < 0; ++k)
				if (!user[(rr + k) % n].asleep) p = (rr + k) % n;
			if (p >= 0) rr = p;
		} else if (!strcmp(sched, "budget")) {
			/* each awake player with budget left, in turn; all spent (or asleep): new budgets */
			for (int k = 0; k < n && p < 0; ++k) {
				int q = (rr + k) % n;
				if (!user[q].asleep && budget[q] > 0) p = q;
			}
			if (p < 0) {
				bool any = false;
				for (int q = 0; q < n; ++q) budget[q] += 280896, any |= !user[q].asleep;
				if (!any) p = -1;
				else continue;
			}
		} else {
			for (int q = n - 1; q >= 1 && p < 0; --q)
				if (!user[q].asleep) p = q;
			if (p < 0 && !user[0].asleep) p = 0;
		}
		if (p < 0) {
			fprintf(stderr, "deadlock at frame %u\n", frame[0]);
			return 1;
		}
		int32_t t0 = mTimingCurrentTime(core[p]->timing);
		uint32_t f0 = core[p]->frameCounter(core[p]);
		core[p]->runLoop(core[p]);
		++steps;
		budget[p] -= mTimingCurrentTime(core[p]->timing) - t0;
		if (!strcmp(sched, "budget")) rr = (p + 1) % n;
		if (core[p]->frameCounter(core[p]) != f0) {
			++frame[p];
			if (getenv("GLT_DUMP") && frame[p] % 120 == 0) { /* (as glink.c's debug: <out>/P<n>-<frame>.ram) */
				char path[1024];
				snprintf(path, sizeof(path), "%s/P%d-%u.ram", out, p + 1, frame[p]);
				FILE* df = fopen(path, "wb");
				struct GBA* g = core[p]->board;
				if (df) fwrite(g->memory.wram, 1, GBA_SIZE_EWRAM, df), fwrite(g->memory.iwram, 1, GBA_SIZE_IWRAM, df), fclose(df);
			}
			for (int s = si; s < nShots; ++s)
				if (p == 0 && shots[s] == frame[0])
					for (int q = 0; q < n; ++q) shot(out, q, frame[0]);
			begin_frame(p);
			struct mAudioBuffer* ab = core[p]->getAudioBuffer(core[p]);
			if (ab) mAudioBufferClear(ab);
		}
	}
	printf("frames:");
	for (int p = 0; p < n; ++p) printf(" %u", frame[p]);
	printf("; steps %lu; sio warnings %d\n", steps, warns);
	return 0;
}
