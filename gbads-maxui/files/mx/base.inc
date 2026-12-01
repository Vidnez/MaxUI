/* MaxUI-style pause menu for GBA DS: the look of the Pico-8 / NDS overlays (pills, assets@2x.png, BPreplay font from
 * the system res/ folder), drawn on the window's renderer over the dimmed game. Kept in its own file so it stays
 * apart from upstream's code (see patches/). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <dirent.h>
#include <time.h>
#include <fcntl.h>
#include <spawn.h>
#include <math.h>
#include <signal.h>
#include <sys/wait.h>
#include <stdint.h>
#include <sys/stat.h>
#include <stdbool.h>
#include <SDL.h>
#include "mxmenu.h"
#include "battery_ring.h"
#include "lowbat.h"
#include "transition.h" /* the grid-of-squares transition shared with MaxUI (the same file as MaxUI's workspace/all/common/transition.h) */

#define SCR  720
#define S 2
#define PAD        (40 * S)
#define PILL       (30 * S)
#define BTN        (20 * S)
#define BTN_MARGIN (5 * S)
#define BTN_PAD    (12 * S)
#define OPT_PAD    (8 * S)
#define MINV(a,b) ((a) < (b) ? (a) : (b))
#define MAXV(a,b) ((a) > (b) ? (a) : (b))
#define CLK_DIR_ENV "SHARED_USERDATA_PATH"

static void logf_(const char *m) { fprintf(stderr, "mxmenu: %s\n", m); }
static char exe_dir[400] = ".";
static const char *res_path(const char *f) {
    static char p[520];
    const char *sys = getenv("SYSTEM_PATH");
    snprintf(p, sizeof(p), "%s/res/%s", (sys && sys[0]) ? sys : "/storage/roms/.system", f);
    if (access(p, F_OK) != 0) snprintf(p, sizeof(p), "/storage/roms/.system/res/%s", f);
    if (access(p, F_OK) != 0) snprintf(p, sizeof(p), "%s/res/%s", exe_dir, f);
    return p;
}
static void *f_large, *f_medium, *f_small, *f_tiny;
static int ttf_tried = 0;
static int (*p_init)(void);
static void *(*p_open)(const char *, int);
static SDL_Surface *(*p_render)(void *, const char *, SDL_Color);
static int (*p_size)(void *, const char *, int *, int *);

static void ttf_init(void) {
    if (ttf_tried) return;
    ttf_tried = 1;
    void *h = dlopen("libSDL2_ttf-2.0.so.0", RTLD_NOW);
    if (!h) {
        char p[480]; snprintf(p, sizeof(p), "%s/libSDL2_ttf-2.0.so.0", exe_dir);
        h = dlopen(p, RTLD_NOW);
    }
    if (!h) { logf_("no encuentro libSDL2_ttf"); return; }
    p_init = dlsym(h, "TTF_Init");
    p_open = dlsym(h, "TTF_OpenFont");
    p_render = dlsym(h, "TTF_RenderUTF8_Blended");
    p_size = dlsym(h, "TTF_SizeUTF8");
    if (!p_init || !p_open || !p_render || !p_size) { logf_("faltan simbolos ttf"); p_render = NULL; return; }
    p_init();
    f_large  = p_open(res_path("BPreplayBold-unhinted.otf"), 16 * S);
    f_medium = p_open(res_path("BPreplayBold-unhinted.otf"), 14 * S);
    f_small  = p_open(res_path("BPreplayBold-unhinted.otf"), 12 * S);
    f_tiny   = p_open(res_path("BPreplayBold-unhinted.otf"), 10 * S);
    if (!f_large) logf_("no pude abrir la fuente");
}

static int text_size_h(void *f);
static void text_size(void *f, const char *s, int *w, int *h) {
    int tw = (int)strlen(s) * 8, th = 20;
    if (f && p_size) p_size(f, s, &tw, &th);
    if (w) *w = tw;
    if (h) *h = th;
}
static int text_w(void *f, const char *s) { int w; text_size(f, s, &w, NULL); return w; }
static int text_size_h(void *f) { int h; text_size(f, "Ag", NULL, &h); return h; }

