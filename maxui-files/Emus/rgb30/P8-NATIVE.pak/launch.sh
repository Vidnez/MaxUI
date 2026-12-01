#!/bin/sh

DIR="$(cd "$(dirname "$0")" && pwd)"
ROM="$1"
PICO8_DIR="$DIR/pico-8"
rm -f /tmp/p8_poweroff

WIFI_TXT="$DIR/wifi.txt"
WIFI_RES="$DIR/res"

SAVES_P8="$SAVES_PATH/P8-NATIVE"
CDATA_DIR="$PICO8_DIR/cdata"
STATES_P8="${SHARED_USERDATA_PATH:-/storage/roms/.userdata/shared}/P8-NATIVE"   # save states of carts (not Splore), read by overlay.so

COPIED_LIST="$DIR/copied_carts.txt"
MAPPING_FILE="$DIR/cart_mapping.txt"
ONLINE_FILE="$DIR/online_carts.txt"
MANUAL_FILE="$DIR/online_manual.txt"
LEARNED_FILE="$DIR/online_learned.txt"   # carts that tried to connect while Wi-Fi was off (filled by overlay.so, exact names)
WANTS_NET=/tmp/p8_wants_net
JIT_ON=/tmp/p8_jit_on            # tells overlay.so that Wi-Fi can be turned on while a game runs
JIT_READY=/tmp/p8_wifi_ready     # Wi-Fi is up (written here, read by overlay.so)
JIT_STATE=/tmp/p8_jit_state      # Wi-Fi was turned on by this run (leased or not)
BBS_COUNT_FILE="$DIR/.bbs_count"
SYNC_VER_FILE="$DIR/.sync_version"
HEUR_FILE="$DIR/heuristic_ids.txt"
SYNC_LOG="$DIR/sync_log.txt"
SYNC_VER=3

TITLES_URL="https://raw.githubusercontent.com/WizzardSK/wizzardsk.github.io/main/PICO-8.html"
TITLES_FILE="$DIR/pico8_titles.txt"
TITLES_TRIED=no
TAB=$(printf '\t')

WIFI_WAS_ON=false
WIFI_TOUCHED=false
WIFI_ACTIVE_AT_START=false
WIFI_DISABLE_DONE=false
WIFI_LEASED=false
ENV_LOADED=false

SYS_BIN="${SYSTEM_PATH:-/storage/roms/.system/rgb30}/bin"
SMART_SH="$SYS_BIN/smartwifi.sh"
SYSTEM_MOD=false
[ -f "$SMART_SH" ] && SYSTEM_MOD=true

TIMING_FILE="$DIR/exit_timing.txt"
now_cs() { read UP _ < /proc/uptime; echo "${UP%.*}${UP#*.}"; }
now_s() { read UP _ < /proc/uptime; echo "${UP%.*}"; }
T_LAST=0
lap() {
	N=$(now_cs)
	D=$((N - T_LAST))
	T_LAST=$N
	echo "$1: $((D / 100)).$(printf '%02d' $((D % 100))) s" >> "$TIMING_FILE"
}

ensure_pico8() {
	if [ ! -d "$PICO8_DIR" ]; then
		PICO8_ZIP=$(ls -1 "$SDCARD_PATH"/pico-8*raspi.zip 2>/dev/null | head -n 1)
		[ -n "$PICO8_ZIP" ] || PICO8_ZIP=$(ls -1 "$DIR"/pico-8*raspi.zip 2>/dev/null | head -n 1)
		if [ -n "$PICO8_ZIP" ] && [ -f "$PICO8_ZIP" ]; then
			show.elf "$DIR/extracting.png" 60 &
			unzip -o "$PICO8_ZIP" -d "$DIR"
			cp "$DIR/sdl_controllers.txt" "$PICO8_DIR" 2>/dev/null
			killall -s KILL show.elf 2>/dev/null
		else
			show.elf "$DIR/missing.png" 4
			return 1
		fi
	fi

	cmp -s "$DIR/sdl_controllers.txt" "$PICO8_DIR/sdl_controllers.txt" \
		|| cp -f "$DIR/sdl_controllers.txt" "$PICO8_DIR"

	return 0
}

