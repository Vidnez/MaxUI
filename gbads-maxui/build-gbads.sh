#!/bin/bash
# build-gbads.sh — builds GBADS.pak (GBA DS for MaxUI, RGB30) from kyannon/gba-ds plus our patches.
#
#   ./build-gbads.sh            clone/refresh gba-ds, apply the patches, build, package
#   ./build-gbads.sh --prepare  only clone/refresh and patch (no build)
#   GBADS_REF=v1.6.2 ./build-gbads.sh     build another release (a tag or commit); GBADS_REF=latest takes the newest tag
#   ./build-gbads.sh --clean    reset gba-ds to the pinned version (drops the patches), keeps deps/
#                               (to also drop the Docker deps: docker volume rm gbads-deps)
#
# The gba-ds clone goes next to MinUI:  <workspace>/MinUI  and  <workspace>/gba-ds
# (<workspace> is the folder that contains the MaxUI repository folder (named MinUI) this script lives in, or $WORKSPACE).
# The cross-build needs the x86_64 Linux toolchain of upstream's own script: on Linux x86_64 it runs
# natively (needs git, cmake, make, zip, python3); anywhere else (macOS...) it runs inside Docker
# (linux/amd64), which must be installed and running; there deps/ (toolchain, mGBA, SDL2) lives in the Docker volume
# "gbads-deps", because the toolchain has file names that differ only in case, which macOS's file system cannot hold. The first build compiles mGBA and SDL2 for aarch64 (slow).
#
# Result: <workspace>/gba-ds/build/maxui/GBADS.pak  and  GBADS.pak.zip next to it.
set -euo pipefail

# ---- what we build on (pinned) ----
GBADS_REPO="${GBADS_REPO:-https://github.com/kyannon/gba-ds}"
GBADS_PINNED="v1.6.3"   # the release our patches were last checked on; GBADS_REF=<tag|commit|latest> builds another one
RCHEEVOS_REPO="https://github.com/RetroAchievements/rcheevos"
RCHEEVOS_TAG="v11.6.0"                                     # the version MaxUI's own RA module is written for
DOCKER_IMAGE="gbads-build:ubuntu22"

GBADS_REF="${GBADS_REF:-$GBADS_PINNED}"

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MODE="${1:-build}"

# ---- the workspace: the parent of the folder named MinUI that holds this script ----
find_workspace() {
	if [ -n "${WORKSPACE:-}" ]; then echo "$WORKSPACE"; return; fi
	local d="$HERE"
	while [ "$d" != "/" ]; do
		[ "$(basename "$d")" = "MinUI" ] && { dirname "$d"; return; }
		d="$(dirname "$d")"
	done
	return 1
}

