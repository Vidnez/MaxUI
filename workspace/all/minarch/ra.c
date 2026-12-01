#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <errno.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <spawn.h>
#include <ctype.h>
#include <dirent.h>

#include <strings.h>

#include "defines.h"
#ifdef RA_STANDALONE
#define LOG_info(...) fprintf(stderr, __VA_ARGS__)
#else
#include "api.h"
#endif
#include "ra.h"
#include "ra_chd.h"

#include "rc_client.h"
#include "rc_hash.h"
#include "rc_consoles.h"
#include "rc_libretro.h"
#include "rc_api_runtime.h"
#include "rc_api_user.h"

#define RA_DIR        SHARED_USERDATA_PATH "/ra"
#define RA_CFG_PATH   RA_DIR "/ra.cfg"
#define RA_CACHE_DIR  RA_DIR "/cache"
#define RA_BADGE_DIR  RA_DIR "/badges"
#define RA_LEDGER     RA_DIR "/pending.txt"
#define RA_UNLOCKED   RA_DIR "/unlocked.txt"
#define RA_TMP_BODY   "/tmp/ra_body.tmp"
#define RA_TMP_POST   "/tmp/ra_post.tmp"
#define RA_GAMES_DIR  RA_DIR "/games"
#define RA_LISTS_DIR  RA_DIR "/lists"
#define RA_MAX_LISTS  100
#define RA_MAX_GAMES  100
#define RA_MAX_LEDGER 512
#define RA_MAX_UNLOCKED 4096
#define RA_OFFLINE_RETRY_SEC 60
#define RA_SMART_FLAG SHARED_USERDATA_PATH "/smart_wifi"
#define RA_SMART_BIN  SYSTEM_PATH "/bin/smartwifi.sh"

extern char** environ;

typedef struct RA_Req {
	char* url;
	char* post;
	char* ctype;
	rc_client_server_callback_t cb;
	void* cbdata;
	char* body;
	int status;
	char* dlpath;
	int fake;
	int urgent;
	struct RA_Req* next;
} RA_Req;

typedef struct LedgerEntry {
	uint32_t ach;
	uint32_t when;
	char hash[40];
} LedgerEntry;

static struct {
	int enabled;
	int active;
	char user[64];
	char token[128];
	rc_client_t* client;
	RA_Core core;
	struct retro_memory_map mmap;
	int has_mmap;
	rc_libretro_memory_regions_t regions;
	int regions_ready;
	uint32_t console;
	int game_loaded;
	char title[128];
	int toast_wait;
	uint32_t toast_deadline;
	char toast_text[128];
	char toast_suffix[48];
	char toast_icon[200];
	int toast_kind;
	pthread_t thread;
	int thread_started;
	pthread_t dthread;
	int dthread_started;
	pthread_cond_t cv2;
	int encore;
	int load_state;
	unsigned ach_total;
	int dbusy;
	pthread_mutex_t mx;
	pthread_cond_t cv;
	RA_Req* queue;
	RA_Req* queue_tail;
	RA_Req* done;
	RA_Req* done_tail;
	RA_Req* dlq;
	RA_Req* dlq_tail;
	RA_Req* dlq_low;
	time_t dl_hold_until;
	RA_Req* dlq_low_tail;
	int busy;
	int stop;
	time_t offline_until;
	int headless;           // modo --ra-fetch: sin memoria del core ni frames
	char list_path[320];    // lista de logros del juego actual (la lee MinUI)
	char rom_path[320];     // ruta de la rom de esa lista (MinUI la usa para sincronizar)
	time_t last_sync;
	pthread_mutex_t ledger_mx;
	int smart;              // Smart Wi-Fi: el Wi-Fi se enciende solo cuando RA lo necesita
	int lease;              // este proceso tiene reservado el Wi-Fi
	time_t last_act;        // ultima actividad de red (para soltar el Wi-Fi al quedar ocioso)
	pthread_mutex_t smart_mx;
} ra;

static void ra_mkdirs(void) {
	mkdir(RA_DIR, 0755);
	mkdir(RA_CACHE_DIR, 0755);
	mkdir(RA_BADGE_DIR, 0755);
	mkdir(RA_GAMES_DIR, 0755);
	mkdir(RA_LISTS_DIR, 0755);
}

#define RA_WARNING_ID 101000000u

static int ra_isWarning(uint32_t id, const char* title) {
	if (id >= RA_WARNING_ID) return 1;
	return title && strncmp(title, "Warning:", 8) == 0;
}

static void ra_notice(const char* fmt, ...) {
	char buf[96];
	va_list ap;
	if (!ra.core.notice) return;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	ra.core.notice(buf);
}

static void ra_readCfg(void) {
	FILE* f = fopen(RA_CFG_PATH, "r");
	char line[256];
	ra.enabled = 0;
	ra.encore = 0;
	ra.user[0] = 0;
	ra.token[0] = 0;
	if (!f) return;
	while (fgets(line, sizeof(line), f)) {
		char* nl = strpbrk(line, "\r\n");
		char* eq;
		if (nl) *nl = 0;
		eq = strchr(line, '=');
		if (!eq) continue;
		*eq++ = 0;
		if (!strcmp(line, "enabled")) ra.enabled = atoi(eq);
		else if (!strcmp(line, "user")) snprintf(ra.user, sizeof(ra.user), "%s", eq);
		else if (!strcmp(line, "token")) snprintf(ra.token, sizeof(ra.token), "%s", eq);
		else if (!strcmp(line, "encore")) ra.encore = atoi(eq);
	}
	fclose(f);
}

static int ra_param(const char* data, const char* key, char* out, size_t outsz) {
	size_t kl = strlen(key);
	const char* p = data;
	out[0] = 0;
	if (!data) return 0;
	while (*p) {
		if ((p == data || p[-1] == '&' || p[-1] == '?') && !strncmp(p, key, kl) && p[kl] == '=') {
			const char* v = p + kl + 1;
			size_t n = strcspn(v, "&");
			if (n >= outsz) n = outsz - 1;
			memcpy(out, v, n);
			out[n] = 0;
			return 1;
		}
		p++;
	}
	return 0;
}

static void ra_cachePath(const char* name, const char* id, char* out, size_t outsz) {
	char clean[96];
	size_t i, n = 0;
	for (i = 0; id[i] && n < sizeof(clean) - 1; i++) {
		char c = id[i];
		clean[n++] = (isalnum((unsigned char)c) || c == '-' || c == '_') ? c : '_';
	}
	clean[n] = 0;
	snprintf(out, outsz, RA_CACHE_DIR "/%s_%s.json", name, clean);
}

static char* ra_readFile(const char* path, size_t* len) {
	FILE* f = fopen(path, "rb");
	char* buf;
	long sz;
	if (!f) return NULL;
	fseek(f, 0, SEEK_END);
	sz = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (sz < 0) { fclose(f); return NULL; }
	buf = malloc((size_t)sz + 1);
	if (!buf) { fclose(f); return NULL; }
	if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) { free(buf); fclose(f); return NULL; }
	buf[sz] = 0;
	fclose(f);
	if (len) *len = (size_t)sz;
	return buf;
}

static void ra_writeFile(const char* path, const char* data, size_t len) {
	char tmp[320];
	FILE* f;
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	f = fopen(tmp, "wb");
	if (!f) return;
	fwrite(data, 1, len, f);
	fflush(f);
	fsync(fileno(f));
	fclose(f);
	rename(tmp, path);
}

static int ledger_loadFrom(const char* path, LedgerEntry* out, int max) {
	FILE* f = fopen(path, "r");
	int n = 0;
	char line[160];
	if (!f) return 0;
	while (n < max && fgets(line, sizeof(line), f)) {
		unsigned a, w;
		char h[40] = "";
		if (sscanf(line, "%u %u %39s", &a, &w, h) >= 2) {
			out[n].ach = a;
			out[n].when = w;
			snprintf(out[n].hash, sizeof(out[n].hash), "%s", h);
			n++;
		}
	}
	fclose(f);
	return n;
}

static int ledger_load(LedgerEntry* out, int max) { return ledger_loadFrom(RA_LEDGER, out, max); }

static void ledger_save(const LedgerEntry* e, int n) {
	char* buf;
	size_t pos = 0;
	int i;
	if (n == 0) { unlink(RA_LEDGER); return; }
	buf = malloc((size_t)n * 64 + 16);
	if (!buf) return;
	for (i = 0; i < n; i++)
		pos += (size_t)sprintf(buf + pos, "%u %u %s\n", e[i].ach, e[i].when, e[i].hash[0] ? e[i].hash : "-");
	ra_writeFile(RA_LEDGER, buf, pos);
	free(buf);
}

static void ra_profileSchedule(void);
static int ra_unlockSeq = 0; // achievements unlocked in this run (the profile of the Home changes with each)

static void ledger_add(uint32_t ach, const char* hash) {
	LedgerEntry e[RA_MAX_LEDGER];
	int n, i;
	pthread_mutex_lock(&ra.ledger_mx);
	n = ledger_load(e, RA_MAX_LEDGER);
	for (i = 0; i < n; i++) {
		if (e[i].ach == ach && !strcmp(e[i].hash, hash[0] ? hash : "-")) break;
	}
	if (i == n && n < RA_MAX_LEDGER) {
		ra_unlockSeq++;
		e[n].ach = ach;
		e[n].when = (uint32_t)time(NULL);
		snprintf(e[n].hash, sizeof(e[n].hash), "%s", hash[0] ? hash : "-");
		n++;
		ledger_save(e, n);
	}
	pthread_mutex_unlock(&ra.ledger_mx);
}

// Permanent record of achievements already confirmed by the server. The cached startsession
// response does not contain them, so they are injected again every time a game is loaded.
static void unlocked_add(uint32_t ach, uint32_t when, const char* hash) {
	FILE* f = fopen(RA_UNLOCKED, "r");
	char line[160];
	const char* h = hash[0] ? hash : "-";
	if (f) {
		while (fgets(line, sizeof(line), f)) {
			unsigned a, w;
			char hh[40] = "";
			if (sscanf(line, "%u %u %39s", &a, &w, hh) >= 2 && a == ach && !strcmp(hh, h)) { fclose(f); return; }
		}
		fclose(f);
	}
	f = fopen(RA_UNLOCKED, "a");
	if (!f) return;
	fprintf(f, "%u %u %s\n", ach, when, h);
	fflush(f);
	fsync(fileno(f));
	fclose(f);
}

static void ledger_remove(uint32_t ach, const char* hash) {
	LedgerEntry e[RA_MAX_LEDGER];
	int n, i, j = 0, found = 0;
	pthread_mutex_lock(&ra.ledger_mx);
	n = ledger_load(e, RA_MAX_LEDGER);
	for (i = 0; i < n; i++) {
		if (e[i].ach == ach && !strcmp(e[i].hash, hash[0] ? hash : "-")) { unlocked_add(ach, e[i].when, hash); found = 1; continue; }
		e[j++] = e[i];
	}
	if (!found) unlocked_add(ach, (uint32_t)time(NULL), hash);
	if (j != n) ledger_save(e, j);
	pthread_mutex_unlock(&ra.ledger_mx);
	ra_profileSchedule(); // the server has the unlock: the profile of the Home is asked for until it shows it
}

static int ra_linkUp(void) {
	char buf[32] = "";
	FILE* f = fopen("/sys/class/net/wlan0/operstate", "r");
	if (!f) return 1;
	if (fgets(buf, sizeof(buf), f)) {}
	fclose(f);
	return strncmp(buf, "up", 2) == 0 || strncmp(buf, "unknown", 7) == 0;
}