static int g_alpha = 255;   /* the opacity the pictures and texts are copied with (the faded hints) */
static void cp(SDL_Renderer *r, SDL_Texture *t, const SDL_Rect *s, const SDL_Rect *d) {
    if (!t) return;
    if (g_alpha < 255) { SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND); SDL_SetTextureAlphaMod(t, g_alpha); }
    SDL_RenderCopy(r, t, s, d);
    if (g_alpha < 255) SDL_SetTextureAlphaMod(t, 255);
}

static void text_tl(SDL_Renderer *r, void *f, const char *s, int x, int y, SDL_Color c) {
    if (!f || !p_render || !s[0]) return;
    SDL_Surface *surf = p_render(f, s, c);
    if (!surf) return;
    SDL_Texture *t = SDL_CreateTextureFromSurface(r, surf);
    if (t) {
        SDL_Rect d = { x, y, surf->w, surf->h };
        cp(r, t, NULL, &d);
        SDL_DestroyTexture(t);
    }
    SDL_FreeSurface(surf);
}

enum { A_WHITE_PILL, A_BLACK_PILL, A_GRAY_PILL, A_OPTION, A_BUTTON, A_STATE_BG, A_PAGE, A_DOT, A_BAR, A_BAR_BG, A_COUNT };
static SDL_Rect arect[A_COUNT] = {
    { 1*S,  1*S, 30*S, 30*S }, { 33*S,  1*S, 30*S, 30*S }, { 65*S, 1*S, 30*S, 30*S },
    { 97*S, 1*S, 20*S, 20*S }, {  1*S, 33*S, 20*S, 20*S },
    { 23*S, 54*S,  8*S,  8*S }, { 39*S, 54*S,  6*S,  6*S }, { 33*S, 54*S, 2*S, 2*S },
    { 33*S, 58*S,  4*S,  4*S }, { 85*S, 56*S,  4*S,  4*S }
};
static SDL_Rect r_scroll_up   = { 97*S, 23*S, 24*S, 6*S };
static SDL_Rect r_scroll_down = { 97*S, 31*S, 24*S, 6*S };
static SDL_Rect r_bri  = { 23*S, 33*S, 19*S, 19*S };
static SDL_Rect r_vol  = { 44*S, 33*S, 18*S, 16*S };
static SDL_Rect r_mute = { 44*S, 33*S, 10*S, 16*S };
static SDL_Rect r_bat      = { 47*S, 51*S, 17*S, 10*S };
static SDL_Rect r_bat_low  = { 66*S, 51*S, 17*S, 10*S };
static SDL_Rect r_fill     = { 81*S, 33*S, 12*S,  6*S };
static SDL_Rect r_fill_low = {  1*S, 55*S, 12*S,  6*S };
static SDL_Rect r_bolt     = { 81*S, 41*S, 12*S,  6*S };
static Uint8 acol[A_COUNT][3];
static SDL_Texture *sheet = NULL;
static SDL_Renderer *sheet_r = NULL;
static SDL_Surface *(*p_imgload)(const char *) = NULL;

static int img_ready(void) {
    if (!p_imgload) {
        void *h = dlopen("libSDL2_image-2.0.so.0", RTLD_NOW);
        if (h) p_imgload = dlsym(h, "IMG_Load");
    }
    return p_imgload != NULL;
}

static void sheet_load(SDL_Renderer *r) {
    if (sheet_r == r) return;
    sheet_r = r; sheet = NULL;
    if (!img_ready()) return;
    SDL_Surface *raw = p_imgload(res_path("assets@2x.png"));
    if (!raw) { logf_("no cargo assets@2x.png"); return; }
    SDL_Surface *s = SDL_ConvertSurfaceFormat(raw, SDL_PIXELFORMAT_ARGB8888, 0);
    SDL_FreeSurface(raw);
    if (!s) return;
    for (int i = 0; i < A_COUNT; i++) {
        int xx = arect[i].x + arect[i].w / 2, yy = arect[i].y + arect[i].h / 2;
        Uint32 px = ((Uint32 *)((Uint8 *)s->pixels + yy * s->pitch))[xx];
        SDL_GetRGB(px, s->format, &acol[i][0], &acol[i][1], &acol[i][2]);
    }
    sheet = SDL_CreateTextureFromSurface(r, s);
    SDL_FreeSurface(s);
    if (sheet) SDL_SetTextureBlendMode(sheet, SDL_BLENDMODE_BLEND);
}

static void asset(SDL_Renderer *r, const SDL_Rect *src, int x, int y) {
    if (!sheet) return;
    SDL_Rect d = { x, y, src->w, src->h };
    cp(r, sheet, src, &d);
}

