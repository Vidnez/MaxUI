# Third-party software and credits

MaxUI is a custom fork of [MinUI](https://github.com/shauninman/MinUI) by Shaun Inman, built for the Anbernic RGB30 (720x720) on a MOSS-based firmware (a fork of JELOS/ROCKNIX-style Linux images). This file lists everything in this repository and in its releases that is not original MaxUI work, where it comes from, under which license, and where its source is.

If you are the author of anything listed here and want it credited differently or removed, open an issue and it will be handled promptly.

## 1. Base system

| Component | Origin | License / status |
|---|---|---|
| MinUI (base code, modified in this repository) | https://github.com/shauninman/MinUI, tag `v20251127-1` | The MinUI repository contains no license file. MaxUI is a derivative made with credit to its author. |
| MOSS firmware image | https://github.com/Vidnez/Moss-MaxUI-RGB30 (fork of MOSS, changes published there) | The firmware's own licenses (GPL and others) apply. The image is not modified beyond what is published in that fork. |

## 2. Emulator cores

| Core | Origin | License |
|---|---|---|
| Cores from the MinUI release `20251127-1` (base and extras): `fake08`, `fceumm`, `gambatte`, `genesis_plus_gx`, `gpsp`, `mednafen_ngp`, `mednafen_pce_fast`, `mednafen_supafaust`, `mednafen_supergrafx`, `mednafen_vb`, `mednafen_wswan`, `mgba`, `pcsx_rearmed`, `picodrive`, `pokemini`, `potator`, `race`, `snes9x`, `snes9x2005_plus` | https://github.com/shauninman/MinUI/releases/tag/v20251127-1. They are built from the libretro projects; the repository and commit of each one are pinned in the `workspace/*/cores/makefile` of MinUI. | Each core keeps its own upstream license, which differs from core to core: several are GPL, and some (for example `genesis_plus_gx`, `snes9x`, `snes9x2005_plus`) have non-commercial terms. See each project's license file at https://github.com/libretro. |
| `handy`, `prosystem`, `stella2014` | Precompiled libretro cores from the RetroArch buildbot, unmodified | Each under its upstream license; see each project's license file at https://github.com/libretro (`libretro-handy`, `libretro-prosystem`, `stella2014-libretro`). |
| `fbneo` | Built from https://github.com/libretro/FBNeo, commit `1a9f82149af7cb79608f95e69f5413a2004163cc`, with the patch `workspace/rgb30/cores/patches/fbneo.patch` (aarch64 flags for the RGB30 and software screen rotation) | The FBNeo license, which is a non-commercial license: see `src/license.txt` in the upstream repository. |
| Cheat files (`Cheats.zip`) | Downloaded from https://buildbot.libretro.com/assets/frontend/ | Per upstream (libretro). |

## 3. Libraries and tools in the release

| Component | Version | License | Source |
|---|---|---|---|
| ffmpeg / ffprobe | n8.1, BtbN `linuxarm64` LGPL build, unmodified (downloaded on 17 October 2026) | LGPL-3.0 (the build has no GPL components; the `LICENSE.txt` of the build is included with the binaries) | https://github.com/FFmpeg/FFmpeg (tag `n8.1`) and build scripts https://github.com/BtbN/FFmpeg-Builds |
| libchdr | commit `47d7941` (v0.3.0-118) | BSD-3-Clause (code from MAME's CHD format, Copyright Aaron Giles; see `LICENSE.txt` in `workspace/all/minarch/libchdr/`). Its bundled dependencies in `deps/` keep their own licenses. | https://github.com/rtissera/libchdr |
| rcheevos | v11.6.0 | MIT | https://github.com/RetroAchievements/rcheevos |
| libretro-common | cloned by the build | MIT | https://github.com/libretro/libretro-common |
| DejaVu Sans Mono (`mono.ttf`) | see `LICENSE.DejaVu` in the repository | DejaVu / Bitstream Vera license | https://dejavu-fonts.github.io |
| BPreplay font | as shipped with MinUI | see MinUI | https://github.com/shauninman/MinUI |

## 4. NDS.pak

| Component | Notes |
|---|---|
| `drastic2` (DraStic DS emulator) | Proprietary software by its author, included unmodified and not covered by this repository's license. Its own license file stays inside `NDS.pak`. It is distributed as other community NDS paks do; if the author asks for its removal, it will be removed. |
| `libSDL2-2.0.so.0.3000.2` | SDL 2.30.2 (zlib license), built from https://github.com/libsdl-org/SDL tag `release-2.30.2` with `src/render/SDL_render.c` replaced by the version in `sdl2-patch/SDL_render.c` (NDS screen layouts and FreeImage bezels). The modified file and a short build note are in `sdl2-patch/`. |
| `overlay_nds.so` | MaxUI original work. |
| `libs/` | Unmodified shared libraries taken from Ubuntu (20.04 era) arm64 packages. Source for each package: `https://launchpad.net/ubuntu/focal/+source/<package>`. Versions below are those the libraries report themselves, or the Ubuntu 20.04 package where they do not. |

Libraries in `NDS.pak/libs/`:

| File | Library | Ubuntu source package | License |
|---|---|---|---|
| `libjbig.so.0` | JBIG-KIT 2.1 | `jbigkit` | **GPL-2.0-or-later** |
| `libjpeg.so.8` | libjpeg-turbo 2.0.3 | `libjpeg-turbo` | BSD-3-Clause / IJG / zlib |
| `libpng16.so.16` | libpng 1.6.37 | `libpng1.6` | libpng license |
| `libtiff.so.5` | LibTIFF (reports 4.0.10; Ubuntu 20.04 packages 4.1.0+git191117) | `tiff` | libtiff (BSD-like) |
| `libraw.so.19` | LibRaw 0.19.5 | `libraw` | LGPL-2.1 or CDDL-1.0 |
| `libfreeimage.so.3` | FreeImage 3.18.0 | `freeimage` | GPL-2.0, GPL-3.0 or FIPL, at the user's choice |
| `libwebp.so.6`, `libwebpmux.so.3` | libwebp 0.6.1 | `libwebp` | BSD-3-Clause |
| `liblcms2.so.2` | Little CMS 2.9 | `lcms2` | MIT |
| `liblzma.so.5` | liblzma (xz) 5.2.4 | `xz-utils` | public domain / 0BSD |
| `libopenjp2.so.7` | OpenJPEG 2.3.1 | `openjpeg2` | BSD-2-Clause |
| `libHalf.so.23`, `libIex-2_2.so.23`, `libIlmImf-2_2.so.23`, `libIlmThread-2_2.so.23` | OpenEXR 2.2.x | `openexr` | BSD-3-Clause |
| `libjpegxr.so.0`, `libjxrglue.so.0` | jxrlib 1.1 | `jxrlib` | BSD-2-Clause |

The OpenEXR libraries (soname `-2_2.so.23`) are from the 2.2 series, packaged by Ubuntu as `libopenexr23`; the source package is `openexr`.

## 5. GBADS.pak (GBA dual screen)

Based on https://github.com/kyannon/gba-ds (GPL-3.0). The MaxUI changes (`gbads-maxui/`) are derivative works and are also under GPL-3.0. The corresponding source of the binaries in the release is in `gbads-maxui/` and in the upstream repository.

Third-party files inside `gbads-maxui/`: `pak/gamecontrollerdb.txt` is the SDL game controller database (SDL_GameControllerDB, zlib license, https://github.com/mdqinc/SDL_GameControllerDB), and `files/maxra/libretro.h` is the libretro API header (MIT, https://github.com/libretro/libretro-common).

## 6. P8-NATIVE.pak (Pico-8)

| Component | License |
|---|---|
| Save states: `workspace/all/overlay/state.c`, `state.h` | Derived from https://github.com/josegonzalez/minui-pico-8-pak (MIT, Copyright (c) 2025 Jose Diaz-Gonzalez), modified. License text in `licenses/josegonzalez-minui-pico-8-pak-MIT.txt`. |
| `dlmalloc.c` (Doug Lea's malloc), included by `state.c` | MIT-style license, Copyright 2023 Doug Lea, as stated in the file header. |
| `lz4.c` (LZ4), included by `state.c` | BSD-2-Clause, Copyright Yann Collet, as stated in the file. https://github.com/lz4/lz4 |
| `overlay.c` and the rest of the pak scripts | MaxUI original work. |
| `pico8_64` | Proprietary, by Lexaloffle. **Not included** in this repository or in any release; users must supply their own copy. |

The pak downloads title lists from third-party sites at run time. Nothing from them is distributed here.

## 7. Source for copyleft components

For the components under the GPL or LGPL listed above (JBIG-KIT, FreeImage when used under the GPL, LibRaw, GBADS, ffmpeg, the GPL libretro cores), the corresponding source of the exact versions shipped is available at the links in this file. If a link stops working or you cannot find the source for something in a release, open an issue and it will be provided.

## 8. MaxUI original files

Everything else in this repository is original MaxUI work, released under the MIT License (see `LICENSE`). That license covers only the original MaxUI files; it does not extend to the third-party material listed above, which keeps its own license.
