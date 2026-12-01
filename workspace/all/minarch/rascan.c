// rascan: descarga los datos de RetroAchievements de todos los juegos sin abrirlos.
// Uso: rascan <carpeta de Roms>
// Escribe el resultado en RA_DIR/scan.txt (una linea por juego) y el avance en
// /tmp/ra_scan.progress. Se puede cancelar y retomar: lo ya registrado se salta.
// Salida: 0 = terminado, 2 = se perdio la conexion, 3 = sin sesion o sin Wi-Fi.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <signal.h>

#include "defines.h"
#include "ra.h"
#include "miniz.h"

#define RA_DIR_PATH SHARED_USERDATA_PATH "/ra"
#define SCAN_FILE RA_DIR_PATH "/scan.txt"
#define PROGRESS_FILE "/tmp/ra_scan.progress"
#define PID_FILE "/tmp/ra_scan.pid"
#define RESULT_FILE "/tmp/ra_scan.result"
#define MAX_ROM_BYTES (128u * 1024u * 1024u)

typedef struct { char tag[24]; char path[900]; char name[256]; } Cand;
static Cand* cands;
static int ncands, capc;
static char** seen;
static int nseen, caps;

static void noop_notice(const char* m) { (void)m; }
static void noop_toast(const char* a, const char* b, const char* c, int d) { (void)a; (void)b; (void)c; (void)d; }

static const char* skip_ext[] = {
	"txt","png","jpg","jpeg","gif","bmp","sav","srm","ips","bps","pdf","xml","cfg","ini","db","log","json",
	"nfo","sub","bak","tmp","dat","ccd","img","state","st0","st1","st2","st3","st4","st5","st6","st7","st8","st9",
	"mp3","wav","ogg","html","htm","url","cht","lnk","7z","rar", NULL
};

static const char* ext_of(const char* name) {
	const char* e = strrchr(name, '.');
	return e ? e + 1 : "";
}

static int skippable(const char* name) {
	const char* e = ext_of(name);
	int i;
	if (!*e) return 1;
	for (i = 0; skip_ext[i]; i++) if (!strcasecmp(e, skip_ext[i])) return 1;
	return 0;
}

static void add_cand(const char* tag, const char* path, const char* name) {
	if (ncands == capc) {
		capc = capc ? capc * 2 : 256;
		cands = realloc(cands, sizeof(Cand) * capc);
		if (!cands) exit(1);
	}
	snprintf(cands[ncands].tag, sizeof(cands[ncands].tag), "%s", tag);
	snprintf(cands[ncands].path, sizeof(cands[ncands].path), "%s", path);
	snprintf(cands[ncands].name, sizeof(cands[ncands].name), "%s", name);
	ncands++;
}

static void add_seen(const char* path) {
	if (nseen == caps) {
		caps = caps ? caps * 2 : 256;
		seen = realloc(seen, sizeof(char*) * caps);
		if (!seen) exit(1);
	}
	seen[nseen++] = strdup(path);
}

static int is_seen(const char* path) {
	int i;
	for (i = 0; i < nseen; i++) if (!strcmp(seen[i], path)) return 1;
	return 0;
}

static void load_seen(void) {
	FILE* f = fopen(SCAN_FILE, "r");
	char line[1200];
	if (!f) return;
	while (fgets(line, sizeof(line), f)) {
		char* p1 = strchr(line, '\t');
		char* p2;
		char* p3;
		if (!p1) continue;
		p2 = strchr(p1 + 1, '\t');
		if (!p2) continue;
		p3 = strchr(p2 + 1, '\t');
		if (!p3) continue;
		*p3 = 0;
		add_seen(p2 + 1);
	}
	fclose(f);
}

static int cmp_names(const struct dirent** a, const struct dirent** b) {
	return strcasecmp((*a)->d_name, (*b)->d_name);
}

static int sel_any(const struct dirent* d) { return d->d_name[0] != '.'; }

static int parse_tag(const char* dirname, char* tag, size_t cap) {
	const char* o = strrchr(dirname, '(');
	const char* c;
	size_t n;
	if (!o) return 0;
	c = strchr(o, ')');
	if (!c || c < o + 2) return 0;
	n = (size_t)(c - o - 1);
	if (n >= cap) return 0;
	memcpy(tag, o + 1, n);
	tag[n] = 0;
	return 1;
}

static const char* base_of(const char* p) {
	const char* s = strrchr(p, '/');
	return s ? s + 1 : p;
}

