
/* ============================================================================ RetroAchievements: notices and list */
/* The notices and the Achievements list of MaxUI's minarch (Toast_render, OptionAchievements_openMenu, Ach_detail). */

static SDL_Surface* ra_badge(const char* path, int size, int radius) {
	if (!path || !path[0] || !img_ready()) return NULL;
	SDL_Surface* src = p_imgload(path);
	if (!src) return NULL;
	SDL_Surface* dst = SDL_CreateRGBSurface(0, size, size, 32, 0x00ff0000, 0x0000ff00, 0x000000ff, 0xff000000);
	if (!dst) { SDL_FreeSurface(src); return NULL; }
	SDL_FillRect(dst, NULL, 0);
	SDL_SetSurfaceBlendMode(src, SDL_BLENDMODE_NONE);
	SDL_BlitScaled(src, NULL, dst, NULL);
	SDL_FreeSurface(src);
	if (radius > 0) {
		uint32_t* px = (uint32_t*) dst->pixels;
		int pitch = dst->pitch / 4;
		for (int y = 0; y < radius; y++)
			for (int x = 0; x < radius; x++) {
				float dx = radius - x - 0.5f, dy = radius - y - 0.5f;
				if (dx * dx + dy * dy > (float) radius * radius) {
					px[y * pitch + x] = 0;
					px[y * pitch + (size - 1 - x)] = 0;
					px[(size - 1 - y) * pitch + x] = 0;
					px[(size - 1 - y) * pitch + (size - 1 - x)] = 0;
				}
			}
	}
	return dst;
}

/* the medal (completed) and the crown (mastered): row y=384 of assets@4x.png, x=128 / x=192, 64x64 */
static SDL_Surface* toast_sheet;
static int toast_sheet_tried;
static SDL_Surface* ra_medal(int which, int size) {
	if (!toast_sheet_tried) {
		toast_sheet_tried = 1;
		if (img_ready()) {
			toast_sheet = p_imgload(res_path("assets@4x.png"));
			if (!toast_sheet) toast_sheet = p_imgload(res_path("assets@2x.png"));
			if (toast_sheet) SDL_SetSurfaceBlendMode(toast_sheet, SDL_BLENDMODE_NONE);
		}
	}
	if (!toast_sheet || size <= 0) return NULL;
	float f = toast_sheet->w / 512.0f;
	SDL_Rect src = { (int) ((128 + 64 * which) * f), (int) (384 * f), (int) (64 * f), (int) (64 * f) };
	if (src.w < 1 || src.x + src.w > toast_sheet->w || src.y + src.h > toast_sheet->h) return NULL;
	SDL_Surface* dst = SDL_CreateRGBSurface(0, size, size, 32, 0x00ff0000, 0x0000ff00, 0x000000ff, 0xff000000);
	if (!dst) return NULL;
	SDL_FillRect(dst, NULL, 0);
	SDL_BlitScaled(toast_sheet, &src, dst, NULL);
	SDL_SetSurfaceBlendMode(dst, SDL_BLENDMODE_BLEND);
	return dst;
}

static void fill_pill(SDL_Surface* s, uint32_t color) {
	uint32_t* px = (uint32_t*) s->pixels;
	int pitch = s->pitch / 4;
	float r = s->h / 2.0f;
	for (int y = 0; y < s->h; y++) {
		float dy = y + 0.5f - r;
		float inset = r - sqrtf(r * r - dy * dy);
		int x0 = (int) (inset + 0.5f);
		for (int x = x0; x < s->w - x0; x++) px[y * pitch + x] = color;
	}
}

#define RA_TOAST_Q 8
typedef struct { char title[128], suffix[48], badge[200]; int kind; } RaToast;
static RaToast ra_q[RA_TOAST_Q];
static int ra_qn;
static SDL_Texture* ra_tex;
static int ra_tw, ra_th;
static uint32_t ra_until;