static pid_t ra_spawn(char* const* argv, int out_fd) {
	posix_spawn_file_actions_t fa;
	pid_t pid = -1;
	int rc;
	posix_spawn_file_actions_init(&fa);
	if (out_fd >= 0) posix_spawn_file_actions_adddup2(&fa, out_fd, 1);
	else posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
	posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
	rc = posix_spawnp(&pid, argv[0], &fa, NULL, argv, environ);
	posix_spawn_file_actions_destroy(&fa);
	return rc == 0 ? pid : -1;
}

// ---- Profile of the RA Home: refreshed during the game with connections that are already made ----
// raprofile.elf downloads the profile (and sends a startsession that was left pending). It leaves "ok" in its status file.
// The site takes a while to show a new unlock (or a new "last game") in the profile, so after each trigger the profile is
// asked for every RA_PROFILE_STEP_S seconds until it shows the change, up to RA_PROFILE_MAX_S. The Wi-Fi (Smart Wi-Fi)
// stays on meanwhile. How long each one took is written to the log.
#define RA_PROFILE_BIN SYSTEM_PATH "/bin/raprofile.elf"
#define RA_PROFILE_STATUS "/tmp/raprofile.status"
#define RA_PROFILE_FILE RA_DIR "/home/profile.txt"
#define RA_PROFILE_FIRST_UNLOCK_S 15 // first look after an unlock
#define RA_PROFILE_FIRST_GAME_S 10   // first look after a new game was opened
#define RA_PROFILE_STEP_S 15         // then every
#define RA_PROFILE_MAX_S 180         // gives up this long after the last trigger
static volatile time_t ra_profDue = 0;  // when the next look is due (0 = none scheduled)
static time_t ra_profDeadline = 0, ra_profStart = 0;
static int ra_profWantUnlock = 0;       // an unlock the profile does not show yet
static int ra_profWantGame = 0;         // the profile does not show the game as the last one yet
static uint32_t ra_profGameId = 0;
static char ra_profBase[200] = "";      // profile (signature) before the unlocks it is waiting for
static pid_t ra_profPid = 0;
static pthread_mutex_t ra_profMx = PTHREAD_MUTEX_INITIALIZER;

static int ra_profStatusOk(void) {
	char b[16] = "";
	FILE* f = fopen(RA_PROFILE_STATUS, "r");
	if (f) { if (!fgets(b, sizeof(b), f)) b[0] = '\0'; fclose(f); }
	return !strncmp(b, "ok", 2);
}

// signature of what the Home shows (points, progress, last game); lg = id of the last game. 0 if there is no profile
static int ra_profSig(char* out, size_t n, uint32_t* lg) {
	static const char* keys[] = { "points=", "truepoints=", "softpoints=", "beaten=", "mastered=", "completed=", "lg_id=", "lg_pct=", "lg_award=", NULL };
	char line[200];
	size_t o = 0;
	int k;
	FILE* f = fopen(RA_PROFILE_FILE, "r");
	out[0] = '\0';
	if (lg) *lg = 0;
	if (!f) return 0;
	while (fgets(line, sizeof(line), f)) {
		char* nl = strpbrk(line, "\r\n");
		if (nl) *nl = 0;
		for (k = 0; keys[k]; k++) {
			if (!strncmp(line, keys[k], strlen(keys[k]))) {
				if (!strncmp(line, "lg_id=", 6) && lg) *lg = (uint32_t)strtoul(line + 6, NULL, 10);
				o += (size_t)snprintf(out + o, n - o, "%s|", line);
				if (o >= n) o = n - 1;
				break;
			}
		}
	}
	fclose(f);
	return 1;
}

static uint32_t ra_profCurrentGame(void) {
	const rc_client_game_t* g = ra.client ? rc_client_get_game_info(ra.client) : NULL;
	return g ? (uint32_t)g->id : 0;
}

static void ra_profLaunchLocked(void) {
	char* argv[3];
	if (access(RA_PROFILE_BIN, X_OK) != 0) return;
	argv[0] = RA_PROFILE_BIN; argv[1] = RA_DIR; argv[2] = NULL;
	unlink(RA_PROFILE_STATUS);
	ra_profPid = ra_spawn(argv, -1);
	if (ra_profPid < 0) ra_profPid = 0;
	else LOG_info("RA: profile refresh started\n");
}

static void ra_profClearLocked(void) {
	ra_profWantUnlock = ra_profWantGame = 0;
	ra_profDue = 0;
	ra_profStart = 0;
}

// a refresh has just ended: does the profile show what we were waiting for?
static void ra_profEvaluateLocked(void) {
	char sig[200];
	uint32_t lg = 0;
	time_t now = time(NULL);
	int ok = ra_profStatusOk();
	int have = ok && ra_profSig(sig, sizeof(sig), &lg);
	int game_ok = have && (!ra_profGameId || lg == ra_profGameId);
	int unlock_ok = have && (!ra_profWantUnlock || strcmp(sig, ra_profBase) != 0);
	LOG_info("RA: profile refresh ended, status %s, game %s, unlock %s, %ld s since the trigger\n", ok ? "ok" : "NOT ok",
		game_ok ? "shown" : "not shown", unlock_ok ? "shown" : "not shown", (long)(now - ra_profStart));
	if (have && game_ok && unlock_ok) {
		LOG_info("RA: profile up to date, it took %ld s\n", (long)(now - ra_profStart));
		ra_profClearLocked();
	} else if (now < ra_profDeadline) {
		ra_profDue = now + RA_PROFILE_STEP_S;
	} else {
		LOG_info("RA: profile still not updated after %d s, giving up\n", RA_PROFILE_MAX_S);
		ra_profClearLocked(); // nothing else would be gained at the Home: the site does not have it
	}
}

static void ra_profPollLocked(void) {
	int st;
	pid_t r;
	if (ra_profPid <= 0) return;
	r = waitpid(ra_profPid, &st, WNOHANG);
	if (r == 0) return; // still running
	ra_profPid = 0;
	ra_profEvaluateLocked();
}

// launches the look when its time has come (called from the worker, about twice a second)
static void ra_profPoll(void) {
	pthread_mutex_lock(&ra_profMx);
	ra_profPollLocked();
	if (ra_profPid <= 0 && ra_profDue && time(NULL) >= ra_profDue) {
		ra_profDue = 0;
		ra_profLaunchLocked();
		if (ra_profPid <= 0) ra_profClearLocked(); // cannot run
	}
	pthread_mutex_unlock(&ra_profMx);
}

// kind 1: an unlock the server has just confirmed; kind 2: a game was just opened (and it is not the profile's last game)
static void ra_profTrigger(int kind) {
	time_t now = time(NULL);
	pthread_mutex_lock(&ra_profMx);
	if (kind == 1) {
		if (!ra_profWantUnlock) ra_profSig(ra_profBase, sizeof(ra_profBase), NULL); // keeps the oldest one while waiting
		ra_profWantUnlock = 1;
		ra_profDue = now + RA_PROFILE_FIRST_UNLOCK_S; // each unlock pushes it back
	} else {
		ra_profWantGame = 1;
		if (!ra_profDue) ra_profDue = now + RA_PROFILE_FIRST_GAME_S;
	}
	ra_profGameId = ra_profCurrentGame();
	if (!ra_profStart) ra_profStart = now;
	ra_profDeadline = now + RA_PROFILE_MAX_S;
	LOG_info("RA: profile refresh scheduled (%s), first look in %ld s\n", kind == 1 ? "unlock" : "new game", (long)(ra_profDue - now));
	pthread_mutex_unlock(&ra_profMx);
}

static void ra_profileSchedule(void) { ra_profTrigger(1); }

static int ra_netEnsure(void);
// Smart Wi-Fi: a game loaded from the cache has no connection; this brings the Wi-Fi up in the background (the game does not wait)
static void* ra_profWifiThread(void* arg) {
	(void)arg;
	ra_netEnsure();
	return NULL;
}

// a game was opened. If it is not the game played last time, the profile of the Home is refreshed (and RetroAchievements is told
// about the new game: raprofile sends the session that was left pending). With Wi-Fi always on it uses the connection of the
// load; with Smart Wi-Fi the game starts from the cache as always and the Wi-Fi is brought up in the background for this
static void ra_profileGameOpened(uint32_t id) {
	char prev[32] = "";
	uint32_t last = 0, lg = 0;
	char sig[200];
	FILE* f;
	if (!id) return;
	f = fopen(RA_DIR "/lastgame.txt", "r");
	if (f) { if (fgets(prev, sizeof(prev), f)) last = (uint32_t)strtoul(prev, NULL, 10); fclose(f); }
	if (!last) { ra_profSig(sig, sizeof(sig), &lg); last = lg; } // no record yet: what the profile shows
	f = fopen(RA_DIR "/lastgame.txt", "w");
	if (f) { fprintf(f, "%u\n", (unsigned)id); fclose(f); }
	if (last == id) return; // the same game as last time: nothing to update
	LOG_info("RA: another game than last time (%u -> %u)\n", (unsigned)last, (unsigned)id);
	ra_profTrigger(2);
	if (ra.smart && !ra.lease) {
		pthread_t th;
		if (pthread_create(&th, NULL, ra_profWifiThread, NULL) == 0) pthread_detach(th);
	}
}

// 1 if the Home still has to refresh the profile after this game
static int ra_profNeeded(void) {
	LedgerEntry e[RA_MAX_LEDGER];
	int n, pending;
	ra_profPoll();
	n = ledger_load(e, RA_MAX_LEDGER);
	pending = ra_profWantUnlock || ra_profWantGame || ra_profDue != 0;
	LOG_info("RA: profile needed at exit? pending=%d ledger=%d\n", pending, n);
	return pending || n > 0; // a refresh that was still waiting, or unlocks not yet sent
}

// ---- Smart Wi-Fi: reserva/libera el Wi-Fi con smartwifi.sh ----
static int ra_smartCall(const char* verb, const char* secs) {
	char pidstr[16];
	char* argv[8];
	int a = 0, st = 0;
	pid_t pid;
	snprintf(pidstr, sizeof(pidstr), "%d", (int)getpid());
	argv[a++] = "sh"; argv[a++] = RA_SMART_BIN; argv[a++] = (char*)verb; argv[a++] = "ra"; argv[a++] = pidstr;
	if (secs) argv[a++] = (char*)secs;
	argv[a] = NULL;
	pid = ra_spawn(argv, -1);
	if (pid < 0) return -1;
	waitpid(pid, &st, 0);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

// asegura que haya red; en Smart Wi-Fi enciende el Wi-Fi si hace falta (espera hasta ~20 s)
static int ra_netEnsure(void) {
	int ok;
	if (!ra.smart) return ra_linkUp();
	pthread_mutex_lock(&ra.smart_mx);
	if (!ra.lease) {
		int rc = ra_smartCall("up", "20");
		LOG_info("RA: smart wifi up -> %d\n", rc);
		if (rc == 0) ra.lease = 1;
		else ra_smartCall("down", NULL);
	}
	ok = ra.lease;
	ra.last_act = time(NULL);
	pthread_mutex_unlock(&ra.smart_mx);
	return ok;
}

static void ra_netRelease(void) {
	if (!ra.smart) return;
	pthread_mutex_lock(&ra.smart_mx);
	if (ra.lease) {
		ra.lease = 0;
		ra_smartCall("down", NULL);
		LOG_info("RA: smart wifi released\n");
	}
	pthread_mutex_unlock(&ra.smart_mx);
}

static int ra_curl_timeout = 15;

static int ra_curl(const char* url, const char* post, const char* ctype, char** body, int* status) {
	pid_t pid;
	int pfd[2];
	char code[16] = "";
	char ct[160];
	char tmo[16];
	char* argv[24];
	int a = 0;
	int st = 0, n, total = 0;
	*body = NULL;
	*status = 0;
	unlink(RA_TMP_BODY);
	if (post) {
		FILE* f = fopen(RA_TMP_POST, "wb");
		if (!f) return -1;
		fwrite(post, 1, strlen(post), f);
		fclose(f);
	}
	if (pipe(pfd) != 0) return -1;
	fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
	fcntl(pfd[1], F_SETFD, FD_CLOEXEC);

	// prioridad baja: el juego que arranca no debe sentir las consultas
	argv[a++] = "nice"; argv[a++] = "-n"; argv[a++] = "10";
	argv[a++] = "curl";
	argv[a++] = "-s";
	argv[a++] = "--connect-timeout";
	argv[a++] = "4";
	argv[a++] = "--max-time";
	snprintf(tmo, sizeof(tmo), "%d", ra_curl_timeout);
	argv[a++] = tmo;
	argv[a++] = "-A";
	argv[a++] = "MinUI-RGB30/1.0 rcheevos/11.6.0";
	argv[a++] = "-o";
	argv[a++] = RA_TMP_BODY;
	argv[a++] = "-w";
	argv[a++] = "%{http_code}";
	if (post) {
		snprintf(ct, sizeof(ct), "Content-Type: %s", ctype ? ctype : "application/x-www-form-urlencoded");
		argv[a++] = "-H";
		argv[a++] = ct;
		argv[a++] = "--data-binary";
		argv[a++] = "@" RA_TMP_POST;
	}
	argv[a++] = (char*)url;
	argv[a] = NULL;

	pid = ra_spawn(argv, pfd[1]);
	if (pid < 0) pid = ra_spawn(argv + 3, pfd[1]); // sin nice
	close(pfd[1]);
	if (pid < 0) { close(pfd[0]); if (post) unlink(RA_TMP_POST); return -1; }
	while (total < (int)sizeof(code) - 1 && (n = (int)read(pfd[0], code + total, sizeof(code) - 1 - total)) > 0) total += n;
	code[total] = 0;
	close(pfd[0]);
	waitpid(pid, &st, 0);
	if (post) unlink(RA_TMP_POST);
	if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
		LOG_info("RA: curl failed (%d)\n", WIFEXITED(st) ? WEXITSTATUS(st) : -1);
		return -1;
	}
	*status = atoi(code);
	*body = ra_readFile(RA_TMP_BODY, NULL);
	unlink(RA_TMP_BODY);
	if (!*body) *body = strdup("");
	return 0;
}

