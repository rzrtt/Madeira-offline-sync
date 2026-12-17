#!/bin/bash
# GPL-3.0-or-later WITH the Madeira Converter Exception, version 1.
# Build melonDS (Nintendo DS) for Madeira: melonDS's emulator core, without its
# Qt frontend, and Madeira's bridge (build/melonds-ios/bridge/), which
# implements the emulator-core contract app/Madeira/Emulators/madeira_emu.h.
# Both are prelinked into one static library that exports a single symbol:
#   build/melonds-ios/out/libmelonds.a       madeira_emu_melonds(), nothing else
#   build/melonds-ios/out/madeira_emu.h      the contract it was built against
#   build/melonds-ios/out/melonds.version    source, patches, target
#   build/melonds-ios/out/licenses/          melonDS's licence and its parts'
# The app links it with -force_load when it exists (docs/emulators/melonds.md).
#
# Source: melonDS 1.1 (https://github.com/melonDS-emu/melonDS, tag 1.1 =
# commit b86390e4428bf38ce4c1ce0e9ca446d6d25955e8), fetched as that one commit
# (shallow) and checked against the SHA-256 of `git archive --format=tar` of
# it, so the bytes that are hashed are the bytes that are built. Then
# build/melonds-ios/patches/*.patch are applied (patches/README.md). melonDS
# is GPL-3.0-or-later; docs/emulators/melonds.md lists the licences of its
# parts and what they mean for the app.
#
# Environment:
#   MELONDS_TARGET=ios    iOS arm64 for the app (default; macOS with Xcode)
#   MELONDS_TARGET=host   this machine (Linux or macOS), for
#                         tests/host/check-melonds-core.py
#   MELONDS_JIT=1         compile melonDS's ARM64 JIT in, wired to the host's
#                         JIT pool; still off until a game's config says
#                         "jit = 1" (ARM64 only; default 0)
#   MELONDS_HOST_CROSS=aarch64-linux-gnu   host builds on Linux: cross-compile
#                         with that GNU toolchain (to test the JIT under
#                         qemu-aarch64 on an x86-64 machine)
#   MELONDS_SANITIZE=address,undefined   host builds: sanitizer flags
#   MELONDS_WORK, MELONDS_OUT   work and output folders (defaults below)
set -euo pipefail

MELONDS_VERSION=1.1
MELONDS_COMMIT=b86390e4428bf38ce4c1ce0e9ca446d6d25955e8
MELONDS_SHA256=f40db55b2a58173e1829a27e2f49c68440115eebcd48ed19a5d45d6bfa4bc717
MELONDS_GIT="${MELONDS_GIT:-https://github.com/melonDS-emu/melonDS.git}"
# The app target's IPHONEOS_DEPLOYMENT_TARGET (app/Madeira.xcodeproj).
IOS_MIN=17.0

R="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
HERE="$R/build/melonds-ios"
WORK="${MELONDS_WORK:-$HERE/work}"
OUT="${MELONDS_OUT:-$HERE/out}"
TARGET="${MELONDS_TARGET:-ios}"
JIT="${MELONDS_JIT:-0}"
CROSS="${MELONDS_HOST_CROSS:-}"
SANITIZE="${MELONDS_SANITIZE:-}"
JOBS="${JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)}"
HEADER="$R/app/Madeira/Emulators/madeira_emu.h"

case "$TARGET" in
    ios|host) ;;
    *) echo "MELONDS_TARGET must be ios or host, not $TARGET" >&2; exit 1 ;;
esac
case "$JIT" in
    0|1) ;;
    *) echo "MELONDS_JIT must be 0 or 1, not $JIT" >&2; exit 1 ;;
esac
if [ -n "$CROSS" ] && { [ "$TARGET" != host ] || [ "$(uname)" != Linux ]; }; then
    echo "MELONDS_HOST_CROSS is for host builds on Linux" >&2
    exit 1