/* The sounds of RetroAchievements (achievement.wav, game_completed.wav, game_mastered.wav of the res folder) are mixed into the
 * game's own audio, as minarch does: the sound device is the game's, so a separate player cannot open it. */
typedef struct { int16_t* s; size_t frames; int rate; int tried; } RaSfx;
static RaSfx ra_sfx[3];
static int ra_sfx_cur = -1;
static size_t ra_sfx_pos;

static uint32_t sfx_le(const uint8_t* p, int bytes) {
	uint32_t v = 0;
	for (int i = 0; i < bytes; i++) v |= (uint32_t) p[i] << (8 * i);
	return v;
}

static void ra_sfx_load(int idx, int out_rate) {
	static const char* files[3] = { "achievement.wav", "game_completed.wav", "game_mastered.wav" };
	RaSfx* c = &ra_sfx[idx];
	c->tried = 1;
	FILE* f = fopen(res_path(files[idx]), "rb");
	if (!f) return;
	fseek(f, 0, SEEK_END);
	long sz = ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8_t* buf = (sz >= 44 && sz <= 8 * 1024 * 1024) ? malloc((size_t) sz) : NULL;
	if (!buf || fread(buf, 1, (size_t) sz, f) != (size_t) sz) { free(buf); fclose(f); return; }
	fclose(f);
	if (memcmp(buf, "RIFF", 4) || memcmp(buf + 8, "WAVE", 4)) { free(buf); return; }
	int fmt = 0, channels = 0, bits = 0;
	uint32_t rate = 0, dlen = 0;
	const uint8_t* data = NULL;
	long p = 12;
	while (p + 8 <= sz) {
		uint32_t len = sfx_le(buf + p + 4, 4);
		if (!memcmp(buf + p, "fmt ", 4) && p + 8 + 16 <= sz) {
			fmt = (int) sfx_le(buf + p + 8, 2);
			channels = (int) sfx_le(buf + p + 10, 2);
			rate = sfx_le(buf + p + 12, 4);
			bits = (int) sfx_le(buf + p + 22, 2);
		} else if (!memcmp(buf + p, "data", 4)) {
			data = buf + p + 8;
			dlen = len;
			if ((long) (p + 8 + dlen) > sz) dlen = (uint32_t) (sz - p - 8);
			break;
		}
		p += 8 + len + (len & 1);
	}
	if (fmt != 1 || bits != 16 || (channels != 1 && channels != 2) || !rate || !data) { free(buf); return; }
	size_t in_frames = dlen / (2 * (size_t) channels);
	size_t out_n = (size_t) ((double) in_frames * out_rate / rate);
	if (out_n > (size_t) out_rate * 10) out_n = (size_t) out_rate * 10;
	if (in_frames < 2 || !out_n) { free(buf); return; }
	int16_t* out = malloc(out_n * 2 * sizeof(int16_t));
	if (!out) { free(buf); return; }
	for (size_t i = 0; i < out_n; i++) {
		double src = (double) i * rate / out_rate;
		size_t i0 = (size_t) src, i1 = i0 + 1;
		double frac = src - (double) i0;
		if (i0 >= in_frames) i0 = in_frames - 1;
		if (i1 >= in_frames) i1 = in_frames - 1;
		int16_t l0 = (int16_t) sfx_le(data + i0 * 2 * channels, 2), l1 = (int16_t) sfx_le(data + i1 * 2 * channels, 2);
		int16_t r0 = channels == 2 ? (int16_t) sfx_le(data + i0 * 4 + 2, 2) : l0;
		int16_t r1 = channels == 2 ? (int16_t) sfx_le(data + i1 * 4 + 2, 2) : l1;
		out[i * 2] = (int16_t) (l0 + (l1 - l0) * frac);
		out[i * 2 + 1] = (int16_t) (r0 + (r1 - r0) * frac);
	}
	free(buf);
	c->s = out; c->frames = out_n; c->rate = out_rate;
}

