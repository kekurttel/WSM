#!/usr/bin/env bash
# <windows.h> may only be inside _WIN32 in what Linux compiles. The files CMake leaves out on Linux
# are free to use it, so the list is what a finished build really read.
#   scripts/check-linux-includes.sh BUILD_DIR
set -euo pipefail
[ $# -eq 1 ] || { echo "usage: $0 BUILD_DIR" >&2; exit 2; }
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
build=$(cd "$1" && pwd)
mapfile -t files < <(ninja -C "$build" -t deps | sed -n 's/^    //p' |
    (cd "$build" && xargs -r realpath -q --) | grep -E "^$root/(src|tests)/" | sort -u)
[ ${#files[@]} -gt 0 ] || { echo "no sources found: build first" >&2; exit 2; }
awk '
  FNR == 1 { n = 0 }
  /^[ \t]*#[ \t]*if/ {
    n++; neg[n] = ($0 ~ /ifndef[ \t]+_WIN32|![ \t]*defined[ \t]*\(?[ \t]*_WIN32/)
    win[n] = (!neg[n] && $0 ~ /_WIN32/); next }
  /^[ \t]*#[ \t]*elif/ { win[n] = ($0 ~ /_WIN32/ && $0 !~ /!/); next }
  /^[ \t]*#[ \t]*else/ { win[n] = neg[n]; next }
  /^[ \t]*#[ \t]*endif/ { if (n) n--; next }
  /^[ \t]*#[ \t]*include[ \t]*[<"][Ww]indows\.h[>"]/ {
    for (i = 1; i <= n; i++) if (win[i]) next
    print FILENAME ":" FNR ": <windows.h> outside _WIN32"; bad = 1 }
  END { exit bad }
' "${files[@]}"
echo "checked ${#files[@]} files"
