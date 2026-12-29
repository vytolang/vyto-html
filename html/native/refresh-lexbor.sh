#!/bin/sh
# Vendor the slice of Lexbor that vyto-html compiles, or check it.
#
#   sh html/native/refresh-lexbor.sh --verify     check the committed tree, byte for byte
#   sh html/native/refresh-lexbor.sh --dry-run    fetch the pinned version, report drift, write nothing
#   sh html/native/refresh-lexbor.sh [VERSION]    (re)vendor VERSION, default the pinned one
#
# WHAT IS VENDORED. Lexbor is a family of modules; an HTML parser needs five of
# them. The slice is the #include closure of lexbor/html -- core, dom, html, ns,
# tag -- plus the allocator, which upstream keeps in ports/<os>/ and picks with
# cmake rather than an #include. Every .c and .h of those modules is copied
# unchanged; nothing else is (no css, selectors, encoding, unicode, url). The
# closure is recomputed on every refresh, so a new dependency of lexbor/html
# fails loudly here instead of as a link error later.
#
# WHY WRAPPERS. vytoc compiles native/src/*.c flat. Each vendored .c gets one
# generated vlxb_<module>_<path>.c that #includes it, inside #ifndef VT_NO_LIBC
# (a --freestanding build compiles them to nothing; the shim's stub arm takes
# over). The ports wrapper is the one place an OS is chosen. Local changes go in
# the shim or the wrappers, never in native/src/lexbor/: --verify fails on any
# edit there.
#
# BUMPING THE VERSION. Before committing a new one, build upstream untrimmed and
# run its own tests (cmake -DLEXBOR_BUILD_TESTS=ON, then ctest), then this
# package's make test, whose html5lib run must not fall below its baseline. A
# parser regression is a sanitiser regression.
set -eu

HERE="$(cd "$(dirname "$0")" && pwd)"
SRC="$HERE/src"
VEND="$SRC/lexbor"
MODULES="core dom html ns tag"

MODE="vendor"
VERSION=""
case "${1:-}" in
    --verify)  MODE="verify" ;;
    --dry-run) MODE="dry-run" ;;
    "")        ;;
    -*)        echo "usage: $0 [--verify | --dry-run | VERSION]" >&2; exit 2 ;;
    *)         VERSION="$1" ;;
esac
[ -n "$VERSION" ] || VERSION="$(cat "$HERE/lexbor.version" 2>/dev/null || true)"
[ -n "$VERSION" ] || { echo "[vyto-html] no version given and no lexbor.version" >&2; exit 2; }

if command -v sha256sum >/dev/null 2>&1; then
    SHA() { sha256sum "$@"; }
    SHACHECK() { sha256sum -c --quiet "$@"; }
elif command -v shasum >/dev/null 2>&1; then
    SHA() { shasum -a 256 "$@"; }
    SHACHECK() { shasum -a 256 -c --status "$@"; }
else
    echo "[vyto-html] need sha256sum or shasum" >&2; exit 1
fi

# ---------------------------------------------------------------- verify mode
if [ "$MODE" = "verify" ]; then
    [ -f "$HERE/lexbor.files.sha256" ] || {
        echo "[vyto-html] no manifest at native/lexbor.files.sha256" >&2; exit 1; }
    cd "$HERE"
    if ! SHACHECK lexbor.files.sha256; then
        echo "[vyto-html] VENDORED TREE MODIFIED -- see the failures above." >&2
        echo "            native/src/lexbor/ must stay byte-identical to the" >&2
        echo "            upstream release. Put local changes in the shim or" >&2
        echo "            the wrapper TUs instead." >&2
        exit 1
    fi
    # Nothing extra may sit in the tree either: a file the manifest does not
    # name was not in the release.
    named="$(mktemp)"
    sed 's/^[0-9a-f]*  //' lexbor.files.sha256 | LC_ALL=C sort > "$named"
    extra=$(find src/lexbor -type f | LC_ALL=C sort | LC_ALL=C comm -23 - "$named")
    rm -f "$named"
    if [ -n "$extra" ]; then
        echo "[vyto-html] files in native/src/lexbor/ that no release shipped:" >&2
        echo "$extra" | sed 's/^/            /' >&2
        exit 1
    fi
    n=$(grep -c . lexbor.files.sha256)
    echo "[vyto-html] $n vendored files match Lexbor $VERSION exactly"
    exit 0
