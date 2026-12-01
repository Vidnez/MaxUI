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
#include <math.h>
#include <sys/ioctl.h>
#include <time.h>
#include <sys/stat.h>
#include <SDL2/SDL.h>
#include <stdarg.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netdb.h>
#include "mo_status.h"
#include "state.h"

/* Pico-8's clock: our own timers use the real SDL one, Pico-8 gets it shifted so a loaded state carries on from where it was saved */
static int32_t tick_offset = 0;
static uint32_t ov_ticks(void) {
    static uint32_t (*real)(void) = NULL;
    if (!real) real = (uint32_t (*)(void))dlsym(RTLD_NEXT, "SDL_GetTicks");
    return real ? real() : 0;
}
uint32_t SDL_GetTicks(void) { return ov_ticks() + (uint32_t)tick_offset; }
#define SDL_GetTicks ov_ticks

#define GAME 640
#define SCR  720
#define RES  "/storage/roms/.system/res/"
#define FONT_PATH RES "BPreplayBold-unhinted.otf"

/* ---- medidas de MinUI (dp * S). Mismos valores que platform.h/defines.h ---- */
#define S 2
#define PAD        (40 * S)   /* PADDING 40 de platform.h. Si el borde se ve distinto, cambia solo este numero */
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

struct ev { int64_t s, us; uint16_t type, code; int32_t value; };

static void logf_(const char *m);

/*
 * A cart that reaches for the outside is flagged, so launch.sh turns Wi-Fi on for it from now on (Smart WiFi).
 * When launch.sh can turn it on right now (/tmp/p8_jit_on), the call waits for it, so the cart does not
 * have to be marked beforehand. Seen once per run, on the first name lookup or connection.
 */
static void net_wanted(const char *how) {
    static int noted = 0;
    if (noted) return;
    noted = 1;
    FILE *f = fopen("/tmp/p8_wants_net", "w");
    if (f) fclose(f);
    char m[96];
    snprintf(m, sizeof(m), "net: the cart wants the network (%s)", how);
    logf_(m);
    if (access("/tmp/p8_jit_on", F_OK) != 0) return;
    char st[16] = "";
    FILE *o = fopen("/sys/class/net/wlan0/operstate", "r");
    if (o) { if (!fgets(st, sizeof(st), o)) st[0] = 0; fclose(o); }
    if (strncmp(st, "up", 2) == 0) { logf_("net: Wi-Fi is already up"); return; }
    int i;
    for (i = 0; i < 400 && access("/tmp/p8_wifi_ready", F_OK) != 0; i++) usleep(100000);
    if (access("/tmp/p8_wifi_ready", F_OK) == 0) {
        sleep(1);   /* address and DNS settle */
        snprintf(m, sizeof(m), "net: waited %d.%d s for Wi-Fi", i / 10, i % 10);
    } else snprintf(m, sizeof(m), "net: Wi-Fi did not come up in time");
    logf_(m);
}

int connect(int fd, const struct sockaddr *a, socklen_t l) {
    static int (*real)(int, const struct sockaddr *, socklen_t) = NULL;
    if (!real) real = (int (*)(int, const struct sockaddr *, socklen_t))dlsym(RTLD_NEXT, "connect");
    if (a && a->sa_family == AF_INET) {
        const struct sockaddr_in *s = (const struct sockaddr_in *)a;
        if ((ntohl(s->sin_addr.s_addr) >> 24) != 127 && s->sin_addr.s_addr != 0) net_wanted("connect");
    }
    return real ? real(fd, a, l) : -1;
}

/* a name that is not this machine's: the lookup comes before the connection, and with Wi-Fi off it may never reach it */
static int outside_name(const char *node) {
    if (!node || !node[0]) return 0;
    if (!strcmp(node, "localhost") || !strncmp(node, "127.", 4) || !strcmp(node, "::1") || !strcmp(node, "0.0.0.0")) return 0;
    return 1;
}
int getaddrinfo(const char *node, const char *service, const struct addrinfo *hints, struct addrinfo **res) {
    static int (*real)(const char *, const char *, const struct addrinfo *, struct addrinfo **) = NULL;
    if (!real) real = (int (*)(const char *, const char *, const struct addrinfo *, struct addrinfo **))dlsym(RTLD_NEXT, "getaddrinfo");
    if (outside_name(node)) net_wanted("getaddrinfo");
    return real ? real(node, service, hints, res) : EAI_FAIL;
}
struct hostent *gethostbyname(const char *name) {
    static struct hostent *(*real)(const char *) = NULL;
    if (!real) real = (struct hostent *(*)(const char *))dlsym(RTLD_NEXT, "gethostbyname");
    if (outside_name(name)) net_wanted("gethostbyname");
    return real ? real(name) : NULL;
}

static void (*real_present)(SDL_Renderer *) = NULL;


/* ---------- transiciones (cuadricula de cuadros negros, igual que en MaxUI): revelar al empezar y al despertar, cubrir antes de dormir y de salir ---------- */
#include "../common/transition.h"
#include "../common/battery_ring.h"
#include "../common/lowbat.h"
static int tr_p = -1, tr_reveal = 1;   /* -1: ninguna; 0..1000: avance */
static int tr_frame_ok = 0;            /* 1: el cuadro del juego ya esta compuesto en el renderer (se puede capturar) */
static void tr_begin(int reveal) { if (!TR_enabled()) return; tr_reveal = reveal; tr_p = 0; }
/* sobre cada cuadro presentado (por cuadro, no por reloj: si el juego se detiene un momento la animacion no se pierde) */
static void tr_overlay(SDL_Renderer *r) {
    if (tr_p < 0) return;
    int W = 0, H = 0;
    SDL_GetRendererOutputSize(r, &W, &H);
    if (W <= 0 || H <= 0) return;
    TR_drawRendererS(r, W, H, tr_reveal, tr_p);
    if (tr_p < 1000) { tr_p += 1000 * 17 / TR_MS; if (tr_p > 1000) tr_p = 1000; }
    else if (tr_reveal) tr_p = -1;
}
/* imagen a negro, bloqueando: captura el cuadro ya compuesto, lo repite y lo cubre con la cuadricula */
static volatile int quit_black = 0;     /* despues del cover de Quit: todo cuadro que llegue hasta que el proceso muera sale negro (nunca el juego) */
static void tr_black_frame(SDL_Renderer *r) {
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
    SDL_SetRenderDrawColor(r, 0, 0, 0, 255);
    SDL_RenderClear(r);
}
static void tr_cover(SDL_Renderer *r) {
    if (!TR_enabled() || !real_present) return;
    int W = 0, H = 0;
    SDL_GetRendererOutputSize(r, &W, &H);
    if (W <= 0 || H <= 0) return;
    SDL_Surface *s = SDL_CreateRGBSurfaceWithFormat(0, W, H, 32, SDL_PIXELFORMAT_ARGB8888);
    if (!s) return;
    if (SDL_RenderReadPixels(r, NULL, SDL_PIXELFORMAT_ARGB8888, s->pixels, s->pitch) != 0) { SDL_FreeSurface(s); return; }
    SDL_Texture *t = SDL_CreateTextureFromSurface(r, s);
    SDL_FreeSurface(s);
    if (!t) return;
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
}
static int (*real_copy)(SDL_Renderer *, SDL_Texture *, const SDL_Rect *, const SDL_Rect *) = NULL;

static int in_overlay = 0, inited = 0;
static int g_scale = 0;   /* 0 native, 1 fullscreen */
static int g_effect = 0;  /* 0 none, 1 grid */
static int g_mouse_on = 0;    /* emulacion de mouse: siempre arranca apagada y no se guarda */
static int g_mouse_src = 0;   /* 0 = stick izquierdo, 1 = stick derecho */
static int g_mouse_sens = 5;  /* 1..10 */
static int g_mouse_left = 1;  /* boton del click izquierdo: 0 = L1, 1 = R1 (el otro es el click derecho) */
static int g_slot = 1;        /* save state slot 1..8 selected in the menu */
static char settings_path[512] = "settings.txt";

static SDL_Texture *last_tex = NULL;
static SDL_Rect last_src; static int last_has_src = 0;

static void logf_(const char *m) {
    FILE *f = fopen("/tmp/overlay.log", "a");
    if (f) { fprintf(f, "%s\n", m); fclose(f); }
}

/* state.c logs through here */
void gfx_log(const char *format, ...) {
    char buf[300];
    va_list ap;
    va_start(ap, format);
    vsnprintf(buf, sizeof(buf), format, ap);
    va_end(ap);
    size_t l = strlen(buf);
    while (l && (buf[l - 1] == '\n' || buf[l - 1] == '\r')) buf[--l] = 0;
    logf_(buf);
}

/* ---------- ajustes ---------- */
static void settings_load(void) {
    char exe[400]; ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n > 0) {
        exe[n] = 0;
        char *sl = strrchr(exe, '/');
        if (sl) { *sl = 0; snprintf(settings_path, sizeof(settings_path), "%s/settings.txt", exe); }
    }
    FILE *f = fopen(settings_path, "r");
    if (!f) return;
    char line[64]; int v;
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "scale=%d", &v) == 1) g_scale = v ? 1 : 0;
        if (sscanf(line, "effect=%d", &v) == 1) g_effect = v ? 1 : 0;
        if (sscanf(line, "mouse_src=%d", &v) == 1) g_mouse_src = v ? 1 : 0;
        if (sscanf(line, "mouse_sens=%d", &v) == 1) g_mouse_sens = v < 1 ? 1 : (v > 10 ? 10 : v);
        if (sscanf(line, "mouse_left=%d", &v) == 1) g_mouse_left = v ? 1 : 0;
        if (sscanf(line, "slot=%d", &v) == 1 && v >= 1 && v <= 8) g_slot = v;
    }
    fclose(f);
}
static void settings_save(void) {
    FILE *f = fopen(settings_path, "w");
    if (!f) { logf_("no pude guardar settings"); return; }
    fprintf(f, "scale=%d\neffect=%d\nmouse_src=%d\nmouse_sens=%d\nmouse_left=%d\nslot=%d\n", g_scale, g_effect, g_mouse_src, g_mouse_sens, g_mouse_left, g_slot);
    fclose(f);
}

