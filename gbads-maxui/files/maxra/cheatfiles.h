// Busqueda de archivos .cht de libretro para un juego, con soporte de varios tipos de truco:
//   F-Zero (USA).cht                    -> Normal
//   F-Zero (USA) (Action Replay).cht    -> Action Replay
//   F-Zero (USA) (Game Genie).cht       -> Game Genie
// El juego y el .cht se emparejan por el titulo sin parentesis de region/idioma/version ni corchetes
// (y "&" = "_"): un mismo .cht sirve para (USA) y para (Europe) (En,Fr,De,Es,It).
// Solo cuentan como tipo los sistemas conocidos de la lista de abajo; cualquier otro texto entre parentesis
// (region, idioma, hack...) forma parte del nombre del juego y no crea un tipo.
// Compartido por minarch.c y minui.c (Game Switcher). Requiere defines.h (MAX_PATH).

#ifndef CHEATFILES_H
#define CHEATFILES_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <dirent.h>
#include <strings.h>

#define CF_MAX_SETS 8
#define CF_NORMAL "Normal"

typedef struct CheatFile {
	char path[MAX_PATH];
	char label[24];
} CheatFile;

static const struct { const char* tag; const char* label; } cf_types[] = {
	{ "actionreplay",    "Action Replay" },
	{ "proactionreplay", "Pro Action Replay" },
	{ "gamegenie",       "Game Genie" },
	{ "gameshark",       "GameShark" },
	{ "codebreaker",     "CodeBreaker" },
	{ "xploder",         "Xploder" },
	{ "gamebuster",      "Game Buster" },
	{ "rumbles",         "Rumbles" },
	{ NULL, NULL }
};

// etiqueta normalizada (sin espacios, guiones ni guiones bajos, en minusculas) -> nombre mostrado, o NULL
static const char* CF_typeLabel(const char* tag) {
	for (int i = 0; cf_types[i].tag; i++) {
		if (!strcmp(tag, cf_types[i].tag)) return cf_types[i].label;
	}
	return NULL;
}

// copia el contenido de un parentesis ("(" en p) normalizado; devuelve el puntero al ")" o NULL
static const char* CF_readTag(const char* p, char* tag, size_t cap) {
	const char* end = strchr(p, ')');
	if (!end) return NULL;
	size_t t = 0;
	for (const char* q = p + 1; q < end && t + 1 < cap; q++) {
		if (*q == ' ' || *q == '\t' || *q == '-' || *q == '_') continue;
		tag[t++] = (char)tolower((unsigned char)*q);
	}
	tag[t] = '\0';
	return end;
}

// '&' y '_' cuentan igual (libretro cambia "&" por "_" en los nombres de archivo)
static char CF_chr(char c) {
	if (c == '&') return '_';
	return (char)tolower((unsigned char)c);
}

// minusculas, sin espacios, sin los parentesis de tipos de truco; conserva (Europe), (USA), etc.
static void CF_normalize(const char* in, char* out, size_t out_size) {
	size_t o = 0;
	const char* p = in;
	while (*p && o + 1 < out_size) {
		if (*p == '(') {
			char tag[64];
			const char* end = CF_readTag(p, tag, sizeof(tag));
			if (end && CF_typeLabel(tag)) { p = end + 1; continue; }
		}
		if (*p == ' ' || *p == '\t') { p++; continue; }
		out[o++] = CF_chr(*p);
		p++;
	}
	out[o] = '\0';
}

// grupos que identifican otro juego/disco y no se pueden ignorar: (Part 1), (Disc 2), (Disk A), (Side B)
static int CF_isIdentity(const char* tag) {
	static const char* pre[] = { "part", "disc", "disk", "side", NULL };
	for (int i = 0; pre[i]; i++) {
		size_t n = strlen(pre[i]);
		if (!strncmp(tag, pre[i], n)) return 1;
	}
	return 0;
}

#define CF_MAX_TOK 24
typedef struct CheatName {
	char core[MAX_PATH];            // titulo sin parentesis ni corchetes (minusculas, sin espacios, & = _)
	char ids[64];                   // grupos de identidad (part/disc/disk/side) unidos
	char tok[CF_MAX_TOK][24];       // valores de los demas parentesis (region, idioma...) separados por coma
	int ntok;
} CheatName;

// descompone un nombre de juego o de archivo (sin extension)
static void CF_parse(const char* in, CheatName* n) {
	size_t o = 0;
	const char* p = in;
	n->core[0] = n->ids[0] = '\0';
	n->ntok = 0;
	while (*p && o + 1 < sizeof(n->core)) {
		if (*p == '(') {
			char tag[64];
			const char* end = CF_readTag(p, tag, sizeof(tag));
			if (end) {
				if (CF_typeLabel(tag)) { p = end + 1; continue; }
				if (CF_isIdentity(tag)) {
					if (strlen(n->ids) + strlen(tag) + 2 < sizeof(n->ids)) { strcat(n->ids, tag); strcat(n->ids, "|"); }
				}
				else {
					// region/idioma/version: se guardan por valores sueltos para comparar parecido
					char buf[24];
					size_t bl = 0;
					for (const char* q = p + 1; q <= end; q++) {
						if (q == end || *q == ',') {
							buf[bl] = '\0';
							if (bl && n->ntok < CF_MAX_TOK) snprintf(n->tok[n->ntok++], sizeof(n->tok[0]), "%s", buf);
							bl = 0;
						}
						else if (*q != ' ' && *q != '\t' && bl + 1 < sizeof(buf)) buf[bl++] = (char)tolower((unsigned char)*q);
					}
				}
				p = end + 1;
				continue;
			}
		}
		else if (*p == '[') {
			const char* end = strchr(p, ']');
			if (end) { p = end + 1; continue; }
		}
		if (*p == ' ' || *p == '\t') { p++; continue; }
		n->core[o++] = CF_chr(*p);
		p++;
	}
	n->core[o] = '\0';
}