fi

# ------------------------------------------------------------------- download
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

TARBALL="lexbor-$VERSION.tar.gz"
URL="https://github.com/lexbor/lexbor/archive/refs/tags/v$VERSION.tar.gz"
echo "[vyto-html] downloading Lexbor $VERSION..."
curl -fsSL "$URL" -o "$WORK/$TARBALL"

GOT="$(SHA "$WORK/$TARBALL" | cut -d' ' -f1)"
if [ -f "$HERE/lexbor.sha256" ]; then
    WANT="$(cut -d' ' -f1 < "$HERE/lexbor.sha256")"
    if [ "$GOT" != "$WANT" ]; then
        if [ "$VERSION" = "$(cat "$HERE/lexbor.version" 2>/dev/null)" ]; then
            echo "[vyto-html] TARBALL HASH MISMATCH for the pinned version" >&2
            echo "            want $WANT" >&2
            echo "            got  $GOT" >&2
            exit 1
        fi
        echo "[vyto-html] new version, recording tarball hash $GOT"
    fi
fi

tar -xzf "$WORK/$TARBALL" -C "$WORK"
UP="$WORK/lexbor-$VERSION/source/lexbor"
[ -d "$UP/html" ] || { echo "[vyto-html] unexpected tarball layout" >&2; exit 1; }
[ "$(sed -n 's/^LEXBOR_VERSION=//p' "$WORK/lexbor-$VERSION/version")" = "$VERSION" ] || {
    echo "[vyto-html] the tarball's version file does not say $VERSION" >&2; exit 1; }

# ---------------------------------------------------- the slice must be closed
# Every "lexbor/<module>/..." include reachable from lexbor/html must land in
# MODULES. Upstream growing a dependency is a decision, not a copy.
( cd "$WORK/lexbor-$VERSION/source"
  find lexbor/html -name '*.[ch]' > "$WORK/todo"
  : > "$WORK/seen"
  while [ -s "$WORK/todo" ]; do
      f=$(head -n1 "$WORK/todo"); sed -i.bak 1d "$WORK/todo"
      grep -qxF "$f" "$WORK/seen" && continue
      echo "$f" >> "$WORK/seen"
      [ -f "$f" ] || { echo "[vyto-html] $f is included but missing" >&2; exit 1; }
      grep -o '#[ ]*include[ ]*"lexbor/[^"]*"' "$f" | sed 's/.*"\(.*\)"/\1/' >> "$WORK/todo" || true
  done )
used=$(cut -d/ -f2 "$WORK/seen" | sort -u | tr '\n' ' ')
for m in $used; do
    case " $MODULES " in *" $m "*) ;; *)
        echo "[vyto-html] lexbor/html now needs lexbor/$m, which is not vendored." >&2
        echo "            Decide, then add it to MODULES." >&2
        exit 1 ;;
    esac
done

# The ports arms vyto-html uses. Upstream's cmake globs ports/<os>/; only the
# allocator is reached by the parser (fs and perf serve the examples and the
# LEXBOR_WITH_PERF build).
PORTS="lexbor/core/memory.c"
for os in posix windows_nt; do
    for p in $PORTS; do
        [ -f "$UP/ports/$os/$p" ] || { echo "[vyto-html] ports/$os/$p is gone" >&2; exit 1; }
    done
done

# ------------------------------------------------- derive the compiled TU list
( cd "$UP" && for m in $MODULES; do find "$m" -name '*.c'; done ) | sort > "$WORK/tus"
# A .c that another .c includes is not a TU (none in 3.0.0; checked every time).
if ( cd "$UP" && for m in $MODULES; do find "$m" -name '*.[ch]'; done ) \
     | (cd "$UP" && xargs grep -l '#[ ]*include[ ]*"[^"]*\.c"' 2>/dev/null) | grep -q .; then
    echo "[vyto-html] a vendored file #includes a .c; teach this script which are TUs" >&2
    exit 1
