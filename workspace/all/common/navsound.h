// navsound.h: sonido de navegacion (scroll.wav) y de desbloqueo (unlock.wav) con aplay. Compartido por minui.c y minarch.c
#ifndef NAVSOUND_H
#define NAVSOUND_H
#include <spawn.h>
#include <signal.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <time.h>
#include <sys/stat.h>
#include <unistd.h>

// ---- sonidos de interfaz (aplay en segundo plano) ----
#define NAVSND_OFF_PATH SHARED_USERDATA_PATH "/navsound_off"
#define SFX_SCROLL RES_PATH "/scroll.wav"
#define SFX_UNLOCK RES_PATH "/unlock.wav"
#define SFX_SHOT RES_PATH "/screenshot.wav"
extern char** environ;
static pid_t nav_pid = 0;
static int nav_mute = 0;
static uint32_t nav_mask = 0; // 0: suena cualquier boton; si no, solo estos (Pantalla de bloqueo)
#ifndef NAV_ACTIVE_DEFAULT
#define NAV_ACTIVE_DEFAULT 1
#endif
static int nav_active = NAV_ACTIVE_DEFAULT; // minarch: solo dentro de sus menus
static int nav_pending = 0;
static uint32_t nav_last_click = 0;
#define NAV_PIDS 4
static pid_t nav_pids[NAV_PIDS];
// los clics ya no se cortan con SIGKILL (un cliente de audio que muere de golpe puede hacer tartamudear la musica): se deja terminar cada uno y se recogen al terminar
static void Nav_keep(pid_t p) {
	for (int i = 0; i < NAV_PIDS; i++) if (nav_pids[i] > 0 && waitpid(nav_pids[i], NULL, WNOHANG) != 0) nav_pids[i] = 0;
	for (int i = 0; i < NAV_PIDS; i++) if (!nav_pids[i]) { nav_pids[i] = p; return; }
}
static void Nav_play(const char* wav, int track) {
	if (access(wav, R_OK)!=0) return;
	if (track) { // el mismo clic pedido dos veces en el mismo instante (pulsacion + accion del menu) suena una sola vez
		uint32_t now = SDL_GetTicks();
		if (nav_last_click && now-nav_last_click<120) return;
		nav_last_click = now ? now : 1;
	}
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
	posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
	char* av[] = { "aplay", "-q", (char*)wav, NULL };
	pid_t pid;
	if (posix_spawnp(&pid, "aplay", &fa, NULL, av, environ)==0) Nav_keep(pid);
	posix_spawn_file_actions_destroy(&fa);
}
static int NavSound_isOn(void) { return access(NAVSND_OFF_PATH, F_OK)!=0; }
static void NavSound_set(int on) {
	if (on) unlink(NAVSND_OFF_PATH);
	else { int fd = open(NAVSND_OFF_PATH, O_WRONLY|O_CREAT, 0644); if (fd>=0) close(fd); }
}
static void Nav_click(void) { if (nav_active && !nav_mute && NavSound_isOn()) Nav_play(SFX_SCROLL, 1); }
// ---- capturas de pantalla (R1 + R2 en cualquier menu): /storage/roms/Screenshots/AAAAMMDD-HHMMSS.png ----
#define SHOT_FLAG_PATH SHARED_USERDATA_PATH "/screenshots_on"
#define SHOT_DIR SDCARD_PATH "/Screenshots"
static SDL_Surface* nav_last_screen = NULL;
static int Shot_isOn(void) { return access(SHOT_FLAG_PATH, F_OK)==0; }
static void Shot_set(int on) {
	if (on) { int fd = open(SHOT_FLAG_PATH, O_WRONLY|O_CREAT, 0644); if (fd>=0) close(fd); }
	else unlink(SHOT_FLAG_PATH);
}
extern void PLAT_requestShot(const char* path);
static int Shot_path(char* path, size_t cap) {
	mkdir(SHOT_DIR, 0755);
	time_t t = time(NULL);
	struct tm tmv;
	char name[64];
	if (!localtime_r(&t, &tmv)) return 0;
	strftime(name, sizeof(name), "%Y%m%d-%H%M%S", &tmv);
	snprintf(path, cap, SHOT_DIR "/%s.png", name);
	for (int n = 2; access(path, F_OK)==0 && n < 100; n++) snprintf(path, cap, SHOT_DIR "/%s-%d.png", name, n);
	return 1;
}
// durante el juego la imagen final vive en la GPU: la plataforma la lee en el siguiente cuadro (platform.c)
static void Shot_takeGame(void) {
	char path[256];
	if (Shot_path(path, sizeof(path))) { Nav_play(SFX_SHOT, 0); PLAT_requestShot(path); }
}
static void Shot_take(void) {
	if (!nav_last_screen) return;
	char path[256];
	if (!Shot_path(path, sizeof(path))) return;
	SDL_Surface* scr = nav_last_screen;
	SDL_Surface* keep = SDL_ConvertSurface(scr, scr->format, 0);
	SDL_Surface* white = SDL_CreateRGBSurfaceWithFormat(0, scr->w, scr->h, 32, SDL_PIXELFORMAT_ARGB8888);
	if (!keep || !white) {
		if (keep) SDL_FreeSurface(keep);
		if (white) SDL_FreeSurface(white);
		IMG_SavePNG(scr, path);
		return;
	}
	SDL_FillRect(white, NULL, SDL_MapRGBA(white->format, 255, 255, 255, 255));
	SDL_SetSurfaceBlendMode(white, SDL_BLENDMODE_BLEND);
	Nav_play(SFX_SHOT, 0);
	for (int a = 64; a <= 255; a += 64) {
		SDL_BlitSurface(keep, NULL, scr, NULL);
		SDL_SetSurfaceAlphaMod(white, (Uint8)(a > 255 ? 255 : a));
		SDL_BlitSurface(white, NULL, scr, NULL);
		(GFX_flip)(scr);
		SDL_Delay(14);
	}
	IMG_SavePNG(keep, path);
	for (int a = 255; a > 0; a -= 28) {
		SDL_BlitSurface(keep, NULL, scr, NULL);
		SDL_SetSurfaceAlphaMod(white, (Uint8)a);
		SDL_BlitSurface(white, NULL, scr, NULL);
		(GFX_flip)(scr);
		SDL_Delay(14);
	}
	SDL_BlitSurface(keep, NULL, scr, NULL);
	(GFX_flip)(scr);
	SDL_FreeSurface(keep);
	SDL_FreeSurface(white);
}
// cualquier boton nuevo (D-pad, A, B, X, Y, L, R, L2, R2, L3, R3, START, SELECT, MENU, volumen, POWER) suena en el momento de la pulsacion,
// haga algo o no el menu y se quede o no en la pantalla. Mantener presionado suena una sola vez. Excepcion: R1+R2 (captura) tiene su propio sonido.
static void Nav_padPoll(void) {
	PLAT_pollInput();
	nav_pending = 0;
	int shot_chord = PAD_isPressed(BTN_R1) && PAD_isPressed(BTN_R2);
	if (shot_chord && (PAD_justPressed(BTN_R1) || PAD_justPressed(BTN_R2)) && Shot_isOn()) {
		if (nav_active) Shot_take();
		else Shot_takeGame();
	}
	if (nav_mute || shot_chord) return;
	if (!nav_active) { // jugando: solo los botones que llaman al menu o ajustan el sistema (los de juego no suenan)
		if (PAD_justPressed(BTN_PLUS|BTN_MINUS|BTN_POWER|BTN_L3|BTN_R3|BTN_MENU) && NavSound_isOn()) Nav_play(SFX_SCROLL, 1);
		return;
	}
	if (nav_mask && !PAD_justPressed(nav_mask)) return; // Pantalla de bloqueo: solo suenan los botones que hacen algo
	if (PAD_anyJustPressed() && NavSound_isOn()) Nav_play(SFX_SCROLL, 1);
}
static void Nav_flip(SDL_Surface* screen) {
	(GFX_flip)(screen);
	nav_last_screen = screen;
}
#define GFX_flip(s) Nav_flip(s)
#undef PAD_poll
#define PAD_poll Nav_padPoll
#endif
