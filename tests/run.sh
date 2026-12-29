#!/bin/sh
# vyto-html's tests. Run from anywhere:  sh tests/run.sh   (or make test)
#
# Every check prints PASS or FAIL; the script exits non-zero on any FAIL, and
# also when it prints no verdict at all for a step.
#
#   VYTOC   the compiler (default: vytoc on PATH, else ../../voltlang/vytoc)
#   WINE=1  also build the conformance run for windows-x64 and run it under
#           Wine (make test-wine): the ports/windows_nt arm and LLP64.
set -u

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
PARENT="$(cd "$ROOT/.." && pwd)"     # the package root that holds vyto-html/
cd "$ROOT"

VYTOC="${VYTOC:-$(command -v vytoc || echo "$PARENT/../voltlang/vytoc")}"
[ -x "$VYTOC" ] || { echo "FAIL setup (no vytoc: set VYTOC)"; exit 1; }
[ "$(basename "$ROOT")" = "vyto-html" ] || {
    echo "FAIL setup (the checkout must be named vyto-html: imports resolve by directory)"; exit 1; }

TMP="$HERE/tmp"
mkdir -p "$TMP"
fails=0
pass() { echo "PASS $1"; }
fail() { echo "FAIL $1"; fails=$((fails + 1)); }

# Run a program that prints its own PASS/FAIL lines. It fails on a FAIL line,
# a non-zero exit, or no PASS line at all.
verdicts() {
    name="$1"; shift
    out="$("$@" 2>&1)"; rc=$?
    n=$(printf '%s\n' "$out" | grep -a -c '^PASS ')
    if [ $rc -ne 0 ] || printf '%s\n' "$out" | grep -a -q '^FAIL ' || [ "$n" -eq 0 ]; then
        printf '%s\n' "$out" | grep -a -v '^PASS ' | tail -15 | sed 's/^/    /'
        fail "$name (exit $rc)"
    else
        pass "$name ($n checks)"
    fi
}

M="--modpath $PARENT"
DAT="tests/html5lib/dat"
KNOWN="tests/html5lib/known-failures.txt"

# ---- the vendored trees are what they say they are
if sh html/native/refresh-lexbor.sh --verify; then pass lexbor_vendored_verify; else fail lexbor_vendored_verify; fi
if sh tests/html5lib/fetch.sh --verify; then pass html5lib_dat_verify; else fail html5lib_dat_verify; fi

# ---- the API, by value
verdicts api_probe "$VYTOC" run tests/api_probe.vt $M

# ---- conformance, whole and in pieces (the trees must not depend on it)
"$VYTOC" build tests/html5lib_run.vt $M -o "$TMP/html5lib_run" >/dev/null 2>&1 \
    || fail "html5lib_run_build"
for c in 4096 1 7; do
    verdicts "html5lib_chunk_$c" "$TMP/html5lib_run" "$DAT" "$KNOWN" --chunk "$c"
done

# ---- memory: Vyto handles, then Lexbor under ASan + UBSan (leaks included)
verdicts objstats_probe "$VYTOC" run tests/objstats_probe.vt $M
SAN="cc -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer"
if "$VYTOC" build tests/api_probe.vt $M --cc "$SAN" -o "$TMP/api_probe_asan" >/dev/null 2>&1 &&
   "$VYTOC" build tests/html5lib_run.vt $M --cc "$SAN" -o "$TMP/html5lib_asan" >/dev/null 2>&1; then
    export ASAN_OPTIONS=detect_leaks=1:abort_on_error=0
    verdicts api_probe_asan "$TMP/api_probe_asan"
    verdicts html5lib_asan "$TMP/html5lib_asan" "$DAT" "$KNOWN" --chunk 1
else
    fail "asan_build (cc cannot build with -fsanitize=address,undefined)"
fi

# ---- --freestanding: the stub arm links, and no libc or Lexbor symbol is left.
# Read from the archive with nm, never the exit status alone: ar resolves
# nothing, so a broken guard still "builds".
rm -f "$TMP/libhtml_fs.a"
if "$VYTOC" build tests/freestanding.vt --freestanding --cc gcc $M -o "$TMP/libhtml_fs.a" >/dev/null 2>&1; then
    fs_nm=$(nm "$TMP/libhtml_fs.a" 2>/dev/null)
    fs_def=$(printf '%s\n' "$fs_nm" | awk 'NF == 3 && $2 ~ /^[TDBRCV]$/ {print $3}' | sort -u)
    fs_und=$(printf '%s\n' "$fs_nm" | awk '$1 == "U" {print $2}' | sort -u |
             grep -vx -F "$(printf '%s\n' "$fs_def")" | grep -v '^vt_host_')
    if [ -z "$fs_def" ]; then fail "freestanding_stub (archive unreadable)"
    elif ! printf '%s\n' "$fs_def" | grep -qx vh_parse_fragment; then fail "freestanding_stub (no vh_parse_fragment)"
    elif printf '%s\n' "$fs_def" | grep -q '^lxb_\|^lexbor_'; then fail "freestanding_stub (Lexbor compiled in)"
    elif [ -n "$fs_und" ]; then fail "freestanding_stub (undefined: $(echo $fs_und | head -c 200))"
    else pass freestanding_stub; fi
else
    fail "freestanding_stub (does not build)"
fi

# ---- Windows, under Wine (opt-in)
if [ "${WINE:-0}" = "1" ]; then
    if command -v wine >/dev/null 2>&1 && command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1; then
        if "$VYTOC" build tests/html5lib_run.vt $M --target windows-x64 -o "$TMP/html5lib_run.exe" >/dev/null 2>&1; then
            export WINEDEBUG=-all
            verdicts html5lib_wine wine "$TMP/html5lib_run.exe" "$DAT" "$KNOWN" --chunk 1
            "$VYTOC" build tests/api_probe.vt $M --target windows-x64 -o "$TMP/api_probe.exe" >/dev/null 2>&1 \
                && verdicts api_probe_wine wine "$TMP/api_probe.exe" || fail api_probe_wine_build
        else
            fail html5lib_wine_build
        fi
    else
        fail "wine (needs wine and x86_64-w64-mingw32-gcc)"
    fi
fi

if [ $fails -ne 0 ]; then echo "vyto-html: $fails FAILED"; exit 1; fi
echo "vyto-html: all passed"
