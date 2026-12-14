#!/usr/bin/env bash
set -euo pipefail
ROOT="${ROOT:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}"
DERIVED="$ROOT/app/DerivedData"
DIST="$ROOT/dist"
# Debug is the configuration that runs games (docs/BUILDING.md); Release builds
# have crashed the guest.
CONFIGURATION="${CONFIGURATION:-Debug}"
APP="$DERIVED/Build/Products/$CONFIGURATION-iphoneos/Madeira.app"

required=(
  "$ROOT/FEX/build-ios/FEXCore/Source/libFEXCore.a"
  "$ROOT/FEX/build-ios/FEXCore/Source/libFEXCore_Base.a"
  "$ROOT/FEX/build-ios/External/fmt/libfmt.a"
  "$ROOT/FEX/build-ios/External/cephes/libcephes_128bit.a"
  "$ROOT/app/Madeira/libwineserver.a"
  "$ROOT/app/Madeira/libntdll_unix.a"
  "$ROOT/app/Madeira/libwin32u_unix.a"
  "$ROOT/app/Madeira/libdxmt_combined.a"
  "$ROOT/app/Madeira/libmadeira_rppairing.a"
)
for path in "${required[@]}"; do
  [[ -f "$path" ]] || { echo "ERROR: required build artifact missing: $path" >&2; exit 1; }
done

python3 "$ROOT/tools/build/runtime-components.py" verify all

rm -rf "$DERIVED" "$DIST/Payload"
mkdir -p "$DIST"

# Console emulator cores (docs/emulators/README.md). CI builds each one when it
# can; a core whose library is missing is left out, and its console does not
# appear in the app. The settings go on the xcodebuild command line, because
# Emulators.xcconfig sets them empty; -force_load keeps each core's table.
emu_settings=()
melonds="$ROOT/build/melonds-ios/out"
if [[ -f "$melonds/libmelonds.a" ]]; then
  emu_settings+=("MADEIRA_EMU_MELONDS_LDFLAGS=-Wl,-force_load,$melonds/libmelonds.a")
  rm -rf "$ROOT/app/Madeira/licenses/melonds"
  cp -R "$melonds/licenses" "$ROOT/app/Madeira/licenses/melonds"
fi
azahar="$ROOT/build/azahar-ios/out"
if [[ -f "$azahar/libmadeira_azahar.a" ]]; then
  emu_settings+=("MADEIRA_EMU_AZAHAR_LDFLAGS=$(sed "s#<dir>#$azahar#" "$azahar/LINKFLAGS")")
  rm -rf "$ROOT/app/Madeira/licenses/azahar"
  cp -R "$azahar/licenses" "$ROOT/app/Madeira/licenses/azahar"
fi
eden="$ROOT/app/Madeira/libmadeira_eden.a"
if [[ -f "$eden" ]]; then
  emu_settings+=("MADEIRA_EMU_EDEN_LDFLAGS=-Wl,-force_load,$eden $(cat "${eden%.a}.ldflags" 2>/dev/null || true)")
fi
echo "Console cores: ${emu_settings[*]:-none}"

xcodebuild \
  -project "$ROOT/app/Madeira.xcodeproj" \
  -scheme Madeira \
  -configuration "$CONFIGURATION" \
  -sdk iphoneos \
  -destination 'generic/platform=iOS' \
  -derivedDataPath "$DERIVED" \
  IPHONEOS_DEPLOYMENT_TARGET=18.0 \
  CODE_SIGNING_ALLOWED=NO \
  CODE_SIGNING_REQUIRED=NO \
  CODE_SIGN_IDENTITY='' \
  ${emu_settings[@]+"${emu_settings[@]}"} \
  build

[[ -d "$APP" ]] || { echo "ERROR: xcodebuild succeeded but Madeira.app is missing" >&2; exit 1; }
# Which console tables made it in ("weak" is the empty stand-in of EmulatorCores.c).
nm -m "$APP/Madeira" 2>/dev/null | grep -E '_madeira_emu_(melonds|azahar|eden)$' || true

python3 "$ROOT/tools/build/runtime-components.py" bundle "$APP"

# Preserve Madeira's requested JIT/debug entitlements in the IPA. SideStore will
# replace this ad-hoc signature with the user's development signature while
# retaining the supported entitlements.
codesign --force --sign - \
  --entitlements "$ROOT/app/Madeira/Madeira.entitlements" \
  "$APP"

bundle_required=(
  "$APP/Madeira"
  "$APP/prefix-template.tar.gz"
  "$APP/arm64ec-windows/xtajit64.dll"
  "$APP/x86_64-vcruntime/vcruntime140.dll"
)
for path in "${bundle_required[@]}"; do
  [[ -e "$path" ]] || { echo "ERROR: required bundle resource missing: $path" >&2; exit 1; }
done
codesign -d --entitlements :- "$APP" 2>/dev/null | grep -q 'com.apple.security.cs.allow-jit' || {
  echo "ERROR: packaged app is missing the allow-jit entitlement" >&2
  exit 1
}

mkdir -p "$DIST/Payload"
ditto "$APP" "$DIST/Payload/Madeira.app"
rm -f "$DIST/Madeira.ipa"
(
  cd "$DIST"
  /usr/bin/zip -qry Madeira.ipa Payload
)
rm -rf "$DIST/Payload"
[[ -s "$DIST/Madeira.ipa" ]] || { echo "ERROR: failed to create IPA" >&2; exit 1; }
unzip -tq "$DIST/Madeira.ipa" >/dev/null
python3 "$ROOT/tools/build/runtime-components.py" ipa "$DIST/Madeira.ipa"
