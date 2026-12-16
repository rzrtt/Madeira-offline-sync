#!/usr/bin/env bash
# Build the IPA on a Mac outside GitHub Actions from the components a GitHub
# build published (tools/build/publish-prebuilt.sh): LLVM, FEX, the i386 DLLs,
# the runtime components and the native libraries are downloaded, and only the
# app and its small native parts are compiled. Used by codemagic.yaml; see
# docs/building-elsewhere.md.
#
# Run it in a clean checkout with its submodules, at the path the release
# names (the GitHub runner's workspace): the restored FreeType and FFmpeg build
# trees keep that path, and a different one would rebuild or stop them.
# MADEIRA_PREBUILT_REPO names the GitHub repository with the releases.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"
REPO="${MADEIRA_PREBUILT_REPO:-rzrtt/Madeira-offline-sync}"
BUNDLE_ID=com.willfaust.madeora

log() { printf '\n\033[1;34m==> %s\033[0m\n' "$*"; }
die() { printf '\nERROR: %s\n' "$*" >&2; exit 1; }

# The runtime components' inputs include untracked files: only a clean
# checkout matches the published components.
[[ -z "$(git status --porcelain --ignore-submodules=dirty)" ]] ||
  die "the checkout has changes or untracked files; build from a clean checkout"

tag=$(python3 tools/build/prebuilt.py tag)
base="https://github.com/$REPO/releases/download/$tag"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

log "Fetching prebuilt components $tag"
curl -fsSL --retry 3 "$base/manifest.json" -o "$work/manifest.json" || die "no prebuilt components for these sources ($tag).
The components changed since the last GitHub build. Wait until the GitHub
build (Build IPA) of this commit has finished, then start this build again."
python3 tools/build/prebuilt.py check "$work/manifest.json"
workspace=$(python3 tools/build/prebuilt.py get "$work/manifest.json" workspace)
[[ "$ROOT" == "$workspace" ]] || die "build in $workspace, where the components were built (docs/building-elsewhere.md)"
sdk=$(python3 tools/build/prebuilt.py get "$work/manifest.json" sdk)
echo "Built with:"
python3 tools/build/prebuilt.py get "$work/manifest.json" xcode

curl -fsSL --retry 3 "$base/SHA256SUMS" -o "$work/SHA256SUMS"
while read -r part; do
  [[ "$part" =~ ^prebuilt\.tar\.zst\.[a-z]+$ ]] || die "unexpected part name: $part"
  curl -fsSL --retry 3 "$base/$part" -o "$work/$part"
done < <(python3 tools/build/prebuilt.py get "$work/manifest.json" parts)
(cd "$work" && shasum -a 256 -c SHA256SUMS)
command -v zstd >/dev/null || brew install zstd
cat "$work"/prebuilt.tar.zst.* | zstd -dc | tar -xpf - -C "$ROOT"
rm -f "$work"/prebuilt.tar.zst.*
du -sh .runtime-cache toolchains FEX/build-ios wine/build-macos 2>/dev/null || true

log "Building the app"
# The component scripts reuse restored outputs only under GITHUB_ACTIONS
# (build-llvm-ios.sh, build-fex-ios.sh, build-dxmt-ios.sh, the pairing library,
# and build-ipa.sh's i386 DLLs). Changing them would change their GitHub cache
# keys and rebuild them there, so this build says it runs on CI.
export GITHUB_ACTIONS=true MADEIRA_RUNTIME_REUSE=1 MADEIRA_RUNTIME_SDK="$sdk"
unset MADEIRA_PLANNED_SDK MADEIRA_PLANNED_IPA
tools/build-ipa.sh

log "Checking the IPA"
ipa=dist/Madeira.ipa
unzip -tq "$ipa" >/dev/null
python3 tools/build/runtime-components.py ipa "$ipa"
unzip -q "$ipa" -d "$work/ipa"
app="$work/ipa/Payload/Madeira.app"
id=$(plutil -extract CFBundleIdentifier raw -o - "$app/Info.plist")
[[ "$id" == "$BUNDLE_ID" ]] || die "the app's bundle identifier is $id, not $BUNDLE_ID"
# Entitlements of the app and its extensions, to compare with a GitHub IPA.
{
  for bundle in "$app" $(find "$app" -name '*.appex' -type d | sort); do
    echo "== ${bundle#"$work/ipa/"} ($(plutil -extract CFBundleIdentifier raw -o - "$bundle/Info.plist"))"
    # package-ipa.sh signs only the app; Xcode leaves the extensions unsigned.
    codesign -d --entitlements :- "$bundle" 2>/dev/null || echo "(no code signature)"
    echo
  done
} > dist/entitlements.txt
cat dist/entitlements.txt
for entitlement in get-task-allow com.apple.security.cs.allow-jit; do
  grep -q "<key>$entitlement</key>" dist/entitlements.txt || die "the app is missing the $entitlement entitlement"
done
{
  echo "commit: $(git rev-parse HEAD)"
  echo "prebuilt: $tag"
  xcodebuild -version
} > dist/build-info.txt
printf '\n\033[1;32mDone: %s/%s (%s)\033[0m\n' "$ROOT" "$ipa" "$id"
