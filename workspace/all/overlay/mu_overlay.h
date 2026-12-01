/* mu_overlay.h: Mini Player, sonido de navegacion y bajada del audio del juego para los overlays (Pico-8 y NDS).
   Se incluye en el .c del overlay DESPUES de los helpers de dibujo (text_tl, pill, asset, button_group, draw_game, clk_draw...)
   y ANTES de menu_loop. El .c define antes de incluirlo:
     MO_COPY(r,tex,src,dst) -> copia de textura (cp en NDS, real_copy en Pico)
     MO_POWER(r)  -> expresion que atiende POWER y devuelve 2 si hay que salir */
#ifndef MU_OVERLAY_H
#define MU_OVERLAY_H
#include <spawn.h>
#include <sys/wait.h>
extern char **environ;

#define MO_DIR      "/storage/roms/.userdata/shared"
#define MO_BIN      "/storage/roms/.system/rgb30/bin"
#define MO_CMD      "/tmp/musicd.cmd"
#define MO_STATUS   "/tmp/musicd.status"
#define MO_PID      "/tmp/musicd.pid"
#define MO_SCROLL   "/storage/roms/.system/res/scroll.wav"
#define MO_NAVOFF   MO_DIR "/navsound_off"

/* ---------- sonido de navegacion ---------- */
static pid_t mo_nav_pid = 0;
static pid_t mo_nav_pids[4];
/* cada clic se deja terminar (no SIGKILL) y se recogen los terminados */
static void mo_nav_keep(pid_t p) {
    for (int i = 0; i < 4; i++) if (mo_nav_pids[i] > 0 && waitpid(mo_nav_pids[i], NULL, WNOHANG) != 0) mo_nav_pids[i] = 0;
    for (int i = 0; i < 4; i++) if (!mo_nav_pids[i]) { mo_nav_pids[i] = p; return; }
}
static void Mo_click(void) {
    if (access(MO_NAVOFF, F_OK) == 0 || access(MO_SCROLL, R_OK) != 0) return;
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    char *av[] = { "aplay", "-q", MO_SCROLL, NULL };
    pid_t pid;
    if (posix_spawnp(&pid, "aplay", &fa, NULL, av, environ) == 0) mo_nav_keep(pid);
    posix_spawn_file_actions_destroy(&fa);
}
/* nav_new (declarado en el .c) lo llena poll_input con pulsaciones nuevas (sin repeticion). Se consume una vez por cuadro. */
static void Mo_navTake(void) {
    if (nav_new) { nav_new = 0; Mo_click(); }
}


/* ---------- capturas de pantalla (R1 + R2): /storage/roms/Screenshots/AAAAMMDD-HHMMSS.png, con flash de camara ---------- */
#define MO_SHOT_WAV "/storage/roms/.system/res/screenshot.wav"
static void Mo_playFile(const char *wav) {
    if (access(wav, R_OK) != 0) return;
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    char *av[] = { "aplay", "-q", (char *)wav, NULL };
    pid_t pid;
    posix_spawnp(&pid, "aplay", &fa, NULL, av, environ);
    posix_spawn_file_actions_destroy(&fa);
}
static void Mo_flashStep(SDL_Renderer *r, SDL_Texture *tex, int alpha) {
    Uint8 pr, pg, pb, pa;
    SDL_BlendMode pm;
    SDL_GetRenderDrawColor(r, &pr, &pg, &pb, &pa);
    SDL_GetRenderDrawBlendMode(r, &pm);
    if (tex) MO_COPY(r, tex, NULL, NULL);
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(r, 255, 255, 255, alpha);
    SDL_RenderFillRect(r, NULL);
    SDL_SetRenderDrawBlendMode(r, pm);
    SDL_SetRenderDrawColor(r, pr, pg, pb, pa);
    real_present(r);
    SDL_Delay(14);
}
static void Mo_shot(SDL_Renderer *r) {
    if (!shot_req) return;
    shot_req = 0;
    int w = 0, h = 0;
    SDL_GetRendererOutputSize(r, &w, &h);
    if (w <= 0 || h <= 0) return;
    SDL_Surface *sf = SDL_CreateRGBSurfaceWithFormat(0, w, h, 32, SDL_PIXELFORMAT_ARGB8888);
    if (!sf) return;
    if (SDL_RenderReadPixels(r, NULL, SDL_PIXELFORMAT_ARGB8888, sf->pixels, sf->pitch) != 0) { SDL_FreeSurface(sf); return; }
    for (int y = 0; y < h; y++) {
        Uint32 *px = (Uint32 *)((Uint8 *)sf->pixels + y * sf->pitch);
        for (int x = 0; x < w; x++) px[x] |= 0xFF000000u;
    }
    SDL_Texture *tex = SDL_CreateTextureFromSurface(r, sf);
    Mo_playFile(MO_SHOT_WAV);
    for (int a = 64; a < 255; a += 64) Mo_flashStep(r, tex, a);
    Mo_flashStep(r, tex, 255);
    mkdir("/storage/roms/Screenshots", 0755);
    time_t t = time(NULL);
    struct tm tmv;
    char name[64], path[200];
    if (localtime_r(&t, &tmv)) {
        strftime(name, sizeof(name), "%Y%m%d-%H%M%S", &tmv);
        snprintf(path, sizeof(path), "/storage/roms/Screenshots/%s.png", name);
        for (int n = 2; access(path, F_OK) == 0 && n < 100; n++) snprintf(path, sizeof(path), "/storage/roms/Screenshots/%s-%d.png", name, n);
        int (*savepng)(SDL_Surface *, const char *) = NULL;
        void *lib = dlopen("libSDL2_image-2.0.so.0", RTLD_NOW);
        if (lib) savepng = (int (*)(SDL_Surface *, const char *))dlsym(lib, "IMG_SavePNG");
        if (!savepng || savepng(sf, path) != 0) {
            snprintf(path + strlen(path) - 4, 6, ".bmp");
            SDL_SaveBMP(sf, path);
        }
    }
    for (int a = 255; a > 0; a -= 28) Mo_flashStep(r, tex, a);
    if (tex) { MO_COPY(r, tex, NULL, NULL); SDL_DestroyTexture(tex); }
    SDL_FreeSurface(sf);
}