saves_in() {
	mkdir -p "$SAVES_P8"
	if [ "$(ls -A "$SAVES_P8" 2>/dev/null)" ]; then
		mkdir -p "$CDATA_DIR"
		cp -f "$SAVES_P8"/* "$CDATA_DIR/" 2>/dev/null
	fi
}

saves_out() {
	if [ -d "$CDATA_DIR" ] && [ "$(ls -A "$CDATA_DIR" 2>/dev/null)" ]; then
		mkdir -p "$SAVES_P8"
		cp -f "$CDATA_DIR"/* "$SAVES_P8/" 2>/dev/null
	fi
}

load_env() {
	if [ "$ENV_LOADED" = false ]; then
		. /etc/profile
		PATH=/storage/roms/.system/rgb30/bin:$PATH
		ENV_LOADED=true
	fi
}

smart_on() { [ "$SYSTEM_MOD" = true ] && sh "$SMART_SH" enabled; }

wifi_is_up() { [ "$(cat /sys/class/net/wlan0/operstate 2>/dev/null)" = "up" ]; }

nap() { sleep 0.2 2>/dev/null || sleep 1; }

# the Wi-Fi turned on while a game runs must not draw over it
JIT_QUIET=false
splash() { [ "$JIT_QUIET" = true ] || show.elf "$@"; }

read_wifi_credentials() {
	if [ ! -f "$WIFI_TXT" ]; then
		show.elf "$WIFI_RES/missing.png" 3 2>/dev/null
		echo "ERROR: $WIFI_TXT does not exist" >&2
		return 1
	fi

	WIFI_NAME=$(sed -n '1{s/\r$//;p;}' "$WIFI_TXT")
	WIFI_PASS=$(sed -n '2{s/\r$//;p;}' "$WIFI_TXT")
	if [ -z "$WIFI_NAME" ] || [ -z "$WIFI_PASS" ]; then
		echo "ERROR: wifi.txt must contain the SSID on line 1 and the password on line 2" >&2
		return 1
	fi
	return 0
}

apply_wifi_txt() {
	read_wifi_credentials || return 1
	CUR_NAME=$(get_setting wifi.ssid 2>/dev/null)
	CUR_PASS=$(get_setting wifi.key 2>/dev/null)
	if [ "$WIFI_NAME" != "$CUR_NAME" ] || [ "$WIFI_PASS" != "$CUR_PASS" ]; then
		show.elf "$WIFI_RES/update.png" 2
		set_setting wifi.ssid "$WIFI_NAME"
		set_setting wifi.key "$WIFI_PASS"
		if wifi_is_up; then
			wifictl disable
		fi
	fi
	return 0
}

enable_wifi() {
	load_env
	if [ "$SYSTEM_MOD" = true ]; then
		if [ -z "$(get_setting wifi.ssid 2>/dev/null)" ]; then
			show.elf "$WIFI_RES/missing.png" 3 2>/dev/null
			echo "ERROR: no Wi-Fi network saved in MinUI Options" >&2
			return 1
		fi
	else
		apply_wifi_txt || return 1
	fi

	WIFI_TOUCHED=true
	DELAY=30
	if smart_on; then
		WIFI_LEASED=true
		if ! wifi_is_up; then splash "$WIFI_RES/enable.png" "$DELAY" & fi
		sh "$SMART_SH" up pico $$ "$DELAY" --force
		[ "$JIT_QUIET" = true ] || killall -s KILL show.elf 2>/dev/null
		wifi_is_up
		return
	fi

	wifictl enable
	splash "$WIFI_RES/enable.png" "$DELAY" &
	END=$(( $(now_s) + DELAY ))
	while [ "$(now_s)" -lt "$END" ]; do
		wifi_is_up && break
		nap
	done
	[ "$JIT_QUIET" = true ] || killall -s KILL show.elf 2>/dev/null
	wifi_is_up
}

disable_wifi() {
	[ "$WIFI_DISABLE_DONE" = true ] && return 0
	[ "$WIFI_TOUCHED" = true ] || return 0
	WIFI_DISABLE_DONE=true
	load_env
	if [ "$WIFI_LEASED" = true ]; then
		sh "$SMART_SH" down pico $$
		return 0
	fi
	show.elf "$WIFI_RES/disable.png" 2 &
	SHOW_PID=$!
	wifictl disable
	END=$(( $(now_s) + 10 ))
	while [ "$(now_s)" -lt "$END" ]; do
		wifi_is_up || break
		nap
	done
	wait "$SHOW_PID" 2>/dev/null
}

wifi_prepare() {
	load_env
	if smart_on; then
		enable_wifi
		return
	fi
	if wifi_is_up; then
		WIFI_ACTIVE_AT_START=true
		return 0
	fi
	enable_wifi
}

wifi_release() {
	disable_wifi
}

cleanup_on_exit() {
	disable_wifi
	if [ -f /tmp/p8_poweroff ]; then
		rm -f /tmp/p8_poweroff
		sync
		shutdown
	fi
}
trap 'cleanup_on_exit' EXIT

is_online_rom() {
	rom_name=$(basename "$ROM")
	if [ -f "$ONLINE_FILE" ] && grep -qxF "$rom_name" "$ONLINE_FILE" 2>/dev/null; then
		return 0
	fi
	if [ -f "$LEARNED_FILE" ] && grep -qxF "$rom_name" "$LEARNED_FILE" 2>/dev/null; then
		return 0
	fi
	if [ -f "$MANUAL_FILE" ]; then
		rom_lc=$(printf '%s' "$rom_name" | tr 'A-Z' 'a-z')
		while IFS= read -r manual; do
			manual=$(printf '%s' "$manual" | tr -d '\r' | tr 'A-Z' 'a-z')
			[ -n "$manual" ] || continue
			case "$manual" in "#"*) continue ;; esac
			case "$rom_lc" in *"$manual"*) return 0 ;; esac
		done < "$MANUAL_FILE"
	fi
	return 1
}

run_game() {
	ensure_pico8 || return

	NEEDS_WIFI=false
	if is_online_rom; then
		NEEDS_WIFI=true
		wifi_prepare || return 1
	fi

	saves_in

	mkdir -p "$STATES_P8"
	rm -f "$WANTS_NET" "$JIT_READY" "$JIT_STATE"
	JIT_PID=
	if [ "$NEEDS_WIFI" = false ]; then
		# a cart that opens a connection while Wi-Fi is off: it is held a moment by overlay.so
		# while Wi-Fi comes up here, so it does not have to be marked as online beforehand
		: > "$JIT_ON"
		(
			while [ ! -f "$WANTS_NET" ]; do nap; done
			wifi_is_up && exit 0
			JIT_QUIET=true
			if enable_wifi; then
				echo "$WIFI_LEASED" > "$JIT_STATE"
				: > "$JIT_READY"
			else
				echo "$WIFI_LEASED" > "$JIT_STATE"
			fi
		) &
		JIT_PID=$!
	fi
	cd "$PICO8_DIR"
	while :; do
		rm -f /tmp/p8_restart
		PICO_PAK_STATES_DIR="$STATES_P8" LD_PRELOAD="$DIR/overlay.so" ./pico8_64 -run "$ROM" -pixel_perfect 1 -joystick 0
		[ -f /tmp/p8_restart ] || break
		[ -f /tmp/p8_poweroff ] && break
	done
	rm -f /tmp/p8_restart

	saves_out

	if [ -n "$JIT_PID" ]; then
		rm -f "$JIT_ON"
		if [ -f "$WANTS_NET" ]; then
			wait "$JIT_PID" 2>/dev/null
		else
			kill "$JIT_PID" 2>/dev/null
		fi
		if [ -f "$JIT_STATE" ]; then
			# the Wi-Fi this run turned on is turned off with it
			WIFI_TOUCHED=true
			[ "$(cat "$JIT_STATE" 2>/dev/null)" = true ] && WIFI_LEASED=true
		fi
		rm -f "$JIT_STATE" "$JIT_READY"
	fi

	if [ "$NEEDS_WIFI" = false ] && [ -f "$WANTS_NET" ]; then
		learn_name=$(basename "$ROM")
		grep -qxF "$learn_name" "$LEARNED_FILE" 2>/dev/null || echo "$learn_name" >> "$LEARNED_FILE"
	fi
	rm -f "$WANTS_NET"

	wifi_release
}

clean_title() {
	printf '%s' "$1" | tr -d '\r' \
		| sed -e 's/&amp;/@@AMP@@/g' \
		      -e 's/&quot;//g; s/&apos;//g; s/&#39;//g; s/&lt;//g; s/&gt;//g; s/&trade;//g' \
		      -e 's/&ndash;/-/g; s/&mdash;/-/g' \
		      -e 's/&eacute;/é/g; s/&egrave;/è/g; s/&aacute;/á/g; s/&agrave;/à/g; s/&atilde;/ã/g' \
		      -e 's/&iacute;/í/g; s/&oacute;/ó/g; s/&uacute;/ú/g; s/&ntilde;/ñ/g; s/&ccedil;/ç/g' \
		      -e 's/&auml;/ä/g; s/&ouml;/ö/g; s/&uuml;/ü/g; s/&Uuml;/Ü/g; s/&sup2;/²/g' \
		      -e 's/&#[0-9]*;//g; s/&[A-Za-z][A-Za-z0-9]*;//g' \
		      -e 's/@@AMP@@/\&/g' \
		| tr '/\\:*?"<>|' ' ' \
		| sed "s/[!']//g; s/[[:cntrl:]]//g; s/  */ /g; s/^[ .]*//; s/[ .]*\$//" \
		| cut -c1-150
}