static void pill(SDL_Renderer *r, int a, int x, int y, int w, int h) {
    if (!sheet) return;
    SDL_Rect s = arect[a];
    int rad = h / 2;
    if (w < h) w = h;
    int mid = w - h;
    SDL_Rect sl = { s.x, s.y, rad, h }, dl = { x, y, rad, h };
    cp(r, sheet, &sl, &dl);
    x += rad;
    if (mid > 0) {
        SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
        SDL_SetRenderDrawColor(r, acol[a][0], acol[a][1], acol[a][2], 255);
        SDL_Rect f = { x, y, mid, h };
        SDL_RenderFillRect(r, &f);
        x += mid;
    }
    SDL_Rect sr = { s.x + rad, s.y, rad, h }, dr = { x, y, rad, h };
    cp(r, sheet, &sr, &dr);
}

static void box_rect(SDL_Renderer *r, int a, int x, int y, int w, int h) {
    if (!sheet) return;
    SDL_Rect s0 = arect[a];
    int d = s0.w, rad = d / 2;
    SDL_Rect c;
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
    SDL_SetRenderDrawColor(r, acol[a][0], acol[a][1], acol[a][2], 255);
    SDL_Rect f1 = { x + rad, y, w - d, rad };      SDL_RenderFillRect(r, &f1);
    SDL_Rect f2 = { x, y + rad, w, h - d };        SDL_RenderFillRect(r, &f2);
    SDL_Rect f3 = { x + rad, y + h - rad, w - d, rad }; SDL_RenderFillRect(r, &f3);
    c = (SDL_Rect){ s0.x,       s0.y,       rad, rad }; SDL_Rect d1 = { x,           y,           rad, rad }; cp(r, sheet, &c, &d1);
    c = (SDL_Rect){ s0.x + rad, s0.y,       rad, rad }; SDL_Rect d2 = { x + w - rad, y,           rad, rad }; cp(r, sheet, &c, &d2);
    c = (SDL_Rect){ s0.x,       s0.y + rad, rad, rad }; SDL_Rect d3 = { x,           y + h - rad, rad, rad }; cp(r, sheet, &c, &d3);
    c = (SDL_Rect){ s0.x + rad, s0.y + rad, rad, rad }; SDL_Rect d4 = { x + w - rad, y + h - rad, rad, rad }; cp(r, sheet, &c, &d4);
}

static int bat_pct = 100, bat_chg = 0;

static int read_file(const char *p, char *buf, int n) {
    FILE *f = fopen(p, "r");
    if (!f) return 0;
    int ok = fgets(buf, n, f) != NULL;
    fclose(f);
    return ok;
}
static void read_battery(void) {
    DIR *d = opendir("/sys/class/power_supply");
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char p[320], buf[64];
        snprintf(p, sizeof(p), "/sys/class/power_supply/%s/type", e->d_name);
        if (!read_file(p, buf, sizeof(buf)) || strncmp(buf, "Battery", 7)) continue;
        snprintf(p, sizeof(p), "/sys/class/power_supply/%s/capacity", e->d_name);
        if (read_file(p, buf, sizeof(buf))) bat_pct = atoi(buf);
        snprintf(p, sizeof(p), "/sys/class/power_supply/%s/status", e->d_name);
        if (read_file(p, buf, sizeof(buf))) bat_chg = (!strncmp(buf, "Charging", 8));
        break;
    }
    closedir(d);
}

/* porcentaje de bateria dentro del icono (MaxUI Options > Battery Style): Percentage es el predeterminado, el archivo battery_icon = Icon */
static void *f_batn2, *f_batn3;
static int batpct_tried;
static int batpct_on(void) {   /* Percentage (aro) es el predeterminado; el archivo battery_icon = Icon */
    static uint32_t at = 0;
    static int on = 1;
    uint32_t now = SDL_GetTicks();
    if (!at || now - at > 1000) { at = now ? now : 1; { const char *ud = getenv("SHARED_USERDATA_PATH"); char fp[400]; snprintf(fp, sizeof(fp), "%s/battery_icon", (ud && ud[0]) ? ud : "/storage/roms/.userdata/shared"); on = access(fp, F_OK) != 0; } }
    return on;
}
/* x,y: esquina del icono. Dibuja el numero en la fuente de las guias; devuelve 1 si lo dibujo */
__attribute__((unused)) static int battery_number(SDL_Renderer *r, int x, int y, int pct) {
    if (!batpct_on() || !p_open || !p_render) return 0;
    if (!batpct_tried) {
        batpct_tried = 1;
        f_batn2 = p_open(res_path("mono.ttf"), 7 * S);
        f_batn3 = p_open(res_path("mono.ttf"), 6 * S);
    }
    void *f = pct >= 100 ? f_batn3 : f_batn2;
    if (!f) return 0;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    char buf[8];
    snprintf(buf, sizeof(buf), "%d", pct);
    int tw, th;
    text_size(f, buf, &tw, &th);
    SDL_Color white = { 255, 255, 255, 255 };
    text_tl(r, f, buf, x + 3 * S + (12 * S - tw) / 2, y + 2 * S + (6 * S - th) / 2, white);
    return 1;
}