/* ---------- bajar el audio del juego mientras suena la musica ---------- */
static int duck_cur = 256, duck_target = 256;
static uint32_t duck_chk = 0;
static SDL_AudioFormat duck_fmt = AUDIO_S16SYS;
static void Duck_apply(Uint8 *stream, int len) {
    uint32_t t = SDL_GetTicks();
    if (t - duck_chk >= 250) { duck_chk = t; duck_target = access("/tmp/musicd.playing", F_OK) == 0 ? 110 : 256; }
    if (duck_cur == 256 && duck_target == 256) return;
    int from = duck_cur, to = duck_cur;
    if (to < duck_target) { to += 24; if (to > duck_target) to = duck_target; }
    else if (to > duck_target) { to -= 24; if (to < duck_target) to = duck_target; }
    duck_cur = to;
    if (duck_fmt == AUDIO_S16SYS) {
        int16_t *p = (int16_t *)stream; int n = len / 2;
        for (int i = 0; i < n; i++) {
            int g = from + (to - from) * i / (n ? n : 1);
            p[i] = (int16_t)((p[i] * g) >> 8);
        }
    } else if (duck_fmt == AUDIO_F32SYS) {
        float *p = (float *)stream; int n = len / 4;
        for (int i = 0; i < n; i++) {
            int g = from + (to - from) * i / (n ? n : 1);
            p[i] = p[i] * (float)g / 256.0f;
        }
    }
}

/* ---------- daemon de musica ---------- */
typedef struct { int ok, playing, paused, shuffle, repeat, count, idx, book, speed, pos, dur; char artist[192], title[192], cover[128]; } MoSt;
static MoSt mo;
static char mo_cov_key[400] = "";
static SDL_Texture *mo_cov = NULL;
static int mo_cov_w = 0, mo_cov_h = 0;
static uint32_t mo_flash_until = 0;
static int mo_flash_idx = -1;

static void Mo_read(MoSt *s) {
    memset(s, 0, sizeof(*s));
    s->idx = -1;
    FILE *f = fopen(MO_STATUS, "r");
    if (!f) return;
    char ln[600];
    while (fgets(ln, sizeof(ln), f)) {
        size_t n = strlen(ln);
        while (n && (ln[n - 1] == '\n' || ln[n - 1] == '\r')) ln[--n] = 0;
        char *v = strchr(ln, '=');
        if (!v) continue;
        *v++ = 0;
        if (!strcmp(ln, "state")) { s->playing = !strcmp(v, "play"); s->paused = !strcmp(v, "pause"); }
        else if (!strcmp(ln, "shuffle")) s->shuffle = atoi(v);
        else if (!strcmp(ln, "repeat")) s->repeat = atoi(v);
        else if (!strcmp(ln, "count")) s->count = atoi(v);
        else if (!strcmp(ln, "idx")) s->idx = atoi(v);
        else if (!strcmp(ln, "book")) s->book = atoi(v);
        else if (!strcmp(ln, "pos")) s->pos = atoi(v);
        else if (!strcmp(ln, "dur")) s->dur = atoi(v);
        else if (!strcmp(ln, "artist")) snprintf(s->artist, sizeof(s->artist), "%s", v);
        else if (!strcmp(ln, "title")) snprintf(s->title, sizeof(s->title), "%s", v);
        else if (!strcmp(ln, "cover")) snprintf(s->cover, sizeof(s->cover), "%s", v);
    }
    fclose(f);
    s->ok = 1;
}

