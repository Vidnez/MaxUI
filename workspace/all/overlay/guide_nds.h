// guide_nds.h: "Guide" for the Nintendo DS overlay. Same behaviour as guide_reader.h (minarch), renderer based.
// Reads SD/Guides/<console tag>/<game name>.txt, keeps the position and text size in .userdata/shared/guides/.
// Included by overlay_nds.c after mu_overlay.h (needs Mo_rect, Mo_pill, text_tl, text_w, f_tiny, f_small, poll_input ...).
#ifndef GUIDE_NDS_H
#define GUIDE_NDS_H

#include <dirent.h>
#include "guide_index.h"

#define GD_FONT        RES "mono.ttf"
#define GD_MAX         48
#define GD_LEVELS      5
#define GD_MAX_BYTES   (8 * 1024 * 1024)
#define GD_ROWS        96

static const int gd_cols[GD_LEVELS] = { 96, 88, 80, 66, 54 };

static char gd_names[GD_MAX][160];
static char gd_labels[GD_MAX][160];
static int  gd_n = 0;
static char gd_tag[64], gd_base[300], gd_dir[700];

typedef struct { char *text; int *off; int n; } GdDoc;

/* ---------- paths and names ---------- */
static const char *Gd_sd(void) {
    const char *sd = getenv("SDCARD_PATH");
    return (sd && sd[0]) ? sd : "/storage/roms";
}
static void Gd_stateFile(char *out, size_t n, const char *name) {
    char d[700];
    snprintf(d, sizeof(d), "%s/.userdata", Gd_sd()); mkdir(d, 0777);
    snprintf(d, sizeof(d), "%s/.userdata/shared", Gd_sd()); mkdir(d, 0777);
    snprintf(d, sizeof(d), "%s/.userdata/shared/guides", Gd_sd()); mkdir(d, 0777);
    snprintf(out, n, "%s/%s", d, name);
}

// tag = the "(NDS)" of the rom folder; base = file name without extension (as minarch does)
static void Gd_romInfo(void) {
    snprintf(gd_tag, sizeof(gd_tag), "NDS");
    gd_base[0] = 0;
    char buf[2048] = "";
    size_t n = 0;
    FILE *f = fopen("/proc/self/cmdline", "r");
    if (f) { n = fread(buf, 1, sizeof(buf) - 1, f); fclose(f); }
    char *last = NULL;
    for (char *p = buf; p < buf + n; p += strlen(p) + 1) last = p;
    if (last && last != buf) {
        char path[700];
        snprintf(path, sizeof(path), "%s", last);
        char *sl = strrchr(path, '/');
        snprintf(gd_base, sizeof(gd_base), "%s", sl ? sl + 1 : path);
        if (sl) {
            *sl = 0;
            char *d = strrchr(path, '/');
            const char *dn = d ? d + 1 : path;
            const char *lp = strrchr(dn, '(');
            const char *rp = lp ? strchr(lp, ')') : NULL;
            if (lp && rp && rp > lp + 1) snprintf(gd_tag, sizeof(gd_tag), "%.*s", (int)(rp - lp - 1), lp + 1);
        }
    } else snprintf(gd_base, sizeof(gd_base), "%s", rom_name);
    char *d = strrchr(gd_base, '.');
    if (d && !strcasecmp(d, ".zip")) *d = 0;
    d = strrchr(gd_base, '.');
    if (d && strlen(d) <= 5 && !strchr(d, ' ')) *d = 0;
}

static int Gd_starts(const char *s, const char *prefix) {
    size_t n = strlen(prefix);
    return n > 0 && !strncasecmp(s, prefix, n);
}
static int Gd_cmp(const void *a, const void *b) { return strcasecmp((const char *)a, (const char *)b); }

static void Gd_find(void) {
    gd_n = 0;
    Gd_romInfo();
    snprintf(gd_dir, sizeof(gd_dir), "%s/Guides/%s", Gd_sd(), gd_tag);
    char trimmed[300];
    snprintf(trimmed, sizeof(trimmed), "%s", gd_base);
    char *p = strstr(trimmed, " (");
    if (p) *p = 0;
    if (strlen(trimmed) < 3) trimmed[0] = 0;

    static char found[GD_MAX][160];
    int n = 0;
    DIR *dir = opendir(gd_dir);
    if (!dir) return;
    struct dirent *e;
    while ((e = readdir(dir)) && n < GD_MAX) {
        const char *name = e->d_name;
        size_t len = strlen(name);
        if (name[0] == '.' || len < 5 || len >= sizeof(found[0]) || strcasecmp(name + len - 4, ".txt")) continue;
        if (Gd_starts(name, gd_base) || (trimmed[0] && Gd_starts(name, trimmed)))
            snprintf(found[n++], sizeof(found[0]), "%s", name);
    }
    closedir(dir);
    qsort(found, n, sizeof(found[0]), Gd_cmp);
    char exact[320];
    snprintf(exact, sizeof(exact), "%s.txt", gd_base);
    for (int i = 0; i < n; i++) if (!strcasecmp(found[i], exact) && i > 0) {
        char tmp[160]; snprintf(tmp, sizeof(tmp), "%s", found[i]);
        memmove(found[1], found[0], (size_t)i * sizeof(found[0]));
        snprintf(found[0], sizeof(found[0]), "%s", tmp);
        break;
    }
    for (int i = 0; i < n; i++) {
        snprintf(gd_names[i], sizeof(gd_names[i]), "%s", found[i]);
        snprintf(gd_labels[i], sizeof(gd_labels[i]), "%s", found[i]);
        gd_labels[i][strlen(gd_labels[i]) - 4] = 0;
    }
    gd_n = n;
}

