#!/bin/sh

. /etc/profile 2>/dev/null
BINDIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
PATH="$BINDIR:$PATH"
export PATH

MSG=/tmp/netctl.msg
NAME=maxui
STATE=/storage/.ssh-rgb30
KEYDIR=/storage/.cache/ssh
CFG=$STATE/sshd_config
SHADOW=$STATE/shadow
LOG=$STATE/sshd.log
PIDF=$STATE/sshd.pid
HOSTKEY=$KEYDIR/ssh_host_ed25519_key
AVAHI_PIDF=$STATE/avahi.pid
HTTP_PORT=8080
HTTP_LOG=/tmp/filesrv.log
HASH='$6$RGB30ssh$uo8kv/rSmnLOPeBzLggW6x42Fma6/4iO8I31Ei4739NzFN29QWlPgKsU1HmDp.iNSkz0G4B35PoUir/7saplS.'

log() { printf '%s %s\n' "$(date '+%H:%M:%S' 2>/dev/null)" "$*" >> "$LOG" 2>/dev/null; }
ok() { echo OK > "$MSG"; exit 0; }
fail() { { echo ERR; printf '%s\n' "$@"; } > "$MSG"; exit 1; }
listening() { grep -qi ":$(printf '%04X' "$1") 00000000:0000 0A" /proc/net/tcp 2>/dev/null; }

mkdir -p "$STATE" "$KEYDIR" 2>/dev/null
chmod 700 "$STATE" "$KEYDIR" 2>/dev/null

set_name() {
    OLDHN="$(hostname 2>/dev/null)"
    hostname "$NAME" 2>/dev/null
    echo "$NAME" > /etc/hostname 2>/dev/null
    if [ "$OLDHN" != "$NAME" ]; then
        SVC="$(connmanctl services 2>/dev/null | awk '/^\*[A-Z]*/ && /wifi_/ {print $NF; exit}')"
        if [ -n "$SVC" ]; then
            connmanctl disconnect "$SVC" >/dev/null 2>&1
            sleep 1
            connmanctl connect "$SVC" >/dev/null 2>&1
            n=0
            while [ "$n" -lt 20 ]; do
                ip -4 addr show dev wlan0 2>/dev/null | grep -q 'inet ' && break
                sleep 1
                n=$((n + 1))
            done
        fi
    fi
    command -v set_setting >/dev/null 2>&1 && set_setting system.hostname "$NAME" >/dev/null 2>&1
    command -v avahi-daemon >/dev/null 2>&1 || return 0
    if [ "$OLDHN" = "$NAME" ] && [ -f "$AVAHI_PIDF" ] && kill -0 "$(cat "$AVAHI_PIDF" 2>/dev/null)" 2>/dev/null; then
        return 0
    fi
    if pidof avahi-daemon >/dev/null 2>&1; then
        avahi-daemon -k >/dev/null 2>&1
        sleep 1
    fi
    avahi-daemon --daemonize --pid-file="$AVAHI_PIDF" --no-chroot >/dev/null 2>&1 || true
}

SH_REAL="$(readlink -f /etc/shadow 2>/dev/null)"
[ -n "$SH_REAL" ] || SH_REAL=/etc/shadow

shadow_mounted() { grep -q " $SH_REAL " /proc/self/mountinfo 2>/dev/null; }

unmount_shadow() {
    n=0
    while shadow_mounted && [ "$n" -lt 8 ]; do
        umount "$SH_REAL" >/dev/null 2>&1 || break
        n=$((n + 1))
    done
}

stop_sshd() {
    systemctl stop sshd.socket sshd.service ssh.socket ssh.service dropbear.service >/dev/null 2>&1
    for p in $(pidof sshd 2>/dev/null); do kill -TERM "$p" 2>/dev/null; done
    sleep 1
    for p in $(pidof sshd 2>/dev/null); do kill -KILL "$p" 2>/dev/null; done
    rm -f "$PIDF"
}

ssh_alive() {
    [ -f "$PIDF" ] || return 1
    P="$(cat "$PIDF" 2>/dev/null)"
    [ -n "$P" ] && kill -0 "$P" 2>/dev/null
}

