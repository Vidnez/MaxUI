/* gbads_stubs.h (MaxUI): "Game Boy Advance DS" has no ROM folder of its own. MaxUI lists, under that console, the games of
 * the Game Boy Advance (GBA) folder that GBA DS supports (the ones with a second-screen profile). The list is made of tiny
 * stubs, one per game, in Roms/Game Boy Advance DS (GBADS)/ (the SD card is FAT: no symlinks): "<game>.gds" holds the
 * path of the real ROM. The stubs make GBADS the game's emulator for MaxUI (Recents, Game Switcher, saves and save states
 * stay apart from the GBA ones: SAVES/GBADS and USERDATA/GBADS), and every ROM argument that ends in .gds is replaced
 * by the real path here, before anything reads it (the pak's launch, --ra-fetch, --supported).
 *
 *   gba-ds --sync-stubs "<GBA folder>[:<another>]" "<GBADS folder>"   (MaxUI runs it when the list is opened)
 */
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

/* (".gds": MinUI hides extensions of 2 to 4 characters in the list; ".gbads" would show) */
#define GS_EXT ".gds"
#define GS_EXTLEN 4
#define GS_MAX 8192
static char* gsKeep[GS_MAX];
static int gsKeepN;
static struct GsCache {
	long long size, mtime;
	char code[5];
	char path[1024];
} *gsCache;
static int gsCacheN;
static char gsCacheFile[1100];

static int gs_cmp(const void* a, const void* b) { return strcmp(*(char* const*) a, *(char* const*) b); }

static void gs_mkdirs(const char* path) {
	char t[1100];
	snprintf(t, sizeof(t), "%s", path);
	for (char* p = t + 1; *p; ++p) {
		if (*p != '/') continue;
		*p = 0;
		mkdir(t, 0777);
		*p = '/';
	}
	mkdir(t, 0777);
}

static void gs_cache_load(void) {
	FILE* f = fopen(gsCacheFile, "r");
	if (!f) return;
	char line[1300];
	while (fgets(line, sizeof(line), f)) {
		struct GsCache c;
		char* nl = strchr(line, '\n');
		if (nl) *nl = 0;
		char* t1 = strchr(line, '\t');
		if (!t1) continue;
		char* t2 = strchr(t1 + 1, '\t');
		if (!t2) continue;
		char* t3 = strchr(t2 + 1, '\t');
		if (!t3) continue;
		*t1 = *t2 = *t3 = 0;
		memset(&c, 0, sizeof(c));
		c.size = atoll(line);
		c.mtime = atoll(t1 + 1);
		snprintf(c.code, sizeof(c.code), "%s", t2 + 1);
		snprintf(c.path, sizeof(c.path), "%s", t3 + 1);
		gsCache = realloc(gsCache, sizeof(*gsCache) * (gsCacheN + 1));
		gsCache[gsCacheN++] = c;
	}
	fclose(f);
}

/* the game's code: a .gba's header is read each time (cheap); an archive's from the cache if its size and time match */
static bool gs_code(const char* path, const struct stat* st, char code[5], bool* fromCache) {
	bool archive = emu_is_archive_name(path);
	*fromCache = false;
	if (archive) {
		for (int i = 0; i < gsCacheN; ++i) {
			if (gsCache[i].size == (long long) st->st_size && gsCache[i].mtime == (long long) st->st_mtime && !strcmp(gsCache[i].path, path)) {
				memcpy(code, gsCache[i].code, 5);
				*fromCache = true;
				return true;
			}
		}
	}
	uint8_t h[0xB0];
	if (!emu_rom_header(path, h, sizeof(h))) return false;
	memcpy(code, h + 0xAC, 4);
	code[4] = 0;
	for (int i = 0; i < 4; ++i)
		if (!code[i] || (unsigned char) code[i] < 32 || (unsigned char) code[i] > 126) code[i] = '_';
	return true;
}

static bool gs_write_stub(const char* stub, const char* rom) {
	char cur[1100] = "";
	FILE* f = fopen(stub, "r");
	if (f) {
		if (fgets(cur, sizeof(cur), f)) {
			char* nl = strchr(cur, '\n');
			if (nl) *nl = 0;
		}
		fclose(f);
		if (!strcmp(cur, rom)) return true;
	}
	char d[1100];
	snprintf(d, sizeof(d), "%s", stub);
	char* sl = strrchr(d, '/');
	if (sl) *sl = 0, gs_mkdirs(d);
	f = fopen(stub, "w");
	if (!f) return false;
	fprintf(f, "%s\n", rom);
	fclose(f);
	return true;
}

