#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdint.h>
#include <signal.h>
#include <sys/resource.h>
#include <stdlib.h>
#include <dirent.h>
#include <time.h>
#include <ctype.h>
#include <sys/stat.h>
#include <link.h>
#include <sys/ioctl.h>
#include <SDL2/SDL.h>
#include "mo_status.h"

#define SCR  720
#define RES  "/storage/roms/.system/res/"
#define FONT_PATH RES "BPreplayBold-unhinted.otf"

#define S 2
#define PAD        (40 * S)
#define PILL       (30 * S)
#define BTN        (20 * S)
#define BTN_MARGIN (5 * S)
#define BTN_PAD    (12 * S)
#define OPT_PAD    (8 * S)
#define MINV(a,b) ((a) < (b) ? (a) : (b))
#define MAXV(a,b) ((a) > (b) ? (a) : (b))

#define K_UP 1
#define K_DOWN 2
#define K_LEFT 4
#define K_RIGHT 8
#define K_A 16
#define K_B 32
#define K_L3 64
#define K_R3 128
#define K_L1 256
#define K_R1 512
#define K_START 1024
#define K_SELECT 2048
#define K_X 4096
#define K_Y 8192
#define K_L2 16384
#define K_R2 32768

#define JB_L2 6
#define JB_R3 12

enum { HK_SAVE = 0, HK_LOAD, HK_MENU, HK_SWAP };

#define SAVE_EVDEV 316

struct ev { int64_t s, us; uint16_t type, code; int32_t value; };

typedef struct {
    const char *name;
    const char *bezel;
    SDL_Rect r[2];
} Layout;

static const Layout LAYOUTS[] = {
    { "2DS",       "bg_vertical_2ds.png",  { {104,  16, 512, 384}, {170, 416, 384, 288} } },
    { "Gap",       "bg_vertical_gap.png",  { {160,  11, 400, 300}, {160, 409, 400, 300} } },
    { "Vertical",  "bg_vertical.png",      { {120,   0, 480, 360}, {120, 360, 480, 360} } },
    { "Top full",  "bg_vertical_full.png", { {  0,   0, 720, 540}, {232, 540, 256, 180} } },
    { "Connected", "bg_vertical_ext.png",  { { 40,   0, 640, 480}, {200, 480, 320, 240} } },
};
#define NLAYOUTS ((int)(sizeof(LAYOUTS) / sizeof(LAYOUTS[0])))

static const Layout SINGLE = { "Single", "bg_horizon_single.png", { {0, 90, 720, 540}, {0, 0, 0, 0} } };
static const SDL_Rect MENU_SRC = { 0, 0, 800, 480 };
static const SDL_Rect MENU_DST = { 0, 0, 720, 720 };

enum { M_NONE, M_DUAL, M_SINGLE, M_MENU };

enum { QA_NONE = 0, QA_SAVE, QA_LOAD, QA_DMENU, QA_QUIT, QA_POWEROFF_MSG, QA_POWEROFF_SILENT, QA_DONE };

typedef struct { float x, y, w, h; } FR;

static int (*p_copyf)(SDL_Renderer *, SDL_Texture *, const SDL_Rect *, const FR *) = NULL;
static int (*p_setscale)(SDL_Texture *, int) = NULL;
static int (*p_getscale)(SDL_Texture *, int *) = NULL;
static int (*real_poll)(SDL_Event *) = NULL;
static const Uint8 *(*real_kbstate)(int *) = NULL;
static void (*real_present)(SDL_Renderer *) = NULL;


/* ---------- transiciones (cuadricula de cuadros negros, igual que en MaxUI): revelar al empezar y al despertar, cubrir antes de dormir y de salir ---------- */
#include "../common/transition.h"
#include "../common/battery_ring.h"
#include "../common/lowbat.h"
#include <execinfo.h>
#include <signal.h>
#include <fcntl.h>
static void logf_(const char *m);
/* diagnostico: si el juego se cae, el log dice donde (senal, direccion y pila) */
static void tr_crash(int sig, siginfo_t *si, void *uc) {
    (void)uc;
    char b[96];
    int n = snprintf(b, sizeof(b), "CRASH senal %d direccion %p\n", sig, si ? si->si_addr : NULL);
    int fd = open("/tmp/overlay_nds.log", O_WRONLY | O_APPEND | O_CREAT, 0644);
    if (fd >= 0) {
        if (write(fd, b, n) < 0) {}
        void *bt[32];
        int c = backtrace(bt, 32);
        backtrace_symbols_fd(bt, c, fd);
        close(fd);
    }
    signal(sig, SIG_DFL);
    raise(sig);
}
static void tr_crash_arm(void) {
    static int armed = 0;
    if (armed) return;
    armed = 1;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = tr_crash;
    sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
}
static int tr_p = -1, tr_reveal = 1;   /* -1: ninguna; 0..1000: avance */
static int tr_frame_ok = 0;            /* 1: el cuadro del juego ya esta compuesto en el renderer (se puede capturar) */
static volatile int fade_restart = 0;     /* 1: reiniciar la subida de volumen (al despertar) */
static int tr_bypass = 0;              /* 1: nuestras propias llamadas SDL_RenderCopy (el hook las dejaria pasar como si fueran pantallas del juego) */
static int tr_lw = 0, tr_lh = 0;
static int (*tr_setlog)(SDL_Renderer *, int, int) = NULL;
static SDL_Texture *tr_tgt = NULL;
static SDL_Rect tr_vp, tr_clip; static SDL_bool tr_clip_on;
static float tr_sx = 1, tr_sy = 1;
/* dibujamos en pixeles reales de la ventana: se quitan temporalmente tamano logico, objetivo de render, viewport, recorte y escala que haya dejado Drastic */
static void tr_copy_float(SDL_Renderer *r, SDL_Texture *t, int W, int H) {
    FR d = { 0.0f, 0.0f, (float)W, (float)H };
    if (p_copyf) p_copyf(r, t, NULL, &d);   /* la misma via con la que el overlay dibuja el juego y el bezel a 720x720 */
}
static void tr_enter(SDL_Renderer *r) {
    TR_copyHook = tr_copy_float;
    tr_bypass = 1; tr_lw = tr_lh = 0;
    SDL_RenderGetLogicalSize(r, &tr_lw, &tr_lh);
    tr_tgt = SDL_GetRenderTarget(r);
    SDL_RenderGetViewport(r, &tr_vp);
    tr_clip_on = SDL_RenderIsClipEnabled(r);
    SDL_RenderGetClipRect(r, &tr_clip);
    SDL_RenderGetScale(r, &tr_sx, &tr_sy);
    { static int logged = 0; if (!logged) { logged = 1; char b[200]; snprintf(b, sizeof(b), "transicion: logical %dx%d target=%p viewport %d,%d %dx%d clip=%d scale %.2f,%.2f", tr_lw, tr_lh, (void *)tr_tgt, tr_vp.x, tr_vp.y, tr_vp.w, tr_vp.h, (int)tr_clip_on, tr_sx, tr_sy); logf_(b); } }
    if (!tr_setlog) tr_setlog = dlsym(RTLD_NEXT, "SDL_RenderSetLogicalSize");
    if (tr_tgt) SDL_SetRenderTarget(r, NULL);
    if (tr_setlog && tr_lw > 0 && tr_lh > 0) tr_setlog(r, 0, 0);
    SDL_RenderSetViewport(r, NULL);
    SDL_RenderSetClipRect(r, NULL);
    SDL_RenderSetScale(r, 1.0f, 1.0f);
}
static void tr_leave(SDL_Renderer *r) {
    SDL_RenderSetScale(r, tr_sx, tr_sy);
    SDL_RenderSetClipRect(r, tr_clip_on ? &tr_clip : NULL);
    if (tr_setlog && tr_lw > 0 && tr_lh > 0) tr_setlog(r, tr_lw, tr_lh);
    SDL_RenderSetViewport(r, (tr_vp.w > 0 && tr_vp.h > 0) ? &tr_vp : NULL);
    if (tr_tgt) SDL_SetRenderTarget(r, tr_tgt);
    tr_bypass = 0;
}
/* negro sobre todo mientras el juego arranca (pantallas blancas, carga del savestate): la revelacion empieza desde negro */
static void tr_black(SDL_Renderer *r) {
    tr_enter(r);
    Uint8 cr, cg, cb, ca; SDL_BlendMode bm;
    SDL_GetRenderDrawColor(r, &cr, &cg, &cb, &ca);
    SDL_GetRenderDrawBlendMode(r, &bm);
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
    SDL_SetRenderDrawColor(r, 0, 0, 0, 255);
    SDL_RenderClear(r);
    SDL_SetRenderDrawColor(r, cr, cg, cb, ca);
    SDL_SetRenderDrawBlendMode(r, bm);
    tr_leave(r);
}
static void tr_begin(int reveal) { if (!TR_enabled()) return; tr_crash_arm(); tr_reveal = reveal; tr_p = 0; logf_(reveal ? "transicion: revelar" : "transicion: cubrir"); }
/* sobre cada cuadro presentado (por cuadro, no por reloj: si el juego se detiene un momento la animacion no se pierde) */
static void tr_overlay(SDL_Renderer *r) {
    if (tr_p < 0) return;
    int W = 0, H = 0;
    SDL_GetRendererOutputSize(r, &W, &H);
    if (W <= 0 || H <= 0) return;
    { static int logged = 0; if (!logged) { logged = 1; char b[80]; snprintf(b, sizeof(b), "transicion: primer dibujo %dx%d p=%d", W, H, tr_p); logf_(b); } }
    tr_enter(r);
    TR_drawRendererS(r, W, H, tr_reveal, tr_p);
    tr_leave(r);
    { static int logged = 0; if (!logged) { logged = 1; logf_("transicion: primer dibujo ok"); } }
    if (tr_p < 1000) { tr_p += 1000 * 17 / TR_MS; if (tr_p > 1000) tr_p = 1000; }
    else if (tr_reveal) tr_p = -1;
}
/* imagen a negro, bloqueando: captura el cuadro ya compuesto, lo repite y lo cubre con la cuadricula */
static void tr_cover(SDL_Renderer *r) {
    if (!TR_enabled() || !real_present) return;
    int W = 0, H = 0;
    SDL_GetRendererOutputSize(r, &W, &H);
    if (W <= 0 || H <= 0) return;
    tr_enter(r);
    SDL_Surface *s = SDL_CreateRGBSurfaceWithFormat(0, W, H, 32, SDL_PIXELFORMAT_ARGB8888);
    if (!s) { tr_leave(r); return; }
    if (SDL_RenderReadPixels(r, NULL, SDL_PIXELFORMAT_ARGB8888, s->pixels, s->pitch) != 0) { SDL_FreeSurface(s); tr_leave(r); return; }
    SDL_Texture *t = SDL_CreateTextureFromSurface(r, s);
    SDL_FreeSurface(s);
    if (!t) { tr_leave(r); return; }
    Uint8 cr, cg, cb, ca; SDL_BlendMode bm;
    SDL_GetRenderDrawColor(r, &cr, &cg, &cb, &ca);
    SDL_GetRenderDrawBlendMode(r, &bm);
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
    SDL_SetRenderDrawColor(r, 0, 0, 0, 255);
    for (int p = 0; ; p += 1000 * 17 / TR_MS) {
        if (p > 1000) p = 1000;
        SDL_RenderClear(r);
        TR_copyFull(r, t, W, H);
        TR_drawRendererS(r, W, H, 0, p);
        real_present(r);
        if (p >= 1000) break;
    }
    SDL_DestroyTexture(t);
    SDL_SetRenderDrawColor(r, cr, cg, cb, ca);
    SDL_SetRenderDrawBlendMode(r, bm);
    tr_leave(r);
}
static int (*real_copy)(SDL_Renderer *, SDL_Texture *, const SDL_Rect *, const SDL_Rect *) = NULL;
static int (*real_setlogical)(SDL_Renderer *, int, int) = NULL;

static int inited = 0;
static int mode = M_NONE;
static int g_layout = 4;
static int g_filter = 0;
static int g_effect = 0;
static int g_cpu = 0;
static int g_adv = 0;
static int g_dr[4] = { 0, 0, 0, 0 };
static int g_dr_run[4] = { 0, 0, 0, 0 };
static int s_gl[4] = { 4, 0, 0, 0 };
static int g_has_ovl = 0;
static int g_pg[4] = { -1, -1, -1, -1 };
static int g_fw[3] = { 1, 0, 1 };
static int g_fw_run[3] = { 1, 0, 1 };
static int restart_kind = 0;
static int fresh_msg = 0;
static void game_name_load(void);
static int g_slot = 1;
static int g_autoload_ms = 500;
static int g_savemode = 2;
static volatile int req_menu = 0, req_layout = 0;
static volatile int r3_pending = 0, r3_released = 0;   /* R3 pressed / let go in the game, decided in SDL_RenderPresent */
static char exe_dir[400] = ".";
static char settings_path[512] = "settings.txt";

static int want_action = 0;
static int q_action = 0;

static void logf_(const char *m) {
    FILE *f = fopen("/tmp/overlay_nds.log", "a");
    if (!f) return;
    double up = 0;
    FILE *u = fopen("/proc/uptime", "r");
    if (u) { if (fscanf(u, "%lf", &up) != 1) up = 0; fclose(u); }
    fprintf(f, "[%.2f] %s\n", up, m);
    fclose(f);
}

static void settings_load(void) {
    char exe[400]; ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n > 0) {
        exe[n] = 0;
        char *sl = strrchr(exe, '/');
        if (sl) {
            *sl = 0;
            snprintf(exe_dir, sizeof(exe_dir), "%s", exe);
            snprintf(settings_path, sizeof(settings_path), "%s/settings.txt", exe);
        }
    }
    FILE *f = fopen(settings_path, "r");
    if (!f) return;
    char line[64]; int v;
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "layout=%d", &v) == 1 && v >= 0 && v < NLAYOUTS) s_gl[0] = v;
        if (sscanf(line, "filter=%d", &v) == 1) s_gl[1] = v ? 1 : 0;
        if (sscanf(line, "effect=%d", &v) == 1) s_gl[2] = v ? 1 : 0;
        if (sscanf(line, "savemode=%d", &v) == 1 && v >= 0 && v <= 2) g_savemode = v;
        if (sscanf(line, "cpu=%d", &v) == 1) s_gl[3] = v ? 1 : 0;
        if (sscanf(line, "slot=%d", &v) == 1 && v >= 1 && v <= 8) g_slot = v;
        if (sscanf(line, "autoloadms=%d", &v) == 1 && v >= 0 && v <= 5000) g_autoload_ms = v;
    }
    fclose(f);
    g_layout = s_gl[0]; g_filter = s_gl[1]; g_effect = s_gl[2]; g_cpu = s_gl[3];
}
static void settings_save(void) {
    FILE *f = fopen(settings_path, "w");
    if (!f) { logf_("no pude guardar settings"); return; }
    fprintf(f, "layout=%d\nfilter=%d\neffect=%d\ncpu=%d\nsavemode=%d\nslot=%d\nautoloadms=%d\n", s_gl[0], s_gl[1], s_gl[2], s_gl[3], g_savemode, g_slot, g_autoload_ms);
    fclose(f);
}

static void init_real(void) {
    if (inited) return;
    inited = 1;
    real_present = dlsym(RTLD_NEXT, "SDL_RenderPresent");
    real_copy = dlsym(RTLD_NEXT, "SDL_RenderCopy");
    real_setlogical = dlsym(RTLD_NEXT, "SDL_RenderSetLogicalSize");
    real_poll = dlsym(RTLD_NEXT, "SDL_PollEvent");
    real_kbstate = dlsym(RTLD_NEXT, "SDL_GetKeyboardState");
    p_copyf = dlsym(RTLD_NEXT, "SDL_RenderCopyF");
    p_setscale = dlsym(RTLD_NEXT, "SDL_SetTextureScaleMode");
    p_getscale = dlsym(RTLD_NEXT, "SDL_GetTextureScaleMode");
    settings_load();
    game_name_load();
    if (!real_present || !real_copy || !real_setlogical || !p_copyf) logf_("faltan simbolos SDL reales");
    if (!p_setscale || !p_getscale) logf_("sin SDL_SetTextureScaleMode: el filtro no se podra cambiar");
}

static int joy_fd = -2;
static char joy_path[64] = "/dev/input/event3";
static uint32_t held = 0;
static void Mo_click(void);
static volatile int vol_click = 0;   /* VOL+/VOL- dentro del juego: suena el clic (los menus lo hacen por nav_new) */
static uint32_t nav_new = 0;   /* pulsaciones nuevas (sin repeticion) para el sonido de navegacion */
static int shot_req = 0;       /* R1 + R2: captura de pantalla (si esta activada en MaxUI Options) */
static int b_r1 = 0;
static int b_l2 = 0, b_r2 = 0, a_l2 = 0, a_r2 = 0, combo_prev = 0, combo_pending = 0;
static int ax_min[6], ax_max[6], ax_ok[6];
struct absinfo_ { int32_t value, minimum, maximum, fuzz, flat, resolution; };
#define EVIOCGABS_(abs) _IOR('E', 0x40 + (abs), struct absinfo_)
static void combo_update(void) {
    int both = (b_l2 || a_l2) && (b_r2 || a_r2);
    if (both && !combo_prev) combo_pending = 1;
    combo_prev = both;
}
static void abs_init(int fd) {
    for (int i = 0; i < 6; i++) {
        struct absinfo_ ai;
        memset(&ai, 0, sizeof(ai));
        if (ioctl(fd, EVIOCGABS_(i), &ai) == 0 && ai.maximum > ai.minimum) { ax_ok[i] = 1; ax_min[i] = ai.minimum; ax_max[i] = ai.maximum; }
    }
}
static void abs_event(int code, int v) {
    if (code != 2 && code != 5) return;
    if (!ax_ok[code] || ax_ok[3] == 0) return;
    int on = v > ax_min[code] + (ax_max[code] - ax_min[code]) * 6 / 10;
    if (code == 2) a_l2 = on; else a_r2 = on;
    combo_update();
}

static void joy_open(void) {
    FILE *f = fopen("/proc/bus/input/devices", "r");
    if (f) {
        char line[256]; int is_joy = 0;
        while (fgets(line, sizeof(line), f)) {
            if (!strncmp(line, "N: Name=", 8)) is_joy = (strcasestr(line, "joypad") != NULL);
            else if (!strncmp(line, "H: Handlers=", 12) && is_joy) {
                char *e = strstr(line, "event");
                if (e) { snprintf(joy_path, sizeof(joy_path), "/dev/input/event%d", atoi(e + 5)); break; }
            }
        }
        fclose(f);
    }
    joy_fd = open(joy_path, O_RDONLY | O_NONBLOCK);
    if (joy_fd >= 0) abs_init(joy_fd);
}