fetch_titles() {
	[ "$TITLES_TRIED" = yes ] && return 1
	TITLES_TRIED=yes

	if [ -f "$TITLES_FILE" ] && [ -n "$(find "$TITLES_FILE" -mmin -30 2>/dev/null)" ]; then
		slog "titles: table was downloaded less than 30 min ago, not downloading again"
		return 1
	fi

	STATUS=$(cat "/sys/class/net/wlan0/operstate" 2>/dev/null)
	if [ "$STATUS" != "up" ]; then
		slog "titles: no Wi-Fi, not downloading"
		return 1
	fi

	TMP_TITLES="$DIR/.titles_download.txt"
	TMP_RAW="$DIR/.titles_raw.html"
	rm -f "$TMP_TITLES" "$TMP_RAW"
	DL_T0=$(date +%s)

	if command -v curl >/dev/null 2>&1; then
		DL_TOOL=curl
		curl -fsSL --connect-timeout 5 --max-time 30 -o "$TMP_RAW" "$TITLES_URL" 2>>"$SYNC_LOG"
		DL_RC=$?
	elif command -v wget >/dev/null 2>&1; then
		DL_TOOL=wget
		wget -q -T 30 -O "$TMP_RAW" "$TITLES_URL" 2>>"$SYNC_LOG"
		DL_RC=$?
	else
		slog "titles: neither curl nor wget is available on this system"
		return 1
	fi

	sed -n 's/^"\(.*\)",$/\1/p' "$TMP_RAW" 2>/dev/null | sed "s/\\\\t/$TAB/g" > "$TMP_TITLES"
	rm -f "$TMP_RAW"
	VALID=$(awk -F'\t' '$1 ~ /^[0-9]+$/ && $3 ~ /\.p8\.png/ { n++ } END { print n + 0 }' "$TMP_TITLES" 2>/dev/null)
	if [ "$DL_RC" -eq 0 ] && [ "${VALID:-0}" -ge 1000 ]; then
		mv -f "$TMP_TITLES" "$TITLES_FILE"
		slog "titles: downloaded with $DL_TOOL ($VALID rows, $(( $(date +%s) - DL_T0 )) s)"
		return 0
	fi

	slog "titles: download failed with $DL_TOOL (code $DL_RC, valid rows: ${VALID:-0}) from $TITLES_URL"
	rm -f "$TMP_TITLES"
	return 1
}