static void scan_folder(const char* roms, const char* dirname, const char* tag) {
	char dir[600];
	struct dirent** list = NULL;
	int n, i, j;
	char** m3u_refs = NULL;
	int nrefs = 0;

	snprintf(dir, sizeof(dir), "%s/%s", roms, dirname);
	n = scandir(dir, &list, sel_any, cmp_names);
	if (n <= 0) return;

	// archivos referenciados por una lista m3u: se escanea la lista, no los discos
	for (i = 0; i < n; i++) {
		if (strcasecmp(ext_of(list[i]->d_name), "m3u")) continue;
		char p[900];
		char line[512];
		FILE* f;
		snprintf(p, sizeof(p), "%s/%s", dir, list[i]->d_name);
		f = fopen(p, "r");
		if (!f) continue;
		while (fgets(line, sizeof(line), f)) {
			char* nl = strpbrk(line, "\r\n");
			if (nl) *nl = 0;
			if (!line[0] || line[0] == '#') continue;
			m3u_refs = realloc(m3u_refs, sizeof(char*) * (nrefs + 1));
			m3u_refs[nrefs++] = strdup(base_of(line));
		}
		fclose(f);
	}

	for (i = 0; i < n; i++) {
		const char* name = list[i]->d_name;
		char full[900];
		struct stat sb;
		int skip = 0;
		snprintf(full, sizeof(full), "%s/%s", dir, name);
		if (stat(full, &sb) != 0 || !S_ISREG(sb.st_mode)) continue;
		if (skippable(name)) continue;
		for (j = 0; j < nrefs; j++) if (!strcmp(m3u_refs[j], name)) { skip = 1; break; }
		if (!skip && !strcasecmp(ext_of(name), "bin")) {
			// .bin con su .cue al lado: se usa el .cue
			char cue[900];
			size_t len = strlen(full) - 3;
			memcpy(cue, full, len);
			strcpy(cue + len, "cue");
			if (access(cue, F_OK) == 0) skip = 1;
			else {
				strcpy(cue + len, "CUE");
				if (access(cue, F_OK) == 0) skip = 1;
			}
		}
		if (!skip) add_cand(tag, full, name);
	}

	for (i = 0; i < nrefs; i++) free(m3u_refs[i]);
	free(m3u_refs);
	for (i = 0; i < n; i++) free(list[i]);
	free(list);
}

// Resultados de juegos cuyas imagenes aun se estan bajando: se registran en
// scan.txt solo cuando terminan, asi una cancelacion no deja juegos a medias.
typedef struct { char status[8]; char tag[24]; char path[900]; char title[160]; unsigned total; } Rec;
static Rec* recs;
static int nrecs, caprecs;

static void rec_add(const char* status, const char* tag, const char* path, const char* title, unsigned total) {
	Rec* r;
	if (nrecs == caprecs) {
		caprecs = caprecs ? caprecs * 2 : 32;
		recs = realloc(recs, sizeof(Rec) * caprecs);
		if (!recs) exit(1);
	}
	r = &recs[nrecs++];
	snprintf(r->status, sizeof(r->status), "%s", status);
	snprintf(r->tag, sizeof(r->tag), "%s", tag);
	snprintf(r->path, sizeof(r->path), "%s", path);
	snprintf(r->title, sizeof(r->title), "%s", title);
	r->total = total;
}

static void rec_flush(void) {
	FILE* f;
	int i;
	if (!nrecs) return;
	f = fopen(SCAN_FILE, "a");
	if (f) {
		for (i = 0; i < nrecs; i++) {
			fprintf(f, "%s\t%s\t%s\t%s\t%u\n", recs[i].status, recs[i].tag, recs[i].path, recs[i].title, recs[i].total);
			add_seen(recs[i].path);
		}
		fclose(f);
	}
	nrecs = 0;
}

static void on_term(int sig) {
	(void)sig;
	unlink(PID_FILE);
	_exit(130);
}

static void progress(int done, int total, const char* name) {
	FILE* f = fopen(PROGRESS_FILE ".tmp", "w");
	if (!f) return;
	fprintf(f, "%d\t%d\t%s\n", done, total, name);
	fclose(f);
	rename(PROGRESS_FILE ".tmp", PROGRESS_FILE);
}

static int is_arcade_tag(const char* tag) {
	return !strcasecmp(tag, "FBN") || !strcasecmp(tag, "FBNEO") || !strcasecmp(tag, "FBA") || !strcasecmp(tag, "ARCADE");
}

// Extrae el primer archivo util de un zip. Devuelve buffer (free) o NULL.
static void* unzip_first(const char* zippath, size_t* size, char* inner, size_t cap) {
	mz_zip_archive z;
	mz_uint i, count;
	void* out = NULL;
	memset(&z, 0, sizeof(z));
	if (!mz_zip_reader_init_file(&z, zippath, 0)) return NULL;
	count = mz_zip_reader_get_num_files(&z);
	for (i = 0; i < count; i++) {
		mz_zip_archive_file_stat st;
		if (!mz_zip_reader_file_stat(&z, i, &st) || st.m_is_directory) continue;
		if (skippable(st.m_filename)) continue;
		if (st.m_uncomp_size > MAX_ROM_BYTES) continue;
		out = mz_zip_reader_extract_to_heap(&z, i, size, 0);
		if (out) snprintf(inner, cap, "%s", base_of(st.m_filename));
		break;
	}
	mz_zip_reader_end(&z);
	return out;
}