static void Mo_spawn(void) {
    FILE *f = fopen(MO_PID, "r");
    if (f) {
        int p = 0;
        if (fscanf(f, "%d", &p) != 1) p = 0;
        fclose(f);
        if (p > 1 && kill(p, 0) == 0) return;
    }
    if (system("'" MO_BIN "/musicd.elf' '" MO_DIR "' '" MO_BIN "' >/dev/null 2>&1")) {}
    for (int i = 0; i < 20 && access(MO_CMD, F_OK) != 0; i++) usleep(50000);
}

static void Mo_cmd(const char *c) {
    Mo_spawn();
    int fd = open(MO_CMD, O_WRONLY | O_NONBLOCK);
    if (fd < 0) return;
    char b[300];
    int n = snprintf(b, sizeof(b), "%s\n", c);
    if (write(fd, b, n) < 0) {}
    close(fd);
}

/* ---------- dibujo ---------- */
static void Mo_rect(SDL_Renderer *r, int x, int y, int w, int h, int cr, int cg, int cb, int ca) {
    SDL_SetRenderDrawColor(r, cr, cg, cb, ca);
    SDL_Rect d = { x, y, w, h };
    SDL_RenderFillRect(r, &d);
}
static void Mo_tri(SDL_Renderer *r, int x, int y, int w, int h, int dir, int c) {
    for (int i = 0; i < w; i++) {
        int hh = h - (h * i) / w;
        if (hh < 1) hh = 1;
        int cx = dir > 0 ? x + i : x + w - 1 - i;
        Mo_rect(r, cx, y + (h - hh) / 2, 1, hh, c, c, c, 255);
    }
}
/* c < 0: the gray of the hint capsules (#202420) */
static void Mo_pill(SDL_Renderer *r, int x, int y, int w, int h, int c) {
    int rad = h / 2;
    if (w < h) w = h;
    for (int j = 0; j < h; j++) {
        int dy = abs(2 * j + 1 - h);
        int inset = 0;
        if (dy > 0) {
            int q4 = 4 * rad * rad - dy * dy;
            int sq = 0;
            while ((sq + 1) * (sq + 1) <= (q4 > 0 ? q4 : 0)) sq++;
            inset = rad - (sq + 1) / 2;
            if (inset < 0) inset = 0;
        }
        if (c < 0) Mo_rect(r, x + inset, y + j, w - inset * 2, 1, 0x20, 0x24, 0x20, 255);
        else Mo_rect(r, x + inset, y + j, w - inset * 2, 1, c, c, c, 255);
    }
}
/* i: 1 anterior, 2 play/pausa, 3 siguiente */
static void Mo_icon(SDL_Renderer *r, int i, int cx, int cy, int h, int hot) {
    int col = hot ? 0 : 255;
    int u = h / 4, t = 2 * S;
    if (mo.book && i != 2) {   /* audiobook: 30 s back / forward */
        SDL_Color tc = { col, col, col, 255 };
        int nw = text_w(f_tiny, "30"), nh = 0;
        text_size(f_tiny, "Ag", NULL, &nh);
        int tw2 = u * 3 / 2 + 2 * S + nw, x0 = cx - tw2 / 2;
        if (i == 1) {
            Mo_tri(r, x0, cy - u * 4 / 5, u * 3 / 2, u * 8 / 5, -1, col);
            text_tl(r, f_tiny, "30", x0 + u * 3 / 2 + 2 * S, cy - nh / 2, tc);
        } else {
            text_tl(r, f_tiny, "30", x0, cy - nh / 2, tc);
            Mo_tri(r, x0 + nw + 2 * S, cy - u * 4 / 5, u * 3 / 2, u * 8 / 5, 1, col);
        }
        return;
    }
    if (i == 2) {
        if (mo.playing) {
            Mo_rect(r, cx - u * 6 / 5, cy - u, u * 4 / 5 + 1, u * 2, col, col, col, 255);
            Mo_rect(r, cx + u * 2 / 5, cy - u, u * 4 / 5 + 1, u * 2, col, col, col, 255);
        } else Mo_tri(r, cx - u * 2 / 3, cy - u, u * 2, u * 2, 1, col);
    } else if (i == 3) {
        Mo_tri(r, cx - u, cy - u * 4 / 5, u * 3 / 2, u * 8 / 5, 1, col);
        Mo_rect(r, cx + u / 2 + 1, cy - u * 4 / 5, t, u * 8 / 5, col, col, col, 255);
    } else {
        Mo_tri(r, cx - u / 2 + 1, cy - u * 4 / 5, u * 3 / 2, u * 8 / 5, -1, col);
        Mo_rect(r, cx - u - t, cy - u * 4 / 5, t, u * 8 / 5, col, col, col, 255);
    }
}
static void Mo_text(SDL_Renderer *r, void *f, const char *s, int cx, int y, int maxw, SDL_Color c) {
    if (!s[0]) return;
    char out[300];
    snprintf(out, sizeof(out), "%s", s);
    int n = (int)strlen(out);
    while (n > 3 && text_w(f, out) > maxw) {
        n--;
        while (n > 0 && (out[n] & 0xC0) == 0x80) n--;   /* no cortar a mitad de un caracter UTF-8 */
        out[n] = 0;
        if (n >= 3) { out[n - 1] = '.'; out[n - 2] = '.'; out[n - 3] = '.'; }
    }
    text_tl(r, f, out, cx - text_w(f, out) / 2, y, c);
}
static void Mo_fmt(char *o, int sec) { if (sec < 0) sec = 0; sprintf(o, "%d:%02d", sec / 60, sec % 60); }

