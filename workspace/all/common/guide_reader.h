// guide_reader.h: "Guide" in Options. Reads text guides (GameFAQs style) from SD/Guides/<console tag>/<game name>.txt
// in a small monospace font, keeps the reading position (and text size) across reboots.
// Included by minarch.c after Menu_options / Menu_message / music_ui.h.
#ifndef GUIDE_READER_H
#define GUIDE_READER_H

#include <dirent.h>
#include "guide_index.h"

#define GUIDES_DIR       SDCARD_PATH "/Guides"
#define GUIDE_STATE_DIR  SHARED_USERDATA_PATH "/guides"
#define GUIDE_POS_FILE   GUIDE_STATE_DIR "/positions.txt"
#define GUIDE_SIZE_FILE  GUIDE_STATE_DIR "/size.txt"
#define GUIDE_FONT_FILE  RES_PATH "/mono.ttf"
#define GUIDE_MAX        48
#define GUIDE_LEVELS     5
#define GUIDE_MAX_BYTES  (8 * 1024 * 1024)

static const int guide_cols[GUIDE_LEVELS] = { 96, 88, 80, 66, 54 }; // characters per line that fit on the screen

static char guide_names[GUIDE_MAX][160];   // file names (with .txt)
static char guide_labels[GUIDE_MAX][160];  // shown in the picker (without .txt)
static int  guide_n = 0;
static char guide_tag_dir[MAX_PATH];
static char guide_base[MAX_PATH];

typedef struct { char* text; int* off; int n; int maxcols; } GuideDoc;

/* ---------- names ---------- */
static void Guide_baseName(char* out, int size) {
	snprintf(out, size, "%s", game.name);
	char* d = strrchr(out, '.');
	if (d && !strcasecmp(d, ".zip")) *d = 0;
	d = strrchr(out, '.');
	if (d && strlen(d) <= 5 && !strchr(d, ' ')) *d = 0;
}

static int Guide_startsWith(const char* s, const char* prefix) {
	size_t n = strlen(prefix);
	return n > 0 && !strncasecmp(s, prefix, n);
}

static int Guide_cmp(const void* a, const void* b) { return strcasecmp((const char*)a, (const char*)b); }

// guides of this game: files whose name starts with the game name (also without the "(USA)" style tags)
static void Guide_find(void) {
	guide_n = 0;
	Guide_baseName(guide_base, sizeof(guide_base));
	snprintf(guide_tag_dir, sizeof(guide_tag_dir), GUIDES_DIR "/%s", core.tag);
	char trimmed[MAX_PATH];
	snprintf(trimmed, sizeof(trimmed), "%s", guide_base);
	char* p = strstr(trimmed, " (");
	if (p) *p = 0;
	if (strlen(trimmed) < 3) trimmed[0] = 0;

	static char found[GUIDE_MAX][160];
	int n = 0;
	DIR* dir = opendir(guide_tag_dir);
	if (!dir) return;
	struct dirent* e;
	while ((e = readdir(dir)) && n < GUIDE_MAX) {
		const char* name = e->d_name;
		size_t len = strlen(name);
		if (name[0] == '.' || len < 5 || len >= sizeof(found[0]) || strcasecmp(name + len - 4, ".txt")) continue;
		if (Guide_startsWith(name, guide_base) || (trimmed[0] && Guide_startsWith(name, trimmed)))
			snprintf(found[n++], sizeof(found[0]), "%s", name);
	}
	closedir(dir);
	qsort(found, n, sizeof(found[0]), Guide_cmp);
	// the file named exactly like the game goes first
	char exact[MAX_PATH];
	snprintf(exact, sizeof(exact), "%s.txt", guide_base);
	for (int i = 0; i < n; i++) if (!strcasecmp(found[i], exact) && i > 0) {
		char tmp[160]; snprintf(tmp, sizeof(tmp), "%s", found[i]);
		memmove(found[1], found[0], (size_t)i * sizeof(found[0]));
		snprintf(found[0], sizeof(found[0]), "%s", tmp);
		break;
	}
	for (int i = 0; i < n; i++) {
		snprintf(guide_names[i], sizeof(guide_names[i]), "%s", found[i]);
		snprintf(guide_labels[i], sizeof(guide_labels[i]), "%s", found[i]);
		guide_labels[i][strlen(guide_labels[i]) - 4] = 0;
	}
	guide_n = n;
}

/* ---------- text loading: UTF-8 or Latin-1/CP1252, tabs expanded, CR removed ---------- */
static int Guide_validUtf8(const unsigned char* s, size_t n) {
	for (size_t i = 0; i < n; ) {
		unsigned char c = s[i];
		int k = c < 0x80 ? 0 : (c >= 0xC2 && c < 0xE0) ? 1 : (c >= 0xE0 && c < 0xF0) ? 2 : (c >= 0xF0 && c < 0xF5) ? 3 : -1;
		if (k < 0) return 0;
		for (int j = 1; j <= k; j++) if (i + j >= n || (s[i + j] & 0xC0) != 0x80) return 0;
		i += 1 + k;
	}
	return 1;
}