# =====================================================================================================
# stage 2: runs where the toolchain works (natively on Linux x86_64, or inside the container)
# =====================================================================================================
if [ "$MODE" = "--inside" ]; then
	SRC="$GBADS_SRC"
	cd "$SRC"
	ROOT="$PWD"; DEPS="$ROOT/deps"; mkdir -p "$DEPS"
	. scripts/mgba-options.sh      # MGBA_OPTS, MGBA_COMMIT, SDL_BRANCH

	# toolchain (as upstream's scripts/build-rocknix.sh)
	TC="$DEPS/aarch64-linux-gnu"
	if [ ! -x "$TC/bin/aarch64-linux-gnu-gcc" ]; then
		git clone --depth 1 https://github.com/radcolor/aarch64-linux-gnu "$TC"
		for f in "$TC"/aarch64-linux-gnu/lib/*.so; do
			grep -q /home/runner "$f" 2>/dev/null &&
				sed -i "s|/home/runner/work/build-tools-gcc/build-tools-gcc/aarch64-linux-gnu/aarch64-linux-gnu/lib/|$TC/aarch64-linux-gnu/lib/|g" "$f"
		done
		L=$(echo "$TC"/lib/gcc/aarch64-linux-gnu/*/include-fixed/limits.h)
		if ! grep -qE "gbadual|gba-ds" "$L"; then
			{ printf '/* gba-ds: chain to glibc limits.h */\n#ifndef _GCC_LIMITS_H_\n#define _GCC_LIMITS_H_\n#include_next <limits.h>\n#endif\n'; cat "$L"; } > "$L.tmp" && mv "$L.tmp" "$L"
		fi
	fi
	export AARCH64_TOOLCHAIN_BIN="$TC/bin"   # cmake/aarch64.cmake reads it
	CROSS="$TC/bin/aarch64-linux-gnu-"

	# libmgba for aarch64 (static)
	if [ ! -d "$DEPS/mgba" ]; then
		git clone https://github.com/mgba-emu/mgba.git "$DEPS/mgba"
		git -C "$DEPS/mgba" checkout "$MGBA_COMMIT"
	fi
	# an older clone (from another release): the commit this release asks for
	if [ "$(git -C "$DEPS/mgba" rev-parse --short=7 HEAD 2>/dev/null)" != "${MGBA_COMMIT:0:7}" ]; then
		git -C "$DEPS/mgba" fetch -q origin || true
		git -C "$DEPS/mgba" checkout -q "$MGBA_COMMIT"
	fi
	if grep -q "^LIBMGBA_ONLY:UNINITIALIZED=ON" "$DEPS/mgba/build-aarch64/CMakeCache.txt" 2>/dev/null; then rm -rf "$DEPS/mgba/build-aarch64"; fi
	cmake -S "$DEPS/mgba" -B "$DEPS/mgba/build-aarch64" -DCMAKE_TOOLCHAIN_FILE="$ROOT/cmake/aarch64.cmake" "${MGBA_OPTS[@]}"
	make -C "$DEPS/mgba/build-aarch64" -j"$(nproc)" mgba zlibstatic

	# SDL2, only to link against (the device's own libSDL2 is used at run time)
	if [ ! -d "$DEPS/SDL2" ]; then git clone --depth 1 -b "$SDL_BRANCH" https://github.com/libsdl-org/SDL.git "$DEPS/SDL2"; fi
	cmake -S "$DEPS/SDL2" -B "$DEPS/SDL2/build-aarch64" -DCMAKE_TOOLCHAIN_FILE="$ROOT/cmake/aarch64.cmake" \
		-DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$DEPS/sdl-aarch64" -DSDL_STATIC=OFF -DSDL_TEST=OFF
	make -C "$DEPS/SDL2/build-aarch64" -j"$(nproc)" install

	# the rcheevos objects carry the RC_* defines: always rebuilt from scratch when they change
	make CROSS="$CROSS" MGBA_SRC="$DEPS/mgba" MGBA_BUILD="$DEPS/mgba/build-aarch64" SDL_PREFIX="$DEPS/sdl-aarch64" \
		OUT=build/aarch64 OPTFLAGS="-O2 -mcpu=cortex-a55" -j"$(nproc)"

	# the pak
	OUTD="$ROOT/build/maxui"
	PAK="$OUTD/GBADS.pak"
	rm -rf "$OUTD"; mkdir -p "$PAK/licenses"
	"${CROSS}strip" -o "$PAK/gba-ds" build/aarch64/gba-ds
	cp "$GBADS_PAK_FILES"/launch.sh "$GBADS_PAK_FILES"/gba-ds.cfg "$GBADS_PAK_FILES"/gamecontrollerdb.txt "$PAK/"
	chmod +x "$PAK/launch.sh" "$PAK/gba-ds"
	cp LICENSE "$PAK/licenses/GBA-DS-LICENSE.txt"
	cp "$DEPS/mgba/LICENSE" "$PAK/licenses/mGBA-LICENSE.txt"
	cp assets/fonts/Jost-OFL.txt "$PAK/licenses/Jost-OFL.txt"
	cp third_party/rcheevos11/LICENSE "$PAK/licenses/rcheevos-LICENSE.txt"
	printf "GBA DS %s (MaxUI build) is free software under the GNU General Public License, version 3 only (GBA-DS-LICENSE.txt).\nIt statically links libmgba (c) Jeffrey Pfau, MPL-2.0.\nmGBA source: https://github.com/mgba-emu/mgba (commit %s)\nIts text is set in Jost (c) The Jost Project Authors, SIL Open Font License 1.1 (Jost-OFL.txt).\nRetroAchievements support: rcheevos %s (c) RetroAchievements, MIT (rcheevos-LICENSE.txt).\nGBA DS source: https://github.com/kyannon/gba-ds (commit %s) plus the MaxUI patches.\n" \
		"$(cat VERSION)" "$MGBA_COMMIT" "$RCHEEVOS_TAG" "$GBADS_COMMIT" > "$PAK/licenses/README.txt"
	(cd "$OUTD" && rm -f GBADS.pak.zip && zip -qr GBADS.pak.zip GBADS.pak)
	echo "built: $PAK"
	exit 0
fi

# =====================================================================================================
# stage 1: on the host — clone next to MinUI, apply the patches, bring in our files
# =====================================================================================================
WS="$(find_workspace)" || { echo "Put this folder inside the MaxUI repository folder (it must be named MinUI), or set WORKSPACE=/path/that/contains/it." >&2; exit 1; }
SRC="$WS/gba-ds"
echo "workspace: $WS"
echo "gba-ds:    $SRC"

if [ ! -d "$SRC/.git" ]; then
	git clone "$GBADS_REPO" "$SRC"
