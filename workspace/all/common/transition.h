// MaxUI: transicion de cuadricula de cuadros (disolver / revelar). Solo cabecera: la usan api.c (minui, minarch),
// GBADS y los overlays. El interruptor es un archivo: SHARED_USERDATA_PATH/transitions_off existe = desactivadas.
#ifndef MAXUI_TRANSITION_H
#define MAXUI_TRANSITION_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>

#ifndef TR_FLAG_PATH
#define TR_FLAG_PATH "/storage/roms/.userdata/shared/transitions_off"
#endif
#define TR_MS 320 // duracion total
#define TR_COLS 14 // cuadros a lo ancho; el alto sale del mismo tamano de cuadro

typedef void (*TR_flipFn)(SDL_Surface* screen);

static uint32_t tr_checked_at = 0;
static int tr_on = 1;
static int TR_holdMs = 0; // pantalla negra antes de revelar (arranque en frio: el panel tarda en mostrar imagen)
static int TR_enabled(void) {
	uint32_t now = SDL_GetTicks();
	if (!tr_checked_at || now-tr_checked_at>1000) { tr_checked_at = now ? now : 1; tr_on = access(TR_FLAG_PATH, F_OK)!=0; }
	return tr_on;
}
// escribe el archivo y actualiza la lectura guardada al mismo tiempo (Options no espera el segundo de cache)
static void TR_setEnabled(int on) {
	if (on) unlink(TR_FLAG_PATH);
	else { FILE* f = fopen(TR_FLAG_PATH, "w"); if (f) { fputs("1\n", f); fclose(f); } }
	sync();
	tr_on = on;
	tr_checked_at = SDL_GetTicks() ? SDL_GetTicks() : 1;
}

// 0..1000: cuanto del cuadro (cx,cy) esta cubierto en el instante p (0..1000). La onda avanza en diagonal con un poco de azar.
static int TR_cover(int cx, int cy, int cols, int rows, int p) {
	uint32_t h = (uint32_t)(cx*73856093) ^ (uint32_t)(cy*19349663);
	h ^= h>>13; h *= 0x5bd1e995; h ^= h>>15;
	int jitter = h % 200; // 0..199
	int diag = (cx+cy) * 600 / (cols+rows-2); // 0..600
	int start = diag + jitter; // 0..799
	int a = (p - start) * 1000 / 200; // cada cuadro tarda 200
	return a<0 ? 0 : (a>1000 ? 1000 : a);
}

// dibuja la cuadricula sobre screen en el instante p (0..1000). reveal=0: cuadros que cubren; reveal=1: cuadros que se retiran.
static void TR_draw(SDL_Surface* screen, int reveal, int p) {
	int cell = (screen->w > screen->h ? screen->w : screen->h) / TR_COLS;
	if (cell < 4) cell = 4;
	int cols = (screen->w + cell - 1) / cell;
	int rows = (screen->h + cell - 1) / cell;
	uint32_t black = SDL_MapRGB(screen->format, 0, 0, 0);
	for (int cy=0; cy<rows; cy++) for (int cx=0; cx<cols; cx++) {
		int a = TR_cover(cx, cy, cols, rows, p);
		if (reveal) a = 1000 - a;
		if (a <= 0) continue;
		int s = cell * a / 1000;
		if (a >= 1000) s = cell;
		if (s < 1) continue;
		SDL_Rect r = { cx*cell + (cell-s)/2, cy*cell + (cell-s)/2, s, s };
		SDL_FillRect(screen, &r, black);
	}
}

// reveal=0: la imagen actual se cubre de negro. reveal=1: sale de negro y deja ver la imagen actual.
// Bloquea hasta terminar y deja el cuadro final ya mostrado (negro para reveal=0, imagen para reveal=1).
// Para pantallas que no se redibujan cada cuadro (menus). En juegos se usa TR_draw sobre cada cuadro vivo.
static void TR_run(SDL_Surface* screen, int reveal, TR_flipFn flip) {
	if (!screen || !flip || !TR_enabled()) return;
	SDL_Surface* snap = SDL_ConvertSurface(screen, screen->format, 0);
	if (!snap) return;
	uint32_t black = SDL_MapRGB(screen->format, 0, 0, 0);
	if (reveal && TR_holdMs > 0) {
		SDL_FillRect(screen, NULL, black);
		flip(screen);
		SDL_Delay(TR_holdMs);
		TR_holdMs = 0;
	}
	uint32_t t0 = SDL_GetTicks();
	int p = 0;
	do {
		p = (int)((SDL_GetTicks() - t0) * 1000 / TR_MS);
		if (p > 1000) p = 1000;
		SDL_BlitSurface(snap, NULL, screen, NULL);
		TR_draw(screen, reveal, p);
		flip(screen);
	} while (p < 1000);
	if (reveal) { SDL_BlitSurface(snap, NULL, screen, NULL); flip(screen); }
	else { SDL_FillRect(screen, NULL, black); flip(screen); }
	SDL_FreeSurface(snap);
}

