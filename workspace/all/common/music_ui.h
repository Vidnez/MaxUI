// music_ui.h: Mini Player, Player, Pantalla de bloqueo, Library y Queue. Compartido por minui.c y minarch.c.
// El que lo incluye define antes (opcionales): MU_CLOCK(s), MU_BEFORE_SLEEP, MU_AFTER_SLEEP, MU_MUTE(on), MU_UNLOCK_SOUND(), MU_KEEPALIVE_EXTRA
#ifndef MUSIC_UI_H
#define MUSIC_UI_H
#ifndef MU_CLOCK
#define MU_CLOCK(s) ((void)0)
#endif
#ifndef MU_BEFORE_SLEEP
#define MU_BEFORE_SLEEP NULL
#endif
#ifndef MU_AFTER_SLEEP
#define MU_AFTER_SLEEP NULL
#endif
#ifndef MU_NAVMASK
#define MU_NAVMASK(m) ((void)0)
#endif
extern int GFX_transitionOn(void); // api.c
#ifndef MU_MUTE
#define MU_MUTE(on) ((void)0)
#endif
#ifndef MU_UNLOCK_SOUND
#define MU_UNLOCK_SOUND() ((void)0)
#endif
#ifdef MU_REDUCED
#define MU_FULL_OK 0
#else
#define MU_FULL_OK 1
#endif
#ifndef MU_MENU_BAR_BG
#define MU_MENU_BAR_BG -1 // capsulas de la barra: -1 = #202420, el gris de las capsulas de los hints; minarch usa 0 = negro en su menu
#endif
static int mu_btn_bg = -1; // -1 = #202420 (como las capsulas de los hints); >= 0 = gris fijo
#ifndef MU_CLICK
#define MU_CLICK() ((void)0)
#endif
#ifndef MU_KEEPALIVE_EXTRA
#define MU_KEEPALIVE_EXTRA 0
#endif
#include <spawn.h>
#include <signal.h>
#include <sys/stat.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
/* ======================= Reproductor de musica ======================= */
#define MU_CMD     "/tmp/musicd.cmd"
#define MU_STATUS  "/tmp/musicd.status"
#define MU_PID     "/tmp/musicd.pid"
#define MU_WOKE    "/tmp/musicd.woke"
#define MU_ROOT    SDCARD_PATH "/Music"
#define MU_QFILE   SHARED_USERDATA_PATH "/music/queue.txt"
#define MU_LIBFILE SHARED_USERDATA_PATH "/music/library.txt"
#define MU_SCAN    "/tmp/musicd.scan"
#define MU_LIST    "/tmp/musicd.list"
#define MU_BOOKS_ROOT SDCARD_PATH "/Audiobooks"
#define MU_BOOKS_POS  SHARED_USERDATA_PATH "/music/audiobooks.txt"
#define MU_BOOKS_META SHARED_USERDATA_PATH "/music/audiobooks_meta.txt" // written by musicd: path, mtime, size, book, author, chapter, duration

typedef struct {
	int ok, playing, paused, shuffle, repeat, count, idx, book, speed, pos, dur;
	char artist[192], album[192], title[192], cover[128], path[400];
} MuSt;
static MuSt mu;
static unsigned long mu_next_poll = 0;
static unsigned long mu_anim_until = 0;
static int mu_anim_pending = 0;
static int mu_anim_ms = 50;
static int mu_vis = 0;   // 0 = cover art, 1..6 = visualizer style (SELECT cycles)
static int mu_vis_live(void);
static int mu_wantpos = 0;
static SDL_Surface* mu_bg = NULL; // when set (minarch menu), the Mini Player is drawn over this picture (the game) instead of over the screen as it is
static SDL_Surface* mu_cov = NULL;
static char mu_cov_key[400] = "";
static SDL_Surface* mu_screen = NULL;
static unsigned long mu_flash_until = 0;
static int mu_flash_idx = -1;
extern void (*PWR_wakeHook)(void);

static void Mu_read(MuSt* s) {
	memset(s, 0, sizeof(*s));
	s->idx = -1;
	FILE* f = fopen(MU_STATUS, "r");
	if (!f) return;
	char ln[600];
	while (fgets(ln, sizeof(ln), f)) {
		size_t n = strlen(ln);
		while (n && (ln[n-1]=='\n' || ln[n-1]=='\r')) ln[--n] = 0;
		char* v = strchr(ln, '=');
		if (!v) continue;
		*v++ = 0;
		if (!strcmp(ln, "state")) { s->playing = !strcmp(v, "play"); s->paused = !strcmp(v, "pause"); }
		else if (!strcmp(ln, "shuffle")) s->shuffle = atoi(v);
		else if (!strcmp(ln, "repeat")) s->repeat = atoi(v);
		else if (!strcmp(ln, "count")) s->count = atoi(v);
		else if (!strcmp(ln, "idx")) s->idx = atoi(v);
		else if (!strcmp(ln, "book")) s->book = atoi(v);
		else if (!strcmp(ln, "speed")) s->speed = atoi(v);
		else if (!strcmp(ln, "pos")) s->pos = atoi(v);
		else if (!strcmp(ln, "dur")) s->dur = atoi(v);
		else if (!strcmp(ln, "artist")) snprintf(s->artist, sizeof(s->artist), "%s", v);
		else if (!strcmp(ln, "album")) snprintf(s->album, sizeof(s->album), "%s", v);
		else if (!strcmp(ln, "title")) snprintf(s->title, sizeof(s->title), "%s", v);
		else if (!strcmp(ln, "cover")) snprintf(s->cover, sizeof(s->cover), "%s", v);
		else if (!strcmp(ln, "path")) snprintf(s->path, sizeof(s->path), "%s", v);
	}
	fclose(f);
	s->ok = 1;
}

static void Mu_spawn(void) {
	FILE* f = fopen(MU_PID, "r");
	if (f) {
		int p = 0;
		if (fscanf(f, "%d", &p) != 1) p = 0;
		fclose(f);
		if (p > 1 && kill(p, 0) == 0) return;
	}
	system("'" SYSTEM_PATH "/bin/musicd.elf' '" SHARED_USERDATA_PATH "' '" SYSTEM_PATH "/bin' >/dev/null 2>&1");
	for (int i = 0; i < 20 && access(MU_CMD, F_OK) != 0; i++) usleep(50000);
}

static void Mu_cmd(const char* c) {
	Mu_spawn();
	int fd = open(MU_CMD, O_WRONLY | O_NONBLOCK);
	if (fd < 0) return;
	char b[1300];
	int n = snprintf(b, sizeof(b), "%s\n", c);
	if (write(fd, b, n) < 0) {}
	close(fd);
	mu_next_poll = SDL_GetTicks() + 150;
}

static void Mu_wakeDraw(void);
static void Mu_visLoad(void);
static void Mu_init(SDL_Surface* screen) {
	mu_screen = screen;
	Mu_visLoad(); // sin esto, tras volver de un juego el primer cuadro al despertar usa la caratula (mu_vis=0) en vez del visualizador
	PWR_wakeHook = Mu_wakeDraw;
	unlink(MU_WOKE);
	Mu_spawn();
	Mu_read(&mu);
}

static void Mu_poll(int* dirty) {
	unsigned long now = SDL_GetTicks();
	if (dirty && (now < mu_anim_until || mu_anim_pending)) { // animacion del aviso L2 + R2 (~20 cuadros/s)
		static unsigned long last_anim = 0;
		if (now - last_anim >= mu_anim_ms) { last_anim = now; *dirty = 1; mu_anim_pending = 0; }
	}
	if (dirty && mu_vis > 0 && mu_vis_live()) { // visualizer: ~30 frames per second
		static unsigned long last_vis = 0;
		if (now - last_vis >= 33) { last_vis = now; *dirty = 1; }
	}
	if (now < mu_next_poll) return;
	mu_next_poll = now + 400;
	MuSt t;
	Mu_read(&t);
	MuSt a = t, b = mu;
	if (!mu_wantpos) a.pos = b.pos = 0;
	if (memcmp(&a, &b, sizeof(MuSt))) { mu = t; if (dirty) *dirty = 1; }
}

static int Mu_checkWoke(void) {
	if (!exists(MU_WOKE)) return 0;
	unlink(MU_WOKE);
	return 1;
}

/* ---- dibujo ---- */
static void Mu_fill(SDL_Surface* s, int x, int y, int w, int h, Uint32 c) {
	SDL_FillRect(s, &(SDL_Rect){x, y, w, h}, c);
}
static void Mu_tri(SDL_Surface* s, int x, int y, int w, int h, int dir, Uint32 c) {
	for (int i = 0; i < w; i++) {
		int hh = h - (h * i) / w;
		if (hh < 1) hh = 1;
		int cx = dir > 0 ? x + i : x + w - 1 - i;
		Mu_fill(s, cx, y + (h - hh) / 2, 1, hh, c);
	}
}
static void Mu_line(SDL_Surface* s, int x0, int y0, int x1, int y1, int th, Uint32 c) {
	int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
	int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
	int err = dx + dy;
	for (;;) {
		Mu_fill(s, x0 - th / 2, y0 - th / 2, th, th, c);
		if (x0 == x1 && y0 == y1) break;
		int e2 = 2 * err;
		if (e2 >= dy) { err += dy; x0 += sx; }
		if (e2 <= dx) { err += dx; y0 += sy; }
	}
}

// 0 shuffle, 1 anterior, 2 play/pausa, 3 siguiente, 4 repetir
static void Mu_icon(SDL_Surface* s, int i, int cx, int cy, int h, int selected) {
	Uint32 col = SDL_MapRGB(s->format, selected ? 0 : 255, selected ? 0 : 255, selected ? 0 : 255);
	Uint32 on = SDL_MapRGB(s->format, selected ? 16 : 48, selected ? 128 : 205, selected ? 48 : 96);
	int u = h / 4; // unidad
	int t = SCALE1(2);
	if (mu.book && (i == 0 || i == 1 || i == 3)) { // audiobook: speed, 30 s back, 30 s forward
		SDL_Color tc = selected ? (SDL_Color){0, 0, 0, 255} : (SDL_Color){255, 255, 255, 255};
		if (i == 0) {
			char sp[8];
			int v = mu.speed ? mu.speed : 100;
			snprintf(sp, sizeof(sp), "%d.%dx", v / 100, (v % 100) / 10);
			if (v != 100) tc = selected ? (SDL_Color){16, 128, 48, 255} : (SDL_Color){48, 205, 96, 255};
			SDL_Surface* st = TTF_RenderUTF8_Blended(font.tiny, sp, tc);
			if (st) { SDL_BlitSurface(st, NULL, s, &(SDL_Rect){cx - st->w / 2, cy - st->h / 2}); SDL_FreeSurface(st); }
		}
		else {
			SDL_Surface* nt = TTF_RenderUTF8_Blended(font.tiny, "30", tc);
			int nw = nt ? nt->w : 0;
			int tw2 = u * 3 / 2 + SCALE1(2) + nw;   // triangle + gap + number
			int x0 = cx - tw2 / 2;
			if (i == 1) {
				Mu_tri(s, x0, cy - u * 4 / 5, u * 3 / 2, u * 8 / 5, -1, col);
				if (nt) SDL_BlitSurface(nt, NULL, s, &(SDL_Rect){x0 + u * 3 / 2 + SCALE1(2), cy - nt->h / 2});
			} else {
				if (nt) SDL_BlitSurface(nt, NULL, s, &(SDL_Rect){x0, cy - nt->h / 2});
				Mu_tri(s, x0 + nw + SCALE1(2), cy - u * 4 / 5, u * 3 / 2, u * 8 / 5, 1, col);
			}
			if (nt) SDL_FreeSurface(nt);
		}
		return;
	}
	if (i == 2) {
		if (mu.playing) {
			Mu_fill(s, cx - u * 6 / 5, cy - u, u * 4 / 5 + 1, u * 2, col);
			Mu_fill(s, cx + u * 2 / 5, cy - u, u * 4 / 5 + 1, u * 2, col);
		}
		else Mu_tri(s, cx - u * 2 / 3, cy - u, u * 2, u * 2, 1, col);
	}
	else if (i == 3) {
		Mu_tri(s, cx - u, cy - u * 4 / 5, u * 3 / 2, u * 8 / 5, 1, col);
		Mu_fill(s, cx + u / 2 + 1, cy - u * 4 / 5, t, u * 8 / 5, col);
	}
	else if (i == 1) {
		Mu_tri(s, cx - u / 2 + 1, cy - u * 4 / 5, u * 3 / 2, u * 8 / 5, -1, col);
		Mu_fill(s, cx - u - t, cy - u * 4 / 5, t, u * 8 / 5, col);
	}
	else if (i == 0) {
		Uint32 c = mu.shuffle ? on : col;
		int q = h / 8; if (q < 3) q = 3;
		int hw = q * 5 / 2, hh = q * 3 / 2;
		Mu_line(s, cx - hw, cy + hh, cx + hw - q, cy - hh, t, c);
		Mu_line(s, cx - hw, cy - hh, cx + hw - q, cy + hh, t, c);
		Mu_tri(s, cx + hw - q, cy - hh - q, q * 3 / 2, q * 2, 1, c);
		Mu_tri(s, cx + hw - q, cy + hh - q, q * 3 / 2, q * 2, 1, c);
	}
	else if (i == 4) {
		Uint32 c = mu.repeat ? on : col;
		int q = h / 8; if (q < 3) q = 3;
		int hw = q * 5 / 2, hh = q * 3 / 2;
		Mu_fill(s, cx - hw, cy - hh, hw * 2, t, c);
		Mu_fill(s, cx - hw, cy + hh - t, hw * 2, t, c);
		Mu_fill(s, cx - hw, cy - hh, t, hh * 2, c);
		Mu_fill(s, cx + hw - t, cy - hh + q, t, hh * 2 - q, c);
		Mu_tri(s, cx + hw - q, cy - hh - q, q * 3 / 2, q * 2, 1, c);
		if (mu.repeat == 2) {
			SDL_Color oc = selected ? (SDL_Color){16, 128, 48, 255} : (SDL_Color){48, 205, 96, 255};
			SDL_Surface* one = TTF_RenderUTF8_Blended(font.tiny, "1", oc);
			if (one) { SDL_BlitSurface(one, NULL, s, &(SDL_Rect){cx - one->w / 2, cy - one->h / 2}); SDL_FreeSurface(one); }
		}
	}
}