static void gs_scan(const char* dir, const char* rel, const char* stubRoot, int depth, FILE* cacheOut) {
	DIR* d = opendir(dir);
	if (!d) return;
	struct dirent* de;
	while ((de = readdir(d))) {
		if (de->d_name[0] == '.') continue;
		char full[1100];
		snprintf(full, sizeof(full), "%s/%s", dir, de->d_name);
		struct stat st;
		if (stat(full, &st) != 0) continue;
		if (S_ISDIR(st.st_mode)) {
			if (depth < 3 && strcasecmp(de->d_name, "images") && strcasecmp(de->d_name, "imgs") && strcasecmp(de->d_name, "videos") && strcasecmp(de->d_name, "manuals")) {
				char r2[1100];
				snprintf(r2, sizeof(r2), "%s%s%s", rel, rel[0] ? "/" : "", de->d_name);
				gs_scan(full, r2, stubRoot, depth + 1, cacheOut);
			}
			continue;
		}
		if (!emu_is_rom_name(de->d_name)) continue;
		char code[5];
		bool cached;
		if (!gs_code(full, &st, code, &cached)) continue;
		if (cacheOut && emu_is_archive_name(full)) fprintf(cacheOut, "%lld\t%lld\t%s\t%s\n", (long long) st.st_size, (long long) st.st_mtime, code, full);
		if (!profile_find(code)) continue;
		char name[300], stub[1500];
		snprintf(name, sizeof(name), "%s", de->d_name);
		char* dot = strrchr(name, '.');
		if (dot) *dot = 0;
		snprintf(stub, sizeof(stub), "%s%s%s/%s" GS_EXT, stubRoot, rel[0] ? "/" : "", rel, name);
		if (gsKeepN < GS_MAX && gs_write_stub(stub, full)) gsKeep[gsKeepN++] = strdup(stub);
	}
	closedir(d);
}

/* drops the stubs of games that are gone (or no longer supported), and the folders that end up empty */
static void gs_clean(const char* dir, int depth) {
	DIR* d = opendir(dir);
	if (!d) return;
	struct dirent* de;
	while ((de = readdir(d))) {
		if (de->d_name[0] == '.') continue;
		char full[1100];
		snprintf(full, sizeof(full), "%s/%s", dir, de->d_name);
		struct stat st;
		if (stat(full, &st) != 0) continue;
		if (S_ISDIR(st.st_mode)) {
			if (depth < 4) {
				gs_clean(full, depth + 1);
				rmdir(full); /* (only if empty) */
			}
			continue;
		}
		size_t n = strlen(de->d_name);
		if (n > GS_EXTLEN && !strcmp(de->d_name + n - GS_EXTLEN, GS_EXT)) {
			char* key = full;
			if (!bsearch(&key, gsKeep, (size_t) gsKeepN, sizeof(char*), gs_cmp)) unlink(full);
		}
	}
	closedir(d);
}

static int gbads_sync_stubs(const char* gbaDirs, const char* stubDir) {
	gs_mkdirs(stubDir);
	snprintf(gsCacheFile, sizeof(gsCacheFile), "%s/.gbads_cache", stubDir);
	gs_cache_load();
	char tmp[1100];
	snprintf(tmp, sizeof(tmp), "%s.new", gsCacheFile);
	FILE* cacheOut = fopen(tmp, "w");
	char list[2200];
	snprintf(list, sizeof(list), "%s", gbaDirs);
	for (char* p = strtok(list, ":"); p; p = strtok(NULL, ":")) gs_scan(p, "", stubDir, 0, cacheOut);
	if (cacheOut) {
		fclose(cacheOut);
		rename(tmp, gsCacheFile);
	}
	qsort(gsKeep, (size_t) gsKeepN, sizeof(char*), gs_cmp);
	gs_clean(stubDir, 0);
	char stamp[1100];
	snprintf(stamp, sizeof(stamp), "%s/.gbads_sync", stubDir);
	FILE* f = fopen(stamp, "w");
	if (f) fprintf(f, "%d\n", gsKeepN), fclose(f);
	return 0;
}

/* a ".gds" argument becomes the ROM path it holds */
static void gbads_resolve_stubs(int argc, char** argv) {
	for (int i = 1; i < argc; ++i) {
		size_t n = strlen(argv[i]);
		if (n <= GS_EXTLEN || strcmp(argv[i] + n - GS_EXTLEN, GS_EXT)) continue;
		FILE* f = fopen(argv[i], "r");
		if (!f) continue;
		char line[1100];
		if (fgets(line, sizeof(line), f)) {
			char* nl = strchr(line, '\n');
			if (nl) *nl = 0;
			if (line[0] == '/') {
				setenv("GBADS_STUB", argv[i], 1); /* (MaxUI names the game's achievements list by the path it lists) */
				argv[i] = strdup(line);
			}
		}
		fclose(f);
	}
}
