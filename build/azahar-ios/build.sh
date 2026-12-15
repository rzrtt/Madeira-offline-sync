#!/bin/bash
# GPL-3.0-or-later WITH the Madeira Converter Exception, version 1.
# Build Azahar, the Nintendo 3DS emulator that continues Citra, for iOS arm64:
# its core libraries (no Qt or SDL frontend) and Madeira's bridge (bridge/),
# linked into one object that exports only madeira_emu_azahar
# (app/Madeira/Emulators/madeira_emu.h), packed as
#   build/azahar-ios/out/libmadeira_azahar.a
# with out/licenses/ (the licence texts of Azahar and of the libraries built
# into it), out/LINKFLAGS (what the app's link adds) and out/VERSION.
#
# Source: the Azahar 2127.1.1 release's unified source tarball, which carries
# every submodule. It is pinned by SHA-256 and its GIT-COMMIT must name the
# tag's commit. patches/*.patch are applied in order (patches/README.md).
#
# Needs macOS with Xcode (iphoneos SDK), CMake 3.25 or newer, Ninja, python3.
# AZAHAR_PREPARE_ONLY=1: download, check, unpack and patch only (any host).
# MADEIRA_AZAHAR_SOFTWARE_VIDEO=ON: the software renderer and video_frame
# instead of Vulkan on the host's CAMetalLayer (the core table says which).
# AZAHAR_WORK (default toolchains/azahar) holds the tarball, the patched source
# and the build tree; AZAHAR_OUT (default build/azahar-ios/out) the results.
set -eu
R="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
HERE="$R/build/azahar-ios"

VERSION=2127.1.1
COMMIT=5f885223e336d9059835cc37255a3999f7dcb042
SHA256=ec69549178fe097c26f9a9146f57585ae0134e57f9f3d7ccb2309168d2d6659e
URL="https://github.com/azahar-emu/azahar/releases/download/$VERSION/azahar-unified-source-$VERSION.tar.xz"
# The Madeira app target's IPHONEOS_DEPLOYMENT_TARGET (app/Madeira.xcodeproj).
DEPLOYMENT_TARGET=17.0
SOFTWARE_VIDEO="${MADEIRA_AZAHAR_SOFTWARE_VIDEO:-OFF}"

WORK="${AZAHAR_WORK:-$R/toolchains/azahar}"
OUT="${AZAHAR_OUT:-$HERE/out}"
TARBALL="$WORK/azahar-unified-source-$VERSION.tar.xz"
SRC="$WORK/src-$VERSION"
B="$WORK/obj-ios-arm64"

sha256() {
    if command -v shasum >/dev/null 2>&1; then shasum -a 256 "$@"; else sha256sum "$@"; fi
}

# ---- Source: download once; unpack and patch again when the tarball or a patch changes ----
mkdir -p "$WORK"
if [ ! -f "$TARBALL" ]; then
    curl -fL --retry 3 -o "$TARBALL.part" "$URL"
    mv "$TARBALL.part" "$TARBALL"
fi
if [ "$(sha256 "$TARBALL" | cut -d' ' -f1)" != "$SHA256" ]; then
    echo "SHA-256 mismatch for $TARBALL (expected $SHA256); delete it to download again" >&2
    exit 1
fi

STAMP="$( { echo "$SHA256"; cat "$HERE"/patches/[0-9]*.patch; } | sha256 | cut -d' ' -f1)"
if [ ! -f "$SRC/.madeira-stamp" ] || [ "$(cat "$SRC/.madeira-stamp")" != "$STAMP" ]; then
    rm -rf "$SRC" "$B"
    mkdir -p "$SRC"
    tar -xJf "$TARBALL" -C "$SRC" --strip-components=1
    if [ "$(tr -d '[:space:]' < "$SRC/GIT-COMMIT")" != "$COMMIT" ]; then
        echo "$TARBALL is not Azahar $VERSION ($COMMIT)" >&2
        exit 1
    fi
    for p in "$HERE"/patches/[0-9]*.patch; do
        echo "Applying $(basename "$p")"
        patch -d "$SRC" -p1 --forward < "$p"
    done
    echo "$STAMP" > "$SRC/.madeira-stamp"