static int ra_succeeded(const char* body) {
	const char* p = body ? strstr(body, "\"Success\"") : NULL;
	if (!p) return 0;
	p = strchr(p, ':');
	if (!p) return 0;
	p++;
	while (*p == ' ') p++;
	return strncmp(p, "true", 4) == 0;
}

static char* ra_injectUnlocks(const char* base, const char* hash) {
	LedgerEntry* e;
	char* out;
	char* ins;
	char* list;
	size_t cap;
	int n, n2, i, count = 0;
	size_t lp = 0;

	e = malloc(sizeof(LedgerEntry) * (RA_MAX_LEDGER + RA_MAX_UNLOCKED));
	list = malloc((size_t)(RA_MAX_LEDGER + RA_MAX_UNLOCKED) * 48);
	if (!e || !list) { free(e); free(list); return NULL; }
	pthread_mutex_lock(&ra.ledger_mx);
	n = ledger_load(e, RA_MAX_LEDGER);
	n2 = ledger_loadFrom(RA_UNLOCKED, e + n, RA_MAX_UNLOCKED);
	pthread_mutex_unlock(&ra.ledger_mx);
	n += n2;
	for (i = 0; i < n; i++) {
		int k, dup = 0;
		char pat[32];
		const char* q;
		if (hash[0] && strcmp(e[i].hash, hash) != 0) continue;
		for (k = 0; k < i; k++) if (e[k].ach == e[i].ach && !strcmp(e[k].hash, e[i].hash)) { dup = 1; break; }
		if (dup) continue;
		snprintf(pat, sizeof(pat), "\"ID\":%u", e[i].ach);
		q = base ? strstr(base, pat) : NULL;
		if (q && !isdigit((unsigned char)q[strlen(pat)])) continue;
		lp += (size_t)sprintf(list + lp, "%s{\"ID\":%u,\"When\":%u}", count ? "," : "", e[i].ach, e[i].when);
		count++;
	}
	free(e);
	list[lp] = 0;
	cap = (base ? strlen(base) : 0) + lp + 128;
	out = malloc(cap);
	if (!out) { free(list); return NULL; }

	if (!base || !*base) {
		snprintf(out, cap, "{\"Success\":true,\"Unlocks\":[%s],\"HardcoreUnlocks\":[],\"ServerNow\":%u}", list, (unsigned)time(NULL));
		free(list);
		return out;
	}
	if (!count) { strcpy(out, base); free(list); return out; }

	ins = strstr(base, "\"Unlocks\"");
	if (ins) ins = strchr(ins, '[');
	if (!ins) {
		const char* brace = strrchr(base, '}');
		size_t head = brace ? (size_t)(brace - base) : strlen(base);
		memcpy(out, base, head);
		sprintf(out + head, ",\"Unlocks\":[%s]}", list);
		free(list);
		return out;
	}
	ins++;
	{
		size_t head = (size_t)(ins - base);
		const char* q = ins;
		int empty;
		while (*q == ' ' || *q == '\n' || *q == '\r' || *q == '\t') q++;
		empty = (*q == ']');
		memcpy(out, base, head);
		sprintf(out + head, "%s%s%s", list, empty ? "" : ",", ins);
	}
	free(list);
	return out;
}

static char* ra_synthetic(const char* name, const char* post, const char* url) {
	char key[96], path[320];
	char hash[48];
	char* body;
	const char* src = post ? post : url;

	if (!strcmp(name, "ping"))
		return strdup("{\"Success\":true}");

	if (!strcmp(name, "awardachievement")) {
		char a[24];
		char out[160];
		ra_param(src, "a", a, sizeof(a));
		snprintf(out, sizeof(out), "{\"Success\":true,\"Score\":0,\"SoftcoreScore\":0,\"AchievementID\":%s,\"AchievementsRemaining\":1}", a[0] ? a : "0");
		return strdup(out);
	}

	if (!strcmp(name, "startsession")) {
		char g[24];
		char* base;
		ra_param(src, "g", g, sizeof(g));
		ra_param(src, "m", hash, sizeof(hash));
		ra_cachePath("startsession", g, path, sizeof(path));
		base = ra_readFile(path, NULL);
		body = ra_injectUnlocks(base, hash);
		free(base);
		return body;
	}

	if (!strcmp(name, "gameid")) ra_param(src, "m", key, sizeof(key));
	else if (!strcmp(name, "patch")) ra_param(src, "g", key, sizeof(key));
	else if (!strcmp(name, "login2")) ra_param(src, "u", key, sizeof(key));
	else key[0] = 0;
	if (key[0]) {
		ra_cachePath(name, key, path, sizeof(path));
		body = ra_readFile(path, NULL);
		if (body) return body;
	}
	return NULL;
}

// Smart Wi-Fi: 1 si la peticion se puede responder solo con lo guardado, sin encender el Wi-Fi
static int ra_cachedOnly(const char* name, const char* post, const char* url) {
	char key[96], path[320];
	const char* src = post ? post : url;
	struct stat sb;
	if (!strcmp(name, "ping")) return 1;
	if (!strcmp(name, "gameid")) ra_param(src, "m", key, sizeof(key));
	else if (!strcmp(name, "patch") || !strcmp(name, "startsession")) ra_param(src, "g", key, sizeof(key));
	else if (!strcmp(name, "login2")) ra_param(src, "u", key, sizeof(key));
	else return 0;
	if (!key[0]) return 0;
	ra_cachePath(!strcmp(name, "startsession") ? "patch" : name, key, path, sizeof(path));
	return stat(path, &sb) == 0 && sb.st_size > 0;
}

// startsession pendiente: se guarda al cargar un juego sin Wi-Fi y se envia en la proxima conexion (RA o raprofile)
#define RA_PENDING_SESSION RA_DIR "/pending_session.txt"
static void ra_pendingSave(const char* url, const char* post) {
	FILE* f;
	if (!post || !*post) return;
	f = fopen(RA_PENDING_SESSION, "w");
	if (!f) return;
	fprintf(f, "%s\n%s\n", url ? url : "", post);
	fclose(f);
}

static void ra_cacheStore(const char* name, const char* post, const char* url, const char* body) {
	char key[96], path[320];
	const char* src = post ? post : url;
	if (!ra_succeeded(body) && strcmp(name, "gameid") != 0) return;
	if (!strcmp(name, "gameid")) ra_param(src, "m", key, sizeof(key));
	else if (!strcmp(name, "patch") || !strcmp(name, "startsession")) ra_param(src, "g", key, sizeof(key));
	else if (!strcmp(name, "login2")) ra_param(src, "u", key, sizeof(key));
	else return;
	if (!key[0]) return;
	ra_cachePath(name, key, path, sizeof(path));
	ra_writeFile(path, body, strlen(body));
}

static void ra_deliver(RA_Req* r, char* body, int status) {
	r->body = body;
	r->status = status;
	r->next = NULL;
	pthread_mutex_lock(&ra.mx);
	if (ra.done_tail) ra.done_tail->next = r; else ra.done = r;
	ra.done_tail = r;
	pthread_mutex_unlock(&ra.mx);
}

static void ra_syncLedger(void) {
	LedgerEntry e[RA_MAX_LEDGER];
	int n, i;
	time_t now = time(NULL);
	if (!ra.client) return;
	if (now - ra.last_sync < 30) return;
	ra.last_sync = now;
	pthread_mutex_lock(&ra.ledger_mx);
	n = ledger_load(e, RA_MAX_LEDGER);
	pthread_mutex_unlock(&ra.ledger_mx);
	for (i = 0; i < n && !ra.stop; i++) {
		rc_api_award_achievement_request_t p;
		rc_api_request_t req;
		char* body = NULL;
		int status = 0;
		memset(&p, 0, sizeof(p));
		p.username = ra.user;
		p.api_token = ra.token;
		p.achievement_id = e[i].ach;
		p.hardcore = 0;
		p.game_hash = strcmp(e[i].hash, "-") ? e[i].hash : NULL;
		p.seconds_since_unlock = (uint32_t)(now > (time_t)e[i].when ? now - (time_t)e[i].when : 0);
		if (rc_api_init_award_achievement_request(&req, &p) != RC_OK) continue;
		if (ra_curl(req.url, req.post_data, req.content_type, &body, &status) == 0 && status == 200 &&
		    (ra_succeeded(body) || strstr(body, "already has"))) {
			ledger_remove(e[i].ach, strcmp(e[i].hash, "-") ? e[i].hash : "");
			LOG_info("RA: synced achievement %u\n", e[i].ach);
		} else {
			free(body);
			rc_api_destroy_request(&req);
			break;
		}
		free(body);
		rc_api_destroy_request(&req);
	}
}

static void ra_freeReq(RA_Req* r);
static int ra_fileOkEarly(const char* p) { struct stat sb; return stat(p, &sb) == 0 && sb.st_size > 0; }

#define RA_DL_BATCH 16
enum { RA_PROF_SLOW = 1, RA_PROF_URGENT = 2 };

