#!/usr/bin/env bash
# Renames pthread_* to rs_pthread_* in the Rust objects (*.rcgu.o) of a
# staticlib, leaving the C objects in it alone. See build-3ds.sh.
set -euo pipefail
lib="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
bin="$DEVKITARM/bin"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
cd "$work"
members=$("$bin/arm-none-eabi-ar" t "$lib" | grep '\.rcgu\.o$')
[ -n "$members" ] || { echo "no Rust objects in $lib" >&2; exit 1; }
"$bin/arm-none-eabi-ar" x "$lib" $members
"$bin/arm-none-eabi-nm" $members | awk '$NF ~ /^pthread_/ {print $NF}' | sort -u |
    awk '{print $1, "rs_" $1}' > syms.txt
for m in $members; do "$bin/arm-none-eabi-objcopy" --redefine-syms=syms.txt "$m"; done
"$bin/arm-none-eabi-ar" r "$lib" $members
echo "renamed $(wc -l < syms.txt | tr -d ' ') pthread symbols in $(echo $members | wc -w | tr -d ' ') Rust objects"
