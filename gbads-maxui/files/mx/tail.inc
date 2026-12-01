
/* ======================================================================= the menu */

/* Buttons a control or shortcut can be set to: minarch's labels (NONE, UP..R3, then MENU+ each) */
const char* const mx_button_labels[] = {
    "NONE", "UP", "DOWN", "LEFT", "RIGHT", "A", "B", "X", "Y", "START", "SELECT", "L1", "R1", "L2", "R2", "L3", "R3",
    "MENU+UP", "MENU+DOWN", "MENU+LEFT", "MENU+RIGHT", "MENU+A", "MENU+B", "MENU+X", "MENU+Y", "MENU+START",
    "MENU+SELECT", "MENU+L1", "MENU+R1", "MENU+L2", "MENU+R2", "MENU+L3", "MENU+R3", NULL
};

static const MxHost* host;
static int page;            /* 0 main, 1 option lists, 2 the Mini Player */
static int sel;
static MxList* stack[4];
static int depth;
static int await_bind;      /* an input row waits for the button */
static int pop_after;       /* leave the list when its message is read */
static char message[300];   /* a message waiting for A / B */
static int slot = 1;
static SDL_Texture* thumb_tex;
static int thumb_for = -1;  /* slot the picture is for */
static int thumb_state;     /* 1 picture, 2 empty slot, 3 no preview */
static SDL_Renderer* thumb_r;
static SDL_Surface* snap;   /* 360x360 */

static void ensure_ui(SDL_Renderer* r) {
	static int done;
	if (!done) {
		done = 1;
		char e[400];
		ssize_t n = readlink("/proc/self/exe", e, sizeof(e) - 1);
		if (n > 0) { e[n] = 0; char* sl = strrchr(e, '/'); if (sl) *sl = 0; snprintf(exe_dir, sizeof(exe_dir), "%s", e); }
		ttf_init();
	}
	sheet_load(r);
}

void mx_open(const MxHost* h) {
	host = h;
	pop_after = 0;
	page = 0; sel = 0; depth = 0; await_bind = 0; message[0] = 0;
	thumb_for = -1;
}
int mx_slot(void) { return slot; }
void mx_set_slot(int s) { if (s >= 1 && s <= 8) slot = s; thumb_for = -1; }
void mx_message(const char* m) { snprintf(message, sizeof(message), "%s", m); }

static void slot_step(int d) {
	int n = host->nSlots;
	slot = (slot - 1 + d + n) % n + 1;
	thumb_for = -1;
}

static int max_visible(void) { return (SCR - ((PAD + PILL) * 2 + BTN)) / BTN; }

static void list_move(MxList* L, int d) {
	int vis = max_visible();
	if (L->count < 1) return;
	L->sel += d;
	if (L->sel < 0) { L->sel = L->count - 1; L->start = MAXV(0, L->count - vis); }
	else if (L->sel >= L->count) { L->sel = 0; L->start = 0; }
	else if (L->sel < L->start) L->start = L->sel;
	else if (L->sel >= L->start + vis) L->start = L->sel - vis + 1;
}

static void push_list(MxList* L) {
	if (L->on_open) L->on_open(L);
	L->sel = 0; L->start = 0;
	if (depth < 4) stack[depth++] = L;
}

static void ra_toast_draw(SDL_Renderer* r);
static bool ra_toast_busy(void);
static void ach_draw(SDL_Renderer* r);
static int ach_step(const MxIn* in);

static void mini_leave(void) {
	page = 0;
	if (mo_cov) { SDL_DestroyTexture(mo_cov); mo_cov = NULL; mo_cov_key[0] = 0; }
}
static void mini_cmd(const char* c, int idx) {
	Mo_cmd(c);
	mo_flash_idx = idx; mo_flash_until = SDL_GetTicks() + 220; mo_next_poll = SDL_GetTicks() + 150;
}

/* leave the list that asked (after its message): MX_POP */
static void pop_list(void) {
	if (--depth <= 0) page = 0;
}

