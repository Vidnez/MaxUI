#!/bin/sh

. /etc/profile >/dev/null 2>&1

SHARED=${SHARED:-/storage/roms/.userdata/shared}
FLAG=$SHARED/smart_wifi
STATE=/tmp/smartwifi
LEASES=$STATE/leases
WATCHPID=$STATE/watch.pid
IDLEFILE=$STATE/idle_since
LOCK=$STATE/up.lock
IFACE=${IFACE:-wlan0}
GRACE=${GRACE:-6}
LOG=$STATE/log.txt
HOSTNAME_WANTED=maxui
REVIVE=$STATE/revive_at

mkdir -p "$LEASES" 2>/dev/null

log() { echo "$(date '+%H:%M:%S') $*" >> "$LOG" 2>/dev/null; }

is_smart() { [ -f "$FLAG" ]; }

has_ip() {
    if command -v ip >/dev/null 2>&1; then
        ip -4 addr show dev "$IFACE" 2>/dev/null | grep -q 'inet '
    else
        [ "$(cat /sys/class/net/$IFACE/operstate 2>/dev/null)" = "up" ]
    fi
}

radio_up() {
    [ "$(cat /sys/class/net/$IFACE/operstate 2>/dev/null)" = "up" ] || has_ip
}

pid_alive() { [ -n "$1" ] && [ "$1" -gt 1 ] 2>/dev/null && kill -0 "$1" 2>/dev/null; }

file_pid_alive() {
    [ -f "$1" ] || return 1
    pid_alive "$(cat "$1" 2>/dev/null)"
}