fi
echo "Azahar $VERSION ($COMMIT) patched at $SRC"
if [ "${AZAHAR_PREPARE_ONLY:-0}" = 1 ]; then
    exit 0
fi

# ---- Build: Azahar's own CMake for iOS arm64, frontends and network services off ----
SDK="$(xcrun --sdk iphoneos --show-sdk-path)"
SDK_VERSION="$(xcrun --sdk iphoneos --show-sdk-version)"
# CMAKE_POLICY_VERSION_MINIMUM: CMake 4 refuses a project that asks for a policy
# level below 3.5, so an old cmake_minimum_required in an external cannot stop the
# build on a runner with a newer CMake. CMake 3 ignores it.
cmake -S "$SRC" -B "$B" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
    -DCMAKE_SYSTEM_NAME=iOS \
    -DCMAKE_OSX_SYSROOT="$SDK" \
    -DCMAKE_OSX_ARCHITECTURES=arm64 \
    -DCMAKE_OSX_DEPLOYMENT_TARGET="$DEPLOYMENT_TARGET" \
    -DCMAKE_C_FLAGS="-DMADEIRA_AZAHAR=1" \
    -DCMAKE_CXX_FLAGS="-DMADEIRA_AZAHAR=1" \
    -DCMAKE_OBJC_FLAGS="-DMADEIRA_AZAHAR=1" \
    -DCMAKE_OBJCXX_FLAGS="-DMADEIRA_AZAHAR=1" \
    -DENABLE_QT=OFF -DENABLE_QT_TRANSLATION=OFF -DENABLE_SDL2=OFF -DENABLE_TESTS=OFF \
    -DENABLE_ROOM=OFF -DENABLE_WEB_SERVICE=OFF -DENABLE_SCRIPTING=OFF -DENABLE_GDBSTUB=OFF \
    -DENABLE_DISCORD_RPC=OFF -DENABLE_CUBEB=OFF -DENABLE_OPENAL=OFF -DENABLE_LIBUSB=OFF \
    -DENABLE_FFMPEG=OFF -DENABLE_MICROPROFILE=OFF -DENABLE_DEVELOPER_OPTIONS=OFF \
    -DENABLE_BUILTIN_KEYBLOB=OFF \
    -DENABLE_SOFTWARE_RENDERER=ON -DENABLE_OPENGL=OFF -DENABLE_VULKAN=ON \
    -DENABLE_LIBRETRO=OFF -DENABLE_LTO=OFF \
    -DCITRA_USE_PRECOMPILED_HEADERS=OFF -DCITRA_WARNINGS_AS_ERRORS=OFF \
    -DUSE_SYSTEM_MOLTENVK=ON -DMOLTENVK_LIBRARY="$B/moltenvk-is-loaded-at-run-time" \
    -DMADEIRA_BRIDGE_DIR="$HERE/bridge" \
    -DMADEIRA_EMU_INCLUDE_DIR="$R/app/Madeira/Emulators" \
    -DMADEIRA_AZAHAR_VERSION="$VERSION (${COMMIT:0:7})" \
    -DMADEIRA_AZAHAR_SOFTWARE_VIDEO="$SOFTWARE_VIDEO"
# patches/0004 changes Azahar's oaknut; dynarmic must use that copy, not its own.
if grep -q "externals/dynarmic/externals/oaknut" "$B/build.ninja"; then
    echo "dynarmic builds with its own oaknut, which patches/0004 does not change" >&2
    exit 1
fi
# Builds every core library and links them with the bridge into a dylib that
# fails on any symbol nothing provides (bridge/CMakeLists.txt).
ninja -C "$B" -d keeprsp madeira_azahar_linkcheck