static void ra_sound(int kind) {
	if (kind < 1 || kind > 3) return;
	ra_sfx_cur = kind - 1;
	ra_sfx_pos = 0;
}

/* called with each chunk of the game's audio (stereo S16, rate Hz) just before it is queued */
void mx_sfx_mix(int16_t* samples, int n, int rate) {
	if (ra_sfx_cur < 0 || rate <= 0) return;
	RaSfx* c = &ra_sfx[ra_sfx_cur];
	if (!c->tried || (c->s && c->rate != rate)) {
		free(c->s); c->s = NULL;
		ra_sfx_load(ra_sfx_cur, rate);
	}
	if (!c->s) { ra_sfx_cur = -1; return; }
	size_t frames = (size_t) n / 2;
	for (size_t i = 0; i < frames && ra_sfx_pos < c->frames; i++, ra_sfx_pos++)
		for (int ch = 0; ch < 2; ch++) {
			int v = samples[i * 2 + ch] + c->s[ra_sfx_pos * 2 + ch];
			samples[i * 2 + ch] = (int16_t) (v > 32767 ? 32767 : v < -32768 ? -32768 : v);
		}
	if (ra_sfx_pos >= c->frames) ra_sfx_cur = -1;
}

/* the notice as a surface (a dark gray pill: badge, text, and a medal at the end for a completed game) */
static SDL_Surface* ra_toast_surface(const RaToast* t) {
	int h = 38 * S, icon = 32 * S, inset = (h - icon) / 2, pad = 14 * S, gap = 10 * S;
	int kind = t->kind;
	SDL_Surface* badge = (kind == 2 || kind == 3) ? ra_medal(kind - 2, icon) : ra_badge(t->badge, icon, 7 * S);
	SDL_Surface* tail = (kind == 4 || kind == 5) ? ra_medal(kind - 4, 26 * S) : NULL;
	int tail_w = tail ? 6 * S + tail->w : 0;
	int suffix_w = t->suffix[0] ? text_w(f_small, t->suffix) : 0;
	int region_w = SCR - PAD - (PAD + BTN_PAD);
	int max_text = region_w - (badge ? pad + icon + gap : pad) - pad - suffix_w - tail_w;
	char shown[200], full[260];
	snprintf(shown, sizeof(shown), "%s", t->title);
	fit_name(shown, f_small, max_text + 2 * BTN_PAD);
	snprintf(full, sizeof(full), "%s%s", shown, t->suffix);
	SDL_Color white = { 255, 255, 255, 255 };
	SDL_Surface* label = p_render ? p_render(f_small, full, white) : NULL;
	SDL_Surface* s = NULL;
	if (label) {
		int text_x = badge ? pad + icon + gap : pad;
		int w = text_x + label->w + tail_w + pad;
		s = SDL_CreateRGBSurface(0, w, h, 32, 0x00ff0000, 0x0000ff00, 0x000000ff, 0xff000000);
		if (s) {
			SDL_FillRect(s, NULL, 0);
			fill_pill(s, SDL_MapRGBA(s->format, 0x26, 0x26, 0x26, 255));
			SDL_Rect d;
			if (badge) { d = (SDL_Rect) { pad, inset, 0, 0 }; SDL_BlitSurface(badge, NULL, s, &d); }
			d = (SDL_Rect) { text_x, (h - label->h) / 2, 0, 0 };
			SDL_BlitSurface(label, NULL, s, &d);
			if (tail) { d = (SDL_Rect) { text_x + label->w + 6 * S, (h - tail->h) / 2, 0, 0 }; SDL_BlitSurface(tail, NULL, s, &d); }
		}
		SDL_FreeSurface(label);
	}
	if (badge) SDL_FreeSurface(badge);
	if (tail) SDL_FreeSurface(tail);
	return s;
}