resolve_titles() {
	: > "$TITLES_OUT"
	[ -s "$NEED_FILE" ] && [ -s "$TITLES_FILE" ] || return 0
	awk -F'\t' '
		FILENAME == ARGV[1] { want[$0] = 1; next }
		$3 ~ /\.p8\.png/ && $2 != "" {
			f = $3; sub(/\r$/, "", f); sub(/\.p8\.png$/, "", f)
			if (!(f in exact)) exact[f] = $2
			b = f; sub(/-[0-9]+$/, "", b)
			if (!(b in btitle)) { btitle[b] = $2; btid[b] = $1 }
			else if (btid[b] != $1) bamb[b] = 1
		}
		END {
			for (id in want) {
				if (id in exact) print id "\t" exact[id] "\texact"
				else {
					b = id; sub(/-[0-9]+$/, "", b)
					if ((b in btitle) && !(b in bamb)) print id "\t" btitle[b] "\tbase"
				}
			}
		}
	' "$NEED_FILE" "$TITLES_FILE" > "$TITLES_OUT" 2>/dev/null
	return 0
}

slog() { echo "$*" >> "$SYNC_LOG"; }

BBS_TITLES_FILE="$DIR/bbs_titles.txt"
BBS_MISS_FILE="$DIR/bbs_misses.txt"
BBS_LOOKUPS=0
BBS_TITLE_OUT=""

bbs_title() {
	BBS_TITLE_OUT=""
	b_id="$1"
	b_hit=$(awk -F'\t' -v id="$b_id" '$1 == id { print $2; exit }' "$BBS_TITLES_FILE" 2>/dev/null)
	if [ -n "$b_hit" ]; then
		BBS_TITLE_OUT="$b_hit"
		return 0
	fi
	grep -qxF "$b_id" "$BBS_MISS_FILE" 2>/dev/null && return 1
	wifi_is_up || return 1
	command -v curl >/dev/null 2>&1 || return 1
	[ "$BBS_LOOKUPS" -lt 15 ] || return 1
	BBS_LOOKUPS=$((BBS_LOOKUPS + 1))
	b_html=$(curl -fsSL --connect-timeout 5 --max-time 10 "https://www.lexaloffle.com/bbs/?pid=$b_id" 2>/dev/null)
	b_rc=$?
	if [ "$b_rc" -ne 0 ]; then
		slog "bbs: lookup failed for $b_id (curl code $b_rc)"
		return 1
	fi
	b_title=$(printf '%s' "$b_html" | tr '\n\r' '  ' | sed -n 's/.*<title>\([^<]*\)<\/title>.*/\1/p' | head -n 1)
	case "$b_title" in
		""|*Lexaloffle*|*lexaloffle*)
			echo "$b_id" >> "$BBS_MISS_FILE"
			slog "bbs: no usable title for $b_id"
			return 1
			;;
	esac
	printf '%s\t%s\n' "$b_id" "$b_title" >> "$BBS_TITLES_FILE"
	slog "bbs: title found for $b_id"
	BBS_TITLE_OUT="$b_title"
	return 0
}
slog_t() { N=$(now_cs); D=$((N - SYNC_C0)); echo "  [t+$((D / 100)).$(printf '%02d' $((D % 100))) s] $1" >> "$SYNC_LOG"; }

build_bbs_info() {
	[ -n "$BBS_INDEXED" ] && return
	BBS_INDEXED=1
	FAV_INFO="$DIR/.fav_info.txt"
	awk -v favs="$TEMP_LIST" '
		BEGIN {
			while ((getline line < favs) > 0) {
				if (line == "" || (line in seen)) continue
				seen[line] = 1; ids[++n] = line
				b = line
				gsub(/_(menu|start|stage[0-9]*[a-z]*)/, "", b)
				sub(/-[0-9]*$/, "", b)
				base[line] = b
			}
		}
		{ p[++m] = $0 }
		END {
			for (i = 1; i <= n; i++) {
				id = ids[i]; key = "/" base[id]; c = 0
				for (j = 1; j <= m; j++) if (index(p[j], key) > 0 && ++c > 1) break
				suffix = "/" id ".p8.png"; ls = length(suffix); path = ""
				for (j = 1; j <= m; j++) {
					P = p[j]
					if (length(P) >= ls && substr(P, length(P) - ls + 1) == suffix) { path = P; break }
				}
				printf "%s\t%d\t%s\n", id, (c > 1), path
			}
		}' "$BBS_LIST" > "$FAV_INFO"
	MULTI_IDS=$(awk -F'\t' 'BEGIN { printf "|" } $2 == 1 { printf "%s|", $1 }' "$FAV_INFO")
	slog "carts in bbs cache: $BBS_COUNT"
	slog_t "favourites index ready"
}

