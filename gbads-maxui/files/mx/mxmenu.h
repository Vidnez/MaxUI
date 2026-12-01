#ifndef MXMENU_H
#define MXMENU_H
/* MaxUI-style pause menu (see mxmenu.c). */
#include <stdbool.h>
#include <stdint.h>
#include <SDL.h>

struct MxList;
typedef struct MxItem {
	const char* name;
	const char* desc;
	const char* const* values; /* NULL-ended labels */
	int value;
	int id;
	struct MxList* sub;                          /* A opens it */
	int (*on_confirm)(struct MxList*, int item); /* A (MX_* or 0) */
} MxItem;

typedef enum { MXL_LIST, MXL_FIXED, MXL_INPUT } MxType; /* as minarch's MENU_LIST / MENU_FIXED / MENU_INPUT */

typedef struct MxList {
	MxType type;
	const char* desc;
	MxItem* items;
	int count;
	void (*on_open)(struct MxList*);             /* refresh the values */
	void (*on_change)(struct MxList*, int item); /* a value changed / was bound / cleared */
	int (*on_confirm)(struct MxList*, int item);
	int sel, start;
} MxList;

extern const char* const mx_button_labels[]; /* 1..16 buttons, 17..32 MENU+ each */
#define MX_LOCAL_BUTTONS 16

typedef struct MxHost {
	const char* gameName;
	int nSlots;                       /* 8 */
	int (*slotExists)(int slot);      /* slot 1..nSlots */
	const char* (*slotBmp)(int slot); /* its picture, or NULL */
	MxList* options;                  /* the Options list */
} MxHost;

enum { MX_NONE, MX_CLOSE, MX_SAVE, MX_LOAD, MX_QUIT, MX_POP /* (from on_confirm: back out of this list once its message is read) */ };

typedef struct MxIn {
	bool up, down, left, right, a, b, x, start, l1, r1; /* pressed this frame (up/down/left/right: with repeat) */
	int press;  /* a button being set: its label number (1..16), else 0 */
	bool mod;   /* MENU held with it */
	bool select, chord; /* SELECT; L2+R2 pressed (the Mini Player) */
} MxIn;

void mx_open(const MxHost* h);
int mx_step(const MxIn* in); /* what the menu asks for; the slot with mx_slot() */
int mx_slot(void);
void mx_set_slot(int slot);
void mx_message(const char* m); /* a message that waits for A / B */
void mx_draw(SDL_Renderer* r); /* over the (already drawn) game */
/* the game's picture at 360x360 (half of the window), taken before the menu is drawn */
void mx_capture(SDL_Renderer* r);
bool mx_snapshot_save(const char* bmpPath);
void mx_thumb_refresh(void);           /* the picture of the slot was written */
void mx_notice(const char* text);      /* a notice over the game, bottom left */
void mx_overlay_draw(SDL_Renderer* r, bool modDown, bool r3Down); /* notice + volume/brightness bar, every frame */
void mx_hud_update(bool modDown, bool r3Down);
bool mx_take_r3_used(void);            /* R3 was the modifier of a volume key: it must not open the menu */
void mx_debug_hud(SDL_Renderer* r, SDL_Rect img, int sw, int sh, double k, double fps, double cpu);
bool mx_shots_on(void);
bool mx_screenshot(SDL_Renderer* r, const char* dir);

/* RetroAchievements: a notice (kind 1 achievement, 2 game completed, 3 mastered, 4/5 with a medal at the end) and the list */
typedef struct MxAch { const char* title; const char* desc; const char* badge; unsigned points; int unlocked; long when; } MxAch;
void mx_ra_toast(const char* title, const char* suffix, const char* badge, int kind);
void mx_ach_open(const MxAch* list, int n, int unlocked);

/* the click of the menus' navigation (scroll.wav, unless MaxUI has it off) */
void mx_click(void);
/* a notice at the top, centred: white pill, black text (a layout change) */
void mx_toast(const char* text);
/* the buttons' hints in the black bands of the window. mode: 0 dim after 30 s (default), 1 show, 2 hide.
 * top: the small screen is on top (the hints go up with it); pinball: only Menu and Sleep, never moved. */
void mx_hints_mode(int mode);
void mx_hints_wake(void);
extern int mx_l2_label;                /* the L2 hint reads View (the Contextual Toggle) instead of Layout */
void mx_hints_draw(SDL_Renderer* r, bool top, bool pinball, int smallX, int smallW); /* (the small screen's x and width: the hints are centred in the bands beside it) */
/* POWER: 0 nothing, 1 a short press (sleep), 2 held (quicksave and power off) */
int mx_power_poll(void);
/* sleeps (screen and backlight off) until POWER; 0 woken, 2 two minutes passed on battery (power off) */
int mx_sleep(SDL_Renderer* r);
int mx_tr_begin(int reveal); /* transition (grid of squares) over the game: reveal=1 shows the image, 0 covers it; 0 if disabled */
int mx_tr_finished(void);
void mx_tr_overlay(SDL_Renderer* r); /* drawn just before each frame is presented */
/* the screen shown while the console powers off (msg may be NULL: black only) */
void mx_poweroff_screen(SDL_Renderer* r, const char* msg);
/* backlight off, the ROM written as the game to resume at the next start (what the overlays do) */
void mx_poweroff_prepare(void);
/* the Guide reader (blocking). poll fills *held with the buttons held (K_* bits) and returns the ones pressed (arrows repeat is done here).
 * 0 done, 1 a message was set, 2 power off asked (mx_power_pending() gives it to the game's loop) */
int mx_guide(SDL_Renderer* r, const char* romName, uint32_t (*poll)(uint32_t* held));
int mx_power_pending(void);
void mx_message_clear(void);
#define MXK_UP 1
#define MXK_DOWN 2
#define MXK_LEFT 4
#define MXK_RIGHT 8
#define MXK_A 16
#define MXK_B 32
#define MXK_L3 64
#define MXK_R3 128
#define MXK_L1 256
#define MXK_R1 512
#define MXK_START 1024
#define MXK_SELECT 2048
#define MXK_X 4096
#define MXK_Y 8192
#define MXK_L2 16384
#define MXK_R2 32768
/* the game's audio lowered while the Mini Player's music plays */
void mx_duck(int16_t* samples, int n);
void mx_sfx_mix(int16_t* samples, int n, int rate); /* RetroAchievements sounds, into the game's audio */

#endif