static size_t Guide_convert(const unsigned char* in, size_t n, int latin1, char* out) {
	size_t o = 0;
	int col = 0;
#define GPUT(ch) do { if (out) out[o] = (char)(ch); o++; } while (0)
	for (size_t i = 0; i < n; i++) {
		unsigned char c = in[i];
		if (c == '\r') continue;
		if (c == '\n' || c == '\f') { GPUT('\n'); col = 0; continue; }
		if (c == '\t') { int k = 8 - (col % 8); while (k--) { GPUT(' '); col++; } continue; }
		if (c < 32 || c == 127) { GPUT(' '); col++; continue; }
		if (c < 128) { GPUT(c); col++; continue; }
		if (latin1) {
			if (c >= 0x80 && c < 0xA0) { // CP1252 punctuation
				char r = ' ';
				if (c == 0x91 || c == 0x92) r = '\'';
				else if (c == 0x93 || c == 0x94) r = '"';
				else if (c == 0x96 || c == 0x97) r = '-';
				else if (c == 0x95) r = '*';
				GPUT(r); col++;
			}
			else { GPUT(0xC0 | (c >> 6)); GPUT(0x80 | (c & 63)); col++; }
			continue;
		}
		if ((c & 0xC0) != 0x80) col++; // continuation bytes do not use a column
		GPUT(c);
	}
#undef GPUT
	return o;
}

static int Guide_load(const char* path, GuideDoc* g) {
	memset(g, 0, sizeof(*g));
	FILE* f = fopen(path, "rb");
	if (!f) return 0;
	fseek(f, 0, SEEK_END);
	long sz = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (sz <= 0) { fclose(f); return 0; }
	if (sz > GUIDE_MAX_BYTES) sz = GUIDE_MAX_BYTES;
	unsigned char* raw = malloc((size_t)sz + 1);
	if (!raw) { fclose(f); return 0; }
	size_t got = fread(raw, 1, (size_t)sz, f);
	fclose(f);
	size_t start = 0;
	if (got >= 3 && raw[0] == 0xEF && raw[1] == 0xBB && raw[2] == 0xBF) start = 3;
	int latin1 = !Guide_validUtf8(raw + start, got - start);
	size_t need = Guide_convert(raw + start, got - start, latin1, NULL);
	char* text = malloc(need + 2);
	if (!text) { free(raw); return 0; }
	size_t len = Guide_convert(raw + start, got - start, latin1, text);
	free(raw);
	text[len] = 0;
	int lines = 1;
	for (size_t i = 0; i < len; i++) if (text[i] == '\n') lines++;
	int* off = malloc(sizeof(int) * (size_t)lines);
	if (!off) { free(text); return 0; }
	int n = 0, maxc = 0;
	off[n++] = 0;
	int col = 0;
	for (size_t i = 0; i <= len; i++) {
		if (text[i] == '\n' || text[i] == 0) {
			// ignore trailing spaces for the width
			int c = col;
			size_t j = i;
			while (j > 0 && c > 0 && text[j - 1] == ' ') { j--; c--; }
			if (c > maxc) maxc = c;
			if (text[i] == '\n') { text[i] = 0; off[n++] = (int)i + 1; }
			col = 0;
		}
		else if (((unsigned char)text[i] & 0xC0) != 0x80) col++;
	}
	if (n > 1 && off[n - 1] >= (int)len) n--; // file ends with a newline
	g->text = text; g->off = off; g->n = n; g->maxcols = maxc;
	return 1;
}

static void Guide_free(GuideDoc* g) { free(g->text); free(g->off); memset(g, 0, sizeof(*g)); }

/* ---------- remembered position ---------- */
static void Guide_posLoad(const char* key, int* line, int* hcol) {
	*line = 0; *hcol = 0;
	FILE* f = fopen(GUIDE_POS_FILE, "r");
	if (!f) return;
	char ln[MAX_PATH + 64];
	while (fgets(ln, sizeof(ln), f)) {
		int a = 0, b = 0, off = 0;
		if (sscanf(ln, "%d\t%d\t%n", &a, &b, &off) >= 2 && off > 0) {
			char* k = ln + off;
			size_t l = strlen(k);
			while (l && (k[l - 1] == '\n' || k[l - 1] == '\r')) k[--l] = 0;
			if (!strcmp(k, key)) { *line = a; *hcol = b; break; }
		}
	}
	fclose(f);
}

static void Guide_posSave(const char* key, int line, int hcol) {
	mkdir(GUIDE_STATE_DIR, 0755);
	char tmp[] = GUIDE_POS_FILE ".tmp";
	FILE* o = fopen(tmp, "w");
	if (!o) return;
	FILE* f = fopen(GUIDE_POS_FILE, "r");
	if (f) {
		char ln[MAX_PATH + 64];
		while (fgets(ln, sizeof(ln), f)) {
			int a = 0, b = 0, off = 0;
			if (sscanf(ln, "%d\t%d\t%n", &a, &b, &off) >= 2 && off > 0) {
				char k[MAX_PATH + 64];
				snprintf(k, sizeof(k), "%s", ln + off);
				size_t l = strlen(k);
				while (l && (k[l - 1] == '\n' || k[l - 1] == '\r')) k[--l] = 0;
				if (!strcmp(k, key)) continue;
				fputs(ln, o);
			}
		}
		fclose(f);
	}
	fprintf(o, "%d\t%d\t%s\n", line, hcol, key);
	fclose(o);
	rename(tmp, GUIDE_POS_FILE);
}