fi

wrapper_name() { echo "vlxb_$(echo "$1" | sed 's|\.c$||; s|/|_|g').c"; }
while read -r t; do wrapper_name "$t"; done < "$WORK/tus" > "$WORK/wrappers"
echo "vlxb_ports_core_memory.c" >> "$WORK/wrappers"
sort -o "$WORK/wrappers" "$WORK/wrappers"
if [ "$(uniq -d "$WORK/wrappers" | wc -l)" -ne 0 ]; then
    echo "[vyto-html] two TUs map to one wrapper name:" >&2; uniq -d "$WORK/wrappers" >&2; exit 1
fi
NTU=$(grep -c . "$WORK/wrappers")
echo "[vyto-html] $NTU translation units from: $MODULES + ports"

if ls "$SRC"/vlxb_*.c >/dev/null 2>&1; then
    ( cd "$SRC" && ls vlxb_*.c ) | sort > "$WORK/have"
    if ! diff -q "$WORK/have" "$WORK/wrappers" >/dev/null; then
        echo "[vyto-html] TU LIST CHANGED since the last vendoring:"
        diff "$WORK/have" "$WORK/wrappers" | sed 's/^/            /' || true
        [ "$MODE" = "dry-run" ] && exit 1
        echo "[vyto-html] wrappers will be regenerated to match."
    fi
fi

if [ "$MODE" = "dry-run" ]; then
    echo "[vyto-html] dry run: nothing written."
    exit 0
fi

# --------------------------------------------------------- lay down the files
rm -rf "$VEND"
mkdir -p "$VEND"
for m in $MODULES; do
    ( cd "$UP" && find "$m" -name '*.[ch]' ) | while read -r f; do
        mkdir -p "$VEND/$(dirname "$f")"
        cp "$UP/$f" "$VEND/$f"
    done
done
for os in posix windows_nt; do
    for p in $PORTS; do
        mkdir -p "$VEND/ports/$os/$(dirname "$p")"
        cp "$UP/ports/$os/$p" "$VEND/ports/$os/$p"
    done
done
cp "$WORK/lexbor-$VERSION/LICENSE" "$VEND/LICENSE"
cp "$WORK/lexbor-$VERSION/NOTICE"  "$VEND/NOTICE"

if find "$VEND" -type f ! -name '*.[ch]' ! -name LICENSE ! -name NOTICE | grep -q .; then
    echo "[vyto-html] unexpected non-source files in the slice" >&2; exit 1
fi

# --------------------------------------------------------- generate wrappers
rm -f "$SRC"/vlxb_*.c
while read -r t; do
    w="$SRC/$(wrapper_name "$t")"
    cat > "$w" <<EOF
/* Generated by refresh-lexbor.sh -- do not edit. Lexbor $VERSION, $t. */
#ifndef VT_NO_LIBC
#define LEXBOR_STATIC
#include "lexbor/$t"
#endif
EOF
done < "$WORK/tus"
cat > "$SRC/vlxb_ports_core_memory.c" <<EOF
/* Generated by refresh-lexbor.sh -- do not edit. Lexbor $VERSION, ports/<os>/lexbor/core/memory.c.
   Upstream's cmake chooses the ports arm; vytoc compiles every .c for every
   target, so the choice is made here. */
#ifndef VT_NO_LIBC
#define LEXBOR_STATIC
#ifdef _WIN32
#include "lexbor/ports/windows_nt/lexbor/core/memory.c"
#else
#include "lexbor/ports/posix/lexbor/core/memory.c"
#endif
#endif
EOF

# ------------------------------------------------------------------- manifest
echo "$VERSION" > "$HERE/lexbor.version"
echo "$GOT  $TARBALL" > "$HERE/lexbor.sha256"
( cd "$HERE" && find src/lexbor -type f | LC_ALL=C sort | while read -r f; do SHA "$f"; done ) \
    > "$HERE/lexbor.files.sha256"

n=$(grep -c . "$HERE/lexbor.files.sha256")
echo "[vyto-html] vendored Lexbor $VERSION: $n files, $NTU wrappers"
