// raprofile: descarga el perfil de RetroAchievements para el modo RA (casual) de MinUI.
// Uso: raprofile.elf <carpeta ra del userdata>
// Lee user= y apikey= de <ra>/ra.cfg y guarda en <ra>/home/:
//   profile.txt (datos), avatar.png y g0.png..g8.png (los 9 juegos mas recientes
//   completados en modo casual). Sin dependencias: usa curl por posix_spawn.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <fcntl.h>
#include <spawn.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>

extern char** environ;

#define PID_FILE "/tmp/raprofile.pid"
#define STATUS_FILE "/tmp/raprofile.status"
#define MEDIA "https://media.retroachievements.org"
#define API "https://retroachievements.org/API"
#define NGAMES 6
#define NFILES 9 // g0..g8: se borran los sobrantes de versiones anteriores

static char ra_dir[256];
static char home_dir[300];

static void set_status(const char* s) {
	FILE* f = fopen(STATUS_FILE, "w");
	if (f) { fputs(s, f); fclose(f); }
}

static char* read_file(const char* path) {
	FILE* f = fopen(path, "rb");
	long sz;
	char* b;
	if (!f) return NULL;
	fseek(f, 0, SEEK_END);
	sz = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (sz < 0 || sz > 8 * 1024 * 1024) { fclose(f); return NULL; }
	b = malloc((size_t)sz + 1);
	if (!b) { fclose(f); return NULL; }
	if (fread(b, 1, (size_t)sz, f) != (size_t)sz) { free(b); fclose(f); return NULL; }
	b[sz] = 0;
	fclose(f);
	return b;
}

// curl a un archivo; devuelve 1 si el archivo quedo con datos
static int fetch(const char* url, const char* out) {
	char tmp[400];
	struct stat sb;
	char* argv[] = { "nice", "-n", "15", "curl", "-s", "-f", "--connect-timeout", "5", "--max-time", "25",
		"-A", "MinUI-RGB30/1.0", "-o", tmp, (char*)url, NULL };
	pid_t pid = -1;
	int st = 0;
	posix_spawn_file_actions_t fa;
	snprintf(tmp, sizeof(tmp), "%s.tmp", out);
	unlink(tmp);
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
	posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
	if (posix_spawnp(&pid, argv[0], &fa, NULL, argv, environ) != 0 &&
	    posix_spawnp(&pid, argv[3], &fa, NULL, argv + 3, environ) != 0) pid = -1;
	posix_spawn_file_actions_destroy(&fa);
	if (pid < 0) return 0;
	waitpid(pid, &st, 0);
	if (stat(tmp, &sb) == 0 && sb.st_size > 0) { rename(tmp, out); return 1; }
	unlink(tmp);
	return 0;
}

// startsession que minarch dejo pendiente (juego cargado sin Wi-Fi): se envia ahora que hay conexion
static void send_pending_session(void) {
	char path[400], postf[420], line[2048], url[1024] = "", post[2048] = "";
	FILE* f;
	char* argv[] = { "curl", "-s", "-f", "--connect-timeout", "5", "--max-time", "12", "-A", "MinUI-RGB30/1.0 rcheevos/11.6.0",
		"-H", "Content-Type: application/x-www-form-urlencoded", "--data-binary", NULL, "-o", "/dev/null", NULL, NULL };
	char dataarg[430];
	pid_t pid = -1;
	int st = 0;
	snprintf(path, sizeof(path), "%s/pending_session.txt", ra_dir);
	f = fopen(path, "r");
	if (!f) return;
	if (fgets(line, sizeof(line), f)) { line[strcspn(line, "\r\n")] = 0; snprintf(url, sizeof(url), "%s", line); }
	if (fgets(line, sizeof(line), f)) { line[strcspn(line, "\r\n")] = 0; snprintf(post, sizeof(post), "%s", line); }
	fclose(f);
	if (!url[0] || !post[0]) { unlink(path); return; }
	snprintf(postf, sizeof(postf), "%s/pending_post.tmp", ra_dir);
	f = fopen(postf, "w");
	if (!f) return;
	fputs(post, f);
	fclose(f);
	snprintf(dataarg, sizeof(dataarg), "@%s", postf);
	argv[12] = dataarg;
	argv[15] = url;
	{
		posix_spawn_file_actions_t fa;
		posix_spawn_file_actions_init(&fa);
		posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
		posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
		if (posix_spawnp(&pid, argv[0], &fa, NULL, argv, environ) != 0) pid = -1;
		posix_spawn_file_actions_destroy(&fa);
	}
	if (pid > 0) {
		waitpid(pid, &st, 0);
		if (WIFEXITED(st) && WEXITSTATUS(st) == 0) unlink(path);
	}
	unlink(postf);
}