// Descarga varias imagenes con UN solo curl (reusa la conexion/TLS).
// Perfiles: SLOW (pocas imagenes, velocidad limitada y prioridad minima) y
// URGENT (la imagen que se ve ya: inmediata).
static void ra_dlBatch(RA_Req** reqs, int n, int prof) {
	char tmp[RA_DL_BATCH][320];
	char* argv[28 + RA_DL_BATCH * 3];
	int a = 0, i, m = 0, st = 0, pre = 0, got = 0, tries;
	int idx[RA_DL_BATCH];
	pid_t pid;
	struct stat sb;

	if (prof == RA_PROF_SLOW) { argv[a++] = "taskset"; argv[a++] = "-c"; argv[a++] = "3"; pre = 3; } // un solo nucleo: el juego no se entera
	argv[a++] = "nice"; argv[a++] = "-n"; argv[a++] = prof == RA_PROF_SLOW ? "19" : "10";
	argv[a++] = "curl"; argv[a++] = "-s"; argv[a++] = "-f";
	argv[a++] = "--connect-timeout"; argv[a++] = "4";
	argv[a++] = "--max-time"; argv[a++] = "20";
	if (prof == RA_PROF_SLOW && !ra.smart) { argv[a++] = "--limit-rate"; argv[a++] = "500k"; } // con Smart Wi-Fi: lo mas rapido posible, para apagar el Wi-Fi pronto
	argv[a++] = "-A"; argv[a++] = "MinUI-RGB30/1.0 rcheevos/11.6.0";
	for (i = 0; i < n; i++) {
		if (ra_fileOkEarly(reqs[i]->dlpath)) continue;
		snprintf(tmp[m], sizeof(tmp[m]), "%s.tmp", reqs[i]->dlpath);
		unlink(tmp[m]);
		argv[a++] = "-o"; argv[a++] = tmp[m]; argv[a++] = reqs[i]->url;
		idx[m++] = i;
	}
	if (!m) return;
	argv[a] = NULL;
	if (time(NULL) < ra.offline_until || !(ra.smart ? ra_netEnsure() : ra_linkUp())) return;

	// intento 1: con taskset (si existe); intento 2: sin el; intento 3: sin nice
	for (tries = 0; tries < 3 && !got; tries++) {
		char** av = argv + (tries == 0 ? 0 : (tries == 1 ? pre : pre + 3));
		if (tries == 1 && !pre) continue;
		pid = ra_spawn(av, -1);
		if (pid < 0) continue;
		waitpid(pid, &st, 0);
		for (i = 0; i < m; i++) {
			if (stat(tmp[i], &sb) == 0 && sb.st_size > 0) { rename(tmp[i], reqs[idx[i]]->dlpath); got++; }
			else unlink(tmp[i]);
		}
		if (WIFEXITED(st) && WEXITSTATUS(st) != 127 && WEXITSTATUS(st) != 1 && !got) break;
	}
}

// espera hasta ms milisegundos; se interrumpe si llega algo urgente o se cierra
static void ra_dlPause(int ms) {
	struct timespec ts;
	if (ms <= 0) return;
	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_sec += ms / 1000;
	ts.tv_nsec += (long)(ms % 1000) * 1000000L;
	if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
	pthread_mutex_lock(&ra.mx);
	while (!ra.stop && !(ra.dlq && ra.dlq->urgent)) {
		if (pthread_cond_timedwait(&ra.cv2, &ra.mx, &ts) != 0) break;
	}
	pthread_mutex_unlock(&ra.mx);
}

// con ra.mx tomado: 1 si no queda nada por descargar ni enviar y se puede soltar el Wi-Fi
static int ra_smartIdleLocked(void) {
	if (!ra.smart || !ra.lease) return 0;
	if (ra_profDue || ra_profPid > 0) { ra.last_act = time(NULL); return 0; } // Wi-Fi stays on until the profile is refreshed
	if (ra.client && ra.load_state == 0) { ra.last_act = time(NULL); return 0; } // el juego aun se esta cargando
	if (ra.queue || ra.busy || ra.dlq || ra.dlq_low || ra.dbusy) { ra.last_act = time(NULL); return 0; }
	return time(NULL) - ra.last_act >= 3;
}

static void* ra_dlworker(void* arg) {
	(void)arg;
	for (;;) {
		RA_Req* reqs[RA_DL_BATCH];
		int n = 0, i, main_items = 0, prof, lim, urgent_batch;
		pthread_mutex_lock(&ra.mx);
		for (;;) {
			struct timespec ts;
			int urgent, hold;
			if (ra.stop) break;
			urgent = ra.dlq && ra.dlq->urgent;
			// al abrir un juego las imagenes no urgentes esperan unos segundos
			hold = !ra.smart && time(NULL) < ra.dl_hold_until;
			pthread_mutex_unlock(&ra.mx);
			ra_profPoll();
			pthread_mutex_lock(&ra.mx);
			if (ra_smartIdleLocked()) { // nada por hacer: se suelta el Wi-Fi
				pthread_mutex_unlock(&ra.mx);
				ra_netRelease();
				pthread_mutex_lock(&ra.mx);
				continue;
			}
			if (urgent || (!hold && (ra.dlq || ra.dlq_low))) break;
			clock_gettime(CLOCK_REALTIME, &ts);
			ts.tv_nsec += 500000000L;
			if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
			pthread_cond_timedwait(&ra.cv2, &ra.mx, &ts);
		}
		if (ra.stop) { pthread_mutex_unlock(&ra.mx); break; }
		urgent_batch = ra.dlq && ra.dlq->urgent;
		prof = urgent_batch ? RA_PROF_URGENT : RA_PROF_SLOW;
		lim = prof == RA_PROF_URGENT ? 2 : (ra.smart ? 8 : 3);
		while (ra.dlq && n < lim && (!urgent_batch || ra.dlq->urgent)) {
			RA_Req* r = ra.dlq;
			ra.dlq = r->next;
			if (!ra.dlq) ra.dlq_tail = NULL;
			reqs[n++] = r;
			main_items++;
		}
		// las imagenes de baja prioridad solo se toman cuando no hay otras
		while (!main_items && ra.dlq_low && n < lim) {
			RA_Req* r = ra.dlq_low;
			ra.dlq_low = r->next;
			if (!ra.dlq_low) ra.dlq_low_tail = NULL;
			reqs[n++] = r;
		}
		ra.dbusy = 1;
		pthread_mutex_unlock(&ra.mx);

		ra_dlBatch(reqs, n, prof);
		for (i = 0; i < n; i++) ra_freeReq(reqs[i]);
		pthread_mutex_lock(&ra.mx);
		ra.dbusy = 0;
		pthread_mutex_unlock(&ra.mx);
		// pausa entre lotes: el juego o el menu siguen fluidos
		if (prof == RA_PROF_SLOW && !ra.smart) ra_dlPause(500);
	}
	return NULL;
}

static void ra_freeReq(RA_Req* r) {
	free(r->url); free(r->post); free(r->ctype); free(r->body); free(r->dlpath); free(r);
}

static void ra_flushPending(void);

// ---- --ra-fetch (Game Switcher > Achievements) only reads the list of a game: it must not open a session on the server, or the site
// takes that game as the one played last and the Home's profile changes. The unlocks come from r=unlocks instead (no session);
// the dates the list already had are kept (the server does not say them here)
static unsigned long ra_oldWhen(const char* old, unsigned id) {
	const char* p = old;
	char key[40];
	if (!old) return 0;
	snprintf(key, sizeof(key), "a=%u|", id);
	while ((p = strstr(p, key)) != NULL) {
		if (p == old || p[-1] == '\n') {
			unsigned a, pts;
			int unl;
			long when = 0;
			if (sscanf(p, "a=%u|%u|%d|%ld|", &a, &pts, &unl, &when) == 4 && unl && when > 0) return (unsigned long)when;
			return 0;
		}
		p++;
	}
	return 0;
}

static int ra_headlessSession(RA_Req* r) {
	const char* src = r->post ? r->post : r->url;
	char u[96], t[160], g[24], m[48], np[480];
	char* body = NULL;
	char* old = NULL;
	char* out = NULL;
	int status = 0;
	ra_param(src, "u", u, sizeof(u));
	ra_param(src, "t", t, sizeof(t));
	ra_param(src, "g", g, sizeof(g));
	ra_param(src, "m", m, sizeof(m));
	if (!u[0] || !t[0] || !g[0]) goto fail;
	if (ra.smart && !ra_netEnsure()) goto fail;
	if (!(ra.smart ? ra.lease : ra_linkUp())) goto fail;
	snprintf(np, sizeof(np), "r=unlocks&u=%s&t=%s&g=%s&h=0", u, t, g);
	if (ra_curl(r->url, np, r->ctype, &body, &status) != 0 || status != 200 || !body || !ra_succeeded(body)) goto fail;
	{
		const char* p = strstr(body, "\"UserUnlocks\"");
		size_t cap = 160;
		size_t pos = 0;
		const char* q;
		long now = (long)time(NULL);
		int n = 0;
		if (!p || !(p = strchr(p, '['))) goto fail;
		for (q = p + 1; *q && *q != ']'; q++) if (*q == ',') n++;
		cap += (size_t)(n + 1) * 48;
		out = malloc(cap);
		if (!out) goto fail;
		old = ra.list_path[0] ? ra_readFile(ra.list_path, NULL) : NULL;
		pos += (size_t)snprintf(out + pos, cap - pos, "{\"Success\":true,\"Unlocks\":[");
		q = p + 1;
		n = 0;
		while (*q && *q != ']' && pos + 48 < cap) {
			char* e;
			unsigned long id = strtoul(q, &e, 10);
			if (e == q) { q++; continue; }
			pos += (size_t)snprintf(out + pos, cap - pos, "%s{\"ID\":%lu,\"When\":%lu}", n++ ? "," : "", id, ra_oldWhen(old, (unsigned)id));
			q = e;
		}
		snprintf(out + pos, cap - pos, "],\"HardcoreUnlocks\":[],\"ServerNow\":%ld}", now);
	}
	if (m[0]) {
		char* patched = ra_injectUnlocks(out, m);
		if (patched) { free(out); out = patched; }
	}
	free(old);
	free(body);
	ra_deliver(r, out, 200);
	return 1;
fail:
	free(old);
	free(body);
	free(out);
	out = ra_synthetic("startsession", r->post, r->url);
	if (out) ra_deliver(r, out, 200);
	else ra_deliver(r, strdup("{\"Success\":false,\"Error\":\"Offline\"}"), RC_API_SERVER_RESPONSE_CLIENT_ERROR);
	return 1;
}

static void ra_handle(RA_Req* r) {
	char name[32];
	char* body = NULL;
	int status = 0;
	int ok = -1;
	time_t now = time(NULL);

	if (r->fake) {
		ra_deliver(r, ra_synthetic("awardachievement", r->post, r->url), 200);
		return;
	}

	ra_param(r->post ? r->post : r->url, "r", name, sizeof(name));
	if (ra.headless && !strcmp(name, "startsession") && ra_headlessSession(r)) return; /* (the list only: no session, no "last game") */

	// Smart Wi-Fi: si el juego ya tiene sus datos guardados, se carga sin Wi-Fi (el aviso de inicio sale al instante)
	if (ra.smart && !ra.headless && !ra.lease && ra_cachedOnly(name, r->post, r->url)) {
		body = ra_synthetic(name, r->post, r->url);
		if (body) {
			if (!strcmp(name, "startsession")) ra_pendingSave(r->url, r->post);
			ra_deliver(r, body, 200);
			return;
		}
	}

	if (now >= ra.offline_until && ra.smart && !ra_netEnsure()) {
		ra.offline_until = now + RA_OFFLINE_RETRY_SEC; // no hubo Wi-Fi: se reintenta mas tarde
		LOG_info("RA: no wifi, offline for %is\n", RA_OFFLINE_RETRY_SEC);
	}
	if (now >= ra.offline_until && (ra.smart ? ra.lease : ra_linkUp())) {
		ra_flushPending();
		ok = ra_curl(r->url, r->post, r->ctype, &body, &status);
		if (ok != 0 || status == 0 || status >= 500) {
			free(body);
			body = NULL;
			ok = -1;
			ra.offline_until = now + RA_OFFLINE_RETRY_SEC;
			LOG_info("RA: offline for %is\n", RA_OFFLINE_RETRY_SEC);
		}
	}

	if (ok == 0) {
		if (!strcmp(name, "awardachievement") && status == 200) {
			char a[24], m[48];
			ra_param(r->post, "a", a, sizeof(a));
			ra_param(r->post, "m", m, sizeof(m));
			if (ra_succeeded(body) || strstr(body, "already has"))
				ledger_remove((uint32_t)strtoul(a, NULL, 10), m);
		}
		else if (status == 200) {
			ra_cacheStore(name, r->post, r->url, body);
			if (!strcmp(name, "startsession") && ra_succeeded(body)) {
				char m[48];
				unlink(RA_PENDING_SESSION);
				char* patched;
				ra_param(r->post, "m", m, sizeof(m));
				patched = ra_injectUnlocks(body, m);
				if (patched) { free(body); body = patched; }
			}
		}
		ra_deliver(r, body, status);
		if (!ra.stop) ra_syncLedger();
		ra_profPoll();
		ra.last_act = time(NULL);
		return;
	}

	body = ra_synthetic(name, r->post, r->url);
	if (body) {
		ra_deliver(r, body, 200);
	} else {
		ra_deliver(r, strdup("{\"Success\":false,\"Error\":\"Offline\"}"), RC_API_SERVER_RESPONSE_CLIENT_ERROR);
	}
}

