#!/bin/bash
# GPL-3.0-or-later WITH the Madeira Converter Exception, version 1.
# Build Eden (Nintendo Switch, the yuzu successor) for iOS arm64 into one static
# library, app/Madeira/libmadeira_eden.a, whose only global symbol is
# madeira_emu_eden (app/Madeira/Emulators/madeira_emu.h): Eden's core libraries
# (common, core, audio_core, video_core, hid_core, input_common, dynarmic),
# their dependencies, and Madeira's bridge as the frontend. No Qt, no SDL.
#
# Status: a feasibility build that has not run on a Mac yet. The steps expected
# to need work, what was verified and the plan are in docs/emulators/eden.md.
#
# Source: Eden's official GitHub mirror (git.eden-emu.dev is the canonical host)
# at EDEN_COMMIT. EDEN_CONTENT_SHA256 pins the bytes: the SHA-256 of the
# `shasum -a 256` listing of every tracked file, in byte order of path, checked
# before anything is patched. Eden is GPL-3.0-or-later (yuzu-era files
# GPL-2.0-or-later, dynarmic 0BSD). build/eden-ios/patches/*.patch modify Eden
# and are offered under Eden's licence.
#
# Dependencies: Eden's CPMUtil downloads them from GitHub at the versions and
# SHA-512 sums in the pinned cpmfile.json, into EDEN_CPM_CACHE, and builds them
# from source (CPMUTIL_FORCE_BUNDLED; no prebuilt "-ci" packages). The one
# exception is the Switch time-zone data (nx_tzdb), which CPMUtil fetches from
# git.eden-emu.dev; EDEN_TZDB_PATH names an unpacked copy instead.
#
# Symbols: Azahar vendors its own dynarmic, and the app also links FFmpeg, Mesa
# and others. Everything is linked into one relocatable object with
# bridge/exported_symbols.txt, so every symbol but madeira_emu_eden is local
# before the archive is made.
#
# Host tools: Xcode with the iphoneos SDK; brew install cmake ninja glslang
# autoconf make coreutils (cmake 3.31 or later; glslangValidator for
# video_core's host shaders; autoconf, gmake and nproc for FFmpeg's own build);
# git, perl and patch from macOS.
set -eu
R="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
HERE="$R/build/eden-ios"
EDEN_REPO="https://github.com/eden-emulator/mirror.git"
EDEN_COMMIT="07f40d5cac635ff102aa6ce9c32572cc20d69959"  # 2026-09-18
EDEN_CONTENT_SHA256="7d9fe8b8d56dc2a6f80f98434524c09ef3a0efe438831d4880a833cbfde749dc"
IOS_MIN="17.0"  # the Madeira app target's IPHONEOS_DEPLOYMENT_TARGET
SRC="${EDEN_SRC:-$R/research/eden}"
B="${EDEN_BUILD:-$HERE/obj}"
CPM="${EDEN_CPM_CACHE:-$HERE/cpm-cache}"
OUT="$R/app/Madeira/libmadeira_eden.a"
LICENSES="$R/app/Madeira/licenses/eden"

step() { echo "== eden-ios: $*"; }

# --- Host -------------------------------------------------------------------
if [ "$(uname -s)" != Darwin ]; then
    echo "build/eden-ios/build.sh runs on macOS with Xcode (the iphoneos SDK)" >&2
    exit 1
fi
missing=
for tool in xcrun cmake ninja glslangValidator autoconf gmake nproc git perl patch shasum; do
    command -v "$tool" >/dev/null 2>&1 || missing="$missing $tool"
done
if [ -n "$missing" ]; then
    echo "missing host tools:$missing" >&2
    echo "  brew install cmake ninja glslang autoconf make coreutils" >&2
    exit 1
fi
read -r cmake_major cmake_minor <<EOF
$(cmake --version | head -n 1 | sed 's/[^0-9]*\([0-9][0-9]*\)\.\([0-9][0-9]*\).*/\1 \2/')
EOF
if [ "$cmake_major" -lt 3 ] || { [ "$cmake_major" -eq 3 ] && [ "$cmake_minor" -lt 31 ]; }; then
    echo "cmake $cmake_major.$cmake_minor is too old: Eden needs 3.31 or later" >&2
    exit 1
fi
case "$SRC$B$CPM" in
    *" "*) echo "EDEN_SRC, EDEN_BUILD and EDEN_CPM_CACHE must not contain spaces" >&2; exit 1 ;;
esac
xcrun --sdk iphoneos --show-sdk-path >/dev/null

# --- Source: the pinned commit, verified before it is patched ---------------
step "source $EDEN_COMMIT"
if [ ! -d "$SRC/.git" ]; then
    mkdir -p "$SRC"
    git -C "$SRC" init -q
    git -C "$SRC" remote add origin "$EDEN_REPO"
