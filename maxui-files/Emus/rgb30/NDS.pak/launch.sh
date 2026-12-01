#!/bin/sh
export HOME="$(dirname "$0")"

if [ "$PLATFORM" != "rgb30" ]; then
    show.elf "$HOME/platform_error.png" 5
    exit 1
fi

export PATH=$PATH:$HOME
export LD_LIBRARY_PATH=$HOME/libs

BACKUP_DIR="$HOME/backup"
SAVESTATES_DIR="$HOME/savestates"
SAVES_NDS="$SAVES_PATH/NDS"
SAVESTATES_DEST="$SAVES_NDS/Savestates"

mkdir -p "$BACKUP_DIR"
mkdir -p "$SAVES_NDS"
mkdir -p "$SAVESTATES_DIR"
mkdir -p "$SAVESTATES_DEST"

copy_files() {
    SRC_DIR="$1"; DST_DIR="$2"; MODE="$3"
    [ -d "$SRC_DIR" ] || return
    for f in "$SRC_DIR"/*; do
        [ -f "$f" ] || continue
        b="${f##*/}"
        if [ "$MODE" = "new" ]; then
            [ "$f" -nt /tmp/nds_session_start ] || continue
        elif [ -f "$DST_DIR/$b" ] && cmp -s "$f" "$DST_DIR/$b"; then
            continue
        fi
        cp -f "$f" "$DST_DIR/$b" 2>/dev/null
    done
}

mark() { echo "$1 $(cut -d' ' -f1 /proc/uptime)" >> /tmp/nds_timing.log; }
rm -f /tmp/nds_timing.log
touch /tmp/nds_session_start
mark inicio

copy_files "$SAVES_NDS" "$BACKUP_DIR" diff
copy_files "$SAVESTATES_DEST" "$SAVESTATES_DIR" diff
mark copias_iniciales

GOV_PATH=/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor
MAX_PATH=/sys/devices/system/cpu/cpu0/cpufreq/scaling_max_freq
MIN_PATH=/sys/devices/system/cpu/cpu0/cpufreq/scaling_min_freq

HW_MIN=$(cat /sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_min_freq 2>/dev/null)
HW_MAX=$(cat /sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq 2>/dev/null)
[ -z "$HW_MIN" ] && HW_MIN=408000
[ -z "$HW_MAX" ] && HW_MAX=1608000

GOV_ORIG=$(cat $GOV_PATH 2>/dev/null)
MIN_ORIG=$(cat $MIN_PATH 2>/dev/null)
MAX_ORIG=$(cat $MAX_PATH 2>/dev/null)
[ -z "$GOV_ORIG" ] && GOV_ORIG=conservative
[ -z "$MIN_ORIG" ] && MIN_ORIG=$HW_MIN
[ -z "$MAX_ORIG" ] && MAX_ORIG=$HW_MAX

GOV_USER=conservative
CPU_MAX=1608000
CPU_MIN=408000

BOOST_SECONDS=10

cpu_set() {
    echo "$1" > $GOV_PATH 2>/dev/null
    echo $HW_MIN > $MIN_PATH 2>/dev/null
    echo "$3" > $MAX_PATH 2>/dev/null
    echo "$2" > $MIN_PATH 2>/dev/null
}

PERF_MAX=1800000
[ "$HW_MAX" -lt "$PERF_MAX" ] && PERF_MAX=$HW_MAX
export NDS_GOV_USER=$GOV_USER NDS_CPU_MIN=$CPU_MIN NDS_CPU_MAX=$CPU_MAX NDS_PERF_MAX=$PERF_MAX

cpu_user() {
    if [ "$(cat /tmp/nds_cpu 2>/dev/null)" = "performance" ]; then
        if grep -q ondemand /sys/devices/system/cpu/cpu0/cpufreq/scaling_available_governors 2>/dev/null; then
            cpu_set ondemand $CPU_MIN $PERF_MAX
        else
            cpu_set performance $PERF_MAX $PERF_MAX
        fi
    else
        cpu_set $GOV_USER $CPU_MIN $CPU_MAX
    fi
}