SSH_WATCHPID=/tmp/sshwatch.pid
ssh_session() { awk '$2 ~ /:0016$/ && $4 == "01" {f=1} END {exit !f}' /proc/net/tcp 2>/dev/null; }
ssh_watch() {
    echo $$ > "$SSH_WATCHPID"
    idle=0
    while ssh_alive; do
        if ssh_session; then idle=0; else idle=$((idle + 10)); fi
        if [ "$idle" -ge 600 ]; then
            log "SSH turned off due to inactivity"
            stop_sshd
            unmount_shadow
            break
        fi
        sleep 10
    done
    rm -f "$SSH_WATCHPID"
}
ssh_watch_start() {
    if [ -f "$SSH_WATCHPID" ] && kill -0 "$(cat "$SSH_WATCHPID" 2>/dev/null)" 2>/dev/null; then return 0; fi
    if command -v setsid >/dev/null 2>&1; then
        setsid sh "$BINDIR/netctl.sh" ssh-watch </dev/null >/dev/null 2>&1 &
    else
        nohup sh "$BINDIR/netctl.sh" ssh-watch </dev/null >/dev/null 2>&1 &
    fi
}

ssh_start() {
    [ "$(id -u)" = "0" ] || fail "SSH needs root."
    [ -x /usr/sbin/sshd ] || fail "sshd was not found."
    set_name
    stop_sshd
    unmount_shadow

    if [ ! -f "$HOSTKEY" ]; then
        ssh-keygen -q -t ed25519 -N "" -f "$HOSTKEY" >> "$LOG" 2>&1 || fail "Could not create the" "SSH host key."
    fi
    chmod 600 "$HOSTKEY" 2>/dev/null
    [ -f /etc/shadow ] || fail "/etc/shadow not found."

    awk -F: -v OFS=: -v h="$HASH" '$1 == "root" {$2=h} {print}' /etc/shadow > "$SHADOW" || fail "Could not prepare" "the password."
    grep -q '^root:' "$SHADOW" || echo "root:$HASH:19000:0:99999:7:::" >> "$SHADOW"
    chmod 600 "$SHADOW"
    mount --bind "$SHADOW" /etc/shadow >> "$LOG" 2>&1 || fail "Could not set the" "SSH password."

    cat > "$CFG" <<EOF2
Port 22
ListenAddress 0.0.0.0
HostKey $HOSTKEY
PidFile $PIDF
PermitRootLogin yes
PasswordAuthentication yes
KbdInteractiveAuthentication no
ChallengeResponseAuthentication no
PubkeyAuthentication no
PermitEmptyPasswords no
UsePAM no
StrictModes no
AuthorizedKeysFile none
LogLevel INFO
Subsystem sftp /usr/lib/openssh/sftp-server
EOF2
    chmod 600 "$CFG"
    /usr/sbin/sshd -t -f "$CFG" >> "$LOG" 2>&1 || fail "SSH configuration" "is invalid."

    mkdir -p /run/sshd 2>/dev/null
    /usr/sbin/sshd -f "$CFG" >> "$LOG" 2>&1 || fail "SSH did not start."
    i=0
    while [ "$i" -lt 6 ]; do
        ssh_alive && listening 22 && break
        sleep 1
        i=$((i + 1))
    done
    ssh_alive || fail "SSH did not start."
    listening 22 || fail "SSH is not listening" "on port 22."
    P="$(cat "$PIDF")"
    grep -qF "$HASH" "/proc/$P/root/etc/shadow" 2>/dev/null || fail "SSH password was not" "applied."
    log "SSH active pid=$P"
    ssh_watch_start
    ok
}

ssh_stop() {
    [ -f "$SSH_WATCHPID" ] && kill "$(cat "$SSH_WATCHPID" 2>/dev/null)" 2>/dev/null
    rm -f "$SSH_WATCHPID"
    stop_sshd
    unmount_shadow
    ok
}

ssh_ensure() {
    if ssh_alive && listening 22; then
        P="$(cat "$PIDF")"
        grep -qF "$HASH" "/proc/$P/root/etc/shadow" 2>/dev/null && grep -qF "$HASH" /etc/shadow 2>/dev/null && ok
    fi
    ssh_start
}

http_kill() {
    rm -f /tmp/filesrv.pid
    for p in $(pidof filesrv.elf 2>/dev/null); do kill "$p" 2>/dev/null; done
    sleep 1
    for p in $(pidof filesrv.elf 2>/dev/null); do kill -KILL "$p" 2>/dev/null; done
}