// envia el startsession que quedo pendiente (la respuesta no se usa)
// ---- another SD card played this game: what the server answers to the pending session also reaches the cache and the list ----
#define RA_ABSORB_MAX 1024
// marks as unlocked, in the text of a list for MinUI (a=id|points|unlocked|when|...), the ids the server knows; returns the new text
static char* ra_listMergeText(const char* in, const unsigned* ids, const unsigned* whens, int nids) {
	size_t cap = strlen(in) + 64;
	char* out = malloc(cap);
	const char* p = in;
	size_t pos = 0;
	int unl = 0, lines = 0;
	if (!out) return NULL;
	// first pass: the ones that end up unlocked
	for (p = in; *p; ) {
		const char* e = strchr(p, '\n');
		size_t len = e ? (size_t)(e - p) : strlen(p);
		if (len > 2 && p[0] == 'a' && p[1] == '=') {
			unsigned id = 0, pts = 0;
			int u = 0, k;
			long w = 0;
			if (sscanf(p + 2, "%u|%u|%d|%ld|", &id, &pts, &u, &w) >= 3) {
				for (k = 0; k < nids; k++) if (ids[k] == id) { u = 1; break; }
				if (u) unl++;
			}
			lines++;
		}
		p = e ? e + 1 : p + len;
	}
	(void)lines;
	for (p = in; *p; ) {
		const char* e = strchr(p, '\n');
		size_t len = e ? (size_t)(e - p) : strlen(p);
		if (len > 9 && !strncmp(p, "unlocked=", 9)) {
			pos += (size_t)sprintf(out + pos, "unlocked=%d\n", unl);
		}
		else if (len > 2 && p[0] == 'a' && p[1] == '=') {
			unsigned id = 0, pts = 0;
			int u = 0, k, hit = -1;
			long w = 0;
			int consumed = 0;
			if (sscanf(p + 2, "%u|%u|%d|%ld|%n", &id, &pts, &u, &w, &consumed) >= 4 && consumed) {
				for (k = 0; k < nids; k++) if (ids[k] == id) { hit = k; break; }
				if (hit >= 0 && !u) {
					size_t rest = len - 2 - (size_t)consumed;
					size_t need = pos + 48 + rest + 2;
					if (need > cap) { cap = need + 256; out = realloc(out, cap); if (!out) return NULL; }
					pos += (size_t)sprintf(out + pos, "a=%u|%u|1|%u|", id, pts, whens[hit]);
					memcpy(out + pos, p + 2 + consumed, rest);
					pos += rest;
					out[pos++] = '\n';
					p = e ? e + 1 : p + len;
					continue;
				}
			}
			memcpy(out + pos, p, len);
			pos += len;
			out[pos++] = '\n';
		}
		else {
			memcpy(out + pos, p, len);
			pos += len;
			out[pos++] = '\n';
		}
		p = e ? e + 1 : p + len;
		if (pos + 64 > cap) { cap = pos + 256; out = realloc(out, cap); if (!out) return NULL; }
	}
	out[pos] = 0;
	return out;
}

// the "Unlocks" and "HardcoreUnlocks" of a startsession answer: [{"ID":n,"When":t},...]
static int ra_unlocksOf(const char* body, unsigned* ids, unsigned* whens, int max) {
	static const char* const keys[] = { "\"Unlocks\"", "\"HardcoreUnlocks\"" };
	int n = 0, k;
	for (k = 0; k < 2; k++) {
		const char* p = strstr(body, keys[k]);
		const char* end;
		if (!p) continue;
		p = strchr(p, '[');
		if (!p) continue;
		end = strchr(p, ']');
		if (!end) continue;
		while (p < end && n < max) {
			const char* q = strstr(p, "\"ID\":");
			const char* w;
			unsigned id;
			if (!q || q >= end) break;
			id = (unsigned) strtoul(q + 5, NULL, 10);
			w = strstr(q, "\"When\":");
			{
				int dup = 0, i;
				for (i = 0; i < n; i++) if (ids[i] == id) { dup = 1; break; }
				if (!dup) {
					ids[n] = id;
					whens[n] = (w && w < end) ? (unsigned) strtoul(w + 7, NULL, 10) : (unsigned) time(NULL);
					n++;
				}
			}
			p = q + 5;
		}
	}
	return n;
}

static void ra_absorbSession(const char* url, const char* post, const char* resp) {
	unsigned ids[RA_ABSORB_MAX], whens[RA_ABSORB_MAX];
	char name[32], m[48];
	int n, i;
	ra_param(post, "r", name, sizeof(name));
	if (strcmp(name, "startsession") || !ra_succeeded(resp)) return;
	ra_cacheStore("startsession", post, url, resp); // the next load starts from what the server knows now
	ra_param(post, "m", m, sizeof(m));
	n = ra_unlocksOf(resp, ids, whens, RA_ABSORB_MAX);
	for (i = 0; i < n; i++) unlocked_add(ids[i], whens[i], m);
	if (n && ra.list_path[0]) { // the list of this game that MinUI shows (Game Switcher > Achievements)
		char* cur = ra_readFile(ra.list_path, NULL);
		if (cur) {
			char* merged = ra_listMergeText(cur, ids, whens, n);
			if (merged) { ra_writeFile(ra.list_path, merged, strlen(merged)); free(merged); }
			free(cur);
		}
	}
	LOG_info("RA: session answered by the server absorbed (%d unlocks)\n", n);
}

static void ra_flushPending(void) {
	char* txt = ra_readFile(RA_PENDING_SESSION, NULL);
	char* nl;
	char* resp = NULL;
	int status = 0;
	if (!txt) return;
	nl = strchr(txt, '\n');
	if (nl) {
		char* post;
		char* end;
		*nl = 0;
		post = nl + 1;
		end = strchr(post, '\n');
		if (end) *end = 0;
		if (*txt && *post && ra_curl(txt, post, "application/x-www-form-urlencoded", &resp, &status) == 0 && status == 200) {
			unlink(RA_PENDING_SESSION);
			if (resp) ra_absorbSession(txt, post, resp);
		}
	}
	else unlink(RA_PENDING_SESSION);
	free(resp);
	free(txt);
}

static void* ra_worker(void* arg) {
	(void)arg;
	for (;;) {
		RA_Req* r;
		pthread_mutex_lock(&ra.mx);
		while (!ra.queue && !ra.stop) pthread_cond_wait(&ra.cv, &ra.mx);
		if (ra.stop && !ra.queue) { pthread_mutex_unlock(&ra.mx); break; }
		r = ra.queue;
		ra.queue = r->next;
		if (!ra.queue) ra.queue_tail = NULL;
		ra.busy = 1;
		pthread_mutex_unlock(&ra.mx);

		ra_handle(r);

		pthread_mutex_lock(&ra.mx);
		ra.busy = 0;
		pthread_mutex_unlock(&ra.mx);
	}
	return NULL;
}

static void ra_serverCall(const rc_api_request_t* request, rc_client_server_callback_t callback, void* callback_data, rc_client_t* client) {
	RA_Req* r;
	char name[32];
	(void)client;
	ra.last_act = time(NULL);
	r = calloc(1, sizeof(RA_Req));
	if (!r) return;
	r->url = strdup(request->url ? request->url : "");
	r->post = request->post_data ? strdup(request->post_data) : NULL;
	r->ctype = request->content_type ? strdup(request->content_type) : NULL;
	r->cb = callback;
	r->cbdata = callback_data;

	ra_param(r->post ? r->post : r->url, "r", name, sizeof(name));
	if (!strcmp(name, "awardachievement")) {
		char a[24], m[48];
		ra_param(r->post, "a", a, sizeof(a));
		ra_param(r->post, "m", m, sizeof(m));
		if (ra_isWarning((uint32_t)strtoul(a, NULL, 10), NULL)) r->fake = 1;
		else ledger_add((uint32_t)strtoul(a, NULL, 10), m);
	}

	pthread_mutex_lock(&ra.mx);
	if (ra.queue_tail) ra.queue_tail->next = r; else ra.queue = r;
	ra.queue_tail = r;
	pthread_cond_signal(&ra.cv);
	pthread_mutex_unlock(&ra.mx);
}

static uint32_t ra_readMemory(uint32_t address, uint8_t* buffer, uint32_t num_bytes, rc_client_t* client) {
	(void)client;
	if (!ra.regions_ready) return 0;
	return rc_libretro_memory_read(&ra.regions, address, buffer, num_bytes);
}

static void ra_coreMemInfo(uint32_t id, rc_libretro_core_memory_info_t* info) {
	info->data = ra.core.get_memory_data ? (uint8_t*)ra.core.get_memory_data(id) : NULL;
	info->size = ra.core.get_memory_size ? ra.core.get_memory_size(id) : 0;
}

static void ra_badgePath(const char* name, int locked, char* out, size_t cap) {
	snprintf(out, cap, RA_BADGE_DIR "/%s%s.png", name, locked ? "_lock" : "");
}

static int ra_fileOk(const char* path) {
	struct stat sb;
	return stat(path, &sb) == 0 && sb.st_size > 0;
}

static void ra_queueDownload(const char* url, const char* path, int urgent) {
	RA_Req* r;
	if (ra_fileOk(path)) return;
	r = calloc(1, sizeof(RA_Req));
	if (!r) return;
	r->url = strdup(url);
	r->dlpath = strdup(path);
	r->urgent = (urgent == 1);
	ra.last_act = time(NULL);
	pthread_mutex_lock(&ra.mx);
	if (urgent == 2) {
		if (ra.dlq_low_tail) ra.dlq_low_tail->next = r; else ra.dlq_low = r;
		ra.dlq_low_tail = r;
	}
	else if (urgent) {
		r->next = ra.dlq;
		ra.dlq = r;
		if (!ra.dlq_tail) ra.dlq_tail = r;
	}
	else {
		if (ra.dlq_tail) ra.dlq_tail->next = r; else ra.dlq = r;
		ra.dlq_tail = r;
	}
	pthread_cond_signal(&ra.cv2);
	pthread_mutex_unlock(&ra.mx);
}