static void Mo_loadCover(SDL_Renderer *r) {
    char key[400];
    snprintf(key, sizeof(key), "%s|%s", mo.cover, mo.title);
    if (!strcmp(key, mo_cov_key)) return;
    snprintf(mo_cov_key, sizeof(mo_cov_key), "%s", key);
    if (mo_cov) { SDL_DestroyTexture(mo_cov); mo_cov = NULL; }
    if (mo.cover[0] && img_ready()) {
        SDL_Surface *sf = p_imgload(mo.cover);
        if (sf) { mo_cov_w = sf->w; mo_cov_h = sf->h; mo_cov = SDL_CreateTextureFromSurface(r, sf); SDL_FreeSurface(sf); }
    }
}

/* ---------- visualizer (replaces the cover; SELECT cycles; the choice is shared with the Player) ---------- */
#define MO_VIS_PATH "/tmp/musicd.vis"
#define MO_VIS_FILE MO_DIR "/music/visualizer.txt"
#define MO_VIS_B 24
#define MO_VIS_STYLES 6
static int mo_vis = 0;
static float mo_vis_lv[MO_VIS_B], mo_vis_pk[MO_VIS_B], mo_vis_pv[MO_VIS_B];
static uint32_t mo_vis_t = 0;
typedef struct { int r, g, b; } MoC;
static void Mo_visLoad(void) {
    FILE *f = fopen(MO_VIS_FILE, "r");
    int v = 0;
    if (f) { if (fscanf(f, "%d", &v) != 1) v = 0; fclose(f); }
    mo_vis = (v >= 0 && v <= MO_VIS_STYLES) ? v : 0;
}
static void Mo_visNext(void) {
    mo_vis = (mo_vis + 1) % (MO_VIS_STYLES + 1);
    FILE *f = fopen(MO_VIS_FILE, "w");
    if (f) { fprintf(f, "%d\n", mo_vis); fclose(f); }
}
static void Mo_visUpdate(void) {
    uint32_t now = SDL_GetTicks();
    if (mo_vis_t && now - mo_vis_t < 33) return;   /* 30 steps per second, like the Player */
    mo_vis_t = now;
    unsigned char b[MO_VIS_B];
    memset(b, 0, sizeof b);
    if (mo.playing) {
        FILE *f = fopen(MO_VIS_PATH, "rb");
        if (f) { if (fread(b, 1, MO_VIS_B, f) != MO_VIS_B) memset(b, 0, sizeof b); fclose(f); }
    }
    for (int i = 0; i < MO_VIS_B; i++) {
        float v = b[i] / 255.0f;
        if (v > mo_vis_lv[i]) mo_vis_lv[i] = v; else mo_vis_lv[i] -= (mo_vis_lv[i] - v) * 0.22f;
        if (mo_vis_lv[i] < 0.01f) mo_vis_lv[i] = 0;
        if (mo_vis_lv[i] >= mo_vis_pk[i]) { mo_vis_pk[i] = mo_vis_lv[i]; mo_vis_pv[i] = 0; }
        else { mo_vis_pv[i] += 0.004f; mo_vis_pk[i] -= mo_vis_pv[i]; if (mo_vis_pk[i] < mo_vis_lv[i]) mo_vis_pk[i] = mo_vis_lv[i]; }
    }
}
static float Mo_visCol(const float *a, int i, int n) {
    int lo = i * MO_VIS_B / n, hi = (i + 1) * MO_VIS_B / n;
    if (hi <= lo) hi = lo + 1;
    float m = 0;
    for (int k = lo; k < hi; k++) if (a[k] > m) m = a[k];
    return m;
}
static int mw_lerp(int a, int b, int t) { return a + (b - a) * t / 255; }
static MoC mw_c(int r, int g, int b) { MoC c = { r, g, b }; return c; }
static float mw_sin(float x) {
    const float PI = 3.14159265f;
    while (x > PI) x -= 2 * PI;
    while (x < -PI) x += 2 * PI;
    if (x > PI / 2) x = PI - x;
    if (x < -PI / 2) x = -PI - x;
    float x2 = x * x;
    return x * (1 - x2 / 6 * (1 - x2 / 20 * (1 - x2 / 42 * (1 - x2 / 72))));
}
static MoC mw_hsv(int h, int sat, int val) {
    h %= 360; int sec = h / 60, f = (h % 60) * 255 / 60;
    int p = val * (255 - sat) / 255, q = val * (255 - sat * f / 255) / 255, t = val * (255 - sat * (255 - f) / 255) / 255;
    int r = val, g = t, b = p;
    if (sec == 1) { r = q; g = val; b = p; } else if (sec == 2) { r = p; g = val; b = t; }
    else if (sec == 3) { r = p; g = q; b = val; } else if (sec == 4) { r = t; g = p; b = val; } else if (sec == 5) { r = val; g = p; b = q; }
    return mw_c(r, g, b);
}
static void Mo_fc(SDL_Renderer *r, int x, int y, int w, int h, MoC c) { Mo_rect(r, x, y, w, h, c.r, c.g, c.b, 255); }
static void mw_dot(SDL_Renderer *r, int cx, int cy, int rad, MoC c) {
    for (int dy = -rad; dy <= rad; dy++) {
        int half = 0; while ((half + 1) * (half + 1) + dy * dy <= rad * rad) half++;
        Mo_fc(r, cx - half, cy + dy, 2 * half + 1, 1, c);
    }
}
static void Mo_drawVis(SDL_Renderer *r, int x, int y, int sz) {
    Mo_visUpdate();
    Mo_rect(r, x, y, sz, sz, 0x16, 0x16, 0x1e, 255);
    int m = sz / 16, ax = x + m, ay = y + m, aw = sz - 2 * m, ah = sz - 2 * m;
    int st = mo_vis;
    if (st == 1 || st == 4) {
        int n = st == 1 ? 12 : 16, rows = 16, cw = aw / n, ch = ah / rows, g = S;
        int ox = ax + (aw - cw * n) / 2;
        for (int c = 0; c < n; c++) {
            float lv = Mo_visCol(mo_vis_lv, c, n), pk = Mo_visCol(mo_vis_pk, c, n);
            int lit = (int)(lv * rows + 0.5f), pr = (int)(pk * rows + 0.5f);
            for (int k = 0; k < lit; k++) {
                int yy = ay + ah - (k + 1) * ch, t = k * 255 / (rows - 1);
                MoC col = st == 1 ? mw_c(mw_lerp(255, 224, t), mw_lerp(128, 64, t), mw_lerp(16, 112, t))
                                  : mw_c(mw_lerp(255, 224, t), mw_lerp(0, 24, t), mw_lerp(255, 120, t));
                Mo_fc(r, ox + c * cw, yy, cw - g, ch - g, col);
            }
            if (pr > lit && pr <= rows) {
                int yy = ay + ah - pr * ch;
                if (st == 1) Mo_fc(r, ox + c * cw, yy, cw - g, ch - g, mw_c(255, 170, 205));
                else Mo_fc(r, ox + c * cw, yy + ch / 3, cw - g, ch / 3, mw_c(176, 64, 196));
            }
        }
    } else if (st == 2) {
        int n = 16, rows = 16, cw = aw / n, ch = ah / rows, rad = (cw < ch ? cw : ch) * 2 / 5;
        if (rad < 1) rad = 1;
        int ox = ax + (aw - cw * n) / 2;
        for (int c = 0; c < n; c++) {
            int lit = (int)(Mo_visCol(mo_vis_lv, c, n) * rows + 0.5f);
            for (int k = 0; k < rows; k++) {
                int t = k * 255 / (rows - 1);
                MoC col = k < lit ? mw_c(mw_lerp(240, 74, t), mw_lerp(248, 168, t), mw_lerp(255, 255, t)) : mw_c(44, 52, 68);
                mw_dot(r, ox + c * cw + cw / 2, ay + ah - k * ch - ch / 2, rad, col);
            }
        }
    } else if (st == 3) {
        int n = 10, rows = 18, cw = aw / n, ch = ah / rows, g = S;
        int ox = ax + (aw - cw * n) / 2;
        for (int c = 0; c < n; c++) {
            int lit = (int)(Mo_visCol(mo_vis_lv, c, n) * rows + 0.5f);
            MoC col = mw_hsv(290 + c * 350 / n, 230, 240);
            for (int k = 0; k < lit; k++) Mo_fc(r, ox + c * cw, ay + ah - (k + 1) * ch, cw - g, ch - g, col);
        }
    } else if (st == 5) {
        int n = 12, cw = aw / n, bw = cw * 3 / 5, ox = ax + (aw - cw * n) / 2, step = S;
        for (int c = 0; c < n; c++) {
            float lv = Mo_visCol(mo_vis_lv, c, n), pk = Mo_visCol(mo_vis_pk, c, n);
            int bh = (int)(lv * ah), bx = ox + c * cw + (cw - bw) / 2;
            for (int k = 0; k < bh; k += step) {
                int t = bh > 1 ? k * 255 / bh : 0;
                Mo_fc(r, bx, ay + ah - k - step, bw, step, mw_c(mw_lerp(224, 255, t), mw_lerp(32, 214, t), mw_lerp(96, 32, t)));
            }
            int py = ay + ah - (int)(pk * ah) - 2 * step;
            if (pk > 0.03f) Mo_fc(r, bx, py, bw, step, mw_c(255, 226, 120));
        }
    } else if (st == 6) {
        static float phase = 0;
        static uint32_t ph_t = 0;
        uint32_t now = SDL_GetTicks();
        if (!ph_t || now - ph_t >= 33) { ph_t = now; phase += 0.10f; }
        int lines = 12, cy = ay + ah / 2, step = S, th = S;
        for (int k = 0; k < lines; k++) {
            int prev = 0x7fffffff;
            for (int px = 0; px < aw; px += step) {
                float u = (float)px / aw, fi = u * (MO_VIS_B - 1);
                int i0 = (int)fi; if (i0 >= MO_VIS_B - 1) i0 = MO_VIS_B - 2;
                float fr = fi - i0, a = mo_vis_lv[i0] * (1 - fr) + mo_vis_lv[i0 + 1] * fr;
                float env = 0.05f + a * 0.95f;
                float wave = mw_sin(6.2832f * 1.1f * u + phase + k * 0.16f);
                int py = cy + (int)(env * ah * 0.46f * wave);
                int t = (int)(u * 255);
                MoC col = mw_c(mw_lerp(40, 255, t), mw_lerp(230, 235, t), mw_lerp(255, 40, t));
                int y0 = (prev == 0x7fffffff || prev > py) ? py : prev, y1 = (prev == 0x7fffffff || prev < py) ? py : prev;
                Mo_fc(r, ax + px, y0, step, y1 - y0 + th, col);
                prev = py;
            }
        }
    }
}