http_start() {
    ROOT="${1:-/storage/roms}"
    RACFG="$2"
    BIN="$BINDIR/filesrv.elf"
    [ -f "$BIN" ] || fail "filesrv.elf is missing" "from the system bin folder."
    chmod +x "$BIN" 2>/dev/null
    [ -d "$ROOT" ] || fail "Folder not found:" "$ROOT"
    http_kill
    set_name
    : > "$HTTP_LOG"
    if command -v setsid >/dev/null 2>&1; then
        setsid "$BIN" "$HTTP_PORT" "$ROOT" "$RACFG" </dev/null >> "$HTTP_LOG" 2>&1 &
    else
        nohup "$BIN" "$HTTP_PORT" "$ROOT" "$RACFG" </dev/null >> "$HTTP_LOG" 2>&1 &
    fi
    i=0
    while [ "$i" -lt 8 ]; do
        pidof filesrv.elf >/dev/null 2>&1 && listening "$HTTP_PORT" && ok
        sleep 1
        i=$((i + 1))
    done
    LASTLINE="$(tail -n 1 "$HTTP_LOG" 2>/dev/null)"
    [ -n "$LASTLINE" ] || LASTLINE="No error output."
    fail "Could not start" "the server." "$LASTLINE"
}

http_stop() {
    http_kill
    ok
}

bt_has() { bluetoothctl info "$1" 2>/dev/null | grep -q "$2"; }

agent_up() {
    AP=""
    export HOME=/storage
    export PYTHONPATH="/usr/lib/python3.11/site-packages/bluetool${PYTHONPATH:+:$PYTHONPATH}"
    if ! pgrep -f batocera-bluetooth-agent >/dev/null 2>&1; then
        /usr/bin/batocera-bluetooth-agent >/dev/null 2>&1 &
        AP=$!
        sleep 1
    fi
}

agent_down() { [ -n "$AP" ] && kill "$AP" 2>/dev/null; }

bt_try_connect() {
    timeout 15 bluetoothctl connect "$1" >/dev/null 2>&1
    sleep 3
    bt_has "$1" 'Connected: yes'
}

bt_pair_full() {
    M="$1"
    bluetoothctl --timeout 60 scan on >/dev/null 2>&1 &
    SP=$!
    if bt_has "$M" 'Paired: yes'; then
        bluetoothctl disconnect "$M" >/dev/null 2>&1
        bluetoothctl remove "$M" >/dev/null 2>&1
    fi
    i=0
    while [ "$i" -lt 20 ]; do
        bluetoothctl devices 2>/dev/null | grep -qi "$M" && break
        sleep 1
        i=$((i + 1))
    done
    if ! bluetoothctl devices 2>/dev/null | grep -qi "$M"; then
        kill "$SP" 2>/dev/null
        agent_down
        fail "Device not found." "Put it in pairing mode."
    fi
    timeout 40 bluetoothctl pair "$M" >/dev/null 2>&1
    bluetoothctl trust "$M" >/dev/null 2>&1
    timeout 20 bluetoothctl connect "$M" >/dev/null 2>&1
    sleep 3
    kill "$SP" 2>/dev/null
    agent_down
    bt_has "$M" 'Paired: yes' || fail "Could not pair." "Put the device in" "pairing mode."
    bt_has "$M" 'Connected: yes' || fail "Paired, but it did not" "stay connected."
    ok
}

bt_connect() {
    M="$1"
    MODE="$2"
    agent_up
    if bt_has "$M" 'Paired: yes'; then
        bluetoothctl trust "$M" >/dev/null 2>&1
        if bt_try_connect "$M"; then agent_down; ok; fi
        if [ "$MODE" = "scan" ]; then bt_pair_full "$M"; fi
        agent_down
        fail "Could not connect." "Turn the device on. If" "it still fails, use Scan" "while it is in pairing" "mode."
    fi
    bt_pair_full "$M"
}

bt_fresh_count() {
    c=0
    for m in $(bluetoothctl devices 2>/dev/null | awk '/^Device/ {print $2}'); do
        bt_has "$m" 'Paired: yes' || c=$((c + 1))
    done
    echo "$c"
}