int mx_step(const MxIn* in) {
	if (in->up || in->down || in->left || in->right || in->a || in->b || in->x || in->start || in->l1 || in->r1 || in->select || in->chord) mx_click();
	if (message[0]) {
		if (in->a || in->b) {
			message[0] = 0;
			if (pop_after) pop_after = 0, pop_list();
		}
		return MX_NONE;
	}
	if (page == 2) {
		uint32_t now = SDL_GetTicks();
		if (now >= mo_next_poll) { mo_next_poll = now + 400; Mo_read(&mo); }
		if (in->b || in->chord) { mini_leave(); return MX_NONE; }
		if (in->select) Mo_visNext();
		if (in->start) mini_cmd("toggle", 2);
		if (in->l1) mini_cmd("prev", 1);
		if (in->r1) mini_cmd("next", 3);
		if (in->left) { if (mo_sel > 1) mo_sel--; }
		else if (in->right) { if (mo_sel < 3) mo_sel++; }
		else if (in->a) mini_cmd(mo_sel == 1 ? "prev" : mo_sel == 3 ? "next" : "toggle", -1);
		return MX_NONE;
	}
	if (page == 3 || page == 4) { ach_step(in); return MX_NONE; }
	if (page == 0) {
		if (in->chord) {
			page = 2; mo_sel = 2;
			mo_flash_idx = -1; mo_flash_until = 0;
			Mo_spawn(); Mo_read(&mo); Mo_visLoad();
			mo_next_poll = SDL_GetTicks() + 400;
			return MX_NONE;
		}
		if (in->down) sel = (sel + 1) % 5;
		if (in->up) sel = (sel + 4) % 5;
		if ((sel == 1 || sel == 2) && (in->left || in->right)) slot_step(in->left ? -1 : 1);
		if (in->b || in->start) return MX_CLOSE;
		if (in->a) {
			switch (sel) {
			case 0: return MX_CLOSE;
			case 1: return MX_SAVE;
			case 2: if (host->slotExists(slot)) return MX_LOAD; break;
			case 3: page = 1; depth = 0; push_list(host->options); break;
			case 4: return MX_QUIT;
			}
		}
		return MX_NONE;
	}
	MxList* L = stack[depth - 1];
	MxItem* items = L->items;
	if (await_bind) {
		if (in->press > 0) {
			MxItem* it = &items[L->sel];
			it->value = in->press + (in->mod ? MX_LOCAL_BUTTONS : 0);
			if (L->on_change) L->on_change(L, L->sel);
			await_bind = 0;
			list_move(L, 1);
		}
		return MX_NONE;
	}
	if (L->count > 0) {
		MxItem* it = &items[L->sel];
		if (in->up) list_move(L, -1);
		else if (in->down) list_move(L, 1);
		else if ((in->l1 || in->r1) && L->count > max_visible()) {
			int vis = max_visible();
			L->sel += in->l1 ? -vis : vis;
			L->start += in->l1 ? -vis : vis;
			if (L->sel < 0) L->sel = 0;
			if (L->sel > L->count - 1) L->sel = L->count - 1;
			if (L->start < 0) L->start = 0;
			if (L->start > L->count - vis) L->start = L->count - vis;
		} else if (it->values && L->type != MXL_INPUT && (in->left || in->right)) {
			int n = 0;
			while (it->values[n]) n++;
			if (in->left) it->value = it->value > 0 ? it->value - 1 : n - 1;
			else it->value = it->values[it->value + 1] ? it->value + 1 : 0;
			if (L->on_change) L->on_change(L, L->sel);
		}
	}
	if (in->b) {
		if (--depth <= 0) page = 0;
		return MX_NONE;
	}
	if (in->start) return MX_CLOSE;
	if (in->a && L->count > 0) {
		MxItem* it = &items[L->sel];
		if (it->sub) push_list(it->sub);
		else if (L->type == MXL_INPUT) await_bind = 1;
		else {
			int rv = MX_NONE;
			if (it->on_confirm) rv = it->on_confirm(L, L->sel);
			else if (L->on_confirm) rv = L->on_confirm(L, L->sel);
			if (rv == MX_POP) {
				if (message[0]) pop_after = 1;
				else pop_list();
				return MX_NONE;
			}
			return rv;
		}
	} else if (L->type == MXL_INPUT && in->x && L->count > 0) {
		items[L->sel].value = 0;
		if (L->on_change) L->on_change(L, L->sel);
		list_move(L, 1);
	}
	return MX_NONE;
}

static void load_thumb(SDL_Renderer* r) {
	if (thumb_for == slot && thumb_r == r) return;
	if (thumb_tex) { SDL_DestroyTexture(thumb_tex); thumb_tex = NULL; }
	thumb_for = slot; thumb_r = r;
	if (!host->slotExists(slot)) { thumb_state = 2; return; }
	const char* p = host->slotBmp(slot);
	SDL_Surface* s = p ? SDL_LoadBMP(p) : NULL;
	if (!s) { thumb_state = 3; return; }
	thumb_tex = SDL_CreateTextureFromSurface(r, s);
	SDL_FreeSurface(s);
	thumb_state = thumb_tex ? 1 : 3;
}

static void draw_state_box(SDL_Renderer* r) {
	const int WR = 4 * S, PAGH = 6 * S;
	int hw = SCR / 2, hh = SCR / 2;
	int pw = hw + WR * 2;
	int ph = hh + WR * 2 + PAGH + WR;
	int ox = SCR - pw - PAD;
	int oy = (SCR - ph) / 2;
	SDL_Color white = { 255, 255, 255, 255 };
	load_thumb(r);
	box_rect(r, A_STATE_BG, ox, oy, pw, ph);
	ox += WR; oy += WR;
	SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
	SDL_SetRenderDrawColor(r, 0, 0, 0, 255);
	SDL_Rect pr = { ox, oy, hw, hh };
	SDL_RenderFillRect(r, &pr);
	if (thumb_state == 1 && thumb_tex) {
		SDL_Rect d = { ox, oy, hw, hh };
		cp(r, thumb_tex, NULL, &d);
	} else {
		const char* m = thumb_state == 3 ? "No Preview" : "Empty Slot";
		int tw, th;
		text_size(f_large, m, &tw, &th);
		text_tl(r, f_large, m, ox + (hw - tw) / 2, oy + (hh - th) / 2, white);
	}
	int n = host->nSlots;
	int px = ox + (pw - 15 * S * n) / 2;
	int py = oy + hh + WR;
	for (int i = 0; i < n; i++) {
		if (i == slot - 1) asset(r, &arect[A_PAGE], px + i * 15 * S, py);
		else asset(r, &arect[A_DOT], px + i * 15 * S + 4, py + 2 * S);
	}
}

static void header(SDL_Renderer* r, const char** hints_right) {
	SDL_Color white = { 255, 255, 255, 255 };
	int ow = hw_group(r);
	int maxw = SCR - PAD * 2 - ow;
	char name[300];
	snprintf(name, sizeof(name), "%s", host->gameName);
	fit_name(name, f_large, maxw);
	int pw = text_w(f_large, name) + 2 * BTN_PAD;
	pill(r, A_BLACK_PILL, PAD, PAD, pw, PILL);
	text_tl(r, f_large, name, PAD + BTN_PAD, PAD + 4 * S, white);
	const char* sleep_[] = { "POWER", "SLEEP", NULL };
	button_group(r, sleep_, 0);
	button_group(r, hints_right, 1);
}