fi
if [ "$(git -C "$SRC" rev-parse -q --verify 'HEAD^{commit}' || true)" != "$EDEN_COMMIT" ]; then
    # A different commit, or none: this checkout belongs to this script.
    git -C "$SRC" fetch -q --depth 1 origin "$EDEN_COMMIT"
    git -C "$SRC" checkout -q -f --detach FETCH_HEAD
    git -C "$SRC" clean -q -f -d -x
fi
if [ "$(cat "$SRC/.madeira-verified" 2>/dev/null || true)" != "$EDEN_COMMIT" ]; then
    if ls "$SRC"/.madeira-applied-* >/dev/null 2>&1; then
        echo "$SRC is patched but was never verified; delete it and run again" >&2
        exit 1
    fi
    got="$(cd "$SRC" && git ls-tree -r -z --name-only HEAD | LC_ALL=C sort -z |
        xargs -0 shasum -a 256 | shasum -a 256 | cut -d ' ' -f 1)"
    if [ "$got" != "$EDEN_CONTENT_SHA256" ]; then
        echo "Eden source content mismatch: got $got, want $EDEN_CONTENT_SHA256" >&2
        exit 1
    fi
    echo "$EDEN_COMMIT" > "$SRC/.madeira-verified"
fi

# Patches are applied once; the marker keeps re-runs idempotent.
for p in "$HERE"/patches/[0-9]*.patch; do
    m="$SRC/.madeira-applied-$(basename "$p")"
    if [ ! -f "$m" ]; then
        git -C "$SRC" apply --whitespace=nowarn "$p"
        touch "$m"
    fi
done

# --- Configure --------------------------------------------------------------
# CMAKE_SYSTEM_PROCESSOR: Boost.Context and CPMUtil read the target from it
# (empty on iOS otherwise). OPENSSL_TARGET_PLATFORM: openssl-cmake looks for a
# literal "iphoneos" sysroot, which the Ninja generator turns into a path.
# MOLTENVK_LIBRARY: only the Qt frontend links it; naming the app's copy keeps
# CMake from downloading the macOS build. Vulkan is opened at run time.
step "configure"
mkdir -p "$B" "$CPM"
cmake -S "$SRC" -B "$B" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_SYSTEM_NAME=iOS \
    -DCMAKE_OSX_SYSROOT=iphoneos \
    -DCMAKE_OSX_ARCHITECTURES=arm64 \
    -DCMAKE_OSX_DEPLOYMENT_TARGET="$IOS_MIN" \
    -DCMAKE_SYSTEM_PROCESSOR=arm64 \
    -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
    -DCPM_SOURCE_CACHE="$CPM" \
    -DCPMUTIL_FORCE_BUNDLED=ON \
    -DENABLE_QT=OFF -DENABLE_SDL3=OFF -DENABLE_CUBEB=OFF -DENABLE_LIBUSB=OFF \
    -DENABLE_WEB_SERVICE=OFF -DENABLE_UPDATE_CHECKER=OFF -DENABLE_RESHADE=OFF \
    -DENABLE_WERROR=OFF -DUSE_DISCORD_PRESENCE=OFF \
    -DYUZU_CMD=OFF -DYUZU_ROOM=OFF -DYUZU_TESTS=OFF -DDYNARMIC_TESTS=OFF -DBUILD_TESTING=OFF \
    -DYUZU_USE_BUNDLED_FFMPEG=OFF -DYUZU_USE_EXTERNAL_FFMPEG=ON \
    -DYUZU_USE_BUNDLED_SIRIT=OFF -DYUZU_USE_BUNDLED_OPENSSL=OFF \
    -DYUZU_USE_BUNDLED_MOLTENVK=OFF -DMOLTENVK_LIBRARY="$R/app/Madeira/gl/libMoltenVK.dylib" \
    -DYUZU_DISABLE_LLVM=ON \
    -DYUZU_TZDB_PATH="${EDEN_TZDB_PATH:-}" \
    -DOPENSSL_TARGET_PLATFORM=ios64-xcrun \
    -DBOOST_CONTEXT_ARCHITECTURE=arm64 -DBOOST_CONTEXT_ABI=aapcs \
    -DBOOST_CONTEXT_BINARY_FORMAT=mach-o \
    -DHTTPLIB_USE_BROTLI_IF_AVAILABLE=OFF \
    -DGLSLANGVALIDATOR="$(command -v glslangValidator)" \
    -DYUZU_EMBEDDER_DIR="$HERE/bridge" \
    -DMADEIRA_EMU_INCLUDE_DIR="$R/app/Madeira/Emulators"