// capsula con extremos redondos de cualquier alto (los assets de pill solo sirven con PILL_SIZE)
static void Mu_pill(SDL_Surface* s, int x, int y, int w, int h, Uint32 c) {
	int r = h / 2;
	if (w < h) w = h;
	for (int j = 0; j < h; j++) {
		int dy = abs(2 * j + 1 - h); // 2*|distancia al centro|
		int inset = 0;
		if (dy > 0) {
			int q4 = 4 * r * r - dy * dy; // 4*(r^2 - d^2)
			int sq = 0;
			while ((sq + 1) * (sq + 1) <= (q4 > 0 ? q4 : 0)) sq++; // sqrt entera de 4*(r^2-d^2) = 2*sqrt(...)
			inset = r - (sq + 1) / 2;
			if (inset < 0) inset = 0;
		}
		Mu_fill(s, x + inset, y + j, w - inset * 2, 1, c);
	}
}

static void Mu_buttons(SDL_Surface* s, int x, int y, int w, int h, int gap, int sel, int first, int last) {
	for (int i = first; i <= last; i++) {
		int bx = x + (i - first) * (w + gap);
		int hot = (i == sel) || (i == mu_flash_idx && SDL_GetTicks() < mu_flash_until);
		Mu_pill(s, bx, y, w, h, hot ? SDL_MapRGB(s->format, 255, 255, 255) : (mu_btn_bg < 0 ? SDL_MapRGB(s->format, 0x20, 0x24, 0x20) : SDL_MapRGB(s->format, mu_btn_bg, mu_btn_bg, mu_btn_bg)));
		Mu_icon(s, i, bx + w / 2, y + h / 2, h, hot);
	}
}

static void Mu_text(SDL_Surface* s, TTF_Font* f, const char* str, int x, int y, int maxw, SDL_Color c) {
	if (!str || !str[0] || maxw <= 0) return;
	char out[300];
	snprintf(out, sizeof(out), "%s", str);
	GFX_truncateText(f, str, out, maxw, 0);
	SDL_Surface* t = TTF_RenderUTF8_Blended(f, out, c);
	if (!t) return;
	SDL_BlitSurface(t, NULL, s, &(SDL_Rect){x, y});
	SDL_FreeSurface(t);
}

// barra de capsulas inferior del Home (anterior, play/pausa, siguiente). sel=-1: sin seleccion
// opacidad 0..255 del aviso: sube en 1 s y baja en 1 s, con arranque y frenado suaves
static int Mu_fadeAlpha(void) {
	int t = SDL_GetTicks() % 2000;
	int a = t < 1000 ? t : 2000 - t;
	long x = a; // 0..1000
	long sm = x * x * (3000 - 2 * x) / 1000000; // smoothstep, 0..1000
	return (int)(sm * 255 / 1000);
}
/* ---- capsula "♫ PLAYER" <-> "L2+R2" ---- */
static const unsigned char MU_NOTE_A[2484] = {
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,2,3,2,0,0,0,0,0,2,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,1,3,3,1,0,1,1,1,1,20,50,86,126,107,21,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,1,2,3,1,0,1,1,1,0,13,40,75,113,147,182,202,217,233,172,32,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,2,3,2,0,1,1,1,1,5,29,61,100,134,169,194,211,227,240,251,253,250,252,177,33,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,1,3,3,1,0,1,1,1,1,21,50,88,124,158,189,205,222,236,248,253,252,252,254,254,254,251,253,177,32,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,1,1,0,13,40,74,111,144,178,197,214,230,244,254,253,252,253,254,255,254,254,254,255,255,252,254,177,32,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,6,31,63,100,133,168,193,209,226,241,252,253,252,253,254,255,254,254,254,255,255,255,255,255,255,255,252,254,177,32,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,3,0,82,187,203,221,236,249,254,252,252,254,254,254,254,254,254,255,255,255,255,255,255,255,255,255,255,255,252,254,177,32,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,4,0,122,251,250,252,253,254,255,254,254,254,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,252,254,177,32,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,4,0,123,251,250,254,254,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,254,255,252,254,177,32,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,4,0,123,251,251,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,255,254,253,252,253,255,255,255,252,254,177,32,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,4,0,123,251,251,255,255,255,255,255,255,255,255,255,255,255,254,254,252,252,254,255,254,254,254,255,251,254,252,254,177,32,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,4,0,123,251,251,255,255,255,255,255,255,255,254,253,252,253,255,254,254,254,254,245,223,190,158,123,164,241,249,254,177,32,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,4,0,123,251,251,255,255,254,253,252,253,255,254,254,254,254,251,232,203,169,138,104,76,57,39,19,110,233,249,254,177,32,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,4,0,123,251,251,255,255,255,254,254,254,255,239,213,179,146,114,82,62,43,26,10,2,3,5,2,105,233,249,254,177,32,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,4,0,123,251,251,255,255,245,222,190,156,124,92,68,49,30,14,2,2,3,2,1,0,1,4,2,105,233,249,254,177,32,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,4,0,123,251,249,255,208,109,77,57,38,19,5,1,3,2,1,1,1,2,1,0,0,0,3,1,105,233,249,254,177,32,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,4,0,123,251,247,255,167,18,3,3,3,1,1,1,2,1,1,0,0,0,0,0,0,0,3,1,105,233,249,254,177,32,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,4,0,123,251,247,255,163,11,4,2,2,1,0,0,0,0,0,0,0,0,0,0,0,0,3,1,105,233,249,254,177,32,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,4,0,123,251,247,255,164,10,4,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,3,1,105,233,249,254,177,32,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,4,0,123,251,247,255,164,10,4,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,3,1,105,233,249,254,177,32,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,4,0,123,251,247,255,164,10,4,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,3,1,105,233,249,254,177,32,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,4,0,123,251,247,255,164,10,4,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,3,1,105,233,249,254,177,32,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,4,0,123,251,247,255,164,10,4,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,3,1,105,233,249,254,177,32,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,4,0,123,251,247,255,164,10,4,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,3,1,105,233,249,254,177,32,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,4,0,123,251,247,255,164,10,4,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,3,1,105,233,249,254,177,32,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,4,0,123,251,247,255,164,10,4,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,3,1,105,233,249,254,177,32,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,4,0,123,251,247,255,164,10,4,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,3,1,105,233,249,254,177,32,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,4,0,123,251,247,255,164,10,4,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,3,1,105,233,249,254,177,32,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,4,0,123,251,247,255,164,10,4,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,3,1,105,233,249,254,177,32,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,4,0,123,251,247,255,164,10,4,0,0,0,0,0,0,0,1,2,2,2,2,2,2,1,4,1,105,233,249,254,177,32,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,4,0,123,251,247,255,164,10,4,0,0,0,0,0,1,2,0,1,2,2,2,2,1,0,5,2,105,233,249,254,177,32,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,4,0,123,251,247,255,164,10,4,0,0,0,0,1,0,2,3,25,49,65,67,57,35,10,4,1,107,233,249,254,177,32,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,4,0,123,251,247,255,164,10,4,0,0,0,2,1,6,59,111,155,178,193,195,186,167,131,82,19,103,232,249,254,177,32,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,4,0,123,251,247,255,164,10,4,0,0,1,1,25,111,186,232,252,253,253,253,253,254,243,207,136,147,237,249,254,177,32,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,4,0,123,251,247,255,164,10,4,0,1,1,19,138,228,250,254,255,253,253,253,253,254,254,253,240,223,249,251,253,177,32,
    0,0,0,0,0,0,1,2,2,2,2,2,2,1,4,0,123,251,247,255,164,10,4,0,2,2,113,237,252,253,254,255,255,255,255,255,255,255,253,254,254,255,252,254,177,32,
    0,0,0,0,1,2,1,2,2,2,2,2,2,1,6,1,123,251,247,255,164,10,4,2,1,30,211,252,253,255,255,255,255,255,255,255,255,255,255,254,254,255,251,254,177,32,
    0,0,0,1,1,2,4,27,49,64,64,52,30,6,4,1,125,251,247,255,164,10,4,4,0,85,240,252,255,255,255,255,255,255,255,255,255,255,255,255,254,255,218,159,104,19,
    0,0,2,1,9,64,112,154,177,191,191,179,158,119,71,9,119,251,247,255,164,10,4,4,0,115,242,251,255,255,255,255,255,255,255,255,255,255,255,255,253,254,180,47,15,3,
    0,1,3,29,114,189,236,255,253,253,253,253,254,240,197,115,147,252,248,255,164,10,4,4,0,91,239,251,255,255,255,255,255,255,255,255,255,255,255,255,252,253,153,25,2,0,
    1,2,26,148,235,253,254,254,253,253,253,253,254,255,253,236,219,254,250,255,164,10,4,2,0,37,219,252,253,255,255,255,255,255,255,255,255,255,255,254,252,248,98,13,3,1,
    2,8,125,248,253,252,254,255,255,255,255,255,255,254,253,254,254,255,251,254,163,10,4,1,2,3,127,243,253,253,255,255,255,255,255,255,255,255,253,253,254,180,39,4,1,0,
    3,42,228,254,252,255,255,255,255,255,255,255,255,255,255,254,254,255,250,255,164,10,4,0,2,1,28,157,239,252,254,254,253,253,253,253,254,254,253,251,194,69,9,2,0,0,
    6,100,255,252,255,255,255,255,255,255,255,255,255,255,255,255,254,255,214,157,101,6,3,0,0,1,1,36,129,200,242,252,253,253,253,253,253,250,219,162,70,10,2,0,0,0,
    8,132,254,251,255,255,255,255,255,255,255,255,255,255,255,255,252,255,167,28,15,1,1,0,0,0,2,1,14,75,130,168,193,208,210,201,180,148,97,34,5,2,0,0,0,0,
    6,111,254,251,255,255,255,255,255,255,255,255,255,255,255,255,251,254,137,7,2,0,0,0,0,0,0,2,0,1,12,40,68,84,87,76,53,21,3,1,2,0,0,0,0,0,
    3,54,239,253,253,255,255,255,255,255,255,255,255,255,255,254,252,248,74,5,3,0,0,0,0,0,0,0,1,2,0,1,2,2,2,2,2,1,2,1,0,0,0,0,0,0,
    2,12,153,254,253,253,255,255,255,255,255,255,255,255,253,253,254,175,19,2,1,0,0,0,0,0,0,0,0,0,1,2,2,2,2,2,2,1,0,0,0,0,0,0,0,0,
    2,3,40,179,246,253,254,254,253,253,253,253,254,254,253,251,189,52,3,2,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,1,3,48,148,212,247,253,253,253,253,253,253,250,218,159,59,3,2,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,2,2,20,91,147,182,202,214,215,204,185,154,98,27,2,2,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,2,0,1,14,47,75,91,92,78,51,18,1,1,2,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,1,2,0,0,0,0,0,0,0,0,2,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
};
#define MU_NOTE_W 46
#define MU_NOTE_H 54

