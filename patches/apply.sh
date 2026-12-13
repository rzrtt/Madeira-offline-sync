#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Madeira Converter Exception: see LICENSE-EXCEPTION.md
#
# Applies this repository's Wine changes (patches/wine-*.patch, in file-name
# order) to the wine checkout. tools/build/build-wine.sh, build/ntdll-unix/build.sh
# and build/wine-i386/build.sh call it before they compile anything from wine/,
# so the unix side linked into the app (opengl32's wow64 thunks above all) and
# the PE DLLs are built from the patched sources. Before this script existed the
# patch was a manual step in docs/BUILDING.md that no build script took, and a
# 32-bit OpenGL program crashed in the first wow64 thunk: get_teb64() read
# TEB32->WowTebOffset through the raw 32-bit address (ldrsw x9, [x8, #0xfdc]
# with x8 = 0x302000) instead of the guest window address.
#
# The wine submodule and its repository are not changed: the patches only touch
# the working tree, and a patch already applied is skipped, so every build
# script can call this. `apply.sh --revert` takes them out again. See
# patches/README.md.
set -eu
R="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
S="$R/wine"
shopt -s nullglob
patches=("$R"/patches/wine-*.patch)
# Nothing to do without patches (and bash 3.2 under set -u rejects "${patches[@]}" when empty).
[ ${#patches[@]} -gt 0 ] || exit 0
[ -e "$S/.git" ] || { echo "wine-patches: $S is not a checkout (git submodule update --init wine)" >&2; exit 1; }
if [ "${1:-}" = --revert ]; then
    for ((i = ${#patches[@]} - 1; i >= 0; i--)); do
        p="${patches[$i]}"
        if git -C "$S" apply --reverse --check "$p" 2>/dev/null; then
            git -C "$S" apply --reverse "$p"
            echo "wine-patches: reverted $(basename "$p")"
        fi
    done
    exit 0
fi
for p in "${patches[@]}"; do
    if git -C "$S" apply --reverse --check "$p" 2>/dev/null; then
        echo "wine-patches: $(basename "$p") already applied"
    elif git -C "$S" apply --check "$p" 2>/dev/null; then
        git -C "$S" apply "$p"
        echo "wine-patches: applied $(basename "$p")"
    else
        echo "wine-patches: $(basename "$p") does not apply on wine $(git -C "$S" rev-parse --short HEAD)" >&2
        exit 1
    fi
done