static void init_real(void) {
    if (inited) return;
    inited = 1;
    real_present = dlsym(RTLD_NEXT, "SDL_RenderPresent");
    real_copy = dlsym(RTLD_NEXT, "SDL_RenderCopy");
    settings_load();
    {
        FILE *pf = fopen("/tmp/p8_overlay", "w");
        if (pf) { fprintf(pf, "%d", (int)getpid()); fclose(pf); }
    }
}

/* ---------- entrada (joypad evdev) ---------- */
static int joy_fd = -2;
static uint32_t held = 0;   /* A/B/L3/R3 actualmente presionados */
static void Mo_click(void);
static volatile int vol_click = 0;   /* VOL+/VOL- dentro del juego: suena el clic (los menus lo hacen por nav_new) */
static volatile int duck_mute = 0;   /* 1: el audio del juego sale en silencio (se pide al pulsar L3/R3, antes de que el menu aparezca) */
static uint32_t nav_new = 0;   /* pulsaciones nuevas (sin repeticion) para el sonido de navegacion */
static int shot_req = 0;       /* R1 + R2: captura de pantalla (si esta activada en MaxUI Options) */

/* ejes y botones extra para el mouse virtual */
struct absinfo_ { int32_t value, minimum, maximum, fuzz, flat, resolution; };
#define EVIOCGABS_(abs) _IOR('E', 0x40 + (abs), struct absinfo_)
static int ax_val[6], ax_min[6], ax_max[6], ax_ok[6];
static int b_l1 = 0, b_r1 = 0, b_l2 = 0, b_r2 = 0, a_l2 = 0, a_r2 = 0;
static int combo_prev = 0, combo_pending = 0;
static int right_xy[2] = { 3, 4 };   /* ejes del stick derecho (se cambia a 2,5 si el pad no tiene 3 y 4) */

static void abs_init(int fd) {
    for (int i = 0; i < 6; i++) {
        struct absinfo_ ai;
        memset(&ai, 0, sizeof(ai));
        if (ioctl(fd, EVIOCGABS_(i), &ai) == 0 && ai.maximum > ai.minimum) {
            ax_ok[i] = 1; ax_min[i] = ai.minimum; ax_max[i] = ai.maximum; ax_val[i] = ai.value;
        }
    }
    if (!(ax_ok[3] && ax_ok[4]) && ax_ok[2] && ax_ok[5]) { right_xy[0] = 2; right_xy[1] = 5; }
    char m[160];
    snprintf(m, sizeof(m), "ejes: X%d Y%d Z%d RX%d RY%d RZ%d  derecho=%d,%d", ax_ok[0], ax_ok[1], ax_ok[2], ax_ok[3], ax_ok[4], ax_ok[5], right_xy[0], right_xy[1]);
    logf_(m);
}

static void combo_update(void) {
    int both = (b_l2 || a_l2) && (b_r2 || a_r2);
    if (both && !combo_prev) combo_pending = 1;
    combo_prev = both;
}

static void abs_event(int code, int v) {
    if (code < 0 || code > 5) return;
    ax_val[code] = v;
    if (ax_ok[code] && right_xy[0] == 3 && (code == 2 || code == 5)) {
        int on = v > ax_min[code] + (ax_max[code] - ax_min[code]) * 6 / 10;
        if (code == 2) a_l2 = on; else a_r2 = on;
        combo_update();
    }
}

static void key_extra(int c, int v) {
    if (c == 310) b_l1 = v != 0;
    else if (c == 311) b_r1 = v != 0;
    else if (c == 312) { b_l2 = v != 0; combo_update(); }
    else if (c == 313) { b_r2 = v != 0; combo_update(); }
}

/* stick 0 = izquierdo, 1 = derecho; valores -1..1 (y positivo = abajo) */
static void stick_read(int which, float *vx, float *vy) {
    int cx = which ? right_xy[0] : 0, cy = which ? right_xy[1] : 1;
    *vx = *vy = 0;
    if (!ax_ok[cx] || !ax_ok[cy]) return;
    float hx = (ax_max[cx] - ax_min[cx]) / 2.0f, hy = (ax_max[cy] - ax_min[cy]) / 2.0f;
    float mx = (ax_max[cx] + ax_min[cx]) / 2.0f, my = (ax_max[cy] + ax_min[cy]) / 2.0f;
    float x = (ax_val[cx] - mx) / hx, y = (ax_val[cy] - my) / hy;
    if (x > 1) x = 1; if (x < -1) x = -1; if (y > 1) y = 1; if (y < -1) y = -1;
    *vx = x; *vy = y;
}

static void joy_open(void) {
    char path[64] = "/dev/input/event3";
    FILE *f = fopen("/proc/bus/input/devices", "r");
    if (f) {
        char line[256]; int is_joy = 0;
        while (fgets(line, sizeof(line), f)) {
            if (!strncmp(line, "N: Name=", 8)) is_joy = (strcasestr(line, "joypad") != NULL);
            else if (!strncmp(line, "H: Handlers=", 12) && is_joy) {
                char *e = strstr(line, "event");
                if (e) { snprintf(path, sizeof(path), "/dev/input/event%d", atoi(e + 5)); break; }
            }
        }
        fclose(f);
    }
    joy_fd = open(path, O_RDONLY | O_NONBLOCK);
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
            key_extra(c, v);
            if (v == 1 && (c == 311 || c == 313) && b_r1 && b_r2 && access("/storage/roms/.userdata/shared/screenshots_on", F_OK) == 0) shot_req = 1;
            {
                uint32_t bit = (c == 317) ? K_L3 : (c == 318) ? K_R3 : (c == 305) ? K_A : (c == 304) ? K_B : 0;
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

/* ---------- POWER / sleep ---------- */
static int pwr_fd = -2;
static uint32_t pwr_down_at = 0;
static int powering_off = 0;   /* 1 = con mensaje, 2 = sin mensaje (timeout en sleep) */
static void power_off(SDL_Renderer *r, int show_msg);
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

/* ---------- volumen / brillo: valores de MinUI (libmsettings) y teclas de volumen (evdev) ---------- */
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

/* 1 si se pulso VOL+ o VOL- desde la ultima llamada */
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

static int hud_kind = 0;               /* 0 = nada, 1 = brillo, 2 = volumen */
static uint32_t hud_until = 0;
static int last_vol = -1, last_bri = -1;
static int r3_used = 0;                /* R3 se uso como modificador de brillo/volumen */

static void hud_reset(void) {
    ms_init();
    last_vol = ms_getvol ? ms_getvol() : -1;
    last_bri = ms_getbri ? ms_getbri() : -1;
    vol_key_poll();
}

/* mira teclas y valores; r3down = R3 esta pulsado ahora mismo */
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

static void sleep_loop(SDL_Renderer *r, int resume_audio) {
    Uint8 cr, cg, cb, ca; SDL_BlendMode bm;
    SDL_GetRenderDrawColor(r, &cr, &cg, &cb, &ca);
    SDL_GetRenderDrawBlendMode(r, &bm);
    logf_("sleep");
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
        if (a || pwr_down_at) { pwr_down_at = 0; break; }   /* despertar (ignora el soltar) */
        if (SDL_GetTicks() - sleep_start >= 120000) {       /* 2 minutos */
            if (ac_online()) sleep_start += 60000;          /* cargando: revisar en un minuto */
            else { power_off(r, 0); return; }
        }
    }
    bl_set(old);
    SDL_FlushEvents(SDL_FIRSTEVENT, SDL_LASTEVENT);
    if (resume_audio) SDL_PauseAudio(0);
    SDL_SetRenderDrawColor(r, cr, cg, cb, ca);
    SDL_SetRenderDrawBlendMode(r, bm);
    logf_("wake");
}

/* ---------- SDL_ttf (dlopen) ---------- */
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
        char exe[400]; ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
        if (n > 0) {
            exe[n] = 0; char *sl = strrchr(exe, '/'); if (sl) *sl = 0;
            char p[480]; snprintf(p, sizeof(p), "%s/libSDL2_ttf-2.0.so.0", exe);
            h = dlopen(p, RTLD_NOW);
        }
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

static void text_size(void *f, const char *s, int *w, int *h) {
    int tw = (int)strlen(s) * 8, th = 20;
    if (f && p_size) p_size(f, s, &tw, &th);
    if (w) *w = tw;
    if (h) *h = th;
}
static int text_w(void *f, const char *s) { int w; text_size(f, s, &w, NULL); return w; }

/* texto con la esquina superior izquierda en (x,y), como SDL_BlitSurface en minarch */
static void text_tl(SDL_Renderer *r, void *f, const char *s, int x, int y, SDL_Color c) {
    if (!f || !p_render || !s[0]) return;
    SDL_Surface *surf = p_render(f, s, c);
    if (!surf) return;
    SDL_Texture *t = SDL_CreateTextureFromSurface(r, surf);
    if (t) {
        SDL_Rect d = { x, y, surf->w, surf->h };
        real_copy(r, t, NULL, &d);
        SDL_DestroyTexture(t);
    }
    SDL_FreeSurface(surf);
}

/* ---------- assets@2x.png (pildoras, botones, bateria) ---------- */
enum { A_WHITE_PILL, A_BLACK_PILL, A_GRAY_PILL, A_OPTION, A_BUTTON, A_STATE_BG, A_PAGE, A_DOT, A_BAR, A_BAR_BG, A_COUNT };
static SDL_Rect arect[A_COUNT] = {
    { 1*S,  1*S, 30*S, 30*S }, { 33*S,  1*S, 30*S, 30*S }, { 65*S, 1*S, 30*S, 30*S },
    { 97*S, 1*S, 20*S, 20*S }, {  1*S, 33*S, 20*S, 20*S },
    { 23*S, 54*S,  8*S,  8*S }, { 39*S, 54*S,  6*S,  6*S }, { 33*S, 54*S, 2*S, 2*S },
    { 33*S, 58*S,  4*S,  4*S }, { 85*S, 56*S,  4*S,  4*S }
};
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
    real_copy(r, sheet, src, &d);
}

