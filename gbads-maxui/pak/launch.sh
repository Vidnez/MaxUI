#!/bin/sh
# GBA DS (MaxUI test build): GBA games with the game's own map under the game, on the RGB30's 720x720 screen.
DIR="$(cd "$(dirname "$0")" && pwd)"
ROM="$1"
export HOME="$DIR"
cd "$DIR"

if [ "$PLATFORM" != "rgb30" ]; then
	echo "not an RGB30" > "$DIR/gba-ds.log"
	exit 1
fi

STATES="$SHARED_USERDATA_PATH/GBADS"
mkdir -p "$STATES" "$SAVES_PATH/GBADS" "$SDCARD_PATH/Screenshots" 2>/dev/null

# the RGB30's buttons: the mapping the Pico-8 pak already uses, else the one shipped here
P8="$DIR/../P8-NATIVE.pak/sdl_controllers.txt"
if [ -f "$P8" ]; then
	export SDL_GAMECONTROLLERCONFIG_FILE="$P8"
else
	export SDL_GAMECONTROLLERCONFIG_FILE="$DIR/gamecontrollerdb.txt"
fi

# libSDL2 of the pak, if one is put in libs/ (the system's is used otherwise)
[ -d "$DIR/libs" ] && export LD_LIBRARY_PATH="$DIR/libs:$LD_LIBRARY_PATH"

# the real GBA BIOS, if the Emulator option "Use BIOS File If Found" is on
export GBADS_BIOS="$SDCARD_PATH/Bios/GBA/gba_bios.bin"

rm -f /tmp/gbads_poweroff
chmod +x "$DIR/gba-ds" 2>/dev/null
{
	echo "GBA DS on MaxUI, $(date 2>/dev/null)"
	echo "rom: $ROM"
	echo "glibc: $(ldd --version 2>&1 | head -n 1)"
	echo "controllers: $SDL_GAMECONTROLLERCONFIG_FILE"
} > "$DIR/gba-ds.log"

# the CPU: ondemand (schedutil if it is missing), up to 1800000 kHz while the game runs; the way it was, afterwards
CPU=/sys/devices/system/cpu/cpu0/cpufreq
OLD_GOV="$(cat $CPU/scaling_governor 2>/dev/null)"
OLD_MAX="$(cat $CPU/scaling_max_freq 2>/dev/null)"
OLD_MIN="$(cat $CPU/scaling_min_freq 2>/dev/null)"
if grep -q ondemand $CPU/scaling_available_governors 2>/dev/null; then
	echo ondemand > $CPU/scaling_governor 2>/dev/null
elif grep -q schedutil $CPU/scaling_available_governors 2>/dev/null; then
	echo schedutil > $CPU/scaling_governor 2>/dev/null
fi
echo 1800000 > $CPU/scaling_max_freq 2>/dev/null
# faster ramp-up: ondemand looks every 10 ms and goes up as soon as the load passes 25 %
# (it goes down as fast when the game does not need it: menus, pauses, light scenes)
for D in /sys/devices/system/cpu/cpufreq/ondemand /sys/devices/system/cpu/cpufreq/policy0/ondemand $CPU/ondemand; do
	[ -d "$D" ] || continue
	echo 25 > $D/up_threshold 2>/dev/null
	echo 10000 > $D/sampling_rate 2>/dev/null
	echo 1 > $D/sampling_down_factor 2>/dev/null
done
{ echo "cpu: governor $(cat $CPU/scaling_governor), max $(cat $CPU/scaling_max_freq), available: $(cat $CPU/scaling_available_frequencies 2>/dev/null)"; } >> "$DIR/gba-ds.log"

./gba-ds --cheat_dir="$SDCARD_PATH/Cheats/GBA:$SDCARD_PATH/Saves/Cheats/GBA" --state-dir="$STATES" --save-dir="$SAVES_PATH/GBADS" --screenshot-dir="$SDCARD_PATH/Screenshots" "$ROM" >> "$DIR/gba-ds.log" 2>&1

[ -n "$OLD_MIN" ] && echo "$OLD_MIN" > $CPU/scaling_min_freq 2>/dev/null
[ -n "$OLD_MAX" ] && echo "$OLD_MAX" > $CPU/scaling_max_freq 2>/dev/null
[ -n "$OLD_GOV" ] && echo "$OLD_GOV" > $CPU/scaling_governor 2>/dev/null

# POWER held (or two minutes asleep on battery): the game made its quicksave; the console turns off
if [ -f /tmp/gbads_poweroff ]; then
	rm -f /tmp/gbads_poweroff
	sync
	shutdown
fi