static void draw_main(SDL_Renderer* r) {
	SDL_Color white = { 255, 255, 255, 255 }, black = { 0, 0, 0, 255 };
	static const char* items[5] = { "Continue", "Save", "Load", "Options", "Quit" };
	const char* okay[] = { "B", "BACK", "A", "OKAY", NULL };
	header(r, okay);
	int oy = (((SCR / S) - (PAD / S) * 2) - 5 * 30) / 2;
	for (int i = 0; i < 5; i++) {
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
	Mo_bar(r);
}

/* a name cut to fit before the value on its row */
static void fit_row(char* out, size_t n, const char* name, int limit) {
	snprintf(out, n, "%s", name);
	int len = (int) strlen(out);
	char tmp[300];
	while (len > 0 && text_w(f_small, out) + 2 * OPT_PAD > limit) {
		len--;
		while (len > 0 && (name[len] & 0xC0) == 0x80) len--;
		memcpy(tmp, name, len); tmp[len] = 0;
		strcat(tmp, "...");
		snprintf(out, n, "%s", tmp);
	}
}

static void wrap_text(char* s, void* f, int maxw, int maxlines);
/* minarch's Menu_options */
static void draw_list(SDL_Renderer* r) {
	SDL_Color white = { 255, 255, 255, 255 }, black = { 0, 0, 0, 255 };
	MxList* L = stack[depth - 1];
	hw_group(r); /* (no game name, no button hints here) */
	int vis = max_visible();
	int end = MINV(L->count, L->start + vis);
	int mw;
	int ox, oy = PAD + PILL;
	if (L->type == MXL_LIST) {
		mw = 0;
		for (int i = 0; i < L->count; i++) mw = MAXV(mw, text_w(f_small, L->items[i].name) + OPT_PAD * 2);
		mw = MINV(mw, SCR - PAD * 2);
		ox = (SCR - mw) / 2;
	} else if (L->type == MXL_FIXED) {
		mw = SCR - PAD * 2;
		ox = PAD;
	} else {
		mw = 0;
		int mrw = 0;
		for (int i = 0; i < L->count; i++) {
			MxItem* it = &L->items[i];
			int lw = text_w(f_small, it->name), w = 0;
			for (int j = 0; it->values && it->values[j]; j++) {
				int rw = text_w(f_tiny, it->values[j]);
				mrw = MAXV(mrw, rw);
				w = MAXV(w, lw + rw);
			}
			w = MAXV(w, lw + mrw) + OPT_PAD * 4;
			mw = MAXV(mw, w);
		}
		mw = MINV(mw, SCR - PAD * 2);
		ox = (SCR - mw) / 2;
	}
	const char* desc = NULL;
	for (int i = L->start, j = 0; i < end; i++, j++) {
		MxItem* it = &L->items[i];
		int ry = oy + j * BTN;
		int isel = (i == L->sel);
		SDL_Color tc = white;
		char nm[300];
		const char* vtxt = NULL;
		if (L->type != MXL_LIST && it->values && !(await_bind && isel)) vtxt = it->values[it->value];
		if (L->type == MXL_LIST) snprintf(nm, sizeof(nm), "%s", it->name);
		else {
			int vw = 0;
			for (int k = 0; it->values && it->values[k]; k++) vw = MAXV(vw, text_w(f_tiny, it->values[k]));
			fit_row(nm, sizeof(nm), it->name, mw - vw - OPT_PAD - 4 * S);
		}
		int nw = text_w(f_small, nm) + OPT_PAD * 2;
		if (isel) {
			if (L->type != MXL_LIST) pill(r, A_OPTION, ox, ry, mw, BTN);
			pill(r, A_BUTTON, ox, ry, nw, BTN);
			tc = black;
			if (it->desc) desc = it->desc;
		}
		text_tl(r, f_small, nm, ox + OPT_PAD, ry + 1 * S, tc);
		if (vtxt) text_tl(r, f_tiny, vtxt, ox + mw - text_w(f_tiny, vtxt) - OPT_PAD, ry + 3 * S, white);
	}
	if (L->count > vis) {
		int sx = (SCR - 24 * S) / 2, sy = ((PILL / S - 4) / 2) * S;
		if (L->start > 0) asset(r, &r_scroll_up, sx, PAD + sy);
		if (end < L->count) asset(r, &r_scroll_down, sx, SCR - (PAD + PILL + BTN) + sy);
		char pos[32];
		snprintf(pos, sizeof(pos), "%d/%d", L->sel + 1, L->count);
		int tw, th;
		text_size(f_tiny, pos, &tw, &th);
		text_tl(r, f_tiny, pos, PAD + BTN_PAD, PAD + (PILL - th) / 2, white);
	}
	if (!desc) desc = L->desc;
	char dwrap[600];
	if (desc && !strchr(desc, '\n') && text_w(f_tiny, desc) > SCR - 24 * S) { /* (a one-line text too long for the footer, as a cheat's full name: wrapped, 3 lines at most) */
		snprintf(dwrap, sizeof(dwrap), "%s", desc);
		wrap_text(dwrap, f_tiny, SCR - 24 * S, 3);
		desc = dwrap;
	}
	if (desc) {
		int lines = count_lines(desc);
		blit_lines(r, f_tiny, desc, 12 * S, SCR - PAD - lines * 12 * S, white);
	}
}

static void draw_message(SDL_Renderer* r) {
	SDL_Color white = { 255, 255, 255, 255 };
	SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
	SDL_SetRenderDrawColor(r, 0, 0, 0, 255);
	SDL_RenderClear(r);
	hw_group(r);
	int lines = count_lines(message);
	int th = text_size_h(f_medium);
	blit_lines(r, f_medium, message, th + 2 * S, (SCR - lines * (th + 2 * S)) / 2, white);
	const char* okay[] = { "A", "OKAY", NULL };
	button_group(r, okay, 1);
}

void mx_draw(SDL_Renderer* r) {
	ensure_ui(r);
	SDL_RenderSetViewport(r, NULL);
	SDL_RenderSetClipRect(r, NULL);
	static uint32_t bat_t;
	uint32_t now = SDL_GetTicks();
	if (!bat_t || now - bat_t > 5000) { bat_t = now ? now : 1; read_battery(); }
	mx_hud_update(false, false);
	SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
	SDL_SetRenderDrawColor(r, 0, 0, 0, page == 2 ? 218 : page ? 255 : 160);
	SDL_RenderFillRect(r, NULL);
	if (message[0]) draw_message(r);
	else if (page == 2) Mo_draw(r);
	else if (page == 3 || page == 4) ach_draw(r);
	else if (page == 0) draw_main(r);
	else draw_list(r);
}

/* ===================================================================== snapshots */

void mx_capture(SDL_Renderer* r) {
	SDL_RenderSetViewport(r, NULL);
	SDL_RenderSetClipRect(r, NULL);
	int w = 0, h = 0;
	SDL_GetRendererOutputSize(r, &w, &h);
	if (w <= 0 || h <= 0) return;
	SDL_Surface* full = SDL_CreateRGBSurfaceWithFormat(0, w, h, 32, SDL_PIXELFORMAT_ARGB8888);
	if (!full) return;
	if (SDL_RenderReadPixels(r, NULL, SDL_PIXELFORMAT_ARGB8888, full->pixels, full->pitch) != 0) { SDL_FreeSurface(full); return; }
	int tw = w / 2, th = h / 2;
	if (snap) SDL_FreeSurface(snap);
	snap = SDL_CreateRGBSurfaceWithFormat(0, tw, th, 32, SDL_PIXELFORMAT_ARGB8888);
	if (snap) {
		for (int y = 0; y < th; y++) {
			Uint32* d = (Uint32*) ((Uint8*) snap->pixels + y * snap->pitch);
			Uint32* a = (Uint32*) ((Uint8*) full->pixels + 2 * y * full->pitch);
			Uint32* b = (Uint32*) ((Uint8*) full->pixels + (2 * y + 1) * full->pitch);
			for (int x = 0; x < tw; x++) {
				Uint32 p[4] = { a[2 * x], a[2 * x + 1], b[2 * x], b[2 * x + 1] };
				Uint32 R = 0, G = 0, B = 0;
				for (int k = 0; k < 4; k++) R += (p[k] >> 16) & 255, G += (p[k] >> 8) & 255, B += p[k] & 255;
				d[x] = 0xFF000000u | ((R / 4) << 16) | ((G / 4) << 8) | (B / 4);
			}
		}
	}
	SDL_FreeSurface(full);
}

bool mx_snapshot_save(const char* bmpPath) {
	return snap && SDL_SaveBMP(snap, bmpPath) == 0;
}


/* ============================================================ volume / brightness bar (libmsettings) */

static int (*ms_getvol)(void), (*ms_getbri)(void);
static int ms_ready;
static void ms_init(void) {
	if (ms_ready) return;
	ms_ready = 1;
	void* h = NULL;
	char p[400];
	const char* sys = getenv("SYSTEM_PATH");
	if (sys && sys[0]) { snprintf(p, sizeof(p), "%s/lib/libmsettings.so", sys); h = dlopen(p, RTLD_NOW); }
	if (!h) h = dlopen("/storage/roms/.system/rgb30/lib/libmsettings.so", RTLD_NOW);
	if (!h) h = dlopen("libmsettings.so", RTLD_NOW);
	if (!h) { logf_("no libmsettings"); return; }
	void (*init)(void) = (void (*)(void)) dlsym(h, "InitSettings");
	ms_getvol = (int (*)(void)) dlsym(h, "GetVolume");
	ms_getbri = (int (*)(void)) dlsym(h, "GetBrightness");
	if (init) init();
}

struct ev { long sec, usec; unsigned short type, code; int value; };
static int vk_fd[8] = { -2, -2, -2, -2, -2, -2, -2, -2 };
/* 1 if VOL+ or VOL- was pressed since the last call */
static int vol_key_poll(void) {
	int hit = 0;
	for (int i = 0; i < 8; i++) {
		if (vk_fd[i] == -2) {
			char p[40];
			snprintf(p, sizeof(p), "/dev/input/event%d", i);
			vk_fd[i] = open(p, O_RDONLY | O_NONBLOCK);
		}
		if (vk_fd[i] < 0) continue;
		struct ev e[16];
		ssize_t n;
		while ((n = read(vk_fd[i], e, sizeof(e))) > 0) {
			int cnt = (int) (n / sizeof(struct ev));
			for (int k = 0; k < cnt; k++)
				if (e[k].type == 1 && (e[k].code == 114 || e[k].code == 115 || e[k].code == 128 || e[k].code == 129) && e[k].value >= 1) { hit = 1; if (e[k].value == 1) mx_click(); }
		}
	}
	return hit;
}

static int hud_kind;          /* 0 none, 1 brightness, 2 volume */
static uint32_t hud_until;
static int last_vol = -1, last_bri = -1;
static int r3_used;

static int hud_active(void) { return hud_kind && SDL_GetTicks() < hud_until; }

/* modDown: L3 / R3 / MENU held (the volume keys then change the brightness) */
void mx_hud_update(bool modDown, bool r3Down) {
	ms_init();
	int vk = vol_key_poll();
	int v = ms_getvol ? ms_getvol() : -1, b = ms_getbri ? ms_getbri() : -1;
	int kind = 0;
	if (b != last_bri && last_bri >= 0) kind = 1;
	if (v != last_vol && last_vol >= 0) kind = 2;
	if (vk && !kind) kind = modDown ? 1 : 2;
	last_vol = v; last_bri = b;
	if (kind) {
		hud_kind = kind;
		hud_until = SDL_GetTicks() + 700;
		if (modDown || r3Down) r3_used = 1; /* the key press was a modifier use: no menu / swap on its release */
	}
}
bool mx_take_r3_used(void) { bool u = r3_used; r3_used = 0; return u; }

static int setting_hud(SDL_Renderer* r) {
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
	if (hud_kind == 1 || val > 0) pill(r, A_BAR, bx, by, (int) (bw * ((float) val / vmax)), 4 * S);
	return ow;
}

/* ================================================================== notices over the game */

static char notice_txt[120];
static uint32_t notice_until;
static char toast_txt[64];
static uint32_t toast_until;
void mx_toast(const char* t) {
	snprintf(toast_txt, sizeof(toast_txt), "%s", t);
	toast_until = SDL_GetTicks() + 1200;
}
void mx_notice(const char* t) {
	snprintf(notice_txt, sizeof(notice_txt), "%s", t);
	notice_until = SDL_GetTicks() + (strstr(t, "State loaded") ? 3000 : 2000);
}

/* the notice (bottom left, small font as minarch's) and the volume / brightness bar, over the game */
void mx_overlay_draw(SDL_Renderer* r, bool modDown, bool r3Down) {
	ensure_ui(r);
	mx_hud_update(modDown, r3Down);
	bool n = notice_txt[0] && SDL_GetTicks() < notice_until;
	bool tt = toast_txt[0] && SDL_GetTicks() < toast_until;
	bool ra_on = ra_toast_busy();
	if (!n && !tt && !ra_on && !hud_active()) return;
	SDL_Rect vp;
	SDL_RenderGetViewport(r, &vp);
	SDL_RenderSetViewport(r, NULL);
	SDL_RenderSetClipRect(r, NULL);
	Uint8 cr, cg, cb, ca;
	SDL_BlendMode bm;
	SDL_GetRenderDrawColor(r, &cr, &cg, &cb, &ca);
	SDL_GetRenderDrawBlendMode(r, &bm);
	if (n) {
		SDL_Color black = { 0, 0, 0, 255 };
		int tw, th;
		text_size(f_small, notice_txt, &tw, &th);
		int w = tw + 2 * BTN_PAD, y = SCR - PAD - PILL;
		pill(r, A_WHITE_PILL, PAD, y, w, PILL);
		text_tl(r, f_small, notice_txt, PAD + BTN_PAD, y + (PILL - th) / 2, black);
	}
	if (tt) {
		SDL_Color black = { 0, 0, 0, 255 };
		int tw, th;
		text_size(f_small, toast_txt, &tw, &th);
		int w = tw + 2 * BTN_PAD, x = (SCR - w) / 2;
		pill(r, A_WHITE_PILL, x, PAD, w, PILL);
		text_tl(r, f_small, toast_txt, x + BTN_PAD, PAD + (PILL - th) / 2, black);
	}
	if (ra_on) ra_toast_draw(r);
	if (hud_active()) setting_hud(r);
	SDL_SetRenderDrawColor(r, cr, cg, cb, ca);
	SDL_SetRenderDrawBlendMode(r, bm);
	SDL_RenderSetViewport(r, &vp);
}

/* ================================================================ minarch's debug HUD */

#define DB_CW 5
#define DB_CH 9
static void db_text(SDL_Renderer* r, const char* text, int ox, int oy, SDL_Rect img, int sw, int sh, double k) {
	int len = (int) strlen(text);
	int w = (DB_CW + 1) * len - 1, h = DB_CH;
	if (ox < 0) ox = sw - w + ox;
	if (oy < 0) oy = sh - h + oy;
#define PX(v) ((int) ((v) * k + 0.5))
	SDL_SetRenderDrawColor(r, 0, 0, 0, 255);
	SDL_Rect bg = { img.x + PX(ox - 1), img.y + PX(oy - 1), PX(ox + w + 1) - PX(ox - 1), PX(oy + h + 1) - PX(oy - 1) };
	SDL_RenderFillRect(r, &bg);
	SDL_SetRenderDrawColor(r, 255, 255, 255, 255);
	for (int i = 0; i < len; i++) {
		const char* c = bitmap_font[(unsigned char) text[i]];
		if (!c) continue;
		for (int y = 0; y < DB_CH; y++)
			for (int x = 0; x < DB_CW; x++)
				if (c[y * DB_CW + x] == '1') {
					int gx = ox + i * (DB_CW + 1) + x, gy = oy + y;
					SDL_Rect p = { img.x + PX(gx), img.y + PX(gy), PX(gx + 1) - PX(gx), PX(gy + 1) - PX(gy) };
					SDL_RenderFillRect(r, &p);
				}
	}
#undef PX
}

/* process CPU use, percent, over the last second or so */
static double cpu_use(void) {
	static double last_cpu, last_t, use;
	struct timespec c, t;
	clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &c);
	clock_gettime(CLOCK_MONOTONIC, &t);
	double cn = c.tv_sec + c.tv_nsec / 1e9, tn = t.tv_sec + t.tv_nsec / 1e9;
	if (last_t == 0) { last_t = tn; last_cpu = cn; }
	if (tn - last_t >= 1.0) {
		use = (cn - last_cpu) / (tn - last_t) * 100.0;
		last_t = tn; last_cpu = cn;
	}
	return use;
}