bt_scan() {
    for m in $(bluetoothctl devices 2>/dev/null | awk '/^Device/ {print $2}'); do
        bt_has "$m" 'Paired: yes' && continue
        bt_has "$m" 'Connected: yes' && continue
        bluetoothctl remove "$m" >/dev/null 2>&1
    done
    bluetoothctl scan off >/dev/null 2>&1
    bluetoothctl --timeout 12 scan on >/dev/null 2>&1
    if [ "$(bt_fresh_count)" = "0" ]; then
        bluetoothctl --timeout 12 scan on >/dev/null 2>&1
    fi
    ok
}

BT_WATCHPID=/tmp/btwatch.pid
BT_IDLE_MAX=${BT_IDLE_MAX:-600}
BT_STEP=${BT_STEP:-10}
bt_powered() { bluetoothctl show 2>/dev/null | grep -q 'Powered: yes'; }
bt_busy() { pgrep -f "netctl.sh bt-(scan|connect|autoconnect)" >/dev/null 2>&1; }
bt_any_connected() {
    for m in $(bluetoothctl devices 2>/dev/null | awk '/^Device/ {print $2}'); do
        bt_has "$m" 'Connected: yes' && return 0
    done
    return 1
}
BT_WLOG=/tmp/btwatch.log
btlog() { echo "$(date '+%H:%M:%S') $*" >> "$BT_WLOG" 2>/dev/null; }
bt_watch() {
    echo $$ > "$BT_WATCHPID"
    btlog "watcher $$ started (max ${BT_IDLE_MAX}s)"
    idle=0
    miss=0
    ticks=0
    while :; do
        if bt_powered; then
            miss=0
        else
            miss=$((miss + 1))
            if [ "$miss" -ge 3 ]; then btlog "Bluetooth is off: watcher exiting"; break; fi
            sleep 2
            continue
        fi
        if bt_busy; then idle=0; btlog "busy (scan/connect)"
        elif bt_any_connected; then idle=0
        else idle=$((idle + BT_STEP)); fi
        ticks=$((ticks + 1))
        [ $((ticks % 6)) -eq 0 ] && btlog "idle: ${idle}s"
        if [ "$idle" -ge "$BT_IDLE_MAX" ]; then
            btlog "turning Bluetooth off due to inactivity"
            bluetoothctl power off >/dev/null 2>&1
            rm -f /tmp/minui_bt_on
            break
        fi
        sleep "$BT_STEP"
    done
    [ "$(cat "$BT_WATCHPID" 2>/dev/null)" = "$$" ] && rm -f "$BT_WATCHPID"
}
bt_watch_start() {
    if [ -f "$BT_WATCHPID" ] && kill -0 "$(cat "$BT_WATCHPID" 2>/dev/null)" 2>/dev/null; then
        [ "$1" = restart ] || return 0
        kill "$(cat "$BT_WATCHPID")" 2>/dev/null
        rm -f "$BT_WATCHPID"
    fi
    if command -v setsid >/dev/null 2>&1; then
        setsid sh "$BINDIR/netctl.sh" bt-watch </dev/null >/dev/null 2>&1 &
    else
        nohup sh "$BINDIR/netctl.sh" bt-watch </dev/null >/dev/null 2>&1 &
    fi
}

bt_autoconnect() {
    bt_watch_start restart
    L="$(bluetoothctl devices Paired 2>/dev/null)"
    [ -z "$L" ] && L="$(bluetoothctl paired-devices 2>/dev/null)"
    for m in $(echo "$L" | awk '/^Device/ {print $2}'); do
        bt_has "$m" 'Connected: yes' || timeout 10 bluetoothctl connect "$m" >/dev/null 2>&1
    done
}

case "$1" in
    ssh-start) ssh_start ;;
    ssh-stop) ssh_stop ;;
    ssh-watch) ssh_watch ;;
    ssh-ensure) ssh_ensure ;;
    http-start) http_start "$2" "$3" ;;
    http-stop) http_stop ;;
    bt-scan) bt_scan ;;
    bt-connect) bt_connect "$2" "$3" ;;
    bt-autoconnect) bt_autoconnect ;;
    bt-watch) bt_watch ;;
    bt-watch-start) bt_watch_start "$2"; exit 0 ;;
    *) fail "Unknown action." ;;
esac