static void Mo_draw(SDL_Renderer *r, int sel) {
    SDL_Color white = { 255, 255, 255, 255 }, gray = { 153, 153, 153, 255 };
    draw_game(r);
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(r, 0, 0, 0, 218);
    SDL_RenderFillRect(r, NULL);

    Mo_loadCover(r);
    int cs = 96 * S, cx = (SCR - cs) / 2, cy = 56 * S;
    if (mo_vis > 0) Mo_drawVis(r, cx, cy, cs);
    else if (mo_cov) {
        int dw = cs, dh = cs;
        if (mo_cov_w > mo_cov_h) dh = cs * mo_cov_h / mo_cov_w; else dw = cs * mo_cov_w / mo_cov_h;
        SDL_Rect d = { cx + (cs - dw) / 2, cy + (cs - dh) / 2, dw, dh };
        MO_COPY(r, mo_cov, NULL, &d);
    } else {
        Mo_rect(r, cx, cy, cs, cs, 0x26, 0x26, 0x26, 255);
        text_tl(r, f_small, "MUSIC", cx + (cs - text_w(f_small, "MUSIC")) / 2, cy + cs / 2 - 8 * S, (SDL_Color){ 90, 90, 90, 255 });
    }
    int maxw = SCR - PAD * 2;
    Mo_text(r, f_large, mo.title[0] ? mo.title : "Nothing playing", SCR / 2, cy + cs + 8 * S, maxw, mo.title[0] ? white : gray);
    if (mo.artist[0]) Mo_text(r, f_medium, mo.artist, SCR / 2, cy + cs + 32 * S, maxw, gray);

    int pw = 170 * S, px = (SCR - pw) / 2, py = cy + cs + 58 * S;
    Mo_rect(r, px, py, pw, 3 * S, 51, 51, 51, 255);
    if (mo.dur > 0) {
        int fw = (int)((long long)pw * (mo.pos > mo.dur ? mo.dur : mo.pos) / mo.dur);
        Mo_rect(r, px, py, fw, 3 * S, 255, 255, 255, 255);
    }
    char a[16], b[16];
    Mo_fmt(a, mo.pos); Mo_fmt(b, mo.dur);
    text_tl(r, f_tiny, a, px, py + 5 * S, gray);
    text_tl(r, f_tiny, b, px + pw - text_w(f_tiny, b), py + 5 * S, gray);

    int h = 20 * S, w = 34 * S, gap = 5 * S, y = 327 * S;
    int x0 = (SCR - (3 * w + 2 * gap)) / 2;
    for (int i = 1; i <= 3; i++) {
        int bx = x0 + (i - 1) * (w + gap);
        int hot = (i == sel) || (i == mo_flash_idx && SDL_GetTicks() < mo_flash_until);
        Mo_pill(r, bx, y, w, h, hot ? 255 : -1);
        Mo_icon(r, i, bx + w / 2, y + h / 2, h, hot);
    }
    const char *back[] = { "B", "BACK", NULL };
    {
        int bw = BTN_MARGIN * 2 + btn_width(back[0], back[1]);
        pill(r, A_GRAY_PILL, PAD, SCR - PAD - PILL, bw, PILL);
        blit_button(r, back[1], back[0], PAD + BTN_MARGIN, SCR - PAD - PILL + BTN_MARGIN);
    }
}