static void ra_prefetchBadges(void) {
	rc_client_achievement_list_t* list;
	uint32_t b, i;
	int pass;
	if (!ra.client) return;
	list = rc_client_create_achievement_list(ra.client, RC_CLIENT_ACHIEVEMENT_CATEGORY_CORE, RC_CLIENT_ACHIEVEMENT_LIST_GROUPING_LOCK_STATE);
	if (!list) return;
	// pasada 0: la imagen que se ve ahora (bloqueado/desbloqueado); pasada 1: la otra
	for (pass = 0; pass < 2; pass++) {
		for (b = 0; b < list->num_buckets; b++) {
			for (i = 0; i < list->buckets[b].num_achievements; i++) {
				const rc_client_achievement_t* a = list->buckets[b].achievements[i];
				int unl = (a->state == RC_CLIENT_ACHIEVEMENT_STATE_UNLOCKED || a->unlocked) ? 1 : 0;
				int want_unl = pass == 0 ? unl : !unl;
				char url[256], path[200];
				if (!a->badge_name[0] || ra_isWarning(a->id, a->title)) continue;
				if (rc_client_achievement_get_image_url(a, want_unl ? RC_CLIENT_ACHIEVEMENT_STATE_UNLOCKED : RC_CLIENT_ACHIEVEMENT_STATE_ACTIVE, url, sizeof(url)) == RC_OK) {
					ra_badgePath(a->badge_name, !want_unl, path, sizeof(path));
					ra_queueDownload(url, path, pass == 1 ? 2 : 0);
				}
			}
		}
	}
	rc_client_destroy_achievement_list(list);
}

static void ra_writeList(void);

static void ra_event(const rc_client_event_t* ev, rc_client_t* client) {
	switch (ev->type) {
	case RC_CLIENT_EVENT_ACHIEVEMENT_TRIGGERED:
		if (ev->achievement && !ra_isWarning(ev->achievement->id, ev->achievement->title)) {
			char title[128];
			char suffix[24];
			char path[200];
			snprintf(title, sizeof(title), "%s", ev->achievement->title ? ev->achievement->title : "");
			snprintf(suffix, sizeof(suffix), " +%u pts", ev->achievement->points);
			ra_badgePath(ev->achievement->badge_name, 0, path, sizeof(path));
			if (!ra_fileOk(path)) {
				char url[256];
				if (rc_client_achievement_get_image_url(ev->achievement, RC_CLIENT_ACHIEVEMENT_STATE_UNLOCKED, url, sizeof(url)) == RC_OK)
					ra_queueDownload(url, path, 1);
			}
			if (ra.core.toast) ra.core.toast(title, suffix, ra_fileOk(path) ? path : NULL, RA_TOAST_ACH);
			else ra_notice("%s%s", title, suffix);
			ra_writeList();
		}
		break;
	case RC_CLIENT_EVENT_GAME_COMPLETED: {
		// aparece arriba, despues del aviso del ultimo logro (la cola los muestra en orden)
		int hard = rc_client_get_hardcore_enabled(client);
		int kind = hard ? RA_TOAST_MASTERED : RA_TOAST_COMPLETE;
		const char* word = hard ? " Mastered" : " Completed";
		if (ra.core.toast) ra.core.toast(ra.title, word, NULL, kind);
		else ra_notice("%s%s", ra.title, word);
		break;
	}
	case RC_CLIENT_EVENT_SERVER_ERROR:
		if (ev->server_error)
			LOG_info("RA: server error %s: %s\n", ev->server_error->api ? ev->server_error->api : "", ev->server_error->error_message ? ev->server_error->error_message : "");
		break;
	default:
		break;
	}
}

static void ra_log(const char* message, const rc_client_t* client) {
	(void)client;
	LOG_info("RA: %s\n", message);
}