/* ---------- text loading ---------- */
static int Gd_validUtf8(const unsigned char *s, size_t n) {
    for (size_t i = 0; i < n; ) {
        unsigned char c = s[i];
        int k = c < 0x80 ? 0 : (c >= 0xC2 && c < 0xE0) ? 1 : (c >= 0xE0 && c < 0xF0) ? 2 : (c >= 0xF0 && c < 0xF5) ? 3 : -1;
        if (k < 0) return 0;
        for (int j = 1; j <= k; j++) if (i + j >= n || (s[i + j] & 0xC0) != 0x80) return 0;
        i += 1 + k;
    }
    return 1;
}

static size_t Gd_convert(const unsigned char *in, size_t n, int latin1, char *out) {
    size_t o = 0;
    int col = 0;
#define GDPUT(ch) do { if (out) out[o] = (char)(ch); o++; } while (0)
    for (size_t i = 0; i < n; i++) {
        unsigned char c = in[i];
        if (c == '\r') continue;
        if (c == '\n' || c == '\f') { GDPUT('\n'); col = 0; continue; }
        if (c == '\t') { int k = 8 - (col % 8); while (k--) { GDPUT(' '); col++; } continue; }
        if (c < 32 || c == 127) { GDPUT(' '); col++; continue; }
        if (c < 128) { GDPUT(c); col++; continue; }
        if (latin1) {
            if (c >= 0x80 && c < 0xA0) {
                char rc = ' ';
                if (c == 0x91 || c == 0x92) rc = '\'';
                else if (c == 0x93 || c == 0x94) rc = '"';
                else if (c == 0x96 || c == 0x97) rc = '-';
                else if (c == 0x95) rc = '*';
                GDPUT(rc); col++;
            }
            else { GDPUT(0xC0 | (c >> 6)); GDPUT(0x80 | (c & 63)); col++; }
            continue;
        }
        if ((c & 0xC0) != 0x80) col++;
        GDPUT(c);
    }
#undef GDPUT
    return o;
}

static int Gd_load(const char *path, GdDoc *g) {
    memset(g, 0, sizeof(*g));
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return 0; }
    if (sz > GD_MAX_BYTES) sz = GD_MAX_BYTES;
    unsigned char *raw = malloc((size_t)sz + 1);
    if (!raw) { fclose(f); return 0; }
    size_t got = fread(raw, 1, (size_t)sz, f);
    fclose(f);
    size_t start = 0;
    if (got >= 3 && raw[0] == 0xEF && raw[1] == 0xBB && raw[2] == 0xBF) start = 3;
    int latin1 = !Gd_validUtf8(raw + start, got - start);
    size_t need = Gd_convert(raw + start, got - start, latin1, NULL);
    char *text = malloc(need + 2);
    if (!text) { free(raw); return 0; }
    size_t len = Gd_convert(raw + start, got - start, latin1, text);
    free(raw);
    text[len] = 0;
    int lines = 1;
    for (size_t i = 0; i < len; i++) if (text[i] == '\n') lines++;
    int *off = malloc(sizeof(int) * (size_t)lines);
    if (!off) { free(text); return 0; }
    int n = 0;
    off[n++] = 0;
    for (size_t i = 0; i <= len; i++)
        if (text[i] == '\n') { text[i] = 0; off[n++] = (int)i + 1; }
    if (n > 1 && off[n - 1] >= (int)len) n--;
    g->text = text; g->off = off; g->n = n;
    return 1;
}
static void Gd_free(GdDoc *g) { free(g->text); free(g->off); memset(g, 0, sizeof(*g)); }

