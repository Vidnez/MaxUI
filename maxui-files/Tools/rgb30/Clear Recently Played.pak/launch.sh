#!/bin/sh 

DIR=$(dirname "$0")
cd "$DIR"

RECENTS="/storage/roms/.userdata/shared/.minui/recent.txt"

rm "${RECENTS}"
show.elf "deleted.png" 3

killall -s KILL show.elf