static int Guide_sizeLoad(void) {
	int v = 2;
	FILE* f = fopen(GUIDE_SIZE_FILE, "r");
	if (f) { if (fscanf(f, "%d", &v) != 1) v = 2; fclose(f); }
	return (v >= 0 && v < GUIDE_LEVELS) ? v : 2;
}
static void Guide_sizeSave(int v) {
	mkdir(GUIDE_STATE_DIR, 0755);
	FILE* f = fopen(GUIDE_SIZE_FILE, "w");
	if (f) { fprintf(f, "%d\n", v); fclose(f); }
}

/* ---------- font: the size that fits the wanted number of columns on this screen ---------- */
static TTF_Font* Guide_openFont(int level, int avail, int* cw, int* lh) {
	TTF_Font* f = TTF_OpenFont(GUIDE_FONT_FILE, 100);
	if (!f) return NULL;
	int adv = 0;
	TTF_GlyphMetrics(f, 'M', NULL, NULL, NULL, NULL, &adv);
	TTF_CloseFont(f);
	if (adv <= 0) adv = 60;
	int pt = avail * 100 / (guide_cols[level] * adv);
	if (pt < 6) pt = 6;
	f = TTF_OpenFont(GUIDE_FONT_FILE, pt);
	int a2 = 0;
	while (f) {
		a2 = 0;
		TTF_GlyphMetrics(f, 'M', NULL, NULL, NULL, NULL, &a2);
		if (a2 * guide_cols[level] <= avail || pt <= 6) break;
		TTF_CloseFont(f);
		pt--;
		f = TTF_OpenFont(GUIDE_FONT_FILE, pt);
	}
	if (!f) return NULL;
	TTF_SetFontHinting(f, TTF_HINTING_LIGHT);
	*cw = a2 > 0 ? a2 : 1;
	*lh = TTF_FontLineSkip(f);
	if (*lh < 4) *lh = 4;
	return f;
}

static void Guide_substr(const char* line, int hcol, int cols, char* out, int outsz) {
	const char* p = line;
	for (int k = 0; k < hcol && *p; k++) { p++; while (((unsigned char)*p & 0xC0) == 0x80) p++; }
	int o = 0, c = 0;
	while (*p && c < cols) {
		do { if (o < outsz - 1) out[o++] = *p; p++; } while (((unsigned char)*p & 0xC0) == 0x80);
		c++;
	}
	out[o] = 0;
}

// small round button (antialiased) with its letter, same size as the hint text
static void Guide_circle(int x, int y, int d, Uint8 r, Uint8 g, Uint8 b) {
	SDL_Surface* c = SDL_CreateRGBSurfaceWithFormat(0, d, d, 32, SDL_PIXELFORMAT_ARGB8888);
	if (!c) return;
	SDL_LockSurface(c);
	for (int py = 0; py < d; py++) {
		Uint32* row = (Uint32*)((Uint8*)c->pixels + py * c->pitch);
		for (int px = 0; px < d; px++) {
			int hit = 0;
			for (int sy = 0; sy < 4; sy++) for (int sx = 0; sx < 4; sx++) {
				int dx = (px * 4 + sx) * 2 + 1 - d * 4, dy = (py * 4 + sy) * 2 + 1 - d * 4; // 8 sub-units per pixel, centred
				if (dx * dx + dy * dy <= d * 4 * d * 4) hit++;
			}
			row[px] = ((Uint32)(hit * 255 / 16) << 24) | ((Uint32)r << 16) | ((Uint32)g << 8) | b;
		}
	}
	SDL_UnlockSurface(c);
	SDL_SetSurfaceBlendMode(c, SDL_BLENDMODE_BLEND);
	SDL_BlitSurface(c, NULL, screen, &(SDL_Rect){ x, y });
	SDL_FreeSurface(c);
}

static int Guide_hintD(void) { return TTF_FontHeight(font.tiny); }

static int Guide_hintW(const char* hint) {
	int w = 0;
	TTF_SizeUTF8(font.tiny, hint, &w, NULL);
	return Guide_hintD() + SCALE1(4) + w;
}
static int Guide_hint(int x, int y, const char* hint, char* button) {
	int d = Guide_hintD();
	Guide_circle(x, y, d, 0xFF, 0xFF, 0xFF);
	SDL_Surface* t = TTF_RenderUTF8_Blended(font.tiny, button, COLOR_BUTTON_TEXT);
	if (t) { SDL_BlitSurface(t, NULL, screen, &(SDL_Rect){ x + (d - t->w) / 2, y + (d - t->h) / 2 }); SDL_FreeSurface(t); }
	t = TTF_RenderUTF8_Blended(font.tiny, hint, COLOR_WHITE);
	if (t) { SDL_BlitSurface(t, NULL, screen, &(SDL_Rect){ x + d + SCALE1(4), y + (d - t->h) / 2 }); SDL_FreeSurface(t); }
	return Guide_hintW(hint);
}

