#ifndef RA_H
#define RA_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include "libretro.h"

typedef struct RA_Core {
	void* (*get_memory_data)(unsigned id);
	size_t (*get_memory_size)(unsigned id);
	void (*notice)(const char* text);
	void (*toast)(const char* title, const char* suffix, const char* badge_path, int kind);
} RA_Core;

typedef struct RA_Ach {
	uint32_t id;
	char title[128];
	char desc[256];
	unsigned points;
	int unlocked;
	time_t when;
	int order;
	char badge[200];
} RA_Ach;

// tipos de aviso para RA_Core.toast (el cuarto argumento)
enum {
	RA_TOAST_GAME = 0,          // juego recien abierto (sin sonido)
	RA_TOAST_ACH = 1,           // logro desbloqueado (sonido de logro)
	RA_TOAST_COMPLETE = 2,      // todos los logros en softcore (medalla a la izquierda + sonido propio)
	RA_TOAST_MASTERED = 3,      // todos los logros en hardcore (corona a la izquierda + sonido propio)
	RA_TOAST_GAME_COMPLETE = 4, // juego recien abierto, ya completado: medalla al final en vez de "34/34"
	RA_TOAST_GAME_MASTERED = 5  // juego recien abierto, ya masterizado: corona al final
};

void RA_init(const RA_Core* core);
void RA_setMemoryMap(const struct retro_memory_map* mmap);
void RA_loadGame(const char* tag, const char* path, const void* data, size_t size);
void RA_frame(void);
void RA_reset(void);
void RA_changeDisc(const char* path, const void* data, size_t size);
int RA_isActive(void);
int RA_hasGame(void);
const char* RA_gameTitle(void);
int RA_getAchievements(RA_Ach* out, int max, int* unlocked_count);
void RA_quit(void);

int RA_tagSupported(const char* tag);

// lista de logros que lee MinUI (ra/lists/<hash de la ruta>.txt)
void RA_setGamePath(const char* path);   // ruta original de la rom; antes de RA_loadGame
void RA_setHeadless(void);               // modo --ra-fetch (sin core ni video)
int RA_loadState(void);                  // 0 cargando, 1 listo, 2 juego no reconocido, 3 error

#endif