/* equivalente a GFX_blitPill */
static void pill(SDL_Renderer *r, int a, int x, int y, int w, int h) {
    if (!sheet) return;
    SDL_Rect s = arect[a];
    int rad = h / 2;
    if (w < h) w = h;
    int mid = w - h;
    SDL_Rect sl = { s.x, s.y, rad, h }, dl = { x, y, rad, h };
    real_copy(r, sheet, &sl, &dl);
    x += rad;
    if (mid > 0) {
        SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
        SDL_SetRenderDrawColor(r, acol[a][0], acol[a][1], acol[a][2], 255);
        SDL_Rect f = { x, y, mid, h };
        SDL_RenderFillRect(r, &f);
        x += mid;
    }
    SDL_Rect sr = { s.x + rad, s.y, rad, h }, dr = { x, y, rad, h };
    real_copy(r, sheet, &sr, &dr);
}

/* caja redondeada de assets (como GFX_blitRect) */
static void box_rect(SDL_Renderer *r, int a, int x, int y, int w, int h) {
    if (!sheet) return;
    SDL_Rect s0 = arect[a];
    int d = s0.w, rad = d / 2;
    SDL_Rect c;
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
    SDL_SetRenderDrawColor(r, acol[a][0], acol[a][1], acol[a][2], 255);
    SDL_Rect f1 = { x + rad, y, w - d, rad };           SDL_RenderFillRect(r, &f1);
    SDL_Rect f2 = { x, y + rad, w, h - d };             SDL_RenderFillRect(r, &f2);
    SDL_Rect f3 = { x + rad, y + h - rad, w - d, rad }; SDL_RenderFillRect(r, &f3);
    c = (SDL_Rect){ s0.x,       s0.y,       rad, rad }; SDL_Rect d1 = { x,           y,           rad, rad }; real_copy(r, sheet, &c, &d1);
    c = (SDL_Rect){ s0.x + rad, s0.y,       rad, rad }; SDL_Rect d2 = { x + w - rad, y,           rad, rad }; real_copy(r, sheet, &c, &d2);
    c = (SDL_Rect){ s0.x,       s0.y + rad, rad, rad }; SDL_Rect d3 = { x,           y + h - rad, rad, rad }; real_copy(r, sheet, &c, &d3);
    c = (SDL_Rect){ s0.x + rad, s0.y + rad, rad, rad }; SDL_Rect d4 = { x + w - rad, y + h - rad, rad, rad }; real_copy(r, sheet, &c, &d4);
}

/* ---------- bateria ---------- */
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
    if (br_tex) { SDL_Rect d = { ox + (PILL - D) / 2, oy + (PILL - D) / 2, D, D }; real_copy(r, br_tex, NULL, &d); }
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

/* equivalente a GFX_blitBattery dentro de una pildora en (ox,oy) */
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

/* equivalente a GFX_blitHardwareGroup con show_setting (icono + barra), en modo menu */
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