static uint32_t poll_input(void) {
    if (joy_fd == -2) joy_open();
    if (joy_fd < 0) return 0;
    uint32_t keys = 0;
    struct ev e[32];
    ssize_t n;
    while ((n = read(joy_fd, e, sizeof(e))) > 0) {
        int cnt = n / sizeof(struct ev);
        for (int i = 0; i < cnt; i++) {
            if (e[i].type == 3) { abs_event(e[i].code, e[i].value); continue; }
            if (e[i].type != 1) continue;
            int c = e[i].code, v = e[i].value;
            if (c == 311) b_r1 = v != 0;
            if (c == 312) { b_l2 = v != 0; combo_update(); }
            if (c == 313) { b_r2 = v != 0; combo_update(); }
            if (v == 1 && (c == 311 || c == 313) && b_r1 && b_r2 && access("/storage/roms/.userdata/shared/screenshots_on", F_OK) == 0) shot_req = 1;
            {
                uint32_t bit = (c == 317) ? K_L3 : (c == 318) ? K_R3 : (c == 305) ? K_A : (c == 304) ? K_B : (c == 310) ? K_L1 : (c == 311) ? K_R1 : (c == 312) ? K_L2 : (c == 313) ? K_R2 : (c == 544) ? K_UP : (c == 545) ? K_DOWN : (c == 546) ? K_LEFT : (c == 547) ? K_RIGHT : 0;
                if (bit) { if (v) held |= bit; else held &= ~bit; }
            }
            if (v == 1) {
                if (c == 317) keys |= K_L3;
                else if (c == 318) keys |= K_R3;
                else if (c == 305) keys |= K_A;
                else if (c == 304) keys |= K_B;
                else if (c == 310) keys |= K_L1;
                else if (c == 311) keys |= K_R1;
                else if (c == 315) keys |= K_START;
                else if (c == 314) keys |= K_SELECT;
                else if (c == 307) keys |= K_X;
                else if (c == 308) keys |= K_Y;
                else if (c == 312) keys |= K_L2;
                else if (c == 313) keys |= K_R2;
                if (((c >= 304 && c <= 318) || (c >= 544 && c <= 547)) && !(b_r1 && b_r2)) nav_new = 1;   /* cualquier boton suena (R1+R2 = captura, con su propio sonido) */
            }
            if (v == 1 || v == 2) {
                if (c == 544) keys |= K_UP;
                else if (c == 545) keys |= K_DOWN;
                else if (c == 546) keys |= K_LEFT;
                else if (c == 547) keys |= K_RIGHT;
            }
        }
    }
    return keys;
}

static int pwr_fd = -2;
static uint32_t pwr_down_at = 0;
static char bl_path[300] = "";

static int poll_power(void) {
    if (lb_tick(1) == 2) return 2;   /* bateria al 2 %: igual que mantener POWER 1 s */
    if (pwr_fd == -2) {
        char path[64] = "/dev/input/event0";
        FILE *f = fopen("/proc/bus/input/devices", "r");
        if (f) {
            char line[256]; int is_p = 0;
            while (fgets(line, sizeof(line), f)) {
                if (!strncmp(line, "N: Name=", 8))
                    is_p = (strcasestr(line, "pwrkey") != NULL || strcasestr(line, "power") != NULL);
                else if (!strncmp(line, "H: Handlers=", 12) && is_p) {
                    char *e = strstr(line, "event");
                    if (e) { snprintf(path, sizeof(path), "/dev/input/event%d", atoi(e + 5)); break; }
                }
            }
            fclose(f);
        }
        pwr_fd = open(path, O_RDONLY | O_NONBLOCK);
    }
    if (pwr_fd < 0) return 0;
    struct ev e[8]; ssize_t n; int act = 0;
    while ((n = read(pwr_fd, e, sizeof(e))) > 0) {
        int cnt = n / sizeof(struct ev);
        for (int i = 0; i < cnt; i++) {
            if (e[i].type != 1 || e[i].code != 116) continue;
            if (e[i].value == 1) {
                pwr_down_at = SDL_GetTicks();
                if (!pwr_down_at) pwr_down_at = 1;
            } else if (e[i].value == 0) {
                if (pwr_down_at && SDL_GetTicks() - pwr_down_at < 1000) act = 1;
                pwr_down_at = 0;
            }
        }
    }
    if (!act && pwr_down_at && SDL_GetTicks() - pwr_down_at >= 1000) { pwr_down_at = 0; act = 2; }
    return act;
}

static int (*ms_getvol)(void) = NULL, (*ms_getbri)(void) = NULL;
static int ms_ready = 0;

static void ms_init(void) {
    if (ms_ready) return;
    ms_ready = 1;
    void *h = NULL;
    char p[400];
    const char *sys = getenv("SYSTEM_PATH");
    if (sys && sys[0]) { snprintf(p, sizeof(p), "%s/lib/libmsettings.so", sys); h = dlopen(p, RTLD_NOW); }
    if (!h) h = dlopen("/storage/roms/.system/rgb30/lib/libmsettings.so", RTLD_NOW);
    if (!h) h = dlopen("libmsettings.so", RTLD_NOW);
    if (!h) { const char *er = dlerror(); logf_(er ? er : "no cargo libmsettings"); return; }
    void (*init)(void) = (void (*)(void))dlsym(h, "InitSettings");
    ms_getvol = (int (*)(void))dlsym(h, "GetVolume");
    ms_getbri = (int (*)(void))dlsym(h, "GetBrightness");
    if (init) init();
    logf_((ms_getvol && ms_getbri) ? "libmsettings cargada" : "libmsettings sin GetVolume/GetBrightness");
}

static int vk_fd[8] = { -2, -2, -2, -2, -2, -2, -2, -2 };

static int vol_key_poll(void) {
    int hit = 0;
    for (int i = 0; i < 8; i++) {
        if (vk_fd[i] == -2) {
            char p[40]; snprintf(p, sizeof(p), "/dev/input/event%d", i);
            vk_fd[i] = open(p, O_RDONLY | O_NONBLOCK);
        }
        if (vk_fd[i] < 0) continue;
        struct ev e[16]; ssize_t n;
        while ((n = read(vk_fd[i], e, sizeof(e))) > 0) {
            int cnt = n / sizeof(struct ev);
            for (int k = 0; k < cnt; k++)
                if (e[k].type == 1 && (e[k].code == 114 || e[k].code == 115 || e[k].code == 128 || e[k].code == 129) && e[k].value >= 1) { hit = 1; if (e[k].value == 1) { nav_new = 1; vol_click = 1; } }
        }
    }
    return hit;
}

static int hud_kind = 0;
static uint32_t hud_until = 0;
static int last_vol = -1, last_bri = -1;
static int r3_used = 0;

static void hud_reset(void) {
    ms_init();
    last_vol = ms_getvol ? ms_getvol() : -1;
    last_bri = ms_getbri ? ms_getbri() : -1;
    vol_key_poll();
}

static void hud_update(int r3down) {
    ms_init();
    int vk = vol_key_poll();
    int v = ms_getvol ? ms_getvol() : -1, b = ms_getbri ? ms_getbri() : -1;
    int kind = 0;
    if (b != last_bri && last_bri >= 0) kind = 1;
    if (v != last_vol && last_vol >= 0) kind = 2;
    if (vk && !kind) kind = (held & (K_L3 | K_R3)) || r3down ? 1 : 2;
    last_vol = v; last_bri = b;
    if (kind) {
        hud_kind = kind;
        hud_until = SDL_GetTicks() + 700;
        if (r3down) r3_used = 1;
    }
}

