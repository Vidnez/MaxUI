# GBADS for MaxUI

Builds `GBADS.pak` (kyannon/gba-ds v1.6.3 + MaxUI changes) for the RGB30.

    <workspace>/
      MinUI/                 <- the MaxUI repository (this folder is MinUI/gbads-maxui/; the repository folder must be named MinUI)
      gba-ds/                <- cloned by the script, next to MinUI (rebuilt from scratch on every run: do not edit it)

    ./build-gbads.sh            # clone/refresh gba-ds at the pinned version, apply patches, build, package
    ./build-gbads.sh --prepare  # only clone and patch
    ./build-gbads.sh --clean    # gba-ds back to the pinned version, unpatched

Result: `gba-ds/build/maxui/GBADS.pak` (+ `GBADS.pak.zip`). Copy `GBADS.pak` to `Emus/rgb30/`.
On macOS it builds inside Docker (linux/amd64), keeping the toolchain and libraries in the Docker volume `gbads-deps`; on Linux x86_64 natively. The first time it also builds mGBA and SDL2 for aarch64.
Use a different workspace with `WORKSPACE=/path ./build-gbads.sh`.

## What is here

- `patches/0001-maxui-on-v1.6.3.patch`: all the MaxUI changes to gba-ds, applied with `git apply` on the clean v1.6.3 tree (one patch, made by merging
  the earlier per-area patches, v1.5 to v1.6.3). By area:
  - emu.c/h, config.c: memory regions and ROM reading for RetroAchievements; the Emulator list's options (BIOS file, idle loop, low-pass...)
    on top of v1.6.3's own BIOS and sun-sensor support (Solar Sensor Level sets the game's sun level)
  - ui.c/h: stack layout flip, small-screen rectangle, transitions
  - game.c, main.c, cheats.c: MaxUI menu, layouts, hints, power, Mini Player, cheats (minarch format; the list's footer shows the
    cheat's full name), Guide (reads Guides/GBA for the GBADS list), RetroAchievements glue, `--ra-fetch`, sound queue control
    (fills the queue to audio_latency, stretches the sound by up to 0.6 %), Frame Buffer from gba-ds.cfg
  - Frontend: Contextual Toggle, Auto-Rotate Pages and L2 Button (Layout / Toggle View: the L2 hint reads View); state pictures are taken without the Shader's pattern and LCD Ghosting; the Options list shows the GBA DS version under Frontend
  - Makefile: RetroAchievements through MaxUI's module (rcheevos v11.6.0), MaxUI's menu in the build
  - Frontend > Shader, Color Correction, LCD Ghosting; `--sync-stubs` and `.gds` stubs (see below)
- `files/maxra/`: MaxUI's RA module (`ra.c` as `maxra.c`) and its shims, `cheatfiles.h` (shared with minarch / the Game Switcher)
- `files/mx/`: sources of the MaxUI menu; the script concatenates the `.inc` files into `src/mxmenu.c`
- `pak/`: `launch.sh`, `gba-ds.cfg`, `gamecontrollerdb.txt`
- rcheevos v11.6.0 is fetched by tag at build time.

The Game Switcher support is in the MaxUI frontend (`workspace/all/minui/minui.c`).

## Updating to a new gba-ds release

    cd MinUI/gbads-maxui
    GBADS_REF=latest ./build-gbads.sh     # newest tag of kyannon/gba-ds
    GBADS_REF=v1.5 ./build-gbads.sh       # or a specific tag / commit (the patch is for v1.6.3: older ones may not apply)

Without `GBADS_REF` it builds the version our patches were last checked on (`GBADS_PINNED` in the script).
Patches are applied with a 3-way merge; if a release changes the same lines we changed, the script stops and says which patch.

## Game Boy Advance DS without a ROM folder of its own

`GBA DS` lists the games of your `Game Boy Advance (GBA)` folder that it supports (the ones with a second-screen profile).
There is no ROM folder to fill: when MaxUI opens its Home the first time, and every time you open "Game Boy Advance DS",
`gba-ds --sync-stubs` writes a tiny `<game>.gds` per supported game into `Roms/Game Boy Advance DS (GBADS)/` (it contains the
path of the real ROM; the SD card is FAT, so there are no symlinks) and removes those of games that are gone. Saves and save
states stay apart: `Saves/GBADS` and `.userdata/<platform>/GBADS` for GBA DS, the GBA emulator's own for GBA.
The hook for this is in `workspace/all/minui/minui.c`.