fi
git -C "$SRC" fetch --quiet --tags origin 2>/dev/null || echo "(could not reach the remote; using what is already cloned)"
REF="$GBADS_REF"
if [ "$REF" = "latest" ]; then REF="$(git -C "$SRC" tag -l 'v[0-9]*' --sort=-v:refname | head -1)"; fi
GBADS_COMMIT="$(git -C "$SRC" rev-parse --verify --quiet "$REF^{commit}")" || { echo "unknown version: $REF" >&2; exit 1; }
echo "version:   $REF ($GBADS_COMMIT)"
# back to that version, our patches and files removed (deps/ and build/ are ignored by git and stay)
git -C "$SRC" reset --hard --quiet "$GBADS_COMMIT"
git -C "$SRC" clean -fdq -e deps -e build

if [ "$MODE" = "--clean" ]; then echo "gba-ds is at $GBADS_COMMIT, unpatched."; exit 0; fi

# the patches, in order (each is separate). On another release than the pinned one a patch may need a merge: it is
# applied with --3way, and if lines really collide the conflict markers are left in the file and the script stops.
for p in "$HERE"/patches/*.patch; do
	echo "patch: $(basename "$p")"
	if git -C "$SRC" apply --check "$p" 2>/dev/null; then
		git -C "$SRC" apply "$p"
	elif git -C "$SRC" apply --3way "$p" 2>/dev/null; then
		echo "  (merged with changes of $REF)"
	else
		echo >&2
		echo "$(basename "$p") collides with $REF and needs a manual merge (conflict markers are in $SRC)." >&2
		echo "Resolve the conflict, or build the pinned version instead: GBADS_REF=$GBADS_PINNED" >&2
		git -C "$SRC" diff --name-only --diff-filter=U >&2 || true
		exit 1
	fi
done

# our own files
mkdir -p "$SRC/src/maxra"
cp "$HERE"/files/maxra/* "$SRC/src/maxra/"
cp "$HERE"/files/mx/mxmenu.h "$SRC/src/mxmenu.h"
cp "$HERE"/files/mx/transition.h "$SRC/src/transition.h"
cp "$HERE"/files/mx/battery_ring.h "$SRC/src/battery_ring.h"
cp "$HERE"/files/mx/lowbat.h "$SRC/src/lowbat.h"
cp "$HERE"/files/mx/gbads_stubs.h "$SRC/src/gbads_stubs.h"
(cd "$HERE/files/mx" && cat base.inc font.inc mini_a.inc tail.inc guide.inc ra.inc) > "$SRC/src/mxmenu.c"

# rcheevos (pinned), only include/ src/ LICENSE
RC="$SRC/third_party/rcheevos11"
if [ ! -d "$RC/src" ]; then
	TMP="$(mktemp -d)"
	git clone --quiet --depth 1 -b "$RCHEEVOS_TAG" "$RCHEEVOS_REPO" "$TMP/rc"
	mkdir -p "$RC"
	cp -R "$TMP/rc/include" "$TMP/rc/src" "$TMP/rc/LICENSE" "$RC/"
	rm -rf "$TMP"
fi

[ "$MODE" = "--prepare" ] && { echo "prepared; build with ./build-gbads.sh"; exit 0; }

# ---- build: natively on Linux x86_64, else in Docker (linux/amd64) ----
if [ "$(uname -s)" = "Linux" ] && [ "$(uname -m)" = "x86_64" ]; then
	GBADS_SRC="$SRC" GBADS_PAK_FILES="$HERE/pak" GBADS_COMMIT="$GBADS_COMMIT" RCHEEVOS_TAG="$RCHEEVOS_TAG" bash "$0" --inside
else
	command -v docker >/dev/null || { echo "Docker is needed to build on this machine (or use a Linux x86_64 host)." >&2; exit 1; }
	if ! docker image inspect "$DOCKER_IMAGE" >/dev/null 2>&1; then
		docker build --platform linux/amd64 -t "$DOCKER_IMAGE" - <<'DOCKERFILE'
FROM ubuntu:22.04
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends build-essential git cmake zip python3 pkg-config ca-certificates libpng-dev xz-utils && rm -rf /var/lib/apt/lists/*
DOCKERFILE
	fi
	docker run --rm --platform linux/amd64 \
		-v "$SRC":/work -v gbads-deps:/work/deps -v "$HERE":/pkg:ro \
		-e GBADS_SRC=/work -e GBADS_PAK_FILES=/pkg/pak -e GBADS_COMMIT="$GBADS_COMMIT" -e RCHEEVOS_TAG="$RCHEEVOS_TAG" \
		"$DOCKER_IMAGE" bash /pkg/build-gbads.sh --inside
fi
echo
echo "GBADS.pak:   $SRC/build/maxui/GBADS.pak"
echo "zip:         $SRC/build/maxui/GBADS.pak.zip"