/* aro de bateria (MaxUI Options > Battery Style > Percentage): numero dentro de un aro; verde cargando, blanco, rojo a 20 o menos */
static SDL_Texture *br_tex;
static SDL_Renderer *br_r;
static int br_key = -1;
static void *br_font;
static int br_font_tried;
static void battery_ring(SDL_Renderer *r, int ox, int oy, int pct, int chg) {
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    int D = PILL - 6 * S, thick = 2 * S;
    int key = pct * 4 + (chg ? 2 : 0) + (pct <= 20 ? 1 : 0);
    if (!br_tex || br_r != r || br_key != key) {
        if (br_tex && br_r == r) SDL_DestroyTexture(br_tex);
        br_tex = NULL;
        uint32_t *px = (uint32_t *)malloc((size_t)D * D * 4);
        if (px) {
            int cr, cg, cb;
            BR_color(pct, chg, &cr, &cg, &cb);
            BR_fill(px, D, thick, pct, cr, cg, cb);
            SDL_Surface *sf = SDL_CreateRGBSurfaceWithFormatFrom(px, D, D, 32, D * 4, SDL_PIXELFORMAT_ARGB8888);
            if (sf) { br_tex = SDL_CreateTextureFromSurface(r, sf); SDL_FreeSurface(sf); }
            free(px);
            if (br_tex) SDL_SetTextureBlendMode(br_tex, SDL_BLENDMODE_BLEND);
        }
        br_r = r;
        br_key = key;
    }
    if (br_tex) { SDL_Rect d = { ox + (PILL - D) / 2, oy + (PILL - D) / 2, D, D }; cp(r, br_tex, NULL, &d); }
    /* tamano de fuente: el mayor (hasta tiny) con el que "100" cabe dentro del aro; el mismo para todos los numeros */
    if (!br_font_tried && p_open && p_render) {
        br_font_tried = 1;
        for (int sz = 10 * S; sz >= 5 * S; sz--) {
            void *f = p_open(res_path("BPreplayBold-unhinted.otf"), sz);
            if (!f) break;
            int w = 0, h = 0;
            text_size(f, "100", &w, &h);
            if (w <= D - 2 * thick - S) { br_font = f; break; }
        }
    }
    if (br_font) {
        char buf[8];
        snprintf(buf, sizeof(buf), "%d", pct);
        int tw, th;
        text_size(br_font, buf, &tw, &th);
        SDL_Color white = { 255, 255, 255, 255 };
        text_tl(r, br_font, buf, ox + (PILL - tw) / 2, oy + (PILL - th) / 2, white);
    }
}

static void battery(SDL_Renderer *r, int ox, int oy) {
    if (batpct_on()) { battery_ring(r, ox, oy, bat_pct, bat_chg); return; }
    int x = ox + (PILL - (r_bat.w + S)) / 2;
    int y = oy + (PILL - r_bat.h) / 2;
    if (bat_chg) {
        asset(r, &r_bat, x, y);
        asset(r, &r_bolt, x + 3 * S, y + 2 * S);
    } else {
        asset(r, bat_pct <= 10 ? &r_bat_low : &r_bat, x, y);
        const SDL_Rect *fr = bat_pct <= 20 ? &r_fill_low : &r_fill;
        int cw = fr->w * bat_pct / 100;
        if (cw <= 0) return;
        int cx = fr->w - cw;
        SDL_Rect src = { fr->x + cx, fr->y, cw, fr->h };
        asset(r, &src, x + 3 * S + cx, y + 2 * S);
    }
}