static void Guide_help(void) {
	static const char* rows[][2] = {
		{ "DOWN / UP", "NEXT / PREV LINE" }, { "LEFT / RIGHT", "SIDEWAYS" }, { "L1 / R1", "PAGE" }, { "L2 / R2", "10 PAGES" },
		{ "START", "TEXT SIZE" }, { "X / Y", "START / END" }, { "SELECT", "INDEX" }, { "B", "BACK" },
	};
	int n = 8, lh = TTF_FontLineSkip(font.small) + SCALE1(3);
	int w = screen->w - SCALE1(PADDING * 4), h = n * lh + SCALE1(16);
	SDL_Rect r = { (screen->w - w) / 2, (screen->h - h) / 2, w, h };
	SDL_FillRect(screen, &r, SDL_MapRGB(screen->format, 0x18, 0x18, 0x18));
	for (int i = 0; i < n; i++) {
		SDL_Surface* a = TTF_RenderUTF8_Blended(font.small, rows[i][0], COLOR_WHITE);
		SDL_Surface* b = TTF_RenderUTF8_Blended(font.small, rows[i][1], COLOR_GRAY);
		int y = r.y + SCALE1(8) + i * lh;
		if (a) { SDL_BlitSurface(a, NULL, screen, &(SDL_Rect){ r.x + SCALE1(14), y }); SDL_FreeSurface(a); }
		if (b) { SDL_BlitSurface(b, NULL, screen, &(SDL_Rect){ r.x + w / 2, y }); SDL_FreeSurface(b); }
	}
}

/* ---------- cursor: the line being read ---------- */
#define GUIDE_CUR_BG    12, 36, 20     // faint band behind the line
#define GUIDE_CUR_GREEN 30, 120, 60    // same green as the "ADDED" tags of the Player
#define GUIDE_MARK      190, 120, 20   // amber: the word where you stopped reading after a sideways move

static int Guide_blank(const GuideDoc* g, int i) {
	const char* p = g->text + g->off[i];
	while (*p == ' ') p++;
	return !*p;
}

// move the cursor `step` lines in direction dir (+1 / -1), landing on a line that has text
static int Guide_move(const GuideDoc* g, int c, int dir, int step) {
	int n = g->n, t = c + dir * step;
	if (t < 0) t = 0;
	if (t > n - 1) t = n - 1;
	int k = t;
	while (k >= 0 && k < n && Guide_blank(g, k)) k += dir;
	if (k < 0 || k >= n) { k = t; while (k >= 0 && k < n && Guide_blank(g, k)) k -= dir; }
	if (k < 0 || k >= n) return c;
	return k;
}

// first line of the page so that the cursor keeps `m` lines of margin above and below (inside the document limits)
static int Guide_fixTop(int top, int cur, int vis, int n, int m) {
	int maxtop = n > vis ? n - vis : 0;
	if (cur < top + m) top = cur - m;
	if (cur > top + vis - 1 - m) top = cur - (vis - 1 - m);
	if (top > maxtop) top = maxtop;
	if (top < 0) top = 0;
	return top;
}

// page up / down: the page moves and the cursor keeps its row on the page
static void Guide_page(const GuideDoc* g, int* top, int* cur, int dir, int lines, int vis, int m) {
	int n = g->n, maxtop = n > vis ? n - vis : 0, ot = *top;
	int nt = ot + dir * lines;
	if (nt > maxtop) nt = maxtop;
	if (nt < 0) nt = 0;
	if (nt != ot) {
		*cur += nt - ot;
		if (*cur < 0) *cur = 0;
		if (*cur > n - 1) *cur = n - 1;
		*cur = Guide_move(g, *cur, dir, 0);
	}
	else *cur = dir < 0 ? Guide_move(g, 0, 1, 0) : Guide_move(g, n - 1, -1, 0); // already at the end: the cursor goes to the edge
	*top = Guide_fixTop(nt, *cur, vis, n, m);
}

static void Guide_firstWord(const char* line, int* s, int* e) {
	int c = 0;
	const char* p = line;
	while (*p == ' ') { p++; c++; }
	*s = c;
	while (*p && *p != ' ') { do p++; while (((unsigned char)*p & 0xC0) == 0x80); c++; }
	*e = c;
	if (*e > *s + 16) *e = *s + 16; // ASCII art: do not paint a whole row
}

// words of a line as [start, end) in character columns
static int Guide_words(const char* line, int* ws, int* we, int max) {
	int n = 0, c = 0, start = -1;
	for (const char* p = line; ; p++) {
		if (*p && ((unsigned char)*p & 0xC0) == 0x80) continue;
		if (*p && *p != ' ') { if (start < 0) start = c; }
		else if (start >= 0) { if (n < max) { ws[n] = start; we[n] = c; n++; } start = -1; }
		if (!*p) break;
		c++;
	}
	return n;
}