static void ra_pump(SDL_Renderer* r) {
	uint32_t now = SDL_GetTicks();
	if (ra_tex && now < ra_until) return;
	if (ra_tex) { SDL_DestroyTexture(ra_tex); ra_tex = NULL; }
	if (!ra_qn) return;
	RaToast it = ra_q[0];
	memmove(&ra_q[0], &ra_q[1], sizeof(RaToast) * (ra_qn - 1));
	ra_qn--;
	ensure_ui(r);
	ra_sound(it.kind);
	SDL_Surface* s = ra_toast_surface(&it);
	if (s) {
		ra_tex = SDL_CreateTextureFromSurface(r, s);
		if (ra_tex) SDL_SetTextureBlendMode(ra_tex, SDL_BLENDMODE_BLEND);
		ra_tw = s->w; ra_th = s->h;
		ra_until = now + (ra_qn ? 2500 : 4000);
		SDL_FreeSurface(s);
	}
}

void mx_ra_toast(const char* title, const char* suffix, const char* badge, int kind) {
	if (ra_qn >= RA_TOAST_Q) { memmove(&ra_q[0], &ra_q[1], sizeof(RaToast) * (RA_TOAST_Q - 1)); ra_qn--; }
	RaToast* it = &ra_q[ra_qn++];
	snprintf(it->title, sizeof(it->title), "%s", title ? title : "");
	snprintf(it->suffix, sizeof(it->suffix), "%s", suffix ? suffix : "");
	snprintf(it->badge, sizeof(it->badge), "%s", badge ? badge : "");
	it->kind = kind;
}

/* drawn with the other notices (over the game and the menu) */
static void ra_toast_draw(SDL_Renderer* r) {
	ra_pump(r);
	if (!ra_tex) return;
	int tx = (SCR - ra_tw) / 2, tmin = PAD + BTN_PAD, tmax = SCR - PAD;
	if (tx < tmin) tx = tmin;
	if (tx + ra_tw > tmax) tx = tmax - ra_tw;
	SDL_Rect d = { tx, PAD, ra_tw, ra_th };
	SDL_RenderCopy(r, ra_tex, NULL, &d);
}
static bool ra_toast_busy(void) { return ra_tex != NULL || ra_qn > 0; }

/* ---- the list of achievements (Options > Achievements) ---- */

static const MxAch* ach_l;
static int ach_n, ach_unl, ach_sel, ach_top, ach_vis;
static SDL_Texture* ach_icon[512];
static SDL_Texture* ach_big;
static int ach_big_size;

static void ach_free(void) {
	for (int i = 0; i < 512; i++) if (ach_icon[i]) { SDL_DestroyTexture(ach_icon[i]); ach_icon[i] = NULL; }
	if (ach_big) { SDL_DestroyTexture(ach_big); ach_big = NULL; }
}

void mx_ach_open(const MxAch* list, int n, int unlocked) {
	ach_free();
	ach_l = list; ach_n = n > 512 ? 512 : n; ach_unl = unlocked;
	ach_sel = ach_top = 0;
	int avail = SCR - (PAD + PILL) - PAD - 2 * 12 * S;
	ach_vis = avail / PILL;
	if (ach_vis < 3) ach_vis = 3;
	if (ach_vis > ach_n) ach_vis = ach_n;
	page = 3;
}