cpu_set performance $HW_MAX $HW_MAX
( sleep $BOOST_SECONDS; cpu_user ) &
BOOST_PID=$!

while :; do
    syncsettings.elf
done &
LOOP_PID=$!

cd "$HOME"

ROM_NAME=$(basename "$1" | sed 's/\.[^.]*$//')

rm -f /tmp/nds_poweroff

export LD_PRELOAD="./overlay_nds.so:./libSDL2-2.0.so.0.3000.2"
rm -f /tmp/overlay_nds.log

sanitize_cfg() {
    CFG="$HOME/config/drastic.cfg"
    [ -f "$CFG" ] || return
    sed -e 's/^screen_swap *=.*/screen_swap = 0/' \
        -e 's/^fix_main_2d_screen *=.*/fix_main_2d_screen = 0/' \
        -e 's/^hires_3d *=.*/hires_3d = 0/' \
        -e 's/^threaded_3d *=.*/threaded_3d = 0/' "$CFG" > "$CFG.tmp" && mv -f "$CFG.tmp" "$CFG"
    if [ ! -f "$CFG.bak" ]; then
        sed -e 's/^firmware\.language *=.*/firmware.language = 1/' \
            -e 's/^firmware\.birthday_month *=.*/firmware.birthday_month = 0/' \
            -e 's/^firmware\.birthday_day *=.*/firmware.birthday_day = 1/' "$CFG" > "$CFG.bak"
    fi
}