// last word that is fully inside the view [hcol, hcol + vcols)
static int Guide_lastVisible(const char* line, int hcol, int vcols, int* s, int* e) {
	int ws[128], we[128], nw = Guide_words(line, ws, we, 128), pick = -1;
	for (int k = 0; k < nw; k++) if (ws[k] >= hcol && we[k] <= hcol + vcols) pick = k;
	if (pick < 0) return 0;
	*s = ws[pick]; *e = we[pick];
	return 1;
}

static int Guide_lineCols(const char* line) {
	int c = 0, last = 0;
	for (const char* p = line; *p; p++) {
		if (((unsigned char)*p & 0xC0) == 0x80) continue;
		c++;
		if (*p != ' ') last = c;
	}
	return last;
}

/* ---------- the reader ---------- */
static void Guide_read(const char* path, const char* key, const char* title) {
	GuideDoc doc;
	if (!Guide_load(path, &doc)) { Menu_message("Could not read the guide.", (char*[]){ "B", "BACK", NULL }); return; }
	if (access(GUIDE_FONT_FILE, F_OK) != 0) {
		Guide_free(&doc);
		Menu_message("Font missing:\n.system/res/mono.ttf", (char*[]){ "B", "BACK", NULL });
		return;
	}
	int mleft = SCALE1(6), avail = screen->w - 2 * mleft;
	int level = Guide_sizeLoad();
	int cw = 8, lh = 16;
	TTF_Font* f = Guide_openFont(level, avail, &cw, &lh);
	if (!f) { Guide_free(&doc); Menu_message("Could not open the font.", (char*[]){ "B", "BACK", NULL }); return; }

	int vcols = avail / cw; // columns fully visible (can be a bit more than the nominal ones)
	int top_y = SCALE1(4);
	int pill_h = TTF_FontHeight(font.tiny) + SCALE1(8); // footer: title, percentage and the hints (B) BACK (A) HELP
	int foot = pill_h + SCALE1(5);
	int vis = (screen->h - top_y - foot) / lh;
	if (vis < 1) vis = 1;
	int m = vis > 11 ? 5 : (vis - 1) / 2;
	int cur = 0, top = 0, hcol = 0;
	Guide_posLoad(key, &cur, &hcol);
	if (cur > doc.n - 1) cur = doc.n - 1;
	if (cur < 0) cur = 0;
	top = Guide_fixTop(cur - vis / 2, cur, vis, doc.n, m);

	int idx = 0, isel = 0, itop = 0, ihold = 0, gi_ready = 0; // index (table of contents) panel
	TTF_Font* fi = NULL;
	int icw = 8, ilh = 16, irows = 1, icols = 60;
	int ipx = SCALE1(8), ipy = SCALE1(6), ipad = SCALE1(8);
	int ipw = screen->w - 2 * ipx, iph = screen->h - foot - ipy - SCALE1(4);
	int mk_on = 0, mk_s = 0, mk_e = 0; // marker: word where the last sideways move left off
	PWR_disableAutosleep(); // reading counts as playing: no automatic sleep (manual sleep with the power button still works)
	int dirty = 1, done = 0, hold = 0, help = 0, pos_dirty = 0;
	uint32_t last_save = SDL_GetTicks();
	SDL_Color ink = { 0xDD, 0xDD, 0xDD, 255 };

	while (!done) {
		GFX_startFrame();
		PAD_poll();

		if (idx) {
			int up = PAD_justRepeated(BTN_UP), dn = PAD_justRepeated(BTN_DOWN), old = isel, ot = itop;
			if ((up || dn) && gi_n) {
				ihold++;
				isel = Gi_move(isel, dn ? 1 : -1, ihold < 10 ? 1 : (ihold < 30 ? 3 : 8));
			}
			else if (!PAD_isPressed(BTN_UP) && !PAD_isPressed(BTN_DOWN)) ihold = 0;
			if (gi_n) {
				if (PAD_justRepeated(BTN_L1)) isel = Gi_move(isel, -1, irows > 1 ? irows - 1 : 1);
				else if (PAD_justRepeated(BTN_R1)) isel = Gi_move(isel, 1, irows > 1 ? irows - 1 : 1);
				else if (PAD_justPressed(BTN_X)) isel = Gi_step(0, 1) < 0 ? isel : Gi_step(0, 1);
				else if (PAD_justPressed(BTN_Y)) isel = Gi_step(gi_n - 1, -1) < 0 ? isel : Gi_step(gi_n - 1, -1);
				itop = Gi_fixTop(isel, itop, irows);
			}
			if (isel != old || itop != ot) dirty = 1;
			if (PAD_justPressed(BTN_A) && gi_n) { // go to the section
				cur = Guide_move(&doc, gi_e[isel].line, 1, 0);
				hcol = 0; mk_on = 0;
				top = Guide_fixTop(cur - m, cur, vis, doc.n, m);
				pos_dirty = 1; idx = 0; dirty = 1;
			}
			else if (PAD_justPressed(BTN_A) || PAD_justPressed(BTN_B) || PAD_justPressed(BTN_SELECT)) { idx = 0; dirty = 1; }
			if (!idx && fi) { TTF_CloseFont(fi); fi = NULL; }
		}
		else if (help) {
			if (PAD_justPressed(BTN_A) || PAD_justPressed(BTN_B) || PAD_justPressed(BTN_START)) { help = 0; dirty = 1; }
		}
		else {
			int up = PAD_justRepeated(BTN_UP), dn = PAD_justRepeated(BTN_DOWN);
			int old_cur = cur, old_top = top, old_hcol = hcol;
			int page = vis > 2 ? vis - 2 : 1;
			if (up || dn) {
				hold++;
				int step = hold < 10 ? 1 : (hold < 30 ? 3 : 8);
				cur = Guide_move(&doc, cur, dn ? 1 : -1, step);
				top = Guide_fixTop(top, cur, vis, doc.n, m);
			}
			else if (!PAD_isPressed(BTN_UP) && !PAD_isPressed(BTN_DOWN)) hold = 0;
			if (PAD_justRepeated(BTN_L1)) Guide_page(&doc, &top, &cur, -1, page, vis, m);
			else if (PAD_justRepeated(BTN_R1)) Guide_page(&doc, &top, &cur, 1, page, vis, m);
			else if (PAD_justRepeated(BTN_L2)) Guide_page(&doc, &top, &cur, -1, 10 * page, vis, m);
			else if (PAD_justRepeated(BTN_R2)) Guide_page(&doc, &top, &cur, 1, 10 * page, vis, m);
			else if (PAD_justPressed(BTN_X)) { cur = Guide_move(&doc, 0, 1, 0); top = Guide_fixTop(0, cur, vis, doc.n, m); }
			else if (PAD_justPressed(BTN_Y)) { cur = Guide_move(&doc, doc.n - 1, -1, 0); top = Guide_fixTop(doc.n, cur, vis, doc.n, m); }

			if (cur != old_cur) { hcol = 0; mk_on = 0; } // new line: the view goes back to its start
			{
				const char* ln = doc.text + doc.off[cur];
				int cols = vcols, lcols = Guide_lineCols(ln);
				int lmax = lcols > cols ? lcols - cols : 0;
				int ws[128], we[128];
				if (PAD_justRepeated(BTN_RIGHT) && hcol < lmax) {
					// the last word fully visible goes to the left edge (and is marked), so the eye knows where to continue
					int ls, le;
					if (Guide_lastVisible(ln, hcol, cols, &ls, &le) && ls > hcol) { hcol = ls; mk_s = ls; mk_e = le; mk_on = 1; }
					else { hcol += cols * 2 / 3; mk_on = 0; }
				}
				else if (PAD_justRepeated(BTN_LEFT) && hcol > 0) {
					// the first word visible goes to the right edge (and is marked)
					int nw = Guide_words(ln, ws, we, 128), pick = -1;
					for (int k = 0; k < nw; k++) if (ws[k] >= hcol) { pick = k; break; }
					if (pick >= 0 && we[pick] - cols < hcol) { hcol = we[pick] - cols; mk_s = ws[pick]; mk_e = we[pick]; mk_on = 1; }
					else { hcol -= cols * 2 / 3; mk_on = 0; }
				}
				if (hcol > lmax) hcol = lmax;
				if (hcol < 0) hcol = 0;
				if (hcol == 0) mk_on = 0;
			}
			if (cur != old_cur || top != old_top || hcol != old_hcol) { dirty = 1; pos_dirty = 1; }

			if (PAD_justPressed(BTN_START)) { // text size
				level = (level + 1) % GUIDE_LEVELS;
				Guide_sizeSave(level);
				TTF_CloseFont(f);
				f = Guide_openFont(level, avail, &cw, &lh);
				if (!f) { level = 2; f = Guide_openFont(level, avail, &cw, &lh); }
				if (!f) break;
				vis = (screen->h - top_y - foot) / lh;
				if (vis < 1) vis = 1;
				m = vis > 11 ? 5 : (vis - 1) / 2;
				top = Guide_fixTop(top, cur, vis, doc.n, m);
				{
					vcols = avail / cw;
					int lc = Guide_lineCols(doc.text + doc.off[cur]) - vcols;
					if (lc < 0) lc = 0;
					if (hcol > lc) hcol = lc;
				}
				mk_on = 0;
				dirty = 1; pos_dirty = 1;
			}
			else if (PAD_justPressed(BTN_SELECT)) { // index
				if (!gi_ready) { Gi_build(doc.text, doc.off, doc.n); gi_ready = 1; }
				fi = Guide_openFont(3, ipw - 2 * ipad, &icw, &ilh);
				if (fi) {
					icols = (ipw - 2 * ipad) / icw;
					irows = (iph - 2 * ipad - (Guide_hintD() + SCALE1(6))) / ilh;
					if (irows < 1) irows = 1;
					ihold = 0;
					isel = gi_n ? Gi_current(cur) : 0;
					itop = gi_n ? Gi_fixTop(isel, 0, irows) : 0;
					if (gi_n && isel > itop + irows / 2) itop = Gi_fixTop(isel, isel - irows / 2, irows);
					idx = 1; dirty = 1;
				}
			}
			else if (PAD_justPressed(BTN_A)) { help = 1; dirty = 1; }
			else if (PAD_justPressed(BTN_B)) done = 1;
		}

		PWR_update(&dirty, NULL, Menu_beforeSleep, Menu_afterSleep);
		if (Mu_hookWake(screen, &dirty)) continue;

		if (pos_dirty && SDL_GetTicks() - last_save > 2000) {
			Guide_posSave(key, cur, hcol);
			pos_dirty = 0; last_save = SDL_GetTicks();
		}

		if (dirty) {
			GFX_clear(screen);
			char buf[1024];
			int cols_vis = avail / cw + 1;
			for (int j = 0; j < vis && top + j < doc.n; j++) {
				const char* ln = doc.text + doc.off[top + j];
				int y = top_y + j * lh;
				if (top + j == cur) {
					SDL_FillRect(screen, &(SDL_Rect){ 0, y, screen->w, lh }, SDL_MapRGB(screen->format, GUIDE_CUR_BG));
					SDL_FillRect(screen, &(SDL_Rect){ 0, y, SCALE1(3), lh }, SDL_MapRGB(screen->format, GUIDE_CUR_GREEN));
					int ws, we;
					Guide_firstWord(ln, &ws, &we);
					if (we > hcol && we > ws) {
						int x0 = ws > hcol ? ws - hcol : 0;
						SDL_FillRect(screen, &(SDL_Rect){ mleft + x0 * cw - 1, y, (we - hcol - x0) * cw + 2, lh }, SDL_MapRGB(screen->format, GUIDE_CUR_GREEN));
					}
					int ls, le, has_last = 0;
					if (Guide_lineCols(ln) > hcol + vcols && Guide_lastVisible(ln, hcol, vcols, &ls, &le)) has_last = 1;
					for (int pass = 0; pass < 2; pass++) { // 0: word where the last sideways move left off, 1: last word in view
						int s0, e0;
						if (pass == 0) { if (!mk_on || (has_last && mk_s == ls)) continue; s0 = mk_s; e0 = mk_e; }
						else { if (!has_last) continue; s0 = ls; e0 = le; }
						int me = e0 > s0 + 16 ? s0 + 16 : e0;
						if (me > hcol && s0 < hcol + cols_vis) {
							int x0 = s0 > hcol ? s0 - hcol : 0;
							SDL_FillRect(screen, &(SDL_Rect){ mleft + x0 * cw - 1, y, (me - hcol - x0) * cw + 2, lh }, SDL_MapRGB(screen->format, GUIDE_MARK));
						}
					}
				}
				Guide_substr(ln, hcol, cols_vis, buf, sizeof(buf));
				const char* p = buf;
				while (*p == ' ') p++;
				if (!*p) continue;
				SDL_Surface* t = TTF_RenderUTF8_Blended(f, buf, top + j == cur ? (SDL_Color){ 255, 255, 255, 255 } : ink);
				if (t) { SDL_BlitSurface(t, NULL, screen, &(SDL_Rect){ mleft, y }); SDL_FreeSurface(t); }
			}

			// footer: progress bar, name, position
			int pct = doc.n > 1 ? (int)((long long)cur * 100 / (doc.n - 1)) : 100;
			int bar_y = screen->h - SCALE1(2);
			SDL_FillRect(screen, &(SDL_Rect){ 0, bar_y, screen->w, SCALE1(2) }, SDL_MapRGB(screen->format, 0x33, 0x33, 0x33));
			SDL_FillRect(screen, &(SDL_Rect){ 0, bar_y, screen->w * pct / 100, SCALE1(2) }, SDL_MapRGB(screen->format, 0xFF, 0xFF, 0xFF));
			char right[64];
			snprintf(right, sizeof(right), "%d%%", pct);
			int rw = 0, rh = 0; TTF_SizeUTF8(font.tiny, right, &rw, &rh);
			int gap = SCALE1(8);
			int pad = SCALE1(8);
			int hint_w = pad * 2 + Guide_hintW("BACK") + gap + Guide_hintW("HELP");
			SDL_Rect hp = { screen->w - mleft - hint_w, screen->h - foot + SCALE1(1), hint_w, pill_h };
			GFX_blitPillTint(screen, &hp, TRIAD_DARK_GRAY);
			int hy = hp.y + (pill_h - Guide_hintD()) / 2;
			int hx = hp.x + pad;
			hx += Guide_hint(hx, hy, "BACK", "B") + gap;
			Guide_hint(hx, hy, "HELP", "A");
			int ty = hp.y + (pill_h - rh) / 2;
			int rx = hp.x - SCALE1(10) - rw;
			char shown[200];
			GFX_truncateText(font.tiny, title, shown, rx - mleft - SCALE1(10), 0);
			SDL_Surface* t = TTF_RenderUTF8_Blended(font.tiny, shown, COLOR_GRAY);
			if (t) { SDL_BlitSurface(t, NULL, screen, &(SDL_Rect){ mleft, ty }); SDL_FreeSurface(t); }
			t = TTF_RenderUTF8_Blended(font.tiny, right, COLOR_GRAY);
			if (t) { SDL_BlitSurface(t, NULL, screen, &(SDL_Rect){ rx, ty }); SDL_FreeSurface(t); }

			if (idx && fi) {
				SDL_Rect pr = { ipx, ipy, ipw, iph };
				SDL_FillRect(screen, &pr, SDL_MapRGB(screen->format, 0x18, 0x18, 0x18));
				int hint_y = ipy + iph - ipad - Guide_hintD();
				if (!gi_n) {
					SDL_Surface* t = TTF_RenderUTF8_Blended(font.small, "No index found in this guide.", COLOR_GRAY);
					if (t) { SDL_BlitSurface(t, NULL, screen, &(SDL_Rect){ ipx + (ipw - t->w) / 2, ipy + iph / 2 - t->h }); SDL_FreeSurface(t); }
				}
				for (int j = 0; j < irows && gi_n && itop + j < gi_n; j++) {
					const GiEntry* e = &gi_e[itop + j];
					int y = ipy + ipad + j * ilh;
					char line[160], shown[1024];
					snprintf(line, sizeof(line), "%*s%s", e->level * 2, "", e->title);
					Guide_substr(line, 0, icols, shown, sizeof(shown));
					SDL_Color col = e->head ? (SDL_Color){ 0xB4, 0x78, 0x14, 255 } : (SDL_Color){ 0xCC, 0xCC, 0xCC, 255 };
					if (itop + j == isel) {
						SDL_FillRect(screen, &(SDL_Rect){ ipx + SCALE1(3), y, ipw - SCALE1(6), ilh }, SDL_MapRGB(screen->format, GUIDE_CUR_BG));
						SDL_FillRect(screen, &(SDL_Rect){ ipx + SCALE1(3), y, SCALE1(3), ilh }, SDL_MapRGB(screen->format, GUIDE_CUR_GREEN));
						col = (SDL_Color){ 255, 255, 255, 255 };
					}
					SDL_Surface* t = shown[0] ? TTF_RenderUTF8_Blended(fi, shown, col) : NULL;
					if (t) { SDL_BlitSurface(t, NULL, screen, &(SDL_Rect){ ipx + ipad, y }); SDL_FreeSurface(t); }
				}
				{
					char cnt[48];
					int sel_no = 0, tot = 0;
					for (int q = 0; q < gi_n; q++) if (!gi_e[q].head) { tot++; if (q <= isel) sel_no = tot; }
					snprintf(cnt, sizeof(cnt), gi_n ? "INDEX  %d/%d" : "INDEX", sel_no, tot);
					SDL_Surface* t = TTF_RenderUTF8_Blended(font.tiny, cnt, COLOR_GRAY);
					if (t) { SDL_BlitSurface(t, NULL, screen, &(SDL_Rect){ ipx + ipad, hint_y + (Guide_hintD() - t->h) / 2 }); SDL_FreeSurface(t); }
					int gap = SCALE1(10);
					int wgo = gi_n ? Guide_hintW("GO") : 0, wb = Guide_hintW("BACK");
					int x = ipx + ipw - ipad - wb - (gi_n ? wgo + gap : 0);
					if (gi_n) x += Guide_hint(x, hint_y, "GO", "A") + gap;
					Guide_hint(x, hint_y, "BACK", "B");
				}
			}
			if (help) Guide_help();
			GFX_flip(screen);
			dirty = 0;
		}
		else GFX_sync();

		hdmimon();
	}
	Guide_posSave(key, cur, hcol);
	PWR_enableAutosleep(); // the menus that open the reader have it on
	if (fi) TTF_CloseFont(fi);
	TTF_CloseFont(f);
	Guide_free(&doc);
}