// MaxUI Options > Player Hint: Enable (predeterminado) / Disable. El archivo player_hint_off existe = Disable
#define MU_HINT_FLAG SHARED_USERDATA_PATH "/player_hint_off"
static unsigned long mu_hint_at = 0;
static int mu_hint_on = 1;
static int Mu_hintOn(void) {
	unsigned long now = SDL_GetTicks();
	if (!mu_hint_at || now - mu_hint_at > 1000) { mu_hint_at = now ? now : 1; mu_hint_on = access(MU_HINT_FLAG, F_OK) != 0; }
	return mu_hint_on;
}
// cambia el archivo y el valor guardado al mismo tiempo (sin esperar el segundo de cache)
static void Mu_hintSet(int on) {
	mu_hint_on = on;
	mu_hint_at = SDL_GetTicks() ? SDL_GetTicks() : 1;
	if (on) unlink(MU_HINT_FLAG);
	else { FILE* f = fopen(MU_HINT_FLAG, "w"); if (f) { fputs("1\n", f); fclose(f); } }
}
/* icono de la nota de la hoja de assets (solo la mascara alfa, blanca), reducido con promedio de area */
static SDL_Surface* Mu_noteIcon(int h) {
	static SDL_Surface* c = NULL; static int ch = 0;
	if (c && ch == h) return c;
	if (c) { SDL_FreeSurface(c); c = NULL; }
	int w = h * MU_NOTE_W / MU_NOTE_H; if (w < 1) w = 1;
	c = SDL_CreateRGBSurfaceWithFormat(0, w, h, 32, SDL_PIXELFORMAT_ARGB8888);
	if (!c) return NULL;
	ch = h;
	Uint32* px = (Uint32*)c->pixels;
	for (int y = 0; y < h; y++) {
		int sy0 = y * MU_NOTE_H / h, sy1 = (y + 1) * MU_NOTE_H / h; if (sy1 <= sy0) sy1 = sy0 + 1;
		for (int x = 0; x < w; x++) {
			int sx0 = x * MU_NOTE_W / w, sx1 = (x + 1) * MU_NOTE_W / w; if (sx1 <= sx0) sx1 = sx0 + 1;
			int sum = 0, n = 0;
			for (int sy = sy0; sy < sy1 && sy < MU_NOTE_H; sy++) for (int sx = sx0; sx < sx1 && sx < MU_NOTE_W; sx++) { sum += MU_NOTE_A[sy * MU_NOTE_W + sx]; n++; }
			Uint32 a = n ? sum / n : 0;
			px[y * (c->pitch / 4) + x] = (a << 24) | 0x00FFFFFF;
		}
	}
	SDL_SetSurfaceBlendMode(c, SDL_BLENDMODE_BLEND);
	return c;
}
// PLAYER fijo 10 s; luego (4 s): PLAYER 100->0, L2+R2 0->100, 100->0, PLAYER 0->100; y otra vez 10 s
#define MU_HINT_HOLD 10000
static void Mu_capsPhase(int* which, int* alpha) {
	static unsigned long epoch = 0, last = 0;
	unsigned long now = SDL_GetTicks();
	if (!last || now - last > 1000) epoch = now; // al volver a la pantalla se cuentan otros 10 s
	last = now;
	unsigned long t = (now - epoch) % (MU_HINT_HOLD + 4000);
	if (t < MU_HINT_HOLD) { *which = 0; *alpha = 255; mu_anim_ms = 250; return; } // en espera basta redibujar poco
	mu_anim_ms = 50;
	t -= MU_HINT_HOLD;
	int seg = t / 1000;
	long x = t % 1000, sm = x * x * (3000 - 2 * x) / 1000000, a;
	int w;
	if (seg == 0) { w = 0; a = 1000 - sm; }
	else if (seg == 1) { w = 1; a = sm; }
	else if (seg == 2) { w = 1; a = 1000 - sm; }
	else { w = 0; a = sm; }
	*which = w; *alpha = (int)(a * 255 / 1000);
}
// capsula del tamaño justo de "♫ PLAYER"
static void Mu_drawCaps(SDL_Surface* s) {
	int h = SCALE1(20), y = SCALE1(327), pad = SCALE1(7), gap = SCALE1(4);
	SDL_Surface* tp = TTF_RenderUTF8_Blended(font.tiny, "PLAYER", COLOR_WHITE);
	SDL_Surface* tl = TTF_RenderUTF8_Blended(font.tiny, "L2+R2", COLOR_WHITE);
	if (!tp || !tl) { if (tp) SDL_FreeSurface(tp); if (tl) SDL_FreeSurface(tl); return; }
	SDL_Surface* ic = Mu_noteIcon(tp->h);
	int iw = ic ? ic->w : 0;
	int cw = pad * 2 + iw + gap + tp->w;
	int x = (s->w - cw) / 2;
	int which, alpha;
	Mu_capsPhase(&which, &alpha);
	{ // la capsula tambien aparece y desaparece con la misma opacidad que el contenido
		Uint8 pr, pg, pb;
		SDL_GetRGB((mu_btn_bg < 0 ? SDL_MapRGB(s->format, 0x20, 0x24, 0x20) : SDL_MapRGB(s->format, mu_btn_bg, mu_btn_bg, mu_btn_bg)), s->format, &pr, &pg, &pb);
		SDL_Surface* bg = SDL_CreateRGBSurfaceWithFormat(0, cw, h, 32, SDL_PIXELFORMAT_ARGB8888);
		if (bg) {
			SDL_FillRect(bg, NULL, 0);
			Mu_pill(bg, 0, 0, cw, h, SDL_MapRGBA(bg->format, pr, pg, pb, 255));
			SDL_SetSurfaceBlendMode(bg, SDL_BLENDMODE_BLEND);
			SDL_SetSurfaceAlphaMod(bg, alpha);
			SDL_BlitSurface(bg, NULL, s, &(SDL_Rect){x, y});
			SDL_FreeSurface(bg);
		}
	}
	if (which == 0) {
		int cx = x + pad;
		if (ic) {
			SDL_SetSurfaceAlphaMod(ic, alpha);
			SDL_BlitSurface(ic, NULL, s, &(SDL_Rect){cx, y + (h - ic->h) / 2});
		}
		SDL_SetSurfaceBlendMode(tp, SDL_BLENDMODE_BLEND);
		SDL_SetSurfaceAlphaMod(tp, alpha);
		SDL_BlitSurface(tp, NULL, s, &(SDL_Rect){cx + iw + gap, y + (h - tp->h) / 2});
	} else {
		SDL_SetSurfaceBlendMode(tl, SDL_BLENDMODE_BLEND);
		SDL_SetSurfaceAlphaMod(tl, alpha);
		SDL_BlitSurface(tl, NULL, s, &(SDL_Rect){x + (cw - tl->w) / 2, y + (h - tl->h) / 2});
	}
	SDL_FreeSurface(tp);
	SDL_FreeSurface(tl);
}

static void Mu_drawBar(SDL_Surface* s, int sel) {
	int h = SCALE1(20), w = SCALE1(34), gap = SCALE1(5), y = SCALE1(327);
	int tot = 3 * w + 2 * gap;
	int x = (s->w - tot) / 2;
	mu_btn_bg = sel < 0 ? MU_MENU_BAR_BG : -1;
	if (sel < 0) { if (Mu_hintOn()) { Mu_drawCaps(s); mu_anim_until = SDL_GetTicks() + 300; mu_anim_pending = 1; } }
	else Mu_buttons(s, x, y, w, h, gap, sel, 1, 3);
}

static void Mu_dim(SDL_Surface* s) {
	SDL_Surface* shade = SDL_CreateRGBSurfaceWithFormat(0, s->w, s->h, 32, SDL_PIXELFORMAT_ARGB8888);
	if (!shade) return;
	SDL_FillRect(shade, NULL, SDL_MapRGBA(shade->format, 0, 0, 0, 218));
	SDL_SetSurfaceBlendMode(shade, SDL_BLENDMODE_BLEND);
	SDL_BlitSurface(shade, NULL, s, NULL);
	SDL_FreeSurface(shade);
}

static void Mu_loadCover(void) {
	char key[400];
	snprintf(key, sizeof(key), "%s|%s|%s", mu.cover, mu.title, mu.album);
	if (!strcmp(key, mu_cov_key)) return;
	snprintf(mu_cov_key, sizeof(mu_cov_key), "%s", key);
	if (mu_cov) { SDL_FreeSurface(mu_cov); mu_cov = NULL; }
	if (mu.cover[0]) mu_cov = IMG_Load(mu.cover);
}

static void Mu_fmtTime(char* out, int sec) {
	if (sec < 0) sec = 0;
	sprintf(out, "%d:%02d", sec / 60, sec % 60);
}

static void Mu_flash(int idx) { mu_flash_idx = idx; mu_flash_until = SDL_GetTicks() + 220; }

// grupos de pistas con cualquier numero de pares (GFX_blitButtonGroup solo dibuja 2)
static int Mu_hintsW(char** pairs) {
	int ow = SCALE1(BUTTON_MARGIN);
	for (int i = 0; pairs[i * 2]; i++) ow += SCALE1(BUTTON_MARGIN) + GFX_getButtonWidth(pairs[i * 2 + 1], pairs[i * 2]);
	return ow;
}
static void Mu_hints(SDL_Surface* s, char** pairs, int right) {
	int ow = Mu_hintsW(pairs);
	int ox = right ? s->w - SCALE1(PADDING) - ow : SCALE1(PADDING);
	int oy = s->h - SCALE1(PADDING + PILL_SIZE);
	GFX_blitPill(ASSET_DARK_GRAY_PILL, s, &(SDL_Rect){ox, oy, ow, SCALE1(PILL_SIZE)});
	ox += SCALE1(BUTTON_MARGIN); oy += SCALE1(BUTTON_MARGIN);
	for (int i = 0; pairs[i * 2]; i++) {
		GFX_blitButton(pairs[i * 2 + 1], pairs[i * 2], s, &(SDL_Rect){ox, oy});
		ox += GFX_getButtonWidth(pairs[i * 2 + 1], pairs[i * 2]) + SCALE1(BUTTON_MARGIN);
	}
}
// prueba variantes de la izquierda (de la mas completa a la mas corta) hasta que no se solape con el grupo derecho
static void Mu_hintsFit(SDL_Surface* s, char*** left, int nv, char** right) {
	int avail = s->w - 2 * SCALE1(PADDING) - SCALE1(8);
	int wr = right ? Mu_hintsW(right) : 0;
	int pick = nv - 1;
	for (int i = 0; i < nv; i++) if (Mu_hintsW(left[i]) + wr <= avail) { pick = i; break; }
	Mu_hints(s, left[pick], 0);
	if (right) Mu_hints(s, right, 1);
}

static void Mu_action(SDL_Surface* screen, int sel);


// ---- Visualizer: SELECT in the Player replaces the cover with a spectrum (musicd --tee writes /tmp/musicd.vis)
#define MU_VIS_PATH "/tmp/musicd.vis"
#define MU_VIS_B 24
#define MU_VIS_STYLES 6
static float mu_vis_lv[MU_VIS_B], mu_vis_pk[MU_VIS_B], mu_vis_pv[MU_VIS_B];

static int mu_vis_live(void) {
	if (mu.playing) return 1;
	for (int i = 0; i < MU_VIS_B; i++) if (mu_vis_lv[i] > 0.01f || mu_vis_pk[i] > 0.01f) return 1;
	return 0;
}
static void Mu_visUpdate(void) {
	unsigned char b[MU_VIS_B];
	memset(b, 0, sizeof b);
	if (mu.playing) {
		FILE* f = fopen(MU_VIS_PATH, "rb");
		if (f) { if (fread(b, 1, MU_VIS_B, f) != MU_VIS_B) memset(b, 0, sizeof b); fclose(f); }
	}
	for (int i = 0; i < MU_VIS_B; i++) {
		float v = b[i] / 255.0f;
		if (v > mu_vis_lv[i]) mu_vis_lv[i] = v; else mu_vis_lv[i] -= (mu_vis_lv[i] - v) * 0.22f;
		if (mu_vis_lv[i] < 0.01f) mu_vis_lv[i] = 0;
		if (mu_vis_lv[i] >= mu_vis_pk[i]) { mu_vis_pk[i] = mu_vis_lv[i]; mu_vis_pv[i] = 0; }
		else { mu_vis_pv[i] += 0.004f; mu_vis_pk[i] -= mu_vis_pv[i]; if (mu_vis_pk[i] < mu_vis_lv[i]) mu_vis_pk[i] = mu_vis_lv[i]; }
	}
}
static float Mu_visCol(const float* a, int i, int n) {
	int lo = i * MU_VIS_B / n, hi = (i + 1) * MU_VIS_B / n;
	if (hi <= lo) hi = lo + 1;
	float m = 0;
	for (int k = lo; k < hi; k++) if (a[k] > m) m = a[k];
	return m;
}
static int mv_lerp(int a, int b, int t) { return a + (b - a) * t / 255; }
static float mv_sin(float x) {
	const float PI = 3.14159265f;
	while (x > PI) x -= 2 * PI;
	while (x < -PI) x += 2 * PI;
	if (x > PI / 2) x = PI - x;
	if (x < -PI / 2) x = -PI - x;
	float x2 = x * x;
	return x * (1 - x2 / 6 * (1 - x2 / 20 * (1 - x2 / 42 * (1 - x2 / 72))));
}
static Uint32 mv_hsv(SDL_Surface* s, int h, int sat, int val) { // h 0..359, sat/val 0..255
	h %= 360; int sec = h / 60, f = (h % 60) * 255 / 60;
	int p = val * (255 - sat) / 255, q = val * (255 - sat * f / 255) / 255, t = val * (255 - sat * (255 - f) / 255) / 255;
	int r = val, g = t, b = p;
	if (sec == 1) { r = q; g = val; b = p; } else if (sec == 2) { r = p; g = val; b = t; }
	else if (sec == 3) { r = p; g = q; b = val; } else if (sec == 4) { r = t; g = p; b = val; } else if (sec == 5) { r = val; g = p; b = q; }
	return SDL_MapRGB(s->format, r, g, b);
}
static void mv_dot(SDL_Surface* s, int cx, int cy, int rad, Uint32 c) {
	for (int dy = -rad; dy <= rad; dy++) {
		int half = 0; while ((half + 1) * (half + 1) + dy * dy <= rad * rad) half++;
		Mu_fill(s, cx - half, cy + dy, 2 * half + 1, 1, c);
	}
}