/* img: the game's picture in window pixels; the source is sw x sh at k window pixels per source pixel.
 * Four corners as minarch: size and scale / position and scaled size / fps, cpu and use / output size. */
void mx_debug_hud(SDL_Renderer* r, SDL_Rect img, int sw, int sh, double k, double fps, double cpu) {
	SDL_Rect vp;
	SDL_RenderGetViewport(r, &vp);
	SDL_RenderSetViewport(r, NULL);
	SDL_RenderSetClipRect(r, NULL);
	Uint8 cr, cg, cb, ca;
	SDL_BlendMode bm;
	SDL_GetRenderDrawColor(r, &cr, &cg, &cb, &ca);
	SDL_GetRenderDrawBlendMode(r, &bm);
	SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
	char t[64];
	snprintf(t, sizeof(t), "%ix%i %ix", sw, sh, (int) (k + 0.5));
	db_text(r, t, 2, 2, img, sw, sh, k);
	snprintf(t, sizeof(t), "%i,%i %ix%i", img.x, img.y, img.w, img.h);
	db_text(r, t, -2, 2, img, sw, sh, k);
	snprintf(t, sizeof(t), "%.01f/%.01f %i%%", fps, cpu, (int) cpu_use());
	db_text(r, t, 2, -2, img, sw, sh, k);
	snprintf(t, sizeof(t), "%ix%i", img.w, img.h);
	db_text(r, t, -2, -2, img, sw, sh, k);
	SDL_SetRenderDrawColor(r, cr, cg, cb, ca);
	SDL_SetRenderDrawBlendMode(r, bm);
	SDL_RenderSetViewport(r, &vp);
}