/* volume (and brightness) bar over the game, as in the menus: called every frame while the game runs */
static void hud_game(SDL_Renderer *r) {
    if (!hud_kind || SDL_GetTicks() >= hud_until) return;
    Uint8 cr, cg, cb, ca; SDL_BlendMode bm;
    SDL_GetRenderDrawColor(r, &cr, &cg, &cb, &ca);   /* pill() changes the draw colour, which Pico-8 uses to clear the border */
    SDL_GetRenderDrawBlendMode(r, &bm);
    ttf_init();
    sheet_load(r);
    setting_hud(r);
    SDL_SetRenderDrawColor(r, cr, cg, cb, ca);
    SDL_SetRenderDrawBlendMode(r, bm);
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

/* ---------- botones inferiores (GFX_blitButtonGroup) ---------- */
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

/* ---------- nombre del juego ---------- */
static char game_name[256] = "PICO-8";
static char cart_file[256];   /* file name of the cart (with extension), empty in Splore */

static void game_name_load(void) {
    FILE *f = fopen("/proc/self/cmdline", "r");
    if (!f) return;
    char buf[2048]; size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = 0;
    char *prev = NULL;
    for (char *p = buf; p < buf + n; p += strlen(p) + 1) {
        if (prev && !strcmp(prev, "-run")) {
            char *b = strrchr(p, '/'); b = b ? b + 1 : p;
            snprintf(game_name, sizeof(game_name), "%s", b);
            snprintf(cart_file, sizeof(cart_file), "%s", b);
            char *e;
            if ((e = strstr(game_name, ".p8.png"))) *e = 0;
            else if ((e = strrchr(game_name, '.'))) *e = 0;
            return;
        }
        if (!strcmp(p, "-splore")) snprintf(game_name, sizeof(game_name), "SPLORE");
        prev = p;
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

/* ---------- grid (en mosaico 1:1, como platform.c) ---------- */
static SDL_Renderer *grid_r = NULL;
static SDL_Texture *grid_tex[2] = { NULL, NULL };

static int grid_off = 0;   /* 1 while a state picture is taken: the grid would turn into a moire when it is scaled down */
static void draw_grid(SDL_Renderer *r) {
    if (!g_effect || grid_off) return;
    if (grid_r != r) { grid_r = r; grid_tex[0] = grid_tex[1] = NULL; }
    int i = g_scale ? 1 : 0;
    if (!grid_tex[i]) {
        if (!img_ready()) return;
        SDL_Surface *s = p_imgload(i ? RES "grid-6.png" : RES "grid-5.png");
        if (!s) { logf_("no cargo grid"); return; }
        grid_tex[i] = SDL_CreateTextureFromSurface(r, s);
        SDL_FreeSurface(s);
        if (!grid_tex[i]) return;
        SDL_SetTextureBlendMode(grid_tex[i], SDL_BLENDMODE_BLEND);
        SDL_SetTextureAlphaMod(grid_tex[i], i ? 112 : 160);
    }
    int tw = 0, th = 0;
    SDL_QueryTexture(grid_tex[i], NULL, NULL, &tw, &th);
    if (tw <= 0 || th <= 0) return;
    SDL_Rect area = g_scale ? (SDL_Rect){ 0, 0, SCR, SCR } : (SDL_Rect){ 40, 40, GAME, GAME };
    for (int y = 0; y < area.h; y += th)
        for (int x = 0; x < area.w; x += tw) {
            int w = MINV(tw, area.w - x), h = MINV(th, area.h - y);
            SDL_Rect src = { 0, 0, w, h }, dst = { area.x + x, area.y + y, w, h };
            real_copy(r, grid_tex[i], &src, &dst);
        }
}

static void draw_game(SDL_Renderer *r) {
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
    SDL_SetRenderDrawColor(r, 0, 0, 0, 255);
    SDL_RenderClear(r);
    if (last_tex) {
        SDL_Rect d = g_scale ? (SDL_Rect){ 0, 0, SCR, SCR } : (SDL_Rect){ 40, 40, GAME, GAME };
        real_copy(r, last_tex, last_has_src ? &last_src : NULL, &d);
    }
    draw_grid(r);
}

/* ---------- save states (state.c, based on josegonzalez/minui-pico-8-pak) ----------
 * Files, in PICO_PAK_STATES_DIR: <cart>.state1 .. .state8 and <cart>.state.auto, with a .bmp picture beside each.
 * Only for carts (launch.sh leaves the variable out for Splore). A state only loads in the same pico8 build that saved it. */
#define ST_SLOTS 8
static const char *states_dir = NULL;
static uint32_t ov_audio_dev = 0;
static volatile sig_atomic_t terminating = 0;
static int auto_done = 0;
static int auto_saved = 0;   /* the automatic slot was written on the way out */

static int st_ready(void) {
    if (!states_dir) states_dir = getenv("PICO_PAK_STATES_DIR");
    return states_dir && states_dir[0] && cart_file[0] && state_available();
}

/* slot 0 = automatic one */
static int st_path(int slot, const char *ext, char *p, size_t n) {
    int k;
    if (slot == 0) k = snprintf(p, n, "%s/%s.state.auto%s%s", states_dir, cart_file, ext ? "." : "", ext ? ext : "");
    else k = snprintf(p, n, "%s/%s.state%d%s%s", states_dir, cart_file, slot, ext ? "." : "", ext ? ext : "");
    return k > 0 && (size_t)k < n;
}
static int st_exists(int slot) {
    char p[760];
    return st_ready() && st_path(slot, NULL, p, sizeof(p)) && access(p, F_OK) == 0;
}
static void st_delete(int slot) {
    char p[760];
    if (!st_ready()) return;
    if (st_path(slot, NULL, p, sizeof(p))) remove(p);
    if (st_path(slot, "bmp", p, sizeof(p))) remove(p);
    if (st_path(slot, "loading", p, sizeof(p))) remove(p);
}
static void st_mkdirs(void) {
    char c[700];
    snprintf(c, sizeof(c), "%s", states_dir);
    for (char *a = c + 1; *a; a++) if (*a == '/') { *a = 0; mkdir(c, 0777); *a = '/'; }
    mkdir(c, 0777);
}

static void le32(unsigned char *d, unsigned int v) { d[0] = v; d[1] = v >> 8; d[2] = v >> 16; d[3] = v >> 24; }

/* picture of the slot: the game screen at half size, 24-bit BMP */
static void st_write_thumb(int slot, const uint32_t *px, int w, int h) {
    char p[760], tmp[780];
    if (!st_path(slot, "bmp", p, sizeof(p))) return;
    int tw = w / 2, th = h / 2;
    int row = (tw * 3 + 3) & ~3;
    size_t size = 54 + (size_t)row * th;
    unsigned char *b = calloc(1, size);
    if (!b) return;
    b[0] = 'B'; b[1] = 'M';
    le32(b + 2, (unsigned int)size); le32(b + 10, 54); le32(b + 14, 40);
    le32(b + 18, tw); le32(b + 22, th);
    b[26] = 1; b[28] = 24;
    le32(b + 34, (unsigned int)(row * th));
    for (int y = 0; y < th; y++) {
        unsigned char *o = b + 54 + (size_t)(th - 1 - y) * row;
        for (int x = 0; x < tw; x++) {
            unsigned rr = 0, gg = 0, bb = 0;
            for (int dy = 0; dy < 2; dy++)
                for (int dx = 0; dx < 2; dx++) {
                    uint32_t v = px[(y * 2 + dy) * w + x * 2 + dx];
                    rr += (v >> 16) & 255; gg += (v >> 8) & 255; bb += v & 255;
                }
            *o++ = (unsigned char)(bb / 4); *o++ = (unsigned char)(gg / 4); *o++ = (unsigned char)(rr / 4);
        }
    }
    snprintf(tmp, sizeof(tmp), "%s.tmp", p);
    FILE *f = fopen(tmp, "wb");
    if (f) {
        int ok = fwrite(b, 1, size, f) == size;
        fclose(f);
        if (ok) rename(tmp, p); else remove(tmp);
    }
    free(b);
}

static void st_hold_audio(int hold) {
    if (!ov_audio_dev) return;
    if (hold) SDL_LockAudioDevice(ov_audio_dev); else SDL_UnlockAudioDevice(ov_audio_dev);
}

static int st_save(SDL_Renderer *r, int slot) {
    if (!st_ready() || !state_cart_started() || state_busy()) {
        char m[160];
        int bc, bt, bi;
        state_busy_info(&bc, &bt, &bi);
        snprintf(m, sizeof(m), "state: save refused (ready=%d started=%d busy=%d counter=%d threads=%d idle=%d cart_file='%s')",
                 st_ready(), state_available() ? state_cart_started() : -1, state_busy(), bc, bt, bi, cart_file);
        logf_(m);
        return 0;
    }
    char p[760];
    if (!st_path(slot, NULL, p, sizeof(p))) return 0;
    st_mkdirs();
    SDL_Rect g = g_scale ? (SDL_Rect){ 0, 0, SCR, SCR } : (SDL_Rect){ 40, 40, GAME, GAME };
    uint32_t *px = malloc((size_t)g.w * g.h * 4);
    if (px) {
        grid_off = 1;
        draw_game(r);   /* the game alone, without the grid effect */
        grid_off = 0;
        if (SDL_RenderReadPixels(r, &g, SDL_PIXELFORMAT_ARGB8888, px, g.w * 4) != 0) { free(px); px = NULL; }
    }
    st_hold_audio(1);
    struct state_snapshot *sn = state_capture(cart_file, ov_ticks() + (uint32_t)tick_offset);
    st_hold_audio(0);
    if (!sn) { logf_("state: cannot copy the memory"); free(px); return 0; }
    int ok = state_write(sn, p);
    state_free(sn);
    if (ok) { if (px) st_write_thumb(slot, px, g.w, g.h); }
    else logf_("state: cannot write the file");
    free(px);
    return ok;
}

static void notice_state_loaded(void);

/* puts a slot back; Pico-8's clock carries on from when it was saved */
static int st_load(int slot) {
    char p[760];
    uint32_t ticks = 0;
    if (!st_ready() || !state_cart_started() || state_busy() || !st_path(slot, NULL, p, sizeof(p)) || access(p, F_OK) != 0) {
        char m[200];
        int ex = st_path(slot, NULL, p, sizeof(p)) && access(p, F_OK) == 0;
        snprintf(m, sizeof(m), "state: load refused (slot=%d ready=%d started=%d busy=%d exists=%d)",
                 slot, st_ready(), state_available() ? state_cart_started() : -1, state_busy(), ex);
        logf_(m);
        return 0;
    }
    st_hold_audio(1);
    int ok = state_load(p, cart_file, &ticks);
    if (!ok) logf_("state: load failed");
    if (ok) { tick_offset = (int32_t)(ticks - ov_ticks()); notice_state_loaded(); }
    st_hold_audio(0);
    return ok;
}

static void st_message(SDL_Renderer *r, const char *m1) {
    SDL_Color white = { 255, 255, 255, 255 };
    ttf_init();
    draw_game(r);
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(r, 0, 0, 0, 160);
    SDL_RenderFillRect(r, NULL);
    int w, h;
    text_size(f_large, m1, &w, &h);
    text_tl(r, f_large, m1, (SCR - w) / 2, (SCR - h) / 2, white);
    real_present(r);
}

static int resume_state = -1;   /* -1 not decided, 1 waiting for the cart to start, -2 done */
static char resume_marker[780];

/* the last position of the cart goes to the automatic slot when the game is left */
static void ov_autosave(SDL_Renderer *r) {
    if (auto_done) return;
    auto_done = 1;
    if (resume_marker[0]) unlink(resume_marker);   /* leaving normally: the state that was loaded did not break the cart */
    if (!st_ready()) { logf_("autosave skipped: states are not available"); return; }
    if (resume_state == 1) { logf_("autosave skipped: the saved state was not loaded yet, it is kept as it is"); return; }
    if (!state_cart_started()) { logf_("autosave skipped: the cart has not started"); return; }
    if (state_busy()) { logf_("autosave skipped: Pico-8 is downloading"); return; }
    if (st_save(r, 0)) { auto_saved = 1; logf_("auto slot saved"); }
    else logf_("autosave failed");
}


/*
 * Pico-8 ends without the overlay's own way out (the game closed itself, or crashed):
 * the automatic slot goes, so the next start is not put back into a state that ends the same way.
 * The way out through the menu, a power off and Reset Game all set auto_done first.
 */
static char ex_paths[3][780];
static int ex_armed = 0;
static void ex_forget(void) {
    for (int i = 0; i < 3; i++) if (ex_paths[i][0]) unlink(ex_paths[i]);
}
static void ex_atexit(void) {
    if (auto_done) return;
    logf_("pico-8 closed itself: the automatic slot is discarded");
    ex_forget();
}
static void ex_crash(int sig) {
    if (!auto_done) {
        char m[64];
        int n = snprintf(m, sizeof(m), "pico-8 crashed, signal %d: the automatic slot is discarded\n", sig);
        int fd = open("/tmp/overlay.log", O_WRONLY | O_APPEND | O_CREAT, 0666);
        if (fd >= 0) { if (n > 0) (void)!write(fd, m, (size_t)n); close(fd); }
        ex_forget();
    }
    signal(sig, SIG_DFL);
    raise(sig);
}
static void ex_arm(void) {
    if (ex_armed || !st_ready()) return;
    ex_armed = 1;
    st_path(0, NULL, ex_paths[0], sizeof(ex_paths[0]));
    st_path(0, "bmp", ex_paths[1], sizeof(ex_paths[1]));
    st_path(0, "loading", ex_paths[2], sizeof(ex_paths[2]));
    atexit(ex_atexit);
    static const int sigs[] = { SIGSEGV, SIGBUS, SIGABRT, SIGILL, SIGFPE };
    for (size_t i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) signal(sigs[i], ex_crash);
}

static void on_term(int sig) { (void)sig; terminating = 1; alarm(8); }
static struct sigaction old_term;
static int term_hooked = 0;
/* installed after SDL has started, as SDL_Init puts its own SIGTERM handler in place */
static void term_hook(void) {
    if (term_hooked) return;
    term_hooked = 1;
    struct sigaction a;
    memset(&a, 0, sizeof(a));
    a.sa_handler = on_term;
    sigemptyset(&a.sa_mask);
    a.sa_flags = SA_RESTART;
    sigaction(SIGTERM, &a, &old_term);
}
/* SIGTERM arrived: the auto slot is saved first, then SDL's own handler gets the signal and Pico-8 closes as usual */
static void term_finish(SDL_Renderer *r) {
    terminating = 0;
    ov_autosave(r);
    sigaction(SIGTERM, &old_term, NULL);
    kill(getpid(), SIGTERM);
}

/* the automatic slot is put back once the cart has started; a marker left behind by a start that never got going skips it once */
static int resume_frames = 0, resume_waited = 0, resume_started = 0;
static int resume_slot = 0;     /* 0 = the automatic slot, 1..8 = a slot chosen in the Game Switcher */
static int resume_msg = 0;      /* "Resuming..." is shown when the wait takes long, e.g. a cart that is downloading something */
#define RESUME_WAIT_FRAMES 3600 /* about a minute: a cart that connects to the internet can keep Pico-8 busy for a while after Wi-Fi came up */
static int ov_resume(void) {
    if (resume_state == -2) {
        if (resume_frames >= 0 && ++resume_frames > 300) { unlink(resume_marker); resume_frames = -1; }
        return 0;
    }
    if (resume_state == -1) {
        resume_state = -2;
        if (st_ready()) {
            /* the Game Switcher leaves its choice in /tmp: a fresh start, or a slot of the States manager */
            int fresh = access("/tmp/p8_fresh", F_OK) == 0;
            int chosen = access("/tmp/resume_explicit", F_OK) == 0;
            char b[16] = "";
            FILE *f = fopen("/tmp/resume_slot.txt", "r");
            if (f) { if (!fgets(b, sizeof(b), f)) b[0] = 0; fclose(f); }
            unlink("/tmp/p8_fresh");
            unlink("/tmp/resume_explicit");   /* a later start of the same cart (Reset Game) must not repeat it */
            int n = atoi(b);
            if (fresh) { st_delete(0); logf_("fresh start: auto slot discarded"); }
            else {
                resume_slot = (chosen && n >= 1 && n <= ST_SLOTS && st_exists(n)) ? n : 0;
                if (st_exists(resume_slot)) {
                    char p[760];
                    st_path(resume_slot, NULL, p, sizeof(p));
                    snprintf(resume_marker, sizeof(resume_marker), "%s.loading", p);
                    if (access(resume_marker, F_OK) == 0) {
                        logf_("the last start did not survive this state, starting afresh");
                        unlink(resume_marker);
                    } else resume_state = 1;
                }
            }
        }
        if (resume_state != 1) { resume_frames = -1; return 0; }
    }
    if ((!state_cart_started() || state_busy()) && ++resume_waited < RESUME_WAIT_FRAMES) {
        resume_msg = resume_waited > 90;
        return 1;
    }
    resume_msg = 0;
    if (state_cart_started() && !state_busy() && resume_started++ == 0) return 1;
    resume_state = -2;
    if (!state_cart_started() || state_busy()) { logf_("the cart did not start in time, not loading the saved state"); resume_frames = -1; return 1; }
    close(open(resume_marker, O_WRONLY | O_CREAT | O_CLOEXEC, 0666));
    sync();
    if (st_load(resume_slot)) { logf_(resume_slot ? "slot loaded" : "auto slot loaded"); resume_frames = 0; }
    else { unlink(resume_marker); resume_frames = -1; }
    return 1;
}

/* preview of the selected slot in the menu */
static SDL_Texture *thumb_tex = NULL;
static int thumb_state = 0;   /* 0 empty slot, 1 picture, 2 saved without a picture */
static void thumb_load(SDL_Renderer *r) {
    if (thumb_tex) { SDL_DestroyTexture(thumb_tex); thumb_tex = NULL; }
    thumb_state = 0;
    if (!st_exists(g_slot)) return;
    thumb_state = 2;
    char p[760];
    if (!st_path(g_slot, "bmp", p, sizeof(p))) return;
    SDL_Surface *sf = SDL_LoadBMP(p);
    if (!sf) return;
    thumb_tex = SDL_CreateTextureFromSurface(r, sf);
    SDL_FreeSurface(sf);
    if (thumb_tex) thumb_state = 1;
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
        SDL_Rect d = { ox, oy, hw, hh };
        real_copy(r, thumb_tex, NULL, &d);
    } else {
        const char *m = thumb_state == 2 ? "No Preview" : "Empty Slot";
        int tw, th;
        text_size(f_large, m, &tw, &th);
        text_tl(r, f_large, m, ox + (hw - tw) / 2, oy + (hh - th) / 2, white);
    }
    int px = ox + (pw - 15 * S * ST_SLOTS) / 2;
    int py = oy + hh + WR;
    for (int i = 0; i < ST_SLOTS; i++) {
        if (i == g_slot - 1) asset(r, &arect[A_PAGE], px + i * 15 * S, py);
        else asset(r, &arect[A_DOT], px + i * 15 * S + 4, py + 2 * S);
    }
}

/* auto-resume de MinUI: en el siguiente arranque MinUI vuelve a abrir este cartucho (Pico-8 no tiene savestates) */
static void write_auto_resume(void) {
    FILE *f = fopen("/proc/self/cmdline", "r");
    if (!f) return;
    char buf[2048]; size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = 0;
    char *rom = NULL, *prev = NULL;
    for (char *p = buf; p < buf + n; p += strlen(p) + 1) {
        if (prev && !strcmp(prev, "-run")) { rom = p; break; }
        prev = p;
    }
    if (!rom) { logf_("auto_resume: sin cartucho (Splore), no se escribe"); return; }
    const char *sd = getenv("SDCARD_PATH");
    if (!sd || !sd[0]) sd = "/storage/roms";
    size_t sl = strlen(sd);
    if (strncmp(rom, sd, sl) != 0 || rom[sl] != '/') { logf_("auto_resume: el cartucho no esta bajo SDCARD_PATH"); return; }
    char dir[600];
    snprintf(dir, sizeof(dir), "%s/.userdata", sd); mkdir(dir, 0777);
    snprintf(dir, sizeof(dir), "%s/.userdata/shared", sd); mkdir(dir, 0777);
    snprintf(dir, sizeof(dir), "%s/.userdata/shared/.minui", sd); mkdir(dir, 0777);
    char path[700];
    snprintf(path, sizeof(path), "%s/auto_resume.txt", dir);
    FILE *o = fopen(path, "w");
    if (!o) { logf_("auto_resume: no se pudo escribir"); return; }
    fputs(rom + sl, o);
    fclose(o);
    sync();
    logf_("auto_resume escrito");
}

/* ---------- apagado (Powering off) ---------- */
static void draw_poweroff(SDL_Renderer *r) {
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
    SDL_SetRenderDrawColor(r, 0, 0, 0, 255);
    SDL_RenderClear(r);
    if (powering_off == 1) {
        SDL_Color white = { 255, 255, 255, 255 };
        const char *m1 = auto_saved ? "Quicksave created," : "Will resume next boot,", *m2 = "powering off";
        ttf_init();
        int w1, h1, w2, h2;
        text_size(f_large, m1, &w1, &h1);
        text_size(f_large, m2, &w2, &h2);
        int y = (SCR - (h1 + h2)) / 2;
        text_tl(r, f_large, m1, (SCR - w1) / 2, y, white);
        text_tl(r, f_large, m2, (SCR - w2) / 2, y + h1, white);
    }
}

static void power_off(SDL_Renderer *r, int show_msg) {
    if (powering_off) return;
    powering_off = show_msg ? 1 : 2;
    logf_("poweroff");
    ov_autosave(r);
    write_auto_resume();
    SDL_PauseAudio(1);
    if (show_msg) {
        for (int i = 0; i < 2; i++) { draw_poweroff(r); real_present(r); }
        SDL_Delay(1500);
    }
    bl_find();
    bl_set(0);
    {
        FILE *bp = fopen("/sys/class/backlight/backlight/bl_power", "w");
        if (bp) { fprintf(bp, "4"); fclose(bp); }
    }
    sync();
    {
        FILE *pf = fopen("/tmp/p8_poweroff", "w");
        if (pf) { fputs("1", pf); fclose(pf); }   /* launch.sh apaga la consola al terminar su limpieza */
    }
    kill(getpid(), SIGTERM);   /* cierre limpio de pico8 (guarda cartdata) */
}

/* 0 = nada, 1 = durmio y desperto, 2 = apagando */
static int handle_power(SDL_Renderer *r, int resume_audio) {
    int a = poll_power();
    if (a == 1) {
        Mo_click();
        if (tr_frame_ok) tr_cover(r);   /* la imagen se cubre de negro antes de dormir */
        sleep_loop(r, resume_audio);
        if (!powering_off) tr_begin(1); /* y al despertar vuelve desde negro */
        return powering_off ? 2 : 1;
    }
    if (a == 2) { power_off(r, 1); return 2; }
    return 0;
}

/* al volver al juego: que A/B/L3/R3 del menu no lleguen al juego */
static void release_wait(void) {
    uint32_t t0 = SDL_GetTicks();
    poll_input();
    while ((held & (K_A | K_B | K_L3 | K_R3)) && SDL_GetTicks() - t0 < 1500) {
        SDL_Delay(10);
        poll_input();
    }
    SDL_PumpEvents();   /* SDL lee ahora los eventos acumulados del joypad */
    SDL_FlushEvents(SDL_JOYBUTTONDOWN, SDL_JOYBUTTONDOWN);
    SDL_FlushEvents(SDL_CONTROLLERBUTTONDOWN, SDL_CONTROLLERBUTTONDOWN);
    SDL_FlushEvents(SDL_KEYDOWN, SDL_KEYDOWN);
}

/* ---------- menu principal (Menu_loop) ---------- */
/* items of the main menu: with save states available there are two more, so ids are used instead of positions */
enum { MI_CONTINUE, MI_SAVE, MI_LOAD, MI_OPTIONS, MI_QUIT };
static int menu_n(void) { return st_ready() ? 5 : 3; }
static int menu_id(int sel) { return st_ready() ? sel : (sel == 0 ? MI_CONTINUE : (sel == 1 ? MI_OPTIONS : MI_QUIT)); }

static void draw_main(SDL_Renderer *r, int sel) {
    SDL_Color white = { 255, 255, 255, 255 }, black = { 0, 0, 0, 255 };
    const char *all[5] = { "Continue", "Save", "Load", "Options", "Quit" };
    int N = menu_n();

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

    int oy = (((SCR / S) - (PAD / S) * 2) - N * 30) / 2;   /* en dp, como minarch */
    for (int i = 0; i < N; i++) {
        const char *it = all[menu_id(i)];
        int y = (oy + PAD / S + i * 30) * S;
        SDL_Color tc = white;
        if (i == sel) {
            pill(r, A_WHITE_PILL, PAD, y, text_w(f_large, it) + 2 * BTN_PAD, PILL);
            tc = black;
        } else {
            text_tl(r, f_large, it, PAD + BTN_PAD + 2 * S, y + 4 * S + 1 * S, black); /* sombra */
        }
        text_tl(r, f_large, it, PAD + BTN_PAD, y + 4 * S, tc);
    }
    int id = menu_id(sel);
    if (st_ready() && (id == MI_SAVE || id == MI_LOAD)) draw_state_box(r);
}

/* ---------- submenu Options (Menu_options, tipo MENU_VAR) ---------- */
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

static void draw_rows(SDL_Renderer *r, int sel, int n, const char **names, const char **vals, const char **wide, const char **descs) {
    SDL_Color white = { 255, 255, 255, 255 }, black = { 0, 0, 0, 255 };

    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
    SDL_SetRenderDrawColor(r, 0, 0, 0, 255);
    SDL_RenderClear(r);
    hw_group(r);

    /* ancho = fila mas ancha (nombre + valor mas largo posible) */
    int mw = 0;
    for (int j = 0; j < n; j++) {
        int w = text_w(f_small, names[j]) + (wide[j] ? text_w(f_tiny, wide[j]) : 0);
        if (w > mw) mw = w;
    }
    mw += OPT_PAD * 4;
    mw = MINV(mw, SCR - PAD * 2);

    int ox = (SCR - mw) / 2;
    int oy = PAD + PILL;
    for (int j = 0; j < n; j++) {
        SDL_Color tc = white;
        int ry = oy + j * BTN;
        if (j == sel) {
            if (vals[j]) pill(r, A_OPTION, ox, ry, mw, BTN);                      /* gris oscura solo si hay un valor que cambiar */
            pill(r, A_BUTTON, ox, ry, text_w(f_small, names[j]) + OPT_PAD * 2, BTN); /* blanca */
            tc = black;
        }
        text_tl(r, f_small, names[j], ox + OPT_PAD, ry + 1 * S, tc);
        if (vals[j]) {
            int vw = text_w(f_tiny, vals[j]);
            text_tl(r, f_tiny, vals[j], ox + mw - vw - OPT_PAD, ry + 3 * S, white);
        }
    }

    if (descs && descs[sel] && descs[sel][0]) {
        char desc[400];
        wrap_text(f_tiny, descs[sel], 240 * S, 3, desc, sizeof(desc));
        int h = count_lines(desc) * 12 * S;
        blit_lines(r, f_tiny, desc, 12 * S, SCR - PAD - h, white);
    }
}

static void draw_options(SDL_Renderer *r, int sel) {
    const char *names[4] = { "Screen Scaling", "Screen Effect", "Virtual Mouse Mode", "Reset Game" };
    const char *vals[4] = { g_scale ? "Fullscreen" : "Native", g_effect ? "Grid" : "None", NULL, NULL };
    const char *wide[4] = { "Fullscreen", "None", NULL, NULL };
    const char *descs[4] = {
        "Native keeps the original pixel size. Fullscreen stretches the game to the whole screen.",
        "Adds a grid effect over the game.",
        "Control a mouse pointer with a stick, for games that need a mouse.",
        "Restarts the current game, or Splore. The automatic save is discarded."
    };
    draw_rows(r, sel, 4, names, vals, wide, descs);
}

static void draw_mouse_options(SDL_Renderer *r, int sel) {
    char sens[8];
    snprintf(sens, sizeof(sens), "%d", g_mouse_sens);
    const char *names[4] = { "Mouse Emulation", "Mouse Input Source", "Mouse Sensitivity", "Left Click Bind" };
    const char *vals[4] = {
        g_mouse_on ? "Enable" : "Disable",
        g_mouse_src ? "Right Stick" : "Left Stick",
        sens,
        g_mouse_left ? "R1" : "L1"
    };
    const char *wide[4] = { "Disable", "Right Stick", "10", "R1" };
    const char *descs[4] = {
        "Turns the virtual mouse on or off. You can also press L2+R2. It always starts off.",
        g_mouse_src ? "The Right Stick moves the pointer. While the mouse is on, the menu opens with L3."
                    : "The Left Stick moves the pointer. While the mouse is on, the menu opens with R3.",
        "Pointer speed, from 1 (slow) to 10 (fast).",
        g_mouse_left ? "R1 is the left click and L1 is the right click." : "L1 is the left click and R1 is the right click."
    };
    draw_rows(r, sel, 4, names, vals, wide, descs);
}

#define MO_COPY(r, t, s, d) real_copy(r, t, s, d)
#define MO_POWER(r) handle_power(r, 0)
#define MO_CLEAR_CHORD() (combo_pending = 0)
#define MO_TAKE_CHORD() (combo_pending ? (combo_pending = 0, 1) : 0)
#include "mu_overlay.h"

/* ---------- el audio del juego baja mientras suena la musica ---------- */
static SDL_AudioCallback duck_real_cb = NULL;
static void *duck_real_ud = NULL;
static void duck_cb(void *ud, Uint8 *stream, int len) {
    (void)ud;
    if (duck_real_cb) duck_real_cb(duck_real_ud, stream, len);
    Duck_apply(stream, len);
    if (duck_mute) memset(stream, 0, (size_t)len);
}
int SDL_OpenAudio(SDL_AudioSpec *d, SDL_AudioSpec *o) {
    static int (*real)(SDL_AudioSpec *, SDL_AudioSpec *) = NULL;
    if (!real) real = dlsym(RTLD_NEXT, "SDL_OpenAudio");
    if (!real) return -1;
    if (d && d->callback) { duck_real_cb = d->callback; duck_real_ud = d->userdata; d->callback = duck_cb; }
    int rc = real(d, o);
    if (rc == 0) ov_audio_dev = 1;
    duck_fmt = o ? o->format : (d ? d->format : AUDIO_S16SYS);
    return rc;
}
SDL_AudioDeviceID SDL_OpenAudioDevice(const char *dev, int cap, const SDL_AudioSpec *d, SDL_AudioSpec *o, int allowed) {
    static SDL_AudioDeviceID (*real)(const char *, int, const SDL_AudioSpec *, SDL_AudioSpec *, int) = NULL;
    if (!real) real = dlsym(RTLD_NEXT, "SDL_OpenAudioDevice");
    if (!real) return 0;
    SDL_AudioSpec tmp;
    const SDL_AudioSpec *use = d;
    if (!cap && d && d->callback) {
        tmp = *d;
        duck_real_cb = d->callback; duck_real_ud = d->userdata; tmp.callback = duck_cb;
        use = &tmp;
    }
    SDL_AudioDeviceID id = real(dev, cap, use, o, allowed);
    if (!cap && id) ov_audio_dev = id;
    duck_fmt = o ? o->format : (d ? d->format : AUDIO_S16SYS);
    return id;
}

static void menu_loop(SDL_Renderer *r) {
    Uint8 or_, og, ob, oa; SDL_BlendMode ob_mode;
    SDL_GetRenderDrawColor(r, &or_, &og, &ob, &oa);
    SDL_GetRenderDrawBlendMode(r, &ob_mode);
    ttf_init();
    sheet_load(r);
    game_name_load();
    read_battery();
    logf_("menu abierto");
    SDL_PauseAudio(1);
    poll_input();
    nav_new = 0;
    MO_CLEAR_CHORD();
    hud_reset();
    hud_kind = 0;
    int r3_hold = 0;      /* boton de menu pulsado dentro del menu: se cierra al soltarlo, salvo que se haya usado con volumen (brillo) */
    r3_used = 0;

    int screen = 0, sel = 0, running = 1, quit_cover = 0;
    int slot_at_open = g_slot;
    int thumb_dirty = 1;
    int scale_at_open = g_scale, effect_at_open = g_effect;
    int src_at_open = g_mouse_src, sens_at_open = g_mouse_sens, left_at_open = g_mouse_left;
    uint32_t idle_at = SDL_GetTicks();
    uint32_t prev_held = held;

    while (running) {
        if (terminating) break;
        if (handle_power(r, 0) == 2) break;
        uint32_t k = poll_input();
        Mo_navTake();
        if (MO_TAKE_CHORD()) {
            if (Mo_run(r) == 2) break;
            idle_at = SDL_GetTicks();
            prev_held = held;
            continue;
        }
        if (k || held != prev_held) idle_at = SDL_GetTicks();
        prev_held = held;
        if (k & (K_L3 | K_R3)) { r3_hold = 1; r3_used = 0; }
        hud_update(r3_hold);
        if (hud_kind && SDL_GetTicks() < hud_until) idle_at = SDL_GetTicks();
        if (SDL_GetTicks() - idle_at >= 30000 && !ac_online()) {
            sleep_loop(r, 0);
            if (powering_off) break;
            idle_at = SDL_GetTicks();
            prev_held = held;
            continue;
        }
        if (r3_hold && !(held & (K_L3 | K_R3))) {
            r3_hold = 0;
            if (!r3_used) break;
            r3_used = 0;
        }
        int nsel = screen == 0 ? menu_n() : 4;
        if (k & K_UP) sel = (sel + nsel - 1) % nsel;
        if (k & K_DOWN) sel = (sel + 1) % nsel;

        if (screen == 0) {
            int id = menu_id(sel);
            if ((k & (K_UP | K_DOWN)) && (id == MI_SAVE || id == MI_LOAD)) thumb_dirty = 1;
            if (st_ready() && (id == MI_SAVE || id == MI_LOAD) && (k & (K_LEFT | K_RIGHT))) {
                g_slot = ((g_slot - 1 + ST_SLOTS + ((k & K_RIGHT) ? 1 : -1)) % ST_SLOTS) + 1;
                thumb_dirty = 1;
            }
            id = menu_id(sel);
            if (thumb_dirty && (id == MI_SAVE || id == MI_LOAD)) { thumb_load(r); thumb_dirty = 0; }
            if (k & K_B) break;
            if (k & K_A) {
                if (id == MI_CONTINUE) break;
                if (id == MI_OPTIONS) { screen = 1; sel = 0; }
                else if (id == MI_SAVE) {   /* stays in the menu; the picture of the slot is refreshed */
                    if (!st_save(r, g_slot)) {
                        st_message(r, "Could not save");
                        SDL_Delay(1200);
                    }
                    thumb_dirty = 1;
                }
                else if (id == MI_LOAD) {
                    if (thumb_state != 0) {
                        st_message(r, "Loading...");
                        if (st_load(g_slot)) break;
                        st_message(r, "Could not load");
                        SDL_Delay(1200);
                    }
                }
                else if (id == MI_QUIT) quit_cover = 1;   /* sale despues de cubrir la imagen (al final de este cuadro) */
            }
        } else if (screen == 1) {
            if (k & K_B) { screen = 0; sel = st_ready() ? MI_OPTIONS : 1; }
            else {
                int tog = (k & (K_LEFT | K_RIGHT | K_A)) != 0;
                if (sel == 0 && tog) g_scale = !g_scale;
                if (sel == 1 && tog) g_effect = !g_effect;
                if (sel == 2 && (k & K_A)) { screen = 2; sel = 0; }
                if (sel == 3 && (k & K_A)) {
                    logf_("reset game");
                    auto_done = 1;
                    st_delete(0);
                    FILE *pf = fopen("/tmp/p8_restart", "w");
                    if (pf) { fputs("1", pf); fclose(pf); }   /* launch.sh vuelve a lanzar el mismo juego (o Splore) */
                    kill(getpid(), SIGTERM);
                    break;
                }
            }
        } else {
            if (k & K_B) { screen = 1; sel = 2; }
            else {
                int tog = (k & (K_LEFT | K_RIGHT | K_A)) != 0;
                if (sel == 0 && tog) g_mouse_on = !g_mouse_on;
                if (sel == 1 && tog) g_mouse_src = !g_mouse_src;
                if (sel == 2) {
                    if (k & K_LEFT) g_mouse_sens = g_mouse_sens > 1 ? g_mouse_sens - 1 : 10;
                    else if (k & (K_RIGHT | K_A)) g_mouse_sens = g_mouse_sens < 10 ? g_mouse_sens + 1 : 1;
                }
                if (sel == 3 && tog) g_mouse_left = !g_mouse_left;
            }
        }

        if (screen == 0) draw_main(r, sel);
        else if (screen == 1) draw_options(r, sel);
        else draw_mouse_options(r, sel);

        if (screen == 0) Mo_bar(r);
        if (quit_cover) {
            tr_cover(r); quit_black = 1; logf_("quit");
            duck_mute = 1; SDL_PauseAudio(1); SDL_CloseAudio();   /* el audio se cierra ordenadamente (no a golpe de senal) para no alterar la musica del reproductor */
            setpriority(PRIO_PROCESS, 0, 19);   /* el guardado no debe quitarle CPU/disco al reproductor de musica */
            ov_autosave(r);
            sigaction(SIGTERM, &old_term, NULL);   /* la senal ya no pasa por on_term (que esperaba 8 s): el proceso termina ahora */
            kill(getpid(), SIGTERM);
            break;
        }
        Mo_shot(r);
        tr_overlay(r);
        real_present(r);
        SDL_Delay(16);
    }

    if (g_scale != scale_at_open || g_effect != effect_at_open || g_mouse_src != src_at_open ||
        g_mouse_sens != sens_at_open || g_mouse_left != left_at_open || g_slot != slot_at_open) settings_save();
    if (thumb_tex) { SDL_DestroyTexture(thumb_tex); thumb_tex = NULL; }
    combo_pending = 0;
    if (!powering_off) draw_game(r);
    SDL_SetRenderDrawColor(r, or_, og, ob, oa);
    SDL_SetRenderDrawBlendMode(r, ob_mode);
    if (!powering_off) release_wait();
    if (!powering_off) SDL_PauseAudio(0);
    logf_("menu cerrado");
}

/* ---------- mouse virtual (stick -> eventos de mouse SDL) ---------- */
static SDL_Rect pico_dst = { 40, 40, GAME, GAME };   /* donde Pico-8 cree que dibuja el juego (de aqui calcula el mouse) */
static float m_cx = 64, m_cy = 64;                   /* cursor en pixeles del juego 0..127 */
static int m_em_left = 0, m_em_right = 0;
static int m_last_px = -1, m_last_py = -1;
static int m_rel_x = 0, m_rel_y = 0;
static uint32_t m_last_ms = 0;
static SDL_Event mq[64];
static int mq_h = 0, mq_t = 0;
static SDL_Event pm;                                 /* movimiento pendiente (se junta en uno solo por cuadro) */
static int pm_has = 0;
static int last_joy_which = -1, last_ctl_which = -1;
static char notice_txt[48] = "";
static uint32_t notice_until = 0;

static void mq_push(const SDL_Event *e) {
    int n = (mq_t + 1) % 64;
    if (n == mq_h) return;
    mq[mq_t] = *e; mq_t = n;
}

static void pm_flush(void) {
    if (pm_has) { mq_push(&pm); pm_has = 0; }
}

/* al activar/desactivar el mouse el juego deja de ver (o vuelve a ver) los ejes del stick: se le avisa el valor real para que no queden "pegados" */
static void sync_axes(int on) {
    int lo = g_mouse_src ? 2 : 0;
    for (int i = 0; i < 2; i++) {
        int axis = lo + i;
        int val = 0;
        if (!on) {
            float vx, vy;
            stick_read(g_mouse_src, &vx, &vy);
            float v = i ? vy : vx;
            val = (int)(v * 32767.0f);
        }
        SDL_Event e;
        if (last_joy_which >= 0) {
            memset(&e, 0, sizeof(e));
            e.type = SDL_JOYAXISMOTION;
            e.jaxis.which = last_joy_which; e.jaxis.axis = (Uint8)axis; e.jaxis.value = (Sint16)val;
            mq_push(&e);
        }
        if (last_ctl_which >= 0) {
            memset(&e, 0, sizeof(e));
            e.type = SDL_CONTROLLERAXISMOTION;
            e.caxis.which = last_ctl_which; e.caxis.axis = (Uint8)axis; e.caxis.value = (Sint16)val;
            mq_push(&e);
        }
    }
}

static void mouse_pos(int *x, int *y) {
    *x = pico_dst.x + (int)(m_cx * pico_dst.w / 128.0f);
    *y = pico_dst.y + (int)(m_cy * pico_dst.h / 128.0f);
}

static Uint32 mouse_buttons(void) {
    return (m_em_left ? SDL_BUTTON(SDL_BUTTON_LEFT) : 0) | (m_em_right ? SDL_BUTTON(SDL_BUTTON_RIGHT) : 0);
}

static void notice_set(const char *t) {
    snprintf(notice_txt, sizeof(notice_txt), "%s", t);
    notice_until = SDL_GetTicks() + 2000;
}

/* "State loaded" at the bottom left, about 3 s as in minarch */
static void notice_state_loaded(void) {
    notice_set("State loaded");
    notice_until = SDL_GetTicks() + 3000;
}

static void notice_draw(SDL_Renderer *r) {
    if (!notice_txt[0] || SDL_GetTicks() >= notice_until) return;
    SDL_Color black = { 0, 0, 0, 255 };
    Uint8 cr, cg, cb, ca; SDL_BlendMode bm;
    SDL_GetRenderDrawColor(r, &cr, &cg, &cb, &ca);   /* pill() cambia el color de dibujo y Pico-8 lo usa para limpiar el borde */
    SDL_GetRenderDrawBlendMode(r, &bm);
    ttf_init();
    sheet_load(r);
    int tw, th;
    text_size(f_small, notice_txt, &tw, &th);
    int w = tw + 2 * BTN_PAD;
    int y = SCR - PAD - PILL;
    pill(r, A_WHITE_PILL, PAD, y, w, PILL);
    text_tl(r, f_small, notice_txt, PAD + BTN_PAD, y + (PILL - th) / 2, black);
    SDL_SetRenderDrawColor(r, cr, cg, cb, ca);
    SDL_SetRenderDrawBlendMode(r, bm);
}

static void mouse_frame(SDL_Renderer *r) {
    uint32_t now = SDL_GetTicks();
    float dt = m_last_ms ? (now - m_last_ms) / 1000.0f : 0;
    if (dt > 0.1f) dt = 0.1f;
    m_last_ms = now;
    SDL_Window *w = SDL_RenderGetWindow(r);
    Uint32 wid = w ? SDL_GetWindowID(w) : 0;

    if (combo_pending) {
        combo_pending = 0;
        g_mouse_on = !g_mouse_on;
        notice_set(g_mouse_on ? "Mouse Emulation Enable" : "Mouse Emulation Disable");
        logf_(g_mouse_on ? "mouse ON" : "mouse OFF");
    }

    static int was_on = 0;
    if (g_mouse_on && !was_on) m_last_px = -1;
    if (g_mouse_on != was_on) { pm_flush(); sync_axes(g_mouse_on); }
    was_on = g_mouse_on;

    if (g_mouse_on) {
        float vx, vy;
        stick_read(g_mouse_src, &vx, &vy);
        float mag = sqrtf(vx * vx + vy * vy);
        if (mag < 0.2f) { vx = vy = 0; }
        else {
            float sc = (mag - 0.2f) / 0.8f;
            if (sc > 1) sc = 1;
            sc = sc * sc;
            vx = vx / mag * sc; vy = vy / mag * sc;
        }
        float speed = g_mouse_sens * 27.0f;          /* pixeles de Pico-8 por segundo con el stick al maximo */
        m_cx += vx * speed * dt;
        m_cy += vy * speed * dt;
        if (m_cx < 0) m_cx = 0; if (m_cx > 127) m_cx = 127;
        if (m_cy < 0) m_cy = 0; if (m_cy > 127) m_cy = 127;
        int px, py;
        mouse_pos(&px, &py);
        if (px != m_last_px || py != m_last_py) {
            int dx = m_last_px < 0 ? 0 : px - m_last_px;
            int dy = m_last_py < 0 ? 0 : py - m_last_py;
            if (!pm_has) {
                memset(&pm, 0, sizeof(pm));
                pm.type = SDL_MOUSEMOTION;
                pm.motion.windowID = wid;
                pm_has = 1;
            }
            pm.motion.timestamp = now;
            pm.motion.state = mouse_buttons();
            pm.motion.x = px; pm.motion.y = py;
            pm.motion.xrel += dx; pm.motion.yrel += dy;
            m_rel_x += dx; m_rel_y += dy;
            m_last_px = px; m_last_py = py;
        }
    }

    int want_l = 0, want_r = 0;
    if (g_mouse_on) {
        want_l = g_mouse_left ? b_r1 : b_l1;
        want_r = g_mouse_left ? b_l1 : b_r1;
    }
    for (int k = 0; k < 2; k++) {
        int want = k ? want_r : want_l;
        int *em = k ? &m_em_right : &m_em_left;
        if (want != *em) {
            *em = want;
            pm_flush();
            int px, py;
            mouse_pos(&px, &py);
            SDL_Event e;
            memset(&e, 0, sizeof(e));
            e.type = want ? SDL_MOUSEBUTTONDOWN : SDL_MOUSEBUTTONUP;
            e.button.timestamp = now;
            e.button.windowID = wid;
            e.button.button = k ? SDL_BUTTON_RIGHT : SDL_BUTTON_LEFT;
            e.button.state = want ? SDL_PRESSED : SDL_RELEASED;
            e.button.clicks = 1;
            e.button.x = px; e.button.y = py;
            mq_push(&e);
        }
    }
}

/* ---------- hooks ---------- */
int SDL_RenderCopy(SDL_Renderer *r, SDL_Texture *t, const SDL_Rect *s, const SDL_Rect *d) {
    init_real();
    if (!in_overlay && d && d->w == GAME && d->h == GAME) {
        last_tex = t;
        pico_dst = *d;
        last_has_src = s ? 1 : 0;
        if (s) last_src = *s;
        if (g_scale) {
            SDL_Rect full = { 0, 0, SCR, SCR };
            return real_copy(r, t, s, &full);
        }
    }
    return real_copy(r, t, s, d);
}

void SDL_RenderPresent(SDL_Renderer *r) {
    init_real();
    if (quit_black) { tr_black_frame(r); real_present(r); return; }
    term_hook();
    { static int named = 0; if (!named) { named = 1; game_name_load(); } }
    state_frame();
    ex_arm();
    if (terminating) { in_overlay = 1; term_finish(r); in_overlay = 0; }
    if (ov_resume()) {   /* the cart is starting or the auto slot is being put back: nothing of the game is shown */
        in_overlay = 1;
        SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
        SDL_SetRenderDrawColor(r, 0, 0, 0, 255);
        SDL_RenderClear(r);
        if (resume_msg) {
            SDL_Color white = { 255, 255, 255, 255 };
            ttf_init();
            int w, h;
            text_size(f_large, "Resuming...", &w, &h);
            text_tl(r, f_large, "Resuming...", (SCR - w) / 2, (SCR - h) / 2, white);
        }
        in_overlay = 0;
        real_present(r);
        return;
    }
    { static int tr_started = 0; if (!tr_started) { tr_started = 1; tr_begin(1); } }   /* el juego aparece desde negro */
    in_overlay = 1;
    if (!powering_off) {
        tr_frame_ok = 1;
        int pa = handle_power(r, 1);
        tr_frame_ok = 0;
        if (pa == 1) draw_game(r);
    }
    if (powering_off) { draw_poweroff(r); in_overlay = 0; real_present(r); return; }
    uint32_t k = poll_input();
    if ((k & (K_L3 | K_R3)) || vol_click) Mo_click();   /* L3/R3 (menu) y volumen suenan tambien jugando */
    vol_click = 0;
    uint32_t open_mask = K_L3 | K_R3;
    if (g_mouse_on) open_mask = g_mouse_src ? K_L3 : K_R3;   /* con mouse: el stick que mueve el cursor no abre el menu */
    mouse_frame(r);
    /* the menu opens when the stick is let go (as in minarch), unless it was used with the volume keys (brightness) */
    static int menu_btn_down = 0;
    if (k & open_mask) { menu_btn_down = 1; r3_used = 0; }
    duck_mute = menu_btn_down && !r3_used;   /* el juego calla en cuanto se pulsa L3/R3; si era para brillo/volumen vuelve */
    hud_update((held & open_mask) != 0);
    int open_now = 0;
    if (menu_btn_down && !(held & open_mask)) {
        menu_btn_down = 0;
        if (!r3_used) open_now = 1;
        r3_used = 0;
    }
    if (open_now) { menu_loop(r); duck_mute = 0; }
    else { draw_grid(r); notice_draw(r); hud_game(r); }
    in_overlay = 0;
    if (quit_black) { tr_black_frame(r); real_present(r); return; }
    if (shot_req) { in_overlay = 1; Mo_shot(r); in_overlay = 0; return; }
    tr_overlay(r);
    real_present(r);
}

/* ---------- intercambio de botones X <-> Y (indices 2 y 3) ---------- */
static int swxy(int b) { return b == 2 ? 3 : (b == 3 ? 2 : b); }
static int btn_logs = 0;
static void log_btn(const char *tag, int type, int btn) {
    if (btn_logs >= 60) return;
    btn_logs++;
    char m[96];
    snprintf(m, sizeof(m), "%s tipo=%d boton=%d", tag, type, btn);
    logf_(m);
}

int SDL_PollEvent(SDL_Event *e) {
    static int (*real)(SDL_Event *) = NULL;
    if (!real) real = dlsym(RTLD_NEXT, "SDL_PollEvent");
    int r = real(e);
    while (r && e && g_mouse_on) {
        int drop = 0;
        int lo = g_mouse_src ? 2 : 0;
        if (e->type == SDL_JOYAXISMOTION) drop = e->jaxis.axis >= lo && e->jaxis.axis < lo + 2;
        else if (e->type == SDL_CONTROLLERAXISMOTION) drop = e->caxis.axis >= lo && e->caxis.axis < lo + 2;
        else if (e->type == SDL_JOYBUTTONDOWN || e->type == SDL_JOYBUTTONUP) drop = e->jbutton.button == 4 || e->jbutton.button == 5;
        else if (e->type == SDL_CONTROLLERBUTTONDOWN || e->type == SDL_CONTROLLERBUTTONUP) drop = e->cbutton.button == SDL_CONTROLLER_BUTTON_LEFTSHOULDER || e->cbutton.button == SDL_CONTROLLER_BUTTON_RIGHTSHOULDER;
        if (!drop) break;
        r = real(e);
    }
    if (r && e) {
        if (e->type == SDL_JOYAXISMOTION || e->type == SDL_JOYBUTTONDOWN || e->type == SDL_JOYBUTTONUP) last_joy_which = (int)e->jaxis.which;
        else if (e->type == SDL_CONTROLLERAXISMOTION || e->type == SDL_CONTROLLERBUTTONDOWN || e->type == SDL_CONTROLLERBUTTONUP) last_ctl_which = (int)e->caxis.which;
        if (e->type == SDL_JOYBUTTONDOWN || e->type == SDL_JOYBUTTONUP) {
            log_btn("evento-joy", e->type, e->jbutton.button);
            e->jbutton.button = (Uint8)swxy(e->jbutton.button);
        } else if (e->type == SDL_CONTROLLERBUTTONDOWN || e->type == SDL_CONTROLLERBUTTONUP) {
            log_btn("evento-ctrl", e->type, e->cbutton.button);
            e->cbutton.button = (Uint8)swxy(e->cbutton.button);
        }
    }
    if (!r && e) {
        if (mq_h != mq_t) { *e = mq[mq_h]; mq_h = (mq_h + 1) % 64; return 1; }
        if (pm_has) { *e = pm; pm_has = 0; return 1; }
    }
    return r;
}

Uint32 SDL_GetMouseState(int *x, int *y) {
    static Uint32 (*real)(int *, int *) = NULL;
    static int logged = 0;
    if (!real) real = dlsym(RTLD_NEXT, "SDL_GetMouseState");
    if (!logged) { logged = 1; logf_("pico usa SDL_GetMouseState"); }
    if (!g_mouse_on) return real(x, y);
    int px, py;
    mouse_pos(&px, &py);
    if (x) *x = px;
    if (y) *y = py;
    return mouse_buttons();
}

Uint32 SDL_GetGlobalMouseState(int *x, int *y) {
    static Uint32 (*real)(int *, int *) = NULL;
    static int logged = 0;
    if (!real) real = dlsym(RTLD_NEXT, "SDL_GetGlobalMouseState");
    if (!logged) { logged = 1; logf_("pico usa SDL_GetGlobalMouseState"); }
    if (!g_mouse_on) return real(x, y);
    int px, py;
    mouse_pos(&px, &py);
    if (x) *x = px;
    if (y) *y = py;
    return mouse_buttons();
}

Uint32 SDL_GetRelativeMouseState(int *x, int *y) {
    static Uint32 (*real)(int *, int *) = NULL;
    static int logged = 0;
    if (!real) real = dlsym(RTLD_NEXT, "SDL_GetRelativeMouseState");
    if (!logged) { logged = 1; logf_("pico usa SDL_GetRelativeMouseState"); }
    if (!g_mouse_on) return real(x, y);
    if (x) *x = m_rel_x;
    if (y) *y = m_rel_y;
    m_rel_x = m_rel_y = 0;
    return mouse_buttons();
}

Sint16 SDL_JoystickGetAxis(SDL_Joystick *j, int axis) {
    static Sint16 (*real)(SDL_Joystick *, int) = NULL;
    if (!real) real = dlsym(RTLD_NEXT, "SDL_JoystickGetAxis");
    int lo = g_mouse_src ? 2 : 0;
    if (g_mouse_on && axis >= lo && axis < lo + 2) return 0;
    return real(j, axis);
}

Sint16 SDL_GameControllerGetAxis(SDL_GameController *c, SDL_GameControllerAxis axis) {
    static Sint16 (*real)(SDL_GameController *, SDL_GameControllerAxis) = NULL;
    if (!real) real = dlsym(RTLD_NEXT, "SDL_GameControllerGetAxis");
    int lo = g_mouse_src ? 2 : 0;
    if (g_mouse_on && (int)axis >= lo && (int)axis < lo + 2) return 0;
    return real(c, axis);
}

Uint8 SDL_JoystickGetButton(SDL_Joystick *j, int button) {
    static Uint8 (*real)(SDL_Joystick *, int) = NULL;
    static int logged = 0;
    if (!real) real = dlsym(RTLD_NEXT, "SDL_JoystickGetButton");
    if (!logged) { logged = 1; logf_("pico usa SDL_JoystickGetButton"); }
    if (g_mouse_on && (button == 4 || button == 5)) return 0;
    return real(j, swxy(button));
}

Uint8 SDL_GameControllerGetButton(SDL_GameController *c, SDL_GameControllerButton b) {
    static Uint8 (*real)(SDL_GameController *, SDL_GameControllerButton) = NULL;
    static int logged = 0;
    if (!real) real = dlsym(RTLD_NEXT, "SDL_GameControllerGetButton");
    if (!logged) { logged = 1; logf_("pico usa SDL_GameControllerGetButton"); }
    if (g_mouse_on && (b == SDL_CONTROLLER_BUTTON_LEFTSHOULDER || b == SDL_CONTROLLER_BUTTON_RIGHTSHOULDER)) return 0;
    return real(c, (SDL_GameControllerButton)swxy((int)b));
}