/* wraps at spaces to fit maxw, at most maxlines lines (the last one cut with "...") */
static void wrap_text(char* s, void* f, int maxw, int maxlines) {
	char out[600] = "";
	char* w = s;
	int line = 1;
	char cur[400] = "";
	size_t used = 0;
	while (*w) {
		char* sp = strchr(w, ' ');
		size_t wl = sp ? (size_t) (sp - w) : strlen(w);
		char word[200];
		snprintf(word, sizeof(word), "%.*s", (int) wl, w);
		char trial[600];
		snprintf(trial, sizeof(trial), "%s%s%s", cur, cur[0] ? " " : "", word);
		if (cur[0] && text_w(f, trial) > maxw) {
			if (line >= maxlines) { snprintf(cur + strlen(cur), sizeof(cur) - strlen(cur), "..."); w = (char*) ""; break; }
			used += (size_t) snprintf(out + used, sizeof(out) - used, "%s\n", cur);
			snprintf(cur, sizeof(cur), "%s", word);
			line++;
		} else snprintf(cur, sizeof(cur), "%s", trial);
		w = sp ? sp + 1 : w + wl;
	}
	snprintf(out + used, sizeof(out) - used, "%s", cur);
	snprintf(s, 600, "%s", out);
}

static void ach_detail_draw(SDL_Renderer* r) {
	const MxAch* a = &ach_l[ach_sel];
	SDL_Color white = { 255, 255, 255, 255 }, light = { 0xcc, 0xcc, 0xcc, 255 }, gray = { 0x99, 0x99, 0x99, 255 };
	int text_wd = SCR * 88 / 100;
	char title[600], desc[600], info[96];
	snprintf(title, sizeof(title), "%s", a->title);
	snprintf(desc, sizeof(desc), "%s", a->desc);
	wrap_text(title, f_medium, text_wd, 6);
	wrap_text(desc, f_small, text_wd, 14);
	if (a->unlocked && a->when > 0) {
		char date[48] = "";
		time_t t = (time_t) a->when;
		struct tm* tm = localtime(&t);
		if (tm) strftime(date, sizeof(date), "%d %b %Y", tm);
		snprintf(info, sizeof(info), "%u points  -  Unlocked %s", a->points, date);
	} else snprintf(info, sizeof(info), "%u points  -  %s", a->points, a->unlocked ? "Unlocked" : "Locked");
	int gap = 10 * S;
	int lh_m = text_size_h(f_medium), lh_s = text_size_h(f_small), lh_t = text_size_h(f_tiny);
	int th = count_lines(title) * lh_m, dh = count_lines(desc) * lh_s, ih = lh_t;
	int big = 96 * S;
	int room = SCR - PAD * 2 - (th + dh + ih + gap * 3);
	if (room < big) big = MAXV(40 * S, room);
	if (!ach_big || ach_big_size != big) {
		if (ach_big) SDL_DestroyTexture(ach_big);
		ach_big = NULL;
		SDL_Surface* sf = ra_badge(a->badge, big, 10 * S);
		if (sf) { ach_big = SDL_CreateTextureFromSurface(r, sf); SDL_FreeSurface(sf); }
		ach_big_size = big;
	}
	int total = big + gap + th + gap + dh + gap + ih;
	int y = (SCR - total) / 2;
	if (y < PAD) y = PAD;
	if (ach_big) { SDL_Rect d = { (SCR - big) / 2, y, big, big }; cp(r, ach_big, NULL, &d); }
	y += big + gap;
	blit_lines(r, f_medium, title, lh_m, y, white);
	y += th + gap;
	blit_lines(r, f_small, desc, lh_s, y, light);
	y += dh + gap;
	blit_lines(r, f_tiny, info, lh_t, y, gray);
	const char* back[] = { "B", "BACK", NULL };
	button_group(r, back, 1);
}