static SDL_Rect r_wifi   = { 95*S, 39*S, 14*S, 10*S };
static SDL_Rect r_bt     = { 95*S, 51*S, 14*S, 10*S };
static SDL_Rect r_wifibt = { 95*S, 63*S, 14*S, 10*S };
static int net_state = 0;
static uint32_t net_at = 0;

static int net_read(void) {
    uint32_t now = SDL_GetTicks();
    if (net_at && now - net_at < 2000) return net_state;
    net_at = now ? now : 1;
    int s = 0;
    char b[16] = "";
    FILE *f = fopen("/sys/class/net/wlan0/operstate", "r");
    if (f) { if (fgets(b, sizeof(b), f) && !strncmp(b, "up", 2)) s |= 1; fclose(f); }
    if (access("/tmp/minui_bt_on", F_OK) == 0) s |= 2;
    net_state = s;
    return s;
}

/* ---------- reloj + icono de modo (igual que el de MinUI) ---------- */
#define CLK_DIR "/storage/roms/.userdata/shared"
static SDL_Rect r_mode_minui = { 25*S, 65*S, 16*S, 16*S };
static SDL_Rect r_mode_pico  = { 45*S, 65*S, 16*S, 16*S };
static SDL_Rect r_st_net     = { 16*S, 97*S, 12*S, 11*S };   /* flechas: SSH / File Transfer */
static SDL_Rect r_st_note    = { 83*S, 97*S, 11*S, 13*S };   /* nota musical */
static SDL_Rect r_st_dl      = { (3*S)/4, (193*S)/2, (61*S)/4, (50*S)/4 };   /* download icon: update available */
static SDL_Rect r_mode_ra    = { 64*S, 96*S, 16*S, 16*S };

static void clk_draw(SDL_Renderer *r) {
    char tzs[96] = "", fmt[16] = "";
    FILE *f = fopen(CLK_DIR "/timezone_tz", "r");
    if (f) { if (fgets(tzs, sizeof(tzs), f)) tzs[strcspn(tzs, "\r\n")] = 0; fclose(f); }
    f = fopen(CLK_DIR "/clock_format", "r");
    if (f) { if (fgets(fmt, sizeof(fmt), f)) {} fclose(f); }
    int is24 = atoi(fmt) != 12;
    int pico = access(CLK_DIR "/pico_mode", F_OK) == 0;
    int ra = access(CLK_DIR "/hc_mode", F_OK) == 0;

    char saved[128] = ""; const char *old = getenv("TZ"); int had = old != NULL;
    if (had) snprintf(saved, sizeof(saved), "%s", old);
    if (tzs[0]) setenv("TZ", tzs, 1); else unsetenv("TZ");
    tzset();
    time_t t = time(NULL);
    struct tm tmv;
    struct tm *tm = localtime_r(&t, &tmv);
    char buf[32] = "";
    if (tm) {
        if (is24) strftime(buf, sizeof(buf), "%H:%M", tm);
        else {
            strftime(buf, sizeof(buf), "%I:%M %p", tm);
            if (buf[0] == '0') memmove(buf, buf + 1, strlen(buf));
        }
    }
    if (had) setenv("TZ", saved, 1); else unsetenv("TZ");
    tzset();
    if (!buf[0]) return;

    SDL_Color white = { 255, 255, 255, 255 };
    int iw = 16 * S, gap = 6 * S;
    int sti = -1;
    int pw = BTN_PAD * 2 + iw + gap + text_w(f_large, buf) + (sti >= 0 ? gap + iw : 0);
    int x = (SCR - pw) / 2, y = 5 * S;
    pill(r, A_BLACK_PILL, x, y, pw, PILL);
    asset(r, ra ? &r_mode_ra : (pico ? &r_mode_pico : &r_mode_minui), x + BTN_PAD, y + (PILL - iw) / 2);
    text_tl(r, f_large, buf, x + BTN_PAD + iw + gap, y + 4 * S, white);
    if (sti >= 0) {
        const SDL_Rect *ic = sti == 0 ? &r_st_dl : (sti == 5 ? &r_st_note : &r_st_net);
        int ix = x + BTN_PAD + iw + gap + text_w(f_large, buf) + gap;
        asset(r, ic, ix + (iw - ic->w) / 2, y + (PILL - ic->h) / 2);
    }
}

