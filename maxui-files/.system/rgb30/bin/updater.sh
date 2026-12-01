#!/bin/sh

. /etc/profile >/dev/null 2>&1

REPO=${REPO:-Vidnez/MaxUI}
ASSET=${ASSET:-MaxUI-update.zip}
ROOT=${ROOT:-/storage/roms}
VERFILE=${VERFILE:-$ROOT/.system/version.txt}
STATE=${STATE:-/tmp/maxui_update}
FLAG=${FLAG:-/tmp/maxui_update_available}
API=${API:-https://api.github.com/repos/$REPO/releases/latest}
DL_BASE=${DL_BASE:-https://github.com/$REPO/releases/download}
FINAL=$ROOT/MaxUI.zip
PART=$FINAL.part
PARTTAG=$FINAL.part.tag
STAMP_MIN=${STAMP_MIN:-30}

mkdir -p "$STATE" 2>/dev/null

installed_version() {
    v=$(head -n 1 "$VERFILE" 2>/dev/null | tr -d '\r' | sed 's/^[ \t]*//; s/[ \t]*$//; s/^[vV]//')
    [ -n "$v" ] && echo "$v" || echo 0
}

ver_gt() {
    awk -v a="$1" -v b="$2" 'BEGIN {
        na = split(a, x, "."); nb = split(b, y, ".")
        n = (na > nb) ? na : nb
        for (i = 1; i <= n; i++) {
            p = x[i] + 0; q = y[i] + 0
            if (p > q) exit 0
            if (p < q) exit 1
        }
        exit 1
    }'
}

file_size() { if [ -f "$1" ]; then wc -c < "$1" | tr -d ' '; else echo 0; fi; }

info_get() { sed -n "s/^$1=//p" "$STATE/info.txt" 2>/dev/null | head -n 1; }

cmd_check() {
    if [ "$1" != force ] && [ -f "$STATE/stamp" ] && [ -z "$(find "$STATE/stamp" -mmin +"$STAMP_MIN" 2>/dev/null)" ]; then
        return 0
    fi
    touch "$STATE/stamp"
    rm -f "$STATE/result"
    json=$(curl -fsSL --connect-timeout 6 --max-time 15 -H 'Accept: application/vnd.github+json' "$API" 2>/dev/null)
    if [ $? -ne 0 ] || [ -z "$json" ]; then
        echo offline > "$STATE/result"
        return 1
    fi
    json=$(printf '%s' "$json" | sed 's/,[ ]*"/,\n"/g; s/{[ ]*"/{\n"/g')

    tag=$(printf '%s\n' "$json" | sed -n 's/^ *"tag_name": *"\([^"]*\)".*/\1/p' | head -n 1)
    tag=$(printf '%s' "$tag" | tr -cd 'A-Za-z0-9._-')
    latest=$(printf '%s' "$tag" | sed 's/^[vV]//')
    if [ -z "$latest" ]; then
        echo offline > "$STATE/result"
        return 1
    fi

    assetinfo=$(printf '%s\n' "$json" | awk -v want="$ASSET" '
        /"name":/ { cur = (index($0, "\"" want "\"") > 0) }
        cur && /"size":/ { v = $0; gsub(/[^0-9]/, "", v); print "size=" v }
        cur && /"digest":/ { v = $0; if (sub(/.*"sha256:/, "", v)) { sub(/".*/, "", v); print "sha256=" v } }
    ')
    size=$(printf '%s\n' "$assetinfo" | sed -n 's/^size=//p' | head -n 1)
    sha=$(printf '%s\n' "$assetinfo" | sed -n 's/^sha256=//p' | head -n 1)

    printf '%s\n' "$json" | grep -m 1 '^ *"body":' | sed 's/^ *"body": *"//; s/",\{0,1\}$//' \
        | sed 's/\\r//g; s/\\n/\n/g; s/\\"/"/g' | sed -n 's/^[ \t]*- \(.*\)/- \1/p' | head -n 20 | cut -c 1-200 > "$STATE/notes.txt"

    if [ -n "$size" ] && ver_gt "$latest" "$(installed_version)"; then
        {
            echo "tag=$tag"
            echo "latest=$latest"
            echo "size=$size"
            echo "sha256=$sha"
        } > "$STATE/info.txt"
        echo "$latest" > "$FLAG"
    else
        rm -f "$FLAG" "$STATE/info.txt"
    fi
    echo ok > "$STATE/result"
    return 0
}

verify_zip() {
    f=$1
    want_size=$2
    want_sha=$3
    [ -f "$f" ] || return 1
    [ -n "$want_size" ] && [ "$(file_size "$f")" != "$want_size" ] && return 1
    if [ -n "$want_sha" ] && command -v sha256sum >/dev/null 2>&1; then
        got=$(sha256sum "$f" 2>/dev/null | awk '{print $1}')
        [ "$got" = "$want_sha" ] || return 1
    fi
    unzip -tq "$f" >/dev/null 2>&1
}

cmd_download() {
    [ -f "$STATE/info.txt" ] || cmd_check force
    tag=$(info_get tag)
    size=$(info_get size)
    sha=$(info_get sha256)
    [ -n "$tag" ] && [ -n "$size" ] || exit 4

    avail=$(df -Pk "$ROOT" 2>/dev/null | awk 'NR == 2 {print $4}')
    need=$(( size / 1024 * 3 + 51200 ))
    if [ -n "$avail" ] && [ "$avail" -lt "$need" ]; then exit 2; fi

    if [ -f "$FINAL" ]; then
        if verify_zip "$FINAL" "$size" "$sha"; then exit 0; fi
        exit 7
    fi

    if [ -f "$PARTTAG" ] && [ "$(cat "$PARTTAG" 2>/dev/null)" != "$tag" ]; then rm -f "$PART"; fi
    if [ -f "$PART" ] && [ "$(file_size "$PART")" -gt "$size" ]; then rm -f "$PART"; fi
    echo "$tag" > "$PARTTAG"

    if [ "$(file_size "$PART")" != "$size" ]; then
        curl -fL -C - --retry 3 --retry-delay 2 --connect-timeout 10 --speed-time 20 --speed-limit 1000 \
            -o "$PART" "$DL_BASE/$tag/$ASSET" >/dev/null 2>&1 || exit 4
    fi

    if ! verify_zip "$PART" "$size" "$sha"; then
        rm -f "$PART" "$PARTTAG"
        exit 3
    fi
    mv "$PART" "$FINAL" || exit 4
    rm -f "$PARTTAG"
    sync
    exit 0
}

case "$1" in
    check) cmd_check "$2"; exit $? ;;
    download) cmd_download ;;
    version) installed_version ;;
    *)
        cat <<'USAGE'
Usage:
  updater.sh check [force]   look for a newer release (at most once every 30 minutes unless forced)
  updater.sh download        download and verify MaxUI-update.zip, then save it as MaxUI.zip in the SD root
  updater.sh version         print the installed version
USAGE
        ;;
esac