sync_favourites() {
	SYNC_T0=$(date +%s)
	SYNC_C0=$(now_cs)
	BBS_DIR="$PICO8_USERDATA/bbs"
	FAVOURITES="$PICO8_USERDATA/favourites.txt"
	P8_ROMS=""
	for p8_cand in "$SDCARD_PATH/Roms"/*"(P8-NATIVE)"; do
		if [ -d "$p8_cand" ]; then
			P8_ROMS="$p8_cand"
			break
		fi
	done
	[ -n "$P8_ROMS" ] || P8_ROMS="$SDCARD_PATH/Roms/Pico-8 (P8-NATIVE)"

	mkdir -p "$P8_ROMS"

	: > "$SYNC_LOG"
	slog "date: $(date 2>/dev/null)"
	slog "favourites: $FAVOURITES"
	if [ -f "$FAVOURITES" ]; then
		slog "favourites.txt: $(ls -l "$FAVOURITES" 2>&1)"
	else
		slog "favourites.txt DOES NOT EXIST"
	fi

	touch "$COPIED_LIST"
	touch "$MAPPING_FILE"

	TEMP_LIST="$DIR/.temp_favs.txt"
	> "$TEMP_LIST"

	if [ -f "$FAVOURITES" ]; then
		grep "^|" "$FAVOURITES" | cut -d'|' -f2 | sed 's/^[ \t]*//;s/[ \t]*$//' | grep -v "^$" > "$TEMP_LIST"
	fi
	slog "favourites read: $(wc -l < "$TEMP_LIST")"

	LAST_VER=$(cat "$SYNC_VER_FILE" 2>/dev/null)
	LIST_SAME=no
	if cmp -s "$TEMP_LIST" "$COPIED_LIST"; then
		LIST_SAME=yes
	fi
	slog "list same as before: $LIST_SAME / version: ${LAST_VER:-none} (expected $SYNC_VER)"

	BBS_LIST="$DIR/.bbs_list.txt"
	find "$BBS_DIR" -type f -name "*.p8.png" 2>/dev/null > "$BBS_LIST"
	BBS_COUNT=$(wc -l < "$BBS_LIST" | tr -d ' ')
	slog_t "bbs cache listed"
	LAST_BBS_COUNT=$(cat "$BBS_COUNT_FILE" 2>/dev/null)
	slog "carts in bbs cache: $BBS_COUNT (before: ${LAST_BBS_COUNT:-none})"

	if [ "$LIST_SAME" = yes ] && [ "$LAST_VER" = "$SYNC_VER" ] && [ "$BBS_COUNT" = "$LAST_BBS_COUNT" ] && [ ! -s "$HEUR_FILE" ]; then
		HAS_MISSING=0

		if [ -f "$MAPPING_FILE" ]; then
			while IFS='|' read -r map_id map_file; do
				if [ ! -f "$P8_ROMS/$map_file" ]; then
					HAS_MISSING=1
					slog "missing ROM: $map_file"
					break
				fi
			done < "$MAPPING_FILE"
		fi

		if [ "$HAS_MISSING" = "0" ]; then
			slog "no changes since the last sync"
			slog "sync time: $(( $(date +%s) - SYNC_T0 )) s"
			rm -f "$TEMP_LIST" "$BBS_LIST"
			return
		fi
	fi

	FILES_DELETED=0
	FILES_COPIED=0
	N_TABLE=0
	N_HEUR=0

	FAV_IDS="|"
	while IFS= read -r fav_id; do
		FAV_IDS="${FAV_IDS}${fav_id}|"
	done < "$TEMP_LIST"

	OLD_MAPPING="$DIR/.old_mapping.txt"
	cp -f "$MAPPING_FILE" "$OLD_MAPPING" 2>/dev/null

	if [ -f "$MAPPING_FILE" ]; then
		while IFS='|' read -r map_id map_file; do
			[ -n "$map_id" ] || continue
			case "$FAV_IDS" in
				*"|${map_id}|"*) ;;
				*)
					if [ -f "$P8_ROMS/$map_file" ]; then
						rm -f "$P8_ROMS/$map_file" 2>/dev/null
						FILES_DELETED=$((FILES_DELETED + 1))
						slog "DELETED (no longer a favourite): $map_file"
					fi
					;;
			esac
		done < "$MAPPING_FILE"
	fi

	TEMP_MAPPING="$DIR/.temp_mapping.txt"
	TEMP_ONLINE="$DIR/.temp_online.txt"
	> "$TEMP_MAPPING"
	> "$TEMP_ONLINE"
	TEMP_HEUR="$DIR/.temp_heur.txt"
	> "$TEMP_HEUR"
	HEUR_OLD="|"
	if [ -f "$HEUR_FILE" ]; then
		while IFS= read -r h_id; do
			[ -n "$h_id" ] && HEUR_OLD="${HEUR_OLD}${h_id}|"
		done < "$HEUR_FILE"
	fi

	BBS_INDEXED=""
	ALL_BBS_FILES=""
	ONLINE_OLD="|"
	if [ -f "$ONLINE_FILE" ]; then
		while IFS= read -r on_name; do
			ONLINE_OLD="${ONLINE_OLD}${on_name}|"
		done < "$ONLINE_FILE"
	fi

	NEW_VER="$SYNC_VER"
	MODE=full
	if [ "$LAST_VER" = "$SYNC_VER" ]; then
		MODE=incremental
	elif [ "$LAST_VER" = "${SYNC_VER}p" ]; then
		if [ -s "$TITLES_FILE" ] || fetch_titles; then
			slog "pending migration: title table is now available, completing it"
		else
			MODE=incremental
			NEW_VER="${SYNC_VER}p"
			slog "pending migration: title table still not available"
		fi
	fi

	DONE_IDS="|"
	USED_NAMES="|"
	KEPT=0
	if [ "$MODE" = incremental ]; then
		slog "mode: incremental"
		if [ -f "$MAPPING_FILE" ]; then
			while IFS='|' read -r map_id map_file; do
				[ -n "$map_id" ] || continue
				case "$FAV_IDS" in *"|${map_id}|"*) ;; *) continue ;; esac
				[ -f "$P8_ROMS/$map_file" ] || continue
				case "$DONE_IDS" in *"|${map_id}|"*) continue ;; esac
				case "$HEUR_OLD" in
					*"|${map_id}|"*)
						h_base=$(printf '%s' "$map_id" | sed 's/-[0-9]*$//')
						if { [ -s "$TITLES_FILE" ] && grep -qF "$h_base" "$TITLES_FILE" 2>/dev/null; } || { wifi_is_up && ! grep -qxF "$map_id" "$BBS_MISS_FILE" 2>/dev/null; }; then
							slog "retrying title for: $map_id (it was named by the fallback method)"
							continue
						fi
						echo "$map_id" >> "$TEMP_HEUR"
						;;
				esac
				echo "${map_id}|${map_file}" >> "$TEMP_MAPPING"
				case "$ONLINE_OLD" in
					*"|${map_file}|"*) echo "$map_file" >> "$TEMP_ONLINE" ;;
					*)
						build_bbs_info
						case "$MULTI_IDS" in
							*"|${map_id}|"*)
								echo "$map_file" >> "$TEMP_ONLINE"
								slog "ONLINE (detected on review): $map_file"
								;;
						esac
						;;
				esac
				DONE_IDS="${DONE_IDS}${map_id}|"
				KEPT=$((KEPT + 1))
				done < "$MAPPING_FILE"
				USED_NAMES="|$(cut -d'|' -f2- "$TEMP_MAPPING" | tr 'A-Z' 'a-z' | tr '\n' '|')"
		fi
	else
		slog "mode: FULL (new version: everything is renamed using the title table)"
	fi
	slog "already synced (reused): $KEPT"
	slog_t "reused favourites"

	NEED_FILE="$DIR/.temp_need.txt"
	TITLES_OUT="$DIR/.temp_titles_out.txt"
	> "$NEED_FILE"
	: > "$TITLES_OUT"
	NEED_COUNT=0
	NEED_SEEN="|"
	while IFS= read -r fav_id; do
		case "$DONE_IDS" in *"|${fav_id}|"*) continue ;; esac
		case "$NEED_SEEN" in *"|${fav_id}|"*) continue ;; esac
		NEED_SEEN="${NEED_SEEN}${fav_id}|"
		echo "$fav_id" >> "$NEED_FILE"
		NEED_COUNT=$((NEED_COUNT + 1))
	done < "$TEMP_LIST"

	if [ "$NEED_COUNT" -gt 0 ]; then
		resolve_titles
		RESOLVED=$(wc -l < "$TITLES_OUT")
		if [ "$RESOLVED" -lt "$NEED_COUNT" ]; then
			if fetch_titles; then
				resolve_titles
				RESOLVED=$(wc -l < "$TITLES_OUT")
			fi
		fi
		slog "titles found in the table: $RESOLVED of $NEED_COUNT pending"
	fi

	if [ -f "$FAVOURITES" ]; then
		while IFS='|' read -r empty col1 col2 col3 col4 col5 col6; do
			col1=${col1#"${col1%%[![:space:]]*}"}
			col1=${col1%"${col1##*[![:space:]]}"}
			col6=${col6#"${col6%%[![:space:]]*}"}
			col6=${col6%"${col6##*[![:space:]]}"}
			CART_ID="$col1"
			GAME_NAME="$col6"

			[ -n "$CART_ID" ] || continue

			case "$DONE_IDS" in *"|${CART_ID}|"*) continue ;; esac

			build_bbs_info

			CART_FILE=$(awk -F'\t' -v id="$CART_ID" '$1 == id { print $3; exit }' "$FAV_INFO")

			if [ -z "$CART_FILE" ] || [ ! -f "$CART_FILE" ]; then
				slog "NOT IN CACHE (open it once in Splore): $CART_ID ($GAME_NAME)"
				continue
			fi

			SAFE_NAME=""
			TITLE_SRC=""
			T_LINE=$(awk -F'\t' -v id="$CART_ID" '$1 == id { print; exit }' "$TITLES_OUT" 2>/dev/null)
			if [ -n "$T_LINE" ]; then
				T_REST=${T_LINE#*"$TAB"}
				T_TITLE=${T_REST%%"$TAB"*}
				T_HOW=${T_REST#*"$TAB"}
				SAFE_NAME=$(clean_title "$T_TITLE")
				[ -n "$SAFE_NAME" ] && TITLE_SRC="table/$T_HOW"
			fi

			if [ -z "$SAFE_NAME" ] && bbs_title "$CART_ID"; then
				SAFE_NAME=$(clean_title "$BBS_TITLE_OUT")
				[ -n "$SAFE_NAME" ] && TITLE_SRC="bbs"
			fi

			if [ -z "$SAFE_NAME" ]; then
				H_SRC="$GAME_NAME"
				[ -n "$H_SRC" ] || H_SRC=$(echo "$CART_ID" | sed 's/-[0-9]*$//')

				CLEAN_NAME=$(echo "$H_SRC" | sed 's/[_-]/ /g; s/\([0-9]\)\([a-zA-Z]\)/\1 \2/g; s/\([a-zA-Z]\)\([0-9]\)/\1 \2/g')

				while echo "$CLEAN_NAME" | grep -q ' [0-9]\+\.[0-9]\+'; do
					CLEAN_NAME=$(echo "$CLEAN_NAME" | sed 's/ [0-9]\+\.[0-9]\+//')
				done

				FINAL_NAME=""
				for word in $CLEAN_NAME; do
					FIRST_CHAR=$(echo "$word" | cut -c1 | tr '[:lower:]' '[:upper:]')
					REST=$(echo "$word" | cut -c2-)
					FINAL_NAME="$FINAL_NAME$FIRST_CHAR$REST "
				done
				FINAL_NAME=$(echo "$FINAL_NAME" | sed 's/^[ \t]*//;s/[ \t]*$//')

				SAFE_NAME=$(echo "$FINAL_NAME" | sed 's/[!:?*<>|"'"'"']//g; s/  */ /g')
				SAFE_NAME=$(echo "$SAFE_NAME" | sed 's/^[ \t]*//;s/[ \t]*$//')
				[ -n "$SAFE_NAME" ] || SAFE_NAME="$CART_ID"
				TITLE_SRC="heuristic"
				N_HEUR=$((N_HEUR + 1))
				echo "$CART_ID" >> "$TEMP_HEUR"
			else
				N_TABLE=$((N_TABLE + 1))
			fi

			TARGET_NAME="${SAFE_NAME}.p8.png"
			TARGET_LC=$(printf '%s' "$TARGET_NAME" | tr 'A-Z' 'a-z')

			case "$USED_NAMES" in
				*"|${TARGET_LC}|"*)
					TARGET_NAME="${SAFE_NAME} (${CART_ID}).p8.png"
					TARGET_LC=$(printf '%s' "$TARGET_NAME" | tr 'A-Z' 'a-z')
					slog "duplicate name, using: $TARGET_NAME"
					;;
			esac
			USED_NAMES="${USED_NAMES}${TARGET_LC}|"
			TARGET_FILE="$P8_ROMS/$TARGET_NAME"

			case "$MULTI_IDS" in
				*"|${CART_ID}|"*)
					echo "$TARGET_NAME" >> "$TEMP_ONLINE"
					slog "ONLINE (will open with Wi-Fi): $TARGET_NAME"
					;;
			esac

			echo "${CART_ID}|${TARGET_NAME}" >> "$TEMP_MAPPING"
			DONE_IDS="${DONE_IDS}${CART_ID}|"

			if [ -f "$TARGET_FILE" ] && cmp -s "$CART_FILE" "$TARGET_FILE"; then
				slog "already existed: $TARGET_NAME  [$TITLE_SRC]"
			else
				cp -f "$CART_FILE" "$TARGET_FILE" 2>/dev/null
				if [ $? -eq 0 ]; then
					FILES_COPIED=$((FILES_COPIED + 1))
					slog "COPIED: $TARGET_NAME  [$TITLE_SRC]"
				else
					slog "COPY ERROR: $CART_FILE -> $TARGET_FILE"
				fi
			fi
		done < "$FAVOURITES"
	fi

	slog_t "new favourites processed"
	NEWMAP_NL="
$(cat "$TEMP_MAPPING")
"
	if [ -s "$OLD_MAPPING" ]; then
	while IFS='|' read -r old_id old_file; do
			[ -n "$old_id" ] || continue
			case "$DONE_IDS" in
				*"|${old_id}|"*)
				case "$NEWMAP_NL" in *"
