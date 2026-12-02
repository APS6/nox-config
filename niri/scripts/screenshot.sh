#!/usr/bin/env bash
set -euo pipefail
export PATH="$HOME/.local/bin:$PATH"

mode="${1:-region}"
tmpfile="$(mktemp /tmp/niri-screenshot-XXXXXX.png)"
trap 'rm -f "$tmpfile"' EXIT

case "$mode" in
    region)
        geom="$(slurp 2>/dev/null)" || exit 0
        [ -n "$geom" ] || exit 0
        grim -g "$geom" "$tmpfile" || exit 1
        ;;
    output)
        geom="$(slurp -o 2>/dev/null)" || exit 0
        [ -n "$geom" ] || exit 0
        grim -g "$geom" "$tmpfile" || exit 1
        ;;
    window)
        niri msg action screenshot-window --path "$tmpfile" --show-pointer false || exit 1
        for _ in $(seq 1 60); do
            [ -s "$tmpfile" ] && break
            sleep 0.05
        done
        ;;
    scroll)
        tensaku --scroll-capture
        exit $?
        ;;
    *)
        echo "Usage: $0 {region|output|window|scroll}" >&2
        exit 1
        ;;
esac

[ -s "$tmpfile" ] || exit 1
tensaku --filename "$tmpfile"