live_leases() {
    n=0
    for f in "$LEASES"/*; do
        [ -e "$f" ] || continue
        pid=${f##*.}
        if pid_alive "$pid"; then n=$((n + 1)); else rm -f "$f"; fi
    done
    echo $n
}

implicit_users() {
    n=0
    file_pid_alive /storage/.ssh-rgb30/sshd.pid && n=$((n + 1))
    file_pid_alive /tmp/filesrv.pid && n=$((n + 1))
    echo $n
}

wifi_configured() {
    ssid=$(get_setting wifi.ssid 2>/dev/null)
    [ -n "$ssid" ]
}

radio_powered() {
    radio_up && return 0
    command -v connmanctl >/dev/null 2>&1 || return 1
    connmanctl technologies 2>/dev/null | awk '/Type = wifi/ {f=1} f && /Powered/ {print $3; exit}' | grep -qi true
}

wait_radio() {
    t=0
    while [ "$t" -lt "$1" ]; do
        radio_powered && { sleep 2; return 0; }
        sleep 1
        t=$((t + 1))
    done
    radio_powered
}

wait_ip() {
    t=0
    while [ "$t" -lt "$1" ]; do
        has_ip && return 0
        sleep 1
        t=$((t + 1))
    done
    has_ip
}

ensure_hostname() {
    [ "$(hostname 2>/dev/null)" = "$HOSTNAME_WANTED" ] && return 0
    hostname "$HOSTNAME_WANTED" 2>/dev/null
    echo "$HOSTNAME_WANTED" > /etc/hostname 2>/dev/null
    command -v set_setting >/dev/null 2>&1 && set_setting system.hostname "$HOSTNAME_WANTED" >/dev/null 2>&1
}

revive_for_services() {
    radio_powered && return 0
    wifi_configured || return 0
    now=$(date +%s)
    last=$(cat "$REVIVE" 2>/dev/null)
    [ -n "$last" ] && [ $((now - last)) -lt 30 ] && return 0
    echo "$now" > "$REVIVE"
    log "turning Wi-Fi on: SSH or File Transfer is running"
    ensure_hostname
    wifictl enable >/dev/null 2>&1
}

check() {
    is_smart || return 0
    if [ "$(implicit_users)" -gt 0 ]; then
        rm -f "$IDLEFILE"
        revive_for_services
        return 0
    fi
    if [ "$(live_leases)" -gt 0 ]; then
        rm -f "$IDLEFILE"
        return 0
    fi
    radio_powered || { rm -f "$IDLEFILE"; return 0; }
    now=$(date +%s)
    if [ ! -f "$IDLEFILE" ]; then
        echo "$now" > "$IDLEFILE"
        return 0
    fi
    since=$(cat "$IDLEFILE" 2>/dev/null)
    [ -n "$since" ] || since=$now
    if [ $((now - since)) -ge "$GRACE" ]; then
        log "turning Wi-Fi off: nobody is using it"
        wifictl disable >/dev/null 2>&1
        rm -f "$IDLEFILE"
    fi
}

watch_start() {
    is_smart || return 0
    if file_pid_alive "$WATCHPID"; then return 0; fi
    if command -v setsid >/dev/null 2>&1; then
        setsid sh "$0" watch </dev/null >/dev/null 2>&1 &
    else
        nohup sh "$0" watch </dev/null >/dev/null 2>&1 &
    fi
}

watch_loop() {
    echo $$ > "$WATCHPID"
    log "watcher started ($$)"
    while is_smart; do
        check
        sleep 3
    done
    rm -f "$WATCHPID" "$IDLEFILE"
}

cmd=$1
case "$cmd" in
enabled)
    is_smart
    exit $?
    ;;
up)
    name=$2; pid=$3; secs=${4:-20}; radio=0
    case "$4" in --*) secs=20 ;; esac
    [ "$4" = "--radio" ] || [ "$5" = "--radio" ] && radio=1
    is_smart || exit 2
    [ -n "$name" ] && [ -n "$pid" ] && echo "$pid" > "$LEASES/$name.$pid"
    if has_ip; then watch_start; exit 0; fi
    if [ "$radio" != 1 ] && ! wifi_configured; then
        rm -f "$LEASES/$name.$pid"
        exit 3
    fi
    watch_start
    w=0
    while ! mkdir "$LOCK" 2>/dev/null; do
        if [ -d "$LOCK" ] && [ -n "$(find "$LOCK" -maxdepth 0 -mmin +1 2>/dev/null)" ]; then rmdir "$LOCK" 2>/dev/null; continue; fi
        has_ip && exit 0
        [ "$radio" = 1 ] && radio_powered && exit 0
        sleep 1
        w=$((w + 1))
        [ "$w" -ge "$secs" ] && break
    done
    if ! has_ip; then
        log "turning Wi-Fi on for $name"
        ensure_hostname
        wifictl enable >/dev/null 2>&1
        if [ "$radio" = 1 ]; then wait_radio "$secs"; else wait_ip "$secs"; fi
    fi
    rmdir "$LOCK" 2>/dev/null
    if { [ "$radio" = 1 ] && radio_powered; } || has_ip; then
        log "Wi-Fi ready for $name"
        exit 0
    fi
    log "Wi-Fi did not connect for $name"
    rm -f "$LEASES/$name.$pid"
    check
    exit 1
    ;;
lease)
    [ -n "$2" ] && [ -n "$3" ] && echo "$3" > "$LEASES/$2.$3"
    is_smart && watch_start
    exit 0
    ;;
down)
    [ -n "$2" ] && [ -n "$3" ] && rm -f "$LEASES/$2.$3"
    log "released by $2"
    is_smart && watch_start
    exit 0
    ;;
check)
    check
    ;;
watch)
    watch_loop
    ;;
watch-start)
    watch_start
    ;;
stop)
    if file_pid_alive "$WATCHPID"; then kill "$(cat "$WATCHPID")" 2>/dev/null; fi
    rm -f "$WATCHPID" "$IDLEFILE" "$LEASES"/* 2>/dev/null
    ;;
status)
    echo "smart: $(is_smart && echo on || echo off)"
    echo "wifi: $(has_ip && echo connected || echo off)"
    echo "live leases: $(live_leases)  services: $(implicit_users)"
    ls "$LEASES" 2>/dev/null
    ;;
*)
    cat <<'USAGE'
Usage:
  smartwifi.sh enabled                      exits 0 if Smart Wi-Fi is enabled
  smartwifi.sh up NAME PID [SECS] [--radio] reserve Wi-Fi for NAME, turn it on if needed and wait for an IP
  smartwifi.sh lease NAME PID               reserve without turning anything on
  smartwifi.sh down NAME PID                release the reservation
  smartwifi.sh watch-start                  start the background watcher
  smartwifi.sh stop                         stop the watcher and clear all reservations
  smartwifi.sh status                       show the current state
USAGE
    ;;
esac