// --- mini lector de JSON: busca "Key": y copia el valor (sin comillas) ---
static int jget(const char* buf, const char* key, char* out, size_t cap) {
	char pat[64];
	const char* p;
	size_t n = 0;
	out[0] = 0;
	snprintf(pat, sizeof(pat), "\"%s\"", key);
	p = strstr(buf, pat);
	if (!p) return 0;
	p += strlen(pat);
	while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
	if (*p != ':') return 0;
	p++;
	while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
	if (*p == '"') {
		p++;
		while (*p && *p != '"' && n + 1 < cap) {
			if (*p == '\\') {
				p++;
				if (*p == 'u') {
					unsigned cp = 0;
					int k;
					for (k = 1; k <= 4 && p[k]; k++) {
						char c = p[k];
						cp = cp * 16 + (unsigned)(c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : 0);
					}
					p += (k > 1 ? k : 1);
					if (cp >= 0xD800 && cp < 0xE000) cp = '?'; // pares sustitutos: no soportados
					if (cp < 0x80 && n + 1 < cap) out[n++] = (char)cp;
					else if (cp < 0x800 && n + 2 < cap) { out[n++] = (char)(0xC0 | (cp >> 6)); out[n++] = (char)(0x80 | (cp & 0x3F)); }
					else if (n + 3 < cap) { out[n++] = (char)(0xE0 | (cp >> 12)); out[n++] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[n++] = (char)(0x80 | (cp & 0x3F)); }
					continue;
				}
				if (*p == 'n' || *p == 't') { out[n++] = ' '; p++; continue; }
			}
			if (*p) out[n++] = *p++;
		}
	}
	else {
		while (*p && *p != ',' && *p != '}' && *p != ']' && *p != '\n' && n + 1 < cap) out[n++] = *p++;
	}
	out[n] = 0;
	while (n > 0 && (out[n - 1] == ' ' || out[n - 1] == '\r')) out[--n] = 0;
	if (!strcmp(out, "null")) out[0] = 0;
	return 1;
}

typedef struct { char when[40]; long id; char icon[96]; } Award;

static int award_cmp(const void* a, const void* b) {
	return strcmp(((const Award*)b)->when, ((const Award*)a)->when); // mas reciente primero
}

// recorre VisibleUserAwards y deja los juegos completados/masterizados (sin eventos), sin repetir
static int parse_awards(const char* buf, Award* out, int max) {
	const char* arr = strstr(buf, "\"VisibleUserAwards\"");
	Award* all;
	int n = 0, cap = 4096, i, k, m = 0;
	if (!arr) return 0;
	arr = strchr(arr, '[');
	if (!arr) return 0;
	all = malloc(sizeof(Award) * cap);
	if (!all) return 0;
	arr++;
	while (*arr && *arr != ']') {
		const char* o = strchr(arr, '{');
		const char* e;
		char obj[2048], type[48], num[24], con[16], extra[8];
		size_t len;
		if (!o) break;
		e = strchr(o, '}');
		if (!e) break;
		len = (size_t)(e - o + 1);
		if (len >= sizeof(obj)) len = sizeof(obj) - 1;
		memcpy(obj, o, len);
		obj[len] = 0;
		arr = e + 1;
		jget(obj, "AwardType", type, sizeof(type));
		if (strcmp(type, "Mastery/Completion")) continue;
		jget(obj, "AwardDataExtra", extra, sizeof(extra));
		if (atoi(extra) != 0) continue; // 1 = masterizado en hardcore: no se usa en este modo
		jget(obj, "ConsoleID", con, sizeof(con));
		if (atoi(con) == 101) continue; // eventos
		if (n >= cap) break;
		jget(obj, "AwardedAt", all[n].when, sizeof(all[n].when));
		jget(obj, "AwardData", num, sizeof(num));
		all[n].id = atol(num);
		jget(obj, "ImageIcon", all[n].icon, sizeof(all[n].icon));
		if (all[n].id > 0 && all[n].icon[0]) n++;
	}
	qsort(all, (size_t)n, sizeof(Award), award_cmp);
	for (i = 0; i < n && m < max; i++) {
		int dup = 0;
		for (k = 0; k < m; k++) if (out[k].id == all[i].id) { dup = 1; break; }
		if (!dup) out[m++] = all[i];
	}
	free(all);
	return m;
}