#define MU_VIS_FILE SHARED_USERDATA_PATH "/music/visualizer.txt"
static void Mu_visLoad(void) { // the choice survives reboots and is shared by Home, minarch and the in-game players
	FILE* f = fopen(MU_VIS_FILE, "r");
	int v = 0;
	if (f) { if (fscanf(f, "%d", &v) != 1) v = 0; fclose(f); }
	mu_vis = (v >= 0 && v <= MU_VIS_STYLES) ? v : 0;
}
static void Mu_visNext(void) {
	mu_vis = (mu_vis + 1) % (MU_VIS_STYLES + 1);
	FILE* f = fopen(MU_VIS_FILE, "w");
	if (f) { fprintf(f, "%d\n", mu_vis); fclose(f); }
}

static void Mu_drawVis(SDL_Surface* s, int x, int y, int sz) {
	Mu_visUpdate();
	Mu_fill(s, x, y, sz, sz, SDL_MapRGB(s->format, 0x16, 0x16, 0x1e));
	int m = sz / 16, ax = x + m, ay = y + m, aw = sz - 2 * m, ah = sz - 2 * m;
	int st = mu_vis;
	if (st == 1 || st == 4) { // segmented bars: orange to pink / magenta with floating peaks
		int n = st == 1 ? 12 : 16, rows = 16, cw = aw / n, ch = ah / rows, g = SCALE1(1);
		int ox = ax + (aw - cw * n) / 2;
		for (int c = 0; c < n; c++) {
			float lv = Mu_visCol(mu_vis_lv, c, n), pk = Mu_visCol(mu_vis_pk, c, n);
			int lit = (int)(lv * rows + 0.5f), pr = (int)(pk * rows + 0.5f);
			for (int k = 0; k < lit; k++) {
				int yy = ay + ah - (k + 1) * ch, t = k * 255 / (rows - 1);
				Uint32 col = st == 1 ? SDL_MapRGB(s->format, mv_lerp(255, 224, t), mv_lerp(128, 64, t), mv_lerp(16, 112, t))
				                     : SDL_MapRGB(s->format, mv_lerp(255, 224, t), mv_lerp(0, 24, t), mv_lerp(255, 120, t));
				Mu_fill(s, ox + c * cw, yy, cw - g, ch - g, col);
			}
			if (pr > lit && pr <= rows) {
				int yy = ay + ah - pr * ch;
				if (st == 1) Mu_fill(s, ox + c * cw, yy, cw - g, ch - g, SDL_MapRGB(s->format, 255, 170, 205));
				else Mu_fill(s, ox + c * cw, yy + ch / 3, cw - g, ch / 3, SDL_MapRGB(s->format, 176, 64, 196));
			}
		}
	}
	else if (st == 2) { // dots: blue to white, unlit dots dim
		int n = 16, rows = 16, cw = aw / n, ch = ah / rows, rad = (cw < ch ? cw : ch) * 2 / 5;
		if (rad < 1) rad = 1;
		int ox = ax + (aw - cw * n) / 2;
		for (int c = 0; c < n; c++) {
			float lv = Mu_visCol(mu_vis_lv, c, n);
			int lit = (int)(lv * rows + 0.5f);
			for (int k = 0; k < rows; k++) {
				int t = k * 255 / (rows - 1);
				Uint32 col = k < lit ? SDL_MapRGB(s->format, mv_lerp(240, 74, t), mv_lerp(248, 168, t), mv_lerp(255, 255, t)) : SDL_MapRGB(s->format, 44, 52, 68);
				mv_dot(s, ox + c * cw + cw / 2, ay + ah - k * ch - ch / 2, rad, col);
			}
		}
	}
	else if (st == 3) { // rainbow blocks with grid lines
		int n = 10, rows = 18, cw = aw / n, ch = ah / rows, g = SCALE1(1);
		int ox = ax + (aw - cw * n) / 2;
		for (int c = 0; c < n; c++) {
			int lit = (int)(Mu_visCol(mu_vis_lv, c, n) * rows + 0.5f);
			Uint32 col = mv_hsv(s, 290 + c * 350 / n, 230, 240);
			for (int k = 0; k < lit; k++) Mu_fill(s, ox + c * cw, ay + ah - (k + 1) * ch, cw - g, ch - g, col);
		}
	}
	else if (st == 5) { // thin gradient bars with peak ticks
		int n = 12, cw = aw / n, bw = cw * 3 / 5, ox = ax + (aw - cw * n) / 2, step = SCALE1(1);
		for (int c = 0; c < n; c++) {
			float lv = Mu_visCol(mu_vis_lv, c, n), pk = Mu_visCol(mu_vis_pk, c, n);
			int bh = (int)(lv * ah), bx = ox + c * cw + (cw - bw) / 2;
			for (int k = 0; k < bh; k += step) {
				int t = bh > 1 ? k * 255 / bh : 0;
				Mu_fill(s, bx, ay + ah - k - step, bw, step, SDL_MapRGB(s->format, mv_lerp(224, 255, t), mv_lerp(32, 214, t), mv_lerp(96, 32, t)));
			}
			int py = ay + ah - (int)(pk * ah) - 2 * step;
			if (pk > 0.03f) Mu_fill(s, bx, py, bw, step, SDL_MapRGB(s->format, 255, 226, 120));
		}
	}
	else if (st == 6) { // twisting ribbon of fine lines
		static float phase = 0;
		phase += 0.10f;
		int lines = 12, cy = ay + ah / 2, step = SCALE1(1), th = SCALE1(1);
		for (int k = 0; k < lines; k++) {
			int prev = 0x7fffffff;
			for (int px = 0; px < aw; px += step) {
				float u = (float)px / aw, fi = u * (MU_VIS_B - 1);
				int i0 = (int)fi; if (i0 >= MU_VIS_B - 1) i0 = MU_VIS_B - 2;
				float fr = fi - i0, a = mu_vis_lv[i0] * (1 - fr) + mu_vis_lv[i0 + 1] * fr;
				float env = 0.05f + a * 0.95f;
				float wave = mv_sin(6.2832f * 1.1f * u + phase + k * 0.16f);
				int py = cy + (int)(env * ah * 0.46f * wave);
				int t = (int)(u * 255);
				Uint32 col = SDL_MapRGB(s->format, mv_lerp(40, 255, t), mv_lerp(230, 235, t), mv_lerp(255, 40, t));
				int y0 = (prev == 0x7fffffff || prev > py) ? py : prev, y1 = (prev == 0x7fffffff || prev < py) ? py : prev;
				Mu_fill(s, ax + px, y0, step, y1 - y0 + th, col);
				prev = py;
			}
		}
	}
}

static void Mu_blitCover(SDL_Surface* s, int cx, int cy, int cs) {
	if (mu_vis > 0) { Mu_drawVis(s, cx, cy, cs); return; }
	Mu_loadCover();
	if (mu_cov) {
		int w = mu_cov->w, h = mu_cov->h;
		int dw = cs, dh = cs;
		if (w > h) dh = cs * h / w; else dw = cs * w / h;
		SDL_BlitScaled(mu_cov, NULL, s, &(SDL_Rect){cx + (cs - dw) / 2, cy + (cs - dh) / 2, dw, dh});
	}
	else {
		Mu_fill(s, cx, cy, cs, cs, SDL_MapRGB(s->format, 0x26, 0x26, 0x26));
		SDL_Surface* t = TTF_RenderUTF8_Blended(font.small, "MUSIC", COLOR_DARK_TEXT);
		if (t) { SDL_BlitSurface(t, NULL, s, &(SDL_Rect){cx + (cs - t->w) / 2, cy + (cs - t->h) / 2}); SDL_FreeSurface(t); }
	}
}

static void Mu_progress(SDL_Surface* s, int x, int y, int w) {
	SDL_Color gray = {153, 153, 153, 255};
	Mu_fill(s, x, y, w, SCALE1(3), SDL_MapRGB(s->format, 51, 51, 51));
	if (mu.dur > 0) {
		int fw = (int)((long long)w * (mu.pos > mu.dur ? mu.dur : mu.pos) / mu.dur);
		Mu_fill(s, x, y, fw, SCALE1(3), SDL_MapRGB(s->format, 255, 255, 255));
	}
	char a[16], b[16];
	Mu_fmtTime(a, mu.pos); Mu_fmtTime(b, mu.dur);
	Mu_text(s, font.tiny, a, x, y + SCALE1(5), w, gray);
	SDL_Surface* bt = TTF_RenderUTF8_Blended(font.tiny, b, gray);
	if (bt) { SDL_BlitSurface(bt, NULL, s, &(SDL_Rect){x + w - bt->w, y + SCALE1(5)}); SDL_FreeSurface(bt); }
}

static int Mu_isqrt(int v) { int r = 0; while ((r + 1) * (r + 1) <= v) r++; return r; }
static void Mu_disc(SDL_Surface* s, int cx, int cy, int r, Uint32 c) {
	for (int dy = -r; dy <= r; dy++) { int w = Mu_isqrt(r * r - dy * dy); Mu_fill(s, cx - w, cy + dy, w * 2 + 1, 1, c); }
}
// candado minimalista (cerrado / abierto) y 3 puntos de progreso, centrados entre el reproductor y los hints
// candado solido (cuerpo redondeado + arco grueso). Se dibuja sobre una cuadricula de 512 con suavizado 4x4
static int Mu_lockHit(int x, int y, int open) {
	if (x >= 64 && x < 448 && y >= 256 && y < 512) {
		int cx = x < 104 ? 104 : (x > 407 ? 407 : x), cy = y < 296 ? 296 : (y > 471 ? 471 : y);
		if ((x >= 104 && x <= 407) || (y >= 296 && y <= 471)) return 1;
		return (x - cx) * (x - cx) + (y - cy) * (y - cy) <= 40 * 40;
	}
	int dx = x - 256, dy = y - 150;
	if (y <= 150) { int d2 = dx * dx + dy * dy; return d2 <= 150 * 150 && d2 >= 86 * 86; }
	if (y < 256) {
		if (x >= 106 && x < 170) return 1;
		if (x >= 342 && x < 406) {
			if (!open) return 1;
			if (y <= 138) return 1;
			return (x - 374) * (x - 374) + (y - 138) * (y - 138) <= 32 * 32;
		}
	}
	return 0;
}

static void Mu_drawLock(SDL_Surface* s, int acount) {
	int open = acount >= 3;
	int cx = s->w / 2;
	int u = SCALE1(1);
	int H = 36 * u, W = H * 384 / 512;
	int dot_r = (5 * u) / 4 + 1, dot_gap = 8 * u, space = 9 * u;
	int total = H + space + dot_r * 2;
	int mid = (SCALE1(PADDING + PILL_SIZE + 6) + SCALE1(94 + 20) + (s->h - SCALE1(PADDING + PILL_SIZE))) / 2; // entre los controles y los hints
	int top = mid - total / 2;
	int gray = open ? 255 : 0xCC;
	SDL_Surface* ic = SDL_CreateRGBSurfaceWithFormat(0, W, H, 32, SDL_PIXELFORMAT_ARGB8888);
	if (ic) {
		Uint32* px = (Uint32*)ic->pixels;
		for (int j = 0; j < H; j++) for (int i = 0; i < W; i++) {
			int hits = 0;
			for (int b = 0; b < 4; b++) for (int a = 0; a < 4; a++)
				hits += Mu_lockHit(64 + (i * 4 + a) * 384 / (W * 4), (j * 4 + b) * 512 / (H * 4), open);
			px[j * (ic->pitch / 4) + i] = ((Uint32)(hits * 255 / 16) << 24) | (gray << 16) | (gray << 8) | gray;
		}
		SDL_SetSurfaceBlendMode(ic, SDL_BLENDMODE_BLEND);
		SDL_BlitSurface(ic, NULL, s, &(SDL_Rect){cx - W / 2, top});
		SDL_FreeSurface(ic);
	}
	int dy0 = top + H + space + dot_r;
	for (int i = 0; i < 3; i++)
		Mu_disc(s, cx + (i - 1) * dot_gap, dy0, dot_r, i < acount ? SDL_MapRGB(s->format, 255, 255, 255) : SDL_MapRGB(s->format, 0x44, 0x44, 0x44));
}