/* botones del Mini Player + aviso "L2 + R2" que parpadea suave (como en el Home de MinUI) */
static uint32_t mo_bar_chk = 0;
static int Mo_th(void *f) { int th = 0; text_size(f, "Ag", NULL, &th); return th; }
static void Mo_text_a(SDL_Renderer *r, void *f, const char *s, int x, int y, SDL_Color c, int alpha) {
    if (!f || !p_render || !s[0]) return;
    SDL_Surface *sf = p_render(f, s, c);
    if (!sf) return;
    SDL_Texture *t = SDL_CreateTextureFromSurface(r, sf);
    if (t) {
        SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
        SDL_SetTextureAlphaMod(t, alpha);
        SDL_Rect d = { x, y, sf->w, sf->h };
        MO_COPY(r, t, NULL, &d);
        SDL_DestroyTexture(t);
    }
    SDL_FreeSurface(sf);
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

/* icono de la nota de la hoja de assets, como textura blanca reducida con promedio de area */
static SDL_Texture* Mo_noteTex(SDL_Renderer *r, int h, int *ow) {
    static SDL_Texture *t = NULL; static int th = 0, tw = 0;
    if (t && th == h) { *ow = tw; return t; }
    if (t) { SDL_DestroyTexture(t); t = NULL; }
    int w = h * MU_NOTE_W / MU_NOTE_H; if (w < 1) w = 1;
    SDL_Surface *c = SDL_CreateRGBSurfaceWithFormat(0, w, h, 32, SDL_PIXELFORMAT_ARGB8888);
    if (!c) return NULL;
    Uint32 *px = (Uint32 *)c->pixels;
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
    t = SDL_CreateTextureFromSurface(r, c);
    SDL_FreeSurface(c);
    if (t) { SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND); th = h; tw = w; *ow = w; }
    return t;
}
/* PLAYER fijo 10 s; luego (4 s): PLAYER 100->0, L2+R2 0->100, 100->0, PLAYER 0->100; y otra vez 10 s */
static void Mo_capsPhase(int *which, int *alpha) {
    static uint32_t epoch = 0, last = 0;
    uint32_t now = SDL_GetTicks();
    if (!last || now - last > 1000) epoch = now;   /* al volver a la pantalla se cuentan otros 10 s */
    last = now;
    uint32_t t = (now - epoch) % (10000 + 4000);
    if (t < 10000) { *which = 0; *alpha = 255; return; }
    t -= 10000;
    int seg = t / 1000;
    long x = t % 1000, sm = x * x * (3000 - 2 * x) / 1000000, a;
    int w;
    if (seg == 0) { w = 0; a = 1000 - sm; }
    else if (seg == 1) { w = 1; a = sm; }
    else if (seg == 2) { w = 1; a = 1000 - sm; }
    else { w = 0; a = sm; }
    *which = w; *alpha = (int)(a * 255 / 1000);
}
/* MaxUI Options > Player Hint: Enable (predeterminado) / Disable. El archivo player_hint_off existe = Disable */
static int Mo_hintOn(void) {
    static uint32_t at = 0;
    static int on = 1;
    uint32_t now = SDL_GetTicks();
    if (!at || now - at > 1000) {
        at = now ? now : 1;
        const char *ud = getenv("SHARED_USERDATA_PATH");
        char fp[400];
        snprintf(fp, sizeof(fp), "%s/player_hint_off", (ud && ud[0]) ? ud : "/storage/roms/.userdata/shared");
        on = access(fp, F_OK) != 0;
    }
    return on;
}
/* capsula con opacidad (Mo_pill de cada archivo es opaca) */
static void Mo_capsPill(SDL_Renderer *r, int x, int y, int w, int h, int c, int a) {
    int rad = h / 2;
    for (int j = 0; j < h; j++) {
        int dy = abs(2 * j + 1 - h), inset = 0;
        if (dy > 0) {
            int q4 = 4 * rad * rad - dy * dy, sq = 0;
            while ((sq + 1) * (sq + 1) <= (q4 > 0 ? q4 : 0)) sq++;
            inset = rad - (sq + 1) / 2;
            if (inset < 0) inset = 0;
        }
        Mo_rect(r, x + inset, y + j, w - inset * 2, 1, c, c, c, a);
    }
}
static void Mo_bar(SDL_Renderer *r) {
    uint32_t now = SDL_GetTicks();
    if (!mo_bar_chk || now - mo_bar_chk >= 400) { mo_bar_chk = now; Mo_read(&mo); }
    if (!Mo_hintOn()) return;
    int h = 20 * S, y = 327 * S, pad = 7 * S, gap = 4 * S;
    int th = 0;
    text_size(f_tiny, "Ag", NULL, &th);
    int iw = 0;
    SDL_Texture *nt = Mo_noteTex(r, th, &iw);
    int cw = pad * 2 + iw + gap + text_w(f_tiny, "PLAYER");   /* el tamaño justo de "♫ PLAYER" */
    int x = (SCR - cw) / 2;
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    int which, alpha;
    Mo_capsPhase(&which, &alpha);
    Mo_capsPill(r, x, y, cw, h, 0, alpha);   /* la capsula tambien aparece y desaparece con el contenido */
    SDL_Color white = { 255, 255, 255, 255 };
    if (which == 0) {
        int cx = x + pad;
        if (nt) {
            SDL_SetTextureAlphaMod(nt, alpha);
            SDL_Rect d = { cx, y + (h - th) / 2, iw, th };
            MO_COPY(r, nt, NULL, &d);
        }
        Mo_text_a(r, f_tiny, "PLAYER", cx + iw + gap, y + (h - th) / 2, white, alpha);
    } else {
        Mo_text_a(r, f_tiny, "L2+R2", x + (cw - text_w(f_tiny, "L2+R2")) / 2, y + (h - th) / 2, white, alpha);
    }
}