void mx_thumb_refresh(void) { thumb_for = -1; }

/* ===================================================================== screenshots */

bool mx_shots_on(void) {
	char p[520];
	const char* u = getenv("SHARED_USERDATA_PATH");
	snprintf(p, sizeof(p), "%s/screenshots_on", (u && u[0]) ? u : "/storage/roms/.userdata/shared");
	return access(p, F_OK) == 0;
}

extern char** environ;
static void play_wav(const char* wav) {
	if (access(wav, R_OK) != 0) return;
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
	posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
	char* av[] = { "aplay", "-q", (char*) wav, NULL };
	pid_t pid;
	posix_spawnp(&pid, "aplay", &fa, NULL, av, environ);
	posix_spawn_file_actions_destroy(&fa);
}

static void flash_step(SDL_Renderer* r, SDL_Texture* tex, int alpha) {
	SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
	if (tex) SDL_RenderCopy(r, tex, NULL, NULL);
	SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
	SDL_SetRenderDrawColor(r, 255, 255, 255, alpha);
	SDL_RenderFillRect(r, NULL);
	SDL_RenderPresent(r);
	SDL_Delay(14);
}

/* MaxUI's naming: <dir>/YYYYMMDD-HHMMSS.png, the window as it is, with the camera flash and sound */
bool mx_screenshot(SDL_Renderer* r, const char* dir) {
	SDL_RenderSetViewport(r, NULL);
	SDL_RenderSetClipRect(r, NULL);
	int w = 0, h = 0;
	SDL_GetRendererOutputSize(r, &w, &h);
	if (w <= 0 || h <= 0) return false;
	SDL_Surface* sf = SDL_CreateRGBSurfaceWithFormat(0, w, h, 32, SDL_PIXELFORMAT_ARGB8888);
	if (!sf) return false;
	if (SDL_RenderReadPixels(r, NULL, SDL_PIXELFORMAT_ARGB8888, sf->pixels, sf->pitch) != 0) { SDL_FreeSurface(sf); return false; }
	for (int y = 0; y < h; y++) {
		Uint32* px = (Uint32*) ((Uint8*) sf->pixels + y * sf->pitch);
		for (int x = 0; x < w; x++) px[x] |= 0xFF000000u;
	}
	SDL_Texture* tex = SDL_CreateTextureFromSurface(r, sf);
	play_wav(res_path("screenshot.wav"));
	for (int a = 64; a < 255; a += 64) flash_step(r, tex, a);
	flash_step(r, tex, 255);
	char d[520], path[700], stamp[40];
	snprintf(d, sizeof(d), "%s", (dir && dir[0]) ? dir : "/storage/roms/Screenshots");
	mkdir(d, 0755);
	time_t t = time(NULL);
	struct tm tmv;
	localtime_r(&t, &tmv);
	strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tmv);
	snprintf(path, sizeof(path), "%s/%s.png", d, stamp);
	for (int n = 2; access(path, F_OK) == 0 && n < 100; n++) snprintf(path, sizeof(path), "%s/%s-%d.png", d, stamp, n);
	int (*savepng)(SDL_Surface*, const char*) = NULL;
	void* lib = dlopen("libSDL2_image-2.0.so.0", RTLD_NOW);
	if (lib) savepng = (int (*)(SDL_Surface*, const char*)) dlsym(lib, "IMG_SavePNG");
	bool ok = savepng && savepng(sf, path) == 0;
	if (!ok) {
		snprintf(path + strlen(path) - 4, 6, ".bmp");
		ok = SDL_SaveBMP(sf, path) == 0;
	}
	for (int a = 255; a > 0; a -= 28) flash_step(r, tex, a);
	SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
	if (tex) { SDL_RenderCopy(r, tex, NULL, NULL); SDL_DestroyTexture(tex); }
	SDL_FreeSurface(sf);
	return ok;
}