fi
if [ "$JIT" = 1 ] && [ "$TARGET" = host ]; then
    case "${CROSS:-$(uname -m)}" in
        aarch64*|arm64*) ;;
        *) echo "MELONDS_JIT=1 needs ARM64; on another machine set MELONDS_HOST_CROSS=aarch64-linux-gnu" >&2
           exit 1 ;;
    esac
fi
if [ -n "$SANITIZE" ] && [ "$TARGET" != host ]; then
    echo "MELONDS_SANITIZE is for host builds" >&2
    exit 1
fi
[ -f "$HEADER" ] || { echo "missing $HEADER" >&2; exit 1; }

sha256() {
    if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1"; else shasum -a 256 "$1"; fi | cut -d' ' -f1
}

mkdir -p "$WORK"

# ---- Source: the pinned commit as a verified tar ----
TARBALL="$WORK/melonDS-$MELONDS_VERSION-${MELONDS_COMMIT:0:12}.tar"
if [ ! -f "$TARBALL" ] || [ "$(sha256 "$TARBALL")" != "$MELONDS_SHA256" ]; then
    rm -rf "$WORK/git" "$TARBALL" "$TARBALL.part"
    git init -q "$WORK/git"
    git -C "$WORK/git" fetch -q --depth 1 "$MELONDS_GIT" "$MELONDS_COMMIT"
    got="$(git -C "$WORK/git" rev-parse 'FETCH_HEAD^{commit}')"
    if [ "$got" != "$MELONDS_COMMIT" ]; then
        echo "melonDS: fetched commit $got, expected $MELONDS_COMMIT" >&2
        exit 1
    fi
    # Archiving the commit (not its tree) fixes every file's time to the
    # commit's; the options pin what a user's git config could change.
    git -C "$WORK/git" -c tar.umask=0002 -c core.autocrlf=false \
        archive --format=tar -o "$TARBALL.part" "$MELONDS_COMMIT"
    rm -rf "$WORK/git"
    got="$(sha256 "$TARBALL.part")"
    if [ "$got" != "$MELONDS_SHA256" ]; then
        echo "melonDS source: SHA-256 $got, expected $MELONDS_SHA256" >&2
        rm -f "$TARBALL.part"
        exit 1
    fi
    mv "$TARBALL.part" "$TARBALL"
fi