static int run(int argc, char** argv) {
	const char* roms = argc > 1 ? argv[1] : NULL;
	struct dirent** dirs = NULL;
	int nd, i, done = 0, errors = 0;
	RA_Core core = { NULL, NULL, noop_notice, noop_toast };

	if (!roms) return 1;
	mkdir(RA_DIR_PATH, 0755);

	nd = scandir(roms, &dirs, sel_any, cmp_names);
	for (i = 0; i < nd; i++) {
		char tag[24];
		struct stat sb;
		char full[600];
		snprintf(full, sizeof(full), "%s/%s", roms, dirs[i]->d_name);
		if (stat(full, &sb) != 0 || !S_ISDIR(sb.st_mode)) continue;
		if (!parse_tag(dirs[i]->d_name, tag, sizeof(tag))) continue;
		if (!RA_tagSupported(tag)) continue;
		scan_folder(roms, dirs[i]->d_name, tag);
	}

	load_seen();
	for (i = 0; i < ncands; i++) if (is_seen(cands[i].path)) done++;
	progress(done, ncands, "");

	RA_init(&core);
	if (RA_scanBegin() != 0) return 3;

	// Fase 1: identificar con la lista de hashes (una peticion por sistema, el resto es local)
	int* pend = calloc(ncands ? ncands : 1, sizeof(int));
	int npend = 0, checked = done;
	if (!pend) return 1;
	for (i = 0; i < ncands; i++) {
		Cand* c = &cands[i];
		char label[300];
		char inner[256];
		unsigned gid = 0;
		void* data = NULL;
		size_t size = 0;
		const char* path = c->path;
		int r;
		if (is_seen(c->path)) continue;

		snprintf(label, sizeof(label), "Checking: %s", c->name);
		progress(checked, ncands, label);

		if (!strcasecmp(ext_of(c->path), "zip") && !is_arcade_tag(c->tag)) {
			data = unzip_first(c->path, &size, inner, sizeof(inner));
			if (!data) { checked++; continue; }
			path = inner;
		}
		r = RA_scanClassify(c->tag, path, data, size, &gid);
		free(data);
		if (!RA_scanIsFast()) usleep(120000); // segundo plano: ir despacio

		if (r == RA_SCAN_NOHASH) {
			FILE* f = fopen(SCAN_FILE, "a");
			if (f) {
				fprintf(f, "NOHASH\t%s\t%s\t%s\t0\n", c->tag, c->path, c->name);
				fclose(f);
			}
			add_seen(c->path);
			checked++;
		}
		else if (r == RA_SCAN_UNSUPPORTED) checked++;
		else pend[npend++] = i; // en la lista, o lista no disponible: descarga completa
	}

	// Fase 2: descargar logros e imagenes solo de los compatibles
	done = 0;
	int base = ncands - npend; // juegos ya resueltos en la fase 1
	progress(base, ncands, "");
	for (int k = 0; k < npend; k++) {
		Cand* c = &cands[pend[k]];
		char title[160] = "";
		char inner[256];
		unsigned total = 0;
		void* data = NULL;
		size_t size = 0;
		const char* path = c->path;
		int r;

		progress(base + done, ncands, c->name);

		if (!strcasecmp(ext_of(c->path), "zip") && !is_arcade_tag(c->tag)) {
			data = unzip_first(c->path, &size, inner, sizeof(inner));
			if (!data) { done++; continue; }
			path = inner;
		}

		r = RA_scanGame(c->tag, path, data, size, title, sizeof(title), &total);
		free(data);

		if (r == RA_SCAN_ERROR) {
			if (++errors >= 3) { RA_scanEnd(); rec_flush(); return 2; }
			continue;
		}
		errors = 0;
		if (r == RA_SCAN_UNSUPPORTED) { done++; continue; }
		rec_add(r == RA_SCAN_OK ? "OK" : (r == RA_SCAN_NOSET ? "NOSET" : "NOHASH"), c->tag, c->path, title[0] ? title : c->name, total);
		// registrar cuando las imagenes ya bajaron (o cada pocos juegos)
		if (!RA_scanIsFast()) usleep(700000); // segundo plano: ir despacio
		if (RA_scanQueued() == 0) rec_flush();
		else if (nrecs >= 8) { RA_scanDrain(1, 180); rec_flush(); }
		done++;
		progress(base + done, ncands, c->name);
	}

	progress(ncands, ncands, "Finishing images");
	RA_scanEnd();
	rec_flush();
	progress(ncands, ncands, "");
	return 0;
}

int main(int argc, char** argv) {
	FILE* f;
	int code;
	nice(15); // prioridad baja: la consola sigue fluida
	unlink(RESULT_FILE);
	f = fopen(PID_FILE, "w");
	if (f) { fprintf(f, "%d\n", (int)getpid()); fclose(f); }
	signal(SIGTERM, on_term);
	signal(SIGINT, on_term);
	code = run(argc, argv);
	f = fopen(RESULT_FILE, "w");
	if (f) { fprintf(f, "%d\n", code); fclose(f); }
	unlink(PID_FILE);
	return code;
}