// Player (wake=0) y Pantalla de bloqueo (wake=1)
static void Mu_drawFull(SDL_Surface* s, int focus, int sel, int wake, int acount, int show_setting) {
	GFX_clear(s);
	int cs = SCALE1(120), cx = SCALE1(PADDING), cy = SCALE1(PADDING + PILL_SIZE + 6);
	Mu_blitCover(s, cx, cy, cs);
	int tx = cx + cs + SCALE1(16), tw = s->w - SCALE1(PADDING) - tx;
	SDL_Color gray = {153, 153, 153, 255}, light = {200, 200, 200, 255};
	if (mu.title[0]) {
		Mu_text(s, font.large, mu.title, tx, cy - SCALE1(2), tw, COLOR_WHITE);
		Mu_text(s, font.medium, mu.artist, tx, cy + SCALE1(22), tw, light);
		Mu_text(s, font.small, mu.album, tx, cy + SCALE1(42), tw, gray);
	}
	else Mu_text(s, font.large, "Nothing playing", tx, cy - SCALE1(2), tw, gray);
	Mu_progress(s, tx, cy + SCALE1(72), tw);
	int gap = SCALE1(4), bw = (tw - 4 * gap) / 5, bh = SCALE1(20);
	if (mu.book) Mu_buttons(s, tx + (bw + gap) / 2, cy + SCALE1(94), bw, bh, gap, (!wake && focus == 0) ? sel : -1, 0, 3); // no shuffle / repeat in an audiobook
	else Mu_buttons(s, tx, cy + SCALE1(94), bw, bh, gap, (!wake && focus == 0) ? sel : -1, 0, 4);
	if (!wake) {
		char q[64];
		snprintf(q, sizeof(q), "Queue (%d)", mu.count);
		const char* opts[4] = { "Library", q, "Images", "Audiobooks" };
		for (int i = 0; i < 4; i++) {
			// left column: Library, Queue; right column: Images, Audiobooks
			int row = (i == 2) ? 0 : (i == 3 ? 1 : i);
			int y = SCALE1(PADDING + PILL_SIZE + 6 + 128 + row * PILL_SIZE);
			char disp[128];
			int w = GFX_truncateText(font.large, opts[i], disp, s->w - SCALE1(PADDING * 2), SCALE1(BUTTON_PADDING * 2));
			int x = i >= 2 ? s->w - SCALE1(PADDING) - w : SCALE1(PADDING);
			SDL_Color c = COLOR_WHITE;
			if (focus == i + 1) { GFX_blitPill(ASSET_WHITE_PILL, s, &(SDL_Rect){x, y, w, SCALE1(PILL_SIZE)}); c = COLOR_BLACK; }
			SDL_Surface* t = TTF_RenderUTF8_Blended(font.large, disp, c);
			if (t) { SDL_BlitSurface(t, NULL, s, &(SDL_Rect){x + SCALE1(BUTTON_PADDING), y + SCALE1(4)}); SDL_FreeSurface(t); }
		}
		GFX_blitHardwareGroup(s, show_setting);
		MU_CLOCK(s);
		GFX_blitButtonGroup((char*[]){ "B", "BACK", "A", "SELECT", NULL }, 0, s, 0);
		GFX_blitButtonGroup((char*[]){ "SELECT", "VISUAL", NULL }, 0, s, 1);
	}
	else {
		char* lbl = "HOME";
		MU_CLOCK(s);
		if (show_setting) GFX_blitHardwareGroup(s, show_setting);
		Mu_drawLock(s, acount);
		char* skip = mu.book ? "-30/+30" : "PREV/NEXT"; // audiobook: L/R jump 30 s
		char* v1[] = { "A", lbl, "L1/R1", skip, NULL };
		char* v2[] = { "A", lbl, "L/R", skip, NULL };
		char* v3[] = { "A", "HOME", "L/R", skip, NULL };
		char** vs[] = { v1, v2, v3 };
		char* rt[] = { "START", mu.playing ? "PAUSE" : "PLAY", NULL };
		Mu_hintsFit(s, vs, 3, rt);
	}
}

// Mini Player: se dibuja sobre el Home oscurecido
static void Mu_drawMini(SDL_Surface* s, int sel, int show_setting) {
	if (!mu_bg) Mu_fill(s, 0, SCALE1(286), s->w, s->h - SCALE1(286), SDL_MapRGB(s->format, 0, 0, 0)); // over the game (minarch) the picture is kept all the way down
	int cs = SCALE1(96), cx = (s->w - cs) / 2, cy = SCALE1(56);
	Mu_blitCover(s, cx, cy, cs);
	int maxw = s->w - SCALE1(PADDING * 2);
	char disp[300];
	const char* t = mu.title[0] ? mu.title : "Nothing playing";
	GFX_truncateText(font.large, t, disp, maxw, 0);
	int tw = 0; TTF_SizeUTF8(font.large, disp, &tw, NULL);
	Mu_text(s, font.large, t, (s->w - tw) / 2, cy + cs + SCALE1(8), maxw, mu.title[0] ? COLOR_WHITE : (SDL_Color){153, 153, 153, 255});
	if (mu.artist[0]) {
		GFX_truncateText(font.medium, mu.artist, disp, maxw, 0);
		int aw = 0; TTF_SizeUTF8(font.medium, disp, &aw, NULL);
		Mu_text(s, font.medium, mu.artist, (s->w - aw) / 2, cy + cs + SCALE1(32), maxw, (SDL_Color){153, 153, 153, 255});
	}
	int pw = SCALE1(170);
	Mu_progress(s, (s->w - pw) / 2, cy + cs + SCALE1(58), pw);
	if (show_setting) GFX_blitHardwareGroup(s, show_setting);
	Mu_drawBar(s, sel < 0 ? 0 : sel); // in the player the buttons are never the black ones of the minarch menu
#ifdef MU_REDUCED
	Mu_hints(s, (char*[]){ "B", "BACK", NULL }, 0);
#else
	GFX_blitButtonGroup((char*[]){ "B", "BACK", NULL }, 0, s, 0);
	GFX_blitButtonGroup((char*[]){ "Y", "PLAYER", NULL }, 0, s, 1);
#endif
}

/* ---- biblioteca y cola ---- */
typedef struct { char *path, *artist, *album, *title; int track; } MuSong;
typedef struct { char* name; int s, e; } MuGrp;
static MuSong* mls = NULL; static int mln = 0;
static char** mq = NULL; static int mqn = 0; // rutas en cola (ordenadas)

static void Mu_libFree(void) {
	for (int i = 0; i < mln; i++) { free(mls[i].path); free(mls[i].artist); free(mls[i].album); free(mls[i].title); }
	free(mls); mls = NULL; mln = 0;
}
static void Mu_libLoad(void) {
	Mu_libFree();
	FILE* f = fopen(MU_LIBFILE, "r");
	if (!f) return;
	char ln[2600];
	int cap = 0;
	while (fgets(ln, sizeof(ln), f)) {
		size_t l = strlen(ln);
		while (l && (ln[l-1]=='\n' || ln[l-1]=='\r')) ln[--l] = 0;
		char* fld[8]; int k = 0; char* p = ln;
		while (k < 8) { fld[k++] = p; char* t = strchr(p, '\t'); if (!t) break; *t = 0; p = t + 1; }
		if (k < 6) continue;
		if (mln >= cap) { cap = cap ? cap * 2 : 256; mls = realloc(mls, sizeof(MuSong) * cap); }
		mls[mln].path = strdup(fld[0]); mls[mln].artist = strdup(fld[1]); mls[mln].album = strdup(fld[2]);
		mls[mln].track = atoi(fld[3]); mls[mln].title = strdup(fld[5]);
		mln++;
	}
	fclose(f);
}
static int Mu_cmpStr(const void* a, const void* b) { return strcmp(*(char**)a, *(char**)b); }
static void Mu_qLoad(void) {
	for (int i = 0; i < mqn; i++) free(mq[i]);
	free(mq); mq = NULL; mqn = 0;
	FILE* f = fopen(MU_QFILE, "r");
	if (!f) return;
	char ln[1100]; int cap = 0;
	while (fgets(ln, sizeof(ln), f)) {
		size_t l = strlen(ln);
		while (l && (ln[l-1]=='\n' || ln[l-1]=='\r')) ln[--l] = 0;
		if (!l) continue;
		if (mqn >= cap) { cap = cap ? cap * 2 : 256; mq = realloc(mq, sizeof(char*) * cap); }
		mq[mqn++] = strdup(ln);
	}
	fclose(f);
	qsort(mq, mqn, sizeof(char*), Mu_cmpStr);
}
static int Mu_inQ(const char* p) { return mqn && bsearch(&p, mq, mqn, sizeof(char*), Mu_cmpStr) != NULL; }
static int Mu_rangeAdded(int s, int e) {
	if (e <= s) return 0;
	for (int i = s; i < e; i++) if (!Mu_inQ(mls[i].path)) return 0;
	return 1;
}
static int Mu_groups(int level, int rs, int re, MuGrp** out) {
	MuGrp* g = NULL; int n = 0;
	for (int i = rs; i < re;) {
		const char* key = level == 0 ? mls[i].artist : mls[i].album;
		int j = i + 1;
		while (j < re && !strcasecmp(level == 0 ? mls[j].artist : mls[j].album, key)) j++;
		g = realloc(g, sizeof(MuGrp) * (n + 1));
		g[n].name = (char*)key; g[n].s = i; g[n].e = j; n++;
		i = j;
	}
	*out = g;
	return n;
}
// agrega o quita de la cola todas las canciones del rango (si todas estaban, las quita)
static void Mu_toggleRange(int s, int e) {
	if (e <= s) return;
	int all = Mu_rangeAdded(s, e);
	FILE* f = fopen(MU_LIST, "w");
	if (!f) return;
	for (int i = s; i < e; i++) if (all || !Mu_inQ(mls[i].path)) fprintf(f, "%s\n", mls[i].path);
	fclose(f);
	Mu_cmd(all ? "removelist" : "addlist");
	usleep(250000);
	Mu_qLoad();
	mu_next_poll = 0;
}

#define MU_ROWS 7
void GFX_blitPillTint(SDL_Surface* dst, SDL_Rect* dst_rect, int cr, int cg, int cb); // api.c

// Tag in a pill at the right of a list row: green (ADDED / PLAYING) or dark gray (progress)
static int Mu_tagW(const char* text) {
	int tw = 0;
	TTF_SizeUTF8(font.tiny, text, &tw, NULL);
	return tw + SCALE1(BUTTON_PADDING * 2 - 4);
}
static void Mu_tagPill(SDL_Surface* s, int y, const char* text, int green) {
	int bw = Mu_tagW(text), bx = s->w - SCALE1(PADDING) - bw;
	int bh = SCALE1(22);
	y += (SCALE1(PILL_SIZE) - bh) / 2; // smaller than the row so neighbouring tags do not touch
	SDL_Rect r = { bx, y, bw, bh };
	if (green) GFX_blitPillTint(s, &r, 30, 120, 60);
	else GFX_blitPillTint(s, &r, TRIAD_DARK_GRAY);
	SDL_Surface* bt = TTF_RenderUTF8_Blended(font.tiny, text, COLOR_WHITE);
	if (bt) { SDL_BlitSurface(bt, NULL, s, &(SDL_Rect){bx + (bw - bt->w) / 2, y + (bh - bt->h) / 2}); SDL_FreeSurface(bt); }
}

static void Mu_row(SDL_Surface* s, int j, const char* text, int sel, int dir, int badge) { // badge: 0 nada, 1 ADDED, 2 PLAYING
	int y = SCALE1(PADDING + PILL_SIZE + j * PILL_SIZE);
	int off = dir ? SCALE1(18) : 0;
	const char* btxt = badge == 2 ? "PLAYING" : "ADDED";
	int avail = s->w - SCALE1(PADDING * 2) - (badge ? Mu_tagW(btxt) + SCALE1(8) : 0);
	char disp[300];
	int w = GFX_truncateText(font.large, text, disp, avail - off, SCALE1(BUTTON_PADDING * 2));
	SDL_Color c = COLOR_WHITE;
	if (sel) { GFX_blitPill(ASSET_WHITE_PILL, s, &(SDL_Rect){SCALE1(PADDING), y, w + off, SCALE1(PILL_SIZE)}); c = COLOR_BLACK; }
	if (dir) {
		Uint32 fc = SDL_MapRGB(s->format, sel ? 0 : 255, sel ? 0 : 255, sel ? 0 : 255);
		int fx = SCALE1(PADDING + BUTTON_PADDING), fy = y + SCALE1(10);
		Mu_fill(s, fx, fy, SCALE1(6), SCALE1(2), fc);
		Mu_fill(s, fx, fy + SCALE1(2), SCALE1(13), SCALE1(9), fc);
	}
	SDL_Surface* t = TTF_RenderUTF8_Blended(font.large, disp, c);
	if (t) { SDL_BlitSurface(t, NULL, s, &(SDL_Rect){SCALE1(PADDING + BUTTON_PADDING) + off, y + SCALE1(4)}); SDL_FreeSurface(t); }
	if (badge) Mu_tagPill(s, y, btxt, 1);
}