static rc_clock_t ra_millis(const rc_client_t* client) {
	struct timespec ts;
	(void)client;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (rc_clock_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

// ---------------------------------------------------------------------------
// Cache de juegos: maximo RA_MAX_GAMES juegos con datos e imagenes en la SD.
// Cada juego tiene un manifiesto (ra/games/<id>.txt) con todos sus archivos;
// al pasar del limite se borran por completo los juegos jugados hace mas tiempo.
// ---------------------------------------------------------------------------

typedef struct { time_t when; unsigned id; } GameAge;

static int ra_ageCmp(const void* a, const void* b) {
	const GameAge* x = (const GameAge*)a;
	const GameAge* y = (const GameAge*)b;
	if (x->when != y->when) return x->when < y->when ? -1 : 1;
	return x->id < y->id ? -1 : (x->id > y->id);
}

// borra los archivos de un juego (excepto los que otro juego conservado usa)
static void ra_cacheDrop(unsigned id, const char* keep_text) {
	char path[320], line[320];
	FILE* f;
	snprintf(path, sizeof(path), RA_GAMES_DIR "/%u.txt", id);
	f = fopen(path, "r");
	if (f) {
		while (fgets(line, sizeof(line), f)) {
			char* nl = strpbrk(line, "\r\n");
			char file[360];
			if (nl) *nl = 0;
			if (line[0] == 'h' && line[1] == ' ') {
				ra_cachePath("gameid", line + 2, file, sizeof(file));
				unlink(file);
			}
			else if (line[0] == 'f' && line[1] == ' ') {
				// otro juego conservado puede compartir la imagen
				if (keep_text && strstr(keep_text, line)) continue;
				snprintf(file, sizeof(file), RA_BADGE_DIR "/%s", line + 2);
				unlink(file);
			}
		}
		fclose(f);
	}
	{
		char sid[24];
		snprintf(sid, sizeof(sid), "%u", id);
		ra_cachePath("patch", sid, path, sizeof(path));
		unlink(path);
		ra_cachePath("startsession", sid, path, sizeof(path));
		unlink(path);
	}
	snprintf(path, sizeof(path), RA_GAMES_DIR "/%u.txt", id);
	unlink(path);
}

static void ra_cachePrune(void) {
	DIR* d = opendir(RA_GAMES_DIR);
	struct dirent* e;
	GameAge* g = NULL;
	int n = 0, cap = 0, i;
	if (!d) return;
	while ((e = readdir(d))) {
		unsigned id;
		char tail[8];
		struct stat sb;
		char path[320];
		if (sscanf(e->d_name, "%u.%7s", &id, tail) != 2 || strcmp(tail, "txt")) continue;
		snprintf(path, sizeof(path), RA_GAMES_DIR "/%s", e->d_name);
		if (stat(path, &sb) != 0) continue;
		if (n == cap) {
			GameAge* t;
			cap = cap ? cap * 2 : 128;
			t = (GameAge*)realloc(g, sizeof(GameAge) * cap);
			if (!t) break;
			g = t;
		}
		g[n].id = id;
		g[n].when = sb.st_mtime;
		n++;
	}
	closedir(d);
	if (n > RA_MAX_GAMES) {
		size_t used = 0, total = 0;
		char* keep;
		int drop = n - RA_MAX_GAMES;
		qsort(g, (size_t)n, sizeof(GameAge), ra_ageCmp);
		// texto de los manifiestos que se conservan
		for (i = drop; i < n; i++) {
			char path[320];
			struct stat sb;
			snprintf(path, sizeof(path), RA_GAMES_DIR "/%u.txt", g[i].id);
			if (stat(path, &sb) == 0) total += (size_t)sb.st_size + 1;
		}
		keep = (char*)malloc(total + 1);
		if (keep) {
			for (i = drop; i < n; i++) {
				char path[320];
				FILE* f;
				snprintf(path, sizeof(path), RA_GAMES_DIR "/%u.txt", g[i].id);
				f = fopen(path, "r");
				if (!f) continue;
				used += fread(keep + used, 1, total - used, f);
				fclose(f);
			}
			keep[used] = 0;
		}
		for (i = 0; i < drop; i++) {
			ra_cacheDrop(g[i].id, keep);
			usleep(20000); // sin ocupar la SD de golpe
		}
		free(keep);
	}
	free(g);
}

static void* ra_pruneThread(void* arg) {
	(void)arg;
	sleep(45); // el juego arranca primero
	ra_cachePrune();
	return NULL;
}

// registra el juego recien abierto como el mas reciente y limpia los antiguos
static void ra_cacheTouch(const rc_client_game_t* game) {
	char path[320];
	FILE* f;
	rc_client_achievement_list_t* list;
	pthread_t th;
	if (!game || !game->id) return;
	snprintf(path, sizeof(path), RA_GAMES_DIR "/%u.txt", (unsigned)game->id);
	f = fopen(path, "w");
	if (!f) return;
	if (game->hash && game->hash[0]) fprintf(f, "h %s\n", game->hash);
	if (game->badge_name && game->badge_name[0]) fprintf(f, "f game_%s.png\n", game->badge_name);
	list = rc_client_create_achievement_list(ra.client, RC_CLIENT_ACHIEVEMENT_CATEGORY_CORE, RC_CLIENT_ACHIEVEMENT_LIST_GROUPING_LOCK_STATE);
	if (list) {
		uint32_t b, i;
		for (b = 0; b < list->num_buckets; b++)
			for (i = 0; i < list->buckets[b].num_achievements; i++) {
				const rc_client_achievement_t* a = list->buckets[b].achievements[i];
				if (!a->badge_name[0]) continue;
				fprintf(f, "f %s.png\nf %s_lock.png\n", a->badge_name, a->badge_name);
			}
		rc_client_destroy_achievement_list(list);
	}
	fclose(f);
	if (pthread_create(&th, NULL, ra_pruneThread, NULL) == 0) pthread_detach(th);
}

// version anterior (descarga masiva): se descarta todo lo acumulado una sola vez
static void ra_cacheMigrate(void) {
	char marker[256];
	char cmd[1024];
	struct stat sb;
	snprintf(marker, sizeof(marker), RA_DIR "/.cache_v2");
	if (stat(marker, &sb) == 0) return;
	snprintf(cmd, sizeof(cmd),
		"rm -rf " RA_DIR "/trash; mkdir -p " RA_DIR "/trash; "
		"mv " RA_CACHE_DIR " " RA_DIR "/trash/cache; mv " RA_BADGE_DIR " " RA_DIR "/trash/badges; "
		"mkdir -p " RA_CACHE_DIR " " RA_BADGE_DIR "; "
		"mv " RA_DIR "/trash/cache/login2_* " RA_CACHE_DIR "/ 2>/dev/null; "
		"rm -f " RA_DIR "/scan.txt " RA_DIR "/scan_*; touch %s; "
		"(nice -n 19 rm -rf " RA_DIR "/trash >/dev/null 2>&1 &)", marker);
	if (system(cmd)) {}
	ra_mkdirs();
}

static void ra_loadDone(int result, const char* error_message, rc_client_t* client, void* userdata) {
	const rc_client_game_t* game;
	(void)userdata;
	if (result == RC_NO_GAME_LOADED) {
		LOG_info("RA: game not recognized\n");
		ra.load_state = 2;
		return;
	}
	if (result != RC_OK) {
		LOG_info("RA: load failed: %s\n", error_message ? error_message : "?");
		ra_notice("RetroAchievements: unavailable");
		// disco/archivo que no se pudo identificar: no es un fallo de red
		ra.load_state = (error_message && strstr(error_message, "hash generation failed")) ? 2 : 3;
		return;
	}
	game = rc_client_get_game_info(client);
	if (!game) return;
	ra.console = game->console_id;
	ra.game_loaded = 1;
	if (!ra.headless) ra_profileGameOpened((uint32_t)game->id);
	snprintf(ra.title, sizeof(ra.title), "%s", game->title ? game->title : "");
	{
		rc_client_achievement_list_t* list = rc_client_create_achievement_list(client, RC_CLIENT_ACHIEVEMENT_CATEGORY_CORE, RC_CLIENT_ACHIEVEMENT_LIST_GROUPING_LOCK_STATE);
		unsigned total = 0, unl = 0, hard = 0;
		char url[256];
		if (list) {
			uint32_t b, i;
			for (b = 0; b < list->num_buckets; b++) {
				for (i = 0; i < list->buckets[b].num_achievements; i++) {
					const rc_client_achievement_t* a = list->buckets[b].achievements[i];
					if (ra_isWarning(a->id, a->title)) continue;
					total++;
					if (a->state == RC_CLIENT_ACHIEVEMENT_STATE_UNLOCKED || a->unlocked) unl++;
					if (a->unlocked & RC_CLIENT_ACHIEVEMENT_UNLOCKED_HARDCORE) hard++;
				}
			}
			rc_client_destroy_achievement_list(list);
		}
		snprintf(ra.toast_text, sizeof(ra.toast_text), "%s", ra.title);
		ra.toast_kind = RA_TOAST_GAME;
		if (total && hard == total) { // masterizado: la corona sustituye al contador
			snprintf(ra.toast_suffix, sizeof(ra.toast_suffix), "");
			ra.toast_kind = RA_TOAST_GAME_MASTERED;
		}
		else if (total && unl == total) { // completado: la medalla sustituye al contador
			snprintf(ra.toast_suffix, sizeof(ra.toast_suffix), "");
			ra.toast_kind = RA_TOAST_GAME_COMPLETE;
		}
		else if (total) snprintf(ra.toast_suffix, sizeof(ra.toast_suffix), " %u/%u", unl, total);
		else snprintf(ra.toast_suffix, sizeof(ra.toast_suffix), " No achievements");
		ra.toast_icon[0] = '\0';
		if (game->badge_name && game->badge_name[0] && rc_client_game_get_image_url(game, url, sizeof(url)) == RC_OK) {
			snprintf(ra.toast_icon, sizeof(ra.toast_icon), RA_BADGE_DIR "/game_%s.png", game->badge_name);
			ra_queueDownload(url, ra.toast_icon, 1);
		}
		ra.toast_deadline = (uint32_t)(ra_millis(NULL) + 8000);
		ra.toast_wait = 1;
		ra.ach_total = total;
	}
	ra.dl_hold_until = 0; // precarga no urgente desde el inicio del juego
	ra_cacheTouch(game);
	ra_writeList();
	ra_prefetchBadges();
	ra.load_state = 1;
}

static void ra_loginDone(int result, const char* error_message, rc_client_t* client, void* userdata) {
	(void)client; (void)userdata;
	if (result != RC_OK) {
		LOG_info("RA: login failed: %s\n", error_message ? error_message : "?");
		ra_notice("RetroAchievements: login failed");
	}
}

static int ra_isDiscPath(const char* path) {
	const char* e;
	char line[512];
	FILE* f;
	if (!path) return 0;
	e = strrchr(path, '.');
	if (!e) return 0;
	if (!strcasecmp(e, ".cue") || !strcasecmp(e, ".chd") || !strcasecmp(e, ".iso")) return 1;
	if (!strcasecmp(e, ".m3u")) {
		int r = 0;
		f = fopen(path, "r");
		if (!f) return 0;
		while (fgets(line, sizeof(line), f)) {
			char* nl = strpbrk(line, "\r\n");
			const char* x;
			if (nl) *nl = 0;
			if (!line[0] || line[0] == '#') continue;
			x = strrchr(line, '.');
			r = x && (!strcasecmp(x, ".cue") || !strcasecmp(x, ".chd") || !strcasecmp(x, ".iso"));
			break;
		}
		fclose(f);
		return r;
	}
	return 0;
}

static uint32_t ra_consoleForTag(const char* tag, const char* path) {
	static const struct { const char* tag; uint32_t id; } map[] = {
		{"GB", RC_CONSOLE_GAMEBOY}, {"SGB", RC_CONSOLE_GAMEBOY}, {"GBC", RC_CONSOLE_GAMEBOY_COLOR},
		{"GBA", RC_CONSOLE_GAMEBOY_ADVANCE}, {"MGBA", RC_CONSOLE_GAMEBOY_ADVANCE}, {"GPSP", RC_CONSOLE_GAMEBOY_ADVANCE}, {"FC", RC_CONSOLE_NINTENDO}, {"NES", RC_CONSOLE_NINTENDO},
		{"SFC", RC_CONSOLE_SUPER_NINTENDO}, {"SNES", RC_CONSOLE_SUPER_NINTENDO}, {"SUPA", RC_CONSOLE_SUPER_NINTENDO},
		{"MD", RC_CONSOLE_MEGA_DRIVE}, {"GEN", RC_CONSOLE_MEGA_DRIVE}, {"MEGADRIVE", RC_CONSOLE_MEGA_DRIVE},
		{"SMS", RC_CONSOLE_MASTER_SYSTEM}, {"GG", RC_CONSOLE_GAME_GEAR}, {"PCE", RC_CONSOLE_PC_ENGINE},
		{"VB", RC_CONSOLE_VIRTUAL_BOY}, {"NGP", RC_CONSOLE_NEOGEO_POCKET}, {"NGPC", RC_CONSOLE_NEOGEO_POCKET},
		{"LYNX", RC_CONSOLE_ATARI_LYNX}, {"WS", RC_CONSOLE_WONDERSWAN}, {"WSC", RC_CONSOLE_WONDERSWAN},
		{"32X", RC_CONSOLE_SEGA_32X},
		{"SEGACD", RC_CONSOLE_SEGA_CD}, {"SCD", RC_CONSOLE_SEGA_CD}, {"MCD", RC_CONSOLE_SEGA_CD}, {"MEGACD", RC_CONSOLE_SEGA_CD},
		{"A2600", RC_CONSOLE_ATARI_2600}, {"ATARI2600", RC_CONSOLE_ATARI_2600}, {"2600", RC_CONSOLE_ATARI_2600},
		{"A7800", RC_CONSOLE_ATARI_7800}, {"ATARI7800", RC_CONSOLE_ATARI_7800}, {"7800", RC_CONSOLE_ATARI_7800},
		{"FBN", RC_CONSOLE_ARCADE}, {"FBNEO", RC_CONSOLE_ARCADE}, {"FBA", RC_CONSOLE_ARCADE}, {"ARCADE", RC_CONSOLE_ARCADE},
		{"PKM", RC_CONSOLE_POKEMON_MINI}, {"POKE", RC_CONSOLE_POKEMON_MINI}, {"POKEMINI", RC_CONSOLE_POKEMON_MINI},
		{"SUPERVISION", RC_CONSOLE_SUPERVISION}, {"SV", RC_CONSOLE_SUPERVISION},
		{"PS", RC_CONSOLE_PLAYSTATION}, {"PSX", RC_CONSOLE_PLAYSTATION}, {"PS1", RC_CONSOLE_PLAYSTATION}, {"PLAYSTATION", RC_CONSOLE_PLAYSTATION},
		{NULL, 0}
	};
	int i;
	char up[32];
	size_t n;
	for (n = 0; tag && tag[n] && n < sizeof(up) - 1; n++) up[n] = (char)toupper((unsigned char)tag[n]);
	up[n] = 0;
	for (i = 0; map[i].tag; i++)
		if (!strcmp(up, map[i].tag)) {
			uint32_t id = map[i].id;
			// "Sega CD (MD)" y "Turbografx CD (PCE)" comparten tag con el sistema de cartucho
			if (id == RC_CONSOLE_MEGA_DRIVE && ra_isDiscPath(path)) return RC_CONSOLE_SEGA_CD;
			if (id == RC_CONSOLE_PC_ENGINE && ra_isDiscPath(path)) return RC_CONSOLE_PC_ENGINE_CD;
			return id;
		}
	// the folder tag is not in the table (an alternative emulator of the same system, e.g. "MGBA"): use the ROM extension
	if (path) {
		static const struct { const char* ext; uint32_t id; } ext_map[] = {
			{".gba", RC_CONSOLE_GAMEBOY_ADVANCE}, {".gbc", RC_CONSOLE_GAMEBOY_COLOR}, {".gb", RC_CONSOLE_GAMEBOY},
			{".nes", RC_CONSOLE_NINTENDO}, {".sfc", RC_CONSOLE_SUPER_NINTENDO}, {".smc", RC_CONSOLE_SUPER_NINTENDO},
			{".md", RC_CONSOLE_MEGA_DRIVE}, {".gen", RC_CONSOLE_MEGA_DRIVE}, {".smd", RC_CONSOLE_MEGA_DRIVE},
			{".sms", RC_CONSOLE_MASTER_SYSTEM}, {".gg", RC_CONSOLE_GAME_GEAR}, {".pce", RC_CONSOLE_PC_ENGINE},
			{".vb", RC_CONSOLE_VIRTUAL_BOY}, {".ngp", RC_CONSOLE_NEOGEO_POCKET}, {".ngc", RC_CONSOLE_NEOGEO_POCKET},
			{".lnx", RC_CONSOLE_ATARI_LYNX}, {".ws", RC_CONSOLE_WONDERSWAN}, {".wsc", RC_CONSOLE_WONDERSWAN},
			{".32x", RC_CONSOLE_SEGA_32X}, {".a26", RC_CONSOLE_ATARI_2600}, {".a78", RC_CONSOLE_ATARI_7800},
			{NULL, 0}
		};
		const char* x = strrchr(path, '.');
		if (x)
			for (i = 0; ext_map[i].ext; i++)
				if (!strcasecmp(x, ext_map[i].ext)) return ext_map[i].id;
	}
	return 0;
}

int RA_tagSupported(const char* tag) {
	return ra_consoleForTag(tag, NULL) != 0;
}

void RA_init(const RA_Core* core) {
	memset(&ra, 0, sizeof(ra));
	pthread_mutex_init(&ra.mx, NULL);
	pthread_cond_init(&ra.cv, NULL);
	pthread_cond_init(&ra.cv2, NULL);
	pthread_mutex_init(&ra.ledger_mx, NULL);
	pthread_mutex_init(&ra.smart_mx, NULL);
	ra.smart = access(RA_SMART_FLAG, F_OK) == 0;
	if (core) ra.core = *core;
	ra_mkdirs();
	ra_cacheMigrate();
	ra_readCfg();
	ra.active = ra.enabled && ra.user[0] && ra.token[0];
}

void RA_setMemoryMap(const struct retro_memory_map* mmap) {
	struct retro_memory_descriptor* d;
	if (!mmap || !mmap->descriptors || !mmap->num_descriptors) return;
	if (ra.has_mmap) free((void*)ra.mmap.descriptors);
	d = malloc(sizeof(*d) * mmap->num_descriptors);
	if (!d) { ra.has_mmap = 0; return; }
	memcpy(d, mmap->descriptors, sizeof(*d) * mmap->num_descriptors);
	ra.mmap.descriptors = d;
	ra.mmap.num_descriptors = mmap->num_descriptors;
	ra.has_mmap = 1;
}

void RA_loadGame(const char* tag, const char* path, const void* data, size_t size) {
	uint32_t console;
	if (!ra.active) return;
	console = ra_consoleForTag(tag, path);
	if (!console) {
		LOG_info("RA: system '%s' not supported yet\n", tag ? tag : "");
		return;
	}

	RA_initCdReader();
	ra.client = rc_client_create(ra_readMemory, ra_serverCall);
	if (!ra.client) return;
	rc_client_enable_logging(ra.client, RC_CLIENT_LOG_LEVEL_INFO, ra_log);
	rc_client_set_event_handler(ra.client, ra_event);
	rc_client_set_get_time_millisecs_function(ra.client, ra_millis);
	rc_client_set_hardcore_enabled(ra.client, 0);
	rc_client_set_encore_mode_enabled(ra.client, ra.encore);

	if (pthread_create(&ra.thread, NULL, ra_worker, NULL) == 0) {
		ra.thread_started = 1;
		if (pthread_create(&ra.dthread, NULL, ra_dlworker, NULL) == 0) { ra.dthread_started = 1; pthread_detach(ra.dthread); }
	}
	else { rc_client_destroy(ra.client); ra.client = NULL; return; }

	rc_client_begin_login_with_token(ra.client, ra.user, ra.token, ra_loginDone, NULL);
	rc_client_begin_identify_and_load_game(ra.client, console, path, data, size, ra_loadDone, NULL);

	if (ra.headless) {}
	else if (rc_libretro_memory_init(&ra.regions, ra.has_mmap ? &ra.mmap : NULL, ra_coreMemInfo, console))
		ra.regions_ready = 1;
	else
		LOG_info("RA: memory regions not available\n");
}

static void ra_drain(void) {
	for (;;) {
		RA_Req* r;
		rc_api_server_response_t resp;
		pthread_mutex_lock(&ra.mx);
		r = ra.done;
		if (r) {
			ra.done = r->next;
			if (!ra.done) ra.done_tail = NULL;
		}
		pthread_mutex_unlock(&ra.mx);
		if (!r) break;
		memset(&resp, 0, sizeof(resp));
		resp.body = r->body;
		resp.body_length = r->body ? strlen(r->body) : 0;
		resp.http_status_code = r->status;
		r->cb(&resp, r->cbdata);
		ra_freeReq(r);
	}
}

int RA_isActive(void) {
	return ra.active;
}

int RA_hasGame(void) {
	return ra.client && ra.game_loaded;
}

const char* RA_gameTitle(void) {
	return ra.title;
}

static int ra_cmpAch(const void* x, const void* y) {
	const RA_Ach* a = (const RA_Ach*)x;
	const RA_Ach* b = (const RA_Ach*)y;
	if (a->unlocked != b->unlocked) return b->unlocked - a->unlocked;
	if (a->unlocked) {
		if (a->when != b->when) return a->when < b->when ? 1 : -1;
	}
	return a->order - b->order;
}

static int ra_collect(RA_Ach* out, int max, int* unlocked_count, int names) {
	rc_client_achievement_list_t* list;
	uint32_t b, i;
	int n = 0, unl = 0;
	if (unlocked_count) *unlocked_count = 0;
	if (!RA_hasGame()) return 0;
	list = rc_client_create_achievement_list(ra.client, RC_CLIENT_ACHIEVEMENT_CATEGORY_CORE, RC_CLIENT_ACHIEVEMENT_LIST_GROUPING_LOCK_STATE);
	if (!list) return 0;
	for (b = 0; b < list->num_buckets; b++) {
		for (i = 0; i < list->buckets[b].num_achievements && n < max; i++) {
			const rc_client_achievement_t* a = list->buckets[b].achievements[i];
			RA_Ach* o = &out[n];
			if (ra_isWarning(a->id, a->title)) continue;
			memset(o, 0, sizeof(*o));
			o->id = a->id;
			snprintf(o->title, sizeof(o->title), "%s", a->title ? a->title : "");
			snprintf(o->desc, sizeof(o->desc), "%s", a->description ? a->description : "");
			o->points = a->points;
			o->unlocked = (a->state == RC_CLIENT_ACHIEVEMENT_STATE_UNLOCKED || a->unlocked) ? 1 : 0;
			o->when = a->unlock_time;
			o->order = n;
			if (a->badge_name[0]) {
				if (names) snprintf(o->badge, sizeof(o->badge), "%s", a->badge_name);
				else {
					ra_badgePath(a->badge_name, !o->unlocked, o->badge, sizeof(o->badge));
					if (!ra_fileOk(o->badge)) o->badge[0] = '\0';
				}
			}
			if (o->unlocked) unl++;
			n++;
		}
	}
	rc_client_destroy_achievement_list(list);
	qsort(out, (size_t)n, sizeof(RA_Ach), ra_cmpAch);
	if (unlocked_count) *unlocked_count = unl;
	return n;
}

int RA_getAchievements(RA_Ach* out, int max, int* unlocked_count) {
	return ra_collect(out, max, unlocked_count, 0);
}

// ---------- lista de logros para MinUI (ra/lists/<hash de la ruta>.txt) ----------

static void ra_listKey(const char* path, char* out, size_t cap) {
	uint64_t h = 1469598103934665603ULL;
	const unsigned char* p = (const unsigned char*)path;
	while (*p) { h ^= *p++; h *= 1099511628211ULL; }
	snprintf(out, cap, RA_LISTS_DIR "/%016llx.txt", (unsigned long long)h);
}

void RA_setGamePath(const char* path) {
	ra.list_path[0] = '\0';
	snprintf(ra.rom_path, sizeof(ra.rom_path), "%s", path ? path : "");
	if (path && *path) ra_listKey(path, ra.list_path, sizeof(ra.list_path));
}

static void ra_cleanField(char* dst, size_t cap, const char* src) {
	size_t n = 0;
	for (; src && *src && n + 1 < cap; src++) dst[n++] = (*src == '|' || *src == '\n' || *src == '\r') ? ' ' : *src;
	dst[n] = '\0';
}

typedef struct { time_t when; char name[64]; } ListAge;
static int ra_listAgeCmp(const void* a, const void* b) {
	const ListAge* x = (const ListAge*)a;
	const ListAge* y = (const ListAge*)b;
	return x->when < y->when ? -1 : (x->when > y->when);
}

static void ra_pruneLists(void) {
	DIR* d = opendir(RA_LISTS_DIR);
	struct dirent* e;
	ListAge* v;
	int n = 0, i, cap = 512;
	if (!d) return;
	v = malloc(sizeof(ListAge) * cap);
	if (!v) { closedir(d); return; }
	while ((e = readdir(d)) != NULL && n < cap) {
		char p[400];
		struct stat sb;
		size_t l = strlen(e->d_name);
		if (l < 5 || strcmp(e->d_name + l - 4, ".txt") != 0 || l >= sizeof(v[n].name)) continue;
		snprintf(p, sizeof(p), RA_LISTS_DIR "/%s", e->d_name);
		if (stat(p, &sb) != 0) continue;
		v[n].when = sb.st_mtime;
		snprintf(v[n].name, sizeof(v[n].name), "%s", e->d_name);
		n++;
	}
	closedir(d);
	if (n > RA_MAX_LISTS) {
		qsort(v, (size_t)n, sizeof(ListAge), ra_listAgeCmp);
		for (i = 0; i < n - RA_MAX_LISTS; i++) {
			char p[400];
			snprintf(p, sizeof(p), RA_LISTS_DIR "/%s", v[i].name);
			unlink(p);
		}
	}
	free(v);
}

static void ra_writeList(void) {
	RA_Ach* arr;
	char* buf;
	size_t pos = 0;
	int n, unl = 0, i;
	char t[160], d[300];
	if (!ra.list_path[0] || !ra.client || !ra.game_loaded) return;
	arr = malloc(sizeof(RA_Ach) * 512);
	if (!arr) return;
	n = ra_collect(arr, 512, &unl, 1);
	buf = malloc((size_t)n * 640 + 512);
	if (!buf) { free(arr); return; }
	ra_cleanField(t, sizeof(t), ra.title);
	pos += (size_t)sprintf(buf + pos, "title=%s\ntotal=%d\nunlocked=%d\n", t, n, unl);
	{ // id del juego y ruta de la rom: MinUI los usa para saber que listas estan al dia (sync al cambiar de tarjeta)
		const rc_client_game_t* gi = rc_client_get_game_info(ra.client);
		char rp[320];
		ra_cleanField(rp, sizeof(rp), ra.rom_path);
		pos += (size_t)sprintf(buf + pos, "game=%u\nrom=%s\n", gi ? (unsigned)gi->id : 0u, rp);
	}
	for (i = 0; i < n; i++) {
		char at[160], ad[300];
		ra_cleanField(at, sizeof(at), arr[i].title);
		ra_cleanField(ad, sizeof(ad), arr[i].desc);
		pos += (size_t)sprintf(buf + pos, "a=%u|%u|%d|%ld|%s|%s|%s\n", arr[i].id, arr[i].points, arr[i].unlocked ? 1 : 0, (long)arr[i].when, arr[i].badge, at, ad);
	}
	(void)d;
	ra_writeFile(ra.list_path, buf, pos);
	ra_pruneLists();
	free(buf);
	free(arr);
}

void RA_setHeadless(void) { ra.headless = 1; }
int RA_loadState(void) { return ra.load_state; }

static void ra_flushGameToast(void) {
	int have;
	if (!ra.toast_wait) return;
	have = !ra.toast_icon[0] || ra_fileOk(ra.toast_icon);
	if (!have) {
		int offline = time(NULL) < ra.offline_until || !ra_linkUp();
		if (!offline && (int32_t)(ra_millis(NULL) - ra.toast_deadline) < 0) return;
	}
	ra.toast_wait = 0;
	if (ra.core.toast) ra.core.toast(ra.toast_text, ra.toast_suffix, have && ra.toast_icon[0] ? ra.toast_icon : NULL, ra.toast_kind);
	else ra_notice("%s%s", ra.toast_text, ra.toast_suffix);
}

void RA_frame(void) {
	if (!ra.client) return;
	ra_drain();
	ra_flushGameToast();
	if (ra.game_loaded && ra.regions_ready) rc_client_do_frame(ra.client);
	else rc_client_idle(ra.client);
}

static void ra_mediaDone(int result, const char* error_message, rc_client_t* client, void* userdata) {
	(void)client; (void)userdata;
	LOG_info("RA: disc change result %d %s\n", result, error_message ? error_message : "");
}

void RA_changeDisc(const char* path, const void* data, size_t size) {
	if (!ra.client || !ra.game_loaded || !path) return;
	rc_client_begin_change_media(ra.client, path, (const uint8_t*)data, size, ra_mediaDone, NULL);
}

void RA_reset(void) {
	if (ra.client && ra.game_loaded) rc_client_reset(ra.client);
}

void RA_quit(void) {
	int i;
	if (!ra.client) return;
	if (ra.game_loaded && !ra.headless) {
		// a refresh already running is given a few seconds to finish. If the profile still does not show the last
		// change the game does not wait: the mark carries the time of the next look and MinUI refreshes the profile
		// at the Home from then on (turning Wi-Fi on). With nothing pending (or after giving up) there is no mark
		int w;
		for (w = 0; w < 80 && ra_profPid > 0; w++) { usleep(100000); ra_profPoll(); }
		if (ra_profNeeded()) {
			FILE* mk = fopen("/tmp/minui_ra_played", "w");
			if (mk) { fprintf(mk, "%ld\n", (long)ra_profDue); fclose(mk); }
		}
	}
	if (ra.smart && ra.lease) {
		// Smart Wi-Fi: se espera a que terminen las descargas pendientes (hasta 10 s; 25 s al bajar logros sin abrir el juego)
		for (i = 0; i < (ra.headless ? 250 : 100); i++) {
			int idle;
			pthread_mutex_lock(&ra.mx);
			idle = !ra.queue && !ra.busy && !ra.dlq && !ra.dlq_low && !ra.dbusy;
			pthread_mutex_unlock(&ra.mx);
			if (idle) break;
			usleep(100000);
		}
	}
	for (i = 0; i < 30; i++) {
		int idle;
		pthread_mutex_lock(&ra.mx);
		idle = !ra.queue && !ra.busy;
		pthread_mutex_unlock(&ra.mx);
		if (idle) break;
		usleep(100000);
	}
	ra_drain();
	pthread_mutex_lock(&ra.mx);
	ra.stop = 1;
	pthread_cond_signal(&ra.cv);
	pthread_cond_signal(&ra.cv2);
	pthread_mutex_unlock(&ra.mx);
	if (ra.thread_started) {
		int j;
		for (j = 0; j < 20; j++) {
			int busy;
			pthread_mutex_lock(&ra.mx);
			busy = ra.busy;
			pthread_mutex_unlock(&ra.mx);
			if (!busy) { pthread_join(ra.thread, NULL); ra.thread_started = 0; break; }
			usleep(100000);
		}
	}
	if (!ra.thread_started) {
		rc_client_unload_game(ra.client);
		rc_client_destroy(ra.client);
		if (ra.regions_ready) rc_libretro_memory_destroy(&ra.regions);
	}
	ra.client = NULL;
	ra_netRelease();
}