static int real_main(int argc, char** argv) {
	char cfg[300], user[96] = "", key[96] = "";
	char url[600], path[400], line[300];
	char *prof = NULL, *aw = NULL, *rec = NULL, *gi = NULL;
	char lg_id[24] = "", lg_title[128] = "", lg_icon[96] = "", lg_pct[24] = "", lg_award[40] = "", old_lg[24] = "";
	int lg_p = 0;
	char name[96], pic[160], pts[24], tpts[24], spts[24], beat[16], mast[16], comp[16];
	Award games[NGAMES];
	int ng = 0, i;
	char old_ids[NGAMES][24];
	FILE* f;

	if (argc < 2) return 1;
	snprintf(ra_dir, sizeof(ra_dir), "%s", argv[1]);
	snprintf(home_dir, sizeof(home_dir), "%s/home", ra_dir);
	mkdir(home_dir, 0755);

	f = fopen(PID_FILE, "r");
	if (f) { // ya hay uno corriendo?
		int p = 0;
		if (fscanf(f, "%d", &p) == 1 && p > 1 && kill(p, 0) == 0) { fclose(f); return 0; }
		fclose(f);
	}
	f = fopen(PID_FILE, "w");
	if (f) { fprintf(f, "%d\n", (int)getpid()); fclose(f); }
	send_pending_session();
	nice(15);

	snprintf(cfg, sizeof(cfg), "%s/ra.cfg", ra_dir);
	f = fopen(cfg, "r");
	if (f) {
		while (fgets(line, sizeof(line), f)) {
			char* nl = strpbrk(line, "\r\n");
			char* eq;
			if (nl) *nl = 0;
			eq = strchr(line, '=');
			if (!eq) continue;
			*eq++ = 0;
			if (!strcmp(line, "user")) snprintf(user, sizeof(user), "%s", eq);
			else if (!strcmp(line, "apikey")) snprintf(key, sizeof(key), "%s", eq);
		}
		fclose(f);
	}
	if (!user[0] || !key[0]) { set_status("nokey"); unlink(PID_FILE); return 0; }

	// ids anteriores: si no cambian no se vuelven a bajar las imagenes
	memset(old_ids, 0, sizeof(old_ids));
	snprintf(path, sizeof(path), "%s/profile.txt", home_dir);
	f = fopen(path, "r");
	if (f) {
		while (fgets(line, sizeof(line), f)) {
			int idx;
			if (!strncmp(line, "lg_id=", 6)) { char* nl = strpbrk(line, "\r\n"); if (nl) *nl = 0; snprintf(old_lg, sizeof(old_lg), "%s", line + 6); continue; }
			if (sscanf(line, "g%d=", &idx) == 1 && idx >= 0 && idx < NGAMES) {
				char* eq = strchr(line, '=');
				char* nl = strpbrk(line, "\r\n");
				if (nl) *nl = 0;
				if (eq) snprintf(old_ids[idx], sizeof(old_ids[idx]), "%s", eq + 1);
			}
		}
		fclose(f);
	}

	snprintf(path, sizeof(path), "/tmp/raprofile_p.json");
	snprintf(url, sizeof(url), API "/API_GetUserProfile.php?u=%s&y=%s", user, key);
	if (!fetch(url, path) || !(prof = read_file(path))) { set_status("neterr"); unlink(PID_FILE); return 0; }
	unlink(path);
	if (!strstr(prof, "\"User\"") && !strstr(prof, "\"user\"")) { set_status("badkey"); unlink(PID_FILE); return 0; }

	snprintf(path, sizeof(path), "/tmp/raprofile_a.json");
	snprintf(url, sizeof(url), API "/API_GetUserAwards.php?u=%s&y=%s", user, key);
	if (fetch(url, path)) aw = read_file(path);
	unlink(path);

	// ultimo juego jugado con logros + su progreso
	snprintf(path, sizeof(path), "/tmp/raprofile_c.json");
	snprintf(url, sizeof(url), API "/API_GetUserRecentlyPlayedGames.php?u=%s&y=%s&c=25", user, key);
	if (fetch(url, path)) rec = read_file(path);
	unlink(path);
	if (rec) {
		const char* p = rec;
		while ((p = strchr(p, '{')) != NULL) {
			const char* e = strchr(p, '}');
			char obj[1500], np[24];
			size_t len;
			if (!e) break;
			len = (size_t)(e - p + 1);
			if (len >= sizeof(obj)) len = sizeof(obj) - 1;
			memcpy(obj, p, len);
			obj[len] = 0;
			p = e + 1;
			jget(obj, "NumPossibleAchievements", np, sizeof(np));
			if (atoi(np) > 0) { jget(obj, "GameID", lg_id, sizeof(lg_id)); break; }
		}
	}
	if (lg_id[0]) {
		snprintf(path, sizeof(path), "/tmp/raprofile_i.json");
		snprintf(url, sizeof(url), API "/API_GetGameInfoAndUserProgress.php?u=%s&y=%s&g=%s&a=1", user, key, lg_id);
		if (fetch(url, path)) gi = read_file(path);
		unlink(path);
		if (gi) {
			jget(gi, "Title", lg_title, sizeof(lg_title));
			jget(gi, "ImageIcon", lg_icon, sizeof(lg_icon));
			jget(gi, "UserCompletion", lg_pct, sizeof(lg_pct));
			jget(gi, "HighestAwardKind", lg_award, sizeof(lg_award));
			lg_p = (int)(atof(lg_pct) + 0.5);
			if (lg_p < 0) lg_p = 0;
			if (lg_p > 100) lg_p = 100;
		}
		if (!lg_title[0]) lg_id[0] = 0; // sin datos: no se muestra
	}

	jget(prof, "User", name, sizeof(name));
	if (!name[0]) snprintf(name, sizeof(name), "%s", user);
	jget(prof, "UserPic", pic, sizeof(pic));
	jget(prof, "TotalPoints", pts, sizeof(pts));
	jget(prof, "TotalTruePoints", tpts, sizeof(tpts));
	jget(prof, "TotalSoftcorePoints", spts, sizeof(spts));
	mast[0] = comp[0] = beat[0] = 0;
	if (aw) {
		jget(aw, "MasteryAwardsCount", mast, sizeof(mast));
		jget(aw, "CompletionAwardsCount", comp, sizeof(comp));
		jget(aw, "BeatenSoftcoreAwardsCount", beat, sizeof(beat));
		ng = parse_awards(aw, games, NGAMES);
	}

	// imagenes
	if (pic[0]) {
		snprintf(url, sizeof(url), MEDIA "%s", pic);
		snprintf(path, sizeof(path), "%s/avatar.png", home_dir);
		fetch(url, path);
	}
	if (lg_id[0] && lg_icon[0]) {
		struct stat sb;
		snprintf(path, sizeof(path), "%s/last.png", home_dir);
		if (strcmp(lg_id, old_lg) != 0 || stat(path, &sb) != 0 || sb.st_size == 0) {
			snprintf(url, sizeof(url), MEDIA "%s", lg_icon);
			if (!fetch(url, path)) unlink(path);
		}
	}
	else { snprintf(path, sizeof(path), "%s/last.png", home_dir); unlink(path); }
	for (i = NGAMES; i < NFILES; i++) { snprintf(path, sizeof(path), "%s/g%d.png", home_dir, i); unlink(path); }
	for (i = 0; i < NGAMES; i++) {
		snprintf(path, sizeof(path), "%s/g%d.png", home_dir, i);
		if (i >= ng) { unlink(path); continue; }
		{
			char id[24];
			struct stat sb;
			snprintf(id, sizeof(id), "%ld", games[i].id);
			if (!strcmp(id, old_ids[i]) && stat(path, &sb) == 0 && sb.st_size > 0) continue;
		}
		snprintf(url, sizeof(url), MEDIA "%s", games[i].icon);
		if (!fetch(url, path)) unlink(path);
	}

	// perfil: se escribe al final y de forma atomica
	snprintf(path, sizeof(path), "%s/profile.txt.tmp", home_dir);
	f = fopen(path, "w");
	if (f) {
		fprintf(f, "user=%s\npoints=%s\ntruepoints=%s\nsoftpoints=%s\nbeaten=%s\nmastered=%s\ncompleted=%s\nupdated=%ld\n",
			name, pts, tpts, spts, beat, mast, comp, (long)time(NULL));
		if (lg_id[0]) fprintf(f, "lg_id=%s\nlg_title=%s\nlg_pct=%d\nlg_award=%s\n", lg_id, lg_title, lg_p, lg_award);
		for (i = 0; i < ng; i++) fprintf(f, "g%d=%ld\n", i, games[i].id);
		fflush(f);
		fsync(fileno(f));
		fclose(f);
		{
			char dst[400];
			snprintf(dst, sizeof(dst), "%s/profile.txt", home_dir);
			rename(path, dst);
		}
	}
	set_status("ok");
	free(prof); free(aw); free(rec); free(gi);
	unlink(PID_FILE);
	return 0;
}