/* ===================================================================== navigation sound */

static pid_t click_pid;
void mx_click(void) {
	char off[520];
	const char* u = getenv("SHARED_USERDATA_PATH");
	snprintf(off, sizeof(off), "%s/navsound_off", (u && u[0]) ? u : "/storage/roms/.userdata/shared");
	if (access(off, F_OK) == 0) return;
	const char* wav = res_path("scroll.wav");
	if (access(wav, R_OK) != 0) return;
	/* the last click is left to finish (killing an audio client mid-sound can make the music stutter); finished ones are reaped */
	if (click_pid > 0 && waitpid(click_pid, NULL, WNOHANG) != 0) click_pid = 0;
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
	posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
	char* av[] = { "aplay", "-q", (char*) wav, NULL };
	pid_t pid;
	if (posix_spawnp(&pid, "aplay", &fa, NULL, av, environ) == 0) { if (click_pid <= 0) click_pid = pid; }
	posix_spawn_file_actions_destroy(&fa);
}

/* ===================================================================== button hints in the black bands */

/* a rounded rectangle with soft corners (rad = h / 2: a pill or a circle) */
static void rrect(SDL_Renderer* r, int x, int y, int w, int h, int rad, int cr, int cg, int cb, int ca) {
	SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
	for (int j = 0; j < h; j++) {
		double ex = 0;
		if (j < rad || j >= h - rad) {
			double d = rad - (j < rad ? j + 0.5 : h - j - 0.5);
			ex = rad - sqrt((double) rad * rad - d * d);
		}
		int full = (int) ceil(ex);
		SDL_SetRenderDrawColor(r, cr, cg, cb, ca);
		SDL_Rect f = { x + full, y + j, w - 2 * full, 1 };
		if (f.w > 0) SDL_RenderFillRect(r, &f);
		if (full > ex) {
			SDL_SetRenderDrawColor(r, cr, cg, cb, (int) (ca * (full - ex) + 0.5));
			SDL_Rect a = { x + full - 1, y + j, 1, 1 }, b = { x + w - full, y + j, 1, 1 };
			SDL_RenderFillRect(r, &a);
			SDL_RenderFillRect(r, &b);
		}
	}
}