static void Mu_header(SDL_Surface* s, const char* text) {
	Mu_text(s, font.large, text, SCALE1(PADDING + BUTTON_PADDING), SCALE1(PADDING + 3), s->w - SCALE1(PADDING * 2) - SCALE1(70), (SDL_Color){153, 153, 153, 255});
}

static int Mu_listNav(int* sel, int n, int* top) {
	int old = *sel;
	if (PAD_justRepeated(BTN_UP)) { *sel = *sel > 0 ? *sel - 1 : n - 1; }
	else if (PAD_justRepeated(BTN_DOWN)) { *sel = *sel < n - 1 ? *sel + 1 : 0; }
	else if (PAD_justRepeated(BTN_LEFT) || PAD_justRepeated(BTN_L1)) { *sel -= MU_ROWS; if (*sel < 0) *sel = 0; }
	else if (PAD_justRepeated(BTN_RIGHT) || PAD_justRepeated(BTN_R1)) { *sel += MU_ROWS; if (*sel > n - 1) *sel = n - 1; }
	if (*sel < 0) *sel = 0;
	if (*sel < *top) *top = *sel;
	if (*sel >= *top + MU_ROWS) *top = *sel - MU_ROWS + 1;
	return *sel != old;
}

static int Mu_globalKeys(int lists) { // lists=1: en Library/Queue L1/R1 pasan pagina y no cambian de cancion
	if (!lists && PAD_justPressed(BTN_L1)) { Mu_cmd("prev"); Mu_flash(1); return 1; }
	if (!lists && PAD_justPressed(BTN_R1)) { Mu_cmd("next"); Mu_flash(3); return 1; }
	if (PAD_justPressed(BTN_START)) { Mu_cmd("toggle"); Mu_flash(2); return 1; }
	return 0;
}

static void Mu_lib(SDL_Surface* screen) {
	Mu_cmd("scan");
	Mu_libLoad(); Mu_qLoad();
	struct stat st;
	time_t lib_mt = stat(MU_LIBFILE, &st) ? 0 : st.st_mtime;
	int level = 0, rs[3] = {0, 0, 0}, re[3] = {mln, 0, 0}, hsel[3] = {0}, htop[3] = {0};
	MuGrp* g = NULL; int gn = 0, n = 0;
	int sel = 0, top = 0, dirty = 1, show_setting = 0, rebuild = 1, seen_count = mu.count;
	unsigned long next_chk = 0;
	extern void PWR_setKeepAlive(int on);
	int awake = 0;

	while (!quit) {
		{
			int scanning = exists(MU_SCAN); // mientras se escanea no se apaga la pantalla ni la consola
			if (scanning != awake) { awake = scanning; PWR_setKeepAlive(awake || MU_KEEPALIVE_EXTRA); }
		}
		if (rebuild) {
			free(g); g = NULL; gn = 0;
			if (level < 2) { gn = Mu_groups(level, rs[level], re[level], &g); n = gn; }
			else n = re[level] - rs[level];
			sel = hsel[level]; top = htop[level];
			if (sel >= n) sel = n ? n - 1 : 0;
			if (top > sel) top = sel;
			rebuild = 0; dirty = 1;
		}
		GFX_startFrame();
		unsigned long now = SDL_GetTicks();
		PAD_poll();
		PWR_update(&dirty, &show_setting, MU_BEFORE_SLEEP, MU_AFTER_SLEEP);
		if (exists(MU_WOKE)) break;
		Mu_poll(&dirty);
		if (mu.count != seen_count) { seen_count = mu.count; Mu_qLoad(); dirty = 1; }
		if (Mu_globalKeys(1)) dirty = 1;
		if (now >= next_chk) {
			next_chk = now + 1000;
			time_t mt = stat(MU_LIBFILE, &st) ? 0 : st.st_mtime;
			if (mt != lib_mt) {
				lib_mt = mt; Mu_libLoad();
				level = 0; rs[0] = 0; re[0] = mln; hsel[0] = htop[0] = 0; rebuild = 1;
				continue;
			}
			if (exists(MU_SCAN)) dirty = 1;
		}
		if (n > 0 && Mu_listNav(&sel, n, &top)) dirty = 1;
		if (PAD_justPressed(BTN_B)) {
			if (level == 0) break;
			level--; rebuild = 1;
			continue;
		}
		if (n > 0 && PAD_justPressed(BTN_A)) {
			if (level < 2) {
				hsel[level] = sel; htop[level] = top;
				rs[level + 1] = g[sel].s; re[level + 1] = g[sel].e;
				level++; hsel[level] = htop[level] = 0; rebuild = 1;
				continue;
			}
			char c[1500];
			snprintf(c, sizeof(c), "playpath %s", mls[rs[2] + sel].path);
			Mu_cmd(c);
			usleep(200000); Mu_qLoad(); dirty = 1;
		}
		if (n > 0 && PAD_justPressed(BTN_X)) {
			if (level < 2) Mu_toggleRange(g[sel].s, g[sel].e);
			else Mu_toggleRange(rs[2] + sel, rs[2] + sel + 1);
			dirty = 1;
		}
		if (n > 0 && PAD_justPressed(BTN_Y)) { Mu_toggleRange(rs[level], re[level]); dirty = 1; }
		if (dirty && !rebuild) {
			GFX_clear(screen);
			char hdr[700];
			if (level == 0) snprintf(hdr, sizeof(hdr), "Library");
			else if (level == 1) snprintf(hdr, sizeof(hdr), "%s", mls[rs[1]].artist);
			else snprintf(hdr, sizeof(hdr), "%s / %s", mls[rs[2]].artist, mls[rs[2]].album);
			FILE* sf = fopen(MU_SCAN, "r");
			int sa = 0, sb = 0;
			if (sf) { if (fscanf(sf, "%d %d", &sa, &sb) != 2) sb = 0; fclose(sf); }
			if (sf) { char t[48]; snprintf(t, sizeof(t), "  (scanning %d/%d)", sa, sb); strncat(hdr, t, sizeof(hdr) - strlen(hdr) - 1); }
			Mu_header(screen, hdr);
			if (n == 0) GFX_blitMessage(font.large, sf ? "Scanning library..." : "No music found", screen, &(SDL_Rect){0, 0, screen->w, screen->h});
			for (int j = 0; j < MU_ROWS && top + j < n; j++) {
				if (level < 2) Mu_row(screen, j, g[top + j].name, top + j == sel, 1, Mu_rangeAdded(g[top + j].s, g[top + j].e) ? 1 : 0);
				else {
					MuSong* sg = &mls[rs[2] + top + j];
					char t[400];
					if (sg->track > 0) snprintf(t, sizeof(t), "%d. %s", sg->track, sg->title); else snprintf(t, sizeof(t), "%s", sg->title);
					Mu_row(screen, j, t, top + j == sel, 0, Mu_inQ(sg->path) ? 1 : 0);
				}
			}
			GFX_blitHardwareGroup(screen, show_setting);
			MU_CLOCK(screen);
			char* h1[] = { "B", "BACK", "X", "QUEUE", "Y", "QUEUE ALL", NULL };
			char* h2[] = { "B", "BACK", "X", "QUEUE", "Y", "ALL", NULL };
			char** hv[] = { h1, h2 };
			char* hr[] = { "A", level < 2 ? "OPEN" : "PLAY", NULL };
			Mu_hintsFit(screen, hv, 2, hr);
			GFX_flip(screen);
			dirty = 0;
		}
		else GFX_sync();
	}
	free(g);
	Mu_libFree();
	PWR_setKeepAlive(MU_KEEPALIVE_EXTRA);
}

static int Mu_cmpSongPath(const void* a, const void* b) { return strcmp((*(MuSong**)a)->path, (*(MuSong**)b)->path); }
static void Mu_queue(SDL_Surface* screen) {
	Mu_libLoad();
	MuSong** byp = mln ? malloc(sizeof(MuSong*) * mln) : NULL;
	for (int i = 0; i < mln; i++) byp[i] = &mls[i];
	if (byp) qsort(byp, mln, sizeof(MuSong*), Mu_cmpSongPath);
	char** names = NULL;
	int n = 0, sel = 0, top = 0, dirty = 1, show_setting = 0, reload = 1, centered = 0;
	while (!quit) {
		if (reload) {
			for (int i = 0; i < n; i++) free(names[i]);
			free(names); names = NULL; n = 0;
			FILE* f = fopen(MU_QFILE, "r");
			char ln[1100];
			int cap = 0;
			while (f && fgets(ln, sizeof(ln), f)) {
				size_t l = strlen(ln);
				while (l && (ln[l-1]=='\n' || ln[l-1]=='\r')) ln[--l] = 0;
				if (!l) continue;
				char nm[300];
				MuSong key = { ln }; MuSong* kp = &key;
				MuSong** hit = byp ? bsearch(&kp, byp, mln, sizeof(MuSong*), Mu_cmpSongPath) : NULL;
				if (hit) snprintf(nm, sizeof(nm), "%s", (*hit)->title);
				else {
					char* b = strrchr(ln, '/'); b = b ? b + 1 : ln;
					snprintf(nm, sizeof(nm), "%s", b);
					char* dot = strrchr(nm, '.'); if (dot) *dot = 0;
				}
				if (n >= cap) { cap = cap ? cap * 2 : 128; names = realloc(names, sizeof(char*) * cap); }
				names[n++] = strdup(nm);
			}
			if (f) fclose(f);
			if (sel >= n) sel = n ? n - 1 : 0;
			if (top > sel) top = sel;
			if (!centered && mu.idx >= 0 && mu.idx < n) {
				centered = 1; sel = mu.idx; top = sel - MU_ROWS / 2;
				if (top > n - MU_ROWS) top = n - MU_ROWS;
				if (top < 0) top = 0;
			}
			reload = 0; dirty = 1;
		}
		GFX_startFrame();
		PAD_poll();
		PWR_update(&dirty, &show_setting, MU_BEFORE_SLEEP, MU_AFTER_SLEEP);
		if (exists(MU_WOKE)) break;
		Mu_poll(&dirty);
		if (Mu_globalKeys(1)) dirty = 1;
		if (n > 0 && Mu_listNav(&sel, n, &top)) dirty = 1;
		if (PAD_justPressed(BTN_B)) break;
		if (n > 0 && PAD_justPressed(BTN_A)) {
			char c[64]; snprintf(c, sizeof(c), "playidx %d", sel); Mu_cmd(c); dirty = 1;
		}
		if (n > 0 && PAD_justPressed(BTN_X)) {
			char c[64]; snprintf(c, sizeof(c), "remove %d", sel); Mu_cmd(c);
			usleep(250000); reload = 1; mu_next_poll = 0;
		}
		if (PAD_justPressed(BTN_Y)) { Mu_cmd("clear"); usleep(250000); reload = 1; sel = top = 0; mu_next_poll = 0; }
		if (dirty && !reload) {
			GFX_clear(screen);
			char hdr[64]; snprintf(hdr, sizeof(hdr), "Queue (%d)", n);
			Mu_header(screen, hdr);
			if (n == 0) GFX_blitMessage(font.large, "Queue is empty", screen, &(SDL_Rect){0, 0, screen->w, screen->h});
			for (int j = 0; j < MU_ROWS && top + j < n; j++) {
				Mu_row(screen, j, names[top + j], top + j == sel, 0, (top + j == mu.idx && (mu.playing || mu.paused)) ? 2 : 0);
			}
			GFX_blitHardwareGroup(screen, show_setting);
			MU_CLOCK(screen);
			GFX_blitButtonGroup((char*[]){ "B", "BACK", "A", "PLAY", "X", "REMOVE", NULL }, 0, screen, 0);
			GFX_blitButtonGroup((char*[]){ "Y", "CLEAR", NULL }, 0, screen, 1);
			GFX_flip(screen);
			dirty = 0;
		}
		else GFX_sync();
	}
	for (int i = 0; i < n; i++) free(names[i]);
	free(names);
	free(byp);
	Mu_libFree();
}