CHEATS_PENDING="$HOME/cheats_pending.txt"
rm -f /tmp/nds_restart /tmp/nds_cpu
unset NDS_FRESH NDS_RESTARTED
rm -f "$HOME"/config/*.session "$HOME"/config/*.cfg.sbak
sanitize_cfg

while : ; do
    ./drastic2 "$1" > ./nds.log 2>&1
    mark drastic_cerrado

    if [ -f "$CHEATS_PENDING" ]; then
        while read -r off val; do
            [ -n "$off" ] || continue
            printf "$(printf '\\%03o' "$val")" | dd of="$HOME/usrcheat.dat" bs=1 seek="$off" conv=notrunc 2>/dev/null
        done < "$CHEATS_PENDING"
        rm -f "$CHEATS_PENDING"
        sync
        mark trampas_aplicadas
    fi

    [ -f /tmp/nds_restart ] || break
    RS=$(cat /tmp/nds_restart 2>/dev/null)
    rm -f /tmp/nds_restart
    if [ "$RS" = "fresh" ]; then
        rm -f /tmp/resume_slot.txt /tmp/resume_explicit
        unset NDS_RESTARTED
        export NDS_FRESH=1
    else
        [ -n "$RS" ] && echo "$RS" > /tmp/resume_slot.txt
        unset NDS_FRESH
        export NDS_RESTARTED=1
    fi
    mark reinicio_rapido
    kill $BOOST_PID 2>/dev/null
    cpu_set performance $HW_MAX $HW_MAX
    ( sleep $BOOST_SECONDS; cpu_user ) &
    BOOST_PID=$!
done

export LD_PRELOAD=
unset NDS_FRESH NDS_RESTARTED
kill $BOOST_PID 2>/dev/null
# (sin subir CPU al salir: el salto de gobernador/frecuencia competia con musicd)

convert_dss() {
    DSS="$1"
    BMP="$2"

    OFFSET_BYTES=$(grep -a -b -o -m 1 $'\x78\x9c' "$DSS" | head -n 1 | cut -d':' -f1)
    [ -z "$OFFSET_BYTES" ] && return

    ( printf "\x1f\x8b\x08\x00\x00\x00\x00\x00\x00\x03"; tail -c +$((OFFSET_BYTES + 3)) "$DSS" ) | gzip -d -c 2>/dev/null > /tmp/drastic_puros.bin

    TAMANO_BIN=$(wc -c < /tmp/drastic_puros.bin 2>/dev/null)
    if [ "${TAMANO_BIN:-0}" -ge 196608 ]; then
        printf "BM\x36\x80\x04\x00\x00\x00\x00\x00\x36\x00\x00\x00\x28\x00\x00\x00\x00\x01\x00\x00\x80\x01\x00\x00\x01\x00\x18\x00\x00\x00\x00\x00\x00\x80\x04\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00" > "$BMP"

        dd if=/tmp/drastic_puros.bin bs=1 count=196608 2>/dev/null | od -An -v -t u2 | awk '
        {
            for(i=1; i<=NF; i++) {
                val = $i
                r = int((int(val / 2048) % 32) * 255 / 31)
                g = int((int(val / 32) % 64) * 255 / 63)
                b = int((val % 32) * 255 / 31)
                b_hex[count] = sprintf("%02x", b)
                g_hex[count] = sprintf("%02x", g)
                r_hex[count] = sprintf("%02x", r)
                count++
            }
        }
        END {
            for (y = 383; y >= 0; y--) {
                row_start = y * 256
                for (x = 0; x < 256; x++) {
                    p = row_start + x
                    printf("%s%s%s", b_hex[p], g_hex[p], r_hex[p])
                }
                printf("\n")
            }
        }' > /tmp/matriz_hex.txt

        if command -v xxd >/dev/null 2>&1; then
            xxd -r -p /tmp/matriz_hex.txt >> "$BMP"
        else
            awk '{
                len = length($0)
                for (i = 1; i <= len; i += 6) {
                    printf("\\x%s\\x%s\\x%s", substr($0, i, 2), substr($0, i+2, 2), substr($0, i+4, 2))
                }
            }' /tmp/matriz_hex.txt | xargs printf >> "$BMP"
        fi
        rm -f /tmp/matriz_hex.txt

        BMP_SIZE=$(wc -c < "$BMP")
        if [ "${BMP_SIZE:-0}" -lt 294966 ]; then
            dd if=/dev/zero bs=1 count=$((294966 - BMP_SIZE)) >> "$BMP" 2>/dev/null
        fi
    fi
    rm -f /tmp/drastic_puros.bin
}

SHOW_PID=
if [ ! -f /tmp/nds_poweroff ]; then
    show.elf "$HOME/exiting.png" 120 &
    SHOW_PID=$!
fi

# trabajo de salida con la prioridad minima para no quitarle CPU al reproductor de musica
renice -n 19 -p $$ >/dev/null 2>&1 || renice 19 $$ >/dev/null 2>&1
(ionice -c3 -p $$ >/dev/null 2>&1)

for N in 0 1 2 3 4 5 6 7 8 9; do
    DSS_FILE="$SAVESTATES_DIR/${ROM_NAME}_${N}.dss"
    BMP_FILE="$SAVESTATES_DIR/${ROM_NAME}_${N}.bmp"
    if [ -f "$DSS_FILE" ] && [ "$DSS_FILE" -nt /tmp/nds_session_start ]; then
        if [ ! -f "$BMP_FILE" ] || [ "$DSS_FILE" -nt "$BMP_FILE" ]; then
            convert_dss "$DSS_FILE" "$BMP_FILE"
        fi
    fi
done
mark miniaturas

copy_files "$BACKUP_DIR" "$SAVES_NDS" new
copy_files "$SAVESTATES_DIR" "$SAVESTATES_DEST" new
mark copias_finales

sync
mark sync

[ -n "$SHOW_PID" ] && kill "$SHOW_PID" 2>/dev/null
kill $LOOP_PID
cpu_set "$GOV_ORIG" "$MIN_ORIG" "$MAX_ORIG"
mark fin

if [ -f /tmp/nds_poweroff ]; then
    rm -f /tmp/nds_poweroff
    sync
    shutdown
fi