enum { HS_CIRCLE, HS_SQUARE, HS_PILL };
static void hint_item(SDL_Renderer* r, int cx, int icy, const char* glyph, int shape, const char* label) {
	const int G = 32;
	SDL_Color gray = { 0x99, 0x99, 0x99, 255 }, white = { 255, 255, 255, 255 };
	int tw, th;
	text_size(f_tiny, glyph, &tw, &th);
	int w = shape == HS_PILL ? MAXV(G, tw + 20) : G;
	rrect(r, cx - w / 2, icy - G / 2, w, G, shape == HS_SQUARE ? 8 : G / 2, 255, 255, 255, g_alpha);
	text_tl(r, f_tiny, glyph, cx - tw / 2, icy - th / 2, gray);
	int lw, lh;
	text_size(f_tiny, label, &lw, &lh);
	text_tl(r, f_tiny, label, cx - lw / 2, icy + 30 - lh / 2, white);
}

static int hint_mode;           /* 0 dim, 1 show, 2 hide */
static uint32_t hint_act, hint_t;
static double hint_a = 255;
static SDL_Texture* hint_tex;
static int hint_key = -1;
void mx_hints_mode(int m) { hint_mode = m; hint_act = SDL_GetTicks(); }
int mx_l2_label;
void mx_hints_wake(void) { hint_act = SDL_GetTicks(); }

void mx_hints_draw(SDL_Renderer* r, bool top, bool pinball, int smallX, int smallW) {
	if (hint_mode == 2) return;
	ensure_ui(r);
	uint32_t now = SDL_GetTicks();
	if (!hint_act) hint_act = now;
	double target = (hint_mode == 0 && now - hint_act > 30000) ? 51 : 255;
	if (!hint_t) hint_a = target;
	uint32_t dt = hint_t ? now - hint_t : 0;
	if (dt > 50) dt = 50;
	hint_t = now;
	double step = (255.0 - 51.0) * dt / 500.0;   /* 20% <-> 100% in half a second */
	if (hint_a < target) hint_a = MINV(target, hint_a + step);
	else if (hint_a > target) hint_a = MAXV(target, hint_a - step);
	SDL_Rect vp;
	SDL_RenderGetViewport(r, &vp);
	SDL_RenderSetViewport(r, NULL);
	SDL_RenderSetClipRect(r, NULL);
	Uint8 cr, cg, cb, ca;
	SDL_BlendMode bm;
	SDL_GetRenderDrawColor(r, &cr, &cg, &cb, &ca);
	SDL_GetRenderDrawBlendMode(r, &bm);
	/* the hints are drawn once into a texture (many small fills and texts a frame would slow the game down) */
	int key = (pinball ? 2 : 0) | ((top && !pinball) ? 1 : 0) | (smallX << 2) | (smallW << 14) | (mx_l2_label ? 1 << 26 : 0);
	if (!hint_tex || key != hint_key) {
		if (hint_tex) SDL_DestroyTexture(hint_tex);
		hint_tex = SDL_CreateTexture(r, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_TARGET, SCR, SCR);
		hint_key = key;
		if (hint_tex) {
			SDL_Texture* old = SDL_GetRenderTarget(r);
			SDL_SetTextureBlendMode(hint_tex, SDL_BLENDMODE_BLEND);
			SDL_SetRenderTarget(r, hint_tex);
			SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
			SDL_SetRenderDrawColor(r, 0, 0, 0, 0);
			SDL_RenderClear(r);
			g_alpha = 255;
			int dy = (top && !pinball) ? -531 : 0;
			int LX = smallX / 2, RX = (smallX + smallW + SCR) / 2;   /* the middle of the black bands beside the screen */
			const int Y1 = 575, Y2 = 652;
			if (!pinball) {
				hint_item(r, LX, Y1 + dy, "L2", HS_SQUARE, mx_l2_label ? "View" : "Layout");
				hint_item(r, LX, Y2 + dy, "L3", HS_CIRCLE, "Swap");
			}
			hint_item(r, RX, Y1 + dy, "R3", HS_CIRCLE, "Menu");
			hint_item(r, RX, Y2 + dy, pinball ? "PWR" : "POWER", HS_PILL, "Sleep"); /* (PWR: pinball's screens come close) */
			SDL_SetRenderTarget(r, old);
		}
	}
	if (hint_tex) {
		SDL_SetTextureAlphaMod(hint_tex, (Uint8) (hint_a + 0.5));
		SDL_RenderCopy(r, hint_tex, NULL, NULL);
	}
	SDL_SetRenderDrawColor(r, cr, cg, cb, ca);
	SDL_SetRenderDrawBlendMode(r, bm);
	SDL_RenderSetViewport(r, &vp);
}

/* ===================================================================== POWER: sleep, power off */

static int pwr_fd = -2;
static uint32_t pwr_down_at;
static char bl_path[300];