static void Guide_open(int i) {
	char path[MAX_PATH], key[MAX_PATH + 16];
	snprintf(path, sizeof(path), "%s/%s", guide_tag_dir, guide_names[i]);
	snprintf(key, sizeof(key), "%s/%s", (char*)core.tag, guide_names[i]);
	Guide_read(path, key, guide_labels[i]);
}

static int Guide_pick(MenuList* list, int i) {
	Guide_open(i);
	return MENU_CALLBACK_NOP;
}

static MenuItem guide_items[GUIDE_MAX + 1];
static MenuList guide_list = { .type = MENU_LIST, .items = guide_items };

static int OptionGuide_openMenu(MenuList* list, int i) {
	Guide_find();
	if (guide_n == 0) {
		char msg[900];
		snprintf(msg, sizeof(msg), "No guide found.\n\nPut it in:\nGuides/%s/\nnamed like the game:\n%s.txt", (char*)core.tag, guide_base);
		Menu_message(msg, (char*[]){ "B", "BACK", NULL });
		return MENU_CALLBACK_NOP;
	}
	if (guide_n == 1) { Guide_open(0); return MENU_CALLBACK_NOP; }
	memset(guide_items, 0, sizeof(guide_items));
	for (int k = 0; k < guide_n; k++) { guide_items[k].name = guide_labels[k]; guide_items[k].on_confirm = Guide_pick; }
	guide_list.max_width = 0;
	Menu_options(&guide_list);
	return MENU_CALLBACK_NOP;
}

#endif