static int Mu_imgCmp(const void* a, const void* b) { return strcmp(*(char**)b, *(char**)a); }
static int Mu_isImg(const char* n) {
	size_t l = strlen(n);
	if (l < 5 || n[0] == '.') return 0;
	if (!strcasecmp(n + l - 4, ".png") || !strcasecmp(n + l - 4, ".bmp") || !strcasecmp(n + l - 4, ".jpg")) return 1;
	return l >= 6 && !strcasecmp(n + l - 5, ".jpeg");
}
static void Mu_images(SDL_Surface* screen) {
	char** names = NULL;
	int n = 0, cap = 0;
	DIR* d = opendir(SDCARD_PATH "/Screenshots");
	if (d) {
		struct dirent* e;
		while ((e = readdir(d))) {
			if (!Mu_isImg(e->d_name)) continue;
			if (n >= cap) { cap = cap ? cap * 2 : 64; names = realloc(names, sizeof(char*) * cap); }
			names[n++] = strdup(e->d_name);
		}
		closedir(d);
	}
	if (n > 1) qsort(names, n, sizeof(char*), Mu_imgCmp);
	int sel = 0, dirty = 1, show_setting = 0, info = 1, loaded = -1;
	SDL_Surface* img = NULL;
	while (!quit) {
		GFX_startFrame();
		PAD_poll();
		PWR_update(&dirty, &show_setting, MU_BEFORE_SLEEP, MU_AFTER_SLEEP);
		if (exists(MU_WOKE)) break;
		Mu_poll(&dirty);
		if (Mu_globalKeys(1)) dirty = 1;
		if (PAD_justPressed(BTN_B)) break;
		if (n > 0) {
			if (PAD_justRepeated(BTN_LEFT) || PAD_justRepeated(BTN_L1)) { sel = sel > 0 ? sel - 1 : n - 1; dirty = 1; }
			else if (PAD_justRepeated(BTN_RIGHT) || PAD_justRepeated(BTN_R1)) { sel = sel < n - 1 ? sel + 1 : 0; dirty = 1; }
			else if (PAD_justPressed(BTN_A)) { info = !info; dirty = 1; }
		}
		if (dirty) {
			GFX_clear(screen);
			if (n == 0) GFX_blitMessage(font.large, "No images in Screenshots", screen, &(SDL_Rect){0, 0, screen->w, screen->h});
			else {
				if (loaded != sel) {
					if (img) { SDL_FreeSurface(img); img = NULL; }
					char p[600];
					snprintf(p, sizeof(p), SDCARD_PATH "/Screenshots/%s", names[sel]);
					img = IMG_Load(p);
					loaded = sel;
				}
				if (img && img->w > 0 && img->h > 0) {
					float sc = (float)screen->w / img->w;
					float sc2 = (float)screen->h / img->h;
					if (sc2 < sc) sc = sc2;
					int dw = (int)(img->w * sc), dh = (int)(img->h * sc);
					SDL_BlitScaled(img, NULL, screen, &(SDL_Rect){(screen->w - dw) / 2, (screen->h - dh) / 2, dw, dh});
				}
				else GFX_blitMessage(font.large, "Could not open this image", screen, &(SDL_Rect){0, 0, screen->w, screen->h});
				if (info) { // floating pills over the full-screen image
					char cnt[32];
					snprintf(cnt, sizeof(cnt), "%d / %d", sel + 1, n);
					int hw_w = GFX_blitHardwareGroup(screen, show_setting);
					int max_w = screen->w - SCALE1(PADDING * 2) - hw_w - SCALE1(BUTTON_MARGIN);
					char disp[300];
					int nw = GFX_truncateText(font.large, names[sel], disp, max_w, SCALE1(BUTTON_PADDING * 2));
					GFX_blitPill(ASSET_DARK_GRAY_PILL, screen, &(SDL_Rect){SCALE1(PADDING), SCALE1(PADDING), nw, SCALE1(PILL_SIZE)});
					SDL_Surface* nt = TTF_RenderUTF8_Blended(font.large, disp, COLOR_WHITE);
					if (nt) { SDL_BlitSurface(nt, &(SDL_Rect){0, 0, nw - SCALE1(BUTTON_PADDING * 2), nt->h}, screen, &(SDL_Rect){SCALE1(PADDING + BUTTON_PADDING), SCALE1(PADDING + 4)}); SDL_FreeSurface(nt); }
					int cw = 0;
					TTF_SizeUTF8(font.small, cnt, &cw, NULL);
					cw += SCALE1(BUTTON_PADDING * 2 - 4);
					int ch = SCALE1(22), cy = SCALE1(PADDING + PILL_SIZE + 8);
					GFX_blitPillTint(screen, &(SDL_Rect){SCALE1(PADDING), cy, cw, ch}, TRIAD_DARK_GRAY);
					SDL_Surface* ct = TTF_RenderUTF8_Blended(font.small, cnt, COLOR_WHITE);
					if (ct) { SDL_BlitSurface(ct, NULL, screen, &(SDL_Rect){SCALE1(PADDING) + (cw - ct->w) / 2, cy + (ch - ct->h) / 2}); SDL_FreeSurface(ct); }
				}
			}
			if (info && n > 0) GFX_blitButtonGroup((char*[]){ "B", "BACK", "A", "HIDE INFO", NULL }, 0, screen, 0);
			else if (n == 0) {
				GFX_blitHardwareGroup(screen, show_setting);
				GFX_blitButtonGroup((char*[]){ "B", "BACK", "A", "HIDE INFO", NULL }, 0, screen, 0);
			}
			GFX_flip(screen);
			dirty = 0;
		}
		else GFX_sync();
	}
	if (img) SDL_FreeSurface(img);
	for (int i = 0; i < n; i++) free(names[i]);
	free(names);
}

// ---------------------------------------------------------------------------
// Audiobooks: files of the Audiobooks folder (root of the SD card). musicd saves the position of the
// playing book every few seconds (audiobooks.txt), so playing a book again continues where it was left.
// ---------------------------------------------------------------------------
typedef struct MuBook { char name[256]; char path[700]; int dir; } MuBook;
typedef struct MuBPos { char path[700]; int pos, dur; } MuBPos;
typedef struct MuBMeta { char path[700]; char book[200]; char chapter[200]; } MuBMeta;

static MuBMeta* Mu_bookMetaLoad(int* count) {
	MuBMeta* v = NULL;
	int n = 0;
	FILE* f = fopen(MU_BOOKS_META, "r");
	if (f) {
		char ln[2000];
		while (fgets(ln, sizeof(ln), f)) {
			size_t l = strlen(ln);
			while (l && (ln[l-1] == '\n' || ln[l-1] == '\r')) ln[--l] = 0;
			char* fld[7]; int k = 0; char* p = ln;
			while (k < 7) { fld[k++] = p; char* t = strchr(p, '\t'); if (!t) break; *t = 0; p = t + 1; }
			if (k < 6) continue;
			v = realloc(v, sizeof(MuBMeta) * (n + 1));
			snprintf(v[n].path, sizeof(v[n].path), "%s", fld[0]);
			snprintf(v[n].book, sizeof(v[n].book), "%s", fld[3]);
			snprintf(v[n].chapter, sizeof(v[n].chapter), "%s", fld[5]);
			n++;
		}
		fclose(f);
	}
	*count = n;
	return v;
}

static int Mu_bookIsAudio(const char* n) {
	const char* d = strrchr(n, '.');
	if (!d || n[0] == '.') return 0;
	d++;
	const char* ex[] = { "mp3", "ogg", "opus", "m4a", "m4b", "flac", "wav", "aac", NULL };
	for (int i = 0; ex[i]; i++) if (!strcasecmp(d, ex[i])) return 1;
	return 0;
}
static int Mu_bookCmp(const void* a, const void* b) {
	const MuBook* x = a; const MuBook* y = b;
	if (x->dir != y->dir) return y->dir - x->dir; // folders first
	return strcasecmp(x->name, y->name);
}
static MuBook* Mu_bookList(const char* dir, int* count) {
	MuBook* v = NULL;
	int n = 0, cap = 0;
	DIR* d = opendir(dir);
	if (d) {
		struct dirent* e;
		while ((e = readdir(d))) {
			if (e->d_name[0] == '.') continue;
			char full[700];
			snprintf(full, sizeof(full), "%s/%s", dir, e->d_name);
			struct stat st;
			if (stat(full, &st)) continue;
			int isdir = S_ISDIR(st.st_mode);
			if (!isdir && !Mu_bookIsAudio(e->d_name)) continue;
			if (n >= cap) { cap = cap ? cap * 2 : 64; v = realloc(v, sizeof(MuBook) * cap); }
			MuBook* b = &v[n++];
			snprintf(b->path, sizeof(b->path), "%s", full);
			snprintf(b->name, sizeof(b->name), "%s", e->d_name);
			if (!isdir) { char* dot = strrchr(b->name, '.'); if (dot) *dot = 0; }
			b->dir = isdir;
		}
		closedir(d);
	}
	if (n > 1) qsort(v, n, sizeof(MuBook), Mu_bookCmp);
	*count = n;
	return v;
}
static MuBPos* Mu_bookPosLoad(int* count) {
	MuBPos* v = NULL;
	int n = 0;
	FILE* f = fopen(MU_BOOKS_POS, "r");
	if (f) {
		char ln[1400];
		while (fgets(ln, sizeof(ln), f)) {
			size_t l = strlen(ln);
			while (l && (ln[l-1] == '\n' || ln[l-1] == '\r')) ln[--l] = 0;
			char* t2 = strrchr(ln, '\t'); if (!t2) continue; *t2++ = 0;
			char* t1 = strrchr(ln, '\t'); if (!t1) continue; *t1++ = 0;
			v = realloc(v, sizeof(MuBPos) * (n + 1));
			snprintf(v[n].path, sizeof(v[n].path), "%s", ln);
			v[n].pos = (int)atof(t1);
			v[n].dur = (int)atof(t2);
			n++;
		}
		fclose(f);
	}
	*count = n;
	return v;
}

// small tag at the right of a row (progress of a book)
static void Mu_bookRow(SDL_Surface* s, int j, const char* text, int sel, int dir, const char* tag, int playing) {
	int y = SCALE1(PADDING + PILL_SIZE + j * PILL_SIZE);
	int off = dir ? SCALE1(18) : 0;
	int tw = (tag && tag[0]) ? Mu_tagW(tag) : 0;
	int avail = s->w - SCALE1(PADDING * 2) - (tw ? tw + SCALE1(8) : 0);
	char disp[300];
	int w = GFX_truncateText(font.large, text, disp, avail - off, SCALE1(BUTTON_PADDING * 2));
	SDL_Color c = COLOR_WHITE;
	if (sel) { GFX_blitPill(ASSET_WHITE_PILL, s, &(SDL_Rect){SCALE1(PADDING), y, w + off, SCALE1(PILL_SIZE)}); c = COLOR_BLACK; }
	if (dir) {
		Uint32 fc = SDL_MapRGB(s->format, sel ? 0 : 255, sel ? 0 : 255, sel ? 0 : 255);
		int fx = SCALE1(PADDING + BUTTON_PADDING), fy = y + SCALE1(10);
		Mu_fill(s, fx, fy, SCALE1(6), SCALE1(2), fc);
		Mu_fill(s, fx, fy + SCALE1(2), SCALE1(13), SCALE1(9), fc);
	}
	SDL_Surface* t = TTF_RenderUTF8_Blended(font.large, disp, c);
	if (t) { SDL_BlitSurface(t, NULL, s, &(SDL_Rect){SCALE1(PADDING + BUTTON_PADDING) + off, y + SCALE1(4)}); SDL_FreeSurface(t); }
	if (tw) Mu_tagPill(s, y, tag, playing);
}

