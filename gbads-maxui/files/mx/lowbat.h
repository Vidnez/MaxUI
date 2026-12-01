/* Bateria baja: del 5 % hacia abajo el LED parpadea 3 veces por segundo; al 2 % se hace lo mismo que al mantener
   POWER 1 s (punto de guardado y apagado con su mensaje). Solo se activa con la consola descargandose.
   El parpadeo lo hace un proceso aparte (sh), asi no se interrumpe al lanzar/cerrar un juego, al cambiar de
   programa ni al dormir. Se detiene solo cuando la bateria sube de 5 % o se conecta el cargador.
   lb_tick(led): llamar seguido (cada cuadro). Devuelve 2 = hay que apagar, 1 = parpadeando, 0 = nada.
   (el parametro led se conserva por compatibilidad: ahora siempre se asegura el proceso del LED) */
#ifndef LOWBAT_H
#define LOWBAT_H
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <dirent.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>

#ifndef LB_SYS
#define LB_SYS "/sys"
#endif
#define LB_BLINK_PCT 5
#define LB_OFF_PCT 2
#define LB_HALF_MS 167   /* 3 destellos por segundo */

static char lb_leds[4][200];
static int lb_nleds = -1;

static unsigned lb_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (unsigned)(t.tv_sec * 1000u + t.tv_nsec / 1000000u); }
static int lb_readint(const char* p) { FILE* f = fopen(p, "r"); int v = -1; if (f) { if (fscanf(f, "%d", &v) != 1) v = -1; fclose(f); } return v; }
static int lb_discharging(void) {
	char b[32] = {0};
	FILE* f = fopen(LB_SYS "/class/power_supply/battery/status", "r");
	if (!f) return 0;
	if (!fgets(b, sizeof(b), f)) b[0] = 0;
	fclose(f);
	return strncmp(b, "Discharging", 11) == 0;
}
static void lb_addled(const char* name) {
	if (lb_nleds >= 4) return;
	snprintf(lb_leds[lb_nleds], sizeof(lb_leds[0]), "%s/class/leds/%s", LB_SYS, name);
	lb_nleds++;
}
static void lb_find(void) {
	lb_nleds = 0;
	/* se puede fijar a mano: un nombre de LED (de /sys/class/leds) por linea en <shared>/lowbat_led */
	const char* ud = getenv("SHARED_USERDATA_PATH");
	char cf[300]; snprintf(cf, sizeof(cf), "%s/lowbat_led", (ud && ud[0]) ? ud : "/storage/roms/.userdata/shared");
	FILE* f = fopen(cf, "r");
	if (f) { char n[100]; while (fgets(n, sizeof(n), f)) { n[strcspn(n, "\r\n")] = 0; if (n[0]) lb_addled(n); } fclose(f); }
	if (lb_nleds) return;
	{ /* consolas con LED "low_power" (el rojo de bateria baja): parpadea solo ese */
		char lp[260]; snprintf(lp, sizeof(lp), "%s/class/leds/low_power", LB_SYS);
		if (access(lp, F_OK) == 0) { lb_addled("low_power"); return; }
	}
	DIR* d = opendir(LB_SYS "/class/leds");
	if (!d) return;
	struct dirent* e;
	char other[4][256]; int no = 0;
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.') continue;
		const char* n = e->d_name;
		if (strstr(n, "kbd") || strstr(n, "mmc") || strstr(n, "backlight") || strstr(n, "lock") || strstr(n, "wifi") || strstr(n, "bt") || strstr(n, "input")) continue;
		if (strstr(n, "red") || strstr(n, "charge") || strstr(n, "batt") || strstr(n, "power") || strstr(n, "work") || strstr(n, "status")) lb_addled(n);
		else if (no < 4) snprintf(other[no++], 256, "%s", n);
	}
	closedir(d);
	if (!lb_nleds) for (int i = 0; i < no; i++) lb_addled(other[i]);
}

/* proceso del LED: shell independiente (setsid, doble fork, sin LD_PRELOAD). Parpadea hasta que la bateria suba de 5 %
   o se conecte el cargador, y entonces restaura el LED. $1 = raiz de /sys, el resto = carpetas de LED */