/* ---------- remembered position / size (same files and key format as minarch) ---------- */
static void Gd_posLoad(const char *key, int *line, int *hcol) {
    *line = 0; *hcol = 0;
    char pf[760]; Gd_stateFile(pf, sizeof(pf), "positions.txt");
    FILE *f = fopen(pf, "r");
    if (!f) return;
    char ln[900];
    while (fgets(ln, sizeof(ln), f)) {
        int a = 0, b = 0, off = 0;
        if (sscanf(ln, "%d\t%d\t%n", &a, &b, &off) >= 2 && off > 0) {
            char *k = ln + off;
            size_t l = strlen(k);
            while (l && (k[l - 1] == '\n' || k[l - 1] == '\r')) k[--l] = 0;
            if (!strcmp(k, key)) { *line = a; *hcol = b; break; }
        }
    }
    fclose(f);
}
static void Gd_posSave(const char *key, int line, int hcol) {
    char pf[760], tmp[780];
    Gd_stateFile(pf, sizeof(pf), "positions.txt");
    snprintf(tmp, sizeof(tmp), "%s.tmp", pf);
    FILE *o = fopen(tmp, "w");
    if (!o) return;
    FILE *f = fopen(pf, "r");
    if (f) {
        char ln[900];
        while (fgets(ln, sizeof(ln), f)) {
            int a = 0, b = 0, off = 0;
            if (sscanf(ln, "%d\t%d\t%n", &a, &b, &off) >= 2 && off > 0) {
                char k[900];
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
    rename(tmp, pf);
}
static int Gd_sizeLoad(void) {
    int v = 2;
    char pf[760]; Gd_stateFile(pf, sizeof(pf), "size.txt");
    FILE *f = fopen(pf, "r");
    if (f) { if (fscanf(f, "%d", &v) != 1) v = 2; fclose(f); }
    return (v >= 0 && v < GD_LEVELS) ? v : 2;
}
static void Gd_sizeSave(int v) {
    char pf[760]; Gd_stateFile(pf, sizeof(pf), "size.txt");
    FILE *f = fopen(pf, "w");
    if (f) { fprintf(f, "%d\n", v); fclose(f); }
}

/* ---------- font ---------- */
static void (*gd_close)(void *) = NULL;
static int (*gd_skip)(void *) = NULL;

static int Gd_syms(void) {
    static int tried = 0;
    if (tried) return gd_close != NULL;
    tried = 1;
    void *h = dlopen("libSDL2_ttf-2.0.so.0", RTLD_NOW);
    if (!h) { char p[480]; snprintf(p, sizeof(p), "%s/libSDL2_ttf-2.0.so.0", exe_dir); h = dlopen(p, RTLD_NOW); }
    if (!h) return 0;
    gd_close = (void (*)(void *))dlsym(h, "TTF_CloseFont");
    gd_skip = (int (*)(void *))dlsym(h, "TTF_FontLineSkip");
    return gd_close != NULL;
}

static int Gd_adv(void *f) { return (text_w(f, "MMMMMMMMMMMMMMMMMMMM") + 19) / 20; }

static void *Gd_openFont(int level, int avail, int *cw, int *lh) {
    void *f = p_open(GD_FONT, 100);
    if (!f) return NULL;
    int adv = Gd_adv(f);
    gd_close(f);
    if (adv <= 0) adv = 60;
    int pt = avail * 100 / (gd_cols[level] * adv);
    if (pt < 6) pt = 6;
    f = p_open(GD_FONT, pt);
    int a2 = 0;
    while (f) {
        a2 = Gd_adv(f);
        if (a2 * gd_cols[level] <= avail || pt <= 6) break;
        gd_close(f);
        pt--;
        f = p_open(GD_FONT, pt);
    }
    if (!f) return NULL;
    *cw = a2 > 0 ? a2 : 1;
    *lh = gd_skip ? gd_skip(f) : text_size_h(f);
    if (*lh < 4) *lh = 4;
    return f;
}

static void Gd_substr(const char *line, int hcol, int cols, char *out, int outsz) {
    const char *p = line;
    for (int k = 0; k < hcol && *p; k++) { p++; while (((unsigned char)*p & 0xC0) == 0x80) p++; }
    int o = 0, c = 0;
    while (*p && c < cols) {
        do { if (o < outsz - 1) out[o++] = *p; p++; } while (((unsigned char)*p & 0xC0) == 0x80);
        c++;
    }
    out[o] = 0;
}

/* ---------- cursor logic (identical to guide_reader.h) ---------- */
static int Gd_blank(const GdDoc *g, int i) {
    const char *p = g->text + g->off[i];
    while (*p == ' ') p++;
    return !*p;
}
static int Gd_move(const GdDoc *g, int c, int dir, int step) {
    int n = g->n, t = c + dir * step;
    if (t < 0) t = 0;
    if (t > n - 1) t = n - 1;
    int k = t;
    while (k >= 0 && k < n && Gd_blank(g, k)) k += dir;
    if (k < 0 || k >= n) { k = t; while (k >= 0 && k < n && Gd_blank(g, k)) k -= dir; }
    if (k < 0 || k >= n) return c;
    return k;
}
static int Gd_fixTop(int top, int cur, int vis, int n, int m) {
    int maxtop = n > vis ? n - vis : 0;
    if (cur < top + m) top = cur - m;
    if (cur > top + vis - 1 - m) top = cur - (vis - 1 - m);
    if (top > maxtop) top = maxtop;
    if (top < 0) top = 0;
    return top;
}
static void Gd_page(const GdDoc *g, int *top, int *cur, int dir, int lines, int vis, int m) {
    int n = g->n, maxtop = n > vis ? n - vis : 0, ot = *top;
    int nt = ot + dir * lines;
    if (nt > maxtop) nt = maxtop;
    if (nt < 0) nt = 0;
    if (nt != ot) {
        *cur += nt - ot;
        if (*cur < 0) *cur = 0;
        if (*cur > n - 1) *cur = n - 1;
        *cur = Gd_move(g, *cur, dir, 0);
    }
    else *cur = dir < 0 ? Gd_move(g, 0, 1, 0) : Gd_move(g, n - 1, -1, 0);
    *top = Gd_fixTop(nt, *cur, vis, n, m);
}
static void Gd_firstWord(const char *line, int *s, int *e) {
    int c = 0;
    const char *p = line;
    while (*p == ' ') { p++; c++; }
    *s = c;
    while (*p && *p != ' ') { do p++; while (((unsigned char)*p & 0xC0) == 0x80); c++; }
    *e = c;
    if (*e > *s + 16) *e = *s + 16;
}
static int Gd_words(const char *line, int *ws, int *we, int max) {
    int n = 0, c = 0, start = -1;
    for (const char *p = line; ; p++) {
        if (*p && ((unsigned char)*p & 0xC0) == 0x80) continue;
        if (*p && *p != ' ') { if (start < 0) start = c; }
        else if (start >= 0) { if (n < max) { ws[n] = start; we[n] = c; n++; } start = -1; }
        if (!*p) break;
        c++;
    }
    return n;
}
static int Gd_lastVisible(const char *line, int hcol, int vcols, int *s, int *e) {
    int ws[128], we[128], nw = Gd_words(line, ws, we, 128), pick = -1;
    for (int k = 0; k < nw; k++) if (ws[k] >= hcol && we[k] <= hcol + vcols) pick = k;
    if (pick < 0) return 0;
    *s = ws[pick]; *e = we[pick];
    return 1;
}
static int Gd_lineCols(const char *line) {
    int c = 0, last = 0;
    for (const char *p = line; *p; p++) {
        if (((unsigned char)*p & 0xC0) == 0x80) continue;
        c++;
        if (*p != ' ') last = c;
    }
    return last;
}

/* ---------- drawing helpers ---------- */
static SDL_Texture *Gd_circleTex(SDL_Renderer *r, int d) {
    SDL_Surface *c = SDL_CreateRGBSurfaceWithFormat(0, d, d, 32, SDL_PIXELFORMAT_ARGB8888);
    if (!c) return NULL;
    SDL_LockSurface(c);
    for (int py = 0; py < d; py++) {
        Uint32 *row = (Uint32 *)((Uint8 *)c->pixels + py * c->pitch);
        for (int px = 0; px < d; px++) {
            int hit = 0;
            for (int sy = 0; sy < 4; sy++) for (int sx = 0; sx < 4; sx++) {
                int dx = (px * 4 + sx) * 2 + 1 - d * 4, dy = (py * 4 + sy) * 2 + 1 - d * 4;
                if (dx * dx + dy * dy <= d * 4 * d * 4) hit++;
            }
            row[px] = ((Uint32)(hit * 255 / 16) << 24) | 0x00FFFFFF;
        }
    }
    SDL_UnlockSurface(c);
    SDL_SetSurfaceBlendMode(c, SDL_BLENDMODE_BLEND);
    SDL_Texture *t = SDL_CreateTextureFromSurface(r, c);
    SDL_FreeSurface(c);
    if (t) SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
    return t;
}

static int Gd_hintD(void) { return text_size_h(f_tiny); }
static int Gd_hintW(const char *hint) { return Gd_hintD() + 4 * S + text_w(f_tiny, hint); }
static int Gd_hint(SDL_Renderer *r, SDL_Texture *circ, int x, int y, const char *hint, const char *button) {
    int d = Gd_hintD(), tw, th;
    SDL_Color white = { 255, 255, 255, 255 }, dark = { 0x26, 0x26, 0x26, 255 };
    if (circ) { SDL_Rect dr = { x, y, d, d }; MO_COPY(r, circ, NULL, &dr); }
    text_size(f_tiny, button, &tw, &th);
    text_tl(r, f_tiny, button, x + (d - tw) / 2, y + (d - th) / 2, dark);
    text_size(f_tiny, hint, &tw, &th);
    text_tl(r, f_tiny, hint, x + d + 4 * S, y + (d - th) / 2, white);
    return Gd_hintW(hint);
}

static void Gd_trunc(void *f, const char *in, char *out, size_t cap, int maxw) {
    snprintf(out, cap, "%s", in);
    if (text_w(f, out) <= maxw) return;
    int l = (int)strlen(out);
    while (l > 0) {
        l--;
        while (l > 0 && ((unsigned char)out[l] & 0xC0) == 0x80) l--;
        out[l] = 0;
        char t[220]; snprintf(t, sizeof(t), "%s...", out);
        if (text_w(f, t) <= maxw) { snprintf(out, cap, "%s", t); return; }
    }
}

static void Gd_help(SDL_Renderer *r) {
    static const char *rows[][2] = {
        { "DOWN / UP", "NEXT / PREV LINE" }, { "LEFT / RIGHT", "SIDEWAYS" }, { "L1 / R1", "PAGE" }, { "L2 / R2", "10 PAGES" },
        { "START", "TEXT SIZE" }, { "X / Y", "START / END" }, { "SELECT", "INDEX" }, { "B", "BACK" },
    };
    SDL_Color white = { 255, 255, 255, 255 }, gray = { 0x99, 0x99, 0x99, 255 };
    int n = 8, lh = text_size_h(f_small) + 3 * S;
    int w = SCR - 4 * 10 * S, h = n * lh + 16 * S;
    int x = (SCR - w) / 2, y = (SCR - h) / 2;
    Mo_rect(r, x, y, w, h, 0x18, 0x18, 0x18, 255);
    for (int i = 0; i < n; i++) {
        int ry = y + 8 * S + i * lh;
        text_tl(r, f_small, rows[i][0], x + 14 * S, ry, white);
        text_tl(r, f_small, rows[i][1], x + w / 2, ry, gray);
    }
}

// press + repeat from the held state, like MinUI's PAD_justRepeated: first press, 300 ms delay, then every 100 ms
static int Gd_rep(uint32_t k, uint32_t bit, uint32_t *t) {
    uint32_t now = SDL_GetTicks();
    if (held & bit) {
        if (*t == 0) { *t = now + 300; return 1; }
        if (now >= *t) { *t = now + 100; return 1; }
        return 0;
    }
    *t = 0;
    return (k & bit) ? 1 : 0;   // a tap shorter than one frame
}

/* ---------- the reader ---------- */
// returns 0 normally, 2 if the console is powering off
static int Gd_read(SDL_Renderer *r, const char *path, const char *key, const char *title, char *msg, size_t mcap, int *show_msg) {
    *show_msg = 0;
    GdDoc doc;
    if (!Gd_load(path, &doc)) { snprintf(msg, mcap, "Could not read the guide."); *show_msg = 1; return 0; }
    if (access(GD_FONT, F_OK) != 0 || !Gd_syms()) {
        Gd_free(&doc);
        snprintf(msg, mcap, "Font missing:\n.system/res/mono.ttf");
        *show_msg = 1;
        return 0;
    }
    int mleft = 6 * S, avail = SCR - 2 * mleft;
    int level = Gd_sizeLoad();
    int cw = 8, lh = 16;
    void *f = Gd_openFont(level, avail, &cw, &lh);
    if (!f) { Gd_free(&doc); snprintf(msg, mcap, "Could not open the font."); *show_msg = 1; return 0; }

    int vcols = avail / cw;
    int top_y = 4 * S;
    int pill_h = text_size_h(f_tiny) + 8 * S;
    int foot = pill_h + 5 * S;
    int vis = (SCR - top_y - foot) / lh;
    if (vis < 1) vis = 1;
    if (vis > GD_ROWS) vis = GD_ROWS;
    int m = vis > 11 ? 5 : (vis - 1) / 2;
    int cur = 0, top = 0, hcol = 0;
    Gd_posLoad(key, &cur, &hcol);
    if (cur > doc.n - 1) cur = doc.n - 1;
    if (cur < 0) cur = 0;
    top = Gd_fixTop(cur - vis / 2, cur, vis, doc.n, m);

    SDL_Texture *circ = Gd_circleTex(r, Gd_hintD());
    SDL_Texture *rows[GD_ROWS]; int rw[GD_ROWS], rh[GD_ROWS];
    memset(rows, 0, sizeof(rows));
    int idx = 0, isel = 0, itop = 0, ihold = 0, gi_ready = 0;   // index (table of contents) panel
    void *fi = NULL;
    int icw = 8, ilh = 16, irows = 1, icols = 60;
    int ipx = 8 * S, ipy = 6 * S, ipad = 8 * S;
    int ipw = SCR - 2 * ipx, iph = SCR - foot - ipy - 4 * S;
    uint32_t t_iup = 0, t_idn = 0, t_il1 = 0, t_ir1 = 0;
    int mk_on = 0, mk_s = 0, mk_e = 0;
    int dirty = 1, done = 0, hold = 0, help = 0, pos_dirty = 0, ret = 0;
    uint32_t last_save = SDL_GetTicks(), t_up = 0, t_dn = 0, t_lf = 0, t_rt = 0, t_l1 = 0, t_r1 = 0, t_l2 = 0, t_r2 = 0;
    SDL_Color ink = { 0xDD, 0xDD, 0xDD, 255 }, hi = { 255, 255, 255, 255 }, gray = { 0x99, 0x99, 0x99, 255 };

    poll_input();
    nav_new = 0;
    MO_CLEAR_CHORD();
    while (!done) {
        int pw = handle_power(r);
        if (pw == 2) { ret = 2; break; }
        if (pw == 1) dirty = 1;
        uint32_t k = poll_input();
        Mo_navTake();
        MO_CLEAR_CHORD();   // L2 + R2 together must not open the music player from here

        if (idx) {
            int up = Gd_rep(k, K_UP, &t_iup), dn = Gd_rep(k, K_DOWN, &t_idn), old = isel, ot = itop;
            if ((up || dn) && gi_n) {
                ihold++;
                isel = Gi_move(isel, dn ? 1 : -1, ihold < 10 ? 1 : (ihold < 30 ? 3 : 8));
            }
            if (!(held & (K_UP | K_DOWN))) ihold = 0;
            if (gi_n) {
                if (Gd_rep(k, K_L1, &t_il1)) isel = Gi_move(isel, -1, irows > 1 ? irows - 1 : 1);
                else if (Gd_rep(k, K_R1, &t_ir1)) isel = Gi_move(isel, 1, irows > 1 ? irows - 1 : 1);
                else if (k & K_X) { int q = Gi_step(0, 1); if (q >= 0) isel = q; }
                else if (k & K_Y) { int q = Gi_step(gi_n - 1, -1); if (q >= 0) isel = q; }
                itop = Gi_fixTop(isel, itop, irows);
            }
            if (isel != old || itop != ot) dirty = 1;
            if ((k & K_A) && gi_n) {
                cur = Gd_move(&doc, gi_e[isel].line, 1, 0);
                hcol = 0; mk_on = 0;
                top = Gd_fixTop(cur - m, cur, vis, doc.n, m);
                pos_dirty = 1; idx = 0; dirty = 1;
            }
            else if (k & (K_A | K_B | K_SELECT)) { idx = 0; dirty = 1; }
            if (!idx && fi) { gd_close(fi); fi = NULL; }
        }
        else if (help) {
            if (k & (K_A | K_B | K_START)) { help = 0; dirty = 1; }
        }
        else {
            uint32_t now = SDL_GetTicks();
            int up = Gd_rep(k, K_UP, &t_up), dn = Gd_rep(k, K_DOWN, &t_dn);
            int rt = Gd_rep(k, K_RIGHT, &t_rt), lf = Gd_rep(k, K_LEFT, &t_lf);
            int old_cur = cur, old_top = top, old_hcol = hcol;
            int page = vis > 2 ? vis - 2 : 1;
            if (up || dn) {
                hold++;
                int step = hold < 10 ? 1 : (hold < 30 ? 3 : 8);
                cur = Gd_move(&doc, cur, dn ? 1 : -1, step);
                top = Gd_fixTop(top, cur, vis, doc.n, m);
            }
            if (!(held & (K_UP | K_DOWN))) hold = 0;
            int l1 = Gd_rep(k, K_L1, &t_l1), r1 = Gd_rep(k, K_R1, &t_r1), l2 = Gd_rep(k, K_L2, &t_l2), r2 = Gd_rep(k, K_R2, &t_r2);
            if (l1) Gd_page(&doc, &top, &cur, -1, page, vis, m);
            else if (r1) Gd_page(&doc, &top, &cur, 1, page, vis, m);
            else if (l2) Gd_page(&doc, &top, &cur, -1, 10 * page, vis, m);
            else if (r2) Gd_page(&doc, &top, &cur, 1, 10 * page, vis, m);
            else if (k & K_X) { cur = Gd_move(&doc, 0, 1, 0); top = Gd_fixTop(0, cur, vis, doc.n, m); }
            else if (k & K_Y) { cur = Gd_move(&doc, doc.n - 1, -1, 0); top = Gd_fixTop(doc.n, cur, vis, doc.n, m); }

            if (cur != old_cur) { hcol = 0; mk_on = 0; }
            {
                const char *ln = doc.text + doc.off[cur];
                int cols = vcols, lcols = Gd_lineCols(ln);
                int lmax = lcols > cols ? lcols - cols : 0;
                int ws[128], we[128];
                if (rt && hcol < lmax) {
                    int ls, le;
                    if (Gd_lastVisible(ln, hcol, cols, &ls, &le) && ls > hcol) { hcol = ls; mk_s = ls; mk_e = le; mk_on = 1; }
                    else { hcol += cols * 2 / 3; mk_on = 0; }
                }
                else if (lf && hcol > 0) {
                    int nw = Gd_words(ln, ws, we, 128), pick = -1;
                    for (int q = 0; q < nw; q++) if (ws[q] >= hcol) { pick = q; break; }
                    if (pick >= 0 && we[pick] - cols < hcol) { hcol = we[pick] - cols; mk_s = ws[pick]; mk_e = we[pick]; mk_on = 1; }
                    else { hcol -= cols * 2 / 3; mk_on = 0; }
                }
                if (hcol > lmax) hcol = lmax;
                if (hcol < 0) hcol = 0;
                if (hcol == 0) mk_on = 0;
            }
            if (cur != old_cur || top != old_top || hcol != old_hcol) { dirty = 1; pos_dirty = 1; }

            if (k & K_START) {
                level = (level + 1) % GD_LEVELS;
                Gd_sizeSave(level);
                gd_close(f);
                f = Gd_openFont(level, avail, &cw, &lh);
                if (!f) { level = 2; f = Gd_openFont(level, avail, &cw, &lh); }
                if (!f) break;
                vis = (SCR - top_y - foot) / lh;
                if (vis < 1) vis = 1;
                if (vis > GD_ROWS) vis = GD_ROWS;
                m = vis > 11 ? 5 : (vis - 1) / 2;
                top = Gd_fixTop(top, cur, vis, doc.n, m);
                vcols = avail / cw;
                {
                    int lc = Gd_lineCols(doc.text + doc.off[cur]) - vcols;
                    if (lc < 0) lc = 0;
                    if (hcol > lc) hcol = lc;
                }
                mk_on = 0;
                dirty = 1; pos_dirty = 1;
            }
            else if (k & K_SELECT) {   // index
                if (!gi_ready) { Gi_build(doc.text, doc.off, doc.n); gi_ready = 1; }
                fi = Gd_openFont(3, ipw - 2 * ipad, &icw, &ilh);
                if (fi) {
                    icols = (ipw - 2 * ipad) / icw;
                    irows = (iph - 2 * ipad - (Gd_hintD() + 6 * S)) / ilh;
                    if (irows < 1) irows = 1;
                    ihold = 0;
                    isel = gi_n ? Gi_current(cur) : 0;
                    itop = gi_n ? Gi_fixTop(isel, 0, irows) : 0;
                    if (gi_n && isel > itop + irows / 2) itop = Gi_fixTop(isel, isel - irows / 2, irows);
                    idx = 1; dirty = 1;
                }
            }
            else if (k & K_A) { help = 1; dirty = 1; }
            else if (k & K_B) done = 1;
        }

        if (pos_dirty && SDL_GetTicks() - last_save > 2000) {
            Gd_posSave(key, cur, hcol);
            pos_dirty = 0; last_save = SDL_GetTicks();
        }

        int cols_vis = avail / cw + 1;
        if (dirty) {   // rebuild the text textures of the visible rows
            for (int j = 0; j < GD_ROWS; j++) if (rows[j]) { SDL_DestroyTexture(rows[j]); rows[j] = NULL; }
            char buf[1024];
            for (int j = 0; j < vis && top + j < doc.n; j++) {
                Gd_substr(doc.text + doc.off[top + j], hcol, cols_vis, buf, sizeof(buf));
                const char *p = buf;
                while (*p == ' ') p++;
                if (!*p) continue;
                SDL_Surface *sf = p_render(f, buf, top + j == cur ? hi : ink);
                if (!sf) continue;
                rows[j] = SDL_CreateTextureFromSurface(r, sf);
                rw[j] = sf->w; rh[j] = sf->h;
                SDL_FreeSurface(sf);
            }
            dirty = 0;
        }

        SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
        SDL_SetRenderDrawColor(r, 0, 0, 0, 255);
        SDL_RenderClear(r);
        for (int j = 0; j < vis && top + j < doc.n; j++) {
            const char *ln = doc.text + doc.off[top + j];
            int y = top_y + j * lh;
            if (top + j == cur) {
                Mo_rect(r, 0, y, SCR, lh, 12, 36, 20, 255);
                Mo_rect(r, 0, y, 3 * S, lh, 30, 120, 60, 255);
                int ws, we;
                Gd_firstWord(ln, &ws, &we);
                if (we > hcol && we > ws) {
                    int x0 = ws > hcol ? ws - hcol : 0;
                    Mo_rect(r, mleft + x0 * cw - 1, y, (we - hcol - x0) * cw + 2, lh, 30, 120, 60, 255);
                }
                int ls = 0, le = 0, has_last = 0;
                if (Gd_lineCols(ln) > hcol + vcols && Gd_lastVisible(ln, hcol, vcols, &ls, &le)) has_last = 1;
                for (int pass = 0; pass < 2; pass++) {
                    int s0, e0;
                    if (pass == 0) { if (!mk_on || (has_last && mk_s == ls)) continue; s0 = mk_s; e0 = mk_e; }
                    else { if (!has_last) continue; s0 = ls; e0 = le; }
                    int me = e0 > s0 + 16 ? s0 + 16 : e0;
                    if (me > hcol && s0 < hcol + cols_vis) {
                        int x0 = s0 > hcol ? s0 - hcol : 0;
                        Mo_rect(r, mleft + x0 * cw - 1, y, (me - hcol - x0) * cw + 2, lh, 190, 120, 20, 255);
                    }
                }
            }
            if (rows[j]) { SDL_Rect d = { mleft, y, rw[j], rh[j] }; MO_COPY(r, rows[j], NULL, &d); }
        }

        {   // footer: progress bar, title, percentage and the hints
            int pct = doc.n > 1 ? (int)((long long)cur * 100 / (doc.n - 1)) : 100;
            int bar_y = SCR - 2 * S;
            Mo_rect(r, 0, bar_y, SCR, 2 * S, 0x33, 0x33, 0x33, 255);
            Mo_rect(r, 0, bar_y, SCR * pct / 100, 2 * S, 255, 255, 255, 255);
            char right[16];
            snprintf(right, sizeof(right), "%d%%", pct);
            int rwid = text_w(f_tiny, right), rhei = text_size_h(f_tiny);
            int gap = 8 * S, pad = 8 * S;
            int hint_w = pad * 2 + Gd_hintW("BACK") + gap + Gd_hintW("HELP");
            int hx0 = SCR - mleft - hint_w, hy0 = SCR - foot + 1 * S;
            Mo_pill(r, hx0, hy0, hint_w, pill_h, 0x26);
            int hy = hy0 + (pill_h - Gd_hintD()) / 2;
            int hx = hx0 + pad;
            hx += Gd_hint(r, circ, hx, hy, "BACK", "B") + gap;
            Gd_hint(r, circ, hx, hy, "HELP", "A");
            int ty = hy0 + (pill_h - rhei) / 2;
            int rx = hx0 - 10 * S - rwid;
            char shown[220];
            Gd_trunc(f_tiny, title, shown, sizeof(shown), rx - mleft - 10 * S);
            text_tl(r, f_tiny, shown, mleft, ty, gray);
            text_tl(r, f_tiny, right, rx, ty, gray);
        }
        if (idx && fi) {
            SDL_Color white = { 255, 255, 255, 255 }, gray = { 0x99, 0x99, 0x99, 255 };
            Mo_rect(r, ipx, ipy, ipw, iph, 0x18, 0x18, 0x18, 255);
            int hint_y = ipy + iph - ipad - Gd_hintD();
            if (!gi_n) {
                const char *msg = "No index found in this guide.";
                text_tl(r, f_small, msg, ipx + (ipw - text_w(f_small, msg)) / 2, ipy + iph / 2 - text_size_h(f_small), gray);
            }
            for (int j = 0; j < irows && gi_n && itop + j < gi_n; j++) {
                const GiEntry *e = &gi_e[itop + j];
                int y = ipy + ipad + j * ilh;
                char line[160], shown[1024];
                snprintf(line, sizeof(line), "%*s%s", e->level * 2, "", e->title);
                Gd_substr(line, 0, icols, shown, sizeof(shown));
                SDL_Color col = e->head ? (SDL_Color){ 0xB4, 0x78, 0x14, 255 } : (SDL_Color){ 0xCC, 0xCC, 0xCC, 255 };
                if (itop + j == isel) {
                    Mo_rect(r, ipx + 3 * S, y, ipw - 6 * S, ilh, 12, 36, 20, 255);
                    Mo_rect(r, ipx + 3 * S, y, 3 * S, ilh, 30, 120, 60, 255);
                    col = white;
                }
                if (shown[0]) {
                    SDL_Surface *sf = p_render(fi, shown, col);
                    if (sf) {
                        SDL_Texture *tx = SDL_CreateTextureFromSurface(r, sf);
                        if (tx) { SDL_Rect d = { ipx + ipad, y, sf->w, sf->h }; MO_COPY(r, tx, NULL, &d); SDL_DestroyTexture(tx); }
                        SDL_FreeSurface(sf);
                    }
                }
            }
            {
                char cnt[48];
                int sel_no = 0, tot = 0;
                for (int q = 0; q < gi_n; q++) if (!gi_e[q].head) { tot++; if (q <= isel) sel_no = tot; }
                if (gi_n) snprintf(cnt, sizeof(cnt), "INDEX  %d/%d", sel_no, tot); else snprintf(cnt, sizeof(cnt), "INDEX");
                text_tl(r, f_tiny, cnt, ipx + ipad, hint_y + (Gd_hintD() - text_size_h(f_tiny)) / 2, gray);
                int gap = 10 * S;
                int wgo = gi_n ? Gd_hintW("GO") : 0, wb = Gd_hintW("BACK");
                int x = ipx + ipw - ipad - wb - (gi_n ? wgo + gap : 0);
                if (gi_n) x += Gd_hint(r, circ, x, hint_y, "GO", "A") + gap;
                Gd_hint(r, circ, x, hint_y, "BACK", "B");
            }
        }
        if (help) Gd_help(r);
        Mo_shot(r);
        real_present(r);
        SDL_Delay(16);
    }
    Gd_posSave(key, cur, hcol);
    for (int j = 0; j < GD_ROWS; j++) if (rows[j]) SDL_DestroyTexture(rows[j]);
    if (circ) SDL_DestroyTexture(circ);
    if (fi) gd_close(fi);
    gd_close(f);
    Gd_free(&doc);
    poll_input();
    nav_new = 0;
    MO_CLEAR_CHORD();
    return ret;
}

/* ---------- picker when several guides match ---------- */
static int Gd_pick(SDL_Renderer *r) {   // -1 = cancelled, -2 = power off
    int sel = 0, top = 0, n = gd_n;
    SDL_Color white = { 255, 255, 255, 255 }, black = { 0, 0, 0, 255 };
    poll_input();
    nav_new = 0;
    MO_CLEAR_CHORD();
    while (1) {
        if (handle_power(r) == 2) return -2;
        uint32_t k = poll_input();
        Mo_navTake();
        MO_CLEAR_CHORD();
        if (k & K_B) return -1;
        if (k & K_A) return sel;
        if (k & K_UP) list_move(&sel, &top, n, -1);
        else if (k & K_DOWN) list_move(&sel, &top, n, 1);
        SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
        SDL_SetRenderDrawColor(r, 0, 0, 0, 255);
        SDL_RenderClear(r);
        int mw = 0;
        for (int i = 0; i < n; i++) mw = MAXV(mw, text_w(f_small, gd_labels[i]) + OPT_PAD * 2);
        mw = MINV(mw, SCR - PAD * 2);
        int ox = (SCR - mw) / 2, oy = PAD + PILL;
        int end = MINV(n, top + CH_VIS);
        for (int i = top, j = 0; i < end; i++, j++) {
            int ry = oy + j * BTN;
            char lab[200];
            Gd_trunc(f_small, gd_labels[i], lab, sizeof(lab), mw - OPT_PAD * 2);
            SDL_Color tc = white;
            if (i == sel) {
                pill(r, A_OPTION, ox, ry, mw, BTN);
                pill(r, A_BUTTON, ox, ry, text_w(f_small, lab) + OPT_PAD * 2, BTN);
                tc = black;
            }
            text_tl(r, f_small, lab, ox + OPT_PAD, ry + 1 * S, tc);
        }
        draw_position(r, sel, n);
        {
            const char *both[] = { "B", "BACK", "A", "OPEN", NULL };
            button_group(r, both, 1);
        }
        Mo_shot(r);
        real_present(r);
        SDL_Delay(16);
    }
}

// Options > Guide (and the L3 shortcut). 0 = done, 1 = `msg` must be shown, 2 = power off
static int Gd_flow(SDL_Renderer *r, char *msg, size_t mcap) {
    Gd_find();
    if (gd_n == 0) {
        snprintf(msg, mcap, "No guide found.\n\nPut it in:\nGuides/%s/\nnamed like the game:\n%s.txt", gd_tag, gd_base);
        return 1;
    }
    int i = 0;
    if (gd_n > 1) {
        i = Gd_pick(r);
        if (i == -2) return 2;
        if (i < 0) return 0;
    }
    char path[900], key[400];
    snprintf(path, sizeof(path), "%s/%s", gd_dir, gd_names[i]);
    snprintf(key, sizeof(key), "%s/%s", gd_tag, gd_names[i]);
    int show = 0;
    int rc = Gd_read(r, path, key, gd_labels[i], msg, mcap, &show);
    if (rc == 2) return 2;
    return show ? 1 : 0;
}

#endif