${old_id}|${old_file}
"*) continue ;; esac
				new_file=$(awk -F'|' -v id="$old_id" '$1 == id { print $2; exit }' "$TEMP_MAPPING")
					[ -n "$new_file" ] || continue
					[ "$new_file" != "$old_file" ] || continue
					[ -f "$P8_ROMS/$old_file" ] && [ -f "$P8_ROMS/$new_file" ] || continue

					old_lc=$(printf '%s' "$old_file" | tr 'A-Z' 'a-z')
					new_lc=$(printf '%s' "$new_file" | tr 'A-Z' 'a-z')

					if [ "$old_lc" = "$new_lc" ]; then
						if [ "$P8_ROMS/$old_file" -ef "$P8_ROMS/$new_file" ]; then
							if mv "$P8_ROMS/$old_file" "$P8_ROMS/.rename_tmp" 2>/dev/null; then
								if mv "$P8_ROMS/.rename_tmp" "$P8_ROMS/$new_file" 2>/dev/null; then
									slog "NAME UPDATED (letter case): $old_file -> $new_file"
								else
									mv "$P8_ROMS/.rename_tmp" "$P8_ROMS/$old_file" 2>/dev/null
									slog "could not change letter case, keeping: $old_file"
								fi
							fi
						else
							rm -f "$P8_ROMS/$old_file" 2>/dev/null
							FILES_DELETED=$((FILES_DELETED + 1))
							slog "OLD NAME REMOVED: $old_file"
						fi
					else
						case "$USED_NAMES" in
							*"|${old_lc}|"*)
								slog "not removed (name in use by another favourite): $old_file"
								;;
							*)
								rm -f "$P8_ROMS/$old_file" 2>/dev/null
								FILES_DELETED=$((FILES_DELETED + 1))
								slog "OLD NAME REMOVED: $old_file"
								;;
						esac
					fi
					;;
				*)
					case "$FAV_IDS" in
						*"|${old_id}|"*)
							if [ -f "$P8_ROMS/$old_file" ]; then
								echo "${old_id}|${old_file}" >> "$TEMP_MAPPING"
								case "$HEUR_OLD" in *"|${old_id}|"*) echo "$old_id" >> "$TEMP_HEUR" ;; esac
								case "$ONLINE_OLD" in
									*"|${old_file}|"*) echo "$old_file" >> "$TEMP_ONLINE" ;;
								esac
								slog "kept as is: $old_file"
							fi
							;;
					esac
					;;
			esac
		done < "$OLD_MAPPING"
	fi

	mv "$TEMP_LIST" "$COPIED_LIST"
	mv "$TEMP_MAPPING" "$MAPPING_FILE"
	mv "$TEMP_ONLINE" "$ONLINE_FILE"
	mv "$TEMP_HEUR" "$HEUR_FILE"
	if [ "$MODE" = full ] && [ ! -s "$TITLES_FILE" ]; then
		NEW_VER="${SYNC_VER}p"
		slog "incomplete migration: could not get the title table (will retry)"
	fi
	echo "$NEW_VER" > "$SYNC_VER_FILE"
	echo "$BBS_COUNT" > "$BBS_COUNT_FILE"
	rm -f "$NEED_FILE" "$TITLES_OUT" "$OLD_MAPPING" "$BBS_LIST"
	slog_t "cleanup finished"

	TOTAL_CHANGES=$((FILES_DELETED + FILES_COPIED))
	slog "names: $N_TABLE from the title table or the BBS, $N_HEUR from the fallback method"
	slog "summary: copied=$FILES_COPIED deleted=$FILES_DELETED"
	slog "sync time: $(( $(date +%s) - SYNC_T0 )) s"

	if [ "$TOTAL_CHANGES" -gt 0 ]; then
		show.elf "$DIR/sync_complete.png" 2
	fi
}