static const char* lb_script =
"PIDF=/tmp/lowbat.pid\n"
"if [ -f $PIDF ]; then read O < $PIDF; [ -n \"$O\" ] && [ \"$O\" != \"$$\" ] && [ -d /proc/$O ] && exit 0; fi\n"
"echo $$ > $PIDF\n"
"R=$1; shift\n"
"if sleep 0.01 2>/dev/null; then NAP='sleep 0.167'; elif command -v usleep >/dev/null 2>&1; then NAP='usleep 167000'; else NAP='sleep 1'; fi\n"
"i=0; for d in \"$@\"; do\n"
"  read M < $d/max_brightness 2>/dev/null; eval \"MAX$i=\\${M:-1}\"\n"
"  read B < $d/brightness 2>/dev/null; eval \"ORIG$i=\\${B:-0}\"\n"
"  eval \"TR$i=\\$(sed -n 's/.*\\[\\(.*\\)\\].*/\\1/p' $d/trigger 2>/dev/null)\"\n"
"  echo none > $d/trigger 2>/dev/null\n"
"  i=$((i+1))\n"
"done\n"
"S=0; N=0\n"
"while :; do\n"
"  if [ $((N % 12)) -eq 0 ]; then\n"
"    read ST < $R/class/power_supply/battery/status 2>/dev/null\n"
"    read CAP < $R/class/power_supply/battery/capacity 2>/dev/null\n"
"    case \"$ST\" in Discharging*) ;; *) break;; esac\n"
"    [ \"${CAP:-100}\" -le 5 ] || break\n"
"  fi\n"
"  i=0; for d in \"$@\"; do\n"
"    if [ $S -eq 0 ]; then eval \"V=\\$MAX$i\"; else V=0; fi\n"
"    echo $V > $d/brightness 2>/dev/null; i=$((i+1))\n"
"  done\n"
"  S=$((1-S)); N=$((N+1)); $NAP\n"
"done\n"
"i=0; for d in \"$@\"; do\n"
"  eval \"T=\\$TR$i\"; eval \"V=\\$ORIG$i\"\n"
"  [ -n \"$T\" ] && echo \"$T\" > $d/trigger 2>/dev/null\n"
"  echo $V > $d/brightness 2>/dev/null; i=$((i+1))\n"
"done\n"
"rm -f $PIDF\n";

static int lb_running(void) {
	int pid = 0;
	FILE* f = fopen("/tmp/lowbat.pid", "r");
	if (f) { if (fscanf(f, "%d", &pid) != 1) pid = 0; fclose(f); }
	return pid > 1 && kill(pid, 0) == 0;
}
static void lb_spawn(void) {
	if (lb_nleds < 0) lb_find();
	if (lb_nleds <= 0) return;
	char* argv[10]; int n = 0;
	argv[n++] = (char*)"sh"; argv[n++] = (char*)"-c"; argv[n++] = (char*)lb_script; argv[n++] = (char*)"lowbat";
	argv[n++] = (char*)LB_SYS;
	for (int i = 0; i < lb_nleds && n < 9; i++) argv[n++] = lb_leds[i];
	argv[n] = NULL;
	static char* envp[] = { (char*)"PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin", NULL }; /* sin LD_PRELOAD */
	pid_t p = fork();
	if (p == 0) {
		if (fork() == 0) {
			setsid();
			int fd = open("/dev/null", O_RDWR);
			if (fd >= 0) { dup2(fd, 0); dup2(fd, 1); dup2(fd, 2); }
			execve("/bin/sh", argv, envp);
			_exit(1);
		}
		_exit(0);
	} else if (p > 0) waitpid(p, NULL, 0);
}
static void lb_ensure(void) {
	static unsigned last = 0;
	unsigned now = lb_ms();
	if (last && now - last < 2500) return;   /* da tiempo a que el proceso escriba su pid */
	last = now ? now : 1;
	if (!lb_running()) lb_spawn();
}
static int lb_tick(int led) {
	static unsigned last = 0;
	static int cap = -1, dis = 0, low_reads = 0;
	(void)led;
	unsigned now = lb_ms();
	if (!last || now - last >= 2000) {
		last = now ? now : 1;
		cap = lb_readint(LB_SYS "/class/power_supply/battery/capacity");
		dis = lb_discharging();
		if (cap >= 0 && dis && cap <= LB_OFF_PCT) low_reads++; else low_reads = 0;
	}
	int blink = cap >= 0 && dis && cap <= LB_BLINK_PCT;
	if (blink) lb_ensure();
	if (low_reads >= 2) return 2;   /* dos lecturas seguidas (4 s): descarta una lectura falsa */
	return blink ? 1 : 0;
}
#endif