static void ach_draw(SDL_Renderer* r) {
	if (page == 4) { ach_detail_draw(r); return; }
	SDL_Color white = { 255, 255, 255, 255 }, gray = { 0x99, 0x99, 0x99, 255 }, black = { 0, 0, 0, 255 };
	int rh = PILL, icon = rh - 6 * S, inset_y = 3 * S, inset_x = 12 * S, side = 12 * S;
	int mw = SCR - PAD * 2, ox = PAD, top = PAD + PILL;
	char head[48];
	snprintf(head, sizeof(head), "Unlocked %d/%d", ach_unl, ach_n);
	int hh = text_size_h(f_tiny);
	text_tl(r, f_tiny, head, PAD + BTN_PAD, PAD + (PILL - hh) / 2, white);
	const char* desc = NULL;
	char desc_buf[600];
	for (int n = ach_top, j = 0; n < ach_top + ach_vis && n < ach_n; n++, j++) {
		const MxAch* a = &ach_l[n];
		int y = top + j * rh;
		SDL_Color color = a->unlocked ? white : gray;
		char pts[24];
		snprintf(pts, sizeof(pts), "%u pts", a->points);
		int pts_w = text_w(f_tiny, pts);
		int name_x = inset_x + icon + 10 * S;
		int max_name = mw - name_x - pts_w - side * 2 - 8 * S;
		char shown[200];
		snprintf(shown, sizeof(shown), "%s", a->title);
		fit_name(shown, f_small, max_name + 2 * BTN_PAD);
		int name_w = text_w(f_small, shown);
		if (n == ach_sel) {
			pill(r, A_GRAY_PILL, ox, y, mw, rh);
			pill(r, A_WHITE_PILL, ox, y, name_x + name_w + side, rh);
			color = black;
			snprintf(desc_buf, sizeof(desc_buf), "%s", a->desc);
			wrap_text(desc_buf, f_tiny, 240 * S, 2);
			desc = desc_buf;
		}
		if (!ach_icon[n] && a->badge && a->badge[0]) {
			SDL_Surface* sf = ra_badge(a->badge, icon, 5 * S);
			if (sf) { ach_icon[n] = SDL_CreateTextureFromSurface(r, sf); SDL_FreeSurface(sf); }
		}
		if (ach_icon[n]) { SDL_Rect d = { ox + inset_x, y + inset_y, icon, icon }; cp(r, ach_icon[n], NULL, &d); }
		int sh = text_size_h(f_small);
		text_tl(r, f_small, shown, ox + name_x, y + (rh - sh) / 2, color);
		text_tl(r, f_tiny, pts, ox + mw - pts_w - side, y + (rh - hh) / 2, white);
	}
	if (ach_n > ach_vis) {
		int sx = (SCR - 24 * S) / 2, sy = (PILL - 4 * S) / 2;
		if (ach_top > 0) asset(r, &r_scroll_up, sx, PAD + sy);
		if (ach_top + ach_vis < ach_n) asset(r, &r_scroll_down, sx, top + ach_vis * rh + 6 * S);
	}
	if (desc) {
		int lines = count_lines(desc);
		blit_lines(r, f_tiny, desc, 12 * S, SCR - (PAD - 4 * S) - lines * 12 * S, white);
	}
}

/* returns 1 when it handled the input (page 3 / 4) */
static int ach_step(const MxIn* in) {
	if (page == 4) {
		if (in->a || in->b) page = 3;
		return 1;
	}
	if (in->up) {
		if (--ach_sel < 0) { ach_sel = ach_n - 1; ach_top = MAXV(0, ach_n - ach_vis); }
		else if (ach_sel < ach_top) ach_top = ach_sel;
	} else if (in->down) {
		if (++ach_sel >= ach_n) { ach_sel = 0; ach_top = 0; }
		else if (ach_sel >= ach_top + ach_vis) ach_top = ach_sel - ach_vis + 1;
	} else if (in->l1) {
		ach_sel = MAXV(0, ach_sel - ach_vis);
		ach_top = MAXV(0, ach_top - ach_vis);
	} else if (in->r1) {
		ach_sel = MINV(ach_n - 1, ach_sel + ach_vis);
		ach_top = MINV(MAXV(0, ach_n - ach_vis), ach_top + ach_vis);
	} else if (in->a) {
		if (ach_big) { SDL_DestroyTexture(ach_big); ach_big = NULL; }
		page = 4;
	} else if (in->b) {
		ach_free();
		page = 1; /* back to the options list */
	}
	return 1;
}