/* Mini Player dentro del menu del overlay. Sale con B o L2+R2. Devuelve 2 si hay que cerrar el overlay (POWER). */
static int Mo_run(SDL_Renderer *r) {
    int sel = 2, ret = 0;
    uint32_t next_poll = 0;
    Mo_click();
    mo_flash_idx = -1; mo_flash_until = 0;
    Mo_spawn();
    Mo_read(&mo);
    Mo_visLoad();
    poll_input();
    nav_new = 0;
    MO_CLEAR_CHORD();
    while (1) {
        if (MO_POWER(r) == 2) { ret = 2; break; }
        uint32_t k = poll_input();
        Mo_navTake();
        uint32_t now = SDL_GetTicks();
        if (now >= next_poll) { next_poll = now + 400; Mo_read(&mo); }
        if (k & K_B) break;
        if (MO_TAKE_CHORD()) break;
        if (k & K_SELECT) Mo_visNext();
        if (k & K_START) { Mo_cmd("toggle"); mo_flash_idx = 2; mo_flash_until = now + 220; next_poll = now + 150; }
        if (k & K_L1) { Mo_cmd("prev"); mo_flash_idx = 1; mo_flash_until = now + 220; next_poll = now + 150; }
        if (k & K_R1) { Mo_cmd("next"); mo_flash_idx = 3; mo_flash_until = now + 220; next_poll = now + 150; }
        if (k & K_LEFT) { if (sel > 1) sel--; }
        else if (k & K_RIGHT) { if (sel < 3) sel++; }
        else if (k & K_A) {
            Mo_cmd(sel == 1 ? "prev" : sel == 3 ? "next" : "toggle");
            next_poll = now + 150;
        }
        Mo_draw(r, sel);
        Mo_shot(r);
        real_present(r);
        SDL_Delay(16);
    }
    if (mo_cov) { SDL_DestroyTexture(mo_cov); mo_cov = NULL; mo_cov_key[0] = 0; }
    poll_input();
    nav_new = 0;
    return ret;
}
#endif
