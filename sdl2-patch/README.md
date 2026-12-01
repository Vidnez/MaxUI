# SDL 2.30.2 patch for NDS.pak

`SDL_render.c` replaces `src/render/SDL_render.c` of SDL 2.30.2
(https://github.com/libsdl-org/SDL, tag `release-2.30.2`).

It adds the NDS screen layouts used by DraStic on the RGB30 and loads the
bezel images with FreeImage. The file is a modified version of SDL's own
and is not the original SDL file.

Build: the SDL 2.30.2 source tree with this file in place, built for
aarch64 Linux. The exact build options were not recorded.

SDL is under the zlib license.