// ---- Smart Wi-Fi: con la opcion activa, el Wi-Fi se enciende solo para esta descarga y se suelta al terminar ----
#define SMART_FLAG "/storage/roms/.userdata/shared/smart_wifi"
#define SMART_BIN  "/storage/roms/.system/rgb30/bin/smartwifi.sh"

static int smart_call(const char* verb, const char* secs) {
	char pidstr[16];
	char* av[8];
	int a = 0, st = 0;
	pid_t pid = -1;
	posix_spawn_file_actions_t fa;
	snprintf(pidstr, sizeof(pidstr), "%d", (int)getpid());
	av[a++] = "sh"; av[a++] = SMART_BIN; av[a++] = (char*)verb; av[a++] = "raprofile"; av[a++] = pidstr;
	if (secs) av[a++] = (char*)secs;
	av[a] = NULL;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
	posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
	if (posix_spawnp(&pid, av[0], &fa, NULL, av, environ) != 0) pid = -1;
	posix_spawn_file_actions_destroy(&fa);
	if (pid < 0) return -1;
	waitpid(pid, &st, 0);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

// hay usuario y clave en ra.cfg? (si no, no vale la pena encender el Wi-Fi)
static int have_credentials(const char* dir) {
	char cfg[300], line[300];
	int u = 0, k = 0;
	FILE* f;
	snprintf(cfg, sizeof(cfg), "%s/ra.cfg", dir);
	f = fopen(cfg, "r");
	if (!f) return 0;
	while (fgets(line, sizeof(line), f)) {
		if (!strncmp(line, "user=", 5) && line[5] > ' ') u = 1;
		else if (!strncmp(line, "apikey=", 7) && line[7] > ' ') k = 1;
	}
	fclose(f);
	return u && k;
}

int main(int argc, char** argv) {
	int rc, smart;
	if (argc < 2) return 1;
	smart = access(SMART_FLAG, F_OK) == 0 && have_credentials(argv[1]);
	if (smart) {
		if (smart_call("up", "20") != 0) {
			mkdir(argv[1], 0755);
			set_status("neterr");
			smart_call("down", NULL);
			return 0;
		}
	}
	rc = real_main(argc, argv);
	if (smart) smart_call("down", NULL);
	return rc;
}