static void bl_find(void) {
    if (bl_path[0]) return;
    DIR *d = opendir("/sys/class/backlight");
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        snprintf(bl_path, sizeof(bl_path), "/sys/class/backlight/%s/brightness", e->d_name);
        break;
    }
    closedir(d);
}
static int bl_get(void) {
    int v = -1;
    if (!bl_path[0]) return v;
    FILE *f = fopen(bl_path, "r");
    if (f) { if (fscanf(f, "%d", &v) != 1) v = -1; fclose(f); }
    return v;
}
static void bl_set(int v) {
    if (!bl_path[0]) return;
    FILE *f = fopen(bl_path, "w");
    if (f) { fprintf(f, "%d", v); fclose(f); }
}
static int ac_online(void) {
    int v = 0;
    FILE *f = fopen("/sys/class/power_supply/ac/online", "r");
    if (f) { if (fscanf(f, "%d", &v) != 1) v = 0; fclose(f); }
    return v;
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
    f_large  = p_open(FONT_PATH, 16 * S);
    f_medium = p_open(FONT_PATH, 14 * S);
    f_small  = p_open(FONT_PATH, 12 * S);
    f_tiny   = p_open(FONT_PATH, 10 * S);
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

static void cp(SDL_Renderer *r, SDL_Texture *t, const SDL_Rect *s, const SDL_Rect *d) {
    if (!t || !p_copyf) return;
    FR f;
    if (d) { f.x = (float)d->x; f.y = (float)d->y; f.w = (float)d->w; f.h = (float)d->h; }
    p_copyf(r, t, s, d ? &f : NULL);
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
    SDL_Surface *raw = p_imgload(RES "assets@2x.png");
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
#define BATPCT_FLAG "/storage/roms/.userdata/shared/battery_percent"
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
        f_batn2 = p_open(RES "mono.ttf", 7 * S);
        f_batn3 = p_open(RES "mono.ttf", 6 * S);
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
            void *f = p_open(FONT_PATH, sz);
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

static int setting_hud(SDL_Renderer *r) {
    int vol = ms_getvol ? ms_getvol() : 0, bri = ms_getbri ? ms_getbri() : 0;
    int val = hud_kind == 1 ? bri : vol, vmax = hud_kind == 1 ? 10 : 20;
    if (val < 0) val = 0;
    if (val > vmax) val = vmax;
    int ow = (30 + 80 + 10 + 4) * S;
    int ox = SCR - PAD - ow, oy = PAD;
    pill(r, A_BLACK_PILL, ox, oy, ow, PILL);
    if (hud_kind == 1) asset(r, &r_bri, ox + 6 * S, oy + 5 * S);
    else asset(r, val > 0 ? &r_vol : &r_mute, ox + 8 * S, oy + 7 * S);
    int bx = ox + PILL, by = oy + (30 - 4) / 2 * S, bw = 80 * S;
    pill(r, A_BAR_BG, bx, by, bw, 4 * S);
    if (hud_kind == 1 || val > 0) pill(r, A_BAR, bx, by, (int)(bw * ((float)val / vmax)), 4 * S);
    return ow;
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
    int sti = Mo_statusIdx();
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

static int hw_group(SDL_Renderer *r) {
    clk_draw(r);
    if (hud_kind && SDL_GetTicks() < hud_until) return setting_hud(r);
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

static char game_name[256] = "NDS";
static char rom_name[256] = "";

static void clean_name(char *s) {
    char out[256]; int o = 0, dp = 0, db = 0;
    for (char *q = s; *q && o < (int)sizeof(out) - 1; q++) {
        if (*q == '(') { dp++; continue; }
        if (*q == ')') { if (dp) dp--; continue; }
        if (*q == '[') { db++; continue; }
        if (*q == ']') { if (db) db--; continue; }
        if (!dp && !db) out[o++] = *q;
    }
    out[o] = 0;
    while (o > 0 && out[o - 1] == ' ') out[--o] = 0;
    char *st = out; while (*st == ' ') st++;
    if (*st) snprintf(s, 256, "%s", st);
}

static void game_settings_load(void);
static void game_name_load(void) {
    FILE *f = fopen("/proc/self/cmdline", "r");
    if (!f) return;
    char buf[2048]; size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = 0;
    char *last = NULL;
    for (char *p = buf; p < buf + n; p += strlen(p) + 1) last = p;
    if (!last || last == buf) return;
    char *b = strrchr(last, '/'); b = b ? b + 1 : last;
    snprintf(rom_name, sizeof(rom_name), "%s", b);
    char *e = strrchr(rom_name, '.');
    if (e) *e = 0;
    snprintf(game_name, sizeof(game_name), "%s", rom_name);
    clean_name(game_name);
    game_settings_load();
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

static const char *DR_KEYS[4] = { "screen_swap", "fix_main_2d_screen", "hires_3d", "threaded_3d" };
static const char *FW_KEYS[3] = { "firmware.language", "firmware.birthday_month", "firmware.birthday_day" };
static const int FW_DEF[3] = { 1, 0, 1 };
static const int Z4[4] = { 0, 0, 0, 0 };

static int copy_file(const char *src, const char *dst);

static void cfg_path(char *out, size_t n, const char *suffix) {
    snprintf(out, n, "%s/config/%s%s", exe_dir, rom_name, suffix);
}
static void cfg_default_path(char *out, size_t n) { snprintf(out, n, "%s/config/drastic.cfg", exe_dir); }

static int key_match(const char *line, const char *key) {
    size_t kl = strlen(key);
    return strncmp(line, key, kl) == 0 && (line[kl] == ' ' || line[kl] == '=');
}

static void cfg_get(const char *path, const char **keys, int nk, int *vals) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        for (int i = 0; i < nk; i++) {
            if (key_match(line, keys[i])) {
                const char *e = strchr(line, '=');
                if (e) vals[i] = atoi(e + 1);
            }
        }
    }
    fclose(f);
}

static void fw_clamp(int *w) {
    if (w[0] < 0 || w[0] > 5) w[0] = 1;
    if (w[1] < 0 || w[1] > 11) w[1] = 0;
    if (w[2] < 1 || w[2] > 31) w[2] = 1;
    if (w[1] == 1 && w[2] > 29) w[2] = 29;
}

static void dr_read_cfg(void) {
    int v[4] = { 0, 0, 0, 0 };
    char p[720];
    cfg_default_path(p, sizeof(p)); cfg_get(p, DR_KEYS, 4, v);
    cfg_path(p, sizeof(p), ".cfg"); cfg_get(p, DR_KEYS, 4, v);
    for (int i = 0; i < 4; i++) g_dr[i] = g_dr_run[i] = v[i] ? 1 : 0;
    int w[3] = { FW_DEF[0], FW_DEF[1], FW_DEF[2] };
    cfg_default_path(p, sizeof(p)); cfg_get(p, FW_KEYS, 3, w);
    fw_clamp(w);
    for (int i = 0; i < 3; i++) g_fw[i] = g_fw_run[i] = w[i];
}
static int dr_dirty(void) {
    for (int i = 0; i < 4; i++) if (g_dr[i] != g_dr_run[i]) return 1;
    return 0;
}
static int fw_dirty(void) {
    for (int i = 0; i < 3; i++) if (g_fw[i] != g_fw_run[i]) return 1;
    return 0;
}

static int dr_global_only(const char *line) {
    if (strncmp(line, "enable_cheats", 13) == 0) return 1;
    if (strncmp(line, "firmware.", 9) == 0) return 1;
    const char *p = strstr(line, "CONTROL_INDEX_");
    if (!p) return 0;
    p += 14;
    static const char *names[] = { "MENU]", "SAVE_STATE]", "LOAD_STATE]", "FAST_FORWARD]", "SWAP_SCREENS]", "SWAP_ORIENTATION_A]",
        "SWAP_ORIENTATION_B]", "LOAD_GAME]", "QUIT]", "FAKE_MICROPHONE]", "UI_" };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (strncmp(p, names[i], strlen(names[i])) == 0) return 1;
    return 0;
}

static int cfg_rewrite(const char *dst, const char *base, int strip, const char **keys, const int *vals, int nk) {
    FILE *f = fopen(base, "r");
    if (!f) return 0;
    char *buf = malloc(65536);
    if (!buf) { fclose(f); return 0; }
    size_t n = fread(buf, 1, 65535, f); fclose(f);
    buf[n] = 0;
    char tmp[740]; snprintf(tmp, sizeof(tmp), "%s.tmp", dst);
    FILE *o = fopen(tmp, "w");
    if (!o) { free(buf); return 0; }
    int seen[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
    char *line = buf;
    while (*line) {
        char *nl = strchr(line, '\n'); if (nl) *nl = 0;
        int rp = -1;
        for (int i = 0; i < nk; i++) if (key_match(line, keys[i])) rp = i;
        if (rp >= 0) { fprintf(o, "%s = %d\n", keys[rp], vals[rp]); seen[rp] = 1; }
        else if (line[0] && !(strip && dr_global_only(line))) fprintf(o, "%s\n", line);
        if (!nl) break;
        line = nl + 1;
    }
    for (int i = 0; i < nk; i++) if (!seen[i]) fprintf(o, "%s = %d\n", keys[i], vals[i]);
    int ok = (fclose(o) == 0);
    free(buf);
    if (ok) ok = (rename(tmp, dst) == 0); else remove(tmp);
    return ok;
}
static int dr_write_cfg(const char *dst, const char *base, int strip) {
    return cfg_rewrite(dst, base, strip, DR_KEYS, g_dr, 4);
}
static void dr_base_path(char *base, size_t n, const char *game_cfg) {
    if (access(game_cfg, F_OK) == 0) snprintf(base, n, "%s", game_cfg);
    else cfg_default_path(base, n);
}
static int dr_baseline_zero(void) {
    int v[4] = { 0, 0, 0, 0 };
    char p[720]; cfg_default_path(p, sizeof(p)); cfg_get(p, DR_KEYS, 4, v);
    for (int i = 0; i < 4; i++) if (v[i] || g_dr[i]) return 0;
    return 1;
}
static void dr_save_game(void) {
    if (!rom_name[0]) return;
    char dir[600]; snprintf(dir, sizeof(dir), "%s/config", exe_dir); mkdir(dir, 0777);
    char c[720], base[720];
    cfg_path(c, sizeof(c), ".cfg");
    if (access(c, F_OK) != 0 && dr_baseline_zero()) { logf_("cfg del juego: valores por defecto, sin archivo"); return; }
    dr_base_path(base, sizeof(base), c);
    logf_(dr_write_cfg(c, base, 1) ? "cfg del juego guardado" : "cfg del juego: fallo");
}
static void dr_flush(void) {
    char m[160];
    snprintf(m, sizeof(m), "flush: dr=%d%d%d%d run=%d%d%d%d", g_dr[0], g_dr[1], g_dr[2], g_dr[3], g_dr_run[0], g_dr_run[1], g_dr_run[2], g_dr_run[3]);
    logf_(m);
    if (dr_dirty()) dr_save_game();
}
static void fw_save(void) {
    char p[720]; cfg_default_path(p, sizeof(p));
    logf_(cfg_rewrite(p, p, 0, FW_KEYS, g_fw, 3) ? "drastic.cfg: firmware guardado" : "drastic.cfg: fallo");
    if (rom_name[0]) {
        char c[720]; cfg_path(c, sizeof(c), ".cfg");
        if (access(c, F_OK) == 0) dr_write_cfg(c, c, 1);
    }
}

static void game_settings_save(void) {
    if (!rom_name[0]) return;
    char dir[600]; snprintf(dir, sizeof(dir), "%s/config", exe_dir); mkdir(dir, 0777);
    char p[720]; cfg_path(p, sizeof(p), ".ovl");
    if (g_pg[0] < 0 && g_pg[1] < 0 && g_pg[2] < 0 && g_pg[3] < 0) {
        unlink(p);
        g_has_ovl = 0;
        return;
    }
    FILE *f = fopen(p, "w");
    if (!f) { logf_("no pude guardar el .ovl del juego"); return; }
    fprintf(f, "v=2\nlayout=%d\nfilter=%d\neffect=%d\ncpu=%d\n", g_pg[0], g_pg[1], g_pg[2], g_pg[3]);
    fclose(f);
    g_has_ovl = 1;
}

static void frontend_resolve(void) {
    g_layout = g_pg[0] >= 0 ? g_pg[0] : s_gl[0];
    g_filter = g_pg[1] >= 0 ? g_pg[1] : s_gl[1];
    g_effect = g_pg[2] >= 0 ? g_pg[2] : s_gl[2];
    g_cpu    = g_pg[3] >= 0 ? g_pg[3] : s_gl[3];
}

static int rd_int_file(const char *p, int def) {
    FILE *f = fopen(p, "r"); int v = def;
    if (f) { if (fscanf(f, "%d", &v) != 1) v = def; fclose(f); }
    return v;
}
static int env_int(const char *n, int def) { const char *e = getenv(n); return (e && atoi(e) > 0) ? atoi(e) : def; }
static void cpu_w(const char *name, const char *v) {
    char p[200]; snprintf(p, sizeof(p), "/sys/devices/system/cpu/cpu0/cpufreq/%s", name);
    FILE *f = fopen(p, "w"); if (f) { fputs(v, f); fclose(f); }
}
static void cpu_publish(void) {
    FILE *f = fopen("/tmp/nds_cpu", "w");
    if (f) { fputs(g_cpu ? "performance" : "normal", f); fclose(f); }
}
static void cpu_apply_live(void) {
    cpu_publish();
    int hwmin = rd_int_file("/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_min_freq", 408000);
    int hwmax = rd_int_file("/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq", 1608000);
    int umin = env_int("NDS_CPU_MIN", 408000), umax = env_int("NDS_CPU_MAX", 1608000), pmax = env_int("NDS_PERF_MAX", 1800000);
    if (pmax > hwmax) pmax = hwmax;
    if (umin < hwmin) umin = hwmin;
    char gov[40], mn[16], mx[16], mn2[16];
    int max;
    if (g_cpu) {
        char av[300] = "";
        FILE *f = fopen("/sys/devices/system/cpu/cpu0/cpufreq/scaling_available_governors", "r");
        if (f) { if (!fgets(av, sizeof(av), f)) av[0] = 0; fclose(f); }
        snprintf(gov, sizeof(gov), "%s", strstr(av, "ondemand") ? "ondemand" : "performance");
        max = pmax;
    } else {
        const char *g = getenv("NDS_GOV_USER");
        snprintf(gov, sizeof(gov), "%s", (g && g[0]) ? g : "conservative");
        max = umax;
    }
    snprintf(mn, sizeof(mn), "%d", hwmin); snprintf(mx, sizeof(mx), "%d", max); snprintf(mn2, sizeof(mn2), "%d", umin);
    cpu_w("scaling_governor", gov);
    cpu_w("scaling_min_freq", mn);
    cpu_w("scaling_max_freq", mx);
    cpu_w("scaling_min_freq", mn2);
    logf_(g_cpu ? "cpu: performance" : "cpu: normal");
}

static void cpu_boost(void) {
    int hwmin = rd_int_file("/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_min_freq", 408000);
    int hwmax = rd_int_file("/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq", 1608000);
    char mn[16], mx[16];
    snprintf(mn, sizeof(mn), "%d", hwmin); snprintf(mx, sizeof(mx), "%d", hwmax);
    cpu_w("scaling_governor", "performance");
    cpu_w("scaling_min_freq", mn);
    cpu_w("scaling_max_freq", mx);
    cpu_w("scaling_min_freq", mx);
    logf_("cpu: impulso para reiniciar");
}

static void game_settings_load(void) {
    static int done = 0;
    if (done || !rom_name[0]) return;
    done = 1;
    char p[720]; cfg_path(p, sizeof(p), ".ovl");
    FILE *f = fopen(p, "r");
    if (f) {
        char line[64]; int v, v2 = 0;
        int tmp[4] = { -1, -1, -1, -1 };
        g_has_ovl = 1;
        while (fgets(line, sizeof(line), f)) {
            if (sscanf(line, "v=%d", &v) == 1) v2 = (v >= 2);
            if (sscanf(line, "layout=%d", &v) == 1) tmp[0] = (v >= 0 && v < NLAYOUTS) ? v : -1;
            if (sscanf(line, "filter=%d", &v) == 1) tmp[1] = (v < 0) ? -1 : (v ? 1 : 0);
            if (sscanf(line, "effect=%d", &v) == 1) tmp[2] = (v < 0) ? -1 : (v ? 1 : 0);
            if (sscanf(line, "cpu=%d", &v) == 1) tmp[3] = (v < 0) ? -1 : (v ? 1 : 0);
        }
        fclose(f);
        if (!v2) for (int i = 0; i < 4; i++) if (tmp[i] == s_gl[i]) tmp[i] = -1;
        for (int i = 0; i < 4; i++) g_pg[i] = tmp[i];
    }
    frontend_resolve();
    dr_read_cfg();
    cpu_publish();
}

static void frontend_global_changed(void) {
    frontend_resolve();
    settings_save();
    cpu_apply_live();
}

static void frontend_game_changed(void) {
    frontend_resolve();
    game_settings_save();
    cpu_apply_live();
}

static void pg_cycle(int *v, int nvals, int dir) {
    int idx = *v + 1;
    idx = (idx + nvals + 1 + dir) % (nvals + 1);
    *v = idx - 1;
}

static void commit_all(void) {
    if (dr_dirty()) dr_save_game();
    if (fw_dirty()) fw_save();
}

static void reset_values(void) {
    s_gl[0] = 4; s_gl[1] = 0; s_gl[2] = 0; s_gl[3] = 0;
    for (int i = 0; i < 4; i++) g_pg[i] = -1;
    frontend_resolve();
    for (int i = 0; i < 4; i++) g_dr[i] = 0;
    for (int i = 0; i < 3; i++) g_fw[i] = FW_DEF[i];
    cpu_apply_live();
}

static void restore_defaults(void) {
    if (rom_name[0]) {
        const char *sfx[] = { ".ovl", ".cfg", ".session", ".cfg.sbak" };
        for (int i = 0; i < 4; i++) { char p[720]; cfg_path(p, sizeof(p), sfx[i]); unlink(p); }
    }
    g_has_ovl = 0;
    reset_values();
    settings_save();
    char m[160];
    snprintf(m, sizeof(m), "restore: dr=%d%d%d%d run=%d%d%d%d fw=%d/%d/%d", g_dr[0], g_dr[1], g_dr[2], g_dr[3], g_dr_run[0], g_dr_run[1], g_dr_run[2], g_dr_run[3], g_fw[0], g_fw[1], g_fw[2]);
    logf_(m);
}

static int factory_reset(void) {
    char bak[720], cfg[720], dir[600];
    cfg_default_path(cfg, sizeof(cfg));
    snprintf(bak, sizeof(bak), "%s.bak", cfg);
    if (access(bak, F_OK) != 0) { logf_("factory reset: falta drastic.cfg.bak"); return 0; }
    snprintf(dir, sizeof(dir), "%s/config", exe_dir);
    DIR *d = opendir(dir);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            const char *n = e->d_name; size_t l = strlen(n);
            int del = 0;
            if (l > 4 && strcmp(n + l - 4, ".ovl") == 0) del = 1;
            else if (l > 8 && strcmp(n + l - 8, ".session") == 0) del = 1;
            else if (l > 9 && strcmp(n + l - 9, ".cfg.sbak") == 0) del = 1;
            else if (l > 4 && strcmp(n + l - 4, ".cfg") == 0 && !strstr(n, "drastic")) del = 1;
            if (del) { char p[900]; snprintf(p, sizeof(p), "%s/%s", dir, n); unlink(p); }
        }
        closedir(d);
    }
    copy_file(bak, cfg);
    cfg_rewrite(cfg, cfg, 0, DR_KEYS, Z4, 4);
    restore_defaults();
    int w[3] = { FW_DEF[0], FW_DEF[1], FW_DEF[2] };
    cfg_get(cfg, FW_KEYS, 3, w);
    fw_clamp(w);
    for (int i = 0; i < 3; i++) g_fw[i] = w[i];
    logf_("factory reset: hecho");
    return 1;
}

static SDL_Texture *scr_tex[2];
static SDL_Rect scr_src[2];
static int scr_has_src[2], scr_valid[2];
static SDL_Texture *menu_tex = NULL;

static const Layout *cur_layout(void) { return mode == M_SINGLE ? &SINGLE : &LAYOUTS[g_layout]; }

static void apply_filter(SDL_Texture *t) {
    int want = g_filter ? 1 : 0, have;
    if (p_getscale && p_setscale && p_getscale(t, &have) == 0 && have != want) p_setscale(t, want);
}

static SDL_Texture *bezel_tex = NULL;
static SDL_Renderer *bezel_r = NULL;
static char bezel_key[600] = "";

static SDL_Texture *bezel_get(SDL_Renderer *r) {
    const Layout *L = cur_layout();
    if (!L->bezel[0]) return NULL;
    char path[560];
    snprintf(path, sizeof(path), "%s/%s/%s", exe_dir, g_effect ? "bg2" : "bg", L->bezel);
    if (bezel_r == r && !strcmp(path, bezel_key)) return bezel_tex;
    if (bezel_tex) { SDL_DestroyTexture(bezel_tex); bezel_tex = NULL; }
    bezel_r = r;
    snprintf(bezel_key, sizeof(bezel_key), "%s", path);
    if (access(path, F_OK) < 0 || !img_ready()) return NULL;
    SDL_Surface *s = p_imgload(path);
    if (!s) { logf_("no cargo bezel"); return NULL; }
    bezel_tex = SDL_CreateTextureFromSurface(r, s);
    SDL_FreeSurface(s);
    if (bezel_tex) SDL_SetTextureBlendMode(bezel_tex, SDL_BLENDMODE_BLEND);
    return bezel_tex;
}

static void draw_bezel(SDL_Renderer *r) {
    SDL_Texture *b = bezel_get(r);
    if (b) cp(r, b, NULL, NULL);
}

static void draw_game(SDL_Renderer *r);

static void draw_game_frame(SDL_Renderer *r) {
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
    SDL_SetRenderDrawColor(r, 0, 0, 0, 255);
    SDL_RenderClear(r);
    if (mode == M_MENU) {
        if (menu_tex) cp(r, menu_tex, &MENU_SRC, &MENU_DST);
        return;
    }
    const Layout *L = cur_layout();
    int n = (mode == M_SINGLE) ? 1 : 2;
    for (int i = 0; i < n; i++) {
        if (!scr_valid[i] || !scr_tex[i]) continue;
        apply_filter(scr_tex[i]);
        const SDL_Rect *src = scr_has_src[i] ? &scr_src[i] : NULL;
        cp(r, scr_tex[i], src, &L->r[i]);
    }
    draw_bezel(r);
}

static void draw_game(SDL_Renderer *r) { draw_game_frame(r); }

int SDL_RenderSetLogicalSize(SDL_Renderer *r, int w, int h) {
    init_real();
    if (w == 512 && h == 192) mode = M_DUAL;
    else if (w == 256 && h == 384) mode = M_DUAL;
    else if (w == 256 && h == 192) mode = M_SINGLE;
    else if (w == 800 && h == 480) mode = M_MENU;
    return real_setlogical ? real_setlogical(r, w, h) : -1;
}

int SDL_RenderCopy(SDL_Renderer *r, SDL_Texture *t, const SDL_Rect *s, const SDL_Rect *d) {
    init_real();
    if (tr_bypass || mode == M_NONE || !d) return real_copy(r, t, s, d);

    if (mode == M_MENU) {
        menu_tex = t;
        cp(r, t, &MENU_SRC, &MENU_DST);
        return 0;
    }

    int tw = 0, th = 0;
    SDL_QueryTexture(t, NULL, NULL, &tw, &th);
    const Layout *L = cur_layout();

    if (tw == 32 && th == 32) {
        int idx = (mode == M_SINGLE || (d->x < 256 && d->y < 192)) ? 0 : 1;
        float scale = (float)L->r[idx].w / 256.0f;
        int ox = 0, oy = 0;
        if (mode == M_DUAL) {
            if (d->x >= 256) ox = 256;
            if (d->y >= 192) oy = 192;
        }
        FR f;
        f.x = (float)(d->x - ox) * scale + L->r[idx].x;
        f.y = (float)(d->y - oy) * scale + L->r[idx].y;
        f.w = (float)d->w * scale;
        f.h = (float)d->h * scale;
        apply_filter(t);
        return p_copyf ? p_copyf(r, t, s, &f) : 0;
    }

    int idx = (mode == M_SINGLE || (d->x < 256 && d->y < 192)) ? 0 : 1;
    scr_tex[idx] = t;
    scr_has_src[idx] = s ? 1 : 0;
    if (s) scr_src[idx] = *s;
    scr_valid[idx] = 1;
    apply_filter(t);
    cp(r, t, s, &L->r[idx]);
    if (idx == 1 || mode == M_SINGLE) draw_bezel(r);
    return 0;
}

static SDL_AudioCallback real_cb = NULL;
static void *real_ud = NULL;
static Uint8 aud_silence = 0;
static volatile int g_mute = 0;
static void Duck_apply(Uint8 *stream, int len);
static void duck_fmt_set(SDL_AudioFormat f);
static int auto_mute = 0;
static uint32_t unmute_at = 0;
static int (*real_openaudio)(SDL_AudioSpec *, SDL_AudioSpec *) = NULL;

static int aud_fmt = 0, aud_hz = 48000, aud_ch = 2; /* formato real del audio abierto (para la subida de volumen) */
static int fade_pos = 0, fade_done = 0;            /* subida gradual (1 s) al empezar el juego, desde que el audio deja de estar en silencio */
static void wrap_cb(void *ud, Uint8 *stream, int len) {
    (void)ud;
    if (real_cb) real_cb(real_ud, stream, len);
    if (g_mute) { memset(stream, aud_silence, len); return; }
    Duck_apply(stream, len);
    if (fade_restart) { fade_restart = 0; fade_pos = 0; fade_done = 0; }
    if (!fade_done && aud_fmt == AUDIO_S16SYS) {
        int16_t *p = (int16_t *)stream;
        int cnt = len / 2, total = aud_hz * (aud_ch > 0 ? aud_ch : 2), pos = fade_pos;
        for (int i = 0; i < cnt; i++) {
            int g = pos >= total ? 32768 : (int)((int64_t)pos * 32768 / total);
            p[i] = (int16_t)((p[i] * g) >> 15);
            if (pos < total) pos++;
        }
        fade_pos = pos;
        if (pos >= total) fade_done = 1;
    }
}

static int auto_slot(void);
static int startup_slot(void);
static void game_name_load(void);

int SDL_OpenAudio(SDL_AudioSpec *d, SDL_AudioSpec *o) {
    init_real();
    if (!real_openaudio) real_openaudio = dlsym(RTLD_NEXT, "SDL_OpenAudio");
    if (!real_openaudio) return -1;
    if (d && d->callback) { real_cb = d->callback; real_ud = d->userdata; d->callback = wrap_cb; }
    if (!rom_name[0]) game_name_load();
    if (startup_slot() >= 0) { g_mute = 1; auto_mute = 1; logf_("audio en silencio hasta la carga automatica"); }
    int rc = real_openaudio(d, o);
    aud_silence = o ? o->silence : (d ? d->silence : 0);
    duck_fmt_set(o ? o->format : (d ? d->format : AUDIO_S16SYS));
    { const SDL_AudioSpec *sp = o ? o : d; if (sp) { aud_fmt = sp->format; aud_hz = sp->freq; aud_ch = sp->channels; } }
    return rc;
}

#define KQ 16
static SDL_Event kq[KQ];
static int kq_h = 0, kq_t = 0;
static Uint8 kdown[512];

static void hk_info(int hk, SDL_Scancode *sc, SDL_Keycode *sym) {
    switch (hk) {
    case HK_SAVE: *sc = SDL_SCANCODE_F5; *sym = SDLK_F5; break;
    case HK_LOAD: *sc = SDL_SCANCODE_F7; *sym = SDLK_F7; break;
    case HK_SWAP: *sc = SDL_SCANCODE_S;  *sym = SDLK_s;  break;
    default:      *sc = SDL_SCANCODE_M;  *sym = SDLK_m;  break;
    }
}

static void key_event(int hk, int down) {
    SDL_Scancode sc; SDL_Keycode sym;
    hk_info(hk, &sc, &sym);
    kdown[sc] = down ? 1 : 0;
    int n = (kq_t + 1) % KQ;
    if (n == kq_h) return;
    SDL_Event e;
    memset(&e, 0, sizeof(e));
    e.type = down ? SDL_KEYDOWN : SDL_KEYUP;
    e.key.type = e.type;
    e.key.timestamp = SDL_GetTicks();
    e.key.windowID = 1;
    e.key.state = down ? SDL_PRESSED : SDL_RELEASED;
    e.key.repeat = 0;
    e.key.keysym.scancode = sc;
    e.key.keysym.sym = sym;
    e.key.keysym.mod = KMOD_NONE;
    kq[kq_t] = e;
    kq_t = n;
}

static int wfd = -2;
static void inject(int code, int val) {
    if (wfd == -2) wfd = open(joy_path, O_WRONLY);
    if (wfd < 0) return;
    struct ev e, sy;
    memset(&e, 0, sizeof(e)); memset(&sy, 0, sizeof(sy));
    e.type = 1; e.code = code; e.value = val;
    if (write(wfd, &e, sizeof(e)) < 0) logf_("inject fallo");
    if (write(wfd, &sy, sizeof(sy)) < 0) logf_("inject syn fallo");
}

static void hotkey(int hk, int down) {
    if (g_savemode != 1 || hk != HK_SAVE) key_event(hk, down);
    if (hk == HK_SAVE && g_savemode != 0) inject(SAVE_EVDEV, down);
}

int SDL_PollEvent(SDL_Event *ev) {
    init_real();
    if (!real_poll) return 0;
    if (ev && kq_h != kq_t) { *ev = kq[kq_h]; kq_h = (kq_h + 1) % KQ; return 1; }
    int n;
    while ((n = real_poll(ev))) {
        if (!ev) return n;
        if (ev->type == SDL_JOYBUTTONDOWN || ev->type == SDL_JOYBUTTONUP) {
            int b = ev->jbutton.button, dn = (ev->type == SDL_JOYBUTTONDOWN);
            if (b == JB_R3 || b == JB_L2) {
                if (b == JB_R3) {
                    /* like minarch, the menu opens when R3 is let go, unless it was used with the volume keys (brightness) */
                    if (dn) { r3_pending = 1; r3_used = 0; }
                    else if (r3_pending) { r3_pending = 0; r3_released = 1; }
                } else if (dn) req_layout = 1;
                static int logged = 0;
                if (logged < 6) { logged++; logf_(b == JB_R3 ? "R3 interceptado" : "L2 interceptado"); }
                continue;
            }
        }
        return n;
    }
    return 0;
}

const Uint8 *SDL_GetKeyboardState(int *numkeys) {
    init_real();
    static Uint8 buf[512];
    int n = 0;
    const Uint8 *r = real_kbstate ? real_kbstate(&n) : NULL;
    if (n > 512) n = 512;
    if (r) memcpy(buf, r, n); else { memset(buf, 0, sizeof(buf)); n = 512; }
    for (int i = 0; i < 512; i++) if (kdown[i]) buf[i] = 1;
    if (numkeys) *numkeys = n ? n : 512;
    return buf;
}

static int q_phase = 0, q_retried = 0;
static uint32_t q_t = 0, q_start = 0;
static int toast_active = 0;
static char toast_txt[96] = "";
static uint32_t toast_until = 0;

static void set_toast(const char *t, uint32_t ms) {
    snprintf(toast_txt, sizeof(toast_txt), "%s", t);
    toast_active = 1;
    toast_until = SDL_GetTicks() + ms;
}

static struct { int ok; time_t s; long ns; off_t sz; } dss_snap[10];

static void dss_path(int n, char *p, size_t len) {
    snprintf(p, len, "%s/savestates/%s_%d.dss", exe_dir, rom_name, n);
}
static void dss_take(void) {
    for (int n = 0; n < 10; n++) {
        char p[700]; struct stat st;
        dss_path(n, p, sizeof(p));
        if (stat(p, &st) == 0) { dss_snap[n].ok = 1; dss_snap[n].s = st.st_mtim.tv_sec; dss_snap[n].ns = st.st_mtim.tv_nsec; dss_snap[n].sz = st.st_size; }
        else dss_snap[n].ok = 0;
    }
}
static int dss_slot_changed(int n) {
    char p[700]; struct stat st;
    dss_path(n, p, sizeof(p));
    if (stat(p, &st) != 0) return 0;
    return !dss_snap[n].ok || st.st_mtim.tv_sec != dss_snap[n].s || st.st_mtim.tv_nsec != dss_snap[n].ns || st.st_size != dss_snap[n].sz;
}
static int dss_changed(void) {
    if (!rom_name[0]) return 0;
    for (int n = 0; n < 10; n++) if (dss_slot_changed(n)) return 1;
    return 0;
}
static long dss_total_size(void) {
    long t = 0;
    for (int n = 0; n < 10; n++) {
        char p[700]; struct stat st;
        dss_path(n, p, sizeof(p));
        if (stat(p, &st) == 0) t += (long)st.st_size;
    }
    return t;
}

typedef struct {
    const unsigned char *next_in; unsigned int avail_in; unsigned long total_in;
    unsigned char *next_out; unsigned int avail_out; unsigned long total_out;
    const char *msg; void *state; void *zalloc; void *zfree; void *opaque;
    int data_type; unsigned long adler; unsigned long reserved;
} ZS;
static int (*z_init)(ZS *, const char *, int) = NULL;
static int (*z_inflate)(ZS *, int) = NULL;
static int (*z_end)(ZS *) = NULL;
static int (*z_init2)(ZS *, int, const char *, int) = NULL;

static int z_ready(void) {
    static int tried = 0;
    if (!tried) {
        tried = 1;
        void *h = dlopen("libz.so.1", RTLD_NOW);
        if (!h) { char pth[480]; snprintf(pth, sizeof(pth), "%s/libs/libz.so.1", exe_dir); h = dlopen(pth, RTLD_NOW); }
        if (h) {
            z_init = dlsym(h, "inflateInit_");
            z_inflate = dlsym(h, "inflate");
            z_end = dlsym(h, "inflateEnd");
            z_init2 = dlsym(h, "inflateInit2_");
        }
        if (!z_init || !z_inflate || !z_end) { logf_("sin zlib: no habra miniaturas"); z_init = NULL; }
    }
    return z_init != NULL;
}

#define THUMB_W 256
#define THUMB_H 384
#define THUMB_BYTES (THUMB_W * THUMB_H * 2)

static unsigned char *dss_thumb(int n) {
    if (!rom_name[0] || !z_ready()) return NULL;
    char p[700]; dss_path(n, p, sizeof(p));
    FILE *f = fopen(p, "rb");
    if (!f) return NULL;
    size_t cap = 420000;
    unsigned char *buf = malloc(cap);
    if (!buf) { fclose(f); return NULL; }
    size_t len = fread(buf, 1, cap, f);
    fclose(f);
    size_t off = 0;
    int found = 0;
    for (; off + 1 < len; off++) if (buf[off] == 0x78 && buf[off + 1] == 0x9c) { found = 1; break; }
    unsigned char *out = NULL;
    if (found) {
        out = malloc(THUMB_BYTES);
        ZS z; memset(&z, 0, sizeof(z));
        if (out && z_init(&z, "1.2.11", (int)sizeof(ZS)) == 0) {
            z.next_in = buf + off; z.avail_in = (unsigned int)(len - off);
            z.next_out = out; z.avail_out = THUMB_BYTES;
            z_inflate(&z, 0);
            z_end(&z);
            if (z.total_out < THUMB_BYTES) { free(out); out = NULL; }
        } else { free(out); out = NULL; }
    }
    free(buf);
    return out;
}

static void le32(unsigned char *d, unsigned int v) { d[0] = v; d[1] = v >> 8; d[2] = v >> 16; d[3] = v >> 24; }

static int dss_write_bmp(int n) {
    unsigned char *t = dss_thumb(n);
    if (!t) return 0;
    const int W = THUMB_W, H = THUMB_H;
    size_t size = 54 + (size_t)W * H * 3;
    unsigned char *b = malloc(size);
    if (!b) { free(t); return 0; }
    memset(b, 0, 54);
    b[0] = 'B'; b[1] = 'M';
    le32(b + 2, (unsigned int)size);
    le32(b + 10, 54); le32(b + 14, 40); le32(b + 18, W); le32(b + 22, H);
    b[26] = 1; b[28] = 24;
    le32(b + 34, W * H * 3);
    unsigned char *o = b + 54;
    for (int y = H - 1; y >= 0; y--)
        for (int x = 0; x < W; x++) {
            unsigned int v = t[(y * W + x) * 2] | (t[(y * W + x) * 2 + 1] << 8);
            *o++ = (unsigned char)(((v & 31) * 255) / 31);
            *o++ = (unsigned char)((((v >> 5) & 63) * 255) / 63);
            *o++ = (unsigned char)((((v >> 11) & 31) * 255) / 31);
        }
    char p[700], tmp[720];
    snprintf(p, sizeof(p), "%s/savestates/%s_%d.bmp", exe_dir, rom_name, n);
    snprintf(tmp, sizeof(tmp), "%s.tmp", p);
    int ok = 0;
    FILE *f = fopen(tmp, "wb");
    if (f) {
        ok = fwrite(b, 1, size, f) == size;
        fclose(f);
        if (ok) ok = (rename(tmp, p) == 0); else remove(tmp);
    }
    free(b); free(t);
    return ok;
}

static SDL_Texture *thumb_tex = NULL;
static int thumb_state = 0;
static void thumb_load(SDL_Renderer *r) {
    if (thumb_tex) { SDL_DestroyTexture(thumb_tex); thumb_tex = NULL; }
    thumb_state = 0;
    int n = g_slot;
    char p[700]; struct stat st;
    dss_path(n, p, sizeof(p));
    if (stat(p, &st) != 0) return;
    thumb_state = 2;
    unsigned char *t = dss_thumb(n);
    if (!t) return;
    thumb_tex = SDL_CreateTexture(r, SDL_PIXELFORMAT_RGB565, SDL_TEXTUREACCESS_STATIC, THUMB_W, THUMB_H);
    if (thumb_tex) {
        SDL_UpdateTexture(thumb_tex, NULL, t, THUMB_W * 2);
        thumb_state = 1;
    }
    free(t);
}

#define SCRATCH_SLOT 0
#define AUTO_SLOT 9
#define USER_SLOTS 8

static int want_slot = 0, q_slot = 0;

static int slot_exists(int n) {
    char p[700]; struct stat st;
    if (!rom_name[0]) return 0;
    dss_path(n, p, sizeof(p));
    return stat(p, &st) == 0 && st.st_size > 0;
}

static int auto_slot(void) {
    if (slot_exists(AUTO_SLOT)) return AUTO_SLOT;
    if (slot_exists(SCRATCH_SLOT)) return SCRATCH_SLOT;
    return -1;
}

static int forced_slot(void) {
    FILE *f = fopen("/tmp/resume_slot.txt", "r");
    if (!f) return -1;
    char b[32] = ""; if (!fgets(b, sizeof(b), f)) b[0] = 0;
    fclose(f);
    if (!b[0]) return -1;
    int n = atoi(b);
    if (n == AUTO_SLOT) return auto_slot();
    if (access("/tmp/resume_explicit", F_OK) == 0 && n >= 0 && n <= AUTO_SLOT && slot_exists(n)) return n;
    return -1;
}

static int startup_slot(void) {
    static int fresh = -1;
    if (fresh < 0) {
        fresh = getenv("NDS_FRESH") ? 1 : 0;
        if (access("/tmp/nds_fresh", F_OK) == 0) { unlink("/tmp/nds_fresh"); fresh = 1; }
    }
    if (fresh) return -1;
    int f = forced_slot();
    if (f >= 0) return f;
    return auto_slot();
}

static void write_auto_resume(void) {
    FILE *f = fopen("/proc/self/cmdline", "r");
    if (!f) return;
    char buf[2048]; size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = 0;
    char *last = NULL;
    for (char *p = buf; p < buf + n; p += strlen(p) + 1) last = p;
    if (!last || last == buf) return;
    const char *sd = getenv("SDCARD_PATH");
    if (!sd || !sd[0]) sd = "/storage/roms";
    size_t sl = strlen(sd);
    if (strncmp(last, sd, sl) != 0 || last[sl] != '/') { logf_("auto_resume: la ROM no esta bajo SDCARD_PATH"); return; }
    char dir[600];
    snprintf(dir, sizeof(dir), "%s/.userdata", sd); mkdir(dir, 0777);
    snprintf(dir, sizeof(dir), "%s/.userdata/shared", sd); mkdir(dir, 0777);
    snprintf(dir, sizeof(dir), "%s/.userdata/shared/.minui", sd); mkdir(dir, 0777);
    char path[700];
    snprintf(path, sizeof(path), "%s/auto_resume.txt", dir);
    FILE *o = fopen(path, "w");
    if (!o) { logf_("auto_resume: no se pudo escribir"); return; }
    fputs(last + sl, o);
    fclose(o);
    sync();
    logf_("auto_resume escrito");
}

typedef struct { long hoff; unsigned int hdr; char name[128]; int folder, excl, parent, on, orig, pending, suspect, seen; uint32_t code_count, code_hash; } Cheat;
static Cheat *chl = NULL;
static int ch_n = 0;
static int ch_state = 0;
static char ch_msg[96] = "";
static int *ch_vis = NULL;
static int ch_vn = 0;
static int ch_watch = 0;
static int ch_frames = 0;
static int g_in_menu = 0;
#define CH_STABLE_FRAMES 3600

static unsigned int crc32_(const unsigned char *p, size_t n) {
    unsigned int c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

static int rom_full_path(char *out, size_t cap) {
    FILE *f = fopen("/proc/self/cmdline", "r");
    if (!f) return 0;
    char buf[2048]; size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = 0;
    char *last = NULL;
    for (char *p = buf; p < buf + n; p += strlen(p) + 1) last = p;
    if (!last || last == buf) return 0;
    snprintf(out, cap, "%s", last);
    return 1;
}

static int rom_header(unsigned char *h) {
    char path[700];
    if (!rom_full_path(path, sizeof(path))) return 0;
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    unsigned char hd[30];
    if (fread(hd, 1, 30, f) != 30) { fclose(f); return 0; }
    if (!memcmp(hd, "PK\3\4", 4)) {
        int method = hd[8] | (hd[9] << 8), nl = hd[26] | (hd[27] << 8), el = hd[28] | (hd[29] << 8);
        fseek(f, 30 + nl + el, SEEK_SET);
        unsigned char *in = malloc(8192);
        if (!in) { fclose(f); return 0; }
        size_t n = fread(in, 1, 8192, f);
        fclose(f);
        int ok = 0;
        memset(h, 0, 0x200);
        if (method == 0 && n >= 0x200) { memcpy(h, in, 0x200); ok = 1; }
        else if (method == 8 && z_ready() && z_init2) {
            ZS z; memset(&z, 0, sizeof(z));
            if (z_init2(&z, -15, "1.2.11", (int)sizeof(ZS)) == 0) {
                z.next_in = in; z.avail_in = (unsigned int)n;
                z.next_out = h; z.avail_out = 0x200;
                z_inflate(&z, 2);
                ok = z.total_out >= 0x160;
                z_end(&z);
            }
        }
        free(in);
        return ok;
    }
    fseek(f, 0, SEEK_SET);
    memset(h, 0, 0x200);
    size_t n = fread(h, 1, 0x200, f);
    fclose(f);
    return n >= 0x160;
}

static long ch_find_game(FILE *f, const unsigned char *hdr) {
    unsigned char ix[16];
    long best = -1;
    unsigned int c = crc32_(hdr, 0x15E);
    for (int i = 0; i < 100000; i++) {
        fseek(f, 0x100 + 16L * i, SEEK_SET);
        if (fread(ix, 1, 16, f) != 16) break;
        unsigned long long off = 0;
        for (int k = 7; k >= 0; k--) off = (off << 8) | ix[8 + k];
        if (!off) break;
        if (memcmp(ix, hdr + 0x0C, 4)) continue;
        unsigned int le = ix[4] | (ix[5] << 8) | (ix[6] << 16) | ((unsigned int)ix[7] << 24);
        unsigned int be = ((le & 0xFF) << 24) | ((le & 0xFF00) << 8) | ((le >> 8) & 0xFF00) | (le >> 24);
        if (le == c || be == c || le == ~c || be == ~c) return (long)off;
        if (best < 0) best = (long)off;
    }
    return best;
}

static unsigned int rd32(const unsigned char *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((unsigned int)p[3] << 24); }

static void ch_load(void) {
    if (ch_state) return;
    ch_state = 2;
    unsigned char hdr[0x200];
    if (!rom_header(hdr)) { snprintf(ch_msg, sizeof(ch_msg), "Can't read the ROM header"); logf_("trampas: no pude leer la cabecera de la ROM"); return; }
    char path[560]; snprintf(path, sizeof(path), "%s/usrcheat.dat", exe_dir);
    FILE *f = fopen(path, "rb");
    if (!f) { snprintf(ch_msg, sizeof(ch_msg), "usrcheat.dat not found"); logf_("trampas: no hay usrcheat.dat"); return; }
    long goff = ch_find_game(f, hdr);
    if (goff < 0) { fclose(f); snprintf(ch_msg, sizeof(ch_msg), "No cheats found."); logf_("trampas: juego no encontrado"); return; }
    size_t cap = 1 << 20;
    unsigned char *b = malloc(cap);
    if (!b) { fclose(f); return; }
    fseek(f, goff, SEEK_SET);
    size_t len = fread(b, 1, cap, f);
    fclose(f);

    size_t p = 0;
    while (p < len && b[p]) p++;
    p = (p + 4) & ~(size_t)3;
    if (p + 36 > len) { free(b); return; }
    unsigned int cnt = rd32(b + p);
    p += 4 + 32;
    if (cnt == 0 || cnt > 4000) { free(b); snprintf(ch_msg, sizeof(ch_msg), "No cheats found."); return; }
    chl = calloc(cnt, sizeof(Cheat));
    if (!chl) { free(b); return; }
    int cur_parent = -1; unsigned int remaining = 0;
    for (unsigned int i = 0; i < cnt; i++) {
        if (p + 8 > len) break;
        Cheat *c = &chl[ch_n];
        unsigned int h = rd32(b + p);
        c->hoff = goff + (long)p; c->hdr = h;
        p += 4;
        size_t e = p;
        while (e < len && b[e]) e++;
        size_t e2 = e + 1;
        while (e2 < len && b[e2]) e2++;
        if (e2 >= len) break;
        snprintf(c->name, sizeof(c->name), "%.*s", (int)MINV((size_t)(e - p), sizeof(c->name) - 1), (const char *)b + p);
        p = (e2 + 4) & ~(size_t)3;
        c->folder = (h & 0x10000000u) != 0;
        c->excl = c->folder && ((h >> 24) & 1);
        c->on = c->orig = (!c->folder && ((h >> 24) & 1)) ? 1 : 0;
        c->parent = -1;
        if (remaining > 0) { c->parent = cur_parent; remaining--; }
        if (c->folder) { cur_parent = ch_n; remaining = h & 0xFFFFFFu; }
        else {
            if (p + 4 > len) break;
            uint32_t words = rd32(b + p);
            if ((size_t)words > (len - p - 4) / 4) break;
            c->code_count = words;
            uint32_t hash = 2166136261u;
            for (uint32_t wi = 0; wi < words; wi++) {
                uint32_t v = rd32(b + p + 4 + (size_t)wi * 4);
                hash = (hash ^ (v & 0xffu)) * 16777619u;
                hash = (hash ^ ((v >> 8) & 0xffu)) * 16777619u;
                hash = (hash ^ ((v >> 16) & 0xffu)) * 16777619u;
                hash = (hash ^ ((v >> 24) & 0xffu)) * 16777619u;
            }
            c->code_hash = hash;
            p += 4 + 4 * (size_t)words;
        }
        ch_n++;
    }
    free(b);
    int real = 0;
    for (int i = 0; i < ch_n; i++) if (!chl[i].folder && chl[i].name[0]) real++;
    if (!real) { snprintf(ch_msg, sizeof(ch_msg), "No cheats found."); return; }
    ch_state = 1;
    char m[80]; snprintf(m, sizeof(m), "trampas: %d entradas", ch_n); logf_(m);
}

static void ch_commit(void);

static int ch_changed(void) {
    if (ch_state != 1) return 0;
    for (int i = 0; i < ch_n; i++) if (!chl[i].folder && chl[i].on != chl[i].orig) return 1;
    return 0;
}

/* Hot apply for the DraStic build used by the RGB30 NDS pak.
   These offsets are accepted only when the function prologue matches the
   analyzed AArch64 binary; otherwise the existing restart path is retained. */
typedef struct { long off; unsigned char old_byte, new_byte; unsigned char *flag; } ChHotItem;
static uintptr_t ch_main_base = 0;
static int ch_main_base_found = 0;
static int ch_find_main_base(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size; (void)data;
    if (info->dlpi_name && info->dlpi_name[0]) return 0;
    ch_main_base = (uintptr_t)info->dlpi_addr;
    ch_main_base_found = 1;
    return 1;
}
/* Apply the four DraStic options by updating the active config fields.
   These offsets are for the analyzed RGB30 AArch64 build only. */
static int dr_hot_apply(void) {
    if (!ch_main_base_found) dl_iterate_phdr(ch_find_main_base, NULL);
    if (!ch_main_base_found || !ch_main_base) return 0;

    static const unsigned char load_sig[] = {
        0xff,0x83,0x22,0xd1, 0x04,0x28,0x42,0x91,
        0xe7,0x03,0x01,0xaa, 0xfd,0x7b,0x00,0xa9
    };
    static const unsigned char frame_sig[] = {
        0xfd,0x7b,0xb7,0xa9, 0x01,0x00,0x94,0xd2,
        0x41,0x76,0xa0,0xf2, 0xfd,0x03,0x00,0x91
    };
    static const unsigned char swap_sig[] = {
        0xa1,0x06,0x00,0xb0, 0x21,0x7c,0x47,0xf9,
        0x20,0xac,0x00,0xb9
    };
    static const unsigned char cfg_base_sig[] = {
        0xf5,0x16,0x42,0x91, 0xfa,0x16,0x42,0x91,
        0xb5,0x02,0x10,0x91
    };
    static const unsigned char root_ptr_sig[] = { 0x73,0x9a,0x47,0xf9 };
    static const unsigned char field_sigs[4][4] = {
        { 0xa0,0xfe,0x05,0xb9 }, /* screen_swap: str w0, [x21, #0x5fc] */
        { 0xa0,0x42,0x06,0xb9 }, /* fix_main_2d_screen: #0x640 */
        { 0xa0,0x4a,0x06,0xb9 }, /* hires_3d: #0x648 */
        { 0xa0,0x12,0x06,0xb9 }  /* threaded_3d: #0x610 */
    };
    if (memcmp((void *)(ch_main_base + 0x77ef0), load_sig, sizeof(load_sig)) != 0 ||
        memcmp((void *)(ch_main_base + 0x30870), frame_sig, sizeof(frame_sig)) != 0 ||
        memcmp((void *)(ch_main_base + 0x8a9b0), swap_sig, sizeof(swap_sig)) != 0 ||
        memcmp((void *)(ch_main_base + 0x77fdc), cfg_base_sig, sizeof(cfg_base_sig)) != 0 ||
        memcmp((void *)(ch_main_base + 0xe404), root_ptr_sig, sizeof(root_ptr_sig)) != 0) {
        logf_("opciones hot: binario distinto; uso reinicio");
        return 0;
    }
    static const uintptr_t field_store_addrs[4] = { 0x793e0, 0x79278, 0x79230, 0x79368 };
    for (int i = 0; i < 4; i++) {
        if (memcmp((void *)(ch_main_base + field_store_addrs[i]), field_sigs[i], 4) != 0) {
            logf_("opciones hot: estructura de configuración distinta; uso reinicio");
            return 0;
        }
    }

    uintptr_t root = 0;
    memcpy(&root, (void *)(ch_main_base + 0x15ff30), sizeof(root));
    if (!root) { logf_("opciones hot: estado activo no disponible"); return 0; }

    unsigned char *cfg = (unsigned char *)(root + 0x85400);
    static const size_t offsets[4] = { 0x5fc, 0x640, 0x648, 0x610 };
    int old[4];
    for (int i = 0; i < 4; i++) {
        memcpy(&old[i], cfg + offsets[i], sizeof(old[i]));
        if (old[i] < 0 || old[i] > 1 || g_dr[i] < 0 || g_dr[i] > 1) {
            logf_("opciones hot: valores de configuración no válidos");
            return 0;
        }
    }

    /* Keep DraStic's display state in sync with the active config field. */
    void (*set_swap)(int) = (void (*)(int))(ch_main_base + 0x8a9b0);
    for (int i = 0; i < 4; i++) memcpy(cfg + offsets[i], &g_dr[i], sizeof(g_dr[i]));
    set_swap(g_dr[0]);
    memcpy(g_dr_run, g_dr, sizeof(g_dr_run));
    logf_("opciones hot: variables activas actualizadas");
    return 1;
}
static uint32_t ch_hash_native(const uint32_t *codes, uint32_t words) {
    uint32_t hash = 2166136261u;
    if (!codes && words) return 0;
    for (uint32_t i = 0; i < words; i++) {
        uint32_t v = codes[i];
        hash = (hash ^ (v & 0xffu)) * 16777619u;
        hash = (hash ^ ((v >> 8) & 0xffu)) * 16777619u;
        hash = (hash ^ ((v >> 16) & 0xffu)) * 16777619u;
        hash = (hash ^ ((v >> 24) & 0xffu)) * 16777619u;
    }
    return hash;
}
static int ch_hot_apply(void) {
    if (ch_state != 1 || !ch_changed()) return 0;
    if (!ch_main_base_found) dl_iterate_phdr(ch_find_main_base, NULL);
    if (!ch_main_base_found || !ch_main_base) { logf_("trampas hot: no encuentro base PIE"); return 0; }

    /* Verify the exact set_active_cheats() prologue before using fixed offsets. */
    static const unsigned char sig[] = { 0xfd,0x7b,0xbb,0xa9, 0xfd,0x03,0x00,0x91, 0xf7,0x63,0x03,0xa9, 0xf8,0x03,0x00,0xaa };
    const unsigned char *fn = (const unsigned char *)(ch_main_base + 0x81270);
    if (memcmp(fn, sig, sizeof(sig)) != 0) { logf_("trampas hot: ejecutable distinto, no aplico offsets"); return 0; }

    unsigned char *state = (unsigned char *)(ch_main_base + 0x3fc348);
    uintptr_t dbp = 0;
    uint32_t dbn = 0;
    memcpy(&dbp, state + 0x458, sizeof(dbp));
    memcpy(&dbn, state + 0x46c, sizeof(dbn));
    if (!dbp || dbn == 0 || dbn > 4000) { logf_("trampas hot: lista nativa no valida"); return 0; }

    ChHotItem *items = calloc((size_t)ch_n, sizeof(*items));
    if (!items) return 0;
    int changed = 0;
    for (int i = 0; i < ch_n; i++) {
        Cheat *c = &chl[i];
        if (c->folder || c->on == c->orig) continue;
        uintptr_t found_flag = 0;
        for (uint32_t j = 0; j < dbn; j++) {
            uintptr_t ent = dbp + (uintptr_t)j * 0x28;
            uintptr_t codep = 0, namep = 0, flagp = 0;
            uint32_t words = 0;
            memcpy(&codep, (void *)(ent + 0x00), sizeof(codep));
            memcpy(&namep, (void *)(ent + 0x08), sizeof(namep));
            memcpy(&words, (void *)(ent + 0x18), sizeof(words));
            memcpy(&flagp, (void *)(ent + 0x20), sizeof(flagp));
            if (!namep || !flagp || !c->name[0] || !c->code_count) continue;
            if (words != c->code_count || !codep) continue;
            if (strcmp((const char *)namep, c->name) != 0) continue;
            if (ch_hash_native((const uint32_t *)codep, words) != c->code_hash) continue;
            found_flag = flagp;
            break;
        }
        if (!found_flag) {
            char msg[160]; snprintf(msg, sizeof(msg), "trampas hot: no encontre entrada exacta: %.90s", c->name); logf_(msg);
            free(items); return 0;
        }
        items[changed].off = c->hoff + 3;
        items[changed].new_byte = 0;
        items[changed].flag = (unsigned char *)found_flag;
        changed++;
    }
    if (!changed) { free(items); return 0; }

    /* Persist the enable bits first; roll back partial writes on any error. */
    char path[560]; snprintf(path, sizeof(path), "%s/usrcheat.dat", exe_dir);
    FILE *f = fopen(path, "r+b");
    if (!f) { free(items); logf_("trampas hot: no puedo abrir usrcheat.dat para escritura"); return 0; }
    int ok = 1, written = 0;
    for (int i = 0; i < ch_n; i++) {
        Cheat *c = &chl[i];
        if (c->folder || c->on == c->orig) continue;
        int k = -1;
        for (int j = 0; j < changed; j++) if (items[j].off == c->hoff + 3) { k = j; break; }
        if (k < 0 || fseek(f, items[k].off, SEEK_SET) != 0) { ok = 0; break; }
        int old = fgetc(f);
        if (old == EOF) { ok = 0; break; }
        items[k].old_byte = (unsigned char)old;
        items[k].new_byte = (unsigned char)(((unsigned int)old & ~1u) | (unsigned int)(c->on != 0));
    }
    if (ok) {
        for (int i = 0; i < changed; i++) {
            if (fseek(f, items[i].off, SEEK_SET) != 0 || fputc(items[i].new_byte, f) == EOF) { ok = 0; break; }
            written = i + 1;
        }
        if (fflush(f) != 0) ok = 0;
    }
    if (!ok) {
        for (int i = 0; i < written; i++) { if (fseek(f, items[i].off, SEEK_SET) == 0) fputc(items[i].old_byte, f); }
        fflush(f);
        fclose(f); free(items); logf_("trampas hot: fallo al guardar; cambios revertidos"); return 0;
    }
    fclose(f);

    /* The overlay's menu loop runs inside SDL_RenderPresent; the emulator
       frame loop is paused there on this build while the user edits cheats. */
    for (int i = 0; i < changed; i++) *items[i].flag = items[i].new_byte;
    void (*rebuild)(void *) = (void (*)(void *))(ch_main_base + 0x81270);
    rebuild(state);
    for (int i = 0; i < ch_n; i++) {
        Cheat *c = &chl[i];
        if (c->folder || c->on == c->orig) continue;
        c->hdr = (c->hdr & 0x00ffffffu) | ((unsigned int)items[0].new_byte << 24);
        /* Refresh the high byte for this exact header from disk. */
        FILE *rf = fopen(path, "rb");
        if (rf) { if (fseek(rf, c->hoff + 3, SEEK_SET) == 0) { int b = fgetc(rf); if (b != EOF) c->hdr = (c->hdr & 0x00ffffffu) | ((unsigned int)(unsigned char)b << 24); } fclose(rf); }
        c->orig = c->on; c->pending = 0; c->suspect = 0;
    }
    free(items);
    ch_commit();
    logf_("trampas hot: lista nativa reconstruida sin reinicio");
    return 1;
}

static int ch_enabled_count(void) {
    int n = 0;
    if (ch_state != 1) return 0;
    for (int i = 0; i < ch_n; i++) if (!chl[i].folder && chl[i].on) n++;
    return n;
}

static int ch_has_pending(void) {
    for (int i = 0; i < ch_n; i++) if (!chl[i].folder && chl[i].on && chl[i].pending) return 1;
    return 0;
}

static void ch_toggle(int i) {
    Cheat *c = &chl[i];
    if (c->folder) return;
    int nv = !c->on;
    if (nv && c->parent >= 0 && chl[c->parent].excl)
        for (int j = 0; j < ch_n; j++) if (chl[j].parent == c->parent && chl[j].on) { chl[j].on = 0; chl[j].pending = 0; }
    c->on = nv;
    c->pending = nv ? 1 : 0;
}

static void ch_write_pending(void) {
    char path[560]; snprintf(path, sizeof(path), "%s/cheats_pending.txt", exe_dir);
    FILE *f = fopen(path, "w");
    if (!f) { logf_("trampas: no pude escribir cheats_pending.txt"); return; }
    for (int i = 0; i < ch_n; i++) {
        if (chl[i].folder || chl[i].on == chl[i].orig) continue;
        unsigned int top = (chl[i].hdr >> 24) & 0xFFu;
        top = (top & ~1u) | (unsigned int)chl[i].on;
        fprintf(f, "%ld %u\n", chl[i].hoff + 3, top);
    }
    fclose(f);
    sync();
    logf_("trampas: cheats_pending.txt escrito");
}

static void ch_request_restart(const char *slot) {
    FILE *f = fopen("/tmp/nds_restart", "w");
    if (f) { fputs(slot, f); fclose(f); }
    logf_("reinicio solicitado");
}

static int f_exists(const char *p) { return access(p, F_OK) == 0; }
static void ch_path(char *out, size_t n, const char *ext) {
    char d[600]; snprintf(d, sizeof(d), "%s/cheats", exe_dir); mkdir(d, 0777);
    snprintf(out, n, "%s/%s.%s", d, rom_name, ext);
}
static void put_file(const char *p, const char *txt) { FILE *f = fopen(p, "w"); if (f) { fputs(txt, f); fclose(f); } }

static void ch_guard_write(void) {
    if (!rom_name[0]) return;
    char p[700]; ch_path(p, sizeof(p), "cheatguard");
    put_file(p, "1");
    sync();
}
static void ch_guard_remove(void) {
    if (!rom_name[0]) return;
    char p[700]; ch_path(p, sizeof(p), "cheatguard");
    if (!f_exists(p)) return;
    unlink(p);
    sync();
}
static void ch_guard_arm(void) {
    if (ch_watch && !g_in_menu) ch_guard_write();
}

static void ch_st_save(void) {
    if (!rom_name[0] || ch_state != 1) return;
    char p[700]; ch_path(p, sizeof(p), "cheats");
    FILE *f = fopen(p, "w");
    if (!f) return;
    for (int i = 0; i < ch_n; i++) {
        Cheat *c = &chl[i];
        if (c->folder || !c->name[0] || !(c->on || c->suspect)) continue;
        fprintf(f, "%s\t%d%d%d\n", c->name, c->on, c->pending, c->suspect);
    }
    fclose(f);
    sync();
}
static void ch_st_read(void) {
    char p[700]; ch_path(p, sizeof(p), "cheats");
    FILE *f = fopen(p, "r");
    if (f) {
        char line[300];
        while (fgets(line, sizeof(line), f)) {
            line[strcspn(line, "\r\n")] = 0;
            char *tab = strrchr(line, '\t');
            if (!tab || strlen(tab + 1) < 3) continue;
            *tab = 0;
            for (int j = 0; j < ch_n; j++) {
                Cheat *c = &chl[j];
                if (c->folder || c->seen || strcmp(c->name, line)) continue;
                c->seen = 1;
                int stE = tab[1] == '1', stP = tab[2] == '1';
                c->suspect = tab[3] == '1';

                c->pending = c->on ? (stE ? stP : 1) : 0;
                break;
            }
        }
        fclose(f);
    }
    for (int j = 0; j < ch_n; j++) if (!chl[j].folder && chl[j].on && !chl[j].seen) chl[j].pending = 1;
}

static void ch_resync(void) {
    if (ch_state != 1) return;
    char path[560]; snprintf(path, sizeof(path), "%s/usrcheat.dat", exe_dir);
    FILE *f = fopen(path, "rb");
    if (!f) return;
    int changed = 0;
    for (int i = 0; i < ch_n; i++) {
        Cheat *c = &chl[i];
        if (c->folder) continue;
        fseek(f, c->hoff + 3, SEEK_SET);
        int b = fgetc(f);
        if (b == EOF) continue;
        int nv = b & 1;
        if (nv != c->on) { c->on = nv; c->pending = nv ? 1 : 0; changed = 1; }
        c->orig = c->on;
        c->hdr = (c->hdr & 0x00FFFFFFu) | ((unsigned int)b << 24);
    }
    fclose(f);
    if (!changed) return;
    ch_frames = 0;
    ch_watch = ch_has_pending();
    ch_st_save();
    if (ch_watch) ch_guard_arm(); else ch_guard_remove();
}

static char ch_boot_msg[96] = "";
static int ch_boot(void) {
    ch_boot_msg[0] = 0;
    if (!rom_name[0]) game_name_load();
    char guard[700], cm[700], warn[700];
    ch_path(guard, sizeof(guard), "cheatguard");
    ch_path(cm, sizeof(cm), "cheatcrash");
    ch_path(warn, sizeof(warn), "cheatwarn");
    int crashed = f_exists(guard);
    if (crashed) { unlink(guard); sync(); }
    int crash_note = f_exists(cm);
    if (crash_note) unlink(cm);
    ch_load();
    if (ch_state != 1) return 0;
    ch_st_read();
    int n = 0;
    if (crashed) {

        for (int i = 0; i < ch_n; i++) {
            Cheat *c = &chl[i];
            if (!c->folder && c->on && c->pending) { c->on = 0; c->pending = 0; c->suspect = 1; n++; }
        }
    }
    ch_st_save();
    ch_frames = 0;
    ch_watch = ch_has_pending();
    if (n) {
        put_file(warn, "1");
        put_file(cm, "1");
        ch_watch = 0;
        logf_("trampas: cuelgue detectado, se desactivan las pendientes");
        return 1;
    }
    if (ch_watch) ch_guard_write();
    snprintf(ch_boot_msg, sizeof(ch_boot_msg), "%s",
             crash_note ? "Cheats disabled (crash)" : (ch_enabled_count() > 0 ? "Cheats applied" : "Cheats file found"));
    return 0;
}

static void ch_tick(void) {
    if (!ch_watch) return;
    if (++ch_frames < CH_STABLE_FRAMES) return;
    for (int i = 0; i < ch_n; i++) if (chl[i].pending) { chl[i].pending = 0; chl[i].suspect = 0; }
    ch_watch = 0;
    ch_guard_remove();
    ch_st_save();
    logf_("trampas: estables tras 60 s");
}

static void ch_commit(void) {
    ch_frames = 0;
    ch_watch = ch_has_pending();
    ch_st_save();
    ch_guard_remove();
}

static int ch_group(int j) {
    if (chl[j].on) return 0;
    if (chl[j].suspect) return 1;
    return 2;
}
static void ch_build_vis(void) {
    free(ch_vis);
    ch_vis = malloc(sizeof(int) * (size_t)(ch_n * 2 + 1));
    ch_vn = 0;
    if (!ch_vis) return;
    /* orden del archivo; antes de los trucos de una carpeta va el nombre de la carpeta (encabezado gris, sin toggle) */
    int shown_parent = -1;
    for (int j = 0; j < ch_n; j++) {
        if (chl[j].folder || !chl[j].name[0]) continue;
        int p = chl[j].parent;
        if (p >= 0 && p != shown_parent && chl[p].name[0]) {
            ch_vis[ch_vn++] = p;
            shown_parent = p;
        } else if (p < 0) shown_parent = -1;
        ch_vis[ch_vn++] = j;
    }
}

static int copy_file(const char *src, const char *dst) {
    FILE *in = fopen(src, "rb");
    if (!in) return 0;
    char tmp[720]; snprintf(tmp, sizeof(tmp), "%s.tmp", dst);
    FILE *out = fopen(tmp, "wb");
    if (!out) { fclose(in); return 0; }
    static char buf[65536];
    size_t n; int ok = 1;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0)
        if (fwrite(buf, 1, n, out) != n) { ok = 0; break; }
    fclose(in);
    if (fclose(out) != 0) ok = 0;
    if (ok) ok = (rename(tmp, dst) == 0); else remove(tmp);
    return ok;
}

static int copy_slot(int from, int to) {
    char a[700], b[700];
    dss_path(from, a, sizeof(a)); dss_path(to, b, sizeof(b));
    int ok = copy_file(a, b);
    logf_(ok ? "slot copiado" : "slot: fallo al copiar");
    return ok;
}

static void post_save(void) {
    int src = -1;
    for (int n = 0; n < 10; n++) if (dss_slot_changed(n)) { src = n; break; }
    if (dss_slot_changed(SCRATCH_SLOT)) src = SCRATCH_SLOT;
    if (src < 0) return;
    if (q_slot != src && q_slot >= 0 && q_slot <= 9) {
        if (copy_slot(src, q_slot)) dss_write_bmp(q_slot);
    }
    if (dss_write_bmp(src)) logf_("bmp escrito"); else logf_("bmp: fallo");
}

static int q_silent = 0;
static long q_last = 0;
static int q_stable = 0;
static int reopen_menu = 0;
static int menu_next_sel = 0;

#include <sys/syscall.h>
/* Baja la prioridad de CPU (y E/S si el planificador lo respeta) de TODOS los hilos del proceso:
   setpriority(PRIO_PROCESS,0,..) solo afecta al hilo que llama, y el guardado/compresion
   del savestate de Drastic corre en otros hilos. */
static void quit_nice_all(void) {
    DIR *d = opendir("/proc/self/task");
    if (!d) return;
    struct dirent *e;
    int n = 0;
    while ((e = readdir(d))) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        int tid = atoi(e->d_name);
        setpriority(PRIO_PROCESS, tid, 19);
#ifdef SYS_ioprio_set
        syscall(SYS_ioprio_set, 1, tid, (3 << 13));
#endif
        n++;
    }
    closedir(d);
    char m[48]; snprintf(m, sizeof m, "quit: nice en %d hilos", n);
    logf_(m);
}

static void start_action(int action, int slot) {
    q_action = action;
    q_slot = slot;
    q_phase = 0; q_retried = 0; q_stable = 0;
    q_start = SDL_GetTicks();
    q_t = q_start;
    if (action == QA_SAVE || action == QA_QUIT || action == QA_POWEROFF_MSG || action == QA_POWEROFF_SILENT) {
        dss_take();
        if (action != QA_SAVE) g_mute = 1;
        if (action == QA_QUIT || action == QA_POWEROFF_MSG || action == QA_POWEROFF_SILENT) quit_nice_all();
    }
    if (action == QA_LOAD) {
        g_mute = 1;
        if (slot != SCRATCH_SLOT && slot_exists(slot)) { copy_slot(slot, SCRATCH_SLOT); dss_write_bmp(SCRATCH_SLOT); }
    }
    logf_(action == QA_QUIT ? "quit: inicio" : (action == QA_SAVE ? "save: inicio" : (action == QA_LOAD ? "load: inicio" : "accion: inicio")));
}

/* Cierra el dispositivo de audio de forma ordenada antes de matar a Drastic: si se mata con el
   dispositivo abierto, el driver ALSA se desmonta de golpe y el reproductor de musica da un parón.
   alarm() es la red de seguridad: si SDL_CloseAudio se cuelga, SIGALRM (accion por defecto) termina el proceso. */
static void quit_audio_close(void) {
    g_mute = 1;
    alarm(3);
    logf_("quit: cerrando audio");
    SDL_PauseAudio(1);
    SDL_CloseAudio();
    logf_("quit: audio cerrado");
}

static void finish_action(int saved_ok) {
    int a = q_action;
    q_action = QA_DONE;
    toast_active = 0;
    if (a == QA_SAVE) {
        q_action = QA_NONE;
        reopen_menu = 1; menu_next_sel = 1;
        logf_(saved_ok ? "save: listo" : "save: SIN cambios en .dss");
        return;
    }
    if (a == QA_LOAD) {
        q_action = QA_NONE;
        if (!q_silent) set_toast("State loaded", 1200);
        q_silent = 0;
        unmute_at = SDL_GetTicks() + 400; if (!unmute_at) unmute_at = 1;
        logf_("load: enviado");
        return;
    }
    if (a == QA_DMENU) { q_action = QA_NONE; return; }
    if (a == QA_QUIT) {
        ch_guard_remove();
        logf_(saved_ok ? "quit: guardado, SIGTERM" : "quit: sin confirmar guardado, SIGTERM");
        quit_audio_close();
        kill(getpid(), SIGTERM);
        return;
    }

    bl_find();
    bl_set(0);
    FILE *bp = fopen("/sys/class/backlight/backlight/bl_power", "w");
    if (bp) { fprintf(bp, "4"); fclose(bp); }
    ch_guard_remove();
    write_auto_resume();
    FILE *pf = fopen("/tmp/nds_poweroff", "w");
    if (pf) { fprintf(pf, "1"); fclose(pf); }
    logf_("poweroff");
    quit_audio_close();
    kill(getpid(), SIGTERM);
}

static void action_tick(void) {
    uint32_t now = SDL_GetTicks();
    int saving = (q_action == QA_SAVE || q_action == QA_QUIT || q_action == QA_POWEROFF_MSG || q_action == QA_POWEROFF_SILENT);
    int hk = saving ? HK_SAVE : (q_action == QA_LOAD ? HK_LOAD : HK_MENU);
    int hold_msg = (q_action == QA_POWEROFF_MSG && now - q_start < 1500);
    switch (q_phase) {
    case 10: hotkey(HK_SWAP, 1); q_t = now; q_phase = 11; break;
    case 11: if (now - q_t >= 120) { hotkey(HK_SWAP, 0); q_t = now; q_phase = 12; } break;
    case 12: if (now - q_t >= 400) { q_t = now; q_phase = 0; } break;
    case 0: hotkey(hk, 1); q_t = now; q_phase = 1; break;
    case 1: if (now - q_t >= 120) { hotkey(hk, 0); q_t = now; q_phase = 2; } break;
    case 2:
        if (!saving) { if (now - q_t >= 150) finish_action(1); break; }
        if (dss_changed()) { q_t = now; q_last = dss_total_size(); q_stable = 0; q_phase = 3; }
        else if (!q_retried && now - q_t >= 1500) { q_retried = 1; q_phase = 0; }
        else if (now - q_t >= 3500) { q_phase = 4; }
        break;
    case 3:
        if (now - q_t >= 50) {
            long sz = dss_total_size();
            if (sz == q_last) q_stable++; else { q_stable = 0; q_last = sz; }
            q_t = now;
            if (q_stable >= 2 && !hold_msg) { post_save(); finish_action(1); }
        }
        break;
    case 4:
        if (!hold_msg) finish_action(0);
        break;
    }
}

static void sleep_loop(SDL_Renderer *r) {
    Uint8 cr, cg, cb, ca; SDL_BlendMode bm;
    SDL_GetRenderDrawColor(r, &cr, &cg, &cb, &ca);
    SDL_GetRenderDrawBlendMode(r, &bm);
    logf_("sleep");
    ch_guard_remove();
    bl_find();
    int old = bl_get();
    if (old <= 0) old = 48;
    SDL_PauseAudio(1);
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
    SDL_SetRenderDrawColor(r, 0, 0, 0, 255);
    for (int i = 0; i < 2; i++) { SDL_RenderClear(r); real_present(r); }
    bl_set(0);
    poll_input();
    pwr_down_at = 0;
    uint32_t sleep_start = SDL_GetTicks();
    while (1) {
        SDL_Delay(100);
        poll_input();
        int a = poll_power();
        if (a || pwr_down_at) { pwr_down_at = 0; break; }
        if (SDL_GetTicks() - sleep_start >= 120000) {
            if (ac_online()) sleep_start += 60000;
            else {
                want_action = QA_POWEROFF_SILENT; want_slot = AUTO_SLOT;
                g_mute = 1;
                SDL_PauseAudio(0);
                return;
            }
        }
    }
    bl_set(old);
    SDL_FlushEvents(SDL_FIRSTEVENT, SDL_LASTEVENT);
    SDL_PauseAudio(0);
    SDL_SetRenderDrawColor(r, cr, cg, cb, ca);
    SDL_SetRenderDrawBlendMode(r, bm);
    logf_("wake");
    ch_guard_arm();
}

static int handle_power(SDL_Renderer *r) {
    int a = poll_power();
    if (a == 1) {
        Mo_click();
        if (tr_frame_ok) tr_cover(r);   /* la imagen se cubre de negro antes de dormir */
        sleep_loop(r);
        if (!want_action) { tr_begin(1); fade_restart = 1; }  /* y al despertar vuelve desde negro, con el audio subiendo */
        return want_action ? 2 : 1;
    }
    if (a == 2) { want_action = QA_POWEROFF_MSG; want_slot = AUTO_SLOT; g_mute = 1; return 2; }
    return 0;
}

static void release_wait(void) {
    uint32_t t0 = SDL_GetTicks();
    poll_input();
    while ((held & (K_A | K_B | K_L3 | K_R3)) && SDL_GetTicks() - t0 < 1500) {
        SDL_Delay(10);
        poll_input();
    }
    SDL_PumpEvents();
    SDL_FlushEvents(SDL_JOYBUTTONDOWN, SDL_JOYBUTTONDOWN);
    SDL_FlushEvents(SDL_CONTROLLERBUTTONDOWN, SDL_CONTROLLERBUTTONDOWN);
    SDL_FlushEvents(SDL_KEYDOWN, SDL_KEYDOWN);
}

static void draw_state_box(SDL_Renderer *r) {
    const int WR = 4 * S, PAGH = 6 * S;
    int hw = SCR / 2, hh = SCR / 2;
    int pw = hw + WR * 2;
    int ph = hh + WR * 2 + PAGH + WR;
    int ox = SCR - pw - PAD;
    int oy = (SCR - ph) / 2;
    SDL_Color white = { 255, 255, 255, 255 };

    box_rect(r, A_STATE_BG, ox, oy, pw, ph);
    ox += WR; oy += WR;

    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
    SDL_SetRenderDrawColor(r, 0, 0, 0, 255);
    SDL_Rect pr = { ox, oy, hw, hh };
    SDL_RenderFillRect(r, &pr);

    if (thumb_state == 1 && thumb_tex) {

        int th_ = hh, tw_ = hh * THUMB_W / THUMB_H;
        SDL_Rect d = { ox + (hw - tw_) / 2, oy, tw_, th_ };
        cp(r, thumb_tex, NULL, &d);
    } else {
        const char *m = thumb_state == 2 ? "No Preview" : "Empty Slot";
        int tw, th;
        text_size(f_large, m, &tw, &th);
        text_tl(r, f_large, m, ox + (hw - tw) / 2, oy + (hh - th) / 2, white);
    }

    int px = ox + (pw - 15 * S * USER_SLOTS) / 2;
    int py = oy + hh + WR;
    for (int i = 0; i < USER_SLOTS; i++) {
        if (i == g_slot - 1) asset(r, &arect[A_PAGE], px + i * 15 * S, py);
        else asset(r, &arect[A_DOT], px + i * 15 * S + 4, py + 2 * S);
    }
}

static void draw_main(SDL_Renderer *r, int sel) {
    SDL_Color white = { 255, 255, 255, 255 }, black = { 0, 0, 0, 255 };
    const char *items[5] = { "Continue", "Save", "Load", "Options", "Quit" };
    const int N = 5;

    draw_game(r);
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(r, 0, 0, 0, 160);
    SDL_RenderFillRect(r, NULL);

    int ow = hw_group(r);
    int maxw = SCR - PAD * 2 - ow;
    char name[300]; snprintf(name, sizeof(name), "%s", game_name);
    fit_name(name, f_large, maxw);
    int pw = text_w(f_large, name) + 2 * BTN_PAD;
    pill(r, A_BLACK_PILL, PAD, PAD, pw, PILL);
    text_tl(r, f_large, name, PAD + BTN_PAD, PAD + 4 * S, white);

    const char *sleep_[] = { "POWER", "SLEEP", NULL };
    const char *okay[] = { "B", "BACK", "A", "OKAY", NULL };
    button_group(r, sleep_, 0);
    button_group(r, okay, 1);

    int oy = (((SCR / S) - (PAD / S) * 2) - N * 30) / 2;
    for (int i = 0; i < N; i++) {
        int y = (oy + PAD / S + i * 30) * S;
        SDL_Color tc = white;
        if (i == sel) {
            pill(r, A_WHITE_PILL, PAD, y, text_w(f_large, items[i]) + 2 * BTN_PAD, PILL);
            tc = black;
        } else {
            text_tl(r, f_large, items[i], PAD + BTN_PAD + 2 * S, y + 4 * S + 1 * S, black);
        }
        text_tl(r, f_large, items[i], PAD + BTN_PAD, y + 4 * S, tc);
    }
    if (sel == 1 || sel == 2) draw_state_box(r);
}

#define CH_VIS 10
static const char *CH_LABELS[2] = { "Disabled", "Enabled" };

static void truncate_to(void *f, char *str, int maxw) {
    int cut = 0;
    while (text_w(f, str) > maxw && strlen(str) > 4) {
        size_t l = strlen(str);
        if (cut) l -= 3;
        l--;
        while (l > 0 && ((unsigned char)str[l] & 0xC0) == 0x80) l--;
        str[l] = 0;
        strcat(str, "...");
        cut = 1;
    }
}

static void wrap_text(void *f, const char *in, int maxw, int maxlines, char *out, size_t cap) {
    char lines[8][300];
    int n = 0;
    lines[0][0] = 0;
    if (maxlines > 8) maxlines = 8;
    char buf[300]; snprintf(buf, sizeof(buf), "%s", in);
    char *w = buf;
    while (*w) {
        char *sp = strchr(w, ' ');
        if (sp) *sp = 0;
        char cand[300];
        snprintf(cand, sizeof(cand), "%s%s%s", lines[n], lines[n][0] ? " " : "", w);
        if (lines[n][0] && text_w(f, cand) >= maxw && n + 1 < maxlines) { n++; snprintf(lines[n], sizeof(lines[n]), "%s", w); }
        else snprintf(lines[n], sizeof(lines[n]), "%s", cand);
        if (!sp) break;
        w = sp + 1;
    }
    out[0] = 0;
    for (int i = 0; i <= n; i++) {
        truncate_to(f, lines[i], maxw);
        if (i) strncat(out, "\n", cap - strlen(out) - 1);
        strncat(out, lines[i], cap - strlen(out) - 1);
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

static void draw_position(SDL_Renderer *r, int sel, int n);
/* filas de encabezado (carpeta) no se seleccionan */
static int ch_is_head(int row) { return row >= 0 && row < ch_vn && chl[ch_vis[row]].folder; }
static void ch_fix_sel(int *sel, int *top, int dir) {
    int guard = ch_vn + 1;
    while (ch_is_head(*sel) && guard-- > 0) {
        *sel += dir >= 0 ? 1 : -1;
        if (*sel >= ch_vn) *sel = 0;
        if (*sel < 0) *sel = ch_vn - 1;
    }
    if (*sel < *top) *top = *sel;
    if (*sel >= *top + CH_VIS) *top = *sel - CH_VIS + 1;
    if (*sel > 0 && ch_is_head(*sel - 1) && *top > *sel - 1) *top = *sel - 1;   /* que se vea el nombre de la carpeta */
    if (*top < 0) *top = 0;
    if (*top > MAXV(0, ch_vn - CH_VIS)) *top = MAXV(0, ch_vn - CH_VIS);
}
static int list_top_y(int n) {
    (void)n;
    return PAD + PILL;
}
static void draw_scroll(SDL_Renderer *r, int oy, int top, int end, int n) {
    (void)oy;
    if (n <= CH_VIS) return;
    int sx = (SCR - 24 * S) / 2, sy = ((PILL / S - 4) / 2) * S;
    if (top > 0) asset(r, &r_scroll_up, sx, PAD + sy);
    if (end < n) asset(r, &r_scroll_down, sx, SCR - (PAD + PILL + BTN) + sy);
}

static void draw_cheats(SDL_Renderer *r, int sel, int top) {
    SDL_Color white = { 255, 255, 255, 255 }, black = { 0, 0, 0, 255 };
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
    SDL_SetRenderDrawColor(r, 0, 0, 0, 255);
    SDL_RenderClear(r);
    hw_group(r);

    int vmax = MAXV(text_w(f_tiny, CH_LABELS[0]), text_w(f_tiny, CH_LABELS[1])), mw = 0;
    char lab[200];
    for (int i = 0; i < ch_vn; i++) {
        Cheat *c = &chl[ch_vis[i]];
        snprintf(lab, sizeof(lab), "%s%s%s", c->on ? "\xE2\x80\xA2 " : "", c->suspect ? "<!> " : "", c->name);
        int w = text_w(f_small, lab) + vmax + OPT_PAD * 4;
        if (w > mw) mw = w;
    }
    mw = MINV(mw, SCR - PAD * 2);
    int ox = (SCR - mw) / 2, oy = list_top_y(ch_vn);
    int end = MINV(ch_vn, top + CH_VIS);
    char desc[400] = "";
    for (int i = top, j = 0; i < end; i++, j++) {
        Cheat *c = &chl[ch_vis[i]];
        SDL_Color tc = white;
        int ry = oy + j * BTN;
        if (c->folder) {   /* encabezado de carpeta: gris, sin toggle */
            snprintf(lab, sizeof(lab), "%s", c->name);
            truncate_to(f_small, lab, mw - OPT_PAD * 2);
            text_tl(r, f_small, lab, ox + OPT_PAD, ry + 1 * S, (SDL_Color){ 153, 153, 153, 255 });
            continue;
        }
        snprintf(lab, sizeof(lab), "%s%s%s", c->on ? "\xE2\x80\xA2 " : "", c->suspect ? "<!> " : "", c->name);
        truncate_to(f_small, lab, mw - vmax - OPT_PAD * 4);
        if (i == sel) {
            pill(r, A_OPTION, ox, ry, mw, BTN);
            pill(r, A_BUTTON, ox, ry, text_w(f_small, lab) + OPT_PAD * 2, BTN);
            tc = black;
            wrap_text(f_tiny, c->name, 240 * S, 3, desc, sizeof(desc));
        }
        text_tl(r, f_small, lab, ox + OPT_PAD, ry + 1 * S, tc);
        const char *v = CH_LABELS[c->on ? 1 : 0];
        text_tl(r, f_tiny, v, ox + mw - text_w(f_tiny, v) - OPT_PAD, ry + 3 * S, white);
    }
    {
        int heads_before = 0, heads_total = 0;
        for (int i = 0; i < ch_vn; i++) if (chl[ch_vis[i]].folder) { heads_total++; if (i < sel) heads_before++; }
        draw_position(r, sel - heads_before, ch_vn - heads_total);
    }
    draw_scroll(r, oy, top, end, ch_vn);
    if (desc[0]) {
        int h = count_lines(desc) * 12 * S;
        blit_lines(r, f_tiny, desc, 12 * S, SCR - PAD - h, white);
    }
}

static void draw_message(SDL_Renderer *r, const char *txt, int kind) {
    SDL_Color white = { 255, 255, 255, 255 };
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
    SDL_SetRenderDrawColor(r, 0, 0, 0, 255);
    SDL_RenderClear(r);
    int rendered = count_lines(txt) * 24 * S;
    int y = PAD + ((SCR - (PILL + PAD)) - rendered) / 2;
    blit_lines(r, f_medium, txt, 24 * S, y, white);
    const char *back[] = { "B", "BACK", NULL };
    const char *okay[] = { "A", "OKAY", NULL };
    const char *both[] = { "B", "BACK", "A", "OKAY", NULL };
    button_group(r, kind == 2 ? both : (kind ? okay : back), 1);
}

enum { O_FRONTEND, O_EMULATOR, O_FIRMWARE, O_RESTORE, O_CHEATS, O_GUIDE, O_RESET, O_DMENU, O_FACTORY,
       O_GLOBAL, O_PERGAME, O_CPU, O_LAYOUT, O_FILTER, O_EFFECT, O_PCPU, O_PLAYOUT, O_PFILTER, O_PEFFECT, O_SWAP, O_FIX2D, O_HIRES, O_THREAD, O_LANG, O_MONTH, O_DAY, O_COUNT };
static const char *O_NAMES[O_COUNT] = {
    [O_FRONTEND] = "Frontend", [O_EMULATOR] = "Emulator", [O_FIRMWARE] = "Firmware", [O_RESTORE] = "Restore Defaults",
    [O_CHEATS] = "Cheats", [O_GUIDE] = "Guide", [O_RESET] = "Reset Game", [O_DMENU] = "Drastic Menu", [O_FACTORY] = "Factory Reset",
    [O_CPU] = "CPU Speed", [O_LAYOUT] = "Screen Layout", [O_FILTER] = "Screen Filter", [O_EFFECT] = "Screen Effect",
    [O_GLOBAL] = "Global Settings", [O_PERGAME] = "Per Game Settings",
    [O_PCPU] = "CPU Speed", [O_PLAYOUT] = "Screen Layout", [O_PFILTER] = "Screen Filter", [O_PEFFECT] = "Screen Effect",
    [O_SWAP] = "Screen Swap", [O_FIX2D] = "Fix Main 2D Screen", [O_HIRES] = "High Resolution 3D", [O_THREAD] = "Threaded 3D",
    [O_LANG] = "Firmware Language", [O_MONTH] = "Birthday Month", [O_DAY] = "Birthday Day"
};
static const char *O_DESCS[O_COUNT] = {
    [O_RESTORE] = "Restores ALL options to their default values (except cheats).",
    [O_FACTORY] = "Restores all options to default and restores the drastic.cfg file.",
    [O_CPU] = "Performance runs the CPU at up to 1.8 GHz. Use it for demanding games.",
    [O_GLOBAL] = "Frontend options used by all games.",
    [O_PERGAME] = "Frontend options for this game only. Same as Global uses the Global value.",
    [O_PCPU] = "Performance runs the CPU at up to 1.8 GHz. Same as Global uses the Global value.",
    [O_PLAYOUT] = "Screen layout for this game. Same as Global uses the Global value.",
    [O_PFILTER] = "Screen filter for this game. Same as Global uses the Global value.",
    [O_PEFFECT] = "Screen effect for this game. Same as Global uses the Global value.",
    [O_LAYOUT] = "How the two DS screens are arranged on the display.",
    [O_FILTER] = "Nearest keeps pixels sharp. Bilinear smooths the image.",
    [O_EFFECT] = "Grid overlays a pixel grid on the screens.",
    [O_SWAP] = "Swaps the top and bottom screens.",
    [O_FIX2D] = "Keeps the main 2D screen fixed on one display.",
    [O_HIRES] = "Renders 3D graphics at a higher resolution. May slow down some games. Enabling Threaded 3D might help reduce slowdowns.",
    [O_THREAD] = "Renders 3D on a separate thread. Faster, but may cause glitches.",
    [O_LANG] = "Language of the DS firmware. Applies to all games. Saved states keep their own.",
    [O_MONTH] = "Birthday month of the DS firmware. Applies to all games. Saved states keep their own.",
    [O_DAY] = "Birthday day of the DS firmware. Applies to all games. Saved states keep their own."
};
static const char *O_FULL[O_COUNT] = {
    [O_SWAP] = "Swaps the top and bottom screens of the Nintendo DS.",
    [O_FIX2D] = "Keeps the main 2D screen fixed on one display instead of letting the game switch it between screens.",
    [O_HIRES] = "Renders 3D graphics at twice the native resolution. Looks sharper but may slow down some games.Enabling Threaded 3D might help reduce slowdowns.",
    [O_THREAD] = "Runs 3D rendering on a separate thread. Faster on most games, but may cause glitches in some.",
    [O_LANG] = "Language used by the Nintendo DS firmware. Applies to all games after the game restarts. States saved earlier keep the language they were saved with.",
    [O_MONTH] = "Birthday month stored in the Nintendo DS firmware. Applies to all games after the game restarts. States saved earlier keep the date they were saved with.",
    [O_DAY] = "Birthday day stored in the Nintendo DS firmware. Applies to all games after the game restarts. States saved earlier keep the date they were saved with."
};
static const char *FW_LANGS[6] = { "Japanese", "English", "French", "German", "Italian", "Spanish" };
static const char *FW_MONTHS[12] = { "January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December" };

static int is_toggle(int id) { return id >= O_CPU; }

static int build_page(int page, int *ids) {
    int n = 0;
    if (page == 0) {
        ids[n++] = O_FRONTEND; ids[n++] = O_EMULATOR; ids[n++] = O_FIRMWARE; ids[n++] = O_CHEATS; ids[n++] = O_GUIDE; ids[n++] = O_RESET;
        if (g_adv) { ids[n++] = O_DMENU; ids[n++] = O_RESTORE; ids[n++] = O_FACTORY; }
    } else if (page == 1) {
        ids[n++] = O_GLOBAL; ids[n++] = O_PERGAME;
    } else if (page == 4) {
        ids[n++] = O_CPU; ids[n++] = O_LAYOUT; ids[n++] = O_FILTER; ids[n++] = O_EFFECT;
    } else if (page == 5) {
        ids[n++] = O_PCPU; ids[n++] = O_PLAYOUT; ids[n++] = O_PFILTER; ids[n++] = O_PEFFECT;
    } else if (page == 2) {
        ids[n++] = O_SWAP; ids[n++] = O_FIX2D; ids[n++] = O_HIRES; ids[n++] = O_THREAD;
    } else {
        ids[n++] = O_LANG; ids[n++] = O_MONTH; ids[n++] = O_DAY;
    }
    return n;
}
static int row_of(const int *ids, int n, int id) {
    for (int i = 0; i < n; i++) if (ids[i] == id) return i;
    return 0;
}
static const char *opt_value(int id) {
    static char num[8];
    switch (id) {
    case O_CPU: return s_gl[3] ? "Performance" : "Normal";
    case O_LAYOUT: return LAYOUTS[s_gl[0]].name;
    case O_FILTER: return s_gl[1] ? "Bilinear" : "Nearest";
    case O_EFFECT: return s_gl[2] ? "Grid" : "None";
    case O_PCPU: return g_pg[3] < 0 ? "Same as Global" : (g_pg[3] ? "Performance" : "Normal");
    case O_PLAYOUT: return g_pg[0] < 0 ? "Same as Global" : LAYOUTS[g_pg[0]].name;
    case O_PFILTER: return g_pg[1] < 0 ? "Same as Global" : (g_pg[1] ? "Bilinear" : "Nearest");
    case O_PEFFECT: return g_pg[2] < 0 ? "Same as Global" : (g_pg[2] ? "Grid" : "None");
    case O_SWAP: return g_dr[0] ? "On" : "Off";
    case O_FIX2D: return g_dr[1] ? "On" : "Off";
    case O_HIRES: return g_dr[2] ? "On" : "Off";
    case O_THREAD: return g_dr[3] ? "On" : "Off";
    case O_LANG: return FW_LANGS[g_fw[0]];
    case O_MONTH: return FW_MONTHS[g_fw[1]];
    case O_DAY: snprintf(num, sizeof(num), "%d", g_fw[2]); return num;
    }
    return NULL;
}

static int value_width(int id) {
    int w = 0;
    switch (id) {
    case O_CPU: w = MAXV(text_w(f_tiny, "Normal"), text_w(f_tiny, "Performance")); break;
    case O_LAYOUT: for (int i = 0; i < NLAYOUTS; i++) w = MAXV(w, text_w(f_tiny, LAYOUTS[i].name)); break;
    case O_FILTER: w = MAXV(text_w(f_tiny, "Nearest"), text_w(f_tiny, "Bilinear")); break;
    case O_EFFECT: w = MAXV(text_w(f_tiny, "None"), text_w(f_tiny, "Grid")); break;
    case O_PCPU: case O_PLAYOUT: case O_PFILTER: case O_PEFFECT:
        w = MAXV(text_w(f_tiny, "Same as Global"), value_width(id - O_PCPU + O_CPU)); break;
    case O_LANG: for (int i = 0; i < 6; i++) w = MAXV(w, text_w(f_tiny, FW_LANGS[i])); break;
    case O_MONTH: for (int i = 0; i < 12; i++) w = MAXV(w, text_w(f_tiny, FW_MONTHS[i])); break;
    case O_DAY: w = text_w(f_tiny, "31"); break;
    default: w = MAXV(text_w(f_tiny, "On"), text_w(f_tiny, "Off")); break;
    }
    return w;
}

static void draw_options(SDL_Renderer *r, int page, int sel, int top) {
    SDL_Color white = { 255, 255, 255, 255 }, black = { 0, 0, 0, 255 };
    int ids[O_COUNT]; int n = build_page(page, ids);

    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
    SDL_SetRenderDrawColor(r, 0, 0, 0, 255);
    SDL_RenderClear(r);
    hw_group(r);

    int oy = PAD + PILL;
    int end = MINV(n, top + CH_VIS);
    char desc[400] = "";
    int mw = 0;

    if (page == 0 || page == 1) {
        static const int all[] = { O_FRONTEND, O_EMULATOR, O_FIRMWARE, O_CHEATS, O_GUIDE, O_RESET, O_DMENU, O_RESTORE, O_FACTORY };
        if (page == 0) for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) mw = MAXV(mw, text_w(f_small, O_NAMES[all[i]]) + OPT_PAD * 2);
        else for (int i = 0; i < n; i++) mw = MAXV(mw, text_w(f_small, O_NAMES[ids[i]]) + OPT_PAD * 2);
        mw = MINV(mw, SCR - PAD * 2);
        int ox = (SCR - mw) / 2;
        for (int i = top, j = 0; i < end; i++, j++) {
            int id = ids[i];
            const char *name = O_NAMES[id];
            SDL_Color tc = white;
            int ry = oy + j * BTN;
            if (i == sel) {
                pill(r, A_BUTTON, ox, ry, text_w(f_small, name) + OPT_PAD * 2, BTN);
                tc = black;
                if (O_DESCS[id]) wrap_text(f_tiny, O_DESCS[id], 240 * S, 3, desc, sizeof(desc));
            }
            text_tl(r, f_small, name, ox + OPT_PAD, ry + 1 * S, tc);
        }
        if (!desc[0] && page == 0) snprintf(desc, sizeof(desc), "%s", g_adv ? "Press START to hide Advanced Options" : "Press START to show Advanced Options");
    } else {
        for (int i = 0; i < n; i++) mw = MAXV(mw, text_w(f_small, O_NAMES[ids[i]]) + value_width(ids[i]) + OPT_PAD * 4);
        mw = MINV(mw, SCR - PAD * 2);
        int ox = (SCR - mw) / 2;
        for (int i = top, j = 0; i < end; i++, j++) {
            int id = ids[i];
            const char *name = O_NAMES[id];
            SDL_Color tc = white;
            int ry = oy + j * BTN;
            if (i == sel) {
                pill(r, A_OPTION, ox, ry, mw, BTN);
                pill(r, A_BUTTON, ox, ry, text_w(f_small, name) + OPT_PAD * 2, BTN);
                tc = black;
                if (O_DESCS[id]) wrap_text(f_tiny, O_DESCS[id], 240 * S, 3, desc, sizeof(desc));
            }
            text_tl(r, f_small, name, ox + OPT_PAD, ry + 1 * S, tc);
            const char *v = opt_value(id);
            if (v) text_tl(r, f_tiny, v, ox + mw - text_w(f_tiny, v) - OPT_PAD, ry + 3 * S, white);
        }
    }
    draw_position(r, sel, n);
    draw_scroll(r, oy, top, end, n);
    if (desc[0]) {
        int h = count_lines(desc) * 12 * S;
        blit_lines(r, f_tiny, desc, 12 * S, SCR - PAD - h, white);
    }
}

static void list_page(int *sel, int *top, int n, int dir) {
    if (n <= CH_VIS) return;
    if (dir < 0) {
        *sel -= CH_VIS; *top -= CH_VIS;
        if (*sel < 0) *sel = 0;
        if (*top < 0) *top = 0;
    } else {
        *sel += CH_VIS; *top += CH_VIS;
        if (*sel > n - 1) *sel = n - 1;
        if (*top > n - CH_VIS) *top = n - CH_VIS;
    }
}

static void draw_position(SDL_Renderer *r, int sel, int n) {
    if (n <= CH_VIS) return;
    SDL_Color white = { 255, 255, 255, 255 };
    char b[32]; snprintf(b, sizeof(b), "%d/%d", sel + 1, n);
    text_tl(r, f_tiny, b, PAD + BTN_PAD, PAD + (PILL - text_size_h(f_tiny)) / 2, white);
}

static void list_move(int *sel, int *top, int n, int dir) {
    if (dir < 0) {
        (*sel)--;
        if (*sel < 0) { *sel = n - 1; *top = MAXV(0, n - CH_VIS); }
        else if (*sel < *top) (*top)--;
    } else {
        (*sel)++;
        if (*sel >= n) { *sel = 0; *top = 0; }
        else if (*sel >= *top + CH_VIS) (*top)++;
    }
}

#define MO_COPY(r, t, s, d) cp(r, t, s, d)
#define MO_POWER(r) handle_power(r)
#define MO_CLEAR_CHORD() (combo_pending = 0)
#define MO_TAKE_CHORD() (combo_pending ? (combo_pending = 0, 1) : 0)
#include "mu_overlay.h"
#include "guide_nds.h"
static void duck_fmt_set(SDL_AudioFormat f) { duck_fmt = f; }

static void menu_loop(SDL_Renderer *r) {
    Uint8 or_, og, ob, oa; SDL_BlendMode ob_mode;
    SDL_GetRenderDrawColor(r, &or_, &og, &ob, &oa);
    SDL_GetRenderDrawBlendMode(r, &ob_mode);
    ttf_init();
    sheet_load(r);
    read_battery();
    logf_("menu abierto");
    thumb_load(r);
    SDL_PauseAudio(1);
    poll_input();
    nav_new = 0;
    MO_CLEAR_CHORD();
    hud_reset();
    hud_kind = 0;
    int r3_hold = 0;
    r3_used = 0;

    int screen = 0, sel = menu_next_sel, running = 1, ch_top = 0, op_top = 0, page = 0, quit_cover = 0;
    int msg_kind = 0, msg_back = 0;
    char msg_text[400] = "";
    g_in_menu = 1;
    ch_guard_remove();
    menu_next_sel = 0;
    restart_kind = 0;
    fresh_msg = 0;
    g_adv = 0;
    int slot_at_open = g_slot;
    int force = 0, conf = 0;
    uint32_t idle_at = SDL_GetTicks();
    uint32_t prev_held = held;

    while (running) {
        if (handle_power(r) == 2) break;
        uint32_t k = poll_input();
        Mo_navTake();
        if (MO_TAKE_CHORD()) {
            Mo_run(r);
            if (want_action) break;
            idle_at = SDL_GetTicks();
            prev_held = held;
            continue;
        }
        if (k || held != prev_held) idle_at = SDL_GetTicks();
        prev_held = held;
        if (hud_kind && SDL_GetTicks() < hud_until) idle_at = SDL_GetTicks();
        if (SDL_GetTicks() - idle_at >= 30000 && !ac_online()) {
            sleep_loop(r);
            if (want_action) break;
            idle_at = SDL_GetTicks();
            prev_held = held;
            continue;
        }
        if (k & K_R3) { r3_hold = 1; r3_used = 0; }
        hud_update(r3_hold);
        if (r3_hold && !(held & K_R3)) {
            r3_hold = 0;
            if (!r3_used) break;
            r3_used = 0;
        }
        int leave = 0;

        if (screen == 0) {
            const int count = 5;
            if (k & K_UP) sel = (sel + count - 1) % count;
            if (k & K_DOWN) sel = (sel + 1) % count;
            if (k & K_B) break;
            if ((sel == 1 || sel == 2) && (k & (K_LEFT | K_RIGHT))) {
                int d = (k & K_LEFT) ? -1 : 1;
                g_slot = ((g_slot - 1 + USER_SLOTS + d) % USER_SLOTS) + 1;
                thumb_load(r);
            }
            if (k & K_A) {
                if (sel == 0) break;
                if (sel == 1) { want_action = QA_SAVE; want_slot = g_slot; break; }
                if (sel == 2) { if (thumb_state != 0) { want_action = QA_LOAD; want_slot = g_slot; break; } }
                if (sel == 3) { screen = 1; page = 0; sel = 0; op_top = 0; }
                else if (sel == 4) { want_action = QA_QUIT; want_slot = AUTO_SLOT; quit_cover = 1; }   /* sale despues de cubrir la imagen */
            }
        } else if (screen == 3) {
            if (k & (K_A | K_B)) {
                screen = msg_back;
                if (msg_back == 0) sel = 3;
                else if (msg_back == 1) { int ids2[O_COUNT]; page = 0; sel = row_of(ids2, build_page(0, ids2), O_CHEATS); op_top = 0; }
                else if (msg_back == 5) screen = 1;
                else if (msg_back == 8) { int ids2[O_COUNT]; screen = 1; page = 0; sel = row_of(ids2, build_page(0, ids2), O_GUIDE); op_top = 0; }
                else if (msg_back == 6 || msg_back == 7) { force = (msg_back == 7); leave = 1; logf_("opciones restauradas"); }
            }
        } else if (screen == 4) {
            if (k & K_B) screen = 1;
            else if (k & K_A) {
                if (conf == 0) {
                    restore_defaults();
                    snprintf(msg_text, sizeof(msg_text), "All options restored\nto default.");
                    msg_kind = 1; msg_back = 6; screen = 3;
                } else if (factory_reset()) {
                    snprintf(msg_text, sizeof(msg_text), "Factory reset complete.\nAll options restored.");
                    msg_kind = 1; msg_back = 7; screen = 3;
                } else {
                    snprintf(msg_text, sizeof(msg_text), "drastic.cfg.bak not found.");
                    msg_kind = 1; msg_back = 5; screen = 3;
                }
            }
        } else if (screen == 2) {
            if (k & K_B) {
                if (ch_changed()) {
                    if (ch_hot_apply()) {
                        logf_("trampas: cambios aplicados en caliente");
                        int ids2[O_COUNT]; screen = 1; page = 0; sel = row_of(ids2, build_page(0, ids2), O_CHEATS); op_top = 0;
                    } else {
                        snprintf(msg_text, sizeof(msg_text), "Could not apply cheats\nin this DraStic build.");
                        msg_kind = 1; msg_back = 2; screen = 3;
                        logf_("trampas: hot apply no disponible; cambios pendientes");
                    }
                }
                if (screen == 2) {
                    int ids2[O_COUNT]; screen = 1; page = 0; sel = row_of(ids2, build_page(0, ids2), O_CHEATS); op_top = 0;
                }
            } else {
                if (k & K_UP) { list_move(&sel, &ch_top, ch_vn, -1); ch_fix_sel(&sel, &ch_top, -1); }
                else if (k & K_DOWN) { list_move(&sel, &ch_top, ch_vn, 1); ch_fix_sel(&sel, &ch_top, 1); }
                else if (k & K_L1) { list_page(&sel, &ch_top, ch_vn, -1); ch_fix_sel(&sel, &ch_top, 1); }
                else if (k & K_R1) { list_page(&sel, &ch_top, ch_vn, 1); ch_fix_sel(&sel, &ch_top, -1); }
                else if (k & (K_LEFT | K_RIGHT)) {
                    ch_toggle(ch_vis[sel]);
                } else if (k & K_A) {
                    wrap_text(f_medium, chl[ch_vis[sel]].name, 240 * S, 7, msg_text, sizeof(msg_text));
                    msg_kind = 0; msg_back = 2; screen = 3;
                }
            }
        } else {
            int ids[O_COUNT]; int n = build_page(page, ids);
            if (sel >= n) sel = n - 1;
            if (op_top > MAXV(0, n - CH_VIS)) op_top = MAXV(0, n - CH_VIS);
            int id = ids[sel];
            if (k & K_B) {
                if (page) {
                    if (page == 3 && fw_dirty()) {
                        commit_all();
                        restart_kind = 2; fresh_msg = 1;
                        logf_("firmware: cambios, Reset Game");
                        break;
                    }
                    if (page == 4 || page == 5) {
                        int up2 = page == 4 ? O_GLOBAL : O_PERGAME;
                        page = 1; sel = row_of(ids, build_page(1, ids), up2); op_top = 0;
                    } else {
                        int up = page == 1 ? O_FRONTEND : (page == 2 ? O_EMULATOR : O_FIRMWARE);
                        page = 0; sel = row_of(ids, build_page(0, ids), up); op_top = 0;
                    }
                } else { screen = 0; sel = 3; }
            }
            else if ((k & K_START) && page == 0) g_adv = !g_adv;
            else if (k & K_UP) list_move(&sel, &op_top, n, -1);
            else if (k & K_DOWN) list_move(&sel, &op_top, n, 1);
            else if (k & K_L1) list_page(&sel, &op_top, n, -1);
            else if (k & K_R1) list_page(&sel, &op_top, n, 1);
            else {
                int dir = (k & K_LEFT) ? -1 : ((k & K_RIGHT) ? 1 : 0);
                int act = (k & K_A) ? 1 : 0;
                if (is_toggle(id) && dir) {
                    switch (id) {
                    case O_CPU: s_gl[3] = !s_gl[3]; frontend_global_changed(); break;
                    case O_LAYOUT: s_gl[0] = (s_gl[0] + NLAYOUTS + dir) % NLAYOUTS; frontend_global_changed(); break;
                    case O_FILTER: s_gl[1] = !s_gl[1]; frontend_global_changed(); break;
                    case O_EFFECT: s_gl[2] = !s_gl[2]; frontend_global_changed(); break;
                    case O_PCPU: pg_cycle(&g_pg[3], 2, dir); frontend_game_changed(); break;
                    case O_PLAYOUT: pg_cycle(&g_pg[0], NLAYOUTS, dir); frontend_game_changed(); break;
                    case O_PFILTER: pg_cycle(&g_pg[1], 2, dir); frontend_game_changed(); break;
                    case O_PEFFECT: pg_cycle(&g_pg[2], 2, dir); frontend_game_changed(); break;
                    case O_LANG: g_fw[0] = (g_fw[0] + 6 + dir) % 6; break;
                    case O_MONTH: g_fw[1] = (g_fw[1] + 12 + dir) % 12; fw_clamp(g_fw); break;
                    case O_DAY: { int mx = g_fw[1] == 1 ? 29 : 31; g_fw[2] = (g_fw[2] - 1 + mx + dir) % mx + 1; } break;
                    case O_SWAP: g_dr[0] = !g_dr[0]; break;
                    case O_FIX2D: g_dr[1] = !g_dr[1]; break;
                    case O_HIRES: g_dr[2] = !g_dr[2]; break;
                    case O_THREAD: g_dr[3] = !g_dr[3]; break;
                    }
                } else if (act) {
                    switch (id) {
                    case O_FRONTEND: page = 1; sel = 0; op_top = 0; break;
                    case O_GLOBAL: page = 4; sel = 0; op_top = 0; break;
                    case O_PERGAME: page = 5; sel = 0; op_top = 0; break;
                    case O_EMULATOR: page = 2; sel = 0; op_top = 0; break;
                    case O_FIRMWARE: page = 3; sel = 0; op_top = 0; break;
                    case O_CHEATS:
                        ch_load();
                        if (ch_state == 1) { ch_build_vis(); ch_fix_sel(&sel, &ch_top, 1); }
                        if (ch_state != 1 || ch_vn == 0) {
                            snprintf(msg_text, sizeof(msg_text), "No cheats found.");
                            msg_kind = 0; msg_back = 1; screen = 3;
                        } else {
                            screen = 2; ch_top = 0; sel = 0; ch_fix_sel(&sel, &ch_top, 1);
                            char warn[700]; ch_path(warn, sizeof(warn), "cheatwarn");
                            if (f_exists(warn)) {
                                unlink(warn);
                                snprintf(msg_text, sizeof(msg_text), "Cheats were disabled because the\ngame crashed. Suspects are\nmarked with <!>");
                                msg_kind = 1; msg_back = 2; screen = 3;
                            }
                        }
                        break;
                    case O_GUIDE: {
                        int gr = Gd_flow(r, msg_text, sizeof(msg_text));
                        idle_at = SDL_GetTicks(); prev_held = held;
                        if (gr == 1) { msg_kind = 0; msg_back = 8; screen = 3; }
                        else if (gr == 2 || want_action) leave = 1;
                        break;
                    }
                    case O_RESET: restart_kind = 2; leave = 1; break;
                    case O_DMENU: want_action = QA_DMENU; leave = 1; break;
                    case O_RESTORE:
                        conf = 0;
                        snprintf(msg_text, sizeof(msg_text), "Restore all options to\ntheir default values?");
                        msg_kind = 2; screen = 4;
                        break;
                    case O_FACTORY:
                        conf = 1;
                        snprintf(msg_text, sizeof(msg_text), "Factory reset? All options and\nthe drastic.cfg file will be\nrestored to default.");
                        msg_kind = 2; screen = 4;
                        break;
                    default:
                        if (O_FULL[id]) {
                            wrap_text(f_medium, O_FULL[id], 240 * S, 7, msg_text, sizeof(msg_text));
                            msg_kind = 0; msg_back = 5; screen = 3;
                        }
                        break;
                    }
                }
            }
        }
        if (leave) break;

        if (screen == 0) draw_main(r, sel);
        else if (screen == 2) draw_cheats(r, sel, ch_top);
        else if (screen == 3) draw_message(r, msg_text, msg_kind);
        else if (screen == 4) draw_message(r, msg_text, 2);
        else {
            draw_options(r, page, sel, op_top);
        }

        if (screen == 0) Mo_bar(r);
        if (quit_cover) { tr_cover(r); setpriority(PRIO_PROCESS, 0, 19); break; }   /* el guardado no debe quitarle CPU/disco al reproductor */
        Mo_shot(r);
        tr_overlay(r);
        real_present(r);
        SDL_Delay(16);
    }

    commit_all();
    if (restart_kind != 2 && !want_action && (fw_dirty() || force)) { restart_kind = 2; fresh_msg = 1; }
    if (restart_kind == 2) {
        ch_guard_remove();
        dr_flush();
        cpu_boost();
        ch_request_restart("fresh");
        q_action = QA_DONE;
        g_mute = 1;
        logf_("restart game");
        kill(getpid(), SIGTERM);
    } else if (!want_action && dr_dirty()) {
        if (dr_hot_apply()) {
            logf_("opciones de Drastic aplicadas en caliente");
        } else {
            logf_("opciones de Drastic guardadas; no se pudieron aplicar en caliente");
        }
    }
    g_in_menu = 0;
    if (want_action != QA_QUIT && want_action != QA_POWEROFF_MSG && want_action != QA_POWEROFF_SILENT && restart_kind != 2) ch_guard_arm();
    if (!(want_action == QA_POWEROFF_MSG || want_action == QA_POWEROFF_SILENT)) draw_game(r);
    SDL_SetRenderDrawColor(r, or_, og, ob, oa);
    SDL_SetRenderDrawBlendMode(r, ob_mode);
    if (g_slot != slot_at_open) settings_save();

    if (thumb_tex && want_action != QA_SAVE) { SDL_DestroyTexture(thumb_tex); thumb_tex = NULL; }
    if (want_action == QA_SAVE || want_action == QA_LOAD || want_action == QA_QUIT ||
        want_action == QA_POWEROFF_MSG || want_action == QA_POWEROFF_SILENT || restart_kind == 2) g_mute = 1;
    else if (!unmute_at) g_mute = 0;
    release_wait();
    SDL_PauseAudio(0);
    logf_("menu cerrado");
}

static void draw_exit_screen(SDL_Renderer *r) {
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
    SDL_SetRenderDrawColor(r, 0, 0, 0, 255);
    SDL_RenderClear(r);
    if (restart_kind == 2 && !fresh_msg) return;
    ttf_init();
    SDL_Color white = { 255, 255, 255, 255 };
    const char *m = "Exiting Drastic...";
    if (restart_kind == 2) m = "Applying options...";
    blit_lines(r, f_large, m, 24 * S, (SCR - 24 * S) / 2, white);
}

static void draw_toast(SDL_Renderer *r) {
    ttf_init();
    sheet_load(r);
    SDL_Color black = { 0, 0, 0, 255 };
    int tw, th;
    text_size(f_small, toast_txt, &tw, &th);
    int w = tw + 2 * BTN_PAD;
    int x = (SCR - w) / 2;
    pill(r, A_WHITE_PILL, x, PAD, w, PILL);
    text_tl(r, f_small, toast_txt, x + BTN_PAD, PAD + (PILL - th) / 2, black);
}

static void draw_overlays(SDL_Renderer *r) {
    if (q_action == QA_QUIT) { draw_exit_screen(r); return; }
    if (q_action == QA_SAVE || (reopen_menu && !q_action)) { draw_main(r, 1); return; }
    if (q_action == QA_POWEROFF_MSG || q_action == QA_POWEROFF_SILENT || q_action == QA_DONE) {
        SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
        SDL_SetRenderDrawColor(r, 0, 0, 0, 255);
        SDL_RenderClear(r);
        if (q_action == QA_POWEROFF_MSG) {
            ttf_init();
            SDL_Color white = { 255, 255, 255, 255 };
            blit_lines(r, f_large, "Quicksave created,\npowering off", 24 * S, (SCR - 2 * 24 * S) / 2, white);
        }
        return;
    }
    if (toast_active) {
        if (q_action == QA_NONE && SDL_GetTicks() > toast_until) {
            toast_active = 0;
        } else draw_toast(r);
    }
}

/* volume (and brightness) bar over the game, as in the menus: called every frame while the game runs */
static void hud_game(SDL_Renderer *r) {
    if (!hud_kind || SDL_GetTicks() >= hud_until) return;
    Uint8 cr, cg, cb, ca; SDL_BlendMode bm;
    SDL_GetRenderDrawColor(r, &cr, &cg, &cb, &ca);
    SDL_GetRenderDrawBlendMode(r, &bm);
    ttf_init();
    sheet_load(r);
    setting_hud(r);
    SDL_SetRenderDrawColor(r, cr, cg, cb, ca);
    SDL_SetRenderDrawBlendMode(r, bm);
}

static int ch_boot_done = 0, ch_boot_msg_done = 0, g_boot_loaded = 0, prev_menu_mode = 0;
static uint32_t ch_boot_msg_t = 0;
static uint32_t auto_t0 = 0;
static int auto_done = 0;

void SDL_RenderPresent(SDL_Renderer *r) {
    init_real();
    if (unmute_at && SDL_GetTicks() >= unmute_at) { unmute_at = 0; g_mute = 0; auto_mute = 0; }
    if (q_action) {
        if (q_action != QA_DONE) action_tick();
    } else if (mode != M_NONE) {
        poll_input();
        { static uint32_t pheld = 0;   /* L3/R3 (menu) y volumen suenan tambien jugando */
          if (((held & (K_L3 | K_R3)) & ~pheld) || vol_click) Mo_click();
          vol_click = 0; pheld = held; }
        hud_update((held & K_R3) != 0);   /* volume keys with R3 held change the brightness; the bar is drawn at the end */
        if (r3_released) {
            r3_released = 0;
            if (!r3_used) req_menu = 1;
            r3_used = 0;
        }
        tr_frame_ok = 1;
        int pa = handle_power(r);
        tr_frame_ok = 0;
        if (pa == 1) draw_game(r);
        if (reopen_menu && !want_action) {
            reopen_menu = 0;
            menu_loop(r);
        } else if (!want_action) {
            if (mode == M_MENU) {
                req_menu = 0; req_layout = 0;
            } else if (req_menu) {
                req_menu = 0; req_layout = 0;
                auto_done = 1;
                if (auto_mute && !unmute_at) { g_mute = 0; auto_mute = 0; }
                if (!rom_name[0]) game_name_load();
                menu_loop(r);
            } else if (req_layout) {
                req_layout = 0;
                if (mode == M_DUAL) {
                    g_pg[0] = (g_layout + 1) % NLAYOUTS;
                    frontend_game_changed();
                    char t[80]; snprintf(t, sizeof(t), "Layout: %s", LAYOUTS[g_layout].name);
                    set_toast(t, 1200);
                }
            }
        }

        if (prev_menu_mode && mode != M_MENU) { ch_resync(); dr_read_cfg(); }
        prev_menu_mode = (mode == M_MENU);
        if (!ch_boot_done && !want_action && (mode == M_DUAL || mode == M_SINGLE)) {
            ch_boot_done = 1;
            if (!rom_name[0]) game_name_load();
            if (ch_boot()) {
                ch_write_pending();
                ch_request_restart("");
                auto_done = 1;
                kill(getpid(), SIGTERM);
            }
        }
        if (ch_boot_done && !g_in_menu && !q_action && (mode == M_DUAL || mode == M_SINGLE)) ch_tick();

        if (!auto_done && !want_action && (mode == M_DUAL || mode == M_SINGLE)) {
            uint32_t now = SDL_GetTicks();
            if (!auto_t0) { auto_t0 = now; if (!auto_t0) auto_t0 = 1; }
            if (now - auto_t0 >= (uint32_t)g_autoload_ms) {
                auto_done = 1;
                int as = -1;
                if (!rom_name[0]) game_name_load();
                as = startup_slot();
                if (as >= 0) { want_action = QA_LOAD; want_slot = as; q_silent = 1; g_boot_loaded = 1; logf_("autoload"); }
                else if (auto_mute) { g_mute = 0; auto_mute = 0; }
            }
        }

        if (ch_boot_done && !ch_boot_msg_done && auto_done && !q_action && !want_action && !unmute_at && !g_in_menu) {
            uint32_t now3 = SDL_GetTicks();
            if (!ch_boot_msg_t) { ch_boot_msg_t = now3 + 400; if (!ch_boot_msg_t) ch_boot_msg_t = 1; }
            if (now3 >= ch_boot_msg_t) {
                ch_boot_msg_done = 1;
                char t[140] = "";

                const char *pre = getenv("NDS_FRESH") ? "Game reset" : ((g_boot_loaded && !getenv("NDS_RESTARTED")) ? "State loaded" : "");
                if (pre[0] && ch_boot_msg[0]) snprintf(t, sizeof(t), "%s \xE2\x80\xA2 %s", pre, ch_boot_msg);
                else if (pre[0]) snprintf(t, sizeof(t), "%s", pre);
                else snprintf(t, sizeof(t), "%s", ch_boot_msg);
                if (t[0]) set_toast(t, 3000);
            }
        }

        if (auto_mute && auto_t0 && !q_action && !want_action && !unmute_at && SDL_GetTicks() - auto_t0 > 6000) { g_mute = 0; auto_mute = 0; }
        if (want_action) {
            int a = want_action;
            want_action = 0;
            if (!rom_name[0]) game_name_load();
            start_action(a, want_slot);
        }
    }
    draw_overlays(r);
    if (!q_action) hud_game(r);
    if (shot_req) { Mo_shot(r); return; }
    { static int tr_started = 0;
      if (!tr_started && mode != M_NONE && !g_mute && !q_action && !want_action) { tr_started = 1; tr_begin(1); }   /* el juego aparece desde negro (tras la carga automatica) */
      else if (!tr_started && TR_enabled()) tr_black(r); }
    tr_overlay(r);
    real_present(r);
}