# ---- A fresh tree whenever the source or a patch changes ----
PATCHES=()
for p in "$HERE"/patches/*.patch; do
    [ -e "$p" ] && PATCHES+=("$p")
done
STAMP="$MELONDS_SHA256"
for p in ${PATCHES[@]+"${PATCHES[@]}"}; do
    STAMP="$STAMP $(basename "$p")=$(sha256 "$p")"
done
SRC="$WORK/src"
if [ "$(cat "$SRC/.madeira-stamp" 2>/dev/null || true)" != "$STAMP" ]; then
    # Extracted files keep the commit's times: objects built from a file that
    # a patch no longer changes would look newer than it, so they go too.
    rm -rf "$SRC" "$SRC.part" "$WORK"/obj-*
    mkdir -p "$SRC.part"
    tar -xf "$TARBALL" -C "$SRC.part"
    for p in ${PATCHES[@]+"${PATCHES[@]}"}; do
        echo "applying $(basename "$p")"
        patch -d "$SRC.part" -p1 -s -i "$p"
    done
    echo "$STAMP" > "$SRC.part/.madeira-stamp"
    mv "$SRC.part" "$SRC"
fi

# ---- Configure and build: bridge, core, teakra ----
SHORT="${MELONDS_COMMIT:0:7}"
B="$WORK/obj-$TARGET${CROSS:+-$CROSS}$([ "$JIT" = 1 ] && echo -jit || true)$([ -n "$SANITIZE" ] && echo -san || true)"
GEN="Unix Makefiles"
command -v ninja >/dev/null 2>&1 && GEN=Ninja
CMAKE_ARGS=(
    -G "$GEN"
    -DCMAKE_BUILD_TYPE=Release
    -DMELONDS_SOURCE_DIR="$SRC"
    -DMADEIRA_EMU_INCLUDE="$(dirname "$HEADER")"
    -DMADEIRA_MELONDS_SOURCE="$MELONDS_VERSION ($SHORT)"
    -DMADEIRA_MELONDS_JIT="$([ "$JIT" = 1 ] && echo ON || echo OFF)"
)
if [ "$TARGET" = ios ]; then
    # Line tables keep crash reports readable without full debug info.
    CMAKE_ARGS+=(
        -DCMAKE_SYSTEM_NAME=iOS
        -DCMAKE_SYSTEM_PROCESSOR=arm64
        -DCMAKE_OSX_SYSROOT=iphoneos
        -DCMAKE_OSX_ARCHITECTURES=arm64
        -DCMAKE_OSX_DEPLOYMENT_TARGET="$IOS_MIN"
        -DCMAKE_C_FLAGS=-gline-tables-only
        -DCMAKE_CXX_FLAGS=-gline-tables-only
    )
else
    if [ -n "$CROSS" ]; then
        CMAKE_ARGS+=(
            -DCMAKE_SYSTEM_NAME=Linux
            -DCMAKE_SYSTEM_PROCESSOR="${CROSS%%-*}"
            -DCMAKE_C_COMPILER="$CROSS-gcc"
            -DCMAKE_CXX_COMPILER="$CROSS-g++"
        )
    fi
    if [ -n "$SANITIZE" ]; then
        CMAKE_ARGS+=(
            -DCMAKE_C_FLAGS="-fsanitize=$SANITIZE -fno-omit-frame-pointer -g"
            -DCMAKE_CXX_FLAGS="-fsanitize=$SANITIZE -fno-omit-frame-pointer -g"
        )
    fi
fi
cmake -S "$HERE/bridge" -B "$B" "${CMAKE_ARGS[@]}"
cmake --build "$B" --target madeira_melonds core teakra --parallel "$JOBS"

LIBS=()
for name in libmadeira_melonds.a libcore.a libteakra.a; do
    lib="$(find "$B" -name "$name" -type f | head -n 1)"
    [ -n "$lib" ] || { echo "the build did not produce $name" >&2; exit 1; }
    LIBS+=("$lib")
done

# ---- Prelink: one object, every symbol but madeira_emu_melonds made local ----
# melonDS carries C code (FatFs, xxHash, SHA-1, tiny-AES, blip_buf) whose
# names other parts of the app also use (FEX links its own xxHash).
OBJ="$B/melonds.o"
rm -f "$OBJ" "$B/melonds-all.o" "$B/libmelonds.a"
if [ "$TARGET" = ios ]; then
    xcrun -sdk iphoneos clang++ -arch arm64 -miphoneos-version-min="$IOS_MIN" -r -nostdlib \
        -Wl,-exported_symbol,_madeira_emu_melonds -Wl,-all_load "${LIBS[@]}" -o "$OBJ"
    xcrun -sdk iphoneos libtool -static -o "$B/libmelonds.a" "$OBJ"
    EXPORTED="$(xcrun nm -gU "$OBJ" | awk 'NF >= 3 { print $3 }' | sort -u)"
    IMPORTED="$(xcrun nm -u "$OBJ")"
    WANT=_madeira_emu_melonds
elif [ "$(uname)" = Darwin ]; then
    clang++ -r -nostdlib -Wl,-exported_symbol,_madeira_emu_melonds -Wl,-all_load "${LIBS[@]}" -o "$OBJ"
    libtool -static -o "$B/libmelonds.a" "$OBJ"
    EXPORTED="$(nm -gU "$OBJ" | awk 'NF >= 3 { print $3 }' | sort -u)"
    IMPORTED="$(nm -u "$OBJ")"
    WANT=_madeira_emu_melonds
else
    T="${CROSS:+$CROSS-}"
    "${T}ld" -r -o "$B/melonds-all.o" --whole-archive "${LIBS[@]}" --no-whole-archive
    "${T}objcopy" --keep-global-symbol=madeira_emu_melonds "$B/melonds-all.o" "$OBJ"
    "${T}ar" rcs "$B/libmelonds.a" "$OBJ"
    EXPORTED="$("${T}nm" -g --defined-only "$OBJ" | awk 'NF >= 3 { print $3 }' | sort -u)"
    IMPORTED="$("${T}nm" -u "$OBJ")"
    WANT=madeira_emu_melonds
fi
if [ "$EXPORTED" != "$WANT" ]; then
    echo "libmelonds.a must export only $WANT; it exports:" >&2
    echo "$EXPORTED" >&2
    exit 1
fi
# The contract ("Generated code"): code memory only from the host's JIT pool,
# so no page protection, no write-protect switching and no fault handler.
FORBIDDEN="$(echo "$IMPORTED" | awk 'NF { print $NF }' | sed 's/^_//' |
    grep -xE 'mprotect|pthread_jit_write_protect_np|sigaction|shm_open|vm_protect|mach_vm_protect' || true)"
if [ -n "$FORBIDDEN" ]; then
    echo "libmelonds.a must not call:" $FORBIDDEN >&2
    exit 1
fi

# ---- Stage the results; out/ only changes once everything above passed ----
STAGE="$WORK/stage"
rm -rf "$STAGE"
mkdir -p "$STAGE/licenses"
cp "$B/libmelonds.a" "$STAGE/"
cp "$HEADER" "$STAGE/"
L="$STAGE/licenses"
cp "$SRC/LICENSE" "$L/melonDS-LICENSE.txt"
cp "$SRC/src/teakra/LICENSE" "$L/teakra-LICENSE.txt"
cp "$SRC/src/blip-buf/license.txt" "$L/blip_buf-license.txt"
cp "$SRC/src/fatfs/LICENSE.txt" "$L/FatFs-LICENSE.txt"
cp "$SRC/src/tiny-AES-c/unlicense.txt" "$L/tiny-AES-c-unlicense.txt"
sed -n '1,34p' "$SRC/src/xxhash/xxhash.h" > "$L/xxHash-LICENSE.txt"
sed -n '1,25p' "$SRC/src/FreeBIOS.cpp" > "$L/FreeBIOS-LICENSE.txt"
sed -n '4,8p' "$SRC/src/sha1/sha1.c" > "$L/sha1-LICENSE.txt"
if [ "$JIT" = 1 ]; then
    cp "$SRC/src/dolphin/license_dolphin.txt" "$L/Dolphin-LICENSE.txt"
fi
{
    echo "melonDS $MELONDS_VERSION ($MELONDS_COMMIT)"
    echo "source sha256 $MELONDS_SHA256 (git archive --format=tar)"
    printf 'patches:'
    for p in ${PATCHES[@]+"${PATCHES[@]}"}; do printf ' %s' "$(basename "$p")"; done
    echo
    if [ "$TARGET" = ios ]; then echo "target ios-arm64 $IOS_MIN"
    elif [ -n "$CROSS" ]; then echo "target host $CROSS"
    else echo "target host $(uname -sm)"; fi
    echo "jit $([ "$JIT" = 1 ] && echo compiled-in || echo none)"
    echo "contract sha256 $(sha256 "$HEADER")"
} > "$STAGE/melonds.version"

mkdir -p "$OUT"
rm -rf "$OUT/licenses"
for f in libmelonds.a madeira_emu.h melonds.version licenses; do
    rm -rf "${OUT:?}/$f"
    mv "$STAGE/$f" "$OUT/$f"
done
rmdir "$STAGE"
ls -l "$OUT"