static void Mu_books(SDL_Surface* screen) {
	char cwd[700];
	snprintf(cwd, sizeof(cwd), "%s", MU_BOOKS_ROOT);
	int depth = 0, hsel[16] = {0}, htop[16] = {0};
	MuBook* items = NULL; int n = 0;
	MuBPos* ps = NULL; int pn = 0;
	MuBMeta* ms = NULL; int mn = 0;
	int sel = 0, top = 0, dirty = 1, show_setting = 0, reload = 1;
	Mu_cmd("scanbooks"); // musicd reads the book name, author and chapter of every file in the background
	unsigned long next_pos = 0;
	while (!quit) {
		if (reload) {
			free(items); free(ps); free(ms);
			items = Mu_bookList(cwd, &n);
			ps = Mu_bookPosLoad(&pn);
			ms = Mu_bookMetaLoad(&mn);
			sel = hsel[depth]; top = htop[depth];
			if (sel >= n) sel = n ? n - 1 : 0;
			if (top > sel) top = sel;
			reload = 0; dirty = 1;
			next_pos = SDL_GetTicks() + 2000;
		}
		GFX_startFrame();
		PAD_poll();
		PWR_update(&dirty, &show_setting, MU_BEFORE_SLEEP, MU_AFTER_SLEEP);
		if (exists(MU_WOKE)) break;
		Mu_poll(&dirty);
		if (Mu_globalKeys(1)) dirty = 1;
		unsigned long now = SDL_GetTicks();
		if (now >= next_pos) { // progress is saved by musicd every few seconds
			next_pos = now + 2000;
			free(ps); ps = Mu_bookPosLoad(&pn);
			free(ms); ms = Mu_bookMetaLoad(&mn);
			dirty = 1;
		}
		if (n > 0 && Mu_listNav(&sel, n, &top)) dirty = 1;
		if (PAD_justPressed(BTN_B)) {
			if (depth == 0) break;
			char* sl = strrchr(cwd, '/');
			if (sl) *sl = 0;
			depth--; reload = 1;
			continue;
		}
		if (n > 0 && PAD_justPressed(BTN_A)) {
			if (items[sel].dir) {
				if (depth < 15) {
					hsel[depth] = sel; htop[depth] = top;
					snprintf(cwd + strlen(cwd), sizeof(cwd) - strlen(cwd), "/%s", items[sel].name);
					depth++; hsel[depth] = htop[depth] = 0; reload = 1;
					continue;
				}
			}
			else {
				char c[800];
				snprintf(c, sizeof(c), "playpath %s", items[sel].path);
				Mu_cmd(c);
				mu_next_poll = 0;
				dirty = 1;
			}
		}
		if (n > 0 && !items[sel].dir && PAD_justPressed(BTN_X)) { // forget the saved position: the book starts from the beginning
			char c[800];
			snprintf(c, sizeof(c), "forget %s", items[sel].path);
			Mu_cmd(c);
			usleep(250000);
			free(ps); ps = Mu_bookPosLoad(&pn);
			dirty = 1;
		}
		if (dirty && !reload) {
			GFX_clear(screen);
			char hdr[700];
			snprintf(hdr, sizeof(hdr), "Audiobooks%s", cwd + strlen(MU_BOOKS_ROOT));
			Mu_header(screen, hdr);
			if (n == 0) GFX_blitMessage(font.large, "No audiobooks found", screen, &(SDL_Rect){0, 0, screen->w, screen->h});
			for (int j = 0; j < MU_ROWS && top + j < n; j++) {
				MuBook* b = &items[top + j];
				char tag[24] = "";
				int playing = 0;
				if (!b->dir) {
					int pos = -1, dur = 0;
					int current = mu.path[0] && !strcmp(mu.path, b->path) && (mu.playing || mu.paused);
					if (current) { pos = mu.pos; dur = mu.dur; playing = mu.playing; }
					else for (int k = 0; k < pn; k++) if (!strcmp(ps[k].path, b->path)) { pos = ps[k].pos; dur = ps[k].dur; break; }
					if (current && mu.playing) snprintf(tag, sizeof(tag), "PLAYING");
					else if (pos >= 0 && dur > 0 && pos >= dur - 10) snprintf(tag, sizeof(tag), "DONE");
					else if (pos >= 3 && dur > 0) snprintf(tag, sizeof(tag), "%d%%", (int)((long long)pos * 100 / dur));
					else if (pos >= 3) snprintf(tag, sizeof(tag), "STARTED");
				}
				char label[420];
				snprintf(label, sizeof(label), "%s", b->name);
				if (!b->dir) { // name of the book from its tags, with the chapter when the file is one of several
					for (int k = 0; k < mn; k++) if (!strcmp(ms[k].path, b->path)) {
						if (ms[k].book[0]) {
							if (ms[k].chapter[0] && strcasecmp(ms[k].chapter, ms[k].book)) snprintf(label, sizeof(label), "%s - %s", ms[k].book, ms[k].chapter);
							else snprintf(label, sizeof(label), "%s", ms[k].book);
						}
						break;
					}
				}
				Mu_bookRow(screen, j, label, top + j == sel, b->dir, tag, playing);
			}
			GFX_blitHardwareGroup(screen, show_setting);
			MU_CLOCK(screen);
			char* h1[] = { "B", "BACK", "X", "RESET", NULL };
			char* h2[] = { "B", "BACK", NULL };
			char** hv[] = { h1, h2 };
			char* hr[] = { "A", (n > 0 && items[sel].dir) ? "OPEN" : "PLAY", NULL };
			Mu_hintsFit(screen, hv, 2, hr);
			GFX_flip(screen);
			dirty = 0;
		}
		else GFX_sync();
	}
	free(items);
	free(ps);
	free(ms);
}

static void Mu_action(SDL_Surface* screen, int sel) {
	switch (sel) {
		case 0: Mu_cmd(mu.book ? "speed" : "shuffle"); break;
		case 1: Mu_cmd("prev"); break;
		case 2: if (mu.count == 0 && !mu.book) { if (MU_FULL_OK) Mu_lib(screen); } else Mu_cmd("toggle"); break;
		case 3: Mu_cmd("next"); break;
		case 4: if (!mu.book) Mu_cmd("repeat"); break;
	}
}

static void Mu_tickDirty(int* dirty) {
	static unsigned long last_tick = 0;
	unsigned long now = SDL_GetTicks();
	if (mu.playing && now - last_tick >= 1000) { last_tick = now; *dirty = 1; }
	if (mu_flash_until && now >= mu_flash_until) { mu_flash_until = 0; mu_flash_idx = -1; *dirty = 1; }
}

// Player (wake=0) o Pantalla de bloqueo (wake=1: solo A, START, L1, R1 y POWER; A x3 vuelve al Home). Devuelve 1 si hay que volver al Home.
static int Mu_full(SDL_Surface* screen, int wake) {
	int focus = 0, sel = 2, dirty = 1, show_setting = 0, acount = 0, ret = 0;
	Mu_visLoad();
	mu_wantpos = 1; mu_next_poll = 0;
	if (wake) GFX_transitionInRequest(); // la Pantalla de bloqueo aparece desde negro
	while (!quit) {
		MU_MUTE(0);
		MU_NAVMASK(wake ? (BTN_A|BTN_B|BTN_START|BTN_L1|BTN_R1|BTN_POWER) : 0); // en la Pantalla de bloqueo solo suenan los botones con funcion
		GFX_startFrame();
		PAD_poll();
		PWR_update(&dirty, &show_setting, MU_BEFORE_SLEEP, MU_AFTER_SLEEP);
		if (Mu_checkWoke()) { wake = 1; acount = 0; dirty = 1; GFX_transitionInRequest(); } // vuelve a aparecer desde negro
		Mu_poll(&dirty);
		Mu_tickDirty(&dirty);
		if (Mu_globalKeys(0)) dirty = 1;
		if (wake) {
			if (PAD_justPressed(BTN_B) && acount > 0) { acount--; dirty = 1; } // B quita una pulsacion y el punto vuelve a gris
			if (PAD_justPressed(BTN_A)) {
				acount++; dirty = 1;
				if (acount >= 3) {
					Mu_drawFull(screen, -1, -1, 1, acount, 0);
					GFX_flip(screen);
					MU_UNLOCK_SOUND();
					SDL_Delay(500);
					ret = 1; break;
				}
			}
		}
		else {
			if (PAD_justPressed(BTN_B)) { MU_CLICK(); break; }
			if (PAD_justPressed(BTN_SELECT)) { Mu_visNext(); dirty = 1; }
			if (PAD_justRepeated(BTN_UP)) { if (focus == 4) focus = 3; else if (focus == 3) focus = 0; else if (focus > 0) focus--; dirty = 1; }
			else if (PAD_justRepeated(BTN_DOWN)) { if (focus == 3) focus = 4; else if (focus < 2) focus++; dirty = 1; }
			else if (focus == 1 && PAD_justRepeated(BTN_RIGHT)) { focus = 3; dirty = 1; }
			else if (focus == 3 && PAD_justRepeated(BTN_LEFT)) { focus = 1; dirty = 1; }
			else if (focus == 2 && PAD_justRepeated(BTN_RIGHT)) { focus = 4; dirty = 1; }
			else if (focus == 4 && PAD_justRepeated(BTN_LEFT)) { focus = 2; dirty = 1; }
			else if (focus == 0 && PAD_justRepeated(BTN_LEFT)) { if (sel > 0) sel--; dirty = 1; }
			else if (focus == 0 && PAD_justRepeated(BTN_RIGHT)) { if (sel < (mu.book ? 3 : 4)) sel++; dirty = 1; }
			else if (PAD_justPressed(BTN_A)) {
				if (focus == 0) Mu_action(screen, sel);
				else if (focus == 1) Mu_lib(screen);
				else if (focus == 2) Mu_queue(screen);
				else if (focus == 4) Mu_books(screen);
				else Mu_images(screen);
				mu_wantpos = 1; mu_next_poll = 0; dirty = 1;
				PAD_reset();
			}
		}
		if (dirty) {
			Mu_drawFull(screen, focus, sel, wake, acount, show_setting);
			GFX_flip(screen);
			dirty = 0;
		}
		else GFX_sync();
	}
	mu_wantpos = 0;
	MU_MUTE(0);
	MU_NAVMASK(0);
	return ret;
}

// Mini Player: el Home se oscurece y solo se controlan las capsulas.
static void Mu_invoke(SDL_Surface* screen) {
	if (mu_bg && mu_bg->w==screen->w && mu_bg->h==screen->h) SDL_BlitSurface(mu_bg, NULL, screen, NULL);
	SDL_Surface* bg = SDL_ConvertSurface(screen, screen->format, 0);
	int sel = 2, dirty = 1, show_setting = 0;
	if (!bg) return;
	Mu_visLoad();
	MU_CLICK();
	PAD_reset();
	mu_wantpos = 1; mu_next_poll = 0;
	while (!quit) {
		GFX_startFrame();
		PAD_poll();
		PWR_update(&dirty, &show_setting, MU_BEFORE_SLEEP, MU_AFTER_SLEEP);
		if (Mu_checkWoke()) {
			int home = Mu_full(screen, 1);
			mu_wantpos = 1;
			PAD_reset(); dirty = 1;
			if (home) { GFX_transitionInRequest(); break; } // se desbloqueo: el Home se revela
		}
		Mu_poll(&dirty);
		Mu_tickDirty(&dirty);
		if (PAD_justPressed(BTN_B)) { MU_CLICK(); break; }
		if ((PAD_isPressed(BTN_L2) && PAD_isPressed(BTN_R2)) && (PAD_justPressed(BTN_L2) || PAD_justPressed(BTN_R2))) break;
		if (PAD_justPressed(BTN_SELECT)) { Mu_visNext(); dirty = 1; }
		if (Mu_globalKeys(0)) dirty = 1;
		if (PAD_justRepeated(BTN_LEFT)) { if (sel > 1) sel--; dirty = 1; }
		else if (PAD_justRepeated(BTN_RIGHT)) { if (sel < 3) sel++; dirty = 1; }
		else if (PAD_justPressed(BTN_A)) { Mu_action(screen, sel); PAD_reset(); dirty = 1; }
		else if (MU_FULL_OK && (PAD_justPressed(BTN_Y) || PAD_justPressed(BTN_R3))) {
			MU_CLICK();
			int home = Mu_full(screen, 0);
			mu_wantpos = 1;
			PAD_reset(); dirty = 1;
			if (home) { GFX_transitionInRequest(); break; } // se desbloqueo: el Home se revela
		}
		if (dirty) {
			SDL_BlitSurface(bg, NULL, screen, NULL);
			Mu_dim(screen);
			Mu_drawMini(screen, sel, show_setting);
			GFX_flip(screen);
			dirty = 0;
		}
		else GFX_sync();
	}
	mu_wantpos = 0;
	SDL_FreeSurface(bg);
}

// la consola acaba de despertar: se dibuja la Pantalla de bloqueo con la luz aun apagada (evita ver el Home un instante)
static void Mu_wakeDraw(void) {
	if (!mu_screen) return;
	Mu_read(&mu);
	int black = GFX_transitionOn(); // con transiciones, la pantalla enciende en negro y la Pantalla de bloqueo se revela
	if (black) GFX_clear(mu_screen); else Mu_drawFull(mu_screen, -1, -1, 1, 0, 0);
	GFX_flip(mu_screen);
	SDL_Delay(25);
	if (black) GFX_clear(mu_screen); else Mu_drawFull(mu_screen, -1, -1, 1, 0, 0); // segundo buffer, por si la pantalla usa doble buffer
	GFX_flip(mu_screen);
	SDL_Delay(25);
}

// llamado en cada pantalla "Home" despues de PWR_update. Devuelve 1 si se mostro el reproductor.
static int Mu_hook(SDL_Surface* screen, int* dirty) {
	Mu_poll(dirty);
	int ran = 0;
	if (Mu_checkWoke()) { Mu_full(screen, 1); ran = 1; GFX_transitionInRequest(); } // al salir de la Pantalla de bloqueo el Home se revela
	else if (PAD_isPressed(BTN_L2) && PAD_isPressed(BTN_R2) && (PAD_justPressed(BTN_L2) || PAD_justPressed(BTN_R2))) { Mu_invoke(screen); ran = 1; }
	if (ran) { *dirty = 1; PAD_reset(); }
	return ran;
}
// lock screen after sleep from screens that are not the Home (cheats, achievements...)
static int Mu_hookWake(SDL_Surface* screen, int* dirty) {
	if (!Mu_checkWoke()) return 0;
	Mu_full(screen, 1);
	GFX_transitionInRequest();
	*dirty = 1; PAD_reset();
	return 1;
}
/* ===================== fin reproductor de musica ===================== */
#endif