// puntaje de un archivo .cht para un juego; 0 = no corresponde.
//   3000: nombre igual (salvo el tipo de truco)   2000: mismo titulo   1000: mismo titulo, el cht no distingue disco/parte
// mas el parecido de regiones/idiomas (valores en comun, menos los que sobran)
static int CF_score(const char* rom_title, const CheatName* rom, const char* file_base, const CheatName* f) {
	int base;
	char a[MAX_PATH], b[MAX_PATH];
	if (strcmp(rom->core, f->core)) return 0;
	CF_normalize(rom_title, a, sizeof(a));
	CF_normalize(file_base, b, sizeof(b));
	if (!strcmp(a, b)) base = 3000;
	else if (!strcmp(rom->ids, f->ids)) base = 2000;
	else if (!f->ids[0]) base = 1000;
	else return 0;
	int shared = 0;
	for (int i = 0; i < f->ntok; i++) {
		for (int j = 0; j < rom->ntok; j++) {
			if (!strcmp(f->tok[i], rom->tok[j])) { shared++; break; }
		}
	}
	return base + shared * 10 - (f->ntok - shared);
}

// tipo de truco de un nombre de archivo (sin ".cht"): etiqueta o CF_NORMAL
static const char* CF_fileType(const char* base) {
	const char* p = base;
	while ((p = strchr(p, '(')) != NULL) {
		char tag[64];
		const char* end = CF_readTag(p, tag, sizeof(tag));
		if (!end) break;
		const char* label = CF_typeLabel(tag);
		if (label) return label;
		p = end + 1;
	}
	return CF_NORMAL;
}

// "Normal" primero, el resto por orden alfabetico
static int CF_cmp(const void* a, const void* b) {
	const CheatFile* x = (const CheatFile*)a;
	const CheatFile* y = (const CheatFile*)b;
	int nx = !strcmp(x->label, CF_NORMAL), ny = !strcmp(y->label, CF_NORMAL);
	if (nx != ny) return nx ? -1 : 1;
	return strcasecmp(x->label, y->label);
}

// busca en una carpeta todos los .cht que corresponden al juego; un archivo por tipo (el que mas se parezca)
static int CF_scanDir(const char* dir, const char* title, CheatFile* out, int* score, int n, int max) {
	DIR* d = opendir(dir);
	if (!d) return n;
	CheatName rom;
	CF_parse(title, &rom);
	struct dirent* e;
	while ((e = readdir(d))) {
		size_t len = strlen(e->d_name);
		if (len <= 4 || strcasecmp(e->d_name + len - 4, ".cht") != 0) continue;
		char base[MAX_PATH];
		snprintf(base, sizeof(base), "%s", e->d_name);
		base[strlen(base) - 4] = '\0';
		CheatName f;
		CF_parse(base, &f);
		int sc = CF_score(title, &rom, base, &f);
		if (sc <= 0) continue;
		const char* label = CF_fileType(base);
		int at = -1;
		for (int i = 0; i < n; i++) if (!strcmp(out[i].label, label)) { at = i; break; }
		char path[MAX_PATH];
		snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
		if (at >= 0) {
			// mejor puntaje; con empate, el nombre menor (resultado estable)
			if (sc < score[at] || (sc == score[at] && strcasecmp(path, out[at].path) >= 0)) continue;
		}
		else {
			if (n >= max) continue;
			at = n++;
		}
		score[at] = sc;
		snprintf(out[at].label, sizeof(out[at].label), "%s", label);
		snprintf(out[at].path, sizeof(out[at].path), "%s", path);
	}
	closedir(d);
	return n;
}

// Busca los .cht del juego "title" (sin extension) en <root>/Cheats/<carpeta> y, como respaldo,
// en <root>/Saves/Cheats/<carpeta>. Prueba cada carpeta de "folders" (etiqueta del sistema, nombre del core)
// y usa la primera donde encuentre algo. Devuelve cuantos archivos hay, ordenados: Normal y luego por tipo.
static int CF_gather(const char* title, const char* folders[2], const char* root, CheatFile* out, int max) {
	char dir[MAX_PATH];
	static const char* bases[] = { "%s/Cheats/%s", "%s/Saves/Cheats/%s", NULL };
	int score[CF_MAX_SETS];
	int n = 0;
	for (int b = 0; bases[b] && !n; b++) {
		for (int k = 0; k < 2 && !n; k++) {
			if (!folders[k] || !folders[k][0]) continue;
			snprintf(dir, sizeof(dir), bases[b], root, folders[k]);
			n = CF_scanDir(dir, title, out, score, n, max);
		}
	}
	if (n > 1) qsort(out, (size_t)n, sizeof(CheatFile), CF_cmp);
	return n;
}

#endif