favs_unchanged() {
	fav_file="$PICO8_USERDATA/favourites.txt"
	[ -f "$fav_file" ] || return 0
	grep "^|" "$fav_file" | cut -d'|' -f2 | sed 's/^[ \t]*//;s/[ \t]*$//' | grep -v "^$" | cmp -s - "$COPIED_LIST"
}

run_splore() {
	ensure_pico8 || return

	wifi_prepare || return 1

	HOME="$USERDATA_PATH/splore"
	export HOME
	PICO8_USERDATA="$USERDATA_PATH/splore/.lexaloffle/pico-8"

	mkdir -p "$HOME"

	if [ -d "$USERDATA_PATH/carts" ]; then
		cd "$USERDATA_PATH"
		mv activity_log.txt "$HOME" 2>/dev/null
		mv backup "$HOME" 2>/dev/null
		mv bbs "$HOME" 2>/dev/null
		mv carts "$HOME" 2>/dev/null
		mv cdata "$HOME" 2>/dev/null
		mv config.txt "$HOME" 2>/dev/null
		mv cstore "$HOME" 2>/dev/null
		mv log.txt "$HOME" 2>/dev/null
		mv plates "$HOME" 2>/dev/null
		mv sdl_controllers.txt "$HOME" 2>/dev/null
	fi

	saves_in

	cd "$PICO8_DIR"
	while :; do
		rm -f /tmp/p8_restart
		LD_PRELOAD="$DIR/overlay.so" ./pico8_64 -splore -pixel_perfect 1 -joystick 0
		[ -f /tmp/p8_restart ] || break
		[ -f /tmp/p8_poweroff ] && break
	done
	rm -f /tmp/p8_restart

	: > "$TIMING_FILE"
	T_LAST=$(now_cs)

	if [ "$WIFI_LEASED" = true ] && [ -s "$TITLES_FILE" ] && [ -n "$(find "$TITLES_FILE" -mmin -1440 2>/dev/null)" ] && [ ! -s "$HEUR_FILE" ] && favs_unchanged; then
		disable_wifi
		lap "wifi released"
	fi

	[ -f /tmp/p8_poweroff ] || sync_favourites
	lap "favourites synced"
	saves_out
	lap "saves"

	wifi_release
	lap "wifi"
	}

ROM_LC=$(printf '%s' "$ROM" | tr 'A-Z' 'a-z')

case "$ROM_LC" in
	""|*.sh)
		run_splore
		;;
	*)
		run_game
		;;
esac