# CPMUtil applies dependency patches with `patch` and goes on when one fails.
for shell_cpp in "$CPM"/boost/*/libs/process/src/shell.cpp; do
    [ -f "$shell_cpp" ] || continue
    if ! grep -q BOOST_PROCESS_V2_NO_WORDEXP "$shell_cpp"; then
        echo "Boost.Process in $(dirname "$(dirname "$(dirname "$(dirname "$shell_cpp")")")") lacks" \
            ".patch/boost/0001-ios-no-wordexp.patch (iOS has no wordexp); delete it and run again" >&2
        exit 1
    fi
done

# --- Build ------------------------------------------------------------------
# A static library target builds the libraries it links first (an object
# library does not), so the core libraries are named with the bridge.
step "build"
cmake --build "$B" --target \
    madeira_eden_bridge common core audio_core video_core hid_core input_common dynarmic

# --- One relocatable object, one exported symbol ------------------------------
step "link"
BRIDGE_OBJECTS=()
while IFS= read -r o; do
    [ -z "$o" ] || BRIDGE_OBJECTS+=("$o")
done < "$B/madeira_eden_bridge_objects.txt"
# Every archive of this build: the linker takes only the members the bridge
# needs, in any order.
ARCHIVES=()
while IFS= read -r a; do
    ARCHIVES+=("$a")
done < <(find "$B" -name '*.a' -not -path '*/CMakeFiles/*' | LC_ALL=C sort)
if [ "${#BRIDGE_OBJECTS[@]}" -eq 0 ] || [ "${#ARCHIVES[@]}" -eq 0 ]; then
    echo "nothing to link: no bridge object or no archive in $B" >&2
    exit 1
fi
xcrun --sdk iphoneos clang++ -arch arm64 -miphoneos-version-min="$IOS_MIN" -r -nostdlib \
    -Wl,-exported_symbols_list,"$HERE/bridge/exported_symbols.txt" \
    -o "$B/madeira_eden.o" "${BRIDGE_OBJECTS[@]}" "${ARCHIVES[@]}"
exported="$(xcrun --sdk iphoneos nm -gUj "$B/madeira_eden.o" | LC_ALL=C sort | tr '\n' ' ')"
if [ "$exported" != "_madeira_emu_eden " ]; then
    echo "madeira_eden.o must export only _madeira_emu_eden, exports: $exported" >&2
    exit 1
fi
rm -f "$OUT"
xcrun --sdk iphoneos libtool -static -o "$OUT" "$B/madeira_eden.o"

# The archive must link on its own with system libraries only, as the app
# links it (-force_load: the app's weak stand-in would satisfy the reference).
# -dead_strip_dylibs leaves exactly the libraries it needs, recorded for the
# app's link.
step "link check"
if ! xcrun --sdk iphoneos clang -arch arm64 -miphoneos-version-min="$IOS_MIN" \
    -I"$R/app/Madeira/Emulators" "$HERE/bridge/linkcheck.c" \
    -Wl,-force_load,"$OUT" -lc++ \
    -framework Foundation -framework Security -framework Metal -framework QuartzCore \
    -framework IOSurface -framework CoreVideo -framework CoreMedia -framework CFNetwork \
    -Wl,-dead_strip_dylibs -o "$B/linkcheck"; then
    echo "libmadeira_eden.a does not link on its own: the symbols above are missing" >&2
    echo "(c++experimental symbols: Eden builds with -fexperimental-library)" >&2
    exit 1
fi
xcrun --sdk iphoneos otool -L "$B/linkcheck" | tail -n +2 | awk '{print $1}' | while read -r lib; do
    case "$lib" in
        */libSystem.B.dylib|*/libobjc.A.dylib) ;;
        */libc++.1.dylib) echo "-lc++" ;;
        /System/Library/Frameworks/*.framework/*)
            f="${lib#/System/Library/Frameworks/}"
            echo "-framework ${f%%.framework/*}" ;;
        *) echo "$lib" ;;
    esac
done | tr '\n' ' ' | sed 's/ $//' > "${OUT%.a}.ldflags"
printf 'Eden %s\n' "$EDEN_COMMIT" > "${OUT%.a}.version"

# --- Licence texts (app/Madeira/licenses is a bundled folder) ----------------
rm -rf "$LICENSES"
mkdir -p "$LICENSES/LICENSES" "$LICENSES/dependencies"
cp "$SRC/LICENSE.txt" "$LICENSES/Eden-GPL-3.0.txt"
cp "$SRC"/LICENSES/*.txt "$LICENSES/LICENSES/"
cp "$SRC/externals/FidelityFX-FSR/license.txt" "$LICENSES/FidelityFX-FSR-MIT.txt"
for dir in "$CPM"/*/*/; do
    pkg="$(basename "$(dirname "$dir")")"
    for f in "$dir"LICENSE* "$dir"LICENCE* "$dir"COPYING* "$dir"NOTICE*; do
        if [ -f "$f" ]; then
            cp "$f" "$LICENSES/dependencies/$pkg-$(basename "$f")"
        fi
    done
done

ls -l "$OUT"
echo "link flags for the app: -force_load $OUT $(cat "${OUT%.a}.ldflags")"
