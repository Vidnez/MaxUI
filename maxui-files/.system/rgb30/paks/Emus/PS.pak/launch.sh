#!/bin/sh

EMU_EXE=pcsx_rearmed

###############################

#GOV_PATH=/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor
#MAX_PATH=/sys/devices/system/cpu/cpu0/cpufreq/scaling_max_freq
#MIN_PATH=/sys/devices/system/cpu/cpu0/cpufreq/scaling_min_freq

#GOV_USER=performance
#CPU_MAX=1608000
#CPU_MIN=408000

#echo $GOV_USER > $GOV_PATH
#echo $CPU_MIN > $MIN_PATH
#echo $CPU_MAX > $MAX_PATH


EMU_TAG=$(basename "$(dirname "$0")" .pak)
ROM="$1"
mkdir -p "$BIOS_PATH/$EMU_TAG"
mkdir -p "$SAVES_PATH/$EMU_TAG"
HOME="$USERDATA_PATH"
cd "$HOME"
minarch.elf "$CORES_PATH/${EMU_EXE}_libretro.so" "$ROM" &> "$LOGS_PATH/$EMU_TAG.txt"