int mx_power_poll(void) {
	if (lb_tick(1) == 2) return 2;   /* bateria al 2 %: igual que mantener POWER 1 s */
	if (pwr_fd == -2) {
		char path[64] = "/dev/input/event0";
		FILE* f = fopen("/proc/bus/input/devices", "r");
		if (f) {
			char line[256];
			int is_p = 0;
			while (fgets(line, sizeof(line), f)) {
				if (!strncmp(line, "N: Name=", 8)) is_p = (strcasestr(line, "pwrkey") != NULL || strcasestr(line, "power") != NULL);
				else if (!strncmp(line, "H: Handlers=", 12) && is_p) {
					char* e = strstr(line, "event");
					if (e) { snprintf(path, sizeof(path), "/dev/input/event%d", atoi(e + 5)); break; }
				}
			}
			fclose(f);
		}
		pwr_fd = open(path, O_RDONLY | O_NONBLOCK);
	}
	if (pwr_fd < 0) return 0;
	struct ev e[8];
	ssize_t n;
	int act = 0;
	while ((n = read(pwr_fd, e, sizeof(e))) > 0) {
		int cnt = (int) (n / sizeof(struct ev));
		for (int i = 0; i < cnt; i++) {
			if (e[i].type != 1 || e[i].code != 116) continue;
			if (e[i].value == 1) {
				mx_click(); /* POWER sounds, in the game, in the menu and when it wakes */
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
	DIR* d = opendir("/sys/class/backlight");
	if (!d) return;
	struct dirent* e;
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
	FILE* f = fopen(bl_path, "r");
	if (f) { if (fscanf(f, "%d", &v) != 1) v = -1; fclose(f); }
	return v;
}
static void bl_set(int v) {
	if (!bl_path[0]) return;
	FILE* f = fopen(bl_path, "w");
	if (f) { fprintf(f, "%d", v); fclose(f); }
}
static int ac_online(void) {
	int v = 0;
	FILE* f = fopen("/sys/class/power_supply/ac/online", "r");
	if (f) { if (fscanf(f, "%d", &v) != 1) v = 0; fclose(f); }
	return v;
}

static void black_frames(SDL_Renderer* r) {
	SDL_RenderSetViewport(r, NULL);
	SDL_RenderSetClipRect(r, NULL);
	SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
	SDL_SetRenderDrawColor(r, 0, 0, 0, 255);
	for (int i = 0; i < 2; i++) { SDL_RenderClear(r); SDL_RenderPresent(r); }
}

int mx_sleep(SDL_Renderer* r) {
	logf_("sleep");
	bl_find();
	int old = bl_get();
	if (old <= 0) old = 48;
	black_frames(r);
	bl_set(0);
	pwr_down_at = 0;
	uint32_t t0 = SDL_GetTicks();
	for (;;) {
		SDL_Delay(100);
		SDL_PumpEvents();
		int a = mx_power_poll();
		if (a || pwr_down_at) { pwr_down_at = 0; break; }
		if (SDL_GetTicks() - t0 >= 120000) {
			if (ac_online()) t0 += 60000;   /* plugged in: no power off */
			else return 2;                   /* (the backlight stays off) */
		}
	}
	bl_set(old);
	SDL_FlushEvents(SDL_FIRSTEVENT, SDL_LASTEVENT);
	logf_("wake");
	return 0;
}

void mx_poweroff_screen(SDL_Renderer* r, const char* msg) {
	ensure_ui(r);
	SDL_RenderSetViewport(r, NULL);
	SDL_RenderSetClipRect(r, NULL);
	SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
	SDL_SetRenderDrawColor(r, 0, 0, 0, 255);
	SDL_RenderClear(r);
	if (msg) {
		SDL_Color white = { 255, 255, 255, 255 };
		blit_lines(r, f_large, msg, 24 * S, (SCR - 2 * 24 * S) / 2, white);
	}
	SDL_RenderPresent(r);
}

static void write_auto_resume(void) {
	FILE* f = fopen("/proc/self/cmdline", "r");
	if (!f) return;
	char buf[2048];
	size_t n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	buf[n] = 0;
	char* last = NULL;
	for (char* p = buf; p < buf + n; p += strlen(p) + 1) last = p;
	if (!last || last == buf) return;
	const char* sd = getenv("SDCARD_PATH");
	if (!sd || !sd[0]) sd = "/storage/roms";
	size_t sl = strlen(sd);
	if (strncmp(last, sd, sl) != 0 || last[sl] != '/') { logf_("auto_resume: the ROM is not under SDCARD_PATH"); return; }
	char dir[600], path[700];
	snprintf(dir, sizeof(dir), "%s/.userdata", sd); mkdir(dir, 0777);
	snprintf(dir, sizeof(dir), "%s/.userdata/shared", sd); mkdir(dir, 0777);
	snprintf(dir, sizeof(dir), "%s/.userdata/shared/.minui", sd); mkdir(dir, 0777);
	snprintf(path, sizeof(path), "%s/auto_resume.txt", dir);
	FILE* o = fopen(path, "w");
	if (!o) { logf_("auto_resume: couldn't write"); return; }
	fputs(last + sl, o);
	fclose(o);
	sync();
}

void mx_poweroff_prepare(void) {
	bl_find();
	bl_set(0);
	FILE* bp = fopen("/sys/class/backlight/backlight/bl_power", "w");
	if (bp) { fprintf(bp, "4"); fclose(bp); }
	write_auto_resume();
	FILE* pf = fopen("/tmp/gbads_poweroff", "w");
	if (pf) { fprintf(pf, "1"); fclose(pf); }
}

/* ---- transitions: a grid of black squares over the live game (reveal when a game starts or wakes, cover before sleep or quit) ---- */
static int mx_tr_p = -1;     /* -1: none; 0..1000: progress; stays 1000 once a "cover" is done (the screen stays black) */
static int mx_tr_reveal = 0; /* 1: squares go away (image appears), 0: squares cover the image */

int mx_tr_begin(int reveal) {
	if (!TR_enabled()) return 0;
	mx_tr_reveal = reveal ? 1 : 0;
	mx_tr_p = 0;
	return 1;
}
int mx_tr_finished(void) { return mx_tr_p < 0 || mx_tr_p >= 1000; }

/* called just before each presented frame */
void mx_tr_overlay(SDL_Renderer* r) {
	if (mx_tr_p < 0 || !r) return;
	int W = 0, H = 0;
	SDL_GetRendererOutputSize(r, &W, &H);
	if (W <= 0 || H <= 0) return;
	SDL_RenderSetViewport(r, NULL);
	SDL_RenderSetClipRect(r, NULL);
	SDL_BlendMode pm;
	SDL_GetRenderDrawBlendMode(r, &pm);
	TR_drawRenderer(r, W, H, mx_tr_reveal, mx_tr_p);
	SDL_SetRenderDrawBlendMode(r, pm);
	if (mx_tr_p < 1000) {
		mx_tr_p += 1000 * 17 / TR_MS; /* by frame, as in MaxUI: a stalled game does not skip the animation */
		if (mx_tr_p > 1000) mx_tr_p = 1000;
	} else if (mx_tr_reveal) mx_tr_p = -1; /* the reveal is over (a cover stays black until the next reveal) */
}