# ---- One object: the bridge and every archive member it needs ----
INPUTS=()
add_inputs() {
    local word path
    for word in "$@"; do
        case "$word" in
            @*) add_inputs $(cat "$B/${word#@}") ;;
            *.o|*.a)
                case "$word" in /*) path="$word" ;; *) path="$B/$word" ;; esac
                if [ -f "$path" ]; then INPUTS+=("$path"); fi
                ;;
        esac
    done
}
LINK_LINE="$(ninja -C "$B" -t commands madeira_azahar_linkcheck | tail -n 1)"
add_inputs $LINK_LINE
if [ "${#INPUTS[@]}" -lt 5 ]; then
    echo "could not read the bridge object and the core archives from: $LINK_LINE" >&2
    exit 1
fi
M="$B/madeira"
rm -rf "$M"
mkdir -p "$M"
FRAMEWORKS="-framework Foundation -framework CoreFoundation"
# -r with -exported_symbol: every other global becomes local, so nothing in the
# core can clash with the app, Wine's libraries or another emulator core.
# -d first makes tentative (common) definitions real ones: C built with
# -fcommon leaves them (sig_app, sigx_app, framelog_t), and ld -r keeps a
# common symbol global whatever the export list says.
xcrun -sdk iphoneos clang++ -arch arm64 -isysroot "$SDK" \
    -miphoneos-version-min="$DEPLOYMENT_TARGET" -nostdlib -r -Wl,-d \
    -Wl,-exported_symbol,_madeira_emu_azahar \
    -o "$M/madeira_azahar.o" "${INPUTS[@]}"
xcrun libtool -static -o "$M/libmadeira_azahar.a" "$M/madeira_azahar.o"

# Checks: one global symbol; no page-protection calls (the JIT memory is the
# host's); the archive links on its own with exactly the flags the app adds.
GLOBALS="$(xcrun nm -gU "$M/madeira_azahar.o" | awk '{print $NF}')"
if [ "$GLOBALS" != "_madeira_emu_azahar" ]; then
    echo "the core exports more than _madeira_emu_azahar:" >&2
    echo "$GLOBALS" | head -n 20 >&2
    exit 1
fi
FORBIDDEN="$(xcrun nm -u "$M/madeira_azahar.o" | awk '{print $NF}' | grep -E '^_(mprotect|pthread_jit_write_protect_np|vm_protect|mach_vm_protect|vm_remap|mach_vm_remap)$' || true)"
if [ -n "$FORBIDDEN" ]; then
    echo "the core calls $FORBIDDEN itself; executable memory must come from host->jit_alloc" >&2
    exit 1
fi
xcrun -sdk iphoneos clang++ -arch arm64 -isysroot "$SDK" \
    -miphoneos-version-min="$DEPLOYMENT_TARGET" -dynamiclib \
    -Wl,-force_load,"$M/libmadeira_azahar.a" $FRAMEWORKS -lc++ -Wl,-undefined,error \
    -o "$M/linkcheck.dylib"

# ---- Output ----
rm -rf "$OUT"
mkdir -p "$OUT/licenses"
cp "$M/libmadeira_azahar.a" "$OUT/"
echo "-Wl,-force_load,<dir>/libmadeira_azahar.a $FRAMEWORKS -lc++" > "$OUT/LINKFLAGS"
printf 'Azahar %s (%s), iOS %s arm64, iPhoneOS SDK %s, software video %s\n' \
    "$VERSION" "$COMMIT" "$DEPLOYMENT_TARGET" "$SDK_VERSION" "$SOFTWARE_VIDEO" > "$OUT/VERSION"

# Licence texts of Azahar and of the libraries in its externals/ that the core links.
while read -r name file; do
    case "$name" in ''|'#'*) continue ;; esac
    if [ ! -f "$SRC/$file" ]; then
        echo "licence file missing: $file" >&2
        exit 1
    fi
    cp "$SRC/$file" "$OUT/licenses/$name"
done < "$HERE/licenses.txt"
cat > "$OUT/licenses/README.md" <<EOF
# Licences in libmadeira_azahar.a

Azahar $VERSION ($COMMIT) is GPL-3.0 as a whole (azahar-LICENSE.txt); its own
source files are GPL-2.0-or-later (azahar-gplv2.txt) or GPL-3.0-or-later. The
other files are the licences of the libraries from Azahar's externals/ that the
core links, named <library>-<file>; build/azahar-ios/licenses.txt maps each to
its source. docs/emulators/azahar.md records the licence review.
EOF
ls -l "$OUT" "$OUT/licenses"