// igual que TR_draw pero sobre un SDL_Renderer (W x H en pantalla). Lo usa la plataforma: en juego el cuadro del core va directo
// a la textura y no pasa por la superficie "screen". La cuadricula se arma en memoria y se pone como textura con transparencia
// (el mismo camino que los avisos/toasts, que ya se ven en juego), en vez de SDL_RenderFillRect.
static SDL_Texture* tr_tex = NULL;
static uint32_t* tr_buf = NULL;
static int tr_tex_w = 0, tr_tex_h = 0;
// llena buf (W x H, ARGB) con los cuadros negros opacos; lo demas transparente
static void TR_fillBuf(uint32_t* buf, int W, int H, int reveal, int p) {
	int cell = (W > H ? W : H) / TR_COLS;
	if (cell < 4) cell = 4;
	int cols = (W + cell - 1) / cell;
	int rows = (H + cell - 1) / cell;
	memset(buf, 0, (size_t)W * H * 4);
	for (int cy=0; cy<rows; cy++) for (int cx=0; cx<cols; cx++) {
		int a = TR_cover(cx, cy, cols, rows, p);
		if (reveal) a = 1000 - a;
		if (a <= 0) continue;
		int s = cell * a / 1000;
		if (a >= 1000) s = cell;
		if (s < 1) continue;
		int x0 = cx*cell + (cell-s)/2, y0 = cy*cell + (cell-s)/2;
		int x1 = x0 + s, y1 = y0 + s;
		if (x1 > W) x1 = W;
		if (y1 > H) y1 = H;
		for (int y=y0; y<y1; y++) {
			uint32_t* row = buf + (size_t)y * W;
			for (int x=x0; x<x1; x++) row[x] = 0xFF000000; // negro opaco
		}
	}
}
static void TR_drawRenderer(SDL_Renderer* rd, int W, int H, int reveal, int p) {
	if (!tr_tex || tr_tex_w != W || tr_tex_h != H) {
		if (tr_tex) SDL_DestroyTexture(tr_tex);
		free(tr_buf);
		tr_buf = (uint32_t*)malloc((size_t)W * H * 4);
		tr_tex = SDL_CreateTexture(rd, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, W, H);
		tr_tex_w = W; tr_tex_h = H;
		if (tr_tex) SDL_SetTextureBlendMode(tr_tex, SDL_BLENDMODE_BLEND);
	}
	if (!tr_tex || !tr_buf) return;
	TR_fillBuf(tr_buf, W, H, reveal, p);
	SDL_UpdateTexture(tr_tex, NULL, tr_buf, W * 4);
	SDL_RenderCopy(rd, tr_tex, NULL, NULL);
}
// variante para los overlays (Pico-8, NDS), que viven dentro de otro programa: ahi una textura "streaming" propia hizo caer
// SDL_RenderCopy (puntero nulo dentro de libSDL2); se usa en su lugar el mismo camino que sus propias texturas (CreateTextureFromSurface)
// copia una textura que cubre toda la pantalla con rectangulos explicitos (nunca NULL): SDL_RenderCopy con destino NULL cayo dentro de la
// libSDL2 de Drastic; con rectangulos explicitos es el mismo camino que usan las texturas del propio overlay
// si un overlay necesita otra via de copia (p.ej. SDL_RenderCopyF en Drastic), la pone aqui
static void (*TR_copyHook)(SDL_Renderer*, SDL_Texture*, int, int) = NULL;
static void TR_copyFull(SDL_Renderer* rd, SDL_Texture* t, int W, int H) {
	if (TR_copyHook) { TR_copyHook(rd, t, W, H); return; }
	SDL_Rect src = { 0, 0, W, H };
	SDL_Rect dst = { 0, 0, W, H };
	int lw = 0, lh = 0;
	SDL_RenderGetLogicalSize(rd, &lw, &lh); // si el juego usa tamano logico, el destino va en esas unidades
	if (lw > 0 && lh > 0) { dst.w = lw; dst.h = lh; }
	SDL_RenderCopy(rd, t, &src, &dst);
}
static void TR_drawRendererS(SDL_Renderer* rd, int W, int H, int reveal, int p) {
	static uint32_t* buf = NULL;
	static int bw = 0, bh = 0;
	if (!buf || bw != W || bh != H) {
		free(buf);
		buf = (uint32_t*)malloc((size_t)W * H * 4);
		bw = W; bh = H;
	}
	if (!buf) return;
	TR_fillBuf(buf, W, H, reveal, p);
	SDL_Surface* s = SDL_CreateRGBSurfaceFrom(buf, W, H, 32, W * 4, 0x00FF0000, 0x0000FF00, 0x000000FF, 0xFF000000);
	if (!s) return;
	SDL_Texture* t = SDL_CreateTextureFromSurface(rd, s);
	SDL_FreeSurface(s);
	if (!t) return;
	SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
	TR_copyFull(rd, t, W, H);
	SDL_DestroyTexture(t);
}

#endif
