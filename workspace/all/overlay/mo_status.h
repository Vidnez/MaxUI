/* mo_status.h: which status icon goes to the right of the clock in the overlays: 0 = update available (download icon),
   1 = SSH / File Transfer, 5 = music playing, -1 = none. Priority: update > File Transfer / SSH > music. */
#ifndef MO_STATUS_H
#define MO_STATUS_H
#include <stdio.h>
#include <unistd.h>
#include <signal.h>
#include <SDL2/SDL.h>
static int Mo_statusIdx(void) {
    static int idx = -1;
    static uint32_t chk = 0;
    uint32_t now = SDL_GetTicks();
    if (chk && now - chk < 1000) return idx;
    chk = now;
    int r = -1;
    const char *pf[2] = { "/tmp/filesrv.pid", "/storage/.ssh-rgb30/sshd.pid" };
    for (int i = 0; i < 2; i++) {
        FILE *f = fopen(pf[i], "r");
        int p = 0;
        if (f) { if (fscanf(f, "%d", &p) != 1) p = 0; fclose(f); }
        if (p > 1 && kill(p, 0) == 0) r = 1;
    }
    if (r < 0 && access("/tmp/musicd.playing", F_OK) == 0) r = 5;
    if (access("/tmp/maxui_update_available", F_OK) == 0) r = 0;
    idx = r;
    return r;
}
#endif