static int hud_active(void);
static int setting_hud(SDL_Renderer *r);
static int hw_group(SDL_Renderer *r) {
    if (hud_active()) return setting_hud(r);
    clk_draw(r);
    int ns = net_read();
    int oy = PAD;
    if (ns) {
        const SDL_Rect *ic = ns == 3 ? &r_wifibt : (ns == 2 ? &r_bt : &r_wifi);
        int ww = PILL - 3 * S;
        int ow = PILL + ww;
        int ox = SCR - PAD - ow;
        pill(r, A_BLACK_PILL, ox, oy, ow, PILL);
        asset(r, ic, ox + (PILL - ic->w) / 2, oy + (PILL - ic->h) / 2);
        battery(r, ox + ww, oy);
        return ow;
    }
    int ox = SCR - PAD - PILL;
    pill(r, A_BLACK_PILL, ox, oy, PILL, PILL);
    battery(r, ox, oy);
    return PILL;
}

static int btn_width(const char *btn, const char *hint) {
    int w = 0;
    if (strlen(btn) == 1) w += BTN;
    else w += BTN / 2 + text_w(f_tiny, btn);
    w += BTN_MARGIN;
    w += text_w(f_small, hint) + BTN_MARGIN;
    return w;
}

static void blit_button(SDL_Renderer *r, const char *hint, const char *btn, int x, int y) {
    SDL_Color gray = { 0x99, 0x99, 0x99, 255 }, white = { 255, 255, 255, 255 };
    int ox = 0, tw, th;
    if (strlen(btn) == 1) {
        asset(r, &arect[A_BUTTON], x, y);
        text_size(f_medium, btn, &tw, &th);
        text_tl(r, f_medium, btn, x + (BTN - tw) / 2, y + (BTN - th) / 2, gray);
        ox += BTN;
    } else {
        text_size(f_tiny, btn, &tw, &th);
        pill(r, A_BUTTON, x, y, BTN / 2 + tw, BTN);
        ox += BTN / 4;
        text_tl(r, f_tiny, btn, x + ox, y + (BTN - th) / 2, gray);
        ox += tw + BTN / 4;
    }
    ox += BTN_MARGIN;
    text_size(f_small, hint, &tw, &th);
    text_tl(r, f_small, hint, x + ox, y + (BTN - th) / 2, white);
}

static void button_group(SDL_Renderer *r, const char **pairs, int right) {
    const char *hb[2][2]; int hw[2]; int h = 0, ow = 0;
    for (int i = 0; i < 2; i++) {
        if (!pairs[i * 2]) break;
        hb[h][0] = pairs[i * 2]; hb[h][1] = pairs[i * 2 + 1];
        hw[h] = btn_width(hb[h][0], hb[h][1]);
        ow += BTN_MARGIN + hw[h];
        h++;
    }
    ow += BTN_MARGIN;
    int ox = right ? SCR - PAD - ow : PAD;
    int oy = SCR - PAD - PILL;
    pill(r, A_BLACK_PILL, ox, oy, ow, PILL);
    ox += BTN_MARGIN; oy += BTN_MARGIN;
    for (int i = 0; i < h; i++) {
        blit_button(r, hb[i][1], hb[i][0], ox, oy);
        ox += hw[i] + BTN_MARGIN;
    }
}

static void fit_name(char *buf, void *f, int maxw) {
    if (text_w(f, buf) + 2 * BTN_PAD <= maxw) return;
    int len = (int)strlen(buf);
    char tmp[300];
    while (len > 0) {
        len--;
        while (len > 0 && (buf[len] & 0xC0) == 0x80) len--;
        memcpy(tmp, buf, len); tmp[len] = 0;
        strcat(tmp, "...");
        if (text_w(f, tmp) + 2 * BTN_PAD <= maxw) { strcpy(buf, tmp); return; }
    }
}

static void blit_lines(SDL_Renderer *r, void *f, const char *txt, int leading, int y, SDL_Color c) {
    char buf[600]; snprintf(buf, sizeof(buf), "%s", txt);
    char *line = buf;
    for (int i = 0; line; i++) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = 0;
        if (line[0]) text_tl(r, f, line, (SCR - text_w(f, line)) / 2, y + i * leading, c);
        line = nl ? nl + 1 : NULL;
    }
}
static int count_lines(const char *t) { int n = 1; for (; *t; t++) if (*t == '\n') n++; return n; }