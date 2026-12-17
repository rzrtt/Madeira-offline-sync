#!/usr/bin/env bash
# Publish the components the app job restored as a GitHub release, so another
# Mac can build only the app (codemagic.yaml, docs/building-elsewhere.md).
# Runs at the end of the app job, after the IPA is built. A release is made
# once per set of component inputs (tools/build/prebuilt.py tag): when the tag
# exists, nothing is uploaded.
#
# Needs GH_TOKEN with contents: write, GITHUB_REPOSITORY and MADEIRA_RUNTIME_SDK.
# PREBUILT_TARGET names the commit the tag points at (the pull request's head).
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"
: "${GH_TOKEN:?}" "${GITHUB_REPOSITORY:?}" "${MADEIRA_RUNTIME_SDK:?}"
repo="$GITHUB_REPOSITORY"

tag=$(python3 tools/build/prebuilt.py tag)
# Published releases only: a draft left by a cancelled upload does not count.
if gh api "repos/$repo/releases/tags/$tag" --silent >/dev/null 2>&1; then
  echo "Prebuilt components $tag: already published"
  exit 0
fi
gh release delete "$tag" --repo "$repo" --yes >/dev/null 2>&1 || true
command -v zstd >/dev/null || brew install zstd

out="${RUNNER_TEMP:-$(mktemp -d)}/prebuilt-$tag"
rm -rf "$out"
mkdir -p "$out"
python3 tools/build/prebuilt.py files > "$out/files"
echo "Packing $(tr -cd '\0' < "$out/files" | wc -c | tr -d ' ') entries for $tag"
# Release assets must stay below 2 GiB each. No AppleDouble files or xattrs.
COPYFILE_DISABLE=1 tar -c --no-recursion --no-xattrs --null -T "$out/files" -f - \
  | zstd -T0 -6 -q | split -b 1900m - "$out/prebuilt.tar.zst."
parts=("$out"/prebuilt.tar.zst.*)
(cd "$out" && shasum -a 256 prebuilt.tar.zst.* > SHA256SUMS)
python3 tools/build/prebuilt.py manifest "$out" "${parts[@]}"
ls -l "$out"

# Upload into a draft, publish when every asset is there: a release under the
# tag is always complete. A failed upload removes its draft.
notes="Components for building the Madeira app elsewhere (docs/building-elsewhere.md).
Built by ${GITHUB_SERVER_URL:-https://github.com}/$repo/actions/runs/${GITHUB_RUN_ID:-?}."
gh release create "$tag" --repo "$repo" --draft --prerelease \
  --target "${PREBUILT_TARGET:-$(git rev-parse HEAD)}" \
  --title "Prebuilt components $tag" --notes "$notes" \
  "${parts[@]}" "$out/SHA256SUMS" "$out/manifest.json" || {
  gh release delete "$tag" --repo "$repo" --yes >/dev/null 2>&1 || true
  exit 1
}
gh release edit "$tag" --repo "$repo" --draft=false
echo "Published prebuilt components $tag"
rm -rf "$out"
