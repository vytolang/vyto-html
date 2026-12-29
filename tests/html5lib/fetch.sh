#!/bin/sh
# Vendor the HTML tree-construction tests, or check them.
#
#   sh tests/html5lib/fetch.sh --verify    check the committed .dat files
#   sh tests/html5lib/fetch.sh [COMMIT]    (re)fetch at COMMIT, default the pinned one
#
# The tests began as html5lib-tests (MIT) and are now maintained in
# web-platform-tests (BSD-3-Clause) under html/syntax/parsing/resources/.
# Every *.dat there is taken, unchanged; LICENSE.md records both licences.
set -eu

HERE="$(cd "$(dirname "$0")" && pwd)"
DAT="$HERE/dat"
PIN_FILE="$HERE/wpt.commit"

if command -v sha256sum >/dev/null 2>&1; then
    SHA() { sha256sum "$@"; }
    SHACHECK() { sha256sum -c --quiet "$@"; }
else
    SHA() { shasum -a 256 "$@"; }
    SHACHECK() { shasum -a 256 -c --status "$@"; }
fi

if [ "${1:-}" = "--verify" ]; then
    cd "$HERE"
    SHACHECK dat.sha256 || { echo "[html5lib] .dat files differ from WPT $(cat "$PIN_FILE")" >&2; exit 1; }
    have=$(ls dat/*.dat | wc -l); want=$(grep -c . dat.sha256)
    [ "$have" -eq "$want" ] || { echo "[html5lib] $have .dat files, manifest names $want" >&2; exit 1; }
    echo "[html5lib] $want .dat files match WPT $(cut -c1-12 "$PIN_FILE")"
    exit 0
fi

COMMIT="${1:-$(cat "$PIN_FILE")}"
API="repos/web-platform-tests/wpt/contents/html/syntax/parsing/resources?ref=$COMMIT"
RAW="https://raw.githubusercontent.com/web-platform-tests/wpt/$COMMIT/html/syntax/parsing/resources"

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
# The listing comes from the API; the bytes from raw URLs at the same commit.
curl -fsSL "https://api.github.com/$API" | grep -o '"name": *"[^"]*\.dat"' \
    | sed 's/.*"\([^"]*\)"$/\1/' | sort > "$WORK/names"
[ -s "$WORK/names" ] || { echo "[html5lib] no .dat files listed at $COMMIT" >&2; exit 1; }
mkdir -p "$WORK/dat"
while read -r f; do curl -fsSL "$RAW/$f" -o "$WORK/dat/$f"; done < "$WORK/names"

rm -rf "$DAT"; mv "$WORK/dat" "$DAT"
echo "$COMMIT" > "$PIN_FILE"
( cd "$HERE" && for f in $(cd dat && ls *.dat | LC_ALL=C sort); do SHA "dat/$f"; done ) > "$HERE/dat.sha256"
echo "[html5lib] $(grep -c . "$HERE/dat.sha256") .dat files at WPT $COMMIT"
